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
 * Windows/WHP first (2026-12-21): WHP gives third-party hypervisors no
 * GPU-PV and no device assignment (docs/ROADMAP.md Stage D item 4,
 * docs/WHP_VERIFY.md), so 3D is an emulated virtio-gpu whose rendering
 * happens on the host - the same shape as VirtualBox on WHP. The Windows
 * backend (src/host/host_gpu3d.c, GPU3D_VIRGL) runs the guest's Venus
 * (Vulkan) stream through virglrenderer (MIT, pinned in
 * tools/third_party.lock, built by tools/fetch_virglrenderer.sh) over the
 * host's own Vulkan driver. The KVM build has no backend yet: on Linux,
 * -gpu3d on simply offers no capsets until one is added there.
 *
 * All guest data crosses this contract as host memory: the device copies
 * guest RAM through core/guest_mem.h once, checks the copy, and hands it over
 * (AGENTS.md rule 2). The device validates every length the guest sends
 * before calling; nothing here touches guest memory.
 */
#ifndef VSLOP_HOST_HOST_GPU3D_H
#define VSLOP_HOST_HOST_GPU3D_H
#include "core/base.h"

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
    int  (*ctx_attach_res)(uint32_t ctx_id, uint32_t res_id);  /* 0 = ok */
    int  (*ctx_detach_res)(uint32_t ctx_id, uint32_t res_id);
    /* data: the device's host copy of the guest's backing at offset (len bytes) */
    int  (*transfer_to_host)(uint32_t ctx_id, uint32_t res_id,
                            uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                            uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride,
                            const void *data, uint64_t len);
    int  (*transfer_from_host)(uint32_t ctx_id, uint32_t res_id,
                              uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                              uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride,
                              void *data, uint64_t len);
    int  (*submit)(uint32_t ctx_id, const void *cmds, uint32_t bytes);   /* the 3D command stream */
    /* the flushed rect into dst: w*h*4 bytes, tightly packed rows, R8G8B8A8 */
    int  (*flush_rect)(uint32_t ctx_id, uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst);
} Gpu3dBackend;

extern Gpu3dBackend *gpu3d_backend;    /* defined in dev_virtio_gpu.c; NULL = no 3D */
void gpu3d_host_init(void);           /* src/host/host_gpu3d.c: registers the platform's backend, if any */

#endif /* VSLOP_HOST_HOST_GPU3D_H */
