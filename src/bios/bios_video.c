/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bios_video.c - see bios_video.h. */
#include "bios/bios_video.h"
#include "core/guest_mem.h"
#include "core/bus.h"
/* ------------------------------------------------------------------ video */
int vga_mode = 3;
uint8_t dac[256][3];  /* 6-bit */
uint8_t blink_on = 1;

uint16_t *vram(void) { return (uint16_t *)gpa_fixed(0xB8000, 0x8000); }
void get_cur(int *row, int *col) { *col = rd8(0x450); *row = rd8(0x451); }

/* VGA CRT controller, ports 3D4h/3D5h, and input status at 3DAh: only what
 * a text console programs directly - the display start address (an OS
 * scrolls by moving it) and the cursor position. Everything else is stored
 * and read back. The displays draw through disp_cell()/disp_cursor(). */
uint8_t crtc_idx, crtc[0x19];
int crtc_cursor_set;            /* the guest moved the cursor itself, not through INT 10h */
int crtc_shape_set;             /* ... or set its shape (0Ah/0Bh) */
uint32_t crtc_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    static uint8_t flip;
    if (port == 0x3D4) return crtc_idx;
    if (port == 0x3D5) return crtc_idx < sizeof crtc ? crtc[crtc_idx] : 0xFF;
    flip ^= 0x09;                      /* 3DAh: retrace bits toggle, for programs that wait on them */
    return flip;
}
void crtc_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    if (port == 0x3D4) {
        crtc_idx = (uint8_t)v;
        if (sz == 2) crtc_out(ctx, 0x3D5, 1, v >> 8);  /* outw: index and data together */
        return;
    }
    if (port == 0x3D5 && crtc_idx < sizeof crtc) {
        crtc[crtc_idx] = (uint8_t)v;
        if (crtc_idx == 0x0E || crtc_idx == 0x0F) crtc_cursor_set = 1;
        if (crtc_idx == 0x0A || crtc_idx == 0x0B) crtc_shape_set = 1;
    }
}
void crtc_reset(void) { memset(crtc, 0, sizeof crtc); crtc_idx = 0; crtc_cursor_set = crtc_shape_set = 0; }
void crtc_register(void)
{
    crtc_reset();
    bus_add_port(0x3D4, 0x3D5, crtc_in, crtc_out, NULL);
    bus_add_port(0x3DA, 0x3DA, crtc_in, NULL, NULL);
}
uint32_t disp_start(void) { return ((uint32_t)crtc[0x0C] << 8) | crtc[0x0D]; }
/* text cell i (0-1999) of what is on screen now */
uint16_t disp_cell(int i) { return rd16(0xB8000 + ((disp_start() + (uint32_t)i) & 0x3FFF) * 2); }
void disp_cursor(int *row, int *col)
{
    if (!crtc_cursor_set) { get_cur(row, col); return; }
    uint32_t c = ((((uint32_t)crtc[0x0E] << 8) | crtc[0x0F]) - disp_start()) & 0x3FFF;
    *row = (int)(c / 80); *col = (int)(c % 80);
    if (*row > 24) { *row = 24; *col = 79; }
}
static void set_cur(int row, int col) { wr8(0x450, (uint8_t)col); wr8(0x451, (uint8_t)row); }

/* The VGA BIOS's default 256-colour palette (6-bit DAC values): the 16
 * EGA colours, 16 greys, then nine rings of 24 hues - three brightnesses
 * (top 63, 28, 16) times three saturations, each ring built from five
 * levels lo..hi - and 8 blacks. Mode 13h programs that draw with palette
 * indexes without loading a palette expect exactly this (a gray ramp here
 * before 2026-12-17 made them grey). */
void dac_init(void)
{
    static const uint8_t grey[16] = { 0, 5, 8, 11, 14, 17, 20, 24, 28, 32, 36, 40, 45, 50, 56, 63 };
    static const uint8_t lv[9][5] = {
        { 0, 16, 31, 47, 63 }, { 31, 39, 47, 55, 63 }, { 45, 49, 54, 58, 63 },
        { 0, 7, 14, 21, 28 },  { 14, 17, 21, 24, 28 }, { 20, 22, 24, 26, 28 },
        { 0, 4, 8, 12, 16 },   { 8, 10, 12, 14, 16 },  { 11, 12, 13, 15, 16 } };
    /* one ring, as level indexes (0 = lo .. 4 = hi): blue, through magenta,
     * red, yellow, green and cyan, back towards blue */
    static const uint8_t ring[24][3] = {
        {0,0,4},{1,0,4},{2,0,4},{3,0,4},{4,0,4},{4,0,3},{4,0,2},{4,0,1},
        {4,0,0},{4,1,0},{4,2,0},{4,3,0},{4,4,0},{3,4,0},{2,4,0},{1,4,0},
        {0,4,0},{0,4,1},{0,4,2},{0,4,3},{0,4,4},{0,3,4},{0,2,4},{0,1,4} };
    memset(dac, 0, sizeof dac);
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) { dac[i][c] = (uint8_t)(EGA[i][c] >> 2); dac[16 + i][c] = grey[i]; }
    for (int r = 0; r < 9; r++)
        for (int h = 0; h < 24; h++)
            for (int c = 0; c < 3; c++) dac[32 + r * 24 + h][c] = lv[r][ring[h][c]];
}

static void scroll(int up, int n, uint8_t attr, int t, int l, int b, int rt)
{
    uint16_t *v = vram(), blank = (uint16_t)(0x20 | (attr << 8));
    if (b > 24) b = 24;
    if (rt > 79) rt = 79;
    if (t > b || l > rt) return;
    int h = b - t + 1;
    if (n == 0 || n >= h) {
        for (int r = t; r <= b; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
        return;
    }
    if (up) {
        for (int r = t; r <= b - n; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = v[(r + n) * 80 + c];
        for (int r = b - n + 1; r <= b; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
    } else {
        for (int r = b; r >= t + n; r--) for (int c = l; c <= rt; c++) v[r * 80 + c] = v[(r - n) * 80 + c];
        for (int r = t; r < t + n; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
    }
}

static void tty_at(uint8_t ch, uint8_t attr)
{
    int row, col;
    get_cur(&row, &col);
    uint16_t *v = vram();
    switch (ch) {
    case 7: break;
    case 8: if (col) col--; break;
    case 10: row++; break;
    case 13: col = 0; break;
    default: {
        uint8_t at = attr ? attr : (uint8_t)(v[row * 80 + col] >> 8);
        if (!at) at = 7;
        v[row * 80 + col] = (uint16_t)(ch | (at << 8));
        if (++col >= 80) { col = 0; row++; }
    }
    }
    if (row >= 25) { scroll(1, 1, 7, 0, 0, 24, 79); row = 24; }
    set_cur(row, col);
}
static void tty(uint8_t ch) { tty_at(ch, 0); }
void tty_str(const char *s) { while (*s) tty((uint8_t)*s++); }

static void set_mode(int m)
{
    if (m == 0x13) {
        vga_mode = 0x13;
        memset(gpa_fixed(0xA0000, 64000), 0, 64000);
        dac_init();
    } else if (m <= 3 || m == 7) {
        vga_mode = 3;
        uint16_t *v = vram();
        for (int i = 0; i < 2000; i++) v[i] = 0x0720;
        set_cur(0, 0);
        wr16(0x460, 0x0E0F);
    } else return;  /* other graphics modes unsupported */
    wr8(0x449, (uint8_t)m);
}

void int10(Regs *r)
{
    uint8_t ah = H8(r->rax), al = L8(r->rax);
    int row, col;
    uint16_t *v = vram();
    switch (ah) {
    case 0x00: set_mode(al & 0x7F); break;
    case 0x01: wr16(0x460, W16(r->rcx)); break;
    case 0x02: set_cur(H8(r->rdx) < 25 ? H8(r->rdx) : 24, L8(r->rdx) < 80 ? L8(r->rdx) : 79); break;
    case 0x03: get_cur(&row, &col);
        SETW(r->rax, 0); SETW(r->rcx, rd16(0x460)); SETW(r->rdx, (row << 8) | col); break;
    case 0x05: break;
    case 0x06: scroll(1, al, H8(r->rbx), H8(r->rcx), L8(r->rcx), H8(r->rdx), L8(r->rdx)); break;
    case 0x07: scroll(0, al, H8(r->rbx), H8(r->rcx), L8(r->rcx), H8(r->rdx), L8(r->rdx)); break;
    case 0x08: get_cur(&row, &col); SETW(r->rax, v[row * 80 + col]); break;
    case 0x09: case 0x0A: {
        get_cur(&row, &col);
        int pos = row * 80 + col;
        for (int i = 0; i < W16(r->rcx) && pos + i < 2000; i++) {
            uint8_t at = (ah == 0x09) ? L8(r->rbx) : (uint8_t)(v[pos + i] >> 8);
            v[pos + i] = (uint16_t)(al | (at << 8));
        }
        break; }
    case 0x0C: if (vga_mode == 0x13 && W16(r->rcx) < 320 && W16(r->rdx) < 200)
                   wr8(0xA0000 + W16(r->rdx) * 320 + W16(r->rcx), al);
        break;
    case 0x0D: if (vga_mode == 0x13 && W16(r->rcx) < 320 && W16(r->rdx) < 200)
                   SETL(r->rax, rd8(0xA0000 + W16(r->rdx) * 320 + W16(r->rcx)));
        break;
    case 0x0E: tty(al); break;
    case 0x0F: SETL(r->rax, rd8(0x449)); SETH(r->rax, 80); SETH(r->rbx, 0); break;
    case 0x10:
        switch (al) {
        case 0x03: blink_on = (L8(r->rbx) & 1) ? 1 : 0; break;
        case 0x10: { int i = W16(r->rbx) & 255;
            dac[i][0] = H8(r->rdx) & 63; dac[i][1] = H8(r->rcx) & 63; dac[i][2] = L8(r->rcx) & 63; break; }
        case 0x12: { uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdx);
            int s = W16(r->rbx) & 255, n = W16(r->rcx);
            for (int i = 0; i < n && s + i < 256 && chk(a + i * 3, 3); i++)
                for (int c = 0; c < 3; c++) dac[s + i][c] = rd8(a + i * 3 + c) & 63;
            break; }
        case 0x15: { int i = W16(r->rbx) & 255;
            SETH(r->rdx, dac[i][0]); SETH(r->rcx, dac[i][1]); SETL(r->rcx, dac[i][2]); break; }
        case 0x17: { uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdx);
            int s = W16(r->rbx) & 255, n = W16(r->rcx);
            for (int i = 0; i < n && s + i < 256 && chk(a + i * 3, 3); i++)
                for (int c = 0; c < 3; c++) wr8(a + i * 3 + c, dac[s + i][c]);
            break; }
        }
        break;
    case 0x11: if (al == 0x30) { SETW(r->rcx, 16); SETL(r->rdx, 24); } break;
    case 0x12: if (L8(r->rbx) == 0x10) { SETH(r->rbx, 0); SETL(r->rbx, 3); SETW(r->rcx, 0); } break;
    case 0x13: {
        uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rbp);
        int n = W16(r->rcx), r0, c0;
        get_cur(&r0, &c0);
        set_cur(H8(r->rdx) < 25 ? H8(r->rdx) : 24, L8(r->rdx) < 80 ? L8(r->rdx) : 79);
        for (int i = 0; i < n && chk(a, 2); i++) {
            uint8_t ch = rd8(a++), at = L8(r->rbx);
            if (al & 2) at = rd8(a++);
            tty_at(ch, at ? at : 7);
        }
        if (!(al & 1)) set_cur(r0, c0);
        break; }
    case 0x1A: if (al == 0) { SETL(r->rax, 0x1A); SETL(r->rbx, 8); SETH(r->rbx, 0); } break;
    default: break;
    }
}
