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

int main(void)
{
    test_storm();
    test_hold();
    test_ways();
    test_kick();
    test_winlogon();
    if (fails) { printf("FAIL: screen core: %d of %d checks\n", fails, checks); return 1; }
    printf("PASS: screen core: %d checks\n", checks);
    return 0;
}
