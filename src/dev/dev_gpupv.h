/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_gpupv.h - the GPU-PV device, phase 1 (docs/GPUP_PLAN.md): the two
 * VMBus channels a Windows guest's GPU paravirtualization driver looks for
 * (the global DXGK channel and one virtual GPU's channel, class GUIDs from
 * Linux's hyperv.h), on the bus of dev/vmbus.h. Off unless VSLOP_DEBUG
 * names "gpup".
 *
 * Implemented: every packet the guest sends is logged - channel, length,
 * transaction id, flags, the DXGK extension header (command offset, vGPU
 * LUID) when present, the command header (command id, process, channel
 * type, async flag, command type by name from dxgvmbus.h) and the first
 * bytes after it in hex; SETIOSPACEREGION's range is decoded. Requests that
 * ask for a completion get the minimum answer: SETIOSPACEREGION success,
 * commands that return a handle first a null handle, the rest
 * STATUS_NOT_SUPPORTED. Phase 1c, on the vGPU channel: OPENADAPTER succeeds
 * with a made-up host adapter handle, CLOSEADAPTER and ADAPTERSTOP succeed,
 * GETINTERNALADAPTERINFO gets its full layout (zeros, LUIDs, a description),
 * QUERYADAPTERINFO STATUS_NOT_SUPPORTED with the size the guest asked for;
 * OPENADAPTER, QUERYADAPTERINFO, ISFEATUREENABLED and LOGEVENT decoded.
 *
 * With them, the VMBus PCI bus of dev/dev_vpci.h (phase 1b): Windows has
 * no driver for the DXGK channels themselves (test31, U1); the render
 * function 1414:008E on that bus names the vGPU channel in its
 * configuration space. VSLOP_DEBUG=gpupnodirect offers only the bus. The
 * DXGK offers carry channel flag 1 (enumerate as a device interface: test40,
 * vrd opened the vGPU channel that way); VSLOP_DEBUG=gpupdevnode offers them
 * with flags 0, VSLOP_DEBUG=gpupnoglobal leaves the global channel out.
 *
 * Not implemented: everything a GPU does. No D3DKMT call, no host GPU,
 * no IoSpace mapping, no host -> guest commands, no snapshot (the bus
 * refuses them while on).
 */
#ifndef VSLOP_DEV_DEV_GPUPV_H
#define VSLOP_DEV_DEV_GPUPV_H
#include "core/base.h"

void gpupv_register(void);   /* machine_devs[]: the channels, when VSLOP_DEBUG names gpup */
void gpupv_attach(void);     /* the channels, unconditionally (tests, fuzz target) */
/* Tests: packets seen on the global (0) or vGPU (1) channel, and how many
 * completions were sent back. */
uint64_t gpupv_count(int vgpu);
/* Phase 2: the host adapter GETINTERNALADAPTERINFO describes (the platform
 * fills it from the host, read-only queries; tests from a fake). The
 * fields are the result's: dxgk_device_types bits, driver store copy
 * mode, DDI version, the flag word (bit 0 secure VM ... bit 6 async
 * messages, bits 7-8 hardware support state), the host LUID, a
 * description and a device instance id (UTF-16, NUL-terminated). */
/* CREATEALLOCATION's request to the host (dev_gpupv.c fills it from its
 * copy of the guest's, the host side fills the handles): device the
 * host device, resource the host resource to add to (0: none), flags
 * D3DKMT_CREATEALLOCATIONFLAGS (the bits taken), the runtime's and the
 * resource's private data, count allocations with their driver private
 * data, VidPN source and flags. */
#define GPUP_ALLOC_MAX 256u
typedef struct {
    const uint8_t *priv;
    uint32_t priv_len, vidpn, flags;
    uint32_t handle;            /* out: the host allocation */
} GpupAllocInfo;
typedef struct {
    uint32_t device, resource, flags, count;
    const uint8_t *runtime, *priv;
    uint32_t runtime_len, priv_len;
    GpupAllocInfo *alloc;
    uint32_t resource_out;      /* out: the host resource (create_resource) */
} GpupAlloc;

/* MAPGPUVIRTUALADDRESS's request to the host (host handles; the
 * address and the paging fence value come back) */
typedef struct {
    uint32_t pq, alloc;
    uint64_t base, min, max, offset, size, protection, driver_protection;
    uint64_t va, fence;         /* out */
} GpupMapVa;
/* D3DKMTSubmitCommand with host handles; the private data and the lists
 * are vslop's copies */
#define GPUP_SUBMIT_CTX   64u
#define GPUP_SUBMIT_PRIM  16u
#define GPUP_SUBMIT_HIST  256u
typedef struct {
    uint64_t cmdbuf;
    uint32_t length, flags;
    uint32_t nctx, ctx[GPUP_SUBMIT_CTX];
    uint32_t nprim, prim[GPUP_SUBMIT_PRIM];
    uint32_t nhist, hist[GPUP_SUBMIT_HIST];
    const uint8_t *priv;
    uint32_t priv_len;
} GpupSubmit;
/* gpup ctxprobe: what the host's legacy D3DKMTCreateContext returned
 * (the context destroyed at once). D3DKMT_CREATECONTEXT has no field for
 * the driver's DmaBufferPrivateDataSize. */
typedef struct {
    uint32_t cmdbuf_size, alloc_list_size, patch_list_size;
    int cmdbuf, alloc_list, patch_list;   /* the pointers came back non-null */
} GpupCtxProbe;

typedef struct {
    int valid;
    uint32_t luid_lo, luid_hi;
    uint32_t device_types, copy_mode, ddi_version, flags;
    uint32_t kmt_type;
    /* the host's D3DKMTQueryAdapterInfo on the backing adapter (WHP), NULL
     * without one: type, the buffer (in and out), its size; returns the
     * NTSTATUS. Only called for the read-only types dev_gpupv.c lists. */
    int32_t (*qai)(uint32_t type, void *data, uint32_t size);     /* D3DKMT_ADAPTERTYPE of the host adapter: QUERYADAPTERINFO type 15's answer (0: refused) */
    /* host objects behind the guest's (WHP: D3DKMT on one device of the
     * backing adapter, made at the first use), NULL without: a fence
     * (D3DDDI_SYNCHRONIZATIONOBJECT_TYPE 3, the flags taken) into *host,
     * returns the NTSTATUS; its destruction; everything dropped (the
     * device too). The guest never sees a host handle. */
    /* a host sync object: type 3 (fence) or 5 (monitored fence: initial
     * value and engine affinity in, its CPU VA in vslop's address space
     * and GPU VA out); host_device 0: the shared one */
    int32_t (*sync_create)(uint32_t host_device, uint32_t type, uint32_t flags, uint64_t initial, uint32_t affinity,
                           uint32_t *host, uint64_t *cpu_va, uint64_t *gpu_va);
    void (*sync_destroy)(uint32_t host);
    void (*objects_reset)(void);
    /* a host device for a guest device (D3DKMT_CREATEDEVICEFLAGS bits 0..2
     * only), its destruction; D3DKMTQueryStatistics for the backing
     * adapter: an adapter-level type, the 8 bytes of its input (indices
     * only), the 0x308-byte result */
    int32_t (*device_create)(uint32_t flags, uint32_t *host);
    void (*device_destroy)(uint32_t host);
    /* a host context on host device dev (D3DKMTCreateContextVirtual: the
     * node, engine affinity, flags, client hint; priv: the private driver
     * data, the driver's answer written back), its destruction */
    int32_t (*context_create)(uint32_t dev, uint32_t node, uint32_t affinity, uint32_t flags, uint32_t hint,
                              uint8_t *priv, uint32_t priv_len, uint32_t *host);
    void (*context_destroy)(uint32_t host);
    /* a host paging queue on host device dev (priority -1..1): its handle,
     * its sync object's and its fence page's CPU VA; its destruction */
    int32_t (*pq_create)(uint32_t dev, int32_t priority, uint32_t *pq, uint32_t *sync, uint64_t *cpu_va);
    void (*pq_destroy)(uint32_t pq);
    /* the IoSpace pages: host memory at host_va (page aligned, size bytes)
     * mapped read-only at guest-physical gpa; 0: done. Unmapped before
     * the host object behind it goes. */
    int (*iospace_map)(uint64_t gpa, uint64_t host_va, uint32_t size);
    void (*iospace_unmap)(uint64_t gpa, uint32_t size);
    /* the same, read-write (a locked allocation's pages) */
    int (*iospace_map_rw)(uint64_t gpa, uint64_t host_va, uint32_t size);
    /* CPU waits (D3DKMTWaitForSynchronizationObjectFromCpu with an event
     * of vslop's, never blocking): started on host device dev for count
     * host objects and fence values (flags: bit 0 wait for any); *token
     * names it. wait_poll: 1 done, 0 not yet. wait_end: forgotten (done
     * or not). */
    int32_t (*wait_start)(uint32_t dev, const uint32_t *objs, const uint64_t *values, uint32_t count, uint32_t flags, uint64_t *token);
    int (*wait_poll)(uint64_t token);
    /* D3DKMTSignalSynchronizationObjectFromCpu: count host objects to value */
    int32_t (*signal_cpu)(uint32_t dev, const uint32_t *objs, uint32_t count, uint64_t value, uint32_t flags);
    void (*wait_end)(uint64_t token);
    /* D3DKMTLock2 / D3DKMTUnlock2 (host handles): the CPU address of the
     * allocation in vslop and the bytes mapped there (page aligned) */
    int32_t (*lock2)(uint32_t dev, uint32_t alloc, uint32_t flags, uint64_t *va, uint64_t *size);
    void (*unlock2)(uint32_t dev, uint32_t alloc);
    /* page-aligned memory of vslop's for route B's copies, zeroed; freed */
    uint64_t (*bounce_alloc)(uint64_t size);
    void (*bounce_free)(uint64_t va, uint64_t size);
    /* a host allocation's size as far as user mode can learn it (a lock's
     * CPU mapping, page aligned); 0: not known */
    uint64_t (*alloc_size)(uint32_t dev, uint32_t alloc);
    /* GPU work: D3DKMTSubmitCommand; GPU signals (D3DKMTSignalSynchronization-
     * Object2, or ...FromGpu2 when mvalues: a monitored value per object) and
     * GPU waits (D3DKMTWaitForSynchronizationObjectFromGpu: legacy: one
     * fence value, else a monitored value per object), host handles */
    int32_t (*submit)(const GpupSubmit *s);
    int32_t (*signal_gpu)(const uint32_t *ctx, uint32_t nctx, const uint32_t *objs, uint32_t nobj, uint32_t flags, uint64_t value,
                          const uint64_t *mvalues);
    int32_t (*wait_gpu)(uint32_t ctx, const uint32_t *objs, uint32_t nobj, const uint64_t *values, int legacy);
    /* host allocations: D3DKMTCreateAllocation2 / D3DKMTDestroyAllocation2
     * (a list of allocations, or a resource and count 0: it and its
     * allocations) */
    int32_t (*alloc_create)(GpupAlloc *a);
    void (*alloc_destroy)(uint32_t device, uint32_t resource, const uint32_t *allocs, uint32_t count);
    /* D3DKMTEscape on the backing adapter (device, context: host handles
     * or 0; data: the driver private data, the driver's answer written
     * back) */
    int32_t (*escape)(uint32_t device, uint32_t context, uint32_t flags, uint8_t *data, uint32_t len);
    /* GPU virtual addresses and residency on the backing adapter: the
     * D3DKMT calls of the same names (host handles) */
    int32_t (*map_va)(GpupMapVa *m);
    int32_t (*reserve_va)(uint64_t base, uint64_t min, uint64_t max, uint64_t size, uint32_t type, uint64_t driver_protection,
                          uint64_t *va, uint64_t *fence);
    void (*free_va)(uint64_t base, uint64_t size);
    int32_t (*make_resident)(uint32_t pq, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *fence, uint64_t *trim);
    int32_t (*evict)(uint32_t device, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *trim);
    int32_t (*stats)(uint32_t type, const uint8_t in[8], uint8_t *result, uint32_t len);
    /* route B (dev_gpupv_present.c): host memory vslop owns - a zeroed,
     * page-aligned buffer of size bytes (NULL: none), its release (after
     * the host allocation over it is gone); a standard EXISTINGHEAP
     * allocation of size bytes over mem on host device dev (no driver
     * data: D3DKMT_CREATESTANDARDALLOCATION), its handle into *alloc */
    void *(*buf_alloc)(uint64_t size);
    void (*buf_free)(void *mem, uint64_t size);
    int32_t (*alloc_std)(uint32_t dev, void *mem, uint64_t size, uint32_t *alloc);
    /* gpup ctxprobe: a legacy context on host device dev, made and
     * destroyed (no submission, nothing reaches the GPU) */
    int32_t (*ctx_probe)(uint32_t dev, uint32_t node, uint32_t flags, uint32_t hint, const uint8_t *priv, uint32_t priv_len,
                         GpupCtxProbe *out);
    uint16_t desc[80];
    uint16_t inst[260];
    /* the DXGK consistency set (0: the default): the interface version in
     * the vPCI configuration space and OPENADAPTER's answer (40), the host
     * caps there (0), the vGPU LUID there and in GETINTERNALADAPTERINFO
     * (VPCI_VGPU_LUID), zero bytes after GETINTERNALADAPTERINFO's 712 */
    uint32_t if_version, host_caps, giai_pad;
    uint32_t host_pid;     /* vslop's own process id (ESCPID), 0: unknown */
    uint64_t vgpu_luid;
    uint16_t store[260];   /* the driver package's folder in the host's DriverStore\FileRepository (no result field
                            * carries it: kept for the driver store commands, logged) */
} GpupHost;
void gpupv_set_host(const GpupHost *h);   /* NULL: none (made-up values) */
/* The VSLOP_GPUP_* debug variables into h: DDI, TYPES, COPY, FLAGS (hex),
 * STOREPATH, IFVER, GIAI_PAD (numbers), HOSTCAPS, KMTTYPE (hex), VGPU_LUID (HI:LO).
 * fake: no host to query (KVM, the Linux bench): VSLOP_GPUP_ADAPTER=HI:LO
 * makes h a host adapter with that LUID, VSLOP_GPUP_NAME and
 * VSLOP_GPUP_INSTANCE its description and instance id (ASCII). */
void gpupv_env(GpupHost *h, int fake);
uint64_t gpupv_replies(int vgpu);

/* The host adapter as the platform found it (before the VSLOP_GPUP_*
 * values; fake: no host to ask, see gpupv_env()): kept, the values
 * applied, gpupv_set_host(). gpup replug applies them again. */
void gpupv_host_init(const GpupHost *base, int fake);
/* The control port's gpup commands (under the device lock): 1 done, 0
 * refused; msg/out the text to show. */
int gpupv_ctl_set(const char *key, const char *val, char *msg, size_t n);
size_t gpupv_ctl_get(char *out, size_t n);
int gpupv_ctl_replug(char *msg, size_t n);

/* ---- Route B, the display path (dev_gpupv_present.c; docs/GPUP_PLAN.md
 * "Route B as built"). Guest allocations whose bytes live in host memory
 * vslop owns: CDD's standard surfaces (DDIGETSTANDARDALLOCATIONDRIVERDATA,
 * CDD=on) and existing-heap system memory; the guest's pages
 * (SETEXISTINGSYSMEMPAGES) copied to and from that buffer. Each keeps
 * which side is newer. Handles are the guest's allocation handles (ours);
 * unknown handles and allocations without guest pages are ignored. The
 * calls run under the device lock, on the VMBus thread. */
enum { GPVP_CLEAN = 0, GPVP_GUEST_NEWER = 1, GPVP_HOST_NEWER = 2 };
int gpupv_sysmem_is(uint32_t alloc);                     /* 1: a route-B allocation */
void gpupv_sysmem_mark(uint32_t alloc, int newer);       /* GPVP_*: the guest's CPU wrote (UNLOCK2), the GPU wrote (submit) */
/* the copies, at most budget bytes each call (the rest from the poll);
 * only when that side is newer; the bytes copied */
uint64_t gpupv_sysmem_to_host(uint32_t alloc, uint64_t budget);
uint64_t gpupv_sysmem_to_guest(uint32_t alloc, uint64_t budget);
/* every route-B allocation of a device (our device handle, 0: all):
 * before the GPU reads them (MAKERESIDENT, submit) guest-newer ones go to
 * the host; after GPU work is queued they are marked host-newer; when the
 * work's fence passes, host-newer ones go to the guest */
void gpupv_sysmem_before_gpu(uint32_t device);
void gpupv_sysmem_after_gpu(uint32_t device);
void gpupv_sysmem_gpu_done(uint32_t device);
/* the host buffer behind an allocation (LOCK2 maps it), NULL if none */
uint8_t *gpupv_sysmem_host(uint32_t alloc, uint64_t *size);

/* internal: between dev_gpupv.c and dev_gpupv_present.c only */
enum { GPV_GO_SYNC = 1, GPV_GO_DEVICE = 2, GPV_GO_CONTEXT = 3, GPV_GO_PAGINGQUEUE = 4, GPV_GO_RESOURCE = 5, GPV_GO_ALLOCATION = 6 };
#define GPV_OF_BORROWED 0x8000u   /* an allocation/resource whose host object another owns (OPENRESOURCE) */
#define GPV_OF_SHARED   0x4000u   /* a resource made shared (inside this VM only) */
/* host_wait: a sync object's host object it does not own (a paging queue's, an opened one's) */
typedef struct { uint8_t type; uint16_t flags; uint32_t proc, device, host, parent, host_wait; } GpvObjInfo;
int gpv_obj_get(uint32_t h, int type, GpvObjInfo *o);     /* the slot of live object h of type, -1: none */
int gpv_obj_slot_live(unsigned slot, uint32_t handle);    /* 1 while slot still holds handle */
int gpv_obj_add(int type, uint32_t proc, uint32_t device, uint32_t host, uint32_t parent, uint16_t flags);   /* slot, -1: limits */
uint32_t gpv_obj_handle_of(unsigned slot);
void gpv_obj_drop(unsigned slot);
unsigned gpv_obj_count(void);
unsigned gpv_obj_children(uint32_t parent, int type, unsigned *slots, unsigned max);   /* how many; the first max slots */
const GpupHost *gpv_host_get(void);
const char *gpv_env(const char *name);
int gpv_switch_off(const char *name);                    /* VSLOP_GPUP_<name>=off */
/* dev_gpupv.c calls: a vGPU command dev_gpupv_present.c answers (1: r and
 * *n filled, what the log text), objects gone (after the host's), the poll */
int gpvp_reply(uint32_t proc, uint32_t cmd, const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *n, char *what, size_t whatn);
void gpvp_sweep(void);
void gpvp_poll(void);
int gpvp_key_ok(const char *key);   /* a route-B switch name (gpup set KEY: applied at once) */
int gpupv_ctl_ctxprobe(char *msg, size_t n);
/* 1: QUERYADAPTERINFO type is one the vGPU channel answers (the table in
 * dev_gpupv.c), 0: a guest's dxgkrnl answers it itself. For
 * tools/gpup-relay-control, which routes a host process's queries the
 * way a guest's would go. */
int gpupv_qai_known(uint32_t type);
#endif /* VSLOP_DEV_DEV_GPUPV_H */
