/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_cpuhp.c - see dev_cpuhp.h. */
#include "dev/dev_cpuhp.h"
#include "core/bus.h"
#include "core/engine.h"
#include "core/log.h"
#include "dev/dev_pm.h"

#define HP_MAX 64
#define HP_AGAIN_NS 2000000000ull   /* an event nobody took: raised again (a guest still booting clears it) */

typedef struct {
    uint8_t target;   /* it is to be there */
    uint8_t asked;    /* its removal was asked for and not yet done: it may be ejected, whatever target says now */
    uint8_t eject;    /* the guest ejected it: gone for the guest, taken down at the next poll */
    uint8_t ev;       /* CPUHP_ADDED, CPUHP_REMOVE: not yet acknowledged */
    uint8_t ost;      /* _OST's last status */
} HpCpu;

int g_cpu_max;
const CpuhpOps *cpuhp_ops;
static volatile atom_t hp_on[HP_MAX];
static struct {
    HpCpu c[HP_MAX];
    int want;
    int work;            /* something for cpuhp_poll() */
    uint64_t again;      /* when an event is raised again; 0 none waits */
    char fail[200];
} hp;
static struct { int have; uint8_t on[HP_MAX]; } hp_load;

int cpu_max_option(const char *v)
{
    int n = 0;
    if (!*v || strlen(v) > 2) return 0;
    for (; *v; v++) {
        if (*v < '0' || *v > '9') return 0;
        n = n * 10 + (*v - '0');
    }
    if (n < 1 || n > HP_MAX) return 0;
    g_cpu_max = n;
    return 1;
}

void cpuhp_options_done(void)
{
    if (!cpuhp_on()) return;
    const char *no = engine_cpu_count_why();
    if (no) {   /* the machine then is the one it is without the option */
        vlog(LOG_NOTE, "-max-cpus %d ignored: %s", g_cpu_max, no);
        g_cpu_max = 0;
        return;
    }
    if (g_cpu_max < g_ncpu) die("-max-cpus %d: fewer than the machine starts with (-smp %d)", g_cpu_max, g_ncpu);
    hp.want = g_ncpu;
    g_ncpu = g_cpu_max;
}

int cpu_on(int cpu)
{
    if (cpu < 0 || cpu >= g_ncpu || cpu >= HP_MAX) return 0;
    return !cpuhp_on() || cpu == 0 || ATOM_LOAD(&hp_on[cpu]) != 0;
}
int cpu_on_count(void)
{
    int n = 0;
    for (int i = 0; i < g_ncpu; i++) n += cpu_on(i);
    return n;
}
int cpu_on_gapless(void)
{
    int n = cpu_on_count();
    for (int i = 0; i < n; i++) if (!cpu_on(i)) return 0;
    return 1;
}
int cpu_wanted(void) { return cpuhp_on() ? hp.want : g_ncpu; }
int cpu_topo_cores(void) { return cpuhp_on() ? 1 : g_ncpu; }

/* The event line, and when to try again. Lock held, CPU 0's thread. */
static void hp_raise(void)
{
    hp.again = 0;
    for (int i = 1; i < g_ncpu; i++)
        if (hp.c[i].ev) { pm_gpe_raise(CPUHP_GPE); hp.again = host_ns() + HP_AGAIN_NS; return; }
}

void cpuhp_want(int n)
{
    if (!cpuhp_on() || n < 1 || n > g_ncpu) return;
    int have = 0;
    hp.want = n;
    hp.fail[0] = 0;
    /* the CPUs that are there keep their places, lowest first; then absent ones, lowest first */
    for (int i = 0; i < g_ncpu; i++) { hp.c[i].target = cpu_on(i) && have < n; have += hp.c[i].target; }
    for (int i = 0; i < g_ncpu && have < n; i++) if (!cpu_on(i)) { hp.c[i].target = 1; have++; }
    for (int i = 1; i < g_ncpu; i++) {
        HpCpu *c = &hp.c[i];
        if (!cpu_on(i) || c->eject) continue;
        if (!c->target) { c->asked = 1; c->ost = 0; c->ev |= CPUHP_REMOVE; }
        else if (c->ev & CPUHP_REMOVE) { c->ev &= (uint8_t)~CPUHP_REMOVE; c->asked = 0; }   /* the guest never saw the request */
    }
    hp.work = 1;
}

void cpuhp_info(CpuhpInfo *o)
{
    memset(o, 0, sizeof *o);
    o->on = cpu_on_count(); o->want = cpu_wanted(); o->max = g_ncpu; o->heard = 1;
    if (!cpuhp_on()) return;
    for (int i = 1; i < g_ncpu; i++) {
        const HpCpu *c = &hp.c[i];
        o->adding += c->target && !cpu_on(i);
        if (c->ev) o->heard = 0;
        if (!cpu_on(i) || c->target) continue;
        o->removing++;
        o->refused += c->ost >= 0x80 && c->ost != 0x84;   /* ACPI 6.5 table 6.66: 84h is "ejection in progress" */
    }
    snprintf(o->fail, sizeof o->fail, "%s", hp.fail);
}

void cpuhp_poll(void)
{
    if (!cpuhp_on()) return;
    if (hp.again && host_ns() >= hp.again) hp_raise();
    if (!hp.work || !cpuhp_ops || (cpuhp_ops->held && cpuhp_ops->held())) return;
    hp.work = 0;
    for (int i = 1; i < g_ncpu; i++) {
        HpCpu *c = &hp.c[i];
        if (cpu_on(i) && c->eject) {
            cpuhp_ops->remove(i);
            ATOM_XCHG(&hp_on[i], 0);
            c->eject = c->asked = c->ev = 0;
            log_debug("cpuhp", "cpuhp: CPU %d taken off", i);
        }
        if (cpu_on(i) || !c->target) continue;
        if (cpuhp_ops->add(i, hp.fail, sizeof hp.fail)) {
            ATOM_XCHG(&hp_on[i], 1);
            c->ev = CPUHP_ADDED; c->ost = 0;
            log_debug("cpuhp", "cpuhp: CPU %d added", i);
        } else {
            c->target = 0;
            hp.want = hp.want > 1 ? hp.want - 1 : 1;
            vlog(LOG_WARN, "CPU %d could not be added: %s", i, hp.fail);
        }
    }
    hp_raise();
}

/* ---------------------------------------------------------- the ports */
static uint32_t hp_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx;
    uint32_t v = 0;
    for (int k = 0; k < sz; k++) {
        int i = port + k - (int)CPUHP_IO;
        uint8_t b = 0;
        if (i >= 0 && i < HP_MAX && i < g_ncpu)
            b = (uint8_t)((cpu_on(i) && !hp.c[i].eject ? CPUHP_ON : 0) | hp.c[i].ev);
        v |= (uint32_t)b << (8 * k);
    }
    return v;
}
static void hp_write(int i, uint8_t v)
{
    HpCpu *c = &hp.c[i];
    c->ev &= (uint8_t)~(v & (CPUHP_ADDED | CPUHP_REMOVE));
    if (!(v & CPUHP_EJECT)) return;
    if (i == 0 || !cpu_on(i) || c->eject || !c->asked) {
        log_limit(5, LOG_NOTE, "the guest tried to eject CPU %d, which it was not asked for: ignored", i);
        return;
    }
    c->eject = 1;
    hp.work = 1;
    kick();   /* CPU 0 takes it down */
}
static void hp_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    for (int k = 0; k < sz; k++) {
        int o = port + k - (int)CPUHP_IO, i = o & (HP_MAX - 1);
        uint8_t b = (uint8_t)(v >> (8 * k));
        if (o < 0 || o >= 2 * HP_MAX || i >= g_ncpu) continue;
        if (o < HP_MAX) hp_write(i, b);
        else hp.c[i].ost = b;
    }
}

void cpuhp_register(void)
{
    if (cpuhp_on()) bus_add_port(CPUHP_IO, CPUHP_IO + CPUHP_IO_LEN - 1, hp_in, hp_out, NULL);
}
/* machine_reset(), no CPU there: the count that was asked for */
void cpuhp_reset(void)
{
    if (!cpuhp_on()) return;
    memset(hp.c, 0, sizeof hp.c);
    for (int i = 0; i < HP_MAX; i++) {
        hp.c[i].target = i < hp.want;
        ATOM_XCHG(&hp_on[i], i < hp.want);
    }
    hp.work = 0;
    hp.again = 0;
    hp.fail[0] = 0;
}

/* ----------------------------------------------------------- snapshots
 * CPH0: version 1, the most CPUs, the count asked for, then for each CPU
 * its flags (HPS_*) and the last _OST status. */
enum { HPS_ON = 1, HPS_TARGET = 2, HPS_ASKED = 4, HPS_EJECT = 8, HPS_EV_ADDED = 16, HPS_EV_REMOVE = 32, HPS_ALL = 63 };
void snap_save_cpuhp(SnapBuf *out)
{
    if (!cpuhp_on()) return;
    SnapBuf b = { 0 };
    snap_pu8(&b, 1); snap_pu8(&b, (uint8_t)g_ncpu); snap_pu8(&b, (uint8_t)hp.want);
    for (int i = 0; i < g_ncpu; i++) {
        const HpCpu *c = &hp.c[i];
        snap_pu8(&b, (uint8_t)((cpu_on(i) ? HPS_ON : 0) | (c->target ? HPS_TARGET : 0) | (c->asked ? HPS_ASKED : 0) | (c->eject ? HPS_EJECT : 0) |
                               (c->ev & CPUHP_ADDED ? HPS_EV_ADDED : 0) | (c->ev & CPUHP_REMOVE ? HPS_EV_REMOVE : 0)));
        snap_pu8(&b, c->ost);
    }
    snap_section(out, SNAP_T_CPUHP, &b);
}
int snap_load_cpuhp(SnapRd *r, int apply)
{
    uint8_t ver, max, want, f[HP_MAX], ost[HP_MAX];
    if (!snap_gu8(r, &ver) || !snap_gu8(r, &max) || !snap_gu8(r, &want)) return 0;
    if (ver != 1) return snap_fail("the snapshot's CPU hot-plug state is from a newer vslop");
    if (max < 1 || max > HP_MAX || want < 1 || want > max) return 0;
    if (!cpuhp_on() || max != g_ncpu)
        return snap_fail("the snapshot's machine can have up to %d CPUs (-max-cpus %d; vm.cfg \"max-cpus\"), this one %s", max, max,
                         cpuhp_on() ? "another number" : "has a fixed count");
    for (int i = 0; i < max; i++) {
        if (!snap_gu8(r, &f[i]) || !snap_gu8(r, &ost[i]) || (f[i] & ~HPS_ALL)) return 0;
        if ((f[i] & HPS_EJECT) && (f[i] & (HPS_ON | HPS_ASKED)) != (HPS_ON | HPS_ASKED)) return 0;
        if ((f[i] & HPS_ASKED) && !(f[i] & HPS_ON)) return 0;
    }
    if (!(f[0] & HPS_ON) || (f[0] & (HPS_ASKED | HPS_EJECT))) return 0;
    memset(&hp_load, 0, sizeof hp_load);
    hp_load.have = 1;
    for (int i = 0; i < max; i++) hp_load.on[i] = f[i] & HPS_ON;
    if (!apply) return 1;
    hp.want = want;
    hp.fail[0] = 0;
    for (int i = 0; i < max; i++)
        hp.c[i] = (HpCpu){ .target = (f[i] & HPS_TARGET) != 0, .asked = (f[i] & HPS_ASKED) != 0, .eject = (f[i] & HPS_EJECT) != 0, .ost = ost[i],
                           .ev = (uint8_t)((f[i] & HPS_EV_ADDED ? CPUHP_ADDED : 0) | (f[i] & HPS_EV_REMOVE ? CPUHP_REMOVE : 0)) };
    hp.work = 1;
    hp.again = host_ns();
    return 1;
}
const char *snap_cpuhp_needed(void)
{
    return cpuhp_on() ? "the snapshot's machine had a fixed CPU count, and this one can change it (-max-cpus): start it without to load this snapshot" : NULL;
}
void cpuhp_load_begin(void) { hp_load.have = 0; }
int cpuhp_load_has(int cpu)
{
    if (cpu < 0 || cpu >= g_ncpu || cpu >= HP_MAX) return 0;
    return !cpuhp_on() || !hp_load.have || hp_load.on[cpu];
}
int cpuhp_load_match(char *why, size_t n)
{
    if (!cpuhp_on() || !hp_load.have || !cpuhp_ops) return 1;
    for (int i = 1; i < g_ncpu; i++) {
        if (cpu_on(i) && !hp_load.on[i]) { cpuhp_ops->remove(i); ATOM_XCHG(&hp_on[i], 0); }
        if (cpu_on(i) || !hp_load.on[i]) continue;
        if (!cpuhp_ops->add(i, why, n)) return 0;
        ATOM_XCHG(&hp_on[i], 1);
    }
    return 1;
}
