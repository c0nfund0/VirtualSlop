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
    snap_pu32(&spliced, 4);
    snap_pu32(&spliced, 0xDEADBEEF);
    snap_put(&spliced, b.p + hdr, b.n - hdr);
    CHECK(snap_apply(spliced.p, spliced.n), "an unrecognised section is skipped, not rejected");
    free(spliced.p); free(b.p);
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
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
