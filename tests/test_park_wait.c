// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_park_wait.c - parked CPUs wait on an event, not by polling
 * (src/ctl/control.c "Waiting parked"), with real CPU threads on the stub
 * platform (tests/control_stub.h) and the control port's commands fed by
 * this thread, as the server thread would.
 *
 * The events are the test's own (STUB_OWN_EVENTS): auto-reset, set until a
 * wait takes them, as src/host/host_posix.c's and host_win.c's are, and
 * counting. In strict mode a wait ignores its time limit (waits up to 30 s):
 * every pause, resume, request, snapshot, debugger step, held disk write,
 * reset and quit must then be woken, or the check's deadline fails - the
 * safety net cannot hide a missing ctl_park_wake(). Out of strict mode:
 * a parked CPU looks only a few times a second (not every 2 ms), and a
 * change made without a wake still gets through (the safety net).
 */
#define _GNU_SOURCE
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#define STUB_REAL_TIME
#define STUB_OWN_EVENTS
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ------------------------------------------------ the counting events */
typedef struct { pthread_mutex_t m; pthread_cond_t c; int set; atom_t waits, timeouts, asked; } Ev;
static atom_t strict;                  /* 1: waits ignore their time limit */
static Ev *ev_made[64];                /* made during ctl_start(): CPU i's is the i-th (control.c's order) */
static int ev_n, ev_recording;
void *host_event_new(void)
{
    Ev *e = (Ev *)calloc(1, sizeof *e);
    if (!e) return NULL;
    if (ev_recording && ev_n < 64) ev_made[ev_n++] = e;
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&e->c, &a);
    pthread_mutex_init(&e->m, NULL);
    return e;
}
void host_event_set(void *p)
{
    Ev *e = (Ev *)p;
    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}
void host_event_wait(void *p, uint32_t ms)
{
    Ev *e = (Ev *)p;
    ATOM_XCHG(&e->asked, (atom_t)ms);
    __atomic_add_fetch(&e->waits, 1, __ATOMIC_SEQ_CST);
    if (ATOM_LOAD(&strict)) ms = 30000;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000; t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&e->m);
    while (!e->set && pthread_cond_timedwait(&e->c, &e->m, &t) == 0) { }
    if (!e->set) __atomic_add_fetch(&e->timeouts, 1, __ATOMIC_SEQ_CST);
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}

/* ------------------------------------------------------- the CPUs */
#define NCPU 4
static pthread_t cpu_th[NCPU];
static volatile atom_t cpu_stop[NCPU], cpu_runs[NCPU], cpu_gone[NCPU], idle_calls, resets;
static Ev *ev_of[NCPU];
static void nap(void) { struct timespec ts = { 0, 300000 }; nanosleep(&ts, NULL); }   /* "the guest runs" */
static void idle_cb(void) { __atomic_add_fetch(&idle_calls, 1, __ATOMIC_SEQ_CST); }
static void *cpu0_main(void *u)
{
    (void)u;
    LOCK();
    while (!g_quit) {
        ctl_cpu0_point(idle_cb);
        if (g_quit) break;
        if (ATOM_XCHG(&g_reset, 0)) { vm_crash_clear(); __atomic_add_fetch(&resets, 1, __ATOMIC_SEQ_CST); }
        __atomic_add_fetch(&cpu_runs[0], 1, __ATOMIC_SEQ_CST);
        UNLOCK();
        nap();
        LOCK();
    }
    UNLOCK();
    ATOM_XCHG(&cpu_gone[0], 1);
    return NULL;
}
static void *ap_main(void *u)
{
    int i = (int)(intptr_t)u;
    while (!cpu_stop[i] && !g_quit) {
        ctl_ap_point(i, &cpu_stop[i]);
        if (cpu_stop[i] || g_quit) break;
        __atomic_add_fetch(&cpu_runs[i], 1, __ATOMIC_SEQ_CST);
        nap();
    }
    ATOM_XCHG(&cpu_gone[i], 1);
    return NULL;
}

static uint64_t now_ms(void) { return host_ns() / 1000000ull; }
/* poll for cond up to ms; 1 = it came true */
#define WAIT_FOR(cond, ms) ({ uint64_t t0_ = now_ms(); int ok_ = 0; \
    while (!(ok_ = (cond)) && now_ms() - t0_ < (ms)) host_sleep_ms(1); ok_; })
static int all_parked(void) { return ctl_all_parked(); }
static atom_t runs_at[NCPU];
static void runs_mark(void) { for (int i = 0; i < NCPU; i++) runs_at[i] = ATOM_LOAD(&cpu_runs[i]); }
static int all_ran(void)   /* every CPU (still there) went into "the guest" since runs_mark() */
{
    for (int i = 0; i < NCPU; i++) if (!ATOM_LOAD(&cpu_gone[i]) && ATOM_LOAD(&cpu_runs[i]) == runs_at[i]) return 0;
    return 1;
}
static int gone3(void) { return ATOM_LOAD(&cpu_gone[0]) && ATOM_LOAD(&cpu_gone[1]) && ATOM_LOAD(&cpu_gone[3]); }
static atom_t waits(int i) { return ATOM_LOAD(&ev_of[i]->waits); }
static atom_t timeouts_total(void) { atom_t n = 0; for (int i = 0; i < NCPU; i++) n += ATOM_LOAD(&ev_of[i]->timeouts); return n; }

/* ------------------------------------------------- the control port */
static CtlConn conn;
static const char *feed(const void *p, size_t n)
{
    LOCK();   /* stub_out is shared with nothing else, but replies come from this thread only */
    stub_out_n = 0;
    if (stub_out) stub_out[0] = 0;
    UNLOCK();
    ctl_feed(&conn, (const uint8_t *)p, n);
    return stub_out ? (const char *)stub_out : "";
}
static const char *cmd(const char *line)
{
    char b[CTL_LINE_MAX + 8];
    snprintf(b, sizeof b, "%s\n", line);
    return feed(b, strlen(b));
}
static const char *pkt(const char *body)
{
    char b[256];
    unsigned sum = 0;
    for (const char *q = body; *q; q++) sum += (uint8_t)*q;
    snprintf(b, sizeof b, "$%s#%02x", body, sum & 255);
    return feed(b, strlen(b));
}
static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

#define T_MS 5000   /* deadline of each step in strict mode (a missed wake waits 30 s) */

static void pause_all(const char *what)
{
    const char *r = cmd("pause");
    CHECK(starts(r, "OK paused") && all_parked(), "%s: pause: %s", what, r);
}
static void resume_all(const char *what)
{
    runs_mark();
    const char *r = cmd("resume");
    CHECK(starts(r, "OK resum"), "%s: resume: %s", what, r);
    CHECK(WAIT_FOR(all_ran(), T_MS), "%s: every CPU runs again after resume", what);
}

int main(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    stub_machine(0);
    stub_cpu0_answers = 0;   /* ctl_plat_kick(): nothing; the CPU threads below do the work */
    g_ncpu = NCPU;
    ev_recording = 1;
    ctl_start();             /* -control off: only the parked CPUs' events */
    ev_recording = 0;
    CHECK(ev_n == 64, "ctl_start() made an event for each CPU (%d)", ev_n);
    for (int i = 0; i < NCPU; i++) ev_of[i] = ev_made[i];
    char err[200];
    if (!ctl_parse_opt("5999,token=parkwait0123456789", err, sizeof err)) { fprintf(stderr, "%s\n", err); return 1; }
    ctl_cfg.on = 0;
    ctl_conn_init(&conn, stub_send, 0);
    CHECK(starts(cmd(ctl_cfg.token), "OK vslop control"), "login");
        ATOM_XCHG(&strict, 1);
    LOCK(); ctl_paused = 1; UNLOCK();
    for (int i = 0; i < NCPU; i++)
        if (pthread_create(&cpu_th[i], NULL, i ? ap_main : cpu0_main, (void *)(intptr_t)i)) { fprintf(stderr, "no thread\n"); return 1; }
    CHECK(WAIT_FOR(all_parked(), T_MS), "every CPU parks at start");
    CHECK(WAIT_FOR(waits(0) && waits(1) && waits(2) && waits(3), T_MS), "each CPU waits on its own event");
    resume_all("start");

    /* strict: many pause/resume rounds, no wake lost */
    for (int k = 0; k < 200 && !fails; k++) {
        pause_all("round");
        resume_all("round");
    }
    CHECK(!timeouts_total(), "strict: no wait timed out (%ld)", (long)timeouts_total());

    /* a request CPU 0 must run, while paused */
    pause_all("regs");
    uint64_t t0 = now_ms();
    const char *r = cmd("regs");
    CHECK(starts(r, "DATA ") && strstr(r, "rip 0000000000001234") && now_ms() - t0 < 1000, "regs while paused: %s (%llu ms)", r,
          (unsigned long long)(now_ms() - t0));
    r = cmd("stat");
    CHECK(starts(r, "DATA ") && strstr(r, "paused 1, 4 CPUs"), "stat while paused: %s", r);
    /* a snapshot: every parked CPU reads its state on its own thread */
    t0 = now_ms();
    r = cmd("snapshot save parkwait.snap");
    CHECK(!strstr(r, "did not give its state") && now_ms() - t0 < 1000, "snapshot save: the CPUs answered: %s", r);
    CHECK(all_parked(), "still parked after the snapshot");
    resume_all("snapshot");

    /* the debugger: attach while paused (parked CPUs save their registers),
     * continue, interrupt, detach */
    pause_all("gdb");
    r = cmd("gdb");
    CHECK(strstr(r, "OK gdb: 4 CPUs stopped") && gdb.cpu[0].valid && gdb.cpu[3].valid, "gdb attach while paused: %s", r);
    runs_mark();
    pkt("c");
    CHECK(WAIT_FOR(all_ran(), T_MS), "gdb continue: every CPU runs");
    feed("\x03", 1);
    CHECK(WAIT_FOR(all_parked(), T_MS), "gdb interrupt: every CPU parks");
    feed("+", 1);   /* the server thread's gdb_poll(): the stop goes to gdb */
    CHECK(strstr(stub_out ? (const char *)stub_out : "", "$T02"), "gdb interrupt: stop reply");
    runs_mark();
    pkt("D");
    CHECK(!gdb_hold && WAIT_FOR(all_ran(), T_MS), "gdb detach: every CPU runs");
    ctl_conn_init(&conn, stub_send, 0);
    CHECK(starts(cmd(ctl_cfg.token), "OK vslop control"), "login again");

    /* a held disk write (disk_guard.c): resume retries it on CPU 0, which
     * then lets the others go */
    {
        static Disk d;
        d.path = (char *)"parkwait.img";
        LOCK();
        int held = disk_guard_failed(&d, HOST_IO_FULL, 1);
        UNLOCK();
        CHECK(held && disk_hold, "disk write held");
        CHECK(WAIT_FOR(all_parked(), T_MS), "held disk write: every CPU parks");
        runs_mark();
        r = cmd("resume");
        CHECK(starts(r, "OK resuming: retrying"), "resume of a held write: %s", r);
        CHECK(WAIT_FOR(all_ran(), T_MS) && !disk_hold, "held disk write retried: every CPU runs");
    }

    /* crashed: only a reset lets CPU 0 out */
    vm_crash_set("parkwait: a test crash");
    CHECK(WAIT_FOR(all_parked(), T_MS), "crashed: every CPU parks");
    atom_t rs = ATOM_LOAD(&resets);
    r = cmd("reset");
    CHECK(starts(r, "OK reset (was crashed)") && WAIT_FOR(ATOM_LOAD(&resets) != rs, T_MS), "reset while crashed: CPU 0 resets: %s", r);
    runs_mark();
    ctl_park_wake();   /* the platform's machine_reset() makes new APs; here the old ones look again */
    CHECK(WAIT_FOR(all_ran(), T_MS), "after the reset: every CPU runs");
    CHECK(!timeouts_total(), "strict: no wait timed out (%ld)", (long)timeouts_total());

    /* not strict: parked CPUs look a few times a second, not every 2 ms */
    ATOM_XCHG(&strict, 0);
    pause_all("rate");
    host_sleep_ms(150);   /* each CPU sits in its wait */
    atom_t w0[NCPU], ic = ATOM_LOAD(&idle_calls);
    for (int i = 0; i < NCPU; i++) w0[i] = waits(i);
    host_sleep_ms(1000);
    ic = ATOM_LOAD(&idle_calls) - ic;
    CHECK(ic >= 5 && ic <= 40, "CPU 0's housekeeping while paused: %ld calls in 1 s (every 50 ms)", (long)ic);
    CHECK(ATOM_LOAD(&ev_of[0]->asked) == 50, "CPU 0 with housekeeping waits 50 ms at a time (%ld)", (long)ev_of[0]->asked);
    for (int i = 1; i < NCPU; i++) {
        atom_t n = waits(i) - w0[i];
        CHECK(n >= 3 && n <= 20, "CPU %d looks %ld times in 1 s while paused (every %d ms)", i, (long)n, CTL_PARK_WAIT_MS);
        CHECK(ATOM_LOAD(&ev_of[i]->asked) == CTL_PARK_WAIT_MS, "CPU %d waits %d ms at a time (%ld)", i, CTL_PARK_WAIT_MS,
              (long)ev_of[i]->asked);
    }
    /* the safety net: a change made with no wake still gets through */
    runs_mark();
    LOCK(); ctl_paused = 0; UNLOCK();
    CHECK(WAIT_FOR(all_ran(), 2000), "resume with no wake: every CPU runs within the wait's limit");

    /* a CPU taken down while parked (the platforms' ap_stop()), then quit */
    ATOM_XCHG(&strict, 1);
    pause_all("stop");
    ATOM_XCHG(&cpu_stop[2], 1);
    ctl_park_wake();
    CHECK(WAIT_FOR(ATOM_LOAD(&cpu_gone[2]), T_MS), "a parked CPU taken down leaves");
    pthread_join(cpu_th[2], NULL);
    r = cmd("poweroff");
    CHECK(starts(r, "OK poweroff") && WAIT_FOR(gone3(), T_MS), "poweroff while paused: every CPU ends");
    if (gone3())
        for (int i = 0; i < NCPU; i++) if (i != 2) pthread_join(cpu_th[i], NULL);
    printf("%d checks, %d failed\n", checks, fails);
    if (fails) _exit(1);   /* threads may still wait */
    return 0;
}
