// bgftpd - background FTP server sysmodule for Luma3DS.
//
// The server only runs while ALL of these hold, and is fully torn down
// (sockets closed, soc:U session and its buffer released) otherwise:
//   - the lid is open
//   - Wi-Fi is connected
//   - no application is loaded (i.e. you are on the Home Menu or in an applet)
//   - Power-Saving Mode is off (optional, on by default)

#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "ftp.h"
#include "overlay.h"

#define HEAP_SIZE      0x20000
#define SOC_BUF_ADDR   0x08100000   // inside the heap area, clear of our small heap
#define SOC_BUF_SIZE   0x40000

#define CHECK_INTERVAL_RUNNING_MS  500
#define CHECK_INTERVAL_STOPPED_MS  1000
#define RETRY_AFTER_FAILURE_MS     3000

extern char *fake_heap_start;
extern char *fake_heap_end;

// --- libctru startup overrides: we are not an application ------------------

void __system_allocateHeaps(void)
{
    u32 addr = 0;
    if (R_FAILED(svcControlMemory(&addr, OS_HEAP_AREA_BEGIN, 0, HEAP_SIZE, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    fake_heap_start = (char *)addr;
    fake_heap_end = fake_heap_start + HEAP_SIZE;
}

void __appInit(void)
{
    if (R_FAILED(srvInit())) svcBreak(USERBREAK_PANIC);
    if (R_FAILED(fsInit())) svcBreak(USERBREAK_PANIC);
}

void __appExit(void)
{
    fsExit();
    srvExit();
}

// --- state detection -------------------------------------------------------

static bool isHomeMenu(u32 tidLow)
{
    switch (tidLow) {
        case 0x00008202: // JPN
        case 0x00008F02: // USA
        case 0x00009802: // EUR
        case 0x0000A102: // CHN
        case 0x0000A902: // KOR
        case 0x0000B102: // TWN
            return true;
        default:
            return false;
    }
}

// Looks at every running process. `*noApp` is set when nothing but system
// modules and applets is running; `*menuOnly` when the Home Menu is the only
// applet (so the top screen is very likely the Home Menu's).
// Relies on Luma's svcGetProcessInfo extension (type 0x10001 = title ID).
static void scanProcesses(bool *noApp, bool *menuOnly)
{
    static u32 pids[0x40], lastPids[0x40];
    static s32 lastCount = -1;
    static bool cachedNoApp, cachedMenuOnly;

    s32 count = 0;
    if (R_FAILED(svcGetProcessList(&count, pids, 0x40))) {
        *noApp = *menuOnly = false;
        return;
    }

    if (count != lastCount || memcmp(pids, lastPids, count * sizeof(u32)) != 0) {
        bool app = false, menu = false;
        int applets = 0;

        for (s32 i = 0; i < count; i++) {
            Handle h;
            s64 tid = 0;
            if (R_FAILED(svcOpenProcess(&h, pids[i]))) continue;
            Result rc = svcGetProcessInfo(&tid, h, 0x10001);
            svcCloseHandle(h);
            if (R_FAILED(rc)) continue;

            u32 high = (u32)((u64)tid >> 32);
            u32 low = (u32)tid;
            if (high == 0x00040130 || high == 0) continue;      // system module
            if (high == 0x00040030) {                            // applet
                applets++;
                if (isHomeMenu(low)) menu = true;
                continue;
            }
            app = true;                                          // game, system app, homebrew, ...
        }

        cachedNoApp = !app;
        cachedMenuOnly = !app && menu && applets == 1;
        lastCount = count;
        memcpy(lastPids, pids, count * sizeof(u32));
    }

    *noApp = cachedNoApp;
    *menuOnly = cachedMenuOnly;
}

static bool lidOpen(void)
{
    u8 state = 0;
    return R_SUCCEEDED(PTMU_GetShellState(&state)) && state != 0;
}

// The "Power-Saving Mode" switch in the Home Menu's brightness panel
// (config block 0x00050001, byte 0).
static bool powerSavingOn(void)
{
    u8 blk[2] = {0, 0};
    return R_SUCCEEDED(CFGU_GetConfigInfoBlk2(sizeof(blk), 0x00050001, blk)) && blk[0] != 0;
}

static bool wifiConnected(void)
{
    u32 status = 0;
    return R_SUCCEEDED(ACU_GetWifiStatus(&status)) && status != 0;
}

// --- server lifecycle ------------------------------------------------------

static bool running;
static bool sdOpen;
static FS_Archive sd;

static void freeSocBuffer(void)
{
    u32 tmp;
    svcControlMemory(&tmp, SOC_BUF_ADDR, 0, SOC_BUF_SIZE, MEMOP_FREE, MEMPERM_DONTCARE);
}

// Reads the config without starting anything, so the gates in it apply from boot.
static bool loadConfigOnly(void)
{
    FS_Archive a;
    if (R_FAILED(FSUSER_OpenArchive(&a, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) return false;
    configLoad(a);
    FSUSER_CloseArchive(a);
    return true;
}

static bool serverStart(void)
{
    u32 tmp;

    if (R_FAILED(FSUSER_OpenArchive(&sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
        return false;
    sdOpen = true;
    configLoad(sd);

    if (R_FAILED(svcControlMemory(&tmp, SOC_BUF_ADDR, 0, SOC_BUF_SIZE, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)))
        goto fail_sd;
    if (R_FAILED(socInit((u32 *)SOC_BUF_ADDR, SOC_BUF_SIZE)))
        goto fail_mem;

    u32 ip = (u32)gethostid();
    if (ip == 0 || !ftpStart(sd))
        goto fail_soc;

    if (g_cfg.overlay) {
        char text[40];
        const u8 *b = (const u8 *)&ip;
        snprintf(text, sizeof(text), "ftp://%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], g_cfg.port);
        overlaySetText(text, g_cfg.overlay_x, g_cfg.overlay_y, g_cfg.overlay_scale);
    }

    running = true;
    return true;

fail_soc:
    socExit();
fail_mem:
    freeSocBuffer();
fail_sd:
    FSUSER_CloseArchive(sd);
    sdOpen = false;
    return false;
}

static void serverStop(void)
{
    if (!running) return;
    ftpStop();
    socExit();
    freeSocBuffer();
    if (sdOpen) {
        FSUSER_CloseArchive(sd);
        sdOpen = false;
    }
    running = false;
}

// --- main loop -------------------------------------------------------------

int main(void)
{
    // PM asks us to quit with notification 0x100 (shutdown, reboot, or the
    // Home Menu being unloaded to make room for a big game on Old 3DS).
    Handle notifSem = 0;
    if (R_FAILED(srvEnableNotification(&notifSem))) notifSem = 0;

    // These services are started by NS; they may not be registered yet.
    while (R_FAILED(ptmuInit())) svcSleepThread(500 * 1000 * 1000LL);
    while (R_FAILED(acInit())) svcSleepThread(500 * 1000 * 1000LL);
    while (R_FAILED(cfguInit())) svcSleepThread(500 * 1000 * 1000LL);

    bool want = false, menuOnly = false, configLoaded = false;
    u64 nextCheck = 0, nextPoll = 0;

    for (;;) {
        u64 now = osGetTime();

        if (now >= nextCheck) {
            bool noApp = false;
            menuOnly = false;
            if (!configLoaded) configLoaded = loadConfigOnly();
            want = lidOpen() && wifiConnected() && !(g_cfg.power_saving_gate && powerSavingOn());
            if (want) {
                scanProcesses(&noApp, &menuOnly);
                want = noApp;
            }
            nextCheck = now + (running ? CHECK_INTERVAL_RUNNING_MS : CHECK_INTERVAL_STOPPED_MS);

            if (want && !running) {
                if (!serverStart()) nextCheck = now + RETRY_AFTER_FAILURE_MS;
            } else if (!want && running) {
                serverStop();
            }
        }

        s64 sleepNs;
        if (running) {
            bool busy = false;
            if (now >= nextPoll) {
                busy = ftpPoll();
                // Poll hard during transfers, lazily otherwise.
                nextPoll = now + (ftpTransferring() ? 0 : ftpHasClients() ? 20 : 250);
            }

            bool drawing = g_cfg.overlay && menuOnly;
            if (drawing) overlayTick();

            if (busy)                     sleepNs = 0;
            else if (ftpTransferring())   sleepNs = 2 * 1000 * 1000LL;
            else if (drawing)             sleepNs = 5 * 1000 * 1000LL;
            else if (ftpHasClients())     sleepNs = 20 * 1000 * 1000LL;
            else                          sleepNs = 250 * 1000 * 1000LL;
        } else {
            sleepNs = CHECK_INTERVAL_STOPPED_MS * 1000 * 1000LL;
        }

        // Sleep on the notification semaphore so a quit request wakes us at once.
        if (notifSem) {
            if (svcWaitSynchronization(notifSem, sleepNs) == 0) {
                u32 id = 0;
                if (R_SUCCEEDED(srvReceiveNotification(&id)) && id == 0x100) break;
            }
        } else if (sleepNs > 0) {
            svcSleepThread(sleepNs);
        }
    }

    serverStop();
    cfguExit();
    acExit();
    ptmuExit();
    return 0;
}
