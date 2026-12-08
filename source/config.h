#pragma once
#include <3ds.h>

#define CONFIG_PATH "/3ds/bgftpd/config.ini"

typedef struct {
    u16  port;            // control port
    char user[32];        // empty = anonymous (any login accepted)
    char pass[32];
    bool overlay;         // draw the ftp:// address on the Home Menu top screen
    u16  overlay_x;       // top-left corner of the label, in screen pixels
    u16  overlay_y;
    u8   overlay_scale;   // 1..3
    bool power_saving_gate; // stay off while the console's Power-Saving Mode is on
} Config;

extern Config g_cfg;

// Loads CONFIG_PATH from the SD card (defaults are kept for anything missing).
void configLoad(FS_Archive sdmc);
