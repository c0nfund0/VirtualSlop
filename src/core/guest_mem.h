/* SPDX-License-Identifier: GPL-3.0-or-later */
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
 * Memory that comes and goes (-mem-max; dev/dev_virtio_mem.h) is a third
 * range above both, in blocks: gpa_hot below. An address in it is RAM only
 * while every block it touches is there (GPA_HOT_ON). A pointer from
 * gpa_ptr() is used under the device lock and not kept: the block may be
 * given back once the lock is let go, and touching it then ends vslop on
 * Windows. gpa_read() and gpa_write() take the lock themselves for such an
 * address; whoever uses gpa_ptr() without holding it asks gpa_is_hot(). Who must keep one (the 3D renderer)
 * pins the range with gpa_pin(), and the block stays.
 *
 * No arithmetic here forms a + n: every comparison is of the form
 * `n <= limit - a` after `a <= limit`, which cannot wrap.
 */

/* Host pointer to guest-physical [a, a + n) in low or high RAM, or NULL if
 * any byte of the range is not RAM. n == 0 is allowed (nothing to access). */
#ifndef VSLOP_CORE_GUEST_MEM_H
#define VSLOP_CORE_GUEST_MEM_H
#include "core/base.h"

/* The part of guest memory that is added and taken back while the guest
 * runs. Its host range is address space only, apart from `ram`; only
 * dev_virtio_mem.c changes the blocks, under the device lock, and it maps
 * a block's memory before the block is GPA_HOT_ON and gives it back only
 * after it is not. size 0: this machine has none. */
#define GPA_HOT_BLOCKS 1024u
enum { GPA_HOT_OFF, GPA_HOT_ON, GPA_HOT_LEAVING };   /* LEAVING: no longer RAM for vslop, not given back yet */
typedef struct {
    uint8_t *host;
    uint64_t base, size;               /* guest-physical; whole blocks */
    uint32_t shift, nblk;              /* a block is 1 << shift bytes */
    uint8_t st[GPA_HOT_BLOCKS];
    uint32_t pin[GPA_HOT_BLOCKS];      /* host pointers kept into it */
    uint8_t snap[GPA_HOT_BLOCKS];      /* a snapshot being loaded: 1 = there in it (gpa_snap_ok()) */
    int snap_on;                       /* snap[] counts, not st[] */
} GpaHot;
extern GpaHot gpa_hot;
/* a can only be RAM of the kind that comes and goes. No lock needed: base
 * and size are set before the first CPU runs. */
MAYBE_UNUSED static inline int gpa_is_hot(uint64_t a) { return gpa_hot.size && a >= gpa_hot.base; }

uint8_t *gpa_ptr(uint64_t a, uint64_t n);
/* d = 1: host pointers into [a, a + n) are kept from now on; -1: dropped.
 * Only for a range gpa_ptr() accepted; low and high RAM need no pins. */
void gpa_pin(uint64_t a, uint64_t n, int d);
/* For a device's check of an address in a snapshot: is [a, a + n) RAM once
 * the snapshot is loaded? The same as gpa_ptr() != NULL outside a load. */
int gpa_snap_ok(uint64_t a, uint64_t n);
uint8_t *gpa_low(uint64_t a, uint64_t n);
int chk(uint64_t a, uint64_t n);
int gpa_read(uint64_t a, void *dst, uint64_t n);
int gpa_write(uint64_t a, const void *src, uint64_t n);
uint8_t *gpa_fixed(uint64_t a, uint64_t n);
void gpa_clear_all(void);
uint64_t gpa_total(void);
void gpa_save_all(void *dst);
void gpa_load_all(const void *src);
/* For the snapshot file only (src/core/vslop_snap.c), every vCPU parked:
 * bytes [off, off + n) of RAM in the file's order (low RAM, then the RAM
 * above 4 GB), so a save writes and a load reads them in place, in
 * pieces, without a copy of the whole. NULL when the range is not inside. */
uint8_t *gpa_ram_span(uint64_t off, uint64_t n);
uint8_t rd8(uint32_t a);
void wr8(uint32_t a, uint8_t v);
uint16_t rd16(uint32_t a);
void wr16(uint32_t a, uint16_t v);
uint32_t rd32(uint32_t a);
void wr32(uint32_t a, uint32_t v);
uint16_t rd16_p(const uint8_t *p);
uint32_t rd32_p(const uint8_t *p);

/* A 16-bit field the guest may change while vslop reads it, or read while
 * vslop writes it (a virtqueue's ring indexes): one aligned 16-bit load or
 * store, never a copy. gpa_read()'s memcpy() may move the two bytes one at
 * a time - in the MinGW build it is msvcrt's memcpy(), called out of line -
 * and an index the driver moves from 0x97FF to 0x9800 meanwhile then reads
 * as 0x98FF (virtio-net on WHP, 2026-12-18: "available index ran ahead of
 * the queue", the network dead until a reboot). A field at an odd address
 * is the guest's own doing and gets no such promise. 1 = done, 0 = not RAM.
 * Inline here so each stays one move in its caller (tests/test_guest_mem.sh
 * disassembles tests/test_ring_access.c to check). */
MAYBE_UNUSED static inline int gpa_ld16(uint64_t a, uint16_t *v)
{
    const uint8_t *g = gpa_ptr(a, 2);
    if (!g) return 0;
    if ((uintptr_t)g & 1) memcpy(v, g, 2);
    else *v = *(const volatile uint16_t *)(const void *)g;
    return 1;
}
MAYBE_UNUSED static inline int gpa_st16(uint64_t a, uint16_t v)
{
    uint8_t *g = gpa_ptr(a, 2);
    if (!g) return 0;
    if ((uintptr_t)g & 1) memcpy(g, &v, 2);
    else *(volatile uint16_t *)(void *)g = v;
    return 1;
}

/* For descriptor rings whose "done"/"valid" bit lives in one word of a
 * bigger entry (xHCI's cycle bit, e1000e's DD): that word is read first or
 * written last, as one 32-bit access, with a full fence between it and the
 * rest - neither the compiler nor a byte-wise memcpy() may let the guest see
 * the bit with stale fields beside it, or vslop take a stale field beside a
 * fresh bit. p comes from gpa_ptr(); a word at an unaligned address is the
 * guest's own doing and is copied. */
#if defined(_MSC_VER) && !defined(__clang__)
#define gm_fence() __faststorefence()   /* what <windows.h>'s MemoryBarrier() is on x64; <intrin.h> via plat.h */
#else
#define gm_fence() __sync_synchronize()
#endif
MAYBE_UNUSED static inline uint32_t gm_ld32(const uint8_t *p)
{
    uint32_t v;
    if ((uintptr_t)p & 3) memcpy(&v, p, 4);
    else v = *(const volatile uint32_t *)(const void *)p;
    return v;
}
MAYBE_UNUSED static inline void gm_st32(uint8_t *p, uint32_t v)
{
    if ((uintptr_t)p & 3) memcpy(p, &v, 4);
    else *(volatile uint32_t *)(void *)p = v;
}

#endif /* VSLOP_CORE_GUEST_MEM_H */
