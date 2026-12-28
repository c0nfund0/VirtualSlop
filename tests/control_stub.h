/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * control_stub.h - the machine (src/core/vslop_core.h) with the control
 * port (src/ctl/control.c) and COM1-over-TCP (src/ctl/serial_tcp.c), on a stub platform
 * with no hypervisor, no threads and no sockets: for tests/test_control.c
 * and tests/fuzz/fuzz_control.c.
 *
 * What the stub does in place of the real thing:
 *  - CPU 0: ctl_plat_kick() answers a waiting request at once and takes
 *    every CPU through its stopping point once (stub_cpu_pass), as the CPU
 *    threads would.
 *  - the CPUs, for the GDB stub (src/ctl/gdbstub.c): registers in stub_gr[]; a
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

#include "core/vslop_core.h"   /* the machine, the control port, COM1 over TCP (-Isrc) */

/* src/plat.h's lock: none (no threads here), unless the test brings a real
 * one (tests/test_control_net.c, STUB_OWN_LOCK). */
#ifndef STUB_OWN_LOCK
static void (*stub_on_unlock)(void);   /* the test's: work that takes time in the machine (tests/test_snapshot.c) */
void plat_lock(void) { }
void plat_unlock(void) { if (stub_on_unlock) stub_on_unlock(); }
#endif
const int snap_plat_here = SNAP_PLAT_NONE;
/* -share (dev_virtiofs.c): the test links src/host/host_fs_posix.c (or
 * host_fs_win.c); with STUB_REAL_SOCKETS, src/host/host_posix.c (or
 * host_win.c) too, for control.c's sockets and threads. */

void die(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
#ifdef STUB_CHECK_DIE   /* a test of vslop -check-args (options.c's opts_check()) */
    opts_check_die(b);
#endif
    fprintf(stderr, "stub: die() reached: %s\n", b);
    abort();   /* a die() from client input is a bug: report it as a crash */
}
void kick(void) { }
#ifdef STUB_REAL_TIME   /* the clock and sleeps are the host's (tests/test_record.c: threads that keep time) */
#ifdef _WIN32
uint64_t host_ns(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}
#else
uint64_t host_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
#endif
#else
static uint64_t stub_now = 1000000000ull;
uint64_t host_ns(void) { return stub_now += 1000; }
#endif
void host_time(HostTime *t) { HostTime h = { 2026, 12, 16, 3, 12, 34, 56 }; *t = h; }

/* the guest's keyboard driver */
static int stub_guest_reads;
static KbdByte stub_kbd[4096];
static unsigned stub_kbd_n;
void host_sleep_ms(uint32_t ms)
{
#ifndef STUB_REAL_TIME
    stub_now += (uint64_t)ms * 1000000ull;
#endif
#if (defined(STUB_REAL_SOCKETS) || defined(STUB_REAL_TIME)) && defined(_WIN32)
    Sleep(ms);
#elif defined(STUB_REAL_SOCKETS) || defined(STUB_REAL_TIME)
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
    if (!stub_guest_reads) return;
    while (kq_r != kq_w) {
        KbdByte b = kq[kq_r++ % 128];
        if (stub_kbd_n < sizeof stub_kbd / sizeof stub_kbd[0]) stub_kbd[stub_kbd_n++] = b;
    }
}

#ifndef STUB_OWN_FILES   /* tests/test_disk_guard.c brings real files with fault injection */
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
#endif
static int stub_path_exists;   /* what host_path_exists() answers */
int host_path_exists(const char *path) { (void)path; return stub_path_exists; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
#ifndef STUB_OWN_SAVE   /* tests/test_snapshot.c writes real files */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
#endif
static int stub_noapic;   /* what vm_create() gives: 1 = a machine without local APICs (-noapic) */
void vm_create(void) { g_apic = !stub_noapic; }
void vm_destroy(void) { }
static unsigned stub_msi_n;               /* MSIs sent, and the last one (tests/test_virtiofs.c) */
static uint64_t stub_msi_addr;
static uint32_t stub_msi_data;
void hv_msi(uint64_t addr, uint32_t data) { stub_msi_n++; stub_msi_addr = addr; stub_msi_data = data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
static Regs stub_regs;
void regs_get(struct Regs *r) { *r = stub_regs; }
void regs_set(const struct Regs *r) { stub_regs = *r; }
int hv_intr_ready(void) { return 1; }
void hv_intr_inject(uint8_t vec) { (void)vec; }
void hv_intr_window(void) { }
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{ (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
void *host_ram_alloc(uint64_t size)
{
    void *p = calloc(1, (size_t)size);
    if (!p) die("host_ram_alloc");
    return p;
}
#ifndef STUB_OWN_HV_MAP   /* tests/test_virtio_gpu.c (VGPU_BLOB) records the blob mappings */
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }
#endif
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
intptr_t host_udp_open(void) { return -1; }
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -2; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { (void)s; }
#if defined(STUB_REAL_SOCKETS) && defined(_WIN32)
void host_sock_close(intptr_t s) { closesocket((SOCKET)s); }   /* the control port's and COM1's clients */
#elif defined(STUB_REAL_SOCKETS)
#include <unistd.h>
void host_sock_close(intptr_t s) { close((int)s); }
#else
void host_sock_close(intptr_t s) { (void)s; }
#endif
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
uint32_t host_dns_server(void) { return 0; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }
#include "stub_host_net6.h"   /* IPv6 sockets: none */

/* control.h's contract: with STUB_REAL_SOCKETS the real thing, linked in
 * (src/host/host_posix.c or host_win.c, as vslop has it) */
#ifndef STUB_REAL_SOCKETS
intptr_t host_listen(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
intptr_t host_accept(intptr_t ls) { (void)ls; return -1; }
int host_peer_addr(intptr_t s, uint32_t *ip) { (void)s; (void)ip; return 0; }
intptr_t host_local_listen(const char *name, char *where, size_t wn, char *err, size_t errn)
{ (void)name; snprintf(where, wn, "-"); snprintf(err, errn, "stub"); return -1; }
intptr_t host_local_accept(intptr_t ls) { (void)ls; return -1; }
int host_local_recv_wait(intptr_t c, void *p, int n, int ms) { (void)c; (void)p; (void)n; (void)ms; return 0; }
int host_local_send_all(intptr_t c, const void *p, size_t n) { (void)c; (void)p; (void)n; return 0; }
void host_local_close(intptr_t c) { (void)c; }
int host_recv_wait(intptr_t s, void *p, int n, int ms) { (void)s; (void)p; (void)n; (void)ms; return 0; }
int host_send_all(intptr_t s, const void *p, size_t n) { (void)s; (void)p; (void)n; return 0; }
intptr_t host_tcp_connect_wait(uint32_t ip, uint16_t port, int ms) { (void)ip; (void)port; (void)ms; return -1; }
int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }
MAYBE_UNUSED static int stub_random_fail;   /* tests set it to make host_random fail */
int host_random(void *p, size_t n) { if (stub_random_fail) return 0; memset(p, 0xA5, n); return 1; }
int host_addr_is_local(uint32_t ip) { (void)ip; return 0; }
int host_addr6_check(const uint8_t ip[16]) { (void)ip; return NH6_NOROUTE; }
#ifndef STUB_OWN_EVENTS   /* tests/test_park_wait.c brings counting ones */
void *host_event_new(void) { return NULL; }   /* the NAT sends on the CPU's thread; parked CPUs look every 2 ms */
void host_event_set(void *e) { (void)e; }
void host_event_wait(void *e, uint32_t ms) { (void)e; (void)ms; }
#endif
#endif
/* gdbstub.h's contract */
static GdbRegs stub_gr[64];
static GdbDebug stub_dbg[64];
static int stub_caps = 7, stub_bp_after, stub_injected, stub_kick_runs = 1;
int gdb_plat_get(int cpu, GdbRegs *r) { *r = stub_gr[cpu]; return 1; }
int gdb_plat_set(int cpu, const GdbRegs *r)
{
    memcpy(stub_gr[cpu].gpr, r->gpr, sizeof r->gpr);
    stub_gr[cpu].rip = r->rip; stub_gr[cpu].rflags = r->rflags;
    return 1;
}
void gdb_plat_debug(int cpu, const GdbDebug *d) { stub_dbg[cpu] = *d; }
static int stub_intercepts_bp, stub_intercepts_db, stub_intercepts_calls;
void gdb_plat_intercepts(int bp, int db) { stub_intercepts_bp = bp; stub_intercepts_db = db; stub_intercepts_calls++; }
int gdb_plat_caps(void) { return stub_caps; }
/* src/core/vslop_core.h's contract (src/core/vslop_snap.c, Stage V): a plain array,
 * same pattern as stub_gr[] above - no real vCPU here to marshal to/from. */
static struct CpuState stub_cpu[64];
static int stub_cpu_set_fail = -1;   /* this CPU refuses its state (snap_cpu_fail()), -1 none */
#ifndef STUB_OWN_CPU_STATE   /* tests/test_snapshot.c: CPUs with TSCs */
int cpu_state_get(int cpu, struct CpuState *s) { *s = stub_cpu[cpu]; return 1; }
int cpu_state_set(int cpu, const struct CpuState *s)
{
    if (cpu == stub_cpu_set_fail) return snap_cpu_fail(cpu, "stub refusal of CPU %d", cpu);
    stub_cpu[cpu] = *s;
    return 1;
}
#endif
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
int ctl_plat_regs(CtlRegs *r)
{
    for (int i = 0; i < 16; i++) r->gpr[i] = 0x1111111111111111ull * (uint64_t)(i % 15 + 1);
    r->rip = 0x1234; r->rflags = 0x202; r->cr0 = 0x80000011; r->cr3 = 0x1000; r->efer = 0x500;
    r->sel[0] = 0x10;
    return 1;
}
void ctl_plat_stat(CtlOut *o) { co_printf(o, "cpu 0: stub\n"); }
#ifndef STUB_OWN_CPU_STATE
void ctl_plat_snap_cpus(int begin, int load) { (void)begin; (void)load; }
#endif
void ctl_plat_kick(int all)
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
