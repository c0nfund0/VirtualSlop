/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_gpu.c - see dev_virtio_gpu.h. */
#include "dev/dev_virtio_gpu.h"
#include "core/guest_mem.h"
#include "dev/dev_pci.h"
#include "dev/dev_vga.h"
#include "dev/dev_display.h"

#define VGPU_MAX_ENTRIES  16384u
#define VGPU_QSIZE        256
#define VGPU_CQSIZE       64
#define VGPU_CMD_COST     4096u    /* work charged per command, besides its bytes */
#define VGPU_DEF_W        1280u
#define VGPU_DEF_H        800u
#define VGPU_REQ_MIN_W    640u     /* what vgpu_request_size() asks for at least... */
#define VGPU_REQ_MIN_H    480u
#define VGPU_REQ_MAX_W    3840u    /* ...and at most */
#define VGPU_REQ_MAX_H    2160u
#define VGPU_EVENT_DISPLAY 1u

enum {
    VGPU_CMD_GET_DISPLAY_INFO = 0x0100, VGPU_CMD_RESOURCE_CREATE_2D, VGPU_CMD_RESOURCE_UNREF,
    VGPU_CMD_SET_SCANOUT, VGPU_CMD_RESOURCE_FLUSH, VGPU_CMD_TRANSFER_TO_HOST_2D,
    VGPU_CMD_RESOURCE_ATTACH_BACKING, VGPU_CMD_RESOURCE_DETACH_BACKING,
    VGPU_CMD_GET_CAPSET_INFO = 0x0108, VGPU_CMD_GET_CAPSET,
    VGPU_CMD_GET_EDID = 0x010A,
    VGPU_CMD_CTX_CREATE = 0x0200, VGPU_CMD_CTX_DESTROY, VGPU_CMD_CTX_ATTACH_RESOURCE,
    VGPU_CMD_CTX_DETACH_RESOURCE, VGPU_CMD_RESOURCE_CREATE_3D, VGPU_CMD_TRANSFER_TO_HOST_3D,
    VGPU_CMD_TRANSFER_FROM_HOST_3D, VGPU_CMD_SUBMIT_3D,
    VGPU_CMD_UPDATE_CURSOR = 0x0300, VGPU_CMD_MOVE_CURSOR,
    VGPU_RESP_OK_NODATA = 0x1100, VGPU_RESP_OK_DISPLAY_INFO, VGPU_RESP_OK_CAPSET_INFO,
    VGPU_RESP_OK_CAPSET, VGPU_RESP_OK_EDID = 0x1104,
    VGPU_RESP_ERR_UNSPEC = 0x1200, VGPU_RESP_ERR_OUT_OF_MEMORY, VGPU_RESP_ERR_INVALID_SCANOUT_ID,
    VGPU_RESP_ERR_INVALID_RESOURCE_ID, VGPU_RESP_ERR_INVALID_CONTEXT_ID, VGPU_RESP_ERR_INVALID_PARAMETER,
};
#define VGPU_FLAG_FENCE 1u
#define VGPU_HDR        24u        /* struct virtio_gpu_ctrl_hdr */
#define VGPU_F_EDID     (1ull << 1)   /* VIRTIO_GPU_F_EDID */

#ifndef VGPU_DEFAULT

#endif
int g_vga_virtio = VGPU_DEFAULT;   /* -vga virtio */
int g_gpu3d = 0;                  /* -gpu3d on */
Gpu3dBackend *gpu3d_backend = NULL;  /* the platform's host 3D backend (host/host_gpu3d.h) */
struct vgpu_state vgpu;

static uint32_t vg_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t vg_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void vg_p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* 3D offered: the option is on and a host backend registered with capsets. */
static int vgpu_3d_on(void)
{
    return g_gpu3d && gpu3d_backend && gpu3d_backend->capset_count && gpu3d_backend->capset_count() > 0;
}
/* Feature bit VIRGL + num_capsets in the device config (register-time; tests
 * call it again after setting gpu3d_backend). */
void vgpu_refresh_3d(void)
{
    VirtioDev *v = &vgpu.v;
    v->dev_features &= ~(uint64_t)VGPU_F_VIRGL;
    vg_p32(v->devcfg + 12, 0);
    if (vgpu_3d_on()) {
        v->dev_features |= VGPU_F_VIRGL;
        vg_p32(v->devcfg + 12, gpu3d_backend->capset_count());
    }
}
int vgpu_3d_active(void)
{
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) if (vgpu.ctx[i]) return 1;
    /* a 2D resource the renderer holds (-gpu3d on) is no 3D state: its
     * pixels go into the snapshot (snap_save_vgpu reads them back) */
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id && vgpu.res[i].is3d && !vgpu.res[i].from2d) return 1;
    return 0;
}
int vgpu_snap_ok(char *why, size_t n)
{
    if (!vgpu_3d_active()) return 1;
    snprintf(why, n, "the guest is using the 3D GPU (-gpu3d on; a desktop such as GNOME always does) and the "
             "host GPU's state cannot be saved yet. To snapshot this VM, shut the guest down and take the snapshot "
             "powered off, or turn 3D off (vslop-manager: Settings > Display > 3D acceleration; command line: "
             "-gpu3d off) and start the VM again");
    return 0;
}
static int vgpu_find_ctx(uint32_t id)
{
    if (!id) return 0;
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) if (vgpu.ctx[i] == id) return 1;
    return 0;
}

/* The byte positions of a format's channels; 0 if not a format we take. */
int vgpu_format(uint32_t fmt, VgpuRes *r)
{
    static const struct { uint32_t f; uint8_t ri, gi, bi, ai; } t[] = {
        { 1, 2, 1, 0, 3 },    /* B8G8R8A8_UNORM */
        { 2, 2, 1, 0, 4 },    /* B8G8R8X8_UNORM: Linux's XRGB8888 */
        { 3, 1, 2, 3, 0 },    /* A8R8G8B8_UNORM */
        { 4, 1, 2, 3, 4 },    /* X8R8G8B8_UNORM */
        { 67, 0, 1, 2, 3 },   /* R8G8B8A8_UNORM */
        { 68, 3, 2, 1, 4 },   /* X8B8G8R8_UNORM */
        { 121, 3, 2, 1, 0 },  /* A8B8G8R8_UNORM */
        { 134, 0, 1, 2, 4 },  /* R8G8B8X8_UNORM */
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (t[i].f == fmt) { r->ri = t[i].ri; r->gi = t[i].gi; r->bi = t[i].bi; r->ai = t[i].ai; return 1; }
    return 0;
}

static VgpuRes *vgpu_find(uint32_t id)
{
    if (!id) return NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id == id) return &vgpu.res[i];
    return NULL;
}

static void vgpu_detach(VgpuRes *r)
{
    /* 3D: the renderer holds pointers into this guest RAM; drop them first */
    if (r->is3d && r->back && gpu3d_backend && gpu3d_backend->res_detach) gpu3d_backend->res_detach(r->id);
    if (r->back) vgpu.mem_used -= (uint64_t)r->nback * sizeof *r->back;
    free(r->back);
    r->back = NULL; r->nback = 0; r->back_len = 0;
}
void vgpu_free(VgpuRes *r)
{
    vgpu_detach(r);
    if (r->is3d && gpu3d_backend && gpu3d_backend->res_unref) gpu3d_backend->res_unref(r->id);
    if (r->is3d) vgpu.mem3d_used -= r->est;       /* the create-time reservation */
    if (r->px) vgpu.mem_used -= (uint64_t)r->w * r->h * 4;
    free(r->px);
    if (vgpu.so_res == r->id) {   /* its scanout goes black (vgpu_shown()) */
        vgpu.so_res = 0;
        display_mark_dirty(0, 0, (int)vgpu.so_w, (int)vgpu.so_h);
    }
    memset(r, 0, sizeof *r);
}

/* Copy n bytes at offset off of r's backing (guest memory) to dst. 1 = all
 * of it; 0 = some part is not in the backing or not in RAM (dst is then
 * partly zero). */
static int vgpu_back_read(const VgpuRes *r, uint64_t off, uint8_t *dst, uint64_t n)
{
    if (off > r->back_len || n > r->back_len - off) { memset(dst, 0, (size_t)n); return 0; }
    uint32_t lo = 0, hi = r->nback;     /* the last segment starting at or before off */
    while (hi - lo > 1) { uint32_t m = lo + (hi - lo) / 2; if (r->back[m].start <= off) lo = m; else hi = m; }
    while (n) {
        if (lo >= r->nback) { memset(dst, 0, (size_t)n); return 0; }
        const VgpuSeg *s = &r->back[lo];
        uint64_t in = off - s->start, k = s->len - in;
        if (k > n) k = n;
        const uint8_t *g = gpa_ptr(s->addr + in, k);   /* checked again: RAM may be smaller now */
        if (!g) { memset(dst, 0, (size_t)n); return 0; }
        memcpy(dst, g, (size_t)k);
        dst += k; off += k; n -= k; lo++;
    }
    return 1;
}

/* A rectangle inside a w x h resource, in 64-bit arithmetic. */
static int vgpu_rect_ok(const uint8_t *rc, uint32_t w, uint32_t h)
{
    uint64_t x = vg_u32(rc), y = vg_u32(rc + 4), rw = vg_u32(rc + 8), rh = vg_u32(rc + 12);
    return x + rw <= w && y + rh <= h;
}

static uint32_t vgpu_create3d(uint32_t id, uint32_t target, uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h,
                              uint32_t depth, uint32_t arr, uint32_t last, uint32_t ns, uint32_t fl);
static uint32_t vgpu_cmd_create(const uint8_t *q)
{
    uint32_t id = vg_u32(q + 24), fmt = vg_u32(q + 28), w = vg_u32(q + 32), h = vg_u32(q + 36);
    if (!id || vgpu_find(id)) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    VgpuRes t;
    memset(&t, 0, sizeof t);
    if (!vgpu_format(fmt, &t) || !w || !h || w > VGPU_MAX_DIM || h > VGPU_MAX_DIM) return VGPU_RESP_ERR_INVALID_PARAMETER;
    /* With 3D on, a 2D resource is the renderer's too, as QEMU makes it: the
     * guest's GL may draw into any resource, the kernel's dumb buffers among
     * them (seen on WHP: Xorg's CREATE_SURFACE on one - "Illegal resource",
     * its context failed). A 2D texture, render target, rows top-down. */
    if (vgpu_3d_on()) {
        uint32_t rc = vgpu_create3d(id, VGPU_TARGET_2D, fmt, VGPU_BIND_RENDER_TARGET, w, h, 1, 1, 0, 0, VGPU_FLAG_Y_0_TOP);
        VgpuRes *r3 = rc == VGPU_RESP_OK_NODATA ? vgpu_find(id) : NULL;
        if (r3) r3->from2d = 1;
        return rc;
    }
    uint64_t bytes = (uint64_t)w * h * 4;
    if (bytes > VGPU_MEM_BUDGET - vgpu.mem_used) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    VgpuRes *r = NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES && !r; i++) if (!vgpu.res[i].id) r = &vgpu.res[i];
    if (!r) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    t.px = (uint8_t *)calloc(1, (size_t)bytes);
    if (!t.px) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    t.id = id; t.fmt = fmt; t.w = w; t.h = h;
    *r = t;
    vgpu.mem_used += bytes;
    return VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_cmd_attach(VirtioDev *v, const uint8_t *q, uint64_t qlen)
{
    VgpuRes *r = vgpu_find(vg_u32(q + 24));
    uint32_t n = vg_u32(q + 28);
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (r->back) return VGPU_RESP_ERR_UNSPEC;            /* attached already */
    if (!n || n > VGPU_MAX_ENTRIES) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (qlen < 32 + 16ull * n) return VGPU_RESP_ERR_UNSPEC;
    uint64_t bytes = (uint64_t)n * sizeof(VgpuSeg);
    if (bytes > VGPU_MEM_BUDGET - vgpu.mem_used) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    VgpuSeg *b = (VgpuSeg *)malloc((size_t)bytes);
    uint8_t *raw = (uint8_t *)malloc(16u * n);
    if (!b || !raw) { free(b); free(raw); return VGPU_RESP_ERR_OUT_OF_MEMORY; }
    if (vio_read(v, &vgpu.chain, 32, raw, 16ull * n) != 16ull * n) { free(b); free(raw); return VGPU_RESP_ERR_UNSPEC; }
    uint64_t total = 0;
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t addr = vg_u64(raw + 16u * i);
        uint32_t len = vg_u32(raw + 16u * i + 8);
        if (!len) continue;
        if (!gpa_ptr(addr, len)) { free(b); free(raw); return VGPU_RESP_ERR_INVALID_PARAMETER; }
        b[k].addr = addr; b[k].len = len; b[k].start = total;
        total += len; k++;                                  /* at most 16384 * 4 GB: no overflow */
    }
    free(raw);
    if (!k) { free(b); return VGPU_RESP_ERR_INVALID_PARAMETER; }
    if (k < n) {   /* empty entries skipped: keep only what is counted (review D7) */
        VgpuSeg *s2 = (VgpuSeg *)realloc(b, (size_t)k * sizeof(VgpuSeg));
        if (s2) b = s2;
    }
    if (r->is3d) {   /* the renderer reads/writes it in place (host/host_gpu3d.h) */
        Gpu3dIov *iov = vgpu_3d_on() ? (Gpu3dIov *)malloc((size_t)k * sizeof *iov) : NULL;
        int rc = -1;
        if (iov) {
            for (uint32_t i = 0; i < k; i++) { iov[i].base = gpa_ptr(b[i].addr, b[i].len); iov[i].len = b[i].len; }
            rc = gpu3d_backend->res_attach(r->id, iov, k);
            free(iov);
        }
        if (rc) { free(b); return VGPU_RESP_ERR_UNSPEC; }
    }
    r->back = b; r->nback = k; r->back_len = total;
    vgpu.mem_used += (uint64_t)k * sizeof(VgpuSeg);
    return VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_cmd_transfer(VirtioDev *v, const uint8_t *q)
{
    const uint8_t *rc = q + 24;
    uint64_t off = vg_u64(q + 40);
    VgpuRes *r = vgpu_find(vg_u32(q + 48));
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!vgpu_rect_ok(rc, r->w, r->h)) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (!r->back || !vio_dma_ok(v)) return VGPU_RESP_ERR_UNSPEC;
    uint32_t x = vg_u32(rc), y = vg_u32(rc + 4), w = vg_u32(rc + 8), h = vg_u32(rc + 12);
    if (!w || !h) return VGPU_RESP_OK_NODATA;
    if (r->is3d) {   /* a 3D resource's pixels live in the renderer: a 2D box of it */
        if (!vgpu_3d_on() || r->depth != 1 || r->array_size != 1) return VGPU_RESP_ERR_UNSPEC;
        if (off >= r->back_len) return VGPU_RESP_ERR_INVALID_PARAMETER;
        vgpu.transfers++;
        vgpu.work += (uint64_t)w * h * 4;
        return gpu3d_backend->transfer(0, r->id, 1, x, y, 0, w, h, 1, 0, off, 0, 0)
               ? VGPU_RESP_ERR_INVALID_PARAMETER : VGPU_RESP_OK_NODATA;
    }
    uint64_t stride = (uint64_t)r->w * 4, row = (uint64_t)w * 4;
    /* rows at off, off + stride, ...: the last ends at off + (h-1)*stride + row */
    if (off > r->back_len || (uint64_t)(h - 1) * stride + row > r->back_len - off) return VGPU_RESP_ERR_INVALID_PARAMETER;
    int ok = 1;
    for (uint32_t i = 0; i < h; i++)
        ok &= vgpu_back_read(r, off + stride * i, r->px + ((uint64_t)y + i) * stride + (uint64_t)x * 4, row);
    vgpu.work += (uint64_t)h * row;
    vgpu.transfers++;
    return ok ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_INVALID_PARAMETER;
}

static uint32_t vgpu_cmd_scanout(const uint8_t *q)
{
    const uint8_t *rc = q + 24;
    uint32_t sid = vg_u32(q + 40), id = vg_u32(q + 44);
    if (sid != 0) return VGPU_RESP_ERR_INVALID_SCANOUT_ID;
    if (!id) {   /* scanout off: black, the size kept (vgpu_shown()) */
        vgpu.so_res = 0;
        display_mark_dirty(0, 0, (int)(vgpu.so_w ? vgpu.so_w : vgpu.disp_w), (int)(vgpu.so_h ? vgpu.so_h : vgpu.disp_h));
        return VGPU_RESP_OK_NODATA;
    }
    VgpuRes *r = vgpu_find(id);
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    uint32_t w = vg_u32(rc + 8), h = vg_u32(rc + 12);
    if (!vgpu_rect_ok(rc, r->w, r->h) || !w || !h) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (r->is3d && (!r->fmt || r->target != VGPU_TARGET_2D || r->array_size != 1 || r->depth != 1))
        return VGPU_RESP_ERR_INVALID_PARAMETER;   /* only a plain 2D texture in a format the screen takes */
    if (r->is3d && !r->px) {   /* the 3D scanout's staging buffer, allocated on first use */
        uint64_t bytes = (uint64_t)r->w * r->h * 4;
        if (bytes > VGPU_MEM_BUDGET - vgpu.mem_used) return VGPU_RESP_ERR_OUT_OF_MEMORY;
        r->px = (uint8_t *)calloc(1, (size_t)bytes);
        if (!r->px) return VGPU_RESP_ERR_OUT_OF_MEMORY;
        vgpu.mem_used += bytes;
    }
    vgpu.so_res = id; vgpu.so_x = vg_u32(rc); vgpu.so_y = vg_u32(rc + 4); vgpu.so_w = w; vgpu.so_h = h;
    display_mark_dirty(0, 0, (int)w, (int)h);
    return VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_cmd_flush(const uint8_t *q)
{
    const uint8_t *rc = q + 24;
    VgpuRes *r = vgpu_find(vg_u32(q + 40));
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!vgpu_rect_ok(rc, r->w, r->h)) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (r->is3d) {   /* read the rectangle back from the renderer into the staging pixels */
        if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
        uint64_t x = vg_u32(rc), y = vg_u32(rc + 4), w = vg_u32(rc + 8), h = vg_u32(rc + 12);
        if (w * h * 4 > VGPU_FLUSH3D_MAX) return VGPU_RESP_ERR_UNSPEC;
        if (!r->px) return VGPU_RESP_ERR_UNSPEC;    /* not the scanout: no staging buffer */
        uint8_t *tmp = (uint8_t *)malloc((size_t)w * h * 4);
        if (!tmp) return VGPU_RESP_ERR_OUT_OF_MEMORY;
        if (gpu3d_backend->read_rect(r->id, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, tmp)) {
            free(tmp);
            return VGPU_RESP_ERR_UNSPEC;
        }
        for (uint64_t j = 0; j < h; j++)
            memcpy(r->px + ((y + j) * r->w + x) * 4, tmp + (size_t)j * w * 4, (size_t)w * 4);
        free(tmp);
        vgpu.work += w * h * 4;
    }
    vgpu.flushes++;
    if (r->id == vgpu.so_res) {   /* the part of it on screen, in screen coordinates */
        int64_t x0 = vg_u32(rc), y0 = vg_u32(rc + 4), x1 = x0 + vg_u32(rc + 8), y1 = y0 + vg_u32(rc + 12);
        int64_t sx0 = vgpu.so_x, sy0 = vgpu.so_y, sx1 = sx0 + vgpu.so_w, sy1 = sy0 + vgpu.so_h;
        if (x0 < sx0) x0 = sx0;
        if (y0 < sy0) y0 = sy0;
        if (x1 > sx1) x1 = sx1;
        if (y1 > sy1) y1 = sy1;
        if (x1 > x0 && y1 > y0) display_mark_dirty((int)(x0 - sx0), (int)(y0 - sy0), (int)(x1 - x0), (int)(y1 - y0));
    }
    return VGPU_RESP_OK_NODATA;
}

/* ---- 3D (-gpu3d on): capsets, contexts, 3D resources, transfers, submit.
 * Every field the guest sends is validated here; the host backend
 * (host/host_gpu3d.h) sees host copies (the stream, capsets), and a 3D
 * resource's backing as checked ranges of guest RAM (dev_virtio_gpu.h
 * "3D backing"; AGENTS.md rule 2's one exception, SECURITY.md "3D GPU"). */

static uint32_t vgpu_cmd_capset_info(const uint8_t *q, uint8_t *rsp, uint32_t *rlen)
{
    uint32_t idx = vg_u32(q + 24), id = 0, ver = 0, sz = 0;
    if (vgpu_3d_on())
        gpu3d_backend->capset_info(idx, &id, &ver, &sz);
    if (sz > VGPU_CAPSET_MAX) sz = VGPU_CAPSET_MAX;
    vg_p32(rsp + 24, id); vg_p32(rsp + 28, ver); vg_p32(rsp + 32, sz); vg_p32(rsp + 36, 0);
    *rlen = VGPU_HDR + 16;
    return VGPU_RESP_OK_CAPSET_INFO;
}

static uint32_t vgpu_cmd_capset(const uint8_t *q, uint8_t *rsp, uint32_t *rlen)
{
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    uint32_t n = gpu3d_backend->capset(vg_u32(q + 24), vg_u32(q + 28), rsp + VGPU_HDR, VGPU_CAPSET_MAX);
    if (!n || n > VGPU_CAPSET_MAX) return VGPU_RESP_ERR_UNSPEC;
    *rlen = VGPU_HDR + n;
    return VGPU_RESP_OK_CAPSET;
}

static uint32_t vgpu_cmd_ctx_create(VirtioDev *v, const uint8_t *q)
{
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    uint32_t id = vg_u32(q + 16), nlen = vg_u32(q + 24), ci = vg_u32(q + 28);
    if (!id) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (vgpu_find_ctx(id)) return VGPU_RESP_ERR_INVALID_CONTEXT_ID;
    if (nlen > 64) return VGPU_RESP_ERR_INVALID_PARAMETER;
    uint8_t raw[64];                     /* the debug name is past q's 64 bytes: read it from the chain */
    if (vio_read(v, &vgpu.chain, 32, raw, sizeof raw) != sizeof raw) return VGPU_RESP_ERR_UNSPEC;
    char name[65];                       /* bounded, NUL-terminated, host memory */
    memcpy(name, raw, 64); name[64] = 0;
    uint32_t s;
    for (s = 0; s < VGPU_MAX_CTX && vgpu.ctx[s]; s++) ;
    if (s == VGPU_MAX_CTX) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    if (gpu3d_backend->ctx_create(id, name, ci)) return VGPU_RESP_ERR_UNSPEC;
    vgpu.ctx[s] = id;
    return VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_cmd_ctx_destroy(const uint8_t *q)
{
    uint32_t id = vg_u32(q + 16);
    for (uint32_t s = 0; s < VGPU_MAX_CTX; s++)
        if (vgpu.ctx[s] == id) {
            if (vgpu_3d_on()) gpu3d_backend->ctx_destroy(id);
            vgpu.ctx[s] = 0;
            return VGPU_RESP_OK_NODATA;
        }
    return VGPU_RESP_ERR_INVALID_CONTEXT_ID;
}

static uint32_t vgpu_cmd_ctx_res(const uint8_t *q, int attach)
{
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    uint32_t ctx = vg_u32(q + 16), id = vg_u32(q + 24);
    if (!vgpu_find_ctx(ctx)) return VGPU_RESP_ERR_INVALID_CONTEXT_ID;
    VgpuRes *r = vgpu_find(id);
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!r->is3d) return VGPU_RESP_OK_NODATA;   /* Linux attaches its 2D framebuffer too: nothing to do */
    int rc = attach ? gpu3d_backend->ctx_attach_res(ctx, id) : gpu3d_backend->ctx_detach_res(ctx, id);
    return rc ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_create3d(uint32_t id, uint32_t target, uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h,
                              uint32_t depth, uint32_t arr, uint32_t last, uint32_t ns, uint32_t fl)
{
    if (!id || vgpu_find(id)) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    uint64_t bytes;                                         /* host-side reservation, 64-bit */
    if (target == VGPU_TARGET_BUFFER) {                     /* a buffer: w bytes */
        if (!w || w > VGPU_BUF3D_MAX || h != 1 || depth != 1 || arr != 1 || last || ns > 1)
            return VGPU_RESP_ERR_INVALID_PARAMETER;
        bytes = w;
    } else {
        if (target > VGPU_TARGET_MAX || !w || !h || !depth || !arr || w > VGPU_MAX_DIM || h > VGPU_MAX_DIM ||
            depth > VGPU_MAX_DIM || arr > 4096 || last > 14 || ns > 64)
            return VGPU_RESP_ERR_INVALID_PARAMETER;
        bytes = (uint64_t)w * h * depth * arr * 4;
    }
    if (bytes > VGPU_MEM3D_BUDGET - vgpu.mem3d_used) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    VgpuRes *r = NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES && !r; i++) if (!vgpu.res[i].id) r = &vgpu.res[i];
    if (!r) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    if (gpu3d_backend->res_create(id, target, fmt, bind, w, h, depth, arr, last, ns, fl))
        return VGPU_RESP_ERR_OUT_OF_MEMORY;
    memset(r, 0, sizeof *r);
    r->id = id; r->is3d = 1; r->w = w; r->h = h; r->depth = depth; r->array_size = arr; r->last_level = last;
    r->target = target;
    if (vgpu_format(fmt, r)) r->fmt = fmt;   /* the staging pixels are in its own format; 0: never on screen */
    r->est = bytes;
    vgpu.mem3d_used += bytes;
    return VGPU_RESP_OK_NODATA;
}
static uint32_t vgpu_cmd_create3d(const uint8_t *q)
{
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    return vgpu_create3d(vg_u32(q + 24), vg_u32(q + 28), vg_u32(q + 32), vg_u32(q + 36), vg_u32(q + 40),
                         vg_u32(q + 44), vg_u32(q + 48), vg_u32(q + 52), vg_u32(q + 56), vg_u32(q + 60),
                         vg_u32(q + 64));
}

static uint32_t vgpu_cmd_transfer3d(VirtioDev *v, const uint8_t *q, int to_host)
{
    /* struct virtio_gpu_transfer_to_host_3d: hdr, box(24), offset, resource_id, level, stride, layer_stride */
    const uint8_t *bx = q + 24;
    uint64_t off = vg_u64(q + 48);
    uint32_t id = vg_u32(q + 56), level = vg_u32(q + 60), stride = vg_u32(q + 64), lstride = vg_u32(q + 68);
    uint32_t ctx = vg_u32(q + 16);
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    VgpuRes *r = vgpu_find(id);
    if (!r || !r->is3d) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (ctx && !vgpu_find_ctx(ctx)) return VGPU_RESP_ERR_INVALID_CONTEXT_ID;   /* 0: the renderer's own */
    uint64_t x = vg_u32(bx), y = vg_u32(bx + 4), z = vg_u32(bx + 8);
    uint64_t w = vg_u32(bx + 12), h = vg_u32(bx + 16), d = vg_u32(bx + 20);
    if (!w || !h || !d || x + w > r->w || y + h > r->h || z + d > (uint64_t)r->depth * r->array_size)
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (level > r->last_level) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (!r->back || !vio_dma_ok(v)) return VGPU_RESP_ERR_UNSPEC;
    if (off >= r->back_len) return VGPU_RESP_ERR_INVALID_PARAMETER;
    /* the bytes it moves: at most what is attached past offset (the
     * renderer checks the exact span against the backing it holds) */
    uint64_t est = w * h * d * 4, left = r->back_len - off;
    int rc = gpu3d_backend->transfer(ctx, id, to_host, (uint32_t)x, (uint32_t)y, (uint32_t)z,
                                     (uint32_t)w, (uint32_t)h, (uint32_t)d, level, off, stride, lstride);
    vgpu.work += est < left ? est : left;
    vgpu.transfers++;
    return rc ? VGPU_RESP_ERR_INVALID_PARAMETER : VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_cmd_submit3d(VirtioDev *v, const uint8_t *q, uint64_t qlen)
{
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    uint32_t ctx = vg_u32(q + 16), size = vg_u32(q + 24);
    if (!vgpu_find_ctx(ctx)) return VGPU_RESP_ERR_INVALID_CONTEXT_ID;
    if (size > VGPU_SUBMIT_MAX || (size & 3u) || qlen < VGPU_HDR + 8 + (uint64_t)size)
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    uint8_t *buf = (uint8_t *)malloc(size ? size : 1);
    if (!buf) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    if (vio_read(v, &vgpu.chain, VGPU_HDR + 8, buf, size) != size) { free(buf); return VGPU_RESP_ERR_UNSPEC; }
    int rc = gpu3d_backend->submit(ctx, buf, size);
    free(buf);
    vgpu.submits++;
    vgpu.work += size;
    return rc ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_OK_NODATA;
}

/* Where the cursor is drawn: the host's pointer while vgpu_host_pointer()
 * says so, else where the guest put it. */
static void vgpu_cursor_at(int32_t *x, int32_t *y)
{
    *x = vgpu.hp_on ? vgpu.hp_x : vgpu.cur_x;
    *y = vgpu.hp_on ? vgpu.hp_y : vgpu.cur_y;
}
static void vgpu_cursor_dirty(void)
{
    int32_t x, y;
    vgpu_cursor_at(&x, &y);
    if (vgpu.cur_on) display_mark_dirty(x - vgpu.cur_hx, y - vgpu.cur_hy, VGPU_CURSOR, VGPU_CURSOR);
}

/* struct virtio_gpu_update_cursor: hdr, pos {scanout, x, y, pad}, resource, hot_x, hot_y, pad */
static void vgpu_cursor_cmd(uint32_t type, const uint8_t *q)
{
    if (vg_u32(q + 24) != 0) return;               /* scanout 0 only */
    vgpu_cursor_dirty();                           /* where it was */
    vgpu.cur_x = (int32_t)vg_u32(q + 28);
    vgpu.cur_y = (int32_t)vg_u32(q + 32);
    if (vgpu.cur_x < -VGPU_CURSOR || vgpu.cur_x > (int32_t)VGPU_MAX_DIM) vgpu.cur_x = -VGPU_CURSOR;
    if (vgpu.cur_y < -VGPU_CURSOR || vgpu.cur_y > (int32_t)VGPU_MAX_DIM) vgpu.cur_y = -VGPU_CURSOR;
    if (type == VGPU_CMD_UPDATE_CURSOR) {
        VgpuRes *r = vgpu_find(vg_u32(q + 40));
        vgpu.cur_on = 0;
        /* A 3D resource's image is the renderer's: read back now (the
         * login screen's cursor is one - GDM draws it with GL; it was
         * invisible there). One without a known format, or no renderer:
         * no cursor image. A 2D one without pixels: none either (UBSan:
         * NULL + 0 is UB). */
        const uint8_t *src = NULL;
        uint8_t *tmp = NULL;
        if (r && r->w <= VGPU_CURSOR && r->h <= VGPU_CURSOR) {
            if (!r->is3d) src = r->px;
            else if (r->fmt && vgpu_3d_on() && (tmp = (uint8_t *)malloc((size_t)r->w * r->h * 4)) != NULL) {
                if (!gpu3d_backend->read_rect(r->id, 0, 0, r->w, r->h, tmp)) src = tmp;
            }
        }
        if (src) {   /* copied now: the guest may unref it */
            /* The fourth byte is alpha even in an "X" format: Linux makes
             * every dumb buffer, the cursor's too, B8G8R8X8 and puts ARGB
             * in it (seen on WHP with Ubuntu 24.04: an opaque black box). */
            unsigned ai = 6u - r->ri - r->gi - r->bi;
            memset(vgpu.cur_px, 0, sizeof vgpu.cur_px);
            for (uint32_t y = 0; y < r->h; y++)
                for (uint32_t x = 0; x < r->w; x++) {
                    const uint8_t *p = src + ((uint64_t)y * r->w + x) * 4;
                    uint32_t a = p[ai];
                    vgpu.cur_px[y * VGPU_CURSOR + x] = a << 24 | (uint32_t)p[r->ri] << 16 | (uint32_t)p[r->gi] << 8 | p[r->bi];
                }
            uint32_t hx = vg_u32(q + 44), hy = vg_u32(q + 48);
            vgpu.cur_hx = (int32_t)(hx < VGPU_CURSOR ? hx : 0);
            vgpu.cur_hy = (int32_t)(hy < VGPU_CURSOR ? hy : 0);
            vgpu.cur_on = 1;
        }
        free(tmp);
    }
    vgpu_cursor_dirty();                           /* where it is now */
}

static void vgpu_edid(uint8_t e[128], uint32_t w, uint32_t h);

/* One control queue request in vgpu.chain. q holds the longest command's
 * fixed part (CTX_CREATE's 96 bytes); SUBMIT_3D's stream is read separately. */
static void vgpu_ctrl(VirtioDev *v)
{
    uint8_t q[96], rsp[VGPU_HDR + VGPU_CAPSET_MAX];   /* the longest answer: a capset's (GET_EDID's is 1056 bytes) */
    memset(q, 0, sizeof q);
    uint64_t qlen = vgpu.chain.rd_len;
    vgpu.work += VGPU_CMD_COST + qlen;   /* ATTACH_BACKING reads all of it */
    uint64_t got = vio_read(v, &vgpu.chain, 0, q, sizeof q);
    uint32_t type = got >= VGPU_HDR ? vg_u32(q) : 0, rlen = VGPU_HDR, st;
    memset(rsp, 0, sizeof rsp);
    static const struct { uint32_t type, len; } need[] = {
        { VGPU_CMD_GET_DISPLAY_INFO, 24 }, { VGPU_CMD_RESOURCE_CREATE_2D, 40 }, { VGPU_CMD_RESOURCE_UNREF, 32 },
        { VGPU_CMD_SET_SCANOUT, 48 }, { VGPU_CMD_RESOURCE_FLUSH, 48 }, { VGPU_CMD_TRANSFER_TO_HOST_2D, 56 },
        { VGPU_CMD_RESOURCE_ATTACH_BACKING, 32 }, { VGPU_CMD_RESOURCE_DETACH_BACKING, 32 },
        { VGPU_CMD_GET_CAPSET_INFO, 32 }, { VGPU_CMD_GET_CAPSET, 32 },
        { VGPU_CMD_GET_EDID, 32 },
        { VGPU_CMD_CTX_CREATE, 96 }, { VGPU_CMD_CTX_DESTROY, 24 }, { VGPU_CMD_CTX_ATTACH_RESOURCE, 32 },
        { VGPU_CMD_CTX_DETACH_RESOURCE, 32 }, { VGPU_CMD_RESOURCE_CREATE_3D, 72 },
        { VGPU_CMD_TRANSFER_TO_HOST_3D, 72 }, { VGPU_CMD_TRANSFER_FROM_HOST_3D, 72 }, { VGPU_CMD_SUBMIT_3D, 32 },
    };
    uint32_t minlen = 0;
    for (size_t i = 0; i < sizeof need / sizeof need[0]; i++) if (need[i].type == type) minlen = need[i].len;
    vgpu.cmds++;
    if (!minlen || got < minlen) st = VGPU_RESP_ERR_UNSPEC;
    else switch (type) {
    case VGPU_CMD_GET_DISPLAY_INFO:
        st = VGPU_RESP_OK_DISPLAY_INFO;
        vg_p32(rsp + 24 + 8, vgpu.disp_w); vg_p32(rsp + 24 + 12, vgpu.disp_h);
        vg_p32(rsp + 24 + 16, 1);                  /* enabled */
        rlen = VGPU_HDR + 16 * 24;
        break;
    case VGPU_CMD_GET_EDID:                        /* hdr, scanout, padding -> hdr, size, padding, edid[1024] */
        if (!(v->drv_features & VGPU_F_EDID)) { st = VGPU_RESP_ERR_UNSPEC; break; }
        if (vg_u32(q + 24) != 0) { st = VGPU_RESP_ERR_INVALID_SCANOUT_ID; break; }
        st = VGPU_RESP_OK_EDID;
        vg_p32(rsp + 24, 128);
        vgpu_edid(rsp + 32, vgpu.disp_w, vgpu.disp_h);
        rlen = VGPU_HDR + 8 + 1024;                /* struct virtio_gpu_resp_edid */
        break;
    case VGPU_CMD_RESOURCE_CREATE_2D: st = vgpu_cmd_create(q); break;
    case VGPU_CMD_RESOURCE_UNREF: {
        VgpuRes *r = vgpu_find(vg_u32(q + 24));
        if (r) vgpu_free(r);
        st = r ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_INVALID_RESOURCE_ID;
        break; }
    case VGPU_CMD_SET_SCANOUT: st = vgpu_cmd_scanout(q); break;
    case VGPU_CMD_RESOURCE_FLUSH: st = vgpu_cmd_flush(q); break;
    case VGPU_CMD_TRANSFER_TO_HOST_2D: st = vgpu_cmd_transfer(v, q); break;
    case VGPU_CMD_RESOURCE_ATTACH_BACKING: st = vgpu_cmd_attach(v, q, qlen); break;
    case VGPU_CMD_GET_CAPSET_INFO: st = vgpu_cmd_capset_info(q, rsp, &rlen); break;
    case VGPU_CMD_GET_CAPSET: st = vgpu_cmd_capset(q, rsp, &rlen); break;
    case VGPU_CMD_CTX_CREATE: st = vgpu_cmd_ctx_create(v, q); break;
    case VGPU_CMD_CTX_DESTROY: st = vgpu_cmd_ctx_destroy(q); break;
    case VGPU_CMD_CTX_ATTACH_RESOURCE: st = vgpu_cmd_ctx_res(q, 1); break;
    case VGPU_CMD_CTX_DETACH_RESOURCE: st = vgpu_cmd_ctx_res(q, 0); break;
    case VGPU_CMD_RESOURCE_CREATE_3D: st = vgpu_cmd_create3d(q); break;
    case VGPU_CMD_TRANSFER_TO_HOST_3D: st = vgpu_cmd_transfer3d(v, q, 1); break;
    case VGPU_CMD_TRANSFER_FROM_HOST_3D: st = vgpu_cmd_transfer3d(v, q, 0); break;
    case VGPU_CMD_SUBMIT_3D: st = vgpu_cmd_submit3d(v, q, qlen); break;
    case VGPU_CMD_RESOURCE_DETACH_BACKING: {
        VgpuRes *r = vgpu_find(vg_u32(q + 24));
        if (r) vgpu_detach(r);
        st = r ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_INVALID_RESOURCE_ID;
        break; }
    default: st = VGPU_RESP_ERR_UNSPEC; break;
    }
    if (st >= VGPU_RESP_ERR_UNSPEC) { vgpu.errors++; vgpu.last_err_cmd = type; vgpu.last_err = st; }
    vg_p32(rsp, st);
    if (got >= VGPU_HDR && (vg_u32(q + 4) & VGPU_FLAG_FENCE)) {   /* fenced: done now, say which fence */
        vg_p32(rsp + 4, VGPU_FLAG_FENCE);
        memcpy(rsp + 8, q + 8, 8);                 /* fence_id */
        memcpy(rsp + 16, q + 16, 4);               /* ctx_id */
    }
    uint64_t w = vio_write(v, &vgpu.chain, 0, rsp, rlen);
    virtq_push(v, 0, &vgpu.chain, (uint32_t)w);
}

/* Queue qi: what is waiting, at most VGPU_KICK_BYTES of work and one
 * queue's worth of commands (AUD-05); the rest from vgpu_poll(). */
static void vgpu_run(VirtioDev *v, int qi)
{
    vgpu.more &= ~(1u << qi);
    vgpu.work = 0;
    for (int k = 0;; k++) {
        if (k == VGPU_QSIZE || vgpu.work >= VGPU_KICK_BYTES) {
            vgpu.more |= 1u << qi;
            vgpu.pauses++;
            kick();   /* CPU 0 to machine_poll() soon */
            return;
        }
        if (virtq_pop(v, qi, &vgpu.chain) <= 0) return;
        if (qi == 0) { vgpu_ctrl(v); continue; }
        vgpu.work += VGPU_CMD_COST;
        uint8_t q[56];
        memset(q, 0, sizeof q);
        if (vio_read(v, &vgpu.chain, 0, q, sizeof q) == sizeof q) {
            uint32_t type = vg_u32(q);
            if (type == VGPU_CMD_UPDATE_CURSOR || type == VGPU_CMD_MOVE_CURSOR) vgpu_cursor_cmd(type, q);
        }
        virtq_push(v, 1, &vgpu.chain, 0);
    }
}
static void vgpu_notify(VirtioDev *v, int qi) { if (qi == 0 || qi == 1) vgpu_run(v, qi); }
/* From machine_poll(): the commands a long batch left. */
void vgpu_poll(void)
{
    if (!vgpu.more) return;
    for (int qi = 0; qi < 2; qi++)
        if (vgpu.more & (1u << qi)) vgpu_run(&vgpu.v, qi);
}

static void vgpu_reset(VirtioDev *v)
{
    (void)v;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) vgpu_free(&vgpu.res[i]);
    if (vgpu_3d_on())
        for (uint32_t i = 0; i < VGPU_MAX_CTX; i++)
            if (vgpu.ctx[i]) gpu3d_backend->ctx_destroy(vgpu.ctx[i]);
    memset(vgpu.ctx, 0, sizeof vgpu.ctx);
    vgpu.submits = 0;
    vgpu.mem3d_used = 0;
    if (vgpu.so_res) display_mark_dirty(0, 0, (int)vgpu.so_w, (int)vgpu.so_h);
    vgpu.more = 0;
    vgpu.so_res = 0; vgpu.so_w = vgpu.so_h = 0; vgpu.cur_on = 0;   /* the VGA's screen again */ vgpu.hp_on = 0; vgpu.mem_used = 0;
    vg_p32(vgpu.v.devcfg, 0);                      /* events_read */
}

/* events_clear (offset 4) clears bits of events_read; the rest is read-only */
static void vgpu_cfg_write(VirtioDev *v, uint32_t off, int sz, uint64_t val)
{
    if (off == 4 && sz == 4) vg_p32(v->devcfg, vg_u32(v->devcfg) & ~(uint32_t)val);
}

/* ---- the display's size, asked of the guest */

/* A 128-byte EDID 1.4 for a w x h display (w, h as vgpu_req_clamp() makes
 * them: at most 3840x2160, so they fit the 12-bit fields): maker "VSL",
 * monitor name "vslop", physical size for 96 dots per inch, and one
 * detailed timing - the preferred mode - with reduced blanking at 60 Hz
 * (pixel clock at most about 533 MHz, inside the 16-bit field). No
 * established or standard timings, not continuous-frequency: the guest
 * gets exactly this one mode. */
static void vgpu_edid(uint8_t e[128], uint32_t w, uint32_t h)
{
    static const uint8_t head[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    static const uint8_t srgb[10] = { 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54 };
    memset(e, 0, 128);
    memcpy(e, head, 8);
    e[8] = 0x5A; e[9] = 0x6C;                       /* "VSL": 22, 19, 12 in 5-bit letters, big-endian */
    e[10] = 1;                                      /* product 0001 */
    e[17] = 2026 - 1990;
    e[18] = 1; e[19] = 4;                           /* EDID 1.4 */
    e[20] = 0x80;                                   /* digital input */
    uint32_t wmm = w * 254 / 960, hmm = h * 254 / 960;   /* 96 dpi */
    e[21] = (uint8_t)(wmm / 10 > 255 ? 255 : wmm / 10);
    e[22] = (uint8_t)(hmm / 10 > 255 ? 255 : hmm / 10);
    e[23] = 120;                                    /* gamma 2.2 */
    e[24] = 0x06;                                   /* sRGB, preferred timing is native; not continuous */
    memcpy(e + 25, srgb, 10);
    for (int i = 38; i < 54; i++) e[i] = 1;         /* standard timings: none */
    uint8_t *d = e + 54;                            /* detailed timing: hfp 48, sync 32, bp 80; vfp 3, sync 6 */
    uint32_t hb = 160, vb = h * 284 / 10000 + 1;
    if (vb < 15) vb = 15;
    uint32_t clk = (w + hb) * (h + vb) * 60 / 10000;    /* 10 kHz units */
    d[0] = (uint8_t)clk; d[1] = (uint8_t)(clk >> 8);
    d[2] = (uint8_t)w; d[3] = (uint8_t)hb; d[4] = (uint8_t)((w >> 8) << 4 | hb >> 8);
    d[5] = (uint8_t)h; d[6] = (uint8_t)vb; d[7] = (uint8_t)((h >> 8) << 4 | vb >> 8);
    d[8] = 48; d[9] = 32; d[10] = 3 << 4 | 6; d[11] = 0;
    d[12] = (uint8_t)wmm; d[13] = (uint8_t)hmm; d[14] = (uint8_t)((wmm >> 8) << 4 | (hmm >> 8 & 15));
    d[17] = 0x1E;                                   /* digital separate sync, both positive */
    static const uint8_t name[18] = { 0, 0, 0, 0xFC, 0, 'v', 's', 'l', 'o', 'p', '\n', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
    memcpy(e + 72, name, 18);
    e[90 + 3] = 0x10; e[108 + 3] = 0x10;            /* dummy descriptors */
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + e[i]);
    e[127] = (uint8_t)(0x100 - sum);
}

/* What a request for w x h becomes: at least 640x480, at most 3840x2160,
 * the width a multiple of 8 and the height even (rounded down, so the
 * picture never outgrows the window that asked). */
static void vgpu_req_clamp(int64_t w, int64_t h, uint32_t *ow, uint32_t *oh)
{
    if (w < VGPU_REQ_MIN_W) w = VGPU_REQ_MIN_W;
    if (w > VGPU_REQ_MAX_W) w = VGPU_REQ_MAX_W;
    if (h < VGPU_REQ_MIN_H) h = VGPU_REQ_MIN_H;
    if (h > VGPU_REQ_MAX_H) h = VGPU_REQ_MAX_H;
    *ow = (uint32_t)w & ~7u;
    *oh = (uint32_t)h & ~1u;
}
/* Ask the guest for a w x h display (the window was resized; the control
 * port's resize). The size is clamped (vgpu_req_clamp(); *ow, *oh: what it
 * became) and GET_DISPLAY_INFO reports it from now on. Returns
 * VGPU_REQ_NONE: no virtio-gpu (-vga std); VGPU_REQ_SAME: already that
 * size, nothing done; VGPU_REQ_SENT: a driver runs and was told
 * (VIRTIO_GPU_EVENT_DISPLAY + configuration interrupt); VGPU_REQ_KEPT: no
 * driver now, a driver that starts later reads it. Any thread; takes
 * LOCK() itself. */
int vgpu_request_size(int64_t w, int64_t h, uint32_t *ow, uint32_t *oh)
{
    uint32_t cw, ch;
    vgpu_req_clamp(w, h, &cw, &ch);
    if (ow) *ow = cw;
    if (oh) *oh = ch;
    if (!g_vga_virtio) return VGPU_REQ_NONE;
    LOCK();
    int r;
    if (cw == vgpu.disp_w && ch == vgpu.disp_h) r = VGPU_REQ_SAME;
    else {
        vgpu.disp_w = cw; vgpu.disp_h = ch;
        VirtioDev *v = &vgpu.v;
        if ((v->status & VIRTIO_S_DRIVER_OK) && !(v->status & (VIRTIO_S_NEEDS_RST | VIRTIO_S_FAILED))) {
            vg_p32(v->devcfg, vg_u32(v->devcfg) | VGPU_EVENT_DISPLAY);
            v->cfg_gen++;                  /* the configuration changed under the driver */
            vgpu.size_events++;
            vio_irq_config(v);
            r = VGPU_REQ_SENT;
        } else r = VGPU_REQ_KEPT;
    }
    UNLOCK();
    return r;
}

/* The window's pointer, in scanout pixels: on = 1 while the host's pointer
 * is over the picture and feeds the USB tablet, 0 when it leaves (the
 * cursor goes back to where the guest put it). Any thread; takes LOCK(). */
void vgpu_host_pointer(int on, int x, int y)
{
    if (!g_vga_virtio) return;
    if (x < -VGPU_CURSOR) x = -VGPU_CURSOR;
    if (y < -VGPU_CURSOR) y = -VGPU_CURSOR;
    if (x > (int)VGPU_MAX_DIM) x = (int)VGPU_MAX_DIM;
    if (y > (int)VGPU_MAX_DIM) y = (int)VGPU_MAX_DIM;
    LOCK();
    on = on != 0;
    if (on != vgpu.hp_on || (on && (x != vgpu.hp_x || y != vgpu.hp_y))) {
        vgpu_cursor_dirty();               /* where it was drawn */
        vgpu.hp_on = on; vgpu.hp_x = x; vgpu.hp_y = y;
        vgpu_cursor_dirty();               /* where it is drawn now */
    }
    UNLOCK();
}

/* One line for the control port's stat: whose picture is on screen, and
 * what the driver has asked for. Any thread; takes LOCK(). */
void vgpu_stat(char *s, size_t n)
{
    if (!g_vga_virtio) { snprintf(s, n, "virtio-gpu: none (-vga std)"); return; }
    LOCK();
    uint32_t nres = 0;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) nres += vgpu.res[i].id != 0;
    int k = snprintf(s, n, "virtio-gpu: status %02X, ", (unsigned)vgpu.v.status);
    if (k < 0 || (size_t)k >= n) k = 0;
    if (vgpu.so_res) k += snprintf(s + k, n - (size_t)k, "scanout resource %u %ux%u at %u,%u", vgpu.so_res, vgpu.so_w, vgpu.so_h, vgpu.so_x, vgpu.so_y);
    else k += snprintf(s + k, n - (size_t)k, "no scanout (the VGA is on screen)");
    if (k > 0 && (size_t)k < n)
        snprintf(s + k, n - (size_t)k, "; display %ux%u, %u resources, %llu commands, %llu transfers, %llu flushes, %llu errors",
                 vgpu.disp_w, vgpu.disp_h, nres, (unsigned long long)vgpu.cmds, (unsigned long long)vgpu.transfers,
                 (unsigned long long)vgpu.flushes, (unsigned long long)vgpu.errors);
    if (vgpu.errors) {
        size_t l = strlen(s);
        if (l < n) snprintf(s + l, n - l, " (last: command %04X -> %04X)", vgpu.last_err_cmd, vgpu.last_err);
    }
    if (g_gpu3d) {   /* -gpu3d: whether the guest uses it */
        uint32_t nctx = 0, n3 = 0;
        for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) nctx += vgpu.ctx[i] != 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) n3 += vgpu.res[i].id && vgpu.res[i].is3d;
        size_t l = strlen(s);
        if (l < n)
            snprintf(s + l, n - l, "; 3D %s: %u contexts, %u 3D resources, %llu submits",
                     vgpu_3d_on() ? "on" : "off (no host renderer)", nctx, n3, (unsigned long long)vgpu.submits);
    }
    UNLOCK();
}

/* ---- the screen */
/* what the displays get of a side: at most DISPLAY_MAX_* (R3-8); a larger
 * scanout is shown as its top-left part */
static uint32_t vgpu_cap(uint32_t n, uint32_t max) { return n < max ? n : max; }
/* Whether the screen is this device's, and its size; caller holds LOCK().
 * It is from the moment a driver runs (DRIVER_OK) until the device is
 * reset, scanout or not, as on QEMU's virtio-vga: with no scanout (the
 * driver disabled it - Linux does on DPMS off, a blanked console, a mode
 * change in between - or unref'd its resource) the screen is black, in
 * the last scanout's size. Before, it fell back to the VGA, whose memory
 * still held whatever was drawn there before the driver came: the GRUB
 * picture, or the text screen, which then looked like a frozen guest. */
static int vgpu_shown(uint32_t *w, uint32_t *h)
{
    if (!vgpu.so_res && !(vgpu.v.status & VIRTIO_S_DRIVER_OK)) return 0;
    *w = vgpu_cap(vgpu.so_w ? vgpu.so_w : vgpu.disp_w, DISPLAY_MAX_W);
    *h = vgpu_cap(vgpu.so_h ? vgpu.so_h : vgpu.disp_h, DISPLAY_MAX_H);
    return *w && *h;
}
static int vgpu_size(int *w, int *h)   /* a window's thread: under the lock (recursive) */
{
    uint32_t sw, sh;
    LOCK();
    int on = vgpu_shown(&sw, &sh);
    if (on) { *w = (int)sw; *h = (int)sh; }
    UNLOCK();
    return on;
}
/* The scanout's pixels into out (0x00RRGGBB), cursor on top. Called from a
 * window's or the control port's thread. Under the device lock only the
 * copying is done - the rows as they are, into out itself, and the cursor
 * image - and the conversion runs after it (review D8: a 16384x16384
 * scanout is 1 GB of conversion; the vCPUs waited for all of it). */
static void vgpu_render(uint32_t *out, int w, int h)
{
    uint32_t cpx[VGPU_CURSOR * VGPU_CURSOR];
    LOCK();
    VgpuRes *r = vgpu.so_res ? vgpu_find(vgpu.so_res) : NULL;
    if (!r || (uint32_t)w != vgpu_cap(vgpu.so_w, DISPLAY_MAX_W) || (uint32_t)h != vgpu_cap(vgpu.so_h, DISPLAY_MAX_H)) {   /* no scanout: black */
        UNLOCK();
        memset(out, 0, (size_t)w * (size_t)h * 4);
        return;
    }
    for (int y = 0; y < h; y++)    /* SET_SCANOUT checked that the rectangle is inside r; w, h are within it */
        memcpy(out + (size_t)y * (size_t)w, r->px + (((uint64_t)vgpu.so_y + (uint64_t)y) * r->w + vgpu.so_x) * 4, (size_t)w * 4);
    int ri = r->ri, gi = r->gi, bi = r->bi, cur_on = vgpu.cur_on, x0 = 0, y0 = 0;
    if (cur_on) {
        int32_t cx, cy;
        vgpu_cursor_at(&cx, &cy);
        x0 = cx - vgpu.cur_hx; y0 = cy - vgpu.cur_hy;
        memcpy(cpx, vgpu.cur_px, sizeof cpx);
    }
    UNLOCK();
    for (int y = 0; y < h; y++) {  /* in place: each pixel's 4 bytes become its own word */
        uint32_t *o = out + (size_t)y * (size_t)w;
        const uint8_t *p = (const uint8_t *)o;
        if (ri == 2 && gi == 1 && bi == 0)
            for (int x = 0; x < w; x++) o[x] = rd32_p(p + 4 * x) & 0xFFFFFF;
        else
            for (int x = 0; x < w; x++) {
                uint8_t b[4];
                memcpy(b, p + 4 * x, 4);
                o[x] = (uint32_t)b[ri] << 16 | (uint32_t)b[gi] << 8 | b[bi];
            }
    }
    if (cur_on) {
        for (int j = 0; j < VGPU_CURSOR; j++) {
            int y = y0 + j;
            if (y < 0 || y >= h) continue;
            for (int i = 0; i < VGPU_CURSOR; i++) {
                int x = x0 + i;
                if (x < 0 || x >= w) continue;
                uint32_t c = cpx[j * VGPU_CURSOR + i], a = c >> 24;
                if (!a) continue;
                uint32_t d = out[(size_t)y * (size_t)w + (size_t)x], o = 0;
                for (int s = 0; s < 24; s += 8) {       /* premultiplied: src + dst * (1 - a) */
                    uint32_t v = ((c >> s) & 255) + ((d >> s) & 255) * (255 - a) / 255;
                    o |= (v > 255 ? 255 : v) << s;
                }
                out[(size_t)y * (size_t)w + (size_t)x] = o;
            }
        }
    }
}

/* ---- set-up */
static void vgpu_pci_hook(PciFn *f)
{
    pci_put16(f, 0x00, 0x1AF4);
    pci_put16(f, 0x02, 0x1050);    /* 1040h + 16, the GPU */
    f->cfg[0x08] = 1;              /* revision 1: a modern-only virtio device */
    virtio_pci_attach(&vgpu.v, f);
}

/* -vga virtio: make the std-VGA a virtio-vga. Call before pci_register()
 * creates the functions. */
void virtio_gpu_register(void)
{
    if (!g_vga_virtio) return;
    VirtioDev *v = &vgpu.v;
    v->slot = 2;
    v->virtio_id = 16;
    v->class_rev = 0x03000001u;
    v->bar = 4;
    v->nq = 2;
    v->qmax[0] = VGPU_QSIZE; v->qmax[1] = VGPU_CQSIZE;
    v->devcfg_len = 16;            /* events_read, events_clear, num_scanouts, num_capsets */
    v->dev_features = VGPU_F_EDID;
    vg_p32(v->devcfg + 8, 1);
    vgpu_refresh_3d();              /* -gpu3d on + a host backend: feature VIRGL, num_capsets */
    v->queue_notify = vgpu_notify;
    v->dev_reset = vgpu_reset;
    v->devcfg_write = vgpu_cfg_write;
    v->ctx = &vgpu;
    vgpu.disp_w = VGPU_DEF_W; vgpu.disp_h = VGPU_DEF_H;
    virtio_register(v);
    vga_pci_hook = vgpu_pci_hook;
    vga_cfg_hook = vio_cfg_written;
    display_ext.size = vgpu_size;
    display_ext.render = vgpu_render;
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ---------------------------------------------------------- virtio-gpu
 * The transport, scanout, cursor and every resource with its pixels and
 * backing list (guest addresses, re-checked against guest RAM on load). */
void snap_save_vgpu(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_vga_virtio != 0));
    if (g_vga_virtio) {
        LOCK();
        snap_put_vio(&b, &vgpu.v);
        snap_pu32(&b, vgpu.disp_w); snap_pu32(&b, vgpu.disp_h);
        snap_pu32(&b, vgpu.so_res); snap_pu32(&b, vgpu.so_x); snap_pu32(&b, vgpu.so_y); snap_pu32(&b, vgpu.so_w); snap_pu32(&b, vgpu.so_h);
        snap_pu8(&b, (uint8_t)vgpu.cur_on);
        snap_pu32(&b, VGPU_CURSOR * VGPU_CURSOR);
        for (int i = 0; i < VGPU_CURSOR * VGPU_CURSOR; i++) snap_pu32(&b, vgpu.cur_px[i]);
        snap_pu32(&b, (uint32_t)vgpu.cur_x); snap_pu32(&b, (uint32_t)vgpu.cur_y);
        snap_pu32(&b, (uint32_t)vgpu.cur_hx); snap_pu32(&b, (uint32_t)vgpu.cur_hy);
        uint32_t nres = 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) nres += vgpu.res[i].id != 0;
        snap_pu32(&b, nres);
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
            const VgpuRes *rs = &vgpu.res[i];
            if (!rs->id) continue;
            snap_pu32(&b, i); snap_pu32(&b, rs->id); snap_pu32(&b, rs->fmt); snap_pu32(&b, rs->w); snap_pu32(&b, rs->h);
            if (rs->is3d) {   /* a 2D resource the renderer holds (vgpu_3d_active allowed no other): its pixels read back */
                size_t bytes = (size_t)rs->w * rs->h * 4;
                uint8_t *at = snap_reserve(&b, bytes);   /* NULL: b dropped, as snap_put does; the caller sees it */
                if (at && (!vgpu_3d_on() || gpu3d_backend->read_rect(rs->id, 0, 0, rs->w, rs->h, at))) {
                    if (rs->px) memcpy(at, rs->px, bytes);   /* no read-back: the last flushed picture */
                    else memset(at, 0, bytes);
                }
            } else
                snap_put(&b, rs->px, (size_t)rs->w * rs->h * 4);
            snap_pu32(&b, rs->nback);
            for (uint32_t k = 0; k < rs->nback; k++) { snap_pu64(&b, rs->back[k].addr); snap_pu64(&b, rs->back[k].start); snap_pu32(&b, rs->back[k].len); }
        }
        UNLOCK();
    }
    snap_section(out, SNAP_T_VGPU, &b);
}
/* After a snapshot load with -gpu3d on: every resource (a snapshot holds 2D
 * ones only) made in the renderer again, as RESOURCE_CREATE_2D makes it with
 * 3D on, its backing handed over and its pixels uploaded from it. A failure
 * leaves that resource without a picture (the guest redraws); logged. */
static void vgpu_snap_to_renderer(void)
{
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
        VgpuRes *rs = &vgpu.res[i];
        if (!rs->id) continue;
        uint64_t est = (uint64_t)rs->w * rs->h * 4;
        if (est > VGPU_MEM3D_BUDGET - vgpu.mem3d_used ||
            gpu3d_backend->res_create(rs->id, VGPU_TARGET_2D, rs->fmt, VGPU_BIND_RENDER_TARGET, rs->w, rs->h, 1, 1, 0, 0,
                                      VGPU_FLAG_Y_0_TOP)) {
            vlog(LOG_WARN, "virtio-gpu: snapshot load: resource %u not made in the renderer\n", rs->id);
            continue;
        }
        rs->is3d = 1; rs->from2d = 1; rs->target = VGPU_TARGET_2D; rs->depth = 1; rs->array_size = 1; rs->last_level = 0;
        rs->est = est;
        vgpu.mem3d_used += est;
        if (!rs->nback) continue;
        Gpu3dIov *iov = (Gpu3dIov *)malloc((size_t)rs->nback * sizeof *iov);
        int rc = -1;
        if (iov) {
            for (uint32_t k = 0; k < rs->nback; k++) { iov[k].base = gpa_ptr(rs->back[k].addr, rs->back[k].len); iov[k].len = rs->back[k].len; }
            rc = gpu3d_backend->res_attach(rs->id, iov, rs->nback);
            free(iov);
        }
        if (!rc) rc = gpu3d_backend->transfer(0, rs->id, 1, 0, 0, 0, rs->w, rs->h, 1, 0, 0, 0, 0);
        if (rc) vlog(LOG_WARN, "virtio-gpu: snapshot load: resource %u: backing or upload failed\n", rs->id);
    }
}
int snap_load_vgpu(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_vga_virtio != 0)) return snap_fail("the snapshot was taken with -vga %s; this machine has the other", present ? "virtio" : "std");
    if (!present) return 1;
    VirtioDev *t = (VirtioDev *)malloc(sizeof *t);
    uint32_t *cur = (uint32_t *)malloc(VGPU_CURSOR * VGPU_CURSOR * 4);
    VgpuRes *res = (VgpuRes *)calloc(VGPU_MAX_RES, sizeof *res);
    int ok = t && cur && res;
    uint32_t dw = 0, dh = 0, so[5] = { 0 }, ncur = 0, cx = 0, cy = 0, hx = 0, hy = 0, nres = 0;
    uint8_t con = 0;
    uint64_t mem = 0;
    if (!ok) { snap_fail("out of memory"); goto out; }
    ok = snap_get_vio(r, t, &vgpu.v) && snap_gu32(r, &dw) && snap_gu32(r, &dh) &&
         snap_gu32(r, &so[0]) && snap_gu32(r, &so[1]) && snap_gu32(r, &so[2]) && snap_gu32(r, &so[3]) && snap_gu32(r, &so[4]) &&
         snap_gu8(r, &con) && snap_gu32(r, &ncur) && ncur == VGPU_CURSOR * VGPU_CURSOR;
    for (uint32_t i = 0; ok && i < ncur; i++) ok = snap_gu32(r, &cur[i]);
    ok = ok && snap_gu32(r, &cx) && snap_gu32(r, &cy) && snap_gu32(r, &hx) && snap_gu32(r, &hy) &&
         snap_gu32(r, &nres) && nres <= VGPU_MAX_RES && dw && dw <= VGPU_MAX_DIM && dh && dh <= VGPU_MAX_DIM;
    for (uint32_t k = 0; ok && k < nres; k++) {
        uint32_t slot, id, fmt, w, h, nb;
        ok = snap_gu32(r, &slot) && slot < VGPU_MAX_RES && !res[slot].id && snap_gu32(r, &id) && id &&
             snap_gu32(r, &fmt) && snap_gu32(r, &w) && snap_gu32(r, &h) && w && h && w <= VGPU_MAX_DIM && h <= VGPU_MAX_DIM;
        if (!ok) break;
        for (uint32_t j = 0; j < VGPU_MAX_RES && ok; j++) ok = res[j].id != id;   /* ids unique */
        VgpuRes *rs = &res[slot];
        uint64_t bytes = (uint64_t)w * h * 4;
        ok = ok && vgpu_format(fmt, rs) && bytes <= VGPU_MEM_BUDGET - mem && bytes <= r->n - r->i;
        if (!ok) break;
        rs->id = id; rs->fmt = fmt; rs->w = w; rs->h = h;
        if (apply) {
            rs->px = (uint8_t *)malloc((size_t)bytes);
            if (!rs->px) { ok = snap_fail("out of memory"); break; }
            memcpy(rs->px, r->p + r->i, (size_t)bytes);
        }
        r->i += (size_t)bytes;
        mem += bytes;
        ok = snap_gu32(r, &nb) && nb <= VGPU_MAX_ENTRIES && (uint64_t)nb * sizeof(VgpuSeg) <= VGPU_MEM_BUDGET - mem;
        if (!ok) break;
        if (nb && apply) {
            rs->back = (VgpuSeg *)malloc(nb * sizeof(VgpuSeg));
            if (!rs->back) { ok = snap_fail("out of memory"); break; }
        }
        uint64_t total = 0;
        for (uint32_t s = 0; ok && s < nb; s++) {
            VgpuSeg sg;
            ok = snap_gu64(r, &sg.addr) && snap_gu64(r, &sg.start) && snap_gu32(r, &sg.len) &&
                 sg.start == total && gpa_ptr(sg.addr, sg.len) != NULL;
            total += sg.len;
            if (ok && rs->back) rs->back[s] = sg;
        }
        if (!ok) break;
        rs->nback = nb; rs->back_len = total;
        mem += (uint64_t)nb * sizeof(VgpuSeg);
    }
    if (ok && so[0]) {   /* the scanout lies inside its resource, as vgpu_cmd_scanout() requires */
        const VgpuRes *sr = NULL;
        for (uint32_t j = 0; j < VGPU_MAX_RES; j++) if (res[j].id == so[0]) sr = &res[j];
        ok = sr && so[3] && so[4] && (uint64_t)so[1] + so[3] <= sr->w && (uint64_t)so[2] + so[4] <= sr->h;
    }
    /* the cursor within what vgpu_cursor_cmd() allows */
    ok = ok && (int32_t)cx >= -VGPU_CURSOR && (int32_t)cx <= (int32_t)VGPU_MAX_DIM &&
         (int32_t)cy >= -VGPU_CURSOR && (int32_t)cy <= (int32_t)VGPU_MAX_DIM && hx < VGPU_CURSOR && hy < VGPU_CURSOR;
    if (ok && apply) {
        LOCK();
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) vgpu_free(&vgpu.res[i]);
        for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) {   /* a snapshot never holds 3D (vgpu_3d_active) */
            if (vgpu.ctx[i] && vgpu_3d_on()) gpu3d_backend->ctx_destroy(vgpu.ctx[i]);
            vgpu.ctx[i] = 0;
        }
        vgpu.mem3d_used = 0;
        snap_vio_apply(&vgpu.v, t);
        memcpy(vgpu.res, res, VGPU_MAX_RES * sizeof *res);
        memset(res, 0, VGPU_MAX_RES * sizeof *res);   /* now vgpu's */
        vgpu.mem_used = mem;
        if (vgpu_3d_on()) vgpu_snap_to_renderer();   /* -gpu3d on: the 2D resources the renderer's again */
        vgpu.disp_w = dw; vgpu.disp_h = dh;
        vgpu.so_res = so[0]; vgpu.so_x = so[1]; vgpu.so_y = so[2]; vgpu.so_w = so[3]; vgpu.so_h = so[4];
        vgpu.cur_on = con; memcpy(vgpu.cur_px, cur, sizeof vgpu.cur_px);
        vgpu.cur_x = (int32_t)cx; vgpu.cur_y = (int32_t)cy; vgpu.cur_hx = (int32_t)hx; vgpu.cur_hy = (int32_t)hy;
        display_mark_dirty(0, 0, (int)vgpu.disp_w, (int)vgpu.disp_h);
        vgpu.more = 3;   /* commands the saved machine may have left waiting: vgpu_poll() looks */
        UNLOCK();
    }
out:
    if (res) for (uint32_t i = 0; i < VGPU_MAX_RES; i++) { free(res[i].px); free(res[i].back); }
    free(res); free(cur); free(t);
    return ok;
}
