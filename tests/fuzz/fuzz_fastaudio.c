// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_fastaudio.c - libFuzzer harness for the host's checks on a guest's
 * sound stream (src/core/fastaudio.c): untrusted messages.
 *
 * Input: messages as the guest sends them (struct fa_hdr, then the body),
 * handled as src/host/hcs_audio_win.c does: a body over fa_msg_limit() or
 * a refused one ends the stream; PCM goes into the buffer, which is read
 * now and then (the type's high byte says how much). Besides ASan and
 * UBSan: the level never passes FA_MAXQ.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "core/fastaudio.h"   /* -Isrc; linked with src/core/fastaudio.c */

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static FaBuf b;
    static int16_t pcm[FA_PCM_FRAMES * 2], out[960 * 2];
    size_t off = 0;
    int hello = 0, on = 0;
    fa_buf_init(&b);
    while (n - off >= sizeof(struct fa_hdr)) {
        struct fa_hdr h;
        memcpy(&h, d + off, sizeof h);
        off += sizeof h;
        uint32_t take = (h.type >> 24) * 4u;
        h.type &= 0xffffffu;
        if (h.magic != FA_MAGIC || h.len > fa_msg_limit(h.type, hello) || h.len > n - off) break;
        const uint8_t *p = d + off;
        off += h.len;
        struct fa_hello hh;
        if (!hello || h.type == FA_HELLO) {
            if (hello || h.type != FA_HELLO || !fa_hello_parse(p, h.len, &hh)) break;
            hello = 1;
        } else if (h.type == FA_PCM) {
            uint32_t f = fa_pcm_frames(h.len, 4, FA_PCM_FRAMES);
            if (!f) break;
            memcpy(pcm, p, h.len);
            fa_buf_put(&b, pcm, 2, f);
            if (fa_buf_level(&b) > FA_MAXQ) abort();
        } else if (h.type == FA_IDLE) fa_buf_end(&b);
        else if (h.type == FA_REC && !fa_switch_parse(p, h.len, &on)) break;
        if (take <= 960) fa_buf_take(&b, out, take);
    }
    return 0;
}
