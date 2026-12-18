/* SPDX-License-Identifier: GPL-2.0-or-later */
/* bios_kbd.c - see bios_kbd.h. */
#include "bios/bios_kbd.h"
#include "core/guest_mem.h"
#include "dev/pic_pit.h"
#include "dev/i8042.h"
#include "core/kbd_layout.h"
/* --------------------------------------------------------------- keyboard */
/* The BIOS keyboard buffer in the BDA. Keys reach it through int09() (from
 * the keyboard controller) or INT 16h AH=05h; guests and the in-guest fast
 * path read it directly. vCPU thread. */
static void bda_key_put(uint16_t key)
{
    uint16_t head = rd16(0x41A), tail = rd16(0x41C), next = (uint16_t)(tail + 2);
    if (next >= 0x3E) next = 0x1E;
    if (next != head) { wr16(0x400 + tail, key); wr16(0x41C, next); }
}
/* Scan code set 1 make/break -> the BDA shift state (bench report
 * 2026-12-17 10:50: these bytes were never written at all). 0417h is the
 * classic "either" flags INT 16h AH=02h returns; 0418h adds the left-specific
 * bits AH=12h also returns. An E0 prefix (its own scan code, its own int09()
 * call - kbd_raw() always sends it separately, see kbd_push()/kbd_raw()
 * above) means the Ctrl/Alt that follows is the right-hand key; still folds
 * into 0417h's single "either" bit, since nothing needs the two sides told
 * apart beyond that. Bit assignments are the standard IBM BIOS ones
 * (Ralf Brown's Interrupt List), recalled rather than checked against a
 * reference BIOS - the one part of this fix genuinely worth confirming
 * against real DOS (e.g. DEBUG's "d 40:17") if anything here looks off. */
static void kbd_track_shift(uint8_t sc)
{
    int ext = kbd_e0_pending;
    kbd_e0_pending = (sc == 0xE0);
    if (sc == 0xE0) return;
    int down = !(sc & 0x80);
    uint8_t code = sc & 0x7F;
    uint8_t f1 = rd8(0x417), f2 = rd8(0x418);
    switch (code) {
    case 0x2A: f1 = (uint8_t)(down ? f1 | 0x02 : f1 & ~0x02); break;         /* left shift */
    case 0x36: f1 = (uint8_t)(down ? f1 | 0x01 : f1 & ~0x01); break;         /* right shift */
    case 0x1D:                                                               /* ctrl */
        if (!ext) f2 = (uint8_t)(down ? f2 | 0x01 : f2 & ~0x01);            /* left ctrl bit */
        f1 = (uint8_t)(down ? f1 | 0x04 : f1 & ~0x04);                      /* either ctrl */
        break;
    case 0x38:                                                               /* alt */
        if (!ext) f2 = (uint8_t)(down ? f2 | 0x02 : f2 & ~0x02);            /* left alt bit */
        f1 = (uint8_t)(down ? f1 | 0x08 : f1 & ~0x08);                      /* either alt */
        break;
    case 0x3A: if (down) { f1 ^= 0x40; f2 |= 0x40; } else f2 &= (uint8_t)~0x40; break;  /* caps lock */
    case 0x45: if (down) { f1 ^= 0x20; f2 |= 0x20; } else f2 &= (uint8_t)~0x20; break;  /* num lock */
    case 0x46: if (down) { f1 ^= 0x10; f2 |= 0x10; } else f2 &= (uint8_t)~0x10; break;  /* scroll lock */
    default: return;   /* not a modifier: nothing to update */
    }
    wr8(0x417, f1); wr8(0x418, f2);
}
/* IRQ1: read the scan code like a PC BIOS; a make code that came from
 * kbd_push() carries its key word, which goes into the buffer - overridden
 * here to the Alt/Ctrl/Shift BIOS convention while any of those are held,
 * since the host-computed ASCII (plain 'f' for Alt+F, say) is wrong for
 * those: real DOS programs that check AH/AL or the shift state directly
 * (FreeDOS EDIT among them, bench report 2026-12-17 10:50) need the
 * convention, not the letter. Alt takes priority over Ctrl, which takes
 * priority over Shift, same as real BIOSes.
 * Bench report 2026-12-17 13:09 (code nit): the number row and the top
 * digit-row punctuation (0x02-0x0D: 1234567890-=) use a separate table
 * under Alt instead of plain `scan<<8`, and F1-F10 (0x3B-0x44) use a
 * separate table under each of Shift/Ctrl/Alt - both now handled below. */
void int09(void)
{
    uint8_t sc = (uint8_t)i8042_in(NULL, 0x60, 1);
    kbd_track_shift(sc);
    if (kbd_last_valid) {
        kbd_last_valid = 0;
        uint16_t key = kbd_last_key;
        uint8_t f1 = rd8(0x417), code = sc & 0x7F;
        char c = code < sizeof SC_PLAIN - 1 ? SC_PLAIN[code] : 0;
        if (f1 & 0x08) {                                                    /* Alt */
            if (code >= 0x02 && code <= 0x0D) key = (uint16_t)((0x78 + (code - 0x02)) << 8);
            else if (code >= 0x3B && code <= 0x44) key = (uint16_t)((0x68 + (code - 0x3B)) << 8);
            else key = (uint16_t)(code << 8);                               /* AH=scan, AL=0 */
        } else if (f1 & 0x04) {                                             /* Ctrl */
            if (code >= 0x3B && code <= 0x44) key = (uint16_t)((0x5E + (code - 0x3B)) << 8);
            else if (c >= 'a' && c <= 'z')
                key = (uint16_t)((code << 8) | (uint8_t)(c - 'a' + 1));     /* AL=1-26 */
        } else if ((f1 & 0x03) && code >= 0x3B && code <= 0x44) {           /* Shift */
            key = (uint16_t)((0x54 + (code - 0x3B)) << 8);
        }
        bda_key_put(key);
    }
    pic_eoi(1);
}
/* returns 1 and the key if available; pops if `pop` */
static int kbd_get(uint16_t *key, int pop)
{
    uint16_t head = rd16(0x41A), tail = rd16(0x41C);
    int have = head != tail;
    if (have) {
        *key = rd16(0x400 + head);
        if (pop) { head += 2; if (head >= 0x3E) head = 0x1E; wr16(0x41A, head); }
    }
    return have;
}

int int16(Regs *r)
{
    uint8_t ah = H8(r->rax);
    uint16_t key;
    switch (ah) {
    case 0x00: case 0x10:
        if (kbd_get(&key, 1)) { SETW(r->rax, key); return 0; }
        return 1;  /* block: wait in guest with sti;hlt */
    case 0x01: case 0x11:
        if (kbd_get(&key, 0)) { SETW(r->rax, key); ZF(r, 0); } else ZF(r, 1);
        return 0;
    case 0x02: SETL(r->rax, rd8(0x417)); return 0;
    case 0x12: SETL(r->rax, rd8(0x417)); SETH(r->rax, rd8(0x418)); return 0;
    case 0x05: bda_key_put(W16(r->rcx)); SETL(r->rax, 0); return 0;
    default: return 0;
    }
}
