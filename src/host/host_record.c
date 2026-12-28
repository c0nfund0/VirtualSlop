/* SPDX-License-Identifier: GPL-3.0-or-later */
/* host_record.c - see host_record.h. */
#include "host/host_record.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "core/sandbox.h"
#include "dev/dev_display.h"
#include "dev/dev_vga.h"
#include "dev/dev_hda.h"
#include "ctl/control.h"
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

/* snprintf where cutting a long path short is acceptable (a message), or
 * cannot happen (the sizes are bounded where the parts are made) */
CTL_PRINTF(3, 4) static void fmt_cut(char *o, size_t n, const char *f, ...)
{
    va_list a;
    va_start(a, f);
    vsnprintf(o, n, f, a);
    va_end(a);
}

/* ------------------------------------------------------------ host files */

/* A new file, this user only; never an existing one. */
static FILE *rec_create(const char *path, char *err, size_t errn)
{
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        snprintf(err, errn, "%s: %s", path, e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS ? "already exists" :
                 e == ERROR_PATH_NOT_FOUND ? "no such folder" : e == ERROR_ACCESS_DENIED ? "access denied" : "cannot create it");
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
    FILE *f = fd >= 0 ? _fdopen(fd, "w+b") : NULL;
    if (!f) {
        if (fd >= 0) _close(fd); else CloseHandle(h);
        snprintf(err, errn, "%s: cannot open it", path);
        return NULL;
    }
    host_file_private(path);
    return f;
#else
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        snprintf(err, errn, "%s: %s", path, errno == EEXIST ? "already exists" : strerror(errno));
        return NULL;
    }
    FILE *f = fdopen(fd, "w+b");
    if (!f) { close(fd); snprintf(err, errn, "%s: %s", path, strerror(errno)); return NULL; }
    return f;
#endif
}

/* The folder (and its parent, for Pictures\vslop): made if missing. */
static int rec_mkdir1(const char *d)
{
#ifdef _WIN32
    return CreateDirectoryA(d, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return mkdir(d, 0700) == 0 || errno == EEXIST;
#endif
}
static int rec_make_dir(const char *d)
{
    if (host_path_exists(d)) return 1;
    char parent[1024];
    sandbox_parent(d, parent, sizeof parent);
    if (strcmp(parent, d) && !host_path_exists(parent)) rec_mkdir1(parent);
    return rec_mkdir1(d);
}

static void rec_local_time(HostTime *t)
{
#ifdef _WIN32
    SYSTEMTIME s;
    GetLocalTime(&s);
    t->year = s.wYear; t->month = s.wMonth; t->day = s.wDay; t->hour = s.wHour; t->min = s.wMinute; t->sec = s.wSecond;
    t->dow = s.wDayOfWeek;
#else
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    t->year = tm.tm_year + 1900; t->month = tm.tm_mon + 1; t->day = tm.tm_mday;
    t->hour = tm.tm_hour; t->min = tm.tm_min; t->sec = tm.tm_sec; t->dow = tm.tm_wday;
#endif
}

/* The extension of a file name: ".avi", ".mp4", ".png"... ("" for none). */
static const char *rec_ext(const char *name)
{
    const char *d = strrchr(name, '.');
    const char *s1 = strrchr(name, '/'), *s2 = strrchr(name, '\\');
    if (!d || (s1 && s1 > d) || (s2 && s2 > d)) return "";
    return d;
}
static int ext_is(const char *e, const char *want)
{
    if (strlen(e) != strlen(want)) return 0;
    for (; *e; e++, want++) if ((*e | 0x20) != *want) return 0;
    return 1;
}

/* ------------------------------------------------------------ the source */
static int (*src_size)(int *w, int *h) = display_size;
static void (*src_render)(uint32_t *out, int w, int h, uint32_t ms) = display_render;
void host_record_set_source(int (*size)(int *, int *), void (*render)(uint32_t *, int, int, uint32_t))
{
    src_size = size ? size : display_size;
    src_render = render ? render : display_render;
}

/* The screen's size now, bounded as the windows bound it. */
static void src_dims(int *w, int *h)
{
    src_size(w, h);
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
    if (*w > DISPLAY_MAX_W) *w = DISPLAY_MAX_W;
    if (*h > DISPLAY_MAX_H) *h = DISPLAY_MAX_H;
}

/* sw x sh picture s into the w x h picture d: as large as fits with the same
 * shape, centred, black around it; each output pixel the average of the
 * source pixels it covers (one, when enlarging). */
static void rec_scale(const uint32_t *s, int sw, int sh, uint32_t *d, int w, int h)
{
    if (sw == w && sh == h) { memcpy(d, s, (size_t)w * (size_t)h * 4); return; }
    int r[4];
    display_view(w, h, sw, sh, r);
    memset(d, 0, (size_t)w * (size_t)h * 4);
    for (int y = 0; y < r[3]; y++) {
        int y0 = (int)((int64_t)y * sh / r[3]), y1 = (int)((int64_t)(y + 1) * sh / r[3]);
        if (y1 <= y0) y1 = y0 + 1;
        uint32_t *o = d + (size_t)(r[1] + y) * (size_t)w + (size_t)r[0];
        for (int x = 0; x < r[2]; x++) {
            int x0 = (int)((int64_t)x * sw / r[2]), x1 = (int)((int64_t)(x + 1) * sw / r[2]);
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t R = 0, G = 0, B = 0, n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint32_t *p = s + (size_t)yy * (size_t)sw;
                for (int xx = x0; xx < x1; xx++, n++) { R += (p[xx] >> 16) & 255; G += (p[xx] >> 8) & 255; B += p[xx] & 255; }
            }
            o[x] = (R / n) << 16 | (G / n) << 8 | B / n;
        }
    }
}

/* ------------------------------------------------------------ the recorder */
typedef struct { uint64_t tick; int buf; } RecItem;
static const RecEncOps *enc_primary, *enc_fallback;
static int enc_set;
void host_record_set_encoders(const RecEncOps *primary, const RecEncOps *fallback)
{
    enc_primary = primary; enc_fallback = fallback; enc_set = primary != NULL;
}
static void enc_defaults(void)
{
    if (enc_set) return;
#ifdef _WIN32
    enc_primary = &rec_mf_ops; enc_fallback = &rec_avi_ops;
#else
    enc_primary = &rec_avi_ops; enc_fallback = NULL;
#endif
}

/* One recording. Written by the starter before the threads run and read
 * by them; the counters by the thread named. */
static struct {
    const RecEncOps *ops;
    void *enc;                       /* the writer's */
    RecFormat fmt;
    char path[1024];                 /* the file being written (the writer changes it between parts) */
    char base[1024], ext[8];         /* path without its extension, for the next part */
    uint64_t t0, period;             /* host_ns() at the start; ns per tick */
    uint32_t *pool[REC_POOL];
    volatile atom_t busy[REC_POOL];  /* 1: queued or being written (grabber sets, writer clears) */
    RecItem q[REC_QUEUE];
    volatile atom_t qh, qt;          /* grabber writes qh, writer qt (counters, mod REC_QUEUE) */
    volatile atom_t grabbed;         /* ticks the grabber has dealt with (published after its items) */
    void *ev;                        /* wakes the writer */
    volatile atom_t stop, grab_done, write_done;
    /* counters: grabber */
    volatile atom_t dropped, pictures;
    /* writer */
    uint64_t ticks, audio_frames, bytes_done;   /* bytes of finished parts */
    uint64_t a_last;                 /* host_ns() when sound last came */
    /* what other threads may read while it runs (status, title): published by the writer */
    volatile atom_t pub_ticks, pub_kb, pub_parts;
    char path0[1100];                /* the first part's file: set before the threads start */
    int parts;
    char note[300];                  /* why it ended, if not by `record stop` */
    FILE *first_f;                   /* the first part's file, for the writer to open the encoder on */
    volatile atom_t opened;          /* writer: 1 the encoder is open, -1 it failed (open_err says why) */
    char open_err[600];
    const uint32_t *cur;             /* writer: the last picture written */
    int fresh;                       /* writer: a new part: its first frame must be a whole picture */
} rec;
static volatile atom_t rec_on;       /* a recording runs (threads started, not yet finished) */
static volatile atom_t rec_audio_on; /* the tap feeds the ring */
static int rec_had;                  /* a recording has run since start: rec's counters are its */
static char rec_last_msg[1200];

/* ---- sound: the host sink's thread (host_audio.c) puts, the writer takes */
static int16_t rec_aring[REC_AUDIO_RING * 2];
static volatile atom_t rec_ah, rec_at;   /* frames, wrapping counters */
static volatile atom_t rec_aover;        /* frames the ring had no room for */
static void rec_audio_tap(const int16_t *s, uint32_t n)
{
    if (!ATOM_LOAD(&rec_audio_on)) return;
    uint32_t h = (uint32_t)ATOM_LOAD(&rec_ah), t = (uint32_t)ATOM_LOAD(&rec_at);
    uint32_t room = REC_AUDIO_RING - (h - t);
    if (n > room) { ATOM_XCHG(&rec_aover, ATOM_LOAD(&rec_aover) + (atom_t)(n - room)); n = room; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = (h + i) & (REC_AUDIO_RING - 1);
        rec_aring[2 * k] = s[2 * i];
        rec_aring[2 * k + 1] = s[2 * i + 1];
    }
    ATOM_XCHG(&rec_ah, (atom_t)(h + n));
}

/* ---- the grabber */
static void rec_grab_thread(void *arg)
{
    (void)arg;
    const int W = rec.fmt.w, H = rec.fmt.h;
    size_t npx = (size_t)W * (size_t)H;
    uint32_t *stage = (uint32_t *)malloc(npx * 4), *last = (uint32_t *)malloc(npx * 4), *native = NULL;
    size_t native_n = 0;
    uint64_t tick = 0;
    int first = 1;
    while (stage && last && !ATOM_LOAD(&rec.stop)) {
        uint64_t now = host_ns(), due = (now - rec.t0) / rec.period;
        if (due < tick) {
            uint64_t ms = (rec.t0 + tick * rec.period - now) / 1000000u;
            host_sleep_ms(ms < 1 ? 1 : ms > 50 ? 50 : (uint32_t)ms);
            continue;
        }
        if (due > tick) {   /* too late for these ticks: the writer repeats the last picture */
            ATOM_XCHG(&rec.dropped, ATOM_LOAD(&rec.dropped) + (atom_t)(due - tick));
            tick = due;
        }
        int sw, sh;
        src_dims(&sw, &sh);
        if ((size_t)sw * (size_t)sh > native_n) {
            free(native);
            native_n = (size_t)sw * (size_t)sh;
            native = (uint32_t *)malloc(native_n * 4);
            if (!native) { native_n = 0; break; }
        }
        src_render(native, sw, sh, (uint32_t)((now - rec.t0) / 1000000u) | 1);   /* | 1: the cursor blinks */
        rec_scale(native, sw, sh, stage, W, H);
        if (first || memcmp(stage, last, npx * 4)) {
            int b = -1;
            for (int k = 0; k < REC_POOL && b < 0; k++) if (!ATOM_LOAD(&rec.busy[k])) b = k;
            uint32_t h = (uint32_t)ATOM_LOAD(&rec.qh), t = (uint32_t)ATOM_LOAD(&rec.qt);
            if (b >= 0 && h - t < REC_QUEUE) {
                memcpy(rec.pool[b], stage, npx * 4);
                memcpy(last, stage, npx * 4);
                ATOM_XCHG(&rec.busy[b], 1);
                rec.q[h % REC_QUEUE].tick = tick;
                rec.q[h % REC_QUEUE].buf = b;
                ATOM_XCHG(&rec.qh, (atom_t)(h + 1));
                ATOM_XCHG(&rec.pictures, ATOM_LOAD(&rec.pictures) + 1);
                first = 0;
            } else ATOM_XCHG(&rec.dropped, ATOM_LOAD(&rec.dropped) + 1);   /* the writer is behind */
        }
        tick++;
        ATOM_XCHG(&rec.grabbed, (atom_t)tick);
        host_event_set(rec.ev);
    }
    if (!stage || !last || (native_n == 0 && !ATOM_LOAD(&rec.stop)))
        snprintf(rec.note, sizeof rec.note, "out of memory for the pictures");
    free(stage); free(last); free(native);
    ATOM_XCHG(&rec.stop, 1);
    void *ev = rec.ev;   /* once grab_done is set, rec belongs to the starter (the next recording clears it) */
    ATOM_XCHG(&rec.grab_done, 1);
    host_event_set(ev);
}

/* ---- the writer */
static int rec_fail(const char *why)
{
    if (!rec.note[0]) fmt_cut(rec.note, sizeof rec.note, "%s", why);
    ATOM_XCHG(&rec.stop, 1);
    return 0;
}

/* The sound up to tick `ticks` (its time): what the ring has, placed on
 * the host clock. While the guest plays nothing (no sound for 100 ms, or
 * more than 150 ms behind the picture) silence fills up to the picture's
 * time, so a new sound starts where it was heard; sound may run at most
 * 300 ms ahead of the picture (the rest waits in the ring; a ring that
 * stays full drops what comes, counted in rec_aover). end: the last call,
 * exactly up to the end. */
static int rec_audio_until(uint64_t ticks, int end)
{
    if (!rec.fmt.audio) return 1;
    uint64_t target = ticks * HDA_RATE / (uint64_t)rec.fmt.fps, lead = target + HDA_RATE * 3 / 10, now = host_ns();
    static int16_t zero[2 * 1024];
    uint32_t h = (uint32_t)ATOM_LOAD(&rec_ah), t = (uint32_t)ATOM_LOAD(&rec_at);
    while (h != t && rec.audio_frames < lead) {
        uint32_t k = t & (REC_AUDIO_RING - 1), n = h - t;
        if (n > REC_AUDIO_RING - k) n = REC_AUDIO_RING - k;
        if (n > lead - rec.audio_frames) n = (uint32_t)(lead - rec.audio_frames);
        if (!rec.ops->audio(rec.enc, rec_aring + 2 * k, n)) return rec_fail(rec.ops->error(rec.enc));
        rec.audio_frames += n;
        t += n;
        rec.a_last = now;
    }
    if (h != t) rec.a_last = now;   /* more waiting: the guest plays */
    ATOM_XCHG(&rec_at, (atom_t)t);
    int idle = now - rec.a_last > 100000000ull;
    /* silence up to now (the tick just written may end a little ahead of the clock) */
    uint64_t at_now = (now - rec.t0) / 1000u * HDA_RATE / 1000000u;
    uint64_t want = end ? target : idle || rec.audio_frames + HDA_RATE * 15 / 100 < target ? (at_now < target ? at_now : target) : 0;
    while (rec.audio_frames < want) {
        uint64_t n = want - rec.audio_frames;
        if (n > 1024) n = 1024;
        if (!rec.ops->audio(rec.enc, zero, (uint32_t)n)) return rec_fail(rec.ops->error(rec.enc));
        rec.audio_frames += n;
    }
    return 1;
}

static int rec_open_part(char *err, size_t errn);

/* One tick's frame (px NULL: the last picture again; the whole picture
 * when a part begins), then its sound. */
static int rec_tick(const uint32_t *px)
{
    if (!px && rec.fresh) px = rec.cur;
    rec.fresh = 0;
    if (!rec.ops->video(rec.enc, px)) return rec_fail(rec.ops->error(rec.enc));
    rec.ticks++;
    ATOM_XCHG(&rec.pub_ticks, (atom_t)rec.ticks);
    if (!(rec.ticks & 15)) ATOM_XCHG(&rec.pub_kb, (atom_t)((rec.bytes_done + rec.ops->size(rec.enc)) >> 10));
    if (!rec_audio_until(rec.ticks, 0)) return 0;
    return 1;
}

/* An AVI at its size limit: finish it, go on in the next part (which
 * starts with the current picture: a repeat needs one before it). */
static int rec_next_part(void)
{
    if (!rec.ops->max_bytes || rec.ops->size(rec.enc) < rec.ops->max_bytes) return 1;
    rec.bytes_done += rec.ops->size(rec.enc);
    if (!rec.ops->close(rec.enc)) { rec.enc = NULL; return rec_fail("cannot finish the file (drive full?)"); }
    rec.enc = NULL;
    char err[400];
    if (!rec_open_part(err, sizeof err)) return rec_fail(err);
    rec.fresh = 1;
    return 1;
}

/* The writer opens the encoder itself: Media Foundation's objects are made
 * and used on one thread (its own COM apartment), whichever thread asked
 * for the recording. */
static void rec_write_thread(void *arg)
{
    (void)arg;
    rec.enc = rec.ops->open(rec.path, rec.first_f, &rec.fmt, rec.open_err, sizeof rec.open_err);
    rec.first_f = NULL;
    if (!rec.enc) {
        ATOM_XCHG(&rec.opened, -1);
        ATOM_XCHG(&rec.grab_done, 1);
        ATOM_XCHG(&rec.write_done, 1);
        return;
    }
    ATOM_XCHG(&rec.opened, 1);
    uint64_t check_at = host_ns();
    int ok = 1;
    for (;;) {
        int finishing = ATOM_LOAD(&rec.grab_done) != 0;
        uint64_t g = (uint64_t)(uint32_t)ATOM_LOAD(&rec.grabbed);
        uint32_t h = (uint32_t)ATOM_LOAD(&rec.qh), t = (uint32_t)ATOM_LOAD(&rec.qt);
        for (; ok && t != h; t++) {
            RecItem it = rec.q[t % REC_QUEUE];
            if (!rec.cur) { rec.cur = rec.pool[it.buf]; rec.fresh = 1; }   /* ticks before the first picture show it */
            while (ok && rec.ticks < it.tick) ok = rec_tick(NULL);
            if (ok) ok = rec_tick(rec.pool[it.buf]);
            /* a picture stays busy while it is the current one (a new part starts with it) */
            if (rec.cur != rec.pool[it.buf])
                for (int k = 0; k < REC_POOL; k++) if (rec.pool[k] == rec.cur) ATOM_XCHG(&rec.busy[k], 0);
            rec.cur = rec.pool[it.buf];
            if (ok) ok = rec_next_part();
            ATOM_XCHG(&rec.qt, (atom_t)(t + 1));
        }
        while (ok && rec.cur && rec.ticks < g) ok = rec_tick(NULL);
        if (ok && rec.cur) ok = rec_next_part();
        if (!ok || (finishing && t == (uint32_t)ATOM_LOAD(&rec.qh))) break;
        uint64_t now = host_ns();
        if (now - check_at > 1000000000ull) {   /* the drive's free space, once a second */
            check_at = now;
            uint64_t fr = host_free_space(rec.path, NULL, 0);
            if (fr != UINT64_MAX && fr < REC_FREE_MIN) {
                snprintf(rec.note, sizeof rec.note, "the drive has less than %llu MB free", (unsigned long long)(REC_FREE_MIN >> 20));
                ATOM_XCHG(&rec.stop, 1);
            }
        }
        host_event_wait(rec.ev, 50);
    }
    /* the end: the last ticks, the sound up to them, the file finished */
    while (!ATOM_LOAD(&rec.grab_done)) host_sleep_ms(5);
    if (ok && rec.cur) {
        uint64_t g = (uint64_t)(uint32_t)ATOM_LOAD(&rec.grabbed);
        while (ok && rec.ticks < g) ok = rec_tick(NULL);
        if (ok) rec_audio_until(rec.ticks, 1);
    }
    ATOM_XCHG(&rec_audio_on, 0);
    if (rec.enc) {
        rec.bytes_done += rec.ops->size(rec.enc);
        ATOM_XCHG(&rec.pub_kb, (atom_t)(rec.bytes_done >> 10));
        if (!rec.ops->close(rec.enc) && !rec.note[0]) snprintf(rec.note, sizeof rec.note, "the file could not be finished (drive full?)");
        rec.enc = NULL;
    }
    if (rec.note[0]) vlog(LOG_WARN, "recording %s stopped: %s; the machine runs on", rec.path, rec.note);
    ATOM_XCHG(&rec.write_done, 1);
}

/* The next part's file: rec.base + part number + ext -> rec.path, created. */
static FILE *rec_part_file(char *err, size_t errn)
{
    rec.parts++;
    ATOM_XCHG(&rec.pub_parts, rec.parts);
    if (rec.parts == 1) fmt_cut(rec.path, sizeof rec.path, "%s%s", rec.base, rec.ext);
    else fmt_cut(rec.path, sizeof rec.path, "%s-%d%s", rec.base, rec.parts, rec.ext);
    return rec_create(rec.path, err, errn);
}
/* Writer: the next part, created and its encoder opened. */
static int rec_open_part(char *err, size_t errn)
{
    FILE *f = rec_part_file(err, errn);
    if (!f) return 0;
    rec.enc = rec.ops->open(rec.path, f, &rec.fmt, err, errn);
    if (!rec.enc) { remove(rec.path); return 0; }
    return 1;
}

/* Wait for the threads; the device lock let go meanwhile if this thread
 * holds it once (the grabber's display_render() takes it). */
static int rec_wait_done(uint32_t ms)
{
    int held = plat_lock_depth == 1;
    if (held) UNLOCK();
    for (uint32_t k = 0; k < ms / 10 && !(ATOM_LOAD(&rec.write_done) && ATOM_LOAD(&rec.grab_done)); k++) host_sleep_ms(10);
    if (held) LOCK();
    return ATOM_LOAD(&rec.write_done) && ATOM_LOAD(&rec.grab_done);
}
static void rec_free(void)
{
    for (int k = 0; k < REC_POOL; k++) { free(rec.pool[k]); rec.pool[k] = NULL; }
}

static void rec_summary(char *m, size_t n)
{
    uint64_t ticks = (uint64_t)(uint32_t)ATOM_LOAD(&rec.pub_ticks);
    double sec = rec.fmt.fps ? (double)ticks / rec.fmt.fps : 0;
    uint64_t bytes = (uint64_t)(uint32_t)ATOM_LOAD(&rec.pub_kb) << 10;
    int np = (int)ATOM_LOAD(&rec.pub_parts);
    char parts[32] = "";
    if (np > 1) snprintf(parts, sizeof parts, " in %d parts", np);
    fmt_cut(m, n, "%s: %.1f s, %dx%d at %d fps, %llu frames (%llu new pictures, %llu dropped), %.1f MB%s, %s%s",
             rec.path0, sec, rec.fmt.w, rec.fmt.h, rec.fmt.fps, (unsigned long long)ticks,
             (unsigned long long)ATOM_LOAD(&rec.pictures), (unsigned long long)ATOM_LOAD(&rec.dropped),
             (double)bytes / 1048576.0, parts, rec.ops->name, rec.fmt.audio ? " with sound" : "");
}

static void rec_end(char *msg, size_t n)
{
    ATOM_XCHG(&rec.stop, 1);
    host_event_set(rec.ev);
    if (!rec_wait_done(30000)) {
        fmt_cut(msg, n, "the recorder did not finish within 30 s: %s may be incomplete", rec.path0);
        return;   /* its threads still own the buffers */
    }
    if (!ATOM_XCHG(&rec_on, 0)) { snprintf(msg, n, "%s", rec_last_msg); return; }   /* another thread ended it */
    rec_free();
    char s[1000];
    rec_summary(s, sizeof s);
    fmt_cut(msg, n, "%s%s%s", s, rec.note[0] ? "; stopped early: " : "", rec.note);
    snprintf(rec_last_msg, sizeof rec_last_msg, "%s", msg);
}

/* Start: spec from -record (path = the name as given) or the control port
 * (a bare name in the capture folder, or a new timestamped one). */
static int rec_start(const RecSpec *sp, int from_cmdline, char *msg, size_t n)
{
    if (ATOM_LOAD(&rec_on)) {
        if (ATOM_LOAD(&rec.write_done)) { char m[1200]; rec_end(m, sizeof m); }   /* ended by itself: tidy up */
        else { fmt_cut(msg, n, "already recording %s (record stop first)", rec.path0); return 0; }
    }
    enc_defaults();
    const char *ext = rec_ext(sp->name);
    const RecEncOps *ops = enc_primary, *alt = NULL;
    if (*ext) {
        ops = NULL;
        if (ext_is(ext, enc_primary->ext)) ops = enc_primary;
        else if (enc_fallback && ext_is(ext, enc_fallback->ext)) ops = enc_fallback;
        if (!ops) {
            snprintf(msg, n, "%s: the file must end in %s%s%s", sp->name, enc_primary->ext,
                     enc_fallback ? " or " : "", enc_fallback ? enc_fallback->ext : "");
            return 0;
        }
    } else alt = enc_fallback;   /* no extension: the build's best, else the other */
    char path[1024];
    if (from_cmdline) snprintf(path, sizeof path, "%s", sp->name);
    else {
        const char *d = capture_dir();
        if (!rec_make_dir(d)) { snprintf(msg, n, "cannot make the folder %s", d); return 0; }
        if (sp->name[0] && !capture_path(sp->name, path, sizeof path)) {
            snprintf(msg, n, "NAME must be a bare file name (no / \\ :, not a device name)");
            return 0;
        }
        if (!sp->name[0]) {
            HostTime t;
            rec_local_time(&t);
            if (!capture_new_path(&t, ops->ext, path, sizeof path)) { snprintf(msg, n, "no free file name in %s", d); return 0; }
            path[strlen(path) - strlen(ops->ext)] = 0;   /* the extension comes with the encoder */
        }
    }
    size_t pl = strlen(path) - strlen(*ext ? ext : "");
    if (pl >= sizeof rec.base) { snprintf(msg, n, "the file name is too long"); return 0; }
    /* the picture's size: asked for, else the screen's now (even, at most 4K) */
    int w = sp->w, h = sp->h;
    if (!w || !h) {
        src_dims(&w, &h);
        if (w > REC_MAX_W || h > REC_MAX_H) {
            int r[4];
            display_view(REC_MAX_W, REC_MAX_H, w, h, r);
            w = r[2]; h = r[3];
        }
        if (w < REC_W_MIN) w = REC_W_MIN;
        if (h < REC_H_MIN) h = REC_H_MIN;
        w &= ~1; h &= ~1;
    }
    void *ev = rec.ev;
    memset(&rec, 0, sizeof rec);
    rec.ev = ev;
    rec.fmt.w = w; rec.fmt.h = h; rec.fmt.fps = sp->fps ? sp->fps : REC_FPS_DEFAULT;
    rec.fmt.audio = g_audio != 0;
    rec.period = (uint64_t)1000000000 / (uint64_t)rec.fmt.fps;
    memcpy(rec.base, path, pl);
    rec.base[pl] = 0;
    char err[600] = "", why[600] = "";
    int ok = 1;
    for (int k = 0; k < REC_POOL; k++) {
        rec.pool[k] = (uint32_t *)malloc((size_t)w * (size_t)h * 4);
        if (!rec.pool[k]) ok = 0;
    }
    if (!rec.ev) rec.ev = host_event_new();
    if (!ok || !rec.ev) { rec_free(); snprintf(msg, n, "out of memory"); return 0; }
    ATOM_XCHG(&rec_at, ATOM_LOAD(&rec_ah));   /* the sound ring starts empty */
    ATOM_XCHG(&rec_aover, 0);
    ok = 0;
    for (int pass = 0; pass < 2 && !ok; pass++) {
        const RecEncOps *o = pass ? alt : ops;
        if (!o) break;
        rec.ops = o;
        snprintf(rec.ext, sizeof rec.ext, "%s", *ext ? ext : o->ext);
        rec.parts = 0;
        rec.first_f = rec_part_file(err, sizeof err);
        snprintf(rec.path0, sizeof rec.path0, "%s", rec.path);
        if (!rec.first_f) { if (!pass) snprintf(why, sizeof why, "%s", err); continue; }
        ATOM_XCHG(&rec.opened, 0); ATOM_XCHG(&rec.stop, 0);
        ATOM_XCHG(&rec.grab_done, 0); ATOM_XCHG(&rec.write_done, 0);
        ATOM_XCHG(&rec_on, 1);
        if (!host_thread(rec_write_thread, NULL)) {
            ATOM_XCHG(&rec_on, 0);
            fclose(rec.first_f);
            remove(rec.path);
            rec_free();
            snprintf(msg, n, "cannot start the recorder's threads");
            return 0;
        }
        for (int k = 0; k < 2000 && !ATOM_LOAD(&rec.opened); k++) host_sleep_ms(10);   /* Media Foundation's first start is slow */
        if (ATOM_LOAD(&rec.opened) == 1) { ok = 1; break; }
        if (!ATOM_LOAD(&rec.opened)) {   /* still opening: it finishes, sees stop and ends the file */
            ATOM_XCHG(&rec.stop, 1);
            ATOM_XCHG(&rec.grab_done, 1);
            snprintf(msg, n, "the %s encoder did not start within 20 s", o->name);
            return 0;
        }
        ATOM_XCHG(&rec_on, 0);
        remove(rec.path);
        snprintf(err, sizeof err, "%s", rec.open_err);
        if (!pass) snprintf(why, sizeof why, "%s", err);
    }
    if (!ok) { rec_free(); snprintf(msg, n, "%s", why[0] ? why : err); return 0; }
    rec.t0 = host_ns();
    ATOM_XCHG(&rec_audio_on, rec.fmt.audio);
    rec_had = 1;
    if (!host_thread(rec_grab_thread, NULL)) {   /* the writer finishes the empty file */
        ATOM_XCHG(&rec.stop, 1);
        ATOM_XCHG(&rec.grab_done, 1);
        char m[1200];
        rec_end(m, sizeof m);
        snprintf(msg, n, "cannot start the recorder's threads");
        return 0;
    }
    fmt_cut(msg, n, "recording to %s (%dx%d, %d fps, %s%s)%s%s", rec.path0, w, h, rec.fmt.fps, rec.ops->name,
             rec.fmt.audio ? ", with sound" : "", why[0] && ok ? "; " : "", why[0] && ok ? why : "");
    if (why[0]) vlog(LOG_NOTE, "recording: %s; %s instead", why, rec.ops->name);
    return 1;
}

/* ------------------------------------------------------------ the callers */
int host_record_cmd(const char *args, char *msg, size_t n)
{
    while (*args == ' ') args++;
    if (!strncmp(args, "start", 5) && (args[5] == 0 || args[5] == ' ')) {
        RecSpec sp;
        char err[200];
        if (!rec_spec_parse(args + 5, ' ', 1, &sp, err, sizeof err)) { snprintf(msg, n, "record start: %s", err); return 0; }
        return rec_start(&sp, 0, msg, n);
    }
    if (!strcmp(args, "stop")) {
        if (!ATOM_LOAD(&rec_on)) { snprintf(msg, n, "not recording"); return 0; }
        char m[1200];
        rec_end(m, sizeof m);
        snprintf(msg, n, "stopped %s", m);
        return 1;
    }
    if (!*args || !strcmp(args, "status")) {
        host_record_stat(msg, n);
        return 1;
    }
    snprintf(msg, n, "record start [NAME] [fps=N] [size=WxH] | stop | status");
    return 0;
}

void host_record_stat(char *out, size_t n)
{
    if (ATOM_LOAD(&rec_on) && !ATOM_LOAD(&rec.write_done)) {
        char s[1000];
        rec_summary(s, sizeof s);
        snprintf(out, n, "record: recording %s", s);
    } else if (ATOM_LOAD(&rec_on)) {   /* ended by itself (drive full): finish the bookkeeping */
        char m[1200];
        rec_end(m, sizeof m);
        snprintf(out, n, "record: not recording; last: %s", m);
    } else if (rec_had) snprintf(out, n, "record: not recording; last: %s", rec_last_msg);
    else snprintf(out, n, "record: not recording (folder %s)", capture_dir());
}

int host_record_active(void) { return ATOM_LOAD(&rec_on) && !ATOM_LOAD(&rec.write_done); }

void host_record_stop(void)
{
    if (!ATOM_LOAD(&rec_on)) return;
    char m[1200];
    rec_end(m, sizeof m);
    fprintf(stderr, "vslop: recording ended: %s\n", m);
}
static void rec_atexit(void) { host_record_stop(); }

int host_record_toggle(char *msg, size_t n)
{
    if (host_record_active()) return host_record_cmd("stop", msg, n);
    return host_record_cmd("start", msg, n);
}

int host_screenshot(const char *name, char *msg, size_t n) { return host_screenshot_head(0, name, msg, n); }
int host_screenshot_head(int head, const char *name, char *msg, size_t n)
{
    char path[1024];
    int w, h;
    if (head < 0 || head >= display_heads()) { snprintf(msg, n, "screenshot: this VM has %d monitor%s", display_heads(), display_heads() > 1 ? "s" : ""); return 0; }
    if (!display_head_size(head, &w, &h)) { snprintf(msg, n, "screenshot: monitor %d shows nothing now (the guest does not use it)", head + 1); return 0; }
    const char *d = capture_dir();
    if (!rec_make_dir(d)) { snprintf(msg, n, "cannot make the folder %s", d); return 0; }
    if (name && *name) {
        char nm[300];
        const char *e = rec_ext(name);
        if (*e && !ext_is(e, ".png")) { snprintf(msg, n, "screenshot: NAME must end in .png (or have no extension)"); return 0; }
        snprintf(nm, sizeof nm, "%s%s", name, *e ? "" : ".png");
        if (!capture_path(nm, path, sizeof path)) { snprintf(msg, n, "screenshot: NAME must be a bare file name"); return 0; }
    } else {
        HostTime t;
        rec_local_time(&t);
        if (!capture_new_path(&t, ".png", path, sizeof path)) { snprintf(msg, n, "no free file name in %s", d); return 0; }
    }
    uint32_t *px = display_head_capture(head, &w, &h);
    size_t len = 0;
    uint8_t *img = px ? img_encode(px, w, h, 0, &len) : NULL;
    free(px);
    if (!img) { snprintf(msg, n, px || !head ? "out of memory" : "monitor %d shows nothing now", head + 1); return 0; }
    char err[600];
    FILE *f = rec_create(path, err, sizeof err);
    if (!f) { free(img); snprintf(msg, n, "%s", err); return 0; }
    int ok = fwrite(img, 1, len, f) == len;
    if (fclose(f)) ok = 0;
    free(img);
    if (!ok) { remove(path); snprintf(msg, n, "%s: cannot write it (drive full?)", path); return 0; }
    snprintf(msg, n, "%s (%dx%d)", path, w, h);
    return 1;
}

static const CtlMedia rec_media = { host_screenshot_head, host_record_cmd, host_record_stat };
void host_record_register(void)
{
    ctl_media = &rec_media;
    host_audio_tap = rec_audio_tap;
    static int registered;
    if (!registered++) atexit(rec_atexit);
}

void host_record_sandbox(int control_on)
{
    char d[1024];
    host_record_register();
    if (control_on) {
        const char *cd = capture_dir();
#ifndef _WIN32
        if (capture_dir_is_default()) rec_make_dir(cd);   /* Landlock needs it there now (Windows: made when first used) */
#endif
        sandbox_add(cd, SBX_READ | SBX_WRITE | SBX_CREATE | SBX_DIR);
    }
    if (g_record_spec) {
        RecSpec sp;
        char err[200];
        if (rec_spec_parse(g_record_spec, ',', 0, &sp, err, sizeof err)) {
            sandbox_parent(sp.name, d, sizeof d);
            sandbox_add(d, SBX_READ | SBX_WRITE | SBX_CREATE);
        }
    }
}

void host_record_begin(void)
{
    if (!g_record_spec) return;
    RecSpec sp;
    char err[200], msg[1200];
    if (!rec_spec_parse(g_record_spec, ',', 0, &sp, err, sizeof err)) { vlog(LOG_WARN, "-record: %s", err); return; }
    if (rec_start(&sp, 1, msg, sizeof msg)) fprintf(stderr, "vslop: %s\n", msg);
    else vlog(LOG_WARN, "-record: %s; the machine runs without recording", msg);
}

void host_record_stats(RecStats *s)
{
    memset(s, 0, sizeof *s);
    s->ticks = rec.ticks; s->pictures = (uint64_t)ATOM_LOAD(&rec.pictures); s->dropped = (uint64_t)ATOM_LOAD(&rec.dropped);
    s->audio_frames = rec.audio_frames; s->bytes = rec.bytes_done;
    s->w = rec.fmt.w; s->h = rec.fmt.h; s->fps = rec.fmt.fps; s->parts = rec.parts;
}
