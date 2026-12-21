/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * host_gpu3d.c - gpu3d_host_init(): registers the platform's host 3D backend
 * (host/host_gpu3d.h) for virtio-gpu's 3D commands (-gpu3d on), called from
 * vslop.c / vslop_kvm.c before legacy_devices_register().
 *
 * Windows/WHP first (2026-12-21): WHP offers third-party hypervisors no
 * GPU-PV and no device assignment, so 3D is an emulated virtio-gpu with the
 * rendering on the host - the same shape as VirtualBox on WHP. The backend
 * runs the guest's Venus (Vulkan) command stream through virglrenderer
 * (MIT licence, pinned in tools/third_party.lock, built by
 * tools/fetch_virglrenderer.sh into build/third_party/virglrenderer on
 * Linux and build/third_party/mingw-virgl for the MinGW vslop.exe; the
 * Makefile sets GPU3D_VIRGL only when the library and its public header
 * are there). virglrenderer 1.3.0 loads the host's Vulkan driver itself
 * (vulkan-1.dll on Windows), so vslop links no Vulkan SDK.
 *
 * Without the library (or when virgl_renderer_init() fails, e.g. no Vulkan
 * on the host) gpu3d_backend stays NULL: the device then offers no 3D
 * capset and refuses every 3D command - fail closed (AGENTS.md rule 8).
 * The KVM/Linux side gets a backend later; -gpu3d on there changes nothing
 * yet.
 *
 * Fences: the backend is initialised with VIRGL_RENDERER_THREAD_SYNC, so a
 * SUBMIT_3D returns after the stream has been executed and the device's
 * immediate fence answer (the 2D path's) is honest. virgl_renderer_poll()
 * before a flush_rect keeps the scanout blit ordered after submits.
 */
#include "host/host_gpu3d.h"
#include "core/log.h"

#if defined(GPU3D_VIRGL)
#include <string.h>
#include "virglrenderer.h"
#if defined(_WIN32)
/* Windows (MSVC and MinGW) has no sys/uio.h. virglrenderer.h only
 * forward-declares struct iovec; its layout is the POSIX one everywhere. */
struct iovec { void *iov_base; size_t iov_len; };
#else
#include <sys/uio.h>
#endif
/* virglrenderer.h forward-declares these; their layouts are fixed in its
 * virgl_hw.h (same project, pinned in tools/third_party.lock). */
struct virgl_box { uint32_t x, y, z, w, h, d; };

#define VGPU_CAPSET_VENUS 4u

static uint32_t be_capset_count(void) { return 1; }    /* Venus only: Vulkan on the host */

static void be_capset_info(uint32_t index, uint32_t *id, uint32_t *max_version, uint32_t *max_size)
{
    if (index == 0) {
        *id = VGPU_CAPSET_VENUS;
        virgl_renderer_get_cap_set(VGPU_CAPSET_VENUS, max_version, max_size);
    } else {
        *id = *max_version = *max_size = 0;
    }
}

static uint32_t be_capset(uint32_t id, uint32_t version, uint8_t *buf, uint32_t cap)
{
    uint32_t mv = 0, ms = 0;
    if (id != VGPU_CAPSET_VENUS) return 0;
    virgl_renderer_get_cap_set(id, &mv, &ms);
    if (!version || version > mv || ms > cap) return 0;
    virgl_renderer_fill_caps(id, version, buf);
    return ms;
}

static int be_ctx_create(uint32_t ctx_id, const char *debug_name, uint32_t context_init)
{
    (void)context_init;   /* VIRTIO_GPU_F_CONTEXT_INIT is not negotiated: the capset version is fixed */
    /* the low byte of ctx_flags is the capset id (VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK) */
    return virgl_renderer_context_create_with_flags(ctx_id, VGPU_CAPSET_VENUS,
                                                    (uint32_t)strlen(debug_name), debug_name);
}

static void be_ctx_destroy(uint32_t ctx_id) { virgl_renderer_context_destroy(ctx_id); }

static int be_res_create(uint32_t res_id, uint32_t target, uint32_t format, uint32_t bind,
                         uint32_t w, uint32_t h, uint32_t depth, uint32_t array_size,
                         uint32_t last_level, uint32_t nr_samples, uint32_t flags)
{
    struct virgl_renderer_resource_create_args a = {
        res_id, target, format, bind, w, h, depth, array_size, last_level, nr_samples, flags
    };
    return virgl_renderer_resource_create(&a, NULL, 0);   /* no backing at create: transfers carry host copies */
}

static void be_res_unref(uint32_t res_id) { virgl_renderer_resource_unref(res_id); }

static int be_ctx_attach_res(uint32_t ctx_id, uint32_t res_id)
{
    virgl_renderer_ctx_attach_resource((int)ctx_id, (int)res_id);
    return 0;
}

static int be_ctx_detach_res(uint32_t ctx_id, uint32_t res_id)
{
    virgl_renderer_ctx_detach_resource((int)ctx_id, (int)res_id);
    return 0;
}

static int be_transfer(uint32_t ctx_id, uint32_t res_id,
                       uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                       uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride,
                       void *data, uint64_t len, int to_host)
{
    struct virgl_box box = { x, y, z, w, h, d };
    struct iovec iov = { data, (size_t)len };
    if (to_host)
        return virgl_renderer_transfer_write_iov(res_id, ctx_id, level, stride, layer_stride,
                                                  &box, offset, &iov, 1);
    return virgl_renderer_transfer_read_iov(res_id, ctx_id, level, stride, layer_stride,
                                             &box, offset, &iov, 1);
}

static int be_transfer_to_host(uint32_t ctx_id, uint32_t res_id,
                               uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                               uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride,
                               const void *data, uint64_t len)
{
    return be_transfer(ctx_id, res_id, x, y, z, w, h, d, level, offset, stride, layer_stride,
                       (void *)data, len, 1);
}

static int be_transfer_from_host(uint32_t ctx_id, uint32_t res_id,
                                 uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                                 uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride,
                                 void *data, uint64_t len)
{
    return be_transfer(ctx_id, res_id, x, y, z, w, h, d, level, offset, stride, layer_stride, data, len, 0);
}

static int be_submit(uint32_t ctx_id, const void *cmds, uint32_t bytes)
{
    /* virgl wants whole 4-byte words and a 4-byte aligned buffer */
    uint32_t pad = (4u - (bytes & 3u)) & 3u;
    uint8_t *buf = (uint8_t *)malloc((size_t)bytes + pad);
    if (!buf) return -1;
    memcpy(buf, cmds, bytes);
    memset(buf + bytes, 0, pad);
    int rc = virgl_renderer_submit_cmd(buf, (int)ctx_id, (int)((bytes + pad) / 4));
    free(buf);
    return rc;
}

static int be_flush_rect(uint32_t ctx_id, uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{
    (void)ctx_id;
    virgl_renderer_poll();                        /* order after the submits */
    struct iovec iov = { dst, (size_t)w * h * 4 };
    virgl_renderer_get_rect(res_id, &iov, 1, 0, (int)x, (int)y, (int)w, (int)h);
    return 0;
}

static const Gpu3dBackend gpu3d_virgl = {
    be_capset_count, be_capset_info, be_capset,
    be_ctx_create, be_ctx_destroy,
    be_res_create, be_res_unref,
    be_ctx_attach_res, be_ctx_detach_res,
    be_transfer_to_host, be_transfer_from_host,
    be_submit, be_flush_rect,
};
#endif /* GPU3D_VIRGL */

void gpu3d_host_init(void)
{
#if defined(GPU3D_VIRGL)
    if (!gpu3d_backend &&
        virgl_renderer_init(NULL, VIRGL_RENDERER_VENUS | VIRGL_RENDERER_THREAD_SYNC, NULL) == 0)
        gpu3d_backend = (Gpu3dBackend *)&gpu3d_virgl;
    else if (!gpu3d_backend)
        vlog(LOG_WARN, "gpu3d: virglrenderer did not start (VIRGL_RENDERER_VENUS; is there a Vulkan driver "
                       "on this host?); -gpu3d on has no effect, the guest sees no 3D capset\n");
#endif
}
