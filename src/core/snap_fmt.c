/* SPDX-License-Identifier: GPL-3.0-or-later */
/* snap_fmt.c - see snap_fmt.h. */
#include "core/snap_fmt.h"

/* Grows b by n bytes and returns a pointer to the new space (uninitialised,
 * for the caller to fill in-place) - lets a large block (RAM) land directly
 * in the output buffer with no separate scratch copy. NULL on allocation
 * failure; b is then safe to free() (left in a consistent, possibly
 * smaller-than-requested state) but must not be used further. */
/* Growth: doubling while small; past SNAP_GROW_EXACT (RAM: gigabytes) the
 * size needed plus an eighth for the device sections after it, so an 8 GB
 * guest's snapshot asks for about 9 GB, not 16. */
#define SNAP_GROW_EXACT (64u << 20)
uint8_t *snap_reserve(SnapBuf *b, size_t n)
{
    if (n > SIZE_MAX / 2 - b->n) return NULL;   /* need and need / 8 below stay in range */
    size_t need = b->n + n;
    if (need > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        if (need > SNAP_GROW_EXACT) c = need + need / 8;
        else while (c < need) c *= 2;
        uint8_t *q = (uint8_t *)realloc(b->p, c);
        if (!q) return NULL;
        b->p = q; b->cap = c;
    }
    uint8_t *at = b->p + b->n;
    b->n += n;
    return at;
}
void snap_put(SnapBuf *b, const void *d, size_t n)
{
    uint8_t *at = snap_reserve(b, n);
    if (!at) { free(b->p); b->p = NULL; b->cap = b->n = 0; return; }   /* caller checks b->p */
    memcpy(at, d, n);
}
void snap_pu8(SnapBuf *b, uint8_t v) { snap_put(b, &v, 1); }
void snap_pu16(SnapBuf *b, uint16_t v) { uint8_t t[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; snap_put(b, t, 2); }
void snap_pu32(SnapBuf *b, uint32_t v)
{ uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; snap_put(b, t, 4); }
void snap_pu64(SnapBuf *b, uint64_t v) { snap_pu32(b, (uint32_t)v); snap_pu32(b, (uint32_t)(v >> 32)); }

/* A section: 4-byte tag, 8-byte length, then that many bytes - written by
 * building the section body into its own SnapBuf first, so its length is
 * known before the header goes out. (RAM is the one section big enough to
 * matter; snap_build() below writes it directly into the output buffer
 * with this same tag+length framing instead of through here, to avoid a
 * redundant copy - see its comment.) */
void snap_section(SnapBuf *out, uint32_t tag, SnapBuf *body)
{
    snap_pu32(out, tag);
    snap_pu64(out, (uint64_t)body->n);
    snap_put(out, body->p, body->n);
    free(body->p);
}
int snap_gu8(SnapRd *r, uint8_t *v) { if (r->bad || r->i + 1 > r->n) { r->bad = 1; return 0; } *v = r->p[r->i++]; return 1; }
int snap_gu16(SnapRd *r, uint16_t *v)
{
    uint8_t a, b;
    if (!snap_gu8(r, &a) || !snap_gu8(r, &b)) return 0;
    *v = (uint16_t)(a | (b << 8)); return 1;
}
int snap_gu32(SnapRd *r, uint32_t *v)
{
    if (r->bad || r->i + 4 > r->n) { r->bad = 1; return 0; }
    *v = (uint32_t)r->p[r->i] | ((uint32_t)r->p[r->i + 1] << 8) | ((uint32_t)r->p[r->i + 2] << 16) | ((uint32_t)r->p[r->i + 3] << 24);
    r->i += 4; return 1;
}
int snap_gu64(SnapRd *r, uint64_t *v)
{
    uint32_t lo, hi;
    if (!snap_gu32(r, &lo) || !snap_gu32(r, &hi)) return 0;
    *v = (uint64_t)lo | ((uint64_t)hi << 32); return 1;
}
int snap_get(SnapRd *r, void *d, size_t n)
{
    if (r->bad || r->i + n > r->n) { r->bad = 1; return 0; }
    memcpy(d, r->p + r->i, n); r->i += n; return 1;
}

/* host_ns()-relative field <-> save-time-independent offset: see the file
 * comment's "Clocks" paragraph. 0 ("nothing scheduled"/"never touched") is
 * never offset, in either direction. */
uint64_t snap_t_save(uint64_t now, uint64_t t) { return t ? now - t : 0; }
uint64_t snap_t_load(uint64_t now, uint64_t off) { return off ? now - off : 0; }
/* Little-endian helpers for a platform filling ev[]. */
void snap_ev_put(CpuState *s, uint64_t v)
{
    if (s->ev_n + 8 > SNAP_EV_MAX) return;
    for (int i = 0; i < 8; i++) s->ev[s->ev_n++] = (uint8_t)(v >> (8 * i));
}
uint64_t snap_ev_get(const CpuState *s, uint32_t *at)
{
    uint64_t v = 0;
    if (*at + 8 > s->ev_n) { *at = s->ev_n + 1; return 0; }   /* *at past the end: the caller sees it as short */
    for (int i = 0; i < 8; i++) v |= (uint64_t)s->ev[*at + i] << (8 * i);
    *at += 8;
    return v;
}
int snap_msr_find(const CpuState *s, uint32_t idx, uint64_t *v)
{
    for (uint32_t i = 0; i < s->nmsr && i < SNAP_MSR_MAX; i++)
        if (s->msr_idx[i] == idx) { *v = s->msr_val[i]; return 1; }
    return 0;
}
void snap_msr_add(CpuState *s, uint32_t idx, uint64_t v)
{
    if (s->nmsr < SNAP_MSR_MAX) { s->msr_idx[s->nmsr] = idx; s->msr_val[s->nmsr] = v; s->nmsr++; }
}
int snap_hv_find(const CpuState *s, uint32_t idx, uint64_t *v)
{
    for (uint32_t i = 0; i < s->hv_n && i < SNAP_HV_MSR_MAX; i++)
        if (s->hv_idx[i] == idx) { *v = s->hv_val[i]; return 1; }
    return 0;
}
void snap_hv_put(CpuState *s, uint32_t idx, uint64_t v)
{
    if (s->hv_n < SNAP_HV_MSR_MAX) { s->hv_idx[s->hv_n] = idx; s->hv_val[s->hv_n] = v; s->hv_n++; }
}
int snap_nx_find(const CpuState *s, uint32_t idx, uint64_t *v)
{
    for (uint32_t i = 0; i < s->nx_n && i < SNAP_NEST_MSR_MAX; i++)
        if (s->nx_idx[i] == idx) { *v = s->nx_val[i]; return 1; }
    return 0;
}
void snap_nx_put(CpuState *s, uint32_t idx, uint64_t v)
{
    if (s->nx_n < SNAP_NEST_MSR_MAX) { s->nx_idx[s->nx_n] = idx; s->nx_val[s->nx_n] = v; s->nx_n++; }
}

void snap_put_seg(SnapBuf *b, const SegState *s)
{ snap_pu16(b, s->selector); snap_pu16(b, s->attrib); snap_pu32(b, s->limit); snap_pu64(b, s->base); }
int snap_get_seg(SnapRd *r, SegState *s)
{ return snap_gu16(r, &s->selector) && snap_gu16(r, &s->attrib) && snap_gu32(r, &s->limit) && snap_gu64(r, &s->base); }

char snap_err[256];
int snap_fail(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(snap_err, sizeof snap_err, fmt, a);
    va_end(a);
    return 0;
}

/* One line per CPU, each written only by its own CPU's thread while the
 * server thread waits for every CPU's answer (control.c's
 * ctl_snap_cpu_all()), read by the server after it. */
static char snap_cpu_err[64][200];
int snap_cpu_fail(int cpu, const char *fmt, ...)
{
    if (cpu < 0 || cpu >= 64) return 0;
    va_list a;
    va_start(a, fmt);
    vsnprintf(snap_cpu_err[cpu], sizeof snap_cpu_err[cpu], fmt, a);
    va_end(a);
    return 0;
}
const char *snap_cpu_why(int cpu) { return cpu >= 0 && cpu < 64 ? snap_cpu_err[cpu] : ""; }
void snap_cpu_why_clear(void) { for (int i = 0; i < 64; i++) snap_cpu_err[i][0] = 0; }

int snap_save_bad;
uint64_t snap_now_ns;
void snap_save_refuse(void) { snap_save_bad = 1; }
void snap_pbytes(SnapBuf *b, const void *p, uint32_t n) { snap_pu32(b, n); snap_put(b, p, n); }
/* Exactly n bytes, length-prefixed (a fixed-size array). */
int snap_gfixed(SnapRd *r, void *d, uint32_t n)
{
    uint32_t got;
    if (!snap_gu32(r, &got) || got != n) return 0;
    return snap_get(r, d, n);
}
