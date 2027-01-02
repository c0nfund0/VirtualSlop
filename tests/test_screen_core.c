/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_screen_core.c - tools/guest-agent/win/screen_core.c, the decisions
 * of the guest's screen capture, with a clock of the test's own.
 * Run by tests/test_screen_core.sh.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "screen_core.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A game that loses each duplication at once for `storm` ms: how many
 * tries, and when the picture comes from a duplication (0 never). */
static uint64_t storm_run(uint64_t storm, int *tries, uint64_t *min_pause)
{
    ScrDup s;
    uint64_t now = 1000, ended = 0, t0 = now;
    *tries = 0;
    *min_pause = ~0ull;
    scr_dup_init(&s, 0, now);
    while (now < t0 + 120000) {
        uint64_t w = scr_dup_wait(&s, now);
        if (w) { now += w; continue; }
        if (ended && *tries > 2 && now - ended < *min_pause) *min_pause = now - ended;
        now += 350;              /* making one takes that long */
        scr_dup_opened(&s, now);
        ++*tries;
        if (now - t0 < storm) {
            now += 5;
            scr_dup_lost(&s, now);
            ended = now;
            continue;
        }
        for (int i = 0; i < 400; i++, now += 10)
            if (scr_dup_tick(&s, 1, now)) return now - t0;
    }
    return 0;
}

static void test_storm(void)
{
    int tries;
    uint64_t pause, t = storm_run(17000, &tries, &pause);
    CHECK(t > 17000 && t < 17000 + 5000 + 350 + 1000 + 20, "live after %llu ms", (unsigned long long)t);
    CHECK(tries <= 9, "%d tries", tries);
    CHECK(pause >= 1000, "a pause of only %llu ms", (unsigned long long)pause);
    t = storm_run(0, &tries, &pause);
    CHECK(tries == 1 && t >= 650 && t < 700, "a calm start: %d tries, live after %llu ms", tries, (unsigned long long)t);
}

static void test_hold(void)
{
    ScrDup s;
    scr_dup_init(&s, 0, 0);
    CHECK(!scr_dup_wait(&s, 0), "the first try waits");
    scr_dup_opened(&s, 400);
    for (uint64_t t = 400; t < 5000; t += 100) CHECK(!scr_dup_tick(&s, 0, t), "live without a frame");
    CHECK(scr_dup_tick(&s, 1, 5000) == 1, "not live with a frame");
    CHECK(!scr_dup_tick(&s, 1, 5010), "live twice");
    scr_dup_lost(&s, 60000);       /* lived long: a new count, a quick try */
    CHECK(s.losses == 1 && scr_dup_wait(&s, 60000) == 300, "after a long life: %d, %d ms", s.losses, (int)scr_dup_wait(&s, 60000));
    scr_dup_opened(&s, 60700);
    CHECK(!scr_dup_tick(&s, 1, 61200), "trusted after 0.5 s, right after a loss");
    CHECK(scr_dup_tick(&s, 1, 61700), "not trusted after 1 s");
    scr_dup_lost(&s, 62000);       /* live for a moment only: counts on */
    CHECK(s.losses == 2 && scr_dup_wait(&s, 62000) == 1000, "flapping: %d", s.losses);
}

static void test_ways(void)
{
    ScrDup s;
    scr_dup_init(&s, 0, 0);
    CHECK(s.how == 1, "DuplicateOutput1 is not first");
    scr_dup_opened(&s, 1); scr_dup_lost(&s, 2);
    CHECK(s.how == 0, "the other call is not tried");
    scr_dup_opened(&s, 1000);
    CHECK(scr_dup_tick(&s, 1, 2000), "not live");
    scr_dup_lost(&s, 9000);
    CHECK(s.how == 0, "the way that lasted is not kept");
    scr_dup_failed(&s, 9500);
    CHECK(s.how == 1 && scr_dup_wait(&s, 9500) >= 2000, "a failed call: %d", (int)scr_dup_wait(&s, 9500));
}

static void test_again(void)
{
    ScrDup s;
    scr_dup_init(&s, 0, 0);
    scr_dup_making(&s, 960);
    scr_dup_opened(&s, 1000);
    scr_dup_making(&s, 1500);      /* lost; making it anew failed: the log is about the one that was open */
    CHECK(s.made_ms == 40, "made in %lld ms after a failed retry", (long long)s.made_ms);
    scr_dup_making(&s, 980);
    scr_dup_reopened(&s, 1000);
    CHECK(s.made_ms == 20, "made anew in %lld ms", (long long)s.made_ms);
    scr_dup_opened(&s, 1000);
    uint64_t now = 1000;
    int n = 0, waited = 0;
    for (int ms; (ms = scr_dup_again(&s)) >= 0 && n < 99; n++) {
        now += 50 + (unsigned)ms;
        waited += ms;
        scr_dup_reopened(&s, now);
    }
    CHECK(n == 5 && waited == 350, "made again %d times, %d ms of waiting", n, waited);
    CHECK(s.losses == 0 && !scr_dup_tick(&s, 1, now + 500), "trusted after 0.5 s, right after a loss");
    CHECK(scr_dup_tick(&s, 1, now + 1000) && scr_dup_again(&s) < 0, "live: %d", scr_dup_again(&s));
    for (int i = 0; i < 6; i++) { scr_dup_opened(&s, 10000); scr_dup_lost(&s, 10000); }
    scr_dup_opened(&s, 20000);
    for (n = 0; scr_dup_again(&s) >= 0 && n < 99; n++) scr_dup_reopened(&s, 20000);
    CHECK(n == 3, "after many losses made again %d times", n);
}

static void test_kick(void)
{
    ScrDup s;
    scr_dup_init(&s, 0, 0);
    for (int i = 0; i < 6; i++) { scr_dup_opened(&s, 10000); scr_dup_lost(&s, 10000); }
    CHECK(scr_dup_wait(&s, 10000) == 5000, "the longest pause: %d", (int)scr_dup_wait(&s, 10000));
    scr_dup_kick(&s, 10100);
    CHECK(scr_dup_wait(&s, 10100) == 1900, "a kick soon after a try: %d", (int)scr_dup_wait(&s, 10100));
    scr_dup_lost(&s, 20000);
    scr_dup_kick(&s, 23000);
    CHECK(scr_dup_wait(&s, 23000) == 500, "a later kick: %d", (int)scr_dup_wait(&s, 23000));
    scr_dup_kick(&s, 23200);
    CHECK(scr_dup_wait(&s, 23200) == 300, "a kick put the try off");
}

static void test_winlogon(void)
{
    ScrDup s;
    scr_dup_init(&s, 1, 0);
    static const int want[] = { 300, 600, 5000, 5000 };
    for (int i = 0; i < 4; i++) {
        scr_dup_opened(&s, 100); scr_dup_lost(&s, 100);
        CHECK((int)scr_dup_wait(&s, 100) == want[i], "Winlogon pause %d: %d", i, (int)scr_dup_wait(&s, 100));
    }
    CHECK(!scr_give_up(1, 2, 0, 9000) && !scr_give_up(1, 3, 0, 2000) && scr_give_up(1, 3, 0, 3100), "Winlogon: a fresh process");
    CHECK(!scr_give_up(0, 9, 0, 60000) && scr_give_up(0, 10, 0, 60000) && !scr_give_up(0, 99, 1, 60000), "a fresh process");
}

static void test_dirty(void)
{
    ScrDirty d;
    memset(&d, 0, sizeof d);
    scr_dirty_add(&d, (ScrRect){ 10, 10, 20, 20 });
    scr_dirty_add(&d, (ScrRect){ 12, 12, 18, 18 });       /* inside */
    scr_dirty_add(&d, (ScrRect){ 5, 5, 5, 50 });          /* empty */
    CHECK(d.n == 1 && !d.whole, "n %d", d.n);
    scr_dirty_add(&d, (ScrRect){ 0, 0, 30, 30 });         /* around */
    CHECK(d.n == 1 && d.r[0].r == 30, "n %d", d.n);
    for (int i = 0; i < SCR_RECTS - 1; i++) scr_dirty_add(&d, (ScrRect){ 100 + 10 * i, 0, 105 + 10 * i, 5 });
    CHECK(d.n == SCR_RECTS && !d.whole, "n %d", d.n);
    scr_dirty_add(&d, (ScrRect){ 0, 500, 5, 505 });
    CHECK(d.whole && !d.n, "too many are not the whole picture");
}

/* The duplication's thread and the packing against a game, in steps of
 * 0.1 ms: pictures sent, their age when packing starts, the worst age, and
 * that no slot is used twice. stall: the packing takes this long once. */
static void ring_run(int game_us, int copy_us, int pack_us, int stall_us, int *sent, int *mean_age, int *max_age, int *drops)
{
    ScrRing r;
    uint64_t made[SCR_SLOTS] = { 0 }, copied[SCR_SLOTS] = { 0 }, shown = 0, taken = 0, pack_end = 0, nap = 0, age_sum = 0, last = 0;
    scr_ring_init(&r);
    *sent = *max_age = *drops = 0;
    for (uint64_t now = 100000; now < 2100000; now += 100) {
        if (now % (uint64_t)game_us < 100) shown = now;
        if (r.pack >= 0 && now >= pack_end) r.pack = -1;
        if (now < nap) continue;
        int act = scr_ring_next(&r, now, r.pack < 0), drop;
        if ((act == SCR_ACQUIRE || act == SCR_POLL) && shown > taken) {
            int k = scr_ring_copy(&r, now, &drop);
            CHECK(k >= 0 && k < SCR_SLOTS && k != r.pack && k != drop, "slot %d (packing %d, dropped %d)", k, r.pack, drop);
            *drops += drop >= 0;
            made[k] = taken = shown;
            copied[k] = now + (uint64_t)copy_us;
        } else if (act == SCR_POLL) {
            scr_ring_kept(&r, now);
        } else if (act == SCR_MAP) {
            if (now >= copied[r.wait]) r.ready = 1;
            else nap = now + 500;
        } else if (act == SCR_GIVE) {
            int k = r.wait, age = (int)(now - made[k]);
            CHECK(made[k] > last, "an older picture after a newer one");
            last = made[k];
            scr_ring_given(&r);
            pack_end = now + (uint64_t)(stall_us && *sent == 20 ? stall_us : pack_us);
            ++*sent;
            age_sum += (uint64_t)age;
            if (age > *max_age) *max_age = age;
        }
    }
    *mean_age = *sent ? (int)(age_sum / (uint64_t)*sent) : 0;
}

static void test_ring(void)
{
    int sent, age, worst, drops;
    /* the copy and the packing overlap: every frame of a 100 Hz game, where one after the other gives 58 */
    ring_run(10000, 9000, 8000, 0, &sent, &age, &worst, &drops);
    CHECK(sent >= 195 && age < 10500, "100 Hz: %d sent, %d us old", sent, age);
    /* a fast game, slow packing: what the packing can take, and a picture
     * waits for one packing at most (its copy, 3 to 3.5 ms, and 12 ms) */
    ring_run(5000, 3000, 12000, 0, &sent, &age, &worst, &drops);
    CHECK(sent >= 160 && worst < 17000, "200 Hz, packing 12 ms: %d sent, at most %d us old", sent, worst);
    /* the socket stands still for 200 ms: the picture after it is a new one */
    ring_run(10000, 5000, 5000, 200000, &sent, &age, &worst, &drops);
    CHECK(worst < 40000 && drops >= 5, "a stall: at most %d us old, %d replaced", worst, drops);
    /* an idle screen: nothing dropped */
    ring_run(500000, 2000, 1000, 0, &sent, &age, &worst, &drops);
    CHECK(sent == 4 && !drops, "an idle screen: %d sent, %d dropped", sent, drops);
}

static void test_gap(void)
{
    ScrGap g = { 0, 0 };
    CHECK(scr_gap_take(&g, 5000) == 0, "a gap before the first picture");
    scr_gap_sent(&g, 5000);
    scr_gap_sent(&g, 5010);
    scr_gap_sent(&g, 5110);
    scr_gap_sent(&g, 5120);
    CHECK(scr_gap_take(&g, 5130) == 100, "the longest");
    CHECK(scr_gap_take(&g, 6130) == 1010, "one still open");
    scr_gap_sent(&g, 6620);
    CHECK(scr_gap_take(&g, 6630) == 1500, "one over two seconds");
}

static void test_pack(void)
{
    enum { N = 200 };
    static uint8_t raw[N * 4 + 64], a[N * 4 + 64], b[N * 4 + 64];
    uint8_t *src = raw + (16 - ((uintptr_t)raw & 15));
    for (int i = 0; i < N * 4 + 40; i++) src[i] = (uint8_t)(i * 7 + i / 251);
    printf("screen core: packing with %s\n", scr_pack_simd() ? "SSE4.1" : "plain C");
    for (int bpp = 3; bpp <= 4; bpp++)
        for (int rgba = 0; rgba < 2; rgba++)
            for (size_t off = 0; off < 5; off++)
                for (size_t n = 0; n < 150; n++) {
                    memset(a, 0xA5, sizeof a);
                    memset(b, 0xA5, sizeof b);
                    size_t x = scr_pack_row(a, src + off * 4, n, bpp, rgba), y = scr_pack_row_plain(b, src + off * 4, n, bpp, rgba);
                    if (rgba && bpp == 4)   /* the fourth byte means nothing */
                        for (size_t i = 0; i < n; i++) a[i * 4 + 3] = b[i * 4 + 3];
                    CHECK(x == y && x == n * (size_t)bpp && !memcmp(a, b, sizeof a), "bpp %d rgba %d off %zu n %zu", bpp, rgba, off, n);
                }
    static const uint8_t px[4] = { 1, 2, 3, 4 };
    scr_pack_row(a, px, 1, 3, 1);
    CHECK(a[0] == 3 && a[1] == 2 && a[2] == 1, "RGBA is not turned into BGR");
}

static void test_mouse(void)
{
    ScrMouse a = { 3, -2, 0, 0 }, b = { 4, 5, 0, 0 };
    CHECK(scr_mouse_merge(&a, &b, 1, 0) && a.x == 7 && a.y == 3, "relative moves add up");
    a = (ScrMouse){ 100, 200, 1, 0 }; b = (ScrMouse){ 110, 190, 1, 0 };
    CHECK(scr_mouse_merge(&a, &b, 0, 1) && a.x == 110 && a.y == 190 && a.buttons == 1, "absolute, dragging: the last position");
    a = (ScrMouse){ 1, 1, 1, 0 }; b = (ScrMouse){ 2, 2, 1, 0 };
    CHECK(!scr_mouse_merge(&a, &b, 1, 0) && a.x == 1, "a press keeps its place");
    a = (ScrMouse){ 1, 1, 0, 0 };
    CHECK(!scr_mouse_merge(&a, &b, 1, 0) && a.x == 1, "nothing is merged into the move before a press");
    b = (ScrMouse){ 0, 0, 0, 120 };
    CHECK(!scr_mouse_merge(&a, &b, 1, 0), "the wheel is not merged");
    a = (ScrMouse){ INT32_MAX, INT32_MIN, 0, 0 }; b = a;
    CHECK(scr_mouse_merge(&a, &b, 1, 0) && a.x == SCR_MOUSE_MAX && a.y == -SCR_MOUSE_MAX, "a wild host: limited");
    int64_t best = INT64_MAX;
    CHECK(scr_lateness(&best, 5000, 1000) == 0 && scr_lateness(&best, 1006000, 1001000) == 900, "the quickest counts as 0");
    CHECK(scr_lateness(&best, 4001000, 2001000) > 1990000, "two seconds late");
    (void)scr_lateness(&best, INT64_MIN, INT64_MAX);
}

int main(void)
{
    test_mouse();
    test_dirty();
    test_ring();
    test_gap();
    test_pack();
    test_storm();
    test_hold();
    test_ways();
    test_again();
    test_kick();
    test_winlogon();
    if (fails) { printf("FAIL: screen core: %d of %d checks\n", fails, checks); return 1; }
    printf("PASS: screen core: %d checks\n", checks);
    return 0;
}
