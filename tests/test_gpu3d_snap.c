// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_gpu3d_snap.c - a live snapshot with 3D state, on a real
 * virglrenderer (src/host/host_gpu3d.c on this host's OpenGL: EGL
 * surfaceless; llvmpipe will do): docs/GPU3D_SNAPSHOTS.md "Tests".
 *
 * The device (src/dev/dev_virtio_gpu.c) is driven the way Linux's
 * virtio_gpu driver and Mesa's virgl driver drive it: a 3D context, a
 * render target, a vertex buffer and a texture (contents written with
 * RESOURCE_INLINE_WRITE), and in a sub-context of its own - as Mesa
 * makes one per GL context - a TGSI shader pair, vertex elements, a
 * sampler view and sampler state, a constant buffer, blend, depth and
 * rasterizer states, a viewport and the framebuffer; then a clear and a
 * textured draw. The picture is read back.
 *
 * Then a whole-machine snapshot (snap_build(), with the VGP1 section in
 * VGP0's place), the guest's 3D state changed (another clear and a
 * different constant), the snapshot loaded (snap_apply(): every
 * renderer object destroyed and made again from VGP1: resources and
 * their contents, contexts and their replay streams). Checked: the
 * render target holds the saved picture again, and the same clear + draw
 * alone - no state sent again, not even SET_SUB_CTX - draws the same
 * picture as before the snapshot.
 *
 * Prints PASS lines; exit 1 on a failure. With no renderer (the library
 * is missing, or no OpenGL 3.3 on this host) tests/test_gpu3d_snap.sh skips.
 */
#define _GNU_SOURCE
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#define STUB_REAL_SOCKETS
#define STUB_REAL_TIME
#include "control_stub.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } \
                           else { printf("PASS: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the driver's side: PCI, the control queue */
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | 2u << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | 2u << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint64_t BAR, qdesc, qavail, qused;
static uint16_t aidx, useen;
static uint64_t mr(uint32_t off, int sz) { return mmio_read(BAR + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(BAR + off, sz, v); }
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { printf("FAIL: guest address\n"); exit(1); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { printf("FAIL: guest address\n"); exit(1); } }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int drv_setup(void)
{
    cfg_wr(4, 2, 7);
    BAR = (uint64_t)(cfg_rd(0x20, 4) & ~0xFu) | (uint64_t)cfg_rd(0x24, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 1); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, 3);              /* VIRTIO_GPU_F_VIRGL, EDID */
    mw(0x08, 4, 1); mw(0x0C, 4, 1);              /* VERSION_1 */
    mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0); mw(0x18, 2, 64);
    qdesc = 0x100000u; qavail = qdesc + 0x8000; qused = qdesc + 0xC000;
    mw(0x20, 8, qdesc); mw(0x28, 8, qavail); mw(0x30, 8, qused);
    uint16_t z = 0;
    g_put(qavail, &z, 2); g_put(qavail + 2, &z, 2);
    mw(0x1C, 2, 1);
    mw(0x16, 2, 1); mw(0x18, 2, 16);
    mw(0x20, 8, qdesc + 0x20000); mw(0x28, 8, qdesc + 0x28000); mw(0x30, 8, qdesc + 0x2C000);
    mw(0x1C, 2, 1);
    aidx = useen = 0;
    mw(0x14, 1, 0x0F);
    return mr(0x14, 1) == 0x0F && (mr(0x04, 4) & 1);
}

#define REQ_AT 0x200000u
#define STR_AT 0x220000u
#define REP_AT 0x210000u
static uint8_t rep[64];
/* one request: hdr+body at REQ_AT (len bytes), an optional second piece (a stream) */
static uint32_t req(const uint8_t *b, uint32_t len, const void *extra, uint32_t xlen)
{
    g_put(REQ_AT, b, len);
    if (xlen) g_put(STR_AT, extra, xlen);
    uint64_t a[3] = { REQ_AT, STR_AT, REP_AT };
    uint32_t l[3] = { len, xlen, sizeof rep };
    uint16_t f[3] = { 0, 0, 2 };
    int n = 0;
    uint64_t aa[3]; uint32_t ll[3]; uint16_t ff[3];
    for (int i = 0; i < 3; i++) { if (i == 1 && !xlen) continue; aa[n] = a[i]; ll[n] = l[i]; ff[n] = f[i]; n++; }
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t fl = (uint16_t)(ff[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)(i + 1);
        memcpy(e, &aa[i], 8); memcpy(e + 8, &ll[i], 4); memcpy(e + 12, &fl, 2); memcpy(e + 14, &nx, 2);
        g_put(qdesc + 16u * (uint32_t)i, e, 16);
    }
    uint16_t h = 0;
    g_put(qavail + 4 + 2u * (aidx % 64), &h, 2);
    aidx++;
    g_put(qavail + 2, &aidx, 2);
    mw(0x1800, 2, 0);
    uint16_t u;
    g_get(qused + 2, &u, 2);
    if (u == useen) return 0xDEAD;
    useen = u;
    g_get(REP_AT, rep, sizeof rep);
    return u32(rep);
}
static void hdr(uint8_t *b, uint32_t type, uint32_t ctx) { memset(b, 0, 24); p32(b, type); p32(b + 16, ctx); }
enum { OK = 0x1100 };

static uint32_t ctx_create(uint32_t id)
{
    uint8_t b[96]; hdr(b, 0x200, id); p32(b + 24, 4); p32(b + 28, 0); memset(b + 32, 0, 64); memcpy(b + 32, "test", 4);
    return req(b, 96, NULL, 0);
}
static uint32_t ctx_attach(uint32_t ctx, uint32_t res) { uint8_t b[32]; hdr(b, 0x202, ctx); p32(b + 24, res); p32(b + 28, 0); return req(b, 32, NULL, 0); }
static uint32_t create3d(uint32_t id, uint32_t target, uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h)
{
    uint8_t b[72]; hdr(b, 0x204, 0);
    uint32_t v[11] = { id, target, fmt, bind, w, h, 1, 1, 0, 0, 0 };
    for (int i = 0; i < 11; i++) p32(b + 24 + 4 * i, v[i]);
    p32(b + 68, 0);
    return req(b, 72, NULL, 0);
}
static uint32_t attach_backing(uint32_t id, uint64_t at, uint32_t len)
{
    uint8_t b[48]; hdr(b, 0x106, 0); p32(b + 24, id); p32(b + 28, 1);
    memcpy(b + 32, &at, 8); p32(b + 40, len); p32(b + 44, 0);
    return req(b, 48, NULL, 0);
}
static uint32_t submit(uint32_t ctx, const uint32_t *w, uint32_t n)
{
    uint8_t b[32]; hdr(b, 0x207, ctx); p32(b + 24, n * 4); p32(b + 28, 0);
    return req(b, 32, w, n * 4);
}

#include "virgl_scene.h"   /* the scene: shaders, states, a texture, a draw */
enum { RT = 10, VB = 11, TEX = 12, W = 64 };
static VScene S;
static uint8_t pic_a[W * W * 4], pic_b[W * W * 4];
static int read_rt(uint8_t *dst)
{
    LOCK();
    int rc = gpu3d_backend->read_rect(RT, 0, 0, W, W, dst);
    UNLOCK();
    return rc;
}
static unsigned distinct(const uint8_t *p)
{
    uint32_t seen[64]; unsigned n = 0;
    for (int i = 0; i < W * W && n < 64; i++) {
        uint32_t v; memcpy(&v, p + 4 * i, 4); v &= 0xFFFFFF;
        unsigned k;
        for (k = 0; k < n && seen[k] != v; k++) {}
        if (k == n) seen[n++] = v;
    }
    return n;
}

/* The guest's integer select (TGSI UCMP) of two integer constants, as
 * Mesa's virgl driver sends "c ? 16 : 4" (Firefox's text shader picks its
 * glyph slot count so). virglrenderer translated it as a float mix() of
 * uintBitsToFloat(uvec4(16U)) - a denormal float that drivers may flush to
 * zero (the Intel UHD 620 on Windows does: no text in Firefox). Since
 * tools/patch_virgl.py patch 1 it selects integer bits. Checked: the
 * picture (left of the middle 16/64, right 4/64; on llvmpipe the old form
 * draws it too) and, through VSLOP_GPU3D_SHADERS (tests/test_gpu3d_snap.sh
 * sets it), the GLSL handed to the driver: no constant through a float. */
static void ucmp_check(void)
{
    S.n = 0;
    vs_sub(&S);
    vs_shader(&S, 20, 1, "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nDCL TEMP[0..1]\n"
                         "IMM[0] UINT32 {4, 16, 0, 0}\nIMM[1] FLT32 {0.5, 0.015625, 0.0, 0.0}\n"
                         "  0: FSLT TEMP[0].x, IN[0].xxxx, IMM[1].xxxx\n"
                         "  1: UCMP TEMP[1].x, TEMP[0].xxxx, IMM[0].yyyy, IMM[0].xxxx\n"
                         "  2: U2F TEMP[1].x, TEMP[1].xxxx\n"
                         "  3: MUL OUT[0], TEMP[1].xxxx, IMM[1].yyyy\n  4: END\n");
    vs_put(&S, VH(31, 0, 2)); vs_put(&S, 20); vs_put(&S, 1);   /* BIND_SHADER fragment */
    vs_clear_draw(&S, 0);
    CHECK(submit(1, S.w, S.n) == OK, "a fragment shader with an integer select of two constants, drawn");
    CHECK(read_rt(pic_b) == 0, "read back");
    /* the quad's texture coordinate runs 0..1 over pixels 0..47: 0.5 at 24 */
    uint32_t l, r;
    memcpy(&l, pic_b + 4 * (32 * W + 8), 4); memcpy(&r, pic_b + 4 * (32 * W + 40), 4);
    l &= 0xFFFFFF; r &= 0xFFFFFF;
    CHECK(l == 0x404040 && r == 0x101010, "selected 16 left, 4 right: %06X %06X (want 404040 101010)", l, r);
    /* the script runs this in its build folder with VSLOP_GPU3D_SHADERS=shaders.txt */
    FILE *f = getenv("VSLOP_GPU3D_SHADERS") ? fopen("shaders.txt", "rb") : NULL;
    static char text[1 << 20];
    size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    CHECK(n > 0 && strstr(text, "uvec4(16U,16U,16U,16U)"), "the GLSL (VSLOP_GPU3D_SHADERS) holds the select's constants");
    CHECK(n > 0 && !strstr(text, "uintBitsToFloat(uvec4(16U") && !strstr(text, "uintBitsToFloat(uvec4(4U"),
          "no integer constant through a float (a denormal a driver may flush to zero)");
}

int main(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    setvbuf(stdout, NULL, _IONBF, 0);
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) return 1;
    g_ahci = 0;
    g_vga_virtio = 1;
    g_gpu3d = 1;
    gpu3d_host_init();
    if (!gpu3d_backend) { printf("SKIP: no 3D renderer on this host (virglrenderer on OpenGL 3.3)\n"); return 77; }
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    vgpu_refresh_3d();
    CHECK(drv_setup(), "the driver set the device up with VIRGL");
    CHECK(ctx_create(1) == OK, "3D context 1");
    CHECK(create3d(RT, 2, 2, 2 | 8, W, W) == OK && create3d(VB, 0, 64, 0x10, 128, 1) == OK &&
          create3d(TEX, 2, 67, 8, 4, 4) == OK, "a 64x64 render target, a vertex buffer, a 4x4 texture");
    CHECK(attach_backing(RT, 0x800000, W * W * 4) == OK, "the render target's backing");
    CHECK(ctx_attach(1, RT) == OK && ctx_attach(1, VB) == OK && ctx_attach(1, TEX) == OK, "attached to the context");
    S.n = 0;
    vs_state(&S, RT, VB, TEX, W, W);
    vs_constant(&S, 1, 0.5f);
    vs_clear_draw(&S, 1);
    CHECK(submit(1, S.w, S.n) == OK, "objects, state, contents, a clear and a textured draw (%u words)", S.n);
    CHECK(read_rt(pic_a) == 0 && distinct(pic_a) >= 8, "drawn: %u colours", distinct(pic_a));
    {
        char why[400];
        LOCK();
        int ok = vgpu_snap_ok(why, sizeof why);
        UNLOCK();
        CHECK(ok, "the device allows a live snapshot (%s)", ok ? "-" : why);
    }
    SnapBuf b = { 0 };
    uint16_t a0 = aidx, u0 = useen;
    CHECK(snap_build(&b), "whole-machine snapshot built (%s)", snap_err);
    int has1 = 0;
    for (size_t i = 0; b.p && i + 4 <= b.n; i++) if (u32(b.p + i) == SNAP_T_VGP1) { has1 = 1; break; }
    CHECK(has1, "it holds the VGP1 section");
    /* the guest changes its 3D state: another clear colour, another constant */
    S.n = 0;
    vs_sub(&S);
    vs_constant(&S, 0.2f, 1);
    vs_clear_draw(&S, 0);
    CHECK(submit(1, S.w, S.n) == OK, "state changed after the snapshot");
    CHECK(read_rt(pic_b) == 0 && memcmp(pic_a, pic_b, sizeof pic_a), "the picture changed");
    CHECK(snap_apply(b.p, b.n), "snapshot loaded (%s)", snap_err);
    aidx = a0; useen = u0;   /* the queue as it was (its RAM came back too) */
    memset(pic_b, 0, sizeof pic_b);
    CHECK(read_rt(pic_b) == 0 && !memcmp(pic_a, pic_b, sizeof pic_a), "the render target's contents came back");
    {
        uint8_t mid[W * W * 4];
        memset(mid, 0x55, sizeof mid);
        S.n = 0;
        vs_clear(&S, 1, 0);
        CHECK(submit(1, S.w, S.n) == OK && read_rt(mid) == 0 && distinct(mid) == 1, "a clear alone: the render target is drawn into");
    }
    S.n = 0;
    vs_clear_draw(&S, 1);
    CHECK(submit(1, S.w, S.n) == OK, "the same clear and draw, no state sent again");
    memset(pic_b, 0, sizeof pic_b);
    CHECK(read_rt(pic_b) == 0 && !memcmp(pic_a, pic_b, sizeof pic_a),
          "the same picture as before the snapshot: shaders, texture, sampler, constants, vertices, states replayed");
    {
        char why[400];
        LOCK();
        int ok = vgpu_snap_ok(why, sizeof why);
        UNLOCK();
        SnapBuf b2 = { 0 };
        CHECK(ok && snap_build(&b2), "a second snapshot after the load (%s)", ok ? snap_err : why);
        free(b2.p);
    }
    free(b.p);
    ucmp_check();
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
