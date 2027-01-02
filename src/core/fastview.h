/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fastview.h - the host's checks on the fast view's stream (-engine hcs,
 * docs/HCS_ENGINE.md "The window"): what the guest tools' capture
 * process (tools/guest-agent/win/vslop-screen.c) sends over its Hyper-V
 * socket, port 50125, in the wire format of core/fastview_proto.h.
 *
 * Attacker: the guest. Every message is untrusted. A header longer than
 * fv_msg_limit() is refused before its body is read. A frame's rectangles
 * must lie inside the size the last HELLO announced, and their pixels must
 * add up to the body exactly. Shapes and text are bounded and checked.
 * Any refusal ends the connection; the guest can reconnect (the window's
 * receiver, src/host/hcs_fast_win.c).
 *
 * Portable, no host calls: tested on Linux (tests/test_fastview.sh) and
 * fuzzed (tests/fuzz/fuzz_fastview.c). The Windows-only parts (sockets,
 * D3D11, cursors) are in hcs_fast_win.c.
 */
#ifndef VSLOP_CORE_FASTVIEW_H
#define VSLOP_CORE_FASTVIEW_H
#include <stddef.h>
#include <stdint.h>
#include "core/fastview_proto.h"

#define FV_TEXT_MAX 4096u   /* FV_STATS and any message type not known here */

/* The band over the boot view until the fast view has shown once. Each text
 * has its time and then goes, whatever the guest does: the picture under it
 * is the guest's screen, and its service can be connected for good without
 * a capture (the logon screen given back to Hyper-V Video). Times in ms:
 * now, the window's start, the service's first connection (0: none yet). */
enum { FV_BAND_NONE, FV_BAND_BOOTING, FV_BAND_STARTING };
#define FV_BAND_BOOTING_MS  2000u
#define FV_BAND_STARTING_MS 5000u
static inline int fv_boot_band(uint64_t now, uint64_t opened, uint64_t connected)
{
    if (connected) return now - connected < FV_BAND_STARTING_MS ? FV_BAND_STARTING : FV_BAND_NONE;
    return now - opened < FV_BAND_BOOTING_MS ? FV_BAND_BOOTING : FV_BAND_NONE;
}

/* The host's copy of the guest's screen: BGRA, w x h, rows top-down. */
typedef struct {
    uint8_t *px;
    uint32_t w, h;
} FvFb;

/* The most bytes a body of TYPE may have, for a screen of w x h (the last
 * HELLO; 0 x 0 before one). Unknown types: FV_TEXT_MAX (read and dropped). */
uint64_t fv_msg_limit(uint32_t type, uint32_t w, uint32_t h);

/* FV_HELLO: 1 = a valid size (1..FV_MAX_W x 1..FV_MAX_H), a known capture
 * (1 duplication, 2 GDI), a rate of at most 1000 Hz, a clock. */
int fv_hello_parse(const uint8_t *p, uint32_t n, struct fv_hello *out);

/* FV_FRAME (bpp 4, BGRA) or FV_FRAME24 (bpp 3, BGR): writes the
 * rectangles into fb. 1 = valid and applied; 0 = refused. A refusal can
 * leave some rectangles written: the caller drops the connection and the
 * next picture overwrites them. hdr: the frame's header (may be NULL).
 * nonblack (may be NULL): set to 1 if any sampled pixel is not black, to
 * tell a real first picture from a black one. */
int fv_frame_apply(FvFb *fb, const uint8_t *p, uint32_t n, int bpp, struct fv_frame *hdr, int *nonblack);

/* FV_SHAPE: 1 = a shape the host can turn into a cursor. Types 1
 * (monochrome: AND mask over XOR mask, so h is twice the cursor's and
 * even), 2 (BGRA with alpha) or 4 (BGRA with a mask flag). Width 1..256,
 * height 1..512, pitch at least one row, pitch*h exactly the rest of the
 * body; the hot spot is moved inside. *pixels points into p. */
int fv_shape_parse(const uint8_t *p, uint32_t n, struct fv_shape *out, const uint8_t **pixels);

/* FV_CAPTURE: 1 = the right size; the desktop name is cut at its NUL (or
 * 31 bytes) and anything outside printable ASCII becomes '?'. */
int fv_capture_parse(const uint8_t *p, uint32_t n, struct fv_capture *out);

/* FV_POINTER, FV_PTRMODE, FV_PONG, FV_MARKACK: 1 = exactly the size of
 * the structure, copied into out. */
int fv_fixed_parse(const uint8_t *p, uint32_t n, void *out, size_t size);

/* FV_STATS: the text as printable ASCII ('?' for the rest), at most
 * outn - 1 bytes, NUL-terminated. Returns its length. */
size_t fv_text_clean(const uint8_t *p, uint32_t n, char *out, size_t outn);

#endif /* VSLOP_CORE_FASTVIEW_H */
