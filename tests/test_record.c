// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_record.c - the screen recorder (src/host/host_record.c) with real
 * threads and the host's clock but no hypervisor, for tests/test_record.sh.
 *
 *   test_record unit DIR      the recorder against a stub encoder and a stub
 *                             picture source: the tick timeline, the frame
 *                             queue and its drop count, size changes (scaled
 *                             into the first size, black bars), sound placed
 *                             on the clock, a full drive, too little free
 *                             space, parts, finishing on stop and at exit,
 *                             the control port's commands and file names
 *   test_record avi DIR SECONDS   the real AVI encoder (and, built for Windows,
 *                             Media Foundation's MP4 when it works there) on
 *                             a moving picture with a 1 kHz tone from 0.5 s
 *                             to 1.0 s: the file for tests/avi_check.py
 *
 * Files go to DIR (made by the script). Prints PASS lines; exit 1 on the
 * first failure.
 */
#define _GNU_SOURCE
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
static CRITICAL_SECTION g_cs;
#define STUB_OWN_LOCK
void plat_lock(void) { EnterCriticalSection(&g_cs); }
void plat_unlock(void) { LeaveCriticalSection(&g_cs); }
static void lock_init(void) { InitializeCriticalSection(&g_cs); }
#else
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
static void lock_init(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
}
#endif
#define STUB_REAL_SOCKETS
#define STUB_REAL_TIME
#include "control_stub.h"
#include <math.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#define F_OK 0
#endif
#include "host/host_record.h"
#include "core/capture.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

/* ---- the stub picture source: w x h, the picture changes every `every` renders */
static volatile atom_t src_w = 160, src_h = 100, src_every = 1;   /* set by the test, read by the grabber */
static volatile unsigned src_renders;
static int s_size(int *w, int *h) { *w = (int)ATOM_LOAD(&src_w); *h = (int)ATOM_LOAD(&src_h); return DISPLAY_FB; }
static void s_render(uint32_t *out, int w, int h, uint32_t ms)
{
    (void)ms;
    unsigned k = src_renders++ / (unsigned)ATOM_LOAD(&src_every);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            out[(size_t)y * (size_t)w + (size_t)x] = 0x00404040u | ((unsigned)(x + (int)k * 3) & 255) << 16 | ((unsigned)y & 255);
}

/* ---- the stub encoder */
static struct {
    int opens, closes, close_ok, w, h, fps, audio;
    unsigned video, repeats, pictures, first_null, fail_at, delay_ms;
    unsigned part_first_null;           /* a part that began with a repeat */
    uint64_t audio_frames, max_bytes;
    volatile atom_t corner, centre;     /* the last picture's (0,0) and centre pixels (read while recording) */
    unsigned bytes_part;
    int16_t first_sample_l;             /* the first non-zero sample seen */
    uint64_t first_sound_at;            /* its position in frames */
} se;
static RecEncOps stub_ops;
static void *se_open(const char *path, FILE *f, const RecFormat *fmt, char *err, size_t errn)
{
    (void)path; (void)err; (void)errn;
    fclose(f);
    se.opens++;
    se.w = fmt->w; se.h = fmt->h; se.fps = fmt->fps; se.audio = fmt->audio;
    se.bytes_part = 0;
    return &se;
}
static int se_video(void *e, const uint32_t *px)
{
    (void)e;
    if (se.fail_at && se.video + 1 >= se.fail_at) return 0;
    if (!px && se.bytes_part == 0) { se.first_null++; se.part_first_null++; }
    se.video++;
    se.bytes_part += 100;
    if (!px) { se.repeats++; return 1; }
    se.pictures++;
    ATOM_XCHG(&se.corner, (atom_t)px[0]);
    ATOM_XCHG(&se.centre, (atom_t)px[(size_t)(se.h / 2) * (size_t)se.w + (size_t)(se.w / 2)]);
    if (se.delay_ms) host_sleep_ms(se.delay_ms);
    return 1;
}
static int se_audio(void *e, const int16_t *s, uint32_t n)
{
    (void)e;
    for (uint32_t i = 0; i < n && !se.first_sample_l; i++)
        if (s[2 * i]) { se.first_sample_l = s[2 * i]; se.first_sound_at = se.audio_frames + i; }
    se.audio_frames += n;
    return 1;
}
static uint64_t se_size(void *e) { (void)e; return se.bytes_part; }
static int se_close(void *e) { (void)e; se.closes++; return se.close_ok; }
static const char *se_error(void *e) { (void)e; return "stub: write failed (drive full)"; }

static void se_reset(void)
{
    memset(&se, 0, sizeof se);
    se.close_ok = 1;
    stub_ops = (RecEncOps){ "stub", ".avi", 0, se_open, se_video, se_audio, se_size, se_close, se_error };
}

static int cmd(const char *c, char *msg, size_t n)
{
    int ok = host_record_cmd(c, msg, n);
    printf("  record %s -> %s %s\n", c, ok ? "OK" : "ERR", msg);
    return ok;
}
static void wait_ms(unsigned ms) { host_sleep_ms(ms); }

/* A sound source playing like the host sink: 20 ms periods at the host
 * clock; silence before on_ms and after off_ms (nothing fed then, as when
 * the guest plays nothing), a 1 kHz tone between. */
static volatile atom_t snd_run;
static unsigned snd_on_ms, snd_off_ms;
static void snd_thread(void *arg)
{
    (void)arg;
    static int16_t buf[960 * 2];
    uint64_t t0 = host_ns(), fed = 0;
    while (ATOM_LOAD(&snd_run) == 1) {
        uint64_t ms = (host_ns() - t0) / 1000000u;
        uint64_t due = ms * 48;
        if (ms >= snd_on_ms && ms < snd_off_ms && due >= fed + 960) {
            for (int i = 0; i < 960; i++) {
                int16_t v = (int16_t)(8000 * sin(2 * 3.14159265358979 * 1000.0 * (double)(fed + (uint64_t)i) / 48000.0));
                buf[2 * i] = v ? v : 1; buf[2 * i + 1] = v;
            }
            if (host_audio_tap) host_audio_tap(buf, 960);
            fed += 960;
        } else if (ms < snd_on_ms || ms >= snd_off_ms) {
            fed = due;
            host_sleep_ms(5);
        } else host_sleep_ms(2);
    }
    ATOM_XCHG(&snd_run, -1);
}

static void unit(const char *dir)
{
    char msg[1500], c[600];
    g_capture_dir = dir;
    host_record_register();
    host_record_set_source(s_size, s_render);

    /* names and specs */
    RecSpec sp;
    char err[200];
    CHECK(rec_spec_parse("a.avi,fps=25,size=641x480", ',', 0, &sp, err, sizeof err) && sp.fps == 25 && sp.w == 640 && sp.h == 480 &&
          !strcmp(sp.name, "a.avi"), "spec parse");
    CHECK(!rec_spec_parse("a.avi,fps=0", ',', 0, &sp, err, sizeof err), "fps=0 refused");
    CHECK(!rec_spec_parse("a.avi,fps=61", ',', 0, &sp, err, sizeof err), "fps=61 refused");
    CHECK(!rec_spec_parse("a.avi,size=10x10", ',', 0, &sp, err, sizeof err), "tiny size refused");
    CHECK(!rec_spec_parse("a.avi,colour=red", ',', 0, &sp, err, sizeof err), "unknown key refused");
    CHECK(rec_spec_parse(" fps=10", ' ', 1, &sp, err, sizeof err) && !sp.name[0] && sp.fps == 10, "no name with a setting");
    CHECK(!rec_spec_parse("", ',', 0, &sp, err, sizeof err), "-record needs a name");
    char p[700];
    CHECK(!capture_path("../x.avi", p, sizeof p) && !capture_path("a/b.avi", p, sizeof p) && !capture_path("a\\b", p, sizeof p) &&
          !capture_path("COM1.avi", p, sizeof p) && !capture_path("..", p, sizeof p), "paths refused as names");
    CHECK(capture_path("ok.avi", p, sizeof p), "a bare name");
    HostTime t = { 2026, 12, 19, 6, 9, 8, 7 };
    CHECK(capture_new_path(&t, ".png", p, sizeof p) && strstr(p, "vslop-20261219-090807.png"), "timestamped name: %s", p);
    printf("PASS: names: bare file names only, timestamped names, fps/size settings\n");

    /* 1. the timeline: 20 fps for 1 s, a picture changing every third render */
    se_reset();
    host_record_set_encoders(&stub_ops, NULL);
    ATOM_XCHG(&src_every, 3); ATOM_XCHG(&src_w, 160); ATOM_XCHG(&src_h, 100);
    CHECK(cmd("start t1 fps=20", msg, sizeof msg), "start");
    CHECK(host_record_active(), "active after start");
    CHECK(!cmd("start t1b", msg, sizeof msg) && strstr(msg, "already recording"), "a second start refused");
    wait_ms(1000);
    CHECK(cmd("status", msg, sizeof msg) && strstr(msg, "recording"), "status");
    CHECK(cmd("stop", msg, sizeof msg), "stop");
    RecStats st;
    host_record_stats(&st);
    CHECK(se.opens == 1 && se.closes == 1, "opened %d closed %d", se.opens, se.closes);
    CHECK(se.w == 160 && se.h == 100 && se.fps == 20, "format %dx%d %d", se.w, se.h, se.fps);
    CHECK(st.ticks >= 17 && st.ticks <= 24, "about 20 ticks in 1 s: %llu", (unsigned long long)st.ticks);
    CHECK(se.video == st.ticks, "one frame per tick: %u vs %llu", se.video, (unsigned long long)st.ticks);
    CHECK(se.first_null == 0, "the first frame is a picture");
    CHECK(se.pictures >= 4 && se.repeats >= 8, "pictures %u, repeats %u (a picture every 3rd tick)", se.pictures, se.repeats);
    CHECK(se.pictures + st.dropped >= st.pictures, "pictures accounted for");
    CHECK(!host_record_active(), "not active after stop");
    CHECK(!cmd("stop", msg, sizeof msg), "a second stop says not recording");
    CHECK(access(strcat(strcpy(c, dir), "/t1.avi"), F_OK) == 0, "the file is there");
    printf("PASS: timeline: %llu ticks in 1 s at 20 fps, %u pictures, %u repeats, finished on stop\n",
           (unsigned long long)st.ticks, se.pictures, se.repeats);

    /* 2. the file is never overwritten */
    se_reset();
    CHECK(!cmd("start t1.avi", msg, sizeof msg) && strstr(msg, "already exists"), "no overwrite");
    CHECK(!cmd("start ../escape.avi", msg, sizeof msg), "no paths");
    CHECK(!cmd("start x.mkv", msg, sizeof msg) && strstr(msg, "must end in"), "only the encoders' extensions");
    CHECK(se.opens == 0, "nothing opened");
    printf("PASS: refused: an existing file, a path, an unknown extension\n");

    /* 3. a slow encoder: the queue fills, pictures are dropped and counted, the timeline stays */
    se_reset();
    se.delay_ms = 120;
    ATOM_XCHG(&src_every, 1);
    CHECK(cmd("start t3 fps=30", msg, sizeof msg), "start");
    wait_ms(1000);
    CHECK(cmd("stop", msg, sizeof msg), "stop");
    host_record_stats(&st);
    CHECK(st.dropped >= 10, "dropped counted: %llu", (unsigned long long)st.dropped);
    CHECK(st.ticks >= 25 && st.ticks <= 36, "the timeline kept: %llu ticks", (unsigned long long)st.ticks);
    CHECK(se.video == st.ticks && se.pictures <= 12, "frames %u, pictures %u", se.video, se.pictures);
    printf("PASS: slow encoder: %llu pictures dropped and counted, %llu ticks still written\n",
           (unsigned long long)st.dropped, (unsigned long long)st.ticks);

    /* 4. the screen changes size: scaled into the first size, black bars */
    se_reset();
    ATOM_XCHG(&src_every, 1); ATOM_XCHG(&src_w, 160); ATOM_XCHG(&src_h, 100);
    CHECK(cmd("start t4 fps=20", msg, sizeof msg), "start");
    wait_ms(300);
    CHECK(ATOM_LOAD(&se.corner) != 0, "full picture first: corner %06x", (unsigned)ATOM_LOAD(&se.corner));
    ATOM_XCHG(&src_w, 320); ATOM_XCHG(&src_h, 100);     /* twice as wide: 160x50 in the middle, bars above and below */
    wait_ms(400);
    CHECK(se.w == 160 && se.h == 100, "the size stays %dx%d", se.w, se.h);
    CHECK(ATOM_LOAD(&se.corner) == 0 && ATOM_LOAD(&se.centre) != 0, "letterboxed: corner %06x centre %06x", (unsigned)ATOM_LOAD(&se.corner), (unsigned)ATOM_LOAD(&se.centre));
    ATOM_XCHG(&src_w, 80); ATOM_XCHG(&src_h, 50);       /* smaller, same shape: enlarged to fill */
    wait_ms(400);
    CHECK(ATOM_LOAD(&se.corner) != 0, "enlarged: corner %06x", (unsigned)ATOM_LOAD(&se.corner));
    CHECK(cmd("stop", msg, sizeof msg), "stop");
    ATOM_XCHG(&src_w, 160); ATOM_XCHG(&src_h, 100);
    printf("PASS: size changes: scaled into the first size (black bars for another shape)\n");

    /* 5. sound: placed on the clock, silence where none came, as long as the picture */
    se_reset();
    g_audio = 1;
    snd_on_ms = 400; snd_off_ms = 700; ATOM_XCHG(&snd_run, 1);
    CHECK(cmd("start t5 fps=25", msg, sizeof msg) && strstr(msg, "with sound"), "start with sound");
    host_thread(snd_thread, NULL);
    wait_ms(1200);
    CHECK(cmd("stop", msg, sizeof msg), "stop");
    ATOM_XCHG(&snd_run, 0);
    while (ATOM_LOAD(&snd_run) != -1) host_sleep_ms(5);
    host_record_stats(&st);
    uint64_t want = st.ticks * 48000 / 25;
    CHECK(se.audio && se.audio_frames == want, "sound frames %llu = picture time %llu", (unsigned long long)se.audio_frames,
          (unsigned long long)want);
    double at = (double)se.first_sound_at / 48000.0;
    CHECK(se.first_sample_l && at > 0.35 && at < 0.45, "the tone starts at %.3f s (played at 0.4 s)", at);
    g_audio = 0;
    printf("PASS: sound: %llu frames for %llu ticks; the tone at %.3f s (fed at 0.400 s)\n",
           (unsigned long long)se.audio_frames, (unsigned long long)st.ticks, at);

    /* 6. a full drive: the recording stops by itself, the file is finished, the machine runs on */
    se_reset();
    se.fail_at = 8;
    CHECK(cmd("start t6 fps=20", msg, sizeof msg), "start");
    wait_ms(800);
    CHECK(!host_record_active(), "stopped by itself");
    CHECK(se.closes == 1, "finished: closes %d", se.closes);
    CHECK(cmd("status", msg, sizeof msg) && strstr(msg, "stopped early") && strstr(msg, "drive full"), "status says why");
    CHECK(cmd("start t6b fps=20", msg, sizeof msg), "a new recording starts after it");
    CHECK(cmd("stop", msg, sizeof msg), "stop");
    printf("PASS: write failure: the recording stops by itself, its file is finished, status says why\n");

    /* 7. too little free space on the drive */
    se_reset();
    stub_free = 100ull << 20;
    CHECK(cmd("start t7 fps=20", msg, sizeof msg), "start");
    for (int k = 0; k < 40 && host_record_active(); k++) wait_ms(100);
    CHECK(!host_record_active(), "stopped for free space");
    CHECK(cmd("status", msg, sizeof msg) && strstr(msg, "MB free"), "status says free space");
    stub_free = UINT64_MAX;
    printf("PASS: free space: stops below %llu MB free\n", (unsigned long long)(REC_FREE_MIN >> 20));

    /* 8. parts: an encoder with a size limit goes on in a new file, which starts with a whole picture */
    se_reset();
    stub_ops.max_bytes = 1000;    /* 10 frames */
    ATOM_XCHG(&src_every, 1000);             /* a still picture: the parts begin with repeats */
    CHECK(cmd("start t8 fps=20", msg, sizeof msg), "start");
    wait_ms(1200);
    CHECK(cmd("stop", msg, sizeof msg), "stop");
    host_record_stats(&st);
    CHECK(st.parts >= 2 && se.opens == st.parts && se.closes == st.parts, "parts %d opens %d closes %d", st.parts, se.opens, se.closes);
    CHECK(se.part_first_null == 0, "every part starts with a picture (%u did not)", se.part_first_null);
    CHECK(access(strcat(strcpy(c, dir), "/t8-2.avi"), F_OK) == 0, "the second part's file");
    ATOM_XCHG(&src_every, 1);
    printf("PASS: parts: %d files, each starting with a whole picture\n", st.parts);

    /* 9. vslop's exit: host_record_stop() finishes the file */
    se_reset();
    CHECK(cmd("start", msg, sizeof msg) && strstr(msg, "vslop-"), "a timestamped name");
    wait_ms(200);
    host_record_stop();
    CHECK(se.closes == 1 && !host_record_active(), "finished at exit");
    host_record_stop();   /* again: nothing */
    CHECK(se.closes == 1, "once");
    printf("PASS: exit: the recording is finished once\n");

    /* 10. the control port: screenshot and record through ctl_media */
    CHECK(ctl_media != NULL, "ctl_media set");
    CHECK(ctl_media->screenshot(0, "shot1", msg, sizeof msg) && strstr(msg, "shot1.png"), "screenshot NAME");
    CHECK(!ctl_media->screenshot(0, "shot1", msg, sizeof msg) && strstr(msg, "already exists"), "screenshot no overwrite");
    CHECK(!ctl_media->screenshot(0, "x.jpg", msg, sizeof msg), "screenshot only png");
    CHECK(ctl_media->screenshot(0, "", msg, sizeof msg) && strstr(msg, ".png"), "screenshot timestamped");
    char ss[600];
    host_record_stat(ss, sizeof ss);
    CHECK(!strncmp(ss, "record: not recording", 21), "stat line: %s", ss);
    printf("PASS: screenshot: PNG in the folder, no overwrite; stat line\n");
}

/* A real encoder: a moving bar, a tone from 0.5 to 1.0 s. */
static int avi(const char *dir, double sec, const char *name)
{
    char msg[1500], c[700];
    g_capture_dir = dir;
    host_record_register();
    host_record_set_source(s_size, s_render);
    host_record_set_encoders(NULL, NULL);
    g_audio = 1;
    ATOM_XCHG(&src_w, 320); ATOM_XCHG(&src_h, 200); ATOM_XCHG(&src_every, 2);
    snprintf(c, sizeof c, "start %s fps=10", name);
    if (!cmd(c, msg, sizeof msg)) return 1;
    snd_on_ms = 500; snd_off_ms = 1000; ATOM_XCHG(&snd_run, 1);
    host_thread(snd_thread, NULL);
    wait_ms((unsigned)(sec * 1000));
    int ok = cmd("stop", msg, sizeof msg);
    ATOM_XCHG(&snd_run, 0);
    while (ATOM_LOAD(&snd_run) != -1) host_sleep_ms(5);
    RecStats st;
    host_record_stats(&st);
    printf("ticks %llu dropped %llu\n", (unsigned long long)st.ticks, (unsigned long long)st.dropped);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_record unit DIR | avi DIR SECONDS [NAME]\n"); return 2; }
    lock_init();
    stub_machine(0);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!strcmp(argv[1], "avi")) return avi(argv[2], argc > 3 ? atof(argv[3]) : 2.0, argc > 4 ? argv[4] : "rec");
    unit(argv[2]);
    if (fails) { printf("FAIL: %d checks\n", fails); return 1; }
    return 0;
}
