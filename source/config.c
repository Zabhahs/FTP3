#include <string.h>
#include <stdlib.h>
#include "config.h"

Config g_cfg = {
    .port = 5000,
    .user = "",
    .pass = "",
    .overlay = true,
    .overlay_x = 4,
    .overlay_y = 24,
    .overlay_scale = 1,
    .power_saving_gate = true,
};

static void copyStr(char *dst, size_t dstSize, const char *src)
{
    size_t n = strlen(src);
    if (n >= dstSize) n = dstSize - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void applyKey(const char *key, const char *val)
{
    if (!strcmp(key, "port")) {
        long p = strtol(val, NULL, 10);
        if (p > 0 && p < 65536) g_cfg.port = (u16)p;
    } else if (!strcmp(key, "user")) {
        copyStr(g_cfg.user, sizeof(g_cfg.user), val);
    } else if (!strcmp(key, "pass")) {
        copyStr(g_cfg.pass, sizeof(g_cfg.pass), val);
    } else if (!strcmp(key, "overlay")) {
        g_cfg.overlay = strtol(val, NULL, 10) != 0;
    } else if (!strcmp(key, "overlay_x")) {
        long v = strtol(val, NULL, 10);
        if (v >= 0 && v < 400) g_cfg.overlay_x = (u16)v;
    } else if (!strcmp(key, "overlay_y")) {
        long v = strtol(val, NULL, 10);
        if (v >= 0 && v < 240) g_cfg.overlay_y = (u16)v;
    } else if (!strcmp(key, "power_saving_gate")) {
        g_cfg.power_saving_gate = strtol(val, NULL, 10) != 0;
    } else if (!strcmp(key, "overlay_scale")) {
        long v = strtol(val, NULL, 10);
        if (v >= 1 && v <= 3) g_cfg.overlay_scale = (u8)v;
    }
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
    return s;
}

void configLoad(FS_Archive sdmc)
{
    static char buf[1024];
    Handle f;
    u32 got = 0;

    if (R_FAILED(FSUSER_OpenFile(&f, sdmc, fsMakePath(PATH_ASCII, CONFIG_PATH), FS_OPEN_READ, 0)))
        return;
    Result rc = FSFILE_Read(f, &got, 0, buf, sizeof(buf) - 1);
    FSFILE_Close(f);
    if (R_FAILED(rc)) return;
    buf[got] = 0;

    char *line = buf;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;

        char *s = trim(line);
        if (*s && *s != '#' && *s != ';' && *s != '[') {
            char *eq = strchr(s, '=');
            if (eq) {
                *eq = 0;
                applyKey(trim(s), trim(eq + 1));
            }
        }
        line = next;
    }
}
