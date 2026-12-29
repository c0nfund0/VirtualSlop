/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_gpupv_present.c - GPU-PV route B, the display path (docs/GPUP_PLAN.md
 * "Route B as built"): guest allocations whose bytes live in host memory
 * vslop owns, the guest's pages copied to and from it, and the commands
 * around presenting across adapters - DDIGETSTANDARDALLOCATIONDRIVERDATA
 * (39), standard and existing-heap allocations (CREATEALLOCATION, 4),
 * SETEXISTINGSYSMEMPAGES (66), CDDSYNCGPUACCESS (47), FLUSHHEAPTRANSITIONS
 * (37), OPENRESOURCE (32) inside this VM, BLT (38) between our buffers.
 *
 * Layouts: Linux's drivers/hv/dxgkrnl/dxgvmbus.h and d3dkmthk.h (GPL,
 * facts only) and the Windows guest's dxgkrnl.sys senders (Microsoft's
 * public symbols and disassembly, facts only; build 26100). No code was
 * copied. Every field comes from the guest: each is read once from the
 * packet's copy, checked, and only numbers and our own handles go on; no
 * guest pointer or handle reaches the host. Guest pages are reached only
 * through guest_mem (RAM only, never device memory or the IoSpace).
 */
#include "dev/dev_gpupv.h"
#include "core/guest_mem.h"

#define ST_SUCCESS          0x00000000u
#define ST_NOT_SUPPORTED    0xC00000BBu
#define ST_INVALID_PARAMETER 0xC000000Du
#define ST_INSUFFICIENT_RESOURCES 0xC000009Au
#define PAGE                4096ull

enum { V_OPENRESOURCE = 32, V_FLUSHHEAPTRANSITIONS = 37, V_BLT = 38, V_DDIGETSTDALLOC = 39, V_CDDSYNCGPUACCESS = 47,
       V_SETEXISTINGSYSMEMPAGES = 66, V_CREATEALLOCATION = 4 };

/* limits: route-B allocations, bytes of host buffers per allocation, per
 * guest process and in all; surfaces up to 16384 x 16384 */
#define GPVP_MAX         1024u
#define GPVP_ALLOC_BYTES (256ull << 20)
#define GPVP_PROC_BYTES  (1024ull << 20)
#define GPVP_ALL_BYTES   (2048ull << 20)
#define GPVP_DIM_MAX     16384u
#define GPVP_SHARES      1024u
#define GPVP_PFN_MAX     (1ull << 40)   /* 52-bit guest-physical addresses */

/* The driver data vslop answers 39 with and finds again in CREATEALLOCATION
 * (the host driver never sees it): magic, standard allocation type,
 * width, height, format, pitch, VidPN source. */
#define STD_MAGIC        "VSLPSTD1"
#define STD_LEN          32u

typedef struct {
    uint32_t handle;            /* our allocation handle, 0: a free entry */
    unsigned slot;              /* its slot in the object table */
    uint32_t proc, device;
    uint8_t *buf;               /* the host buffer (gpv_host_get()->buf_alloc) */
    uint64_t size;
    uint32_t type, width, height, format, pitch, bpp;   /* a standard surface's (type 0: an existing heap) */
    uint64_t *pfn;              /* the guest's pages (UINT64_MAX: not named yet), NULL: none */
    uint32_t npages, have;
    uint8_t newer, pend;        /* GPVP_*; a copy left by its budget (GPVP_GUEST_NEWER: to the host, HOST: to the guest) */
    uint32_t cursor;            /* where that copy goes on */
} Gpvp;
static Gpvp gpvp[GPVP_MAX];
static unsigned gpvp_used;
static struct { uint32_t owner, res; unsigned owner_slot, res_slot; } gpvp_share[GPVP_SHARES];

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static Gpvp *find(uint32_t alloc)
{
    if (!alloc) return NULL;
    for (unsigned i = 0; i < GPVP_MAX; i++)
        if (gpvp[i].handle == alloc && gpv_obj_slot_live(gpvp[i].slot, alloc)) return &gpvp[i];
    return NULL;
}
static uint64_t budget_default(void)
{
    const char *v = gpv_env("VSLOP_GPUP_COPY_BUDGET_MB");
    unsigned long mb = v ? strtoul(v, NULL, 10) : 64;
    if (mb < 1 || mb > 1024) mb = 64;
    return (uint64_t)mb << 20;
}

/* ---- the copies: page by page through guest_mem, at most budget bytes */
static uint64_t copy_run(Gpvp *e, int to_host, uint64_t budget)
{
    uint64_t done = 0;
    if (!e->pfn) return 0;
    if (e->pend != (to_host ? GPVP_GUEST_NEWER : GPVP_HOST_NEWER)) { e->cursor = 0; e->pend = (uint8_t)(to_host ? GPVP_GUEST_NEWER : GPVP_HOST_NEWER); }
    while (e->cursor < e->npages && done < budget) {
        uint64_t f = e->pfn[e->cursor];
        uint8_t *h = e->buf + (uint64_t)e->cursor * PAGE;
        if (f != UINT64_MAX) {   /* checked as RAM when named; guest_mem checks again */
            if (to_host) gpa_read(f * PAGE, h, PAGE);
            else gpa_write(f * PAGE, h, PAGE);
        }
        e->cursor++;
        done += PAGE;
    }
    if (e->cursor >= e->npages) { e->pend = 0; e->cursor = 0; e->newer = GPVP_CLEAN; }
    return done;
}
static uint64_t to_host(Gpvp *e, uint64_t budget)
{
    if (!e || !e->pfn || e->have < e->npages) return 0;
    if (e->newer != GPVP_GUEST_NEWER && e->pend != GPVP_GUEST_NEWER) return 0;
    return copy_run(e, 1, budget);
}
static uint64_t to_guest(Gpvp *e, uint64_t budget)
{
    if (!e || !e->pfn || e->have < e->npages) return 0;
    if (e->newer != GPVP_HOST_NEWER && e->pend != GPVP_HOST_NEWER) return 0;
    return copy_run(e, 0, budget);
}

/* ---- the API for the rest of the device (dev_gpupv.h) */
int gpupv_sysmem_is(uint32_t alloc) { return find(alloc) != NULL; }
void gpupv_sysmem_mark(uint32_t alloc, int newer)
{
    Gpvp *e = find(alloc);
    if (e && newer >= GPVP_CLEAN && newer <= GPVP_HOST_NEWER) { e->newer = (uint8_t)newer; e->pend = 0; e->cursor = 0; }
}
uint64_t gpupv_sysmem_to_host(uint32_t alloc, uint64_t budget) { return to_host(find(alloc), budget); }
uint64_t gpupv_sysmem_to_guest(uint32_t alloc, uint64_t budget) { return to_guest(find(alloc), budget); }
static void each_of(uint32_t device, int what)
{
    uint64_t b = budget_default();
    for (unsigned i = 0; i < GPVP_MAX; i++) {
        Gpvp *e = &gpvp[i];
        if (!e->handle || !e->pfn || (device && e->device != device) || !gpv_obj_slot_live(e->slot, e->handle)) continue;
        if (what == 0) to_host(e, b);
        else if (what == 1) { e->newer = GPVP_HOST_NEWER; e->pend = 0; e->cursor = 0; }
        else to_guest(e, b);
    }
}
void gpupv_sysmem_before_gpu(uint32_t device) { each_of(device, 0); }
void gpupv_sysmem_after_gpu(uint32_t device) { each_of(device, 1); }
void gpupv_sysmem_gpu_done(uint32_t device) { each_of(device, 2); }
uint8_t *gpupv_sysmem_host(uint32_t alloc, uint64_t *size)
{
    Gpvp *e = find(alloc);
    if (size) *size = e ? e->size : 0;
    return e ? e->buf : NULL;
}

/* copies left over by their budgets, from the VMBus poll */
void gpvp_poll(void)
{
    if (!gpvp_used) return;
    uint64_t b = budget_default();
    for (unsigned i = 0; i < GPVP_MAX && b; i++) {
        Gpvp *e = &gpvp[i];
        if (!e->handle || !e->pend || !gpv_obj_slot_live(e->slot, e->handle)) continue;
        uint64_t d = copy_run(e, e->pend == GPVP_GUEST_NEWER, b);
        b = d >= b ? 0 : b - d;
    }
}

/* Objects gone (called at the end of every object's release, after the
 * host's): a buffer whose allocation went is freed (the host allocation
 * over it is gone already); an opened share whose owner went goes too. */
static void entry_free(Gpvp *e)
{
    const GpupHost *h = gpv_host_get();
    if (e->buf && h->buf_free) h->buf_free(e->buf, e->size);
    free(e->pfn);
    memset(e, 0, sizeof *e);
    gpvp_used--;
}
void gpvp_sweep(void)
{
    static int in;
    if (in) return;
    in = 1;
    int again = 1;
    while (again) {
        again = 0;
        for (unsigned i = 0; i < GPVP_MAX && gpvp_used; i++)
            if (gpvp[i].handle && !gpv_obj_slot_live(gpvp[i].slot, gpvp[i].handle)) entry_free(&gpvp[i]);
        for (unsigned i = 0; i < GPVP_SHARES; i++) {
            if (!gpvp_share[i].res) continue;
            int rl = gpv_obj_slot_live(gpvp_share[i].res_slot, gpvp_share[i].res);
            if (rl && !gpv_obj_slot_live(gpvp_share[i].owner_slot, gpvp_share[i].owner)) {
                unsigned s = gpvp_share[i].res_slot;
                memset(&gpvp_share[i], 0, sizeof gpvp_share[i]);
                gpv_obj_drop(s);   /* the opened handles die with the owner's host objects */
                again = 1;
            } else if (!rl) memset(&gpvp_share[i], 0, sizeof gpvp_share[i]);
        }
    }
    in = 0;
}

/* ---- surfaces: bytes per pixel of the formats taken (D3DDDIFORMAT) */
static uint32_t fmt_bpp(uint32_t f)
{
    switch (f) {
    case 21: case 22: case 31: case 32: case 33: case 35: return 4;   /* A8R8G8B8, X8R8G8B8, A2B10G10R10, A8B8G8R8, X8B8G8R8, A2R10G10B10 */
    case 23: case 24: case 25: return 2;                              /* R5G6B5, X1R5G5B5, A1R5G5B5 */
    case 113: return 8;                                               /* A16B16G16R16F */
    default: return 0;
    }
}
static int surface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t *pitch, uint64_t *size)
{
    uint32_t bpp = fmt_bpp(fmt);
    if (!bpp || !w || !h || w > GPVP_DIM_MAX || h > GPVP_DIM_MAX) return 0;
    uint64_t p = ((uint64_t)w * bpp + 255u) & ~255ull;   /* a linear surface, rows 256-byte aligned */
    uint64_t s = (p * h + PAGE - 1) & ~(PAGE - 1);
    if (s > GPVP_ALLOC_BYTES) return 0;
    *pitch = (uint32_t)p; *size = s;
    return 1;
}

/* DDIGETSTANDARDALLOCATIONDRIVERDATA (39). The request (the guest's
 * VmBusSendDdiGetStandardAllocationDriverData; dxgvmbus.h): +0 the
 * standard allocation type (1 shared primary, 2 shadow, 3 staging, 4 GDI
 * surface), +4 the allocation driver data size, +8 the resource's, +12
 * the physical adapter, +16 the type's data (1: width, height, format,
 * refresh rate, VidPN source; 2: width, height, format, pitch; 3: width,
 * height, pitch; 4: width, height, format, type, flags, pitch). The guest
 * asks twice: sizes 0 (it learns ours), then with buffers of exactly
 * those sizes. The return: +0 NTSTATUS, +4 and +8 the sizes, +12 the
 * type's data (pitches filled), +36 the driver data; the guest wants at
 * least (36 + its sizes) rounded to 8 bytes. No D3DKMT call offers the
 * host driver's answer to a user-mode host, so the answer is vslop's own
 * 32 bytes (STD_MAGIC ...): CREATEALLOCATION finds them and makes the
 * surface a standard EXISTINGHEAP allocation of pitch x height over a
 * host buffer. Only with CDD=on (and not STDALLOC=off), and a host that
 * can make those allocations. */
static int std_driver_data(const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *n, char *wb, size_t wbn)
{
    const GpupHost *h = gpv_host_get();
    const char *cdd = gpv_env("VSLOP_GPUP_CDD");
    memset(r, 0, 8);
    *n = 8;
    if (!(cdd && !strcmp(cdd, "on")) || gpv_switch_off("STDALLOC") || !h->buf_alloc || !h->alloc_std) {
        put32(r, ST_NOT_SUPPORTED);
        snprintf(wb, wbn, "DDIGETSTANDARDALLOCATIONDRIVERDATA: refused (needs CDD=on, STDALLOC not off, a host that makes existing-heap allocations)");
        return 1;
    }
    if (after < 40) { put32(r, ST_INVALID_PARAMETER); snprintf(wb, wbn, "DDIGETSTANDARDALLOCATIONDRIVERDATA: %u bytes, refused", (unsigned)after); return 1; }
    uint32_t type = le32(a), as = le32(a + 4), rs = le32(a + 8), pa = le32(a + 12);
    uint32_t w = le32(a + 16), hh = le32(a + 20), fmt = type == 3 ? 21u : le32(a + 24), vidpn = type == 1 ? le32(a + 36) : 0;
    uint32_t pitch = 0;
    uint64_t size = 0;
    if (type < 1 || type > 4 || pa || !surface(w, hh, fmt, &pitch, &size) || !((as == 0 && rs == 0) || (as == STD_LEN && rs == 0))) {
        put32(r, ST_INVALID_PARAMETER);
        snprintf(wb, wbn, "DDIGETSTANDARDALLOCATIONDRIVERDATA type %u, %ux%u format %u, sizes %u/%u, adapter %u: refused", (unsigned)type,
                 (unsigned)w, (unsigned)hh, (unsigned)fmt, (unsigned)as, (unsigned)rs, (unsigned)pa);
        return 1;
    }
    memset(r, 0, 36 + STD_LEN + 8);
    put32(r, ST_SUCCESS); put32(r + 4, STD_LEN); put32(r + 8, 0);
    memcpy(r + 12, a + 16, 24);   /* the type's data back, our pitch in it */
    if (type == 2) put32(r + 24, pitch);
    if (type == 3) put32(r + 20, pitch);
    if (type == 4) put32(r + 32, pitch);
    if (as) {
        uint8_t *d = r + 36;
        memcpy(d, STD_MAGIC, 8);
        put32(d + 8, type); put32(d + 12, w); put32(d + 16, hh); put32(d + 20, fmt); put32(d + 24, pitch); put32(d + 28, vidpn);
    }
    *n = (36u + as + 7u) & ~7u;
    snprintf(wb, wbn, "DDIGETSTANDARDALLOCATIONDRIVERDATA type %u (%s) %ux%u format %u: pitch %u, %llu bytes, %s", (unsigned)type,
             type == 1 ? "shared primary" : type == 2 ? "shadow" : type == 3 ? "staging" : "GDI surface", (unsigned)w, (unsigned)hh,
             (unsigned)fmt, (unsigned)pitch, (unsigned long long)size, as ? "vslop's 32 bytes of driver data" : "the sizes (32, 0)");
    return 1;
}

/* bytes of host buffers process proc has */
static uint64_t proc_bytes(uint32_t proc, uint64_t *all)
{
    uint64_t p = 0, t = 0;
    for (unsigned i = 0; i < GPVP_MAX; i++) if (gpvp[i].handle) { t += gpvp[i].size; if (gpvp[i].proc == proc) p += gpvp[i].size; }
    *all = t;
    return p;
}

/* CREATEALLOCATION (4) for route B (the layout: dev_gpupv.c create_alloc):
 * one allocation that is (a) a standard surface (its driver data vslop's
 * 32 bytes from 39) or (b) existing system memory as a standard
 * allocation (flags existing_sysmem and standard_allocation, the
 * resource's data a D3DKMT_CREATESTANDARDALLOCATION: +0 type 1
 * EXISTINGHEAP, +8 the size). Host side: vslop's buffer, a standard
 * EXISTINGHEAP allocation over it; a resource asked for is ours alone (no
 * host resource). The return carries the size: the Windows guest locks
 * exactly that many bytes of its memory and names those pages
 * (SETEXISTINGSYSMEMPAGES) when existing_sysmem is set. Other existing
 * system memory (the size is the guest driver's, unknown in user mode)
 * is left to create_alloc, which refuses it. Returns 0: not ours. */
#define CA_OK_FLAGS  (0x1u | 0x2u | 0x4u | 0x20u | 0x80u | 0x100u | 0x200u | 0x800u | 0x4000u | 0x10000u)
static int create_alloc(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *n, char *wb, size_t wbn)
{
    if (after < 52) return 0;
    uint32_t dev = le32(a), res = le32(a + 4), rts = le32(a + 8), rps = le32(a + 12), cnt = le32(a + 16), fl = le32(a + 20);
    uint32_t afl = le32(a + 40), aps = le32(a + 44);
    uint64_t at = 52;
    int std = cnt == 1 && aps == STD_LEN && (uint64_t)at + rts + rps + aps <= after && !memcmp(a + at + rts + rps, STD_MAGIC, 8);
    int heap = cnt == 1 && (fl & 0x10020u) == 0x10020u && rps == 24 && !aps && (uint64_t)at + rts + rps <= after && le32(a + at + rts) == 1;
    if (!std && !heap) {
        if ((fl & 0x20u) && cnt) vlog(LOG_NOTE, "gpup: CREATEALLOCATION existing system memory, %u allocation(s), flags 0x%X, driver data %u/%u: not a standard "
                                          "allocation (its size is the guest driver's), left to CREATEALLOCATION", (unsigned)cnt, (unsigned)fl, (unsigned)rps, (unsigned)aps);
        (void)wb; (void)wbn;
        return 0;
    }
    const GpupHost *h = gpv_host_get();
    GpvObjInfo d;
    int ds = gpv_obj_get(dev, GPV_GO_DEVICE, &d);
    uint32_t type = 0, w = 0, hh = 0, fmt = 0, pitch = 0;
    uint64_t size = 0;
    const char *why = NULL;
    if (gpv_switch_off("ALLOCATION") || (std && gpv_switch_off("STDALLOC"))) why = "switched off (ALLOCATION/STDALLOC)";
    else if (ds < 0 || d.proc != proc || !d.host) why = "not this process's device with a host device";
    else if (res || (fl & ~CA_OK_FLAGS) || ((fl & 2u) && (!(fl & 1u) || gpv_switch_off("SHARE"))) || (afl & ~0x7u)) why = "flags or an existing resource not taken";
    else if (!h->buf_alloc || !h->alloc_std || !h->buf_free) why = "no host for existing-heap allocations";
    if (!why && std) {
        const uint8_t *dd = a + at + rts + rps;
        type = le32(dd + 8); w = le32(dd + 12); hh = le32(dd + 16); fmt = le32(dd + 20);
        uint32_t p2;
        if (type < 1 || type > 4 || !surface(w, hh, fmt, &p2, &size) || p2 != le32(dd + 24)) why = "vslop's driver data does not describe a surface";
        else pitch = p2;
    }
    if (!why && heap) {
        size = le64(a + at + rts + 8);
        if (!size || (size & (PAGE - 1)) || size > GPVP_ALLOC_BYTES) why = "existing heap size not page aligned or over 256 MB";
    }
    uint64_t all, pb = why ? 0 : proc_bytes(proc, &all);
    if (!why && (gpvp_used >= GPVP_MAX || pb + size > GPVP_PROC_BYTES || all + size > GPVP_ALL_BYTES || gpv_obj_count() + 2 > 16384u))
        why = "limits (allocations, bytes per process or in all, objects)";
    memset(r, 0, 8);
    *n = 8;
    if (why) {
        put32(r, ST_INVALID_PARAMETER);
        snprintf(wb, wbn, "CREATEALLOCATION %s on device 0x%X, flags 0x%X: %s, refused", std ? "standard surface" : "existing heap", (unsigned)dev, (unsigned)fl, why);
        return 1;
    }
    uint8_t *buf = h->buf_alloc(size);
    uint32_t ha = 0;
    int32_t hs = buf ? h->alloc_std(d.host, buf, size, &ha) : (int32_t)ST_INSUFFICIENT_RESOURCES;
    if (hs < 0 || !ha) {
        if (buf) h->buf_free(buf, size);
        put32(r, hs < 0 ? (uint32_t)hs : ST_INSUFFICIENT_RESOURCES);
        snprintf(wb, wbn, "CREATEALLOCATION %s %llu bytes: %s, NTSTATUS 0x%08X: refused", std ? "standard surface" : "existing heap",
                 (unsigned long long)size, buf ? "the host's D3DKMTCreateAllocation2 (EXISTINGHEAP)" : "no host buffer", (unsigned)hs);
        return 1;
    }
    int rsl = -1, asl;
    uint32_t rh = 0;
    if (fl & 1u) {
        rsl = gpv_obj_add(GPV_GO_RESOURCE, proc, dev, 0, 0, (fl & 2u) ? GPV_OF_SHARED : 0);
        if (rsl >= 0) rh = gpv_obj_handle_of((unsigned)rsl);
    }
    unsigned ei = 0;
    while (ei < GPVP_MAX && gpvp[ei].handle) ei++;
    asl = ((fl & 1u) && rsl < 0) || ei >= GPVP_MAX ? -1 : gpv_obj_add(GPV_GO_ALLOCATION, proc, dev, ha, rh, 0);
    if (asl < 0) {
        if (rsl >= 0) gpv_obj_drop((unsigned)rsl);
        if (h->alloc_destroy) h->alloc_destroy(d.host, 0, &ha, 1);
        h->buf_free(buf, size);
        put32(r, ST_INSUFFICIENT_RESOURCES);
        snprintf(wb, wbn, "CREATEALLOCATION: out of objects, undone, refused");
        return 1;
    }
    Gpvp *e = &gpvp[ei];
    memset(e, 0, sizeof *e);
    e->handle = gpv_obj_handle_of((unsigned)asl); e->slot = (unsigned)asl; e->proc = proc; e->device = dev;
    e->buf = buf; e->size = size; e->type = type; e->width = w; e->height = hh; e->format = fmt; e->pitch = pitch; e->bpp = fmt_bpp(fmt);
    e->npages = (uint32_t)(size / PAGE);
    gpvp_used++;
    if (fl & 0x20u) {   /* the guest names its pages next */
        e->pfn = malloc(sizeof *e->pfn * e->npages);
        if (!e->pfn) { gpv_obj_drop((unsigned)asl); if (rsl >= 0) gpv_obj_drop((unsigned)rsl); put32(r, ST_INSUFFICIENT_RESOURCES); snprintf(wb, wbn, "CREATEALLOCATION: no memory for the page list, refused"); return 1; }
        for (uint32_t i = 0; i < e->npages; i++) e->pfn[i] = UINT64_MAX;
    }
    /* the return: +0 flags, +4 resource, +8 global share, +12 vGPU flags;
     * the allocation (72 bytes): +0 handle, +4 driver data size, +8 flags,
     * +16 size, +24 DXGKARG_DESCRIBEALLOCATION (+8 width, +12 height, +16
     * format, +40 rotation identity); the driver data */
    uint32_t pl = std ? STD_LEN : 0;
    *n = 16 + 72 + pl;
    memset(r, 0, *n);
    put32(r, fl); put32(r + 4, rh);
    if (fl & 2u) put32(r + 8, rh + 2u);
    uint8_t *x = r + 16;
    put32(x, e->handle); put32(x + 4, pl); put64(x + 16, size);
    put32(x + 32, w); put32(x + 36, hh); put32(x + 40, fmt); put32(x + 64, 1);
    if (pl) memcpy(r + 88, a + at + rts + rps, STD_LEN);
    snprintf(wb, wbn, "CREATEALLOCATION %s%s, device 0x%X, flags 0x%X: allocation 0x%X%s, vslop's buffer of %llu bytes behind an existing-heap host "
             "allocation%s, %u route-B allocation(s)", std ? "standard surface " : "existing heap", std ? (type == 1 ? "shared primary" : type == 2 ? "shadow" :
             type == 3 ? "staging" : "GDI") : "", (unsigned)dev, (unsigned)fl, (unsigned)e->handle, rh ? " in an emulated resource" : "",
             (unsigned long long)size, e->pfn ? ", the guest's pages to come" : "", gpvp_used);
    return 1;
}

/* For route A (guest RAM as a section): the shape of a complete page
 * list - contiguous runs of guest pages, and the window from the lowest to
 * the highest page against the allocation's size (100 = contiguous). */
static void pages_shape(const Gpvp *e)
{
    uint64_t lo = UINT64_MAX, hi = 0;
    uint32_t runs = 0;
    for (uint32_t i = 0; i < e->npages; i++) {
        uint64_t f = e->pfn[i];
        if (f < lo) lo = f;
        if (f > hi) hi = f;
        if (!i || f != e->pfn[i - 1] + 1) runs++;
    }
    uint64_t win = e->npages ? (hi - lo + 1) * PAGE : 0;
    vlog(LOG_NOTE, "gpup: route A shape: allocation 0x%X, %llu bytes, %u page(s), %u contiguous run(s), PFNs 0x%llX..0x%llX, window %llu bytes, "
         "window/size %llu%%", (unsigned)e->handle, (unsigned long long)e->size, (unsigned)e->npages, (unsigned)runs, (unsigned long long)lo,
         (unsigned long long)hi, (unsigned long long)win, (unsigned long long)(e->size ? win * 100 / e->size : 0));
}

/* SETEXISTINGSYSMEMPAGES (66; the Windows guest sends it from
 * VmBusSendCreateAllocation when the host caps say map_guest_memory):
 * +0 device, +4 allocation, +8 the page count, +12 the offset in pages,
 * +16 one u64 PFN per page (the guest: at most 15865 a message); the
 * guest counts (size + 4095) / 4096 pages from our return. An NTSTATUS.
 * Every page checked as guest RAM (guest_mem), the list copied once; when
 * all are named the guest's bytes are copied to the host buffer. */
static uint32_t set_pages(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    if (gpv_switch_off("SYSMEMPAGES")) { snprintf(wb, wbn, "SETEXISTINGSYSMEMPAGES: refused (SYSMEMPAGES=off)"); return ST_NOT_SUPPORTED; }
    if (after < 16) { snprintf(wb, wbn, "SETEXISTINGSYSMEMPAGES: %u bytes, refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t dev = le32(a), al = le32(a + 4), np = le32(a + 8), off = le32(a + 12);
    Gpvp *e = find(al);
    if (!e || e->proc != proc || e->device != dev || !e->pfn || !np || np > (after - 16) / 8 || off > e->npages || np > e->npages - off) {
        snprintf(wb, wbn, "SETEXISTINGSYSMEMPAGES device 0x%X allocation 0x%X, %u page(s) at %u: not this process's route-B allocation or past it, refused",
                 (unsigned)dev, (unsigned)al, (unsigned)np, (unsigned)off);
        return ST_INVALID_PARAMETER;
    }
    for (uint32_t i = 0; i < np; i++) {
        uint64_t f = le64(a + 16 + 8ull * i);
        if (f >= GPVP_PFN_MAX || !gpa_ptr(f * PAGE, PAGE)) {
            snprintf(wb, wbn, "SETEXISTINGSYSMEMPAGES allocation 0x%X: page %u (PFN 0x%llX) is not guest RAM, refused", (unsigned)al, (unsigned)(off + i),
                     (unsigned long long)f);
            return ST_INVALID_PARAMETER;
        }
    }
    for (uint32_t i = 0; i < np; i++) {
        uint64_t f = le64(a + 16 + 8ull * i);
        if (e->pfn[off + i] == UINT64_MAX) e->have++;
        e->pfn[off + i] = f;
    }
    uint64_t done = 0;
    if (e->have == e->npages) {
        pages_shape(e);
        e->newer = GPVP_GUEST_NEWER; e->pend = 0; done = to_host(e, budget_default());
    }
    snprintf(wb, wbn, "SETEXISTINGSYSMEMPAGES allocation 0x%X: %u page(s) at %u, %u of %u named%s (%llu bytes copied to the host buffer)", (unsigned)al,
             (unsigned)np, (unsigned)off, (unsigned)e->have, (unsigned)e->npages, e->have == e->npages ? ", the guest's bytes to the host" : "",
             (unsigned long long)done);
    return ST_SUCCESS;
}

/* OPENRESOURCE (32; the guest's VmBusSendOpenResource): +0 device, +4 NT
 * sharing (a byte), +8 the global share, +12 the allocation count (the
 * guest: below 32768), +16 the driver data size. The return: +0 the
 * resource, +4 an NTSTATUS, +8 the allocations; the guest wants (8 + 4 x
 * count) rounded to 8. A share made in this VM (CREATEALLOCATION with
 * create_shared): new handles of the opener's process and device for the
 * same host objects (borrowed: never destroyed through them), the
 * opened handles die with the owner's. NT handles refused. */
static int open_resource(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *n, char *wb, size_t wbn)
{
    static unsigned kids[4096];
    memset(r, 0, 8);
    *n = 8;
    uint32_t dev = after >= 20 ? le32(a) : 0, nt = after >= 20 ? a[4] : 0, gs = after >= 20 ? le32(a + 8) : 0, cnt = after >= 20 ? le32(a + 12) : 0;
    GpvObjInfo d, o;
    int ds = gpv_obj_get(dev, GPV_GO_DEVICE, &d), os = gpv_obj_get(gs, GPV_GO_RESOURCE, &o);
    unsigned k = os >= 0 ? gpv_obj_children(gpv_obj_handle_of((unsigned)os), GPV_GO_ALLOCATION, kids, 4096) : 0;
    unsigned sh = 0;
    while (sh < GPVP_SHARES && gpvp_share[sh].res) sh++;
    const char *why = NULL;
    if (gpv_switch_off("OPENRESOURCE")) why = "OPENRESOURCE=off";
    else if (after < 20 || nt) why = "NT handles (shared with the host) not taken";
    else if (ds < 0 || d.proc != proc) why = "not this process's device";
    else if (os < 0 || !(o.flags & GPV_OF_SHARED) || (o.flags & GPV_OF_BORROWED)) why = "not a share made in this VM";
    else if (cnt != k || k > 4096 || sh >= GPVP_SHARES || gpv_obj_count() + k + 1 > 16384u) why = "the allocation count or limits";
    if (why) {
        put32(r + 4, ST_INVALID_PARAMETER);
        snprintf(wb, wbn, "OPENRESOURCE 0x%X on device 0x%X, %u allocation(s): %s, refused", (unsigned)gs, (unsigned)dev, (unsigned)cnt, why);
        return 1;
    }
    uint32_t owner = gpv_obj_handle_of((unsigned)os);
    int rs = gpv_obj_add(GPV_GO_RESOURCE, proc, dev, o.host, 0, GPV_OF_BORROWED);
    if (rs < 0) { put32(r + 4, ST_INSUFFICIENT_RESOURCES); snprintf(wb, wbn, "OPENRESOURCE: out of objects, refused"); return 1; }
    uint32_t rh = gpv_obj_handle_of((unsigned)rs);
    *n = (8u + 4u * k + 7u) & ~7u;
    memset(r, 0, *n);
    for (unsigned i = 0; i < k; i++) {
        GpvObjInfo c;
        gpv_obj_get(gpv_obj_handle_of(kids[i]), GPV_GO_ALLOCATION, &c);
        int cs = gpv_obj_add(GPV_GO_ALLOCATION, proc, dev, c.host, rh, GPV_OF_BORROWED);
        if (cs < 0) {
            gpv_obj_drop((unsigned)rs);   /* its borrowed allocations with it */
            memset(r, 0, 8); *n = 8; put32(r + 4, ST_INSUFFICIENT_RESOURCES);
            snprintf(wb, wbn, "OPENRESOURCE: out of objects, undone, refused");
            return 1;
        }
        put32(r + 8 + 4 * i, gpv_obj_handle_of((unsigned)cs));
    }
    gpvp_share[sh].owner = owner; gpvp_share[sh].owner_slot = (unsigned)os; gpvp_share[sh].res = rh; gpvp_share[sh].res_slot = (unsigned)rs;
    put32(r, rh); put32(r + 4, ST_SUCCESS);
    snprintf(wb, wbn, "OPENRESOURCE 0x%X (process 0x%X's) on device 0x%X: resource 0x%X with %u allocation(s), the same host objects (borrowed)",
             (unsigned)gs, (unsigned)o.proc, (unsigned)dev, (unsigned)rh, k);
    return 1;
}

/* BLT (38; the guest's VmBusSendBlt): +0 context, +4 its queue, +8 the
 * source allocation, +12 the destination, +16 the source RECT, +32 the
 * destination RECT, +48 the sub-rectangle count (8192 at most), +52 the
 * driver data size, +56 the sub-rectangles (16 bytes each), the driver
 * data. An NTSTATUS. Taken between two standard surfaces of route B of
 * this process with the same pixel size and no stretch: a CPU copy of the
 * destination rectangle from one host buffer to the other (the GPU's
 * writes to the source are not waited for: to check), then the
 * destination to the guest's pages if it has them. Others refused. */
typedef struct { int32_t l, t, r, b; } Rect;
static int rect_in(const Rect *x, const Gpvp *e) { return x->l >= 0 && x->t >= 0 && x->l < x->r && x->t < x->b && (uint32_t)x->r <= e->width && (uint32_t)x->b <= e->height; }
static uint32_t blt(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    if (gpv_switch_off("BLT")) { snprintf(wb, wbn, "BLT: refused (BLT=off)"); return ST_NOT_SUPPORTED; }
    if (after < 56) { snprintf(wb, wbn, "BLT: %u bytes, refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t sa = le32(a + 8), da = le32(a + 12), sc = le32(a + 48), ps = le32(a + 52);
    Rect s, d;
    memcpy(&s, a + 16, 16); memcpy(&d, a + 32, 16);
    Gpvp *se = find(sa), *de = find(da);
    if (sc > 8192 || ps > 0x20000 || 56ull + 16ull * sc + ps > after || !se || !de || se->proc != proc || de->proc != proc || !se->type || !de->type ||
        se->bpp != de->bpp || !rect_in(&s, se) || !rect_in(&d, de) || s.r - s.l != d.r - d.l || s.b - s.t != d.b - d.t) {
        snprintf(wb, wbn, "BLT 0x%X -> 0x%X, %u sub-rectangle(s): not two route-B surfaces of this process of one pixel size, unstretched: STATUS_NOT_SUPPORTED",
                 (unsigned)sa, (unsigned)da, (unsigned)sc);
        return ST_NOT_SUPPORTED;
    }
    uint64_t row = (uint64_t)(d.r - d.l) * de->bpp;
    for (int32_t y = 0; y < d.b - d.t; y++)
        memmove(de->buf + (uint64_t)(d.t + y) * de->pitch + (uint64_t)d.l * de->bpp, se->buf + (uint64_t)(s.t + y) * se->pitch + (uint64_t)s.l * se->bpp, row);
    de->newer = GPVP_HOST_NEWER; de->pend = 0; de->cursor = 0;
    uint64_t done = to_guest(de, budget_default());
    snprintf(wb, wbn, "BLT 0x%X (%d,%d)-(%d,%d) -> 0x%X (%d,%d): a CPU copy between vslop's buffers, %llu bytes to the guest's pages, STATUS_SUCCESS",
             (unsigned)sa, s.l, s.t, s.r, s.b, (unsigned)da, d.l, d.t, (unsigned long long)done);
    return ST_SUCCESS;
}

/* the control port's route-B switches (gpup set NAME off; applied at once) */
int gpvp_key_ok(const char *key)
{
    static const char *const keys[] = { "STDALLOC", "SYSMEMPAGES", "CDDSYNC", "FLUSHHEAP", "OPENRESOURCE", "SHARE", "BLT", "COPY_BUDGET_MB" };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) if (!strcmp(key, keys[i])) return 1;
    return 0;
}

/* The vGPU commands answered here (dev_gpupv.c's reply() asks first). */
int gpvp_reply(uint32_t proc, uint32_t cmd, const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *n, char *wb, size_t wbn)
{
    switch (cmd) {
    case V_DDIGETSTDALLOC:
        return std_driver_data(a, after, r, n, wb, wbn);
    case V_CREATEALLOCATION:
        return create_alloc(proc, a, after, r, n, wb, wbn);
    case V_SETEXISTINGSYSMEMPAGES:
        memset(r, 0, 4); put32(r, set_pages(proc, a, after, wb, wbn)); *n = 4;
        return 1;
    case V_CDDSYNCGPUACCESS: {   /* +0 the allocation, +4 a byte (the CPU's access; nonzero read as a write: to check). An NTSTATUS. */
        uint32_t al = after >= 5 ? le32(a) : 0, wr = after >= 5 ? a[4] : 0;
        GpvObjInfo o;
        int s = gpv_obj_get(al, GPV_GO_ALLOCATION, &o);
        Gpvp *e = find(al);
        *n = 4;
        if (gpv_switch_off("CDDSYNC")) { put32(r, ST_NOT_SUPPORTED); snprintf(wb, wbn, "CDDSYNCGPUACCESS: refused (CDDSYNC=off)"); return 1; }
        if (s < 0 || o.proc != proc) { put32(r, ST_INVALID_PARAMETER); snprintf(wb, wbn, "CDDSYNCGPUACCESS 0x%X: not this process's allocation, refused", (unsigned)al); return 1; }
        uint64_t done = to_guest(e, budget_default());
        if (e && wr) { e->newer = GPVP_GUEST_NEWER; e->pend = 0; e->cursor = 0; }
        put32(r, ST_SUCCESS);
        snprintf(wb, wbn, "CDDSYNCGPUACCESS 0x%X, access %u: %s, %llu bytes to the guest's pages, STATUS_SUCCESS", (unsigned)al, (unsigned)wr,
                 e ? (e->pfn ? "route B with guest pages" : "route B, host buffer only") : "not route B (nothing to copy)", (unsigned long long)done);
        return 1;
    }
    case V_FLUSHHEAPTRANSITIONS: {   /* no arguments; an NTSTATUS: host-newer buffers to the guest's pages */
        *n = 4;
        if (gpv_switch_off("FLUSHHEAP")) { put32(r, ST_NOT_SUPPORTED); snprintf(wb, wbn, "FLUSHHEAPTRANSITIONS: refused (FLUSHHEAP=off)"); return 1; }
        gpupv_sysmem_gpu_done(0);
        put32(r, ST_SUCCESS);
        snprintf(wb, wbn, "FLUSHHEAPTRANSITIONS: host-newer route-B buffers copied to the guest's pages, STATUS_SUCCESS");
        return 1;
    }
    case V_OPENRESOURCE:
        return open_resource(proc, a, after, r, n, wb, wbn);
    case V_BLT:
        memset(r, 0, 4); put32(r, blt(proc, a, after, wb, wbn)); *n = 4;
        return 1;
    default:
        return 0;
    }
}
