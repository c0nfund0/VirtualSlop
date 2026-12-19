// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * uvc_capture.c - a tiny static V4L2 capture tool for the isochronous
 * USB passthrough test guest (tests/test_usb_isoch_linux.sh), where
 * v4l2-ctl is not available. Written for vslop; no code from v4l-utils.
 *
 *     uvc_capture FRAMES WIDTH HEIGHT [EXPOSURE GAIN]
 *
 * Opens every /dev/videoN that can capture, sets manual exposure
 * (auto exposure mode 1), the exposure time and the gain when given,
 * writes 0x12345678 to the extension unit's control 1 (unit 3), asks
 * for MJPEG at WIDTH x HEIGHT, streams all cameras at once (4 mmap
 * buffers each) until each has FRAMES frames or 60 s pass. Frames from
 * tests/usbip_fake.py's cameras carry "VSLOPCAM" and a frame counter
 * (bytes 6..33); a counter that skips is a dropped frame. One line per
 * camera at the end:
 *   UVCCAP video0 cam 0 frames 50 first 3 last 52 gaps 0 bad 0 lum 255 fps 10.0 exp 60 gain 255 ae 1
 * and "UVCCAP-DONE" after them. Frames without the marker (a real
 * camera) count only frames, timestamps and sizes.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/uvcvideo.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define UVC_SET_CUR_REQ 0x01      /* UVC 1.5 table A-8; not in every uvcvideo.h */
#define MAXCAM 4
#define NBUF 4
typedef struct {
    int fd, node;
    void *buf[NBUF];
    size_t len[NBUF];
    unsigned frames, gaps, bad, lum;
    uint32_t cam, first, last, exp, gain, ae;
    int marked;
    double t_first, t_last;
    size_t bytes;
} Cam;

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }

static void set_ctrl(int fd, int node, uint32_t id, int v, const char *name)
{
    struct v4l2_control c = { .id = id, .value = v };
    if (ioctl(fd, VIDIOC_S_CTRL, &c) < 0) printf("UVCCAP video%d: cannot set %s=%d (%s)\n", node, name, v, strerror(errno));
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: uvc_capture FRAMES WIDTH HEIGHT [EXPOSURE GAIN]\n"); return 2; }
    unsigned want = (unsigned)atoi(argv[1]), w = (unsigned)atoi(argv[2]), h = (unsigned)atoi(argv[3]);
    Cam cam[MAXCAM];
    int n = 0;
    for (int node = 0; node < 16 && n < MAXCAM; node++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/video%d", node);
        int fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;
        struct v4l2_capability cap;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0 || !(cap.device_caps & V4L2_CAP_VIDEO_CAPTURE)) { close(fd); continue; }
        Cam *c = &cam[n];
        memset(c, 0, sizeof *c);
        c->fd = fd; c->node = node;
        if (argc > 5) {
            set_ctrl(fd, node, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL, "auto_exposure");
            set_ctrl(fd, node, V4L2_CID_EXPOSURE_ABSOLUTE, atoi(argv[4]), "exposure_time_absolute");
            set_ctrl(fd, node, V4L2_CID_GAIN, atoi(argv[5]), "gain");
            uint8_t xu[4] = { 0x78, 0x56, 0x34, 0x12 };
            struct uvc_xu_control_query q = { .unit = 3, .selector = 1, .query = UVC_SET_CUR_REQ, .size = 4, .data = xu };
            if (ioctl(fd, UVCIOC_CTRL_QUERY, &q) < 0) printf("UVCCAP video%d: extension unit SET_CUR failed (%s)\n", node, strerror(errno));
        }
        struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
        f.fmt.pix.width = w; f.fmt.pix.height = h; f.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
        struct v4l2_requestbuffers rb = { .count = NBUF, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_S_FMT, &f) < 0 || ioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 2) {
            printf("UVCCAP video%d: cannot set MJPEG %ux%u or get buffers (%s)\n", node, w, h, strerror(errno));
            close(fd); continue;
        }
        int ok = 1;
        for (unsigned i = 0; i < rb.count && i < NBUF && ok; i++) {
            struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
            ok = ioctl(fd, VIDIOC_QUERYBUF, &b) == 0;
            if (ok) { c->len[i] = b.length; c->buf[i] = mmap(NULL, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset); }
            ok = ok && c->buf[i] != MAP_FAILED && ioctl(fd, VIDIOC_QBUF, &b) == 0;
        }
        if (!ok) { printf("UVCCAP video%d: buffers failed (%s)\n", node, strerror(errno)); close(fd); continue; }
        printf("UVCCAP video%d: %s, %ux%u MJPEG\n", node, (const char *)cap.card, f.fmt.pix.width, f.fmt.pix.height);
        n++;
    }
    if (!n) { printf("UVCCAP no camera\n"); return 1; }
    for (int i = 0; i < n; i++) {
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(cam[i].fd, VIDIOC_STREAMON, &t) < 0) printf("UVCCAP video%d: STREAMON failed (%s)\n", cam[i].node, strerror(errno));
    }
    fflush(stdout);
    double t_end = now_s() + 60;
    for (;;) {
        int left = 0;
        struct pollfd pf[MAXCAM];
        for (int i = 0; i < n; i++) { pf[i].fd = cam[i].fd; pf[i].events = POLLIN; left += cam[i].frames < want; }
        if (!left || now_s() > t_end) break;
        if (poll(pf, (nfds_t)n, 1000) <= 0) continue;
        for (int i = 0; i < n; i++) {
            Cam *c = &cam[i];
            if (!(pf[i].revents & POLLIN)) continue;
            struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
            if (ioctl(c->fd, VIDIOC_DQBUF, &b) < 0) continue;
            const uint8_t *p = (const uint8_t *)c->buf[b.index];
            double t = (double)b.timestamp.tv_sec + b.timestamp.tv_usec / 1e6;
            if (c->frames < want) {
                if (!c->frames) c->t_first = t;
                c->t_last = t;
                c->bytes = b.bytesused;
                if (b.flags & V4L2_BUF_FLAG_ERROR) c->bad++;
                if (b.bytesused >= 40 && !memcmp(p + 6, "VSLOPCAM", 8)) {
                    uint32_t cnt = le32(p + 18);
                    c->marked = 1;
                    c->cam = le32(p + 14); c->exp = le32(p + 22); c->gain = le32(p + 26); c->ae = le32(p + 30);
                    c->lum = p[34];
                    if (!c->frames) c->first = cnt;
                    else if (cnt != c->last + 1) c->gaps += cnt > c->last ? cnt - c->last - 1 : 1;
                    c->last = cnt;
                } else if (b.bytesused) c->lum = p[b.bytesused / 2];
                c->frames++;
            }
            ioctl(c->fd, VIDIOC_QBUF, &b);
        }
    }
    for (int i = 0; i < n; i++) {
        Cam *c = &cam[i];
        double fps = c->frames > 1 && c->t_last > c->t_first ? (c->frames - 1) / (c->t_last - c->t_first) : 0;
        if (c->marked)
            printf("UVCCAP video%d cam %u frames %u first %u last %u gaps %u bad %u lum %u fps %.1f exp %u gain %u ae %u bytes %zu\n",
                   c->node, c->cam, c->frames, c->first, c->last, c->gaps, c->bad, c->lum, fps, c->exp, c->gain, c->ae, c->bytes);
        else
            printf("UVCCAP video%d frames %u bad %u fps %.1f bytes %zu first-ts %.6f\n", c->node, c->frames, c->bad, fps, c->bytes, c->t_first);
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(c->fd, VIDIOC_STREAMOFF, &t);
    }
    printf("UVCCAP-DONE\n");
    return 0;
}
