#pragma once
#include <3ds.h>

// Pre-renders the label (e.g. "ftp://192.168.1.20:5000"). Only the characters
// "ftp:/.0123456789" are supported; anything else renders as a blank.
void overlaySetText(const char *text, u32 x, u32 y, u32 scale);

// Stamps the label onto every top-screen framebuffer that doesn't carry it yet.
// Cheap when nothing changed (a couple of pixel reads per framebuffer).
void overlayTick(void);
