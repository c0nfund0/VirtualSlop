/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_snapshot.c - src/vslop_snap.h's save/load round-trip, entirely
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
#include "control_stub.h"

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

/* A huge section length (as a corrupt file, or a hostile one if this ever
 * reads anything not produced by this same vslop) must be refused, not
 * read out of bounds - the overflow-safe form of the bounds check
 * (`len > r.n - r.i`, not `r.i + len > r.n`) is what src/vslop_snap.h's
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
 * any host path from the client. snap_name_ok()/snap_path() (src/vslop_snap.h)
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

/* Bench report 2026-12-17 18:13: a >= 4 GiB guest got a truncated, silently
 * "OK"-reported file (32-bit section length and file-I/O lengths). Checked
 * at snap_save()'s own gate (uint32_t ram_size alone cannot reach 4 GiB, so
 * this sets ram_high instead) - it must refuse before ever touching `ram`
 * or the (stub) file write, not produce a short file and say "OK". */
static void test_oversized_ram_refused(void)
{
    uint32_t saved_size = ram_size;
    uint64_t saved_high = ram_high;
    ram_size = 0; ram_high = 5ull << 30;   /* 5 GiB, all "high" RAM */
    CHECK(!snap_save("test-oversized.bin"), "a >= 4 GiB snapshot is refused, not truncated");
    ram_size = saved_size; ram_high = saved_high;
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

int main(void)
{
    stub_machine(0);
    test_basic_roundtrip();
    test_ram_roundtrip();
    test_ram_size_mismatch_refused();
    test_truncated_refused();
    test_clock_reanchor();
    test_unknown_section_skipped();
    test_huge_section_length_refused();
    test_snapshot_name_validation();
    test_oversized_ram_refused();
    test_cpu_state_roundtrip();
    test_missing_cpu_section_refused();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
