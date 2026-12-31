/* SPDX-License-Identifier: GPL-3.0-or-later */
/* guest_mem.c - see guest_mem.h. */
#include "core/guest_mem.h"
GpaHot gpa_hot;

/* The blocks [a, a + n) of the hot range touches: 1 = inside it, first and
 * last set (n == 0: the block a is in). */
static int hot_span(uint64_t a, uint64_t n, uint32_t *first, uint32_t *last)
{
    if (!gpa_hot.size || a < gpa_hot.base) return 0;
    uint64_t o = a - gpa_hot.base;
    if (o >= gpa_hot.size || n > gpa_hot.size - o) return 0;
    *first = (uint32_t)(o >> gpa_hot.shift);
    *last = (uint32_t)((o + (n ? n - 1 : 0)) >> gpa_hot.shift);
    return 1;
}

uint8_t *gpa_ptr(uint64_t a, uint64_t n)
{
    if (a <= ram_size && n <= ram_size - a) return ram + a;
    if (a >= RAM_HIGH_BASE) {
        uint64_t o = a - RAM_HIGH_BASE;
        if (o <= ram_high && n <= ram_high - o) return ram + (uint64_t)ram_size + o;
        uint32_t i, last;
        if (!hot_span(a, n, &i, &last)) return NULL;
        for (; i <= last; i++) if (gpa_hot.st[i] != GPA_HOT_ON) return NULL;
        return gpa_hot.host + (a - gpa_hot.base);
    }
    return NULL;
}

void gpa_pin(uint64_t a, uint64_t n, int d)
{
    uint32_t i, last;
    if (!hot_span(a, n, &i, &last)) return;
    for (; i <= last; i++) {
        if (d > 0) gpa_hot.pin[i]++;
        else if (gpa_hot.pin[i]) gpa_hot.pin[i]--;
    }
}

int gpa_snap_ok(uint64_t a, uint64_t n)
{
    uint32_t i, last;
    if (!gpa_hot.snap_on || !hot_span(a, n, &i, &last)) return gpa_ptr(a, n) != NULL;
    for (; i <= last; i++) if (!gpa_hot.snap[i]) return 0;
    return 1;
}

/* The same, low RAM only: real-mode BIOS buffers and 32-bit DMA addresses. */
uint8_t *gpa_low(uint64_t a, uint64_t n)
{
    return a <= ram_size && n <= ram_size - a ? ram + a : NULL;
}

/* Is [a, a + n) in low RAM? (The built-in BIOS's long-standing name.) */
int chk(uint64_t a, uint64_t n) { return gpa_low(a, n) != NULL; }

/* Copy between guest RAM and a host buffer. 1 = done, 0 = the range is not
 * all RAM (nothing copied). */
int gpa_read(uint64_t a, void *dst, uint64_t n)
{
    int hot = gpa_is_hot(a);
    if (hot) LOCK();
    const uint8_t *g = gpa_ptr(a, n);
    if (g) memcpy(dst, g, (size_t)n);
    if (hot) UNLOCK();
    return g != NULL;
}
int gpa_write(uint64_t a, const void *src, uint64_t n)
{
    int hot = gpa_is_hot(a);
    if (hot) LOCK();
    uint8_t *g = gpa_ptr(a, n);
    if (g) memcpy(g, src, (size_t)n);
    if (hot) UNLOCK();
    return g != NULL;
}

/* Low RAM at an address vslop chose itself. Never NULL: a range outside RAM
 * here is a vslop bug (or a -m too small for the layout), so stop. */
uint8_t *gpa_fixed(uint64_t a, uint64_t n)
{
    uint8_t *g = gpa_low(a, n);
    if (!g) die("internal: guest RAM range %llX+%llX is outside the %u MB of low RAM",
                (unsigned long long)a, (unsigned long long)n, (unsigned)(ram_size >> 20));
    return g;
}

/* Zero all of guest RAM, low and high (machine reset). */
void gpa_clear_all(void) { memset(ram, 0, (size_t)ram_size + (size_t)ram_high); }

/* The whole host buffer as one blob (low RAM immediately followed by high
 * RAM, as it is laid out in `ram` - not a single guest-address range, since
 * the two are not contiguous in the guest). For snapshots (src/core/vslop_snap.c)
 * only: a dump/restore of everything, not a guest-chosen address. */
uint64_t gpa_total(void) { return (uint64_t)ram_size + ram_high; }
void gpa_save_all(void *dst) { memcpy(dst, ram, (size_t)gpa_total()); }
void gpa_load_all(const void *src) { memcpy(ram, src, (size_t)gpa_total()); }
uint8_t *gpa_ram_span(uint64_t off, uint64_t n)
{
    uint64_t t = gpa_total();
    return off <= t && n <= t - off ? ram + off : NULL;
}

/* Little-endian loads and stores at low guest addresses, for the BIOS and
 * the legacy devices. Checked: outside RAM, loads read as all ones (like an
 * empty bus) and stores are dropped. */
uint8_t  rd8(uint32_t a)  { const uint8_t *g = gpa_low(a, 1); return g ? *g : 0xFF; }
void     wr8(uint32_t a, uint8_t v) { uint8_t *g = gpa_low(a, 1); if (g) *g = v; }
uint16_t rd16(uint32_t a) { uint16_t v = 0xFFFF; const uint8_t *g = gpa_low(a, 2); if (g) memcpy(&v, g, 2); return v; }
void     wr16(uint32_t a, uint16_t v) { uint8_t *g = gpa_low(a, 2); if (g) memcpy(g, &v, 2); }
uint32_t rd32(uint32_t a) { uint32_t v = 0xFFFFFFFFu; const uint8_t *g = gpa_low(a, 4); if (g) memcpy(&v, g, 4); return v; }
void     wr32(uint32_t a, uint32_t v) { uint8_t *g = gpa_low(a, 4); if (g) memcpy(g, &v, 4); }

/* Loads from a host pointer already returned by the functions above. */
uint16_t rd16_p(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
uint32_t rd32_p(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
