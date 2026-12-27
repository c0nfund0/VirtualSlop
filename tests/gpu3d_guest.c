// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * gpu3d_guest.c - a 3D client inside a Linux guest, for
 * tests/test_gpu3d_snap_linux.sh: what Mesa's virgl driver does, through
 * Linux's virtio_gpu driver (/dev/dri/card0, its DRM ioctls), with no
 * Mesa in the guest.
 *
 * It makes a 3D render target as large as the screen and shows it (KMS:
 * ADDFB + SETCRTC, so the device scans the 3D resource out), a vertex
 * buffer and a texture, and sends tests/virgl_scene.h's state once. Then,
 * every 100 ms, only a clear and a draw (no state) and a flush to the
 * screen, printing "frame N" every 10th frame. Lines on stdin: "c"
 * changes the colour factor (state, sent once; prints GPU3D-CHANGED),
 * "b" switches the clear colour between blue and black (part of every
 * frame's clear, no state; prints GPU3D-BLUE 0/1), "q" quits.
 *
 * "gpu3d_guest query" (tests/test_gpu3d_query_linux.sh) instead waits for
 * a query's result as Mesa's virgl driver does (virgl_get_query_result()
 * with wait): END_QUERY and GET_QUERY_RESULT in a fenced stream, then
 * TRANSFER_FROM_HOST + WAIT of the query buffer until the host has written
 * VIRGL_QUERY_STATE_DONE into it. GNOME's compositor waits so for its
 * frame timings; before vslop checked the renderer's queries, the guest
 * looped there for ever (2026-12-27, WHP: the desktop froze before the
 * login screen, thousands of transfers a second). Prints GPU3D-QUERY-DONE
 * N (transfers it took) or GPU3D-QUERY-STUCK after 5 s.
 *
 * Built static (cc -static) into the test's initramfs. The guest's own
 * test program: it prints what failed and exits non-zero.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/virtgpu_drm.h>
#include "virgl_scene.h"

static int fd;
static void die(const char *what) { printf("GPU3D-FAIL %s: errno %d\n", what, errno); fflush(stdout); exit(1); }
static void io(unsigned long req, void *arg, const char *what)
{
    while (ioctl(fd, req, arg) < 0) {
        if (errno != EINTR && errno != EAGAIN) die(what);
    }
}
static uint32_t res_make(uint32_t target, uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h, uint32_t size, uint32_t *bo)
{
    struct drm_virtgpu_resource_create c;
    memset(&c, 0, sizeof c);
    c.target = target; c.format = fmt; c.bind = bind; c.width = w; c.height = h; c.depth = 1; c.array_size = 1;
    c.size = size; c.stride = w * 4;
    io(DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &c, "RESOURCE_CREATE");
    *bo = c.bo_handle;
    return c.res_handle;
}
static uint32_t bos[3];
static void submit(const VScene *s)
{
    struct drm_virtgpu_execbuffer e;
    memset(&e, 0, sizeof e);
    e.size = s->n * 4; e.command = (uintptr_t)s->w; e.bo_handles = (uintptr_t)bos; e.num_bo_handles = 3;
    e.fence_fd = -1;
    io(DRM_IOCTL_VIRTGPU_EXECBUFFER, &e, "EXECBUFFER");
    struct drm_virtgpu_3d_wait wt;
    memset(&wt, 0, sizeof wt);
    wt.handle = bos[0];
    io(DRM_IOCTL_VIRTGPU_WAIT, &wt, "WAIT");
}

/* Mesa's wait for a query result (see the top). Each object id and
 * resource as Mesa's driver makes them: the buffer VIRGL_BIND_CUSTOM (in
 * host memory, the result written into its backing). */
static int query_test(uint32_t rt, uint32_t vb, uint32_t tex, uint32_t W, uint32_t H)
{
    uint32_t qbo, qres = res_make(0, 64, 1u << 17, 16, 1, 16, &qbo);
    struct drm_virtgpu_map mp;
    memset(&mp, 0, sizeof mp);
    mp.handle = qbo;
    io(DRM_IOCTL_VIRTGPU_MAP, &mp, "MAP");
    volatile uint32_t *st = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mp.offset);
    if (st == MAP_FAILED) die("mmap of the query buffer");
    static VScene s;
    for (int round = 0; round < 3; round++) {
        st[0] = 2;                                              /* VIRGL_QUERY_STATE_WAIT_HOST */
        s.n = 0;
        if (!round) {
            vs_state(&s, rt, vb, tex, W, H);
            vs_constant(&s, 1, 0.5f);
            vs_put(&s, VH(1, 9, 4)); vs_put(&s, 10); vs_put(&s, 0); vs_put(&s, 0); vs_put(&s, qres);   /* occlusion query 10 */
        } else vs_sub(&s);
        vs_put(&s, VH(19, 0, 1)); vs_put(&s, 10);              /* BEGIN_QUERY */
        vs_clear_draw(&s, 1);
        vs_put(&s, VH(20, 0, 1)); vs_put(&s, 10);              /* END_QUERY */
        vs_put(&s, VH(21, 0, 2)); vs_put(&s, 10); vs_put(&s, 0);   /* GET_QUERY_RESULT, no wait: "start polling now" */
        uint32_t hb[4] = { bos[0], bos[1], bos[2], qbo };
        struct drm_virtgpu_execbuffer e;
        memset(&e, 0, sizeof e);
        e.size = s.n * 4; e.command = (uintptr_t)s.w; e.bo_handles = (uintptr_t)hb; e.num_bo_handles = 4;
        e.fence_fd = -1;
        io(DRM_IOCTL_VIRTGPU_EXECBUFFER, &e, "EXECBUFFER");
        struct timespec t0, t;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        unsigned n = 0;
        for (;;) {
            struct drm_virtgpu_3d_wait wt;
            memset(&wt, 0, sizeof wt);
            wt.handle = qbo;
            io(DRM_IOCTL_VIRTGPU_WAIT, &wt, "WAIT");
            if (st[0] == 1) break;                              /* VIRGL_QUERY_STATE_DONE */
            clock_gettime(CLOCK_MONOTONIC, &t);
            if (t.tv_sec - t0.tv_sec >= 5) {
                printf("GPU3D-QUERY-STUCK round %d after %u transfers (state %u)\n", round, n, st[0]);
                return 1;
            }
            struct drm_virtgpu_3d_transfer_from_host tf;   /* pipe_buffer_map(PIPE_MAP_READ) */
            memset(&tf, 0, sizeof tf);
            tf.bo_handle = qbo; tf.box.w = 16; tf.box.h = 1; tf.box.d = 1;
            io(DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &tf, "TRANSFER_FROM_HOST");
            n++;
        }
        printf("GPU3D-QUERY-DONE round %d %u transfers, %u samples\n", round, n, st[2]);
    }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("open /dev/dri/card0");
    int has3d = 0;
    struct drm_virtgpu_getparam gp = { VIRTGPU_PARAM_3D_FEATURES, (uintptr_t)&has3d };
    io(DRM_IOCTL_VIRTGPU_GETPARAM, &gp, "GETPARAM");
    if (!has3d) die("no 3D (VIRGL) on this device");
    /* KMS: the first connected connector, its first mode, the first CRTC */
    uint32_t conns[8], crtcs[8], encs[8];
    struct drm_mode_card_res r;
    memset(&r, 0, sizeof r);
    r.connector_id_ptr = (uintptr_t)conns; r.count_connectors = 8;
    r.crtc_id_ptr = (uintptr_t)crtcs; r.count_crtcs = 8;
    r.encoder_id_ptr = (uintptr_t)encs; r.count_encoders = 8;
    io(DRM_IOCTL_MODE_GETRESOURCES, &r, "GETRESOURCES");
    if (!r.count_connectors || !r.count_crtcs) die("no connector or CRTC");
    struct drm_mode_modeinfo modes[32];
    struct drm_mode_get_connector gc;
    memset(&gc, 0, sizeof gc);
    gc.connector_id = conns[0]; gc.modes_ptr = (uintptr_t)modes; gc.count_modes = 32;
    io(DRM_IOCTL_MODE_GETCONNECTOR, &gc, "GETCONNECTOR");
    if (!gc.count_modes) die("no mode");
    uint32_t W = modes[0].hdisplay, H = modes[0].vdisplay;
    if (W < 64 || H < 64 || W > 4096 || H > 4096) die("mode size");
    /* B8G8R8X8, render target | sampler view | display target | scanout */
    uint32_t rt = res_make(2, 2, 2 | 8 | 1u << 7 | 1u << 18, W, H, W * H * 4, &bos[0]);
    uint32_t vb = res_make(0, 64, 1u << 4, 128, 1, 128, &bos[1]);
    uint32_t tex = res_make(2, 67, 8, 4, 4, 64, &bos[2]);
    if (argc > 1 && !strcmp(argv[1], "query")) {
        int rc = query_test(rt, vb, tex, W, H);
        printf("GPU3D-DONE\n");
        return rc;
    }
    static VScene s;
    s.n = 0;
    vs_state(&s, rt, vb, tex, W, H);
    vs_constant(&s, 1, 0.5f);
    vs_clear_draw(&s, 1);
    submit(&s);
    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof fb);
    fb.width = W; fb.height = H; fb.pitch = W * 4; fb.bpp = 32; fb.depth = 24; fb.handle = bos[0];
    io(DRM_IOCTL_MODE_ADDFB, &fb, "ADDFB");
    struct drm_mode_crtc sc;
    memset(&sc, 0, sizeof sc);
    sc.crtc_id = crtcs[0]; sc.fb_id = fb.fb_id; sc.set_connectors_ptr = (uintptr_t)conns; sc.count_connectors = 1;
    sc.mode = modes[0]; sc.mode_valid = 1;
    io(DRM_IOCTL_MODE_SETCRTC, &sc, "SETCRTC");
    printf("GPU3D-READY %ux%u res %u %u %u\n", W, H, rt, vb, tex);
    int blue = 1;
    for (unsigned frame = 1;; frame++) {
        struct pollfd p = { 0, POLLIN, 0 };
        if (poll(&p, 1, 100) > 0) {
            char line[64];
            ssize_t n = read(0, line, sizeof line - 1);
            if (n <= 0 || line[0] == 'q') break;
            if (line[0] == 'c') {
                s.n = 0;
                vs_sub(&s);
                vs_constant(&s, 0.2f, 1);
                submit(&s);
                printf("GPU3D-CHANGED\n");
            }
            if (line[0] == 'b') {
                blue = !blue;
                printf("GPU3D-BLUE %d\n", blue);
            }
        }
        s.n = 0;
        vs_clear_draw(&s, (float)blue);
        submit(&s);
        struct drm_mode_fb_dirty_cmd d;
        memset(&d, 0, sizeof d);
        d.fb_id = fb.fb_id;
        io(DRM_IOCTL_MODE_DIRTYFB, &d, "DIRTYFB");
        if (frame % 10 == 0) printf("frame %u\n", frame);
    }
    printf("GPU3D-DONE\n");
    return 0;
}
