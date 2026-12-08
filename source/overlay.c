// Draws a small text label directly into the top screen's framebuffers.
//
// Luma3DS's kernel extension maps all physical memory below 0x30000000 at
// (address | 0x80000000), uncached, in every process. We use that both to read
// the GPU's framebuffer registers and to write pixels, so no gsp session and no
// access to the Home Menu's address space is needed. This is Luma-specific.
//
// The Home Menu redraws its framebuffers every frame, so the label has to be
// re-stamped continuously. To avoid flicker we stamp *both* buffers of the swap
// chain (the one on screen and the one about to be shown).

#include <string.h>
#include "overlay.h"

#define PA_PTR(pa)       ((void *)((u32)(pa) | 0x80000000u))
#define REG32(pa)        (*(volatile u32 *)PA_PTR(pa))

#define GPU_FB_TOP_LEFT_ADDR_1   REG32(0x10400468)
#define GPU_FB_TOP_LEFT_ADDR_2   REG32(0x1040046C)
#define GPU_FB_TOP_FMT           REG32(0x10400470)
#define GPU_FB_TOP_STRIDE        REG32(0x10400490)
#define GPU_FB_TOP_RIGHT_ADDR_1  REG32(0x10400494)
#define GPU_FB_TOP_RIGHT_ADDR_2  REG32(0x10400498)

#define SCREEN_W 400
#define SCREEN_H 240

#define GLYPH_W 5
#define GLYPH_H 7
#define MAX_CHARS 28
#define MAX_SCALE 3
#define PAD 2
#define BMP_W ((MAX_CHARS * (GLYPH_W + 1) + 2 * PAD) * MAX_SCALE)
#define BMP_H ((GLYPH_H + 2 * PAD) * MAX_SCALE)

typedef struct { char c; u8 rows[GLYPH_H]; } Glyph;

static const Glyph glyphs[] = {
    {'0', {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}},
    {'1', {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
    {'2', {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}},
    {'3', {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
    {'4', {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}},
    {'5', {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
    {'6', {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}},
    {'7', {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
    {'8', {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}},
    {'9', {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
    {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
    {':', {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}},
    {'/', {0x01,0x01,0x02,0x04,0x08,0x10,0x10}},
    {'f', {0x06,0x09,0x08,0x1C,0x08,0x08,0x08}},
    {'t', {0x08,0x08,0x1C,0x08,0x08,0x09,0x06}},
    {'p', {0x00,0x00,0x1E,0x11,0x1E,0x10,0x10}},
};

// 1 = white (text), 0 = black (background box). Indexed [x][y] so that drawing
// walks memory in framebuffer order (the framebuffer is stored column by column).
static u8  bmp[BMP_W][BMP_H];
static u32 bmpW, bmpH;        // size actually used
static u32 posX, posY;        // top-left corner on screen
static u32 markX, markY;      // a pixel inside the label that is white
static bool ready;

static const u8 *findGlyph(char c)
{
    for (u32 i = 0; i < sizeof(glyphs) / sizeof(glyphs[0]); i++)
        if (glyphs[i].c == c) return glyphs[i].rows;
    return NULL;
}

void overlaySetText(const char *text, u32 x, u32 y, u32 scale)
{
    ready = false;
    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;

    u32 n = strlen(text);
    if (n == 0) return;
    if (n > MAX_CHARS) n = MAX_CHARS;

    memset(bmp, 0, sizeof(bmp));
    bmpW = (n * (GLYPH_W + 1) + 2 * PAD) * scale;
    bmpH = (GLYPH_H + 2 * PAD) * scale;

    bool haveMark = false;
    for (u32 i = 0; i < n; i++) {
        const u8 *rows = findGlyph(text[i]);
        if (!rows) continue;
        for (u32 gy = 0; gy < GLYPH_H; gy++) {
            for (u32 gx = 0; gx < GLYPH_W; gx++) {
                if (!(rows[gy] & (0x10 >> gx))) continue;
                u32 bx = (PAD + i * (GLYPH_W + 1) + gx) * scale;
                u32 by = (PAD + gy) * scale;
                for (u32 sx = 0; sx < scale; sx++)
                    for (u32 sy = 0; sy < scale; sy++)
                        bmp[bx + sx][by + sy] = 1;
                if (!haveMark) { markX = bx; markY = by; haveMark = true; }
            }
        }
    }
    if (!haveMark) return;

    // Keep the label fully on screen.
    if (bmpW > SCREEN_W || bmpH > SCREEN_H) return;
    if (x + bmpW > SCREEN_W) x = SCREEN_W - bmpW;
    if (y + bmpH > SCREEN_H) y = SCREEN_H - bmpH;
    posX = x;
    posY = y;
    ready = true;
}

static bool paIsValid(u32 pa, u32 size)
{
    // VRAM
    if (pa >= 0x18000000 && pa + size <= 0x18600000) return true;
    // FCRAM (covers both O3DS and N3DS sizes; the bit31 mapping ends at 0x30000000)
    if (pa >= 0x20000000 && pa + size <= 0x30000000) return true;
    return false;
}

// The top framebuffer is 240 pixels wide and 400 tall in memory: screen column x
// is memory row x, and screen row y is at (239 - y) within that row.
static inline u8 *pixelPtr(u8 *fb, u32 stride, u32 bpp, u32 x, u32 y)
{
    return fb + x * stride + (SCREEN_H - 1 - y) * bpp;
}

static inline bool pixelIs(const u8 *p, u32 bpp, u8 v)
{
    for (u32 i = 0; i < bpp; i++)
        if (p[i] != v) return false;
    return true;
}

static void stamp(u32 pa, u32 stride, u32 bpp)
{
    if (pa == 0 || stride < SCREEN_H * bpp || stride > SCREEN_H * 4 + 64) return;
    if (!paIsValid(pa, stride * SCREEN_W)) return;

    u8 *fb = (u8 *)PA_PTR(pa);

    // Already stamped? Check one text pixel (white) and the box corner (black).
    if (pixelIs(pixelPtr(fb, stride, bpp, posX + markX, posY + markY), bpp, 0xFF) &&
        pixelIs(pixelPtr(fb, stride, bpp, posX, posY), bpp, 0x00))
        return;

    // White is all-ones and black all-zeroes in every supported format.
    for (u32 bx = 0; bx < bmpW; bx++) {
        u8 *col = fb + (posX + bx) * stride;
        for (u32 by = 0; by < bmpH; by++) {
            u8 *p = col + (SCREEN_H - 1 - (posY + by)) * bpp;
            u8 v = bmp[bx][by] ? 0xFF : 0x00;
            for (u32 i = 0; i < bpp; i++) p[i] = v;
        }
    }
}

void overlayTick(void)
{
    static const u8 formatSizes[8] = { 4, 3, 2, 2, 2, 0, 0, 0 };

    if (!ready) return;

    u32 fmt = GPU_FB_TOP_FMT;
    u32 bpp = formatSizes[fmt & 7];
    if (bpp == 0) return;
    u32 stride = GPU_FB_TOP_STRIDE;

    // Only handle the plain 400x240 layouts (2D or stereoscopic 3D), not the
    // 800px-wide mode some applications use.
    bool is3d = (fmt & BIT(5)) != 0;
    bool isNormal2d = (fmt & BIT(6)) != 0;
    if (!is3d && !isNormal2d) return;

    u32 l1 = GPU_FB_TOP_LEFT_ADDR_1, l2 = GPU_FB_TOP_LEFT_ADDR_2;
    stamp(l1, stride, bpp);
    if (l2 != l1) stamp(l2, stride, bpp);

    if (is3d) {
        u32 r1 = GPU_FB_TOP_RIGHT_ADDR_1, r2 = GPU_FB_TOP_RIGHT_ADDR_2;
        if (r1 != l1 && r1 != l2) stamp(r1, stride, bpp);
        if (r2 != l1 && r2 != l2 && r2 != r1) stamp(r2, stride, bpp);
    }
}
