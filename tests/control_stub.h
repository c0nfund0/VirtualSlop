/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * control_stub.h - the machine (src/vslop_core.h) with the control port
 * (src/control.h) and COM1-over-TCP (src/serial_tcp.h), on a stub platform
 * with no hypervisor, no threads and no sockets: for tests/test_control.c
 * and tests/fuzz/fuzz_control.c.
 *
 * What the stub does in place of the real thing:
 *  - CPU 0: ctl_plat_kick() answers a waiting request at once and takes
 *    every CPU through its stopping point once (stub_cpu_pass), as the CPU
 *    threads would.
 *  - the CPUs, for the GDB stub (src/gdbstub.h): registers in stub_gr[]; a
 *    CPU let through "runs" by moving RIP one byte at a time, up to 64
 *    bytes a pass, through guest RAM (via its page tables) and stops at an
 *    INT3 (with RIP on it, as KVM reports, or past it with stub_bp_after,
 *    as WHP might), at an execute breakpoint in its debug registers, or
 *    after one byte when single-stepping.
 *  - the guest's keyboard driver: host_sleep_ms() empties the PS/2 queue
 *    into stub_kbd[] when stub_guest_reads is set (keys only go on while it
 *    takes them, as with a real guest).
 *  - a client: replies go to stub_out[] through stub_send().
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef LOCK            /* tests/test_control_net.c brings a real lock (it has threads) */
#define LOCK()   ((void)0)
#define UNLOCK() ((void)0)
#endif
typedef int atom_t;
#define ATOM_XCHG(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
typedef struct { uint16_t Selector; uint64_t Base; } SegReg;
typedef int HostFile;

#include "../src/vslop_core.h"
#include "../src/control.h"
#include "../src/serial_tcp.h"
#ifdef _WIN32
#include "../src/host_fs_win.h"   /* -share (dev_virtiofs.h) */
#else
#include "../src/host_fs_posix.h"
#endif

static void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "stub: die() reached: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    abort();   /* a die() from client input is a bug: report it as a crash */
}
static void kick(void) { }
static uint64_t stub_now = 1000000000ull;
static uint64_t host_ns(void) { return stub_now += 1000; }
static void host_time(HostTime *t) { HostTime h = { 2026, 12, 16, 3, 12, 34, 56 }; *t = h; }

/* the guest's keyboard driver */
static int stub_guest_reads;
static KbdByte stub_kbd[4096];
static unsigned stub_kbd_n;
static void host_sleep_ms(uint32_t ms)
{
    stub_now += (uint64_t)ms * 1000000ull;
#if defined(STUB_REAL_SOCKETS) && defined(_WIN32)
    Sleep(ms);
#elif defined(STUB_REAL_SOCKETS)
    struct timespec ts = { 0, (long)ms * 1000000L };
    nanosleep(&ts, NULL);
#endif
    if (!stub_guest_reads) return;
    while (kq_r != kq_w) {
        KbdByte b = kq[kq_r++ % 128];
        if (stub_kbd_n < sizeof stub_kbd / sizeof stub_kbd[0]) stub_kbd[stub_kbd_n++] = b;
    }
}

static int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
static uint64_t host_size(HostFile f) { (void)f; return 0; }
static int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static void host_close(HostFile f) { (void)f; }
static int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
static int stub_path_exists;   /* what host_path_exists() answers */
static int host_path_exists(const char *path) { (void)path; return stub_path_exists; }
static int host_save_file(const char *path, const void *p, uint32_t n) { (void)path; (void)p; (void)n; return 1; }
static void vm_create(void) { g_apic = 1; }
static void vm_destroy(void) { }
static unsigned stub_msi_n;               /* MSIs sent, and the last one (tests/test_virtiofs.c) */
static uint64_t stub_msi_addr;
static uint32_t stub_msi_data;
static void hv_msi(uint64_t addr, uint32_t data) { stub_msi_n++; stub_msi_addr = addr; stub_msi_data = data; }
static void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
static Regs stub_regs;
static void regs_get(struct Regs *r) { *r = stub_regs; }
static void regs_set(const struct Regs *r) { stub_regs = *r; }
static int hv_intr_ready(void) { return 1; }
static void hv_intr_inject(uint8_t vec) { (void)vec; }
static void hv_intr_window(void) { }
static void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{ (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
static void *host_ram_alloc(uint64_t size)
{
    void *p = calloc(1, (size_t)size);
    if (!p) die("host_ram_alloc");
    return p;
}
static int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }
static int host_net_init(void) { return 1; }
static intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
static intptr_t host_udp_open(void) { return -1; }
static int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
static int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -2; }
static int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
static int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
static void host_sock_shutdown(intptr_t s) { (void)s; }
static void host_sock_close(intptr_t s) { (void)s; }
static int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
static uint32_t host_dns_server(void) { return 0; }
static int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
static int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
static int host_ping_busy(void) { return 0; }

/* control.h's contract */
#if defined(STUB_REAL_SOCKETS) && defined(_WIN32)   /* the real thing, as vslop.c has it */
#include "../src/host_win.h"
#elif defined(STUB_REAL_SOCKETS)                    /* ... as vslop_kvm.c has it */
#include "../src/host_posix.h"
#else
static intptr_t host_listen(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
static intptr_t host_accept(intptr_t ls) { (void)ls; return -1; }
static int host_recv_wait(intptr_t s, void *p, int n, int ms) { (void)s; (void)p; (void)n; (void)ms; return 0; }
static int host_send_all(intptr_t s, const void *p, size_t n) { (void)s; (void)p; (void)n; return 0; }
static int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }
static int host_random(void *p, size_t n) { memset(p, 0xA5, n); return 1; }
static int host_addr_is_local(uint32_t ip) { (void)ip; return 0; }
static void *host_event_new(void) { return NULL; }   /* the NAT sends on the CPU's thread */
static void host_event_set(void *e) { (void)e; }
static void host_event_wait(void *e, uint32_t ms) { (void)e; (void)ms; }
#endif
/* gdbstub.h's contract */
static GdbRegs stub_gr[64];
static GdbDebug stub_dbg[64];
static int stub_caps = 7, stub_bp_after, stub_injected, stub_kick_runs = 1;
static int gdb_plat_get(int cpu, GdbRegs *r) { *r = stub_gr[cpu]; return 1; }
static int gdb_plat_set(int cpu, const GdbRegs *r)
{
    memcpy(stub_gr[cpu].gpr, r->gpr, sizeof r->gpr);
    stub_gr[cpu].rip = r->rip; stub_gr[cpu].rflags = r->rflags;
    return 1;
}
static void gdb_plat_debug(int cpu, const GdbDebug *d) { stub_dbg[cpu] = *d; }
static int stub_intercepts_bp, stub_intercepts_db, stub_intercepts_calls;
static void gdb_plat_intercepts(int bp, int db) { stub_intercepts_bp = bp; stub_intercepts_db = db; stub_intercepts_calls++; }
static int gdb_plat_caps(void) { return stub_caps; }
/* src/vslop_core.h's contract (src/vslop_snap.h, Stage V): a plain array,
 * same pattern as stub_gr[] above - no real vCPU here to marshal to/from. */
static struct CpuState stub_cpu[64];
static int cpu_state_get(int cpu, struct CpuState *s) { *s = stub_cpu[cpu]; return 1; }
static int cpu_state_set(int cpu, const struct CpuState *s) { stub_cpu[cpu] = *s; return 1; }
/* CPU i once: its stopping point, then, if let through with a debugger
 * attached, a little of the guest. */
static void stub_cpu_pass(int i)
{
    if (ctl_park_step(i, 0)) return;
    gdb_sync(i);
    if (!gdb.on) return;
    GdbRegs *r = &stub_gr[i];
    const GdbDebug *d = &stub_dbg[i];
    int at;
    if (d->step) { r->rip++; gdb_exit(i, 1, 0x4000, &at); return; }
    for (int n = 0; n < 64; n++) {
        uint64_t lin = r->base[0] + r->rip, pa, left;
        for (int j = 0; j < 4; j++)
            if (((d->dr7 >> (2 * j)) & 1) && !((d->dr7 >> (16 + 4 * j)) & 3) && d->dr[j] == lin && gdb_exit(i, 1, 1u << j, &at)) return;
        uint8_t b = 0;
        const uint8_t *g = gdb_v2p(r, lin, &pa, &left) ? gpa_ptr(pa, 1) : NULL;
        if (g) b = *g;
        if (b == 0xCC && d->sw) {
            if (stub_bp_after) r->rip++;
            if (gdb_exit(i, 3, 0, &at)) return;
            stub_injected++;
            if (!stub_bp_after) r->rip++;
            continue;
        }
        r->rip++;
    }
}
static void stub_cpus_pass(void) { for (int i = 0; i < g_ncpu; i++) stub_cpu_pass(i); }

static int stub_cpu0_answers = 1;      /* 0: CPU 0 is stuck, requests time out */
static int ctl_plat_regs(CtlRegs *r)
{
    for (int i = 0; i < 16; i++) r->gpr[i] = 0x1111111111111111ull * (uint64_t)(i % 15 + 1);
    r->rip = 0x1234; r->rflags = 0x202; r->cr0 = 0x80000011; r->cr3 = 0x1000; r->efer = 0x500;
    r->sel[0] = 0x10;
    return 1;
}
static void ctl_plat_stat(CtlOut *o) { co_printf(o, "cpu 0: stub\n"); }
static void ctl_plat_kick(int all)
{
    (void)all;
    if (!stub_cpu0_answers) return;
    LOCK();
    ctl_service();
    if (stub_kick_runs) stub_cpus_pass();   /* else the test's own "CPU thread" does */
    UNLOCK();
}

/* a client: what vslop sent it */
static uint8_t *stub_out;
static size_t stub_out_n, stub_out_cap;
static int stub_send_fails;
static int stub_send(CtlConn *c, const void *p, size_t n)
{
    (void)c;
    if (stub_send_fails) return 0;
    if (stub_out_n + n + 1 > stub_out_cap) {
        size_t cap = (stub_out_n + n + 1) * 2;
        uint8_t *q = (uint8_t *)realloc(stub_out, cap);
        if (!q) abort();
        stub_out = q; stub_out_cap = cap;
    }
    memcpy(stub_out + stub_out_n, p, n);
    stub_out_n += n;
    stub_out[stub_out_n] = 0;
    return 1;
}

/* A small machine: 2 MB of RAM and every device. */
static void stub_machine(int usb)
{
    ram_size = 2u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_usb = usb;
    legacy_devices_register();
}
