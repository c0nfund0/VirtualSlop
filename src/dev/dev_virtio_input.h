/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_input.h - virtio-input (-virtio-input): a keyboard and an
 * absolute pointer (tablet) for guests with a virtio driver (Linux's
 * virtio_input, built in to most kernels; Windows' vioinput +
 * viohidkmdf from virtio-win, on the guest tools disc). Written from the
 * OASIS virtio 1.2 specification, section 5.8 (input device); no code from
 * other emulators.
 *
 * What the guest sees: two PCI functions on dev_virtio.h's modern
 * transport (BAR0, MSI-X), 1AF4:1052, class 0980h (input, other):
 *   00:10.0  keyboard: EV_KEY (the keys a PC keyboard has, as Linux key
 *            codes), EV_LED (Num, Caps, Scroll Lock), EV_REP (the guest
 *            repeats held keys itself)
 *   00:11.0  tablet: EV_ABS X and Y 0-32767, EV_KEY left/right/middle
 *            button, EV_REL wheel
 *   no device features; queues: 0 events (device -> driver, 8-byte
 *   virtio_input_event per buffer), 1 status (driver -> device: LED
 *   changes, taken and ignored).
 *   configuration: select/subsel written by the driver (the only writable
 *   bytes); size and the 128-byte answer computed at once: ID_NAME,
 *   ID_SERIAL, ID_DEVIDS (BUS_VIRTUAL), PROP_BITS (none), EV_BITS for
 *   EV_SYN/EV_KEY/EV_REL/EV_ABS/EV_LED/EV_REP, ABS_INFO for X and Y.
 *   Anything else answers size 0.
 *
 * ABS_INFO is 0-32767, not the display's size: the driver reads it once,
 * at probe, and the display changes size afterwards. The host maps its
 * pointer through display_view() (scaled picture with bars) to 0-32767
 * exactly as for the USB tablet, so both tablets take the same numbers.
 *
 * Where host input goes (src/core/input.c): to these devices while the
 * guest's driver runs them (DRIVER_OK and event buffers posted since the
 * last reset), else to the USB devices while the guest reads them
 * (-usb), else PS/2. Firmware (OVMF has no virtio-input driver) uses
 * PS/2 or USB until the OS's driver starts.
 *
 * Host input arrives on any thread (window, control port, attach pipe):
 * vin_key()/vin_keyword()/vin_tablet() queue events under LOCK() and
 * kick CPU 0, which hands them to the guest from vin_poll() (or at once
 * when the driver adds buffers). At most VIN_PENDING events wait per
 * device; when the guest stops taking them, newer input is dropped and
 * counted (a key release is never dropped while its press was delivered:
 * room for it is kept).
 *
 * Security (the guest writes the rings, select/subsel and status
 * buffers):
 *  - dev_virtio.h's checks on queues and chains apply;
 *  - select/subsel only choose among fixed answers; the answer is built
 *    in a zeroed buffer of the configuration's size, nothing is read from
 *    the guest for it;
 *  - an event buffer shorter than 8 bytes, or read-only, is given back
 *    empty and the event stays queued; status buffers are given back
 *    unread; per kick at most one queue's worth of buffers is taken.
 * Snapshots: section VIN0 (snap_save_vin()): the transport, the held keys,
 * the tablet's last state and the waiting events of both devices.
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_INPUT_H
#define VSLOP_DEV_DEV_VIRTIO_INPUT_H
#include "core/base.h"
#include "core/snap_fmt.h"

/* PCI device numbers. The keyboard's 10h is NVMe's too (NVME_SLOT, -hd-bus
 * nvme): with NVMe it moves to 19h, a number no other device takes in any
 * configuration (see dev_pci.h's list); without NVMe it stays at 10h, so a
 * machine (and its snapshots, Windows' driver bindings) keeps its layout. */
#define VIN_SLOT_KBD      0x10
#define VIN_SLOT_KBD_NVME 0x19
#define VIN_SLOT_TAB      0x11
#define VIN_PENDING 256u           /* events waiting per device (a power of two) */

extern int g_vinput;               /* -virtio-input: the two devices exist */
void virtio_input_register(void);
void vin_poll(void);               /* from machine_poll(), under LOCK() */

/* ---- host input (any thread) */
int vin_kbd_active(void);          /* the guest's driver runs the keyboard */
int vin_tablet_active(void);       /* ... the tablet */
void vin_key(uint8_t sc, int ext, int down);   /* scan code set 1, ext = after E0h */
void vin_keyword(uint16_t key);    /* a BIOS key word (-keys, kbd_push()): press and release */
void vin_tablet(int x, int y, int buttons, int wheel);   /* 0-32767; bit 0 left, 1 right, 2 middle */
int vin_kbd_pending(void);         /* keyboard events not yet taken by the guest */
uint16_t vin_code_from_sc(uint8_t sc, int ext);   /* Linux key code, 0 = none */
void vin_stat(char *out, size_t n);   /* for the control port's stat */

void snap_save_vin(SnapBuf *out);
int snap_load_vin(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_VIRTIO_INPUT_H */
