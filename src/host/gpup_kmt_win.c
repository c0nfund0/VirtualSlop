/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * gpup_kmt_win.c - GPU-P's host side on Windows (docs/GPUP_PLAN.md): the
 * D3DKMT calls (gdi32, looked up at run time) behind dev_gpupv.h's
 * GpupHost callbacks, on the backing adapter. Factored out of src/vslop.c
 * unchanged so that tools/gpup-relay-control can link the same code into
 * a host-only test program: dev_gpupv.c translates, this file makes the
 * real calls. The IoSpace mappings (iospace_map*) are the caller's: they
 * belong to a partition (vslop.c) or to the test program.
 */
#include <windows.h>
#include "host/gpup_kmt_win.h"

/* GPU-PV phase 2 (docs/GPUP_PLAN.md): the host adapter that the vGPU's
 * GETINTERNALADAPTERINFO describes, from D3DKMT in gdi32 - queries only:
 * the adapters are enumerated, queried and closed, no device is made.
 * Layouts: the Windows SDK's d3dkmthk.h (x64), written out here as the
 * MinGW-w64 this project builds with has no d3dkmthk.h; the calls are
 * looked up at run time. Every result is logged with its NTSTATUS.
 * VSLOP_GPUP_ADAPTER=HI:LO (hex, as logged) picks an adapter; else the
 * render adapter with the most dedicated video memory. The other
 * VSLOP_GPUP_* variables override what goes to the guest (gpupv_env()). */
typedef LONG KmtStatus;
typedef struct { UINT hAdapter; LUID luid; ULONG sources; BOOL precise; } KmtAdapterInfo;        /* D3DKMT_ADAPTERINFO */
typedef struct { ULONG n; KmtAdapterInfo *adapters; } KmtEnum2;                                   /* D3DKMT_ENUMADAPTERS2 */
typedef struct { UINT hAdapter; UINT type; void *data; UINT size; } KmtQuery;                     /* D3DKMT_QUERYADAPTERINFO */
typedef struct { UINT hAdapter; } KmtClose;                                                       /* D3DKMT_CLOSEADAPTER */
typedef struct { ULONGLONG dedicated_video, dedicated_system, shared_system; } KmtSegSize;        /* D3DKMT_SEGMENTSIZEINFO */
typedef struct { UINT phys_index; UINT key_type; WCHAR *dest; UINT *cch; } KmtPnpKey;            /* D3DKMT_QUERY_PHYSICAL_ADAPTER_PNP_KEY */
typedef KmtStatus (APIENTRY *KmtEnumFn)(KmtEnum2 *);
typedef KmtStatus (APIENTRY *KmtQueryFn)(const KmtQuery *);
typedef KmtStatus (APIENTRY *KmtCloseFn)(const KmtClose *);
typedef struct { UINT version; WCHAR name[260]; } KmtUmdName;                                     /* D3DKMT_UMDFILENAMEINFO */
enum { KMTQAI_UMDRIVERNAME = 1, KMTQAI_GETSEGMENTSIZE = 3, KMTQAI_ADAPTERREGISTRYINFO = 8, KMTQAI_DRIVERVERSION = 13, KMTQAI_ADAPTERTYPE = 15,
       KMTQAI_PHYSICALADAPTERPNPKEY = 41, KMTQAI_WDDM_2_7_CAPS = 70 };
#define KMT_MAX 16



/* dxgk_device_types from D3DKMT_ADAPTERTYPE, as a real host maps them
 * (WSL2 dump, docs/GPUP_PLAN.md: RTX 3080 type 0x31B -> 0xC03, Radeon
 * iGPU 0x2323 -> 0xC00): post device (bit 3) -> post device and post
 * device certain (bits 0, 1); display (bit 1) -> the two DWM clone child
 * id bits (10, 11); software (2) -> 2 and indirect display (6) -> 8 by
 * their names (not seen yet). */
static uint32_t kmt_device_types(uint32_t at)
{
    return (((at >> 3) & 1) ? 3u : 0u) | (at & 4) | (((at >> 6) & 1) << 8) | (((at >> 1) & 1) ? 0xC00u : 0u);
}

/* QUERYADAPTERINFO for the guest (dev_gpupv.c lists the read-only types
 * and sizes it forwards): the backing adapter, opened by its LUID once. */
typedef struct { LUID luid; UINT hAdapter; } KmtOpenLuid;                                          /* D3DKMT_OPENADAPTERFROMLUID */
typedef KmtStatus (APIENTRY *KmtOpenLuidFn)(KmtOpenLuid *);
static KmtQueryFn kmt_qa;
static KmtOpenLuidFn kmt_open;
static LUID kmt_luid;
static UINT kmt_h;
/* The host calls that carry the guest driver's private data (the host
 * driver may read parts of it as handles of this process): an invalid
 * handle raised as an exception there (strict handle checks; the
 * sandbox leaves them off under GPU-P, this is the second line) comes
 * back as STATUS_INVALID_HANDLE from the call, not the end of vslop.
 * kmt_guard: on this thread, around the call only. */
static PLAT_TLS int kmt_guard;
static PLAT_TLS int kmt_caught;
static LONG CALLBACK kmt_veh(EXCEPTION_POINTERS *e)
{
    if (!kmt_guard || !e || !e->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode == (DWORD)0xC0000008u && !(r->ExceptionFlags & EXCEPTION_NONCONTINUABLE)) {
        kmt_caught = 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void kmt_guard_on(void)
{
    static volatile LONG once;
    if (!InterlockedExchange(&once, 1)) AddVectoredExceptionHandler(1, kmt_veh);
    kmt_caught = 0;
    kmt_guard = 1;
}
static int32_t kmt_guard_off(int32_t st, const char *what)
{
    kmt_guard = 0;
    if (!kmt_caught) return st;
    vlog(LOG_NOTE, "gpup: host: %s raised STATUS_INVALID_HANDLE (the guest driver's data names a handle this process lacks): refused", what);
    return (int32_t)0xC0000008u;
}
static int32_t whp_gpup_qai(uint32_t type, void *data, uint32_t size)
{
    static int tried;
    if (!kmt_h && !tried++ && kmt_open) {
        KmtOpenLuid o;
        memset(&o, 0, sizeof o);
        o.luid = kmt_luid;
        KmtStatus st = kmt_open(&o);
        if (st >= 0) kmt_h = o.hAdapter;
        vlog(LOG_NOTE, "gpup: host: D3DKMTOpenAdapterFromLuid %08lX:%08lX for QUERYADAPTERINFO: NTSTATUS 0x%08lX",
             (unsigned long)kmt_luid.HighPart, (unsigned long)kmt_luid.LowPart, (unsigned long)st);
    }
    if (!kmt_h || !kmt_qa) return (int32_t)0xC00000BBu;   /* STATUS_NOT_SUPPORTED */
    KmtQuery q;
    memset(&q, 0, sizeof q);
    q.hAdapter = kmt_h; q.type = type; q.data = data; q.size = size;
    if (type != 0) return (int32_t)kmt_qa(&q);
    kmt_guard_on();   /* UMDRIVERPRIVATE: the guest UMD's bytes */
    int32_t st = (int32_t)kmt_qa(&q);
    return kmt_guard_off(st, "D3DKMTQueryAdapterInfo UMDRIVERPRIVATE");
}

/* Host objects behind the guest's (dev_gpupv.c's object proxy): one
 * D3DKMT device on the backing adapter, made at the first object,
 * destroyed with everything at objects_reset (the adapter's objects go
 * with their device). Layouts: d3dkmthk.h, x64. */
typedef struct { UINT64 hAdapter; UINT flags; UINT hDevice; void *cmd; UINT cmd_size; void *alloc; UINT alloc_size; void *patch; UINT patch_size; } KmtCreateDevice;   /* D3DKMT_CREATEDEVICE, 64 bytes */
typedef struct { UINT hDevice; } KmtDestroyDevice;
typedef struct { UINT hDevice; UINT pad; UINT type; UINT flags; UINT64 u[8]; UINT shared; UINT pad2; UINT hSync; UINT pad3; } KmtCreateSync2;   /* D3DKMT_CREATESYNCHRONIZATIONOBJECT2, 96 bytes */
typedef struct { UINT hSync; } KmtDestroySync;
_Static_assert(sizeof(KmtCreateDevice) == 64 && sizeof(KmtCreateSync2) == 96, "d3dkmthk.h x64 layouts");
typedef KmtStatus (APIENTRY *KmtCreateDeviceFn)(KmtCreateDevice *);
typedef KmtStatus (APIENTRY *KmtDestroyDeviceFn)(const KmtDestroyDevice *);
typedef KmtStatus (APIENTRY *KmtCreateSync2Fn)(KmtCreateSync2 *);
typedef KmtStatus (APIENTRY *KmtDestroySyncFn)(const KmtDestroySync *);
static KmtCreateDeviceFn kmt_cdev;
static KmtDestroyDeviceFn kmt_ddev;
static KmtCreateSync2Fn kmt_csync;
static KmtDestroySyncFn kmt_dsync;
static UINT kmt_dev;
static int32_t whp_gpup_qai(uint32_t type, void *data, uint32_t size);
static int32_t whp_gpup_device(void)
{
    if (kmt_dev) return 0;
    if (!kmt_cdev) return (int32_t)0xC00000BBu;
    uint8_t probe[4];
    whp_gpup_qai(13, probe, 4);   /* opens the adapter once */
    if (!kmt_h) return (int32_t)0xC00000BBu;
    KmtCreateDevice d;
    memset(&d, 0, sizeof d);
    d.hAdapter = kmt_h;
    KmtStatus st = kmt_cdev(&d);
    if (st >= 0) kmt_dev = d.hDevice;
    vlog(LOG_NOTE, "gpup: host: D3DKMTCreateDevice for the guest's objects: NTSTATUS 0x%08lX", (unsigned long)st);
    return (int32_t)st;
}
static int32_t whp_gpup_sync_create(uint32_t host_device, uint32_t type, uint32_t flags, uint64_t initial, uint32_t affinity,
                                    uint32_t *host, uint64_t *cpu_va, uint64_t *gpu_va)
{
    if (!host_device) {
        int32_t sd = whp_gpup_device();
        if (sd < 0) return sd;
        host_device = kmt_dev;
    }
    if (!kmt_csync || (type != 1 && type != 2 && type != 3 && type != 5)) return (int32_t)0xC00000BBu;
    KmtCreateSync2 c;
    int32_t st;
    memset(&c, 0, sizeof c);
    c.hDevice = host_device; c.type = type; c.flags = flags;
    c.u[0] = initial;   /* a fence's or a monitored fence's initial value; a mutex's state; a semaphore's maximum and count */
    if (type == 5) c.u[3] = affinity;   /* MonitoredFence: +0 initial, +8 CPU VA, +16 GPU VA (out), +24 engine affinity */
    st = (int32_t)kmt_csync(&c);
    if (st >= 0) { *host = c.hSync; *cpu_va = type == 5 ? c.u[1] : 0; *gpu_va = type == 5 ? c.u[2] : 0; }
    return st;
}
static void whp_gpup_sync_destroy(uint32_t host)
{
    if (!kmt_dsync || !host) return;
    KmtDestroySync d = { host };
    kmt_dsync(&d);
}
static int32_t whp_gpup_device_create(uint32_t flags, uint32_t *host)
{
    if (!kmt_cdev) return (int32_t)0xC00000BBu;
    uint8_t probe[4];
    whp_gpup_qai(13, probe, 4);   /* opens the adapter once */
    if (!kmt_h) return (int32_t)0xC00000BBu;
    KmtCreateDevice d;
    memset(&d, 0, sizeof d);
    d.hAdapter = kmt_h; d.flags = flags & 7u;
    KmtStatus st = kmt_cdev(&d);
    if (st >= 0) *host = d.hDevice;
    return (int32_t)st;
}
static void whp_gpup_device_destroy(uint32_t host)
{
    if (!kmt_ddev || !host) return;
    KmtDestroyDevice d = { host };
    kmt_ddev(&d);
}
/* D3DKMT_CREATEALLOCATION (x64, 72 bytes): +0 hDevice, +4 hResource,
 * +8 hGlobalShare, +16 the runtime's private data, +24 its size, +32 the
 * driver private data (or a standard allocation), +40 its size, +44 the
 * count, +48 D3DDDI_ALLOCATIONINFO2[], +56 flags, +64 the runtime's
 * resource handle. D3DDDI_ALLOCATIONINFO2 (96 bytes): +0 hAllocation,
 * +8 pSystemMem, +16 driver private data, +24 its size, +28 VidPN
 * source, +32 flags, +40 GPU VA, +48 priority. D3DKMT_DESTROYALLOCATION2
 * (24 bytes): +0 hDevice, +4 hResource, +8 the list, +16 the count, +20
 * flags. */
typedef struct { UINT hAllocation, pad; const void *sysmem; const void *priv; UINT priv_len, vidpn, flags, pad2; UINT64 gpuva, prio, reserved[5]; } KmtAllocInfo2;
typedef struct { UINT hDevice, hResource, hGlobalShare, pad; const void *runtime; UINT runtime_len, pad2; const void *priv; UINT priv_len, count;
                 KmtAllocInfo2 *info; UINT flags, pad3; UINT64 runtime_handle; } KmtCreateAlloc;
typedef struct { UINT hDevice, hResource; const UINT *list; UINT count, flags; } KmtDestroyAlloc2;
_Static_assert(sizeof(KmtAllocInfo2) == 96 && sizeof(KmtCreateAlloc) == 72 && sizeof(KmtDestroyAlloc2) == 24, "d3dkmthk.h allocation layouts");
typedef KmtStatus (APIENTRY *KmtCreateAllocFn)(KmtCreateAlloc *);
typedef KmtStatus (APIENTRY *KmtDestroyAlloc2Fn)(const KmtDestroyAlloc2 *);
static KmtCreateAllocFn kmt_calloc;
static KmtDestroyAlloc2Fn kmt_dalloc;
static int32_t whp_gpup_alloc_create(GpupAlloc *a)
{
    static KmtAllocInfo2 info[GPUP_ALLOC_MAX];
    if (!kmt_calloc || !a->device || !a->count || a->count > GPUP_ALLOC_MAX) return (int32_t)0xC00000BBu;
    memset(info, 0, sizeof info[0] * a->count);
    for (uint32_t i = 0; i < a->count; i++) {
        info[i].priv = a->alloc[i].priv; info[i].priv_len = a->alloc[i].priv_len;
        info[i].vidpn = a->alloc[i].vidpn; info[i].flags = a->alloc[i].flags;
    }
    KmtCreateAlloc c;
    memset(&c, 0, sizeof c);
    c.hDevice = a->device; c.hResource = a->resource;
    c.runtime = a->runtime; c.runtime_len = a->runtime_len;
    c.priv = a->priv; c.priv_len = a->priv_len;
    c.count = a->count; c.info = info; c.flags = a->flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_calloc(&c), "D3DKMTCreateAllocation2");
    if (st >= 0) {
        a->resource_out = c.hResource;
        for (uint32_t i = 0; i < a->count; i++) a->alloc[i].handle = info[i].hAllocation;
    }
    return st;
}
static void whp_gpup_alloc_destroy(uint32_t device, uint32_t resource, const uint32_t *allocs, uint32_t count)
{
    if (!kmt_dalloc || !device) return;
    KmtDestroyAlloc2 d;
    memset(&d, 0, sizeof d);
    d.hDevice = device; d.hResource = resource; d.list = count ? (const UINT *)allocs : NULL; d.count = count;
    d.flags = 1;   /* AssumeNotInUse: the guest's objects are gone */
    kmt_dalloc(&d);
}
/* Route B (dev_gpupv_present.c): host memory vslop owns, and a standard
 * EXISTINGHEAP allocation over it - D3DKMT_CREATEALLOCATION with flags
 * ExistingSysMem (bit 5) and StandardAllocation (bit 16), the
 * D3DKMT_CREATESTANDARDALLOCATION (24 bytes: +0 type 1 EXISTINGHEAP, +8
 * the size, +16 flags) where the driver data goes, one allocation whose
 * pSystemMem is the buffer. No guest bytes reach the host driver. */
static void *whp_gpup_buf_alloc(uint64_t size)
{
    if (!size || size > (1ull << 30)) return NULL;
    return VirtualAlloc(NULL, (SIZE_T)size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}
static void whp_gpup_buf_free(void *mem, uint64_t size)
{
    (void)size;
    if (mem) VirtualFree(mem, 0, MEM_RELEASE);
}
static int32_t whp_gpup_alloc_std(uint32_t dev, void *mem, uint64_t size, uint32_t *alloc)
{
    static KmtAllocInfo2 info;
    struct { UINT type, pad; UINT64 size; UINT flags, pad2; } std;
    _Static_assert(sizeof std == 24, "D3DKMT_CREATESTANDARDALLOCATION");
    if (!kmt_calloc || !dev || !mem) return (int32_t)0xC00000BBu;
    memset(&info, 0, sizeof info);
    memset(&std, 0, sizeof std);
    std.type = 1; std.size = size;
    info.sysmem = mem;
    KmtCreateAlloc c;
    memset(&c, 0, sizeof c);
    c.hDevice = dev; c.priv = &std; c.priv_len = sizeof std; c.count = 1; c.info = &info; c.flags = 0x10020u;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_calloc(&c), "D3DKMTCreateAllocation2 (EXISTINGHEAP)");
    if (st >= 0) *alloc = info.hAllocation;
    vlog(LOG_NOTE, "gpup: host: D3DKMTCreateAllocation2 EXISTINGHEAP %llu bytes: NTSTATUS 0x%08X, allocation 0x%X", (unsigned long long)size,
         (unsigned)st, st >= 0 ? (unsigned)info.hAllocation : 0u);
    return st;
}
/* GPU VA and residency (x64): D3DDDI_MAPGPUVIRTUALADDRESS (104 bytes:
 * +0 paging queue, +8 base, +16 min, +24 max, +32 allocation, +40
 * offset, +48 size in pages, +56 protection, +64 driver protection, +88
 * VA out, +96 paging fence out), D3DDDI_RESERVEGPUVIRTUALADDRESS (72:
 * +0 adapter, +8 base, +16 min, +24 max, +32 size, +40 type, +48 driver
 * protection, +56 VA, +64 fence), D3DKMT_FREEGPUVIRTUALADDRESS (24),
 * D3DDDI_MAKERESIDENT (48: +0 queue, +4 count, +8 list, +16 priorities,
 * +24 flags, +32 fence, +40 trim), D3DKMT_EVICT (32: +0 device, +4
 * count, +8 list, +16 flags, +24 trim). */
typedef struct { UINT pq, pad; UINT64 base, min, max; UINT alloc, pad2; UINT64 offset, size, prot, dprot; UINT r0, pad3; UINT64 r1, va, fence; } KmtMapVa;
typedef struct { UINT adapter, pad; UINT64 base, min, max, size; UINT type, pad2; UINT64 dprot, va, fence; } KmtReserveVa;
typedef struct { UINT adapter, pad; UINT64 base, size; } KmtFreeVa;
typedef struct { UINT pq, count; const UINT *list; const UINT *prio; UINT flags, pad; UINT64 fence, trim; } KmtMakeResident;
typedef struct { UINT dev, count; const UINT *list; UINT flags, pad; UINT64 trim; } KmtEvict;
_Static_assert(sizeof(KmtMapVa) == 104 && sizeof(KmtReserveVa) == 72 && sizeof(KmtFreeVa) == 24 && sizeof(KmtMakeResident) == 48 &&
               sizeof(KmtEvict) == 32, "d3dkmthk.h GPU VA layouts");
typedef KmtStatus (APIENTRY *KmtPtrFn)(void *);
static KmtPtrFn kmt_mapva, kmt_resva, kmt_freeva, kmt_mkres, kmt_evict;
static int32_t whp_gpup_map_va(GpupMapVa *m)
{
    if (!kmt_mapva) return (int32_t)0xC00000BBu;
    KmtMapVa k;
    memset(&k, 0, sizeof k);
    k.pq = m->pq; k.base = m->base; k.min = m->min; k.max = m->max; k.alloc = m->alloc;
    k.offset = m->offset; k.size = m->size; k.prot = m->protection; k.dprot = m->driver_protection;
    int32_t st = (int32_t)kmt_mapva(&k);
    m->va = k.va; m->fence = k.fence;
    return st;
}
static int32_t whp_gpup_reserve_va(uint64_t base, uint64_t min, uint64_t max, uint64_t size, uint32_t type, uint64_t dprot, uint64_t *va, uint64_t *fence)
{
    uint8_t probe[4];
    if (!kmt_h) whp_gpup_qai(13, probe, 4);
    if (!kmt_resva || !kmt_h) return (int32_t)0xC00000BBu;
    KmtReserveVa k;
    memset(&k, 0, sizeof k);
    k.adapter = kmt_h; k.base = base; k.min = min; k.max = max; k.size = size; k.type = type; k.dprot = dprot;
    int32_t st = (int32_t)kmt_resva(&k);
    *va = k.va; *fence = k.fence;
    return st;
}
static void whp_gpup_free_va(uint64_t base, uint64_t size)
{
    if (!kmt_freeva || !kmt_h) return;
    KmtFreeVa k = { kmt_h, 0, base, size };
    kmt_freeva(&k);
}
static int32_t whp_gpup_make_resident(uint32_t pq, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *fence, uint64_t *trim)
{
    static UINT prio[4096];
    if (!kmt_mkres || count > 4096) return (int32_t)0xC00000BBu;
    for (uint32_t i = 0; i < count; i++) prio[i] = 0x78000000u;   /* D3DDDI_ALLOCATIONPRIORITY_NORMAL */
    KmtMakeResident k;
    memset(&k, 0, sizeof k);
    k.pq = pq; k.count = count; k.list = (const UINT *)allocs; k.prio = prio; k.flags = flags;
    int32_t st = (int32_t)kmt_mkres(&k);
    *fence = k.fence; *trim = k.trim;
    return st;
}
static int32_t whp_gpup_evict(uint32_t device, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *trim)
{
    if (!kmt_evict) return (int32_t)0xC00000BBu;
    KmtEvict k;
    memset(&k, 0, sizeof k);
    k.dev = device; k.count = count; k.list = (const UINT *)allocs; k.flags = flags;
    int32_t st = (int32_t)kmt_evict(&k);
    *trim = k.trim;
    return st;
}
/* CPU waits and signals, locks (x64 layouts):
 * D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU (40): +0 hDevice, +4 count,
 * +8 handles, +16 fence values, +24 hAsyncEvent, +32 flags;
 * D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU (32): +0 hDevice, +4 count,
 * +8 handles, +16 fence values, +24 flags; D3DKMT_LOCK2 (24): +0 hDevice,
 * +4 hAllocation, +8 flags, +16 pData; D3DKMT_UNLOCK2 (8). */
typedef struct { UINT dev, count; const UINT *objs; const UINT64 *values; HANDLE ev; UINT flags, pad; } KmtWaitCpu;
_Static_assert(sizeof(KmtWaitCpu) == 40, "D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU");
typedef struct { UINT dev, count; const UINT *objs; const UINT64 *values; UINT flags, pad; } KmtSignalCpu;
_Static_assert(sizeof(KmtSignalCpu) == 32, "D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU");
typedef struct { UINT dev, alloc, flags, pad; void *data; } KmtLock2;
_Static_assert(sizeof(KmtLock2) == 24, "D3DKMT_LOCK2");
typedef struct { UINT dev, alloc; } KmtUnlock2;
static KmtPtrFn kmt_waitcpu, kmt_sigcpu, kmt_lock2, kmt_unlock2;
static int32_t whp_gpup_wait_start(uint32_t dev, const uint32_t *objs, const uint64_t *values, uint32_t count, uint32_t flags, uint64_t *token)
{
    if (!kmt_waitcpu) return (int32_t)0xC00000BBu;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ev) return (int32_t)0xC000009Au;
    KmtWaitCpu k;
    memset(&k, 0, sizeof k);
    k.dev = dev; k.count = count; k.objs = (const UINT *)objs; k.values = (const UINT64 *)values; k.ev = ev; k.flags = flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_waitcpu(&k), "D3DKMTWaitForSynchronizationObjectFromCpu");
    if (st < 0) { CloseHandle(ev); return st; }
    *token = (uint64_t)(uintptr_t)ev;
    return st;
}
static int whp_gpup_wait_poll(uint64_t token)
{
    return token && WaitForSingleObject((HANDLE)(uintptr_t)token, 0) == WAIT_OBJECT_0;
}
static void whp_gpup_wait_end(uint64_t token)
{
    if (token) CloseHandle((HANDLE)(uintptr_t)token);   /* the host's wait keeps its own reference while it runs */
}
static int32_t whp_gpup_signal_cpu(uint32_t dev, const uint32_t *objs, uint32_t count, uint64_t value, uint32_t flags)
{
    static UINT64 vals[32];
    if (!kmt_sigcpu || count > 32) return (int32_t)0xC00000BBu;
    for (uint32_t i = 0; i < count; i++) vals[i] = value;
    KmtSignalCpu k;
    memset(&k, 0, sizeof k);
    k.dev = dev; k.count = count; k.objs = (const UINT *)objs; k.values = vals; k.flags = flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_sigcpu(&k), "D3DKMTSignalSynchronizationObjectFromCpu");
    return st;
}
static int32_t whp_gpup_lock2(uint32_t dev, uint32_t alloc, uint32_t flags, uint64_t *va, uint64_t *size)
{
    if (!kmt_lock2) return (int32_t)0xC00000BBu;
    KmtLock2 k;
    memset(&k, 0, sizeof k);
    k.dev = dev; k.alloc = alloc; k.flags = flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_lock2(&k), "D3DKMTLock2");
    if (st < 0 || !k.data) return st < 0 ? st : (int32_t)0xC0000001u;
    MEMORY_BASIC_INFORMATION mb;
    if (!VirtualQuery(k.data, &mb, sizeof mb) || mb.State != MEM_COMMIT) {
        KmtUnlock2 u = { dev, alloc };
        kmt_unlock2(&u);
        return (int32_t)0xC0000001u;
    }
    *va = (uint64_t)(uintptr_t)k.data;
    *size = (uint64_t)mb.RegionSize - ((uint64_t)(uintptr_t)k.data - (uint64_t)(uintptr_t)mb.BaseAddress);   /* to the region's end */
    vlog(LOG_NOTE, "gpup: host: LOCK2 0x%X: 0x%llX bytes mapped (type 0x%lX, protection 0x%lX)", (unsigned)alloc,
         (unsigned long long)*size, (unsigned long)mb.Type, (unsigned long)mb.Protect);
    return st;
}
static void whp_gpup_unlock2(uint32_t dev, uint32_t alloc)
{
    if (!kmt_unlock2) return;
    KmtUnlock2 u = { dev, alloc };
    kmt_guard_on();
    kmt_guard_off((int32_t)kmt_unlock2(&u), "D3DKMTUnlock2");
}
/* GPU work (x64 layouts): D3DKMT_SUBMITCOMMAND (384): +0 the command
 * buffer, +8 length, +12 flags, +16 present history token, +24 broadcast
 * count, +28 contexts[64], +288 private data, +296 its size, +300
 * primaries' count, +304 primaries[16], +368 history count, +376 the
 * history buffers. D3DKMT_SIGNALSYNCHRONIZATIONOBJECT2 (464): +0
 * hContext, +4 count, +8 objects[32], +136 flags, +140 broadcast count,
 * +144 contexts[64], +400 the fence value (union of 64).
 * D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 (96): +0 count, +8 objects,
 * +16 flags, +20 broadcast count, +24 contexts, +32 the union (fence
 * value or monitored values). D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU
 * (80): +0 hContext, +4 count, +8 objects, +16 the union. */
typedef struct {
    UINT64 cmdbuf; UINT length, flags; UINT64 token; UINT nctx, ctx[64], res; const void *priv; UINT priv_len, nprim, prim[16], nhist, res1;
    const UINT *hist;
} KmtSubmit;
_Static_assert(sizeof(KmtSubmit) == 384, "D3DKMT_SUBMITCOMMAND");
typedef struct { UINT ctx, count, objs[32], flags, nbc, bc[64]; UINT64 u[8]; } KmtSignal2;
_Static_assert(sizeof(KmtSignal2) == 464, "D3DKMT_SIGNALSYNCHRONIZATIONOBJECT2");
typedef struct { UINT count, pad; const UINT *objs; UINT flags, nbc; const UINT *bc; UINT64 u[8]; } KmtSignalGpu2;
_Static_assert(sizeof(KmtSignalGpu2) == 96, "D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2");
typedef struct { UINT ctx, count; const UINT *objs; UINT64 u[8]; } KmtWaitGpu;
_Static_assert(sizeof(KmtWaitGpu) == 80, "D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU");
static KmtPtrFn kmt_submit, kmt_sig2, kmt_siggpu2, kmt_waitgpu;
static int32_t whp_gpup_submit(const GpupSubmit *s)
{
    if (!kmt_submit || s->nctx > 64 || s->nprim > 16) return (int32_t)0xC00000BBu;
    static KmtSubmit k;
    memset(&k, 0, sizeof k);
    k.cmdbuf = s->cmdbuf; k.length = s->length; k.flags = s->flags; k.nctx = s->nctx;
    memcpy(k.ctx, s->ctx, 4u * s->nctx);
    k.priv = s->priv_len ? s->priv : NULL; k.priv_len = s->priv_len;
    k.nprim = s->nprim; memcpy(k.prim, s->prim, 4u * s->nprim);
    k.nhist = s->nhist; k.hist = s->nhist ? (const UINT *)s->hist : NULL;
    kmt_guard_on();
    return kmt_guard_off((int32_t)kmt_submit(&k), "D3DKMTSubmitCommand");
}
static int32_t whp_gpup_signal_gpu(const uint32_t *ctx, uint32_t nctx, const uint32_t *objs, uint32_t nobj, uint32_t flags, uint64_t value,
                                   const uint64_t *mvalues)
{
    if (!nctx || nctx > 64 || nobj > 32) return (int32_t)0xC000000Du;
    int32_t st;
    kmt_guard_on();
    if (mvalues) {
        if (!kmt_siggpu2) { kmt_guard_off(0, "none"); return (int32_t)0xC00000BBu; }
        KmtSignalGpu2 k;
        memset(&k, 0, sizeof k);
        k.count = nobj; k.objs = (const UINT *)objs; k.flags = flags; k.nbc = nctx; k.bc = (const UINT *)ctx;
        k.u[0] = (UINT64)(uintptr_t)mvalues;
        st = kmt_guard_off((int32_t)kmt_siggpu2(&k), "D3DKMTSignalSynchronizationObjectFromGpu2");
    } else {
        if (!kmt_sig2) { kmt_guard_off(0, "none"); return (int32_t)0xC00000BBu; }
        static KmtSignal2 k;
        memset(&k, 0, sizeof k);
        k.ctx = ctx[0]; k.count = nobj; memcpy(k.objs, objs, 4u * nobj); k.flags = flags;
        k.nbc = nctx - 1; memcpy(k.bc, ctx + 1, 4u * (nctx - 1));
        k.u[0] = value;
        st = kmt_guard_off((int32_t)kmt_sig2(&k), "D3DKMTSignalSynchronizationObject2");
    }
    return st;
}
static int32_t whp_gpup_wait_gpu(uint32_t ctx, const uint32_t *objs, uint32_t nobj, const uint64_t *values, int legacy)
{
    if (!kmt_waitgpu) return (int32_t)0xC00000BBu;
    KmtWaitGpu k;
    memset(&k, 0, sizeof k);
    k.ctx = ctx; k.count = nobj; k.objs = (const UINT *)objs;
    if (legacy) k.u[0] = values[0]; else k.u[0] = (UINT64)(uintptr_t)values;
    kmt_guard_on();
    return kmt_guard_off((int32_t)kmt_waitgpu(&k), "D3DKMTWaitForSynchronizationObjectFromGpu");
}
static uint64_t whp_gpup_alloc_size(uint32_t dev, uint32_t alloc)
{
    uint64_t va = 0, size = 0;
    if (whp_gpup_lock2(dev, alloc, 0, &va, &size) < 0) return 0;
    whp_gpup_unlock2(dev, alloc);
    return (size + 4095u) & ~4095ull;
}
static uint64_t whp_gpup_bounce_alloc(uint64_t size)
{
    return (uint64_t)(uintptr_t)VirtualAlloc(NULL, (SIZE_T)size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}
static void whp_gpup_bounce_free(uint64_t va, uint64_t size)
{
    (void)size;
    if (va) VirtualFree((void *)(uintptr_t)va, 0, MEM_RELEASE);
}
/* D3DKMT_ESCAPE (x64, 32 bytes): +0 hAdapter, +4 hDevice, +8 type, +12
 * flags, +16 the private data, +24 its size, +28 hContext. */
typedef struct { UINT hAdapter, hDevice, type, flags; void *priv; UINT priv_len, hContext; } KmtEscape;
_Static_assert(sizeof(KmtEscape) == 32, "D3DKMT_ESCAPE");
typedef KmtStatus (APIENTRY *KmtEscapeFn)(const KmtEscape *);
static KmtEscapeFn kmt_esc;
static int32_t whp_gpup_escape(uint32_t device, uint32_t context, uint32_t flags, uint8_t *data, uint32_t len)
{
    uint8_t probe[4];
    if (!kmt_h) whp_gpup_qai(13, probe, 4);   /* opens the adapter once */
    if (!kmt_esc || !kmt_h) return (int32_t)0xC00000BBu;
    KmtEscape e;
    memset(&e, 0, sizeof e);
    e.hAdapter = kmt_h; e.hDevice = device; e.type = 0; e.flags = flags; e.priv = len ? data : NULL; e.priv_len = len; e.hContext = context;
    kmt_guard_on();
    return kmt_guard_off((int32_t)kmt_esc(&e), "D3DKMTEscape");
}
/* D3DKMT_CREATEPAGINGQUEUE (x64, 32 bytes): +0 hDevice, +4 priority,
 * +8 hPagingQueue, +12 hSyncObject, +16 the fence's CPU VA (out), +24
 * the physical adapter. D3DDDI_DESTROYPAGINGQUEUE: the queue. */
typedef struct { UINT hDevice; INT priority; UINT hPagingQueue, hSync; void *fence; UINT adapter, pad; } KmtCreatePq;
_Static_assert(sizeof(KmtCreatePq) == 32, "D3DKMT_CREATEPAGINGQUEUE");
typedef KmtStatus (APIENTRY *KmtCreatePqFn)(KmtCreatePq *);
typedef KmtStatus (APIENTRY *KmtDestroyPqFn)(const UINT *);
static KmtCreatePqFn kmt_cpq;
static KmtDestroyPqFn kmt_dpq;
static int32_t whp_gpup_pq_create(uint32_t dev, int32_t priority, uint32_t *pq, uint32_t *sync, uint64_t *cpu_va)
{
    if (!kmt_cpq || !dev) return (int32_t)0xC00000BBu;
    KmtCreatePq c;
    memset(&c, 0, sizeof c);
    c.hDevice = dev; c.priority = priority;
    KmtStatus st = kmt_cpq(&c);
    if (st >= 0) { *pq = c.hPagingQueue; *sync = c.hSync; *cpu_va = (uint64_t)(uintptr_t)c.fence; }
    return (int32_t)st;
}
static void whp_gpup_pq_destroy(uint32_t pq)
{
    if (!kmt_dpq || !pq) return;
    UINT h = pq;
    kmt_dpq(&h);
}
/* D3DKMT_CREATECONTEXTVIRTUAL (x64, 40 bytes): +0 hDevice, +4 node, +8
 * engine affinity, +12 flags, +16 private data pointer, +24 its size,
 * +28 client hint, +32 hContext (out). D3DKMT_DESTROYCONTEXT: hContext. */
typedef struct { UINT hDevice, node, affinity, flags; void *priv; UINT priv_len, hint, hContext, pad; } KmtCreateCtx;
_Static_assert(sizeof(KmtCreateCtx) == 40, "D3DKMT_CREATECONTEXTVIRTUAL");
typedef KmtStatus (APIENTRY *KmtCreateCtxFn)(KmtCreateCtx *);
typedef KmtStatus (APIENTRY *KmtDestroyCtxFn)(const UINT *);
static KmtCreateCtxFn kmt_cctx;
static KmtDestroyCtxFn kmt_dctx;
static int32_t whp_gpup_context_create(uint32_t dev, uint32_t node, uint32_t affinity, uint32_t flags, uint32_t hint,
                                       uint8_t *priv, uint32_t priv_len, uint32_t *host)
{
    if (!kmt_cctx || !dev) return (int32_t)0xC00000BBu;
    KmtCreateCtx c;
    memset(&c, 0, sizeof c);
    c.hDevice = dev; c.node = node; c.affinity = affinity; c.flags = flags; c.hint = hint;
    c.priv = priv_len ? priv : NULL; c.priv_len = priv_len;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_cctx(&c), "D3DKMTCreateContextVirtual");
    if (st >= 0) *host = c.hContext;
    return st;
}
static void whp_gpup_context_destroy(uint32_t host)
{
    if (!kmt_dctx || !host) return;
    UINT h = host;
    kmt_dctx(&h);
}
/* D3DKMT_CREATECONTEXT (legacy, x64, 96 bytes): +0 hDevice, +4 node, +8
 * engine affinity, +12 flags, +16 private data pointer, +24 its size,
 * +28 client hint; out: +32 hContext, +40 pCommandBuffer, +48
 * CommandBufferSize, +56 pAllocationList, +64 AllocationListSize, +72
 * pPatchLocationList, +80 PatchLocationListSize, +88 CommandBuffer (GPU
 * VA). The offsets match what dxgkrnl's NtGdiDdDDICreateContext writes
 * back (public symbols, facts only). gpup ctxprobe only. */
typedef struct {
    UINT hDevice, node, affinity, flags; const void *priv; UINT priv_len, hint, hContext, pad0;
    void *cmdbuf; UINT cmdbuf_size, pad1; void *alloc_list; UINT alloc_list_size, pad2; void *patch_list; UINT patch_list_size, pad3;
    uint64_t cmdbuf_va;
} KmtCreateCtxLegacy;
_Static_assert(sizeof(KmtCreateCtxLegacy) == 96, "D3DKMT_CREATECONTEXT");
_Static_assert(offsetof(KmtCreateCtxLegacy, cmdbuf_size) == 48 && offsetof(KmtCreateCtxLegacy, alloc_list_size) == 64 &&
               offsetof(KmtCreateCtxLegacy, patch_list_size) == 80, "D3DKMT_CREATECONTEXT outputs");
typedef KmtStatus (APIENTRY *KmtCreateCtxLegacyFn)(KmtCreateCtxLegacy *);
static KmtCreateCtxLegacyFn kmt_cctx_legacy;
static int32_t whp_gpup_ctx_probe(uint32_t dev, uint32_t node, uint32_t flags, uint32_t hint, const uint8_t *priv, uint32_t priv_len,
                                  GpupCtxProbe *out)
{
    if (!kmt_cctx_legacy || !dev) return (int32_t)0xC00000BBu;
    KmtCreateCtxLegacy c;
    memset(&c, 0, sizeof c);
    c.hDevice = dev; c.node = node; c.flags = flags; c.hint = hint;
    c.priv = priv_len ? priv : NULL; c.priv_len = priv_len;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_cctx_legacy(&c), "D3DKMTCreateContext");
    memset(out, 0, sizeof *out);
    out->cmdbuf_size = c.cmdbuf_size; out->alloc_list_size = c.alloc_list_size; out->patch_list_size = c.patch_list_size;
    out->cmdbuf = c.cmdbuf != NULL; out->alloc_list = c.alloc_list != NULL; out->patch_list = c.patch_list != NULL;
    if (st >= 0 && c.hContext && kmt_dctx) { UINT h = c.hContext; kmt_dctx(&h); }
    return st;
}
/* D3DKMT_QUERYSTATISTICS (x64, 0x328 bytes): +0 type, +4 adapter LUID,
 * +16 hProcess (NULL: adapter-level types only), +24 the result (0x308),
 * +0x320 the type's input (indices) */
typedef KmtStatus (APIENTRY *KmtQueryStatsFn)(void *);
static KmtQueryStatsFn kmt_qstats;
static int32_t whp_gpup_stats(uint32_t type, const uint8_t in[8], uint8_t *result, uint32_t len)
{
    static uint8_t q[0x328];
    if (!kmt_qstats || len > 0x308) return (int32_t)0xC00000BBu;
    memset(q, 0, sizeof q);
    memcpy(q, &type, 4);
    memcpy(q + 4, &kmt_luid.LowPart, 4); memcpy(q + 8, &kmt_luid.HighPart, 4);
    memcpy(q + 0x320, in, 8);
    KmtStatus st = kmt_qstats(q);
    if (st >= 0) memcpy(result, q + 24, len);
    return (int32_t)st;
}
static void whp_gpup_objects_reset(void)
{
    if (!kmt_dev || !kmt_ddev) return;
    KmtDestroyDevice d = { kmt_dev };
    KmtStatus st = kmt_ddev(&d);
    vlog(LOG_NOTE, "gpup: host: D3DKMTDestroyDevice (the guest's objects with it): NTSTATUS 0x%08lX", (unsigned long)st);
    kmt_dev = 0;
}

int gpup_kmt_host(GpupHost *out, int *by_luid)
{
    GpupHost best, cur;
    memset(&best, 0, sizeof best);
    HMODULE g = GetModuleHandleW(L"gdi32.dll");
    if (!g) g = LoadLibraryExW(L"gdi32.dll", NULL, 0x800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    KmtEnumFn en = g ? (KmtEnumFn)(void (*)(void))GetProcAddress(g, "D3DKMTEnumAdapters2") : NULL;
    KmtQueryFn qa = g ? (KmtQueryFn)(void (*)(void))GetProcAddress(g, "D3DKMTQueryAdapterInfo") : NULL;
    KmtCloseFn cl = g ? (KmtCloseFn)(void (*)(void))GetProcAddress(g, "D3DKMTCloseAdapter") : NULL;
    kmt_qa = qa;
    kmt_open = g ? (KmtOpenLuidFn)(void (*)(void))GetProcAddress(g, "D3DKMTOpenAdapterFromLuid") : NULL;
    kmt_cdev = g ? (KmtCreateDeviceFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateDevice") : NULL;
    kmt_ddev = g ? (KmtDestroyDeviceFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyDevice") : NULL;
    kmt_csync = g ? (KmtCreateSync2Fn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateSynchronizationObject2") : NULL;
    kmt_dsync = g ? (KmtDestroySyncFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroySynchronizationObject") : NULL;
    kmt_mapva = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTMapGpuVirtualAddress") : NULL;
    kmt_resva = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTReserveGpuVirtualAddress") : NULL;
    kmt_freeva = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTFreeGpuVirtualAddress") : NULL;
    kmt_mkres = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTMakeResident") : NULL;
    kmt_evict = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTEvict") : NULL;
    kmt_waitcpu = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTWaitForSynchronizationObjectFromCpu") : NULL;
    kmt_sigcpu = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTSignalSynchronizationObjectFromCpu") : NULL;
    kmt_lock2 = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTLock2") : NULL;
    kmt_unlock2 = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTUnlock2") : NULL;
    kmt_submit = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTSubmitCommand") : NULL;
    kmt_sig2 = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTSignalSynchronizationObject2") : NULL;
    kmt_siggpu2 = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTSignalSynchronizationObjectFromGpu2") : NULL;
    kmt_waitgpu = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTWaitForSynchronizationObjectFromGpu") : NULL;
    kmt_esc = g ? (KmtEscapeFn)(void (*)(void))GetProcAddress(g, "D3DKMTEscape") : NULL;
    kmt_calloc = g ? (KmtCreateAllocFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateAllocation2") : NULL;
    kmt_dalloc = g ? (KmtDestroyAlloc2Fn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyAllocation2") : NULL;
    kmt_cpq = g ? (KmtCreatePqFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreatePagingQueue") : NULL;
    kmt_dpq = g ? (KmtDestroyPqFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyPagingQueue") : NULL;
    kmt_cctx = g ? (KmtCreateCtxFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateContextVirtual") : NULL;
    kmt_dctx = g ? (KmtDestroyCtxFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyContext") : NULL;
    kmt_cctx_legacy = g ? (KmtCreateCtxLegacyFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateContext") : NULL;
    kmt_qstats = g ? (KmtQueryStatsFn)(void (*)(void))GetProcAddress(g, "D3DKMTQueryStatistics") : NULL;
    if (!en || !qa || !cl) {
        vlog(LOG_NOTE, "gpup: host: no D3DKMT in gdi32 (EnumAdapters2 %s, QueryAdapterInfo %s, CloseAdapter %s): "
             "GETINTERNALADAPTERINFO made up", en ? "found" : "missing", qa ? "found" : "missing", cl ? "found" : "missing");
        return -1;
    }
    static KmtAdapterInfo ad[KMT_MAX];
    KmtEnum2 e;
    memset(&e, 0, sizeof e);
    memset(ad, 0, sizeof ad);
    e.n = KMT_MAX;
    e.adapters = ad;
    KmtStatus st = en(&e);
    vlog(LOG_NOTE, "gpup: host: D3DKMTEnumAdapters2: NTSTATUS 0x%08lX, %lu adapter(s)", (unsigned long)st, (unsigned long)e.n);
    if (st < 0) return -1;
    uint32_t want_hi = 0, want_lo = 0, want = 0;
    {
        const char *w = getenv("VSLOP_GPUP_ADAPTER");
        unsigned long hi, lo;
        if (w && *w && sscanf(w, "%lx:%lx", &hi, &lo) == 2) { want = 1; want_hi = (uint32_t)hi; want_lo = (uint32_t)lo; }
        else if (w && *w) vlog(LOG_WARN, "note: VSLOP_GPUP_ADAPTER: not HI:LO in hex (as the log shows a LUID), ignored");
    }
    ULONGLONG best_mem = 0;
    int picked = 0;
    for (ULONG i = 0; i < e.n && i < KMT_MAX; i++) {
        KmtQuery q;
        memset(&cur, 0, sizeof cur);
        cur.luid_lo = ad[i].luid.LowPart;
        cur.luid_hi = (uint32_t)ad[i].luid.HighPart;
        UINT atype = 0, ver = 0;
        KmtSegSize seg;
        memset(&seg, 0, sizeof seg);
        static WCHAR reg[4 * 260];   /* D3DKMT_ADAPTERREGISTRYINFO: adapter, BIOS, DAC, chip strings */
        memset(reg, 0, sizeof reg);
        q.hAdapter = ad[i].hAdapter; q.type = KMTQAI_ADAPTERTYPE; q.data = &atype; q.size = sizeof atype;
        KmtStatus s1 = qa(&q);
        q.type = KMTQAI_DRIVERVERSION; q.data = &ver; q.size = sizeof ver;
        KmtStatus s2 = qa(&q);
        q.type = KMTQAI_GETSEGMENTSIZE; q.data = &seg; q.size = sizeof seg;
        KmtStatus s3 = qa(&q);
        q.type = KMTQAI_ADAPTERREGISTRYINFO; q.data = reg; q.size = sizeof reg;
        KmtStatus s4 = qa(&q);
        static WCHAR key[512];
        UINT cch = 512;
        memset(key, 0, sizeof key);
        KmtPnpKey pk = { 0, 1 /* D3DKMT_PNP_KEY_HARDWARE */, key, &cch };
        q.type = KMTQAI_PHYSICALADAPTERPNPKEY; q.data = &pk; q.size = sizeof pk;
        KmtStatus s5 = qa(&q);
        UINT caps27 = 0;   /* D3DKMT_WDDM_2_7_CAPS: bit 0 HwSchSupported, 1 HwSchEnabled */
        q.type = KMTQAI_WDDM_2_7_CAPS; q.data = &caps27; q.size = sizeof caps27;
        KmtStatus s7 = qa(&q);
        KmtClose c = { ad[i].hAdapter };
        key[511] = 0;
        reg[259] = 0;
        /* the description: the adapter string, at most 79 characters; the
         * instance id: the hardware key after "\Enum\" (PCI\VEN_...) */
        for (int k = 0; k < 79 && s4 >= 0 && reg[k]; k++) cur.desc[k] = reg[k];
        const WCHAR *ip = NULL;
        for (int k = 0; s5 >= 0 && key[k] && k < 500; k++)
            if (key[k] == L'\\' && (key[k + 1] | 0x20) == L'e' && (key[k + 2] | 0x20) == L'n' && (key[k + 3] | 0x20) == L'u' &&
                (key[k + 4] | 0x20) == L'm' && key[k + 5] == L'\\') { ip = key + k + 6; break; }
        /* the key names the instance's "Device Parameters" subkey: cut it */
        int il = 0;
        while (ip && il < 259 && ip[il]) il++;
        static const WCHAR dp[] = L"\\Device Parameters";
        const int dpl = (int)(sizeof dp / sizeof dp[0]) - 1;
        if (il >= dpl && _wcsnicmp(ip + il - dpl, dp, (size_t)dpl) == 0) il -= dpl;
        for (int k = 0; k < il; k++) cur.inst[k] = ip[k];
        /* the user-mode driver (D3D12, else D3D11): its path names the
         * package's folder in the host's DriverStore\FileRepository */
        KmtUmdName umd;
        KmtStatus s6 = -1;
        for (UINT uv = 4; uv-- > 2 && s6 < 0; ) {   /* KMTUMDVERSION_DX12 = 3, DX11 = 2 */
            memset(&umd, 0, sizeof umd);
            umd.version = uv;
            KmtQuery q2 = { ad[i].hAdapter, KMTQAI_UMDRIVERNAME, &umd, sizeof umd };
            s6 = qa(&q2);
        }
        umd.name[259] = 0;
        if (s6 >= 0) {
            const WCHAR *f = NULL;
            for (int k = 0; umd.name[k] && k < 240; k++)
                if (!_wcsnicmp(umd.name + k, L"\\FileRepository\\", 16)) { f = umd.name + k + 16; break; }
            for (int k = 0; f && k < 259 && f[k] && f[k] != L'\\'; k++) cur.store[k] = f[k];
        }
        cl(&c);
        cur.device_types = s1 >= 0 ? kmt_device_types(atype) : 0;
        cur.kmt_type = s1 >= 0 ? atype : 0;
        /* GIAI as a real host fills it (24H2, both a WDDM 3.2 NVIDIA and AMD
         * adapter): DDI version 0x11007 (the host's, not the driver's
         * 3200), copy mode 1, VA-backed VM and async messages always, the
         * hardware scheduler capable (state 2) when the driver supports
         * it, not enabled. Copy mode here 0, not the dump's 1: with 1 a
         * Windows guest fetches the driver store over VMBus
         * (GETDRIVERSTOREFILE, test52: refused -> LOGEVENT stage 8),
         * whose layouts no public source has; the docs ("GPU
         * paravirtualization", Host DriverStore for full VMs) call that
         * copy disabled in released Windows, mode 0 = no copy: the files
         * are expected in the guest's HostDriverStore already.
         * VSLOP_GPUP_COPY=1 (or gpup set COPY 1) for the dump's value. */
        cur.ddi_version = 0x11007;
        cur.copy_mode = 0;
        cur.flags = 0x60u | (s7 >= 0 && (caps27 & 1) ? 0x10u | 2u << 7 : 0u);
        cur.valid = 1;
        vlog(LOG_NOTE, "gpup: host adapter %lu: WDDM 2.7 caps 0x%X [0x%08lX] (HW scheduler supported %u, enabled %u)", (unsigned long)i,
             (unsigned)caps27, (unsigned long)s7, (unsigned)(caps27 & 1), (unsigned)(caps27 >> 1 & 1));
        char d8[80], i8[96];
        size_t k8 = 0;
        for (int k = 0; k < 79 && cur.desc[k] && k8 + 1 < sizeof d8; k++) d8[k8++] = cur.desc[k] >= 0x20 && cur.desc[k] < 0x7F ? (char)cur.desc[k] : '?';
        d8[k8] = 0;
        k8 = 0;
        for (int k = 0; k < 95 && cur.inst[k] && k8 + 1 < sizeof i8; k++) i8[k8++] = cur.inst[k] >= 0x20 && cur.inst[k] < 0x7F ? (char)cur.inst[k] : '?';
        i8[k8] = 0;
        int render = s1 >= 0 && (atype & 1) && !(atype & 4);
        vlog(LOG_NOTE, "gpup: host adapter %lu: LUID %08X:%08X, type 0x%X (%s%s%s) [0x%08lX], WDDM driver version %u [0x%08lX], "
             "dedicated video %llu MB, dedicated system %llu MB, shared %llu MB [0x%08lX], name \"%s\" [0x%08lX], PnP \"%s\" [0x%08lX]",
             (unsigned long)i, (unsigned)cur.luid_hi, (unsigned)cur.luid_lo, (unsigned)atype, (atype & 1) ? "render" : "no render",
             (atype & 2) ? ", display" : "", (atype & 4) ? ", software" : "", (unsigned long)s1, (unsigned)ver, (unsigned long)s2,
             (unsigned long long)(seg.dedicated_video >> 20), (unsigned long long)(seg.dedicated_system >> 20),
             (unsigned long long)(seg.shared_system >> 20), (unsigned long)s3, d8, (unsigned long)s4, i8, (unsigned long)s5);
        {
            char u8[200], f8[100];
            k8 = 0;
            for (int k = 0; k < 259 && umd.name[k] && k8 + 1 < sizeof u8; k++) u8[k8++] = umd.name[k] >= 0x20 && umd.name[k] < 0x7F ? (char)umd.name[k] : '?';
            u8[k8] = 0;
            k8 = 0;
            for (int k = 0; k < 259 && cur.store[k] && k8 + 1 < sizeof f8; k++) f8[k8++] = cur.store[k] >= 0x20 && cur.store[k] < 0x7F ? (char)cur.store[k] : '?';
            f8[k8] = 0;
            vlog(LOG_NOTE, "gpup: host adapter %lu: user-mode driver \"%s\" [0x%08lX], driver store folder \"%s\"", (unsigned long)i,
                 s6 >= 0 ? u8 : "", (unsigned long)s6, f8);
        }
        int take = want ? cur.luid_hi == want_hi && cur.luid_lo == want_lo : render && (!picked || seg.dedicated_video > best_mem);
        if (take) { best = cur; best_mem = seg.dedicated_video; picked = 1; }
    }
    if (!picked) {
        vlog(LOG_NOTE, "gpup: host: %s: GETINTERNALADAPTERINFO made up", want ? "no adapter has the VSLOP_GPUP_ADAPTER LUID" : "no render adapter");
        memset(&best, 0, sizeof best);
    }
    {   /* a vGPU LUID of its own, as a real host allocates one per vGPU */
        LUID l;
        if (AllocateLocallyUniqueId(&l)) best.vgpu_luid = (uint64_t)(uint32_t)l.HighPart << 32 | l.LowPart;
    }
    if (picked) {   /* QUERYADAPTERINFO answered from this adapter */
        kmt_luid.LowPart = best.luid_lo;
        kmt_luid.HighPart = (LONG)best.luid_hi;
        best.qai = whp_gpup_qai;
        best.sync_create = whp_gpup_sync_create; best.sync_destroy = whp_gpup_sync_destroy; best.objects_reset = whp_gpup_objects_reset;
        best.device_create = whp_gpup_device_create; best.device_destroy = whp_gpup_device_destroy; best.stats = whp_gpup_stats;
        best.context_create = whp_gpup_context_create; best.context_destroy = whp_gpup_context_destroy;
        best.ctx_probe = whp_gpup_ctx_probe;
        best.escape = whp_gpup_escape;
        best.map_va = whp_gpup_map_va; best.reserve_va = whp_gpup_reserve_va; best.free_va = whp_gpup_free_va;
        best.make_resident = whp_gpup_make_resident; best.evict = whp_gpup_evict;
        best.alloc_create = whp_gpup_alloc_create; best.alloc_destroy = whp_gpup_alloc_destroy;
        best.buf_alloc = whp_gpup_buf_alloc; best.buf_free = whp_gpup_buf_free; best.alloc_std = whp_gpup_alloc_std;
        best.pq_create = whp_gpup_pq_create; best.pq_destroy = whp_gpup_pq_destroy;
        best.wait_start = whp_gpup_wait_start; best.wait_poll = whp_gpup_wait_poll; best.wait_end = whp_gpup_wait_end;
        best.signal_cpu = whp_gpup_signal_cpu; best.lock2 = whp_gpup_lock2; best.unlock2 = whp_gpup_unlock2;
        best.bounce_alloc = whp_gpup_bounce_alloc; best.bounce_free = whp_gpup_bounce_free;
        best.host_pid = (uint32_t)GetCurrentProcessId();
        best.alloc_size = whp_gpup_alloc_size;
        best.submit = whp_gpup_submit; best.signal_gpu = whp_gpup_signal_gpu; best.wait_gpu = whp_gpup_wait_gpu;
    }
    *out = best;
    *by_luid = (int)want;
    return picked;
}
