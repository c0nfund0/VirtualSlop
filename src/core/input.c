/* SPDX-License-Identifier: GPL-2.0-or-later */
/* input.c - see input.h. */
#include "core/input.h"
#include "dev/usb_hid.h"
#include "dev/dev_xhci.h"
#include "dev/dev_virtio_input.h"
#include "core/kbd_layout.h"

int input_kbd_active(void) { return vin_kbd_active() || (g_usb && usb_kbd_active()); }
void input_kbd_scan(uint8_t sc, int ext, int down)
{
    if (vin_kbd_active()) vin_key(sc, ext, down);
    else if (g_usb) usb_kbd_scan(sc, ext, down);
}
void input_kbd_release(uint8_t sc, int ext)
{
    if (g_vinput) vin_key(sc, ext, 0);
    if (g_usb) usb_kbd_scan(sc, ext, 0);
}
void input_kbd_keyword(uint16_t key)
{
    if (vin_kbd_active()) vin_keyword(key);
    else if (g_usb) usb_kbd_keyword(key);
}
int input_kbd_take(uint16_t key)
{
    if (vin_kbd_active()) { vin_keyword(key); return 1; }
    return usb_kbd_take(key);
}
int input_kbd_pending(void) { return (g_vinput ? vin_kbd_pending() : 0) + (g_usb ? usb_kbd_pending() : 0); }
const char *input_kbd_where(void)
{
    return vin_kbd_active() ? "virtio keyboard" : g_usb && usb_kbd_active() ? "USB keyboard" : "PS/2";
}
int input_tablet_present(void) { return g_vinput || g_usb; }
int input_tablet_active(void) { return vin_tablet_active() || (g_usb && usb_tablet_active()); }
void input_tablet_event(int x, int y, int buttons, int wheel)
{
    if (vin_tablet_active()) vin_tablet(x, y, buttons, wheel);
    else if (g_usb) usb_tablet_event(x, y, buttons, wheel);
}
