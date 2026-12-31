/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usb_hid.h - USB devices for the xHCI controller (dev_xhci.h): a HID tablet
 * (absolute pointer) and a HID boot keyboard.
 *
 * Included by vslop_core.h, before dev_xhci.h. A device here knows nothing
 * about the controller: it answers control requests on endpoint 0 and hands
 * out interrupt-IN reports, the way a USB device does on the wire.
 *
 *  - tablet: X and Y 0-32767 (absolute, so the guest's pointer can follow the
 *    host's without capturing it), three buttons and a wheel; a 6-byte report
 *    (buttons, X, Y, wheel) on interrupt endpoint 1 IN. Not a boot device.
 *  - keyboard: boot protocol keyboard (subclass 1, protocol 1), the standard
 *    8-byte report (modifiers, reserved, six key usages) on endpoint 1 IN; the
 *    guest's LED output report is accepted and ignored. Firmware (OVMF's
 *    UsbKbDxe) and every OS drive it.
 *
 * Both are high-speed USB 2.0 devices with one configuration, one interface
 * and one interrupt endpoint. Host input arrives through usb_tablet_*() and
 * usb_kbd_*() (any thread, under LOCK()); each change becomes a report in a
 * short queue, so a press and release between two guest polls are both seen.
 */
#ifndef VSLOP_DEV_USB_HID_H
#define VSLOP_DEV_USB_HID_H
#include "core/base.h"

/* An asynchronous transfer (usb_pass.h: a device on the other end of a
 * USB/IP connection). The xHCI fills the request and hands it to the
 * device's submit(); from then until `done` is set the device owns it,
 * buffer included. The device sets status and actual, then done (with
 * ATOM_XCHG) and calls xhci_async_done() (any thread; the xHCI collects it
 * on the vCPU thread) or, from its own thread with no lock held,
 * xhci_async_run() (collected there and then). */
enum { USB_XS_OK, USB_XS_STALL, USB_XS_ERROR, USB_XS_CANCELLED, USB_XS_GONE };
enum { USB_XT_CONTROL, USB_XT_BULK, USB_XT_INT };
typedef struct UsbXfer {
    int ep, in, type;              /* endpoint number 0-15, direction, USB_XT_* */
    uint8_t setup[8];              /* control: the setup packet */
    uint8_t *buf;                  /* len bytes: OUT data, or room for IN data */
    uint32_t len;
    uint32_t interval;             /* the endpoint context's interval field */
    int status;                    /* USB_XS_*: set by the device */
    uint32_t actual;               /* bytes transferred */
    uint64_t t_ans;                /* host_ns() when the device's answer came (statistics), 0 = unknown */
    volatile atom_t done;
} UsbXfer;

typedef struct UsbDev {
    const char *name;
    uint8_t speed;                 /* xHCI port speed ID: 1 full, 2 low, 3 high */
    uint8_t config;                /* SET_CONFIGURATION value, 0 = unconfigured */
    /* A control request; data has room for wLength bytes (OUT: holds them).
     * Returns the IN byte count (OUT: 0), or -1 to stall. */
    int (*control)(struct UsbDev *d, const uint8_t *setup, uint8_t *data);
    /* An interrupt IN transaction on endpoint `ep`: the report's length, or
     * -1 if there is nothing to send (NAK). */
    int (*int_in)(struct UsbDev *d, int ep, uint8_t *buf, int max);
    void (*reset)(struct UsbDev *d);   /* bus reset */
    /* Asynchronous devices only (NULL for the tablet and keyboard): every
     * transfer goes through submit(), which takes x (1) or refuses it (0:
     * the xHCI completes it with an error). cancel(): the xHCI no longer
     * wants x's result; x still completes (done) before it is reused. */
    int (*submit)(struct UsbDev *d, UsbXfer *x);
    void (*cancel)(struct UsbDev *d, UsbXfer *x);
    /* Isochronous IN streams (asynchronous devices; NULL otherwise). All
     * on the vCPU thread, under the device lock. iso_start(): the guest
     * scheduled IN endpoint ep, pkt bytes per service interval, interval
     * in the URB's units (microframes at high/SuperSpeed, frames at full
     * speed): the device keeps transfers in flight and queues packets
     * (1 = streaming, 0 = refused). iso_take(): the oldest queued packet,
     * at most max bytes, into buf (1, its length in *len; 0 = none yet).
     * iso_stop(): the guest stopped the endpoint; queued packets go. */
    int (*iso_start)(struct UsbDev *d, int ep, uint32_t pkt, uint32_t interval);
    int (*iso_take)(struct UsbDev *d, int ep, uint8_t *buf, uint32_t max, uint32_t *len);
    void (*iso_stop)(struct UsbDev *d, int ep);
} UsbDev;

#define USB_REPQ 32
typedef struct {
    UsbDev u;
    int kind;                      /* 0 tablet, 1 keyboard */
    uint8_t protocol, idle;        /* HID SET_PROTOCOL / SET_IDLE */
    uint8_t leds;
    uint8_t rep[USB_REPQ][8];      /* reports waiting for the guest */
    int rn;
    uint8_t cur[8];                /* current state, as a report */
} UsbHid;
extern UsbHid usb_tablet, usb_kbd;
void usb_hid_init(UsbHid *h, int kind);

/* ---- host input (any thread) */
void kick(void);
void usb_tablet_event(int x, int y, int buttons, int wheel);
uint8_t usb_usage_from_sc(uint8_t sc, int ext);
void usb_kbd_scan(uint8_t sc, int ext, int down);
void usb_kbd_keyword(uint16_t key);
int usb_kbd_pending(void);

#endif /* VSLOP_DEV_USB_HID_H */
