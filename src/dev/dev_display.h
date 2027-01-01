/* SPDX-License-Identifier: GPL-3.0-or-later */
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
#ifndef VSLOP_DEV_DEV_DISPLAY_H
#define VSLOP_DEV_DEV_DISPLAY_H
#include "core/base.h"

#define TEXT_COLS   80
#define TEXT_ROWS   25
#define TEXT_CELL_W 9
#define TEXT_CELL_H 16
#define TEXT_FB_W   (TEXT_COLS * TEXT_CELL_W)    /* 720 */
#define TEXT_FB_H   (TEXT_ROWS * TEXT_CELL_H)    /* 400 */

/* The largest picture the host side draws (review R3-8): a virtio-gpu
 * scanout may be 16384x16384 (1 GB as host pixels, on top of the guest's
 * resource); the windows, -screenshot and the control port's `screen` get
 * at most its top-left 8192x8192 (256 MB). The std-VGA stays below it
 * (its 16 MB framebuffer). */
#define DISPLAY_MAX_W 8192
#define DISPLAY_MAX_H 8192
enum { DISPLAY_TEXT, DISPLAY_13H, DISPLAY_FB };
/* Monitors (-monitors N, dev_virtio_gpu.h): head 0 is monitor 1, the
 * screen above (the VGA's until a driver runs); heads 1.. are the virtio
 * GPU's other scanouts, which show a picture only while the guest drives
 * them. size()/render() are head 0's. */
#define DISPLAY_HEADS 4
struct display_ext_state {
    int (*size)(int *w, int *h);
    void (*render)(uint32_t *out, int w, int h);
    int (*heads)(void);                                   /* scanouts the guest has (1..DISPLAY_HEADS) */
    int (*head_size)(int head, int *w, int *h);           /* as size(), for any head */
    void (*head_render)(int head, uint32_t *out, int w, int h);
    /* where head's picture sits in the guest's desktop as vslop lays it
     * out (side by side, left to right, tops aligned), and that desktop's
     * size: 1, or 0 when no head shows a scanout */
    int (*layout)(int head, int *x, int *y, int *tw, int *th);
};
extern struct display_ext_state display_ext;
void display_mark_dirty(int x, int y, int w, int h);   /* head 0 */
unsigned display_frame(void);
int display_take_dirty(int r[4]);
void display_mark_dirty_head(int head, int x, int y, int w, int h);
unsigned display_frame_head(int head);
int display_take_dirty_head(int head, int r[4]);
int display_heads(void);
int display_head_size(int head, int *w, int *h);
void display_head_render(int head, uint32_t *out, int w, int h, uint32_t ms);
uint32_t *display_head_capture(int head, int *w, int *h);
void display_head_tablet(int head, int px, int py, int w, int h, int *tx, int *ty);
void text_fb_render(uint32_t *out, uint32_t ms);
int display_size(int *w, int *h);
void display_render(uint32_t *out, int w, int h, uint32_t ms);
void display_view(int cw, int ch, int w, int h, int r[4]);
void display_view_tablet(const int r[4], int x, int y, int *tx, int *ty);
int display_view_pixel(const int r[4], int w, int h, int x, int y, int *px, int *py);
/* A window showing head `head`: its client area on the host's screen
 * (x, y, cw x ch) and the size of head's picture (w x h). For
 * display_drag_pick(). */
typedef struct DisplayWin { int head, x, y, cw, ch, w, h; } DisplayWin;
int display_drag_pick(const DisplayWin *win, int n, int cur, int hit, int sx, int sy, int *px, int *py, int *in);
uint32_t *vga_capture(int *w, int *h);
int vga_screenshot(const char *path);

#endif /* VSLOP_DEV_DEV_DISPLAY_H */
