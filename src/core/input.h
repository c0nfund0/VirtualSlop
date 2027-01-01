/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * input.h - where host keys and the absolute pointer go: one choice for
 * every source (the Windows and SDL windows, the control port's keys /
 * key / mouse, the -attach pipe, -keys scripts, kbd_push()).
 *
 *   keyboard: the virtio keyboard while the guest's driver runs it
 *             (-virtio-input), else the USB keyboard while the guest reads
 *             it (-usb), else PS/2 (the caller's own path: kbd_raw(),
 *             kbd_push())
 *   pointer:  the virtio tablet, else the USB tablet, as for keys; else the
 *             caller's PS/2 mouse (relative, captured)
 *
 * Positions are 0-32767 on each axis, already mapped through the picture's
 * place in the window (display_view_tablet()). Any thread.
 */
#ifndef VSLOP_CORE_INPUT_H
#define VSLOP_CORE_INPUT_H
#include "core/base.h"

int input_kbd_active(void);        /* keys go to a virtio or USB keyboard now */
void input_kbd_scan(uint8_t sc, int ext, int down);   /* to that keyboard (set 1 scan code) */
/* A key-up the caller sends to PS/2: also to the keyboards it may have gone
 * down on (a key not held there is ignored), so none stays held. */
void input_kbd_release(uint8_t sc, int ext);
void input_kbd_keyword(uint16_t key);   /* a BIOS key word, pressed and released */
int input_kbd_take(uint16_t key);  /* kbd_push(): 1 = a virtio/USB keyboard took it */
int input_kbd_pending(void);       /* events not yet taken by the guest */
const char *input_kbd_where(void); /* "virtio keyboard", "USB keyboard" or "PS/2" (key traces) */
int input_tablet_present(void);    /* a virtio or USB tablet exists (-virtio-input, -usb) */
int input_tablet_active(void);     /* the guest reads one now */
void input_tablet_event(int x, int y, int buttons, int wheel);
/* Movement alone (no button change, no wheel) held back for ms from now
 * (0: no longer); the last position goes to the guest at the end, or with
 * the next button or wheel event, which with soft set also ends the hold.
 * Keys are never held. The virtio GPU does it while a desktop starts (dev_virtio_gpu.h "A desktop's first picture").
 * input_pointer_poll(): the end by time (vgpu_poll()). */
void input_pointer_hold(uint32_t ms, int soft);
void input_pointer_poll(void);
int input_pointer_held(void);      /* movement is held now */

#endif /* VSLOP_CORE_INPUT_H */
