/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * host_gpu3d.h - the host side of virtio-gpu's 3D commands (-gpu3d on):
 * a backend that runs the guest's 3D command stream on the host GPU.
 *
 * Why a backend the platform registers: the machine module
 * (src/dev/dev_virtio_gpu.c) owns `gpu3d_backend`, NULL until a platform
 * registers one, and with NULL it offers no 3D capsets and refuses every
 * 3D command (fail closed, AGENTS.md rule 8). Tests set their own backend.
 *
 * OpenGL (0.4.3, 2026-12-22): WHP gives third-party hypervisors no GPU-PV
 * and no device assignment (docs/ROADMAP.md Stage D item 4), so 3D is an
 * emulated virtio-gpu whose rendering happens on the host. The backend
 * (src/host/host_gpu3d.c, GPU3D_VIRGL) runs the guest's virgl (OpenGL)
 * stream - what Mesa's virgl driver in every Linux guest sends - through
 * virglrenderer (MIT, pinned in tools/third_party.lock) on an OpenGL
 * context vslop makes itself: WGL on Windows, EGL (surfaceless) on Linux.
 * The 0.4.0-0.4.2 design was Venus (Vulkan), which cannot work there:
 * virglrenderer 1.3.0 runs Venus only in its separate render server, and a
 * Venus guest needs the host GPU's memory mapped into guest RAM.
 *
 * Guest data crosses this contract as host memory. Two kinds:
 *  - copies: the command stream (submit) and the capset blob, copied once
 *    by the device through core/guest_mem.h and bounded;
 *  - a resource's backing (res_attach): host pointers to the guest RAM the
 *    guest attached, each range checked with gpa_ptr() by the device. The
 *    renderer reads and writes pixel/vertex bytes there (transfers, and the
 *    COPY_TRANSFER3D commands in the stream, which Mesa uses for uploads)
 *    and bounds every access by these ranges (virglrenderer's
 *    check_iov_bounds); it never interprets the bytes as commands. They
 *    are dropped (res_detach) before the device lets the guest reuse or
 *    reset that memory. This is the exception to "copy once" for 3D
 *    (SECURITY.md "3D GPU"); -profile secure refuses -gpu3d.
 * The device validates every id, box and length the guest sends before
 * calling; calls come one at a time (under the machine lock). Command
 * streams can be queued (submit_async): the vCPU that sent them goes back
 * to the guest while the host GPU works; the device answers the guest's
 * fences only once what came before them has run.
 */
#ifndef VSLOP_HOST_HOST_GPU3D_H
#define VSLOP_HOST_HOST_GPU3D_H
#include "core/base.h"

typedef struct { void *base; size_t len; } Gpu3dIov;   /* host memory (guest RAM, checked) */

/* One host 3D backend. Handles are the guest's own context/resource ids. */
typedef struct Gpu3dBackend {
    uint32_t (*capset_count)(void);                /* capsets offered (0 = none) */
    void (*capset_info)(uint32_t index, uint32_t *id, uint32_t *max_version, uint32_t *max_size);
    uint32_t (*capset)(uint32_t id, uint32_t version, uint8_t *buf, uint32_t cap); /* blob bytes, 0 = refuse */
    int  (*ctx_create)(uint32_t ctx_id, const char *debug_name, uint32_t context_init); /* 0 = ok */
    void (*ctx_destroy)(uint32_t ctx_id);
    int  (*res_create)(uint32_t res_id, uint32_t target, uint32_t format, uint32_t bind,
                       uint32_t w, uint32_t h, uint32_t depth, uint32_t array_size,
                       uint32_t last_level, uint32_t nr_samples, uint32_t flags); /* 0 = ok */
    void (*res_unref)(uint32_t res_id);
    /* the guest's backing for res_id: n ranges of guest RAM, in order */
    int  (*res_attach)(uint32_t res_id, const Gpu3dIov *iov, uint32_t n);   /* 0 = ok */
    void (*res_detach)(uint32_t res_id);
    int  (*ctx_attach_res)(uint32_t ctx_id, uint32_t res_id);  /* 0 = ok */
    int  (*ctx_detach_res)(uint32_t ctx_id, uint32_t res_id);
    /* between the resource and its attached backing, at offset in it */
    int  (*transfer)(uint32_t ctx_id, uint32_t res_id, int to_host,
                     uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                     uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride); /* 0 = ok */
    int  (*submit)(uint32_t ctx_id, const void *cmds, uint32_t bytes);   /* the 3D command stream */
    /* the rect of a 2D texture with 4-byte pixels into dst: w*h*4 bytes,
     * tightly packed rows, top row first, in the resource's own format */
    int  (*read_rect)(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst);
    /* A snapshot (docs/GPU3D_SNAPSHOTS.md): the box of one level of res_id
     * between the resource and buf (len bytes, host memory, rows stride
     * bytes apart, slices layer_stride), not its attached backing. write
     * 0 reads the resource into buf; 1 writes buf into it (buf only read).
     * NULL: this backend cannot (live snapshots with 3D are refused). */
    int  (*res_io)(uint32_t res_id, int write, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
                   uint32_t w, uint32_t h, uint32_t d, uint32_t stride, uint32_t layer_stride,
                   void *buf, size_t len);   /* 0 = ok */
    /* Optional (NULL: submit, which waits). The stream queued for the
     * renderer and run later, in order with every other call, each of which
     * waits for what was queued before it. cmds is malloc'd and the
     * backend's from here (freed once run). Returns the job's number,
     * which done() reaches when it has run; 0 = not queued (cmds freed). */
    uint32_t (*submit_async)(uint32_t ctx_id, void *cmds, uint32_t bytes);
    /* the number of the last job run; *failed_ctx: a context one of whose
     * queued streams the renderer refused since the last call (0: none) */
    uint32_t (*done)(uint32_t *failed_ctx);
    void (*wait)(uint32_t job);            /* until job has run */
    /* Optional: read_rect queued, into dst (the caller's, kept until
     * done() reaches the returned job number); 0 = not queued. */
    uint32_t (*read_rect_async)(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst);
    /* Optional: transfer queued (the guest's backing is read or written
     * when it runs: the device uses it only for a fenced transfer, whose
     * answer it holds until then); 0 = not queued. */
    uint32_t (*transfer_async)(uint32_t ctx_id, uint32_t res_id, int to_host,
                               uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                               uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride);
    /* ---- Blobs and context types (-gpu3d venus). All NULL: none offered
     * (the device then offers neither RESOURCE_BLOB nor CONTEXT_INIT).
     * ctx_create's context_init is the guest's CTX_CREATE field: its low
     * byte a capset id this backend listed (the device checks it). */
    /* A blob resource: blob_mem VIRTIO_GPU_BLOB_MEM_* (1 guest, 2 host3d, 3
     * host3d-guest), its flags and id as the guest sent them; iov/n the
     * guest RAM backing of a guest or host3d-guest blob (checked ranges, as
     * res_attach's; NULL/0 for host3d). 0 = ok. Freed with res_unref. */
    int  (*blob_create)(uint32_t res_id, uint32_t ctx_id, uint32_t blob_mem, uint32_t blob_flags,
                        uint64_t blob_id, uint64_t size, const Gpu3dIov *iov, uint32_t n);
    /* The renderer's host mapping of a mappable host3d blob: page-aligned
     * host memory of *len bytes that stays valid until blob_unmap (the
     * device unmaps it from the guest first); *map_info a
     * VIRTIO_GPU_MAP_CACHE_* value. 0 = ok. */
    int  (*blob_map)(uint32_t res_id, void **host, uint64_t *len, uint32_t *map_info);
    int  (*blob_unmap)(uint32_t res_id);                          /* 0 = ok */
    /* A fence of context ctx_id on ring ring_idx, queued after everything
     * before it; ctx_fence_done() says once the renderer has retired it
     * (or a later one of that ring). Both callable under the machine lock;
     * the renderer's thread calls gpu3d_notify when fences retire. */
    int  (*ctx_fence)(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id);   /* 0 = ok */
    int  (*ctx_fence_done)(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id);
} Gpu3dBackend;

/* Set by the platform, called by the renderer's thread when queued jobs
 * have run (the device holds fenced answers until then: vgpu_poll() hands
 * them back). It must not wait for the machine lock: a CPU thread may hold
 * it while waiting for the renderer. NULL: the next machine_poll(). */
extern void (*gpu3d_notify)(void);
/* host_ns() when the renderer's thread last finished a queued job (it
 * writes it before gpu3d_notify()); VSLOP_DEBUG=gpuflush measures the way
 * back to the guest from it. Defined by the device. */
extern volatile uint64_t gpu3d_ran_at;

extern Gpu3dBackend *gpu3d_backend;    /* defined in dev_virtio_gpu.c; NULL = no 3D */
/* src/host/host_gpu3d.c: registers the platform's backend if -gpu3d is on
 * and the host can render (after host_sandbox_prepare(): it starts the
 * renderer's thread). */
void gpu3d_host_init(void);

#endif /* VSLOP_HOST_HOST_GPU3D_H */
