/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_xhci.h - USB 3 host controller (xHCI 1.0), PCI 00:05.0, with the USB
 * tablet and keyboard from usb_hid.h plugged in. Option -usb.
 *
 * Included by vslop_core.h after usb_hid.h. Presents itself as QEMU's
 * "qemu-xhci" (1B36:000D, class 0C0330): every OS's generic xHCI driver binds
 * to the class code (Windows USBXHCI, Linux xhci_pci, OVMF XhciDxe).
 *
 * Registers, in a 16 KB memory BAR (BAR0, 64-bit), the layout QEMU uses:
 *   0000h  capability registers (CAPLENGTH 40h)
 *   0040h  operational registers; port register sets from 0440h
 *   0800h  extended capabilities: supported protocol USB 2.0 (ports 1-4)
 *          and USB 3.0 (ports 5-8)
 *   1000h  runtime registers, one interrupter (at 1020h)
 *   2000h  doorbells, one per slot (0 = command ring)
 * The tablet is on port 1 and the keyboard on port 2, both high speed;
 * ports 3-4 and the USB 3 ports take host devices (-usbdev, usb_pass.h).
 *
 * What is modelled: command ring (Enable/Disable Slot, Address Device,
 * Configure Endpoint, Evaluate Context, Reset Endpoint, Stop Endpoint, Set TR
 * Dequeue Pointer, Reset Device, No-op), transfer rings for the default
 * control endpoint (Setup/Data/Status stages) and interrupt IN endpoints
 * (Normal TRBs), Link and Event Data TRBs, short packets, the event ring
 * (segment table of up to 16 entries) with Command Completion, Transfer and
 * Port Status Change events, device and input contexts (32-byte) in guest
 * memory, port reset/enable/connect status changes, interrupts through MSI
 * (pci_add_msi()) or INTx; for host devices (-usbdev, usb_pass.h) also bulk
 * and interrupt OUT endpoints, completed asynchronously (one TD in flight
 * per endpoint, up to 8 on bulk IN), hot-plug and Stop Endpoint's "Stopped" event, and
 * isochronous IN endpoints (Isoch TDs filled from the device's packet
 * queue, one packet per TD, Frame ID and SIA not looked at). Not
 * modelled: isochronous endpoints of the emulated devices and
 * isochronous OUT, Missed Service and Ring Overrun events, streams, scratchpad buffers, MSI-X,
 * interrupt moderation, power management, suspend/resume (PLS writes are
 * accepted), the USB legacy support capability (BIOS hand-off: there is no
 * BIOS USB support).
 *
 * For the tablet and keyboard every transfer completes at once: when the
 * guest rings a doorbell, or, for an interrupt endpoint with nothing to
 * report, when host input arrives (xhci_input(), then xhci_poll() on the
 * vCPU thread). A host device's transfer completes when the USB/IP server
 * answers: on the receiver thread (xhci_async_run()), or from the vCPU's
 * xhci_poll() after xhci_async_done().
 */
#ifndef VSLOP_DEV_DEV_XHCI_H
#define VSLOP_DEV_DEV_XHCI_H
#include "core/base.h"
#include "dev/dev_pci.h"
#include "dev/usb_hid.h"
#include "core/snap_fmt.h"

#define XHCI_PORTS   8             /* 1-4 USB 2.0, 5-8 USB 3.0 */
#define XHCI_SLOTS   8
#define XHCI_BAR     0x4000u
#define XHCI_OP      0x40
#define XHCI_RT      0x1000

typedef struct { uint64_t deq; int ccs; } XhciRing;

typedef struct {
    PciFn *pci;
    int mmio;                      /* bus_add_mmio() handle */
    uint64_t base;                 /* where BAR0 is mapped, 0 = not */
    uint32_t usbcmd, usbsts, dnctrl, config;
    uint64_t dcbaap;
    XhciRing cr;                   /* command ring */
    int crr;                       /* command ring running */
    uint32_t portsc[XHCI_PORTS];
    UsbDev *port_dev[XHCI_PORTS];
    /* interrupter 0 */
    uint32_t iman, imod, erstsz;
    uint64_t erstba, erdp;
    uint64_t er_seg_base, er_enq;  /* event ring: current segment, enqueue pointer */
    uint32_t er_seg_size, er_seg, er_idx;
    int er_pcs, er_full_warned;
    /* device slots (index 1..XHCI_SLOTS) */
    uint8_t slot_on[XHCI_SLOTS + 1];
    UsbDev *slot_dev[XHCI_SLOTS + 1];
    XhciRing ep[XHCI_SLOTS + 1][32];
    uint64_t t_listen[XHCI_PORTS]; /* host_ns() when an interrupt TD last waited on the port's device */
} Xhci;
extern Xhci xhci;
void xhci_cmd_done(uint64_t trb, int cc, int slot);
int keys_dbg(void);
void xhci_dev_state(const UsbDev *d, char *o, size_t n);
void xhci_poll(void);
void xhci_input(void);
int usb_kbd_active(void);
int usb_kbd_take(uint16_t key);
int usb_tablet_active(void);
void xhci_wr32(uint32_t off, uint32_t v);
/* Asynchronous devices (usb_pass.h; docs/USB_PASSTHROUGH.md). Any thread:
 * a transfer handed to a device's submit() is done (wakes the vCPU; the
 * xHCI collects it in xhci_poll()). */
void xhci_async_done(void);
/* The same from a device's own thread (the USB/IP receiver) with no lock
 * held: takes the device lock and completes finished transfers into the
 * guest there and then (events, interrupt, the next TDs submitted), as
 * xhci_poll() would, without waiting for a vCPU to be kicked out of the
 * guest. Never from inside the xHCI (a device's submit()/cancel()). */
void xhci_async_run(void);
/* stat lines for d's IN endpoints with host transfers (each ending in
 * '\n'), prefixed with `name`; "" with none. Lock held. */
void xhci_async_stat(const UsbDev *d, const char *name, char *o, size_t n);
/* Plug d into a free root port of its speed's kind (d->speed 4: USB 3
 * ports 5-8, else USB 2 ports 3-4), or unplug it (on = 0). The port
 * changes on the next xhci_poll(). Any thread. Returns the port index,
 * -1 = no free port (on) or not plugged (off). */
int xhci_plug(UsbDev *d, int on);
void xhci_register(void);
void snap_save_xhci(SnapBuf *out);
int snap_load_xhci(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_XHCI_H */
