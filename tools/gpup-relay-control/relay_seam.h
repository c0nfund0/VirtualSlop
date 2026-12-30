/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * relay_seam.h - vslop's GPU-P relay (src/dev/dev_gpupv.c, unchanged)
 * driven from inside one host process, for test1-relay-control
 * (docs/GPUP_PLAN.md). Portable C: the Windows program and the Linux unit
 * test link the same file.
 *
 * The seam: dev_gpupv.c talks to a guest through dev/vmbus.h. Here that
 * header's functions are a fake bus with no rings and no guest memory:
 * rs_vgpu()/rs_global() hand one command to the device's packet callback
 * exactly as a guest's packet arrives, and the completion it sends comes
 * back as the answer. The IoSpace (host pages the device maps for the
 * guest) is a table from the guest-physical address to the host address,
 * so a host process gets its own pointers back. Everything the relay
 * decides - handle tables, allocation, GPU VA and residency tracking, sync
 * objects, waits, submissions - runs in dev_gpupv.c as it does in vslop.
 *
 * rk_*(): one D3DKMT call (the caller's own D3DKMT structure, x64 layout)
 * expressed as the vGPU command a guest's dxgkrnl sends for it, sent
 * through the relay, and its answer written back into the structure. The
 * caller sees host handles (the relay's host objects); the relay sees its
 * own handles (rs_map). Objects the relay emulates (no host object) are
 * shown by their relay handle.
 *
 * Not thread-safe: the caller holds one lock around every rs_/rk_ call,
 * as vslop holds the device lock.
 */
#ifndef GPUP_RELAY_SEAM_H
#define GPUP_RELAY_SEAM_H
#include <stdint.h>
#include <stddef.h>
#include "dev/dev_gpupv.h"

/* D3DKMT structures, x64 (d3dkmthk.h; the same offsets src/host/
 * gpup_kmt_win.c uses). Pointers as uint64_t so that the Linux test
 * builds the same layouts. */
typedef struct { uint32_t hAdapter, type; uint64_t data; uint32_t size, pad; } RkQai;
typedef struct { uint64_t hAdapter; uint32_t flags, hDevice; uint64_t cmd; uint32_t cmd_size, p1; uint64_t alloc; uint32_t alloc_size, p2;
                 uint64_t patch; uint32_t patch_size, p3; } RkCreateDevice;
typedef struct { uint32_t hDevice, node, affinity, flags; uint64_t priv; uint32_t priv_len, hint, hContext, pad; } RkCreateCtx;
typedef struct { uint32_t hContext; int32_t prio; } RkCtxPrio;
typedef struct { uint32_t hAdapter, hDevice, type, flags; uint64_t priv; uint32_t priv_len, hContext; } RkEscape;
typedef struct { uint32_t hDevice; int32_t prio; uint32_t hPq, hSync; uint64_t fence_cpu; uint32_t pai, pad; } RkCreatePq;
typedef struct { uint32_t hAllocation, pad; uint64_t sysmem, priv; uint32_t priv_len, vidpn, flags, pad2; uint64_t gpuva, prio, reserved[5]; } RkAllocInfo2;
typedef struct { uint32_t hDevice, hResource, hGlobalShare, pad; uint64_t runtime; uint32_t runtime_len, pad2; uint64_t priv; uint32_t priv_len, count;
                 uint64_t info; uint32_t flags, pad3; uint64_t runtime_handle; } RkCreateAlloc;
typedef struct { uint32_t hDevice, hResource; uint64_t list; uint32_t count, flags; } RkDestroyAlloc2;
/* D3DDDI_ALLOCATIONINFO (D3DKMTCreateAllocation, v1: the same D3DKMT_CREATEALLOCATION, smaller infos) */
typedef struct { uint32_t hAllocation, pad; uint64_t sysmem, priv; uint32_t priv_len, vidpn, flags, pad2; } RkAllocInfo1;
typedef struct { uint32_t pq, pad; uint64_t base, min, max; uint32_t alloc, pad2; uint64_t offset, size, prot, dprot; uint32_t r0, pad3;
                 uint64_t r1, va, fence; } RkMapVa;
typedef struct { uint32_t adapter, pad; uint64_t base, min, max, size; uint32_t type, pad2; uint64_t dprot, va, fence; } RkReserveVa;
typedef struct { uint32_t adapter, pad; uint64_t base, size; } RkFreeVa;
typedef struct { uint32_t pq, count; uint64_t list, prio; uint32_t flags, pad; uint64_t fence, trim; } RkMakeResident;
typedef struct { uint32_t dev, count; uint64_t list; uint32_t flags, pad; uint64_t trim; } RkEvict;
typedef struct { uint32_t dev, alloc, flags, pad; uint64_t data; } RkLock2;
typedef struct { uint32_t dev, alloc; } RkUnlock2;
typedef struct { uint32_t hDevice, pad, type, flags; uint64_t u[8]; uint64_t shared; uint32_t hSync, pad3; } RkCreateSync2;
/* D3DKMT_CREATESYNCHRONIZATIONOBJECT (v1): the type and its union, no flags */
typedef struct { uint32_t hDevice, type, u[16], hSync; } RkCreateSync1;
typedef struct { uint32_t dev, count; uint64_t objs, values, event; uint32_t flags, pad; } RkWaitCpu;
typedef struct { uint32_t dev, count; uint64_t objs, values; uint32_t flags, pad; } RkSignalCpu;
typedef struct { uint32_t ctx, count; uint64_t objs; uint64_t u[8]; } RkWaitGpu;      /* also D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU */
typedef struct { uint32_t count, pad; uint64_t objs; uint32_t flags, nbc; uint64_t bc; uint64_t u[8]; } RkSignalGpu2;
typedef struct { uint32_t ctx, count, objs[32], flags, nbc, bc[64]; uint64_t u[8]; } RkSignal2;
typedef struct { uint64_t cmdbuf; uint32_t length, flags; uint64_t token; uint32_t nctx, ctx[64], res; uint64_t priv; uint32_t priv_len, nprim;
                 uint32_t prim[16]; uint32_t nhist, res1; uint64_t hist; } RkSubmit;

/* The relay's log lines (dev_gpupv.c's vlog) go here; NULL: stderr. */
void rs_set_log(void (*fn)(const char *line));
/* The last relay log line (what the device said about the last command). */
const char *rs_last_line(void);

/* Start the relay on host h (its IoSpace callbacks are replaced by the
 * seam's table). Test switches set: UMDPRIVATE=on and ESCAPE=on (the
 * owner's approval for tests), nothing else. Then the guest's start-up:
 * CREATEPROCESS, SETIOSPACEREGION, OPENADAPTER. 0: ready; -1: *err says. */
/* ESCPID (dev_gpupv.c, test72) puts vslop's process id at +52 of
 * NVIDIA's escape 0x01000090, taking the value there for a guest's
 * process id. In this host process there is no guest process id (run 1:
 * the value there was a small multiple of 4, not this process's id), so
 * the relay is started with GpupHost.host_pid 0 ("unknown"), which turns
 * the rewrite off; vslop's guest path is unchanged. on: keep the real
 * process id (the rewrite fires, as in run 1). Before rs_init. */
void rs_set_escpid(int on);
int rs_init(const GpupHost *h, char *err, size_t errn);
/* One command with a completion asked. 0: *reply and *rlen the completion
 * (valid until the next command); -1: no completion (or too large for a
 * VMBus packet). */
int rs_vgpu(uint32_t cmd, const void *args, uint32_t len, const uint8_t **reply, uint32_t *rlen);
int rs_global(uint32_t cmd, const void *args, uint32_t len, const uint8_t **reply, uint32_t *rlen);
/* The device's poll (waits, route B's copies), as vslop's VMBus poll calls it */
void rs_poll(void);
/* The host address behind a guest-physical IoSpace address; 0: not mapped */
uint64_t rs_ios_va(uint64_t gpa);
/* A CPU wait's event, as the guest gives one: a new token; 1 once the
 * relay signalled it (SIGNALGUESTEVENT), taken then. */
uint64_t rs_event_new(void);
int rs_event_take(uint64_t token);
void rs_event_forget(uint64_t token);

/* Handles: the caller's (a host handle, or a relay handle for an emulated
 * object) -> the relay's, with its object type (GPV_GO_*) and, for sync
 * objects, the D3DDDI_SYNCHRONIZATIONOBJECT_TYPE. */
uint32_t rs_map_get(uint32_t app, int type);
int rs_map_subtype(uint32_t app);
unsigned rs_map_count(void);
/* the caller's handle for relay object rh of type (its host object, else rh) */
uint32_t rs_app_handle(uint32_t rh, int type);

/* The submission fuse (as dev_gpupv.c's for SUBMITPRIV_MAX): once a
 * submission came back device removed (STATUS_DEVICE_REMOVED or any
 * 0xC01Exxxx), no more submissions are forwarded. */
int rk_fuse_blown(void);
void rk_fuse_note(int32_t st);

/* The D3DKMT calls through the relay. Each returns the NTSTATUS the caller
 * gets; *why: the relay's or the seam's reason when it is not success
 * (static text, may be ""). */
int32_t rk_qai(RkQai *q, const char **why);
int32_t rk_create_device(RkCreateDevice *d, const char **why);
int32_t rk_destroy_device(uint32_t hDevice, const char **why);
int32_t rk_create_context(RkCreateCtx *c, const char **why);
int32_t rk_destroy_context(uint32_t hContext, const char **why);
int32_t rk_ctx_prio(const RkCtxPrio *p, const char **why);
int32_t rk_escape(RkEscape *e, const char **why);
int32_t rk_create_pq(RkCreatePq *q, const char **why);
int32_t rk_destroy_pq(uint32_t hPq, const char **why);
int32_t rk_create_alloc(RkCreateAlloc *c, const char **why);
/* D3DKMTCreateAllocation (v1): sent as the v2 form, as a guest's dxgkrnl
 * sends every allocation (the VMBus command has one form) */
int32_t rk_create_alloc_v1(RkCreateAlloc *c, const char **why);
int32_t rk_destroy_alloc(const RkDestroyAlloc2 *d, int v1, const char **why);
int32_t rk_map_va(RkMapVa *m, const char **why);
int32_t rk_reserve_va(RkReserveVa *r, const char **why);
int32_t rk_free_va(const RkFreeVa *f, const char **why);
int32_t rk_make_resident(RkMakeResident *m, const char **why);
int32_t rk_evict(RkEvict *e, const char **why);
int32_t rk_lock2(RkLock2 *l, const char **why);
int32_t rk_unlock2(const RkUnlock2 *u, const char **why);
int32_t rk_create_sync(RkCreateSync2 *s, const char **why);
int32_t rk_create_sync_v1(RkCreateSync1 *s, const char **why);   /* as v2 with no flags */
int32_t rk_destroy_sync(uint32_t hSync, const char **why);
/* a CPU wait: started; *token the event the relay signals (0: none was
 * started, e.g. refused) */
int32_t rk_wait_cpu(const RkWaitCpu *w, uint64_t *token, const char **why);
int32_t rk_signal_cpu(const RkSignalCpu *s, const char **why);
int32_t rk_wait_gpu(const RkWaitGpu *w, const char **why);
int32_t rk_signal_gpu(const RkWaitGpu *s, const char **why);     /* ...FromGpu (monitored values) */
int32_t rk_signal_gpu2(const RkSignalGpu2 *s, const char **why);
int32_t rk_signal2(const RkSignal2 *s, const char **why);
int32_t rk_submit(const RkSubmit *s, const char **why);
#endif /* GPUP_RELAY_SEAM_H */
