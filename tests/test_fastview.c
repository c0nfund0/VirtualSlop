/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_fastview.c - src/core/fastview.c, the host's checks on the guest's
 * fast view stream: valid frames (BGRA and BGR) land where they say,
 * every malformed or hostile message is refused (rectangles outside the
 * announced screen, negative or overflowing sizes, short or long bodies,
 * too many rectangles, bad shapes, oversize messages), text is cleaned.
 * Run by tests/test_fastview.sh.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/fastview.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t msg[1 << 16];
static uint32_t mlen;
static void m_reset(uint32_t nrects)
{
    struct fv_frame f;
    memset(&f, 0, sizeof f);
    f.seq = 7;
    f.nrects = nrects;
    memcpy(msg, &f, sizeof f);
    mlen = sizeof f;
}
static void m_rect(int32_t x, int32_t y, int32_t w, int32_t h, int bpp, uint8_t fill, uint32_t pixbytes)
{
    struct fv_rect r = { x, y, w, h };
    memcpy(msg + mlen, &r, sizeof r);
    mlen += sizeof r;
    (void)bpp;
    memset(msg + mlen, fill, pixbytes);
    mlen += pixbytes;
}

static void test_frames(void)
{
    uint8_t px[16 * 8 * 4];
    FvFb fb = { px, 16, 8 };
    struct fv_frame hdr;
    int nb = -1;
    memset(px, 0, sizeof px);

    m_reset(1);
    m_rect(2, 3, 4, 2, 4, 0x55, 4 * 2 * 4);
    CHECK(fv_frame_apply(&fb, msg, mlen, 4, &hdr, &nb) && hdr.seq == 7 && nb == 1, "BGRA rect applied");
    CHECK(px[(3 * 16 + 2) * 4] == 0x55 && px[(4 * 16 + 5) * 4 + 3] == 0x55 && px[(3 * 16 + 1) * 4] == 0 &&
          px[(5 * 16 + 2) * 4] == 0, "BGRA rect lands in place, nothing around it");

    m_reset(2);
    m_rect(0, 0, 1, 1, 3, 0x00, 3);
    m_rect(15, 7, 1, 1, 3, 0x22, 3);
    CHECK(fv_frame_apply(&fb, msg, mlen, 3, NULL, &nb) && nb == 1, "BGR rects applied");
    CHECK(px[(7 * 16 + 15) * 4] == 0x22 && px[(7 * 16 + 15) * 4 + 3] == 0xff && px[3] == 0xff, "BGR becomes BGRA, alpha 255");

    m_reset(1);
    m_rect(0, 0, 2, 2, 4, 0, 16);
    CHECK(fv_frame_apply(&fb, msg, mlen, 4, NULL, &nb) && nb == 0, "an all-black frame says so");
    m_reset(0);
    CHECK(fv_frame_apply(&fb, msg, mlen, 4, NULL, NULL), "a frame with no rectangles");

    /* hostile */
    struct { int32_t x, y, w, h; uint32_t bytes; const char *what; } bad[] = {
        { -1, 0, 1, 1, 4, "negative x" }, { 0, -1, 1, 1, 4, "negative y" }, { 0, 0, 0, 1, 0, "zero width" },
        { 0, 0, 1, -1, 4, "negative height" }, { 15, 0, 2, 1, 8, "past the right edge" },
        { 0, 7, 1, 2, 8, "past the bottom" }, { 0x7fffffff, 0, 0x7fffffff, 1, 4, "x+w overflowing" },
        { 1, 1, 2, 2, 15, "short pixels" }, { 1, 1, 2, 2, 17, "trailing bytes" },
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        m_reset(1);
        m_rect(bad[i].x, bad[i].y, bad[i].w, bad[i].h, 4, 1, bad[i].bytes);
        CHECK(!fv_frame_apply(&fb, msg, mlen, 4, NULL, NULL), "refused: %s", bad[i].what);
    }
    m_reset(2);
    m_rect(0, 0, 1, 1, 4, 1, 4);
    CHECK(!fv_frame_apply(&fb, msg, mlen, 4, NULL, NULL), "a missing second rectangle");
    m_reset(FV_MAX_RECTS + 1);
    CHECK(!fv_frame_apply(&fb, msg, mlen, 4, NULL, NULL), "too many rectangles");
    CHECK(!fv_frame_apply(&fb, msg, 10, 4, NULL, NULL), "a body shorter than the header");
    CHECK(!fv_frame_apply(&fb, msg, mlen, 2, NULL, NULL), "a bad pixel size");
    FvFb none = { NULL, 0, 0 };
    m_reset(0);
    CHECK(!fv_frame_apply(&none, msg, mlen, 4, NULL, NULL), "a frame before any HELLO");
}

/* every width of a 24-bit row, in a body of exactly its size (ASan sees a
 * read past it) */
static void test_row24(void)
{
    for (int32_t w = 1; w <= 40; w++) {
        uint32_t n = (uint32_t)(sizeof(struct fv_frame) + sizeof(struct fv_rect)) + (uint32_t)w * 3u * 2u;
        uint8_t *m = malloc(n), px[44 * 3 * 4];
        FvFb fb = { px, 44, 3 };
        if (!m) return;
        struct fv_frame f;
        memset(&f, 0, sizeof f);
        f.nrects = 1;
        struct fv_rect r = { 1, 1, w, 2 };
        memcpy(m, &f, sizeof f);
        memcpy(m + sizeof f, &r, sizeof r);
        uint8_t *q = m + sizeof f + sizeof r;
        for (uint32_t i = 0; i < (uint32_t)w * 6u; i++) q[i] = (uint8_t)(i * 5 + 1);
        memset(px, 0x77, sizeof px);
        int ok = fv_frame_apply(&fb, m, n, 3, NULL, NULL), good = 1;
        for (int32_t y = 0; y < 3; y++)
            for (int32_t x = 0; x < 44; x++) {
                const uint8_t *p = px + (y * 44 + x) * 4;
                if (y >= 1 && x >= 1 && x <= w) {
                    const uint8_t *e = q + ((y - 1) * w + x - 1) * 3;
                    good &= p[0] == e[0] && p[1] == e[1] && p[2] == e[2] && p[3] == 0xff;
                } else {
                    good &= p[0] == 0x77 && p[3] == 0x77;
                }
            }
        CHECK(ok && good, "a 24-bit row of %d", (int)w);
        free(m);
    }
}

static void test_limits(void)
{
    CHECK(fv_msg_limit(FV_HELLO, 0, 0) == sizeof(struct fv_hello), "hello limit");
    CHECK(fv_msg_limit(FV_FRAME, 0, 0) == sizeof(struct fv_frame) + FV_MAX_RECTS * sizeof(struct fv_rect),
          "a frame before HELLO carries no pixels");
    CHECK(fv_msg_limit(FV_FRAME24, 1920, 1080) == sizeof(struct fv_frame) + FV_MAX_RECTS * sizeof(struct fv_rect) + 1920u * 1080u * 4u,
          "1080p frame limit");
    CHECK(fv_msg_limit(FV_FRAME, FV_MAX_W, FV_MAX_H) < 0xFFFFFFFFull, "the largest frame fits a u32 length");
    CHECK(fv_msg_limit(FV_FRAME, FV_MAX_W + 1, 1) == 0, "a screen past the maximum: nothing");
    CHECK(fv_msg_limit(999, 0, 0) == FV_TEXT_MAX && fv_msg_limit(FV_STATS, 0, 0) == FV_TEXT_MAX, "text and unknown types");
    CHECK(fv_msg_limit(FV_SHAPE, 0, 0) == sizeof(struct fv_shape) + FV_MAX_SHAPE, "shape limit");
}

static void test_hello(void)
{
    struct fv_hello h = { 1920, 1080, 1, 165, 10000000ull }, o;
    CHECK(fv_hello_parse((uint8_t *)&h, sizeof h, &o) && o.w == 1920 && o.hz == 165, "hello");
    CHECK(!fv_hello_parse((uint8_t *)&h, sizeof h - 1, &o), "short hello");
    struct fv_hello b[] = { { 0, 1, 1, 0, 1 }, { 1, 0, 1, 0, 1 }, { FV_MAX_W + 1, 1, 1, 0, 1 }, { 1, FV_MAX_H + 1, 1, 0, 1 },
                            { 1, 1, 3, 0, 1 }, { 1, 1, 1, 1001, 1 }, { 1, 1, 1, 60, 0 } };
    for (unsigned i = 0; i < sizeof b / sizeof b[0]; i++) CHECK(!fv_hello_parse((uint8_t *)&b[i], sizeof b[i], &o), "bad hello %u", i);
}

static void test_shape(void)
{
    uint8_t buf[sizeof(struct fv_shape) + 64 * 4 * 64];
    struct fv_shape s = { 2, 32, 32, 128, 40, -3 }, o;
    const uint8_t *pix = NULL;
    memcpy(buf, &s, sizeof s);
    CHECK(fv_shape_parse(buf, sizeof s + 128 * 32, &o, &pix) && pix == buf + sizeof s && o.hot_x == 31 && o.hot_y == 0,
          "color shape, hot spot moved inside (%d,%d)", o.hot_x, o.hot_y);
    CHECK(!fv_shape_parse(buf, sizeof s + 128 * 32 - 1, &o, &pix), "short shape");
    struct fv_shape m = { 1, 32, 64, 4, 0, 0 };
    memcpy(buf, &m, sizeof m);
    CHECK(fv_shape_parse(buf, sizeof m + 4 * 64, &o, NULL), "mono shape");
    m.h = 63;
    memcpy(buf, &m, sizeof m);
    CHECK(!fv_shape_parse(buf, sizeof m + 4 * 63, &o, NULL), "mono shape with an odd height");
    struct fv_shape b[] = { { 3, 8, 8, 32, 0, 0 }, { 2, 0, 8, 32, 0, 0 }, { 2, 257, 8, 1028, 0, 0 }, { 2, 8, 513, 32, 0, 0 },
                            { 2, 8, 8, 31, 0, 0 }, { 1, 32, 8, 3, 0, 0 } };
    for (unsigned i = 0; i < sizeof b / sizeof b[0]; i++) {
        memcpy(buf, &b[i], sizeof b[i]);
        uint64_t n = sizeof b[i] + (uint64_t)b[i].pitch * b[i].h;
        CHECK(n > sizeof buf || !fv_shape_parse(buf, (uint32_t)n, &o, NULL), "bad shape %u", i);
    }
    struct fv_shape huge = { 2, 8, 8, 0x80000000u, 0, 0 };   /* pitch*h wraps 32 bits */
    memcpy(buf, &huge, sizeof huge);
    CHECK(!fv_shape_parse(buf, sizeof huge, &o, NULL), "pitch*h wrapping");
}

static void test_text(void)
{
    struct fv_capture c, o;
    memset(&c, 'A', sizeof c);
    c.desktop[3] = '\x1b';
    CHECK(fv_capture_parse((uint8_t *)&c, sizeof c, &o) && o.desktop[31] == 0 && o.desktop[3] == '?' && strlen(o.desktop) == 31,
          "capture: cut and cleaned");
    CHECK(!fv_capture_parse((uint8_t *)&c, sizeof c + 1, &o), "capture: wrong size");
    char t[8];
    CHECK(fv_text_clean((const uint8_t *)"ab\x1b[2Jcdefgh", 12, t, sizeof t) == 7 && !strcmp(t, "ab?[2Jc"), "stats text: %s", t);
    struct fv_pointer pp;
    CHECK(!fv_fixed_parse((const uint8_t *)"x", 1, &pp, sizeof pp), "pointer: wrong size");
}

/* the band over the boot view: each text goes by itself */
static void test_band(void)
{
    uint64_t t = 1000000;
    CHECK(fv_boot_band(t, t, 0) == FV_BAND_BOOTING && fv_boot_band(t + 1999, t, 0) == FV_BAND_BOOTING, "booting: at first");
    CHECK(fv_boot_band(t + 2000, t, 0) == FV_BAND_NONE && fv_boot_band(t + 100000, t, 0) == FV_BAND_NONE, "booting: gone after 2 s");
    CHECK(fv_boot_band(t + 30000, t, t + 30000) == FV_BAND_STARTING && fv_boot_band(t + 34999, t, t + 30000) == FV_BAND_STARTING, "starting: once connected");
    CHECK(fv_boot_band(t + 35000, t, t + 30000) == FV_BAND_NONE && fv_boot_band(t + 90000, t, t + 30000) == FV_BAND_NONE,
          "starting: gone after 5 s, also when the guest stays connected without a picture");
}

int main(void)
{
    test_band();
    test_limits();
    test_hello();
    test_frames();
    test_row24();
    test_shape();
    test_text();
    printf("%s: fast view stream checks, %d checks\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0;
}
