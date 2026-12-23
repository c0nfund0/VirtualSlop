/* SPDX-License-Identifier: GPL-3.0-or-later */
/* src/ui_pause.h: a paused VM's picture - shaded, the pause mark in the
 * middle, the words below - on sizes from 1x1 to 4K (ASan/UBSan: nothing
 * outside the buffer). Writes build/vmwin-shots/paused-WxH.ppm to look at. */
#define _POSIX_C_SOURCE 200809L   /* fdopen */
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include "ui_pause.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t sample(int x, int y, int w, int h)   /* a busy desktop-like picture */
{
    uint32_t r = (uint32_t)(x * 255 / (w > 1 ? w - 1 : 1)), g = (uint32_t)(y * 255 / (h > 1 ? h - 1 : 1));
    uint32_t b = ((x / 32 + y / 32) & 1) ? 200 : 60;
    return r << 16 | g << 8 | b;
}
static int lum(uint32_t p) { return (int)(((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255)) / 3; }

static void shot(const uint32_t *p, int w, int h, const char *dir)
{
    char f[300];
    snprintf(f, sizeof f, "%s%s-%dx%d.ppm", dir, strstr(dir, "/progress") ? "" : "/paused", w, h);
    int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0600);   /* the test's own picture: private */
    FILE *o = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!o) { if (fd >= 0) close(fd); return; }
    fprintf(o, "P6\n%d %d\n255\n", w, h);
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) { fputc((int)(p[i] >> 16) & 255, o); fputc((int)(p[i] >> 8) & 255, o); fputc((int)p[i] & 255, o); }
    fclose(o);
}

static void one(int w, int h, const char *dir)
{
    uint32_t *p = malloc((size_t)w * (size_t)h * 4), *orig = malloc((size_t)w * (size_t)h * 4);
    if (!p || !orig) { printf("FAIL: out of memory\n"); exit(1); }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) orig[(size_t)y * w + x] = p[(size_t)y * w + x] = sample(x, y, w, h);
    ui_pause_overlay(p, w, h, "Paused", "Press Right Ctrl+P to resume", "or clear Machine > Pause");
    /* a corner: only shaded, to 3/8 */
    CHECK(p[0] == ui_pause_dim(orig[0]), "%dx%d: corner shaded", w, h);
    CHECK(lum(p[(size_t)(h - 1) * w + w - 1]) * 8 <= lum(orig[(size_t)(h - 1) * w + w - 1]) * 3 + 8, "%dx%d: other corner dark", w, h);
    /* the mark: the left bar's middle is white, the gap between the bars is not */
    int d = (w < h ? w : h) * 2 / 7, k = h / 400 > 1 ? h / 400 : 1;
    int text_h = 32 * k + 12 * k + 20 * k + 20 * k;
    if (d > h - text_h - 24 * k) d = h - text_h - 24 * k;
    int top = (h - d - 16 * k - text_h) / 2, cy = top + d / 2, gap = d / 8, bw = d * 3 / 20;
    CHECK(p[(size_t)cy * w + w / 2 - gap / 2 - bw / 2] == 0xF2F2F2, "%dx%d: left bar white", w, h);
    CHECK(p[(size_t)cy * w + w / 2 + gap / 2 + bw / 2] == 0xF2F2F2, "%dx%d: right bar white", w, h);
    CHECK(p[(size_t)cy * w + w / 2] != 0xF2F2F2 && lum(p[(size_t)cy * w + w / 2]) > lum(ui_pause_dim(orig[(size_t)cy * w + w / 2])),
          "%dx%d: the gap is the lit disc, not a bar", w, h);
    /* the ring's edge is brighter than the disc inside it */
    int r = d / 2, ring = d / 18 > 2 ? d / 18 : 2;
    size_t edge = (size_t)cy * w + w / 2 - r + ring / 2, inside = (size_t)cy * w + w / 2 - r + ring * 3;
    CHECK(lum(p[edge]) > lum(p[inside]) + 40, "%dx%d: ring edge %d vs disc %d", w, h, lum(p[edge]), lum(p[inside]));
    /* words below the mark: some white pixels in the "Paused" line, some in the resume line */
    int ty = top + d + 16 * k, white1 = 0, white2 = 0;
    for (int y = ty; y < ty + 32 * k && y < h; y++) for (int x = 0; x < w; x++) white1 += p[(size_t)y * w + x] == 0xF2F2F2;
    for (int y = ty + 44 * k; y < ty + 60 * k && y < h; y++) for (int x = 0; x < w; x++) white2 += p[(size_t)y * w + x] == 0xD8D8D8;
    CHECK(white1 > 100 * k * k, "%dx%d: \"Paused\" drawn (%d px)", w, h, white1);
    CHECK(white2 > 50 * k * k, "%dx%d: the resume line drawn (%d px)", w, h, white2);
    /* nothing white above the mark */
    int above = 0;
    for (int y = 0; y < top - 2; y++) for (int x = 0; x < w; x++) above += p[(size_t)y * w + x] == 0xF2F2F2;
    CHECK(above == 0, "%dx%d: nothing drawn above the mark", w, h);
    if (dir) shot(p, w, h, dir);
    free(p); free(orig);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : NULL;
    one(720, 400, dir);      /* text mode */
    one(640, 480, dir);
    one(1024, 768, dir);
    one(1920, 1080, dir);
    one(3840, 2160, dir);
    one(800, 1280, dir);     /* portrait */
    /* tiny and odd sizes: no crash, no write outside (the sanitizers) */
    static const int sz[][2] = { {1, 1}, {2, 3}, {7, 5}, {40, 30}, {100, 20}, {20, 100}, {321, 199}, {720, 1}, {1, 720} };
    for (unsigned i = 0; i < sizeof sz / sizeof sz[0]; i++) {
        int w = sz[i][0], h = sz[i][1];
        uint32_t *p = malloc((size_t)w * (size_t)h * 4);
        for (int j = 0; j < w * h; j++) p[j] = 0xFFFFFF;
        ui_pause_overlay(p, w, h, "Paused", "Press Right Shift+P to resume", "or clear Machine > Pause");
        CHECK(p[0] != 0xFFFFFF || w * h == 0, "%dx%d: shaded", w, h);
        free(p);
        checks++;
    }
    ui_pause_overlay(NULL, 10, 10, "x", NULL, NULL);
    uint32_t one_px = 0xFFFFFF;
    ui_pause_overlay(&one_px, 0, 10, "x", NULL, NULL);
    ui_pause_overlay(&one_px, -5, 10, "x", NULL, NULL);
    CHECK(one_px == 0xFFFFFF, "w <= 0: nothing touched");
    /* non-ASCII is drawn as '?', not read past the font */
    uint32_t *p = calloc(720 * 400, 4);
    ui_pause_overlay(p, 720, 400, "P\xc3\xa4used", "\x01\x7f\xff", NULL);
    free(p);
    checks++;
    /* the click on the mark (ui_pause_hit): the bars' centre is on it, the
     * corners and the text below are not; it moves with the picture's size */
    {
        static const int sz[][2] = { { 640, 480 }, { 1024, 768 }, { 1920, 1080 }, { 800, 200 } };
        for (int i = 0; i < 4; i++) {
            int w = sz[i][0], h = sz[i][1];
            static uint32_t pic[1920 * 1080];
            for (int j = 0; j < w * h; j++) pic[j] = 0;
            ui_pause_overlay(pic, w, h, "Paused", "line two", "line three");
            /* the brightest pixel near the middle column above the text: the bars */
            int by = -1;
            for (int y = 0; y < h && by < 0; y++)
                if ((pic[y * w + w / 2 - 2] & 0xFF) > 0x80 || (pic[y * w + w / 2 + (w < h ? w : h) / 28] & 0xFF) > 0xC0) by = y;
            CHECK(ui_pause_hit(w, h, "Paused", "line two", "line three", w / 2, by >= 0 ? by + 2 : h / 3),
                  "%dx%d: a click on the mark hits", w, h);
            CHECK(!ui_pause_hit(w, h, "Paused", "line two", "line three", 2, 2), "%dx%d: the corner misses", w, h);
            CHECK(!ui_pause_hit(w, h, "Paused", "line two", "line three", w / 2, h - 3), "%dx%d: the bottom misses", w, h);
        }
        CHECK(!ui_pause_hit(0, 0, "a", "b", "c", 0, 0) && !ui_pause_hit(30, 20, "a", "b", "c", 15, 10), "too small: no mark, no hit");
    }
    /* the snapshot progress bar (0.5): shaded, the bar filled to the percent,
     * on sizes from 1x1 up (the sanitizers: nothing outside the buffer) */
    {
        static const int sz[][2] = { { 640, 480 }, { 1024, 768 }, { 1920, 1080 }, { 3840, 2160 }, { 800, 1280 } };
        for (int i = 0; i < 5; i++) {
            int w = sz[i][0], h = sz[i][1];
            uint32_t *q = malloc((size_t)w * (size_t)h * 4);
            for (int pc = 0; pc <= 100; pc += 50) {
                for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) q[(size_t)y * w + x] = sample(x, y, w, h);
                ui_progress_overlay(q, w, h, "Saving snapshot... 50%", pc);
                CHECK(q[0] == ui_pause_dim(sample(0, 0, w, h)), "%dx%d: corner shaded", w, h);
                /* along the bar's middle row: the share of white inside the frame follows the percent */
                int row = -1, x0 = (w - w * 3 / 5) / 2;
                for (int y = h / 3; y < h && row < 0; y++)   /* the frame's top edge at the bar's left end */
                    if (q[(size_t)y * w + x0] == 0xF2F2F2 && q[(size_t)y * w + x0 + w / 4] == 0xF2F2F2) row = y;
                int k = h / 400 > 1 ? h / 400 : 1, bh = 14 * k;
                if (bh > h / 6) bh = h / 6;
                int mid = row + bh / 2, lit = 0, inner = w * 3 / 5 - 4 * k;
                for (int x = x0 + 2 * k; row >= 0 && x < x0 + 2 * k + inner; x++) lit += q[(size_t)mid * w + x] == 0xF2F2F2;
                CHECK(row >= 0 && lit >= inner * pc / 100 - 2 && lit <= inner * pc / 100 + 2,
                      "%dx%d at %d%%: the bar filled %d of %d", w, h, pc, lit, inner);
            }
            if (dir && i == 1) {   /* build/vmwin-shots/progress-1024x768.ppm */
                char f[300];
                snprintf(f, sizeof f, "%s/progress", dir);
                for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) q[(size_t)y * w + x] = sample(x, y, w, h);
                ui_progress_overlay(q, w, h, "Saving snapshot... 42%", 42);
                shot(q, w, h, f);
            }
            free(q);
        }
        static const int tiny[][2] = { {1, 1}, {2, 3}, {7, 5}, {40, 30}, {100, 20}, {20, 100}, {720, 1}, {1, 720} };
        for (unsigned i = 0; i < sizeof tiny / sizeof tiny[0]; i++) {
            int w = tiny[i][0], h = tiny[i][1];
            uint32_t *q = malloc((size_t)w * (size_t)h * 4);
            ui_progress_overlay(q, w, h, "Loading snapshot... 100%", 250);
            ui_progress_overlay(q, w, h, NULL, -7);
            free(q);
            checks++;
        }
        ui_progress_overlay(NULL, 10, 10, "x", 5);
    }
    printf("%s: ui_pause.h: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
