// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_fastview.c - libFuzzer harness for the host's checks on the fast
 * view stream (src/core/fastview.c): a guest's messages, untrusted.
 *
 * Input: a stream of messages as the guest sends them (struct fv_hdr,
 * then the body), driven as the receiver does: a body longer than
 * fv_msg_limit() ends the stream, a HELLO sets the screen size (capped at
 * 256x256 here so the buffer stays small), a frame is applied to it,
 * shapes, captures, fixed-size messages and text are parsed. A refused
 * message ends the stream, as it ends the connection. Besides ASan and
 * UBSan: an applied frame never writes outside the screen buffer (ASan's
 * redzones around the exact-size allocation).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "core/fastview.h"   /* -Isrc; linked with src/core/fastview.c */

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    FvFb fb = { NULL, 0, 0 };
    size_t off = 0;
    while (n - off >= sizeof(struct fv_hdr)) {
        struct fv_hdr h;
        memcpy(&h, d + off, sizeof h);
        off += sizeof h;
        if (h.magic != FV_MAGIC || h.len > fv_msg_limit(h.type, fb.w, fb.h) || h.len > n - off) break;
        const uint8_t *b = d + off;
        off += h.len;
        int ok = 1;
        switch (h.type) {
        case FV_HELLO: {
            struct fv_hello hh;
            ok = fv_hello_parse(b, h.len, &hh);
            if (ok) {
                uint32_t w = hh.w > 256 ? 256 : hh.w, hgt = hh.h > 256 ? 256 : hh.h;
                free(fb.px);
                fb.px = calloc((size_t)w * hgt, 4);
                fb.w = fb.px ? w : 0;
                fb.h = fb.px ? hgt : 0;
            }
            break;
        }
        case FV_FRAME: case FV_FRAME24: {
            struct fv_frame f;
            int nb;
            ok = fv_frame_apply(&fb, b, h.len, h.type == FV_FRAME ? 4 : 3, &f, &nb);
            break;
        }
        case FV_SHAPE: {
            struct fv_shape s;
            const uint8_t *px;
            ok = fv_shape_parse(b, h.len, &s, &px);
            if (ok) {   /* every pixel row the cursor builder reads is inside */
                volatile uint8_t sink = 0;
                for (uint32_t y = 0; y < s.h; y++) sink ^= px[(size_t)y * s.pitch + (s.type == 1 ? (s.w + 7) / 8 : s.w * 4) - 1];
                (void)sink;
            }
            break;
        }
        case FV_CAPTURE: {
            struct fv_capture c;
            ok = fv_capture_parse(b, h.len, &c);
            break;
        }
        case FV_POINTER: {
            struct fv_pointer p;
            ok = fv_fixed_parse(b, h.len, &p, sizeof p);
            break;
        }
        default: {
            char t[300];
            fv_text_clean(b, h.len, t, sizeof t);
            break;
        }
        }
        if (!ok) break;
    }
    free(fb.px);
    return 0;
}
