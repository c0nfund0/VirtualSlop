/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * guest_mem.h - the one place where guest-physical addresses become host
 * pointers. Included by vslop_core.h right after `ram`, `ram_size` and
 * `ram_high` are declared.
 *
 * Why this file exists: guest RAM is one block of vslop's own memory, so a
 * host pointer is just `ram + address`. If the address comes from the guest
 * and the range check is wrong, the guest reads or writes vslop's memory: a
 * VM escape. The first security review found two (SECURITY.md SEC-001,
 * SEC-002); both were a hand-written `a + n <= ram_size` that wraps around
 * for addresses near 2^64, and there were six separately written copies of
 * the check. Now there is one, here, and nothing else may compute
 * `ram + x` or index `ram[x]` (tests/test_guest_mem.sh enforces that; the
 * platform layers' RAM setup is the only exception, marked "guest-ram-setup").
 *
 * Layout (see vslop_core.h): low RAM is guest-physical [0, ram_size) at
 * ram[0 ...]; high RAM is [RAM_HIGH_BASE, RAM_HIGH_BASE + ram_high) at
 * ram[ram_size ...]. The two are not contiguous in the guest, so a range
 * that crosses from one into the other is refused.
 *
 * Rules for callers:
 *  - A guest-chosen address goes through gpa_ptr()/gpa_read()/gpa_write(),
 *    and the pointer is used for exactly the n bytes that were checked.
 *  - Read a structure that lives in guest memory once, into a local copy
 *    (gpa_read), then validate and use the copy: another guest CPU can change
 *    the original at any time (SEC-005).
 *  - Addresses vslop itself chooses (BIOS data area, ACPI tables, the kernel
 *    loader's buffers) use gpa_fixed(), which stops vslop with a message if
 *    the range is not in low RAM instead of corrupting memory.
 *
 * No arithmetic here forms a + n: every comparison is of the form
 * `n <= limit - a` after `a <= limit`, which cannot wrap.
 */

/* Host pointer to guest-physical [a, a + n) in low or high RAM, or NULL if
 * any byte of the range is not RAM. n == 0 is allowed (nothing to access). */
#ifndef VSLOP_CORE_GUEST_MEM_H
#define VSLOP_CORE_GUEST_MEM_H
#include "core/base.h"

uint8_t *gpa_ptr(uint64_t a, uint64_t n);
uint8_t *gpa_low(uint64_t a, uint64_t n);
int chk(uint64_t a, uint64_t n);
int gpa_read(uint64_t a, void *dst, uint64_t n);
int gpa_write(uint64_t a, const void *src, uint64_t n);
uint8_t *gpa_fixed(uint64_t a, uint64_t n);
void gpa_clear_all(void);
uint64_t gpa_total(void);
void gpa_save_all(void *dst);
void gpa_load_all(const void *src);
uint8_t rd8(uint32_t a);
void wr8(uint32_t a, uint8_t v);
uint16_t rd16(uint32_t a);
void wr16(uint32_t a, uint16_t v);
uint32_t rd32(uint32_t a);
void wr32(uint32_t a, uint32_t v);
uint16_t rd16_p(const uint8_t *p);
uint32_t rd32_p(const uint8_t *p);

#endif /* VSLOP_CORE_GUEST_MEM_H */
