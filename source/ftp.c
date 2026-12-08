// A small, single-threaded, fully non-blocking FTP server serving the SD card.
// Everything lives in static memory; nothing here allocates.

#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "ftp.h"
#include "config.h"

#define MAX_SESSIONS   3
#define XFER_BUF_SIZE  0x8000
#define CMD_BUF_SIZE   1024
#define PATH_LEN       512
#define LIST_LINE_MAX  900

#define PASV_PORT_FIRST 5001
#define PASV_PORT_LAST  5999

#define CONNECT_TIMEOUT_MS  15000
#define STALL_TIMEOUT_MS    60000
#define CLOSE_TIMEOUT_MS    2000
#define IDLE_TIMEOUT_MS     (10 * 60 * 1000)

typedef enum { X_NONE, X_LIST, X_NLST, X_MLSD, X_RETR, X_STOR } XferKind;
typedef enum { XS_IDLE, XS_WAIT_CONN, XS_RUN, XS_CLOSING } XferState;

typedef struct {
    bool used;
    bool dead;            // control connection broke; reap on next poll
    int  ctrl;
    int  pasv;            // passive-mode listening socket, or -1
    int  data;            // data connection, or -1
    bool havePort;        // active mode: client address from PORT
    struct sockaddr_in portAddr;

    bool authed;
    bool userOk;
    char cwd[PATH_LEN];
    bool haveRename;
    char renameFrom[PATH_LEN];
    u64  rest;

    char cmd[CMD_BUF_SIZE];
    u32  cmdLen;

    XferKind  kind;
    XferState xs;
    Handle    file;
    Handle    dir;
    u64       offset;
    u32       bufLen, bufPos;
    bool      eof;
    u64       deadline;
    u64       lastActive;

    u8 buf[XFER_BUF_SIZE];
} Session;

static Session    sessions[MAX_SESSIONS];
static int        listenFd = -1;
static FS_Archive sd;
static u16        nextPasvPort = PASV_PORT_FIRST;

static u16 wpath1[PATH_LEN], wpath2[PATH_LEN];
static FS_DirectoryEntry dirEnt;

// ---------------------------------------------------------------------------
// helpers

static inline u64 nowMs(void) { return osGetTime(); }

static inline bool wouldBlock(void) { return errno == EAGAIN || errno == EWOULDBLOCK; }

static void setNonBlocking(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) fl = 0;
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static FS_Path mkPath(const char *utf8, u16 *wbuf)
{
    ssize_t n = utf8_to_utf16(wbuf, (const u8 *)utf8, PATH_LEN - 1);
    if (n < 0) n = 0;
    if (n > PATH_LEN - 1) n = PATH_LEN - 1;
    wbuf[n] = 0;
    return fsMakePath(PATH_UTF16, wbuf);
}

// Control-channel replies are tiny, so a short bounded retry loop is fine.
static void sendCtrl(Session *s, const char *data, size_t len)
{
    int tries = 0;
    while (len > 0 && !s->dead) {
        ssize_t n = send(s->ctrl, data, len, 0);
        if (n > 0) {
            data += n;
            len -= n;
        } else if (n < 0 && wouldBlock() && ++tries < 1000) {
            svcSleepThread(2 * 1000 * 1000LL);
        } else {
            s->dead = true;
        }
    }
}

static void reply(Session *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void reply(Session *s, const char *fmt, ...)
{
    static char out[PATH_LEN + 128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, sizeof(out) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(out) - 3) n = sizeof(out) - 3;
    out[n++] = '\r';
    out[n++] = '\n';
    sendCtrl(s, out, n);
}

// Resolves `arg` (absolute or relative to the session's cwd) into a normalized
// absolute path: leading '/', no "." / ".." / duplicate or trailing slashes.
static bool resolvePath(const Session *s, const char *arg, char *out)
{
    static char tmp[PATH_LEN * 2];
    int n;
    if (arg[0] == '/') n = snprintf(tmp, sizeof(tmp), "%s", arg);
    else               n = snprintf(tmp, sizeof(tmp), "%s/%s", s->cwd, arg);
    if (n < 0 || n >= (int)sizeof(tmp)) return false;

    size_t o = 0;
    char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *e = p;
        while (*e && *e != '/') e++;
        size_t len = e - p;

        if (len == 1 && p[0] == '.') {
            // skip
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            while (o > 0 && out[--o] != '/') {}
        } else {
            if (o + 1 + len >= PATH_LEN) return false;
            out[o++] = '/';
            memcpy(out + o, p, len);
            o += len;
        }
        p = e;
    }
    if (o == 0) out[o++] = '/';
    out[o] = 0;
    return true;
}

static bool isDir(const char *path)
{
    Handle h;
    if (R_FAILED(FSUSER_OpenDirectory(&h, sd, mkPath(path, wpath1)))) return false;
    FSDIR_Close(h);
    return true;
}

static bool fileSize(const char *path, u64 *size)
{
    Handle h;
    if (R_FAILED(FSUSER_OpenFile(&h, sd, mkPath(path, wpath1), FS_OPEN_READ, 0))) return false;
    Result rc = FSFILE_GetSize(h, size);
    FSFILE_Close(h);
    return R_SUCCEEDED(rc);
}

// ---------------------------------------------------------------------------
// data connection / transfer lifecycle

static void closeFd(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void closeHandles(Session *s)
{
    if (s->file) { FSFILE_Close(s->file); s->file = 0; }
    if (s->dir)  { FSDIR_Close(s->dir);   s->dir = 0; }
}

// Ends the current transfer (if any) and sends `msg` on the control channel.
static void endXfer(Session *s, const char *msg)
{
    closeHandles(s);
    closeFd(&s->data);
    closeFd(&s->pasv);
    s->havePort = false;
    s->kind = X_NONE;
    s->xs = XS_IDLE;
    s->rest = 0;
    s->bufLen = s->bufPos = 0;
    s->eof = false;
    if (msg) reply(s, "%s", msg);
}

static void closeSession(Session *s)
{
    endXfer(s, NULL);
    closeFd(&s->ctrl);
    s->used = false;
}

// Called by LIST/RETR/STOR once the file or directory is open.
static void beginXfer(Session *s, XferKind kind)
{
    s->kind = kind;
    s->bufLen = s->bufPos = 0;
    s->eof = false;
    s->lastActive = nowMs();

    if (s->pasv >= 0) {
        s->xs = XS_WAIT_CONN;
        s->deadline = nowMs() + CONNECT_TIMEOUT_MS;
        return;
    }

    if (s->havePort) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&s->portAddr, sizeof(s->portAddr)) == 0) {
            setNonBlocking(fd);
            s->data = fd;
            s->havePort = false;
            s->xs = XS_RUN;
            reply(s, "150 Opening data connection");
            return;
        }
        if (fd >= 0) close(fd);
        endXfer(s, "425 Can't open data connection");
        return;
    }

    endXfer(s, "425 Use PASV or PORT first");
}

static void appendListLine(Session *s)
{
    static char name[800];
    ssize_t n = utf16_to_utf8((u8 *)name, dirEnt.name, sizeof(name) - 1);
    if (n <= 0) return;
    if (n > (ssize_t)sizeof(name) - 1) n = sizeof(name) - 1;
    name[n] = 0;

    bool dir = (dirEnt.attributes & FS_ATTRIBUTE_DIRECTORY) != 0;
    char *out = (char *)s->buf + s->bufLen;
    size_t room = XFER_BUF_SIZE - s->bufLen;
    int len;

    switch (s->kind) {
        case X_NLST:
            len = snprintf(out, room, "%s\r\n", name);
            break;
        case X_MLSD:
            if (dir) len = snprintf(out, room, "type=dir; %s\r\n", name);
            else     len = snprintf(out, room, "type=file;size=%llu; %s\r\n", (unsigned long long)dirEnt.fileSize, name);
            break;
        default:
            // The SD archive doesn't report timestamps in directory listings.
            len = snprintf(out, room, "%crwxrwxrwx 1 3ds 3ds %llu Jan  1  2000 %s\r\n",
                           dir ? 'd' : '-', dir ? 0ULL : (unsigned long long)dirEnt.fileSize, name);
            break;
    }
    if (len > 0 && (size_t)len < room) s->bufLen += len;
}

// Refills the transfer buffer for the sending kinds. Returns false on I/O error.
static bool fillSendBuffer(Session *s)
{
    s->bufLen = s->bufPos = 0;

    if (s->kind == X_RETR) {
        u32 got = 0;
        if (R_FAILED(FSFILE_Read(s->file, &got, s->offset, s->buf, XFER_BUF_SIZE))) return false;
        if (got == 0) s->eof = true;
        s->offset += got;
        s->bufLen = got;
        return true;
    }

    for (int i = 0; i < 16 && s->bufLen + LIST_LINE_MAX <= XFER_BUF_SIZE; i++) {
        u32 got = 0;
        if (R_FAILED(FSDIR_Read(s->dir, &got, 1, &dirEnt))) return false;
        if (got == 0) {
            s->eof = true;
            break;
        }
        appendListLine(s);
    }
    return true;
}

static bool flushStorBuffer(Session *s)
{
    if (s->bufLen == 0) return true;
    u32 written = 0;
    Result rc = FSFILE_Write(s->file, &written, s->offset, s->buf, s->bufLen, 0);
    if (R_FAILED(rc) || written != s->bufLen) return false;
    s->offset += written;
    s->bufLen = 0;
    return true;
}

// One step of the active transfer. Returns true if data moved.
static bool stepXfer(Session *s)
{
    u64 now = nowMs();

    switch (s->xs) {
        case XS_WAIT_CONN: {
            int fd = accept(s->pasv, NULL, NULL);
            if (fd >= 0) {
                setNonBlocking(fd);
                s->data = fd;
                closeFd(&s->pasv);
                s->xs = XS_RUN;
                s->lastActive = now;
                reply(s, "150 Opening data connection");
                return true;
            }
            if (!wouldBlock() || now > s->deadline)
                endXfer(s, "425 Can't open data connection");
            return false;
        }

        case XS_RUN: {
            if (now > s->lastActive + STALL_TIMEOUT_MS) {
                endXfer(s, "426 Transfer timed out");
                return false;
            }

            if (s->kind == X_STOR) {
                ssize_t n = recv(s->data, s->buf + s->bufLen, XFER_BUF_SIZE - s->bufLen, 0);
                if (n > 0) {
                    s->bufLen += n;
                    s->lastActive = now;
                    if (s->bufLen == XFER_BUF_SIZE && !flushStorBuffer(s))
                        endXfer(s, "452 Write error (SD card full?)");
                    return true;
                }
                if (n == 0) {
                    bool ok = flushStorBuffer(s);
                    endXfer(s, ok ? "226 Transfer complete" : "452 Write error (SD card full?)");
                    return true;
                }
                if (!wouldBlock()) endXfer(s, "426 Connection closed; transfer aborted");
                return false;
            }

            if (s->bufPos == s->bufLen && !s->eof) {
                if (!fillSendBuffer(s)) {
                    endXfer(s, "451 Read error");
                    return false;
                }
            }
            if (s->bufPos < s->bufLen) {
                ssize_t n = send(s->data, s->buf + s->bufPos, s->bufLen - s->bufPos, 0);
                if (n > 0) {
                    s->bufPos += n;
                    s->lastActive = now;
                    return true;
                }
                if (n < 0 && wouldBlock()) return false;
                endXfer(s, "426 Connection closed; transfer aborted");
                return false;
            }
            if (s->eof) {
                // Half-close and wait for the client to close its side, so the
                // tail of the data isn't dropped by an early close().
                closeHandles(s);
                shutdown(s->data, SHUT_WR);
                s->xs = XS_CLOSING;
                s->deadline = now + CLOSE_TIMEOUT_MS;
            }
            return true;
        }

        case XS_CLOSING: {
            static u8 sink[64];
            ssize_t n = recv(s->data, sink, sizeof(sink), 0);
            if (n > 0) return true;
            if (n == 0 || !wouldBlock() || now > s->deadline)
                endXfer(s, "226 Transfer complete");
            return false;
        }

        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// commands

static void cmdPasv(Session *s, bool extended)
{
    closeFd(&s->pasv);
    closeFd(&s->data);
    s->havePort = false;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        reply(s, "425 Can't open passive socket");
        return;
    }

    u16 port = 0;
    for (int tries = 0; tries < 32 && port == 0; tries++) {
        u16 candidate = nextPasvPort;
        if (++nextPasvPort > PASV_PORT_LAST) nextPasvPort = PASV_PORT_FIRST;
        if (candidate == g_cfg.port) continue;

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(candidate);
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) port = candidate;
    }

    if (port == 0 || listen(fd, 1) != 0) {
        close(fd);
        reply(s, "425 Can't open passive socket");
        return;
    }
    setNonBlocking(fd);
    s->pasv = fd;

    if (extended) {
        reply(s, "229 Entering Extended Passive Mode (|||%u|)", port);
    } else {
        u32 ip = (u32)gethostid();
        const u8 *b = (const u8 *)&ip;
        reply(s, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)", b[0], b[1], b[2], b[3], port >> 8, port & 0xFF);
    }
}

static void cmdPort(Session *s, const char *arg)
{
    unsigned v[6];
    if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        reply(s, "501 Bad PORT argument");
        return;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 255) {
            reply(s, "501 Bad PORT argument");
            return;
        }
    }

    closeFd(&s->pasv);
    closeFd(&s->data);
    memset(&s->portAddr, 0, sizeof(s->portAddr));
    s->portAddr.sin_family = AF_INET;
    u8 *ip = (u8 *)&s->portAddr.sin_addr.s_addr;
    for (int i = 0; i < 4; i++) ip[i] = (u8)v[i];
    s->portAddr.sin_port = htons((u16)((v[4] << 8) | v[5]));
    s->havePort = true;
    reply(s, "200 PORT command successful");
}

static void cmdList(Session *s, const char *arg, XferKind kind)
{
    static char path[PATH_LEN];

    // Ignore ls-style options such as "-la".
    while (*arg == '-') {
        while (*arg && *arg != ' ') arg++;
        while (*arg == ' ') arg++;
    }

    if (!resolvePath(s, arg, path)) {
        endXfer(s, "550 Bad path");
        return;
    }
    if (R_FAILED(FSUSER_OpenDirectory(&s->dir, sd, mkPath(path, wpath1)))) {
        s->dir = 0;
        endXfer(s, "550 Can't open directory");
        return;
    }
    beginXfer(s, kind);
}

static void cmdRetr(Session *s, const char *arg)
{
    static char path[PATH_LEN];
    u64 size = 0;

    if (!*arg || !resolvePath(s, arg, path) ||
        R_FAILED(FSUSER_OpenFile(&s->file, sd, mkPath(path, wpath1), FS_OPEN_READ, 0))) {
        s->file = 0;
        endXfer(s, "550 Can't open file");
        return;
    }
    FSFILE_GetSize(s->file, &size);
    s->offset = s->rest > size ? size : s->rest;
    beginXfer(s, X_RETR);
}

static void cmdStor(Session *s, const char *arg, bool append)
{
    static char path[PATH_LEN];
    u64 rest = s->rest;

    if (!*arg || !resolvePath(s, arg, path) ||
        R_FAILED(FSUSER_OpenFile(&s->file, sd, mkPath(path, wpath1), FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
        s->file = 0;
        endXfer(s, "550 Can't create file");
        return;
    }

    if (append) {
        u64 size = 0;
        FSFILE_GetSize(s->file, &size);
        s->offset = size;
    } else {
        // Drop whatever was there past the starting point.
        FSFILE_SetSize(s->file, rest);
        s->offset = rest;
    }
    beginXfer(s, X_STOR);
}

static void cmdRename(Session *s, const char *arg)
{
    static char to[PATH_LEN];
    if (!s->haveRename) {
        reply(s, "503 Use RNFR first");
        return;
    }
    s->haveRename = false;
    if (!*arg || !resolvePath(s, arg, to)) {
        reply(s, "553 Bad path");
        return;
    }

    FS_Path src = mkPath(s->renameFrom, wpath1);
    FS_Path dst = mkPath(to, wpath2);
    if (R_SUCCEEDED(FSUSER_RenameFile(sd, src, sd, dst)) ||
        R_SUCCEEDED(FSUSER_RenameDirectory(sd, src, sd, dst)))
        reply(s, "250 Renamed");
    else
        reply(s, "550 Rename failed");
}

static void cmdMlst(Session *s, const char *arg)
{
    static char path[PATH_LEN];
    u64 size;
    if (!resolvePath(s, arg, path)) {
        reply(s, "550 Bad path");
    } else if (isDir(path)) {
        reply(s, "250-Listing\r\n type=dir; %s\r\n250 End", path);
    } else if (fileSize(path, &size)) {
        reply(s, "250-Listing\r\n type=file;size=%llu; %s\r\n250 End", (unsigned long long)size, path);
    } else {
        reply(s, "550 No such file or directory");
    }
}

static void handleCommand(Session *s, char *line)
{
    static char path[PATH_LEN];

    // Telnet interrupt sequences sometimes precede ABOR.
    while ((u8)*line >= 0xF0) line++;

    char *arg = strchr(line, ' ');
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ') arg++;
    } else {
        arg = line + strlen(line);
    }
    for (char *c = line; *c; c++)
        if (*c >= 'a' && *c <= 'z') *c -= 'a' - 'A';

    if (!*line) return;

    // While a transfer runs, only these are meaningful.
    if (s->xs != XS_IDLE) {
        if (!strcmp(line, "ABOR")) {
            endXfer(s, "426 Transfer aborted");
            reply(s, "226 Abort successful");
        } else if (!strcmp(line, "QUIT")) {
            reply(s, "221 Bye");
            s->dead = true;
        } else if (!strcmp(line, "NOOP") || !strcmp(line, "STAT")) {
            reply(s, "200 Transfer in progress");
        } else {
            reply(s, "503 Transfer in progress");
        }
        return;
    }

    // --- allowed before login
    if (!strcmp(line, "USER")) {
        if (!g_cfg.user[0]) {
            s->authed = true;
            reply(s, "230 Logged in");
        } else {
            s->authed = false;
            s->userOk = !strcmp(arg, g_cfg.user);
            reply(s, "331 Password required");
        }
        return;
    }
    if (!strcmp(line, "PASS")) {
        if (!g_cfg.user[0] || (s->userOk && !strcmp(arg, g_cfg.pass))) {
            s->authed = true;
            reply(s, "230 Logged in");
        } else {
            s->authed = false;
            reply(s, "530 Login incorrect");
        }
        return;
    }
    if (!strcmp(line, "QUIT")) {
        reply(s, "221 Bye");
        s->dead = true;
        return;
    }
    if (!strcmp(line, "NOOP")) { reply(s, "200 OK"); return; }
    if (!strcmp(line, "SYST")) { reply(s, "215 UNIX Type: L8"); return; }
    if (!strcmp(line, "FEAT")) {
        reply(s, "211-Features\r\n PASV\r\n EPSV\r\n UTF8\r\n SIZE\r\n REST STREAM\r\n MLST type*;size*;\r\n211 End");
        return;
    }
    if (!strcmp(line, "OPTS")) { reply(s, "200 OK"); return; }
    if (!strcmp(line, "AUTH")) { reply(s, "502 TLS not supported"); return; }

    if (!s->authed) {
        reply(s, "530 Please log in");
        return;
    }

    // --- logged in
    bool keepRename = false;

    if (!strcmp(line, "PWD") || !strcmp(line, "XPWD")) {
        reply(s, "257 \"%s\" is the current directory", s->cwd);
    } else if (!strcmp(line, "CWD") || !strcmp(line, "XCWD")) {
        if (resolvePath(s, arg, path) && isDir(path)) {
            strcpy(s->cwd, path);
            reply(s, "250 OK");
        } else {
            reply(s, "550 No such directory");
        }
    } else if (!strcmp(line, "CDUP") || !strcmp(line, "XCUP")) {
        if (resolvePath(s, "..", path)) strcpy(s->cwd, path);
        reply(s, "250 OK");
    } else if (!strcmp(line, "TYPE")) {
        reply(s, "200 Type set");   // always binary
    } else if (!strcmp(line, "MODE")) {
        reply(s, (*arg == 'S' || *arg == 's') ? "200 OK" : "504 Only stream mode is supported");
    } else if (!strcmp(line, "STRU")) {
        reply(s, (*arg == 'F' || *arg == 'f') ? "200 OK" : "504 Only file structure is supported");
    } else if (!strcmp(line, "ALLO")) {
        reply(s, "202 Not needed");
    } else if (!strcmp(line, "STAT")) {
        reply(s, "211 bgftpd");
    } else if (!strcmp(line, "ABOR")) {
        endXfer(s, "226 Nothing to abort");
    } else if (!strcmp(line, "PASV")) {
        cmdPasv(s, false);
    } else if (!strcmp(line, "EPSV")) {
        cmdPasv(s, true);
    } else if (!strcmp(line, "PORT")) {
        cmdPort(s, arg);
    } else if (!strcmp(line, "REST")) {
        s->rest = strtoull(arg, NULL, 10);
        reply(s, "350 Restarting at %llu", (unsigned long long)s->rest);
        return;   // keep `rest` for the next command
    } else if (!strcmp(line, "LIST")) {
        cmdList(s, arg, X_LIST);
    } else if (!strcmp(line, "NLST")) {
        cmdList(s, arg, X_NLST);
    } else if (!strcmp(line, "MLSD")) {
        cmdList(s, arg, X_MLSD);
    } else if (!strcmp(line, "MLST")) {
        cmdMlst(s, arg);
    } else if (!strcmp(line, "RETR")) {
        cmdRetr(s, arg);
    } else if (!strcmp(line, "STOR")) {
        cmdStor(s, arg, false);
    } else if (!strcmp(line, "APPE")) {
        cmdStor(s, arg, true);
    } else if (!strcmp(line, "SIZE")) {
        u64 size;
        if (resolvePath(s, arg, path) && fileSize(path, &size)) reply(s, "213 %llu", (unsigned long long)size);
        else reply(s, "550 No such file");
    } else if (!strcmp(line, "DELE")) {
        if (*arg && resolvePath(s, arg, path) && R_SUCCEEDED(FSUSER_DeleteFile(sd, mkPath(path, wpath1))))
            reply(s, "250 Deleted");
        else
            reply(s, "550 Delete failed");
    } else if (!strcmp(line, "RMD") || !strcmp(line, "XRMD")) {
        if (*arg && resolvePath(s, arg, path) && strcmp(path, "/") &&
            R_SUCCEEDED(FSUSER_DeleteDirectory(sd, mkPath(path, wpath1))))
            reply(s, "250 Removed");
        else
            reply(s, "550 Remove failed (directory not empty?)");
    } else if (!strcmp(line, "MKD") || !strcmp(line, "XMKD")) {
        if (*arg && resolvePath(s, arg, path) &&
            R_SUCCEEDED(FSUSER_CreateDirectory(sd, mkPath(path, wpath1), FS_ATTRIBUTE_DIRECTORY)))
            reply(s, "257 \"%s\" created", path);
        else
            reply(s, "550 Can't create directory");
    } else if (!strcmp(line, "RNFR")) {
        u64 size;
        if (*arg && resolvePath(s, arg, s->renameFrom) && strcmp(s->renameFrom, "/") &&
            (isDir(s->renameFrom) || fileSize(s->renameFrom, &size))) {
            s->haveRename = true;
            keepRename = true;
            reply(s, "350 Ready for RNTO");
        } else {
            reply(s, "550 No such file or directory");
        }
    } else if (!strcmp(line, "RNTO")) {
        cmdRename(s, arg);
    } else {
        reply(s, "502 Command not implemented");
    }

    if (!keepRename) s->haveRename = false;
    // REST only applies to the command right after it. Transfers that are now
    // running have already consumed it.
    if (s->xs == XS_IDLE) s->rest = 0;
}

// Reads whatever is pending on the control socket and runs complete lines.
static bool stepControl(Session *s)
{
    ssize_t n = recv(s->ctrl, s->cmd + s->cmdLen, CMD_BUF_SIZE - 1 - s->cmdLen, 0);
    if (n == 0) {
        s->dead = true;
        return false;
    }
    if (n < 0) {
        if (!wouldBlock()) s->dead = true;
        return false;
    }

    s->cmdLen += n;
    s->lastActive = nowMs();

    u32 start = 0;
    for (u32 i = 0; i < s->cmdLen && !s->dead; i++) {
        if (s->cmd[i] != '\n') continue;
        u32 end = i;
        if (end > start && s->cmd[end - 1] == '\r') end--;
        s->cmd[end] = 0;
        handleCommand(s, s->cmd + start);
        start = i + 1;
    }

    if (start > 0) {
        memmove(s->cmd, s->cmd + start, s->cmdLen - start);
        s->cmdLen -= start;
    } else if (s->cmdLen >= CMD_BUF_SIZE - 1) {
        s->cmdLen = 0;   // over-long line: discard it
        reply(s, "500 Line too long");
    }
    return true;
}

static void acceptClient(void)
{
    int fd = accept(listenFd, NULL, NULL);
    if (fd < 0) return;

    Session *s = NULL;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!sessions[i].used) {
            s = &sessions[i];
            break;
        }
    }
    if (!s) {
        static const char busy[] = "421 Too many connections\r\n";
        send(fd, busy, sizeof(busy) - 1, 0);
        close(fd);
        return;
    }

    setNonBlocking(fd);
    // Everything up to the transfer buffer is plain state; no need to clear 32K.
    memset(s, 0, offsetof(Session, buf));
    s->used = true;
    s->ctrl = fd;
    s->pasv = -1;
    s->data = -1;
    s->cwd[0] = '/';
    s->lastActive = nowMs();
    reply(s, "220 bgftpd ready");
}

// ---------------------------------------------------------------------------
// public API

bool ftpStart(FS_Archive sdmc)
{
    sd = sdmc;
    memset(sessions, 0, sizeof(sessions));

    listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) return false;

    int yes = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(g_cfg.port);

    if (bind(listenFd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listenFd, MAX_SESSIONS) != 0) {
        closeFd(&listenFd);
        return false;
    }
    setNonBlocking(listenFd);
    return true;
}

void ftpStop(void)
{
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].used) closeSession(&sessions[i]);
    closeFd(&listenFd);
}

bool ftpHasClients(void)
{
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].used) return true;
    return false;
}

bool ftpPoll(void)
{
    if (listenFd < 0) return false;

    bool busy = false;
    u64 now = nowMs();

    acceptClient();

    for (int i = 0; i < MAX_SESSIONS; i++) {
        Session *s = &sessions[i];
        if (!s->used) continue;

        if (!s->dead) busy |= stepControl(s);
        if (!s->dead && s->xs != XS_IDLE) busy |= stepXfer(s);
        if (!s->dead && s->xs == XS_IDLE && now > s->lastActive + IDLE_TIMEOUT_MS) {
            reply(s, "421 Idle timeout");
            s->dead = true;
        }
        if (s->dead) closeSession(s);
    }
    return busy;
}

bool ftpTransferring(void)
{
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].used && sessions[i].xs != XS_IDLE) return true;
    return false;
}
