// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_gdb_net.c - the GDB stub with real sockets and threads but no
 * hypervisor, for tests/test_gdb.sh to drive with stock gdb through
 * tools/vslop_ctl.py gdb-proxy. Built for Linux (src/host/host_posix.c) or,
 * with MinGW for Wine, Windows (src/host/host_win.c).
 *
 *   test_gdb_net CTLPORT TOKEN SECONDS
 *
 * Listens on 127.0.0.1:CTLPORT. The main thread plays two CPUs (the stub
 * CPUs of tests/control_stub.h): CPU 0 in 64-bit mode at
 * 0xffffffff81000000, mapped by 4-level page tables to physical 0x170000,
 * with "vslop-gdb-test" at +0x100; CPU 1 in real mode at 0x7c00. It exits 0
 * once a debugger has attached and detached and left the machine as it
 * should (breakpoint byte restored, the register gdb wrote in the CPU,
 * nothing held), 1 if SECONDS pass first.
 */
#define _GNU_SOURCE
#ifdef _WIN32        /* the Windows build (MinGW), for Wine: src/host/host_win.c */
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
static CRITICAL_SECTION g_cs;
#define STUB_OWN_LOCK
void plat_lock(void) { EnterCriticalSection(&g_cs); }
void plat_unlock(void) { LeaveCriticalSection(&g_cs); }
static void lock_init(void) { InitializeCriticalSection(&g_cs); }
static void sleep_1ms(void) { Sleep(1); }
#else
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
static void lock_init(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
}
static void sleep_1ms(void) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
#endif
#define STUB_REAL_SOCKETS
#include "control_stub.h"

static void w64(uint64_t a, uint64_t v) { gpa_write(a, &v, 8); }

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: test_gdb_net CTLPORT TOKEN SECONDS\n"); return 2; }
    lock_init();
    stub_machine(0);
    g_ncpu = 2;
    stub_kick_runs = 0;                            /* this thread runs the CPUs */

    w64(0x30000 + 511 * 8, 0x31000 | 3);           /* 0xffffffff81000000 -> 0x170000 */
    w64(0x31000 + 510 * 8, 0x32000 | 3);
    w64(0x32000 + 8 * 8, 0x33000 | 3);
    w64(0x33000, 0x170000 | 3);
    memset(gpa_ptr(0x170000, 0x1000), 0x90, 0x1000);
    memcpy(gpa_ptr(0x170100, 16), "vslop-gdb-test", 15);
    memset(gpa_ptr(0x7c00, 0x200), 0x90, 0x200);
    GdbRegs *r = &stub_gr[0];
    r->rip = 0xffffffff81000000ull; r->rflags = 0x246; r->bits = 64; r->sel[0] = 0x10; r->sel[1] = 0x18;
    r->cr0 = 0x80050033; r->cr3 = 0x30000; r->cr4 = 0x20; r->efer = 0xD01;
    stub_gr[1].rip = 0x7c00; stub_gr[1].rflags = 2; stub_gr[1].bits = 16; stub_gr[1].cr0 = 0x10;

    char opt[300], err[200];
    snprintf(opt, sizeof opt, "127.0.0.1:%s,token=%s", argv[1], argv[2]);
    if (!ctl_parse_opt(opt, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 2; }
    ctl_start();
    printf("ready\n");
    fflush(stdout);

    int seen = 0;
    uint64_t end = (uint64_t)atoi(argv[3]) * 1000;
    for (uint64_t ms = 0; ms < end; ms++) {
        LOCK();
        stub_cpus_pass();
        int on = gdb.on;
        UNLOCK();
        if (on) seen = 1;
        if (seen && !on) {
            for (int i = 0; i < 20; i++) { LOCK(); stub_cpus_pass(); UNLOCK(); sleep_1ms(); }
            uint8_t b = 0;
            gpa_read(0x170040, &b, 1);
            int ok = b == 0x90 && stub_gr[0].gpr[0] == 0x1234abcd && !gdb_hold && !ctl_parked[0] && !ctl_parked[1] && !stub_dbg[0].sw;
            printf("detached: rax %llx, breakpoint byte %02x, held %d, parked %d %d: %s\n",
                   (unsigned long long)stub_gr[0].gpr[0], b, (int)gdb_hold, (int)ctl_parked[0], (int)ctl_parked[1],
                   ok ? "all as expected" : "WRONG");
            return ok ? 0 : 1;
        }
        sleep_1ms();
    }
    printf("timeout: debugger %s\n", seen ? "never detached" : "never attached");
    return 1;
}
