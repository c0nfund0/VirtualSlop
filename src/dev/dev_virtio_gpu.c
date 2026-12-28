/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_gpu.c - see dev_virtio_gpu.h. */
#include "dev/dev_virtio_gpu.h"
#include "core/guest_mem.h"
#include "dev/dev_pci.h"
#include "dev/dev_vga.h"
#include "dev/dev_display.h"
#include "dev/vgpu_replay.h"

#define VGPU_MAX_ENTRIES  16384u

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
    VGPU_CMD_GET_EDID = 0x010A, VGPU_CMD_RESOURCE_ASSIGN_UUID, VGPU_CMD_RESOURCE_CREATE_BLOB, VGPU_CMD_SET_SCANOUT_BLOB,
    VGPU_CMD_CTX_CREATE = 0x0200, VGPU_CMD_CTX_DESTROY, VGPU_CMD_CTX_ATTACH_RESOURCE,
    VGPU_CMD_CTX_DETACH_RESOURCE, VGPU_CMD_RESOURCE_CREATE_3D, VGPU_CMD_TRANSFER_TO_HOST_3D,
    VGPU_CMD_TRANSFER_FROM_HOST_3D, VGPU_CMD_SUBMIT_3D, VGPU_CMD_RESOURCE_MAP_BLOB, VGPU_CMD_RESOURCE_UNMAP_BLOB,
    VGPU_CMD_UPDATE_CURSOR = 0x0300, VGPU_CMD_MOVE_CURSOR,
    VGPU_RESP_OK_NODATA = 0x1100, VGPU_RESP_OK_DISPLAY_INFO, VGPU_RESP_OK_CAPSET_INFO,
    VGPU_RESP_OK_CAPSET, VGPU_RESP_OK_EDID = 0x1104, VGPU_RESP_OK_RESOURCE_UUID, VGPU_RESP_OK_MAP_INFO,
    VGPU_RESP_ERR_UNSPEC = 0x1200, VGPU_RESP_ERR_OUT_OF_MEMORY, VGPU_RESP_ERR_INVALID_SCANOUT_ID,
    VGPU_RESP_ERR_INVALID_RESOURCE_ID, VGPU_RESP_ERR_INVALID_CONTEXT_ID, VGPU_RESP_ERR_INVALID_PARAMETER,
};
#define VGPU_FLAG_FENCE 1u
#define VGPU_FLAG_RING_IDX 2u      /* VIRTIO_GPU_FLAG_INFO_RING_IDX: ring_idx (byte 20) is meant */
enum { VGPU_HELD_JOB, VGPU_HELD_CFENCE, VGPU_HELD_DONE };
enum { VGPU_BLOB_GUEST = 1, VGPU_BLOB_HOST3D, VGPU_BLOB_HOST3D_GUEST };
#define VGPU_BLOB_MAPPABLE 1u      /* VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE */
#define VGPU_HDR        24u        /* struct virtio_gpu_ctrl_hdr */
#define VGPU_F_EDID     (1ull << 1)   /* VIRTIO_GPU_F_EDID */

#ifndef VGPU_DEFAULT

#endif
int g_vga_virtio = VGPU_DEFAULT;   /* -vga virtio */
int g_gpu3d = 0;                  /* -gpu3d on (1) / venus (2) */
uint64_t g_gpu3d_hostmem = VGPU_HOSTMEM_DEF;
Gpu3dBackend *gpu3d_backend = NULL;  /* the platform's host 3D backend (host/host_gpu3d.h) */
void (*gpu3d_notify)(void);
volatile uint64_t gpu3d_ran_at;           /* the platform's: queued 3D work has run (host/host_gpu3d.h) */
struct vgpu_state vgpu;

static uint32_t vg_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t vg_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ---- VSLOP_DEBUG=vgpu (dev_virtio_gpu.h): a line per command */
#define VGPU_TRACE_MAX 2000000u
static int vgpu_trace_on(void)
{
    static int seen, on;
    static uint32_t lines;
    if (!debug_on("vgpu", &seen, &on)) return 0;
    if (lines == VGPU_TRACE_MAX) return 0;
    if (++lines == VGPU_TRACE_MAX) { fprintf(stderr, "vgpu: %u lines; no more of them this run\n", lines); return 0; }
    return 1;
}
static const char *vgpu_cmd_name(uint32_t t)
{
    static const char *const c1[] = { "GET_DISPLAY_INFO", "RESOURCE_CREATE_2D", "RESOURCE_UNREF", "SET_SCANOUT",
        "RESOURCE_FLUSH", "TRANSFER_TO_HOST_2D", "RESOURCE_ATTACH_BACKING", "RESOURCE_DETACH_BACKING",
        "GET_CAPSET_INFO", "GET_CAPSET", "GET_EDID", "RESOURCE_ASSIGN_UUID", "RESOURCE_CREATE_BLOB", "SET_SCANOUT_BLOB" };
    static const char *const c2[] = { "CTX_CREATE", "CTX_DESTROY", "CTX_ATTACH_RESOURCE", "CTX_DETACH_RESOURCE",
        "RESOURCE_CREATE_3D", "TRANSFER_TO_HOST_3D", "TRANSFER_FROM_HOST_3D", "SUBMIT_3D", "RESOURCE_MAP_BLOB",
        "RESOURCE_UNMAP_BLOB" };
    static const char *const r[] = { "OK_NODATA", "OK_DISPLAY_INFO", "OK_CAPSET_INFO", "OK_CAPSET", "OK_EDID",
        "OK_RESOURCE_UUID", "OK_MAP_INFO" };
    static const char *const e[] = { "ERR_UNSPEC", "ERR_OUT_OF_MEMORY", "ERR_INVALID_SCANOUT_ID",
        "ERR_INVALID_RESOURCE_ID", "ERR_INVALID_CONTEXT_ID", "ERR_INVALID_PARAMETER" };
    if (t >= 0x100 && t - 0x100 < sizeof c1 / sizeof c1[0]) return c1[t - 0x100];
    if (t >= 0x200 && t - 0x200 < sizeof c2 / sizeof c2[0]) return c2[t - 0x200];
    if (t == 0x300) return "UPDATE_CURSOR";
    if (t == 0x301) return "MOVE_CURSOR";
    if (t >= 0x1100 && t - 0x1100 < sizeof r / sizeof r[0]) return r[t - 0x1100];
    if (t >= 0x1200 && t - 0x1200 < sizeof e / sizeof e[0]) return e[t - 0x1200];
    return "?";
}
/* One control command (q: its first got bytes, zeros past them) and its answer. */
static void vgpu_trace_cmd(const uint8_t *q, uint64_t got, uint32_t st, int held)
{
    uint32_t t = vg_u32(q), a = vg_u32(q + 24), b = vg_u32(q + 28), c = vg_u32(q + 32), d = vg_u32(q + 36);
    char x[160];
    x[0] = 0;
    switch (t) {
    case 0x101: snprintf(x, sizeof x, " res %u format %u %ux%u", a, b, c, d); break;
    case 0x102: case 0x107: snprintf(x, sizeof x, " res %u", a); break;
    case 0x103: snprintf(x, sizeof x, " scanout %u res %u rect %u,%u %ux%u", vg_u32(q + 40), vg_u32(q + 44), a, b, c, d); break;
    case 0x104: snprintf(x, sizeof x, " res %u rect %u,%u %ux%u", vg_u32(q + 40), a, b, c, d); break;
    case 0x105: snprintf(x, sizeof x, " res %u rect %u,%u %ux%u offset %llu", vg_u32(q + 48), a, b, c, d,
                         (unsigned long long)vg_u64(q + 40)); break;
    case 0x106: snprintf(x, sizeof x, " res %u entries %u", a, b); break;
    case 0x108: case 0x10A: snprintf(x, sizeof x, " index %u", a); break;
    case 0x109: snprintf(x, sizeof x, " capset %u version %u", a, b); break;
    case 0x202: case 0x203: snprintf(x, sizeof x, " res %u", a); break;
    case 0x204: snprintf(x, sizeof x, " res %u target %u format %u bind 0x%X %ux%u", a, b, c, d, vg_u32(q + 40),
                         vg_u32(q + 44)); break;
    case 0x205: case 0x206: snprintf(x, sizeof x, " res %u level %u box %u,%u,%u %ux%ux%u offset %llu", vg_u32(q + 56),
                                     vg_u32(q + 60), a, b, c, d, vg_u32(q + 40), vg_u32(q + 44),
                                     (unsigned long long)vg_u64(q + 48)); break;
    case 0x207: snprintf(x, sizeof x, " %u bytes", a); break;
    case 0x10C: snprintf(x, sizeof x, " res %u mem %u flags 0x%X entries %u id %llu size %llu", a, b, c, d,
                         (unsigned long long)vg_u64(q + 40), (unsigned long long)vg_u64(q + 48)); break;
    case 0x10D: snprintf(x, sizeof x, " scanout %u res %u %ux%u format %u", vg_u32(q + 40), vg_u32(q + 44),
                         vg_u32(q + 48), vg_u32(q + 52), vg_u32(q + 56)); break;
    case 0x208: snprintf(x, sizeof x, " res %u offset 0x%llX", a, (unsigned long long)vg_u64(q + 32)); break;
    case 0x209: snprintf(x, sizeof x, " res %u", a); break;
    default: break;
    }
    char f[40];
    f[0] = 0;
    if (got >= VGPU_HDR && (vg_u32(q + 4) & VGPU_FLAG_FENCE)) snprintf(f, sizeof f, " fence %llu", (unsigned long long)vg_u64(q + 8));
    fprintf(stderr, "vgpu: %s%s%s ctx %u -> %s%s\n", got >= VGPU_HDR ? vgpu_cmd_name(t) : "(short)", x, f,
            vg_u32(q + 16), vgpu_cmd_name(st), held ? " (held until the renderer has run what came before)" : "");
}
static void vg_p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* 3D offered: the option is on and a host backend registered with capsets. */
static int vgpu_3d_on(void)
{
    return g_gpu3d && gpu3d_backend && gpu3d_backend->capset_count && gpu3d_backend->capset_count() > 0;
}
/* Blobs and context types offered: -gpu3d venus, its region, and a
 * backend that has them (dev_virtio_gpu.h). */
static int vgpu_blob_on(void)
{
    return g_gpu3d == 2 && vgpu.v.shm_size && vgpu_3d_on() && gpu3d_backend->blob_create && gpu3d_backend->blob_map &&
           gpu3d_backend->blob_unmap && gpu3d_backend->ctx_fence && gpu3d_backend->ctx_fence_done;
}
/* Feature bits VIRGL (and with -gpu3d venus RESOURCE_BLOB, CONTEXT_INIT) +
 * num_capsets in the device config (register-time; tests call it again
 * after setting gpu3d_backend). */
void vgpu_refresh_3d(void)
{
    VirtioDev *v = &vgpu.v;
    v->dev_features &= ~(uint64_t)(VGPU_F_VIRGL | VGPU_F_RESOURCE_BLOB | VGPU_F_CONTEXT_INIT);
    vg_p32(v->devcfg + 12, 0);
    if (vgpu_3d_on()) {
        v->dev_features |= VGPU_F_VIRGL;
        vg_p32(v->devcfg + 12, gpu3d_backend->capset_count());
    }
    if (vgpu_blob_on()) v->dev_features |= VGPU_F_RESOURCE_BLOB | VGPU_F_CONTEXT_INIT;
}
static void vgpu_blob_release(VgpuRes *r);
int vgpu_3d_active(void)
{
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) if (vgpu.ctx[i]) return 1;
    /* a 2D resource the renderer holds (-gpu3d on) is no 3D state: its
     * pixels go into the snapshot (snap_save_vgpu reads them back) */
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id && vgpu.res[i].is3d && !vgpu.res[i].from2d) return 1;
    return 0;
}
static int vgpu_find_ctx(uint32_t id)
{
    if (!id) return 0;
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) if (vgpu.ctx[i] == id) return 1;
    return 0;
}
static uint32_t vgpu_ctx_slot(uint32_t id)   /* a context vgpu_find_ctx() found */
{
    uint32_t i;
    for (i = 0; i < VGPU_MAX_CTX - 1 && vgpu.ctx[i] != id; i++) {}
    return i;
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
/* A new resource's id: not in use, nor held by a blob mapping the
 * hypervisor would not remove (vgpu_map_drop(): the renderer still has
 * that resource; the id is free again after a device reset). */
static int vgpu_id_taken(uint32_t id)
{
    if (vgpu_find(id)) return 1;
    for (uint32_t k = 0; k < HV_MAP_BLOBS && vgpu.map_n; k++) if (vgpu.map[k].res_id == id) return 1;
    return 0;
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
    for (uint32_t k = 0; k < vgpu.pf_n; k++) if (vgpu.pf[k].res_id == r->id) vgpu.pf[k].res_id = 0;   /* a read-back of it: not shown */
    if (vgpu.so_next.res == r->id) vgpu.so_next.res = 0;   /* a held switch to it: gone with it */
    if (r->is3d) {   /* every context's record forgets it (vgpu_replay.h), and its attachments */
        uint32_t slot = (uint32_t)(r - vgpu.res);
        for (uint32_t s = 0; s < VGPU_MAX_CTX; s++) {
            if (!vgpu.ctx[s]) continue;
            vgpu.ctx_att[s][slot / 8] &= (uint8_t)~(1u << (slot % 8));
            vrp_res_gone(vgpu.rp[s], r->id);
        }
    }
    vgpu_detach(r);
    if (r->blob) vgpu_blob_release(r);   /* out of the guest's region, then the host mapping */
    if (r->is3d && !r->stuck && gpu3d_backend && gpu3d_backend->res_unref) gpu3d_backend->res_unref(r->id);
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
/* A 3D resource refused: the guest's GL goes on and uses it, and the
 * renderer then ends that program's context ("Illegal resource": a frozen
 * desktop, seen 2026-12-26). The first refusals of each run say why. */
static uint32_t vgpu_refuse3d(const char *why, uint32_t id, uint32_t w, uint32_t h, uint64_t bytes)
{
    static unsigned said;
    if (said < 8) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) n += vgpu.res[i].id != 0;
        fprintf(stderr, "vslop: virtio-gpu: 3D resource %u (%ux%u, %llu KB) refused: %s "
                "(%u of %u resources, %llu of %llu MB)%s\n", id, w, h, (unsigned long long)(bytes >> 10), why,
                n, VGPU_MAX_RES, (unsigned long long)(vgpu.mem3d_used >> 20), (unsigned long long)(VGPU_MEM3D_BUDGET >> 20),
                ++said == 8 ? "; no more of these" : "");
    }
    return VGPU_RESP_ERR_OUT_OF_MEMORY;
}
static uint32_t vgpu_cmd_create(const uint8_t *q)
{
    uint32_t id = vg_u32(q + 24), fmt = vg_u32(q + 28), w = vg_u32(q + 32), h = vg_u32(q + 36);
    if (!id || vgpu_id_taken(id)) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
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

/* n backing entries (struct virtio_gpu_mem_entry: addr, length, padding)
 * at offset off of the request, read once and checked: each nonempty one
 * inside guest RAM. *out (malloc'd) holds the nonempty ones in order,
 * *k of them, *total bytes. VGPU_RESP_OK_NODATA or the error answer. */
static uint32_t vgpu_read_entries(VirtioDev *v, uint64_t off, uint32_t n, uint64_t qlen,
                                  VgpuSeg **out, uint32_t *nk, uint64_t *ntotal)
{
    if (!n || n > VGPU_MAX_ENTRIES) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (qlen < off + 16ull * n) return VGPU_RESP_ERR_UNSPEC;
    uint64_t bytes = (uint64_t)n * sizeof(VgpuSeg);
    if (bytes > VGPU_MEM_BUDGET - vgpu.mem_used) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    VgpuSeg *b = (VgpuSeg *)malloc((size_t)bytes);
    uint8_t *raw = (uint8_t *)malloc(16u * n);
    if (!b || !raw) { free(b); free(raw); return VGPU_RESP_ERR_OUT_OF_MEMORY; }
    if (vio_read(v, &vgpu.chain, off, raw, 16ull * n) != 16ull * n) { free(b); free(raw); return VGPU_RESP_ERR_UNSPEC; }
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
    *out = b; *nk = k; *ntotal = total;
    return VGPU_RESP_OK_NODATA;
}
/* The checked backing as host pointers for the renderer (dev_virtio_gpu.h
 * "3D backing"); NULL when out of memory. */
static Gpu3dIov *vgpu_iov(const VgpuSeg *b, uint32_t k)
{
    Gpu3dIov *iov = (Gpu3dIov *)malloc((size_t)k * sizeof *iov);
    if (iov) for (uint32_t i = 0; i < k; i++) { iov[i].base = gpa_ptr(b[i].addr, b[i].len); iov[i].len = b[i].len; }
    return iov;
}
static uint32_t vgpu_cmd_attach(VirtioDev *v, const uint8_t *q, uint64_t qlen)
{
    VgpuRes *r = vgpu_find(vg_u32(q + 24));
    uint32_t n = vg_u32(q + 28);
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (r->back || r->blob) return VGPU_RESP_ERR_UNSPEC;  /* attached already; a blob's is set at its create */
    VgpuSeg *b = NULL;
    uint32_t k = 0;
    uint64_t total = 0, st = vgpu_read_entries(v, 32, n, qlen, &b, &k, &total);
    if (st != VGPU_RESP_OK_NODATA) return (uint32_t)st;
    if (r->is3d) {   /* the renderer reads/writes it in place (host/host_gpu3d.h) */
        Gpu3dIov *iov = vgpu_3d_on() ? vgpu_iov(b, k) : NULL;
        int rc = -1;
        if (iov) {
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
    if (r->blob) return VGPU_RESP_ERR_INVALID_PARAMETER;   /* a blob's pixels are its memory (SET_SCANOUT_BLOB) */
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
        vgpu.so_next.res = 0;
        vgpu.so_res = 0;
        display_mark_dirty(0, 0, (int)(vgpu.so_w ? vgpu.so_w : vgpu.disp_w), (int)(vgpu.so_h ? vgpu.so_h : vgpu.disp_h));
        return VGPU_RESP_OK_NODATA;
    }
    VgpuRes *r = vgpu_find(id);
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (r->blob) return VGPU_RESP_ERR_INVALID_PARAMETER;   /* SET_SCANOUT_BLOB's */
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
    if (r->is3d && gpu3d_backend && gpu3d_backend->read_rect_async && id != vgpu.so_res) {
        /* shown once its pixels are here: its first read-back (vgpu_pf_done()) */
        vgpu.so_next.res = id; vgpu.so_next.x = vg_u32(rc); vgpu.so_next.y = vg_u32(rc + 4);
        vgpu.so_next.w = w; vgpu.so_next.h = h; vgpu.so_next.t = host_ns();
        vgpu.so_held++;
        return VGPU_RESP_OK_NODATA;
    }
    vgpu.so_next.res = 0;
    vgpu.so_res = id; vgpu.so_x = vg_u32(rc); vgpu.so_y = vg_u32(rc + 4); vgpu.so_w = w; vgpu.so_h = h;
    display_mark_dirty(0, 0, (int)w, (int)h);
    return VGPU_RESP_OK_NODATA;
}
/* The held SET_SCANOUT takes effect: the window shows that resource. */
static void vgpu_so_apply(void)
{
    if (!vgpu.so_next.res) return;
    vgpu.so_res = vgpu.so_next.res; vgpu.so_x = vgpu.so_next.x; vgpu.so_y = vgpu.so_next.y;
    vgpu.so_w = vgpu.so_next.w; vgpu.so_h = vgpu.so_next.h;
    vgpu.so_next.res = 0;
    display_mark_dirty(0, 0, (int)vgpu.so_w, (int)vgpu.so_h);
}

/* Pixels read back from a 3D resource into its staging buffer, and the
 * on-screen part of the rectangle marked for the window. */
static void vgpu_flush_show(VgpuRes *r, uint64_t x, uint64_t y, uint64_t w, uint64_t h, const uint8_t *tmp)
{
    if (tmp)
        for (uint64_t j = 0; j < h; j++)
            memcpy(r->px + ((y + j) * r->w + x) * 4, tmp + (size_t)j * w * 4, (size_t)w * 4);
    if (r->id == vgpu.so_res) {   /* the part of it on screen, in screen coordinates */
        int64_t x0 = (int64_t)x, y0 = (int64_t)y, x1 = x0 + (int64_t)w, y1 = y0 + (int64_t)h;
        int64_t sx0 = vgpu.so_x, sy0 = vgpu.so_y, sx1 = sx0 + vgpu.so_w, sy1 = sy0 + vgpu.so_h;
        if (x0 < sx0) x0 = sx0;
        if (y0 < sy0) y0 = sy0;
        if (x1 > sx1) x1 = sx1;
        if (y1 > sy1) y1 = sy1;
        if (x1 > x0 && y1 > y0) display_mark_dirty((int)(x0 - sx0), (int)(y0 - sy0), (int)(x1 - x0), (int)(y1 - y0));
    }
}
/* The queued read-backs that have run (all: wait for them), in order. */
static void vgpu_pf_done(uint32_t ran, int all)
{
    uint32_t k = 0;
    for (; k < vgpu.pf_n; k++) {
        if (!all && (int32_t)(ran - vgpu.pf[k].job) < 0) break;
        VgpuRes *r = vgpu.pf[k].res_id ? vgpu_find(vgpu.pf[k].res_id) : NULL;
        if (r && r->px && vgpu.pf[k].x + vgpu.pf[k].w <= r->w && vgpu.pf[k].y + vgpu.pf[k].h <= r->h) {
            if (vgpu.so_next.res == r->id) {   /* its pixels first, then the window switches to it */
                vgpu_flush_show(r, vgpu.pf[k].x, vgpu.pf[k].y, vgpu.pf[k].w, vgpu.pf[k].h, vgpu.pf[k].buf);
                vgpu_so_apply();
            } else {
                vgpu_flush_show(r, vgpu.pf[k].x, vgpu.pf[k].y, vgpu.pf[k].w, vgpu.pf[k].h, vgpu.pf[k].buf);
            }
        }
        uint64_t d = host_ns() - vgpu.pf[k].t;
        vgpu.fl_n++; vgpu.fl_ns += d;
        if (d > vgpu.fl_max) vgpu.fl_max = d;
        free(vgpu.pf[k].buf);
    }
    for (uint32_t i = k; i < vgpu.pf_n; i++) vgpu.pf[i - k] = vgpu.pf[i];
    vgpu.pf_n -= k;
}

static uint32_t vgpu_blob_flush(VgpuRes *r, const uint8_t *rc);
static uint32_t vgpu_cmd_flush(const uint8_t *q)
{
    const uint8_t *rc = q + 24;
    VgpuRes *r = vgpu_find(vg_u32(q + 40));
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!vgpu_rect_ok(rc, r->w, r->h)) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (r->blob) return vgpu_blob_flush(r, rc);
    if (r->is3d) {   /* read the rectangle back from the renderer into the staging pixels */
        if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
        uint64_t x = vg_u32(rc), y = vg_u32(rc + 4), w = vg_u32(rc + 8), h = vg_u32(rc + 12);
        if (w * h * 4 > VGPU_FLUSH3D_MAX) return VGPU_RESP_ERR_UNSPEC;
        if (!r->px) return VGPU_RESP_ERR_UNSPEC;    /* not the scanout: no staging buffer */
        uint8_t *tmp = (uint8_t *)malloc((size_t)w * h * 4);
        if (!tmp) return VGPU_RESP_ERR_OUT_OF_MEMORY;
        if (gpu3d_backend->read_rect_async && gpu3d_backend->done && gpu3d_backend->wait) {
            /* queued: shown when it has run (vgpu_poll()); the guest goes on */
            if (vgpu.pf_n == sizeof vgpu.pf / sizeof vgpu.pf[0]) {   /* the host GPU is behind: wait for the oldest */
                gpu3d_backend->wait(vgpu.pf[0].job);
                uint32_t failed = 0;
                vgpu_pf_done(gpu3d_backend->done(&failed), 0);
            }
            uint32_t job = gpu3d_backend->read_rect_async(r->id, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, tmp);
            if (!job) { free(tmp); return VGPU_RESP_ERR_UNSPEC; }
            vgpu.pf[vgpu.pf_n].job = job; vgpu.pf[vgpu.pf_n].res_id = r->id;
            vgpu.pf[vgpu.pf_n].x = (uint32_t)x; vgpu.pf[vgpu.pf_n].y = (uint32_t)y;
            vgpu.pf[vgpu.pf_n].w = (uint32_t)w; vgpu.pf[vgpu.pf_n].h = (uint32_t)h;
            vgpu.pf[vgpu.pf_n].buf = tmp;
            vgpu.pf[vgpu.pf_n].t = host_ns();
            vgpu.pf_n++;
            vgpu.async_last = job;   /* a fence after it waits for it too */
            vgpu.work += w * h * 4;
            vgpu.flushes++;
            return VGPU_RESP_OK_NODATA;
        }
        if (gpu3d_backend->read_rect(r->id, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, tmp)) {
            free(tmp);
            return VGPU_RESP_ERR_UNSPEC;
        }
        vgpu_flush_show(r, x, y, w, h, tmp);
        free(tmp);
        vgpu.work += w * h * 4;
        vgpu.flushes++;
        return VGPU_RESP_OK_NODATA;
    }
    vgpu.flushes++;
    vgpu_flush_show(r, vg_u32(rc), vg_u32(rc + 4), vg_u32(rc + 8), vg_u32(rc + 12), NULL);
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

#define VGPU_CAPSET_VIRGL2 2u
/* A capset id the backend lists (GET_CAPSET_INFO's). */
static int vgpu_capset_offered(uint32_t id)
{
    uint32_t n = gpu3d_backend->capset_count();
    for (uint32_t i = 0; i < n && i < 16; i++) {
        uint32_t cid = 0, ver = 0, sz = 0;
        gpu3d_backend->capset_info(i, &cid, &ver, &sz);
        if (cid && cid == id) return 1;
    }
    return 0;
}
static uint32_t vgpu_cmd_ctx_create(VirtioDev *v, const uint8_t *q)
{
    if (!vgpu_3d_on()) return VGPU_RESP_ERR_UNSPEC;
    uint32_t id = vg_u32(q + 16), nlen = vg_u32(q + 24), ci = vg_u32(q + 28);
    if (!id) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (vgpu_find_ctx(id)) return VGPU_RESP_ERR_INVALID_CONTEXT_ID;
    if (nlen > 64) return VGPU_RESP_ERR_INVALID_PARAMETER;
    /* context_init: a capset id in the low byte, only once CONTEXT_INIT is
     * negotiated, and only one the backend listed; the other bits reserved */
    if (ci && (ci > 0xFFu || !(v->drv_features & VGPU_F_CONTEXT_INIT) || !vgpu_blob_on() || !vgpu_capset_offered(ci)))
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    uint8_t raw[64];                     /* the debug name is past q's 64 bytes: read it from the chain */
    if (vio_read(v, &vgpu.chain, 32, raw, sizeof raw) != sizeof raw) return VGPU_RESP_ERR_UNSPEC;
    char name[65];                       /* bounded, NUL-terminated, host memory */
    memcpy(name, raw, 64); name[64] = 0;
    uint32_t s;
    for (s = 0; s < VGPU_MAX_CTX && vgpu.ctx[s]; s++) ;
    if (s == VGPU_MAX_CTX) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    if (gpu3d_backend->ctx_create(id, name, ci)) return VGPU_RESP_ERR_UNSPEC;
    vgpu.ctx[s] = id;
    vgpu.ctx_capset[s] = (uint8_t)ci;
    memcpy(vgpu.ctx_name[s], name, sizeof name);
    memset(vgpu.ctx_att[s], 0, sizeof vgpu.ctx_att[s]);
    vrp_free(vgpu.rp[s]);
    vgpu.rp[s] = vrp_new();              /* NULL (out of memory): a snapshot is refused */
    if (ci > VGPU_CAPSET_VIRGL2) vrp_broken(vgpu.rp[s], "it is not an OpenGL (virgl) context");
    return VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_cmd_ctx_destroy(const uint8_t *q)
{
    uint32_t id = vg_u32(q + 16);
    for (uint32_t s = 0; s < VGPU_MAX_CTX; s++)
        if (vgpu.ctx[s] == id) {
            if (vgpu_3d_on()) gpu3d_backend->ctx_destroy(id);
            vgpu.ctx[s] = 0;
            vgpu.ctx_capset[s] = 0;
            vrp_free(vgpu.rp[s]);
            vgpu.rp[s] = NULL;
            for (uint32_t k = 0; k < vgpu.held_n; k++) {   /* its fences will never retire now: answered */
                uint32_t i = (vgpu.held_at + k) % VGPU_QSIZE;
                if (vgpu.held[i].kind == VGPU_HELD_CFENCE && vgpu.held[i].ctx == id) vgpu.held[i].kind = VGPU_HELD_DONE;
            }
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
    if (rc) return VGPU_RESP_ERR_UNSPEC;
    uint32_t s = vgpu_ctx_slot(ctx), slot = (uint32_t)(r - vgpu.res);
    if (attach) vgpu.ctx_att[s][slot / 8] |= (uint8_t)(1u << (slot % 8));
    else {           /* the context's kept state forgets it, as vrend's lookups do */
        vgpu.ctx_att[s][slot / 8] &= (uint8_t)~(1u << (slot % 8));
        vrp_res_gone(vgpu.rp[s], id);
    }
    return VGPU_RESP_OK_NODATA;
}

static uint32_t vgpu_create3d(uint32_t id, uint32_t target, uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h,
                              uint32_t depth, uint32_t arr, uint32_t last, uint32_t ns, uint32_t fl)
{
    if (!id || vgpu_id_taken(id)) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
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
    if (bytes > VGPU_MEM3D_BUDGET - vgpu.mem3d_used)
        return vgpu_refuse3d("its 3D memory budget is used up", id, w, h, bytes);
    VgpuRes *r = NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES && !r; i++) if (!vgpu.res[i].id) r = &vgpu.res[i];
    if (!r) return vgpu_refuse3d("all its resource slots are in use", id, w, h, bytes);
    if (gpu3d_backend->res_create(id, target, fmt, bind, w, h, depth, arr, last, ns, fl))
        return vgpu_refuse3d("the host's renderer refused it", id, w, h, bytes);
    memset(r, 0, sizeof *r);
    r->id = id; r->is3d = 1; r->w = w; r->h = h; r->depth = depth; r->array_size = arr; r->last_level = last;
    r->target = target; r->fmt3d = fmt; r->bind = bind; r->flags = fl; r->samples = ns;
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
    if ((vg_u32(q + 4) & VGPU_FLAG_FENCE) && gpu3d_backend->transfer_async && gpu3d_backend->done && gpu3d_backend->wait) {
        /* queued: the guest leaves the backing alone until the fence,
         * whose answer waits for this job (vgpu_ctrl()) */
        uint32_t job = gpu3d_backend->transfer_async(ctx, id, to_host, (uint32_t)x, (uint32_t)y, (uint32_t)z,
                                                     (uint32_t)w, (uint32_t)h, (uint32_t)d, level, off, stride, lstride);
        if (job) {
            vgpu.async_last = job;
            vgpu.work += est < left ? est : left;
            vgpu.transfers++;
            vgpu.xfer_async++;
            return VGPU_RESP_OK_NODATA;
        }   /* not queued: done now */
    }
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
    /* what lasts of it, for a snapshot (dev/vgpu_replay.h); buf is malloc'd, so word-aligned */
    VgpuRp *rp = vgpu.rp[vgpu_ctx_slot(ctx)];
    if (gpu3d_backend->submit_async && gpu3d_backend->done && gpu3d_backend->wait) {
        /* queued: back to the guest now; a refusal found later breaks the
         * record then (vgpu_async_check()) */
        vrp_record(rp, (const uint32_t *)(const void *)buf, size / 4);
        uint32_t job = gpu3d_backend->submit_async(ctx, buf, size);   /* buf is the backend's now */
        vgpu.submits++;
        vgpu.work += size;
        if (!job) { vrp_broken(rp, "the renderer could not queue a command of it"); return VGPU_RESP_ERR_UNSPEC; }
        vgpu.async_last = job;
        return VGPU_RESP_OK_NODATA;
    }
    int rc = gpu3d_backend->submit(ctx, buf, size);
    if (!rc) vrp_record(rp, (const uint32_t *)(const void *)buf, size / 4);
    else vrp_broken(rp, "the renderer refused a command of it");
    free(buf);
    vgpu.submits++;
    vgpu.work += size;
    return rc ? VGPU_RESP_ERR_UNSPEC : VGPU_RESP_OK_NODATA;
}

/* ---- Blobs and the host-visible region (-gpu3d venus; dev_virtio_gpu.h).
 * The guest picks where in the region a blob goes (MAP_BLOB's offset); the
 * device checks the place, asks the renderer for its host mapping and maps
 * that into the region's guest-physical place (hv_map_ram(), base.h). A
 * mapping leaves the guest before the renderer may free the memory. */

/* The renderer's host mapping of r (made once, kept until r is gone). */
static uint32_t vgpu_blob_hostmap(VgpuRes *r)
{
    if (r->host) return VGPU_RESP_OK_NODATA;
    if (r->blob_mem == VGPU_BLOB_GUEST || !(r->blob_flags & VGPU_BLOB_MAPPABLE)) return VGPU_RESP_ERR_INVALID_PARAMETER;
    void *p = NULL;
    uint64_t len = 0;
    uint32_t mi = 0;
    if (gpu3d_backend->blob_map(r->id, &p, &len, &mi)) return VGPU_RESP_ERR_UNSPEC;
    if (!p || ((uintptr_t)p & (VGPU_MAP_PAGE - 1)) || len < r->blob_size) {   /* not what the contract says: refuse */
        gpu3d_backend->blob_unmap(r->id);
        log_once(LOG_WARN, "virtio-gpu: the renderer mapped blob %u unaligned or short; refused", r->id);
        return VGPU_RESP_ERR_UNSPEC;
    }
    r->host = p; r->host_len = len; r->map_info = mi & 0xFu;
    return VGPU_RESP_OK_NODATA;
}

/* Region slot k out of the guest's address space. 1 = done; 0 = the
 * hypervisor kept it (the slot stays taken, its memory is never freed). */
static int vgpu_map_remove(uint32_t k)
{
    if (hv_map_ram((int)(HV_MAP_BLOB0 + k), NULL, 0, 0)) return 1;
    log_limit(8, LOG_ERR, "virtio-gpu: the hypervisor did not unmap blob %u; its host memory is kept", vgpu.map[k].res_id);
    return 0;
}

/* r's mapping out of the region (UNMAP_BLOB, UNREF, reset). 0 = the
 * hypervisor kept it: r is then stuck (vgpu_free() keeps its host memory). */
static int vgpu_map_drop(VgpuRes *r)
{
    if (!r->map_slot) return 1;
    uint32_t k = (uint32_t)r->map_slot - 1;
    r->map_slot = 0;
    if (!vgpu_map_remove(k)) {
        r->stuck = 1;
        vgpu.blob_stuck++;
        return 0;
    }
    memset(&vgpu.map[k], 0, sizeof vgpu.map[k]);
    vgpu.map_n--;
    vgpu.unmaps++;
    return 1;
}

/* Before vgpu_free() lets the renderer free r: out of the region, then the
 * host mapping dropped. A stuck resource keeps both. */
static void vgpu_blob_release(VgpuRes *r)
{
    vgpu_map_drop(r);
    if (r->stuck) return;
    if (r->host && gpu3d_backend && gpu3d_backend->blob_unmap) gpu3d_backend->blob_unmap(r->id);
    r->host = NULL;
}

/* The transport: the region moved to at (0 = gone from the guest's view).
 * Every mapping follows it; one the hypervisor would not remove stays
 * where it was, and its resource is stuck. */
static void vgpu_shm_moved(VirtioDev *v, uint64_t at)
{
    (void)v;
    for (uint32_t k = 0; k < HV_MAP_BLOBS; k++) {
        if (!vgpu.map[k].res_id) continue;
        VgpuRes *r = vgpu_find(vgpu.map[k].res_id);
        if (!r || r->map_slot != (int)k + 1) continue;   /* a stuck slot: its owner is gone */
        if (!vgpu_map_remove(k)) {
            r->map_slot = 0; r->stuck = 1; vgpu.blob_stuck++;
            continue;
        }
        if (at && !hv_map_ram((int)(HV_MAP_BLOB0 + k), r->host, at + vgpu.map[k].off, vgpu.map[k].len))
            log_limit(8, LOG_WARN, "virtio-gpu: blob %u not mapped at the region's new place", r->id);
    }
}

/* struct virtio_gpu_resource_create_blob: hdr, resource_id, blob_mem,
 * blob_flags, nr_entries, blob_id (8), size (8); then the entries. */
static uint32_t vgpu_cmd_create_blob(VirtioDev *v, const uint8_t *q, uint64_t qlen)
{
    if (!vgpu_blob_on() || !(v->drv_features & VGPU_F_RESOURCE_BLOB)) return VGPU_RESP_ERR_UNSPEC;
    uint32_t ctx = vg_u32(q + 16), id = vg_u32(q + 24), mem = vg_u32(q + 28), fl = vg_u32(q + 32), n = vg_u32(q + 36);
    uint64_t blob_id = vg_u64(q + 40), size = vg_u64(q + 48);
    if (!id || vgpu_id_taken(id)) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (mem < VGPU_BLOB_GUEST || mem > VGPU_BLOB_HOST3D_GUEST || (fl & ~7u) || !size || size > VGPU_MEM3D_BUDGET)
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    if ((mem == VGPU_BLOB_HOST3D) != (n == 0)) return VGPU_RESP_ERR_INVALID_PARAMETER;   /* host3d: no guest pages; the others: some */
    if (mem != VGPU_BLOB_GUEST && !vgpu_find_ctx(ctx)) return VGPU_RESP_ERR_INVALID_CONTEXT_ID;   /* made by a context */
    uint64_t est = mem == VGPU_BLOB_GUEST ? 0 : size;   /* host memory the renderer allocates */
    if (est > VGPU_MEM3D_BUDGET - vgpu.mem3d_used) return vgpu_refuse3d("its 3D memory budget is used up", id, 0, 0, est);
    VgpuRes *r = NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES && !r; i++) if (!vgpu.res[i].id) r = &vgpu.res[i];
    if (!r) return vgpu_refuse3d("all its resource slots are in use", id, 0, 0, est);
    VgpuSeg *b = NULL;
    uint32_t k = 0;
    uint64_t total = 0;
    Gpu3dIov *iov = NULL;
    if (n) {
        uint32_t st = vgpu_read_entries(v, 56, n, qlen, &b, &k, &total);
        if (st != VGPU_RESP_OK_NODATA) return st;
        if (total < size) { free(b); return VGPU_RESP_ERR_INVALID_PARAMETER; }   /* the blob lies in its pages */
        if (!(iov = vgpu_iov(b, k))) { free(b); return VGPU_RESP_ERR_OUT_OF_MEMORY; }
    }
    int rc = gpu3d_backend->blob_create(id, mem == VGPU_BLOB_GUEST ? 0 : ctx, mem, fl, blob_id, size, iov, k);
    free(iov);
    if (rc) { free(b); return VGPU_RESP_ERR_INVALID_PARAMETER; }
    memset(r, 0, sizeof *r);
    r->id = id; r->is3d = 1; r->blob = 1; r->blob_mem = mem; r->blob_flags = fl; r->blob_size = size;
    r->depth = 1; r->array_size = 1;   /* w = h = 0: every 3D box check refuses it */
    r->back = b; r->nback = k; r->back_len = total;
    r->est = est;
    vgpu.mem3d_used += est;
    vgpu.mem_used += (uint64_t)k * sizeof(VgpuSeg);
    vgpu.blobs++;
    return VGPU_RESP_OK_NODATA;
}

/* struct virtio_gpu_resource_map_blob: hdr, resource_id, padding, offset;
 * the answer struct virtio_gpu_resp_map_info: hdr, map_info, padding. */
static uint32_t vgpu_cmd_map_blob(const uint8_t *q, uint8_t *rsp, uint32_t *rlen)
{
    if (!vgpu_blob_on()) return VGPU_RESP_ERR_UNSPEC;
    VgpuRes *r = vgpu_find(vg_u32(q + 24));
    uint64_t off = vg_u64(q + 32), region = vgpu.v.shm_size;
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!r->blob || r->map_slot || r->stuck) return VGPU_RESP_ERR_INVALID_PARAMETER;   /* mapped once */
    uint64_t len = r->blob_size;
    if ((off | len) & (VGPU_MAP_PAGE - 1)) return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (off > region || len > region - off) return VGPU_RESP_ERR_INVALID_PARAMETER;
    uint32_t k = HV_MAP_BLOBS;
    for (uint32_t i = 0; i < HV_MAP_BLOBS; i++) {   /* every bound here is at most the region's size: no wrap */
        if (!vgpu.map[i].res_id) { if (k == HV_MAP_BLOBS) k = i; continue; }
        if (off < vgpu.map[i].off + vgpu.map[i].len && vgpu.map[i].off < off + len) return VGPU_RESP_ERR_INVALID_PARAMETER;
    }
    if (k == HV_MAP_BLOBS) return VGPU_RESP_ERR_OUT_OF_MEMORY;
    uint32_t st = vgpu_blob_hostmap(r);
    if (st != VGPU_RESP_OK_NODATA) return st;
    /* unplaced region: mapped when the guest places it (vgpu_shm_moved()) */
    if (vgpu.v.shm_at && !hv_map_ram((int)(HV_MAP_BLOB0 + k), r->host, vgpu.v.shm_at + off, len)) return VGPU_RESP_ERR_UNSPEC;
    vgpu.map[k].res_id = r->id; vgpu.map[k].off = off; vgpu.map[k].len = len;
    vgpu.map_n++;
    vgpu.maps++;
    r->map_slot = (int)k + 1;
    vg_p32(rsp + 24, r->map_info);
    *rlen = VGPU_HDR + 8;
    return VGPU_RESP_OK_MAP_INFO;
}

static uint32_t vgpu_cmd_unmap_blob(const uint8_t *q)
{
    if (!vgpu_blob_on()) return VGPU_RESP_ERR_UNSPEC;
    VgpuRes *r = vgpu_find(vg_u32(q + 24));
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!r->blob || !r->map_slot) return VGPU_RESP_ERR_INVALID_PARAMETER;   /* not mapped (or twice) */
    return vgpu_map_drop(r) ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_UNSPEC;
}

/* struct virtio_gpu_set_scanout_blob: hdr, rect, scanout_id, resource_id,
 * width, height, format, padding, strides[4], offsets[4]. Plane 0 of a
 * 32-bit format; its pixels are copied at RESOURCE_FLUSH (vgpu_blob_flush()). */
static uint32_t vgpu_cmd_scanout_blob(const uint8_t *q)
{
    if (!vgpu_blob_on()) return VGPU_RESP_ERR_UNSPEC;
    const uint8_t *rc = q + 24;
    uint32_t sid = vg_u32(q + 40), id = vg_u32(q + 44), w = vg_u32(q + 48), h = vg_u32(q + 52), fmt = vg_u32(q + 56);
    uint64_t stride = vg_u32(q + 64), off = vg_u32(q + 80);
    if (sid != 0) return VGPU_RESP_ERR_INVALID_SCANOUT_ID;
    if (!id) {   /* scanout off, as SET_SCANOUT's */
        vgpu.so_next.res = 0;
        vgpu.so_res = 0;
        display_mark_dirty(0, 0, (int)(vgpu.so_w ? vgpu.so_w : vgpu.disp_w), (int)(vgpu.so_h ? vgpu.so_h : vgpu.disp_h));
        return VGPU_RESP_OK_NODATA;
    }
    VgpuRes *r = vgpu_find(id);
    if (!r) return VGPU_RESP_ERR_INVALID_RESOURCE_ID;
    VgpuRes t;
    memset(&t, 0, sizeof t);
    if (!r->blob || !vgpu_format(fmt, &t) || !w || !h || w > VGPU_MAX_DIM || h > VGPU_MAX_DIM)
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (!vgpu_rect_ok(rc, w, h) || !vg_u32(rc + 8) || !vg_u32(rc + 12)) return VGPU_RESP_ERR_INVALID_PARAMETER;
    /* the last row ends at off + (h-1)*stride + w*4, inside the blob (64-bit: at most 2^32 * 2^14 + 2^32) */
    if (stride < (uint64_t)w * 4 || off + (uint64_t)(h - 1) * stride + (uint64_t)w * 4 > r->blob_size)
        return VGPU_RESP_ERR_INVALID_PARAMETER;
    if (r->blob_mem == VGPU_BLOB_GUEST) { if (!r->back) return VGPU_RESP_ERR_INVALID_PARAMETER; }
    else { uint32_t st = vgpu_blob_hostmap(r); if (st != VGPU_RESP_OK_NODATA) return st; }
    uint64_t bytes = (uint64_t)w * h * 4, old = r->px ? (uint64_t)r->w * r->h * 4 : 0;
    if (!r->px || r->w != w || r->h != h) {
        if (bytes > VGPU_MEM_BUDGET - (vgpu.mem_used - old)) return VGPU_RESP_ERR_OUT_OF_MEMORY;
        uint8_t *px = (uint8_t *)calloc(1, (size_t)bytes);
        if (!px) return VGPU_RESP_ERR_OUT_OF_MEMORY;
        free(r->px);
        vgpu.mem_used = vgpu.mem_used - old + bytes;
        r->px = px;
    }
    r->w = w; r->h = h; r->fmt = fmt; r->ri = t.ri; r->gi = t.gi; r->bi = t.bi; r->ai = t.ai;
    r->so_stride = (uint32_t)stride; r->so_off = (uint32_t)off;
    vgpu.so_next.res = 0;
    vgpu.so_res = id; vgpu.so_x = vg_u32(rc); vgpu.so_y = vg_u32(rc + 4); vgpu.so_w = vg_u32(rc + 8); vgpu.so_h = vg_u32(rc + 12);
    display_mark_dirty(0, 0, (int)vgpu.so_w, (int)vgpu.so_h);
    return VGPU_RESP_OK_NODATA;
}
/* RESOURCE_FLUSH of a blob on screen: the rectangle's rows copied from its
 * memory (the renderer's mapping, or the guest's pages) into px. The
 * rectangle is inside w x h (the caller checked), so every row lies inside
 * the span SET_SCANOUT_BLOB checked against the blob. */
static uint32_t vgpu_blob_flush(VgpuRes *r, const uint8_t *rc)
{
    uint64_t x = vg_u32(rc), y = vg_u32(rc + 4), w = vg_u32(rc + 8), h = vg_u32(rc + 12);
    if (!w || !h) return VGPU_RESP_OK_NODATA;
    if (!r->px) return VGPU_RESP_ERR_INVALID_PARAMETER;      /* never on screen */
    int ok = 1;
    for (uint64_t j = y; j < y + h; j++) {
        uint64_t src = r->so_off + j * r->so_stride + x * 4;
        uint8_t *dst = r->px + (j * r->w + x) * 4;
        if (r->host) memcpy(dst, (const uint8_t *)r->host + src, (size_t)w * 4);
        else ok &= vgpu_back_read(r, src, dst, w * 4);
    }
    vgpu.work += w * h * 4;
    vgpu.flushes++;
    vgpu_flush_show(r, x, y, w, h, NULL);
    return ok ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_INVALID_PARAMETER;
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

/* Queued 3D streams (host/host_gpu3d.h submit_async). A stream the
 * renderer refused: counted as an error and its context's record broken,
 * as a refused submit was before. */
static void vgpu_async_check(uint32_t failed_ctx)
{
    if (!failed_ctx) return;
    vgpu.errors++; vgpu.last_err_cmd = VGPU_CMD_SUBMIT_3D; vgpu.last_err = VGPU_RESP_ERR_UNSPEC;
    if (vgpu_find_ctx(failed_ctx)) vrp_broken(vgpu.rp[vgpu_ctx_slot(failed_ctx)], "the renderer refused a command of it");
}
/* Anything held, or a queued stream not run yet: a fenced answer waits. */
static int vgpu_async_pending(void)
{
    if (vgpu.held_n) return 1;
    if (!vgpu.async_last) return 0;
    uint32_t failed = 0, ran = gpu3d_backend->done(&failed);
    vgpu_async_check(failed);
    if ((int32_t)(ran - vgpu.async_last) >= 0) { vgpu.async_last = 0; return 0; }
    return 1;
}
/* The held answers whose work has run (all: wait for all of it), in order. */
static void vgpu_held_flush(int all)
{
    if (!vgpu.held_n && !vgpu.async_last && !vgpu.pf_n) return;
    if (all && vgpu.async_last) gpu3d_backend->wait(vgpu.async_last);
    /* a renderer with no queue (no done()) has nothing outstanding but
     * context fences (VGPU_HELD_CFENCE): job 0 has run */
    uint32_t failed = 0, ran = gpu3d_backend->done ? gpu3d_backend->done(&failed) : 0;
    vgpu_async_check(failed);
    vgpu_pf_done(ran, all);
    int pushed = 0;
    while (vgpu.held_n) {
        uint32_t i = vgpu.held_at;
        if (vgpu.held[i].kind == VGPU_HELD_JOB && (int32_t)(ran - vgpu.held[i].job) < 0) break;
        /* a context fence: never waited for (all or not), only looked at
         * (a renderer without context fences retired none: nothing will) */
        if (vgpu.held[i].kind == VGPU_HELD_CFENCE && gpu3d_backend->ctx_fence_done &&
            !gpu3d_backend->ctx_fence_done(vgpu.held[i].ctx, vgpu.held[i].ring, vgpu.held[i].fence)) break;
        virtq_push_id(&vgpu.v, 0, vgpu.held[i].head, vgpu.held[i].len);
        vgpu.last_fence = vgpu.held[i].fence;
        if (vgpu_trace_on()) fprintf(stderr, "vgpu: held answer of fence %llu goes back\n", (unsigned long long)vgpu.held[i].fence);
        vgpu.held_at = (i + 1) % VGPU_QSIZE;
        vgpu.held_n--;
        pushed = 1;
    }
    if (vgpu.async_last && (int32_t)(ran - vgpu.async_last) >= 0) vgpu.async_last = 0;
    if (pushed) {
        virtq_kick_guest(&vgpu.v, 0);
        uint64_t at = gpu3d_ran_at, now = host_ns();
        if (at && now > at) {   /* gpuflush: from the job's end on the renderer's thread to the answer */
            uint64_t b = now - at;
            vgpu.bk_n++; vgpu.bk_ns += b;
            if (b > vgpu.bk_max) vgpu.bk_max = b;
        }
    }
}
/* A reset or a snapshot load: what is queued has run; the held answers
 * belong to queues that are gone. */
static void vgpu_async_drop(void)
{
    if (vgpu.async_last && gpu3d_backend && gpu3d_backend->wait) {
        uint32_t failed = 0;
        gpu3d_backend->wait(vgpu.async_last);
        gpu3d_backend->done(&failed);
    }
    vgpu.async_last = 0;
    vgpu.held_at = vgpu.held_n = 0;
    for (uint32_t k = 0; k < vgpu.pf_n; k++) free(vgpu.pf[k].buf);   /* run (waited for above): not shown */
    vgpu.pf_n = 0;
    vgpu.so_next.res = 0;
}
void vgpu_settle(void)
{
    LOCK();
    if (gpu3d_backend) vgpu_held_flush(1);
    vgpu_so_apply();   /* the guest's scanout, as it asked, goes into the snapshot */
    UNLOCK();
}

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
        { VGPU_CMD_RESOURCE_CREATE_BLOB, 56 }, { VGPU_CMD_SET_SCANOUT_BLOB, 96 },
        { VGPU_CMD_RESOURCE_MAP_BLOB, 40 }, { VGPU_CMD_RESOURCE_UNMAP_BLOB, 32 },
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
    case VGPU_CMD_RESOURCE_CREATE_BLOB: st = vgpu_cmd_create_blob(v, q, qlen); break;
    case VGPU_CMD_SET_SCANOUT_BLOB: st = vgpu_cmd_scanout_blob(q); break;
    case VGPU_CMD_RESOURCE_MAP_BLOB: st = vgpu_cmd_map_blob(q, rsp, &rlen); break;
    case VGPU_CMD_RESOURCE_UNMAP_BLOB: st = vgpu_cmd_unmap_blob(q); break;
    case VGPU_CMD_RESOURCE_DETACH_BACKING: {
        VgpuRes *r = vgpu_find(vg_u32(q + 24));
        if (r) vgpu_detach(r);
        st = r ? VGPU_RESP_OK_NODATA : VGPU_RESP_ERR_INVALID_RESOURCE_ID;
        break; }
    default: st = VGPU_RESP_ERR_UNSPEC; break;
    }
    if (st >= VGPU_RESP_ERR_UNSPEC) { vgpu.errors++; vgpu.last_err_cmd = type; vgpu.last_err = st; }
    vg_p32(rsp, st);
    int fenced = got >= VGPU_HDR && (vg_u32(q + 4) & VGPU_FLAG_FENCE);
    uint32_t ring = 0, cf_ctx = 0;
    if (fenced) {   /* fenced: say which fence (and ring, with CONTEXT_INIT) */
        int ringed = (vg_u32(q + 4) & VGPU_FLAG_RING_IDX) && (v->drv_features & VGPU_F_CONTEXT_INIT);
        vg_p32(rsp + 4, VGPU_FLAG_FENCE | (ringed ? VGPU_FLAG_RING_IDX : 0));
        memcpy(rsp + 8, q + 8, 8);                 /* fence_id */
        memcpy(rsp + 16, q + 16, 4);               /* ctx_id */
        if (ringed) { ring = q[20]; rsp[20] = q[20]; }
        /* A context with a context type (Venus): its fence is the
         * renderer's to retire (work on the host GPU), so the answer waits
         * for that, not only for the queue. Ring indexes past the most a
         * context has are refused (VIRTGPU's limit: 64). */
        uint32_t c = vg_u32(q + 16);
        if (vgpu_find_ctx(c) && vgpu.ctx_capset[vgpu_ctx_slot(c)] > VGPU_CAPSET_VIRGL2 && vgpu_blob_on()) {
            if (ring >= VGPU_RINGS) st = VGPU_RESP_ERR_INVALID_PARAMETER;
            else if (!gpu3d_backend->ctx_fence(c, ring, vg_u64(q + 8))) cf_ctx = c;
            else st = VGPU_RESP_ERR_UNSPEC;
            if (!cf_ctx) { vgpu.errors++; vgpu.last_err_cmd = type; vgpu.last_err = st; vg_p32(rsp, st); }
        }
    }
    uint64_t w = vio_write(v, &vgpu.chain, 0, rsp, rlen);
    int hold = fenced && (cf_ctx || vgpu_async_pending());
    if (vgpu_trace_on()) vgpu_trace_cmd(q, got, st, hold);
    if (fenced && !hold) vgpu.last_fence = vg_u64(q + 8);
    if (hold) {
        /* the guest takes a fence as "done": not before the queued work */
        if (vgpu.held_n == VGPU_QSIZE) vgpu_held_flush(1);   /* cannot happen: no more popped than the queue holds */
        if (vgpu.held_n == VGPU_QSIZE) { virtq_push(v, 0, &vgpu.chain, (uint32_t)w); return; }   /* and if it did: not held */
        uint32_t i = (vgpu.held_at + vgpu.held_n) % VGPU_QSIZE;
        vgpu.held[i].head = vgpu.chain.head;
        vgpu.held[i].len = (uint32_t)(w < vgpu.chain.wr_len ? w : vgpu.chain.wr_len);
        vgpu.held[i].job = vgpu.async_last;
        vgpu.held[i].kind = cf_ctx ? VGPU_HELD_CFENCE : VGPU_HELD_JOB;
        vgpu.held[i].ctx = cf_ctx;
        vgpu.held[i].ring = (uint8_t)ring;
        vgpu.held[i].fence = vg_u64(q + 8);
        vgpu.held_n++;
        vgpu.held_total++;
        return;
    }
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
            if (vgpu_trace_on()) fprintf(stderr, "vgpu: queue %d: batch cut short by the budget; the rest from the poll\n", qi);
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
            if (type == VGPU_CMD_MOVE_CURSOR) vgpu.moves++;
            else if (vgpu_trace_on())
                fprintf(stderr, "vgpu: cursor queue: %s scanout %u res %u at %d,%d hot %u,%u\n", vgpu_cmd_name(type),
                        vg_u32(q + 24), vg_u32(q + 40), (int32_t)vg_u32(q + 28), (int32_t)vg_u32(q + 32), vg_u32(q + 44),
                        vg_u32(q + 48));
        }
        virtq_push(v, 1, &vgpu.chain, 0);
    }
}
static void vgpu_notify(VirtioDev *v, int qi) { if (qi == 0 || qi == 1) vgpu_run(v, qi); }
/* From machine_poll(): the commands a long batch left. */
void vgpu_poll(void)
{
    if ((vgpu.held_n || vgpu.async_last || vgpu.pf_n) && gpu3d_backend) vgpu_held_flush(0);   /* fenced answers, read-backs */
    if (vgpu.so_next.res && host_ns() - vgpu.so_next.t > 100000000ULL) {   /* no flush of it came: shown anyway */
        vgpu.so_late++;
        vgpu_so_apply();
    }
    static int dseen, don;
    static uint64_t dnext;
    if ((vgpu.fl_n || vgpu.bk_n) && debug_on("gpuflush", &dseen, &don) && host_ns() >= dnext) {
        uint32_t nres = 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) nres += vgpu.res[i].id != 0;
        if (dnext) fprintf(stderr, "gpuflush: %llu read-backs to the window, %.2f ms on average, %.2f ms at most; "
                           "%llu scanout switches held for their pixels, %llu shown by the 100 ms fallback; "
                           "resources %u of %u, 3D memory %llu of %llu MB; %llu transfers queued; "
                           "%llu held answers back %.1f us after their job on average, %.1f at most\n",
                           (unsigned long long)vgpu.fl_n, vgpu.fl_n ? (double)vgpu.fl_ns / (double)vgpu.fl_n / 1e6 : 0.0,
                           (double)vgpu.fl_max / 1e6, (unsigned long long)vgpu.so_held, (unsigned long long)vgpu.so_late,
                           nres, VGPU_MAX_RES, (unsigned long long)(vgpu.mem3d_used >> 20),
                           (unsigned long long)(VGPU_MEM3D_BUDGET >> 20), (unsigned long long)vgpu.xfer_async,
                           (unsigned long long)vgpu.bk_n, vgpu.bk_n ? (double)vgpu.bk_ns / (double)vgpu.bk_n / 1e3 : 0.0,
                           (double)vgpu.bk_max / 1e3);
        dnext = host_ns() + 5000000000ULL;
        vgpu.fl_n = vgpu.fl_ns = vgpu.fl_max = vgpu.so_held = vgpu.so_late = vgpu.xfer_async = 0;
        vgpu.bk_n = vgpu.bk_ns = vgpu.bk_max = 0;
    }   /* fenced answers whose work has run */
    if (!vgpu.more) return;
    for (int qi = 0; qi < 2; qi++)
        if (vgpu.more & (1u << qi)) vgpu_run(&vgpu.v, qi);
}

static void vgpu_reset(VirtioDev *v)
{
    (void)v;
    if (vgpu_trace_on()) fprintf(stderr, "vgpu: device reset\n");
    vgpu_async_drop();
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) vgpu_free(&vgpu.res[i]);
    if (vgpu_3d_on())
        for (uint32_t i = 0; i < VGPU_MAX_CTX; i++)
            if (vgpu.ctx[i]) gpu3d_backend->ctx_destroy(vgpu.ctx[i]);
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) { vrp_free(vgpu.rp[i]); vgpu.rp[i] = NULL; }
    memset(vgpu.ctx, 0, sizeof vgpu.ctx);
    memset(vgpu.ctx_capset, 0, sizeof vgpu.ctx_capset);
    /* A stuck mapping (vgpu_map_drop()): tried once more. Let go of now,
     * its resource - still the renderer's, all of the device's are gone -
     * is freed there too, so its id can be used again. */
    for (uint32_t k = 0; k < HV_MAP_BLOBS; k++)
        if (vgpu.map[k].res_id && vgpu_map_remove(k)) {
            uint32_t id = vgpu.map[k].res_id;
            memset(&vgpu.map[k], 0, sizeof vgpu.map[k]);
            vgpu.map_n--;
            if (vgpu_blob_on() && !vgpu_find(id)) { gpu3d_backend->blob_unmap(id); gpu3d_backend->res_unref(id); }
        }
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
    if (off == 4 && sz == 4) {
        vg_p32(v->devcfg, vg_u32(v->devcfg) & ~(uint32_t)val);
        if (vgpu_trace_on()) fprintf(stderr, "vgpu: events_clear 0x%X\n", (unsigned)(uint32_t)val);
    }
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
            if (vgpu_trace_on()) fprintf(stderr, "vgpu: display %ux%u: event DISPLAY to the driver\n", cw, ch);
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
    else if (vgpu.v.status & VIRTIO_S_DRIVER_OK) k += snprintf(s + k, n - (size_t)k, "no scanout (the screen is black)");
    else k += snprintf(s + k, n - (size_t)k, "no scanout (the VGA is on screen)");
    if (k > 0 && (size_t)k < n)
        snprintf(s + k, n - (size_t)k, "; display %ux%u, %u resources, %llu commands, %llu transfers, %llu flushes, %llu errors",
                 vgpu.disp_w, vgpu.disp_h, nres, (unsigned long long)vgpu.cmds, (unsigned long long)vgpu.transfers,
                 (unsigned long long)vgpu.flushes, (unsigned long long)vgpu.errors);
    if (vgpu.errors) {
        size_t l = strlen(s);
        if (l < n) snprintf(s + l, n - l, " (last: command %04X -> %04X)", vgpu.last_err_cmd, vgpu.last_err);
    }
    for (int qi = 0; qi < 2; qi++) {   /* what waits: in the ring, for the poll, for an interrupt */
        const VirtQ *vq = &vgpu.v.q[qi];
        size_t l = strlen(s);
        if (l >= n || !vq->enabled) continue;
        int pend = vq->msix < PCI_MSIX_MAX && vgpu.v.msix.pending[vq->msix];
        snprintf(s + l, n - l, "; %s queue: %u waiting%s, used %u%s", qi ? "cursor" : "control",
                 (unsigned)virtq_avail_n(&vgpu.v, qi), (vgpu.more >> qi & 1) ? " (left for the poll)" : "",
                 (unsigned)vq->used_idx, pend ? ", interrupt pending behind a masked MSI-X vector" : "");
    }
    {
        size_t l = strlen(s);
        if (l < n)
            snprintf(s + l, n - l, "; last fence %llu, %u answers held, %llu cursor moves",
                     (unsigned long long)vgpu.last_fence, vgpu.held_n, (unsigned long long)vgpu.moves);
    }
    if (g_gpu3d) {   /* -gpu3d: whether the guest uses it */
        uint32_t nctx = 0, n3 = 0;
        for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) nctx += vgpu.ctx[i] != 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) n3 += vgpu.res[i].id && vgpu.res[i].is3d;
        size_t l = strlen(s);
        if (l < n)
            snprintf(s + l, n - l, "; 3D %s: %u contexts, %u 3D resources, %llu submits",
                     vgpu_3d_on() ? "on" : "off (no host renderer)", nctx, n3, (unsigned long long)vgpu.submits);
        l = strlen(s);
        if (g_gpu3d == 2 && l < n)
            snprintf(s + l, n - l, "; blobs %s: region %llu MB at 0x%llX, %u mapped, %llu blobs made, %llu maps, %llu unmaps, "
                     "%llu kept by the hypervisor", vgpu_blob_on() ? "on" : "off (no Venus in the host renderer)",
                     (unsigned long long)(vgpu.v.shm_size >> 20), (unsigned long long)vgpu.v.shm_at, vgpu.map_n,
                     (unsigned long long)vgpu.blobs, (unsigned long long)vgpu.maps, (unsigned long long)vgpu.unmaps,
                     (unsigned long long)vgpu.blob_stuck);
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
    if (g_gpu3d == 2) {   /* -gpu3d venus: the host-visible region in BAR4, the registers in BAR3 */
        v->bar = 3;
        v->bar32 = 1;
        v->shm_bar = 4;
        v->shm_id = VGPU_SHM_HOST_VISIBLE;
        v->shm_size = g_gpu3d_hostmem;
        v->shm_moved = vgpu_shm_moved;
        pci_mmio64_need(g_gpu3d_hostmem);
    }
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
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format.
 *   VGP0  the transport, scanout, cursor and every resource with its
 *         pixels and backing list (guest addresses, re-checked against
 *         guest RAM on load) - every snapshot without 3D state;
 *   VGP1  (0.6, docs/GPU3D_SNAPSHOTS.md) a layout version, VGP0's body
 *         for the resources made without 3D, then every 3D resource as
 *         created, its backing list and its contents read back from the
 *         renderer, then every 3D context: id, debug name, the resources
 *         attached to it and its replay stream (dev/vgpu_replay.h). An
 *         older vslop finds no VGP0 and refuses the file ("incomplete"). */
#define VGPU_SNAP1_LAYOUT 1u
#define VGPU_BIND_STAGING (1u << 19)    /* VIRGL_BIND_STAGING: the contents are the guest's backing only */
#define VGPU_TARGET_3D      3u
#define VGPU_TARGET_1D_ARRAY 6u

/* Bytes per pixel of a virgl format (virgl_hw.h's enum virgl_formats,
 * 0..278): 1-32; 0x80 | n: a 4x4 block of n bytes (DXT, RGTC, LATC, BPTC,
 * ETC); 0: not saved (YUV, ASTC, unknown). */
static const uint8_t vgpu_fmt_bytes[279] = {
    0, 4, 4, 4, 4, 2, 2, 2, 4, 1, 1, 1, 2, 2, 0, 0, 2, 4, 4, 4, /* 0 */
    4, 4, 4, 1, 8, 16, 24, 32, 4, 8, 12, 16, 4, 8, 12, 16, 4, 8, 12, 16, /* 20 */
    4, 8, 12, 16, 4, 8, 12, 16, 2, 4, 6, 8, 2, 4, 6, 8, 2, 4, 6, 8, /* 40 */
    2, 4, 6, 8, 1, 2, 3, 4, 4, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 0, /* 60 */
    0, 0, 1, 2, 3, 4, 0, 4, 8, 12, 16, 2, 4, 6, 8, 1, 2, 3, 4, 4, /* 80 */
    4, 4, 4, 4, 4, 0x88, 0x88, 0x90, 0x90, 0x88, 0x88, 0x90, 0x90, 0x88, 0x88, 0x90, 0x90, 0, 0, 4, /* 100 */
    2, 4, 2, 4, 4, 4, 8, 0, 4, 4, 1, 4, 4, 0, 4, 2, 4, 4, 8, 1, /* 120 */
    4, 2, 2, 0x88, 0x88, 0x90, 0x90, 1, 1, 2, 1, 2, 2, 4, 2, 2, 2, 4, 2, 4, /* 140 */
    4, 8, 4, 0, 0, 0, 0, 0, 1, 1, 2, 2, 4, 4, 4, 4, 4, 1, 2, 3, /* 160 */
    4, 1, 2, 3, 4, 2, 4, 6, 8, 2, 4, 6, 8, 4, 8, 12, 16, 4, 8, 12, /* 180 */
    16, 1, 1, 1, 2, 1, 1, 1, 2, 2, 2, 2, 4, 2, 2, 2, 4, 4, 4, 4, /* 200 */
    8, 4, 4, 4, 8, 4, 0x88, 0, 0, 4, 4, 4, 4, 4, 8, 8, 8, 8, 8, 16, /* 220 */
    16, 16, 2, 4, 4, 4, 8, 2, 2, 4, 4, 8, 8, 4, 2, 0x90, 0x90, 0x90, 0x90, 0, /* 240 */
    0, 0, 4, 2, 2, 4, 4, 4, 4, 0x88, 0x88, 0x88, 0x88, 0x90, 0x90, 0x88, 0x88, 0x90, 0x90, /* 260 */
};

/* A 3D resource's contents as a snapshot keeps them: each piece (a level's
 * layer or slice; a buffer whole) to fn, in order, with its box and size.
 * Returns 1 and *total; 0 = not saved, why says why; -1 = fn refused.
 * *has: 0 when no contents are kept (multisampled; staging, whose bytes
 * are the guest's backing). Sizes in 64-bit, at most VGPU_SNAP3D_MAX. */
typedef int (*VgpuPieceFn)(void *arg, const VgpuRes *r, uint32_t level, uint32_t z, uint32_t w, uint32_t h,
                           uint32_t stride, uint32_t lstride, uint64_t bytes);
static int vgpu_res_pieces(const VgpuRes *r, int *has, uint64_t *total, VgpuPieceFn fn, void *arg,
                           char *why, size_t n)
{
    *has = 0; *total = 0;
    if (r->samples > 1 || r->bind == VGPU_BIND_STAGING) return 1;
    *has = 1;
    if (r->target == VGPU_TARGET_BUFFER) {
        *total = r->w;
        return !fn || fn(arg, r, 0, 0, r->w, 1, r->w, r->w, r->w) ? 1 : -1;
    }
    if (r->target == VGPU_TARGET_1D_ARRAY || r->target > VGPU_TARGET_MAX) {
        snprintf(why, n, "a texture of target %u", r->target);
        return 0;
    }
    uint8_t fb = r->fmt3d < sizeof vgpu_fmt_bytes ? vgpu_fmt_bytes[r->fmt3d] : 0;
    if (!fb) { snprintf(why, n, "a texture in format %u, which a snapshot cannot read back", r->fmt3d); return 0; }
    uint32_t bw = fb & 0x80 ? 4 : 1, bb = fb & 0x7Fu;
    for (uint32_t l = 0; l <= r->last_level; l++) {
        uint32_t w = r->w >> l ? r->w >> l : 1, h = r->h >> l ? r->h >> l : 1;
        uint32_t nz = r->target == VGPU_TARGET_3D ? (r->depth >> l ? r->depth >> l : 1) : r->array_size;
        uint64_t stride = (uint64_t)((w + bw - 1) / bw) * bb, slice = stride * ((h + bw - 1) / bw);
        if (slice * nz > VGPU_SNAP3D_MAX - *total) {
            snprintf(why, n, "a texture of more than %llu MB", (unsigned long long)(VGPU_SNAP3D_MAX >> 20));
            return 0;
        }
        for (uint32_t z = 0; z < nz; z++) {
            *total += slice;
            if (fn && !fn(arg, r, l, z, w, h, (uint32_t)stride, (uint32_t)slice, slice)) return -1;
        }
    }
    return 1;
}

static int vgpu_res_attached(void *arg, uint32_t id)   /* a resource a context's kept state names */
{
    uint32_t s = *(const uint32_t *)arg;
    const VgpuRes *r = vgpu_find(id);
    if (!r || !r->is3d) return 0;
    uint32_t slot = (uint32_t)(r - vgpu.res);
    return vgpu.ctx_att[s][slot / 8] >> (slot % 8) & 1;
}
static const char vgpu_snap_todo[] = "shut the guest down and take the snapshot powered off, or turn 3D off "
    "(vslop-manager: Settings > Display > 3D acceleration; command line: -gpu3d off) and start the VM again";
/* 1 = the device's state can go into a snapshot; 0 = why says which case
 * and what to do. The text names ids only, never the guest's own strings. */
int vgpu_snap_ok(char *why, size_t n)
{
    uint32_t nblob = 0, nctx = 0;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) nblob += vgpu.res[i].id && vgpu.res[i].blob;
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) nctx += vgpu.ctx[i] && vgpu.ctx_capset[i] > VGPU_CAPSET_VIRGL2;
    if (nblob || nctx || vgpu.map_n) {   /* host memory in the guest, Vulkan state: not saved */
        snprintf(why, n, "the guest is using Vulkan through -gpu3d venus (%u blob resources, %u mapped, %u Vulkan contexts), "
                 "whose state a snapshot cannot hold. To snapshot this VM now, shut the guest down and take the snapshot "
                 "powered off, or start it with -gpu3d on or off", nblob, vgpu.map_n, nctx);
        return 0;
    }
    /* -gpu3d venus (experimental) lays the device out otherwise (registers
     * in BAR3, the region in BAR4) and no snapshot says so: none is taken,
     * none is loaded (snap_load_vgpu*), rather than one loading into the
     * wrong layout. */
    if (g_gpu3d == 2) {
        snprintf(why, n, "live snapshots are not available with -gpu3d venus (experimental) yet. To snapshot this VM now, "
                 "shut the guest down and take the snapshot powered off, or start it with -gpu3d on or off");
        return 0;
    }
    if (!vgpu_3d_active()) return 1;
    if (!vgpu_3d_on() || !gpu3d_backend->res_io) {
        snprintf(why, n, "the guest is using the 3D GPU (-gpu3d on) and this vslop's renderer cannot save its state. To snapshot this VM now, %s",
                 vgpu_snap_todo);
        return 0;
    }
    char w[200];
    for (uint32_t s = 0; s < VGPU_MAX_CTX; s++) {
        if (!vgpu.ctx[s]) continue;
        if (!vrp_ok(vgpu.rp[s], w, sizeof w)) {
            snprintf(why, n, "the guest's 3D context %u cannot be saved: %s. Try again in a moment; if it stays "
                     "refused, %s", vgpu.ctx[s], w, vgpu_snap_todo);
            return 0;
        }
        if (!vrp_res_refs(vgpu.rp[s], vgpu_res_attached, &s)) {
            snprintf(why, n, "the guest's 3D context %u uses a resource it does not hold. Try again in a moment; "
                     "if it stays refused, %s", vgpu.ctx[s], vgpu_snap_todo);
            return 0;
        }
    }
    uint64_t total = 0;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
        const VgpuRes *r = &vgpu.res[i];
        uint64_t b;
        int has;
        if (!r->id || !r->is3d) continue;
        if (vgpu_res_pieces(r, &has, &b, NULL, NULL, w, sizeof w) != 1) {
            snprintf(why, n, "the guest's 3D resource %u cannot be saved (%s). To snapshot this VM now, %s", r->id, w, vgpu_snap_todo);
            return 0;
        }
        if (b > VGPU_SNAP3D_MAX - total) {
            snprintf(why, n, "the guest's 3D resources hold more than %llu MB, the most a snapshot saves. To snapshot this VM now, %s",
                     (unsigned long long)(VGPU_SNAP3D_MAX >> 20), vgpu_snap_todo);
            return 0;
        }
        total += b;
    }
    return 1;
}

/* VGP0's body: the transport, display, cursor, and the resources (with
 * only2d, those made without 3D: VGP1 keeps the others itself). */
static void vgpu_save_body(SnapBuf *b, int only2d)
{
    snap_put_vio(b, &vgpu.v);
    snap_pu32(b, vgpu.disp_w); snap_pu32(b, vgpu.disp_h);
    snap_pu32(b, vgpu.so_res); snap_pu32(b, vgpu.so_x); snap_pu32(b, vgpu.so_y); snap_pu32(b, vgpu.so_w); snap_pu32(b, vgpu.so_h);
    snap_pu8(b, (uint8_t)vgpu.cur_on);
    snap_pu32(b, VGPU_CURSOR * VGPU_CURSOR);
    for (int i = 0; i < VGPU_CURSOR * VGPU_CURSOR; i++) snap_pu32(b, vgpu.cur_px[i]);
    snap_pu32(b, (uint32_t)vgpu.cur_x); snap_pu32(b, (uint32_t)vgpu.cur_y);
    snap_pu32(b, (uint32_t)vgpu.cur_hx); snap_pu32(b, (uint32_t)vgpu.cur_hy);
    uint32_t nres = 0;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) nres += vgpu.res[i].id && !(only2d && vgpu.res[i].is3d);
    snap_pu32(b, nres);
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
        const VgpuRes *rs = &vgpu.res[i];
        if (!rs->id || (only2d && rs->is3d)) continue;
        snap_pu32(b, i); snap_pu32(b, rs->id); snap_pu32(b, rs->fmt); snap_pu32(b, rs->w); snap_pu32(b, rs->h);
        if (rs->is3d) {   /* a 2D resource the renderer holds (vgpu_3d_active allowed no other): its pixels read back */
            size_t bytes = (size_t)rs->w * rs->h * 4;
            uint8_t *at = snap_reserve(b, bytes);   /* NULL: b dropped, as snap_put does; the caller sees it */
            if (at && (!vgpu_3d_on() || gpu3d_backend->read_rect(rs->id, 0, 0, rs->w, rs->h, at))) {
                if (rs->px) memcpy(at, rs->px, bytes);   /* no read-back: the last flushed picture */
                else memset(at, 0, bytes);
            }
        } else
            snap_put(b, rs->px, (size_t)rs->w * rs->h * 4);
        snap_pu32(b, rs->nback);
        for (uint32_t k = 0; k < rs->nback; k++) { snap_pu64(b, rs->back[k].addr); snap_pu64(b, rs->back[k].start); snap_pu32(b, rs->back[k].len); }
    }
}
static int vgpu_piece_read(void *arg, const VgpuRes *r, uint32_t level, uint32_t z, uint32_t w, uint32_t h,
                           uint32_t stride, uint32_t lstride, uint64_t bytes)
{
    SnapBuf *b = (SnapBuf *)arg;
    uint8_t *at = snap_reserve(b, (size_t)bytes);
    if (!at) return 0;
    return !gpu3d_backend->res_io(r->id, 0, level, 0, 0, z, w, h, 1, stride, lstride, at, (size_t)bytes);
}
/* VGP1's 3D part. 0: something could not be read back (snap_err says what). */
static int vgpu_save_3d(SnapBuf *b)
{
    uint32_t n3 = 0, nctx = 0;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) n3 += vgpu.res[i].id && vgpu.res[i].is3d;
    snap_pu32(b, n3);
    char why[160];
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
        const VgpuRes *rs = &vgpu.res[i];
        if (!rs->id || !rs->is3d) continue;
        snap_pu32(b, i); snap_pu32(b, rs->id); snap_pu32(b, rs->target); snap_pu32(b, rs->fmt3d); snap_pu32(b, rs->bind);
        snap_pu32(b, rs->w); snap_pu32(b, rs->h); snap_pu32(b, rs->depth); snap_pu32(b, rs->array_size);
        snap_pu32(b, rs->last_level); snap_pu32(b, rs->samples); snap_pu32(b, rs->flags); snap_pu8(b, rs->from2d);
        snap_pu32(b, rs->nback);
        for (uint32_t k = 0; k < rs->nback; k++) { snap_pu64(b, rs->back[k].addr); snap_pu64(b, rs->back[k].start); snap_pu32(b, rs->back[k].len); }
        int has;
        uint64_t total;
        if (vgpu_res_pieces(rs, &has, &total, NULL, NULL, why, sizeof why) != 1)
            return snap_fail("virtio-gpu: 3D resource %u cannot be saved (%s)", rs->id, why);
        snap_pu8(b, (uint8_t)has);
        snap_pu64(b, total);
        if (has && vgpu_res_pieces(rs, &has, &total, vgpu_piece_read, b, why, sizeof why) != 1)
            return snap_fail("virtio-gpu: the renderer could not read 3D resource %u back (target %u, format %u)",
                             rs->id, rs->target, rs->fmt3d);
    }
    for (uint32_t s = 0; s < VGPU_MAX_CTX; s++) nctx += vgpu.ctx[s] != 0;
    snap_pu32(b, nctx);
    for (uint32_t s = 0; s < VGPU_MAX_CTX; s++) {
        if (!vgpu.ctx[s]) continue;
        snap_pu32(b, vgpu.ctx[s]);
        uint32_t nl = (uint32_t)strnlen(vgpu.ctx_name[s], 64);
        snap_pu32(b, nl); snap_put(b, vgpu.ctx_name[s], nl);
        uint32_t natt = 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) natt += vgpu.ctx_att[s][i / 8] >> (i % 8) & 1;
        snap_pu32(b, natt);
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.ctx_att[s][i / 8] >> (i % 8) & 1) snap_pu32(b, vgpu.res[i].id);
        uint32_t sb = 0;
        uint32_t *st = vgpu.rp[s] ? vrp_stream(vgpu.rp[s], &sb) : NULL;
        if (!st) return snap_fail("virtio-gpu: out of memory for 3D context %u's state", vgpu.ctx[s]);
        snap_pu32(b, sb);
        snap_put(b, st, sb);
        free(st);
    }
    return 1;
}
void snap_save_none(SnapBuf *out) { (void)out; }
void snap_save_vgpu(SnapBuf *out)
{
    SnapBuf b = { 0 };
    LOCK();
    int with3d = g_vga_virtio && vgpu_3d_active();   /* snap_dev_check() allowed it: VGP1 */
    if (with3d) {
        snap_pu32(&b, VGPU_SNAP1_LAYOUT);
        snap_pu8(&b, 1);
        vgpu_save_body(&b, 1);
        if (!vgpu_save_3d(&b)) snap_save_refuse();   /* the whole save fails, with snap_err's reason */
    } else {
        snap_pu8(&b, (uint8_t)(g_vga_virtio != 0));
        if (g_vga_virtio) vgpu_save_body(&b, 0);
    }
    UNLOCK();
    snap_section(out, with3d ? SNAP_T_VGP1 : SNAP_T_VGPU, &b);
}
/* After a snapshot load with -gpu3d on: every 2D resource (as an older
 * snapshot or VGP1's 2D part holds them) made in the renderer again, as
 * RESOURCE_CREATE_2D makes it with 3D on, its backing handed over and its
 * pixels uploaded from it. A failure leaves that resource without a
 * picture (the guest redraws); logged. */
static void vgpu_snap_to_renderer(void)
{
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
        VgpuRes *rs = &vgpu.res[i];
        if (!rs->id || rs->is3d) continue;
        uint64_t est = (uint64_t)rs->w * rs->h * 4;
        if (est > VGPU_MEM3D_BUDGET - vgpu.mem3d_used ||
            gpu3d_backend->res_create(rs->id, VGPU_TARGET_2D, rs->fmt, VGPU_BIND_RENDER_TARGET, rs->w, rs->h, 1, 1, 0, 0,
                                      VGPU_FLAG_Y_0_TOP)) {
            vlog(LOG_WARN, "virtio-gpu: snapshot load: resource %u not made in the renderer\n", rs->id);
            continue;
        }
        rs->is3d = 1; rs->from2d = 1; rs->target = VGPU_TARGET_2D; rs->depth = 1; rs->array_size = 1; rs->last_level = 0;
        rs->fmt3d = rs->fmt; rs->bind = VGPU_BIND_RENDER_TARGET; rs->flags = VGPU_FLAG_Y_0_TOP; rs->samples = 0;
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

/* What a load parses before it changes anything. */
typedef struct {
    uint32_t id, natt, stn;
    char name[65];
    uint32_t att[VGPU_MAX_RES];
    const uint8_t *st;              /* the replay stream, in the file */
} VgpuLoadCtx;
typedef struct {
    VirtioDev t;
    uint32_t cur[VGPU_CURSOR * VGPU_CURSOR];
    VgpuRes res[VGPU_MAX_RES];
    const uint8_t *data[VGPU_MAX_RES];   /* VGP1: a 3D resource's contents, in the file */
    uint8_t in3d[VGPU_MAX_RES];          /* the slot came from VGP1's 3D part (not a 2D resource) */
    uint32_t dw, dh, so[5], cx, cy, hx, hy, nctx;
    uint8_t con;
    uint64_t mem, mem3d;
    VgpuLoadCtx ctx[VGPU_MAX_CTX];
} VgpuLoad;
static void vgpu_load_free(VgpuLoad *L)
{
    if (!L) return;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) { free(L->res[i].px); free(L->res[i].back); }
    free(L);
}
/* A backing list (count, then address, start, length each), into rs:
 * every range in guest RAM, the starts contiguous. */
static int vgpu_load_back(SnapRd *r, int apply, VgpuRes *rs, VgpuLoad *L)
{
    uint32_t nb;
    if (!snap_gu32(r, &nb) || nb > VGPU_MAX_ENTRIES || (uint64_t)nb * sizeof(VgpuSeg) > VGPU_MEM_BUDGET - L->mem) return 0;
    if (nb && apply) {
        rs->back = (VgpuSeg *)malloc(nb * sizeof(VgpuSeg));
        if (!rs->back) return snap_fail("out of memory");
    }
    uint64_t total = 0;
    for (uint32_t s = 0; s < nb; s++) {
        VgpuSeg sg;
        if (!snap_gu64(r, &sg.addr) || !snap_gu64(r, &sg.start) || !snap_gu32(r, &sg.len) ||
            sg.start != total || gpa_ptr(sg.addr, sg.len) == NULL) return 0;
        total += sg.len;
        if (rs->back) rs->back[s] = sg;
    }
    rs->nback = nb; rs->back_len = total;
    L->mem += (uint64_t)nb * sizeof(VgpuSeg);
    return 1;
}
static int vgpu_load_id_free(const VgpuLoad *L, uint32_t id)
{
    for (uint32_t j = 0; j < VGPU_MAX_RES; j++) if (L->res[j].id == id) return 0;
    return 1;
}
/* VGP0's body (VGP1's too). */
static int vgpu_load_body(SnapRd *r, int apply, VgpuLoad *L)
{
    uint32_t ncur = 0, nres = 0;
    int ok = snap_get_vio(r, &L->t, &vgpu.v) && snap_gu32(r, &L->dw) && snap_gu32(r, &L->dh) &&
         snap_gu32(r, &L->so[0]) && snap_gu32(r, &L->so[1]) && snap_gu32(r, &L->so[2]) && snap_gu32(r, &L->so[3]) &&
         snap_gu32(r, &L->so[4]) && snap_gu8(r, &L->con) && snap_gu32(r, &ncur) && ncur == VGPU_CURSOR * VGPU_CURSOR;
    for (uint32_t i = 0; ok && i < ncur; i++) ok = snap_gu32(r, &L->cur[i]);
    ok = ok && snap_gu32(r, &L->cx) && snap_gu32(r, &L->cy) && snap_gu32(r, &L->hx) && snap_gu32(r, &L->hy) &&
         snap_gu32(r, &nres) && nres <= VGPU_MAX_RES && L->dw && L->dw <= VGPU_MAX_DIM && L->dh && L->dh <= VGPU_MAX_DIM;
    for (uint32_t k = 0; ok && k < nres; k++) {
        uint32_t slot, id, fmt, w, h;
        ok = snap_gu32(r, &slot) && slot < VGPU_MAX_RES && !L->res[slot].id && snap_gu32(r, &id) && id &&
             snap_gu32(r, &fmt) && snap_gu32(r, &w) && snap_gu32(r, &h) && w && h && w <= VGPU_MAX_DIM && h <= VGPU_MAX_DIM &&
             vgpu_load_id_free(L, id);   /* ids unique */
        if (!ok) break;
        VgpuRes *rs = &L->res[slot];
        uint64_t bytes = (uint64_t)w * h * 4;
        ok = vgpu_format(fmt, rs) && bytes <= VGPU_MEM_BUDGET - L->mem && bytes <= r->n - r->i;
        if (!ok) break;
        rs->id = id; rs->fmt = fmt; rs->w = w; rs->h = h;
        if (apply) {
            rs->px = (uint8_t *)malloc((size_t)bytes);
            if (!rs->px) { ok = snap_fail("out of memory"); break; }
            memcpy(rs->px, r->p + r->i, (size_t)bytes);
        }
        r->i += (size_t)bytes;
        L->mem += bytes;
        ok = vgpu_load_back(r, apply, rs, L);
    }
    return ok;
}
/* VGP1's 3D resources and contexts, checked as the guest's own commands
 * are (vgpu_create3d(), vgpu_cmd_ctx_create()), the contents' sizes
 * computed again from the format, every replay stream walked. */
static int vgpu_load_3d(SnapRd *r, int apply, VgpuLoad *L)
{
    uint32_t n3;
    uint64_t content = 0;
    char why[160];
    if (!snap_gu32(r, &n3) || n3 > VGPU_MAX_RES) return 0;
    for (uint32_t k = 0; k < n3; k++) {
        uint32_t slot, id, v[10];
        uint8_t from2d, has;
        uint64_t total;
        if (!snap_gu32(r, &slot) || slot >= VGPU_MAX_RES || L->res[slot].id || !snap_gu32(r, &id) || !id ||
            !vgpu_load_id_free(L, id)) return 0;
        for (int i = 0; i < 10; i++) if (!snap_gu32(r, &v[i])) return 0;
        if (!snap_gu8(r, &from2d) || from2d > 1) return 0;
        uint32_t target = v[0], fmt = v[1], bind = v[2], w = v[3], h = v[4], depth = v[5], arr = v[6], last = v[7], ns = v[8], fl = v[9];
        uint64_t est;
        if (target == VGPU_TARGET_BUFFER) {   /* the bounds vgpu_create3d() applies */
            if (!w || w > VGPU_BUF3D_MAX || h != 1 || depth != 1 || arr != 1 || last || ns > 1) return 0;
            est = w;
        } else {
            if (target > VGPU_TARGET_MAX || !w || !h || !depth || !arr || w > VGPU_MAX_DIM || h > VGPU_MAX_DIM ||
                depth > VGPU_MAX_DIM || arr > 4096 || last > 14 || ns > 64) return 0;
            est = (uint64_t)w * h * depth * arr * 4;
        }
        if (est > VGPU_MEM3D_BUDGET - L->mem3d) return 0;
        VgpuRes *rs = &L->res[slot];
        rs->id = id; rs->is3d = 1; rs->from2d = from2d; rs->target = target; rs->fmt3d = fmt; rs->bind = bind;
        rs->w = w; rs->h = h; rs->depth = depth; rs->array_size = arr; rs->last_level = last; rs->samples = ns; rs->flags = fl;
        rs->est = est;
        if (vgpu_format(fmt, rs)) rs->fmt = fmt;
        L->mem3d += est;
        if (!vgpu_load_back(r, apply, rs, L)) return 0;
        int want;
        uint64_t need;
        if (!snap_gu8(r, &has) || !snap_gu64(r, &total)) return 0;
        if (vgpu_res_pieces(rs, &want, &need, NULL, NULL, why, sizeof why) != 1 || has != want || total != need ||
            total > VGPU_SNAP3D_MAX - content || total > r->n - r->i) return 0;
        L->data[slot] = r->p + r->i;
        L->in3d[slot] = 1;
        r->i += (size_t)total;
        content += total;
    }
    if (!snap_gu32(r, &L->nctx) || L->nctx > VGPU_MAX_CTX) return 0;
    uint64_t sbytes = 0;
    for (uint32_t c = 0; c < L->nctx; c++) {
        VgpuLoadCtx *x = &L->ctx[c];
        uint32_t nl;
        if (!snap_gu32(r, &x->id) || !x->id || !snap_gu32(r, &nl) || nl > 64 || !snap_get(r, x->name, nl)) return 0;
        x->name[nl] = 0;
        for (uint32_t j = 0; j < c; j++) if (L->ctx[j].id == x->id) return 0;
        if (!snap_gu32(r, &x->natt) || x->natt > VGPU_MAX_RES) return 0;
        uint8_t seen[VGPU_MAX_RES / 8];
        memset(seen, 0, sizeof seen);
        for (uint32_t j = 0; j < x->natt; j++) {   /* each a 3D resource of this snapshot, named once */
            uint32_t q;
            if (!snap_gu32(r, &x->att[j]) || !x->att[j]) return 0;
            for (q = 0; q < VGPU_MAX_RES && L->res[q].id != x->att[j]; q++) {}
            if (q == VGPU_MAX_RES || !L->res[q].is3d || (seen[q / 8] >> (q % 8) & 1)) return 0;
            seen[q / 8] |= (uint8_t)(1u << (q % 8));
        }
        if (!snap_gu32(r, &x->stn) || x->stn > r->n - r->i || x->stn > VGPU_RP_BYTES - sbytes ||
            !vrp_stream_check(r->p + r->i, x->stn)) return 0;
        x->st = r->p + r->i;
        r->i += x->stn;
        sbytes += x->stn;
    }
    (void)apply;
    return 1;
}
/* The scanout and cursor within what the commands allow. */
static int vgpu_load_final(const VgpuLoad *L)
{
    if (L->so[0]) {   /* inside its resource, as vgpu_cmd_scanout() requires */
        const VgpuRes *sr = NULL;
        for (uint32_t j = 0; j < VGPU_MAX_RES; j++) if (L->res[j].id == L->so[0]) sr = &L->res[j];
        if (!sr || !L->so[3] || !L->so[4] || (uint64_t)L->so[1] + L->so[3] > sr->w || (uint64_t)L->so[2] + L->so[4] > sr->h)
            return 0;
        if (sr->is3d && (!sr->fmt || sr->target != VGPU_TARGET_2D || sr->array_size != 1 || sr->depth != 1)) return 0;
    }
    return (int32_t)L->cx >= -VGPU_CURSOR && (int32_t)L->cx <= (int32_t)VGPU_MAX_DIM &&
           (int32_t)L->cy >= -VGPU_CURSOR && (int32_t)L->cy <= (int32_t)VGPU_MAX_DIM && L->hx < VGPU_CURSOR && L->hy < VGPU_CURSOR;
}
static int vgpu_piece_write(void *arg, const VgpuRes *r, uint32_t level, uint32_t z, uint32_t w, uint32_t h,
                            uint32_t stride, uint32_t lstride, uint64_t bytes)
{
    const uint8_t **at = (const uint8_t **)arg;
    /* the renderer only reads buf for a write (host_gpu3d.h res_io) */
    int rc = gpu3d_backend->res_io(r->id, 1, level, 0, 0, z, w, h, 1, stride, lstride, (void *)(uintptr_t)*at, (size_t)bytes);
    *at += bytes;
    return !rc;
}
/* VGP1 applied (under the lock, after vgpu_load_apply()): the 3D resources
 * made again with their backing and contents, then the contexts with their
 * resources and replay streams. A renderer refusal is logged and that part
 * of the guest's 3D left broken; the rest loads. */
static void vgpu_load_apply_3d(VgpuLoad *L)
{
    char why[160];
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
        VgpuRes *rs = &vgpu.res[i];
        /* only the 3D part's resources: the 2D ones vgpu_snap_to_renderer()
         * already made (and counted), and they have no contents here
         * (found by the fuzzer: made twice, uploaded from no buffer) */
        if (!rs->id || !rs->is3d || !L->in3d[i]) continue;
        vgpu.mem3d_used += rs->est;
        if (gpu3d_backend->res_create(rs->id, rs->target, rs->fmt3d, rs->bind, rs->w, rs->h, rs->depth, rs->array_size,
                                      rs->last_level, rs->samples, rs->flags)) {
            vlog(LOG_WARN, "virtio-gpu: snapshot load: the renderer refused 3D resource %u (target %u, format %u)\n",
                 rs->id, rs->target, rs->fmt3d);
            continue;
        }
        int has;
        uint64_t total;
        const uint8_t *at = L->data[i];
        if (vgpu_res_pieces(rs, &has, &total, NULL, NULL, why, sizeof why) == 1 && has &&
            vgpu_res_pieces(rs, &has, &total, vgpu_piece_write, &at, why, sizeof why) != 1)
            vlog(LOG_WARN, "virtio-gpu: snapshot load: 3D resource %u: its contents could not be uploaded\n", rs->id);
        if (rs->nback) {
            Gpu3dIov *iov = (Gpu3dIov *)malloc((size_t)rs->nback * sizeof *iov);
            int rc = -1;
            if (iov) {
                for (uint32_t k = 0; k < rs->nback; k++) { iov[k].base = gpa_ptr(rs->back[k].addr, rs->back[k].len); iov[k].len = rs->back[k].len; }
                rc = gpu3d_backend->res_attach(rs->id, iov, rs->nback);
                free(iov);
            }
            if (rc) vlog(LOG_WARN, "virtio-gpu: snapshot load: 3D resource %u: its backing was not handed over\n", rs->id);
        }
    }
    VgpuRes *so = vgpu.so_res ? vgpu_find(vgpu.so_res) : NULL;
    if (so && so->is3d) {   /* the scanout's staging pixels, read back as RESOURCE_FLUSH does */
        uint64_t bytes = (uint64_t)so->w * so->h * 4;
        if (bytes <= VGPU_MEM_BUDGET - vgpu.mem_used && (so->px = (uint8_t *)calloc(1, (size_t)bytes)) != NULL) {
            vgpu.mem_used += bytes;
            if (gpu3d_backend->read_rect(so->id, 0, 0, so->w, so->h, so->px)) memset(so->px, 0, (size_t)bytes);
        }
    }
    for (uint32_t c = 0; c < L->nctx; c++) {
        const VgpuLoadCtx *x = &L->ctx[c];
        vgpu.ctx[c] = x->id;
        memcpy(vgpu.ctx_name[c], x->name, sizeof x->name);
        vgpu.rp[c] = vrp_new();
        if (gpu3d_backend->ctx_create(x->id, x->name, 0)) {
            vlog(LOG_WARN, "virtio-gpu: snapshot load: the renderer refused 3D context %u\n", x->id);
            vrp_broken(vgpu.rp[c], "the renderer refused it at the last snapshot load");
            continue;
        }
        for (uint32_t j = 0; j < x->natt; j++) {
            VgpuRes *r = vgpu_find(x->att[j]);
            uint32_t slot = (uint32_t)(r - vgpu.res);
            if (gpu3d_backend->ctx_attach_res(x->id, r->id) == 0) vgpu.ctx_att[c][slot / 8] |= (uint8_t)(1u << (slot % 8));
        }
        uint32_t *st = (uint32_t *)malloc(x->stn ? x->stn : 4);   /* word-aligned for the renderer */
        if (!st) { vrp_broken(vgpu.rp[c], "out of memory at the last snapshot load"); continue; }
        memcpy(st, x->st, x->stn);
        if (gpu3d_backend->submit(x->id, st, x->stn)) {
            vlog(LOG_WARN, "virtio-gpu: snapshot load: the renderer refused 3D context %u's saved state\n", x->id);
            vrp_broken(vgpu.rp[c], "the renderer refused its saved state at the last snapshot load");
        } else vrp_record(vgpu.rp[c], st, x->stn / 4);   /* the record again, for the next snapshot */
        free(st);
    }
}
/* Applied under the lock: everything the device holds now dropped, the
 * snapshot's state in its place (the 2D resources made in the renderer
 * when it runs). */
static void vgpu_load_apply(VgpuLoad *L)
{
    vgpu_async_drop();
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) vgpu_free(&vgpu.res[i]);
    for (uint32_t i = 0; i < VGPU_MAX_CTX; i++) {
        if (vgpu.ctx[i] && vgpu_3d_on()) gpu3d_backend->ctx_destroy(vgpu.ctx[i]);
        vgpu.ctx[i] = 0;
        vgpu.ctx_capset[i] = 0;
        vrp_free(vgpu.rp[i]);
        vgpu.rp[i] = NULL;
        memset(vgpu.ctx_att[i], 0, sizeof vgpu.ctx_att[i]);
    }
    vgpu.mem3d_used = 0;
    snap_vio_apply(&vgpu.v, &L->t);
    memcpy(vgpu.res, L->res, VGPU_MAX_RES * sizeof *L->res);
    memset(L->res, 0, VGPU_MAX_RES * sizeof *L->res);   /* now vgpu's */
    vgpu.mem_used = L->mem;
    if (vgpu_3d_on()) vgpu_snap_to_renderer();   /* -gpu3d on: the 2D resources the renderer's again */
    vgpu.disp_w = L->dw; vgpu.disp_h = L->dh;
    vgpu.so_res = L->so[0]; vgpu.so_x = L->so[1]; vgpu.so_y = L->so[2]; vgpu.so_w = L->so[3]; vgpu.so_h = L->so[4];
    vgpu.cur_on = L->con; memcpy(vgpu.cur_px, L->cur, sizeof vgpu.cur_px);
    vgpu.cur_x = (int32_t)L->cx; vgpu.cur_y = (int32_t)L->cy; vgpu.cur_hx = (int32_t)L->hx; vgpu.cur_hy = (int32_t)L->hy;
}
static void vgpu_load_done(void)
{
    display_mark_dirty(0, 0, (int)vgpu.disp_w, (int)vgpu.disp_h);
    vgpu.more = 3;   /* commands the saved machine may have left waiting: vgpu_poll() looks */
}
/* vgpu_snap_ok(): -gpu3d venus takes no snapshot, so none was taken with it */
#define VGPU_SNAP_NOVENUS "the snapshot was taken without -gpu3d venus, whose GPU is laid out otherwise: start this VM with -gpu3d on (or off) to load it"
int snap_load_vgpu(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_vga_virtio != 0)) return snap_fail("the snapshot was taken with -vga %s; this machine has the other", present ? "virtio" : "std");
    if (!present) return 1;
    if (g_gpu3d == 2) return snap_fail(VGPU_SNAP_NOVENUS);
    VgpuLoad *L = (VgpuLoad *)calloc(1, sizeof *L);
    if (!L) return snap_fail("out of memory");
    int ok = vgpu_load_body(r, apply, L) && vgpu_load_final(L);
    if (ok && apply) {
        LOCK();
        vgpu_load_apply(L);   /* a snapshot without VGP1 never holds 3D (vgpu_3d_active) */
        vgpu_load_done();
        UNLOCK();
    }
    vgpu_load_free(L);
    return ok;
}
int snap_load_vgpu1(SnapRd *r, int apply)
{
    uint32_t layout;
    uint8_t present;
    if (!snap_gu32(r, &layout) || !snap_gu8(r, &present)) return 0;
    if (layout != VGPU_SNAP1_LAYOUT) return snap_fail("the snapshot's 3D GPU state is in layout %u; this vslop reads %u", layout, VGPU_SNAP1_LAYOUT);
    if (!present || !g_vga_virtio) return snap_fail("the snapshot was taken with -vga virtio; this machine has the other");
    if (g_gpu3d == 2) return snap_fail(VGPU_SNAP_NOVENUS);
    if (!vgpu_3d_on() || !gpu3d_backend->res_io)
        return snap_fail("the snapshot holds the guest's 3D GPU state: start this VM with -gpu3d on, on a host that can render it");
    VgpuLoad *L = (VgpuLoad *)calloc(1, sizeof *L);
    if (!L) return snap_fail("out of memory");
    int ok = vgpu_load_body(r, apply, L) && vgpu_load_3d(r, apply, L) && vgpu_load_final(L);
    if (ok && apply) {
        LOCK();
        vgpu_load_apply(L);
        vgpu_load_apply_3d(L);
        vgpu_load_done();
        UNLOCK();
    }
    vgpu_load_free(L);
    return ok;
}
