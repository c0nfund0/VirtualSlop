// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_cpuhp.c - the CPUs of a running machine, no hypervisor
 * (tests/control_stub.h):
 *   - the limit's budget (src/core/cpu_throttle.c): the share kept over
 *     time for several loads, no credit from a long idle, none after a
 *     stopped clock, the smallest share
 *   - CPU hot-plug (src/dev/dev_cpuhp.c) through its I/O ports as a guest
 *     sees them: adding, asking back, ejecting; a guest that ejects what it
 *     was not asked for, CPU 0, absent CPUs or twice, one that never
 *     ejects or refuses, one that ejects after the owner changed his mind;
 *     a host that refuses a CPU; a debugger attached; a reset; random
 *     port writes
 *   - the firmware tables: byte for byte the same without -max-cpus; with
 *     it the MADT, FADT and MP table say which CPUs there are
 *   - snapshots: the section's round trip into a machine with other CPUs,
 *     a machine without -max-cpus and the other way round refused, damage
 *   - `cpu`, `cpu count`, `cpu limit` on the control port and in vm.cfg
 *     (cfg_key_edit())
 *
 *   test_cpuhp DIR    (tests/test_cpuhp.sh, ASan+UBSan)
 */
#define STUB_OWN_FILES
#include "control_stub.h"
#include "ctl/ctl_cpu.h"
#include <fcntl.h>
#include <sys/stat.h>

int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    *ro = 0;
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ------------------------------------------------- the limit's budget */
/* 10 s in looks of tick ms; ncpu busy CPUs; the share they got, in
 * thousandths of a processor */
static int run_budget(int milli, int ncpu, uint32_t tick, double *longest)
{
    ThrBudget b = { 0, 0 };
    uint64_t used = 0, t = 0;
    double wait = 0;
    int held = 0;
    *longest = 0;
    while (t < 10000) {
        uint64_t u = held ? 0 : (uint64_t)tick * 1000000u * (unsigned)ncpu;
        used += u;
        t += tick;
        wait = held ? wait + tick : 0;
        if (wait > *longest) *longest = wait;
        held = thr_step(&b, milli, (uint64_t)tick * 1000000u, u);
    }
    return (int)(used / (t * 1000u));
}
static void test_budget(void)
{
    CHECK(thr_milli(0, 8) == 0 && thr_milli(100, 8) == 0 && thr_milli(25, 16) == 4000 && thr_milli(12, 4) == 480, "percent to processors");
    CHECK(thr_milli(1, 4) == THR_MILLI_MIN && thr_milli(1, 0) == THR_MILLI_MIN && thr_milli(1, 64) == 640, "the smallest share");
    static const int lim[] = { 100, 250, 480, 1000, 1600, 3900 }, cpus[] = { 1, 2, 4, 64 };
    for (size_t i = 0; i < sizeof lim / sizeof lim[0]; i++)
        for (size_t k = 0; k < sizeof cpus / sizeof cpus[0]; k++) {
            if (lim[i] >= cpus[k] * 1000) continue;
            double w;
            uint32_t tick = thr_tick_ms(lim[i], cpus[k]);
            int got = run_budget(lim[i], cpus[k], tick, &w);
            CHECK(tick >= 1 && tick <= 5, "tick %u", tick);
            CHECK(got > lim[i] * 95 / 100 - 10 && got < lim[i] * 105 / 100 + 10, "limit %d, %d CPUs: got %d", lim[i], cpus[k], got);
            if (cpus[k] <= 4) CHECK(w <= 60, "limit %d, %d CPUs: a wait of %.0f ms", lim[i], cpus[k], w);
        }
    ThrBudget b = { 0, 0 };
    for (int i = 0; i < 1000; i++) thr_step(&b, 500, 5000000, 0);
    CHECK(b.bal == 5000000 && !b.held, "idle for 5 s saves 10 ms' share, not more: %lld", (long long)b.bal);
    b = (ThrBudget){ -1, 1 };
    thr_step(&b, 500, ~0ull, 0);
    CHECK(b.bal <= 5000000 && !b.held, "a clock that jumped");
    b = (ThrBudget){ 5000000, 0 };
    CHECK(thr_step(&b, 500, 0, 5000000) == 1, "used up: held");
}

/* ------------------------------------------------------------ hot-plug */
static int add_fails, adds, removes, frozen;
static uint64_t made = 1;
static int t_add(int cpu, char *why, size_t n)
{
    if (add_fails) return snprintf(why, n, "stub says no"), 0;
    CHECK(cpu > 0 && cpu < g_ncpu && !(made >> cpu & 1), "CPU %d made once", cpu);
    made |= 1ull << cpu; adds++;
    return 1;
}
static void t_remove(int cpu) { CHECK(cpu > 0 && (made >> cpu & 1), "CPU %d was there", cpu); made &= ~(1ull << cpu); removes++; }
static int t_held(void) { return frozen || gdb_session_on(); }
static const CpuhpOps t_ops = { t_add, t_remove, t_held };

static uint8_t st(int cpu) { return (uint8_t)bus_in((uint16_t)(CPUHP_IO + cpu), 1); }
static void put(int cpu, uint8_t v) { bus_out((uint16_t)(CPUHP_IO + cpu), 1, v); }
static void want(int n) { cpuhp_want(n); cpuhp_poll(); }
static CpuhpInfo info(void) { CpuhpInfo i; cpuhp_info(&i); return i; }
static void reset(void) { machine_reset(); made = 0; for (int i = 0; i < g_ncpu; i++) if (cpu_on(i)) made |= 1ull << i; }
static int gpe(void) { return gpe_sts >> CPUHP_GPE & 1; }

static void test_hotplug(void)
{
    CHECK(st(0) == 1 && st(1) == 1 && st(2) == 0 && st(3) == 0 && st(4) == 0 && st(63) == 0, "2 of 4 at the start");
    CHECK(cpu_on_count() == 2 && cpu_topo_cores() == 1 && !gpe(), "no event yet");
    put(1, CPUHP_EJECT); put(0, CPUHP_EJECT); put(2, 0xFF); put(9, 0xFF); cpuhp_poll();
    CHECK(removes == 0 && cpu_on_count() == 2, "nothing was asked back: no eject");

    want(4);
    CHECK(adds == 2 && st(2) == (CPUHP_ON | CPUHP_ADDED) && st(3) == (CPUHP_ON | CPUHP_ADDED) && gpe(), "two added, with the event");
    gpe_sts = 0;
    put(2, CPUHP_ADDED); put(3, CPUHP_ADDED);
    CHECK(st(2) == CPUHP_ON && info().heard, "acknowledged");

    want(2);
    CHECK(st(2) == (CPUHP_ON | CPUHP_REMOVE) && st(3) == (CPUHP_ON | CPUHP_REMOVE) && gpe() && cpu_on_count() == 4, "asked back, still there");
    put(1, CPUHP_EJECT); cpuhp_poll();
    CHECK(removes == 0, "only those asked back");
    put(3, CPUHP_REMOVE); put(3, CPUHP_EJECT);
    CHECK(st(3) == 0 && cpu_on(3) && removes == 0, "gone for the guest at once; its thread not on the guest's say");
    put(3, CPUHP_EJECT); cpuhp_poll();
    CHECK(removes == 1 && !cpu_on(3) && info().removing == 1 && cpu_on_count() == 3, "taken down once");
    put(3, CPUHP_EJECT); cpuhp_poll();
    CHECK(removes == 1, "an absent CPU cannot be ejected");
    put(2, CPUHP_REMOVE);
    bus_out(CPUHP_IO + 0x40 + 2, 1, 0x83);
    CHECK(info().refused == 1 && info().removing == 1, "the guest says no");

    want(3);   /* never mind: CPU 2 stays; but the guest took the request, so its eject still counts */
    CHECK(info().removing == 0 && cpu_on_count() == 3, "kept");
    put(2, CPUHP_EJECT); cpuhp_poll();
    CHECK(removes == 2 && adds == 3 && st(2) == (CPUHP_ON | CPUHP_ADDED), "a late eject: the CPU comes back as a new one");
    put(2, CPUHP_ADDED | CPUHP_EJECT); cpuhp_poll();
    CHECK(removes == 2, "and cannot be ejected again");
    want(2); want(3);   /* the guest saw nothing of it */
    CHECK(st(2) == CPUHP_ON, "a request taken back in time is none");
    put(2, CPUHP_EJECT); cpuhp_poll();
    CHECK(removes == 2, "nor gives it the right to eject");

    want(1);
    put(1, CPUHP_REMOVE | CPUHP_EJECT); cpuhp_poll();
    CHECK(!cpu_on_gapless() && cpu_on(2) && !cpu_on(1), "a gap");
    want(2);
    CHECK(cpu_on(2) && !cpu_on(1) && info().removing == 0, "2 asked for: 0 and 2 it is");
    want(4);
    CHECK(cpu_on_count() == 4 && cpu_on_gapless(), "the gap filled");
    for (int i = 1; i < 4; i++) put(i, 6);

    want(1);   /* a guest that does nothing */
    uint64_t again = stub_now;
    gpe_sts = 0;
    cpuhp_poll();
    CHECK(!gpe(), "the event is not repeated at once");
    stub_now = again + 3000000000ull;
    cpuhp_poll();
    CHECK(gpe(), "but later");
    CHECK(cpu_on_count() == 4 && info().removing == 3 && info().want == 1, "nothing forced");
    reset();
    CHECK(cpu_on_count() == 1 && st(1) == 0 && info().removing == 0, "the reset has the count asked for");

    add_fails = 1;
    want(3);
    CHECK(cpu_on_count() == 1 && info().want == 1 && strstr(info().fail, "stub"), "the host refused: %d wanted", info().want);
    add_fails = 0;
    frozen = 1;
    want(3);
    CHECK(cpu_on_count() == 1 && info().adding == 2, "held: waits");
    frozen = 0;
    cpuhp_poll();
    CHECK(cpu_on_count() == 3, "then done");
    int w = info().want;
    cpuhp_want(0); cpuhp_want(5); cpuhp_want(-1);
    CHECK(info().want == w, "counts out of range ignored");

    uint32_t x = 12345;   /* anything at the ports, any size, the owner changing his mind meanwhile */
    for (int i = 0; i < 200000; i++) {
        x = x * 1103515245u + 12345u;
        uint16_t p = (uint16_t)(CPUHP_IO + (x >> 16) % CPUHP_IO_LEN);
        int sz = 1 << (x >> 8 & 3) % 3;
        if (x >> 28 == 0) cpuhp_want(1 + (int)(x >> 12 & 3));
        else if (x >> 28 == 1) cpuhp_poll();
        else if (x >> 28 == 2) bus_in(p, sz);
        else bus_out(p, sz, x * 7);
        CHECK(cpu_on(0) && cpu_on_count() >= 1 && cpu_on_count() <= 4, "always 1 to 4");
        if (x >> 28 == 1) for (int k = 0; k < 4; k++) CHECK(!!(made >> k & 1) == cpu_on(k), "the platform's CPUs are these");
        if (fails) return;
    }
    want(2);
    reset();
}

/* --------------------------------------------------------------- tables */
static uint32_t table(const char *sig)
{
    for (uint32_t a = 0xE0000; a < 0xFFFF0; a += 4)
        if (!memcmp(gpa_fixed(a, 4), sig, 4) && rd32(a + 4) >= 36 && rd32(a + 4) < 0x10000) return a;
    return 0;
}
static uint8_t *tables_now(void)
{
    uint8_t *p = (uint8_t *)malloc(0x20000);
    acpi_tables_write(); mp_table_write();
    if (p) memcpy(p, gpa_fixed(0xE0000, 0x20000), 0x20000);
    return p;
}
static void test_tables(void)
{
    int max = g_cpu_max, n = g_ncpu;
    acpi_tables_write(); mp_table_write();
    uint32_t m = table("APIC"), f = table("FACP"), d = table("DSDT");
    CHECK(m && f && d, "tables");
    CHECK(rd8(m + 44 + 4) == 1 && rd8(m + 52 + 4) == 1 && rd8(m + 60 + 4) == 2 && rd8(m + 68 + 4) == 2, "MADT: 2 enabled, 2 online capable");
    CHECK(rd8(f + 8) == 6 && rd8(f + 131) == 3 && rd32(f + 4) == 276, "FADT 6.3");
    const uint8_t *t = gpa_fixed(d, rd32(d + 4));
    int ej = 0, gpe_m = 0;
    for (uint32_t i = 0; i + 4 <= rd32(d + 4); i++) { ej += !memcmp(t + i, "_EJ0", 4); gpe_m += !memcmp(t + i, "_E02", 4); }
    CHECK(ej == 3 && gpe_m == 1, "DSDT: 3 _EJ0 (not CPU 0's), one _E02");
    g_cpu_max = 0;
    for (g_ncpu = 1; g_ncpu <= 64; g_ncpu = g_ncpu * 2 + 1 > 64 && g_ncpu < 64 ? 64 : g_ncpu * 2 + 1) {
        uint8_t *a = tables_now();
        uint32_t dd = table("DSDT"), ff = table("FACP");
        CHECK(rd8(ff + 8) == 3 && rd32(ff + 4) == 244, "-smp %d: the FADT as ever", g_ncpu);
        t = gpa_fixed(dd, rd32(dd + 4));
        for (uint32_t i = 0; i + 4 <= rd32(dd + 4); i++) if (!memcmp(t + i, "CPHP", 4) || !memcmp(t + i, "_E02", 4)) { CHECK(0, "hot-plug without -max-cpus"); break; }
        free(a);
    }
    g_cpu_max = g_ncpu = 64;
    gpa_hot.base = 1ull << 32; gpa_hot.size = 1ull << 30;   /* with -mem-max too: the SRAT */
    acpi_tables_write(); mp_table_write();
    CHECK(table("DSDT") != 0 && table("SRAT") != 0 && table("APIC") != 0, "64 CPUs fit, memory that can grow too");
    g_cpu_max = max; g_ncpu = n;
    acpi_tables_write(); mp_table_write();
    uint32_t sr = table("SRAT");
    m = table("APIC");
    int cpus = 0, hot = 0;
    for (uint32_t i = 48; sr && i + 2 <= rd32(sr + 4) && rd8(sr + i + 1); i += rd8(sr + i + 1)) {
        if (rd8(sr + i) == 0) { CHECK(rd8(sr + i + 3) == cpus && rd32(sr + i + 4) == 1, "SRAT: CPU %d", cpus); cpus++; }
        if (rd8(sr + i) == 1) hot += rd32(sr + i + 28) == 3;
    }
    CHECK(sr && cpus == g_ncpu && g_ncpu == 4 && hot == 1, "SRAT: the CPUs to come too (%d), one range of memory to come (%d)", cpus, hot);
    CHECK(m && rd8(m + 44 + 4) == 1 && rd8(m + 68 + 4) == 2, "MADT with both: as without");
    gpa_hot.base = gpa_hot.size = 0;
    g_cpu_max = max; g_ncpu = n;
    uint32_t r[4] = { 0, 0, 0, 0 };
    cpuid_topology(0xB, 1, 3, cpu_topo_cores(), r);
    CHECK(r[0] == 0 && r[3] == 3, "CPUID: every CPU a package");
}

/* ------------------------------------------------------------ snapshots */
static void test_snap(void)
{
    SnapBuf b, old;
    want(3);
    put(2, CPUHP_ADDED);
    want(2);
    put(2, CPUHP_REMOVE);
    CHECK(snap_build(&b), "save: %s", snap_err);
    int max = g_cpu_max;
    /* into a machine with one CPU, and one with four */
    for (int n = 1; n <= 4; n += 3) {
        cpuhp_want(n); reset();
        char why[100];
        CHECK(cpu_on_count() == n, "%d CPUs", n);
        CHECK(snap_apply_ex(b.p, b.n, 0, NULL), "check pass: %s", snap_err);
        CHECK(cpu_on_count() == n, "it changed nothing");
        CHECK(cpuhp_load_has(2) && !cpuhp_load_has(3), "its CPUs");
        CHECK(cpuhp_load_match(why, sizeof why) && snap_apply_ex(b.p, b.n, 1, NULL), "load: %s", snap_err);
        CHECK(cpu_on_count() == 3 && made == 7 && info().want == 2 && info().removing == 1, "its CPUs and what was asked of the guest");
        put(2, CPUHP_EJECT); cpuhp_poll();
        CHECK(cpu_on_count() == 2, "and the guest may go on to eject");
    }
    snap_err[0] = 0;
    g_cpu_max = 0;
    CHECK(!snap_apply_ex(b.p, b.n, 0, NULL) && strstr(snap_err, "-max-cpus 4"), "refused without -max-cpus: %s", snap_err);
    snap_err[0] = 0;
    CHECK(snap_build(&old), "save without: %s", snap_err);
    size_t at = 0;
    for (size_t i = 0; i + 4 <= old.n && !at; i++) if (!memcmp(old.p + i, "CPH0", 4)) at = i;
    CHECK(!at, "no new section without -max-cpus");
    g_cpu_max = max;
    CHECK(!snap_apply_ex(old.p, old.n, 0, NULL) && strstr(snap_err, "fixed CPU count"), "and the other way round: %s", snap_err);
    free(old.p);
    for (size_t i = 0; i + 4 <= b.n; i++) if (!memcmp(b.p + i, "CPH0", 4)) at = i;
    CHECK(at, "the section");
    for (size_t i = at; at && i < at + 12 + 3 + 8; i++)
        for (int v = 0; v < 256; v++) {   /* every damage to it is refused or harmless */
            uint8_t was = b.p[i];
            b.p[i] = (uint8_t)v;
            snap_err[0] = 0;
            char why[100];
            if (snap_apply_ex(b.p, b.n, 0, NULL) && cpuhp_load_match(why, sizeof why) && snap_apply_ex(b.p, b.n, 1, NULL)) {
                cpuhp_poll();
                CHECK(cpu_on(0) && info().want >= 1 && info().want <= 4 && cpu_on_count() <= 4, "byte %zu = %d", i - at, v);
            }
            b.p[i] = was;
        }
    free(b.p);
    cpuhp_want(2); reset();
}

/* --------------------------------------------- the control port, vm.cfg */
static CtlConn conn;
static const char *cmd(const char *line)
{
    char b[300];
    snprintf(b, sizeof b, "%s\n", line);
    stub_out_n = 0;
    ctl_feed(&conn, (const uint8_t *)b, strlen(b));
    return stub_out ? (const char *)stub_out : "";
}
#define REPLY(line, want_) do { const char *r_ = cmd(line); CHECK(strstr(r_, want_), "%s: %s", line, r_); } while (0)
static int guest_works;   /* the guest ejects what it is asked back */
static void on_unlock(void)
{
    static int in;
    if (in || !guest_works) return;
    in = 1;
    cpuhp_poll();
    for (int i = 1; i < g_ncpu; i++) if (st(i) & CPUHP_REMOVE) put(i, CPUHP_REMOVE | CPUHP_EJECT);
    cpuhp_poll();
    in = 0;
}
static void slurp(const char *p, char *b, size_t n)
{
    FILE *f = fopen(p, "rb");
    size_t k = f ? fread(b, 1, n - 1, f) : 0;
    b[k] = 0;
    if (f) fclose(f);
}
static char saved[4096];
static void test_control(const char *dir)
{
    char path[500];
    snprintf(path, sizeof path, "%s/vm.cfg", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && write(fd, "format = 2\nsmp = 2\nmax-cpus = 4\n", 32) == 32, "vm.cfg");
    close(fd);
    cfg_file = path;
    snprintf(ctl_cfg.token, sizeof ctl_cfg.token, "abcdefgh");
    ctl_cfg.on = 1;
    ctl_conn_init(&conn, stub_send, 0);
    REPLY("abcdefgh", "OK vslop control");
    guest_works = 1;
    stub_on_unlock = on_unlock;
    REPLY("cpu", "count 2\nasked 2\nmax 4\nadding 0\nremoving 0\nrefused 0\nchange yes\nlimit off\nslows 0\n");
    REPLY("cpu count 4", "OK cpu: 4 CPUs (was 2); the guest is told");
    REPLY("cpu count 1", "OK cpu: 1 CPU (was 4)");
    guest_works = 0;
    REPLY("cpu count 0", "ERR cpu count: N is 1 to 4");
    REPLY("cpu count 5", "ERR cpu count: N is 1 to 4");
    REPLY("cpu count off", "ERR cpu [count");
    REPLY("cpu count", "ERR cpu [count");
    REPLY("cpu count 2 3", "ERR cpu [count");
    REPLY("cpu count 99999999999999999999", "ERR cpu count: N is");
    REPLY("cpu count -1", "ERR cpu count: N is");
    REPLY("cpu limit 0", "ERR cpu limit: PERCENT is 1 to 100");
    REPLY("cpu limit 101", "ERR cpu limit: PERCENT");
    REPLY("cpu limit x", "ERR cpu limit: PERCENT");
    REPLY("cpu fast", "ERR cpu [count");
    guest_works = 1; REPLY("cpu count 3", "OK cpu: 3"); guest_works = 0;
    REPLY("cpu count 2", "OK cpu: 3 CPUs now, 2 asked for: the guest has not given them up yet");
    gdb.on = 1;
    REPLY("cpu count 1", "ERR cpu count: not while gdb");
    gdb.on = 0;
    vm_crash_set("test");
    REPLY("cpu count 1", "ERR cpu count: the machine crashed");
    vm_crash_clear();
    int max = g_cpu_max;
    g_cpu_max = 0;
    REPLY("cpu count 1", "ERR cpu count: this VM's CPU count is fixed while it runs");
    REPLY("cpu", "change no this VM's CPU count is fixed");
    g_cpu_max = max;
    REPLY("cpu limit 100", "OK cpu: no limit");
    stub_on_unlock = NULL;
    cfg_file = NULL;
    slurp(path, saved, sizeof saved);
}

static void edit(const char *txt, const char *key, const char *val, const char *want_)
{
    char out[400];
    size_t n = 0;
    int ok = cfg_key_edit(txt, strlen(txt), key, val, out, sizeof out - 1, &n);
    out[ok ? n : 0] = 0;
    CHECK(ok == (want_ != NULL) && (!ok || !strcmp(out, want_)), "edit %s: %d \"%s\"", key, ok, out);
    if (ok) for (size_t cap = 0; cap < n; cap++) CHECK(!cfg_key_edit(txt, strlen(txt), key, val, out, cap, &n), "no room in %zu", cap);
}
static void test_cfg(void)
{
    edit("smp = 2\n", "smp", "4", "smp = 4\n");
    edit("# smp = 9\nm = 512\n  SMP=2\r\nname = smp = 3\n", "smp", "4", "# smp = 9\nm = 512\nsmp = 4\r\nname = smp = 3\n");
    edit("smp = 2\nm = 1\nsmp = 3\n", "smp", "4", "smp = 4\nm = 1\n");
    edit("m = 512", "smp", "4", "m = 512\nsmp = 4\n");
    edit("", "smp", "4", "smp = 4\n");
    edit("m = 1\ncpu-limit = 20\nsmp = 2", "cpu-limit", NULL, "m = 1\nsmp = 2");
    edit("\xEF\xBB\xBFm = 1\nsmp = 2\n", "smp", "1", "\xEF\xBB\xBFm = 1\nsmp = 1\n");
    edit("smp = \"unfinished\nm = 1\n", "smp", "1", NULL);
}

int main(int argc, char **argv)
{
    test_budget();
    test_cfg();
    g_ncpu = 2;
    CHECK(!cpu_max_option("0") && !cpu_max_option("65") && !cpu_max_option("x") && !cpu_max_option("") && !cpu_max_option("4 ") && cpu_max_option("4"), "-max-cpus");
    cpuhp_options_done();
    CHECK(g_ncpu == 4 && cpu_wanted() == 2, "-smp 2 -max-cpus 4");
    cpuhp_ops = &t_ops;
    stub_machine(0);
    machine_reset();
    made = 3;
    test_hotplug();
    test_tables();
    test_snap();
    if (argc > 1) test_control(argv[1]);
    if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
    printf("%d checks\n", checks);
    return 0;
}
