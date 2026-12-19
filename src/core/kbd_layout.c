/* SPDX-License-Identifier: GPL-2.0-or-later */
/* kbd_layout.c - see kbd_layout.h. */
#include "core/kbd_layout.h"
#include "core/bus.h"
#include "dev/i8042.h"
#include "dev/usb_hid.h"
#include "dev/dev_xhci.h"
#include "core/input.h"
/* ------------------------------------------ typing text for a layout
 * -kbd LAYOUT: the keyboard layout the guest is set to, so that text typed
 * into it (the window's Right Ctrl+V, the control port's "keys") comes out as written.
 * fi (the default since 2026-12-19: Finnish and Swedish, as Windows and
 * Linux lay them out) or us (the BIOS key words above, unchanged). A character is a key - its
 * set 1 make code, i.e. its place on a PC keyboard - with Shift and/or
 * AltGr held, and for a dead key a Space after it. */
int g_kbd_fi = 1;
#define KT_SHIFT 1
#define KT_ALTGR 2
#define KT_DEAD  4
typedef struct { uint16_t ch; uint8_t sc, how; } KbdType;
static const KbdType KBD_FI[] = {
    { 0xA7, 0x29, 0 }, { 0xBD, 0x29, KT_SHIFT },                                  /* section, half */
    { '!', 0x02, KT_SHIFT }, { '"', 0x03, KT_SHIFT }, { '#', 0x04, KT_SHIFT }, { 0xA4, 0x05, KT_SHIFT },
    { '%', 0x06, KT_SHIFT }, { '&', 0x07, KT_SHIFT }, { '/', 0x08, KT_SHIFT }, { '(', 0x09, KT_SHIFT },
    { ')', 0x0A, KT_SHIFT }, { '=', 0x0B, KT_SHIFT },
    { '@', 0x03, KT_ALTGR }, { 0xA3, 0x04, KT_ALTGR }, { '$', 0x05, KT_ALTGR }, { '{', 0x08, KT_ALTGR },
    { '[', 0x09, KT_ALTGR }, { ']', 0x0A, KT_ALTGR }, { '}', 0x0B, KT_ALTGR },
    { '+', 0x0C, 0 }, { '?', 0x0C, KT_SHIFT }, { '\\', 0x0C, KT_ALTGR },
    { 0xB4, 0x0D, KT_DEAD }, { '`', 0x0D, KT_SHIFT | KT_DEAD },                   /* acute, grave */
    { 0xE5, 0x1A, 0 }, { 0xC5, 0x1A, KT_SHIFT },                                  /* a ring */
    { 0xA8, 0x1B, KT_DEAD }, { '^', 0x1B, KT_SHIFT | KT_DEAD }, { '~', 0x1B, KT_ALTGR | KT_DEAD },
    { 0xF6, 0x27, 0 }, { 0xD6, 0x27, KT_SHIFT }, { 0xE4, 0x28, 0 }, { 0xC4, 0x28, KT_SHIFT },   /* o, a umlaut */
    { '\'', 0x2B, 0 }, { '*', 0x2B, KT_SHIFT },
    { '<', 0x56, 0 }, { '>', 0x56, KT_SHIFT }, { '|', 0x56, KT_ALTGR },
    { ',', 0x33, 0 }, { ';', 0x33, KT_SHIFT }, { '.', 0x34, 0 }, { ':', 0x34, KT_SHIFT },
    { '-', 0x35, 0 }, { '_', 0x35, KT_SHIFT },
    { 0x20AC, 0x12, KT_ALTGR }, { 0xB5, 0x32, KT_ALTGR },                         /* euro, micro */
};
/* The key for a character in the -kbd layout. 1 = it can be typed. */
static int kbd_type_find(uint32_t ch, uint8_t *sc, uint8_t *how)
{
    if (!g_kbd_fi || ch == '\n' || ch == '\r' || ch == 27 || ch == '\t' || ch == ' ' || ch == 8 || (ch >= '0' && ch <= '9') ||
        (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
        if (ch >= 0x80) return 0;
        uint16_t k = key_from_char((uint8_t)ch);
        *sc = H8(k);
        *how = kbd_modifier(k) == 0x2A ? KT_SHIFT : 0;
        return *sc != 0;
    }
    for (size_t i = 0; i < sizeof KBD_FI / sizeof KBD_FI[0]; i++)
        if (KBD_FI[i].ch == ch) { *sc = KBD_FI[i].sc; *how = KBD_FI[i].how; return 1; }
    return 0;
}
int kbd_can_type(uint32_t ch) { uint8_t s, h; return kbd_type_find(ch, &s, &h); }
int kbd_char_scan(uint32_t ch, uint8_t *sc) { uint8_t h; return kbd_type_find(ch, sc, &h); }

int g_usb; /* usb_hid.h */
static void kbd_type_ev(int usb, uint8_t sc, int ext, int down, uint16_t key)
{
    if (usb) input_kbd_scan(sc, ext, down);
    else kbd_raw(sc, ext, down, key);
}
/* Type one character, as the -kbd layout needs it. 1 = typed. Any thread. */
int kbd_type_char(uint32_t ch)
{
    uint8_t sc, how;
    if (!kbd_type_find(ch, &sc, &how)) return 0;
    if (!g_kbd_fi) { kbd_push(key_from_char((uint8_t)ch)); return 1; }   /* us: as before */
    uint16_t key = ch < 0x80 ? key_from_char((uint8_t)ch) : 0;       /* for the BIOS: ASCII only */
    int usb = input_kbd_active();   /* virtio or USB keyboard */
    if (how & KT_SHIFT) kbd_type_ev(usb, 0x2A, 0, 1, 0);
    if (how & KT_ALTGR) kbd_type_ev(usb, 0x38, 1, 1, 0);             /* right Alt */
    kbd_type_ev(usb, sc, 0, 1, key);
    kbd_type_ev(usb, sc, 0, 0, 0);
    if (how & KT_ALTGR) kbd_type_ev(usb, 0x38, 1, 0, 0);
    if (how & KT_SHIFT) kbd_type_ev(usb, 0x2A, 0, 0, 0);
    if (how & KT_DEAD) { kbd_type_ev(usb, 0x39, 0, 1, 0x3920); kbd_type_ev(usb, 0x39, 0, 0, 0); }
    return 1;
}
/* One character from UTF-8: its length (1 for a bad byte, which gives
 * U+FFFD). n >= 1. */
size_t utf8_next(const uint8_t *s, size_t n, uint32_t *cp)
{
    uint8_t b = s[0];
    size_t len = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
    if (len == 1) { *cp = b; return 1; }
    if (!len || len > n) { *cp = 0xFFFD; return 1; }
    uint32_t v = b & (0x7F >> len);
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        v = v << 6 | (s[i] & 0x3F);
    }
    static const uint32_t min[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    *cp = v < min[len] || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF) ? 0xFFFD : v;
    return len;
}
int kbd_backlog(void)
{
    LOCK();
    int n = (int)(kq_w - kq_r);
    UNLOCK();
    return n + 3 * input_kbd_pending();
}

uint32_t i8042_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x60) {
        /* Reading empties the buffer; reading again returns the same byte,
         * as on real hardware (a hooked INT 09h often reads, then chains). */
        if (i8042_obf) {
            i8042_obf = 0;
            kbd_last_valid = i8042_out.has_key;
            kbd_last_key = i8042_out.key;
            i8042_irq();
            /* More bytes waiting (a key's break code, a modifier): get the
             * vCPU loop to hand over the next one now. On WHP an idle CPU 0
             * can stay halted inside the hypervisor; without this a key's
             * release could arrive late enough for the guest to auto-repeat. */
            if (i8042_qn || kq_r != kq_w) kick();
        }
        return i8042_out.b;
    }
    uint8_t st = 0x14;                         /* bit 4: keyboard not inhibited; bit 2: self-test passed */
    if (i8042_obf) st |= 0x01;
    if (i8042_obf && i8042_out.aux) st |= 0x20;
    if (i8042_last_cmd) st |= 0x08;
    return st;
}
/* A byte the guest wrote to port 60h for the keyboard or the mouse. */
static void i8042_device(uint8_t v, int aux)
{
    if (i8042_dev_arg) { i8042_dev_arg = 0; i8042_reply(0xFA, aux); return; }  /* argument of the last command */
    i8042_reply(0xFA, aux);
    switch (v) {
    case 0xFF:                                  /* reset: self-test passed (+ mouse ID) */
        i8042_reply(0xAA, aux);
        if (aux) i8042_reply(0x00, 1);
        break;
    case 0xF2:                                  /* identify: MF2 keyboard / standard mouse */
        if (aux) i8042_reply(0x00, 1);
        else { i8042_reply(0xAB, 0); i8042_reply(0x41, 0); }   /* 41h: as seen through translation */
        break;
    case 0xE9:                                  /* mouse status: stream mode, 100 samples/s */
        if (aux) { i8042_reply(0x00, 1); i8042_reply(0x02, 1); i8042_reply(0x64, 1); }
        break;
    case 0xEB:                                  /* mouse: read data, nothing moved */
        if (aux) { i8042_reply(0x08, 1); i8042_reply(0x00, 1); i8042_reply(0x00, 1); }
        break;
    case 0xED: case 0xF3: case 0xF0:            /* keyboard LEDs / typematic / scan set: one argument byte */
        if (!aux) i8042_dev_arg = 1;
        break;
    case 0xE8:                                  /* mouse resolution / sample rate: one argument byte */
        if (aux) i8042_dev_arg = 1;
        break;
    default: break;                             /* enable, disable, defaults, scaling: ACK only */
    }
}
static void i8042_out_fn(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    if (port == 0x60) {
        i8042_last_cmd = 0;
        int p = i8042_pending;
        i8042_pending = 0;
        switch (p) {
        case 1: i8042_cmdbyte = val; i8042_irq(); break;                         /* command byte */
        case 2: i8042_outport = val; if (!(val & 1)) ATOM_XCHG(&g_reset, 1); break;  /* output port */
        case 3: i8042_reply(val, 0); break;                                       /* echo as keyboard data */
        case 4: i8042_reply(val, 1); break;                                       /* echo as mouse data */
        case 5: i8042_device(val, 1); break;                                      /* to the mouse */
        default: i8042_device(val, 0); break;                                     /* to the keyboard */
        }
        i8042_fill();
        return;
    }
    i8042_last_cmd = 1;
    switch (val) {
    case 0x20: i8042_reply(i8042_cmdbyte, 0); break;               /* read command byte */
    case 0x60: i8042_pending = 1; break;                            /* write command byte next */
    case 0xA7: i8042_cmdbyte |= 0x20; break;                        /* disable mouse port */
    case 0xA8: i8042_cmdbyte &= (uint8_t)~0x20; break;              /* enable mouse port */
    case 0xA9: i8042_reply(0x00, 0); break;                         /* test mouse port: no error */
    case 0xAA: i8042_reply(0x55, 0); break;                         /* controller self-test: passed */
    case 0xAB: i8042_reply(0x00, 0); break;                         /* test keyboard interface: no error */
    case 0xAD: i8042_cmdbyte |= 0x10; break;                        /* disable keyboard */
    case 0xAE: i8042_cmdbyte &= (uint8_t)~0x10; break;              /* enable keyboard */
    case 0xD0: i8042_reply(i8042_outport, 0); break;                /* read output port */
    case 0xD1: i8042_pending = 2; break;                            /* write output port next */
    case 0xD2: i8042_pending = 3; break;                            /* next data byte comes back as keyboard input */
    case 0xD3: i8042_pending = 4; break;                            /* ... as mouse input */
    case 0xD4: i8042_pending = 5; break;                            /* next data byte goes to the mouse */
    case 0xFE: ATOM_XCHG(&g_reset, 1); break;                       /* pulse the reset line: how a PC OS reboots */
    default: break;
    }
    i8042_fill();
}
void i8042_reset(void)
{
    i8042_qn = 0; i8042_obf = 0; i8042_last_cmd = i8042_pending = i8042_dev_arg = 0;
    memset(&i8042_out, 0, sizeof i8042_out);
    i8042_cmdbyte = 0x45;  /* keyboard interrupt on, system flag, translation on */
    i8042_outport = 0x03;  /* bit 0 = 1: reset line not asserted; bit 1: A20 on */
    kbd_last_valid = 0;
    LOCK(); kq_r = kq_w = 0; UNLOCK();
}
void i8042_register(void)
{
    i8042_reset();
    bus_add_port(0x60, 0x60, i8042_in, i8042_out_fn, NULL);
    bus_add_port(0x64, 0x64, i8042_in, i8042_out_fn, NULL);
}
