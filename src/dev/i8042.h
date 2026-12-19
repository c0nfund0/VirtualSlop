/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * i8042.h - i8042 keyboard controller, ports 60h/64h.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_DEV_I8042_H
#define VSLOP_DEV_I8042_H
#include "core/base.h"
#include "core/snap_fmt.h"
/* ------------------------------------------------------- i8042, ports 60h/64h
 * Stage 2 module: the keyboard controller, with a keyboard and a PS/2 mouse
 * behind it. Every byte for the guest - a scan code, a reply to a command -
 * waits in a short queue, moves into the one-byte output buffer when that is
 * free, and raises IRQ1 (keyboard) or IRQ12 (mouse) if the command byte
 * enables it. That is how both DOS and Linux expect to receive keys.
 *
 * Keys come from the platform as BIOS key words (scan code << 8 | ASCII)
 * through kbd_push(). Each becomes a make code and a break code (scan code
 * set 1, which is what a PC controller delivers with translation on). The
 * BIOS's own INT 09h handler (int09() below) puts the key word into the BIOS
 * keyboard buffer when it reads the make code, so a program that takes over
 * INT 09h sees the same scan codes it would on a real PC, and DOS still gets
 * exact characters without the BIOS translating scan codes itself.
 *
 * The keyboard and mouse answer the commands drivers send while probing
 * (reset, identify, set LEDs/rate/scan set, enable/disable) with the replies a
 * real device gives. The mouse reports no movement through this path: DOS
 * gets mouse packets through INT 15h/C2 instead (see the mouse section). The
 * reset line (command FEh, or the output port's bit 0) resets the machine. */
typedef struct { uint8_t b; uint8_t aux; uint8_t has_key; uint16_t key; } KbdByte;
extern KbdByte i8042_q[16];
extern int i8042_qn;
extern KbdByte i8042_out;
extern int i8042_obf, i8042_last_cmd, i8042_pending, i8042_dev_arg;
extern uint8_t i8042_cmdbyte, i8042_outport;
extern uint16_t kbd_last_key;
extern int kbd_last_valid;
extern int kbd_e0_pending;
extern KbdByte kq[128];
extern unsigned kq_r, kq_w;
void i8042_irq(void);
void i8042_reply(uint8_t b, int aux);
void i8042_fill(void);
uint8_t kbd_modifier(uint16_t key);   /* dev_xhci.h */
static const char SC_PLAIN[] = "\1\0331234567890-=\b\tqwertyuiop[]\r\1asdfghjkl;'`\1\\zxcvbnm,./\1*\1 ";
static const char SC_SHIFT[] = "\1\033!@#$%^&*()_+\b\tQWERTYUIOP{}\r\1ASDFGHJKL:\"~\1|ZXCVBNM<>?\1*\1 ";
uint16_t key_from_char(uint8_t c);
void kbd_push(uint16_t key);
void kbd_raw(uint8_t sc, int ext, int down, uint16_t key);

/* snapshot section (src/core/vslop_snap.c) */
void snap_save_kbd(SnapBuf *out);
int snap_load_kbd(SnapRd *r, int apply);

#endif /* VSLOP_DEV_I8042_H */
