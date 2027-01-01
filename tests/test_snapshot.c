/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_snapshot.c - src/core/vslop_snap.c's save/load round-trip, entirely
 * in memory (snap_build()/snap_apply(), not the file-backed wrappers), on
 * the stub machine tests/control_stub.h already builds for test_control.c.
 *
 * Checks, for every module this first increment covers (RAM, PIC, PIT,
 * port 61h, CMOS, i8042, UART): known register values survive a
 * save-then-load unchanged. Separately, and this is the part the design
 * (docs/ROADMAP.md Stage V) calls out as the one non-obvious correctness
 * trap: the PIT/CMOS/port61h host_ns()-relative timestamps re-anchor to the
 * load instant rather than replaying stale elapsed time - checked by
 * advancing the stub clock between save and load and confirming a counter
 * read right after load matches what it was right before save, not
 * "load instant" or "jumped forward by the gap."
 */
#define STUB_OWN_FILES   /* real files: snap_read() below */
#define STUB_OWN_SAVE    /* host_save_pieces() below */
#define STUB_OWN_CPU_STATE   /* cpu_state_get()/set() with TSCs below */
#include "control_stub.h"
#include "core/cpu_hyperv.h"   /* HVF_*: -hyperv's snapshots */
#include "core/tsc_sync.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = !rw;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
static uint32_t pread_max;   /* the longest single read snap_read() asked for */
static uint64_t pread_ram, pread_other;   /* bytes read into guest RAM, and anywhere else */
static int pread_fail_ram = -1;           /* this read into guest RAM fails (counted from 0) */
static int pread_ram_calls;
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    if (n > pread_max) pread_max = n;
    int in_ram = (uint8_t *)buf >= ram && (uint8_t *)buf < ram + gpa_total();
    if (in_ram && pread_ram_calls++ == pread_fail_ram) return 0;
    if (in_ram) pread_ram += n; else pread_other += n;
    return pread(f, buf, n, (off_t)off) == (ssize_t)n;
}
/* host_save_pieces(): a no-op (as control_stub.h's) unless save_real;
 * then it writes the file and notes whether one piece is guest RAM itself. */
/* Test files are created 0600 (never world-writable), as vslop's own are. */
static FILE *fopen_wb600(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}

static int save_real, save_ram_piece;
static int save_pct_last, save_pct_bad, save_pct_steps;   /* snap_progress() seen from inside the write */
static uint64_t save_other;
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    if (!save_real) return 1;
    save_ram_piece = 0; save_other = 0;
    FILE *f = fopen_wb600(path);
    int ok = f != NULL;
    for (int i = 0; ok && i < nv; i++) {
        if (v[i].n && v[i].p == ram && v[i].n == gpa_total()) save_ram_piece = 1;
        else save_other += v[i].n;
        ok = fwrite(v[i].p, 1, v[i].n, f) == v[i].n;
        if (ok && cb) {   /* the progress, as the platforms' writers report it */
            cb(ctx, v[i].n);
            int pct = -1, op = snap_progress(&pct);
            if (op != SNAP_PROG_SAVE || pct < save_pct_last) save_pct_bad = 1;
            save_pct_last = pct;
            save_pct_steps++;
        }
    }
    if (f && fclose(f) != 0) ok = 0;
    return ok;
}
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void test_basic_roundtrip(void)
{
    /* Known, distinctive register state in every covered module. */
    bus_out(0x43, 1, 0x36);           /* counter 0, mode 3, LSB/MSB */
    bus_out(0x40, 1, 0x34); bus_out(0x40, 1, 0x12);   /* reload 0x1234 */
    bus_out(0x61, 1, 0x03);           /* port 61h: gate + speaker */
    bus_out(0x21, 1, 0xA5);           /* PIC master IMR */
    bus_out(0x70, 1, 0x0A); bus_out(0x71, 1, 0x26);   /* CMOS reg A */
    com1.ier = 0x0F; com1.mcr = 0x08; com1.scr = 0x55;
    com1_push('x'); com1_push('y');
    kq[kq_w++ % 128] = (KbdByte){ 0x1E, 0, 1, 'a' };   /* a key waiting in i8042's queue */

    SnapBuf b;
    CHECK(snap_build(&b), "snap_build");

    /* Wipe every covered static before loading, so a pass can only mean the
     * load actually wrote it, not that it was never touched. */
    memset(&pic_m, 0, sizeof pic_m); memset(&pic_s, 0, sizeof pic_s);
    memset(pit_ctr, 0, sizeof pit_ctr); pit_irq_at = 0;
    port61 = 0; port61_t0 = 0; port61_read_at = 0;
    memset(cmos, 0, sizeof cmos); cmos_idx = 0; rtc_per_next = rtc_upd_next = rtc_irq_at = 0;
    memset(&com1, 0, sizeof com1);
    kq_r = kq_w = 0;
    memset(ram, 0, (size_t)ram_size + (size_t)ram_high);

    CHECK(snap_apply(b.p, b.n), "snap_apply");
    free(b.p);

    CHECK(pic_m.imr == 0xA5, "PIC IMR restored: got %02x", pic_m.imr);
    CHECK(pit_ctr[0].reload == 0x1234 && pit_ctr[0].mode == 3, "PIT counter 0 restored");
    CHECK(port61 == 0x03, "port 61h restored");
    CHECK(cmos[0x0A] == 0x26, "CMOS reg A restored");
    CHECK(com1.ier == 0x0F && com1.mcr == 0x08 && com1.scr == 0x55, "UART registers restored");
    CHECK(com1.rx_w - com1.rx_r == 2, "UART rx queue restored (2 bytes waiting)");
    uint8_t c1 = 0, c2 = 0;
    LOCK();
    if (com1.rx_w != com1.rx_r) c1 = com1.rx[com1.rx_r++ % sizeof com1.rx];
    if (com1.rx_w != com1.rx_r) c2 = com1.rx[com1.rx_r++ % sizeof com1.rx];
    UNLOCK();
    CHECK(c1 == 'x' && c2 == 'y', "UART rx bytes in order: got %c %c", c1, c2);
    CHECK(kq_w - kq_r == 1 && kq[kq_r % 128].b == 0x1E, "i8042 host queue restored");
}

static void test_ram_roundtrip(void)
{
    ram[0] = 0x11; ram[ram_size - 1] = 0x22;
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (ram)");
    ram[0] = 0; ram[ram_size - 1] = 0;
    CHECK(snap_apply(b.p, b.n), "snap_apply (ram)");
    free(b.p);
    CHECK(ram[0] == 0x11 && ram[ram_size - 1] == 0x22, "RAM contents restored");
}

static void test_ram_size_mismatch_refused(void)
{
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (mismatch setup)");
    uint32_t saved_size = ram_size;
    ram_size = saved_size + 4096;   /* pretend the machine was reconfigured */
    CHECK(!snap_apply(b.p, b.n), "a RAM size mismatch is refused, not silently applied");
    ram_size = saved_size;
    free(b.p);
}

static void test_truncated_refused(void)
{
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (truncate setup)");
    for (size_t cut = 1; cut < 40; cut++)
        CHECK(!snap_apply(b.p, b.n - cut), "truncated by %zu bytes is refused, not read out of bounds", cut);
    free(b.p);
}

/* The clock-reanchoring trap the design doc calls out by name: every
 * host_ns()-relative field must shift with elapsed real time, not replay
 * it. Checked directly on the t0-style fields themselves (not through
 * pit_count(), which wraps modulo the reload value and so cannot tell
 * "correctly re-anchored" from "stale by a multiple of the reload" apart) -
 * "elapsed since t0, measured right after load" must stay small even though
 * a large, deliberately distinctive gap passed while the snapshot was on
 * "disk"; if re-anchoring were missing (restoring t0 verbatim) that elapsed
 * time would include the whole gap instead. */
static void test_clock_reanchor(void)
{
    const uint64_t gap = 5000ull * 1000000000ull;   /* 5000 s: must not show up as elapsed time after load */

    bus_out(0x43, 1, 0x34);           /* counter 0, mode 2, LSB only */
    bus_out(0x40, 1, 100);            /* reload 100: pit_ctr[0].t0 set to host_ns() now */
    bus_out(0x61, 1, 0x01);           /* port61_t0 set to host_ns() now too */

    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (clock)");
    stub_now += gap;
    CHECK(snap_apply(b.p, b.n), "snap_apply (clock)");
    free(b.p);

    uint64_t now = host_ns();
    CHECK(now - pit_ctr[0].t0 < 1000000ull, "PIT t0 re-anchored, not %llu s stale (elapsed %llu ns)",
          (unsigned long long)(gap / 1000000000ull), (unsigned long long)(now - pit_ctr[0].t0));
    CHECK(now - port61_t0 < 1000000ull, "port 61h t0 re-anchored, not %llu s stale (elapsed %llu ns)",
          (unsigned long long)(gap / 1000000000ull), (unsigned long long)(now - port61_t0));
}

/* 0.6.5: a save through the control port reads the CPUs first (their TSCs
 * as of that moment, snap_now_ns) and builds the devices later (a live
 * snapshot's disk work in between): the devices' clocks must be saved as
 * of the CPUs' moment too, or after a load the PM timer, PIT and port 61h
 * stand ahead of the TSC by the time in between (a Linux guest's watchdog
 * then marked the TSC unstable: "skewed -231 ms over watchdog acpi_pm"). */
static void test_clock_as_of_cpus(void)
{
    const uint64_t late = 400000000ull;   /* the devices built 0.4 s after the CPUs were read */
    bus_out(0x43, 1, 0x34); bus_out(0x40, 1, 100); bus_out(0x61, 1, 0x01);   /* t0s: now */
    uint64_t t0 = host_ns();
    uint64_t pm0 = pm_vns();
    snap_now_ns = t0;                      /* control.c: the CPUs were read now */
    stub_now += late;
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (clocks as of the CPUs): %s", snap_err);
    snap_now_ns = 0;
    stub_now += 5000000000ull;
    CHECK(snap_apply(b.p, b.n), "snap_apply (clocks as of the CPUs): %s", snap_err);
    free(b.p);
    uint64_t pm = pm_vns(), now = host_ns();
    CHECK(pm - pm0 < 1000000ull, "PM timer saved as of the CPUs' reads, not 0.4 s later (%llu ns on)", (unsigned long long)(pm - pm0));
    CHECK(now - pit_ctr[0].t0 < 1000000ull && now - port61_t0 < 1000000ull,
          "PIT and port 61h as of the CPUs' reads (%llu, %llu ns)", (unsigned long long)(now - pit_ctr[0].t0),
          (unsigned long long)(now - port61_t0));
}

/* The platform for test_tsc_as_of_devices(): the CPUs' states as the
 * stub keeps them; with tscm_on, each CPU has a TSC that counts with the
 * host (guest = host + tscm_off[i], one tick a ns: the stub's clock), and
 * each CPU's turn takes TSCM_TURN_NS of it - WHP's way (src/vslop.c
 * whp_snap_get()/whp_snap_set(), core/tsc_sync.h): a read is moved back
 * to the moment, a write on to stand as of it. */
#define TSCM_TURN_NS 40000ull
static int tscm_on;
static uint64_t tscm_off[64], tscm_ref;
void ctl_plat_snap_cpus(int begin, int load) { (void)load; tscm_ref = begin ? stub_now : 0; }
int cpu_state_get(int cpu, struct CpuState *s)
{
    *s = stub_cpu[cpu];
    if (!tscm_on) return 1;
    stub_now += TSCM_TURN_NS;
    uint64_t v = tsc_sync_saved(stub_now + tscm_off[cpu], stub_now, tscm_ref);
    for (uint32_t i = 0; i < s->nmsr; i++) if (s->msr_idx[i] == 0x10) { s->msr_val[i] = v; return 1; }
    snap_msr_add(s, 0x10, v);
    return 1;
}
int cpu_state_set(int cpu, const struct CpuState *s)
{
    if (cpu == stub_cpu_set_fail) return snap_cpu_fail(cpu, "stub refusal of CPU %d", cpu);
    stub_cpu[cpu] = *s;
    uint64_t v;
    if (!tscm_on || !snap_msr_find(s, 0x10, &v)) return 1;
    stub_now += TSCM_TURN_NS;
    tscm_off[cpu] = tsc_sync_load(v, stub_now, tscm_ref) - stub_now;
    return 1;
}
static void tscm_slow(void) { stub_now += 30000000ull; }   /* a device section that takes 30 ms */
/* Every CPU's TSC less the PM timer (in ns, as the TSC ticks once a ns
 * here), at one instant; 1 = all CPUs within 5 us of CPU 0's. */
static int tscm_skew(int n, int64_t *d0)
{
    uint64_t pm = pm_vns(), t = stub_now;   /* pm_vns() read the clock last */
    int together = 1;
    for (int i = 0; i < n; i++) {
        int64_t d = (int64_t)(t + tscm_off[i] - pm);
        if (!i) *d0 = d;
        else if (d - *d0 > 5000 || *d0 - d > 5000) together = 0;
    }
    return together;
}
/* 0.6.5 (owner, WHP, 4-CPU Linux guest): after a snapshot save and load
 * the guest's clocksource watchdog saw its TSC 158 ms behind the ACPI PM
 * timer and dropped the TSC. Through the control port's own path
 * (ctl_snapshot(): the moment, the CPUs' turns, the device sections), a
 * guest's TSCs and its PM timer must keep the distance they had: every
 * device section applied after the load's moment moves neither, and the
 * CPUs' turns move no TSC against another. Fails before the fix: the PM
 * timer was set as its section was applied, the TSCs only once every
 * section was (120+ ms ahead here, every UNLOCK() taking 30 ms). */
static void test_tsc_as_of_devices(void)
{
    int saved_ncpu = g_ncpu;
    const char *saved_dir = g_snapdir;
    g_ncpu = 4;
    g_snapdir = "build/snapshot-test";
    remove("build/snapshot-test/tscm");
    for (int i = 0; i < 4; i++) tscm_off[i] = 5000000000000ull;   /* together, as a guest's TSCs run */
    tscm_on = 1;
    int64_t before, after;
    CHECK(tscm_skew(4, &before), "the model's TSCs start together");
    ctl_paused = 1;
    char msg[400];
    save_real = 1;
    int ok = ctl_snapshot(0, "tscm", 4, msg, sizeof msg);
    save_real = 0;
    CHECK(ok, "save through the control port: %s", msg);
    stub_now += 7000000000ull;   /* the guest runs on, its TSCs and PM timer with it */
    for (int i = 0; i < 4; i++) tscm_off[i] += 123456789ull;   /* and something moved its TSCs (a WRMSR) */
    stub_on_unlock = tscm_slow;
    ok = ctl_snapshot(1, "tscm", 4, msg, sizeof msg);
    stub_on_unlock = NULL;
    CHECK(ok, "load through the control port: %s", msg);
    stub_now += 1000000000ull;   /* paused a while after the load: both clocks run */
    int together = tscm_skew(4, &after);
    CHECK(together, "after the load every CPU's TSC stands with CPU 0's");
    CHECK(after - before < 50000 && before - after < 50000,
          "after the load the TSC and the PM timer keep the distance they had: %+.3f ms",
          (double)(after - before) / 1e6);
    ctl_paused = 0;
    tscm_on = 0;
    g_ncpu = saved_ncpu;
    g_snapdir = saved_dir;
    remove("build/snapshot-test/tscm");
}

static void test_unknown_section_skipped(void)
{
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (unknown section setup)");
    /* Splice an unrecognised tagged section ("ZZZ0", 4 bytes of junk) in
     * after the header, before the first real section - a future vslop's
     * new module, from this vslop's point of view. */
    size_t hdr = 4 + 4 + 4 + 8;   /* magic, version, ram_size, ram_high */
    SnapBuf spliced = { 0 };
    snap_put(&spliced, b.p, hdr);
    snap_pu32(&spliced, SNAP_TAG4('Z', 'Z', 'Z', '0'));
    snap_pu64(&spliced, 4);   /* section length is u64 since SNAP_VERSION 2 */
    snap_pu32(&spliced, 0xDEADBEEF);
    snap_put(&spliced, b.p + hdr, b.n - hdr);
    CHECK(snap_apply(spliced.p, spliced.n), "an unrecognised section is skipped, not rejected");
    free(spliced.p); free(b.p);
}

/* A required section in a newer vslop's form, in its place (as TPM1 is
 * TPM0's): refused, and said as a newer vslop's, the unknown tag shown
 * only as letters and digits; one simply missing is "incomplete". */
static void test_newer_section_in_place(void)
{
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (newer section setup)");
    size_t i = 20, at = 0;   /* magic, version, RAM size, high RAM */
    while (i + 12 <= b.n) {
        uint32_t tag; uint64_t len;
        memcpy(&tag, b.p + i, 4); memcpy(&len, b.p + i + 4, 8);
        if (len > b.n - i - 12) break;
        if (tag == SNAP_T_TPM) at = i;
        i += 12 + (size_t)len;
    }
    CHECK(at, "the snapshot has a TPM0 section");
    if (!at) { free(b.p); return; }
    memcpy(b.p + at, "TPM9", 4);
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "newer vslop") && strstr(snap_err, "(TPM9)"),
          "a newer vslop's section in TPM0's place: \"%s\"", snap_err);
    memcpy(b.p + at, "T\x1b\x07" "9", 4);
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "(T??9)"), "an unknown tag's control bytes reached the message: \"%s\"", snap_err);
    memcpy(b.p + at, "PIC0", 4);   /* a known section twice, TPM0 missing: no unknown one */
    CHECK(!snap_apply(b.p, b.n) && !strstr(snap_err, "newer"), "a damaged file said as a newer vslop's: \"%s\"", snap_err);
    memcpy(b.p + at, "TPM0", 4);
    CHECK(snap_apply(b.p, b.n), "the unchanged snapshot loads: %s", snap_err);
    uint64_t len;
    memcpy(&len, b.p + at + 4, 8);
    memmove(b.p + at, b.p + at + 12 + len, b.n - at - 12 - (size_t)len);   /* TPM0 taken out */
    b.n -= 12 + (size_t)len;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "incomplete (a section is missing)"), "TPM0 missing: \"%s\"", snap_err);
    free(b.p);
}

/* A huge section length (as a corrupt file, or a hostile one if this ever
 * reads anything not produced by this same vslop) must be refused, not
 * read out of bounds - the overflow-safe form of the bounds check
 * (`len > r.n - r.i`, not `r.i + len > r.n`) is what src/core/vslop_snap.c's
 * comment on it is about; this is what it protects against. */
static void test_huge_section_length_refused(void)
{
    SnapBuf b = { 0 };
    snap_pu32(&b, SNAP_MAGIC);
    snap_pu32(&b, SNAP_VERSION);
    snap_pu32(&b, ram_size);
    snap_pu64(&b, ram_high);
    snap_pu32(&b, SNAP_T_PIC);
    snap_pu64(&b, 0xFFFFFFFFFFFFFFFFull);   /* length: all of a 64-bit range */
    CHECK(!snap_apply(b.p, b.n), "a huge section length is refused, not read out of bounds");
    free(b.p);
}

/* Bench report 2026-12-17 18:13 (security): "snapshot save" used to accept
 * any host path from the client. snap_name_ok()/snap_path() (src/core/vslop_snap.c)
 * now require a bare file name, joined to the fixed g_snapdir. */
static void test_snapshot_name_validation(void)
{
    char out[768];
    static const char *const bad[] = {
        "", ".", "..", "a/b", "a\\b", "C:x", "../escape", "/etc/passwd", "a:b",
        /* bench report 2026-12-17 18:33 (Windows): device names and the
         * trailing dot/space Windows silently drops. */
        "COM9", "com9", "COM9.bin", "NUL", "con", "CONOUT$", "LPT3.txt",
        "snap.bin.", "snap.bin ", "COM1 .txt",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!snap_path(bad[i], strlen(bad[i]), out, sizeof out), "rejected as a path, not a name: \"%s\"", bad[i]);
    /* Not device names, even though they look close - must not be over-blocked. */
    static const char *const good[] = { "COM10", "COM", "comet.bin", "NULL.bin", "snap.bin" };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++)
        CHECK(snap_path(good[i], strlen(good[i]), out, sizeof out), "wrongly rejected: \"%s\"", good[i]);
    CHECK(snap_path("snap1.bin", 9, out, sizeof out) && !strcmp(out, "./snap1.bin"),
          "a bare name joins to g_snapdir: got \"%s\"", out);
    const char *saved_dir = g_snapdir;
    g_snapdir = "/var/snapshots";
    CHECK(snap_path("x.bin", 5, out, sizeof out) && !strcmp(out, "/var/snapshots/x.bin"),
          "joins to a configured -snapdir: got \"%s\"", out);
    g_snapdir = saved_dir;
    char toolong[300]; memset(toolong, 'a', sizeof toolong);
    CHECK(!snap_path(toolong, sizeof toolong, out, sizeof out), "an overlong name is rejected, not overflowed");
}

/* No 4 GB limit (0.3): the file is written and read in pieces. A guest
 * of 4 GB or more cannot run here (the test machine's memory), so these
 * check the pieces: snap_read() with SNAP_READ_CHUNK made 4096 bytes by
 * tests/test_snapshot.sh reads a real file across many chunk boundaries;
 * a file larger than this machine's snapshot can be is refused before
 * anything is allocated (a sparse file past 4 GB, the size the old code
 * refused outright); the buffer grows by an eighth, not by doubling, once
 * it is large, and a size that would wrap is refused. */
static void test_big_files(void)
{
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (file): %s", snap_err);
    const char *path = "build/snapshot-test/chunks.snap";
    FILE *f = fopen_wb600(path);
    CHECK(f && fwrite(b.p, 1, b.n, f) == b.n && fclose(f) == 0, "test file written");
    CHECK(b.n > 10 * SNAP_READ_CHUNK, "the file spans many read chunks (%zu bytes)", b.n);
    uint8_t *got = NULL; size_t gn = 0;
    CHECK(snap_read(path, &got, &gn) && gn == b.n && !memcmp(got, b.p, b.n), "read back in chunks, byte for byte: %s", snap_err);
    CHECK(pread_max == SNAP_READ_CHUNK, "no read longer than a chunk (%u)", pread_max);
    CHECK(got && snap_apply(got, gn), "and it loads: %s", snap_err);
    free(got);
    remove(path);
    uint64_t big = gpa_total() + SNAP_DEV_BYTES_MAX + 1;
    if (big < (5ull << 30)) big = 5ull << 30;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)big) == 0, "sparse file of %llu bytes", (unsigned long long)big);
    if (fd >= 0) close(fd);
    got = NULL;
    CHECK(!snap_read(path, &got, &gn) && !got && strstr(snap_err, "larger"), "an oversized file is refused unread: %s", snap_err);
    remove(path);
    free(b.p);
    SnapBuf g = { 0 };
    CHECK(snap_reserve(&g, 1) && g.cap == 4096, "small: one page");
    CHECK(snap_reserve(&g, 100u << 20) && g.cap >= g.n && g.cap - g.n <= g.n / 8 + 1,
          "large: an eighth to spare, not double (cap %zu for %zu)", g.cap, g.n);
    size_t n0 = g.n;
    CHECK(!snap_reserve(&g, SIZE_MAX - 8) && g.n == n0 && g.p, "a size that would wrap is refused, buffer intact");
    free(g.p);
}

/* Per-vCPU state (the second Stage V increment): known, distinctive values
 * in every CpuState field, two CPUs, survive a round trip through the
 * control_stub.h stand-in cpu_state_get()/set() (a plain array - this
 * checks snap_save_cpu()/snap_load_cpu()'s own packing/unpacking and the
 * required-section bookkeeping, not the real KVM ioctl / WHP register
 * marshaling, which needs real hardware to exercise). */
static void test_cpu_state_roundtrip(void)
{
    int saved_ncpu = g_ncpu;
    g_ncpu = 2;
    struct CpuState a, b;
    memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
    for (int i = 0; i < 16; i++) { a.gpr[i] = 0x1111111111111100ull + (unsigned)i; b.gpr[i] = 0x2222222222222200ull + (unsigned)i; }
    a.rip = 0x400000; a.rflags = 0x246; b.rip = 0x500000; b.rflags = 0x202;
    a.cr0 = 0x80000011; a.cr3 = 0x1000; a.cr4 = 0x20; a.efer = 0x500;
    b.cr0 = 0x11; b.cr3 = 0x2000; b.cr4 = 0; b.efer = 0;
    for (int i = 0; i < 6; i++) {
        a.seg[i].selector = (uint16_t)(0x10 + i * 8); a.seg[i].base = 0; a.seg[i].limit = 0xFFFFFFFF; a.seg[i].attrib = 0xC093;
        b.seg[i].selector = (uint16_t)(0x20 + i * 8); b.seg[i].base = 0x1000 * (unsigned)i; b.seg[i].limit = 0xFFFF; b.seg[i].attrib = 0x809B;
    }
    a.ldtr.selector = 0; a.tr.selector = 0x28; a.tr.base = 0xF000; a.tr.limit = 0x67;
    b.ldtr.selector = 0x30; b.tr.selector = 0x38;
    a.gdtr_base = 0x1000; a.gdtr_limit = 0x37; a.idtr_base = 0x2000; a.idtr_limit = 0x7FF;
    b.gdtr_base = 0x3000; b.gdtr_limit = 0x1F; b.idtr_base = 0x4000; b.idtr_limit = 0xFFF;
    a.dr7 = 0x501; a.dr[0] = 0x401000; b.dr6 = 0xFFFF0FF0;
    a.halted = 0; b.halted = 1;
    CHECK(cpu_state_set(0, &a) && cpu_state_set(1, &b), "stub cpu_state_set for both CPUs");

    SnapBuf buf;
    CHECK(snap_build(&buf), "snap_build (2 CPUs)");
    memset(&stub_cpu[0], 0, sizeof stub_cpu[0]); memset(&stub_cpu[1], 0, sizeof stub_cpu[1]);
    CHECK(snap_apply(buf.p, buf.n), "snap_apply (2 CPUs)");
    free(buf.p);

    struct CpuState got0, got1;
    CHECK(cpu_state_get(0, &got0) && !memcmp(&got0, &a, sizeof a), "CPU 0 state round-trips");
    CHECK(cpu_state_get(1, &got1) && !memcmp(&got1, &b, sizeof b), "CPU 1 state round-trips (incl. halted)");
    g_ncpu = saved_ncpu;
}

/* A snapshot missing one CPU's section (as if it were built with more
 * CPUs than this machine now has, or truncated) must be refused, same
 * principle as the RAM/device required-section checks above. */
static void test_missing_cpu_section_refused(void)
{
    int saved_ncpu = g_ncpu;
    g_ncpu = 1;
    SnapBuf buf;
    CHECK(snap_build(&buf), "snap_build (1 CPU, for truncation)");
    g_ncpu = 2;   /* now the loader expects 2 CPU sections, the file has 1 */
    CHECK(!snap_apply(buf.p, buf.n), "a snapshot missing a CPU's section is refused");
    free(buf.p);
    g_ncpu = saved_ncpu;
}

/* Nested virtualization on a host that cannot save the guest hypervisor's
 * state (no snap_nest_ops; test_nested_snapshots() has the hosts that
 * can): a CPU with VMX (CR4.VMXE) or SVM (EFER.SVME) on is refused at
 * save - through cpu_state_get() and through the control port's per-CPU
 * states alike - and the reason names the CPU and the way out; with both
 * off again the save works. */
static void test_nested_refused(void)
{
    int saved_ncpu = g_ncpu;
    g_ncpu = 2;
    static struct CpuState c[2];
    memset(c, 0, sizeof c);
    c[0].cr0 = 0x80000011; c[0].cr4 = 0x20; c[0].efer = 0x500;
    c[1] = c[0];
    c[1].cr4 |= 1u << 13;   /* VMXE */
    CHECK(cpu_state_set(0, &c[0]) && cpu_state_set(1, &c[1]), "stub set");
    SnapBuf b = { 0 };
    CHECK(!snap_build(&b) && strstr(snap_err, "CPU 1 has VMX (CR4.VMXE) on") && strstr(snap_err, "without -nested"),
          "VMXE on CPU 1: refused (%s)", snap_err);
    CHECK(!snap_save_ex("test-nested.bin", c) && strstr(snap_err, "CPU 1 has VMX"), "the same through the control port's states");
    c[1].cr4 &= ~(1u << 13);
    c[0].efer |= 1u << 12;  /* SVME */
    CHECK(cpu_state_set(0, &c[0]) && cpu_state_set(1, &c[1]), "stub set");
    CHECK(!snap_build(&b) && strstr(snap_err, "CPU 0 has SVM (EFER.SVME) on"), "SVME on CPU 0: refused (%s)", snap_err);
    c[0].efer &= ~(1u << 12);
    CHECK(cpu_state_set(0, &c[0]), "stub set");
    CHECK(snap_build(&b), "both off again: saved (%s)", snap_err);
    free(b.p);
    remove("test-nested.bin");
    g_ncpu = saved_ncpu;
}

/* ---- Hyper-V enlightenments (-hyperv, format 6, 0.6.5) */
static int hv_get_calls, hv_set_calls, hv_set_before_cpus, hv_can = 1;
static SnapHvPart hv_set_got;
static int hv_stub_can(char *why, size_t n) { if (!hv_can) snprintf(why, n, "this host has no such call"); return hv_can; }
static int hv_stub_get(SnapHvPart *p) { hv_get_calls++; p->plat = SNAP_PLAT_NONE; p->has_time = 1; p->time = 0x1122334455667788ull; return 1; }
static int hv_stub_set(const SnapHvPart *p)
{
    hv_set_calls++;
    hv_set_got = *p;
    hv_set_before_cpus = stub_cpu[0].hv_n == 0 && stub_cpu[1].hv_n == 0;   /* no CPU's state set yet */
    return 1;
}
/* after_cpus: once per load, after every CPU's state (T22-21: the
 * reference time is checked again after the TSCs are written) */
static int hv_after_calls, hv_after_cpus_in;
static void hv_stub_after(void)
{
    hv_after_calls++;
    hv_after_cpus_in = stub_cpu[0].hv_n != 0 && stub_cpu[1].hv_n != 0;
}
static const SnapHvOps hv_stub_ops = { hv_stub_can, hv_stub_get, hv_stub_set, NULL, hv_stub_after };
static uint32_t snap_fmt_of(const SnapBuf *b) { return (uint32_t)b->p[4] | (uint32_t)b->p[5] << 8 | (uint32_t)b->p[6] << 16 | (uint32_t)b->p[7] << 24; }
static void hv_cpu_fill(struct CpuState *c, int i)
{
    memset(c, 0, sizeof *c);
    c->cr0 = 0x80000011; c->rip = 0x1000u + (unsigned)i;
    snap_hv_put(c, 0x40000000u, 0x8100000000000000ull);   /* guest OS id */
    snap_hv_put(c, 0x40000001u, 0x7F000001ull);           /* hypercall page, enabled */
    snap_hv_put(c, 0x40000021u, 0x7F001001ull);           /* reference TSC page */
    snap_hv_put(c, 0x40000080u, 1);                       /* SCONTROL */
    snap_hv_put(c, 0x40000083u, 0x7F002001ull);           /* SIMP */
    snap_hv_put(c, 0x40000090u + 2, 0x00000F2ull);        /* SINT2: vector F2h */
    snap_hv_put(c, 0x400000B0u, 0x20003ull);              /* STIMER0: enabled, periodic, SINT2 */
    snap_hv_put(c, 0x400000B1u, 100000ull);
    c->hv_blob_n[0] = c->hv_blob_n[1] = 4096; c->hv_blob_n[2] = 64;
    for (int k = 0; k < 3; k++) memset(c->hv_blob[k], 0x30 + k + i, c->hv_blob_n[k]);
}
/* Through the control port's load (ctl_snapshot()): a -hyperv load asks
 * the platform, on each CPU's thread, whether it will take the CPUs'
 * Hyper-V state before anything changes (SnapHvOps.try_cpu). A refusal
 * leaves RAM, CPUs and the machine as they were and says why. A CPU that
 * refuses its state later (partway) stops the machine as crashed, saying
 * which CPU, why, and that the file is unchanged; the same file loads
 * after a reset. */
static int hv_try_refuse, hv_try_calls;
static int hv_t_try(int cpu, const struct CpuState *s, char *why, size_t n)
{
    uint64_t v = 0;
    hv_try_calls++;
    if (hv_try_refuse && snap_hv_find(s, 0x40000001u, &v)) {
        snprintf(why, n, "CPU %d: stub says no to %llx", cpu, (unsigned long long)v);
        return 0;
    }
    return 1;
}
static const SnapHvOps hv_try_ops = { hv_stub_can, hv_stub_get, hv_stub_set, hv_t_try, hv_stub_after };
static void test_hyperv_load_try(void)
{
    int saved_ncpu = g_ncpu;
    uint32_t saved_hv = vm_opts.hyperv;
    const char *saved_dir = g_snapdir;
    g_snapdir = "build/snapshot-test";
    g_ncpu = 2;
    vm_opts.hyperv = HVF_RELAXED | HVF_VPINDEX;
    snap_hv_ops = &hv_try_ops;
    for (int i = 0; i < 2; i++) {
        memset(&stub_cpu[i], 0, sizeof stub_cpu[i]);
        stub_cpu[i].cr0 = 0x80000011; stub_cpu[i].rip = 0x2000u + (unsigned)i;
        snap_hv_put(&stub_cpu[i], 0x40000000u, 0x8100000000000000ull);
        snap_hv_put(&stub_cpu[i], 0x40000001u, 0x262003ull);   /* hypercall page, enabled and locked */
    }
    static const char nm[] = "hvtry.snap";
    char msg[1000];
    remove("build/snapshot-test/hvtry.snap");
    save_real = 1;
    ctl_pause_set(1, NULL);
    stub_cpus_pass();
    CHECK(ctl_snapshot(0, nm, strlen(nm), msg, sizeof msg), "-hyperv save through the control port: %s", msg);
    stub_cpu[0].rip = stub_cpu[1].rip = 0x9999;   /* the machine ran on after the save */
    ram[8192] ^= 0x5A;
    uint8_t was = ram[8192];
    hv_try_refuse = 1; hv_try_calls = 0;
    CHECK(!ctl_snapshot(1, nm, strlen(nm), msg, sizeof msg) &&
          !strcmp(msg, "snapshot load: CPU 0: stub says no to 262003; nothing was changed"), "a refused try: %s", msg);
    CHECK(hv_try_calls == 2 && stub_cpu[0].rip == 0x9999 && stub_cpu[1].rip == 0x9999 && ram[8192] == was && !vm_crashed,
          "each CPU was asked; CPUs and RAM unchanged, not crashed (%d calls)", hv_try_calls);
    hv_try_refuse = 0;
    stub_cpu_set_fail = 1;
    hv_after_calls = 0;
    CHECK(!ctl_snapshot(1, nm, strlen(nm), msg, sizeof msg) && !strncmp(msg, "snapshot load: CPU 1 refused its state: stub refusal of CPU 1", 61)
          && strstr(msg, "partly loaded and stopped") && strstr(msg, "the snapshot file is unchanged") && vm_crashed,
          "a CPU refusing partway: stopped, said which and why: %s", msg);
    CHECK(strstr(vm_crash_reason(), "CPU 1 refused its state") != NULL, "the crash says which CPU: %s", vm_crash_reason());
    stub_cpu_set_fail = -1;
    LOCK(); vm_crash_clear(); UNLOCK();   /* what a reset does to the crash (the rest of a reset: not here) */
    ctl_pause_set(1, NULL);
    stub_cpus_pass();
    CHECK(hv_after_calls == 0, "a load refused partway: no after_cpus (%d)", hv_after_calls);
    CHECK(ctl_snapshot(1, nm, strlen(nm), msg, sizeof msg) && stub_cpu[0].rip == 0x2000 && stub_cpu[1].rip == 0x2001,
          "after a reset the same file loads: %s", msg);
    CHECK(hv_after_calls == 1 && hv_after_cpus_in, "through the control port: after_cpus once, after every CPU (%d %d)",
          hv_after_calls, hv_after_cpus_in);
    ctl_pause_set(0, NULL);
    stub_cpus_pass();
    remove("build/snapshot-test/hvtry.snap");
    save_real = 0;
    snap_hv_ops = NULL;
    vm_opts.hyperv = saved_hv;
    g_snapdir = saved_dir;
    g_ncpu = saved_ncpu;
}
static void test_hyperv_snapshots(void)
{
    int saved_ncpu = g_ncpu;
    uint32_t saved_hv = vm_opts.hyperv;
    g_ncpu = 2;
    static struct CpuState c[2], got[2];
    hv_cpu_fill(&c[0], 0); hv_cpu_fill(&c[1], 1);
    cpu_state_set(0, &c[0]); cpu_state_set(1, &c[1]);
    SnapBuf b = { 0 };
    /* without -hyperv: format 5, the Hyper-V part not written, loads */
    vm_opts.hyperv = 0;
    CHECK(snap_build(&b) && snap_fmt_of(&b) == 5, "no -hyperv: format 5 (%s)", snap_err);
    SnapBuf plain = b;
    vm_opts.hyperv = HVF_RELAXED | HVF_VPINDEX | HVF_TIME | HVF_SYNIC | HVF_STIMER;
    snap_hv_ops = NULL;
    CHECK(!snap_can_save() && strstr(snap_err, "-hyperv") && strstr(snap_err, "cannot save"), "no platform support: snapshot check refuses (%s)", snap_err);
    CHECK(!snap_build(&b), "and so does save");
    snap_hv_ops = &hv_stub_ops;
    hv_can = 0;
    CHECK(!snap_can_save() && strstr(snap_err, "this host has no such call"), "the platform's reason is passed on (%s)", snap_err);
    hv_can = 1;
    CHECK(snap_can_save(), "with the platform's support: snapshot check says possible (%s)", snap_err);
    hv_get_calls = 0;
    CHECK(snap_build(&b) && snap_fmt_of(&b) == 6 && hv_get_calls == 1, "-hyperv: format 6, reference time read once (%s)", snap_err);
    /* load: the reference time first, then the CPUs, each byte for byte */
    memset(stub_cpu, 0, 2 * sizeof stub_cpu[0]);
    hv_set_calls = 0; hv_after_calls = 0; hv_after_cpus_in = 0;
    CHECK(snap_apply(b.p, b.n), "format 6 loads with the same features (%s)", snap_err);
    CHECK(hv_after_calls == 1 && hv_after_cpus_in, "after_cpus once, after every CPU's state (%d %d)", hv_after_calls, hv_after_cpus_in);
    CHECK(hv_set_calls == 1 && hv_set_before_cpus && hv_set_got.has_time && hv_set_got.time == 0x1122334455667788ull,
          "the reference time is set once, before any CPU's state (%d %d)", hv_set_calls, hv_set_before_cpus);
    cpu_state_get(0, &got[0]); cpu_state_get(1, &got[1]);
    CHECK(!memcmp(&got[0], &c[0], sizeof c[0]) && !memcmp(&got[1], &c[1], sizeof c[1]), "each CPU's Hyper-V MSRs and blocks round-trip");
    /* refusals; each changes nothing */
    ram[4096] = 0xA5;
    vm_opts.hyperv = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "taken with Hyper-V enlightenments on"), "format 6 without -hyperv: refused (%s)", snap_err);
    vm_opts.hyperv = HVF_RELAXED | HVF_VPINDEX | HVF_TIME | HVF_SYNIC | HVF_STIMER;
    CHECK(!snap_apply(plain.p, plain.n) && strstr(snap_err, "taken without Hyper-V"), "format 5 with -hyperv: refused (%s)", snap_err);
    vm_opts.hyperv |= HVF_RUNTIME;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "differ") && strstr(snap_err, "-hyperv relaxed,vpindex,time,synic,stimer)")
          && strstr(snap_err, "(relaxed,vpindex,runtime,time,synic,stimer)"), "another feature list: refused, both named (%s)", snap_err);
    vm_opts.hyperv &= ~(uint32_t)HVF_RUNTIME;
    snap_hv_ops = NULL;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "cannot restore"), "a host without the support: refused (%s)", snap_err);
    snap_hv_ops = &hv_stub_ops;
    b.p[4] = 8;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "format 8"), "a newer format: refused (%s)", snap_err);
    b.p[4] = 6;
    hv_set_calls = 0;
    for (size_t cut = 1; cut < 30000 && cut < b.n - SNAP_RAM_AT; cut += 997)
        CHECK(!snap_apply(b.p, b.n - cut), "format 6 cut by %zu bytes: refused", cut);
    CHECK(hv_set_calls == 0 && ram[4096] == 0xA5, "no refused file set the reference time or RAM");
    free(b.p);
    /* values the guest could not have written: refused at load (untrusted file) */
    static const struct { uint32_t idx; uint64_t v; const char *what; } badv[] = {
        { 0x40000090u, 0x5, "an unmasked SINT with vector 5" },
        { 0x40000091u, 1ull << 19, "a SINT reserved bit" },
        { 0x40000083u, 0x7F002003ull, "a SIMP reserved bit" },
        { 0x40000001u, 1ull << 60, "a hypercall page above 2^52" },
        { 0x400000B2u, 1ull << 12, "a direct-mode timer without stimer-direct" },
        { 0x40000073u, 0x1000, "VP assist without vapic" },
        { 0x40000002u, 0, "VP_INDEX (not kept)" },
        { 0x12345678u, 0, "an unknown MSR" },
    };
    for (size_t k = 0; k < sizeof badv / sizeof badv[0]; k++) {
        struct CpuState x = c[1];
        uint32_t j = 0;
        while (j < x.hv_n && x.hv_idx[j] != badv[k].idx) j++;
        if (j < x.hv_n) x.hv_val[j] = badv[k].v;   /* one the CPU has: its value */
        else snap_hv_put(&x, badv[k].idx, badv[k].v);
        cpu_state_set(1, &x);
        CHECK(snap_build(&b), "build (%s)", badv[k].what);
        CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "Hyper-V state is damaged"), "%s: refused (%s)", badv[k].what, snap_err);
        free(b.p);
    }
    struct CpuState x = c[1];
    snap_hv_put(&x, 0x40000080u, 0);   /* an MSR twice */
    cpu_state_set(1, &x);
    CHECK(snap_build(&b) && !snap_apply(b.p, b.n), "an MSR twice: refused");
    free(b.p);
    x = c[1]; x.hv_blob_n[0] = 100;    /* a SynIC page not 4 KB */
    cpu_state_set(1, &x);
    CHECK(snap_build(&b) && !snap_apply(b.p, b.n) && strstr(snap_err, "block 0"), "a 100-byte message page: refused (%s)", snap_err);
    free(b.p);
    x = c[1]; x.plat = SNAP_PLAT_KVM;  /* KVM keeps no blocks of the hypervisor's */
    cpu_state_set(1, &x);
    CHECK(snap_build(&b) && !snap_apply(b.p, b.n), "blocks in a KVM snapshot: refused");
    free(b.p);
    CHECK(ram[4096] == 0xA5, "no refused file changed RAM");
    free(plain.p);
    memset(stub_cpu, 0, 2 * sizeof stub_cpu[0]);
    snap_hv_ops = NULL;
    vm_opts.hyperv = saved_hv;
    g_ncpu = saved_ncpu;
}

/* ---- nested virtualization: a hypervisor running in the guest (format 7, 0.6.5) */
static int nest_can = 1;
static int nest_stub_can(char *why, size_t n) { if (!nest_can) snprintf(why, n, "this host has no nested call"); return nest_can; }
static const SnapNestOps nest_stub_ops = { nest_stub_can, NULL };
/* struct kvm_nested_state's header: flags, format, size (+ data bytes) */
static void nest_kvm(struct CpuState *c, uint16_t flags, uint16_t fmt, uint32_t n)
{
    memset(c->nest, 0, sizeof c->nest);
    c->nest[0] = (uint8_t)flags; c->nest[1] = (uint8_t)(flags >> 8);
    c->nest[2] = (uint8_t)fmt;   c->nest[3] = (uint8_t)(fmt >> 8);
    for (int k = 0; k < 4; k++) c->nest[4 + k] = (uint8_t)(n >> (8 * k));
    if (fmt == 0) memset(c->nest + 8, 0xFF, 16);   /* VMX: vmxon_pa, vmcs12_pa = -1 */
    for (uint32_t k = 128; k < n; k++) c->nest[k] = (uint8_t)(k * 7);
    c->nest_n = n;
}
static void test_nested_snapshots(void)
{
    int saved_ncpu = g_ncpu, saved_nested = vm_opts.nested;
    uint32_t saved_hv = vm_opts.hyperv;
    g_ncpu = 2;
    static struct CpuState c[2], got[2], x;
    memset(c, 0, sizeof c);
    for (int i = 0; i < 2; i++) { c[i].cr0 = 0x80000011; c[i].rip = 0x2000u + (unsigned)i; c[i].plat = SNAP_PLAT_KVM; }
    c[0].efer = 0x1500;                     /* SVME: an idle guest hypervisor */
    nest_kvm(&c[0], 0x100, 1, 128);         /* GIF set, SVM, header only */
    snap_nx_put(&c[0], 0xC0010117u, 0x11000);
    snap_nx_put(&c[1], 0xC0010117u, 0);
    cpu_state_set(0, &c[0]); cpu_state_set(1, &c[1]);
    vm_opts.nested = 1;
    snap_nest_ops = &nest_stub_ops;
    SnapBuf b = { 0 };
    CHECK(snap_build(&b) && snap_fmt_of(&b) == 7, "SVM on with its state: format 7 (%s)", snap_err);
    memset(stub_cpu, 0, 2 * sizeof stub_cpu[0]);
    CHECK(snap_apply(b.p, b.n), "format 7 loads with -nested (%s)", snap_err);
    cpu_state_get(0, &got[0]); cpu_state_get(1, &got[1]);
    CHECK(!memcmp(&got[0], &c[0], sizeof c[0]) && !memcmp(&got[1], &c[1], sizeof c[1]), "the nested MSRs and block round-trip");
    /* the control port's check pass hands every CPU's state over (the trial needs it) */
    static struct CpuState out[2];
    memset(out, 0, sizeof out);
    CHECK(snap_apply_ex(b.p, b.n, 0, out) && out[0].nest_n == 128 && !memcmp(&out[0], &c[0], sizeof c[0]),
          "the check pass gives the CPUs' states to the caller");
    /* refusals; each changes nothing */
    ram[4096] = 0xA5;
    vm_opts.nested = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "start it with -nested"), "without -nested: refused (%s)", snap_err);
    vm_opts.nested = 1;
    snap_nest_ops = NULL;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "cannot set that state"), "a host that cannot: refused (%s)", snap_err);
    snap_nest_ops = &nest_stub_ops;
    for (size_t cut = 1; cut < 20000 && cut < b.n - SNAP_RAM_AT; cut += 499)
        CHECK(!snap_apply(b.p, b.n - cut), "format 7 cut by %zu bytes: refused", cut);
    free(b.p);
    /* nothing nested: formats 5 and 6 as before (older vslops read them) */
    x = c[0]; x.efer = 0x500; x.nest_n = 0;
    cpu_state_set(0, &x);
    CHECK(snap_build(&b) && snap_fmt_of(&b) == 5, "no guest hypervisor: format 5 (%s)", snap_err);
    free(b.p);
    /* VMX or SVM on and the host gave no state: the save is refused with the host's reason */
    x = c[0]; x.nest_n = 0;
    cpu_state_set(0, &x);
    nest_can = 0;
    CHECK(!snap_build(&b) && strstr(snap_err, "CPU 0 has SVM (EFER.SVME) on") && strstr(snap_err, "this host has no nested call"),
          "SVM on, no state: refused with the host's reason (%s)", snap_err);
    nest_can = 1;
    /* a nested guest running on an Intel CPU shows its own CR4 (VMXE off): the state alone makes it format 7 */
    x = c[0]; x.efer = 0x500; nest_kvm(&x, 0x1, 0, 128 + 4096);
    x.nest[8] = 0; x.nest[9] = 0x30;        /* vmxon_pa 3000h */
    for (int k = 10; k < 16; k++) x.nest[k] = 0;
    cpu_state_set(0, &x);
    CHECK(snap_build(&b) && snap_fmt_of(&b) == 7 && snap_apply(b.p, b.n), "VMX guest mode, VMXE not shown: format 7, loads (%s)", snap_err);
    free(b.p);
    /* with -hyperv: HYV0, the Hyper-V part and then the nested part; the -hyperv setting must agree */
    snap_hv_ops = &hv_stub_ops;
    vm_opts.hyperv = HVF_RELAXED | HVF_VPINDEX | HVF_TIME | HVF_SYNIC | HVF_STIMER;
    hv_cpu_fill(&x, 0); x.plat = SNAP_PLAT_WHP; x.efer = 0x1500;
    memset(x.nest, 0, sizeof x.nest); x.nest_n = 8192; x.nest[0] = 1; x.nest[4] = 0x5;   /* WHP: SVM, GuestMode + HostSaveGpaValid */
    static struct CpuState y;
    y = x; y.efer = 0x500; y.nest_n = 0; memset(y.nest, 0, sizeof y.nest); y.rip++;
    cpu_state_set(0, &x); cpu_state_set(1, &y);
    CHECK(snap_build(&b) && snap_fmt_of(&b) == 7, "-hyperv and a guest hypervisor: format 7 (%s)", snap_err);
    memset(stub_cpu, 0, 2 * sizeof stub_cpu[0]);
    CHECK(snap_apply(b.p, b.n), "loads with the same -hyperv (%s)", snap_err);
    cpu_state_get(0, &got[0]); cpu_state_get(1, &got[1]);
    CHECK(!memcmp(&got[0], &x, sizeof x) && !memcmp(&got[1], &y, sizeof y), "Hyper-V and nested parts both round-trip");
    vm_opts.hyperv = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "taken with Hyper-V enlightenments on"), "without -hyperv: refused (%s)", snap_err);
    SnapBuf nohv;
    cpu_state_set(0, &c[0]); cpu_state_set(1, &c[1]);
    CHECK(snap_build(&nohv) && snap_fmt_of(&nohv) == 7, "format 7 without -hyperv (%s)", snap_err);
    vm_opts.hyperv = HVF_RELAXED | HVF_VPINDEX | HVF_TIME | HVF_SYNIC | HVF_STIMER;
    CHECK(!snap_apply(nohv.p, nohv.n) && strstr(snap_err, "taken without Hyper-V"), "into a -hyperv VM: refused (%s)", snap_err);
    free(nohv.p);
    free(b.p);
    vm_opts.hyperv = 0;
    snap_hv_ops = NULL;
    CHECK(ram[4096] == 0xA5, "no refused file changed RAM");
    /* hostile nested parts (an untrusted file): snap_nest_check() on each, and one through a whole file */
    static const struct { uint16_t flags, fmt; uint32_t n, size; uint64_t efer; const char *what; } kb[] = {
        { 0x100, 1, 128, 0, 0x1500, NULL },                   /* fine: SVM idle */
        { 0x103, 1, 128 + 4096, 0, 0x1500, NULL },            /* fine: SVM, nested guest, run pending */
        { 0x100, 1, 128, 0, 0x500, "SVM state with SVME off" },
        { 0x200, 1, 128, 0, 0x1500, "an unknown flag" },
        { 0x102, 1, 128, 0, 0x1500, "run pending outside guest mode" },
        { 0x100, 1, 200, 0, 0x1500, "an odd size" },
        { 0x100, 1, 128 + 8192, 0, 0x1500, "SVM with two pages" },
        { 0x100, 1, 128, 4096, 0x1500, "a size field that differs" },
        { 0x000, 2, 128, 0, 0x1500, "an unknown format" },
        { 0x001, 0, 128, 0, 0x500, "VMX guest mode without VMX operation" },
        { 0x100, 0, 128, 0, 0x500, "GIF on VMX" },
        { 0x000, 1, 100, 0, 0x1500, "shorter than the header" },
    };
    for (size_t k = 0; k < sizeof kb / sizeof kb[0]; k++) {
        x = c[0]; x.efer = kb[k].efer;
        nest_kvm(&x, kb[k].flags, kb[k].fmt, kb[k].n);
        if (kb[k].size) for (int j = 0; j < 4; j++) x.nest[4 + j] = (uint8_t)(kb[k].size >> (8 * j));
        int r = snap_nest_check(0, &x);
        if (kb[k].what) CHECK(!r && strstr(snap_err, "damaged"), "KVM block, %s: refused (%s)", kb[k].what, snap_err);
        else CHECK(r, "KVM block %zu: accepted (%s)", k, snap_err);
    }
    x = c[0]; x.plat = SNAP_PLAT_WHP; x.nest_n = 8192; memset(x.nest, 0, 16);
    x.nest[0] = 0; x.nest[4] = 0x3F;  CHECK(snap_nest_check(0, &x), "WHP VMX block, 6 flags: accepted (%s)", snap_err);
    x.nest[4] = 0x40;                 CHECK(!snap_nest_check(0, &x), "WHP VMX block, a reserved flag: refused");
    x.nest[0] = 1; x.nest[4] = 0x10;  CHECK(!snap_nest_check(0, &x), "WHP SVM block, a reserved flag: refused");
    x.nest[0] = 2; x.nest[4] = 0;     CHECK(!snap_nest_check(0, &x), "WHP block, an unknown vendor: refused");
    x.nest[0] = 1; x.nest_n = 4096;   CHECK(!snap_nest_check(0, &x), "WHP block of 4 KB: refused");
    x = c[0]; x.plat = SNAP_PLAT_NONE; CHECK(!snap_nest_check(0, &x), "a block from no platform: refused");
    x = c[0]; x.nest_n = 0;           CHECK(!snap_nest_check(0, &x) && strstr(snap_err, "no state of its hypervisor"), "SVM on, no block: refused (%s)", snap_err);
    static const struct { uint32_t idx; uint64_t v; const char *what; } nb[] = {
        { 0xC0010117u, 0x11001, "VM_HSAVE_PA not a page" },
        { 0xC0010117u, 1ull << 52, "VM_HSAVE_PA above 2^52" },
        { 0xC0010114u, 0x20, "a VM_CR reserved bit" },
        { 0x480, 0, "a VMX capability MSR (not kept)" },
        { 0x3A, 5, NULL },
    };
    for (size_t k = 0; k < sizeof nb / sizeof nb[0]; k++) {
        x = c[0]; x.nx_n = 0;
        snap_nx_put(&x, nb[k].idx, nb[k].v);
        int r = snap_nest_check(0, &x);
        if (nb[k].what) CHECK(!r && strstr(snap_err, "damaged"), "%s: refused (%s)", nb[k].what, snap_err);
        else CHECK(r, "FEATURE_CONTROL: accepted (%s)", snap_err);
    }
    x = c[0]; snap_nx_put(&x, 0xC0010117u, 0x12000);
    CHECK(!snap_nest_check(0, &x), "an MSR twice: refused");
    cpu_state_set(0, &x);                   /* and through a whole file: refused at load, RAM unchanged */
    CHECK(snap_build(&b) && !snap_apply(b.p, b.n) && strstr(snap_err, "nested virtualization state is damaged") && ram[4096] == 0xA5,
          "a file with an MSR twice: refused, nothing changed (%s)", snap_err);
    free(b.p);
    x = c[0]; nest_kvm(&x, 0x100, 1, 128); x.nest[4] = 0x81;   /* the size field */
    cpu_state_set(0, &x);
    CHECK(snap_build(&b) && !snap_apply(b.p, b.n) && ram[4096] == 0xA5, "a file with a bad block: refused (%s)", snap_err);
    free(b.p);
    memset(stub_cpu, 0, 2 * sizeof stub_cpu[0]);
    snap_nest_ops = NULL;
    vm_opts.nested = saved_nested;
    vm_opts.hyperv = saved_hv;
    g_ncpu = saved_ncpu;
}

/* ---- third increment (2026-12-18): every later device module, the rest
 * of the CPU, the two-pass load, the save-time refusals. */

/* T22-21: XSS and the CET MSRs are kept (a fresh partition has them 0),
 * XSS with room for the shadow-stack pointer's entry besides. */
static void test_msr_list(void)
{
    int xss = 0, cet = 0;
    for (int i = 0; i < SNAP_NMSRS; i++) {
        xss += SNAP_MSRS[i] == 0xDA0;
        cet += SNAP_MSRS[i] == 0x6A0 || SNAP_MSRS[i] == 0x6A2 || (SNAP_MSRS[i] >= 0x6A4 && SNAP_MSRS[i] <= 0x6A8);
        for (int k = 0; k < i; k++) CHECK(SNAP_MSRS[k] != SNAP_MSRS[i], "MSR %x listed twice", SNAP_MSRS[i]);
        CHECK(SNAP_MSRS[i] != SNAP_MSR_SSP, "the SSP index is no MSR to read");
    }
    CHECK(xss == 1 && cet == 7, "XSS and the CET MSRs are kept (%d %d)", xss, cet);
    CHECK(SNAP_NMSRS + 1 <= SNAP_MSR_MAX, "the list and SSP fit (%d)", SNAP_NMSRS);
}
/* The extended CpuState fields (MSRs, XSAVE, local APIC, events) survive
 * the format byte for byte. */
static void test_cpu_ext_roundtrip(void)
{
    int saved_ncpu = g_ncpu;
    g_ncpu = 1;
    static struct CpuState a, got;
    memset(&a, 0, sizeof a);
    a.rip = 0xFFF0; a.rflags = 2; a.cr0 = 0x60000010;
    a.plat = SNAP_PLAT_NONE;
    a.xcr0 = 7;
    for (int i = 0; i < SNAP_NMSRS; i++) snap_msr_add(&a, SNAP_MSRS[i], 0xA5A5000000000000ull + (unsigned)i);
    a.lapic_n = 1024; for (uint32_t i = 0; i < a.lapic_n; i++) a.lapic[i] = (uint8_t)(i * 7);
    a.xsave_n = 4096; for (uint32_t i = 0; i < a.xsave_n; i++) a.xsave[i] = (uint8_t)(i * 13 + 1);
    for (int i = 0; i < 18; i++) snap_ev_put(&a, 0x100u + (unsigned)i);
    CHECK(cpu_state_set(0, &a), "stub set");
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (cpu ext): %s", snap_err);
    memset(&stub_cpu[0], 0, sizeof stub_cpu[0]);
    CHECK(snap_apply(b.p, b.n), "snap_apply (cpu ext): %s", snap_err);
    free(b.p);
    CHECK(cpu_state_get(0, &got) && !memcmp(&got, &a, sizeof a), "MSRs, XSAVE, LAPIC, events round-trip");
    uint64_t v = 0;
    CHECK(snap_msr_find(&got, 0x10, &v) && v == 0xA5A5000000000000ull, "TSC found first");
    uint32_t at = 0;
    CHECK(snap_ev_get(&got, &at) == 0x100 && at == 8, "ev[] reads back in order");
    g_ncpu = saved_ncpu;
}

/* Known values in every later device module, wiped, loaded back. */
static void test_devices_roundtrip(void)
{
    ioa.id = 3; ioa.sel = 0x12; ioa.redir[5] = 0x00000000000080A5ull; ioa.level = 0x20;
    pm1_en = 0x0121; gpe_en = 0x4;
    fw_sel = 0x19; fw_off = 77;
    vga.reg[DISPI_XRES] = 1024; vga.seq[2] = 0x0F; vga.misc = 0x67; vga.pel_mask = 0xFE;
    if (vga.fb) { vga.fb[0] = 0x11; vga.fb[123456] = 0x22; }
    crtc[0x0E] = 0x01; crtc[0x0F] = 0x40; crtc_idx = 0x0F; vga_mode = 0x13; dac[5][1] = 0x2A;
    mh_seg = 0x1234; mh_off = 0x5678;
    ata_ch[0].d[0].nsect = 0x42; ata_ch[1].bm_prd = 0x9000; ata_ch[0].ctl = 0x02;
    int pfn = -1;
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].dev == 1 && pci_fns[i].fn == 3) pfn = i;   /* the PM function */
    CHECK(pfn >= 0, "the stub machine has PCI function 01.3");
    if (pfn >= 0) { pci_fns[pfn].cfg[0x40] = 0x01; pci_fns[pfn].cfg[0x41] = 0xC0; pci_fns[pfn].cfg[0x80] = 1; }
    uint64_t vns_before = pm_vns();

    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (devices): %s", snap_err);
    memset(&ioa, 0, sizeof ioa);
    pm1_en = gpe_en = 0; fw_sel = 0; fw_off = 0;
    vga.reg[DISPI_XRES] = 0; vga.seq[2] = 0; vga.misc = 0; vga.pel_mask = 0;
    if (vga.fb) { vga.fb[0] = 0; vga.fb[123456] = 0; vga.fb[VGA_FB_SIZE - 1] = 0x77; }
    memset(crtc, 0, sizeof crtc); crtc_idx = 0; vga_mode = 3; dac[5][1] = 0;
    mh_seg = mh_off = 0;
    ata_ch[0].d[0].nsect = 0; ata_ch[1].bm_prd = 0; ata_ch[0].ctl = 0;
    if (pfn >= 0) { pci_fns[pfn].cfg[0x40] = 0x01; pci_fns[pfn].cfg[0x41] = 0; pci_fns[pfn].cfg[0x80] = 0; }
    stub_now += 3000000000ull;   /* 3 s on disk */
    CHECK(snap_apply(b.p, b.n), "snap_apply (devices): %s", snap_err);
    free(b.p);

    CHECK(ioa.id == 3 && ioa.sel == 0x12 && ioa.redir[5] == 0x80A5 && ioa.level == 0x20, "I/O APIC restored");
    CHECK(pm1_en == 0x0121 && gpe_en == 4, "PM registers restored");
    CHECK(pm_vns() - vns_before < 100000000ull, "PM timer continues from the save, not 3 s later (%llu ns)",
          (unsigned long long)(pm_vns() - vns_before));
    CHECK(pfn < 0 || (pci_fns[pfn].cfg[0x41] == 0xC0 && pci_fns[pfn].cfg[0x80] == 1), "PCI config restored");
    CHECK(pm_base() == 0xC000, "PCI hook ran: PM block moved to C000h (got %04x)", pm_base());
    CHECK(fw_sel == 0x19 && fw_off == 77, "fw_cfg selector restored");
    CHECK(vga.reg[DISPI_XRES] == 1024 && vga.seq[2] == 0x0F && vga.misc == 0x67 && vga.pel_mask == 0xFE, "VGA registers restored");
    CHECK(!vga.fb || (vga.fb[0] == 0x11 && vga.fb[123456] == 0x22 && vga.fb[VGA_FB_SIZE - 1] == 0), "framebuffer restored, tail cleared");
    CHECK(crtc[0x0E] == 1 && crtc[0x0F] == 0x40 && crtc_idx == 0x0F && vga_mode == 0x13 && dac[5][1] == 0x2A, "BIOS video state restored");
    CHECK(mh_seg == 0x1234 && mh_off == 0x5678, "INT 33h handler restored");
    CHECK(ata_ch[0].d[0].nsect == 0x42 && ata_ch[1].bm_prd == 0x9000 && ata_ch[0].ctl == 2, "IDE registers restored");
}

/* -bios-vars: the UEFI variable store and the flash's command state go into
 * the snapshot; a load brings them back and marks the store unsaved (FILE
 * follows); a snapshot taken with the store refused on a machine without. */
static void test_fwvars_roundtrip(void)
{
    static uint8_t store[8192];
    memset(store, 0xFF, sizeof store);
    store[100] = 0x42; store[8191] = 0x24;
    fw_vars = store; fw_flash_len = sizeof store;
    pflash_init(&fw_flash, fw_vars, fw_flash_len);
    fw_flash.cmd = 0x70; fw_flash.status = 0x80;
    fw_vars_first = fw_vars_last = 0;
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (UEFI variables): %s", snap_err);
    store[100] = 0x00; store[8191] = 0x00; store[5000] = 0x11;   /* the guest wrote on after the snapshot */
    fw_flash.cmd = 0xFF;
    CHECK(snap_apply(b.p, b.n), "snap_apply (UEFI variables): %s", snap_err);
    CHECK(store[100] == 0x42 && store[8191] == 0x24 && store[5000] == 0xFF, "the variable store rolled back with the machine");
    CHECK(fw_flash.cmd == 0x70 && fw_flash.status == 0x80, "the flash's command state restored");
    CHECK(fw_vars_first != 0, "the store is marked unsaved: -bios-vars FILE follows");
    /* another firmware: a store of another size */
    fw_flash_len = 4096;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "another firmware"), "another store size refused: %s", snap_err);
    /* this machine without -bios-vars */
    fw_flash_len = 0; fw_vars = NULL;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-bios-vars"), "taken with -bios-vars, loaded without: refused: %s", snap_err);
    free(b.p);
    fw_vars_first = fw_vars_last = 0;
}

/* A busy disk, an active shared folder: refused at save, with a reason. */
static void test_save_refusals(void)
{
    SnapBuf b = { 0 };
    ata_ch[0].xfer = X_IN;
    CHECK(!snap_build(&b) && strstr(snap_err, "IDE"), "IDE transfer in flight refused: %s", snap_err);
    ata_ch[0].xfer = X_NONE;
    ata_ch[1].dma = 1;
    CHECK(!snap_build(&b) && strstr(snap_err, "IDE"), "IDE DMA waiting refused: %s", snap_err);
    ata_ch[1].dma = 0;
    static VfsShare sh;
    memset(&sh, 0, sizeof sh);
    strcpy(sh.tag, "work"); sh.v.status = 0x0F;
    vfs_shares[0] = &sh; vfs_nshares = 1;
    CHECK(snap_build(&b), "active virtio-fs share saved (0.4.3; its open files: test_virtiofs.c): %s", snap_err);
    free(b.p); b.p = NULL; b.n = b.cap = 0;
    sh.v.status = 0;
    CHECK(snap_build(&b), "idle virtio-fs share allowed: %s", snap_err);
    free(b.p);
    vfs_shares[0] = NULL; vfs_nshares = 0;
    stub_path_exists = 1;
    CHECK(!snap_save("exists.bin") && strstr(snap_err, "exists"), "an existing file is never replaced: %s", snap_err);
    stub_path_exists = 0;
}

/* Wrong machine: refused in the checking pass, so nothing changes - not
 * the RAM (the first section), not a device. */
static void test_mismatch_changes_nothing(void)
{
    ram[100] = 0x5A; pic_m.imr = 0x3C;
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (mismatch): %s", snap_err);
    ram[100] = 0x00; pic_m.imr = 0xFF;
    g_usb = !g_usb;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-usb"), "a different -usb is refused: %s", snap_err);
    g_usb = !g_usb;
    hd.present = 1; hd.nsec = 1000; hd.ssz = 512;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-hda"), "a disk that was not there is refused: %s", snap_err);
    hd.present = 0;
    CHECK(ram[100] == 0 && pic_m.imr == 0xFF, "nothing applied by a refused load");
    /* damaged at the very end (a CPU section cut): still nothing applied */
    CHECK(!snap_apply(b.p, b.n - 3), "cut file refused");
    CHECK(ram[100] == 0 && pic_m.imr == 0xFF, "nothing applied by a damaged file");
    /* a section twice */
    CHECK(snap_apply(b.p, b.n) && ram[100] == 0x5A && pic_m.imr == 0x3C, "the good file applies");
    free(b.p);
}

/* Random damage to a valid snapshot: refused or applied, never a crash or
 * an out-of-bounds access (ASan/UBSan in tests/test_snapshot.sh). */
static void test_mutations(void)
{
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (mutations): %s", snap_err);
    uint8_t *m = (uint8_t *)malloc(b.n);
    uint32_t x = 12345;
    int refused = 0, n = 0;
    size_t hdr = 4 + 4 + 4 + 8 + 4 + 8 + (size_t)gpa_total();   /* past RAM: the device and CPU sections */
    for (int it = 0; it < 3000; it++) {
        memcpy(m, b.p, b.n);
#define XS() (x ^= x << 13, x ^= x >> 17, x ^= x << 5, x)   /* xorshift32: an LCG's low bits repeat */
        int flips = 1 + (int)(XS() % 4);
        for (int k = 0; k < flips; k++) {
            size_t at = hdr + XS() % (b.n - hdr);
            m[at] ^= (uint8_t)(1u << (XS() & 7));
        }
        size_t len = (XS() & 7) == 0 ? hdr + XS() % (b.n - hdr) : b.n;   /* sometimes cut too */
        refused += !snap_apply(m, len);
        n++;
    }
    CHECK(n == 3000 && refused > 300, "3000 damaged files survived (%d refused)", refused);
    printf("mutations: %d of %d refused\n", refused, n);
    free(m);
    /* the machine still takes the good one afterwards */
    CHECK(snap_apply(b.p, b.n), "good file after the damaged ones: %s", snap_err);
    free(b.p);
}

/* virtio-gpu with live resources: pixels, backing list, scanout, cursor. */
static void test_vgpu_roundtrip(void)
{
    if (!g_vga_virtio) { CHECK(1, "no virtio-gpu in this build's default"); return; }
    VgpuRes *r = &vgpu.res[7];
    memset(r, 0, sizeof *r);
    CHECK(vgpu_format(2, r), "format 2 known");   /* B8G8R8X8 */
    r->id = 42; r->fmt = 2; r->w = 16; r->h = 8;
    r->px = (uint8_t *)malloc(16 * 8 * 4);
    for (int i = 0; i < 16 * 8 * 4; i++) r->px[i] = (uint8_t)(i * 3);
    r->back = (VgpuSeg *)malloc(2 * sizeof *r->back);
    r->back[0] = (VgpuSeg){ 0x10000, 0, 256 }; r->back[1] = (VgpuSeg){ 0x20000, 256, 256 };
    r->nback = 2; r->back_len = 512;
    vgpu.mem_used = 16 * 8 * 4 + 2 * sizeof(VgpuSeg);
    vgpu.so[0].res = 42; vgpu.so[0].w = 16; vgpu.so[0].h = 8;
    vgpu.cur_on = 1; vgpu.cur_px[3] = 0xFF112233; vgpu.cur_x = 100; vgpu.cur_y = -5;
    vgpu.v.status = 0x0F; vgpu.v.q[0].desc = 0x30000; vgpu.v.q[0].last_avail = 9;
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (vgpu): %s", snap_err);
    vgpu_free(r);
    vgpu.cur_on = 0; vgpu.cur_px[3] = 0; vgpu.cur_x = vgpu.cur_y = 0;
    vgpu.v.status = 0; vgpu.v.q[0].desc = 0; vgpu.v.q[0].last_avail = 0;
    CHECK(vgpu.mem_used == 0, "freed");
    CHECK(snap_apply(b.p, b.n), "snap_apply (vgpu): %s", snap_err);
    r = &vgpu.res[7];
    int px_ok = r->px != NULL;
    for (int i = 0; px_ok && i < 16 * 8 * 4; i++) px_ok = r->px[i] == (uint8_t)(i * 3);
    CHECK(r->id == 42 && r->w == 16 && r->h == 8 && px_ok, "resource and its pixels restored");
    CHECK(r->nback == 2 && r->back && r->back[1].addr == 0x20000 && r->back[1].start == 256 && r->back_len == 512, "backing restored");
    CHECK(vgpu.so[0].res == 42 && vgpu.cur_on && vgpu.cur_px[3] == 0xFF112233 && vgpu.cur_x == 100 && vgpu.cur_y == -5, "scanout and cursor restored");
    CHECK(vgpu.v.status == 0x0F && vgpu.v.q[0].desc == 0x30000 && vgpu.v.q[0].last_avail == 9, "virtio transport restored");
    CHECK(vgpu.mem_used == 16 * 8 * 4 + 2 * sizeof(VgpuSeg), "memory accounted: %llu", (unsigned long long)vgpu.mem_used);
    /* a backing that points outside guest RAM: refused, nothing changed */
    size_t at = 0;
    for (size_t i = 0; i + 20 <= b.n; i++) {   /* the second segment: addr 0x20000, start 256, len 256 */
        uint64_t q, st; uint32_t ln;
        memcpy(&q, b.p + i, 8); memcpy(&st, b.p + i + 8, 8); memcpy(&ln, b.p + i + 16, 4);
        if (q == 0x20000 && st == 256 && ln == 256) { at = i; break; }
    }
    CHECK(at != 0, "found the backing address in the file");
    if (at) {
        uint64_t far = 0x7FFFFFFF0000ull; memcpy(b.p + at, &far, 8);
        vgpu.cur_x = 7;
        CHECK(!snap_apply(b.p, b.n), "a backing outside RAM is refused");
        CHECK(vgpu.cur_x == 7 && vgpu.res[7].id == 42, "and nothing was applied");
    }
    free(b.p);
    vgpu_free(&vgpu.res[7]);
    vgpu.v.status = 0; vgpu.cur_on = 0;
}

/* Network cards (0.3): a running virtio-net card and a second card
 * (-nic) are saved and come back; a machine with other cards, or a
 * snapshot from before VNT0 on a virtio-net machine, is refused. */
static void test_vnet_roundtrip(void)
{
    static PciFn fake;
    int saved_net = g_net, saved_virt = g_net_virtio;
    g_net = 1; g_net_virtio = 1;
    vn.v.pci = &fake; vn.v.nq = 2;
    vn.v.q[0].max_size = vn.v.q[1].max_size = 256;
    vn.v.status = 0x0F; vn.v.drv_features = 0x1234;
    vn.v.q[1].size = 256; vn.v.q[1].enabled = 1; vn.v.q[1].desc = 0x10000; vn.v.q[1].last_avail = 77;
    vn.tx_more = 1;
    SnapBuf b;
    CHECK(snap_build(&b), "a running virtio-net card is saved: %s", snap_err);
    vn.v.status = 0; vn.v.drv_features = 0; memset(vn.v.q, 0, sizeof vn.v.q);
    vn.v.q[0].max_size = vn.v.q[1].max_size = 256;
    vn.tx_more = 0;
    CHECK(snap_apply(b.p, b.n), "and loaded: %s", snap_err);
    CHECK(vn.v.status == 0x0F && vn.v.drv_features == 0x1234 && vn.v.q[1].desc == 0x10000 &&
          vn.v.q[1].last_avail == 77 && vn.v.q[1].enabled && vn.tx_more == 1, "its transport came back");
    g_net_virtio = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "card 0"), "an e1000e machine refuses it: %s", snap_err);
    g_net_virtio = 1;
    net_nextra = 1; net_cards[1].virtio = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "network card"), "a machine with two cards refuses it: %s", snap_err);
    SnapBuf b2;
    CHECK(snap_build(&b2), "two cards are saved: %s", snap_err);
    net_nextra = 0;
    CHECK(!snap_apply(b2.p, b2.n) && strstr(snap_err, "2 network card"), "and refused on one card: %s", snap_err);
    net_nextra = 1;
    CHECK(snap_apply(b2.p, b2.n), "and loaded on two: %s", snap_err);
    net_nextra = 0;
    free(b2.p);
    /* a snapshot without VNT0 (as 0.2 wrote them): the tag renamed */
    for (size_t i = b.n - 4; i > 0; i--)   /* from the end: past RAM's bytes */
        if (!memcmp(b.p + i, "VNT0", 4)) { memcpy(b.p + i, "XXX0", 4); break; }
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "vslop 0.2") && strstr(snap_err, "take a new snapshot"), "an older snapshot on a virtio-net machine is refused: %s", snap_err);
    free(b.p);
    memset(&vn.v, 0, sizeof vn.v); vn.tx_more = 0;
    g_net = saved_net; g_net_virtio = saved_virt;
}

/* virtio-rng (-rng, on by default since 0.4). An older vslop's snapshot:
 * b rewritten as 0.3 wrote it - no RNG0 section (rng_off 0), or RNG0
 * saying "off" as 0.4 with -rng off writes it (rng_off 1) - and without the
 * PCI function at 00:18.0. Walks the sections (RAM's bytes could hold any
 * tag). 1 = done. */
static int snap_as_older(SnapBuf *b, int rng_off)
{
    size_t i = 20;   /* magic, version, RAM size, high RAM */
    int pci = 0, rng = 0;
    while (i + 12 <= b->n) {
        uint32_t tag; uint64_t len;
        memcpy(&tag, b->p + i, 4); memcpy(&len, b->p + i + 4, 8);
        if (len > b->n - i - 12) return 0;
        uint8_t *body = b->p + i + 12;
        if (tag == SNAP_T_VRNG) {
            if (rng_off) {   /* the body becomes the one byte 0 */
                body[0] = 0;
                memmove(body + 1, body + len, b->n - (size_t)(body + len - b->p));
                b->n -= (size_t)len - 1; len = 1;
                memcpy(b->p + i + 4, &len, 8);
            } else memcpy(b->p + i, "XXX0", 4);   /* an unknown section: skipped */
            rng = 1;
        }
        if (tag == SNAP_T_PCI) {
            uint32_t n; memcpy(&n, body + 4, 4);
            for (uint32_t k = 0; k < n; k++) {
                uint8_t *e = body + 8 + 259u * k;
                if (e[0] != VRNG_SLOT) continue;
                memmove(e, e + 259, b->n - (size_t)(e + 259 - b->p));
                b->n -= 259; len -= 259; n--;
                memcpy(body + 4, &n, 4); memcpy(b->p + i + 4, &len, 8);
                pci = 1;
                break;
            }
        }
        i += 12 + (size_t)len;
    }
    return pci && rng;
}

/* virtio-rng: its section RNG0 round trips; what 0.2/0.3 wrote (no RNG0,
 * no PCI function at 00:18.0) loads with -rng on, the device left as at
 * power-on (owner, 2026-12-20: formats frozen in 0.4); so does a -rng off
 * snapshot. Refused: the state with -rng off, or the state without its
 * PCI function (damaged). */
static void test_rng_roundtrip(void)
{
    CHECK(g_rng == 1, "virtio-rng is on by default");
    pci_reset();   /* the PCI functions the stub machine registered */
    PciFn *f = NULL;
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].dev == VRNG_SLOT) f = &pci_fns[i];
    CHECK(f && f->snap_optional, "its PCI function is there, optional in a snapshot");
    if (!f) return;
    VirtioDev *v = (VirtioDev *)f->ctx;
    SnapBuf b;
    CHECK(snap_build(&b), "a machine with virtio-rng is saved: %s", snap_err);
    CHECK(snap_apply(b.p, b.n), "and loaded: %s", snap_err);
    SnapBuf o = { (uint8_t *)malloc(b.n), b.n, b.n };
    for (int off = 0; off < 2; off++) {
        memcpy(o.p, b.p, b.n); o.n = b.n;
        CHECK(snap_as_older(&o, off), "a snapshot as %s wrote it", off ? "-rng off" : "0.3");
        v->status = 0x0F; v->drv_features = 1ull << 32; f->cfg[4] = 6;   /* this guest's driver runs */
        CHECK(snap_apply(o.p, o.n), "%s snapshot loads with -rng on: %s", off ? "a -rng off" : "a 0.3", snap_err);
        CHECK(v->status == 0 && v->drv_features == 0 && f->cfg[4] == 0 && !v->q[0].enabled,
              "and virtio-rng is as at power-on (status %02X, command %02X)", v->status, f->cfg[4]);
    }
    g_rng = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-rng on"), "a snapshot with virtio-rng's state is refused with -rng off: %s", snap_err);
    g_rng = 1;
    /* the state without the function: damaged */
    memcpy(o.p, b.p, b.n); o.n = b.n;
    snap_as_older(&o, 0);
    for (size_t i = 20; i + 12 <= o.n; ) {   /* put RNG0 back */
        uint64_t len; memcpy(&len, o.p + i + 4, 8);
        if (!memcmp(o.p + i, "XXX0", 4)) { uint32_t t = SNAP_T_VRNG; memcpy(o.p + i, &t, 4); break; }
        i += 12 + (size_t)len;
    }
    CHECK(!snap_apply(o.p, o.n) && strstr(snap_err, "damaged"), "virtio-rng's state without its PCI function is refused: %s", snap_err);
    free(o.p);
    free(b.p);
}

/* Extra drives (-drive, 0.3): an AHCI disk and a virtio-blk disk of
 * their own are saved with their place and size (DRV0) and the virtio
 * device's transport (VBX0); other drives are refused. Last: it adds a
 * PCI device to the stub machine. */
static void test_drives_roundtrip(void)
{
    static Disk x, y;
    x.present = 1; x.nsec = 2048; x.ssz = 512;
    y.present = 1; y.nsec = 4096; y.ssz = 512;
    memset(g_drives, 0, sizeof g_drives);
    g_drives[0].file = "x.img"; g_drives[0].bus = HD_BUS_AHCI; g_drives[0].disk = &x; g_drives[0].extra = 1; g_drives[0].unit = 3;
    g_drives[1].file = "y.img"; g_drives[1].bus = HD_BUS_VIRTIO; g_drives[1].disk = &y; g_drives[1].extra = 1; g_drives[1].unit = 0;
    g_ndrives = 2;
    virtio_blk_register();
    pci_reset();
    VirtioDev *v = NULL;
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].dev == DRIVE_VBLK_SLOT0) v = (VirtioDev *)pci_fns[i].ctx;
    CHECK(v != NULL, "the extra virtio-blk device is on the bus");
    if (!v) return;
    v->status = 0x0F; v->drv_features = 0x55; v->q[0].size = 128; v->q[0].enabled = 1; v->q[0].used_idx = 9;
    SnapBuf b;
    CHECK(snap_build(&b), "a machine with extra drives is saved: %s", snap_err);
    v->status = 0; v->drv_features = 0; v->q[0].size = 0; v->q[0].enabled = 0; v->q[0].used_idx = 0;
    CHECK(snap_apply(b.p, b.n), "and loaded: %s", snap_err);
    CHECK(v->status == 0x0F && v->drv_features == 0x55 && v->q[0].size == 128 && v->q[0].used_idx == 9,
          "the extra virtio-blk device's transport came back");
    x.nsec = 4096;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "x.img"), "an extra disk of another size is refused: %s", snap_err);
    x.nsec = 2048;
    g_drives[0].unit = 4;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "not where"), "an extra disk on another port is refused: %s", snap_err);
    g_drives[0].unit = 3;
    g_drives[0].extra = 0;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "extra drive"), "a machine with fewer drives refuses it: %s", snap_err);
    g_drives[0].extra = 1;
    for (size_t i = b.n - 4; i > 0; i--)   /* a snapshot without VBX0 (older vslop) */
        if (!memcmp(b.p + i, "VBX0", 4)) { memcpy(b.p + i, "XXX0", 4); break; }
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "vslop 0.2") && strstr(snap_err, "take a new snapshot"), "an older snapshot is refused: %s", snap_err);
    free(b.p);
}

/* The streamed save and load the control port uses (0.3): the file
 * holds the same bytes as the in-memory snapshot; the RAM is written from
 * guest memory itself and read straight into it, never staged in a buffer
 * (the other pieces and reads add up to the file less the RAM); a refused
 * file reads nothing into RAM; a read that fails in the RAM is reported. */
static void test_streamed(void)
{
    const char *path = "build/snapshot-test/stream.snap";
    uint64_t total = gpa_total();
    remove(path);
    ram[10] = 0x3C; ram[total - 1] = 0x7E;
    SnapBuf b;
    CHECK(snap_build(&b), "snap_build (stream): %s", snap_err);
    save_real = 1;
    save_pct_last = 0; save_pct_bad = 0; save_pct_steps = 0;
    CHECK(snap_progress(NULL) == SNAP_PROG_NONE, "no snapshot in progress before");
    CHECK(snap_save(path), "streamed save: %s", snap_err);
    save_real = 0;
    CHECK(save_pct_steps == 3 && !save_pct_bad && save_pct_last == 100 && snap_progress(NULL) == SNAP_PROG_NONE,
          "save progress: saving, rising to 100%% over the pieces, none after (%d steps, last %d%%)", save_pct_steps, save_pct_last);
    CHECK(save_ram_piece && save_other == b.n - total, "the RAM was written from guest memory, not a copy (other %llu of %zu)",
          (unsigned long long)save_other, b.n);
    FILE *f = fopen(path, "rb");
    uint8_t *got = (uint8_t *)malloc(b.n + 1);
    size_t gn = f && got ? fread(got, 1, b.n + 1, f) : 0;
    if (f) fclose(f);
    /* the header and RAM byte for byte (the clock sections after them
     * hold offsets from "now", which moves between the two builds) */
    CHECK(gn == b.n && !memcmp(got, b.p, SNAP_RAM_AT + total), "the file is the in-memory snapshot's layout and RAM (%zu, %zu)", gn, b.n);
    CHECK(gn == b.n && snap_apply(got, gn), "and loads as one: %s", snap_err);
    free(got);
    ram[10] = 0; ram[total - 1] = 0;
    SnapFile sf;
    pread_ram = pread_other = 0;
    CHECK(snap_open(path, &sf), "snap_open: %s", snap_err);
    CHECK(sf.n == b.n - total && pread_ram == 0, "everything but the RAM's bytes read (%zu)", sf.n);
    CHECK(snap_apply_file(&sf, 0, NULL), "checked: %s", snap_err);
    {
        int pct = -1, op = snap_progress(&pct);
        CHECK(op == SNAP_PROG_LOAD && pct >= 0 && pct < 100, "load progress after the open: loading, %d%%", pct);
    }
    CHECK(snap_load_ram(&sf) && pread_ram == total, "RAM read straight into guest memory (%llu)", (unsigned long long)pread_ram);
    {
        int pct = -1, op = snap_progress(&pct);
        CHECK(op == SNAP_PROG_LOAD && pct == 100, "load progress after the RAM: %d%%", pct);
    }
    CHECK(snap_apply_file(&sf, 1, NULL), "applied: %s", snap_err);
    snap_close(&sf);
    CHECK(snap_progress(NULL) == SNAP_PROG_NONE, "no snapshot in progress after the close");
    CHECK(ram[10] == 0x3C && ram[total - 1] == 0x7E, "RAM came back");
    /* refused before RAM is touched: another -usb */
    ram[10] = 0x11;
    g_usb = !g_usb;
    pread_ram = 0;
    CHECK(snap_open(path, &sf) && !snap_apply_file(&sf, 0, NULL) && strstr(snap_err, "-usb"), "a mismatch is refused: %s", snap_err);
    snap_close(&sf);
    g_usb = !g_usb;
    CHECK(pread_ram == 0 && ram[10] == 0x11, "and nothing was read into RAM");
    /* a read that fails part-way through the RAM */
    pread_ram_calls = 0; pread_fail_ram = 3;
    CHECK(snap_open(path, &sf) && snap_apply_file(&sf, 0, NULL), "opened again");
    CHECK(!snap_load_ram(&sf) && strstr(snap_err, "RAM failed"), "a failed RAM read is reported: %s", snap_err);
    snap_close(&sf);
    pread_fail_ram = -1;
    /* a file whose RAM is not first, or of another size: refused at open */
    f = fopen(path, "r+b");
    if (f) { fseek(f, 20, SEEK_SET); fputc('X', f); fclose(f); }
    CHECK(!snap_open(path, &sf) && strstr(snap_err, "damaged"), "RAM not first: refused: %s", snap_err);
    remove(path);
    free(b.p);
}

/* NVMe (-hd-bus nvme, 0.6): its section NVM0 round trips; refused (fail
 * closed): a machine without -hd-bus nvme, a snapshot without NVM0 on an
 * NVMe machine, a newer layout, a damaged register. Last: adds a PCI
 * device and puts -hda on NVMe. */
static void test_nvme_roundtrip(void)
{
    hd.present = 1; hd.nsec = 8192; hd.ssz = 512;
    g_hd_bus = HD_BUS_NVME;
    nvme_register();
    pci_reset();
    PciFn *f = NULL;
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].dev == NVME_SLOT) f = &pci_fns[i];
    CHECK(f != NULL && nv.disk == &hd, "the NVMe controller is on the bus with -hda");
    if (!f) return;
    nv.f_arb = 3; nv.f_coal = 0x0102; nv.intms = 1;
    SnapBuf b;
    CHECK(snap_build(&b), "a machine with NVMe is saved: %s", snap_err);
    nv.f_arb = 0; nv.f_coal = 0; nv.intms = 0;
    CHECK(snap_apply(b.p, b.n), "and loaded: %s", snap_err);
    CHECK(nv.f_arb == 3 && nv.f_coal == 0x0102 && nv.intms == 1, "the controller's state came back");
    size_t at = 0;
    for (size_t i = b.n - 4; i > 0; i--)
        if (!memcmp(b.p + i, "NVM0", 4)) { at = i; break; }
    CHECK(at != 0, "the snapshot holds NVM0");
    if (!at) { free(b.p); return; }
    nv.f_arb = 0;
    uint8_t ver = b.p[at + 12];   /* 1 or NVME_SNAP_VERSION, by what the controller holds */
    b.p[at + 12] = NVME_SNAP_VERSION + 1;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "layout"), "a newer NVMe layout is refused: %s", snap_err);
    b.p[at + 12] = ver;
    b.p[at + 13] = 2;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "damaged"), "a damaged NVMe section is refused: %s", snap_err);
    b.p[at + 13] = 1;
    CHECK(nv.f_arb == 0, "nothing applied by a refused load");
    memcpy(b.p + at, "XXX0", 4);
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-hd-bus nvme"), "a snapshot without NVM0 is refused on an NVMe machine: %s", snap_err);
    memcpy(b.p + at, "NVM0", 4);
    PciFn *keep = nv.pci;   /* a machine without -hd-bus nvme: no controller */
    nv.pci = NULL;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-hd-bus nvme"), "an NVMe snapshot is refused on a machine without it: %s", snap_err);
    nv.pci = keep;
    CHECK(snap_apply(b.p, b.n) && nv.f_arb == 3, "the repaired file loads: %s", snap_err);
    free(b.p);
}

int main(void)
{
    stub_machine(0);
    test_basic_roundtrip();
    test_ram_roundtrip();
    test_ram_size_mismatch_refused();
    test_truncated_refused();
    test_clock_reanchor();
    test_clock_as_of_cpus();
    test_tsc_as_of_devices();
    test_unknown_section_skipped();
    test_newer_section_in_place();
    test_huge_section_length_refused();
    test_snapshot_name_validation();
    test_big_files();
    test_streamed();
    test_cpu_state_roundtrip();
    test_missing_cpu_section_refused();
    test_cpu_ext_roundtrip();
    test_nested_refused();
    test_msr_list();
    test_hyperv_snapshots();
    test_nested_snapshots();
    test_hyperv_load_try();
    test_devices_roundtrip();
    test_save_refusals();
    test_mismatch_changes_nothing();
    test_mutations();
    test_vgpu_roundtrip();
    test_fwvars_roundtrip();
    test_vnet_roundtrip();
    test_rng_roundtrip();
    test_drives_roundtrip();   /* adds a PCI device */
    test_nvme_roundtrip();     /* last: adds a PCI device, -hda on NVMe */
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
