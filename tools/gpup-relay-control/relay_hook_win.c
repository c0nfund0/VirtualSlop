/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * relay_hook_win.c - test1-relay-control's interception (relay_hook_win.h).
 * Import tables of every module but this program and the system's own
 * D3DKMT/loader DLLs are patched by name: D3DKMT* imports (from gdi32 or
 * an API set that leads there), and GetProcAddress/LoadLibrary* so that
 * later lookups and later modules (the user-mode driver) are caught too.
 * The real functions come from gdi32's exports; this program's own import
 * table is never patched, so the relay's D3DKMT calls (gpup_kmt_win.c,
 * GetProcAddress at start) are the real ones.
 *
 * Locks: rl around every relay call (vslop's device lock), ll around the
 * log and the counters, pl around patching. Order: rl, then ll.
 */
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include "relay_hook_win.h"
#include "relay_seam.h"
#include "host/gpup_kmt_win.h"

typedef LONG NTST;
typedef NTST (APIENTRY *KmtFn)(void *);
#define ST_TIMEOUT          0x00000102L
#define ST_DEVICE_REMOVED   ((NTST)0xC00002B6L)
#define ST_NOT_FOUND        ((NTST)0xC000007AL)   /* STATUS_PROCEDURE_NOT_FOUND */

const char *const rh_group_names[RG_COUNT] = { "none", "adapter", "device", "alloc", "sync", "submit" };
static CRITICAL_SECTION rl, ll, pl;
static FILE *lg;
static int g_level;
static uint32_t g_hi, g_lo;
static uint8_t g_guid[80];
static int g_have_guid;
static volatile LONG g_stop;
static int g_escpid;
#define QPASS_MAX 16
static uint32_t qpass[QPASS_MAX];
static unsigned nqpass;
static unsigned n_dropped;
static HANDLE g_poll;

/* ---- the hooked calls */
#define HOOKS(X) \
    X(OpenAdapterFromLuid, RG_NONE) X(EnumAdapters2, RG_NONE) X(EnumAdapters3, RG_NONE) X(OpenAdapterFromHdc, RG_NONE) \
    X(OpenAdapterFromGdiDisplayName, RG_NONE) X(OpenAdapterFromDeviceName, RG_NONE) X(CloseAdapter, RG_NONE) \
    X(QueryAdapterInfo, RG_ADAPTER) X(Escape, RG_ADAPTER) \
    X(CreateDevice, RG_DEVICE) X(DestroyDevice, RG_DEVICE) X(CreateContextVirtual, RG_DEVICE) X(DestroyContext, RG_DEVICE) \
    X(SetContextSchedulingPriority, RG_DEVICE) X(CreateContext, RG_DEVICE) \
    X(CreatePagingQueue, RG_ALLOC) X(DestroyPagingQueue, RG_ALLOC) X(CreateAllocation2, RG_ALLOC) X(CreateAllocation, RG_ALLOC) \
    X(DestroyAllocation2, RG_ALLOC) X(DestroyAllocation, RG_ALLOC) X(MapGpuVirtualAddress, RG_ALLOC) X(ReserveGpuVirtualAddress, RG_ALLOC) \
    X(FreeGpuVirtualAddress, RG_ALLOC) X(UpdateGpuVirtualAddress, RG_ALLOC) X(MakeResident, RG_ALLOC) X(Evict, RG_ALLOC) \
    X(Lock2, RG_ALLOC) X(Unlock2, RG_ALLOC) \
    X(CreateSynchronizationObject2, RG_SYNC) X(CreateSynchronizationObject, RG_SYNC) X(DestroySynchronizationObject, RG_SYNC) \
    X(WaitForSynchronizationObjectFromCpu, RG_SYNC) X(SignalSynchronizationObjectFromCpu, RG_SYNC) \
    X(WaitForSynchronizationObjectFromGpu, RG_SYNC) X(SignalSynchronizationObjectFromGpu, RG_SYNC) \
    X(SignalSynchronizationObjectFromGpu2, RG_SYNC) X(SignalSynchronizationObject2, RG_SYNC) \
    X(SubmitCommand, RG_SUBMIT) X(SubmitCommandToHwQueue, RG_SUBMIT) X(CreateHwQueue, RG_SUBMIT)
#define X_ENUM(n, g) H_##n,
enum { HOOKS(X_ENUM) H_COUNT };
#define X_DECL(n, g) static NTST APIENTRY h_##n(void *p);
HOOKS(X_DECL)
#define X_ROW(n, g) { "D3DKMT" #n, g, (void *)h_##n },
static const struct { const char *name; int group; void *hook; } hooks[H_COUNT] = { HOOKS(X_ROW) };
static KmtFn real[H_COUNT];
static FARPROC (WINAPI *real_gpa)(HMODULE, LPCSTR);

/* ---- the log and the counters */
static unsigned seq;
static struct { unsigned relayed, passed, refused; char first[480]; } gs[RG_COUNT];
static unsigned n_sub, n_sub_rel, n_sub_fused, n_coverage, n_patched;
static struct { uint32_t st; unsigned n; } sub_st[16];
static unsigned n_sub_st;

static uint64_t fnv_add(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}
#define FNV0 1469598103934665603ull
static uint64_t fnv(uint64_t a, uint32_t n) { return a && n ? fnv_add(FNV0, (const void *)(uintptr_t)a, n) : 0; }
static void *P(uint64_t a) { return (void *)(uintptr_t)a; }
static const char *hex64(uint64_t a, uint32_t n, char *b)   /* the first 64 bytes, b: 140 bytes */
{
    const uint8_t *p = P(a);
    unsigned k = 0;
    b[0] = 0;
    for (uint32_t i = 0; p && i < n && i < 64; i++) k += (unsigned)sprintf(b + k, "%s%02X", i && !(i % 8) ? " " : "", p[i]);
    return b;
}

static void relay_line(const char *line)   /* dev_gpupv.c's log (rl held) */
{
    EnterCriticalSection(&ll);
    /* the context private data dumps carry the process's command line,
     * paths and the user's SID (run 1): not written; hashes stay */
    if (strstr(line, "CREATECONTEXTVIRTUAL private data +")) n_dropped++;
    else if (lg) fprintf(lg, "    relay: %s\n", line);
    LeaveCriticalSection(&ll);
}
static void logc(int h, int group, int rel, NTST st, const char *extra, uint32_t plen, uint64_t hb, uint64_t ha, const char *why)
{
    EnterCriticalSection(&ll);
    seq++;
    if (lg) {
        fprintf(lg, "#%u t%lu %s [%s] %s st=0x%08lX", seq, (unsigned long)GetCurrentThreadId(), hooks[h].name, rh_group_names[group],
                rel ? "RELAY" : "pass", (unsigned long)st);
        if (plen) fprintf(lg, " priv=%u fnv1a %016llx -> %016llx", (unsigned)plen, (unsigned long long)hb, (unsigned long long)ha);
        if (extra && *extra) fprintf(lg, " %s", extra);
        if (why && *why) fprintf(lg, " | %s", why);
        fputc('\n', lg);
        fflush(lg);
    }
    if (rel) {
        gs[group].relayed++;
        if (st < 0) {
            if (!gs[group].refused++)
                snprintf(gs[group].first, sizeof gs[group].first, "#%u %s st=0x%08lX%s%s", seq, hooks[h].name, (unsigned long)st,
                         why && *why ? ": " : "", why ? why : "");
        }
    } else gs[group].passed++;
    if (extra && strstr(extra, "COVERAGE")) n_coverage++;
    LeaveCriticalSection(&ll);
}
static void sub_note(NTST st, int rel, int fused)
{
    EnterCriticalSection(&ll);
    n_sub++;
    n_sub_rel += rel != 0;
    n_sub_fused += fused != 0;
    unsigned i = 0;
    while (i < n_sub_st && sub_st[i].st != (uint32_t)st) i++;
    if (i < n_sub_st) sub_st[i].n++;
    else if (n_sub_st < 16) { sub_st[n_sub_st].st = (uint32_t)st; sub_st[n_sub_st++].n = 1; }
    LeaveCriticalSection(&ll);
}

/* ---- which adapter a handle is: the target's opens are noted; others
 * are asked for their unique GUID once (the real QueryAdapterInfo) */
#define AD_CACHE 64
static struct { uint32_t h; int yes; } adc[AD_CACHE];
static unsigned nadc;
static void ad_note(uint32_t h, LUID l)
{
    EnterCriticalSection(&ll);
    int yes = l.LowPart == g_lo && (uint32_t)l.HighPart == g_hi;
    unsigned i = 0;
    while (i < nadc && adc[i].h != h) i++;
    if (i == nadc && nadc < AD_CACHE) nadc++;
    if (i < AD_CACHE) { adc[i].h = h; adc[i].yes = yes; }
    LeaveCriticalSection(&ll);
}
static void ad_forget(uint32_t h)
{
    EnterCriticalSection(&ll);
    for (unsigned i = 0; i < nadc; i++) if (adc[i].h == h) { adc[i] = adc[--nadc]; break; }
    LeaveCriticalSection(&ll);
}
static int is_target(uint32_t h)
{
    EnterCriticalSection(&ll);
    for (unsigned i = 0; i < nadc; i++) if (adc[i].h == h) { int y = adc[i].yes; LeaveCriticalSection(&ll); return y; }
    LeaveCriticalSection(&ll);
    int yes = 0;
    if (g_have_guid && real[H_QueryAdapterInfo]) {
        uint8_t gd[80];
        memset(gd, 0, sizeof gd);
        RkQai q = { h, 60, (uint64_t)(uintptr_t)gd, sizeof gd, 0 };   /* QUERY_ADAPTER_UNIQUE_GUID */
        yes = real[H_QueryAdapterInfo](&q) >= 0 && !memcmp(gd, g_guid, sizeof gd);
    }
    EnterCriticalSection(&ll);
    if (nadc < AD_CACHE) { adc[nadc].h = h; adc[nadc++].yes = yes; }
    LeaveCriticalSection(&ll);
    return yes;
}
static int mapped(uint32_t h, int type)
{
    if (!h) return 0;
    EnterCriticalSection(&rl);
    int m = rs_map_get(h, type) != 0;
    LeaveCriticalSection(&rl);
    return m;
}
static int on(int group) { return g_level >= group; }
#define CALL_REAL(n) (real[H_##n] ? real[H_##n](p) : ST_NOT_FOUND)
/* a relayed call: under the relay's lock, its reason copied */
#define RELAY(expr) do { const char *w_ = ""; EnterCriticalSection(&rl); st = (expr); snprintf(wb, sizeof wb, "%s", w_); \
                         LeaveCriticalSection(&rl); } while (0)
#define WHY (&w_)

/* ---- adapters: always passed (a guest's own dxgkrnl opens them), the target's noted */
static NTST APIENTRY h_OpenAdapterFromLuid(void *p)
{
    NTST st = CALL_REAL(OpenAdapterFromLuid);
    struct { LUID l; UINT h; } *o = p;
    if (st >= 0) ad_note(o->h, o->l);
    logc(H_OpenAdapterFromLuid, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}
typedef struct { UINT h; LUID l; ULONG sources; BOOL precise; } AdInfo;
static void note_list(const AdInfo *a, ULONG n) { for (ULONG i = 0; a && i < n && i < 64; i++) ad_note(a[i].h, a[i].l); }
static NTST APIENTRY h_EnumAdapters2(void *p)
{
    NTST st = CALL_REAL(EnumAdapters2);
    struct { ULONG n; AdInfo *a; } *e = p;
    if (st >= 0) note_list(e->a, e->n);
    logc(H_EnumAdapters2, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}
static NTST APIENTRY h_EnumAdapters3(void *p)
{
    NTST st = CALL_REAL(EnumAdapters3);
    struct { UINT filter; ULONG n; AdInfo *a; } *e = p;
    if (st >= 0) note_list(e->a, e->n);
    logc(H_EnumAdapters3, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}
static NTST APIENTRY h_OpenAdapterFromHdc(void *p)
{
    NTST st = CALL_REAL(OpenAdapterFromHdc);
    struct { HDC dc; UINT h; LUID l; UINT src; } *o = p;
    if (st >= 0) ad_note(o->h, o->l);
    logc(H_OpenAdapterFromHdc, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}
static NTST APIENTRY h_OpenAdapterFromGdiDisplayName(void *p)
{
    NTST st = CALL_REAL(OpenAdapterFromGdiDisplayName);
    struct { WCHAR name[32]; UINT h; LUID l; UINT src; } *o = p;
    if (st >= 0) ad_note(o->h, o->l);
    logc(H_OpenAdapterFromGdiDisplayName, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}
static NTST APIENTRY h_OpenAdapterFromDeviceName(void *p)
{
    NTST st = CALL_REAL(OpenAdapterFromDeviceName);
    struct { const WCHAR *name; UINT h; LUID l; } *o = p;
    if (st >= 0) ad_note(o->h, o->l);
    logc(H_OpenAdapterFromDeviceName, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}
static NTST APIENTRY h_CloseAdapter(void *p)
{
    UINT h = *(UINT *)p;
    NTST st = CALL_REAL(CloseAdapter);
    if (st >= 0) ad_forget(h);
    logc(H_CloseAdapter, RG_NONE, 0, st, "", 0, 0, 0, "");
    return st;
}

/* ---- group 1: adapter */
static NTST APIENTRY h_QueryAdapterInfo(void *p)
{
    RkQai *q = p;
    char ex[48], wb[400] = "";
    snprintf(ex, sizeof ex, "type=%u", (unsigned)q->type);
    uint64_t hb = fnv(q->data, q->size);
    int pass = 0;
    for (unsigned i = 0; i < nqpass; i++) pass |= qpass[i] == q->type;
    int rel = on(RG_ADAPTER) && !pass && gpupv_qai_known(q->type) && is_target(q->hAdapter);
    char hin[140] = "", hout[140];
    if (q->type == 48 || pass) {   /* QUERYREGISTRY, or a type held back: the bytes both ways */
        hex64(q->data, q->size, hin);
        if (pass && on(RG_ADAPTER)) snprintf(ex, sizeof ex, "type=%u (--qai-passthrough)", (unsigned)q->type);
    }
    NTST st;
    if (rel) RELAY(rk_qai(q, WHY));
    else st = CALL_REAL(QueryAdapterInfo);
    logc(H_QueryAdapterInfo, RG_ADAPTER, rel, st, ex, q->size, hb, fnv(q->data, q->size), wb);
    if (hin[0]) {
        EnterCriticalSection(&ll);
        if (lg) fprintf(lg, "    type %u in:  %s\n    type %u out: %s\n", (unsigned)q->type, hin, (unsigned)q->type, hex64(q->data, q->size, hout));
        LeaveCriticalSection(&ll);
    }
    return st;
}
static NTST APIENTRY h_Escape(void *p)
{
    RkEscape *e = p;
    char ex[64], wb[400] = "";
    int group = e->hDevice || e->hContext ? RG_DEVICE : RG_ADAPTER;
    snprintf(ex, sizeof ex, "type=%u code=0x%08X", (unsigned)e->type, e->priv_len >= 20 && e->priv ? *(const uint32_t *)P(e->priv + 16) : 0u);
    uint64_t hb = fnv(e->priv, e->priv_len);
    int rel = on(group) && e->type == 0 && is_target(e->hAdapter) && (!e->hDevice || mapped(e->hDevice, GPV_GO_DEVICE)) &&
              (!e->hContext || mapped(e->hContext, GPV_GO_CONTEXT));
    char hin[140], hout[140];
    hex64(e->priv, e->priv_len, hin);
    NTST st;
    if (rel) RELAY(rk_escape(e, WHY));
    else st = CALL_REAL(Escape);
    logc(H_Escape, group, rel, st, ex, e->priv_len, hb, fnv(e->priv, e->priv_len), wb);
    if (e->priv_len <= 128) {   /* small control blocks only (larger ones may carry names and paths) */
        EnterCriticalSection(&ll);
        if (lg) fprintf(lg, "    escape in:  %s\n    escape out: %s\n", hin, hex64(e->priv, e->priv_len, hout));
        LeaveCriticalSection(&ll);
    }
    return st;
}

/* ---- group 2: device, contexts */
static NTST APIENTRY h_CreateDevice(void *p)
{
    RkCreateDevice *d = p;
    char wb[400] = "", ex[48];
    int rel = on(RG_DEVICE) && is_target((uint32_t)d->hAdapter);
    NTST st;
    if (rel) RELAY(rk_create_device(d, WHY));
    else st = CALL_REAL(CreateDevice);
    snprintf(ex, sizeof ex, "flags=0x%X device=0x%X", (unsigned)d->flags, st >= 0 ? (unsigned)d->hDevice : 0u);
    logc(H_CreateDevice, RG_DEVICE, rel, st, ex, 0, 0, 0, wb);
    return st;
}
/* a destroy of one handle: relayed when the relay made the object */
#define DESTROY_ONE(n, group, type, fn) \
    static NTST APIENTRY h_##n(void *p) \
    { \
        UINT h = *(UINT *)p; \
        char wb[400] = "", ex[32]; \
        int rel = on(group) && mapped(h, type); \
        NTST st; \
        if (rel) RELAY(fn(h, WHY)); \
        else st = CALL_REAL(n); \
        snprintf(ex, sizeof ex, "handle=0x%X", (unsigned)h); \
        logc(H_##n, group, rel, st, ex, 0, 0, 0, wb); \
        return st; \
    }
DESTROY_ONE(DestroyDevice, RG_DEVICE, GPV_GO_DEVICE, rk_destroy_device)
DESTROY_ONE(DestroyContext, RG_DEVICE, GPV_GO_CONTEXT, rk_destroy_context)
DESTROY_ONE(DestroyPagingQueue, RG_ALLOC, GPV_GO_PAGINGQUEUE, rk_destroy_pq)
DESTROY_ONE(DestroySynchronizationObject, RG_SYNC, GPV_GO_SYNC, rk_destroy_sync)
static NTST APIENTRY h_CreateContextVirtual(void *p)
{
    RkCreateCtx *c = p;
    char wb[400] = "", ex[96];
    uint64_t hb = fnv(c->priv, c->priv_len);
    int rel = on(RG_DEVICE) && mapped(c->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_create_context(c, WHY));
    else st = CALL_REAL(CreateContextVirtual);
    snprintf(ex, sizeof ex, "node=%u affinity=0x%X flags=0x%X hint=%u context=0x%X", (unsigned)c->node, (unsigned)c->affinity, (unsigned)c->flags,
             (unsigned)c->hint, st >= 0 ? (unsigned)c->hContext : 0u);
    logc(H_CreateContextVirtual, RG_DEVICE, rel, st, ex, c->priv_len, hb, fnv(c->priv, c->priv_len), wb);
    return st;
}
static NTST APIENTRY h_SetContextSchedulingPriority(void *p)
{
    RkCtxPrio *c = p;
    char wb[400] = "";
    int rel = on(RG_DEVICE) && mapped(c->hContext, GPV_GO_CONTEXT);
    NTST st;
    if (rel) RELAY(rk_ctx_prio(c, WHY));
    else st = CALL_REAL(SetContextSchedulingPriority);
    logc(H_SetContextSchedulingPriority, RG_DEVICE, rel, st, "", 0, 0, 0, wb);
    return st;
}
/* passed always: no command in the relay; COVERAGE when the object is the relay's */
#define PASS_NOTE(n, group, cond, what) \
    static NTST APIENTRY h_##n(void *p) \
    { \
        int cov = (cond); \
        NTST st = CALL_REAL(n); \
        logc(H_##n, group, 0, st, cov ? "COVERAGE: " what : "", 0, 0, 0, ""); \
        return st; \
    }
PASS_NOTE(CreateContext, RG_DEVICE, on(RG_DEVICE) && mapped(*(UINT *)p, GPV_GO_DEVICE), "a legacy context on a relayed device (no relay command)")
PASS_NOTE(UpdateGpuVirtualAddress, RG_ALLOC, on(RG_ALLOC), "UpdateGpuVirtualAddress has no relay command")
PASS_NOTE(CreateHwQueue, RG_SUBMIT, on(RG_SUBMIT), "hardware queues have no relay command")

/* ---- group 3: allocations, GPU VA, residency */
static NTST APIENTRY h_CreatePagingQueue(void *p)
{
    RkCreatePq *q = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && mapped(q->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_create_pq(q, WHY));
    else st = CALL_REAL(CreatePagingQueue);
    logc(H_CreatePagingQueue, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
/* the private data of an allocation call, all of it; v1: D3DDDI_ALLOCATIONINFO (40 bytes) infos */
static uint64_t alloc_hash_v(const RkCreateAlloc *c, uint32_t *len, int v1)
{
    uint64_t h = FNV0;
    *len = c->runtime_len + c->priv_len;
    if (c->runtime && c->runtime_len) h = fnv_add(h, P(c->runtime), c->runtime_len);
    if (c->priv && c->priv_len) h = fnv_add(h, P(c->priv), c->priv_len);
    for (uint32_t i = 0; c->info && i < c->count && i < 256; i++) {
        uint64_t pp; uint32_t pn;
        if (v1) { const RkAllocInfo1 *a = (const RkAllocInfo1 *)P(c->info) + i; pp = a->priv; pn = a->priv_len; }
        else { const RkAllocInfo2 *a = (const RkAllocInfo2 *)P(c->info) + i; pp = a->priv; pn = a->priv_len; }
        if (pp && pn) { h = fnv_add(h, P(pp), pn); *len += pn; }
    }
    return h;
}
static uint64_t alloc_hash(const RkCreateAlloc *c, uint32_t *len) { return alloc_hash_v(c, len, 0); }
static NTST APIENTRY h_CreateAllocation(void *p)
{
    RkCreateAlloc *c = p;
    char wb[400] = "", ex[96];
    uint32_t plen, pl2;
    uint64_t hb = alloc_hash_v(c, &plen, 1);
    int rel = on(RG_ALLOC) && mapped(c->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_create_alloc_v1(c, WHY));   /* as v2, the one VMBus form */
    else st = CALL_REAL(CreateAllocation);
    snprintf(ex, sizeof ex, "v1 count=%u flags=0x%X", (unsigned)c->count, (unsigned)c->flags);
    logc(H_CreateAllocation, RG_ALLOC, rel, st, ex, plen, hb, alloc_hash_v(c, &pl2, 1), wb);
    return st;
}
static NTST APIENTRY h_CreateAllocation2(void *p)
{
    RkCreateAlloc *c = p;
    char wb[400] = "", ex[96];
    uint32_t plen;
    uint64_t hb = alloc_hash(c, &plen);
    int rel = on(RG_ALLOC) && mapped(c->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_create_alloc(c, WHY));
    else st = CALL_REAL(CreateAllocation2);
    snprintf(ex, sizeof ex, "count=%u flags=0x%X", (unsigned)c->count, (unsigned)c->flags);
    uint32_t pl2;
    logc(H_CreateAllocation2, RG_ALLOC, rel, st, ex, plen, hb, alloc_hash(c, &pl2), wb);
    return st;
}
static NTST APIENTRY h_DestroyAllocation2(void *p)
{
    RkDestroyAlloc2 *d = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && mapped(d->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_destroy_alloc(d, 0, WHY));
    else st = CALL_REAL(DestroyAllocation2);
    logc(H_DestroyAllocation2, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_DestroyAllocation(void *p)
{
    RkDestroyAlloc2 *d = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && mapped(d->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_destroy_alloc(d, 1, WHY));
    else st = CALL_REAL(DestroyAllocation);
    logc(H_DestroyAllocation, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_MapGpuVirtualAddress(void *p)
{
    RkMapVa *m = p;
    char wb[400] = "", ex[96];
    int rel = on(RG_ALLOC) && mapped(m->pq, GPV_GO_PAGINGQUEUE);
    NTST st;
    if (rel) RELAY(rk_map_va(m, WHY));
    else st = CALL_REAL(MapGpuVirtualAddress);
    snprintf(ex, sizeof ex, "pages=%llu va=0x%llX", (unsigned long long)m->size, (unsigned long long)m->va);
    logc(H_MapGpuVirtualAddress, RG_ALLOC, rel, st, ex, 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_ReserveGpuVirtualAddress(void *p)
{
    RkReserveVa *r = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && (mapped(r->adapter, GPV_GO_PAGINGQUEUE) || is_target(r->adapter));
    NTST st;
    if (rel) RELAY(rk_reserve_va(r, WHY));
    else st = CALL_REAL(ReserveGpuVirtualAddress);
    logc(H_ReserveGpuVirtualAddress, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_FreeGpuVirtualAddress(void *p)
{
    RkFreeVa *f = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && is_target(f->adapter);
    NTST st;
    if (rel) RELAY(rk_free_va(f, WHY));
    else st = CALL_REAL(FreeGpuVirtualAddress);
    logc(H_FreeGpuVirtualAddress, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_MakeResident(void *p)
{
    RkMakeResident *m = p;
    char wb[400] = "", ex[48];
    int rel = on(RG_ALLOC) && mapped(m->pq, GPV_GO_PAGINGQUEUE);
    NTST st;
    if (rel) RELAY(rk_make_resident(m, WHY));
    else st = CALL_REAL(MakeResident);
    snprintf(ex, sizeof ex, "count=%u fence=%llu", (unsigned)m->count, (unsigned long long)m->fence);
    logc(H_MakeResident, RG_ALLOC, rel, st, ex, 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_Evict(void *p)
{
    RkEvict *e = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && mapped(e->dev, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_evict(e, WHY));
    else st = CALL_REAL(Evict);
    logc(H_Evict, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_Lock2(void *p)
{
    RkLock2 *l = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && mapped(l->dev, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_lock2(l, WHY));
    else st = CALL_REAL(Lock2);
    logc(H_Lock2, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_Unlock2(void *p)
{
    RkUnlock2 *u = p;
    char wb[400] = "";
    int rel = on(RG_ALLOC) && mapped(u->dev, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_unlock2(u, WHY));
    else st = CALL_REAL(Unlock2);
    logc(H_Unlock2, RG_ALLOC, rel, st, "", 0, 0, 0, wb);
    return st;
}

/* ---- group 4: sync objects */
static NTST APIENTRY h_CreateSynchronizationObject2(void *p)
{
    RkCreateSync2 *s = p;
    char wb[400] = "", ex[48];
    int rel = on(RG_SYNC) && mapped(s->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_create_sync(s, WHY));
    else st = CALL_REAL(CreateSynchronizationObject2);
    snprintf(ex, sizeof ex, "type=%u flags=0x%X", (unsigned)s->type, (unsigned)s->flags);
    logc(H_CreateSynchronizationObject2, RG_SYNC, rel, st, ex, 0, 0, 0, wb);
    return st;
}
static NTST APIENTRY h_CreateSynchronizationObject(void *p)
{
    RkCreateSync1 *s = p;
    char wb[400] = "", ex[48];
    int rel = on(RG_SYNC) && mapped(s->hDevice, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_create_sync_v1(s, WHY));   /* as v2 with no flags */
    else st = CALL_REAL(CreateSynchronizationObject);
    snprintf(ex, sizeof ex, "v1 type=%u", (unsigned)s->type);
    logc(H_CreateSynchronizationObject, RG_SYNC, rel, st, ex, 0, 0, 0, wb);
    return st;
}
/* CPU waits answered later by the relay's SIGNALGUESTEVENT: the caller's
 * event set from the poll thread, or the caller blocked here */
#define ASYNC_MAX 256
static struct { uint64_t tok; HANDLE ev; } asy[ASYNC_MAX];
static unsigned nasy;
static NTST block_on(uint64_t tok, char *wb, size_t wbn)
{
    DWORD t0 = GetTickCount();
    for (;;) {
        EnterCriticalSection(&rl);
        rs_poll();
        int got = rs_event_take(tok);
        if (!got && GetTickCount() - t0 > 60000) {
            rs_event_forget(tok);
            LeaveCriticalSection(&rl);
            snprintf(wb, wbn, "no SIGNALGUESTEVENT within 60 s");
            return ST_TIMEOUT;
        }
        LeaveCriticalSection(&rl);
        if (got) return 0;
        Sleep(1);
    }
}
static NTST APIENTRY h_WaitForSynchronizationObjectFromCpu(void *p)
{
    RkWaitCpu *w = p;
    char wb[400] = "";
    int rel = on(RG_SYNC) && mapped(w->dev, GPV_GO_DEVICE);
    NTST st;
    if (!rel) {
        st = CALL_REAL(WaitForSynchronizationObjectFromCpu);
        logc(H_WaitForSynchronizationObjectFromCpu, RG_SYNC, 0, st, "", 0, 0, 0, "");
        return st;
    }
    uint64_t tok = 0;
    RELAY(rk_wait_cpu(w, &tok, WHY));
    const char *how = "";
    if (st >= 0 && tok) {
        int queued = 0;
        if (w->event) {
            EnterCriticalSection(&rl);
            if (nasy < ASYNC_MAX) { asy[nasy].tok = tok; asy[nasy++].ev = (HANDLE)(uintptr_t)w->event; queued = 1; }
            LeaveCriticalSection(&rl);
        }
        if (queued) how = "async: the caller's event is set when the relay signals";
        else {
            st = block_on(tok, wb, sizeof wb);
            if (st >= 0 && w->event) SetEvent((HANDLE)(uintptr_t)w->event);
            how = "waited for the relay's signal";
        }
    }
    logc(H_WaitForSynchronizationObjectFromCpu, RG_SYNC, 1, st, how, 0, 0, 0, wb);
    return st;
}
#define SYNC_CTX(n, type, ctxh, fn) \
    static NTST APIENTRY h_##n(void *p) \
    { \
        type *s = p; \
        char wb[400] = ""; \
        int rel = on(RG_SYNC) && mapped((ctxh), GPV_GO_CONTEXT); \
        NTST st; \
        if (rel) RELAY(fn(s, WHY)); \
        else st = CALL_REAL(n); \
        logc(H_##n, RG_SYNC, rel, st, "", 0, 0, 0, wb); \
        return st; \
    }
SYNC_CTX(WaitForSynchronizationObjectFromGpu, RkWaitGpu, s->ctx, rk_wait_gpu)
SYNC_CTX(SignalSynchronizationObjectFromGpu, RkWaitGpu, s->ctx, rk_signal_gpu)
SYNC_CTX(SignalSynchronizationObjectFromGpu2, RkSignalGpu2, s->nbc && s->bc ? *(const uint32_t *)P(s->bc) : 0u, rk_signal_gpu2)
SYNC_CTX(SignalSynchronizationObject2, RkSignal2, s->ctx, rk_signal2)
static NTST APIENTRY h_SignalSynchronizationObjectFromCpu(void *p)
{
    RkSignalCpu *s = p;
    char wb[400] = "";
    int rel = on(RG_SYNC) && mapped(s->dev, GPV_GO_DEVICE);
    NTST st;
    if (rel) RELAY(rk_signal_cpu(s, WHY));
    else st = CALL_REAL(SignalSynchronizationObjectFromCpu);
    logc(H_SignalSynchronizationObjectFromCpu, RG_SYNC, rel, st, "", 0, 0, 0, wb);
    return st;
}

/* ---- group 5: submissions; the fuse holds for every submission */
static NTST APIENTRY h_SubmitCommand(void *p)
{
    RkSubmit *s = p;
    char wb[400] = "", ex[160];
    uint64_t hb = fnv(s->priv, s->priv_len);
    snprintf(ex, sizeof ex, "va=0x%llX len=0x%X flags=0x%X contexts=%u context=0x%X%s history=%u", (unsigned long long)s->cmdbuf,
             (unsigned)s->length, (unsigned)s->flags, (unsigned)s->nctx, s->nctx ? (unsigned)s->ctx[0] : 0u,
             s->nctx && mapped(s->ctx[0], GPV_GO_CONTEXT) ? " (the relay's)" : "", (unsigned)s->nhist);
    NTST st;
    EnterCriticalSection(&rl);
    int fused = rk_fuse_blown();
    LeaveCriticalSection(&rl);
    if (fused) {
        sub_note(ST_DEVICE_REMOVED, 0, 1);
        logc(H_SubmitCommand, RG_SUBMIT, 0, ST_DEVICE_REMOVED, ex, s->priv_len, hb, hb, "not forwarded: the fuse (a device-removed answer came earlier)");
        return ST_DEVICE_REMOVED;
    }
    int rel = on(RG_SUBMIT) && s->nctx && mapped(s->ctx[0], GPV_GO_CONTEXT);
    if (rel) RELAY(rk_submit(s, WHY));
    else {
        st = CALL_REAL(SubmitCommand);
        EnterCriticalSection(&rl);
        rk_fuse_note(st);
        LeaveCriticalSection(&rl);
    }
    sub_note(st, rel, 0);
    logc(H_SubmitCommand, RG_SUBMIT, rel, st, ex, s->priv_len, hb, fnv(s->priv, s->priv_len), wb);
    return st;
}
static NTST APIENTRY h_SubmitCommandToHwQueue(void *p)
{
    EnterCriticalSection(&rl);
    int fused = rk_fuse_blown();
    LeaveCriticalSection(&rl);
    if (fused) {
        sub_note(ST_DEVICE_REMOVED, 0, 1);
        logc(H_SubmitCommandToHwQueue, RG_SUBMIT, 0, ST_DEVICE_REMOVED, "", 0, 0, 0, "not forwarded: the fuse");
        return ST_DEVICE_REMOVED;
    }
    NTST st = CALL_REAL(SubmitCommandToHwQueue);
    EnterCriticalSection(&rl);
    rk_fuse_note(st);
    LeaveCriticalSection(&rl);
    sub_note(st, 0, 0);
    logc(H_SubmitCommandToHwQueue, RG_SUBMIT, 0, st, on(RG_SUBMIT) ? "COVERAGE: hardware-queue submissions have no relay command" : "", 0, 0, 0, "");
    return st;
}

/* ---- every other D3DKMT* import: passed through, logged (a failure while
 * the relay holds objects may be a handle the relay made, used by a call
 * it has no command for: the log line says so) */
#define NX 96
static struct { char name[64]; KmtFn real; } xs[NX];
static unsigned nxs;
static NTST other_call(unsigned i, void *p)
{
    NTST st = xs[i].real(p);
    EnterCriticalSection(&ll);
    seq++;
    if (lg) {
        fprintf(lg, "#%u t%lu %s [unlisted] pass st=0x%08lX%s\n", seq, (unsigned long)GetCurrentThreadId(), xs[i].name, (unsigned long)st,
                st < 0 && g_level >= RG_DEVICE ? " COVERAGE?: an unlisted call failed while the relay holds objects" : "");
        fflush(lg);
    }
    gs[RG_NONE].passed++;
    if (st < 0 && g_level >= RG_DEVICE) n_coverage++;
    LeaveCriticalSection(&ll);
    return st;
}
#define XS1(a, k, b) static NTST APIENTRY x_##a##k(void *p) { return other_call((b) + k, p); }
#define XS8(a, b) XS1(a, 0, b) XS1(a, 1, b) XS1(a, 2, b) XS1(a, 3, b) XS1(a, 4, b) XS1(a, 5, b) XS1(a, 6, b) XS1(a, 7, b)
XS8(a, 0) XS8(b, 8) XS8(c, 16) XS8(d, 24) XS8(e, 32) XS8(f, 40) XS8(g, 48) XS8(h, 56) XS8(i, 64) XS8(j, 72) XS8(k, 80) XS8(l, 88)
#define XP8(a) x_##a##0, x_##a##1, x_##a##2, x_##a##3, x_##a##4, x_##a##5, x_##a##6, x_##a##7,
static NTST (APIENTRY *const xstub[NX])(void *) = { XP8(a) XP8(b) XP8(c) XP8(d) XP8(e) XP8(f) XP8(g) XP8(h) XP8(i) XP8(j) XP8(k) XP8(l) };
static void *other_hook(const char *fn)   /* pl held */
{
    for (unsigned i = 0; i < nxs; i++) if (!strcmp(xs[i].name, fn)) return (void *)xstub[i];
    if (nxs >= NX || strlen(fn) >= sizeof xs[0].name) return NULL;
    HMODULE g = GetModuleHandleW(L"gdi32.dll");
    KmtFn r = g ? (KmtFn)(void (*)(void))real_gpa(g, fn) : NULL;
    if (!r) return NULL;
    strcpy(xs[nxs].name, fn);
    xs[nxs].real = r;
    return (void *)xstub[nxs++];
}

/* ---- the import tables */
static void *hook_named(const char *fn)
{
    if (strncmp(fn, "D3DKMT", 6)) return NULL;
    for (int i = 0; i < H_COUNT; i++) if (!strcmp(fn, hooks[i].name)) return real[i] ? hooks[i].hook : NULL;
    EnterCriticalSection(&pl);
    void *h = other_hook(fn);
    LeaveCriticalSection(&pl);
    return h;
}
static FARPROC WINAPI h_GetProcAddress(HMODULE m, LPCSTR name)
{
    FARPROC f = real_gpa(m, name);
    if (f && ((uintptr_t)name >> 16)) {
        void *h = hook_named(name);
        if (h) {
            EnterCriticalSection(&ll);
            if (lg) fprintf(lg, "GetProcAddress(%s): answered with the hook\n", name);
            LeaveCriticalSection(&ll);
            return (FARPROC)h;
        }
    }
    return f;
}
static HMODULE WINAPI h_LoadLibraryA(LPCSTR n) { HMODULE m = LoadLibraryA(n); rh_rescan(); return m; }
static HMODULE WINAPI h_LoadLibraryW(LPCWSTR n) { HMODULE m = LoadLibraryW(n); rh_rescan(); return m; }
static HMODULE WINAPI h_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl) { HMODULE m = LoadLibraryExA(n, f, fl); rh_rescan(); return m; }
static HMODULE WINAPI h_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl) { HMODULE m = LoadLibraryExW(n, f, fl); rh_rescan(); return m; }
static void *hook_for(const char *fn)
{
    if (!strcmp(fn, "GetProcAddress")) return (void *)h_GetProcAddress;
    if (!strcmp(fn, "LoadLibraryA")) return (void *)h_LoadLibraryA;
    if (!strcmp(fn, "LoadLibraryW")) return (void *)h_LoadLibraryW;
    if (!strcmp(fn, "LoadLibraryExA")) return (void *)h_LoadLibraryExA;
    if (!strcmp(fn, "LoadLibraryExW")) return (void *)h_LoadLibraryExW;
    return hook_named(fn);
}
static void thunks(BYTE *b, const IMAGE_THUNK_DATA64 *names, IMAGE_THUNK_DATA64 *iat, const char *mod, const char *dll)
{
    for (unsigned k = 0; names->u1.AddressOfData && k < 65536; names++, iat++, k++) {
        if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
        const char *fn = (const char *)((const IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name;
        if (!strncmp(fn, "NtGdiDdDDI", 10)) {   /* straight to win32u: not intercepted (said once a module) */
            EnterCriticalSection(&ll);
            if (lg) fprintf(lg, "import %s!%s (from %s): win32u's own name, NOT intercepted\n", mod, fn, dll);
            LeaveCriticalSection(&ll);
            continue;
        }
        void *h = hook_for(fn);
        if (!h || (void *)(uintptr_t)iat->u1.Function == h) continue;
        DWORD old;
        if (!VirtualProtect(&iat->u1.Function, sizeof iat->u1.Function, PAGE_READWRITE, &old)) continue;
        iat->u1.Function = (ULONGLONG)(uintptr_t)h;
        VirtualProtect(&iat->u1.Function, sizeof iat->u1.Function, old, &old);
        EnterCriticalSection(&ll);
        n_patched++;
        if (lg && !strncmp(fn, "D3DKMT", 6)) fprintf(lg, "import %s!%s (from %s): hooked\n", mod, fn, dll);
        LeaveCriticalSection(&ll);
    }
}
typedef struct { DWORD attrs, name, hmod, iat, names, biat, uiat, stamp; } DelayDesc;   /* IMAGE_DELAYLOAD_DESCRIPTOR */
static void patch_module(HMODULE m, const char *mod)
{
    BYTE *b = (BYTE *)m;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;
    const IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dd->VirtualAddress && dd->Size)
        for (const IMAGE_IMPORT_DESCRIPTOR *d = (const IMAGE_IMPORT_DESCRIPTOR *)(b + dd->VirtualAddress); d->Name; d++)
            if (d->OriginalFirstThunk)
                thunks(b, (const IMAGE_THUNK_DATA64 *)(b + d->OriginalFirstThunk), (IMAGE_THUNK_DATA64 *)(b + d->FirstThunk), mod, (const char *)(b + d->Name));
    dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (dd->VirtualAddress && dd->Size)
        for (const DelayDesc *d = (const DelayDesc *)(b + dd->VirtualAddress); d->name; d++)
            if ((d->attrs & 1) && d->names && d->iat)   /* RVAs */
                thunks(b, (const IMAGE_THUNK_DATA64 *)(b + d->names), (IMAGE_THUNK_DATA64 *)(b + d->iat), mod, (const char *)(b + d->name));
}
static int skip_module(HMODULE m, char *name, size_t n)
{
    static const char *const sys[] = { "ntdll.dll", "kernel32.dll", "kernelbase.dll", "gdi32.dll", "gdi32full.dll", "win32u.dll",
                                       "ucrtbase.dll", "msvcrt.dll" };
    WCHAR path[MAX_PATH];
    DWORD k = GetModuleFileNameW(m, path, MAX_PATH);
    const WCHAR *base = path;
    for (DWORD i = 0; i < k; i++) if (path[i] == L'\\' || path[i] == L'/') base = path + i + 1;
    size_t j = 0;
    for (; base[j] && j + 1 < n; j++) name[j] = base[j] < 0x80 ? (char)(base[j] | ((base[j] >= 'A' && base[j] <= 'Z') ? 0x20 : 0)) : '?';
    name[j] = 0;
    if (m == GetModuleHandleW(NULL)) return 1;
    for (size_t i = 0; i < sizeof sys / sizeof sys[0]; i++) if (!strcmp(name, sys[i])) return 1;
    return 0;
}
void rh_rescan(void)
{
    static HMODULE mods[1024];
    EnterCriticalSection(&pl);
    DWORD need = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) {
        DWORD n = need / sizeof mods[0];
        if (n > 1024) n = 1024;
        for (DWORD i = 0; i < n; i++) {
            char name[96];
            if (!skip_module(mods[i], name, sizeof name)) patch_module(mods[i], name);
        }
    }
    LeaveCriticalSection(&pl);
}

static DWORD WINAPI poll_main(LPVOID arg)
{
    (void)arg;
    while (!g_stop) {
        Sleep(1);
        EnterCriticalSection(&rl);
        rs_poll();
        for (unsigned i = 0; i < nasy; )
            if (rs_event_take(asy[i].tok)) { SetEvent(asy[i].ev); asy[i] = asy[--nasy]; }
            else i++;
        LeaveCriticalSection(&rl);
    }
    return 0;
}

int rh_start(uint32_t luid_hi, uint32_t luid_lo, int level, FILE *log, char *err, size_t errn)
{
    InitializeCriticalSection(&rl);
    InitializeCriticalSection(&ll);
    InitializeCriticalSection(&pl);
    lg = log; g_level = level; g_hi = luid_hi; g_lo = luid_lo;
    rs_set_log(relay_line);
    /* the relay's host side, on exactly this adapter (none relayed: the
     * hooks alone, the relay not started) */
    char v[48];
    if (level == RG_NONE) goto hooks;
    snprintf(v, sizeof v, "VSLOP_GPUP_ADAPTER=%08X:%08X", (unsigned)luid_hi, (unsigned)luid_lo);
    _putenv(v);
    GpupHost h;
    int by = 0;
    int pk = gpup_kmt_host(&h, &by);
    if (pk != 1 || h.luid_hi != luid_hi || h.luid_lo != luid_lo) {
        snprintf(err, errn, "the relay's host side did not take adapter %08X:%08X (gpup_kmt_host: %d; no D3DKMT, or no such adapter)",
                 (unsigned)luid_hi, (unsigned)luid_lo, pk);
        return -1;
    }
    rs_set_escpid(g_escpid);
    EnterCriticalSection(&rl);
    int ri = rs_init(&h, err, errn);
    LeaveCriticalSection(&rl);
    if (ri) return -1;
hooks:;
    HMODULE g = GetModuleHandleW(L"gdi32.dll");
    if (!g) g = LoadLibraryExW(L"gdi32.dll", NULL, 0x800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    real_gpa = GetProcAddress;
    for (int i = 0; i < H_COUNT; i++) real[i] = g ? (KmtFn)(void (*)(void))GetProcAddress(g, hooks[i].name) : NULL;
    if (real[H_OpenAdapterFromLuid] && real[H_QueryAdapterInfo] && real[H_CloseAdapter]) {   /* the target's unique GUID */
        struct { LUID l; UINT h; } o;
        memset(&o, 0, sizeof o);
        o.l.LowPart = luid_lo; o.l.HighPart = (LONG)luid_hi;
        if (real[H_OpenAdapterFromLuid](&o) >= 0) {
            RkQai q = { o.h, 60, (uint64_t)(uintptr_t)g_guid, sizeof g_guid, 0 };
            g_have_guid = real[H_QueryAdapterInfo](&q) >= 0;
            UINT c = o.h;
            real[H_CloseAdapter](&c);
        }
    }
    if (lg) fprintf(lg, "%s on %08X:%08X, groups relayed: %s%s, the adapter's GUID %s\n", level ? "relay started" : "hooks only (relay not started)",
                    (unsigned)luid_hi, (unsigned)luid_lo, level ? "adapter.." : "none", level ? rh_group_names[level] : "",
                    g_have_guid ? "known" : "NOT known (only opened handles are recognised)");
    rh_rescan();
    g_poll = CreateThread(NULL, 0, poll_main, NULL, 0, NULL);
    if (!g_poll) { snprintf(err, errn, "no poll thread"); return -1; }
    return 0;
}
void rh_options(int escpid, const char *qai_pass)
{
    g_escpid = escpid;
    for (const char *q = qai_pass; q && *q && nqpass < QPASS_MAX; ) {
        char *e;
        unsigned long v = strtoul(q, &e, 0);
        if (e == q) break;
        qpass[nqpass++] = (uint32_t)v;
        q = *e == ',' ? e + 1 : e;
    }
}
void rh_stop(void)
{
    InterlockedExchange(&g_stop, 1);
    if (g_poll) { WaitForSingleObject(g_poll, 5000); CloseHandle(g_poll); g_poll = NULL; }
}
unsigned rh_submissions(void) { return n_sub; }
int rh_summary(FILE *out)
{
    int first = RG_NONE;
    EnterCriticalSection(&ll);
    fprintf(out, "HOOKS: %u import(s) patched, %u call(s) seen\n", n_patched, seq);
    for (int g = RG_NONE; g < RG_COUNT; g++) {
        fprintf(out, "RELAY: group %-7s relayed %u (refused %u), passed %u%s%s\n", rh_group_names[g], gs[g].relayed, gs[g].refused, gs[g].passed,
                gs[g].refused ? "; first refused: " : "", gs[g].refused ? gs[g].first : "");
        if (gs[g].refused && first == RG_NONE) first = g;
    }
    fprintf(out, "SUBMIT: %u seen, %u relayed, %u passed, %u not forwarded (fuse); NTSTATUS:", n_sub, n_sub_rel, n_sub - n_sub_rel - n_sub_fused, n_sub_fused);
    for (unsigned i = 0; i < n_sub_st; i++) fprintf(out, " 0x%08X x%u", (unsigned)sub_st[i].st, sub_st[i].n);
    fprintf(out, "%s\n", n_sub_st ? "" : " none");
    if (n_dropped) fprintf(out, "NOTE: %u line(s) of context private data not logged (they hold the command line and the user's SID)\n", n_dropped);
    fprintf(out, "COVERAGE: %u call(s) touched a relayed object with no relay command (lines with COVERAGE in the log)\n", n_coverage);
    LeaveCriticalSection(&ll);
    return first;
}
