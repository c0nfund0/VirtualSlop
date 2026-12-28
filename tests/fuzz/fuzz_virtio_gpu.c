// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_virtio_gpu.c - libFuzzer harness for the virtio GPU (-vga virtio:
 * src/dev/dev_virtio_gpu.c on src/dev/dev_virtio.c and the std-VGA function), on
 * the machine model with no hypervisor (tests/control_stub.h).
 *
 * Each input starts from a device reset and set-up, then runs operations:
 *
 *   0  raw control request: u8 type selector, u8 length, u8 reply length,
 *      that many body bytes (bytes 24-31 patched with a small resource id
 *      so deeper paths are reached)
 *   1  templated control request: u8 kind, u8 id, u32 a, b, c, d - create,
 *      attach (1-4 entries near RAM's edges), transfer, flush, set scanout,
 *      unref, detach, display info - with the values used as sizes,
 *      rectangles and offsets
 *   2  cursor request: u8 update/move, u32 x, y, u8 id, u8 hot x, hot y
 *   3  raw descriptor chain on queue 0 or 1: u8 count (1-6), 16 bytes each
 *   4  BAR4 write: u16 offset, u8 size, u64 value;  5  BAR4 read
 *   6  PCI configuration write: u8 offset, u8 size, u32 value
 *   7  device reset and set-up again
 *   8  the window: u8 what, u32 a, b - ask for an a x b display
 *      (vgpu_request_size()), or the host pointer at a, b on or off
 *   9  draw the screen as a window would, and take the dirty area
 *  10  SUBMIT_3D: u8 context, u32 length, that many stream bytes
 *  11  the host 3D backend appears or disappears
 *  12  a live snapshot with 3D (VGP1, docs/GPU3D_SNAPSHOTS.md), when the
 *      device allows one: saved, the copy checked with u8 count bytes
 *      changed (u16 offset, u8 xor each), then the original loaded
 *  13  u16 length, that many bytes: into a fresh 3D record
 *      (dev/vgpu_replay.h), whose replay stream must pass the load check,
 *      and checked as a VGP1 section body
 * The driver takes the EDID feature, so GET_EDID is answered.
 *
 * Checked besides ASan/UBSan: the host memory accounted never passes the
 * budget, and after the final reset it is back to 0 with no resource left.
 */
#include "../control_stub.h"
#include "dev/vgpu_replay.h"

static uint64_t bar;
static uint64_t qdesc[2] = { 0x100000, 0x110000 }, qavail[2], qused[2];
static uint16_t qsize[2] = { 64, 16 }, aidx[2];

static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | 2u << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | 2u << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}

static void setup(void)
{
    cfg_wr(4, 2, 7);
    bar = (uint64_t)(cfg_rd(0x20, 4) & ~0xFu) | (uint64_t)cfg_rd(0x24, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, 2);                /* VIRTIO_GPU_F_EDID */
    mw(0x08, 4, 1); mw(0x0C, 4, 1); mw(0x14, 1, 0x0B);
    for (int q = 0; q < 2; q++) {
        qavail[q] = qdesc[q] + 0x8000; qused[q] = qdesc[q] + 0xC000;
        mw(0x16, 2, (uint64_t)q); mw(0x18, 2, qsize[q]);
        mw(0x20, 8, qdesc[q]); mw(0x28, 8, qavail[q]); mw(0x30, 8, qused[q]);
        uint16_t z = 0;
        gpa_write(qavail[q], &z, 2); gpa_write(qavail[q] + 2, &z, 2);
        mw(0x1C, 2, 1);
        aidx[q] = 0;
    }
    mw(0x14, 1, 0x0F);
}

#define REQ_AT 0x200000u
#define REP_AT 0x210000u
static void post(int q, const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)(i + 1);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(qdesc[q] + 16u * (uint32_t)i, e, 16);
    }
    uint16_t h = 0;
    gpa_write(qavail[q] + 4 + 2u * (aidx[q] % qsize[q]), &h, 2);
    aidx[q]++;
    gpa_write(qavail[q] + 2, &aidx[q], 2);
    mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
}
static void request(int q, const uint8_t *req, uint32_t len, uint32_t cap)
{
    gpa_write(REQ_AT, req, len);
    uint64_t a[2] = { REQ_AT, REP_AT };
    uint32_t l[2] = { len, cap };
    uint16_t f[2] = { 0, 2 };
    post(q, a, l, f, cap ? 2 : 1);
}

/* a stub host 3D backend (host/host_gpu3d.h): always succeeds, so the device's
 * 3D paths all run; the toggle op below switches it off to fuzz the
 * fail-closed path. The backing it is handed must be guest RAM: each range
 * is checked against `ram` and its first and last bytes touched (ASan). */
static uint32_t fz_capset_count(void) { return 2; }
static void fz_capset_info(uint32_t i, uint32_t *id, uint32_t *ver, uint32_t *sz)
{
    if (i < 2) { *id = i + 1; *ver = i + 1; *sz = i ? 1408 : 308; } else *id = *ver = *sz = 0;
}
static uint32_t fz_capset(uint32_t id, uint32_t ver, uint8_t *buf, uint32_t cap)
{
    uint32_t n = id == 2 ? 1408 : 308;
    if ((id != 1 && id != 2) || !ver || ver > id || cap < n) return 0;
    memset(buf, 0x5A, n);
    return n;
}
static int fz_ctx_create(uint32_t id, const char *name, uint32_t ci)
{ return id && name && !ci ? 0 : -1; }
static void fz_ctx_destroy(uint32_t id) { (void)id; }
static int fz_res_create(uint32_t id, uint32_t t, uint32_t f, uint32_t b, uint32_t w, uint32_t h,
                          uint32_t d, uint32_t a, uint32_t l, uint32_t ns, uint32_t fl)
{ (void)t; (void)f; (void)b; (void)a; (void)l; (void)ns; (void)fl; return id && w && h && d ? 0 : -1; }
static void fz_res_unref(uint32_t id) { (void)id; }
static int fz_res_attach(uint32_t id, const Gpu3dIov *iov, uint32_t n)
{
    const uint8_t *lo = ram, *hi = ram + (size_t)ram_size + (size_t)ram_high;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = (const uint8_t *)iov[i].base;
        if (!id || !p || !iov[i].len || p < lo || iov[i].len > (size_t)(hi - p)) abort();   /* not guest RAM */
        volatile uint8_t t = p[0]; t = p[iov[i].len - 1]; (void)t;
    }
    return 0;
}
static void fz_res_detach(uint32_t id) { (void)id; }
static int fz_attach(uint32_t c, uint32_t r) { (void)c; (void)r; return 0; }
static int fz_detach(uint32_t c, uint32_t r) { (void)c; (void)r; return 0; }
static int fz_transfer(uint32_t c, uint32_t r, int to_host, uint32_t x, uint32_t y, uint32_t z, uint32_t w,
                       uint32_t h, uint32_t d, uint32_t lvl, uint64_t off, uint32_t st, uint32_t ls)
{ (void)c; (void)r; (void)to_host; (void)x; (void)y; (void)z; (void)w; (void)h; (void)d; (void)lvl; (void)off;
  (void)st; (void)ls; return 0; }
static int fz_submit(uint32_t c, const void *cmds, uint32_t bytes) { (void)c; return cmds && !(bytes & 3u) ? 0 : -1; }
static int fz_read_rect(uint32_t r, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{ (void)r; (void)x; (void)y; if (dst) memset(dst, 0x40, (size_t)w * h * 4); return 0; }
/* a snapshot's read-back and upload: buf must hold the rows asked for. As
 * in virglrenderer, st is the bytes of one row of blocks and h is in
 * pixels: a block-compressed format (4x4 blocks) has (h + 3) / 4 rows of
 * st bytes, so only st * ceil(h / 4) <= ls <= len holds for every format
 * (found by the fuzzer: a flipped bit in a VGP1 copy made a texture BC). */
static int fz_res_io(uint32_t r, int write, uint32_t lvl, uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h,
                     uint32_t d, uint32_t st, uint32_t ls, void *buf, size_t len)
{
    (void)r; (void)lvl; (void)x; (void)y; (void)z; (void)w;
    if (!buf || !len || d != 1 || ls > len || (uint64_t)st * ((h + 3) / 4) > ls) abort();
    volatile uint8_t *b = (volatile uint8_t *)buf;
    if (write) { uint8_t t = b[0]; t = b[len - 1]; (void)t; }
    else memset(buf, 0x3C, len);
    return 0;
}
static const Gpu3dBackend fuzz_gpu3d = {
    fz_capset_count, fz_capset_info, fz_capset,
    fz_ctx_create, fz_ctx_destroy, fz_res_create, fz_res_unref,
    fz_res_attach, fz_res_detach,
    fz_attach, fz_detach, fz_transfer, fz_submit, fz_read_rect, fz_res_io,
};

static const uint8_t *p, *end;
static int more(size_t n) { return (size_t)(end - p) >= n; }
static uint8_t g8(void) { return more(1) ? *p++ : 0; }
static uint16_t g16(void) { uint16_t v = 0; if (more(2)) { memcpy(&v, p, 2); p += 2; } return v; }
static uint32_t g32(void) { uint32_t v = 0; if (more(4)) { memcpy(&v, p, 4); p += 4; } return v; }
static uint64_t g64(void) { uint64_t v = 0; if (more(8)) { memcpy(&v, p, 8); p += 8; } return v; }
static void w32(uint8_t *b, uint32_t v) { memcpy(b, &v, 4); }
static void w64(uint8_t *b, uint64_t v) { memcpy(b, &v, 8); }

static const uint32_t types[] = { 0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x109, 0x10A,
                                  0x10C, 0x200, 0x201, 0x202, 0x203, 0x204, 0x205, 0x206, 0x207, 0x300, 0x301, 0 };
static uint32_t pick(uint32_t v)   /* sizes and coordinates: mostly small, sometimes at the edges */
{
    switch (v >> 29) {
    case 0: return v & 15;
    case 1: return v & 0x3FF;
    case 2: return 16384 - (v & 3);
    case 3: return 0xFFFFFFFFu - (v & 31);
    default: return v & 0x7F;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        g_vga_virtio = 1;
        g_gpu3d = 1;
        gpu3d_backend = (Gpu3dBackend *)&fuzz_gpu3d;
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    g_monitors = 1 + (int)(size % 4);   /* -monitors 1-4: num_scanouts read at the reset setup() makes */
    setup();
    p = data; end = data + size;
    uint8_t b[600];
    static uint32_t px[1280 * 800];
    for (int ops = 0; more(1) && ops < 200; ops++) {
        switch (g8() % 14) {
        case 0: {
            uint32_t type = types[g8() % (sizeof types / sizeof types[0])];
            uint32_t len = g8(), cap = g8();
            if (len < 24) len = 24 + len % 8;
            memset(b, 0, sizeof b);
            for (uint32_t i = 24; i < len && more(1); i++) b[i] = g8();
            w32(b, type ? type : g32());
            if (len >= 32) w32(b + 24, b[24] & 7);
            request(0, b, len, cap * 2);
            break; }
        case 1: {
            uint8_t kind = g8(), id = g8() & 7;
            uint32_t a = g32(), c = g32(), d = g32(), e = g32();
            memset(b, 0, sizeof b);
            uint32_t len = 24;
            switch (kind % 15) {
            case 0: w32(b, 0x101); w32(b + 24, id); w32(b + 28, a % 3 ? 2 : a >> 8); w32(b + 32, pick(c)); w32(b + 36, pick(d)); len = 40; break;
            case 1: {
                uint32_t n = 1 + (a & 3);
                w32(b, 0x106); w32(b + 24, id); w32(b + 28, (a & 0x80) ? e : n);
                for (uint32_t i = 0; i < n; i++) {
                    uint64_t at = (c >> 4 & 1) ? ram_size - (uint64_t)(d & 0xFFFF) : 0x400000ull + (uint64_t)(d & 0xFFFFF) * i;
                    if (c & 0x100) at = ((uint64_t)e << 32) | d;
                    w64(b + 32 + 16 * i, at); w32(b + 40 + 16 * i, (c & 1) ? pick(e) : 0x10000);
                }
                len = 32 + 16 * n; break; }
            case 2: w32(b, 0x105); w32(b + 24, pick(a)); w32(b + 28, pick(c)); w32(b + 32, pick(d)); w32(b + 36, pick(e));
                    w64(b + 40, (uint64_t)g32() << (g8() & 31)); w32(b + 48, id); len = 56; break;
            case 3: w32(b, 0x104); w32(b + 24, pick(a)); w32(b + 28, pick(c)); w32(b + 32, pick(d)); w32(b + 36, pick(e)); w32(b + 40, id); len = 48; break;
            case 4: w32(b, 0x103); w32(b + 24, pick(a)); w32(b + 28, pick(c)); w32(b + 32, pick(d)); w32(b + 36, pick(e));
                    w32(b + 40, g8() & 7); w32(b + 44, id); len = 48; break;   /* scanouts 0-7: past -monitors too */
            case 5: w32(b, 0x102); w32(b + 24, id); len = 32; break;
            case 6: w32(b, 0x107); w32(b + 24, id); len = 32; break;
            case 7: w32(b, 0x100); break;
            case 8: w32(b, 0x108); w32(b + 24, a & 3); len = 32; break;                    /* capset info */
            case 9: w32(b, 0x109); w32(b + 24, a & 7); w32(b + 28, c & 7); len = 32; break;  /* capset */
            case 10: w32(b, 0x200); w32(b + 16, (a & 7) + 1); w32(b + 24, a & 0x41); w32(b + 28, c);
                     for (uint32_t i = 32; i < 96; i++) b[i] = (uint8_t)(i ^ a);
                     len = 96; break;   /* ctx create */
            case 11: w32(b, 0x201 + (a % 3)); w32(b + 16, (c & 7) + 1); w32(b + 24, id); len = 32; break; /* destroy/attach/detach */
            case 12: w32(b, 0x204); w32(b + 24, id + 1); w32(b + 28, a % 4 + 1); w32(b + 32, c); w32(b + 36, d);
                     w32(b + 40, pick(c)); w32(b + 44, pick(d)); w32(b + 48, 1 + (e & 3)); w32(b + 52, 1 + (a & 3));
                     w32(b + 56, a & 15); w32(b + 60, 1 + (c & 63)); w32(b + 64, e); len = 72; break;  /* create 3d */
            case 13: w32(b, (a & 1) ? 0x205 : 0x206); w32(b + 16, (c & 7) + 1);
                     w32(b + 24, pick(a)); w32(b + 28, pick(c)); w32(b + 32, 0); w32(b + 36, pick(d)); w32(b + 40, pick(e));
                     w32(b + 44, 1 + (a & 7)); w64(b + 48, g64() >> (g8() & 31)); w32(b + 56, id + 1);
                     w32(b + 60, a & 15); w32(b + 64, pick(d)); w32(b + 68, pick(e)); len = 72; break;  /* transfer 3d */
            default: w32(b, 0x100); break;
            }
            request(0, b, len, 512);
            break; }
        case 10: {   /* submit 3d: the stream in a second chain piece, like a driver */
            uint32_t ctx = (g8() & 7) + 1, n = pick(g32());
            if (n > 400) n = 400;
            memset(b, 0, 32);
            w32(b, 0x207); w32(b + 16, ctx); w32(b + 24, n); w32(b + 4, g8() & 1);
            static uint8_t stream[400];
            for (uint32_t i = 0; i < n; i++) stream[i] = more(1) ? g8() : 0;
            gpa_write(REQ_AT, b, 32);
            gpa_write(REQ_AT + 0x800, stream, n);
            {
                uint64_t aa[3] = { REQ_AT, REQ_AT + 0x800, REP_AT };
                uint32_t ll[3] = { 32, n, 512 };
                uint16_t ff[3] = { 0, 0, 2 };
                post(0, aa, ll, ff, 3);
            }
            break; }
        case 12: {   /* a live snapshot with 3D state, while small (contents are read back whole) */
            char why[400];
            uint8_t nflip = g8() & 7;
            uint16_t off[8]; uint8_t x[8];
            for (int i = 0; i < nflip; i++) { off[i] = g16(); x[i] = g8() | 1; }
            if (!vgpu_3d_active() || vgpu.mem3d_used > (1u << 20) || !vgpu_snap_ok(why, sizeof why)) break;
            SnapBuf sb = { 0 };
            snap_save_bad = 0;
            snap_save_vgpu(&sb);
            if (!sb.p) break;
            if (snap_save_bad || sb.n < 12) { free(sb.p); break; }
            uint8_t *c = (uint8_t *)malloc(sb.n);
            if (c) {
                memcpy(c, sb.p, sb.n);
                for (int i = 0; i < nflip; i++) c[12 + off[i] % (sb.n - 12)] ^= x[i];
                SnapRd t = { c, sb.n, 12, 0 };
                (void)snap_load_vgpu1(&t, 0);
                free(c);
            }
            SnapRd rd = { sb.p, sb.n, 12, 0 };
            if (!snap_load_vgpu1(&rd, 0)) abort();   /* what this device saved, it loads */
            rd.i = 12; rd.bad = 0;
            if (!snap_load_vgpu1(&rd, 1)) abort();
            free(sb.p);
            break; }
        case 13: {   /* raw bytes: the recorder, the replay stream's load check, a VGP1 body */
            uint32_t n = g16() % 2048;
            static uint32_t raw[512];
            memset(raw, 0, sizeof raw);
            for (uint32_t i = 0; i < n && more(1); i++) ((uint8_t *)raw)[i] = g8();
            VgpuRp *r = vrp_new();
            if (!r) break;
            vrp_record(r, raw, n / 4);
            vrp_res_gone(r, raw[0] & 15);
            char why[200];
            if (vrp_ok(r, why, sizeof why)) {
                uint32_t sbn;
                uint32_t *st = vrp_stream(r, &sbn);
                if (st && !vrp_stream_check((const uint8_t *)st, sbn)) abort();   /* a stream we make, we load */
                free(st);
            }
            vrp_free(r);
            (void)vrp_stream_check((const uint8_t *)raw, n & ~3u);
            SnapRd t = { (const uint8_t *)raw, n, 0, 0 };
            (void)snap_load_vgpu1(&t, 0);
            SnapRd tm = { (const uint8_t *)raw, n, 0, 0 };
            (void)snap_load_vgpm(&tm, 0);   /* a VGPM body (monitors 2-4) */
            break; }
        case 11:   /* the host backend appears or disappears: vgpu_refresh_3d() */
            gpu3d_backend = gpu3d_backend ? NULL : (Gpu3dBackend *)&fuzz_gpu3d;
            vgpu_refresh_3d();
            break;
        case 2: {
            memset(b, 0, 56);
            w32(b, (g8() & 1) ? 0x300 : 0x301);
            w32(b + 24, g8() & 7);   /* the cursor's scanout */
            w32(b + 28, g32()); w32(b + 32, g32()); w32(b + 40, g8() & 7); w32(b + 44, g8()); w32(b + 48, g8());
            request(1, b, 56, 0);
            break; }
        case 3: {
            int q = g8() & 1, n = 1 + g8() % 6;
            uint64_t a[6]; uint32_t l[6]; uint16_t f[6];
            for (int i = 0; i < n; i++) { a[i] = g64() & 0x3FFFFFF; l[i] = g32() & 0x1FFFF; f[i] = g16() & 0xFE; }
            post(q, a, l, f, n);
            break; }
        case 4: { uint16_t o = g16() & 0x3FFF; uint8_t s = (uint8_t)(1 << (g8() & 3)); mw(o, s, g64()); break; }
        case 5: { uint16_t o = g16() & 0x3FFF; (void)mr(o, 1 << (g8() & 3)); break; }
        case 6: { uint8_t o = g8(); uint8_t s = (uint8_t)(1 << (g8() % 3)); cfg_wr(o, s, g32()); break; }
        case 7: setup(); break;
        case 8: {
            uint8_t what = g8();
            uint32_t a = g32(), c = g32();
            int head = (what >> 4) % 6 - 1;   /* -1 to 4: past the ends too */
            if ((what & 9) == 9) (void)vgpu_monitor_set(head, what & 2);   /* a monitor connected or disconnected */
            else if (what & 1) vgpu_host_pointer_head(head, what & 2, (int)a, (int)c);
            else (void)vgpu_request_size_head(head, (int32_t)a, (int32_t)c, NULL, NULL);
            break; }
        default: {
            int w, h, r[4], head = g8() % (DISPLAY_HEADS + 1);   /* every monitor, and one past */
            if (display_head_size(head, &w, &h) && (size_t)w * (size_t)h <= sizeof px / 4) display_head_render(head, px, w, h, 0);
            (void)display_take_dirty_head(head, r);
            int x0, y0, tw, th;
            if (display_ext.layout && display_ext.layout(head, &x0, &y0, &tw, &th)) {
                /* the desktop is never empty, and the monitor lies in it */
                if (tw < 1 || th < 1 || x0 < 0 || y0 < 0 || x0 >= tw || y0 >= th) abort();
            }
            break; }
        }
        vgpu_poll();   /* as machine_poll() does: what a long batch left (AUD-05) */
        if (vgpu.mem_used > VGPU_MEM_BUDGET) abort();
    }
    pci_reset();          /* everything back: a machine reset frees all resources */
    pci_bios_place();
    if (vgpu.mem_used || vrp_total()) abort();
    for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) abort();
    return 0;
}
