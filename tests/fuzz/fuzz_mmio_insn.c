// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_mmio_insn.c - libFuzzer harness for the device-access instruction
 * decoder (src/core/mmio_insn.c). Input: one mode byte (bit 0: 64-bit
 * mode), then the instruction bytes (the guest's, as WHP hands them over:
 * up to 16). The bytes are copied to a buffer of exactly their length, so
 * ASan sees any read past them. An accepted decode must be consistent: a
 * length within the bytes and 15, an access of 1/2/4/8 bytes, a register
 * 0-15 (0-3 for AH..BH), an immediate no wider than the access, the same
 * answer with more bytes after the instruction, and a refusal for every
 * shorter prefix. The value helpers never change register bits outside the
 * operand.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "core/mmio_insn.h"   /* -Isrc; linked with src/core/mmio_insn.c */

static void check(const MmioInsn *m, size_t n, const uint8_t *b, int mode)
{
    if (m->len < 2 || m->len > 15 || m->len > n) abort();
    if (m->size != 1 && m->size != 2 && m->size != 4 && m->size != 8) abort();
    if (m->kind < MI_STORE_REG || m->kind > MI_LOAD_SX) abort();
    if (m->write != (m->kind == MI_STORE_REG || m->kind == MI_STORE_IMM)) abort();
    if (m->reg > 15 || (m->high8 && m->reg > 3)) abort();
    if (m->size < 8 && (m->imm >> (8 * m->size))) abort();
    /* more bytes after it: the same answer */
    uint8_t more[32];
    memcpy(more, b, m->len);
    memset(more + m->len, 0xCC, sizeof more - m->len);
    MmioInsn t;
    if (!mmio_insn_decode(more, sizeof more, mode, &t) || memcmp(&t, m, sizeof t)) abort();
    /* any shorter prefix: refused */
    for (unsigned k = 0; k < m->len; k++)
        if (mmio_insn_decode(b, k, mode, &t)) abort();
    /* the helpers touch only the operand's bits */
    uint64_t old = 0x0123456789ABCDEFull, data = 0xFEDCBA9876543210ull;
    if (!m->write) {
        uint64_t r = mmio_insn_load_result(m, old, data);
        uint64_t keep = m->opsize == 1 ? (m->high8 ? ~0xFF00ull : ~0xFFull) : m->opsize == 2 ? ~0xFFFFull : 0;
        if ((r & keep) != (old & keep)) abort();
        if (m->opsize == 4 && (r >> 32)) abort();
    } else {
        uint64_t v = mmio_insn_store_data(m, old);
        if (m->size < 8 && (v >> (8 * m->size))) abort();
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 1) return 0;
    int mode = (d[0] & 1) ? MI_MODE64 : MI_MODE32;
    d++; n--;
    if (n > 16) n = 16;
    uint8_t *b = (uint8_t *)malloc(n ? n : 1);   /* exactly n bytes */
    if (!b) return 0;
    memcpy(b, d, n);
    MmioInsn m;
    if (mmio_insn_decode(b, (unsigned)n, mode, &m)) check(&m, n, b, mode);
    free(b);
    return 0;
}
