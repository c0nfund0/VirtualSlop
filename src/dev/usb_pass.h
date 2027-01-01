/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usb_pass.h - host USB devices in the guest, over USB/IP
 * (docs/USB_PASSTHROUGH.md). Option -usbdev; control port "usb".
 *
 * Each imported device is a UsbDev on the xHCI (dev_xhci.h) whose
 * transfers are asynchronous: the xHCI hands a UsbXfer to usb_pass_submit
 * (through UsbDev.submit), a sender thread puts it on the USB/IP
 * connection (USBIP_CMD_SUBMIT), a receiver thread matches the server's
 * reply (USBIP_RET_SUBMIT) to it, fills in the result and completes it into the
 * guest itself (xhci_async_run(), under the device lock). Cancelling sends USBIP_CMD_UNLINK. A port reset by
 * the guest becomes a hub-class SET_FEATURE(PORT_RESET) request, which
 * the servers (Linux stub, usbipd-win) turn into a reset of the real
 * device.
 *
 * Implemented: control, bulk and interrupt transfers; isochronous IN
 * streams (webcams: docs/USB_PASSTHROUGH.md "Isochronous IN"); up to
 * USB_PASS_MAX devices; attach at start-up and at run time, detach at run time, a
 * lost connection as an unplug; several TDs in flight on a bulk IN
 * endpoint (dev_xhci.c XHCI_PIPE; the URBs go out in seqnum order). Not
 * implemented: isochronous OUT (the xHCI fails those TDs), more than one
 * TD in flight on other endpoints (dev_xhci.c), snapshots (refused while a device is attached), names
 * for host addresses (IPv4 numbers and "localhost" only).
 *
 * Locking: every field of a UsbPass is under the device lock (LOCK()),
 * except the socket's use by its two threads and the transfer buffers,
 * which belong to the device from submit until done (usb_hid.h).
 */
#ifndef VSLOP_DEV_USB_PASS_H
#define VSLOP_DEV_USB_PASS_H
#include "core/base.h"
#include "dev/usb_hid.h"
#include "net/usbip.h"

#define USB_PASS_MAX   4               /* devices at once */
#define USB_PASS_URBS  32              /* URBs in flight per device (the xHCI has at most 32 in all) */
/* Isochronous IN streams. Budget per device: PASS_ISO_EPS streams, each
 * at most PASS_ISO_URBS URBs in flight (USB_PASS_URBS - PASS_ISO_RESERVE
 * table slots in all, the rest kept for control and bulk), each URB at
 * most PASS_ISO_PKTS packets and PASS_ISO_URB_MAX bytes; a packet queue
 * of at most PASS_ISO_QBYTES per stream (so at most 4 MB per device). */
#define PASS_ISO_EPS     2
#define PASS_ISO_URBS    8
#define PASS_ISO_RESERVE 8
#define PASS_ISO_PKTS    32
#define PASS_ISO_URB_MAX (128u << 10)
#define PASS_ISO_PKT_MAX 49152u        /* one service interval: SuperSpeed 1024 x 16 x 3 */
#define PASS_ISO_QBYTES  (2u << 20)
#define PASS_ISO_QMAX    2048u         /* packets queued per stream, at most */

/* -usbdev's hook for opts_machine[] (core/options.h) */
int usb_pass_option(int argc, char **argv, int *i);
#define USB_PASS_USAGE \
    "  -usbdev usbip:[HOST[:PORT]],busid=ID  a USB device of the host, from a USB/IP\n" \
    "            server (Windows: usbipd-win, \"usbipd bind --busid ID\" once as\n" \
    "            administrator; Linux: usbipd); HOST defaults to 127.0.0.1, PORT\n" \
    "            to 3240; \"-usbdev ID\" for both defaults. Up to 4; implies -usb.\n" \
    "            At run time: control port \"usb list\", \"usb attach ID\", \"usb detach ID\"\n"

/* Parse one -usbdev value: 1 = ok (*ip, *port, busid filled), else err. */
int usb_pass_parse(const char *v, uint32_t *ip, uint16_t *port, char *busid, size_t bn, char *err, size_t errn);
/* "HOST[:PORT]" (the control port's form): 1 = ok. */
int usb_pass_parse_server(const char *s, size_t n, uint32_t *ip, uint16_t *port);

/* From xhci_register(): import the -usbdev devices (blocking; a device
 * that cannot be imported is reported and left out, vslop goes on). */
void usb_pass_register(void);
/* Devices attached now (snapshots refuse while > 0). */
int usb_pass_attached(void);
/* The platform's housekeeping should come often (1 ms) while > 0. */
int usb_pass_active(void);
/* stat lines (each ending in '\n'), "" with no -usbdev and nothing attached */
void usb_pass_stat(char *o, size_t n);

/* Control port (its thread; no lock held; these block on the network).
 * Each returns 1 (ok) or 0, with a message in msg either way. */
int usb_pass_list(uint32_t ip, uint16_t port, char *out, size_t outn);
/* The same as records: the server's devices, then those attached here that
 * it does not list (here[i] = 1); with here_only just those attached here,
 * without asking the server. How many, -1 = no answer (why in err). */
int usb_pass_devs(uint32_t ip, uint16_t port, int here_only, UsbipDev *out, int *here, int max, char *err, size_t errn);
int usb_pass_attach(const char *busid, uint32_t ip, uint16_t port, char *msg, size_t n);
int usb_pass_detach(const char *busid, char *msg, size_t n);

/* For tests and the fuzz target: one reply header h (USBIP_HDR bytes)
 * from the server of device `dev` (0..USB_PASS_MAX-1), the rest read
 * through rd. 0 = protocol error (the connection must close). */
int usb_pass_reply(int dev, const uint8_t *h, UsbipRead rd, void *ctx);
/* For the fuzz target: make device dev look attached, with no
 * connection or threads (its URBs then wait for usb_pass_reply());
 * usb_pass_fake_send() does what the sender thread would (every queued
 * URB and unlink counts as sent). */
UsbDev *usb_pass_fake_up(int dev, int speed);
void usb_pass_fake_send(int dev);
/* The two halves of one send, for race tests: take the next URB or
 * unlink (its slot, -1 none; it is "being sent" until fake_sent()). */
int usb_pass_fake_take(int dev);
void usb_pass_fake_sent(int dev, int slot);
/* The seqnum of the URB in a slot (0 = free). */
uint32_t usb_pass_fake_seq(int dev, int slot);

#endif /* VSLOP_DEV_USB_PASS_H */
