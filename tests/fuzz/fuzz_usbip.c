// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_usbip.c - libFuzzer harness for the USB/IP client
 * (docs/USB_PASSTHROUGH.md): what a hostile USB/IP server can send.
 *
 * Input: u8 flags, then the server's bytes.
 *   flags bit 0  the bytes are an OP_REP_DEVLIST body (usbip_read_devlist())
 *                and, after it, an OP_REP_IMPORT record (usbip_parse_dev())
 *   otherwise    URB replies (usb_pass_reply(), the receiver thread's
 *                code) for a device with eight transfers in flight:
 *                IN and OUT, control, bulk and interrupt, 0 to 4096 bytes,
 *                seqnums 1-8 (bits 1-3 of flags: which of them were
 *                cancelled, so unlinks are out too); with bit 4, also an
 *                isochronous IN stream on endpoint 1 (512-byte packets,
 *                3072 with bit 5) whose eight URBs are seqnums 9-16, and
 *                the unlinks come after them
 * Checked: no transfer reports more bytes than it asked for, and a
 * protocol error ends the stream (the client would disconnect).
 * Seeds: tests/fuzz/corpus/usbip. tests/fuzz/build.sh usbip, run.sh usbip.
 */
#include "../control_stub.h"
#include "dev/usb_pass.h"

typedef struct { const uint8_t *d; size_t n; } FzRd;
static int fz_read(void *ctx, void *p, size_t n)
{
    FzRd *r = (FzRd *)ctx;
    if (n > r->n) { r->n = 0; return 0; }
    memcpy(p, r->d, n);
    r->d += n; r->n -= n;
    return 1;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (!n) return 0;
    uint8_t flags = d[0];
    FzRd r = { d + 1, n - 1 };
    if (flags & 1) {
        UsbipDev devs[8];
        char err[200];
        int k = usbip_read_devlist(fz_read, &r, devs, 8, err, sizeof err);
        for (int i = 0; i < k && i < 8; i++)
            if (!usbip_busid_ok(devs[i].busid)) __builtin_trap();
        uint8_t rec[USBIP_DEV_REC];
        if (fz_read(&r, rec, sizeof rec)) { UsbipDev one; (void)usbip_parse_dev(rec, &one); }
        return 0;
    }
    static const struct { int ep, in, type; uint32_t len; } spec[8] = {
        { 0, 1, USB_XT_CONTROL, 18 }, { 0, 0, USB_XT_CONTROL, 8 }, { 1, 1, USB_XT_BULK, 512 }, { 2, 0, USB_XT_BULK, 31 },
        { 1, 1, USB_XT_BULK, 4096 }, { 3, 1, USB_XT_INT, 8 }, { 1, 1, USB_XT_BULK, 0 }, { 4, 0, USB_XT_BULK, 4096 },
    };
    static UsbXfer x[8];
    static uint8_t bufs[8][4096];
    UsbDev *dev = usb_pass_fake_up(0, 3);
    LOCK();
    for (int i = 0; i < 8; i++) {
        memset(&x[i], 0, sizeof x[i]);
        x[i].ep = spec[i].ep; x[i].in = spec[i].in; x[i].type = spec[i].type;
        x[i].len = spec[i].len; x[i].buf = bufs[i];
        if (!dev->submit(dev, &x[i])) __builtin_trap();
    }
    if ((flags & 16) && !dev->iso_start(dev, 1, flags & 32 ? 3072 : 512, 1)) __builtin_trap();
    UNLOCK();
    usb_pass_fake_send(0);                       /* seqnums 1-8 sent (9-16: the stream) */
    LOCK();
    for (int i = 0; i < 3; i++) if (flags & (2 << i)) dev->cancel(dev, &x[2 + i]);
    UNLOCK();
    usb_pass_fake_send(0);                       /* their unlinks: seqnums 9.. */
    uint8_t h[USBIP_HDR];
    while (fz_read(&r, h, sizeof h))
        if (!usb_pass_reply(0, h, fz_read, &r)) break;
    for (int i = 0; i < 8; i++)
        if (ATOM_LOAD(&x[i].done) && x[i].actual > x[i].len) __builtin_trap();
    if (flags & 16) {                            /* the queued packets: each within the packet size */
        static uint8_t pk[3072];
        uint32_t len;
        LOCK();
        for (int i = 0; i < 4096 && dev->iso_take(dev, 1, pk, sizeof pk, &len); i++)
            if (len > (flags & 32 ? 3072u : 512u)) __builtin_trap();
        dev->iso_stop(dev, 1);
        UNLOCK();
    }
    return 0;
}
