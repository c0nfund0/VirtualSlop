/* SPDX-License-Identifier: GPL-2.0-or-later */
/* i8042.c - see i8042.h. */
#include "dev/i8042.h"
#include "dev/pic_pit.h"
#include "dev/dev_xhci.h"

KbdByte i8042_q[16];                  /* replies to commands, ahead of keys */
int i8042_qn;
KbdByte i8042_out;                    /* the output buffer */
int i8042_obf, i8042_last_cmd, i8042_pending, i8042_dev_arg;
uint8_t i8042_cmdbyte, i8042_outport;
uint16_t kbd_last_key;                /* key word of the make code the guest last read */
int kbd_last_valid;
int kbd_e0_pending;                   /* last scan code int09() saw was E0 (extended prefix) */

KbdByte kq[128];                      /* keys from the host; any thread */
unsigned kq_r, kq_w;

void i8042_irq(void)
{
    pic_set_irq(1, i8042_obf && !i8042_out.aux && (i8042_cmdbyte & 1));
    pic_set_irq(12, i8042_obf && i8042_out.aux && (i8042_cmdbyte & 2));
}
void i8042_reply(uint8_t b, int aux)
{
    if (i8042_qn < 16) { KbdByte k = { b, (uint8_t)aux, 0, 0 }; i8042_q[i8042_qn++] = k; }
}
/* Move the next waiting byte into the output buffer. vCPU thread only. */
void i8042_fill(void)
{
    if (i8042_obf) return;
    if (i8042_qn) {
        i8042_out = i8042_q[0];
        memmove(i8042_q, i8042_q + 1, (size_t)(--i8042_qn) * sizeof *i8042_q);
    } else {
        if (i8042_cmdbyte & 0x10) return;    /* keyboard disabled */
        LOCK();
        int have = kq_r != kq_w;
        if (have) i8042_out = kq[kq_r++ % 128];
        UNLOCK();
        if (!have) return;
    }
    i8042_obf = 1;
    i8042_irq();
}

/* Host -> guest keyboard. Any thread. */
/* The modifier a key word implies: a guest that decodes scan codes itself
 * (Linux) must see Shift held for 'A' or '|', and Ctrl for Ctrl+C. Returns
 * the modifier's make code, or 0. */
uint8_t kbd_modifier(uint16_t key)
{
    uint8_t sc = H8(key), c = L8(key);
    if (!sc) return 0;
    if (c >= 'A' && c <= 'Z') return 0x2A;                       /* left Shift */
    if (c && strchr("!@#$%^&*()_+{}:\"~|<>?", c)) return 0x2A;
    if (c >= 1 && c <= 26 && sc != 0x0E && sc != 0x0F && sc != 0x1C) return 0x1D;  /* Ctrl, not BS/Tab/Enter */
    return 0;
}

/* A character as a BIOS key word (scan code << 8 | ASCII), US layout: what
 * -keys and paste-by-typing send. */
uint16_t key_from_char(uint8_t c)
{
    if (c == '\n') c = '\r';
    if (c == 0x7F) c = 8;
    if (c != 1)
        for (int sc = 1; sc < (int)sizeof SC_PLAIN - 1; sc++)
            if ((uint8_t)SC_PLAIN[sc] == c || (uint8_t)SC_SHIFT[sc] == c) return (uint16_t)((sc << 8) | c);
    if (c >= 1 && c <= 26)  /* Ctrl+letter: that letter's scan code, control character as ASCII */
        for (int sc = 1; sc < (int)sizeof SC_PLAIN - 1; sc++)
            if (SC_PLAIN[sc] == (char)('a' + c - 1)) return (uint16_t)((sc << 8) | c);
    return c;  /* no scan code known; ASCII alone still works for most software */
}

void kbd_push(uint16_t key)
{
    if (usb_kbd_take(key)) return;           /* the guest is reading the USB keyboard */
    uint8_t sc = H8(key), mod = kbd_modifier(key);
    LOCK();
    if (kq_w - kq_r <= 124) {
        KbdByte mk = { sc, 0, 1, key }, br = { (uint8_t)(sc | 0x80), 0, 0, 0 };
        KbdByte mm = { mod, 0, 0, 0 }, mb = { (uint8_t)(mod | 0x80), 0, 0, 0 };
        if (mod) kq[kq_w++ % 128] = mm;
        kq[kq_w++ % 128] = mk;
        if (sc) kq[kq_w++ % 128] = br;
        if (mod) kq[kq_w++ % 128] = mb;
    }
    UNLOCK();
    kick();
}

/* Host -> guest keyboard, one real key event: the make or break scan code
 * (set 1, E0 prefix for extended keys) exactly as the host keyboard sent it,
 * with `key` - the BIOS key word, 0 for none - riding on a make code for
 * INT 09h. Modifiers come as their own events, so a guest that decodes scan
 * codes (Windows, Linux) sees Shift+F10 or Ctrl+Alt+Del as typed. Any thread. */
void kbd_raw(uint8_t sc, int ext, int down, uint16_t key)
{
    LOCK();
    if (kq_w - kq_r <= 125) {
        if (ext) { KbdByte e = { 0xE0, 0, 0, 0 }; kq[kq_w++ % 128] = e; }
        KbdByte b = { (uint8_t)(down ? sc & 0x7F : sc | 0x80), 0, (uint8_t)(down && key), down ? key : 0 };
        kq[kq_w++ % 128] = b;
    }
    UNLOCK();
    kick();
}
