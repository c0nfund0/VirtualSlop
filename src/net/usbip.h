/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usbip.h - the USB/IP protocol, client side (docs/USB_PASSTHROUGH.md):
 * the messages vslop sends to a USB/IP server (usbipd-win, Linux usbipd)
 * and checked decoding of what comes back. Written from the protocol's
 * description (Linux Documentation/usb/usbip_protocol.rst); no code from
 * any implementation.
 *
 * Implemented: OP_REQ_DEVLIST / OP_REP_DEVLIST, OP_REQ_IMPORT /
 * OP_REP_IMPORT, USBIP_CMD_SUBMIT / USBIP_RET_SUBMIT, USBIP_CMD_UNLINK /
 * USBIP_RET_UNLINK, protocol version 1.1.1 (0x0111), isochronous IN
 * URBs (number_of_packets and the iso_packet_descriptor array after the
 * data; the server sends IN data packed: each packet's actual_length
 * bytes, one after the other). Not implemented: isochronous OUT,
 * OP_REQ_EXPORT (server-initiated export).
 *
 * Everything the server sends is untrusted: the parse functions check
 * sizes and codes, cut strings at their field size and replace anything
 * that is not printable ASCII. All numbers on the wire are big-endian.
 *
 * usbip_devlist() and usbip_import() block (a connection of their own,
 * with time limits): call them without the device lock held, from the
 * control port's thread or at start-up.
 */
#ifndef VSLOP_NET_USBIP_H
#define VSLOP_NET_USBIP_H
#include "core/base.h"

#define USBIP_PORT        3240
#define USBIP_VERSION     0x0111
#define USBIP_OP_REQ_DEVLIST 0x8005
#define USBIP_OP_REP_DEVLIST 0x0005
#define USBIP_OP_REQ_IMPORT  0x8003
#define USBIP_OP_REP_IMPORT  0x0003
#define USBIP_CMD_SUBMIT  1
#define USBIP_CMD_UNLINK  2
#define USBIP_RET_SUBMIT  3
#define USBIP_RET_UNLINK  4
#define USBIP_HDR         48        /* every CMD_ and RET_ header */
#define USBIP_DEV_REC     312       /* one device in OP_REP_DEVLIST / OP_REP_IMPORT */
#define USBIP_MAX_DEVS    64        /* more in a device list: refused */
#define USBIP_MAX_IFS     32
#define USBIP_DIR_OUT     0
#define USBIP_DIR_IN      1
#define USBIP_URB_DIR_IN  0x0200    /* transfer_flags: as Linux's client sends */
#define USBIP_URB_ISO_ASAP 0x0002   /* transfer_flags: start an isochronous URB at the next frame */
#define USBIP_ISO_DESC    16        /* one iso_packet_descriptor: offset, length, actual_length, status */

/* Linux error numbers as the protocol carries them (negated in a reply's
 * status), the same on every host: never the host's own errno.h. */
#define USBIP_ENOENT      2
#define USBIP_ENODEV      19
#define USBIP_EPIPE       32
#define USBIP_EOVERFLOW   75
#define USBIP_ECONNRESET  104
#define USBIP_ESHUTDOWN   108
#define USBIP_EREMOTEIO   121

/* USB/IP speed numbers (Linux's enum usb_device_speed) */
enum { USBIP_SPEED_LOW = 1, USBIP_SPEED_FULL = 2, USBIP_SPEED_HIGH = 3, USBIP_SPEED_WIRELESS = 4,
       USBIP_SPEED_SUPER = 5, USBIP_SPEED_SUPER_PLUS = 6 };

typedef struct {
    char path[64];                  /* sysfs path on a Linux server (shortened), printable */
    char busid[32];                 /* "1-4", printable, NUL-terminated */
    uint32_t busnum, devnum, speed;
    uint16_t vid, pid, bcd;
    uint8_t cls, subcls, proto, config, nconfigs, nifs;
    uint8_t if_cls[USBIP_MAX_IFS];  /* the interfaces' classes (device lists only) */
} UsbipDev;

/* A decoded RET_SUBMIT / RET_UNLINK header. */
typedef struct {
    uint32_t cmd, seq;
    int32_t status;
    uint32_t actual;                /* RET_SUBMIT: bytes transferred (IN: that many follow) */
    uint32_t npk;                   /* RET_SUBMIT: number_of_packets (isochronous: that many
                                       descriptors follow the data; anything for other URBs) */
} UsbipRet;

/* Encoding: buffers of USBIP_HDR bytes. */
void usbip_put_submit(uint8_t *h, uint32_t seq, uint32_t devid, int in, int ep, uint32_t len,
                      uint32_t interval, const uint8_t setup[8]);
void usbip_put_unlink(uint8_t *h, uint32_t seq, uint32_t devid, uint32_t target);
/* An isochronous IN URB of npk packets of pkt bytes each (ASAP); the
 * npk descriptors (usbip_put_iso_desc()) follow the header. */
void usbip_put_submit_iso(uint8_t *h, uint32_t seq, uint32_t devid, int ep, uint32_t npk, uint32_t pkt,
                          uint32_t interval);
void usbip_put_iso_desc(uint8_t *d, uint32_t offset, uint32_t len);
/* One descriptor of a reply: its actual_length and status (negative Linux errno). */
void usbip_parse_iso_desc(const uint8_t *d, uint32_t *actual, int32_t *status);
/* Decoding (0 = not a valid header/record; why in err, may be NULL). */
int usbip_parse_ret(const uint8_t *h, UsbipRet *r, char *err, size_t errn);
int usbip_parse_dev(const uint8_t *rec, UsbipDev *d);
/* "1-4": what a busid may be (letters, digits, '-', '.', ':'; 1-31 chars). */
int usbip_busid_ok(const char *s);
const char *usbip_speed_name(uint32_t speed);

/* A source of bytes for the parsers: n bytes into p, 1 = all of them.
 * For the blocking operations a socket with a time limit; the fuzz
 * target and tests use a buffer. */
typedef int (*UsbipRead)(void *ctx, void *p, size_t n);
/* OP_REP_DEVLIST after the 8-byte reply header was read and checked:
 * the count and records; at most max kept in out. Returns the device
 * count (all of them were read), -1 on a bad reply. */
int usbip_read_devlist(UsbipRead rd, void *ctx, UsbipDev *out, int max, char *err, size_t errn);
/* The 8-byte OP_REP header: 1 = version and code as expected; *status set. */
int usbip_parse_op(const uint8_t *h, uint16_t code, uint32_t *status, char *err, size_t errn);

/* Blocking operations, each on a connection of its own (ip, port in host
 * byte order). Return -1 (or 0) with a sentence for the user in err. */
int usbip_devlist(uint32_t ip, uint16_t port, UsbipDev *out, int max, char *err, size_t errn);
/* Import busid: the connection stays open for URBs (returned), the
 * device's record in *d. -1 = failed. */
intptr_t usbip_import(uint32_t ip, uint16_t port, const char *busid, UsbipDev *d, char *err, size_t errn);

/* Host contract (src/host/host_posix.c, src/host/host_win.c): a blocking
 * TCP connection, connected within ms or -1; TCP_NODELAY set. Used with
 * host_recv_wait(), host_send_all() and host_sock_close(). */
intptr_t host_tcp_connect_wait(uint32_t ip, uint16_t port, int ms);

#endif /* VSLOP_NET_USBIP_H */
