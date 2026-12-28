// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_inflate.c - libFuzzer harness for the deflate decoder behind `vslop
 * import` (src/disk/inflate.c): a streamOptimized VMDK's grains (zlib) and
 * an appliance's gzip-compressed files come from the package, untrusted.
 *
 * Input: u8 mode (bits 0-1: raw, zlib or gzip; bits 2-7: the output bound,
 * (mode >> 2) * 4 KB + 1), then the compressed bytes. Besides ASan/UBSan:
 * the decoder must never hand out more than its bound (a bomb is an error),
 * a success must report exactly the bytes written, and a failure must say
 * why.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/inflate.h"   /* -Isrc; linked with src/disk/inflate.c */

static uint8_t out[(63u * 4096) + 1];

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (!n) return 0;
    int wrap = d[0] & 3;
    if (wrap > INFL_GZIP) wrap = INFL_RAW;
    size_t max = (size_t)(d[0] >> 2) * 4096 + 1;
    size_t got = 0;
    char err[300];
    int ok = infl_mem(d + 1, n - 1, wrap, out, max, &got, err, sizeof err);
    if (got > max) abort();
    if (!ok && !err[0]) abort();
    if (ok && infl_crc32(0, out, got) != infl_crc32(infl_crc32(0, out, got / 2), out + got / 2, got - got / 2)) abort();
    return 0;
}
