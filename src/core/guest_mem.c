/* SPDX-License-Identifier: GPL-3.0-or-later */
/* guest_mem.c - see guest_mem.h. */
#include "core/guest_mem.h"
uint8_t *gpa_ptr(uint64_t a, uint64_t n)
{
    if (a <= ram_size && n <= ram_size - a) return ram + a;
    if (a >= RAM_HIGH_BASE) {
        uint64_t o = a - RAM_HIGH_BASE;
        if (o <= ram_high && n <= ram_high - o) return ram + (uint64_t)ram_size + o;
    }
    return NULL;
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
    const uint8_t *g = gpa_ptr(a, n);
    if (!g) return 0;
    memcpy(dst, g, (size_t)n);
    return 1;
}
int gpa_write(uint64_t a, const void *src, uint64_t n)
{
    uint8_t *g = gpa_ptr(a, n);
    if (!g) return 0;
    memcpy(g, src, (size_t)n);
    return 1;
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

uint8_t *gpa_ram_pages(uint64_t a, uint64_t n, uint64_t *off)
{
    if (!n || (a & (GPA_PAGE - 1)) || (n & (GPA_PAGE - 1))) return NULL;
    uint8_t *g = gpa_ptr(a, n);
    if (!g) return NULL;
    if (off) *off = (uint64_t)(g - ram);
    return g;
}

uint32_t gpa_pfn_runs(const uint64_t *pfn, uint32_t count, GpaRun *runs, uint32_t max_runs)
{
    uint32_t nr = 0;
    if (!count || !max_runs) return 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t off;
        if (pfn[i] > (UINT64_MAX >> 12) || !gpa_ram_pages(pfn[i] << 12, GPA_PAGE, &off)) return 0;
        if (nr && runs[nr - 1].off + runs[nr - 1].bytes == off) { runs[nr - 1].bytes += GPA_PAGE; continue; }
        if (nr == max_runs) return 0;
        runs[nr].off = off; runs[nr].bytes = GPA_PAGE;
        nr++;
    }
    return nr;
}

int gpa_pfn_plan(const uint64_t *pfn, uint32_t count, GpaRun *runs, uint32_t max_runs, uint32_t win_max_x, GpaPlan *p)
{
    memset(p, 0, sizeof *p);
    uint32_t nr = gpa_pfn_runs(pfn, count, runs, max_runs);
    if (!count) return p->kind = GPA_PLAN_REFUSE;
    if (!nr) {   /* not RAM (refuse), or too many runs (copy) */
        for (uint32_t i = 0; i < count; i++)
            if (pfn[i] > (UINT64_MAX >> 12) || !gpa_ram_pages(pfn[i] << 12, GPA_PAGE, NULL)) return p->kind = GPA_PLAN_REFUSE;
        p->kind = GPA_PLAN_COPY; p->bytes = (uint64_t)count * GPA_PAGE;
        return p->kind;
    }
    p->nruns = nr;
    uint64_t lo = runs[0].off, hi = runs[0].off + runs[0].bytes, total = 0;
    for (uint32_t i = 0; i < nr; i++) {
        if (runs[i].off < lo) lo = runs[i].off;
        if (runs[i].off + runs[i].bytes > hi) hi = runs[i].off + runs[i].bytes;
        total += runs[i].bytes;
    }
    if (nr == 1) { p->kind = GPA_PLAN_ONE; p->off = lo; p->bytes = total; return p->kind; }
    /* a page named twice (the window would map it twice) is fine; the
     * window lies inside the RAM buffer (low RAM then high RAM, no gap) */
    uint64_t win = hi - lo;
    if (win_max_x && win / win_max_x <= total && win <= (uint64_t)HOST_RAM_VIEW_PAGES * GPA_PAGE) {
        p->kind = GPA_PLAN_WINDOW; p->off = lo; p->bytes = win;
        return p->kind;
    }
    p->kind = GPA_PLAN_COPY; p->bytes = total;
    return p->kind;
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
