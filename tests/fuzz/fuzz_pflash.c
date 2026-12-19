// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_pflash.c - libFuzzer harness for the UEFI variable flash
 * (src/dev/dev_pflash.c, -bios-vars), standalone: the chip is a pure state
 * machine over a buffer.
 *
 * The first input byte picks the store size (1-64 blocks of 4 KB); the rest
 * are 11-byte operations: u8 kind (bit 0: write, else read), u8 size
 * (taken as given, 0-255: the chip must clamp it), u32 offset (anywhere,
 * including far past the end), u40 value. Checked besides ASan/UBSan: a
 * write changes no byte outside [offset, offset+size) except by a block
 * erase of the 4 KB block holding offset; the buffer's guard bytes on both
 * sides never change.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dev/dev_pflash.h"   /* -Isrc; linked with src/dev/dev_pflash.c */

#define GUARD 64
static uint8_t buf[GUARD + 64 * 4096 + GUARD], before[sizeof buf];

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 1) return 0;
    uint32_t len = (uint32_t)((d[0] & 63) + 1) * PFLASH_BLOCK;
    memset(buf, 0xA5, sizeof buf);
    for (uint32_t i = 0; i < len; i++) buf[GUARD + i] = (uint8_t)(i * 7);
    PFlash f;
    pflash_init(&f, buf + GUARD, len);
    for (size_t p = 1; p + 11 <= n; p += 11) {
        const uint8_t *o = d + p;
        int size = o[1];
        uint32_t off = (uint32_t)o[2] | (uint32_t)o[3] << 8 | (uint32_t)o[4] << 16 | (uint32_t)o[5] << 24;
        if (o[0] & 2) off %= len + 16;   /* mostly near the store */
        uint64_t v = 0;
        for (int i = 0; i < 5; i++) v |= (uint64_t)o[6 + i] << (8 * i);
        if (o[0] & 1) {
            memcpy(before, buf, sizeof buf);
            uint8_t cmd = f.cmd, wc = f.wcycle;
            pflash_write(&f, off, size, v);
            int erase = wc && (cmd == 0x20 || cmd == 0x28) && (uint8_t)v == 0xD0;
            uint64_t blk = (uint64_t)(off & ~(PFLASH_BLOCK - 1));
            for (size_t i = 0; i < sizeof buf; i++) {
                if (buf[i] == before[i]) continue;
                uint64_t a = i - GUARD;
                if (i < GUARD || i >= GUARD + len) abort();   /* guard bytes changed */
                int in_prog = a >= off && a < (uint64_t)off + 8;
                int in_erase = erase && a >= blk && a < blk + PFLASH_BLOCK;
                if (!in_prog && !in_erase) abort();
            }
        } else {
            (void)pflash_read(&f, off, size);
        }
        if (f.wcycle > 1) abort();
        (void)pflash_take_dirty(&f);
        if (o[0] == 0xFE) pflash_reset(&f);
    }
    return 0;
}
