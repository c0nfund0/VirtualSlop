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

int main(void)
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
