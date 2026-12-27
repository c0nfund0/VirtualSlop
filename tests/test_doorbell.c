// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_doorbell.c - the doorbell table (src/core/doorbell.c) and the virtio
 * transport's use of it (src/dev/dev_virtio.c), on the stub platform with
 * a recording fake hypervisor (tests/test_doorbell.sh: ASan + UBSan, and a
 * TSan run of the thread part):
 *  - the virtio-input devices' queues get slots; their notify registers are
 *    armed only once the VM exists, at BAR + 1800h + 4q; a BAR move
 *    disarms the old and arms the new; memory decoding off disarms; the VM
 *    going disarms all and coming back re-arms;
 *  - a slot over guest RAM is never armed; two slots at one address: the
 *    second waits and is armed once the first moves away;
 *  - signal + run calls the function once under the lock; doorbell_hold()
 *    runs what the platform reports pending, keeps later ones back until
 *    released, then wakes the platform; after a snapshot load every armed
 *    slot runs once from machine_poll(); shutdown runs the armed ones and
 *    leaves nothing armed;
 *  - a notification through a doorbell reaches the device exactly as the
 *    register write does (the queue's handler, only while enabled);
 *  - threads: one thread signalling and running while another moves slots
 *    and holds (for TSan).
 */
#include <stdint.h>
#include <pthread.h>
/* a real, recursive device lock: the thread test needs one */
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#include "control_stub.h"
#include "core/doorbell.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake hypervisor: which slot is matched where */
static uint64_t fk_at[DOORBELL_MAX];
static int fk_created, fk_wakes, fk_arms, fk_disarms, fk_bad;
static int fk_pending[DOORBELL_MAX];
static int fk_create(int slot) { (void)slot; fk_created++; return 1; }
static int fk_arm(int slot, uint64_t gpa)
{
    for (int i = 0; i < DOORBELL_MAX; i++) if (fk_at[i] == gpa) return 0;   /* WHP/KVM refuse a second one */
    if (fk_at[slot]) fk_bad++;   /* armed twice */
    fk_at[slot] = gpa; fk_arms++;
    return 1;
}
static void fk_disarm(int slot, uint64_t gpa)
{
    if (fk_at[slot] != gpa) fk_bad++;   /* not what was armed */
    fk_at[slot] = 0; fk_disarms++;
}
static int fk_pend(int slot) { int p = fk_pending[slot]; fk_pending[slot] = 0; return p; }
static void fk_wake(void) { fk_wakes++; }
static const DoorbellPlat fk = { fk_create, fk_arm, fk_disarm, fk_pend, fk_wake };
static int armed_n(void) { int n = 0; for (int i = 0; i < DOORBELL_MAX; i++) n += fk_at[i] != 0; return n; }
static int armed_at(uint64_t a) { for (int i = 0; i < DOORBELL_MAX; i++) if (fk_at[i] == a) return 1; return 0; }

static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint64_t bar_of(int slot)
{
    uint64_t lo = cfg_rd(slot, 0x10, 4), hi = cfg_rd(slot, 0x14, 4);
    return (hi << 32) | (lo & ~0xFull);
}

/* virtio-input's PCI slots (src/dev/dev_virtio_input.c) */
#define VIN_SLOT_KBD 0x10
#define VIN_SLOT_TAB 0x11
static int fa, fb;   /* the fake slots (test_rules()) */

/* ---- a fake device for the table's own rules */
static int fired[8];
static void fake_fn(void *ctx, int arg) { (void)ctx; if (arg >= 0 && arg < 8) fired[arg]++; }

static void test_virtio(void)
{
    int n = doorbell_count();
    CHECK(n >= 4 && fk_created == n, "virtio-input's 2 x 2 queues (and the agent's) have slots (%d, created %d)", n, fk_created);
    CHECK(armed_n() == 0, "nothing armed before the VM exists");
    doorbell_vm_ready();
    uint64_t kb = bar_of(VIN_SLOT_KBD), tb = bar_of(VIN_SLOT_TAB);
    CHECK(kb && tb && kb != tb, "both devices placed (%llx %llx)", (unsigned long long)kb, (unsigned long long)tb);
    CHECK(armed_n() == n && armed_at(kb + 0x1800) && armed_at(kb + 0x1804) && armed_at(tb + 0x1800) && armed_at(tb + 0x1804),
          "each queue's notify register armed");
    /* the guest moves the keyboard's BAR */
    uint64_t nb = 0xE0000000ull;
    cfg_wr(VIN_SLOT_KBD, 0x04, 2, 0);   /* decoding off while it moves, as an OS does */
    CHECK(armed_n() == n - 2 && !armed_at(kb + 0x1800), "memory decoding off: the keyboard's disarmed");
    cfg_wr(VIN_SLOT_KBD, 0x10, 4, (uint32_t)nb);
    cfg_wr(VIN_SLOT_KBD, 0x14, 4, 0);
    cfg_wr(VIN_SLOT_KBD, 0x04, 2, 6);
    CHECK(armed_n() == n && armed_at(nb + 0x1800) && armed_at(nb + 0x1804), "armed again at the new BAR");
    /* the VM goes and comes back (machine reset, snapshot load) */
    doorbell_vm_gone();
    CHECK(armed_n() == 0 && !fk_bad, "all disarmed with the VM");
    doorbell_vm_ready();
    CHECK(armed_n() == n, "re-armed with the new VM");
}

static void test_rules(void)
{
    int a = fa = doorbell_add(fake_fn, NULL, 0), b = fb = doorbell_add(fake_fn, NULL, 1);
    CHECK(a >= 0 && b >= 0 && a != b, "two more slots");
    /* over guest RAM: never */
    doorbell_move(a, 0x10000);
    CHECK(!armed_at(0x10000), "not armed over guest RAM");
    /* two at one address: the second waits */
    doorbell_move(a, 0xD0000000ull);
    doorbell_move(b, 0xD0000000ull);
    CHECK(armed_at(0xD0000000ull) && fk_at[a] == 0xD0000000ull && !fk_at[b], "the first one there wins");
    doorbell_move(a, 0xD0001000ull);
    CHECK(fk_at[a] == 0xD0001000ull && fk_at[b] == 0xD0000000ull, "the second is armed once the first moved");
    /* signal + run */
    memset(fired, 0, sizeof fired);
    doorbell_signal(a);
    doorbell_run(1);
    doorbell_run(1);
    CHECK(fired[0] == 1 && fired[1] == 0, "signalled slot ran once (%d %d)", fired[0], fired[1]);
    /* hold: pending ones run at once, later ones wait */
    fk_pending[b] = 1;
    doorbell_hold(1);
    CHECK(fired[1] == 1, "hold ran the pending one");
    doorbell_signal(a);
    doorbell_run(1);
    CHECK(fired[0] == 1, "held: nothing runs");
    int w = fk_wakes;
    doorbell_hold(0);
    CHECK(fk_wakes == w + 1, "released: the platform woken");
    doorbell_run(1);
    CHECK(fired[0] == 2, "released: the held one ran");
    /* after a snapshot load: every armed slot once, from the poll */
    memset(fired, 0, sizeof fired);
    doorbell_after_load();
    CHECK(!fired[0] && !fired[1], "not before the poll");
    LOCK(); machine_poll(); machine_poll(); UNLOCK();
    CHECK(fired[0] == 1 && fired[1] == 1, "each armed slot once after a load (%d %d)", fired[0], fired[1]);
    /* an unplaced slot does not run after a load */
    doorbell_move(b, 0);
    memset(fired, 0, sizeof fired);
    doorbell_after_load();
    LOCK(); machine_poll(); UNLOCK();
    CHECK(fired[0] == 1 && fired[1] == 0, "a slot placed nowhere does not run");
    CHECK(!fk_bad, "the fake saw consistent arm/disarm");
}

/* virtio-input's status queue (queue 1, LED events from the driver): a
 * notification through the doorbell or through the register write is the
 * same - the device takes the buffer - and nothing happens while the queue
 * is not enabled. */
#define QN 8u
static const uint64_t DESC = 0x100000, AVAIL = 0x108000, USED = 0x10C000, BUF = 0x200000;
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static uint16_t r16(uint64_t a) { uint16_t v = 0; gpa_read(a, &v, 2); return v; }
static void test_same_path(void)
{
    uint64_t bar = bar_of(VIN_SLOT_TAB);
    int slot = -1;
    for (int i = 0; i < DOORBELL_MAX; i++) if (fk_at[i] == bar + 0x1804) slot = i;
    CHECK(slot >= 0, "the tablet's status queue has an armed slot");
    if (slot < 0) return;
    /* not enabled yet: a doorbell does nothing */
    doorbell_signal(slot);
    doorbell_run(1);
    cfg_wr(VIN_SLOT_TAB, 0x04, 2, 6);   /* memory and bus mastering on */
    mmio_write(bar + 0x14, 1, 0);
    mmio_write(bar + 0x14, 1, 1); mmio_write(bar + 0x14, 1, 3);
    mmio_write(bar + 0x08, 4, 1); mmio_write(bar + 0x0C, 4, 1);   /* VERSION_1 */
    mmio_write(bar + 0x08, 4, 0); mmio_write(bar + 0x0C, 4, 0);
    mmio_write(bar + 0x14, 1, 0x0B);
    mmio_write(bar + 0x16, 2, 0);                 /* queue 0 (events): enabled, empty; the device runs only with it */
    mmio_write(bar + 0x18, 2, QN);
    mmio_write(bar + 0x20, 8, DESC + 0x1000); mmio_write(bar + 0x28, 8, AVAIL + 0x1000); mmio_write(bar + 0x30, 8, USED + 0x1000);
    mmio_write(bar + 0x1C, 2, 1);
    mmio_write(bar + 0x16, 2, 1);                 /* queue 1 */
    mmio_write(bar + 0x18, 2, QN);
    mmio_write(bar + 0x20, 8, DESC); mmio_write(bar + 0x28, 8, AVAIL); mmio_write(bar + 0x30, 8, USED);
    static uint8_t z[0x400];
    g_put(AVAIL, z, sizeof z); g_put(USED, z, sizeof z); g_put(AVAIL + 0x1000, z, sizeof z); g_put(USED + 0x1000, z, sizeof z);
    /* two status events (8 bytes each: type, code, value), one buffer each */
    uint8_t ev[8] = { 0x11, 0, 0, 0, 1, 0, 0, 0 };   /* EV_LED */
    for (uint16_t i = 0; i < 2; i++) {
        g_put(BUF + 64u * i, ev, 8);
        uint64_t addr = BUF + 64u * i; uint32_t len = 8; uint16_t fl = 0, nx = 0;
        uint8_t d[16];
        memcpy(d, &addr, 8); memcpy(d + 8, &len, 4); memcpy(d + 12, &fl, 2); memcpy(d + 14, &nx, 2);
        g_put(DESC + 16u * i, d, 16);
        g_put(AVAIL + 4 + 2u * i, &i, 2);
    }
    uint16_t one = 1;
    g_put(AVAIL + 2, &one, 2);
    doorbell_signal(slot);     /* not enabled: nothing taken */
    doorbell_run(1);
    CHECK(r16(USED + 2) == 0, "a doorbell on a queue not enabled does nothing");
    mmio_write(bar + 0x16, 2, 1);
    mmio_write(bar + 0x1C, 2, 1);
    mmio_write(bar + 0x14, 1, 0x0F);
    uint64_t db0, tr0, db1, tr1;
    LOCK(); doorbell_counts(slot, &db0, &tr0); UNLOCK();
    doorbell_signal(slot);
    doorbell_run(1);
    CHECK(r16(USED + 2) == 1, "the doorbell ran the queue's handler (used %u)", r16(USED + 2));
    LOCK(); doorbell_counts(slot, &db1, &tr1); UNLOCK();
    CHECK(db1 == db0 + 1 && tr1 == tr0, "stat: counted as a doorbell (%llu -> %llu, exits %llu -> %llu)",
          (unsigned long long)db0, (unsigned long long)db1, (unsigned long long)tr0, (unsigned long long)tr1);
    uint16_t two = 2;
    g_put(AVAIL + 2, &two, 2);
    mmio_write(bar + 0x1804, 2, 1);   /* the same notify as a register write (an exit) */
    CHECK(r16(USED + 2) == 2, "the register write still works (used %u)", r16(USED + 2));
    LOCK(); doorbell_counts(slot, &db0, &tr0); UNLOCK();
    CHECK(db0 == db1 && tr0 == tr1 + 1, "stat: the register write counted as an exit (%llu, %llu)",
          (unsigned long long)db0, (unsigned long long)tr0);
    doorbell_counts(-1, &db0, &tr0);
    CHECK(!db0 && !tr0, "no counts for a slot that does not exist");
    {   /* the control port's lines: this slot's counts, the thread's rounds; a short buffer stays terminated */
        char st[4096], want[160], tiny[24];
        doorbell_run(0);   /* a round found while looking */
        LOCK(); doorbell_counts(slot, &db0, &tr0); doorbell_stat(st, sizeof st); doorbell_stat(tiny, sizeof tiny); UNLOCK();
        snprintf(want, sizeof want, "doorbell %d (queue 1) armed at 0x%llX: %llu as doorbells, %llu exited\n", slot,
                 (unsigned long long)(bar + 0x1804), (unsigned long long)db0, (unsigned long long)tr0);
        CHECK(strstr(st, want) != NULL, "stat: the slot's line (%s) in:\n%s", want, st);
        CHECK(strncmp(st, "doorbells: ", 11) == 0 && strstr(st, " while looking, ") && strstr(st, " after sleeping\n"),
              "stat: the summary line:\n%s", st);
        CHECK(strlen(tiny) == sizeof tiny - 1, "stat: cut at the buffer's end (%zu)", strlen(tiny));
    }
    mmio_write(bar + 0x14, 1, 0);     /* reset */
}

static volatile atom_t stop;
static void *signaller(void *arg)
{
    (void)arg;
    while (!ATOM_LOAD(&stop)) { doorbell_signal(fa); doorbell_signal(fb); doorbell_run(1); }
    return NULL;
}
static void test_threads(void)
{
    pthread_t th;
    ATOM_XCHG(&stop, 0);
    if (pthread_create(&th, NULL, signaller, NULL)) { CHECK(0, "thread"); return; }
    for (int i = 0; i < 2000; i++) {
        LOCK();
        doorbell_move(fa, (i & 1) ? 0xC0000000ull : 0xC0001000ull);
        UNLOCK();
        doorbell_hold(1);
        doorbell_hold(0);
        if (i % 100 == 0) { doorbell_after_load(); LOCK(); machine_poll(); UNLOCK(); }
    }
    ATOM_XCHG(&stop, 1);
    pthread_join(th, NULL);
    CHECK(1, "threads");
}

static void test_shutdown(void)
{
    memset(fired, 0, sizeof fired);
    int armed = armed_n();
    doorbell_shutdown();
    CHECK(armed_n() == 0 && armed > 0, "shutdown disarmed all (%d before)", armed);
    CHECK(fired[0] == 1, "shutdown ran the armed fake slot once");
    doorbell_vm_ready();
    doorbell_move(fa, 0xB0000000ull);
    CHECK(armed_n() == 0, "nothing armed after shutdown");
    CHECK(doorbell_add(fake_fn, NULL, 2) < 0, "no new slots after shutdown");
}

int main(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_rng = 0;
    g_vinput = 1;
    setenv("VSLOP_DEBUG", "doorbells", 1);   /* every virtio device's notifies (virtio-input has none by default) */
    doorbell_platform(&fk);
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- virtio\n");  test_virtio();
    fprintf(stderr, "-- path\n");    test_same_path();
    fprintf(stderr, "-- rules\n");   test_rules();
    fprintf(stderr, "-- threads\n"); test_threads();
    fprintf(stderr, "-- shutdown\n"); test_shutdown();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
