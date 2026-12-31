/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_display.c - see dev_display.h. */
#include "dev/dev_display.h"
#include "core/guest_mem.h"
#include "bios/bios_video.h"
#include "dev/dev_vga.h"
#include "font_vga16.h"

/* A display device that can take over the screen (see the top). size():
 * 1 and the picture's size while it shows one, else 0. render(): draw it,
 * w * h as size() gave them; it does its own locking. */
struct display_ext_state display_ext;

/* What changed since a window last asked, per head: a counter and a
 * rectangle. Written by devices under LOCK(); display_frame_head() may be
 * read anywhere. */
static volatile atom_t display_frames[DISPLAY_HEADS];
static int display_dirty[DISPLAY_HEADS][4], display_dirty_on[DISPLAY_HEADS];   /* x0, y0, x1, y1 (exclusive); under LOCK() */
void display_mark_dirty_head(int head, int x, int y, int w, int h)
{
    if (head < 0 || head >= DISPLAY_HEADS || w <= 0 || h <= 0) return;
    int *d = display_dirty[head];
    if (!display_dirty_on[head]) {
        d[0] = x; d[1] = y; d[2] = x + w; d[3] = y + h;
        display_dirty_on[head] = 1;
    } else {
        if (x < d[0]) d[0] = x;
        if (y < d[1]) d[1] = y;
        if (x + w > d[2]) d[2] = x + w;
        if (y + h > d[3]) d[3] = y + h;
    }
    display_frames[head]++;
}
void display_mark_dirty(int x, int y, int w, int h) { display_mark_dirty_head(0, x, y, w, h); }
unsigned display_frame_head(int head) { return head >= 0 && head < DISPLAY_HEADS ? (unsigned)display_frames[head] : 0; }
unsigned display_frame(void) { return display_frame_head(0); }
/* The area changed since the last call: 1 and r = x0, y0, x1, y1, or 0 if
 * nothing. Takes LOCK() itself. */
int display_take_dirty_head(int head, int r[4])
{
    if (head < 0 || head >= DISPLAY_HEADS) return 0;
    LOCK();
    int on = display_dirty_on[head];
    if (on) memcpy(r, display_dirty[head], sizeof display_dirty[head]);
    display_dirty_on[head] = 0;
    UNLOCK();
    return on;
}
int display_take_dirty(int r[4]) { return display_take_dirty_head(0, r); }

/* 6-bit DAC entry as 0x00RRGGBB (callers hold the lock, review D25) */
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
 * thread: registers under the lock, the cells read without it (a guest
 * writing meanwhile can tear a frame, as on real hardware). */
void text_fb_render(uint32_t *out, uint32_t ms)
{
    uint32_t pal[16];
    int blink_show = ms == 0 || !((ms / 229) & 1);
    int cur_show = ms == 0 || !((ms / 114) & 1);
    int cur_cell = -1, cur_top = 0, cur_bot = -1;
    LOCK();   /* the registers as one set (review D25); the cells below are guest memory */
    text_palette(pal);
    int mode_set = vga.ar_set & 2;
    int blink = mode_set ? (vga.ar[0x10] & 8) != 0 : blink_on;
    int lge = mode_set ? (vga.ar[0x10] & 4) != 0 : 1;
    if (cur_show && !text_cursor(&cur_cell, &cur_top, &cur_bot)) cur_cell = -1;
    uint32_t start = disp_start();
    UNLOCK();
    for (int i = 0; i < TEXT_COLS * TEXT_ROWS; i++) {
        uint16_t cell = rd16(0xB8000 + ((start + (uint32_t)i) & 0x3FFF) * 2);   /* disp_cell(i) */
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
int display_size(int *w, int *h)
{
    if (display_ext.size && display_ext.size(w, h)) return DISPLAY_FB;
    if (vga_fb_mode(w, h)) return DISPLAY_FB;
    LOCK();
    int m13 = vga_mode == 0x13;
    UNLOCK();
    if (m13) { *w = 320; *h = 200; return DISPLAY_13H; }
    *w = TEXT_FB_W; *h = TEXT_FB_H;
    return DISPLAY_TEXT;
}

/* Draw it into out (w * h pixels, as display_size() gave them; if the mode
 * changed since, a black picture). ms: see the top of this file. */
void display_render(uint32_t *out, int w, int h, uint32_t ms)
{
    int cw, ch, kind = display_size(&cw, &ch);
    if (cw != w || ch != h) { memset(out, 0, (size_t)w * (size_t)h * 4); return; }
    if (kind == DISPLAY_FB && display_ext.size && display_ext.size(&cw, &ch)) display_ext.render(out, w, h);
    else if (kind == DISPLAY_FB) vga_fb_render(out, w, h);
    else if (kind == DISPLAY_TEXT) text_fb_render(out, ms);
    else {
        uint32_t pal[256];
        LOCK();
        for (int i = 0; i < 256; i++) pal[i] = dac_rgb((uint8_t)i);
        UNLOCK();
        const uint8_t *vm = gpa_fixed(0xA0000, 64000);
        for (int i = 0; i < 64000; i++) out[i] = pal[vm[i]];
    }
}

/* ---- monitors (heads): head 0 is the screen above; the others only a
 * display device's scanouts (no VGA behind them) */
int display_heads(void)
{
    int n = display_ext.heads ? display_ext.heads() : 1;
    return n < 1 ? 1 : n > DISPLAY_HEADS ? DISPLAY_HEADS : n;
}
/* 1 and the size while head shows a picture (head 0: always, as
 * display_size()); 0 for a head without one now. */
int display_head_size(int head, int *w, int *h)
{
    if (head == 0) { display_size(w, h); return 1; }
    *w = *h = 0;
    if (head < 0 || head >= display_heads() || !display_ext.head_size) return 0;
    return display_ext.head_size(head, w, h);
}
/* Draw head into out (w * h, as display_head_size() gave them; black if
 * that changed since). */
void display_head_render(int head, uint32_t *out, int w, int h, uint32_t ms)
{
    if (head == 0) { display_render(out, w, h, ms); return; }
    int cw, ch;
    if (!display_head_size(head, &cw, &ch) || cw != w || ch != h) { memset(out, 0, (size_t)w * (size_t)h * 4); return; }
    display_ext.head_render(head, out, w, h);
}
/* head's picture, malloc'd (w * h); NULL when it has none, or out of memory. */
uint32_t *display_head_capture(int head, int *w, int *h)
{
    if (head == 0) return vga_capture(w, h);
    if (!display_head_size(head, w, h) || *w < 1 || *h < 1) return NULL;
    uint32_t *px = (uint32_t *)malloc((size_t)*w * (size_t)*h * 4 + 4);
    if (px) display_head_render(head, px, *w, *h, 0);
    return px;
}
/* Pixel (px, py) of head's w x h picture as the absolute pointer's
 * 0..32767: with one head the picture's edges are 0 and 32767; with
 * several, the tablet spans the whole desktop as display_ext.layout() lays
 * it out (the guest maps an absolute pointer onto all its monitors). */
void display_head_tablet(int head, int px, int py, int w, int h, int *tx, int *ty)
{
    int64_t x = px, y = py, sw = w, sh = h;
    int ox, oy, tw, th;
    if (display_heads() > 1 && display_ext.layout && display_ext.layout(head, &ox, &oy, &tw, &th) && tw > 0 && th > 0) {
        x += ox; y += oy; sw = tw; sh = th;
    }
    sw = sw > 1 ? sw - 1 : 1;
    sh = sh > 1 ? sh - 1 : 1;
    if (x < 0) x = 0;
    if (x > sw) x = sw;
    if (y < 0) y = 0;
    if (y > sh) y = sh;
    *tx = (int)(x * 32767 / sw);
    *ty = (int)(y * 32767 / sh);
}

/* ---- the picture in a window of another size (the windows on both hosts)
 *
 * A window the user resized shows the picture as large as fits with the
 * same shape, centred, black bars on the other two sides (the guest may not
 * follow the new size, or not yet). The pointer maps through the same
 * rectangle, to the tablet's 0..32767 and to the picture's pixels. */

/* r = x, y, width, height of a w x h picture in a cw x ch window. */
void display_view(int cw, int ch, int w, int h, int r[4])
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
void display_view_tablet(const int r[4], int x, int y, int *tx, int *ty)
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
int display_view_pixel(const int r[4], int w, int h, int x, int y, int *px, int *py)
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

/* Dragging across monitor windows: a mouse button went down in window
 * win[cur] and is still held, so the host sends every move to that window
 * (mouse capture), wherever the pointer is. Screen point (sx, sy) is over
 * which of the n windows, and which picture pixel of it (*px, *py,
 * clamped into the picture; *in: on the picture, not a bar or outside)?
 * win[hit], the window the host says is on top there (-1: none of these),
 * if the point is in its client area; else win[cur] if it is in that;
 * else the first window it is in; else win[cur], the point clamped to its
 * nearest edge. A window without a client area or picture is never
 * picked, other than as cur. Returns the window's index (-1: cur is not
 * one of them). Pure: the caller maps the pixel into the desktop
 * (display_head_tablet()). */
static int drag_in(const DisplayWin *d, int sx, int sy)
{
    return d->cw > 0 && d->ch > 0 && d->w > 0 && d->h > 0 && (int64_t)sx >= d->x && (int64_t)sy >= d->y &&
           (int64_t)sx < (int64_t)d->x + d->cw && (int64_t)sy < (int64_t)d->y + d->ch;
}
static int drag_rel(int64_t v) { return v < -(1 << 30) ? -(1 << 30) : v > (1 << 30) ? (1 << 30) : (int)v; }
int display_drag_pick(const DisplayWin *win, int n, int cur, int hit, int sx, int sy, int *px, int *py, int *in)
{
    *px = *py = *in = 0;
    if (n < 1 || cur < 0 || cur >= n) return -1;
    int i = cur;
    if (hit >= 0 && hit < n && drag_in(&win[hit], sx, sy)) i = hit;
    else if (!drag_in(&win[cur], sx, sy))
        for (int k = 0; k < n; k++) if (drag_in(&win[k], sx, sy)) { i = k; break; }
    const DisplayWin *d = &win[i];
    int v[4];
    display_view(d->cw, d->ch, d->w, d->h, v);
    *in = display_view_pixel(v, d->w, d->h, drag_rel((int64_t)sx - d->x), drag_rel((int64_t)sy - d->y), px, py);
    return i;
}

/* ---- screenshots (-screenshot FILE, the control port's "screen"), PNG or PPM */

/* The picture on screen: w * h pixels, 0x00RRGGBB, malloc'd; NULL if out of
 * memory. */
uint32_t *vga_capture(int *w, int *h)
{
    display_size(w, h);
    uint32_t *px = (uint32_t *)malloc((size_t)*w * (size_t)*h * 4 + 4);
    if (px) display_render(px, *w, *h, 0);
    return px;
}

/* Returns 1 if a picture was written. */
int vga_screenshot(const char *path)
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
