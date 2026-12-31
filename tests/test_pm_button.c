/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_pm_button.c - the power button's timers (src/dev/dev_pm.c) with no
 * machine: SEC-016, a press or a switch-off happens once.
 *
 * dev_pm.c is included and its few outside calls are stubbed here. kick()
 * counts the presses (pm_power_button() calls it once each). The stub
 * clock is read by the watcher between its look at a deadline and its
 * claim, so a hook in it puts the other thread's call exactly there:
 *  - pm_press_now() at the moment the watcher finds the press due: one press;
 *  - a new pm_shutdown() then: the machine is not switched off by the old
 *    deadline;
 *  - a press now with a later one still armed: the later one is dropped.
 * Last, threads: pm_press_now() from two threads against the watcher,
 * many rounds, one press each (tests/test_pm_button.sh runs it under TSan).
 */
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <time.h>
#include "dev/dev_pm.c"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- what dev_pm.c calls */
volatile atom_t g_quit;
static uint64_t t_now;             /* the stub clock, atomic */
static atom_t t_presses;
static void (*t_hook)(void);       /* run once at the next host_ns() of the watcher */
static __thread int t_watcher;
static pthread_t t_thread;
static void (*t_fn)(void *);

void kick(void) { __atomic_add_fetch(&t_presses, 1, __ATOMIC_SEQ_CST); }
uint64_t host_ns(void)
{
    if (t_watcher && t_hook) { void (*h)(void) = t_hook; t_hook = NULL; t_watcher = 0; h(); t_watcher = 1; }
    return __atomic_load_n(&t_now, __ATOMIC_SEQ_CST);
}
void host_sleep_ms(uint32_t ms) { (void)ms; sched_yield(); }
static void *t_main(void *arg) { t_watcher = 1; t_fn(arg); return NULL; }
int host_thread(void (*fn)(void *), void *arg)
{
    t_fn = fn;
    return pthread_create(&t_thread, NULL, t_main, arg) == 0;
}
void pic_set_irq(int irq, int level) { (void)irq; (void)level; }
int bus_add_port(uint16_t lo, uint16_t hi, uint32_t (*in)(void *, uint16_t, int), void (*out)(void *, uint16_t, int, uint32_t), void *ctx)
{ (void)lo; (void)hi; (void)in; (void)out; (void)ctx; return 0; }
void bus_move_port(int h, uint16_t lo, uint16_t hi) { (void)h; (void)lo; (void)hi; }
int bus_quick_add(int h, int write) { (void)h; (void)write; return 0; }
void bus_quick_set(int slot, uint16_t port) { (void)slot; (void)port; }
uint16_t bus_quick_port(int slot) { (void)slot; return 0; }
PciFn *pci_fn_new(uint8_t dev, uint8_t fn, uint16_t ven, uint16_t id, uint32_t cls, uint8_t hdr)
{ (void)dev; (void)fn; (void)ven; (void)id; (void)cls; (void)hdr; return NULL; }

/* ---- */
static void now_set(uint64_t s) { __atomic_store_n(&t_now, s * 1000000000ull, __ATOMIC_SEQ_CST); }
static int presses(void) { return (int)ATOM_LOAD(&t_presses); }
static void begin(void) { now_set(100); ATOM_XCHG(&t_presses, 0); ATOM_XCHG(&g_quit, 0); ATOM_XCHG(&g_poweroff, 0); }
/* let the watcher go round a few times, then end it */
static void settle(void) { struct timespec t = { 0, 20000000 }; nanosleep(&t, NULL); }
static void finish(void)
{
    ATOM_XCHG(&g_quit, 1);
    pthread_join(t_thread, NULL);
    pm_press_now();   /* nothing may be left armed for the next case */
}

static void hook_press(void) { now_set(106); pm_press_now(); }
static void hook_extend(void) { now_set(111); pm_shutdown_later(60, 0); }

static atom_t go;
static void *presser(void *arg)
{
    (void)arg;
    while (!ATOM_LOAD(&go)) sched_yield();
    pm_press_now();
    return NULL;
}

int main(void)
{
    /* the watcher has read the press deadline; the other thread presses
     * right then, and the clock passes the deadline */
    begin();
    t_hook = hook_press;
    CHECK(pm_shutdown_later(0, 5) == 1, "the watcher starts");
    settle(); finish();
    CHECK(presses() == 1, "pm_press_now() as the watcher finds the press due: %d presses, not 1", presses());

    /* the same for the switch-off: a later pm_shutdown() moves it */
    begin();
    t_hook = hook_extend;
    CHECK(pm_shutdown_later(10, 0) == 1, "the watcher starts");
    settle();
    CHECK(!ATOM_LOAD(&g_poweroff), "a deadline just moved does not switch the machine off");
    now_set(172);
    settle();
    CHECK(ATOM_LOAD(&g_poweroff) == 1, "the new deadline does");
    finish();

    /* pressed now with a press armed: the armed one is not wanted any more */
    begin();
    CHECK(pm_shutdown_later(60, 5) == 1 && presses() == 0, "armed, not pressed yet");
    CHECK(pm_shutdown(60) == 1 && presses() == 1, "pressed now");
    now_set(110);
    settle();
    CHECK(presses() == 1, "the earlier, armed press is dropped: %d presses", presses());
    finish();

    /* threads: one press a round, whoever gets it */
    int bad = 0;
    for (int i = 0; i < 300; i++) {
        pthread_t a, b;
        begin();
        ATOM_XCHG(&go, 0);
        if (pthread_create(&a, NULL, presser, NULL) || pthread_create(&b, NULL, presser, NULL)) { CHECK(0, "threads"); break; }
        pm_shutdown_later(0, 1);
        ATOM_XCHG(&go, 1);
        now_set(102);
        pthread_join(a, NULL); pthread_join(b, NULL);
        for (int k = 0; k < 100000 && !presses(); k++) sched_yield();
        finish();
        if (presses() != 1) bad++;
    }
    CHECK(!bad, "%d of 300 rounds with other than one press", bad);

    if (fails) { printf("%d of %d checks FAILED\n", fails, checks); return 1; }
    printf("%d checks\n", checks);
    return 0;
}
