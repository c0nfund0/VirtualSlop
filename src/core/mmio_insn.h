/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mmio_insn.h - decode the one x86 instruction behind a memory-mapped device
 * access, for a platform layer's fast path (src/vslop.c: WHP gives the
 * instruction bytes with the exit and leaves the decoding to vslop or to its
 * own, slower, instruction emulator).
 *
 * Decoded, and nothing else (anything not matched exactly returns 0, and the
 * caller hands the exit to the full emulator):
 *   88 /r  MOV r/m8, r8          89 /r  MOV r/m16/32/64, r
 *   8A /r  MOV r8, r/m8          8B /r  MOV r16/32/64, r/m
 *   C6 /0  MOV r/m8, imm8        C7 /0  MOV r/m16/32/64, imm16/32
 *   0F B6/B7 /r  MOVZX r, r/m8 / r/m16
 *   0F BE/BF /r  MOVSX r, r/m8 / r/m16
 * with a memory operand only (mod != 3), in 32-bit protected mode or 64-bit
 * mode. Prefixes: 66h (operand size), segment overrides (the guest-physical
 * address comes from the exit, so the segment does not matter), 67h in
 * 64-bit mode only (32-bit addressing has the same ModRM/SIB layout), at
 * most four of them, then in 64-bit mode one REX immediately before the
 * opcode. Not decoded: 16-bit code and 16-bit addressing (real mode, 67h in
 * 32-bit code), LOCK/REP/REPNE, the moffs forms A0h-A3h, read-modify-write
 * instructions (OR/AND/XCHG... on device memory), string instructions,
 * SSE/AVX moves. The effective address is never computed: only the length
 * of the ModRM/SIB/displacement bytes matters.
 *
 * The bytes come from the guest (another vCPU can rewrite them after the
 * access); the caller must still check the decoded size and direction
 * against what the hypervisor reported for the access itself. Reads at
 * most min(n, 15) bytes of b.
 */
#ifndef VSLOP_CORE_MMIO_INSN_H
#define VSLOP_CORE_MMIO_INSN_H
#include <stdint.h>

enum { MI_MODE32 = 1, MI_MODE64 = 2 };   /* CS.D=1 protected mode; long mode with CS.L=1 */
enum { MI_STORE_REG = 1, MI_STORE_IMM, MI_LOAD, MI_LOAD_ZX, MI_LOAD_SX };

typedef struct {
    uint8_t kind;     /* MI_STORE_REG ... MI_LOAD_SX */
    uint8_t len;      /* length of the instruction in bytes, 2..15 */
    uint8_t size;     /* bytes accessed in memory: 1, 2, 4 or 8 */
    uint8_t write;    /* 1: the access writes memory (the store kinds) */
    uint8_t reg;      /* the register operand: 0 RAX, 1 RCX ... 15 R15 (not for MI_STORE_IMM) */
    uint8_t high8;    /* 1: the operand is AH/CH/DH/BH, bits 8-15 of register `reg` (0-3) */
    uint8_t opsize;   /* loads: bytes of the register written (1, 2, 4 or 8) */
    uint64_t imm;     /* MI_STORE_IMM: the value stored, already cut to `size` bytes */
} MmioInsn;

/* 1 and *mi filled when b[0..n) starts with one of the forms above, else 0. */
int mmio_insn_decode(const uint8_t *b, unsigned n, int mode, MmioInsn *mi);
/* The store kinds: the `size` bytes written, from the register's value. */
uint64_t mmio_insn_store_data(const MmioInsn *mi, uint64_t regval);
/* The load kinds: the register's new value from its old one and the `size`
 * bytes read (a 32-bit result clears bits 32-63, as the CPU does; 8- and
 * 16-bit results keep the rest of the register). */
uint64_t mmio_insn_load_result(const MmioInsn *mi, uint64_t old, uint64_t data);
#endif
