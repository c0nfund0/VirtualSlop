/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mmio_insn.c - see mmio_insn.h. Written from the Intel SDM vol. 2 (2.1
 * instruction format, 2.2.1 REX, tables 2-2/2-3 ModRM and SIB); no code
 * from other emulators. */
#include "core/mmio_insn.h"
#include <string.h>

static uint64_t size_mask(unsigned size)
{
    return size >= 8 ? ~0ull : (1ull << (8 * size)) - 1;
}

static int is_legacy_prefix(uint8_t c)
{
    return c == 0x66 || c == 0x67 || c == 0x26 || c == 0x2E || c == 0x36 || c == 0x3E || c == 0x64 || c == 0x65;
}

/* The bytes after ModRM that belong to the memory operand: SIB and
 * displacement, in 32- or 64-bit addressing. -1 when they run past n. */
static int addr_bytes(const uint8_t *b, unsigned at, unsigned n, uint8_t modrm)
{
    unsigned mod = modrm >> 6, rm = modrm & 7, k = 0;
    if (rm == 4) {                        /* SIB follows */
        if (at >= n) return -1;
        uint8_t sib = b[at];
        k = 1;
        if (mod == 0 && (sib & 7) == 5) k += 4;   /* no base: disp32 */
    } else if (mod == 0 && rm == 5) {
        k = 4;                            /* disp32 (RIP-relative in 64-bit mode) */
    }
    if (mod == 1) k += 1;
    else if (mod == 2) k += 4;
    return (int)k;
}

int mmio_insn_decode(const uint8_t *b, unsigned n, int mode, MmioInsn *mi)
{
    if (!b || !mi || (mode != MI_MODE32 && mode != MI_MODE64)) return 0;
    memset(mi, 0, sizeof *mi);
    if (n > 15) n = 15;                   /* x86 instructions are at most 15 bytes */
    unsigned i = 0, npfx = 0;
    int opsz16 = 0;
    while (i < n && is_legacy_prefix(b[i])) {
        if (b[i] == 0x66) opsz16 = 1;
        if (b[i] == 0x67 && mode != MI_MODE64) return 0;   /* 16-bit addressing: another ModRM layout */
        if (++npfx > 4) return 0;
        i++;
    }
    uint8_t rex = 0;
    if (i < n && mode == MI_MODE64 && (b[i] & 0xF0) == 0x40) rex = b[i++];
    if (i >= n) return 0;
    uint8_t op = b[i++];
    unsigned osz = (rex & 8) ? 8 : opsz16 ? 2 : 4;
    unsigned imm_len = 0;
    int reg8 = 0;                         /* the register operand is 8 bits */
    switch (op) {
    case 0x88: mi->kind = MI_STORE_REG; mi->size = 1; reg8 = 1; break;
    case 0x89: mi->kind = MI_STORE_REG; mi->size = (uint8_t)osz; break;
    case 0x8A: mi->kind = MI_LOAD; mi->size = 1; reg8 = 1; break;
    case 0x8B: mi->kind = MI_LOAD; mi->size = (uint8_t)osz; break;
    case 0xC6: mi->kind = MI_STORE_IMM; mi->size = 1; imm_len = 1; break;
    case 0xC7: mi->kind = MI_STORE_IMM; mi->size = (uint8_t)osz; imm_len = osz == 2 ? 2 : 4; break;
    case 0x0F: {
        if (i >= n) return 0;
        uint8_t op2 = b[i++];
        if (op2 == 0xB6 || op2 == 0xB7) mi->kind = MI_LOAD_ZX;
        else if (op2 == 0xBE || op2 == 0xBF) mi->kind = MI_LOAD_SX;
        else return 0;
        mi->size = (op2 & 1) ? 2 : 1;
        break; }
    default: return 0;
    }
    if (i >= n) return 0;
    uint8_t modrm = b[i++];
    unsigned mod = modrm >> 6, regf = (modrm >> 3) & 7;
    if (mod == 3) return 0;               /* a register operand: no memory access */
    if (mi->kind == MI_STORE_IMM && regf != 0) return 0;   /* C6/C7 are MOV only as /0 */
    int ab = addr_bytes(b, i, n, modrm);
    if (ab < 0) return 0;
    i += (unsigned)ab;
    if (i + imm_len > n) return 0;
    if (imm_len) {
        uint64_t v = 0;
        for (unsigned k = 0; k < imm_len; k++) v |= (uint64_t)b[i + k] << (8 * k);
        if (imm_len == 4 && (v & 0x80000000u)) v |= 0xFFFFFFFF00000000ull;   /* imm32 sign-extends to 64 bits */
        mi->imm = v & size_mask(mi->size);
        i += imm_len;
    }
    if (mi->kind != MI_STORE_IMM) {
        unsigned r = regf | ((rex & 4) ? 8u : 0u);
        if (reg8 && !rex && regf >= 4) { mi->high8 = 1; r = regf - 4; }   /* AH, CH, DH, BH */
        mi->reg = (uint8_t)r;
    }
    mi->opsize = mi->kind == MI_LOAD_ZX || mi->kind == MI_LOAD_SX ? (uint8_t)osz
               : mi->kind == MI_LOAD ? mi->size : 0;
    mi->write = mi->kind == MI_STORE_REG || mi->kind == MI_STORE_IMM;
    mi->len = (uint8_t)i;
    return 1;
}

uint64_t mmio_insn_store_data(const MmioInsn *mi, uint64_t regval)
{
    if (mi->kind == MI_STORE_IMM) return mi->imm & size_mask(mi->size);
    if (mi->high8) return (regval >> 8) & 0xFF;
    return regval & size_mask(mi->size);
}

uint64_t mmio_insn_load_result(const MmioInsn *mi, uint64_t old, uint64_t data)
{
    uint64_t v = data & size_mask(mi->size);
    if (mi->kind == MI_LOAD_SX) {
        uint64_t sign = 1ull << (8 * mi->size - 1);
        v = (v ^ sign) - sign;            /* sign-extend from `size` bytes to 64 bits */
    }
    switch (mi->opsize) {
    case 8: return v;
    case 4: return v & 0xFFFFFFFFull;
    case 2: return (old & ~0xFFFFull) | (v & 0xFFFF);
    case 1:
        if (mi->high8) return (old & ~0xFF00ull) | ((v & 0xFF) << 8);
        return (old & ~0xFFull) | (v & 0xFF);
    default: return old;
    }
}
