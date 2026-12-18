/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_ring_access.c - compiled (not run) by tests/test_guest_mem.sh, with
 * the host compiler and, when present, MinGW-w64: the accessors for ring
 * fields the guest changes concurrently (gpa_ld16/gpa_st16, gm_ld32/gm_st32
 * in src/guest_mem.h) must become one 16- or 32-bit move on the aligned
 * path and never a call to memcpy(), which may move bytes one at a time
 * (msvcrt's did: a torn virtqueue index broke virtio-net on WHP). The
 * script disassembles the probe_* functions below and checks.
 */
#include <stdint.h>
#include <string.h>

#define RAM_HIGH_BASE 0x100000000ull
#define MAYBE_UNUSED __attribute__((unused))
uint8_t *ram;
uint32_t ram_size;
uint64_t ram_high;
static void die(const char *fmt, ...) { (void)fmt; }

#include "../src/guest_mem.h"

__attribute__((noinline)) uint16_t probe_ld16(uint16_t *v) { gpa_ld16(64, v); return *v; }
__attribute__((noinline)) int probe_st16(uint16_t v) { return gpa_st16(64, v); }
__attribute__((noinline)) uint32_t probe_ld32(const uint8_t *p) { return gm_ld32(p); }
__attribute__((noinline)) void probe_st32(uint8_t *p, uint32_t v) { gm_st32(p, v); }
