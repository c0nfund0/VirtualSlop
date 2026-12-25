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
} DbSlot;
/* device lock: */
static DbSlot db[DOORBELL_MAX];
static int db_n;
static int db_vm;       /* the platform's VM exists */
static int db_held;     /* doorbell_hold() depth */
static int db_kick;     /* doorbell_after_load() asked */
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
    DbSlot s = { fn, ctx, arg, 0, 0, 0 };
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
    for (int i = 0; i < db_n; i++) {
        DbSlot *s = &db[i];
        if (s->armed || !s->want || gpa_ptr(s->want, 4)) continue;
        if (db_plat->arm(i, s->want)) { s->armed = 1; s->at = s->want; }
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
        if (ATOM_LOAD(&db_sig[i]) && ATOM_XCHG(&db_sig[i], 0)) db_fire(i);
}

void doorbell_signal(int slot)
{
    if (slot >= 0 && slot < DOORBELL_MAX) ATOM_XCHG(&db_sig[slot], 1);
}
void doorbell_run(void)
{
    LOCK();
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
void doorbell_poll(void)
{
    if (!db_kick) return;
    db_kick = 0;
    for (int i = 0; i < db_n; i++)
        if (db[i].armed) db_fire(i);
}
