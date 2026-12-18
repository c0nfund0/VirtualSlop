// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * fuzz_gdb.c - libFuzzer harness for the GDB stub (src/ctl/gdbstub.c): whatever
 * a debugger sends after "gdb", on the real machine model with the stub
 * platform of tests/control_stub.h, whose CPUs run between chunks of input.
 *
 * Input: u8 flags, then the bytes the client sends (already logged in).
 *   bits 0-1  CPU 0's paging: none, 32-bit (PSE), PAE, 4-level; the tables
 *             start at 0x10000 (empty RAM: the input writes them with M,
 *             after "monitor phys")
 *   bit 2     two CPUs
 *   bit 3     #BP reported with RIP past the INT3 (as WHP might)
 *   bit 4     the platform can do no breakpoints or stepping
 *   bit 5     5-level paging (with bits 0-1 = 3)
 *   bits 6-7  how the bytes arrive: all at once, 1, 7 or 64 at a time
 * After the input the debugger detaches: no breakpoint may be left over.
 * Seeds: tests/fuzz/make_seeds.py gdb. Build and run with
 * tests/fuzz/build.sh gdb and tests/fuzz/run.sh gdb.
 */
#include "../control_stub.h"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static int inited;
    if (!inited) {
        inited = 1;
        stub_machine(0);
        strcpy(ctl_cfg.token, "fuzz-token-1234");
    }
    if (!n) return 0;
    uint8_t f = d[0];
    d++; n--;

    /* the same starting state for every input */
    gpa_clear_all();
    memset(gpa_ptr(0x7c00, 0x400), 0x90, 0x400);
    g_ncpu = (f & 4) ? 2 : 1;
    stub_bp_after = (f >> 3) & 1;
    stub_caps = (f & 16) ? 0 : 7;
    ctl_paused = 0;
    gdb_hold = 0;
    memset((void *)ctl_parked, 0, sizeof ctl_parked);
    memset((void *)gdb_released, 0, sizeof gdb_released);
    memset(&gdb, 0, sizeof gdb);
    memset(stub_gr, 0, sizeof stub_gr);
    memset(stub_dbg, 0, sizeof stub_dbg);
    static const uint64_t cr0[4] = { 0x11, 0x80000011, 0x80000011, 0x80000011 };
    static const uint64_t cr4[4] = { 0, 0x10, 0x20, 0x20 };
    int pm = f & 3;
    for (int i = 0; i < 2; i++) {
        stub_gr[i].rip = 0x7c00; stub_gr[i].rflags = 2; stub_gr[i].bits = pm == 3 ? 64 : 32;
        stub_gr[i].cr0 = cr0[pm]; stub_gr[i].cr3 = 0x10000;
        stub_gr[i].cr4 = cr4[pm] | ((pm == 3 && (f & 32)) ? 0x1000 : 0);
        stub_gr[i].efer = pm == 3 ? 0x500 : 0;
    }

    static CtlConn c;
    ctl_conn_init(&c, stub_send, 0);
    c.authed = 1;
    stub_out_n = 0;
    ctl_feed(&c, (const uint8_t *)"gdb\n", 4);
    if (!c.gdb) abort();                           /* the stub CPUs always stop */
    static const size_t chunk[4] = { 0, 1, 7, 64 };
    size_t step = chunk[f >> 6];
    if (!step) step = n;
    for (size_t at = 0; at < n; at += step) {
        size_t k = n - at < step ? n - at : step;
        stub_out_n = 0;
        if (!ctl_feed(&c, d + at, k)) break;
        stub_cpus_pass();
        if (c.gdb) gdb_poll(&c);
    }
    if (c.gdb) gdb_detach();
    if (gdb.on || gdb.nsw || gdb_hold) abort();   /* detached means: nothing of ours left */
    for (int i = 0; i < 4; i++) if (gdb.hw[i].used) abort();
    stub_out_n = 0;
    return 0;
}
