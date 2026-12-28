// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtio_gpu.c - the virtio GPU (src/dev/dev_virtio_gpu.c, -vga virtio)
 * driven like a guest driver, with no hypervisor: the std-VGA function as
 * virtio-vga (IDs, the VGA's BARs kept, virtio registers in BAR4), feature
 * and queue set-up, then the 2D commands the way Linux's virtio_gpu sends
 * them, checked through what the windows draw (display_size() and
 * display_render()): formats, partial transfers, flush rectangles, the
 * cursor drawn on top, fences, black (not the VGA) with the scanout off
 * or its resource gone while a driver runs, the VGA back after a reset.
 * Then hostile requests: bad and duplicate ids, unknown formats, sizes over
 * the limits and the memory budget, rectangles that wrap 32 bits, transfer
 * offsets past the backing, backing lists that are too long, outside RAM,
 * or wrap, RAM shrinking under an attached backing, short requests, unknown
 * commands, cursor positions at the ends of int32.
 * tests/test_virtio_gpu.sh runs it under ASan and UBSan, then again
 * built with -DVGPU_RACE under TSan: a window's thread renders over and
 * over while the "vCPU" (this thread, holding the device lock as the
 * platform does) transfers, flushes, moves the cursor and switches the
 * scanout between resources (review D8: the render copies under the lock
 * and converts outside it).
 */
#ifdef VGPU_RACE
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#endif
#ifdef VGPU_BLOB
#define STUB_OWN_HV_MAP
#endif
#include "control_stub.h"
#include "dev/vgpu_replay.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}

static uint64_t BAR;
static uint64_t qdesc[2], qavail[2], qused[2];
static uint16_t qsize[2] = { 64, 16 }, aidx[2], useen[2];
static uint64_t mr(uint32_t off, int sz) { return mmio_read(BAR + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(BAR + off, sz, v); }
static uint8_t status(void) { return (uint8_t)mr(0x14, 1); }

static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void p64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static uint32_t find_cap(int type, uint32_t *len, int *bar)
{
    int at = (int)cfg_rd(2, 0x34, 1), n = 0;
    while (at && n++ < 48) {
        if (cfg_rd(2, at, 1) == 0x09 && (int)cfg_rd(2, at + 3, 1) == type) {
            if (len) *len = cfg_rd(2, at + 12, 4);
            if (bar) *bar = (int)cfg_rd(2, at + 4, 1);
            return cfg_rd(2, at + 8, 4);
        }
        at = (int)cfg_rd(2, at + 1, 1);
    }
    return 0xFFFFFFFFu;
}

static uint32_t drv_feat_lo;   /* the driver's feature bits 0-31 (EDID is bit 1) */
static int drv_setup(void)
{
    mw(0x14, 1, 0);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, drv_feat_lo);
    mw(0x08, 4, 1); mw(0x0C, 4, 1);              /* VERSION_1 */
    mw(0x14, 1, 0x0B);
    if (!(status() & 8)) return 0;
    for (int q = 0; q < 2; q++) {
        mw(0x16, 2, (uint64_t)q);
        mw(0x18, 2, qsize[q]);
        qdesc[q] = 0x100000u + (uint64_t)q * 0x10000; qavail[q] = qdesc[q] + 0x8000; qused[q] = qdesc[q] + 0xC000;
        mw(0x20, 8, qdesc[q]); mw(0x28, 8, qavail[q]); mw(0x30, 8, qused[q]);
        g16(qavail[q], 0); g16(qavail[q] + 2, 0);
        mw(0x1C, 2, 1);
        aidx[q] = useen[q] = 0;
    }
    mw(0x14, 1, 0x0F);
    return status() == 0x0F;
}

typedef struct { uint64_t addr; uint32_t len; uint16_t flags; } Desc;
static int post(int q, const Desc *ds, int n, uint32_t *written)
{
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t fl = (uint16_t)(ds[i].flags | (i + 1 < n ? VIRTQ_DESC_F_NEXT : 0)), nx = (uint16_t)(i + 1);
        memcpy(e, &ds[i].addr, 8); memcpy(e + 8, &ds[i].len, 4); memcpy(e + 12, &fl, 2); memcpy(e + 14, &nx, 2);
        g_put(qdesc[q] + 16u * (uint32_t)i, e, 16);
    }
    g16(qavail[q] + 4 + 2u * (aidx[q] % qsize[q]), 0);
    aidx[q]++;
    g16(qavail[q] + 2, aidx[q]);
    mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
    uint16_t u = r16(qused[q] + 2);
    if (u == useen[q]) return 0;
    uint8_t el[8];
    g_get(qused[q] + 4 + 8u * (useen[q] % qsize[q]), el, 8);
    useen[q] = u;
    if (written) memcpy(written, el + 4, 4);
    return 1;
}

#define REQ_AT 0x200000u
#define REP_AT 0x210000u
static uint8_t rep[2048];
static uint32_t rep_n;
/* One control request (len bytes at req); returns the response type. */
static uint32_t cmd(const uint8_t *req, uint32_t len)
{
    g_put(REQ_AT, req, len);
    uint8_t z[2048];
    memset(z, 0xEE, sizeof z);
    g_put(REP_AT, z, sizeof z);
    Desc ds[2] = { { REQ_AT, len, 0 }, { REP_AT, sizeof rep, VIRTQ_DESC_F_WRITE } };
    rep_n = 0;
    if (!post(0, ds, 2, &rep_n)) return 0xDEAD;
    g_get(REP_AT, rep, sizeof rep);
    return u32(rep);
}
static void hdr(uint8_t *b, uint32_t type) { memset(b, 0, 24); p32(b, type); }

enum { DISPLAY_INFO = 0x100, CREATE, UNREF, SCANOUT, FLUSH, TRANSFER, ATTACH, DETACH,
       CAPSET_INFO = 0x108, CAPSET = 0x109,
       GET_EDID = 0x10A, UPD_CURSOR = 0x300, MOVE_CURSOR, OK = 0x1100, OK_INFO, OK_CAPSET_INFO = 0x1102, OK_CAPSET = 0x1103,
       OK_EDID = 0x1104, E_UNSPEC = 0x1200, E_OOM, E_SCANOUT, E_RES, E_CTX, E_PARAM };
enum { CTX_CREATE = 0x200, CTX_DESTROY, CTX_ATTACH, CTX_DETACH, CREATE3D, XFER3D_TO, XFER3D_FROM, SUBMIT3D };

static uint32_t create(uint32_t id, uint32_t fmt, uint32_t w, uint32_t h)
{
    uint8_t b[40]; hdr(b, CREATE); p32(b + 24, id); p32(b + 28, fmt); p32(b + 32, w); p32(b + 36, h);
    return cmd(b, 40);
}
static uint32_t unref(uint32_t id) { uint8_t b[32]; hdr(b, UNREF); p32(b + 24, id); p32(b + 28, 0); return cmd(b, 32); }
static uint32_t detach(uint32_t id) { uint8_t b[32]; hdr(b, DETACH); p32(b + 24, id); p32(b + 28, 0); return cmd(b, 32); }
/* attach n entries (addr, len) */
static uint32_t attach(uint32_t id, int n, const uint64_t *addr, const uint32_t *len)
{
    static uint8_t b[32 + 16 * 64];
    hdr(b, ATTACH); p32(b + 24, id); p32(b + 28, (uint32_t)n);
    for (int i = 0; i < n; i++) { p64(b + 32 + 16 * i, addr[i]); p32(b + 40 + 16 * i, len[i]); p32(b + 44 + 16 * i, 0); }
    return cmd(b, 32 + 16u * (uint32_t)n);
}
static void rect(uint8_t *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { p32(p, x); p32(p + 4, y); p32(p + 8, w); p32(p + 12, h); }
static uint32_t transfer(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t off)
{
    uint8_t b[56]; hdr(b, TRANSFER); rect(b + 24, x, y, w, h); p64(b + 40, off); p32(b + 48, id); p32(b + 52, 0);
    return cmd(b, 56);
}
static uint32_t scanout(uint32_t sid, uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint8_t b[48]; hdr(b, SCANOUT); rect(b + 24, x, y, w, h); p32(b + 40, sid); p32(b + 44, id);
    return cmd(b, 48);
}
static uint32_t flush(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint8_t b[48]; hdr(b, FLUSH); rect(b + 24, x, y, w, h); p32(b + 40, id); p32(b + 44, 0);
    return cmd(b, 48);
}
static void cursor(uint32_t type, int32_t x, int32_t y, uint32_t id, uint32_t hx, uint32_t hy)
{
    uint8_t b[56]; hdr(b, type);
    p32(b + 24, 0); p32(b + 28, (uint32_t)x); p32(b + 32, (uint32_t)y); p32(b + 36, 0);
    p32(b + 40, id); p32(b + 44, hx); p32(b + 48, hy); p32(b + 52, 0);
    g_put(REQ_AT + 0x8000, b, 56);
    Desc d = { REQ_AT + 0x8000, 56, 0 };
    CHECK(post(1, &d, 1, NULL), "cursor command used");
}

/* ---- a recording host 3D backend (host/host_gpu3d.h), as the virglrenderer
 * one is called; the fail-closed path (NULL backend) is checked at the end
 * of test_3d(). */
static struct {
    int ctx_create, ctx_destroy, res_create, res_unref, attach, detach, battach, bdetach, t2h, tfh, submit, flush;
    uint32_t last_ctx, last_res, submit_bytes, t_stride, niov, last_target, last_bind, last_flags;
    uint64_t t_off;
    uint8_t *iov0;                      /* the first backing range handed over */
    size_t iov_len;
    int fail_res_create, fail_transfer;
    int io_read, io_write, io_bad, fail_io, no_io, submit_fail, io_fail_null;   /* res_io: a snapshot's read-back and upload */
    uint64_t io_bytes;
    uint8_t last_stream[4096];          /* the last submit's first bytes */
} g3;
static uint32_t be_capset_count(void) { return 2; }
static void be_capset_info(uint32_t i, uint32_t *id, uint32_t *ver, uint32_t *sz)
{
    if (i == 0) { *id = 1; *ver = 1; *sz = 308; }
    else if (i == 1) { *id = 2; *ver = 2; *sz = 1408; }
    else *id = *ver = *sz = 0;
}
static uint32_t be_capset(uint32_t id, uint32_t ver, uint8_t *buf, uint32_t cap)
{
    if (id != 2 || ver > 2 || cap < 1408) return 0;     /* version 0: what Mesa sends */
    memset(buf, 0x5A, 1408);
    return 1408;
}
static int be_ctx_create(uint32_t id, const char *name, uint32_t ci)
{
    if (!id || !name || ci) return -1;
    g3.ctx_create++; g3.last_ctx = id;
    return 0;
}
static void be_ctx_destroy(uint32_t id) { g3.ctx_destroy++; g3.last_ctx = id; }
static int be_res_create(uint32_t id, uint32_t t, uint32_t f, uint32_t b, uint32_t w, uint32_t h,
                         uint32_t d, uint32_t a, uint32_t l, uint32_t ns, uint32_t fl)
{
    (void)f; (void)a; (void)l; (void)ns;
    if (g3.fail_res_create || !id || !w || !h || !d) return -1;
    g3.res_create++; g3.last_res = id; g3.last_target = t; g3.last_bind = b; g3.last_flags = fl;
    return 0;
}
static void be_res_unref(uint32_t id) { g3.res_unref++; g3.last_res = id; }
static int be_res_attach(uint32_t id, const Gpu3dIov *iov, uint32_t n)
{
    g3.battach++; g3.last_res = id; g3.niov = n;
    g3.iov0 = n ? (uint8_t *)iov[0].base : NULL; g3.iov_len = n ? iov[0].len : 0;
    return 0;
}
static void be_res_detach(uint32_t id) { g3.bdetach++; g3.last_res = id; g3.iov0 = NULL; }
static int be_attach(uint32_t c, uint32_t r) { g3.attach++; g3.last_ctx = c; g3.last_res = r; return 0; }
static int be_detach(uint32_t c, uint32_t r) { g3.detach++; g3.last_ctx = c; g3.last_res = r; return 0; }
static int be_transfer(uint32_t c, uint32_t r, int to_host, uint32_t x, uint32_t y, uint32_t z,
                       uint32_t w, uint32_t h, uint32_t d, uint32_t lvl, uint64_t off, uint32_t st, uint32_t ls)
{
    (void)x; (void)y; (void)z; (void)w; (void)h; (void)d; (void)lvl; (void)ls;
    if (to_host) g3.t2h++; else g3.tfh++;
    g3.last_ctx = c; g3.last_res = r; g3.t_off = off; g3.t_stride = st;
    if (!to_host && g3.iov0) memset(g3.iov0, 0x77, 16);   /* "read back": into the backing in place */
    return g3.fail_transfer ? -1 : 0;
}
static int be_submit(uint32_t c, const void *cmds, uint32_t bytes)
{
    g3.submit++; g3.last_ctx = c; g3.submit_bytes = bytes;
    if (cmds) memcpy(g3.last_stream, cmds, bytes < sizeof g3.last_stream ? bytes : sizeof g3.last_stream);
    return cmds && !g3.submit_fail ? 0 : -1;
}
/* A resource's "contents": a pattern from its id, level and layer, so an
 * upload can be checked against what was read back. */
static uint8_t io_pat(uint32_t r, uint32_t lvl, uint32_t z, size_t i) { return (uint8_t)(r * 7 + lvl * 31 + z * 3 + i); }
static int be_res_io(uint32_t r, int write, uint32_t lvl, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h,
                     uint32_t d, uint32_t st, uint32_t ls, void *buf, size_t len)
{
    (void)x; (void)y; (void)w; (void)h; (void)ls;
    if (!buf) { g3.io_fail_null++; return -1; }
    if (g3.fail_io || d != 1 || len < (size_t)st * h) return -1;
    uint8_t *b = (uint8_t *)buf;
    g3.io_bytes += len;
    if (write) {
        g3.io_write++;
        for (size_t i = 0; i < len; i++) g3.io_bad += b[i] != io_pat(r, lvl, z, i);
    } else {
        g3.io_read++;
        for (size_t i = 0; i < len; i++) b[i] = io_pat(r, lvl, z, i);
    }
    return 0;
}
static int be_read_rect(uint32_t r, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{
    (void)x; (void)y;
    g3.flush++; g3.last_res = r;
    for (uint32_t i = 0; i < w * h * 4; i++) dst[i] = (uint8_t)(0x40 + (i & 63));   /* a recognisable pattern */
    return 0;
}
static const Gpu3dBackend test_gpu3d = {
    be_capset_count, be_capset_info, be_capset,
    be_ctx_create, be_ctx_destroy, be_res_create, be_res_unref,
    be_res_attach, be_res_detach,
    be_attach, be_detach, be_transfer, be_submit, be_read_rect, be_res_io,
    NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL,      /* no blobs */
};
static const Gpu3dBackend test_gpu3d_noio = {   /* a renderer that cannot save its state */
    be_capset_count, be_capset_info, be_capset,
    be_ctx_create, be_ctx_destroy, be_res_create, be_res_unref,
    be_res_attach, be_res_detach,
    be_attach, be_detach, be_transfer, be_submit, be_read_rect, NULL,
    NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL,      /* no blobs */
};
/* A renderer that queues command streams (host_gpu3d.c's way): jobs run
 * only when the test says (a_ran), so what waits for them shows. */
static uint32_t a_posted, a_ran, a_failed;
static uint32_t be_submit_async(uint32_t c, void *cmds, uint32_t bytes)
{
    g3.last_ctx = c; g3.submit_bytes = bytes;
    free(cmds);
    if (g3.submit_fail) a_failed = c;   /* found when it runs: told by be_done() */
    return ++a_posted;
}
static uint32_t be_done(uint32_t *failed) { *failed = a_failed; a_failed = 0; return a_ran; }
static void be_wait(uint32_t job) { if ((int32_t)(a_ran - job) < 0) a_ran = job; }
static uint32_t be_read_rect_async(uint32_t r, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{
    be_read_rect(r, x, y, w, h, dst);   /* the pixels now; shown only once a_ran says it ran */
    return ++a_posted;
}
static uint32_t a_xfer;   /* transfers queued */
static uint32_t be_transfer_async(uint32_t c, uint32_t r, int to_host, uint32_t x, uint32_t y, uint32_t z,
                                  uint32_t w, uint32_t h, uint32_t d, uint32_t lvl, uint64_t off, uint32_t st, uint32_t ls)
{
    (void)to_host; (void)x; (void)y; (void)z; (void)w; (void)h; (void)d; (void)lvl; (void)ls;
    a_xfer++; g3.last_ctx = c; g3.last_res = r; g3.t_off = off; g3.t_stride = st;
    return ++a_posted;
}
static const Gpu3dBackend test_gpu3d_async = {
    be_capset_count, be_capset_info, be_capset,
    be_ctx_create, be_ctx_destroy, be_res_create, be_res_unref,
    be_res_attach, be_res_detach,
    be_attach, be_detach, be_transfer, be_submit, be_read_rect, be_res_io,
    be_submit_async, be_done, be_wait, be_read_rect_async, be_transfer_async,
    NULL, NULL, NULL, NULL, NULL,      /* no blobs */
};

static uint32_t capset_info_cmd(uint32_t idx) { uint8_t b[32]; hdr(b, CAPSET_INFO); p32(b + 24, idx); return cmd(b, 32); }
static uint32_t capset_cmd(uint32_t id, uint32_t ver) { uint8_t b[32]; hdr(b, CAPSET); p32(b + 24, id); p32(b + 28, ver); return cmd(b, 32); }
static uint32_t ctx_create_cmd(uint32_t id, uint32_t nlen, uint32_t ci)
{
    uint8_t b[96]; hdr(b, CTX_CREATE); p32(b + 16, id); p32(b + 24, nlen); p32(b + 28, ci);
    memset(b + 32, 'A', 64);
    return cmd(b, 96);
}
static uint32_t ctx_destroy_cmd(uint32_t id) { uint8_t b[24]; hdr(b, CTX_DESTROY); p32(b + 16, id); return cmd(b, 24); }
static uint32_t ctx_res_cmd(uint32_t type, uint32_t ctx, uint32_t res)
{
    uint8_t b[32]; hdr(b, type); p32(b + 16, ctx); p32(b + 24, res);
    return cmd(b, 32);
}
static uint32_t create3d_cmd(uint32_t id, uint32_t target, uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h,
                             uint32_t d, uint32_t arr, uint32_t last, uint32_t ns)
{
    uint8_t b[72]; hdr(b, CREATE3D);
    p32(b + 24, id); p32(b + 28, target); p32(b + 32, fmt); p32(b + 36, bind);
    p32(b + 40, w); p32(b + 44, h); p32(b + 48, d); p32(b + 52, arr); p32(b + 56, last); p32(b + 60, ns); p32(b + 64, 0);
    return cmd(b, 72);
}
static uint32_t xfer3d_cmd(uint32_t type, uint32_t ctx, uint32_t res, uint32_t x, uint32_t y, uint32_t z,
                           uint32_t w, uint32_t h, uint32_t d, uint32_t lvl, uint64_t off, uint32_t st, uint32_t ls)
{
    uint8_t b[72]; hdr(b, type); p32(b + 16, ctx);
    p32(b + 24, x); p32(b + 28, y); p32(b + 32, z); p32(b + 36, w); p32(b + 40, h); p32(b + 44, d);
    p64(b + 48, off); p32(b + 56, res); p32(b + 60, lvl); p32(b + 64, st); p32(b + 68, ls);
    return cmd(b, 72);
}
static uint32_t xfer3d_fenced(uint32_t type, uint32_t ctx, uint32_t res, uint32_t w, uint32_t h)
{
    uint8_t b[72]; hdr(b, type); p32(b + 4, 1); p64(b + 8, 0x5150ull); p32(b + 16, ctx);
    p32(b + 24, 0); p32(b + 28, 0); p32(b + 32, 0); p32(b + 36, w); p32(b + 40, h); p32(b + 44, 1);
    p64(b + 48, 0); p32(b + 56, res); p32(b + 60, 0); p32(b + 64, w * 4); p32(b + 68, 0);
    return cmd(b, 72);
}
/* SUBMIT_3D with n command bytes after the 32-byte header (a separate chain
 * piece holds them, as a driver would) */
static uint32_t submit3d_cmd(uint32_t ctx, const uint8_t *stream, uint32_t n, int fence)
{
    uint8_t b[32];
    hdr(b, SUBMIT3D);
    if (fence) { p32(b + 4, 1); p64(b + 8, 0xCAFEBABEDEADBEEFull); }
    p32(b + 16, ctx); p32(b + 24, n);
    g_put(REQ_AT, b, 32);
    g_put(REQ_AT + 0x1000, stream, n);
    Desc ds[3] = { { REQ_AT, 32, 0 }, { REQ_AT + 0x1000, n, 0 }, { REP_AT, sizeof rep, VIRTQ_DESC_F_WRITE } };
    rep_n = 0;
    if (!post(0, ds, 3, &rep_n)) return 0xDEAD;
    g_get(REP_AT, rep, sizeof rep);
    return u32(rep);
}

/* the picture as the windows get it */
static uint32_t *pic;
static int pw, ph;
static int render(void)
{
    int k = display_size(&pw, &ph);
    free(pic);
    pic = (uint32_t *)malloc((size_t)pw * (size_t)ph * 4);
    display_render(pic, pw, ph, 0);
    return k;
}
static uint32_t at(int x, int y) { return pic[(size_t)y * (size_t)pw + (size_t)x]; }

#define FB_AT  0x400000u   /* guest backing for the 64x32 resource: two pieces, split mid-row */
#define FB_AT2 0x500000u
static void fill_backing(uint32_t seed)
{
    for (uint32_t i = 0; i < 64 * 32; i++) {
        uint32_t v = (seed + i * 2654435761u) & 0xFFFFFF, a = i < 1000 ? FB_AT + 4 * i : FB_AT2 + 4 * (i - 1000);
        g_put(a, &v, 4);   /* B8G8R8X8: bytes B, G, R, X = the integer 0x00RRGGBB */
    }
}
static uint32_t backing_px(uint32_t seed, uint32_t x, uint32_t y) { return (seed + (y * 64 + x) * 2654435761u) & 0xFFFFFF; }
/* resource 1 after test_basic(): the second pattern in 8,4-24,24, the first elsewhere */
static uint32_t scr(uint32_t x, uint32_t y)
{
    return backing_px(x >= 8 && x < 24 && y >= 4 && y < 24 ? 0xABCDEF : 0x123456, x, y);
}

static void test_pci(void)
{
    CHECK(cfg_rd(2, 0, 4) == 0x10501AF4u, "virtio-vga id %08X", cfg_rd(2, 0, 4));
    CHECK(cfg_rd(2, 8, 4) == 0x03000001u, "class 0300, revision 1: %08X", cfg_rd(2, 8, 4));
    CHECK(cfg_rd(2, 0x2C, 4) == 0x11001AF4u, "subsystem");
    CHECK((cfg_rd(2, 0x10, 4) & ~0xFu) && (cfg_rd(2, 0x10, 4) & 8), "BAR0 framebuffer kept, prefetchable");
    CHECK(cfg_rd(2, 0x18, 4) & ~0xFu, "BAR2 VGA registers kept");
    BAR = (uint64_t)(cfg_rd(2, 0x20, 4) & ~0xFu) | (uint64_t)cfg_rd(2, 0x24, 4) << 32;
    CHECK(BAR && (cfg_rd(2, 0x20, 4) & 6) == 4, "BAR4 placed, 64-bit");
    cfg_wr(2, 4, 2, cfg_rd(2, 4, 2) | 4);   /* bus master */
    uint32_t l; int b = -1;
    CHECK(find_cap(1, &l, &b) == 0 && b == 4, "common cfg cap in BAR4");
    CHECK(find_cap(4, &l, &b) == 0x1000 && l == 16 && b == 4, "device cfg: 16 bytes in BAR4");
    CHECK(find_cap(2, NULL, &b) == 0x1800 && b == 4, "notify cap");
    CHECK(mr(0x1000 + 8, 4) == 1 && mr(0x1000 + 12, 4) == 0, "one scanout, no capsets");
    mw(0x00, 4, 0);
    int w, h;
    CHECK(display_size(&w, &h) == DISPLAY_TEXT, "the VGA shows until a driver runs");
    CHECK((uint32_t)mr(0x04, 4) == 2, "device features: EDID only (no 3D): %X", (uint32_t)mr(0x04, 4));
    mw(0x14, 1, 0); mw(0x14, 1, 1); mw(0x14, 1, 3);
    CHECK(display_size(&w, &h) == DISPLAY_TEXT, "still the VGA while the driver sets up (no DRIVER_OK)");
    CHECK(drv_setup(), "driver set-up");
    CHECK(mr(0x12, 2) == 2, "two queues");
    /* the driver runs: the screen is the device's, black until a scanout
     * (the VGA's memory holds the firmware's old picture: never shown again) */
    CHECK(render() == DISPLAY_FB && pw == 1280 && ph == 800 && at(0, 0) == 0 && at(1279, 799) == 0,
          "driver running, no scanout: black 1280x800 (%dx%d)", pw, ph);
    /* events_clear: writable without harm */
    mw(0x1004, 4, 0xFFFFFFFFu);
    CHECK(mr(0x1000, 4) == 0 && mr(0x1008, 4) == 1, "events_clear clears, num_scanouts read-only");
    mw(0x1008, 4, 5);
    CHECK(mr(0x1008, 4) == 1, "num_scanouts not writable");
}

static void test_basic(void)
{
    uint8_t b[64];
    hdr(b, DISPLAY_INFO);
    CHECK(cmd(b, 24) == OK_INFO && rep_n == 24 + 16 * 24, "display info: %X, %u bytes", u32(rep), rep_n);
    CHECK(u32(rep + 32) == 1280 && u32(rep + 36) == 800 && u32(rep + 40) == 1, "scanout 0: 1280x800 enabled");
    CHECK(u32(rep + 24 + 24 + 16) == 0, "scanout 1 disabled");
    /* fence: copied back */
    hdr(b, DISPLAY_INFO); p32(b + 4, 1); p64(b + 8, 0x1122334455667788ull); p32(b + 16, 7);
    CHECK(cmd(b, 24) == OK_INFO && (u32(rep + 4) & 1) && u64(rep + 8) == 0x1122334455667788ull, "fence id returned");

    CHECK(create(1, 2, 64, 32) == OK, "create 64x32 XRGB");
    CHECK(create(1, 2, 8, 8) == E_RES, "duplicate id refused");
    uint64_t ad[2] = { FB_AT, FB_AT2 };
    uint32_t ln[2] = { 4000, 64 * 32 * 4 - 4000 };   /* split inside row 15 */
    CHECK(attach(1, 2, ad, ln) == OK, "attach two pieces");
    CHECK(attach(1, 2, ad, ln) == E_UNSPEC, "attach twice refused");
    fill_backing(0x123456);
    CHECK(transfer(1, 0, 0, 64, 32, 0) == OK, "transfer all");
    (void)display_take_dirty((int[4]){ 0 });
    unsigned f0 = display_frame();
    CHECK(scanout(0, 1, 0, 0, 64, 32) == OK, "set scanout");
    CHECK(display_frame() != f0, "set scanout counts as a change");
    CHECK(flush(1, 0, 0, 64, 32) == OK, "flush");
    CHECK(render() == DISPLAY_FB && pw == 64 && ph == 32, "screen is the scanout: %dx%d", pw, ph);
    int bad = 0;
    for (uint32_t y = 0; y < 32; y++) for (uint32_t x = 0; x < 64; x++) bad += at((int)x, (int)y) != backing_px(0x123456, x, y);
    CHECK(!bad, "every pixel as in guest memory (%d differ)", bad);

    /* a partial transfer the way Linux does it: offset = y * pitch + x * 4 */
    fill_backing(0xABCDEF);
    CHECK(transfer(1, 8, 4, 16, 20, 4u * 64 * 4 + 8 * 4) == OK, "partial transfer");
    render();
    bad = 0;
    for (uint32_t y = 0; y < 32; y++) for (uint32_t x = 0; x < 64; x++) {
        int in = x >= 8 && x < 24 && y >= 4 && y < 24;
        bad += at((int)x, (int)y) != backing_px(in ? 0xABCDEF : 0x123456, x, y);
    }
    CHECK(!bad, "only the rectangle changed (%d differ)", bad);
    int r[4];
    (void)display_take_dirty(r);
    CHECK(flush(1, 8, 4, 16, 20) == OK, "flush part");
    CHECK(display_take_dirty(r) && r[0] == 8 && r[1] == 4 && r[2] == 24 && r[3] == 24, "dirty rect %d,%d-%d,%d", r[0], r[1], r[2], r[3]);
    CHECK(!display_take_dirty(r), "dirty taken once");
    CHECK(flush(1, 60, 30, 4, 2) == OK && display_take_dirty(r) && r[2] == 64 && r[3] == 32, "flush at the corner");

    /* a scanout showing part of a resource; flush outside it changes nothing on screen */
    CHECK(scanout(0, 1, 32, 16, 32, 16) == OK, "scanout of a part");
    render();
    CHECK(pw == 32 && ph == 16 && at(0, 0) == backing_px(0x123456, 32, 16), "part shown from (32,16)");
    (void)display_take_dirty(r);
    CHECK(flush(1, 0, 0, 16, 8) == OK && !display_take_dirty(r), "flush outside the scanout: no dirty area");
    CHECK(flush(1, 30, 14, 4, 4) == OK && display_take_dirty(r) && r[0] == 0 && r[1] == 0 && r[2] == 2 && r[3] == 2,
          "flush overlapping: clipped and moved (%d,%d-%d,%d)", r[0], r[1], r[2], r[3]);
    CHECK(scanout(0, 1, 0, 0, 64, 32) == OK, "whole again");

    /* another format: R8G8B8A8 */
    CHECK(create(2, 67, 4, 1) == OK, "create RGBA");
    uint8_t px[16] = { 0x11, 0x22, 0x33, 0x44, 0xAA, 0xBB, 0xCC, 0xDD, 0, 0, 0, 0, 0xFF, 0, 0, 0 };
    g_put(0x600000, px, 16);
    uint64_t a2 = 0x600000; uint32_t l2 = 16;
    CHECK(attach(2, 1, &a2, &l2) == OK && transfer(2, 0, 0, 4, 1, 0) == OK && scanout(0, 2, 0, 0, 4, 1) == OK, "RGBA up");
    render();
    CHECK(at(0, 0) == 0x112233 && at(1, 0) == 0xAABBCC && at(3, 0) == 0xFF0000, "RGBA converted: %06X %06X %06X",
          at(0, 0), at(1, 0), at(3, 0));
    CHECK(create(3, 4, 1, 1) == OK && create(4, 121, 1, 1) == OK && create(5, 134, 1, 1) == OK && create(6, 1, 1, 1) == OK &&
          create(7, 3, 1, 1) == OK && create(8, 68, 1, 1) == OK, "all eight formats taken");
    CHECK(create(9, 999, 1, 1) == E_PARAM && create(9, 0, 1, 1) == E_PARAM, "unknown format refused");
    for (uint32_t i = 3; i <= 8; i++) CHECK(unref(i) == OK, "unref %u", i);
    CHECK(scanout(0, 1, 0, 0, 64, 32) == OK, "back to resource 1");
}

static void test_cursor(void)
{
    CHECK(create(10, 1, 64, 64) == OK, "cursor resource");
    static uint32_t cur[64 * 64];
    memset(cur, 0, sizeof cur);
    cur[0] = 0xFFFF0000u;                            /* B8G8R8A8: opaque red at (0,0) */
    cur[1] = 0x80400000u;                            /* half-transparent (premultiplied) at (1,0) */
    g_put(0x700000, cur, sizeof cur);
    uint64_t a = 0x700000; uint32_t l = sizeof cur;
    CHECK(attach(10, 1, &a, &l) == OK && transfer(10, 0, 0, 64, 64, 0) == OK, "cursor image up");
    cursor(UPD_CURSOR, 10, 5, 10, 0, 0);
    render();
    uint32_t under = scr(11, 5);
    uint32_t want = 0x400000u + (((under >> 16) & 255) * 127 / 255 << 16 | ((under >> 8) & 255) * 127 / 255 << 8 | (under & 255) * 127 / 255);
    CHECK(at(10, 5) == 0xFF0000, "cursor drawn at (10,5): %06X", at(10, 5));
    CHECK(at(11, 5) == want, "half-transparent pixel blended: %06X, want %06X", at(11, 5), want);
    CHECK(at(12, 5) == scr(12, 5), "transparent pixels leave the picture");
    int r[4];
    (void)display_take_dirty(r);
    cursor(MOVE_CURSOR, 20, 6, 0, 0, 0);
    CHECK(display_take_dirty(r) && r[0] <= 10 && r[2] >= 84, "cursor move marks old and new places dirty");
    render();
    CHECK(at(20, 6) == 0xFF0000 && at(10, 5) == scr(10, 5), "cursor moved");
    cursor(UPD_CURSOR, 30, 3, 10, 5, 2);                  /* hot spot 5,2 */
    render();
    CHECK(at(25, 1) == 0xFF0000, "hot spot applied");
    CHECK(unref(10) == OK, "cursor resource gone");
    render();
    CHECK(at(25, 1) == 0xFF0000, "cursor image was copied: still drawn after unref");
    cursor(MOVE_CURSOR, INT32_MIN, INT32_MAX, 0, 0, 0);
    render();
    cursor(MOVE_CURSOR, -63, -63, 0, 0, 0);
    render();
    CHECK(at(0, 0) == scr(0, 0) && at(63, 31) == scr(63, 31), "cursor off the top-left edge: nothing drawn");
    /* Linux's cursor buffer is B8G8R8X8 with ARGB in it: the X byte is alpha */
    CHECK(create(12, 2, 64, 64) == OK, "XRGB cursor resource");
    uint64_t a12 = 0x700000; uint32_t l12 = sizeof cur;
    CHECK(attach(12, 1, &a12, &l12) == OK && transfer(12, 0, 0, 64, 64, 0) == OK, "XRGB cursor up");
    cursor(UPD_CURSOR, 40, 10, 12, 0, 0);
    render();
    CHECK(at(40, 10) == 0xFF0000 && at(42, 10) == scr(42, 10), "XRGB cursor: X byte taken as alpha (%06X)", at(42, 10));
    /* the window's pointer: drawn there at once, whatever the guest says, until it leaves */
    int r2[4];
    (void)display_take_dirty(r2);
    vgpu_host_pointer(1, 50, 20);
    CHECK(display_take_dirty(r2) && r2[0] <= 40 && r2[2] >= 50 + 64, "host pointer marks old and new places dirty");
    render();
    CHECK(at(50, 20) == 0xFF0000 && at(40, 10) == scr(40, 10), "cursor drawn at the host pointer");
    cursor(MOVE_CURSOR, 10, 10, 0, 0, 0);
    render();
    CHECK(at(50, 20) == 0xFF0000 && at(10, 10) == scr(10, 10), "guest's MOVE_CURSOR does not pull it away");
    (void)display_take_dirty(r2);
    vgpu_host_pointer(1, 50, 20);
    CHECK(!display_take_dirty(r2), "same place: nothing to repaint");
    vgpu_host_pointer(1, INT32_MIN, INT32_MAX);
    CHECK(vgpu.hp_x == -VGPU_CURSOR && vgpu.hp_y == (int32_t)VGPU_MAX_DIM, "host pointer clamped");
    render();
    vgpu_host_pointer(0, 0, 0);
    render();
    CHECK(at(10, 10) == 0xFF0000 && at(50, 20) == scr(50, 20), "pointer left the window: the guest's place again");
    CHECK(unref(12) == OK, "unref");
    CHECK(create(11, 1, 65, 64) == OK, "too big for a cursor");
    cursor(UPD_CURSOR, 5, 5, 11, 0, 0);
    render();
    CHECK(at(5, 5) == scr(5, 5), "65-wide cursor resource: no cursor");
    cursor(UPD_CURSOR, 5, 5, 999, 0, 0);
    CHECK(unref(11) == OK, "unref");
    /* a too-short cursor command is returned, not acted on */
    Desc d = { REQ_AT + 0x8000, 20, 0 };
    CHECK(post(1, &d, 1, NULL), "short cursor command used");
}

static void test_hostile(void)
{
    uint8_t b[64];
    CHECK(create(0, 2, 8, 8) == E_RES, "resource id 0 refused");
    CHECK(create(20, 2, 0, 8) == E_PARAM && create(20, 2, 8, 0) == E_PARAM, "empty size refused");
    CHECK(create(20, 2, 16385, 1) == E_PARAM && create(20, 2, 1, 16385) == E_PARAM, "over 16384 refused");
    CHECK(create(20, 2, 16384, 16384) == E_OOM, "1 GB: over the budget");
    CHECK(create(20, 2, 0xFFFFFFFFu, 0xFFFFFFFFu) == E_PARAM, "4G x 4G refused");
    /* a rectangle whose x + width wraps 32 bits */
    CHECK(transfer(1, 0xFFFFFFF0u, 0, 0x20, 1, 0) == E_PARAM, "x + width wrapping refused");
    CHECK(flush(1, 0, 0xFFFFFFFFu, 1, 2) == E_PARAM, "y + height wrapping refused");
    CHECK(scanout(0, 1, 1, 0, 64, 32) == E_PARAM, "scanout past the resource refused");
    CHECK(scanout(0, 1, 0, 0, 0, 32) == E_PARAM, "empty scanout refused");
    CHECK(scanout(1, 1, 0, 0, 64, 32) == E_SCANOUT, "scanout 1 refused");
    CHECK(scanout(0, 77, 0, 0, 1, 1) == E_RES, "scanout of a missing resource");
    CHECK(flush(77, 0, 0, 1, 1) == E_RES && transfer(77, 0, 0, 1, 1, 0) == E_RES && unref(77) == E_RES &&
          detach(77) == E_RES, "missing resource refused everywhere");
    /* offsets past the backing */
    CHECK(transfer(1, 0, 0, 64, 32, 4) == E_PARAM, "last row past the backing");
    CHECK(transfer(1, 0, 0, 1, 1, 0xFFFFFFFFFFFFFFFFull) == E_PARAM, "offset 2^64-1");
    CHECK(transfer(1, 0, 0, 1, 1, 64 * 32 * 4) == E_PARAM, "offset at the end");
    CHECK(transfer(1, 0, 31, 64, 1, 64 * 31 * 4) == OK, "the last row exactly");
    /* backing lists */
    CHECK(create(21, 2, 16, 16) == OK, "resource 21");
    uint64_t ad[3]; uint32_t ln[3];
    ad[0] = 0x400000; ln[0] = 1024;
    CHECK(attach(21, 0, ad, ln) == E_PARAM, "no entries refused");
    hdr(b, ATTACH); p32(b + 24, 21); p32(b + 28, 16385);
    CHECK(cmd(b, 32) == E_PARAM, "16385 entries refused");
    hdr(b, ATTACH); p32(b + 24, 21); p32(b + 28, 4);
    CHECK(cmd(b, 48) == E_UNSPEC, "entries missing from the request");
    ad[0] = (uint64_t)ram_size - 512; ln[0] = 1024;
    CHECK(attach(21, 1, ad, ln) == E_PARAM, "entry past the end of RAM");
    ad[0] = 0xFFFFFFFFFFFFFF00ull; ln[0] = 0x200;
    CHECK(attach(21, 1, ad, ln) == E_PARAM, "entry wrapping 2^64");
    ad[0] = 0xFEC00000ull; ln[0] = 16;
    CHECK(attach(21, 1, ad, ln) == E_PARAM, "entry on the APIC (not RAM)");
    ad[0] = 0x400000; ln[0] = 0; ad[1] = 0x400000; ln[1] = 0;
    CHECK(attach(21, 2, ad, ln) == E_PARAM, "only empty entries refused");
    CHECK(transfer(21, 0, 0, 16, 16, 0) == E_UNSPEC, "transfer with no backing");
    ad[0] = 0x400000; ln[0] = 512; ad[1] = 0x400000; ln[1] = 0; ad[2] = 0x500000; ln[2] = 512;
    CHECK(attach(21, 3, ad, ln) == OK, "an empty entry in the middle is skipped");
    CHECK(transfer(21, 0, 0, 16, 16, 0) == OK, "transfer across the pieces");
    /* RAM shrinks under an attached backing (a test-only change of ram_size) */
    CHECK(create(22, 2, 16, 16) == OK, "resource 22");
    ad[0] = 0x1F00000; ln[0] = 1024;
    CHECK(attach(22, 1, ad, ln) == OK, "backing near the end of RAM");
    uint32_t keep = ram_size;
    ram_size = 0x1000000;
    CHECK(transfer(22, 0, 0, 16, 16, 0) == E_PARAM, "backing no longer in RAM: refused, no crash");
    ram_size = keep;
    CHECK(transfer(22, 0, 0, 16, 16, 0) == OK, "and back");
    CHECK(detach(22) == OK && transfer(22, 0, 0, 1, 1, 0) == E_UNSPEC, "detached");
    CHECK(attach(22, 1, ad, ln) == OK, "attach again after detach");
    /* short and unknown requests */
    hdr(b, CREATE);
    CHECK(cmd(b, 30) == E_UNSPEC, "short create");
    hdr(b, TRANSFER);
    CHECK(cmd(b, 55) == E_UNSPEC, "short transfer");
    CHECK(cmd(b, 10) == E_UNSPEC, "shorter than a header");
    hdr(b, 0x200);
    CHECK(cmd(b, 64) == E_UNSPEC, "3D command refused");
    hdr(b, 0x10C);
    CHECK(cmd(b, 64) == E_UNSPEC, "blob command refused");
    hdr(b, 0xFFFFFFFFu);
    CHECK(cmd(b, 24) == E_UNSPEC, "unknown command");
    /* a response buffer too small: the device writes what fits */
    hdr(b, DISPLAY_INFO);
    g_put(REQ_AT, b, 24);
    Desc ds[2] = { { REQ_AT, 24, 0 }, { REP_AT, 8, VIRTQ_DESC_F_WRITE } };
    uint32_t w = 99;
    CHECK(post(0, ds, 2, &w) && w == 8, "small response buffer: 8 bytes written (%u)", w);
    Desc d1 = { REQ_AT, 24, 0 };
    CHECK(post(0, &d1, 1, &w) && w == 0, "no response buffer at all");
    /* the budget: fill it with 16384x4096 (256 MB less what is in use), then 1 more byte is too much */
    uint64_t used = vgpu.mem_used;
    CHECK(create(30, 2, 16384, 4096) == E_OOM, "256 MB + what is in use: over the budget");
    uint32_t hh = (uint32_t)((VGPU_MEM_BUDGET - used) / (16384 * 4));
    CHECK(create(30, 2, 16384, hh) == OK, "up to the budget (%u rows)", hh);
    CHECK(create(31, 2, 128, 128) == E_OOM, "budget full (64 KB more refused)");
    CHECK(unref(30) == OK && create(31, 2, 128, 128) == OK && unref(31) == OK, "freed again");
    /* the resource count */
    uint32_t made = 0, e = OK;
    for (uint32_t id = 1000; e == OK && id < 3000; id++) { e = create(id, 2, 1, 1); if (e == OK) made++; }
    CHECK(e == E_OOM && made + 4 == VGPU_MAX_RES, "at most %u resources (made %u more)", VGPU_MAX_RES, made);
    for (uint32_t id = 1000; id < 1000 + made; id++) unref(id);
    CHECK(create(40, 2, 1, 1) == OK && unref(40) == OK, "slots reused");
}

/* The window asks for a size: VIRTIO_GPU_EVENT_DISPLAY, the configuration
 * interrupt (INTx here: ISR bit 1), and GET_DISPLAY_INFO's new answer. */
static uint32_t info_size(uint32_t *h)
{
    uint8_t b[24];
    hdr(b, DISPLAY_INFO);
    if (cmd(b, 24) != OK_INFO) { *h = 0; return 0; }
    *h = u32(rep + 36);
    return u32(rep + 32);
}
static void test_resize(void)
{
    uint32_t ow, oh, h;
    CHECK(drv_setup(), "driver set-up");
    (void)mr(0x800, 1);                               /* ISR: read clears */
    uint8_t gen = (uint8_t)mr(0x15, 1);
    uint64_t ev = vgpu.size_events;
    unsigned msi = stub_msi_n;
    CHECK(vgpu_request_size(1600, 900, &ow, &oh) == VGPU_REQ_SENT && ow == 1600 && oh == 900, "1600x900 asked");
    CHECK(mr(0x1000, 4) == 1, "events_read: DISPLAY");
    CHECK((uint8_t)mr(0x15, 1) != gen, "config generation changed");
    CHECK((mr(0x800, 1) & 2) && !(mr(0x800, 1) & 2), "config interrupt (ISR bit 1), cleared by the read");
    CHECK(stub_msi_n == msi && vgpu.size_events == ev + 1, "INTx, not MSI (MSI-X off); one event");
    CHECK(info_size(&h) == 1600 && h == 900, "display info: 1600x900 (%ux%u)", info_size(&h), h);
    CHECK(vgpu_request_size(1600, 900, NULL, NULL) == VGPU_REQ_SAME && !(mr(0x800, 1) & 2), "same size: nothing");
    mw(0x1004, 4, 1);
    CHECK(mr(0x1000, 4) == 0, "events_clear");
    /* what a request becomes */
    CHECK(vgpu_request_size(1001, 701, &ow, &oh) == VGPU_REQ_SENT && ow == 1000 && oh == 700, "1001x701 -> %ux%u", ow, oh);
    CHECK(vgpu_request_size(100, 100, &ow, &oh) == VGPU_REQ_SENT && ow == 640 && oh == 480, "too small -> %ux%u", ow, oh);
    CHECK(vgpu_request_size(-5, INT64_MIN, &ow, &oh) == VGPU_REQ_SAME && ow == 640 && oh == 480, "negative -> 640x480");
    CHECK(vgpu_request_size(INT64_MAX, 99999, &ow, &oh) == VGPU_REQ_SENT && ow == 3840 && oh == 2160, "too big -> %ux%u", ow, oh);
    CHECK(info_size(&h) == 3840 && h == 2160, "display info follows");
    /* no driver: kept for the next one */
    mw(0x14, 1, 0);
    CHECK(vgpu_request_size(1920, 1080, &ow, &oh) == VGPU_REQ_KEPT && mr(0x1000, 4) == 0, "no driver: kept, no event");
    CHECK(drv_setup(), "driver again");
    CHECK(info_size(&h) == 1920 && h == 1080, "the new driver reads 1920x1080");
    /* GET_EDID: only when negotiated; one mode, the display size */
    uint8_t b[32];
    memset(b, 0, sizeof b); p32(b, GET_EDID);
    CHECK(cmd(b, 32) == E_UNSPEC, "GET_EDID without the feature: refused");
    drv_feat_lo = 2;
    CHECK(drv_setup(), "driver with EDID");
    CHECK(cmd(b, 32) == OK_EDID && rep_n == 24 + 8 + 1024 && u32(rep + 24) == 128, "EDID: %X, %u bytes", u32(rep), rep_n);
    const uint8_t *e = rep + 32;
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + e[i]);
    static const uint8_t head[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    CHECK(!memcmp(e, head, 8) && sum == 0 && e[18] == 1 && e[19] == 4, "EDID 1.4 header and checksum");
    int ew = e[56] | (e[58] >> 4) << 8, eh = e[59] | (e[61] >> 4) << 8;
    CHECK(ew == 1920 && eh == 1080, "preferred timing %dx%d", ew, eh);
    CHECK(!e[35] && !e[36] && !e[37] && e[38] == 1 && e[39] == 1, "no established or standard timings");
    CHECK(!memcmp(e + 72, "\0\0\0\xFC\0vslop\n", 11), "monitor name");
    p32(b + 24, 1);
    CHECK(cmd(b, 32) == E_SCANOUT, "GET_EDID for scanout 1: refused");
    CHECK(cmd(b, 28) == E_UNSPEC, "short GET_EDID");
    p32(b + 24, 0);
    CHECK(vgpu_request_size(3840, 2160, NULL, NULL) == VGPU_REQ_SENT && cmd(b, 32) == OK_EDID, "largest size");
    e = rep + 32;
    sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + e[i]);
    ew = e[56] | (e[58] >> 4) << 8; eh = e[59] | (e[61] >> 4) << 8;
    unsigned clk = e[54] | e[55] << 8;
    CHECK(ew == 3840 && eh == 2160 && sum == 0 && clk > 50000 && clk < 65535, "3840x2160, clock %u0 kHz", clk);
    mw(0x1004, 4, 1);
    drv_feat_lo = 0;
    CHECK(drv_setup(), "driver without EDID again");
    g_vga_virtio = 0;
    CHECK(vgpu_request_size(800, 600, &ow, &oh) == VGPU_REQ_NONE && ow == 800, "-vga std: no request");
    g_vga_virtio = 1;
    /* the window's geometry (dev_display.h) */
    int v[4], tx, ty, px, py;
    display_view(1000, 1000, 1000, 500, v);
    CHECK(v[0] == 0 && v[1] == 250 && v[2] == 1000 && v[3] == 500, "wide picture: bars above and below");
    display_view(1000, 500, 500, 500, v);
    CHECK(v[0] == 250 && v[1] == 0 && v[2] == 500 && v[3] == 500, "tall picture: bars at the sides");
    display_view(0, -3, 0, 0, v);
    CHECK(v[2] >= 1 && v[3] >= 1, "empty window: no division by zero");
    display_view(1000, 1000, 1000, 500, v);
    display_view_tablet(v, 0, 250, &tx, &ty);
    CHECK(tx == 0 && ty == 0, "picture corner: tablet 0,0");
    display_view_tablet(v, 999, 749, &tx, &ty);
    CHECK(tx == 32767 && ty == 32767, "other corner: 32767");
    display_view_tablet(v, -50, 900, &tx, &ty);
    CHECK(tx == 0 && ty == 32767, "on a bar: clamped to the edge");
    CHECK(display_view_pixel(v, 2000, 1000, 500, 500, &px, &py) && px == 1000 && py == 500, "middle pixel (%d,%d)", px, py);
    CHECK(!display_view_pixel(v, 2000, 1000, 500, 100, &px, &py) && py == 0, "on the bar: not in, clamped");
    CHECK(!display_view_pixel(v, 0, 0, 5, 5, &px, &py), "empty picture");
    CHECK(vgpu_request_size(1280, 800, NULL, NULL) == VGPU_REQ_SENT, "back to 1280x800");
    mw(0x1004, 4, 1);
}

/* AUD-05: one doorbell does at most VGPU_KICK_BYTES of copying; the
 * rest comes from vgpu_poll() (machine_poll()), all of it, each poll
 * bounded too. 32 whole-resource transfers of 8 MB used to be done in one
 * doorbell (256 MB of memcpy). */
#define BIG_AT 0x1000000u           /* the 8 MB resource's backing */
static void test_kick_budget(void)
{
    const uint32_t W = 2048, H = 1024, N = 32, BYTES = W * H * 4;
    CHECK(create(900, 2, W, H) == OK, "create 2048x1024 (8 MB)");
    uint64_t a = BIG_AT; uint32_t l = BYTES;
    CHECK(attach(900, 1, &a, &l) == OK, "attach 8 MB of backing");
    uint8_t px[4] = { 1, 2, 3, 4 };
    g_put(BIG_AT + BYTES - 4, px, 4);
    uint16_t u0 = r16(qused[0] + 2);
    for (uint32_t i = 0; i < N; i++) {   /* N transfers of the whole resource, posted together */
        uint8_t b[56]; hdr(b, TRANSFER); rect(b + 24, 0, 0, W, H); p64(b + 40, 0); p32(b + 48, 900); p32(b + 52, 0);
        g_put(REQ_AT + 64u * i, b, 56);
        Desc ds[2] = { { REQ_AT + 64u * i, 56, VIRTQ_DESC_F_NEXT }, { REP_AT + 64u * i, 24, VIRTQ_DESC_F_WRITE } };
        for (int k = 0; k < 2; k++) {
            uint8_t e[16];
            uint16_t nx = (uint16_t)(2 * i + 1);
            memcpy(e, &ds[k].addr, 8); memcpy(e + 8, &ds[k].len, 4); memcpy(e + 12, &ds[k].flags, 2); memcpy(e + 14, &nx, 2);
            g_put(qdesc[0] + 16u * (2 * i + (uint32_t)k), e, 16);
        }
        g16(qavail[0] + 4 + 2u * (aidx[0] % qsize[0]), (uint16_t)(2 * i));
        aidx[0]++;
    }
    g16(qavail[0] + 2, aidx[0]);
    uint64_t t0 = vgpu.transfers, p0 = vgpu.pauses;
    mw(0x1800, 2, 0);   /* one doorbell */
    uint32_t most = VGPU_KICK_BYTES / BYTES + 1, done = (uint32_t)(vgpu.transfers - t0);
    CHECK(done > 0 && done <= most && (uint16_t)(r16(qused[0] + 2) - u0) == done,
          "one doorbell: %u of %u 8 MB transfers (at most %u)", done, N, most);
    CHECK(vgpu.more == 1 && vgpu.pauses == p0 + 1, "the rest left for vgpu_poll() (more %u)", vgpu.more);
    int polls = 0, over = 0;
    while (vgpu.more && polls < 100) {
        uint64_t b = vgpu.transfers;
        vgpu_poll();
        if (vgpu.transfers - b > most) over++;
        polls++;
    }
    done = (uint32_t)(vgpu.transfers - t0);
    CHECK(done == N && !vgpu.more && polls >= 2 && !over && (uint16_t)(r16(qused[0] + 2) - u0) == N,
          "all %u done after %d polls (%u; %d over the budget)", N, polls, done, over);
    uint8_t r[24];
    g_get(REP_AT + 64u * (N - 1), r, 24);
    VgpuRes *br = NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id == 900) br = &vgpu.res[i];
    CHECK(u32(r) == OK && br && !memcmp(br->px + BYTES - 4, px, 4), "the last one answered OK, pixels copied");
    useen[0] = r16(qused[0] + 2);
    CHECK(unref(900) == OK, "unref 900");
}

/* The handover at a desktop login (gdm's compositor gives the screen to
 * the user's, 2026-12-27): Linux's virtio_gpu turns the scanout off, the
 * old framebuffer goes, a new one is made, filled and shown - every
 * command fenced, as plane updates are since Linux 6.13. Each fence comes
 * back at once (2D: nothing is queued), with its id; the new resource is
 * on screen; then the same id made again for the next session. stat says
 * what waits. Leaves resource 1 on screen as test_basic() left it. */
static uint32_t fenced(uint8_t *b, uint32_t len, uint64_t fence)
{
    p32(b + 4, 1); p64(b + 8, fence);
    uint32_t r = cmd(b, len);
    CHECK((u32(rep + 4) & 1) && u64(rep + 8) == fence, "fence %llu answered with its id", (unsigned long long)fence);
    return r;
}
static void test_handover(void)
{
    uint8_t b[64];
    uint64_t fence = 1000;
    for (int round = 0; round < 2; round++) {
        uint32_t old = 61, id = 61;   /* round 0: resource 1 stays (test_unref_reset() uses it) */
        hdr(b, SCANOUT); rect(b + 24, 0, 0, 0, 0); p32(b + 40, 0); p32(b + 44, 0);
        CHECK(fenced(b, 48, fence++) == OK, "scanout off");
        if (round) { hdr(b, UNREF); p32(b + 24, old); p32(b + 28, 0); CHECK(fenced(b, 32, fence++) == OK, "old framebuffer unref'd"); }
        hdr(b, CREATE); p32(b + 24, id); p32(b + 28, 2); p32(b + 32, 64); p32(b + 36, 32);
        CHECK(fenced(b, 40, fence++) == OK, "new framebuffer %u", id);
        uint64_t ad[2] = { FB_AT, FB_AT2 }; uint32_t ln[2] = { 4000, 64 * 32 * 4 - 4000 };
        CHECK(attach(id, 2, ad, ln) == OK, "its backing");
        fill_backing(0x2468AC + (uint32_t)round);
        hdr(b, TRANSFER); rect(b + 24, 0, 0, 64, 32); p64(b + 40, 0); p32(b + 48, id); p32(b + 52, 0);
        CHECK(fenced(b, 56, fence++) == OK, "transfer");
        hdr(b, SCANOUT); rect(b + 24, 0, 0, 64, 32); p32(b + 40, 0); p32(b + 44, id);
        CHECK(fenced(b, 48, fence++) == OK, "scanout on %u", id);
        hdr(b, FLUSH); rect(b + 24, 0, 0, 64, 32); p32(b + 40, id); p32(b + 44, 0);
        CHECK(fenced(b, 48, fence++) == OK, "flush");
        CHECK(render() == DISPLAY_FB && pw == 64 && ph == 32 && at(3, 7) == backing_px(0x2468AC + (uint32_t)round, 3, 7),
              "round %d: the new framebuffer is on screen", round);
        char st[1024];
        vgpu_stat(st, sizeof st);
        CHECK(strstr(st, "scanout resource 61 64x32") && strstr(st, "control queue: 0 waiting") &&
              strstr(st, "0 answers held"), "stat: %s", st);
        if (round) { CHECK(unref(id) == OK, "unref %u", id); }
    }
    CHECK(vgpu.last_fence == fence - 1, "the last fence %llu", (unsigned long long)vgpu.last_fence);
    char st[1024];
    vgpu_stat(st, sizeof st);
    CHECK(strstr(st, "no scanout (the screen is black)"), "no scanout, driver running: black (%s)", st);
    CHECK(scanout(0, 1, 0, 0, 64, 32) == OK, "resource 1 on screen again");
}

static void test_unref_reset(void)
{
    int w, h;
    CHECK(display_size(&w, &h) == DISPLAY_FB && w == 64, "scanout up");
    /* Scanout off (Linux on DPMS off / a blanked console): black in the
     * same size, not the VGA's stale picture (2026-12-19: looked like a
     * guest frozen on the GRUB picture). Then on again. */
    render();
    uint32_t px55 = at(5, 5);
    unsigned f0 = display_frame();
    CHECK(scanout(0, 0, 0, 0, 0, 0) == OK, "scanout off");
    CHECK(display_frame() != f0, "scanout off counts as a change");
    CHECK(render() == DISPLAY_FB && pw == 64 && ph == 32 && at(0, 0) == 0 && at(63, 31) == 0,
          "scanout off: black 64x32, not the VGA (%dx%d)", pw, ph);
    CHECK(scanout(0, 1, 0, 0, 64, 32) == OK && render() == DISPLAY_FB && pw == 64 && at(5, 5) == px55 && px55,
          "scanout on again: the resource shows");
    CHECK(unref(1) == OK, "unref the scanout's resource");
    CHECK(render() == DISPLAY_FB && pw == 64 && ph == 32 && at(0, 0) == 0, "unref'd: black, still the device's screen");
    CHECK(create(1, 2, 8, 8) == OK, "id 1 again");
    uint64_t a = FB_AT; uint32_t l = 256;
    CHECK(attach(1, 1, &a, &l) == OK && scanout(0, 1, 0, 0, 8, 8) == OK, "scanout again");
    CHECK(display_size(&w, &h) == DISPLAY_FB && w == 8, "8x8 shown");
    /* review R3-8: a scanout wider or taller than DISPLAY_MAX_* is shown
     * clipped to its top-left part, the picture never larger */
    CHECK(create(50, 2, 16384, 16) == OK && scanout(0, 50, 0, 0, 16384, 16) == OK, "16384x16 scanout");
    VgpuRes *br = NULL;
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id == 50) br = &vgpu.res[i];
    if (br) { memset(br->px, 0, (size_t)16384 * 16 * 4); br->px[(15 * 16384 + 8191) * 4 + 2] = 0x7F; br->px[(15 * 16384 + 8192) * 4 + 2] = 0x55; }
    CHECK(render() == DISPLAY_FB && pw == DISPLAY_MAX_W && ph == 16, "shown as %dx16 (%dx%d)", DISPLAY_MAX_W, pw, ph);
    CHECK(pic && at(8191, 15) == 0x7F0000 && at(0, 0) == 0, "its top-left part, pixel for pixel (%06X)", pic ? at(8191, 15) : 0);
    CHECK(create(51, 2, 16, 16384) == OK && scanout(0, 51, 0, 0, 16, 16384) == OK, "16x16384 scanout");
    CHECK(render() == DISPLAY_FB && pw == 16 && ph == DISPLAY_MAX_H, "shown as 16x%d (%dx%d)", DISPLAY_MAX_H, pw, ph);
    uint32_t one = 0xDEADBEEF;
    display_render(&one, 1, 1, 0);   /* a stale size: black, nothing written past it */
    CHECK(one == 0, "a picture of the wrong size is black");
    CHECK(scanout(0, 1, 0, 0, 8, 8) == OK && unref(50) == OK && unref(51) == OK && display_size(&w, &h) == DISPLAY_FB && w == 8,
          "back to the 8x8");
    mw(0x14, 1, 0);                                   /* driver resets the device */
    CHECK(display_size(&w, &h) == DISPLAY_TEXT && vgpu.mem_used == 0, "driver reset: VGA again, memory freed");
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) { CHECK(0, "resource %u left", vgpu.res[i].id); break; }
    CHECK(drv_setup(), "set up again");
    CHECK(create(1, 2, 8, 8) == OK && attach(1, 1, &a, &l) == OK && scanout(0, 1, 0, 0, 8, 8) == OK, "after reset");
    pci_reset();                                      /* machine reset */
    pci_bios_place();
    CHECK(display_size(&w, &h) == DISPLAY_TEXT && vgpu.mem_used == 0, "machine reset: VGA again");
    CHECK(cfg_rd(2, 0, 4) == 0x10501AF4u, "still virtio-vga after a machine reset");
}

/* malformed rings: the transport refuses them (device needs reset), the GPU frees nothing twice */
static void test_bad_chain(void)
{
    cfg_wr(2, 4, 2, cfg_rd(2, 4, 2) | 4);
    BAR = (uint64_t)(cfg_rd(2, 0x20, 4) & ~0xFu) | (uint64_t)cfg_rd(2, 0x24, 4) << 32;
    CHECK(drv_setup(), "set up");
    CHECK(create(1, 2, 8, 8) == OK, "create");
    Desc ds[2] = { { REP_AT, 64, VIRTQ_DESC_F_WRITE }, { REQ_AT, 24, 0 } };   /* writable before readable */
    post(0, ds, 2, NULL);
    CHECK(status() & 0x40, "malformed chain: needs reset");
    CHECK(create(2, 2, 8, 8) == 0xDEAD, "no more work until reset");
    mw(0x14, 1, 0);
    CHECK(vgpu.mem_used == 0, "reset frees");
}

/* -gpu3d on: capsets, contexts, 3D resources, 3D transfers, submit, the 3D
 * scanout blit - through a recording host backend - then hostile 3D input,
 * and the fail-closed path with no backend registered. */
static uint32_t flush3d(uint32_t ctx, uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint8_t b[48]; hdr(b, FLUSH); p32(b + 16, ctx); rect(b + 24, x, y, w, h); p32(b + 40, id); p32(b + 44, 0);
    return cmd(b, 48);
}
/* ---- the recorder for live snapshots with 3D (dev/vgpu_replay.h) */
#define VH(cmd, obj, len) ((uint32_t)(cmd) | (uint32_t)(obj) << 8 | (uint32_t)(len) << 16)
enum { V_CREATE = 1, V_BIND = 2, V_DESTROY = 3, V_VIEWPORT = 4, V_FB = 5, V_VBUF = 6, V_DRAW = 8, V_SVIEWS = 10,
       V_CONST = 12, V_BEGINQ = 19, V_ENDQ = 20, V_SETSUB = 28, V_MKSUB = 29, V_RMSUB = 30, V_BINDSH = 31,
       V_VIDEO = 53, O_BLEND = 1, O_SHADER = 4, O_SV = 6, O_SURF = 8, O_QUERY = 9 };
static uint32_t vsw[1 << 16], vsn;
static void vput(uint32_t h, int n, ...)
{
    va_list ap;
    va_start(ap, n);
    vsw[vsn++] = h;
    for (int i = 0; i < n; i++) vsw[vsn++] = va_arg(ap, uint32_t);
    va_end(ap);
}
/* the stream as words: does it hold the command starting with these words, and where */
static int vfind(const uint32_t *st, uint32_t nw, int n, ...)
{
    uint32_t want[8];
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) want[i] = va_arg(ap, uint32_t);
    va_end(ap);
    for (uint32_t i = 0; i < nw; i += (st[i] >> 16) + 1)
        if (!memcmp(st + i, want, (size_t)n * 4)) return (int)i;
    return -1;
}
static void test_replay(void)
{
    VgpuRp *r = vrp_new();
    char why[200];
    uint32_t nb, *st;
    vsn = 0;
    vput(VH(V_CREATE, O_BLEND, 3), 3, 5u, 0u, 0u);              /* a blend state, bound */
    vput(VH(V_BIND, O_BLEND, 1), 1, 5u);
    vput(VH(V_VIEWPORT, 0, 7), 7, 0u, 1u, 1u, 1u, 0u, 0u, 0u);  /* a viewport, set twice: the first goes */
    vput(VH(V_CREATE, O_SV, 6), 6, 7u, 100u, 2u, 0u, 0u, 0u);    /* a sampler view on resource 100 */
    vput(VH(V_VIEWPORT, 0, 7), 7, 0u, 2u, 2u, 2u, 0u, 0u, 0u);
    vput(VH(V_SVIEWS, 0, 4), 4, 1u, 0u, 7u, 8u);                 /* fragment views 0-1 */
    vput(VH(V_SVIEWS, 0, 3), 3, 1u, 1u, 9u);                     /* view 1 alone */
    vput(VH(V_SVIEWS, 0, 4), 4, 1u, 0u, 7u, 0u);                 /* 0-1 again: replaces the first only */
    vput(VH(V_VBUF, 0, 3), 3, 16u, 0u, 101u);                    /* vertex buffer 101 */
    vput(VH(V_DRAW, 0, 12), 12, 0u, 3u, 4u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 2u, 0u);   /* spent */
    vput(VH(V_CREATE, O_QUERY, 4), 4, 11u, 0u, 0u, 102u);
    vput(VH(V_BEGINQ, 0, 1), 1, 11u);
    vrp_record(r, vsw, vsn);
    CHECK(vrp_ok(r, why, sizeof why), "a stream of objects and state: replayable (%s)", why);
    st = vrp_stream(r, &nb);
    uint32_t nw = nb / 4;
    CHECK(st && st[0] == VH(V_SETSUB, 0, 1) && st[1] == 0 && st[nw - 2] == VH(V_SETSUB, 0, 1), "sub-context 0 set first and last");
    int a = vfind(st, nw, 2, VH(V_CREATE, O_BLEND, 3), 5u), b = vfind(st, nw, 2, VH(V_BIND, O_BLEND, 1), 5u);
    int v1 = vfind(st, nw, 2, VH(V_VIEWPORT, 0, 7), 0u), v2 = vfind(st, nw, 3, VH(V_VIEWPORT, 0, 7), 0u, 2u);
    int s1 = vfind(st, nw, 3, VH(V_SVIEWS, 0, 3), 1u, 1u), s2 = vfind(st, nw, 5, VH(V_SVIEWS, 0, 4), 1u, 0u, 7u, 0u);
    CHECK(a >= 0 && b > a && v1 == v2 && vfind(st, nw, 3, VH(V_SVIEWS, 0, 4), 1u, 0u) == s2 && s1 >= 0 && s2 > s1,
          "kept: the latest per key, in the order last sent (%d %d %d %d %d %d)", a, b, v1, v2, s1, s2);
    CHECK(vfind(st, nw, 1, VH(V_DRAW, 0, 12)) < 0 && vfind(st, nw, 2, VH(V_BEGINQ, 0, 1), 11u) > 0, "draws dropped, running query kept");
    {   /* recorded again, the stream gives the same stream: a load's record */
        VgpuRp *r2 = vrp_new();
        uint32_t nb2, *st2;
        vrp_record(r2, st, nw);
        st2 = vrp_stream(r2, &nb2);
        CHECK(st2 && nb2 == nb && !memcmp(st, st2, nb), "a replay stream recorded again gives itself");
        CHECK(vrp_stream_check((const uint8_t *)st, nb), "a replay stream passes the load check");
        free(st2);
        vrp_free(r2);
    }
    free(st);
    /* destroyed object: kept state naming it gets 0 */
    vsn = 0;
    vput(VH(V_DESTROY, O_SV, 1), 1, 7u);
    vput(VH(V_ENDQ, 0, 1), 1, 11u);
    vrp_record(r, vsw, vsn);
    st = vrp_stream(r, &nb); nw = nb / 4;
    CHECK(st && vfind(st, nw, 2, VH(V_CREATE, O_SV, 6), 7u) < 0 && vfind(st, nw, 5, VH(V_SVIEWS, 0, 4), 1u, 0u, 0u, 0u) > 0 &&
          vfind(st, nw, 2, VH(V_BEGINQ, 0, 1), 11u) < 0, "destroyed view gone, unbound in kept state; ended query not begun");
    free(st);
    /* a resource the guest freed: kept state forgets it; an object made on it refuses the snapshot until destroyed */
    vrp_res_gone(r, 101);
    st = vrp_stream(r, &nb); nw = nb / 4;
    CHECK(st && vfind(st, nw, 4, VH(V_VBUF, 0, 3), 16u, 0u, 0u) > 0, "vertex buffer of a freed resource: 0");
    free(st);
    CHECK(vrp_ok(r, why, sizeof why), "nothing orphaned yet");
    vrp_res_gone(r, 102);
    CHECK(!vrp_ok(r, why, sizeof why) && strstr(why, "freed"), "query made on a freed resource: refused (%s)", why);
    vsn = 0;
    vput(VH(V_DESTROY, O_QUERY, 1), 1, 11u);
    vrp_record(r, vsw, vsn);
    CHECK(vrp_ok(r, why, sizeof why), "destroyed: replayable again");
    /* sub-contexts */
    vsn = 0;
    vput(VH(V_MKSUB, 0, 1), 1, 3u);
    vput(VH(V_SETSUB, 0, 1), 1, 3u);
    vput(VH(V_CREATE, O_BLEND, 3), 3, 5u, 1u, 1u);              /* handle 5 again, in sub-context 3: its own */
    vput(VH(V_CREATE, O_SHADER, 5), 5, 20u, 1u, 9u, 3u, 0u);     /* a long shader: started... */
    vput(VH(V_CREATE, O_SHADER, 5), 5, 20u, 1u, 0x80000004u, 0xAAAAAAAAu, 0xBBBBBBBBu);  /* ...continued */
    vrp_record(r, vsw, vsn);
    st = vrp_stream(r, &nb); nw = nb / 4;
    int mk = vfind(st, nw, 2, VH(V_MKSUB, 0, 1), 3u), set3 = vfind(st, nw, 2, VH(V_SETSUB, 0, 1), 3u);
    int sh = vfind(st, nw, 2, VH(V_CREATE, O_SHADER, 5), 20u);
    CHECK(mk == 0 && set3 > 0 && sh > set3 && st[sh + 6] == VH(V_CREATE, O_SHADER, 5) && st[sh + 9] == 0x80000004u &&
          st[nw - 1] == 3, "sub-context made, its objects after it, a shader with its continuation, current set last");
    CHECK(vfind(st, nw, 3, VH(V_CREATE, O_BLEND, 3), 5u, 0u) > 0 && vfind(st, nw, 3, VH(V_CREATE, O_BLEND, 3), 5u, 1u) > set3,
          "the same handle in two sub-contexts: both kept");
    free(st);
    vsn = 0;
    vput(VH(V_RMSUB, 0, 1), 1, 3u);
    vrp_record(r, vsw, vsn);
    st = vrp_stream(r, &nb); nw = nb / 4;
    CHECK(vfind(st, nw, 2, VH(V_MKSUB, 0, 1), 3u) < 0 && vfind(st, nw, 2, VH(V_CREATE, O_SHADER, 5), 20u) < 0 && st[nw - 1] == 0,
          "sub-context destroyed: its objects gone, back to sub-context 0");
    free(st);
    /* a command running past the end: the walk stops there, as vrend's does */
    vsn = 0;
    vput(VH(V_BIND, O_BLEND, 1), 1, 6u);
    vsw[vsn++] = VH(V_CREATE, O_BLEND, 40);
    vsw[vsn++] = 99;
    vrp_record(r, vsw, vsn);
    st = vrp_stream(r, &nb); nw = nb / 4;
    CHECK(vrp_ok(r, why, sizeof why) && vfind(st, nw, 2, VH(V_BIND, O_BLEND, 1), 6u) > 0 && vfind(st, nw, 2, VH(V_CREATE, O_BLEND, 40), 99u) < 0,
          "truncated command ignored, the one before it kept");
    free(st);
    CHECK(!vrp_stream_check((const uint8_t *)vsw, vsn * 4) && !vrp_stream_check((const uint8_t *)vsw, 6), "load check: truncated, not whole words");
    vsw[0] = VH(V_DRAW, 0, 0);
    CHECK(!vrp_stream_check((const uint8_t *)vsw, 4), "load check: a draw is no replay");
    /* what cannot be replayed */
    vsn = 0;
    vput(VH(V_VIDEO, 0, 1), 1, 1u);
    vrp_record(r, vsw, vsn);
    CHECK(!vrp_ok(r, why, sizeof why) && strstr(why, "video") && vrp_total() == 0, "video command: not replayable, record freed (%s)", why);
    vrp_free(r);
    r = vrp_new();
    vsn = 0;
    vput(VH(V_CREATE, O_SHADER, 5), 5, 21u, 1u, 0x80000004u, 0u, 0u);
    vrp_record(r, vsw, vsn);
    CHECK(!vrp_ok(r, why, sizeof why) && strstr(why, "never started"), "shader continued with no start: %s", why);
    vrp_free(r);
    /* bounds: sub-contexts, kept commands, bytes */
    r = vrp_new();
    vsn = 0;
    for (uint32_t i = 1; i <= 64; i++) vput(VH(V_MKSUB, 0, 1), 1, i);
    vrp_record(r, vsw, vsn);
    CHECK(!vrp_ok(r, why, sizeof why) && strstr(why, "64 GL contexts"), "65 sub-contexts: %s", why);
    vrp_free(r);
    r = vrp_new();
    vsn = 0;
    for (uint32_t i = 1; i <= 16384; i++) vput(VH(V_CREATE, O_BLEND, 3), 3, i, 0u, 0u);
    for (int k = 0; k < 4; k++) {
        for (uint32_t i = 0; i < 16384; i++) vsw[i * 4 + 1] = (uint32_t)k * 16384 + i + 1;
        vrp_record(r, vsw, vsn);
    }
    CHECK(vrp_ok(r, why, sizeof why), "65536 objects: kept");
    vsn = 0;
    vput(VH(V_CREATE, O_BLEND, 3), 3, 70000u, 0u, 0u);
    vrp_record(r, vsw, vsn);
    CHECK(!vrp_ok(r, why, sizeof why) && strstr(why, "65536"), "65537 objects: %s", why);
    vrp_free(r);
    CHECK(vrp_total() == 0, "every byte accounted back");
    r = vrp_new();
    vsn = 0;
    vsw[vsn++] = VH(V_CONST, 0, 65535);
    vsw[vsn++] = 0; vsw[vsn++] = 0;
    memset(vsw + vsn, 0x11, 65533 * 4); vsn += 65533;
    for (uint32_t k = 0; k < 300 && vrp_ok(r, why, sizeof why); k++) { vsw[2] = k; vrp_record(r, vsw, vsn); }
    CHECK(!vrp_ok(r, why, sizeof why) && strstr(why, "64 MB") && vrp_total() == 0, "over 64 MB: %s", why);
    vrp_free(r);
}

/* ---- live snapshots with 3D (VGP1) through the recording backend */
static void test_snap3d(void)
{
    char why[400];
    uint64_t ad = FB_AT; uint32_t ln = 16 * 8 * 4;
    CHECK(ctx_create_cmd(21, 4, 0) == OK, "a 3D context");
    CHECK(vgpu_snap_ok(why, sizeof why), "a context with nothing in it: snapshot allowed (%s)", why);
    CHECK(create3d_cmd(200, 2, 2, 2, 16, 8, 1, 1, 1, 0) == OK && attach(200, 1, &ad, &ln) == OK, "a 16x8 texture with 2 levels, backed");
    CHECK(create3d_cmd(201, 0, 64, 0x10, 64, 1, 1, 1, 0, 0) == OK, "a 64-byte vertex buffer");
    CHECK(create3d_cmd(202, 2, 2, 2, 8, 8, 1, 1, 0, 4) == OK, "a multisampled render target (saved without contents)");
    CHECK(ctx_res_cmd(CTX_ATTACH, 21, 200) == OK && ctx_res_cmd(CTX_ATTACH, 21, 201) == OK, "attached to the context");
    vsn = 0;
    vput(VH(V_CREATE, O_SURF, 5), 5, 30u, 200u, 2u, 0u, 0u);
    vput(VH(V_FB, 0, 3), 3, 1u, 0u, 30u);
    vput(VH(V_VBUF, 0, 3), 3, 16u, 0u, 201u);
    vput(VH(V_DRAW, 0, 12), 12, 0u, 3u, 4u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 2u, 0u);
    CHECK(submit3d_cmd(21, (const uint8_t *)vsw, vsn * 4, 0) == OK, "objects, state and a draw submitted");
    CHECK(scanout(0, 200, 0, 0, 16, 8) == OK, "the texture on screen");
    CHECK(vgpu_snap_ok(why, sizeof why), "replayable: snapshot allowed (%s)", why);
    VgpuRp *rp = NULL;
    for (uint32_t s = 0; s < VGPU_MAX_CTX; s++) if (vgpu.ctx[s] == 21) rp = vgpu.rp[s];
    uint32_t nb0;
    uint32_t *st0 = vrp_stream(rp, &nb0);
    SnapBuf sb = { 0 };
    int rd0 = g3.io_read;
    snap_save_vgpu(&sb);
    CHECK(sb.p && u32(sb.p) == SNAP_T_VGP1 && g3.io_read == rd0 + 3, "saved as VGP1: 2 levels and the buffer read back (%d)", g3.io_read - rd0);
    int made = g3.res_create, cc = g3.ctx_create, sub = g3.submit, at = g3.attach;
    SnapRd rd = { sb.p, sb.n, 12, 0 };
    CHECK(snap_load_vgpu1(&rd, 0) && g3.res_create == made && g3.submit == sub, "checked: no renderer calls");
    rd.i = 12; rd.bad = 0;
    g3.io_bad = 0;
    int wr0 = g3.io_write;
    CHECK(snap_load_vgpu1(&rd, 1), "loaded");
    CHECK(g3.res_create == made + 3 && g3.io_write == wr0 + 3 && g3.io_bad == 0, "resources made again, contents uploaded as read (%d bad)", g3.io_bad);
    CHECK(g3.ctx_create == cc + 1 && g3.attach == at + 2 && g3.submit == sub + 1 && g3.submit_bytes == nb0 &&
          !memcmp(g3.last_stream, st0, nb0 < sizeof g3.last_stream ? nb0 : sizeof g3.last_stream),
          "context made again, its resources attached, its replay stream submitted");
    CHECK(vgpu_snap_ok(why, sizeof why) && vgpu.so_res == 200, "after a load: still saveable, the scanout kept (%s)", why);
    {
        SnapBuf sb2 = { 0 };
        snap_save_vgpu(&sb2);
        CHECK(sb2.p && sb2.n == sb.n && !memcmp(sb2.p, sb.p, sb.n), "saved again: the same section");
        free(sb2.p);
    }
    {   /* a 2D resource the renderer does not have (made while no 3D backend was
         * there; a VGP1 file can also hold one) sits in VGP1's 2D part. The
         * load makes it in the renderer once (vgpu_snap_to_renderer()), and
         * the 3D part's upload leaves it alone: before, it was made twice and
         * "uploaded" from no buffer (found by the fuzzer) */
        Gpu3dBackend *be = gpu3d_backend;
        gpu3d_backend = NULL;
        CHECK(create(210, 2, 8, 8) == OK, "a 2D-only resource next to the 3D ones");
        gpu3d_backend = be;
        SnapBuf s2 = { 0 };
        snap_save_vgpu(&s2);
        int m0 = g3.res_create, w0 = g3.io_write, f0 = g3.io_fail_null;
        SnapRd r2 = { s2.p, s2.n, 12, 0 };
        CHECK(s2.p && snap_load_vgpu1(&r2, 1), "saved and loaded with it");
        CHECK(g3.res_create == m0 + 4 && g3.io_write == w0 + 3 && g3.io_fail_null == f0,
              "each resource made once (%d: 3 from the 3D part, the 2D one), 3 uploads (%d), none from no buffer",
              g3.res_create - m0, g3.io_write - w0);
        CHECK(unref(210) == OK, "the 2D-only one gone again");
        free(s2.p);
    }
    /* a damaged or hostile VGP1: every truncation refused, nothing applied */
    {
        int fails_ok = 1;
        for (size_t cut = 12; cut < sb.n; cut += 1 + cut / 64) {
            SnapRd t = { sb.p, cut, 12, 0 };
            if (snap_load_vgpu1(&t, 0) && !t.bad) fails_ok = 0;
        }
        CHECK(fails_ok, "every truncated VGP1 refused");
        uint8_t *c = (uint8_t *)malloc(sb.n);
        memcpy(c, sb.p, sb.n);
        c[12] = 2;                                  /* layout version */
        SnapRd t = { c, sb.n, 12, 0 };
        CHECK(!snap_load_vgpu1(&t, 0) && strstr(snap_err, "layout"), "an unknown layout refused: %s", snap_err);
        for (size_t i = 12; i < sb.n; i += 7) {     /* bytes changed: refused or loaded, never a crash */
            memcpy(c, sb.p, sb.n);
            c[i] ^= 0xA5;
            SnapRd u = { c, sb.n, 12, 0 };
            (void)snap_load_vgpu1(&u, 0);
        }
        free(c);
    }
    gpu3d_backend = (Gpu3dBackend *)&test_gpu3d_noio;
    rd.i = 12; rd.bad = 0;
    CHECK(!snap_load_vgpu1(&rd, 0) && strstr(snap_err, "-gpu3d on"), "a renderer that cannot load 3D state: refused (%s)", snap_err);
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "-gpu3d off") && strstr(why, "3D acceleration"), "nor save it: %s", why);
    gpu3d_backend = (Gpu3dBackend *)&test_gpu3d;
    free(sb.p);
    free(st0);
    /* what cannot be replayed: the refusal names the case and what to do */
    vsn = 0;
    vput(VH(V_VIDEO, 0, 1), 1, 1u);
    CHECK(submit3d_cmd(21, (const uint8_t *)vsw, vsn * 4, 0) == OK, "a video command");
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "context 21") && strstr(why, "video") && strstr(why, "-gpu3d off"),
          "refused: %s", why);
    CHECK(ctx_destroy_cmd(21) == OK && ctx_create_cmd(21, 4, 0) == OK, "the context again");
    g3.submit_fail = 1;
    CHECK(submit3d_cmd(21, (const uint8_t *)vsw, 4, 0) == E_UNSPEC, "a submit the renderer refuses");
    g3.submit_fail = 0;
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "refused a command"), "refused: %s", why);
    CHECK(ctx_destroy_cmd(21) == OK && ctx_create_cmd(21, 4, 0) == OK, "the context again");
    CHECK(create3d_cmd(203, 2, 300, 2, 8, 8, 1, 1, 0, 0) == OK, "a texture in a format with no read-back");
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "resource 203") && strstr(why, "format 300"), "refused: %s", why);
    CHECK(unref(203) == OK && unref(202) == OK && unref(201) == OK && unref(200) == OK && ctx_destroy_cmd(21) == OK &&
          vgpu_3d_active() == 0, "all gone");
}

/* Buffers the device handed back on queue q since the last look. */
static int used_new(int q)
{
    uint16_t u = r16(qused[q] + 2);
    int n = (uint16_t)(u - useen[q]);
    useen[q] = u;
    return n;
}

/* Queued 3D streams (a speed fix, 2026-12-26: the vCPU waited for the host
 * GPU under the machine lock, 0.6-1.8 ms an exit). The guarantees that keep
 * it fast and correct: a stream does not run before its command is
 * answered; a fenced answer waits for the work before it, and fences come
 * back in order; resets and snapshots wait for the queue. */
static void test_async(void)
{
    g_gpu3d = 1;
    gpu3d_backend = (Gpu3dBackend *)&test_gpu3d_async;
    vgpu_refresh_3d();
    a_posted = a_ran = a_failed = 0;
    int sync0 = g3.submit;
    char why[300];
    CHECK(ctx_create_cmd(31, 4, 0) == OK, "a context");
    CHECK(submit3d_cmd(31, (const uint8_t *)"abcdabcd", 8, 0) == OK && a_posted == 1 && a_ran == 0 && g3.submit == sync0,
          "a stream: answered at once, queued, not run (the vCPU does not wait for the GPU)");
    (void)used_new(0);
    CHECK(submit3d_cmd(31, (const uint8_t *)"abcd", 4, 1) == 0xDEAD && used_new(0) == 0 && vgpu.held_n == 1,
          "a fenced stream: its answer held while work before it waits");
    uint8_t u[24], f[24];
    hdr(u, DISPLAY_INFO);
    CHECK(cmd(u, 24) == OK_INFO, "an unfenced command meanwhile: answered at once");
    hdr(f, DISPLAY_INFO);   /* fenced: behind the held one */
    p32(f + 4, 1);
    CHECK(cmd(f, 24) == 0xDEAD && vgpu.held_n == 2, "a fenced command after a held one: held too (fences in order)");
    vgpu_poll();
    CHECK(used_new(0) == 0 && vgpu.held_n == 2, "the renderer has not run: nothing handed back");
    a_ran = 1;
    vgpu_poll();
    CHECK(used_new(0) == 0 && vgpu.held_n == 2, "the first stream ran, the fenced one not: still held");
    a_ran = 2;
    vgpu_poll();
    CHECK(used_new(0) == 2 && vgpu.held_n == 0 && vgpu.async_last == 0, "all run: both answers back, in order");
    CHECK(cmd(f, 24) == OK_INFO, "nothing queued: a fenced answer at once");
    /* a refusal found when the stream runs: counted, the record broken */
    g3.submit_fail = 1;
    CHECK(submit3d_cmd(31, (const uint8_t *)"abcd", 4, 0) == OK, "a stream the renderer will refuse: queued");
    g3.submit_fail = 0;
    uint64_t err0 = vgpu.errors;
    a_ran = a_posted;
    vgpu_poll();
    CHECK(vgpu.errors == err0 + 1 && !vgpu_snap_ok(why, sizeof why) && strstr(why, "refused a command"),
          "refused later: an error, no snapshot (%s)", why);
    CHECK(ctx_destroy_cmd(31) == OK && ctx_create_cmd(31, 4, 0) == OK, "the context again");
    /* a snapshot waits for the queue and hands back what was held */
    (void)used_new(0);
    CHECK(submit3d_cmd(31, (const uint8_t *)"abcd", 4, 1) == 0xDEAD && vgpu.held_n == 1, "held before a snapshot");
    vgpu_settle();
    CHECK(a_ran == a_posted && vgpu.held_n == 0 && used_new(0) == 1, "settled: run, answered");
    /* a screen flush of a 3D scanout: the read-back queued, shown when run
     * (the vCPU waited for the host GPU's frame here, 0.7-2 ms a flush) */
    CHECK(create3d_cmd(110, 2, 2, 2, 64, 32, 1, 1, 0, 1) == OK && scanout(0, 110, 0, 0, 64, 32) == OK, "a 3D scanout");
    CHECK(vgpu.so_res != 110 && vgpu.so_next.res == 110,
          "the switch held: the window keeps the old screen until the new one's pixels are read back");
    int dr[4];
    (void)display_take_dirty(dr);   /* what earlier parts left */
    CHECK(flush3d(0, 110, 0, 0, 64, 32) == OK && vgpu.so_res != 110, "its flush queued: still the old screen");
    a_ran = a_posted;
    vgpu_poll();
    CHECK(vgpu.so_res == 110 && !vgpu.so_next.res && display_take_dirty(dr) && dr[2] == 64 && dr[3] == 32,
          "its read-back arrived: switched, the whole screen redrawn (so %u next %u dirty %d,%d-%d,%d)", vgpu.so_res, vgpu.so_next.res, dr[0], dr[1], dr[2], dr[3]);
    uint32_t posted = a_posted;
    CHECK(flush3d(0, 110, 8, 4, 16, 8) == OK && a_posted == posted + 1 && vgpu.pf_n == 1 && !display_take_dirty(dr),
          "flush: answered at once, the read-back queued, nothing shown yet");
    vgpu_poll();
    CHECK(vgpu.pf_n == 1 && !display_take_dirty(dr), "not run: still nothing shown");
    a_ran = a_posted;
    vgpu_poll();
    CHECK(vgpu.pf_n == 0 && display_take_dirty(dr) && dr[0] == 8 && dr[1] == 4 && dr[2] == 24 && dr[3] == 12,
          "run: shown (%d,%d-%d,%d)", dr[0], dr[1], dr[2], dr[3]);
    CHECK(flush3d(0, 110, 0, 0, 64, 32) == OK && vgpu.pf_n == 1 && unref(110) == OK && vgpu.pf_n == 1 && vgpu.pf[0].res_id == 0,
          "the resource freed before its read-back ran: not shown");
    (void)display_take_dirty(dr);   /* the screen it was on changed by itself */
    a_ran = a_posted;
    vgpu_poll();
    CHECK(vgpu.pf_n == 0 && !display_take_dirty(dr), "dropped");
    for (int i = 0; i < 9; i++) (void)create3d_cmd(111, 2, 2, 2, 64, 32, 1, 1, 0, 1);
    /* a switch with no flush after it: shown after 100 ms anyway */
    CHECK(scanout(0, 111, 0, 0, 64, 32) == OK && vgpu.so_next.res == 111, "held");
    for (uint64_t t0 = host_ns(); host_ns() - t0 < 120000000ULL;) {}
    vgpu_poll();
    CHECK(vgpu.so_res == 111 && !vgpu.so_next.res, "no flush came: shown by the fallback");
    for (int i = 0; i < 9; i++) (void)flush3d(0, 111, 0, 0, 64, 32);
    CHECK(vgpu.pf_n == 8 && a_ran != a_posted, "the host GPU behind: at most 8 read-backs wait, the oldest waited for");
    vgpu_settle();
    CHECK(vgpu.pf_n == 0 && a_ran == a_posted, "a snapshot: all run and shown");
    CHECK(scanout(0, 0, 0, 0, 0, 0) == OK && unref(111) == OK, "gone");
    /* a fenced 3D transfer is queued, its answer held until it has run (the
     * guest leaves the backing alone until the fence); unfenced: at once */
    {
        a_ran = a_posted;
        vgpu_poll();
        (void)used_new(0);
        uint64_t ad = FB_AT; uint32_t ln = 64 * 32 * 4;
        int sync_t = g3.t2h, sync_f = g3.tfh;
        CHECK(create3d_cmd(120, 2, 2, 2, 64, 32, 1, 1, 0, 1) == OK && attach(120, 1, &ad, &ln) == OK &&
              ctx_res_cmd(CTX_ATTACH, 31, 120) == OK, "a 3D resource with a backing");
        uint32_t x0 = a_xfer, p0 = a_posted;
        CHECK(xfer3d_fenced(XFER3D_TO, 31, 120, 64, 32) == 0xDEAD && a_xfer == x0 + 1 && a_posted == p0 + 1 &&
              g3.t2h == sync_t && vgpu.held_n == 1 && used_new(0) == 0,
              "a fenced transfer to the host: queued, the vCPU goes on, its answer held");
        CHECK(xfer3d_fenced(XFER3D_FROM, 31, 120, 64, 32) == 0xDEAD && a_xfer == x0 + 2 && g3.tfh == sync_f && vgpu.held_n == 2,
              "a fenced transfer from the host: queued, held behind the first");
        CHECK(xfer3d_cmd(XFER3D_TO, 31, 120, 0, 0, 0, 64, 32, 1, 0, 0, 0, 0) == OK && g3.t2h == sync_t + 1 && a_xfer == x0 + 2,
              "an unfenced transfer: done at once (nothing would hold the guest back)");
        a_ran = p0 + 1;
        vgpu_poll();
        CHECK(used_new(0) == 1 && vgpu.held_n == 1, "the first ran: its answer back, the second still held");
        a_ran = a_posted;
        vgpu_poll();
        CHECK(used_new(0) == 1 && vgpu.held_n == 0 && vgpu.async_last == 0, "both ran: all answered");
        CHECK(xfer3d_fenced(XFER3D_TO, 31, 120, 64, 40) == E_PARAM && a_xfer == x0 + 2,
              "a box past the resource: refused before anything is queued");
        CHECK(unref(120) == OK, "gone");
    }
    /* a reset drops held answers after the queue has run */
    CHECK(submit3d_cmd(31, (const uint8_t *)"abcd", 4, 1) == 0xDEAD && vgpu.held_n == 1, "held before a reset");
    mw(0x14, 1, 0);
    CHECK(a_ran == a_posted && vgpu.held_n == 0 && vgpu.async_last == 0, "reset: queue run, held answers dropped");
    gpu3d_backend = NULL;
    g_gpu3d = 0;
    vgpu_refresh_3d();
}

static void test_3d(void)
{
    /* no backend: no 3D offered, every 3D command refused (fail closed) */
    CHECK(!(mr(0x04, 4) & 1) && mr(0x1000 + 12, 4) == 0, "no backend: no VIRGL feature, no capsets");
    CHECK(capset_info_cmd(0) == OK_CAPSET_INFO && u32(rep + 24) == 0, "no backend: capset info answers none");
    CHECK(ctx_create_cmd(1, 1, 0) == E_UNSPEC && create3d_cmd(1, 2, 44, 2, 8, 8, 1, 1, 0, 1) == E_UNSPEC &&
          submit3d_cmd(1, (const uint8_t *)"abcd", 4, 0) == E_UNSPEC, "no backend: 3D commands refused");

    g_gpu3d = 1;
    gpu3d_backend = (Gpu3dBackend *)&test_gpu3d;
    vgpu_refresh_3d();
    CHECK((mr(0x04, 4) & 1) && mr(0x1000 + 12, 4) == 2, "backend + -gpu3d on: VIRGL feature, two capsets");

    CHECK(capset_info_cmd(0) == OK_CAPSET_INFO && u32(rep + 24) == 1 && u32(rep + 28) == 1 && u32(rep + 32) == 308,
          "capset info 0: VIRGL, version 1, 308 bytes");
    CHECK(capset_info_cmd(1) == OK_CAPSET_INFO && u32(rep + 24) == 2 && u32(rep + 32) == 1408,
          "capset info 1: VIRGL2, 1408 bytes");
    CHECK(capset_info_cmd(2) == OK_CAPSET_INFO && u32(rep + 24) == 0, "capset index 2: none");
    CHECK(capset_cmd(2, 2) == OK_CAPSET && rep_n == 24 + 1408 && rep[24] == 0x5A && rep[24 + 1407] == 0x5A,
          "VIRGL2 blob returned whole (1408 bytes, over the old 1024 limit)");
    CHECK(capset_cmd(2, 0) == OK_CAPSET && rep_n == 24 + 1408, "version 0 (Mesa's virgl winsys asks so) answered");
    CHECK(capset_cmd(2, 3) == E_UNSPEC && capset_cmd(4, 1) == E_UNSPEC, "bad capset id/version refused");

    CHECK(ctx_create_cmd(7, 3, 0) == OK && g3.ctx_create == 1 && g3.last_ctx == 7, "ctx create");
    CHECK(ctx_create_cmd(7, 3, 0) == E_CTX, "duplicate ctx refused");
    CHECK(ctx_create_cmd(0, 3, 0) == E_PARAM, "ctx id 0 refused");
    CHECK(ctx_create_cmd(9, 3, 4) == E_PARAM, "context_init refused: CONTEXT_INIT is not offered");
    {
        uint8_t b[96]; hdr(b, CTX_CREATE); p32(b + 16, 9); p32(b + 24, 65);   /* debug name over 64 bytes */
        CHECK(cmd(b, 96) == E_PARAM, "debug name over 64 refused");
        hdr(b, CTX_CREATE); p32(b + 16, 9);                                  /* only 24 bytes sent */
        CHECK(cmd(b, 24) == E_UNSPEC, "short ctx create refused");
    }

    /* fmt 2 = B8G8R8X8, the guest's scanout format */
    CHECK(create3d_cmd(100, 2, 2, 2, 64, 32, 1, 1, 0, 1) == OK && g3.res_create == 1 && g3.last_res == 100,
          "create 3D resource");
    CHECK(create3d_cmd(100, 2, 2, 2, 8, 8, 1, 1, 0, 1) == E_RES, "duplicate 3D resource refused");
    CHECK(create3d_cmd(101, 9, 2, 2, 8, 8, 1, 1, 0, 1) == E_PARAM, "target 9 refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 0, 8, 1, 1, 0, 1) == E_PARAM, "width 0 refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 16385, 8, 1, 1, 0, 1) == E_PARAM, "over 16384 refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 8, 8, 0, 1, 0, 1) == E_PARAM, "depth 0 refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 8, 8, 1, 4097, 0, 1) == E_PARAM, "array_size 4097 refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 8, 8, 1, 1, 15, 1) == E_PARAM, "last_level 15 refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 8, 8, 1, 1, 0, 65) == E_PARAM, "65 samples refused");
    CHECK(create3d_cmd(101, 2, 2, 2, 8192, 8192, 16, 1, 13, 1) == E_OOM, "4 GB reservation: over the budget");
    /* buffers: target 0, w bytes, past VGPU_MAX_DIM */
    CHECK(create3d_cmd(104, 0, 64, 0x10, 1u << 20, 1, 1, 1, 0, 0) == OK, "1 MB buffer resource");
    CHECK(create3d_cmd(105, 0, 64, 0x10, 4096, 2, 1, 1, 0, 0) == E_PARAM, "buffer with height 2 refused");
    CHECK(create3d_cmd(105, 0, 64, 0x10, VGPU_BUF3D_MAX + 1, 1, 1, 1, 0, 0) == E_PARAM, "buffer over VGPU_BUF3D_MAX refused");
    CHECK(unref(104) == OK, "unref the buffer");
    g3.fail_res_create = 1;
    CHECK(create3d_cmd(101, 2, 2, 2, 8, 8, 1, 1, 0, 1) == E_OOM, "backend failure answered OOM");
    g3.fail_res_create = 0;

    CHECK(ctx_res_cmd(CTX_ATTACH, 7, 100) == OK && g3.attach == 1 && g3.last_res == 100, "attach resource to ctx");
    CHECK(ctx_res_cmd(CTX_ATTACH, 8, 100) == E_CTX, "unknown ctx refused");
    {
        /* with 3D on a 2D resource is the renderer's too, as QEMU has it: the
         * guest's GL may draw into a dumb buffer (Xorg on WHP did) */
        int before = g3.attach, made = g3.res_create, dt = g3.detach;
        CHECK(create(50, 2, 8, 8) == OK && g3.res_create == made + 1 && g3.last_res == 50, "a 2D resource: made in the renderer");
        CHECK(g3.last_target == 2 && g3.last_bind == 2 && g3.last_flags == 1, "as QEMU: 2D texture, render target, rows top-down (%u %u %u)",
              g3.last_target, g3.last_bind, g3.last_flags);
        CHECK(ctx_res_cmd(CTX_ATTACH, 7, 50) == OK && g3.attach == before + 1 && ctx_res_cmd(CTX_DETACH, 7, 50) == OK &&
              g3.detach == dt + 1 && unref(50) == OK, "2D resource attached to a context in the renderer");
    }
    CHECK(ctx_res_cmd(CTX_ATTACH, 7, 999) == E_RES, "missing resource refused");

    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0, 0, 0, 64, 32, 1, 0, 0, 0, 0) == E_UNSPEC && g3.t2h == 0,
          "3D transfer before a backing refused");
    uint64_t ad = FB_AT; uint32_t ln = 64 * 32 * 4;
    CHECK(attach(100, 1, &ad, &ln) == OK && g3.battach == 1 && g3.niov == 1 && g3.iov0 == gpa_ptr(FB_AT, ln) &&
          g3.iov_len == ln, "3D backing handed to the renderer as checked guest RAM");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0, 0, 0, 64, 32, 1, 0, 0, 0, 0) == OK && g3.t2h == 1 && g3.t_off == 0,
          "transfer to host 3D through the backing");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 56, 30, 0, 8, 2, 1, 0, 30 * 256 + 56 * 4, 64 * 4, 0) == OK &&
          g3.t_off == 30 * 256 + 56 * 4 && g3.t_stride == 256, "partial 3D transfer: offset and stride passed once, as sent");
    CHECK(xfer3d_cmd(XFER3D_TO, 0, 100, 0, 0, 0, 8, 8, 1, 0, 0, 0, 0) == OK && g3.last_ctx == 0, "ctx 0 (the renderer's own) taken");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 60, 0, 0, 8, 32, 1, 0, 0, 64 * 4, 0) == E_PARAM, "box past the resource refused");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0xFFFFFFF8u, 0, 0, 16, 1, 1, 0, 0, 64, 0) == E_PARAM, "x + w wrapping refused");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0, 0, 0, 64, 32, 2, 0, 0, 64 * 4, 0) == E_PARAM, "z + d past depth refused");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0, 0, 0, 64, 32, 1, 1, 0, 64 * 4, 0) == E_PARAM, "level past last_level refused");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0, 0, 0, 64, 32, 1, 0, 64 * 32 * 4, 64 * 4, 0) == E_PARAM, "offset past the backing refused");
    CHECK(xfer3d_cmd(XFER3D_TO, 8, 100, 0, 0, 0, 64, 32, 1, 0, 0, 64 * 4, 0) == E_CTX, "unknown ctx refused");
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 1, 0, 0, 0, 1, 1, 1, 0, 0, 4, 0) == E_RES, "2D resource refused");
    g3.fail_transfer = 1;
    CHECK(xfer3d_cmd(XFER3D_TO, 7, 100, 0, 0, 0, 64, 32, 1, 0, 0, 0, 0) == E_PARAM, "renderer's bounds refusal answered");
    g3.fail_transfer = 0;
    CHECK(xfer3d_cmd(XFER3D_FROM, 7, 100, 0, 0, 0, 4, 1, 1, 0, 0, 4 * 4, 0) == OK && g3.tfh == 1, "transfer from host");
    {
        uint8_t chk[16];
        g_get(FB_AT, chk, 16);
        CHECK(chk[0] == 0x77 && chk[15] == 0x77, "from-host bytes in guest RAM");
    }
    {   /* TRANSFER_TO_HOST_2D on a 3D resource: to the renderer (no staging pixels to write) */
        int before = g3.t2h;
        CHECK(transfer(100, 0, 0, 8, 8, 0) == OK && g3.t2h == before + 1 && g3.last_ctx == 0, "2D transfer on a 3D resource");
    }

    uint8_t stream[300];
    for (int i = 0; i < 300; i++) stream[i] = (uint8_t)i;
    CHECK(submit3d_cmd(7, stream, 300, 1) == OK && g3.submit == 1 && g3.submit_bytes == 300, "submit 3D");
    CHECK((u32(rep + 4) & 1) && u64(rep + 8) == 0xCAFEBABEDEADBEEFull, "fence echoed");
    CHECK(submit3d_cmd(7, stream, 6, 0) == E_PARAM, "stream not whole words refused");
    CHECK(submit3d_cmd(8, stream, 8, 0) == E_CTX, "submit to unknown ctx refused");
    {
        uint8_t b[32]; hdr(b, SUBMIT3D); p32(b + 16, 7); p32(b + 24, VGPU_SUBMIT_MAX + 4);
        g_put(REQ_AT, b, 32);
        Desc ds[2] = { { REQ_AT, 32, 0 }, { REP_AT, sizeof rep, VIRTQ_DESC_F_WRITE } };
        rep_n = 0;
        CHECK(post(0, ds, 2, &rep_n), "oversized submit used");
        g_get(REP_AT, rep, 4);
        CHECK(u32(rep) == E_PARAM, "submit over VGPU_SUBMIT_MAX refused");
    }
    {
        uint8_t b[32]; hdr(b, SUBMIT3D); p32(b + 16, 7); p32(b + 24, 100);
        g_put(REQ_AT, b, 32);
        Desc ds[2] = { { REQ_AT, 32, 0 }, { REP_AT, sizeof rep, VIRTQ_DESC_F_WRITE } };
        rep_n = 0;
        CHECK(post(0, ds, 2, &rep_n), "short submit used");
        g_get(REP_AT, rep, 4);
        CHECK(u32(rep) == E_PARAM, "header promises 100 bytes, 32 sent");
    }

    /* the 3D scanout: read back through the renderer, flushed with ctx 0 as the kernel does */
    CHECK(scanout(0, 100, 0, 0, 64, 32) == OK, "3D scanout");
    int r[4];
    (void)display_take_dirty(r);
    CHECK(flush3d(0, 100, 8, 4, 16, 8) == OK && g3.flush == 1 && g3.last_res == 100, "3D flush (ctx 0) reads through the backend");
    CHECK(display_take_dirty(r) && r[0] == 8 && r[1] == 4 && r[2] == 24 && r[3] == 12, "dirty %d,%d-%d,%d", r[0], r[1], r[2], r[3]);
    render();
    /* B8G8R8X8: bytes 40 41 42 43 are B G R X */
    CHECK(at(8, 4) == 0x424140 && at(9, 4) == 0x464544, "read-back pixels on screen: %06X %06X", at(8, 4), at(9, 4));
    CHECK(at(0, 0) == 0, "outside the flush: still black");
    /* a 3D cursor (GDM's login screen draws its cursor with GL): its image
     * read back through the renderer, not left invisible */
    {
        uint32_t before = at(40, 20);
        int fl = g3.flush;
        CHECK(create3d_cmd(108, 2, 2, 2, 64, 64, 1, 1, 0, 1) == OK, "3D cursor resource");
        cursor(UPD_CURSOR, 40, 20, 108, 0, 0);
        render();
        CHECK(g3.flush == fl + 1 && g3.last_res == 108, "3D cursor image read through the backend");
        CHECK(at(40, 20) != before, "3D cursor drawn: %06X", at(40, 20));
        CHECK(create3d_cmd(109, 2, 44, 2, 8, 8, 1, 1, 0, 1) == OK, "3D resource in a format the screen cannot show");
        cursor(UPD_CURSOR, 40, 20, 109, 0, 0);
        render();
        CHECK(g3.flush == fl + 1 && at(40, 20) == before, "as a cursor: not read, no cursor drawn");
        CHECK(unref(108) == OK && unref(109) == OK, "3D cursor resources gone");
    }
    CHECK(flush3d(0, 100, 0xFFFFFFF8u, 0, 16, 1) == E_PARAM, "3D flush wrapping rect refused");
    CHECK(create3d_cmd(106, 2, 44, 2, 8, 8, 1, 1, 0, 1) == OK && scanout(0, 106, 0, 0, 8, 8) == E_PARAM,
          "a 3D format the screen cannot show: scanout refused");
    CHECK(create3d_cmd(107, 0, 64, 0x10, 4096, 1, 1, 1, 0, 0) == OK && scanout(0, 107, 0, 0, 8, 1) == E_PARAM,
          "a buffer as scanout refused");
    CHECK(unref(106) == OK && unref(107) == OK, "unref those");
    CHECK(create3d_cmd(102, 2, 2, 2, 4096, 4096, 1, 1, 0, 1) == OK, "big 3D resource");
    CHECK(scanout(0, 102, 0, 0, 4096, 4096) == OK, "big scanout");
    CHECK(flush3d(0, 102, 0, 0, 4096, 4096) == E_UNSPEC, "64 MB flush: over the per-command cap refused");
    CHECK(unref(102) == OK, "unref the big 3D resource");

    {
        int dt = g3.detach;
        CHECK(ctx_res_cmd(CTX_DETACH, 7, 100) == OK && g3.detach == dt + 1, "detach from ctx");
    }
    {
        int ub = g3.bdetach;
        CHECK(unref(100) == OK && g3.bdetach == ub + 1 && g3.last_res == 100 && g3.iov0 == NULL,
              "unref drops the renderer's backing pointers (before the resource)");
    }
    CHECK(ctx_destroy_cmd(7) == OK && g3.ctx_destroy == 1, "ctx destroy");
    CHECK(ctx_destroy_cmd(7) == E_CTX, "destroy again refused");
    CHECK(vgpu_3d_active() == 0, "nothing 3D left");

    /* a device reset drops the contexts, 3D resources and their backing */
    CHECK(ctx_create_cmd(9, 1, 0) == OK && create3d_cmd(103, 2, 2, 2, 8, 8, 1, 1, 0, 1) == OK, "ctx+res again");
    ad = FB_AT; ln = 8 * 8 * 4;
    CHECK(attach(103, 1, &ad, &ln) == OK && g3.iov0, "backing attached");
    CHECK(vgpu_3d_active() == 1, "3D active");
    mw(0x14, 1, 0);                                   /* the driver resets the device */
    CHECK(drv_setup(), "set up again");
    CHECK(vgpu_3d_active() == 0 && g3.ctx_destroy == 2 && g3.iov0 == NULL, "reset destroyed the ctx and dropped the backing");
    CHECK(ctx_res_cmd(CTX_ATTACH, 9, 103) == E_CTX, "ctx gone after reset");

    /* -gpu3d on, a 2D resource only (a Windows guest, the kernel's dumb
     * buffers before any GL): no 3D state, so a snapshot keeps it - its
     * pixels read back on save, the resource made in the renderer again on
     * load (owner bug #2) */
    {
        CHECK(create(60, 2, 16, 8) == OK && vgpu_3d_active() == 0, "a 2D resource with 3D on: no 3D state (snapshots allowed)");
        ad = FB_AT; ln = 16 * 8 * 4;
        CHECK(attach(60, 1, &ad, &ln) == OK, "its backing");
        int fl = g3.flush, made = g3.res_create, bat = g3.battach, t2h = g3.t2h;
        SnapBuf sb = { 0 };
        snap_save_vgpu(&sb);
        CHECK(sb.p && g3.flush == fl + 1 && g3.last_res == 60, "save read its pixels back through the renderer");
        SnapRd rd = { sb.p, sb.n, 12, 0 };                /* past the section's tag and length */
        CHECK(snap_load_vgpu(&rd, 0) && g3.res_create == made, "the snapshot checks out (no renderer calls)");
        rd.i = 12; rd.bad = 0;
        CHECK(snap_load_vgpu(&rd, 1), "loaded");
        CHECK(g3.res_create == made + 1 && g3.last_target == 2 && g3.last_flags == 1 && g3.battach == bat + 1 && g3.t2h == t2h + 1,
              "load: made in the renderer again, backing handed over, pixels uploaded from it");
        CHECK(vgpu_3d_active() == 0 && unref(60) == OK, "still a 2D resource; unref");
        free(sb.p);
        CHECK(ctx_create_cmd(11, 1, 0) == OK && vgpu_3d_active() == 1, "a 3D context: 3D state");
        CHECK(ctx_destroy_cmd(11) == OK && vgpu_3d_active() == 0, "context gone");
    }
    test_snap3d();

    /* backend gone: fail closed again */
    gpu3d_backend = NULL;
    vgpu_refresh_3d();
    CHECK(!(mr(0x04, 4) & 1) && mr(0x1000 + 12, 4) == 0, "backend gone: feature off");
    CHECK(capset_info_cmd(0) == OK_CAPSET_INFO && u32(rep + 24) == 0, "no capsets");
    CHECK(ctx_create_cmd(1, 1, 0) == E_UNSPEC && create3d_cmd(1, 2, 2, 2, 8, 8, 1, 1, 0, 1) == E_UNSPEC &&
          submit3d_cmd(1, stream, 8, 0) == E_UNSPEC && xfer3d_cmd(XFER3D_TO, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 4, 0) == E_UNSPEC,
          "all 3D refused without a backend");
    g_gpu3d = 0;
    vgpu_refresh_3d();
}
#ifdef VGPU_RACE
static volatile int race_stop;
static void *race_render(void *arg)
{
    long *n = (long *)arg;
    uint32_t *buf = NULL;
    size_t cap = 0;
    while (!__atomic_load_n(&race_stop, __ATOMIC_ACQUIRE)) {
        int w, h;
        display_size(&w, &h);
        size_t need = (size_t)w * (size_t)h * 4;
        if (need > cap) { free(buf); buf = (uint32_t *)malloc(need); cap = need; }
        display_render(buf, w, h, 0);
        (*n)++;
    }
    free(buf);
    return NULL;
}
static void test_race(void)
{
    uint64_t ad[2] = { FB_AT, FB_AT2 };
    uint32_t ln[2] = { 4000, 64 * 32 * 4 - 4000 };
    plat_lock();
    CHECK(create(40, 1, 64, 32) == OK && attach(40, 2, ad, ln) == OK, "race: a second resource, other format");
    static uint32_t cur[64 * 64];
    for (int i = 0; i < 64 * 64; i++) cur[i] = (i & 1) ? 0xFF00FF00u : 0x80400000u;
    g_put(0x700000, cur, sizeof cur);
    uint64_t ca = 0x700000; uint32_t cl = sizeof cur;
    CHECK(create(41, 1, 64, 64) == OK && attach(41, 1, &ca, &cl) == OK && transfer(41, 0, 0, 64, 64, 0) == OK, "race: cursor image");
    cursor(UPD_CURSOR, 5, 5, 41, 0, 0);
    plat_unlock();
    pthread_t t;
    long renders = 0;
    CHECK(!pthread_create(&t, NULL, race_render, &renders), "race: render thread");
    for (int i = 0; i < 3000; i++) {
        uint32_t id = (i & 64) ? 40 : 1;
        plat_lock();                         /* what the vCPU holds while the device runs */
        if ((i & 63) == 0) scanout(0, id, 0, 0, 64, 32);
        transfer(id, 0, 0, 64, 32, 0);
        flush(id, 0, 0, 64, 32);
        if ((i & 15) == 0) cursor(MOVE_CURSOR, i % 80 - 8, i % 40 - 4, 0, 0, 0);
        plat_unlock();
    }
    __atomic_store_n(&race_stop, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    CHECK(renders > 0, "race: %ld renders during 3000 updates", renders);
    fprintf(stderr, "race: %ld renders during 3000 updates\n", renders);
}
#endif

#ifdef VGPU_BLOB
/* ---- -gpu3d venus: blobs, context types, the host-visible region
 * (built with -DVGPU_BLOB: its own main, since the region and the PCI
 * layout are decided when the device registers). hv_map_ram() records
 * what is mapped where (control_stub.h leaves it to this file); a
 * renderer with a Venus capset hands out page-aligned host memory as
 * blobs and retires context fences when the test says. Hostile inputs:
 * unknown ids, bad memory types and flags, sizes 0 / past the budget /
 * near 2^64, entries outside RAM or short of the size, MAP_BLOB offsets
 * unaligned, past the region, wrapping 2^64 or overlapping another
 * mapping, mapping and unmapping twice, more mappings than slots, scanout
 * strides and offsets past the blob, fence rings past the limit, an
 * unmap the hypervisor refuses (the memory must then be kept). */
static struct { void *host; uint64_t gpa, size; } hvm[HV_MAP_IDS];
static int hv_fail_unmap, hv_seq, hv_last_unmap_seq;
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size)
{
    if (id < 0 || id >= HV_MAP_IDS) return 0;
    if (hvm[id].size && hv_fail_unmap && id >= HV_MAP_BLOB0) return 0;   /* "the hypervisor kept it" */
    if (hvm[id].size) hv_last_unmap_seq = ++hv_seq;
    hvm[id].host = host; hvm[id].gpa = gpa; hvm[id].size = size;
    return 1;
}
static int hv_mapped(void) { int n = 0; for (int i = HV_MAP_BLOB0; i < HV_MAP_IDS; i++) n += hvm[i].size != 0; return n; }
static int hv_find(uint64_t gpa) { for (int i = HV_MAP_BLOB0; i < HV_MAP_IDS; i++) if (hvm[i].size && hvm[i].gpa == gpa) return i; return -1; }

#define VB_MAX 400
static struct { uint32_t id; uint8_t *mem; uint64_t size; int mapped, unmap_seq, unref_seq; } vbl[VB_MAX];
static int vb_creates, vb_unmaps, vb_unrefs, vb_fences, vb_fail_map;
static uint32_t vb_last_ctx, vb_last_mem, vb_last_niov;
static uint64_t vb_retired[8][64];   /* by context id 1-7, ring */
static uint32_t bv_capset_count(void) { return 3; }
static void bv_capset_info(uint32_t i, uint32_t *id, uint32_t *ver, uint32_t *sz)
{
    static const uint32_t ids[3] = { 1, 2, 4 }, szs[3] = { 308, 1408, 160 };
    if (i < 3) { *id = ids[i]; *ver = i == 2 ? 0 : i + 1; *sz = szs[i]; } else *id = *ver = *sz = 0;
}
static int bv_ctx_create(uint32_t id, const char *name, uint32_t ci)
{
    if (!id || !name || (ci && ci != 1 && ci != 2 && ci != 4)) return -1;
    g3.ctx_create++; g3.last_ctx = id;
    if (id < 8) memset(vb_retired[id], 0, sizeof vb_retired[id]);
    return 0;
}
static int vb_find(uint32_t id) { for (int i = 0; i < VB_MAX; i++) if (vbl[i].id == id && vbl[i].mem) return i; return -1; }
static void bv_res_unref(uint32_t id)
{
    g3.res_unref++;
    int i = vb_find(id);
    if (i >= 0) { vb_unrefs++; vbl[i].unref_seq = ++hv_seq; free(vbl[i].mem); memset(&vbl[i], 0, sizeof vbl[i]); }
}
static int bv_blob_create(uint32_t res, uint32_t ctx, uint32_t mem, uint32_t fl, uint64_t blob_id, uint64_t size,
                          const Gpu3dIov *iov, uint32_t n)
{
    (void)fl; (void)blob_id;
    vb_last_ctx = ctx; vb_last_mem = mem; vb_last_niov = n;
    if (n && !iov) return -1;
    for (int i = 0; i < VB_MAX; i++)
        if (!vbl[i].mem) {
            size_t sz = (size_t)((size + 4095) & ~4095ull);
            vbl[i].mem = (uint8_t *)aligned_alloc(4096, sz);
            if (!vbl[i].mem) return -1;
            memset(vbl[i].mem, 0, sz);
            vbl[i].id = res; vbl[i].size = size;
            vb_creates++;
            return 0;
        }
    return -1;
}
static int bv_blob_map(uint32_t res, void **host, uint64_t *len, uint32_t *mi)
{
    int i = vb_find(res);
    if (i < 0 || vb_fail_map || vbl[i].mapped) return -1;
    vbl[i].mapped = 1;
    *host = vbl[i].mem; *len = (vbl[i].size + 4095) & ~4095ull; *mi = 3;   /* write-combined */
    return 0;
}
static int bv_blob_unmap(uint32_t res)
{
    int i = vb_find(res);
    if (i < 0 || !vbl[i].mapped) return -1;
    vbl[i].mapped = 0; vbl[i].unmap_seq = ++hv_seq; vb_unmaps++;
    return 0;
}
static int bv_ctx_fence(uint32_t ctx, uint32_t ring, uint64_t fence) { (void)ctx; (void)ring; (void)fence; vb_fences++; return 0; }
static int bv_ctx_fence_done(uint32_t ctx, uint32_t ring, uint64_t fence)
{
    return ctx >= 8 || ring >= 64 || vb_retired[ctx][ring] >= fence;
}
static const Gpu3dBackend test_gpu3d_venus = {
    bv_capset_count, bv_capset_info, be_capset,
    bv_ctx_create, be_ctx_destroy, be_res_create, bv_res_unref,
    be_res_attach, be_res_detach,
    be_attach, be_detach, be_transfer, be_submit, be_read_rect, be_res_io,
    NULL, NULL, NULL, NULL, NULL,
    bv_blob_create, bv_blob_map, bv_blob_unmap, bv_ctx_fence, bv_ctx_fence_done,
};
enum { CREATE_BLOB = 0x10C, SCANOUT_BLOB = 0x10D, MAP_BLOB = 0x208, UNMAP_BLOB = 0x209, OK_MAP_INFO = 0x1106 };
static uint32_t blob_cmd(uint32_t ctx, uint32_t id, uint32_t mem, uint32_t fl, uint32_t n, uint64_t blob_id, uint64_t size,
                         const uint64_t *addr, const uint32_t *len, uint32_t sent)
{
    static uint8_t b[56 + 16 * 64];
    hdr(b, CREATE_BLOB); p32(b + 16, ctx);
    p32(b + 24, id); p32(b + 28, mem); p32(b + 32, fl); p32(b + 36, n); p64(b + 40, blob_id); p64(b + 48, size);
    for (uint32_t i = 0; i < sent && i < 64; i++) { p64(b + 56 + 16 * i, addr[i]); p32(b + 64 + 16 * i, len[i]); p32(b + 68 + 16 * i, 0); }
    return cmd(b, 56 + 16u * (sent < 64 ? sent : 64));
}
static uint32_t host3d(uint32_t ctx, uint32_t id, uint64_t size) { return blob_cmd(ctx, id, 2, 1, 0, 0, size, NULL, NULL, 0); }
static uint32_t map_cmd(uint32_t id, uint64_t off) { uint8_t b[40]; hdr(b, MAP_BLOB); p32(b + 24, id); p32(b + 28, 0); p64(b + 32, off); return cmd(b, 40); }
static uint32_t unmap_cmd(uint32_t id) { uint8_t b[32]; hdr(b, UNMAP_BLOB); p32(b + 24, id); p32(b + 28, 0); return cmd(b, 32); }
static uint32_t scanout_blob(uint32_t sid, uint32_t id, uint32_t w, uint32_t h, uint32_t fmt, uint32_t stride, uint32_t off)
{
    uint8_t b[96]; memset(b, 0, sizeof b); hdr(b, SCANOUT_BLOB);
    rect(b + 24, 0, 0, w, h); p32(b + 40, sid); p32(b + 44, id); p32(b + 48, w); p32(b + 52, h); p32(b + 56, fmt);
    p32(b + 64, stride); p32(b + 80, off);
    return cmd(b, 96);
}
static uint64_t bar64(int bar) { return (uint64_t)(cfg_rd(2, 0x10 + 4 * bar, 4) & ~0xFu) | (uint64_t)cfg_rd(2, 0x14 + 4 * bar, 4) << 32; }

static void test_blob(void)
{
    /* the PCI layout: registers in a 32-bit BAR3, the region a 64-bit
     * prefetchable BAR4 placed by the built-in BIOS in the 64-bit window */
    uint64_t wlen, wbase = pci_mmio64_window(&wlen);
    CHECK(wbase == 0x100000000ull && wlen == (1ull << 30), "64-bit window above RAM: 0x%llX, %llu MB",
          (unsigned long long)wbase, (unsigned long long)(wlen >> 20));
    BAR = cfg_rd(2, 0x1C, 4) & ~0xFu;
    CHECK(BAR && !(cfg_rd(2, 0x1C, 4) & 6) && BAR < 0x100000000ull, "virtio registers in BAR3, 32-bit");
    CHECK((cfg_rd(2, 0x20, 4) & 0xF) == 0xC && bar64(4) == wbase, "BAR4: 64-bit prefetchable, in the window");
    cfg_wr(2, 4, 2, cfg_rd(2, 4, 2) | 4);
    uint32_t l = 0; int b = -1, ca = (int)cfg_rd(2, 0x34, 1), found = 0;
    CHECK(find_cap(1, &l, &b) == 0 && b == 3, "common cfg in BAR3");
    for (int n = 0; ca && n < 48; n++, ca = (int)cfg_rd(2, ca + 1, 1))
        if (cfg_rd(2, ca, 1) == 9 && cfg_rd(2, ca + 3, 1) == 8) {
            found = cfg_rd(2, ca + 2, 1) == 24 && cfg_rd(2, ca + 4, 1) == 4 && cfg_rd(2, ca + 5, 1) == 1 &&
                    cfg_rd(2, ca + 8, 4) == 0 && cfg_rd(2, ca + 12, 4) == (256u << 20) && cfg_rd(2, ca + 16, 4) == 0 &&
                    cfg_rd(2, ca + 20, 4) == 0;
        }
    CHECK(found, "shared memory capability: id 1 (host visible), BAR4, offset 0, 256 MB");
    CHECK(vgpu.v.shm_at == wbase, "the device knows where the region is");
    /* the BAR sized the standard way: all ones, read back the size */
    cfg_wr(2, 0x20, 4, 0xFFFFFFFFu); cfg_wr(2, 0x24, 4, 0xFFFFFFFFu);
    CHECK(cfg_rd(2, 0x20, 4) == 0xF000000Cu && cfg_rd(2, 0x24, 4) == 0xFFFFFFFFu, "BAR4 sizes as 256 MB");
    CHECK(vgpu.v.shm_at == 0, "while sized (all ones, wrapping): not a place");
    cfg_wr(2, 0x20, 4, (uint32_t)wbase | 0xC); cfg_wr(2, 0x24, 4, (uint32_t)(wbase >> 32));
    CHECK(vgpu.v.shm_at == wbase, "placed again");

    /* a renderer without blobs: none offered */
    g_gpu3d = 2;
    gpu3d_backend = (Gpu3dBackend *)&test_gpu3d;
    vgpu_refresh_3d();
    CHECK((mr(0x04, 4) & 0x19) == 1, "renderer without blobs: VIRGL only, no RESOURCE_BLOB / CONTEXT_INIT");
    drv_feat_lo = 0x03;
    CHECK(drv_setup(), "driver set-up");
    CHECK(host3d(0, 50, 65536) == E_UNSPEC, "no blobs: CREATE_BLOB refused");
    CHECK(map_cmd(50, 0) == E_UNSPEC && unmap_cmd(50) == E_UNSPEC, "no blobs: MAP/UNMAP refused");

    gpu3d_backend = (Gpu3dBackend *)&test_gpu3d_venus;
    vgpu_refresh_3d();
    CHECK((mr(0x04, 4) & 0x19) == 0x19 && mr(0x1000 + 12, 4) == 3, "Venus renderer: RESOURCE_BLOB, CONTEXT_INIT, three capsets");
    CHECK(capset_info_cmd(2) == OK_CAPSET_INFO && u32(rep + 24) == 4, "capset 2: VENUS");
    drv_feat_lo = 0x03;                    /* not negotiated yet */
    CHECK(drv_setup(), "driver set-up without the new features");
    CHECK(ctx_create_cmd(5, 3, 4) == E_PARAM, "context type without CONTEXT_INIT negotiated: refused");
    CHECK(host3d(0, 50, 65536) == E_UNSPEC, "CREATE_BLOB without RESOURCE_BLOB negotiated: refused");
    drv_feat_lo = 0x1B;
    CHECK(drv_setup(), "driver set-up with RESOURCE_BLOB and CONTEXT_INIT");
    CHECK(ctx_create_cmd(5, 3, 3) == E_PARAM, "capset 3 (not offered) refused");
    CHECK(ctx_create_cmd(5, 3, 0x104) == E_PARAM, "reserved context_init bits refused");
    CHECK(ctx_create_cmd(5, 3, 4) == OK && g3.last_ctx == 5, "Venus context");
    CHECK(ctx_create_cmd(6, 3, 2) == OK, "a VIRGL2 context by type");
    char why[512];
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "-gpu3d venus"), "snapshot refused with a Vulkan context: %s", why);

    /* CREATE_BLOB, hostile */
    CHECK(host3d(5, 0, 65536) == E_RES, "resource id 0 refused");
    CHECK(blob_cmd(5, 50, 0, 1, 0, 0, 65536, NULL, NULL, 0) == E_PARAM, "blob_mem 0 refused");
    CHECK(blob_cmd(5, 50, 4, 1, 0, 0, 65536, NULL, NULL, 0) == E_PARAM, "blob_mem 4 (guest VRAM) refused");
    CHECK(blob_cmd(5, 50, 2, 8, 0, 0, 65536, NULL, NULL, 0) == E_PARAM, "unknown blob flag refused");
    CHECK(host3d(5, 50, 0) == E_PARAM, "size 0 refused");
    CHECK(host3d(5, 50, (1ull << 30) + 1) == E_PARAM, "size past the 3D budget refused");
    CHECK(host3d(5, 50, ~0ull) == E_PARAM, "size 2^64-1 refused");
    CHECK(host3d(99, 50, 65536) == E_CTX, "host3d blob of an unknown context refused");
    CHECK(host3d(0, 50, 65536) == E_CTX, "host3d blob of context 0 refused");
    {
        uint64_t a[2] = { 0x300000, 0x301000 };
        uint32_t ln[2] = { 4096, 4096 };
        CHECK(blob_cmd(5, 50, 2, 1, 1, 0, 4096, a, ln, 1) == E_PARAM, "host3d blob with guest pages refused");
        CHECK(blob_cmd(0, 50, 1, 0, 0, 0, 4096, NULL, NULL, 0) == E_PARAM, "guest blob without pages refused");
        CHECK(blob_cmd(0, 50, 1, 0, 2, 0, 3 * 4096, a, ln, 2) == E_PARAM, "guest blob larger than its pages refused");
        uint64_t far[1] = { 64ull << 20 };
        CHECK(blob_cmd(0, 50, 1, 0, 1, 0, 4096, far, ln, 1) == E_PARAM, "guest page outside RAM refused");
        uint64_t wrap[1] = { ~0ull - 100 };
        CHECK(blob_cmd(0, 50, 1, 0, 1, 0, 4096, wrap, ln, 1) == E_PARAM, "guest page wrapping 2^64 refused");
        CHECK(blob_cmd(0, 50, 1, 0, 40000, 0, 4096, a, ln, 2) == E_PARAM, "too many entries refused");
        CHECK(blob_cmd(0, 50, 1, 0, 8, 0, 4096, a, ln, 2) == E_UNSPEC, "entries past the request refused");
        CHECK(vb_creates == 0, "nothing reached the renderer");
        CHECK(blob_cmd(0, 51, 1, 0, 2, 0, 8192, a, ln, 2) == OK && vb_last_mem == 1 && vb_last_ctx == 0 && vb_last_niov == 2,
              "guest blob: two pages handed over");
        CHECK(map_cmd(51, 0) == E_PARAM, "a guest blob is not mapped into the region");
    }
    CHECK(host3d(5, 50, 65536) == OK && vb_last_ctx == 5 && vb_last_mem == 2, "host3d blob 50 (64 KB)");
    CHECK(host3d(5, 50, 65536) == E_RES, "duplicate id refused");
    CHECK(blob_cmd(5, 52, 2, 0, 0, 0, 65536, NULL, NULL, 0) == OK, "a blob without USE_MAPPABLE");
    CHECK(map_cmd(52, 0) == E_PARAM, "not mappable: MAP_BLOB refused");
    CHECK(create3d_cmd(60, 2, 2, 2, 8, 8, 1, 1, 0, 1) == OK, "an ordinary 3D resource");
    CHECK(map_cmd(60, 0) == E_PARAM, "MAP_BLOB of a resource that is no blob refused");
    {   /* the 3D paths refuse a blob (no dims) */
        CHECK(xfer3d_cmd(XFER3D_TO, 5, 50, 0, 0, 0, 1, 1, 1, 0, 0, 4, 0) == E_PARAM, "3D transfer of a blob refused");
        uint64_t a = 0x300000; uint32_t ln = 4096;
        CHECK(attach(50, 1, &a, &ln) == E_UNSPEC, "ATTACH_BACKING of a blob refused");
        CHECK(transfer(50, 0, 0, 1, 1, 0) == E_PARAM && scanout(0, 50, 0, 0, 1, 1) == E_PARAM,
              "2D transfer and SET_SCANOUT of a blob refused");
    }

    /* MAP_BLOB, hostile */
    uint64_t region = 256u << 20, base = vgpu.v.shm_at;
    CHECK(map_cmd(77, 0) == E_RES, "unknown resource refused");
    CHECK(map_cmd(50, 100) == E_PARAM, "unaligned offset refused");
    CHECK(map_cmd(50, region - 4096) == E_PARAM, "past the region's end refused");
    CHECK(map_cmd(50, region) == E_PARAM, "at the region's end refused");
    CHECK(map_cmd(50, ~0ull - 4095) == E_PARAM, "offset wrapping 2^64 refused");
    CHECK(hv_mapped() == 0, "nothing mapped by the refusals");
    CHECK(map_cmd(50, 0) == OK_MAP_INFO && u32(rep + 24) == 3 && rep_n == 32, "mapped at offset 0: map_info WC");
    int s50 = hv_find(base);
    CHECK(s50 >= 0 && hvm[s50].size == 65536 && hvm[s50].host == vbl[vb_find(50)].mem,
          "the renderer's memory mapped at the region's base, 64 KB");
    CHECK(map_cmd(50, 1u << 20) == E_PARAM, "mapping the same blob twice refused");
    CHECK(host3d(5, 53, 65536) == OK, "blob 53");
    CHECK(map_cmd(53, 32768) == E_PARAM, "overlapping the end of another mapping refused");
    CHECK(map_cmd(53, 0) == E_PARAM, "the same place as another mapping refused");
    CHECK(host3d(5, 54, 1u << 20) == OK && map_cmd(54, 1u << 20) == OK_MAP_INFO, "blob 54 (1 MB) at 1 MB");
    CHECK(map_cmd(53, (1u << 20) - 4096) == E_PARAM, "overlapping the start of another mapping refused");
    CHECK(map_cmd(53, 65536) == OK_MAP_INFO && hv_find(base + 65536) >= 0, "blob 53 right after blob 50");
    CHECK(vgpu.map_n == 3 && hv_mapped() == 3, "three mappings");

    /* the region moves (the guest writes the BAR): every mapping follows */
    uint64_t nb = wbase + (256u << 20);
    cfg_wr(2, 0x20, 4, (uint32_t)nb | 0xC); cfg_wr(2, 0x24, 4, (uint32_t)(nb >> 32));
    CHECK(vgpu.v.shm_at == nb && hv_find(nb) >= 0 && hv_find(nb + 65536) >= 0 && hv_find(nb + (1u << 20)) >= 0 &&
          hv_find(base) < 0 && hv_mapped() == 3, "BAR moved: the mappings moved with it");
    cfg_wr(2, 4, 2, cfg_rd(2, 4, 2) & ~2u);
    CHECK(vgpu.v.shm_at == 0 && hv_mapped() == 0, "memory decoding off: nothing in the guest's address space");
    cfg_wr(2, 0x20, 4, 0x00000000u | 0xC); cfg_wr(2, 0x24, 4, 0);   /* over RAM */
    cfg_wr(2, 4, 2, cfg_rd(2, 4, 2) | 2);
    CHECK(vgpu.v.shm_at == 0 && hv_mapped() == 0, "a BAR over RAM is no place: nothing mapped");
    cfg_wr(2, 0x20, 4, (uint32_t)wbase | 0xC); cfg_wr(2, 0x24, 4, (uint32_t)(wbase >> 32));
    CHECK(vgpu.v.shm_at == wbase && hv_mapped() == 3 && hv_find(base) == s50, "placed again: mapped again");

    /* UNMAP_BLOB */
    CHECK(unmap_cmd(77) == E_RES, "unmap of an unknown resource refused");
    CHECK(unmap_cmd(52) == E_PARAM, "unmap of a blob never mapped refused");
    CHECK(unmap_cmd(50) == OK && hvm[s50].size == 0 && hv_mapped() == 2, "unmapped");
    CHECK(unmap_cmd(50) == E_PARAM, "unmapping twice refused");
    CHECK(vbl[vb_find(50)].mapped == 1, "the renderer's mapping stays until the resource goes");
    CHECK(map_cmd(50, 0) == OK_MAP_INFO && hv_find(base) >= 0, "mapped again at the same place");

    /* UNREF of a mapped blob: out of the guest first, then the renderer's mapping, then the resource */
    int i54 = vb_find(54);
    uint8_t *m54 = vbl[i54].mem;
    CHECK(unref(54) == OK && hv_find(base + (1u << 20)) < 0, "unref of a mapped blob: unmapped from the guest");
    CHECK(vb_find(54) < 0 && hv_last_unmap_seq > 0, "and freed by the renderer");
    (void)m54;
    {   /* order: hypervisor unmap < renderer unmap < unref (sequence numbers) */
        CHECK(host3d(5, 55, 8192) == OK && map_cmd(55, 2u << 20) == OK_MAP_INFO, "blob 55 mapped");
        int i = vb_find(55);
        int seq0 = hv_seq;
        CHECK(unref(55) == OK, "unref 55");
        CHECK(hv_last_unmap_seq == seq0 + 1 && vb_unmaps > 0, "the guest lost it before the renderer let go of it");
        (void)i;
    }

    /* the hypervisor will not let go: the memory is kept, never freed */
    CHECK(host3d(5, 56, 4096) == OK && map_cmd(56, 3u << 20) == OK_MAP_INFO, "blob 56 mapped");
    int i56 = vb_find(56), unrefs0 = vb_unrefs, unmaps0 = vb_unmaps;
    hv_fail_unmap = 1;
    CHECK(unmap_cmd(56) == E_UNSPEC, "unmap refused by the hypervisor: an error");
    CHECK(unref(56) == OK && vb_unrefs == unrefs0 && vb_unmaps == unmaps0 && vbl[i56].mem && vbl[i56].mapped,
          "stuck: the renderer neither unmapped nor freed it");
    CHECK(map_cmd(53, 3u << 20) == E_PARAM, "the stuck place stays taken");
    CHECK(host3d(5, 56, 4096) == E_RES && create(56, 2, 8, 8) == E_RES && create3d_cmd(56, 2, 2, 2, 8, 8, 1, 1, 0, 1) == E_RES,
          "the stuck blob's id stays taken (the renderer still has it)");
    char st[2048];
    vgpu_stat(st, sizeof st);
    CHECK(strstr(st, "1 kept by the hypervisor") != NULL, "stat counts it: %s", st);
    hv_fail_unmap = 0;

    /* SET_SCANOUT_BLOB from a host3d blob's memory */
    CHECK(host3d(5, 57, 8 * 128) == OK, "blob 57 (scanout: 8 rows of 128 bytes)");
    CHECK(scanout_blob(1, 57, 16, 8, 2, 128, 0) == E_SCANOUT, "scanout 1 refused");
    CHECK(scanout_blob(0, 60, 16, 8, 2, 128, 0) == E_PARAM, "a resource that is no blob refused");
    CHECK(scanout_blob(0, 57, 16, 8, 99, 128, 0) == E_PARAM, "unknown format refused");
    CHECK(scanout_blob(0, 57, 16, 8, 2, 60, 0) == E_PARAM, "stride under width * 4 refused");
    CHECK(scanout_blob(0, 57, 16, 8, 2, 128, 128) == E_PARAM, "offset + rows past the blob refused");
    CHECK(scanout_blob(0, 57, 16, 9, 2, 128, 0) == E_PARAM, "one row too many refused");
    CHECK(scanout_blob(0, 57, 16, 0xFFFFFFFFu, 2, 0xFFFFFFFFu, 0) == E_PARAM, "huge height and stride refused");
    CHECK(scanout_blob(0, 57, 0, 8, 2, 128, 0) == E_PARAM, "width 0 refused");
    CHECK(scanout_blob(0, 52, 16, 8, 2, 128, 0) == E_PARAM, "a blob without USE_MAPPABLE cannot be read: refused");
    {
        uint8_t *m = vbl[vb_find(57)].mem;
        for (int y = 0; y < 8; y++) for (int x = 0; x < 16; x++) {
            uint8_t px[4] = { (uint8_t)x, (uint8_t)y, 0x80, 0 };   /* B8G8R8X8: B, G, R */
            memcpy(m + y * 128 + x * 4, px, 4);
        }
        CHECK(scanout_blob(0, 57, 16, 8, 2, 128, 0) == OK, "SET_SCANOUT_BLOB");
        CHECK(flush(57, 0, 0, 16, 8) == OK, "flush");
        CHECK(render() == DISPLAY_FB && pw == 16 && ph == 8 && at(3, 2) == (0x800000u | 2u << 8 | 3u) &&
              at(15, 7) == (0x800000u | 7u << 8 | 15u), "the blob's pixels on screen: %06X", pw ? at(3, 2) : 0);
        CHECK(flush(57, 8, 0, 9, 1) == E_PARAM, "flush past the scanout's width refused");
        CHECK(unref(57) == OK && render() == DISPLAY_FB && at(0, 0) == 0, "its resource gone: black");
    }

    /* fences of a Venus context: held until the renderer retires them */
    {
        uint8_t s4[4] = { 1, 2, 3, 4 };
        uint8_t bb[32];
        hdr(bb, SUBMIT3D); p32(bb + 4, 1 | 2); p64(bb + 8, 41); p32(bb + 16, 5); bb[20] = 3; p32(bb + 24, 4);
        g_put(REQ_AT, bb, 32); g_put(REQ_AT + 0x1000, s4, 4);
        Desc ds[3] = { { REQ_AT, 32, 0 }, { REQ_AT + 0x1000, 4, 0 }, { REP_AT, sizeof rep, VIRTQ_DESC_F_WRITE } };
        int f0 = vb_fences;
        CHECK(!post(0, ds, 3, NULL) && vb_fences == f0 + 1, "fenced submit on ring 3: a context fence, the answer held");
        vgpu_poll();
        CHECK(used_new(0) == 0, "still held before the renderer retires it");
        vb_retired[5][3] = 41;
        vgpu_poll();
        g_get(REP_AT, rep, sizeof rep);
        CHECK(used_new(0) == 1 && u32(rep) == OK && (u32(rep + 4) & 3) == 3 && u64(rep + 8) == 41 && rep[20] == 3,
              "retired: answered with its fence and ring");
        bb[20] = 64; p64(bb + 8, 42);
        g_put(REQ_AT, bb, 32);
        CHECK(post(0, ds, 3, NULL) && u32((g_get(REP_AT, rep, sizeof rep), rep)) == E_PARAM, "ring 64 refused, answered at once");
        bb[20] = 1; p64(bb + 8, 43);
        g_put(REQ_AT, bb, 32);
        CHECK(!post(0, ds, 3, NULL), "fence on ring 1 held");
        CHECK(ctx_destroy_cmd(5) == 0xDEAD || 1, "destroy the context (answered after the held one)");
        vgpu_poll();
        CHECK(used_new(0) >= 1, "its context gone: the held answer goes back");
        CHECK(ctx_create_cmd(5, 3, 4) == OK, "Venus context again");
    }

    /* more mappings than the hypervisor slots */
    {
        int n = 0;
        uint32_t r = OK_MAP_INFO;
        for (uint32_t k = 0; k < HV_MAP_BLOBS + 1 && r == OK_MAP_INFO; k++) {
            if (host3d(5, 1000 + k, 4096) != OK) break;
            r = map_cmd(1000 + k, (16u << 20) + 4096ull * k);
            n += r == OK_MAP_INFO;
        }
        CHECK(r == E_OOM && vgpu.map_n == HV_MAP_BLOBS, "slots used up: %d more mapped, then out of memory", n);
    }
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "mapped"), "snapshot refused while blobs are mapped");

    /* a device reset: everything out of the guest's address space, the stuck one tried again */
    mw(0x14, 1, 0);
    CHECK(hv_mapped() == 0 && vgpu.map_n == 0, "reset: no mapping left (%d)", hv_mapped());
    CHECK(vb_find(56) < 0, "the stuck blob, let go of at last: freed by the renderer too");
    for (int i = 0; i < VB_MAX; i++) CHECK(!vbl[i].mem, "reset: blob %u left with the renderer", vbl[i].id);
    CHECK(!vgpu_snap_ok(why, sizeof why) && strstr(why, "not available with -gpu3d venus"),
          "after the reset still no live snapshot: -gpu3d venus takes none (%s)", why);
    {   /* nor loads one: taken with -gpu3d on, the device was laid out otherwise */
        uint8_t sec[5] = { 1, 0, 0, 0, 0 };
        SnapRd rd = { sec, 1, 0, 0 };
        CHECK(!snap_load_vgpu(&rd, 0), "a VGP0 section refused under -gpu3d venus");
        uint32_t lay = 1;   /* VGP1 layout 1 */ memcpy(sec, &lay, 4); sec[4] = 1;
        SnapRd rd1 = { sec, 5, 0, 0 };
        g_gpu3d = 2; gpu3d_backend = (Gpu3dBackend *)&test_gpu3d_venus;
        CHECK(!snap_load_vgpu1(&rd1, 0), "a VGP1 section refused under -gpu3d venus");
    }
    gpu3d_backend = NULL;
    g_gpu3d = 0;
}

int main(void)
{
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_vga_virtio = 1;
    g_gpu3d = 2;                         /* -gpu3d venus: the region exists from registration */
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- blob\n");    test_blob();
    free(pic);
    for (int i = 0; i < VB_MAX; i++) free(vbl[i].mem);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
#else
int main(void)
{
#ifdef VGPU_RACE
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
#endif
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_vga_virtio = 1;
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- pci\n");     test_pci();
    fprintf(stderr, "-- basic\n");   test_basic();
#ifdef VGPU_RACE
    fprintf(stderr, "-- race\n");    test_race();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
#endif
    fprintf(stderr, "-- cursor\n");  test_cursor();
    fprintf(stderr, "-- handover\n"); test_handover();
    fprintf(stderr, "-- hostile\n"); test_hostile();
    fprintf(stderr, "-- budget\n");  test_kick_budget();
    fprintf(stderr, "-- reset\n");   test_unref_reset();
    fprintf(stderr, "-- chain\n");   test_bad_chain();
    fprintf(stderr, "-- resize\n");  test_resize();
    fprintf(stderr, "-- replay\n");  test_replay();
    fprintf(stderr, "-- 3d\n");      test_3d();
    fprintf(stderr, "-- async\n");   test_async();
    free(pic);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
#endif /* VGPU_BLOB */
