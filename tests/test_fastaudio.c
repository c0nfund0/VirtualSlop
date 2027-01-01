/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_fastaudio.c - the HCS engine's guest sound, the portable part
 * (src/core/fastaudio.c): hostile messages refused, and the buffer between
 * two clocks: no delay that grows, no gaps, whole stretches of a stream in
 * simulated time. Run by tests/test_fastaudio.sh. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/fastaudio.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void messages(void)
{
    struct fa_hello h = { FA_RATE, 2, 16, FA_F_MIC, 0 }, o;
    uint8_t b[64];
    int on = 7;
    memcpy(b, &h, sizeof h);
    CHECK(fa_hello_parse(b, sizeof h, &o) && o.flags == FA_F_MIC, "a good HELLO");
    CHECK(!fa_hello_parse(b, sizeof h - 1, &o) && !fa_hello_parse(b, sizeof h + 1, &o) && !fa_hello_parse(b, 0, &o) &&
          !fa_hello_parse(NULL, 0, &o), "a HELLO of another length");
    static const struct fa_hello bad[] = { { 44100, 2, 16, 0, 0 }, { 0, 2, 16, 0, 0 }, { 0xffffffffu, 2, 16, 0, 0 },
        { FA_RATE, 0, 16, 0, 0 }, { FA_RATE, 1, 16, 0, 0 }, { FA_RATE, 65535, 16, 0, 0 }, { FA_RATE, 2, 0, 0, 0 },
        { FA_RATE, 2, 32, 0, 0 } };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(b, &bad[i], sizeof bad[i]);
        CHECK(!fa_hello_parse(b, sizeof h, &o), "HELLO with a wrong format, number %zu", i);
    }
    uint32_t v = 1;
    memcpy(b, &v, 4);
    CHECK(fa_switch_parse(b, 4, &on) && on == 1, "a switch");
    v = 2; memcpy(b, &v, 4); on = 7;
    CHECK(!fa_switch_parse(b, 4, &on) && on == 7, "a switch that is neither on nor off");
    CHECK(!fa_switch_parse(b, 3, &on) && !fa_switch_parse(b, 5, &on) && !fa_switch_parse(NULL, 0, &on), "a switch of another length");
    /* before the HELLO nothing else has a body */
    for (uint32_t t = 0; t < 40; t++) CHECK(fa_msg_limit(t, 0) == (t == FA_HELLO ? sizeof h : 0), "type %u before the HELLO", t);
    CHECK(fa_msg_limit(0xffffffffu, 0) == 0 && fa_msg_limit(0xffffffffu, 1) == FA_TEXT_MAX, "an unknown type");
    CHECK(fa_msg_limit(FA_HELLO, 1) == 0 && fa_msg_limit(FA_IDLE, 1) == 0 && fa_msg_limit(FA_PCM, 1) == FA_PCM_FRAMES * 4, "limits after it");
    CHECK(fa_pcm_frames(4, 4, 10) == 1 && fa_pcm_frames(40, 4, 10) == 10, "PCM lengths");
    CHECK(!fa_pcm_frames(0, 4, 10) && !fa_pcm_frames(44, 4, 10) && !fa_pcm_frames(5, 4, 10) && !fa_pcm_frames(2, 4, 10) &&
          !fa_pcm_frames(0xffffffffu, 4, 10) && !fa_pcm_frames(0xfffffffcu, 4, 10) && !fa_pcm_frames(8, 0, 10), "PCM lengths refused");
}

static FaBuf fb;
static int16_t in[FA_MAXQ * 2], out[FA_MAXQ * 2];

static void basics(void)
{
    fa_buf_init(&fb);
    CHECK(!fa_buf_take(&fb, out, 480) && !out[0] && !fb.underruns, "empty: silence, no underrun");
    for (int i = 0; i < 480; i++) in[2 * i] = (int16_t)(i * 50), in[2 * i + 1] = (int16_t)(-i * 50);
    fa_buf_put(&fb, in, 2, 480);
    fa_buf_put(&fb, in, 2, 480);
    CHECK(!fa_buf_take(&fb, out, 480), "under the target: it waits");
    fa_buf_put(&fb, in, 2, 480);
    int played = fa_buf_take(&fb, out, 480), off = 0;
    for (int i = 0; i < 960; i++) if (abs(out[i] - in[i]) > off) off = abs(out[i] - in[i]);
    CHECK(played && off <= 60, "at the target: the frames as they came, a hair off the rate (by %d)", off);
    /* the end of a stream: all of it is played, then silence, no underrun */
    fa_buf_end(&fb);
    CHECK(fa_buf_take(&fb, out, 480), "the rest after the end");
    fa_buf_take(&fb, out, 480);
    fa_buf_take(&fb, out, 480);
    CHECK(!fa_buf_take(&fb, out, 480) && !fb.underruns && fa_buf_idle(&fb), "then idle, no underrun");
    /* a short sound under the target is played too */
    fa_buf_put(&fb, in, 2, 100);
    fa_buf_end(&fb);
    CHECK(fa_buf_take(&fb, out, 480) && abs(out[2 * 50] - in[2 * 50]) < 5 && !out[2 * 200], "a short sound, then silence");
    /* a stream that just stops, then says so: what was left is not a sound of its own later */
    fa_buf_init(&fb);
    for (int k = 0; k < 3; k++) fa_buf_put(&fb, in, 2, 480);
    for (int k = 0; k < 4; k++) fa_buf_take(&fb, out, 480);
    fa_buf_end(&fb);
    CHECK(fa_buf_idle(&fb) && !fa_buf_take(&fb, out, 480) && !fb.underruns, "after the end: idle, silent");
    /* mono to both sides */
    fa_buf_init(&fb);
    for (int i = 0; i < 960; i++) in[i] = (int16_t)i;
    fa_buf_put(&fb, in, 1, 960);
    fa_buf_put(&fb, in, 1, 960);
    CHECK(fa_buf_take(&fb, out, 480) && out[20] == 10 && out[21] == 10, "mono");
    /* a flood: fixed memory, the delay cut to the target */
    fa_buf_init(&fb);
    for (int k = 0; k < 1000; k++) {
        fa_buf_put(&fb, in, 2, k % 2 ? 2400 : FA_MAXQ > 2400 ? 2400 : FA_MAXQ);
        CHECK(fa_buf_level(&fb) <= FA_MAXQ, "flood: level %u", fa_buf_level(&fb));
    }
    CHECK(fb.dropped > 1000000, "flood: the oldest dropped");
    fa_buf_put(&fb, in, 2, FA_MAXQ + 1);   /* refused whole */
    fa_buf_put(&fb, in, 2, 0xffffffffu);
    /* across the wrap of the 32-bit counters */
    fa_buf_init(&fb);
    fb.r = fb.w = 0xffffff00u;
    for (int k = 0; k < 20; k++) { fa_buf_put(&fb, in, 2, 480); fa_buf_take(&fb, out, 480); }
    CHECK(!fb.underruns && !fb.dropped && fa_buf_level(&fb) <= 1500, "the counters' wrap");
}

/* A guest whose clock runs ppm fast sends 10 ms packets, each up to
 * jitter_ms late; the host takes 10 ms every 10 ms of its own clock. A
 * 440 Hz tone; the output must stay a smooth 440 Hz tone. */
typedef struct { double max_level, avg_level; uint64_t under, dropped; double worst_jump, ppm; } Sim;
static Sim simulate(double ppm, double jitter_ms, int seconds, double stall_at, double stall_ms)
{
    Sim s = { 0, 0, 0, 0, 0, 0 };
    fa_buf_init(&fb);
    srand(1);
    double next = 0, due = 0, sum = 0, phase = 0;
    int last = 0, n = 0;
    uint64_t k = 0;
    for (int tick = 0; tick < seconds * 100; tick++) {
        double now = tick * 0.010;
        int stalled = now >= stall_at && now < stall_at + stall_ms / 1000;
        while (!stalled && due <= now) {
            for (int i = 0; i < 480; i++, phase += 440.0 / FA_RATE) in[2 * i] = in[2 * i + 1] = (int16_t)(10000 * sin(2 * M_PI * phase));
            fa_buf_put(&fb, in, 2, 480);
            k++;
            next = (double)k * 0.010 / (1 + ppm / 1e6);
            due = next + jitter_ms / 1000 * (rand() / (double)RAND_MAX);
        }
        if (now > 5 && (now < stall_at || now > stall_at + stall_ms / 1000 + 1)) {
            double l = fa_buf_level(&fb);
            if (l > s.max_level) s.max_level = l;
            sum += l; n++;
        }
        fa_buf_take(&fb, out, 480);
        if (now > 1 && now < stall_at)
            for (int i = 0; i < 480; i++) {   /* a 440 Hz tone of 10000 moves at most 576 a frame */
                int d = abs(out[2 * i] - last);
                if (d > s.worst_jump) s.worst_jump = d;
                last = out[2 * i];
            }
        else last = out[2 * 479];
    }
    s.avg_level = n ? sum / n : 0;
    s.under = fb.underruns; s.dropped = fb.dropped; s.ppm = fb.learnt;
    return s;
}

static void clocks(void)
{
    static const double drift[] = { 0, 50, -50, 300, -300, 1000, -1000 };
    for (size_t i = 0; i < sizeof drift / sizeof drift[0]; i++) {
        Sim s = simulate(drift[i], 4, 1200, 1e9, 0);   /* 20 minutes */
        printf("  drift %+5.0f ppm, 20 min: level %.1f ms on average, %.1f at most, learnt %+.0f ppm, %llu underruns, %llu dropped, largest step %.0f\n",
               drift[i], s.avg_level / 48, s.max_level / 48, s.ppm, (unsigned long long)s.under, (unsigned long long)s.dropped, s.worst_jump);
        CHECK(!s.under && !s.dropped, "no gap, nothing dropped");
        CHECK(s.max_level < 48 * 45 && s.avg_level < 48 * 31, "the delay stays");
        CHECK(s.worst_jump <= 590, "a smooth tone");
        CHECK(fabs(s.ppm - drift[i]) < 300, "the clocks' difference found");
    }
    /* the connection stands still for 300 ms, then everything comes at once */
    Sim s = simulate(0, 4, 60, 10, 300);
    printf("  a 300 ms stall: level %.1f ms on average, %.1f at most after it, %llu underruns\n", s.avg_level / 48, s.max_level / 48,
           (unsigned long long)s.under);
    CHECK(s.under >= 1 && s.under <= 3 && s.max_level < 48 * 55, "after a stall the delay is back");
    /* rough scheduling (a game takes the CPU): packets up to 25 ms late */
    s = simulate(100, 25, 300, 1e9, 0);
    printf("  packets up to 25 ms late: target %.0f ms, %llu underruns in 5 min, %.1f ms at most\n", fb.target / 48.0,
           (unsigned long long)s.under, s.max_level / 48);
    CHECK(s.under < 30 && s.max_level < FA_MAXQ, "it makes room");
}

int main(void)
{
    messages();
    basics();
    clocks();
    printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
