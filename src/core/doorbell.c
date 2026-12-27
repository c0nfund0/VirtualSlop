/* SPDX-License-Identifier: GPL-3.0-or-later */
/* doorbell.c - see doorbell.h. */
#include "core/doorbell.h"
#include "core/base.h"
#include "core/guest_mem.h"
#include "core/exit_stats.h"

typedef struct {
    void (*fn)(void *ctx, int arg);
    void *ctx;
    int arg;
    uint64_t want;      /* where the device's register is (0: nowhere) */
    uint64_t at;        /* where the platform matches writes, while armed */
    int armed;
    uint64_t n_db, n_trap;          /* notifies as doorbells / as exits (stat, dbcount) */
    uint64_t n_db_told, n_trap_told;
} DbSlot;
/* device lock: */
static DbSlot db[DOORBELL_MAX];
static int db_n;
static int db_vm;       /* the platform's VM exists */
static int db_held;     /* doorbell_hold() depth */
static int db_kick;     /* doorbell_after_load() asked */
static int db_told_armed = -1, db_told_refused = -1;   /* the counts last logged */
static int db_refused;  /* slots placed, the VM there, the platform refused them */
static uint64_t db_stat_at;   /* host_ns() of the next dbcount line */
static uint64_t db_runs[2];   /* the thread's rounds: [0] found while it looked (the spin), [1] after it slept */
static const char *db_what = "on";  /* what the platform has (doorbell_platform_note()) */
/* set once at start-up, before any thread uses it */
static const DoorbellPlat *db_plat;
/* written by the platform's thread without the lock: signalled, not yet run */
static volatile atom_t db_sig[DOORBELL_MAX];

void doorbell_platform(const DoorbellPlat *p) { db_plat = p; }
int doorbell_count(void) { return db_n; }

int doorbell_add(void (*fn)(void *ctx, int arg), void *ctx, int arg)
{
    if (!db_plat || !fn || db_n >= DOORBELL_MAX) return -1;
    if (!db_plat->create(db_n)) return -1;
    DbSlot s = { fn, ctx, arg, 0, 0, 0, 0, 0, 0, 0 };
    db[db_n] = s;
    return db_n++;
}

static void db_disarm(int i)
{
    if (!db[i].armed) return;
    db_plat->disarm(i, db[i].at);
    db[i].armed = 0;
    db[i].at = 0;
}
/* Every placed slot not armed yet: arm it if it can be. Not over guest
 * RAM: WHP would unmap that page for the guest (the guest chose the BAR,
 * and only it would suffer, but the exits for its RAM page are not worth
 * having); two slots at one address: the platform refuses the second, which
 * then stays on the ordinary path, and is tried again at the next move. */
static void db_arm_all(void)
{
    if (!db_vm) return;
    db_refused = 0;
    for (int i = 0; i < db_n; i++) {
        DbSlot *s = &db[i];
        if (s->armed || !s->want || gpa_ptr(s->want, 4)) continue;
        if (db_plat->arm(i, s->want)) { s->armed = 1; s->at = s->want; }
        else db_refused++;
    }
}

void doorbell_move(int slot, uint64_t gpa)
{
    if (!db_plat || slot < 0 || slot >= db_n || db[slot].want == gpa) return;
    db_disarm(slot);
    db[slot].want = gpa;
    db_arm_all();
}

void doorbell_vm_ready(void)
{
    if (!db_plat) return;
    db_vm = 1;
    db_arm_all();
}
void doorbell_vm_gone(void)
{
    if (!db_plat) return;
    for (int i = 0; i < db_n; i++) db_disarm(i);
    db_vm = 0;
}

static void db_fire(int i)
{
    uint64_t x0 = xs_start();
    db[i].fn(db[i].ctx, db[i].arg);
    xs_add(XS_DOORBELL, x0);
}
/* Lock held: every slot signalled so far. */
static void db_run_signalled(void)
{
    for (int i = 0; i < db_n; i++)
        if (ATOM_LOAD(&db_sig[i]) && ATOM_XCHG(&db_sig[i], 0)) { db[i].n_db++; db_fire(i); }
}

void doorbell_signal(int slot)
{
    if (slot >= 0 && slot < DOORBELL_MAX) ATOM_XCHG(&db_sig[slot], 1);
}
void doorbell_run(int slept)
{
    LOCK();
    db_runs[slept ? 1 : 0]++;
    if (!db_held) db_run_signalled();
    UNLOCK();
}

void doorbell_hold(int on)
{
    if (!db_plat) return;
    LOCK();
    if (on) {
        /* the events the thread has not taken yet, then all that is signalled */
        for (int i = 0; i < db_n; i++)
            if (db[i].armed && db_plat->pending(i)) doorbell_signal(i);
        db_run_signalled();
        db_held++;
    } else if (db_held) {
        db_held--;
    }
    const DoorbellPlat *p = !on && !db_held ? db_plat : NULL;
    UNLOCK();
    if (p) p->wake();   /* what was signalled meanwhile */
}

void doorbell_shutdown(void)
{
    LOCK();
    if (db_plat) {
        for (int i = 0; i < db_n; i++) {
            int was = db[i].armed;
            db_disarm(i);
            ATOM_XCHG(&db_sig[i], 0);
            if (was) db_fire(i);
        }
        db_vm = 0;
        db_plat = NULL;
    }
    UNLOCK();
}

void doorbell_after_load(void)
{
    if (!db_plat) return;
    LOCK();
    db_kick = 1;
    UNLOCK();
}
static int db_dbg(void)
{
    static int s1, o1, s2, o2;
    return debug_on("doorbells", &s1, &o1) | debug_on("dbcount", &s2, &o2);
}
static int db_stat_on(void)
{
    static int seen, on;
    return debug_on("dbcount", &seen, &on);
}
/* Lock held: how many are armed, when that changed; a refusal's code was
 * a note from the platform already. */
static void db_log_armed(void)
{
    int armed = 0;
    for (int i = 0; i < db_n; i++) armed += db[i].armed;
    if (armed == db_told_armed && db_refused == db_told_refused) return;
    db_told_armed = armed; db_told_refused = db_refused;
    if (db_refused) vlog(LOG_NOTE, "doorbells: %d of %d armed, %d refused by the hypervisor: those notifies exit to vslop",
                         armed, db_n, db_refused);
    else if (db_dbg()) vlog(LOG_DEBUG, "doorbells: %d of %d armed%s", armed, db_n,
                            db_vm ? "" : " (no VM yet)");
}
/* Lock held: every 5 s, each slot's notifies since the last line. */
static void db_log_counts(void)
{
    uint64_t now = host_ns();
    if (now < db_stat_at) return;
    db_stat_at = now + 5000000000ull;
    for (int i = 0; i < db_n; i++) {
        DbSlot *s = &db[i];
        uint64_t d = s->n_db - s->n_db_told, t = s->n_trap - s->n_trap_told;
        if (!d && !t) continue;
        s->n_db_told = s->n_db; s->n_trap_told = s->n_trap;
        vlog(LOG_DEBUG, "dbcount: slot %d (arg %d) %s 0x%llX: %llu notifies as doorbells, %llu exited to vslop (total %llu / %llu)",
             i, s->arg, s->armed ? "armed at" : "not armed, register at", (unsigned long long)s->want,
             (unsigned long long)d, (unsigned long long)t, (unsigned long long)s->n_db, (unsigned long long)s->n_trap);
    }
}
void doorbell_poll(void)
{
    if (db_plat) db_log_armed();
    if (db_stat_on()) db_log_counts();
    if (!db_kick) return;
    db_kick = 0;
    for (int i = 0; i < db_n; i++)
        if (db[i].armed) db_fire(i);
}

void doorbell_trapped(int slot)
{
    if (slot >= 0 && slot < db_n) db[slot].n_trap++;
}

void doorbell_counts(int slot, uint64_t *dbn, uint64_t *trap)
{
    int ok = slot >= 0 && slot < db_n;
    *dbn = ok ? db[slot].n_db : 0;
    *trap = ok ? db[slot].n_trap : 0;
}

void doorbell_platform_note(const char *what)
{
    if (what) db_what = what;
    if (db_dbg()) vlog(LOG_DEBUG, "doorbells: %s; %d slots (virtio queue notifies)%s", what, db_n,
                       db_n ? "" : ": none asked for, every notify exits to vslop (VSLOP_DEBUG=doorbells makes them)");
}

uint64_t doorbell_spin_ns(void)
{
    static int seen, on;
    return debug_on("dbnospin", &seen, &on) ? 0 : DOORBELL_SPIN_NS;
}

/* Lock held: the control port's `stat` lines (dev_virtio.c counts the
 * exits, db_run_signalled() the doorbells). */
void doorbell_stat(char *b, size_t n)
{
    size_t k = 0;
    int armed = 0;
    uint64_t d = 0, t = 0;
    if (!n) return;
    b[0] = 0;
    for (int i = 0; i < db_n; i++) { armed += db[i].armed; d += db[i].n_db; t += db[i].n_trap; }
    k += (size_t)snprintf(b, n, "doorbells: %s; %d of %d armed%s; queue notifies %llu as doorbells, %llu exited to vslop;"
                          " thread rounds %llu while looking, %llu after sleeping\n",
                          db_plat ? db_what : "off", armed, db_n, db_refused ? " (some refused: see the log)" : "",
                          (unsigned long long)d, (unsigned long long)t,
                          (unsigned long long)db_runs[0], (unsigned long long)db_runs[1]);
    for (int i = 0; i < db_n && k < n; i++) {
        const DbSlot *s = &db[i];
        if (!s->want && !s->n_db && !s->n_trap) continue;   /* never placed */
        k += (size_t)snprintf(b + k, n - k, "doorbell %d (queue %d) %s 0x%llX: %llu as doorbells, %llu exited\n",
                              i, s->arg, s->armed ? "armed at" : "NOT armed, register at", (unsigned long long)s->want,
                              (unsigned long long)s->n_db, (unsigned long long)s->n_trap);
    }
}
