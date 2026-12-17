/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_display.h - "pixels out": what the guest's screen shows, as 0x00RRGGBB
 * pixels, the same on every platform. Included by vslop_core.h after
 * dev_vga.h. The windows (vslop.c's Win32 window, the SDL2 window of the
 * Linux build), -screenshot and the control port's "screen" all draw from
 * here, so they show the same picture pixel for pixel.
 *
 *   display_size()    which mode is on screen and its size in pixels
 *   display_render()  draw it
 *   text_fb_render()  the 80x25 text screen alone: 720x400, 9x16 cells
 *   display_frame()   a counter that moves when a device says the picture
 *                     changed, and display_take_dirty() the area: for a
 *                     window that wants to repaint at once (only devices that
 *                     know - the virtio GPU's RESOURCE_FLUSH - report it; for
 *                     the std-VGA, which the guest draws into directly, a
 *                     window still has to repaint on its own clock)
 *
 * Another display device (the virtio GPU, dev_virtio_gpu.h) takes over the
 * screen through display_ext: while its size() says so, its picture is the
 * screen; when it stops (driver reset, reboot), the VGA's is again.
 *
 * Text mode is drawn the way a VGA draws mode 3, from the same state the
 * terminal display uses (disp_cell(), the CRTC):
 *  - the font is an embedded 8x16 bitmap font (font_vga16.h, from u_vga16,
 *    MIT/X11 licence: see that file and tools/make_font.py), not a host font;
 *    cells are 9 pixels wide. The 9th column is background, except for
 *    C0h-DFh (the line-drawing characters), where it repeats the 8th, so
 *    horizontal lines join - VGA's "line graphics enable", which is on unless
 *    the guest clears bit 2 of attribute register 10h.
 *  - colours: attribute colour i goes through the attribute controller's
 *    palette register i (once the guest has written any of those; before
 *    that, i itself: vslop's BIOS keeps the 16 colours at DAC 0-15) and then
 *    the DAC. So INT 10h AX=1010h/1012h and direct DAC writes change them, as
 *    on a VGA.
 *  - bit 7 of the attribute: blink (the character flashes, background
 *    colours 0-7 only), or with blinking turned off, a bright background
 *    (colours 8-15). Blinking is bit 3 of attribute register 10h once the
 *    guest has written that register, else the BIOS's setting (INT 10h
 *    AX=1003h; on at power-on).
 *  - the cursor: at the CRTC's cursor address (registers 0Eh/0Fh, relative
 *    to the display start 0Ch/0Dh) once the guest has programmed it, else
 *    the BIOS's position (BDA 50h); a position off the 80x25 screen, as
 *    programs use to hide it, shows none. Its shape is CRTC registers
 *    0Ah/0Bh once written (start/end scan line, bit 5 of 0Ah = off), else
 *    the BIOS's (BDA 60h; CGA-style shapes below 8 lines are doubled, as the
 *    VGA BIOS does). It is drawn in the cell's foreground colour, as a VGA
 *    does, not inverted.
 *  - blink timing as a VGA at 70 Hz: the cursor changes every 8 frames
 *    (114 ms), blinking characters every 16 (229 ms). display_render()'s
 *    `ms` is any running millisecond clock; 0 = cursor and blinking
 *    characters both shown (screenshots).
 * Not drawn: text modes other than 80x25 (40 columns, 43/50 rows), the
 * underline attribute of monochrome mode 7, fonts the guest loads itself
 * (INT 10h AH=11h), split screen, and 8-pixel-wide cells.
 */
#include "font_vga16.h"

#define TEXT_COLS   80
#define TEXT_ROWS   25
#define TEXT_CELL_W 9
#define TEXT_CELL_H 16
#define TEXT_FB_W   (TEXT_COLS * TEXT_CELL_W)    /* 720 */
#define TEXT_FB_H   (TEXT_ROWS * TEXT_CELL_H)    /* 400 */

enum { DISPLAY_TEXT, DISPLAY_13H, DISPLAY_FB };

/* A display device that can take over the screen (see the top). size():
 * 1 and the picture's size while it shows one, else 0. render(): draw it,
 * w * h as size() gave them; it does its own locking. */
static struct {
    int (*size)(int *w, int *h);
    void (*render)(uint32_t *out, int w, int h);
} display_ext;

/* What changed since a window last asked: a counter and a rectangle.
 * Written by devices under LOCK(); display_frame() may be read anywhere. */
static volatile atom_t display_frames;
static int display_dirty[4], display_dirty_on;   /* x0, y0, x1, y1 (exclusive); under LOCK() */
MAYBE_UNUSED static void display_mark_dirty(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (!display_dirty_on) {
        display_dirty[0] = x; display_dirty[1] = y; display_dirty[2] = x + w; display_dirty[3] = y + h;
        display_dirty_on = 1;
    } else {
        if (x < display_dirty[0]) display_dirty[0] = x;
        if (y < display_dirty[1]) display_dirty[1] = y;
        if (x + w > display_dirty[2]) display_dirty[2] = x + w;
        if (y + h > display_dirty[3]) display_dirty[3] = y + h;
    }
    display_frames++;
}
MAYBE_UNUSED static unsigned display_frame(void) { return (unsigned)display_frames; }
/* The area changed since the last call: 1 and r = x0, y0, x1, y1, or 0 if
 * nothing. Takes LOCK() itself. */
MAYBE_UNUSED static int display_take_dirty(int r[4])
{
    LOCK();
    int on = display_dirty_on;
    if (on) memcpy(r, display_dirty, sizeof display_dirty);
    display_dirty_on = 0;
    UNLOCK();
    return on;
}

/* 6-bit DAC entry as 0x00RRGGBB */
static uint32_t dac_rgb(uint8_t i)
{
    const uint8_t *d = dac[i];
    return (uint32_t)(d[0] << 2 | d[0] >> 4) << 16 | (uint32_t)(d[1] << 2 | d[1] >> 4) << 8 |
           (uint32_t)(d[2] << 2 | d[2] >> 4);
}

/* The 16 text colours now: attribute palette, then DAC. */
static void text_palette(uint32_t pal[16])
{
    for (int i = 0; i < 16; i++)
        pal[i] = dac_rgb((vga.ar_set & 1) ? (uint8_t)(vga.ar[i] & 0x3F) : (uint8_t)i);
}

/* The cursor: 1 and its cell and scan lines (0-15) if one is shown. */
static int text_cursor(int *cell, int *top, int *bottom)
{
    int row, col, cs, ce;
    if (crtc_cursor_set) {
        uint32_t c = ((((uint32_t)crtc[0x0E] << 8) | crtc[0x0F]) - disp_start()) & 0x3FFF;
        if (c >= TEXT_COLS * TEXT_ROWS) return 0;
        row = (int)(c / TEXT_COLS); col = (int)(c % TEXT_COLS);
    } else {
        get_cur(&row, &col);
        if (row >= TEXT_ROWS || col >= TEXT_COLS) return 0;
    }
    if (crtc_shape_set) {
        if (crtc[0x0A] & 0x20) return 0;
        cs = crtc[0x0A] & 0x1F; ce = crtc[0x0B] & 0x1F;
    } else {
        uint16_t shape = rd16(0x460);
        cs = shape >> 8; ce = shape & 0xFF;
        if (cs & 0x20) return 0;   /* the BIOS's "no cursor" (INT 10h AH=01h CH=20h) */
        cs &= 0x1F; ce &= 0x1F;
        if (ce < 8 && cs < 8) { cs *= 2; ce = ce * 2 + 1; }   /* a CGA (8-line) shape */
    }
    if (cs > ce || cs >= TEXT_CELL_H) return 0;
    if (ce >= TEXT_CELL_H) ce = TEXT_CELL_H - 1;
    *cell = row * TEXT_COLS + col; *top = cs; *bottom = ce;
    return 1;
}

/* The 80x25 text screen into out[TEXT_FB_W * TEXT_FB_H]. May run on any
 * thread: it only reads (a guest writing meanwhile can tear a frame, as on
 * real hardware). */
MAYBE_UNUSED static void text_fb_render(uint32_t *out, uint32_t ms)
{
    uint32_t pal[16];
    text_palette(pal);
    int mode_set = vga.ar_set & 2;
    int blink = mode_set ? (vga.ar[0x10] & 8) != 0 : blink_on;
    int lge = mode_set ? (vga.ar[0x10] & 4) != 0 : 1;
    int blink_show = ms == 0 || !((ms / 229) & 1);
    int cur_show = ms == 0 || !((ms / 114) & 1);
    int cur_cell = -1, cur_top = 0, cur_bot = -1;
    if (cur_show && !text_cursor(&cur_cell, &cur_top, &cur_bot)) cur_cell = -1;
    for (int i = 0; i < TEXT_COLS * TEXT_ROWS; i++) {
        uint16_t cell = disp_cell(i);
        uint8_t ch = (uint8_t)cell, at = (uint8_t)(cell >> 8);
        uint32_t fg = pal[at & 15], bg = pal[blink ? (at >> 4) & 7 : at >> 4];
        int hide = blink && (at & 0x80) && !blink_show;
        int wide = lge && ch >= 0xC0 && ch <= 0xDF;
        const unsigned char *g = font_vga16[ch];
        uint32_t *o = out + (size_t)(i / TEXT_COLS) * TEXT_CELL_H * TEXT_FB_W + (size_t)(i % TEXT_COLS) * TEXT_CELL_W;
        for (int y = 0; y < TEXT_CELL_H; y++, o += TEXT_FB_W) {
            unsigned bits = hide ? 0 : g[y];
            if (i == cur_cell && y >= cur_top && y <= cur_bot) bits = 0x1FF;
            else bits = bits << 1 | (wide ? bits & 1 : 0);   /* 9 columns, bit 8 leftmost */
            for (int x = 0; x < TEXT_CELL_W; x++) o[x] = (bits >> (8 - x)) & 1 ? fg : bg;
        }
    }
}

/* Which picture the screen shows, and its size in pixels. */
MAYBE_UNUSED static int display_size(int *w, int *h)
{
    if (display_ext.size && display_ext.size(w, h)) return DISPLAY_FB;
    if (vga_fb_mode(w, h)) return DISPLAY_FB;
    if (vga_mode == 0x13) { *w = 320; *h = 200; return DISPLAY_13H; }
    *w = TEXT_FB_W; *h = TEXT_FB_H;
    return DISPLAY_TEXT;
}

/* Draw it into out (w * h pixels, as display_size() gave them; if the mode
 * changed since, a black picture). ms: see the top of this file. */
MAYBE_UNUSED static void display_render(uint32_t *out, int w, int h, uint32_t ms)
{
    int cw, ch, kind = display_size(&cw, &ch);
    if (cw != w || ch != h) { memset(out, 0, (size_t)w * (size_t)h * 4); return; }
    if (kind == DISPLAY_FB && display_ext.size && display_ext.size(&cw, &ch)) display_ext.render(out, w, h);
    else if (kind == DISPLAY_FB) vga_fb_render(out, w, h);
    else if (kind == DISPLAY_TEXT) text_fb_render(out, ms);
    else {
        const uint8_t *vm = gpa_fixed(0xA0000, 64000);
        for (int i = 0; i < 64000; i++) out[i] = dac_rgb(vm[i]);
    }
}

/* ---- the picture in a window of another size (the windows on both hosts)
 *
 * A window the user resized shows the picture as large as fits with the
 * same shape, centred, black bars on the other two sides (the guest may not
 * follow the new size, or not yet). The pointer maps through the same
 * rectangle, to the tablet's 0..32767 and to the picture's pixels. */

/* r = x, y, width, height of a w x h picture in a cw x ch window. */
MAYBE_UNUSED static void display_view(int cw, int ch, int w, int h, int r[4])
{
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    if (w < 1 || h < 1) { w = cw; h = ch; }
    int vw = cw, vh = ch;
    if ((int64_t)w * ch > (int64_t)h * cw) vh = (int)((int64_t)h * cw / w);   /* wider than the window: bars above and below */
    else vw = (int)((int64_t)w * ch / h);                                    /* taller: bars left and right */
    if (vw < 1) vw = 1;
    if (vh < 1) vh = 1;
    r[0] = (cw - vw) / 2; r[1] = (ch - vh) / 2; r[2] = vw; r[3] = vh;
}

/* A window point (x, y) through view r: the tablet's position, 0..32767 on
 * each axis (the picture's edges are 0 and 32767; outside it clamps). */
MAYBE_UNUSED static void display_view_tablet(const int r[4], int x, int y, int *tx, int *ty)
{
    int64_t dx = (int64_t)x - r[0], dy = (int64_t)y - r[1];
    int64_t sw = r[2] > 1 ? r[2] - 1 : 1, sh = r[3] > 1 ? r[3] - 1 : 1;
    if (dx < 0) dx = 0;
    if (dx > sw) dx = sw;
    if (dy < 0) dy = 0;
    if (dy > sh) dy = sh;
    *tx = (int)(dx * 32767 / sw);
    *ty = (int)(dy * 32767 / sh);
}

/* ... and the picture pixel under it (w x h picture), clamped into the
 * picture; 1 if the point is on the picture, 0 if on a bar or outside. */
MAYBE_UNUSED static int display_view_pixel(const int r[4], int w, int h, int x, int y, int *px, int *py)
{
    if (w < 1 || h < 1) { *px = *py = 0; return 0; }
    int64_t dx = (int64_t)x - r[0], dy = (int64_t)y - r[1];
    int in = dx >= 0 && dy >= 0 && dx < r[2] && dy < r[3];
    int64_t vx = r[2] > 0 ? dx * w / r[2] : 0, vy = r[3] > 0 ? dy * h / r[3] : 0;
    if (vx < 0) vx = 0;
    if (vx > w - 1) vx = w - 1;
    if (vy < 0) vy = 0;
    if (vy > h - 1) vy = h - 1;
    *px = (int)vx; *py = (int)vy;
    return in;
}

/* ---- screenshots (-screenshot FILE, the control port's "screen"), PNG or PPM */

/* The picture on screen: w * h pixels, 0x00RRGGBB, malloc'd; NULL if out of
 * memory. */
MAYBE_UNUSED static uint32_t *vga_capture(int *w, int *h)
{
    display_size(w, h);
    uint32_t *px = (uint32_t *)malloc((size_t)*w * (size_t)*h * 4 + 4);
    if (px) display_render(px, *w, *h, 0);
    return px;
}

/* Returns 1 if a picture was written. */
MAYBE_UNUSED static int vga_screenshot(const char *path)
{
    int w, h;
    uint32_t *px = vga_capture(&w, &h);
    if (!px) return 0;
    size_t pl = strlen(path), n = 0;
    uint8_t *img = img_encode(px, w, h, !(pl >= 4 && !strcmp(path + pl - 4, ".png")), &n);
    free(px);
    if (!img) return 0;
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(img, 1, n, f) == n;
    if (f && fclose(f)) ok = 0;
    free(img);
    if (!ok) fprintf(stderr, "vslop: cannot write %s\n", path);
    return ok;
}
