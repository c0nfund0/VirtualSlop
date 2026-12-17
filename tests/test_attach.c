/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_attach.c - src/attach.h, the screen protocol between a headless
 * vslop and a viewer: a writer thread publishes pictures (sizes changing
 * now and then, a random band of rows changed each time), a reader thread
 * copies them as a viewer would, and every picture the reader accepts must
 * be exactly the one the writer published as that frame - no torn rows, no
 * missed partial update. Plus the input checks (att_msg_ok, att_name_ok)
 * and a hostile block (sizes beyond the block) for the reader.
 * Run by tests/test_attach.sh with ASan + UBSan.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sched.h>
#include "../src/attach.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define FRAMES 20000
#define MAXH 64
static uint32_t hist[FRAMES + 2][MAXH];   /* version of each row in frame k */
static int hist_w[FRAMES + 2], hist_h[FRAMES + 2];
static uint8_t *block;
static size_t block_size = ATT_HDR_SIZE + 128 * MAXH * 4;
static volatile int done;

static uint32_t pix(uint32_t ver, int y, int x) { return (ver * 2654435761u) ^ ((uint32_t)y << 12) ^ (uint32_t)x; }
static void *grow(void *p, size_t n) { return realloc(p, n); }

static void *writer(void *arg)
{
    AttPub p = *(AttPub *)arg;
    uint32_t rv[MAXH] = { 0 };
    int w = 0, h = 0;
    unsigned r = 12345;
    for (int k = 1; k <= FRAMES; k++) {
        r = r * 1103515245u + 12345u;
        if (k == 1 || (r >> 16) % 50 == 0) {   /* a new size: every row new */
            w = 1 + (int)((r >> 8) % 128); h = 1 + (int)((r >> 20) % MAXH);
            for (int y = 0; y < h; y++) rv[y] = (uint32_t)k;
        } else {
            int a = (int)((r >> 4) % (unsigned)h), b = a + (int)((r >> 12) % (unsigned)(h - a));
            for (int y = a; y <= b; y++) rv[y] = (uint32_t)k;
        }
        memcpy(hist[k], rv, sizeof rv);
        hist_w[k] = w; hist_h[k] = h;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t *c = att_pub_buffer(&p, w, h, grow);
        if (!c) { printf("FAIL: no buffer\n"); fails++; break; }
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) c[y * w + x] = pix(rv[y], y, x);
        if (!att_pub_commit(&p, w, h, k & 1)) { printf("FAIL: frame %d not published\n", k); fails++; }
        if (p.frame != (uint32_t)k) { printf("FAIL: frame counter %u, wanted %d\n", p.frame, k); fails++; break; }
        if (!(k % 7)) sched_yield();
    }
    /* the same picture again: nothing new */
    uint32_t *c = att_pub_buffer(&p, w, h, grow);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) c[y * w + x] = pix(rv[y], y, x);
    CHECK(att_pub_commit(&p, w, h, 0) == 0, "an unchanged picture was published again");
    free(p.cur); free(p.prev);
    done = 1;
    return NULL;
}

static long accepted, partial;
static void *reader(void *arg)
{
    (void)arg;
    AttView v = { 0 };
    static uint32_t dst[128 * MAXH];
    for (;;) {
        int fin = done;
        int y0, y1;
        int r = att_view_read(block, block_size, &v, dst, sizeof dst / 4, &y0, &y1);
        if (r < 0) { printf("FAIL: valid block refused\n"); fails++; return NULL; }
        if (r == 1) {
            accepted++;
            if (y0 > 0 || y1 < v.h - 1) partial++;
            uint32_t k = v.frame;
            if (k < 1 || k > FRAMES) { printf("FAIL: frame %u\n", k); fails++; return NULL; }
            if (v.w != hist_w[k] || v.h != hist_h[k]) { printf("FAIL: frame %u size %dx%d, wanted %dx%d\n", k, v.w, v.h, hist_w[k], hist_h[k]); fails++; return NULL; }
            for (int y = 0; y < v.h; y++) for (int x = 0; x < v.w; x++)
                if (dst[y * v.w + x] != pix(hist[k][y], y, x)) {
                    printf("FAIL: frame %u row %d x %d differs (torn or missed)\n", k, y, x); fails++; return NULL;
                }
        }
        if (fin && r == 0) break;
    }
    return NULL;
}

int main(void)
{
    block = (uint8_t *)calloc(1, block_size);
    pthread_t a, b;
    static AttPub pub;
    att_pub_init(&pub, block);
    pthread_create(&b, NULL, reader, NULL);
    pthread_create(&a, NULL, writer, &pub);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK(accepted > 100, "only %ld pictures accepted", accepted);
    checks += (int)accepted;
    AttView v = { 0 };
    int y0, y1;
    static uint32_t dst[128 * MAXH];
    CHECK(att_view_read(block, block_size, &v, dst, sizeof dst / 4, &y0, &y1) == 1 && v.frame == FRAMES, "last frame not read");
    CHECK(((AttHdr *)block)->tablet == 0, "tablet flag");

    /* a hostile block: sizes beyond it, bad magic, odd seq */
    AttHdr *H = (AttHdr *)block;
    AttView z = { 0 };
    H->w = ATT_MAX_W; H->h = ATT_MAX_H; H->frame = 99999;
    CHECK(att_view_read(block, block_size, &z, dst, sizeof dst / 4, &y0, &y1) == -1, "oversized picture accepted");
    H->w = 128; H->h = MAXH + 1;
    CHECK(att_view_read(block, block_size, &z, dst, (size_t)128 * (MAXH + 1), &y0, &y1) == -1, "picture beyond the block accepted");
    H->w = 0x40000000u; H->h = 4;
    CHECK(att_view_read(block, block_size, &z, dst, sizeof dst / 4, &y0, &y1) == -1, "overflowing width accepted");
    H->w = 2; H->h = 2; H->y0 = 5; H->y1 = 1;
    CHECK(att_view_read(block, block_size, &z, dst, sizeof dst / 4, &y0, &y1) == 1 && y0 == 0 && y1 == 1, "bad dirty rows not widened");
    H->seq |= 1;
    z.have = 0;
    CHECK(att_view_read(block, block_size, &z, dst, sizeof dst / 4, &y0, &y1) == 0, "read while being written");
    H->magic = 0;
    CHECK(att_view_read(block, block_size, &z, dst, sizeof dst / 4, &y0, &y1) == -1, "bad magic accepted");
    CHECK(att_view_read(block, 100, &z, dst, sizeof dst / 4, &y0, &y1) == -1, "short block accepted");

    /* messages */
    AttMsg m = { ATT_KEY, 0x1E, 0, 1, 0, 0 };
    CHECK(att_msg_ok(&m), "key a down");
    m.a = 0x80; CHECK(!att_msg_ok(&m), "break code as key");
    m.a = 0; CHECK(!att_msg_ok(&m), "scan code 0");
    m.a = 0x1D; m.b = 2; CHECK(!att_msg_ok(&m), "ext 2");
    m.b = 1; m.c = 3; CHECK(!att_msg_ok(&m), "down 3");
    AttMsg q = { ATT_POINTER, 7, (uint8_t)-1, 0, 32767, 0 };
    CHECK(att_msg_ok(&q), "pointer");
    q.x = 32768; CHECK(!att_msg_ok(&q), "pointer x beyond");
    q.x = -1; CHECK(!att_msg_ok(&q), "pointer x negative");
    q.x = 0; q.a = 8; CHECK(!att_msg_ok(&q), "pointer buttons");
    AttMsg o = { 9, 0, 0, 0, 0, 0 }; CHECK(!att_msg_ok(&o), "unknown type");
    o.type = ATT_POWER; CHECK(att_msg_ok(&o), "power");
    o.type = 0; CHECK(!att_msg_ok(&o), "type 0");
    CHECK(sizeof(AttMsg) == 12 && sizeof(AttHdr) <= ATT_HDR_SIZE, "layout");

    CHECK(att_name_ok("win11-test_1.2"), "good name");
    CHECK(!att_name_ok(""), "empty name");
    CHECK(!att_name_ok(".hidden"), "dot name");
    CHECK(!att_name_ok("a\\b"), "backslash");
    CHECK(!att_name_ok("Global\\x"), "namespace");
    CHECK(!att_name_ok("a b"), "space");
    CHECK(!att_name_ok("0123456789012345678901234567890123456789012345678"), "49 chars");
    CHECK(att_name_ok("012345678901234567890123456789012345678901234567"), "48 chars");

    printf("%s: attach protocol: %d checks, %d failed (%ld pictures read, %ld of them partial updates)\n",
           fails ? "FAIL" : "PASS", checks, fails, accepted, partial);
    free(block);
    return fails != 0;
}
