/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bios_video.h - BIOS video services (INT 10h) and text/VGA state.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_BIOS_BIOS_VIDEO_H
#define VSLOP_BIOS_BIOS_VIDEO_H
#include "core/base.h"
#include "bios/regs.h"

extern int vga_mode;
extern uint8_t dac[256][3];
extern uint8_t blink_on;
static const uint8_t EGA[16][3] = {
    {0,0,0},{0,0,170},{0,170,0},{0,170,170},{170,0,0},{170,0,170},{170,85,0},{170,170,170},
    {85,85,85},{85,85,255},{85,255,85},{85,255,255},{255,85,85},{255,85,255},{255,255,85},{255,255,255} };
uint16_t *vram(void);
void get_cur(int *row, int *col);
extern uint8_t crtc_idx, crtc[0x19];
extern int crtc_cursor_set;
extern int crtc_shape_set;
uint32_t crtc_in(void *ctx, uint16_t port, int sz);
void crtc_out(void *ctx, uint16_t port, int sz, uint32_t v);
void crtc_reset(void);
void crtc_register(void);
uint32_t disp_start(void);
uint16_t disp_cell(int i);
void disp_cursor(int *row, int *col);
void dac_init(void);
void tty_str(const char *s);
void int10(Regs *r);

#endif /* VSLOP_BIOS_BIOS_VIDEO_H */
