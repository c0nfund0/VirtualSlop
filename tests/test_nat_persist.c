// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_nat_persist.c - a download through the NAT (src/net/net_user.c) whose
 * guest closes its receive window, then opens it again without saying so
 * (its window update lost). RFC 1122 4.2.2.17: the sender must probe a zero
 * window, or the connection waits forever. Found on WHP (2026-12-17): a
 * Windows 11 guest's 1 GB download stopped for good with 256 KB waiting in
 * the NAT and the guest's window at 0 (VSLOP_DEBUG=net's connection dump).
 *
 * No hypervisor, no card: a stub platform with one fake host socket that
 * always has data, and the NAT's frames to the guest caught by NU_TO_GUEST.
 * The "guest" here is a few lines of TCP.  tests/test_nat_persist.sh.
 *
 * Last, the platform's watching thread making the NAT's passes itself
 * (vslop_kvm.c / vslop.c net_pass_here(), docs/IO_PATHS.md): a second
 * thread runs net_poll() under the device lock while the "vCPU" feeds
 * the guest's frames under it, and skips while the machine is "held";
 * test_nat_persist.sh also runs it under TSan.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* what the NAT sends the guest: TCP segments, kept for the test */
static int tp_out(const uint8_t *f, uint32_t n);
#define NU_TO_GUEST(f, n) tp_out((f), (n))

#include "core/vslop_core.h"   /* -Isrc; linked with the machine but net_user.c and src/host/host_fs_posix.c */
#include "net/net_user.c"         /* built here, with NU_TO_GUEST above */
#define host_thread host_thread_real
#include "host/host_posix.c"      /* built here, without its host_thread() */
#undef host_thread
/* a real, recursive device lock: the watcher thread's phase needs one */
static pthread_mutex_t tp_mtx;
void plat_lock(void) { pthread_mutex_lock(&tp_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&tp_mtx); }
const int snap_plat_here = SNAP_PLAT_NONE;
int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }   /* sends on the "vCPU" */

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_nat_persist: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
/* snapshots' per-vCPU state (src/core/vslop_snap.c): not used by this test */
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
static uint64_t tp_now = 1000000000ull;
uint64_t host_ns(void) { return tp_now; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 17, 4, 12, 34, 56 }; *t = h; }
void host_sleep_ms(uint32_t ms) { (void)ms; }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
int host_path_exists(const char *path) { (void)path; return 0; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
static Regs tp_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
void regs_get(struct Regs *r) { *r = tp_regs; }
void regs_set(const struct Regs *r) { tp_regs = *r; }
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
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }

/* one host socket, fd 5: connects at once, always readable and writable;
 * its data is a counting byte stream */
static uint64_t tp_host_off;
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return 5; }
intptr_t host_udp_open(void) { return -1; }
#include "stub_host_net6.h"   /* IPv6 sockets: none */
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; return n; }
int host_sock_recv(intptr_t s, void *p, int n)
{
    (void)s;
    for (int i = 0; i < n; i++) ((uint8_t *)p)[i] = (uint8_t)(tp_host_off + (uint64_t)i);
    tp_host_off += (uint64_t)n;
    return n;
}
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)ip; (void)port; return n; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { (void)s; }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) { got[i] = (uint8_t)(s[i] == 5 ? want[i] & 3 : 0); if (got[i]) k++; }
    return k;
}
uint32_t host_dns_server(void) { return 0x7F000035u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

/* ------------------------------------------------------------ the guest */
#define REMOTE 0xC0000207u    /* 192.0.2.7:80 */
static uint32_t g_iss = 5000, g_rcv;   /* the guest's sequence numbers */
static uint32_t g_wnd;                 /* what the guest will take now */
static uint64_t g_bytes;               /* data accepted, in order */
static int g_segs, g_syn_ack, g_probes, g_bad;

static int tp_out(const uint8_t *f, uint32_t n)
{
    if (n < 54 || f[23] != 6) return 1;
    const uint8_t *t = f + 34;
    uint32_t hl = (uint32_t)(t[12] >> 4) * 4, len = n - 34 - hl, seq = nu_get32(t + 4);
    uint8_t fl = t[13];
    if (fl & TH_SYN) { g_syn_ack = 1; g_rcv = seq + 1; return 1; }
    if (!len) return 1;
    g_segs++;
    if (seq != g_rcv) return 1;                 /* out of order: dropped (the NAT goes back) */
    uint32_t take = len < g_wnd ? len : g_wnd;  /* past the window: dropped */
    if (len == 1 && !g_wnd) g_probes++;
    for (uint32_t i = 0; i < take; i++)
        if (t[hl + i] != (uint8_t)(g_bytes + i)) g_bad++;
    g_rcv += take; g_bytes += take; g_wnd -= take;
    return 1;
}
static uint8_t fr[128];
static int g_mac_group;   /* the source MAC has the group bit: the NAT learns nothing from it */
static void seg(uint8_t flags, uint32_t wnd, int syn_opts)
{
    memset(fr, 0, sizeof fr);
    memcpy(fr, nu_mac, 6);
    static const uint8_t gm[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(fr + 6, gm, 6);
    if (g_mac_group) fr[6] |= 1;
    nu_put16(fr + 12, 0x0800);
    uint8_t *ip = fr + 14, *t = fr + 34;
    uint32_t hl = syn_opts ? 24 : 20;
    ip[0] = 0x45; nu_put16(ip + 2, (uint16_t)(20 + hl)); ip[8] = 64; ip[9] = 6;
    nu_put32(ip + 12, NU_GUEST); nu_put32(ip + 16, REMOTE);
    nu_put16(t, 40000); nu_put16(t + 2, 80);
    nu_put32(t + 4, (flags & TH_SYN) ? g_iss : g_iss + 1);
    nu_put32(t + 8, (flags & TH_ACK) ? g_rcv : 0);
    t[12] = (uint8_t)((hl / 4) << 4); t[13] = flags;
    nu_put16(t + 14, (uint16_t)(wnd > 65535 ? 65535 : wnd));
    if (syn_opts) { t[20] = 2; t[21] = 4; nu_put16(t + 22, 1460); }   /* MSS; no window scaling */
    net_backend_tx(fr, 34 + hl);
    net_backend_flush();
}
/* time passes: the NAT's poll every millisecond for `ms` */
static void run(uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++) { tp_now += 1000000ull; net_poll(); }
}
/* time passes on a platform that watches the sockets (net_watch_set()):
 * a pass on the exit that brought the guest's frame, then only when
 * net_next_at() is due (the fake socket has no news to wake anyone).
 * The passes it took. */
static int run_due(uint32_t ms)
{
    int passes = 1;
    net_poll();
    for (uint32_t i = 0; i < ms; i++) {
        tp_now += 1000000ull;
        uint64_t at = net_next_at();
        if (at && tp_now >= at) { net_poll(); passes++; }
    }
    return passes;
}
static void tp_wake(void) { }

/* The watching thread (src/vslop_kvm.c net_watch_thread()): a socket has
 * news at tp_now. 1 = it woke CPU 0, which made its pass (net_poll()). */
static int tp_kicks;
static int tp_news(void)
{
    if (net_watch_news(tp_now)) return 0;
    tp_kicks++;
    net_poll();
    return 1;
}
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Passes over the host sockets for the network's news (net_user.h
 * NU_POLL_GAP): a token bucket, not a fixed gap. Before 2026-12-26 a pass
 * came at most every 500 us, so a reply right after a pass waited up to
 * one gap, and in a request-reply exchange one more for the request
 * (vslbench64 net_udp_rtt ~1 ms on WHP). The fake socket always has data:
 * a flood, as far as the NAT can tell. */
static void tp_passes(void)
{
    ATOM_XCHG(&net_guest_turn_, 0);   /* no reply of the guest's pending */
    tp_now += 10000000ull;            /* 10 ms quiet: both buckets full */
    uint64_t p = nus.polls;
    CHECK(tp_news() && nus.polls == p + 1, "news: no pass");
    tp_now += 10000;                  /* 10 us later: more news */
    CHECK(tp_news() && nus.polls == p + 2, "an isolated reply right after a pass waits (no pass in 10 us)");

    /* a flood for 1 s: news every 2 us, and CPU 0 leaving the guest every
     * 2 us too (its passes are what the network can make it do) */
    tp_kicks = 0;
    p = nus.polls;
    int spin = 0, slept = 0;
    uint64_t end = tp_now + 1000000000ull;
    while (tp_now < end) {
        tp_now += 2000;
        uint64_t ns = net_watch_news(tp_now);
        if (!ns) { tp_kicks++; net_poll(); continue; }
        if (ns > NU_POLL_GAP) spin++;   /* (never asks to spin: ns > 0 here) */
        slept++;
        net_poll();   /* an exit of the guest's own, no news taken */
    }
    uint64_t most = NU_POLL_BURST + 1000000000ull / NU_POLL_GAP;
    CHECK(nus.polls - p <= most, "flood: %llu passes in 1 s (at most %llu)",
          (unsigned long long)(nus.polls - p), (unsigned long long)most);
    CHECK(nus.polls - p >= most * 9 / 10, "flood: only %llu passes in 1 s (the bucket gives %llu)",
          (unsigned long long)(nus.polls - p), (unsigned long long)most);
    CHECK((uint64_t)tp_kicks <= most, "flood: CPU 0 woken %d times in 1 s", tp_kicks);
    CHECK(slept > 0 && !spin, "flood: the watcher slept %d times, %d waits past a gap", slept, spin);

    /* the guest's own frames, with the bucket empty: their pass at once,
     * and the reply to one (news right after) too */
    g_wnd = 65535;
    uint64_t b = g_bytes;
    seg(TH_ACK, g_wnd, 0);
    p = nus.polls;
    net_poll();
    CHECK(nus.polls == p + 1 && g_bytes > b, "the guest's frame waits for the bucket (passes %llu, bytes %llu)",
          (unsigned long long)(nus.polls - p), (unsigned long long)(g_bytes - b));
    tp_now += 20000;
    CHECK(tp_news() && nus.polls == p + 2, "the reply to the guest's frame waits for the bucket");
    tp_now += 20000;
    CHECK(!tp_news() && nus.polls == p + 2, "news nobody asked for passes an empty bucket");
    /* news CPU 0 has no token for (its bucket spent by timers the
     * watcher does not see): not lost, net_next_at() brings CPU 0 back
     * when the token comes, no sooner (no spinning) */
    tp_now += 10000000ull;
    p = nus.polls;
    for (int i = 0; i < 2 * NU_POLL_BURST; i++) { tp_now += 1000; ATOM_XCHG(&net_news_, 1); net_poll(); }
    CHECK(nus.polls == p + NU_POLL_BURST, "CPU 0's bucket: %llu passes for %d news in 8 us",
          (unsigned long long)(nus.polls - p), 2 * NU_POLL_BURST);
    uint64_t at = net_next_at();
    CHECK(at > tp_now && at <= tp_now + NU_POLL_GAP, "news held: next wake %lld ns away", (long long)(at - tp_now));
    tp_now = at;
    net_poll();
    CHECK(nus.polls == p + NU_POLL_BURST + 1 && !ATOM_LOAD(&net_news_), "news held: no pass when its token came");
}

/* ---- the watching thread's passes (net_pass_here()) */
static volatile int w_stop;
static int w_running = 1;           /* lock held: ctl_machine_running()'s stand-in */
static uint64_t w_passes, w_held_skips;   /* lock held */
static void *tp_watcher(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&w_stop, __ATOMIC_SEQ_CST)) {
        if (net_watch_news(tp_now)) { sched_yield(); continue; }   /* (the clock stands still in this phase) */
        LOCK();
        if (w_running) { net_poll(); w_passes++; }
        else w_held_skips++;
        UNLOCK();
        sched_yield();
    }
    return NULL;
}
static void tp_watcher_phase(void)
{
    pthread_t th;
    __atomic_store_n(&w_stop, 0, __ATOMIC_SEQ_CST);
    LOCK();
    uint64_t b0 = g_bytes;
    UNLOCK();
    if (pthread_create(&th, NULL, tp_watcher, NULL)) { CHECK(0, "watcher thread"); return; }
    for (int i = 0; i < 3000; i++) {
        LOCK();
        g_wnd = 65535;              /* the application reads */
        seg(TH_ACK, g_wnd, 0);      /* the guest's ACK, on the "vCPU" */
        if (i == 1500) w_running = 0;   /* paused: the watcher leaves it to CPU 0 */
        uint64_t p = nus.polls;
        UNLOCK();
        if (i >= 1500 && i < 1600) {
            sched_yield();
            LOCK();
            CHECK(nus.polls == p, "a pass made while the machine was held");
            UNLOCK();
        }
        if (i == 1600) { LOCK(); w_running = 1; UNLOCK(); }
        sched_yield();
    }
    __atomic_store_n(&w_stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(th, NULL);
    CHECK(w_passes > 0 && w_held_skips > 0, "watcher: %llu passes, %llu skipped while held",
          (unsigned long long)w_passes, (unsigned long long)w_held_skips);
    CHECK(g_bytes > b0 && !g_bad, "the download went on through the watcher's passes (%llu bytes, %d wrong)",
          (unsigned long long)(g_bytes - b0), g_bad);
}

int main(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tp_mtx, &ma);
    g_net = 1; g_net_virtio = 0;   /* these drive the e1000e (virtio-net is the default since 2026-12-18) */
    net_backend_reset();
    CHECK(nu.ready, "NAT not ready");
    seg(TH_SYN, 65535, 1);
    run(5);
    CHECK(g_syn_ack, "no SYN-ACK");
    g_wnd = 65535;
    seg(TH_ACK, g_wnd, 0);
    run(5);
    /* data flows; the guest keeps 64 KB open by acknowledging as it takes */
    for (int i = 0; i < 20; i++) { g_wnd = 65535; seg(TH_ACK, g_wnd, 0); run(2); }
    uint64_t before = g_bytes;
    CHECK(before > 500000, "download running: %llu bytes", (unsigned long long)before);

    /* AUD-24: no guest MAC known (it is learnt from the guest's frames):
     * the NAT cannot address a segment, and must not count one as sent.
     * Before the fix snd_nxt moved on over segments never handed to the
     * card, and the data came only after a retransmit timeout. */
    {
        NuTcp *tc = NULL;
        NU_FOR_TCP(c) if (c->used) tc = c;
        CHECK(tc != NULL, "no connection");
        if (tc) {
            uint32_t nxt;
            int segs0 = g_segs;
            nu.gmac_known = 0;
            g_wnd = 65535;
            nxt = tc->snd_nxt;
            g_mac_group = 1;
            seg(TH_ACK, g_wnd, 0);   /* opens the window; the NAT has data to send */
            g_mac_group = 0;
            run(20);
            CHECK(g_segs == segs0, "a segment reached the guest without a MAC to send it to");
            CHECK(tc->snd_nxt == nxt, "segments counted as sent without a guest MAC (snd_nxt %u -> %u)",
                  nxt, tc->snd_nxt);
            uint64_t b0 = g_bytes;
            seg(TH_ACK, g_wnd, 0);   /* the guest's next frame: the MAC is known again */
            run(5);
            CHECK(g_bytes > b0, "data flows again once the MAC is known");
        }
    }
    for (int i = 0; i < 5; i++) { g_wnd = 65535; seg(TH_ACK, g_wnd, 0); run(2); }

    /* the application stops reading: the guest takes what fills its
     * window and then advertises 0 */
    g_wnd = 30000;
    seg(TH_ACK, g_wnd, 0);
    run(5);
    seg(TH_ACK, 0, 0);
    uint64_t at_zero = g_bytes;
    int segs = g_segs;
    run(3000);
    CHECK(g_bytes == at_zero, "nothing taken while the window is 0");
    CHECK(g_segs - segs <= 12, "zero window: probes only, not a flood (%d segments in 3 s)", g_segs - segs);

    /* the application reads again; the window update is lost (not sent) */
    g_wnd = 65535;
    int probes = g_probes;
    run(3000);
    CHECK(g_probes > probes || g_bytes > at_zero, "no zero-window probe in 3 s");
    /* the guest answers a probe as TCP does: an ACK with its window */
    for (int i = 0; i < 20; i++) { seg(TH_ACK, g_wnd, 0); run(2); g_wnd = 65535; }
    CHECK(g_bytes > at_zero + 500000, "the download resumed: %llu bytes after the stall",
          (unsigned long long)(g_bytes - at_zero));
    CHECK(!g_bad, "%d wrong bytes", g_bad);

    /* The platform watches the sockets: no polling every millisecond with
     * the connection open, and the timers still run (net_next_at()). */
    CHECK(net_active(), "not watched: polled every millisecond while a connection is open");
    net_watch_set(tp_wake);
    CHECK(!net_active(), "watched: still asks to be polled every millisecond");
    run_due(5);
    seg(TH_ACK, g_wnd, 0);
    uint64_t gp = nus.polls;
    net_poll();
    CHECK(nus.polls == gp + 1, "watched: no pass on the exit that brought a guest frame");
    g_wnd = 20000;
    seg(TH_ACK, g_wnd, 0);
    run_due(5);
    seg(TH_ACK, 0, 0);   /* the window closes; its update will be lost again */
    uint64_t due_zero = g_bytes;
    int due_probes = g_probes;
    int passes = run_due(3000);
    CHECK(g_bytes == due_zero, "nothing taken while the window is 0 (watched)");
    CHECK(passes <= 20, "zero window, watched: %d passes in 3 s (the timers need about 6)", passes);
    CHECK(g_probes - due_probes >= 3, "zero window, watched: %d probes in 3 s", g_probes - due_probes);
    g_wnd = 65535;   /* reads again; the update lost: a probe finds it */
    run_due(1000);
    for (int i = 0; i < 20; i++) { seg(TH_ACK, g_wnd, 0); run_due(2); g_wnd = 65535; }
    CHECK(g_bytes > due_zero + 500000, "watched: the download resumed: %llu bytes",
          (unsigned long long)(g_bytes - due_zero));
    tp_passes();
    net_watch_lost();
    CHECK(net_active(), "a socket not watched: polled every millisecond again");
    CHECK(!g_bad, "%d wrong bytes", g_bad);
    net_watch_set(tp_wake);
    tp_watcher_phase();

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("ok: zero window probed (%d probes), download resumed, %llu bytes in order\n",
           g_probes, (unsigned long long)g_bytes);
    return 0;
}
