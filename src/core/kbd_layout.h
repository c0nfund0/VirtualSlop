/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * kbd_layout.h - typing text for a keyboard layout (-kbd).
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_KBD_LAYOUT_H
#define VSLOP_CORE_KBD_LAYOUT_H
#include "core/base.h"

extern int g_kbd_fi;
int kbd_can_type(uint32_t ch);
/* The key (set 1 make code) that types ch in the -kbd layout, without the
 * Shift/AltGr it may need (VNC's keysyms: the viewer sends those itself). */
int kbd_char_scan(uint32_t ch, uint8_t *sc);
extern int g_usb;
int kbd_type_char(uint32_t ch);
size_t utf8_next(const uint8_t *s, size_t n, uint32_t *cp);

void kick(void);
int kbd_backlog(void);
uint32_t i8042_in(void *ctx, uint16_t port, int sz);
void i8042_reset(void);
void i8042_register(void);

#endif /* VSLOP_CORE_KBD_LAYOUT_H */
