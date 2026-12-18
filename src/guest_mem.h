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
static uint8_t *gpa_ptr(uint64_t a, uint64_t n)
{
    if (a <= ram_size && n <= ram_size - a) return ram + a;
    if (a >= RAM_HIGH_BASE) {
        uint64_t o = a - RAM_HIGH_BASE;
        if (o <= ram_high && n <= ram_high - o) return ram + (uint64_t)ram_size + o;
    }
    return NULL;
}

/* The same, low RAM only: real-mode BIOS buffers and 32-bit DMA addresses. */
static uint8_t *gpa_low(uint64_t a, uint64_t n)
{
    return a <= ram_size && n <= ram_size - a ? ram + a : NULL;
}

/* Is [a, a + n) in low RAM? (The built-in BIOS's long-standing name.) */
static int chk(uint64_t a, uint64_t n) { return gpa_low(a, n) != NULL; }

/* Copy between guest RAM and a host buffer. 1 = done, 0 = the range is not
 * all RAM (nothing copied). */
static int gpa_read(uint64_t a, void *dst, uint64_t n)
{
    const uint8_t *g = gpa_ptr(a, n);
    if (!g) return 0;
    memcpy(dst, g, (size_t)n);
    return 1;
}
MAYBE_UNUSED static int gpa_write(uint64_t a, const void *src, uint64_t n)
{
    uint8_t *g = gpa_ptr(a, n);
    if (!g) return 0;
    memcpy(g, src, (size_t)n);
    return 1;
}

/* A 16-bit field the guest may change while vslop reads it, or read while
 * vslop writes it (a virtqueue's ring indexes): one aligned 16-bit load or
 * store, never a copy. gpa_read()'s memcpy() may move the two bytes one at
 * a time - in the MinGW build it is msvcrt's memcpy(), called out of line -
 * and an index the driver moves from 0x97FF to 0x9800 meanwhile then reads
 * as 0x98FF (virtio-net on WHP, 2026-12-18: "available index ran ahead of
 * the queue", the network dead until a reboot). A field at an odd address
 * is the guest's own doing and gets no such promise. 1 = done, 0 = not RAM. */
MAYBE_UNUSED static int gpa_ld16(uint64_t a, uint16_t *v)
{
    const uint8_t *g = gpa_ptr(a, 2);
    if (!g) return 0;
    if ((uintptr_t)g & 1) memcpy(v, g, 2);
    else *v = *(const volatile uint16_t *)(const void *)g;
    return 1;
}
MAYBE_UNUSED static int gpa_st16(uint64_t a, uint16_t v)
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
#define gm_fence() MemoryBarrier()
#else
#define gm_fence() __sync_synchronize()
#endif
MAYBE_UNUSED static uint32_t gm_ld32(const uint8_t *p)
{
    uint32_t v;
    if ((uintptr_t)p & 3) memcpy(&v, p, 4);
    else v = *(const volatile uint32_t *)(const void *)p;
    return v;
}
MAYBE_UNUSED static void gm_st32(uint8_t *p, uint32_t v)
{
    if ((uintptr_t)p & 3) memcpy(p, &v, 4);
    else *(volatile uint32_t *)(void *)p = v;
}

/* Low RAM at an address vslop chose itself. Never NULL: a range outside RAM
 * here is a vslop bug (or a -m too small for the layout), so stop. */
static uint8_t *gpa_fixed(uint64_t a, uint64_t n)
{
    uint8_t *g = gpa_low(a, n);
    if (!g) die("internal: guest RAM range %llX+%llX is outside the %u MB of low RAM",
                (unsigned long long)a, (unsigned long long)n, (unsigned)(ram_size >> 20));
    return g;
}

/* Zero all of guest RAM, low and high (machine reset). */
static void gpa_clear_all(void) { memset(ram, 0, (size_t)ram_size + (size_t)ram_high); }

/* The whole host buffer as one blob (low RAM immediately followed by high
 * RAM, as it is laid out in `ram` - not a single guest-address range, since
 * the two are not contiguous in the guest). For snapshots (src/vslop_snap.h)
 * only: a dump/restore of everything, not a guest-chosen address. */
static uint64_t gpa_total(void) { return (uint64_t)ram_size + ram_high; }
static void gpa_save_all(void *dst) { memcpy(dst, ram, (size_t)gpa_total()); }
static void gpa_load_all(const void *src) { memcpy(ram, src, (size_t)gpa_total()); }

/* Little-endian loads and stores at low guest addresses, for the BIOS and
 * the legacy devices. Checked: outside RAM, loads read as all ones (like an
 * empty bus) and stores are dropped. */
static uint8_t  rd8(uint32_t a)  { const uint8_t *g = gpa_low(a, 1); return g ? *g : 0xFF; }
static void     wr8(uint32_t a, uint8_t v) { uint8_t *g = gpa_low(a, 1); if (g) *g = v; }
static uint16_t rd16(uint32_t a) { uint16_t v = 0xFFFF; const uint8_t *g = gpa_low(a, 2); if (g) memcpy(&v, g, 2); return v; }
static void     wr16(uint32_t a, uint16_t v) { uint8_t *g = gpa_low(a, 2); if (g) memcpy(g, &v, 2); }
static uint32_t rd32(uint32_t a) { uint32_t v = 0xFFFFFFFFu; const uint8_t *g = gpa_low(a, 4); if (g) memcpy(&v, g, 4); return v; }
static void     wr32(uint32_t a, uint32_t v) { uint8_t *g = gpa_low(a, 4); if (g) memcpy(g, &v, 4); }

/* Loads from a host pointer already returned by the functions above. */
static uint16_t rd16_p(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32_p(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
