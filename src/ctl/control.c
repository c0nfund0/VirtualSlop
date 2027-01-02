/* SPDX-License-Identifier: GPL-3.0-or-later */
/* control.c - see control.h. */
#include "ctl/control.h"
#include "ctl/gdbstub.h"
#include "core/guest_mem.h"
#include "dev/pic_pit.h"
#include "dev/i8042.h"
#include "core/kbd_layout.h"
#include "core/input.h"
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio_rng.h"
#include "dev/dev_hda.h"
#include "dev/dev_tpm.h"
#include "bios/bios_video.h"
#include "bios/bios_mouse.h"
#include "bios/bios_disk.h"
#include "disk/disk_guard.h"
#include "core/vm_crash.h"
#include "core/sandbox.h"
#include "core/mem_pages.h"
#include "core/doorbell.h"
#include "dev/dev_pm.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_vga.h"
#include "dev/dev_display.h"
#include "dev/usb_hid.h"
#include "dev/dev_xhci.h"
#include "dev/dev_virtio_gpu.h"
#include "core/snap_fmt.h"
#include "core/vslop_snap.h"
#include "core/vslop_snap_dev.h"   /* snap_dev_check() */
#include "core/vslop_config.h"     /* cfg_file: a VM folder's live snapshots */
#include "disk/disk_snap.h"
#include "disk/drives.h"
#include "ctl/agent.h"
#include "net/net_user.h"         /* the cards */
#include "net/net_pcap.h"         /* capture */
#include "net/net_dnsctl.h"       /* dns */
#include "net/net_inet.h"          /* stat: internal networks */
#include "net/net_rate.h"          /* stat: bandwidth limits */
#include "net/net_bridge.h"        /* stat: bridged cards */
#include "net/net_dnslog.h"       /* dns log */
#include "net/net_link.h"         /* nic: the cables */
#include "ctl/agent_proto.h"
#include "dev/usb_pass.h"
#include "version.h"          /* version: VSLOP_VERSION_NUM */
#include "core/options.h"     /* vm_opts.tools_default: cdrom insert tools */
#include "dev/dev_ahci.h"      /* disk attach|detach */
#include "ctl/ctl_disk.h"      /* disk list|grow */
#include "ctl/ctl_cpu.h"       /* cpu */
#include "dev/dev_cpuhp.h"
#include "ctl/ctl_memory.h"    /* memory [set] */

#define CTL_READ_MAX   65536         /* most bytes one "read" returns */
#define CTL_OUT_MAX    (96u << 20)   /* most bytes one reply may hold (a 4K screen as PNG is ~25 MB) */

#if defined(__MINGW32__)

#elif defined(__GNUC__)

#else

#endif

/* ---------------------------------------------------------- replies */
static void co_put(CtlOut *o, const void *d, size_t n)
{
    if (o->bad) return;
    if (n > CTL_OUT_MAX - o->n) { o->bad = 1; return; }
    if (o->n + n > o->cap) {
        size_t c = o->cap ? o->cap : 1024;
        while (c < o->n + n) c *= 2;
        uint8_t *q = (uint8_t *)realloc(o->p, c);
        if (!q) { o->bad = 1; return; }
        o->p = q; o->cap = c;
    }
    memcpy(o->p + o->n, d, n);
    o->n += n;
}
CTL_PRINTF(2, 3) void co_printf(CtlOut *o, const char *fmt, ...)
{
    char b[1024];
    va_list a;
    va_start(a, fmt);
    int k = vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (k < 0) return;
    co_put(o, b, (size_t)k < sizeof b ? (size_t)k : sizeof b - 1);
}

/* ------------------------------------------------------ configuration */
struct ctl_cfg_state ctl_cfg;

/* "[ADDR:]PORT": ADDR dotted IPv4, empty or missing = 127.0.0.1. 1 = ok. */
int ctl_parse_addr(const char *s, size_t len, uint32_t *ip, uint16_t *port)
{
    size_t colon = len;
    for (size_t i = 0; i < len; i++) if (s[i] == ':') colon = i;
    *ip = 0x7F000001u;
    if (colon < len && colon > 0) {
        uint32_t v = 0;
        int parts = 0;
        size_t i = 0;
        while (i < colon) {
            unsigned x = 0, digits = 0;
            while (i < colon && s[i] >= '0' && s[i] <= '9' && digits < 4) { x = x * 10 + (unsigned)(s[i] - '0'); i++; digits++; }
            if (!digits || x > 255) return 0;
            v = v << 8 | x;
            parts++;
            if (i < colon) { if (s[i] != '.' || parts == 4) return 0; i++; if (i == colon) return 0; }
        }
        if (parts != 4) return 0;
        *ip = v;
    }
    size_t p0 = colon < len ? colon + 1 : 0;
    unsigned long p = 0;
    if (p0 >= len || len - p0 > 5) return 0;
    for (size_t i = p0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        p = p * 10 + (unsigned long)(s[i] - '0');
    }
    if (p < 1 || p > 65535) return 0;
    *port = (uint16_t)p;
    return 1;
}
static int ctl_token_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("-_.~+/=", c));
}
/* ",token=SECRET"'s SECRET for option opt into out (CTL_TOKEN_MAX + 1
 * bytes). 1 = ok; else a message in err. */
int ctl_parse_token(const char *opt, const char *t, char *out, char *err, size_t errn)
{
    size_t n = strlen(t);
    if (n < 8 || n > CTL_TOKEN_MAX) { snprintf(err, errn, "%s: the token must be 8 to %d characters", opt, CTL_TOKEN_MAX); return 0; }
    for (size_t i = 0; i < n; i++)
        if (!ctl_token_char(t[i])) { snprintf(err, errn, "%s: the token may hold letters, digits and - _ . ~ + / = only", opt); return 0; }
    memcpy(out, t, n + 1);
    return 1;
}
/* pipe:NAME's NAME: 1 a plain name (1 to 64 of letters, digits, - _ .,
 * not starting with '.'), 2 a path (holds a '/': Linux only; printable,
 * no ",", at most CTL_PIPE_MAX bytes), 0 neither. */
int ctl_pipe_name_ok(const char *name)
{
    size_t n = strlen(name);
    if (!n || n > CTL_PIPE_MAX) return 0;
    if (strchr(name, '/')) {
        for (size_t i = 0; i < n; i++)
            if ((uint8_t)name[i] < 0x21 || (uint8_t)name[i] > 0x7E || name[i] == ',' || name[i] == '\\') return 0;
        return 2;
    }
    if (n > 64 || name[0] == '.') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) return 0;
    }
    return 1;
}
/* The -control argument: a TCP port, or pipe:NAME; one of each may be
 * given (a second of the same kind replaces the first). 1 = ok; else a
 * message in err. */
int ctl_parse_opt(const char *arg, char *err, size_t errn)
{
    const char *comma = strchr(arg, ',');
    size_t alen = comma ? (size_t)(comma - arg) : strlen(arg);
    char tok[CTL_TOKEN_MAX + 1];
    tok[0] = 0;
    if (comma) {
        const char *t = comma + 1;
        if (strncmp(t, "token=", 6)) { snprintf(err, errn, "-control: unknown setting after ',' (only token=SECRET)"); return 0; }
        if (!ctl_parse_token("-control", t + 6, tok, err, errn)) return 0;
    }
    if (alen >= 5 && !strncmp(arg, "pipe:", 5)) {
        char name[CTL_PIPE_MAX + 1];
        if (alen - 5 > CTL_PIPE_MAX) { snprintf(err, errn, "-control: pipe:NAME: NAME too long"); return 0; }
        memcpy(name, arg + 5, alen - 5);
        name[alen - 5] = 0;
        if (!ctl_pipe_name_ok(name)) {
            snprintf(err, errn, "-control: pipe:NAME: NAME 1 to 64 of letters, digits, - _ . (not starting with .), or on Linux a path");
            return 0;
        }
        strcpy(ctl_cfg.pipe_name, name);
        strcpy(ctl_cfg.pipe_token, tok);
        ctl_cfg.pipe = ctl_cfg.on = 1;
        return 1;
    }
    if (!ctl_parse_addr(arg, alen, &ctl_cfg.ip, &ctl_cfg.port)) {
        snprintf(err, errn, "-control: expected [ADDR:]PORT[,token=SECRET] (ADDR as 1.2.3.4, PORT 1-65535) or pipe:NAME[,token=SECRET]");
        return 0;
    }
    strcpy(ctl_cfg.token, tok);
    ctl_cfg.token_given = tok[0] != 0;
    ctl_cfg.tcp = ctl_cfg.on = 1;
    return 1;
}
/* No token given: 128 random bits as 32 hex digits. 1 = ok. */
int ctl_make_token(void)
{
    uint8_t r[16];
    if (!host_random(r, sizeof r)) return 0;
    for (int i = 0; i < 16; i++) snprintf(ctl_cfg.token + 2 * i, 3, "%02x", r[i]);
    return 1;
}

/* ---------------------------------------- CPU 0's side: requests, pause */
enum { CTL_REQ_NONE, CTL_REQ_REGS, CTL_REQ_STAT };
static int ctl_req, ctl_req_done, ctl_req_ok;   /* under LOCK() */
static CtlRegs ctl_req_regs;
static CtlOut *ctl_req_out;
volatile int ctl_paused;                 /* written under LOCK(), read anywhere */
volatile atom_t ctl_parked[64];          /* CPU i is waiting in a ctl_*_point() */
volatile atom_t gdb_hold;                /* the debugger stopped the machine */
volatile atom_t gdb_released[64];

/* CPU 0, lock held: answer a waiting request. */
void ctl_service(void)
{
    if (!ctl_req || ctl_req_done) return;
    if (ctl_req == CTL_REQ_REGS) {
        memset(&ctl_req_regs, 0, sizeof ctl_req_regs);
        ctl_req_ok = ctl_plat_regs(&ctl_req_regs);
    } else {
        ctl_plat_stat(ctl_req_out);
        ctl_req_ok = 1;
    }
    ctl_req_done = 1;
}
/* Held: paused by the control port, stopped by the debugger, a disk
 * write the host drive refused (src/disk/disk_guard.c), or crashed
 * (src/core/vm_crash.h: nothing lets a CPU go then, a debugger neither, but
 * CPU 0 leaves for a pending reset, which clears the crash). */
/* ctl_snap_busy: a snapshot is being written or read (ctl_snapshot()):
 * guest RAM is read or written in place, so every CPU stays parked even if
 * a "resume" comes meanwhile (it takes effect afterwards). */
static volatile atom_t ctl_snap_busy;
int ctl_snapshot_busy(void) { return ATOM_LOAD(&ctl_snap_busy) != 0; }
static int ctl_held(int cpu)
{
    if (vm_crashed) return !(cpu == 0 && g_reset);
    return (ctl_paused || gdb_hold || disk_hold || ctl_snap_busy) && !gdb_released[cpu];
}
/* The machine stands still: CPU 0 is held or sits parked. For device
 * threads that run guest-visible work on their own (the sound clock,
 * dev_hda.c's hda_service()): while this says 1 they leave the machine
 * be, so a pause or a snapshot sees it unchanged. Any thread. */
int ctl_machine_held(void)
{
    return ctl_held(0) || ATOM_LOAD(&ctl_parked[0]) != 0;
}
/* Snapshots (src/core/vslop_snap.c): a parked CPU reads or sets its own state on
 * its own thread, as KVM and WHP want vCPU calls made. The server thread
 * puts a request in ctl_snap_req[cpu] (1 read into ctl_snap_cpus[cpu], 2
 * set from it - a refusal's reason in snap_cpu_why(cpu) -, 5 check
 * whether the host takes its state before anything changes: the Hyper-V
 * state is asked without a change (snap_hv_ops->try_cpu), a nested
 * hypervisor's state is tried and the CPU put back
 * (snap_nest_ops->try_set); why in ctl_snap_why[cpu]); the CPU answers 3
 * (done) or 4 (failed) at its next look at the stopping point.
 * ctl_snap_cpus is allocated once and never freed, so a CPU that answers
 * after the server gave up writes nothing stale. */
static CpuState *ctl_snap_cpus;
static volatile atom_t ctl_snap_req[64];
static char ctl_snap_why[64][200];
static void ctl_snap_service(int cpu)
{
    atom_t q = ctl_snap_req[cpu];
    if ((q != 1 && q != 2 && q != 5) || !ctl_snap_cpus) return;
    int ok;
    if (q == 5) {
        ctl_snap_why[cpu][0] = 0;
        ok = !snap_hv_ops || !snap_hv_ops->try_cpu ||
             snap_hv_ops->try_cpu(cpu, &ctl_snap_cpus[cpu], ctl_snap_why[cpu], sizeof ctl_snap_why[cpu]);
        if (ok && ctl_snap_cpus[cpu].nest_n && snap_nest_ops && snap_nest_ops->try_set)
            ok = snap_nest_ops->try_set(cpu, &ctl_snap_cpus[cpu], ctl_snap_why[cpu], sizeof ctl_snap_why[cpu]);
    } else {
        ok = q == 1 ? cpu_state_get(cpu, &ctl_snap_cpus[cpu]) : cpu_state_set(cpu, &ctl_snap_cpus[cpu]);
    }
    ATOM_XCHG(&ctl_snap_req[cpu], ok ? 3 : 4);
}
/* Waiting parked. A parked CPU sleeps on its own event between looks at
 * the stopping point, so a paused machine costs no host CPU. The events
 * are auto-reset and stay set until a wait returns (base.h), so a wake
 * that comes after the CPU's look but before its wait is not lost: the
 * waker changes the state first and sets the event after, the CPU looks
 * first and waits after. Every sleep is bounded (CTL_PARK_WAIT_MS): a
 * wake that was missed costs that much latency, not a hang. Made once in
 * ctl_start(), before any CPU or server thread exists, never freed; NULL
 * (no event, or ctl_start() not run: unit tests) falls back to looking
 * every 2 ms. */
#define CTL_PARK_IDLE_MS 50   /* CPU 0 with platform housekeeping while parked: see ctl_cpu0_point() */
static void *ctl_park_ev[64];
static void ctl_park_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    for (int i = 0; i < 64; i++) ctl_park_ev[i] = host_event_new();
}
void ctl_park_wake(void)
{
    for (int i = 0; i < 64; i++) if (ctl_park_ev[i]) host_event_set(ctl_park_ev[i]);
}
static void ctl_park_wait(int cpu, uint32_t ms)
{
    if (ctl_park_ev[cpu]) host_event_wait(ctl_park_ev[cpu], ms);
    else host_sleep_ms(2);
}
int ctl_all_parked(void)
{
    int n = 0;
    for (int i = 0; i < g_ncpu && i < 64; i++) n += cpu_on(i) && !ATOM_LOAD(&ctl_parked[i]);   /* those still running */
    return n == 0;
}
/* ctl_snap_busy set or cleared; cleared, the parked CPUs look again. */
static void ctl_snap_busy_set(int on)
{
    if (!on && snap_now_ns) { snap_now_ns = 0; ctl_plat_snap_cpus(0, 0); }   /* the moment ends (ctl_snap_moment()) */
    ATOM_XCHG(&ctl_snap_busy, (atom_t)on);
    if (on) { LOCK(); UNLOCK(); }   /* a `disk grow` that saw it clear (ctl_snapshot_busy()) has finished */
    if (!on) ctl_park_wake();
}
/* One look at the stopping point for CPU `cpu`, on its own thread: park
 * (saving its registers for the debugger first), stay, or leave (writing
 * back what the debugger changed). 1 = stays parked. `go`: leave now
 * (quitting, or the CPU is being taken down).
 * Whoever stops the machine sets the hold and then reads ctl_parked; a CPU
 * clears ctl_parked and then reads the hold again before it really leaves.
 * Both are full barriers (ATOM_XCHG), so once every CPU reads as parked,
 * none can slip into the guest. */
int ctl_park_step(int cpu, int go)
{
    if (!ctl_parked[cpu]) {
        if (go || !ctl_held(cpu)) return 0;
        gdb_park_enter(cpu);
        ATOM_XCHG(&ctl_parked[cpu], 1);
        return 1;
    }
    if (!go && ctl_held(cpu)) {
        if (!gdb_parked_ready(cpu)) gdb_park_enter(cpu);   /* a debugger came while paused */
        ctl_snap_service(cpu);
        return 1;
    }
    ATOM_XCHG(&ctl_parked[cpu], 0);
    if (!go && ctl_held(cpu)) { ATOM_XCHG(&ctl_parked[cpu], 1); return 1; }
    gdb_park_leave(cpu);
    return 0;
}
/* CPU 0's loop, lock held, before each guest entry. While paused, stay here
 * (lock released while waiting), answering requests; `idle` is the
 * platform's own housekeeping meanwhile (or NULL). With an `idle` (KVM's
 * host_poll(): the SDL window's events and frames, the terminal's keys,
 * -timeout and -keys scripts) CPU 0 looks every CTL_PARK_IDLE_MS, so the
 * window and the terminal answer while paused; without one (WHP: the
 * window has its own thread) only on a wake or after CTL_PARK_WAIT_MS. A
 * held disk write is retried every 2 or 5 s (disk_guard.c), so either
 * rate is fine for it. */
void ctl_cpu0_point(void (*idle)(void))
{
    ctl_service();
    if (disk_hold) ctl_plat_kick(1);   /* a disk write is held: the other CPUs stop too */
    while (ctl_park_step(0, g_quit != 0)) {
        if (idle) idle();
        int held = disk_hold != 0;
        disk_guard_park();             /* retries a held disk write when due */
        if (held && !disk_hold) ctl_park_wake();   /* it went through: the other CPUs go on */
        UNLOCK();
        ctl_park_wait(0, idle ? CTL_PARK_IDLE_MS : CTL_PARK_WAIT_MS);
        LOCK();
        ctl_service();
    }
    gdb_sync(0);
}
/* Another CPU's loop, lock NOT held, before each guest entry. */
void ctl_ap_point(int cpu, volatile atom_t *stop)
{
    if (cpu < 1 || cpu >= 64) return;
    while (ctl_park_step(cpu, *stop || g_quit)) ctl_park_wait(cpu, CTL_PARK_WAIT_MS);
    gdb_sync(cpu);
}
/* Server thread, lock NOT held: have CPU 0 run a request. 1 = answered. */
static int ctl_cpu0_call(int req, CtlOut *o)
{
    LOCK();
    ctl_req = req; ctl_req_done = 0; ctl_req_ok = 0; ctl_req_out = o;
    UNLOCK();
    ctl_plat_kick(0);
    ctl_park_wake();   /* CPU 0 parked: answer now */
    int done = 0;
    for (int ms = 0; ms < CTL_WAIT_MS && !done; ms++) {
        LOCK();
        done = ctl_req_done;
        UNLOCK();
        if (!done) host_sleep_ms(1);
    }
    LOCK();
    done = ctl_req_done && ctl_req_ok;
    ctl_req = CTL_REQ_NONE; ctl_req_done = 0; ctl_req_out = NULL;
    UNLOCK();
    return done;
}

/* ------------------------------------------------------------ helpers */
static const char *ctl_word(const char **p, size_t *n)   /* next space-separated word */
{
    const char *s = *p;
    while (*s == ' ' || *s == '\t') s++;
    const char *w = s;
    while (*s && *s != ' ' && *s != '\t') s++;
    *n = (size_t)(s - w);
    *p = s;
    return w;
}
static int ctl_is(const char *w, size_t n, const char *name) { return strlen(name) == n && !memcmp(w, name, n); }
/* Strict unsigned number: hex (hex = 1, "0x" allowed) or decimal ("0x"
 * means hex). No sign, no junk, no overflow. 1 = ok. */
static int ctl_num(const char *w, size_t n, int hex, uint64_t *v)
{
    if (n >= 2 && w[0] == '0' && (w[1] == 'x' || w[1] == 'X')) { hex = 1; w += 2; n -= 2; }
    if (!n || n > 20) return 0;
    uint64_t x = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned d;
        char c = w[i];
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (hex && c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return 0;
        unsigned base = hex ? 16 : 10;
        if (x > (UINT64_MAX - d) / base) return 0;
        x = x * base + d;
    }
    *v = x;
    return 1;
}
static int ctl_int(const char *w, size_t n, int lo, int hi, int *v)   /* decimal, optional '-' */
{
    size_t i = n && w[0] == '-';
    if (i == n || n - i > 7) return 0;
    int x = 0;
    for (; i < n; i++) {
        if (w[i] < '0' || w[i] > '9') return 0;
        x = x * 10 + (w[i] - '0');
    }
    if (w[0] == '-') x = -x;
    if (x < lo || x > hi) return 0;
    *v = x;
    return 1;
}

/* An optional last word monitor=N (-monitors): words w[0..k-1], the last
 * one given taken off if it is one. 1 = *head set (0 when there is none:
 * monitor 1); 0 = a monitor= word that is no monitor this VM has (an ERR
 * reply sent, naming cmd). */
static int ctl_monitor_arg(CtlConn *c, const char *cmd, const char **w, size_t *n, int k, int *head)
{
    *head = 0;
    int last = -1;
    for (int i = 0; i < k; i++) if (n[i]) last = i;
    if (last < 0 || n[last] < 8 || memcmp(w[last], "monitor=", 8)) return 1;
    int m;
    if (!ctl_int(w[last] + 8, n[last] - 8, 1, display_heads(), &m)) {
        ctl_reply(c, "ERR %s: monitor=N, N from 1 to %d (-monitors)", cmd, display_heads());
        return 0;
    }
    *head = m - 1;
    n[last] = 0;
    return 1;
}

/* The -keys escapes: \r \n \t \e \\ \xHH; any other \c is c. Writes at most
 * n bytes (the output is never longer than the input). */
static size_t ctl_unescape(const char *s, size_t n, uint8_t *out)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '\\' || i + 1 == n) { out[o++] = (uint8_t)s[i]; continue; }
        char c = s[++i];
        switch (c) {
        case 'r': out[o++] = '\r'; break;
        case 'n': out[o++] = '\n'; break;
        case 't': out[o++] = '\t'; break;
        case 'e': out[o++] = 0x1B; break;
        case 'x': {
            uint64_t v;
            if (i + 2 < n && ctl_num(s + i + 1, 2, 1, &v)) { out[o++] = (uint8_t)v; i += 2; }
            else out[o++] = 'x';
            break; }
        default: out[o++] = (uint8_t)c; break;
        }
    }
    return o;
}
/* A key by name: the table, or one letter or digit. 1 = found. */
static int ctl_key_find(const char *w, size_t n, uint8_t *sc, int *ext)
{
    char k[16];
    if (!n || n >= sizeof k) return 0;
    for (size_t i = 0; i < n; i++) k[i] = (char)(w[i] >= 'A' && w[i] <= 'Z' ? w[i] - 'A' + 'a' : w[i]);
    k[n] = 0;
    for (size_t i = 0; i < sizeof CTL_KEYS / sizeof CTL_KEYS[0]; i++)
        if (!strcmp(k, CTL_KEYS[i].name)) { *sc = CTL_KEYS[i].sc; *ext = CTL_KEYS[i].ext; return 1; }
    if (n == 1 && ((k[0] >= 'a' && k[0] <= 'z') || (k[0] >= '0' && k[0] <= '9'))) {
        for (int i = 1; i < (int)sizeof SC_PLAIN - 1; i++)
            if (SC_PLAIN[i] == k[0]) { *sc = (uint8_t)i; *ext = 0; return 1; }
    }
    return 0;
}
void ctl_reply(CtlConn *c, const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    int k = vsnprintf(b, sizeof b - 1, fmt, a);
    va_end(a);
    if (k < 0) k = 0;
    if ((size_t)k > sizeof b - 2) k = (int)sizeof b - 2;
    b[k++] = '\n';
    if (!c->send(c, b, (size_t)k)) c->closing = 1;
}
static void ctl_data(CtlConn *c, CtlOut *o, const char *what)
{
    if (o->bad) { ctl_reply(c, "ERR reply too large or out of memory"); return; }
    char h[96];
    int k = snprintf(h, sizeof h, "DATA %llu%s%s\n", (unsigned long long)o->n, what ? " " : "", what ? what : "");
    if (!c->send(c, h, (size_t)k) || (o->n && !c->send(c, o->p, o->n))) c->closing = 1;
}

static const char CTL_HELP[] =
    "commands (one reply each: OK ..., ERR ..., or DATA n followed by n bytes):\n"
    "  help                   this list\n"
    "  version                vslop's version and the control API's: vslop VERSION api N\n"
    "  screen [ppm]           the display as a PNG (or PPM) image (text mode: 720x400)\n"
    "                         (screen, screenshot, resize, mouse: monitor=N last for -monitors's N)\n"
    "  text                   the 80x25 text screen as text; not in graphics modes\n"
    "  screenshot [NAME]      save the screen as a PNG in the capture folder (-capture-dir; NAME a bare\n"
    "                         file name, default vslop-DATE-TIME.png); replies with its path\n"
    "  record start [NAME] [fps=N] [size=WxH]  record the screen (and -audio's sound) into the capture\n"
    "                         folder: NAME.avi (MJPEG + PCM) or NAME.mp4 (H.264 + AAC, Windows)\n"
    "  record stop | status   end the recording (the file is finished) / what it is doing\n"
    "  keys STRING            type STRING in the kbd layout; escapes \\r \\n \\t \\e \\\\ \\xHH\n"
    "  kbd [us|fi]            show or set the guest keyboard layout for keys and paste (as -kbd)\n"
    "  resize W H             ask the guest for a W x H display, as resizing the window does\n"
    "                         (virtio-gpu only; 640x480..3840x2160, W rounded down to a multiple of 8)\n"
    "  monitor [N on|off]     connect or disconnect monitor N (2..-monitors), as plugging its cable;\n"
    "                         alone: each monitor's state\n"
    "  key NAME [down|up|press]  one key by name: a-z 0-9 f1-f12 esc enter tab space backspace\n"
    "                         shift rshift ctrl rctrl alt ralt win menu up down left right home end\n"
    "                         pgup pgdn insert delete capslock ... (press = down then up, the default)\n"
    "  mouse X Y [BUTTONS [WHEEL]]  pointer to pixel X,Y of the screen; BUTTONS bit 0 left, 1 right,\n"
    "                         2 middle; virtio or USB tablet (-virtio-input, -usb), else PS/2 (relative, DOS)\n"
    "  reset                  reset the machine (the window's Machine > Reset)\n"
    "  poweroff               switch the machine off now, as pulling the plug: vslop exits\n"
    "  shutdown [SECONDS]     shut the guest down cleanly: through the guest agent when it can (the\n"
    "                         power button too if the guest still runs 30 s later), else the ACPI\n"
    "                         power button; with SECONDS (1-3600), switch the machine off then if it\n"
    "                         has not. shutdown button [SECONDS]: the power button only\n"
    "  pause / resume         stop / restart every virtual CPU (resume also retries a disk write the\n"
    "                         host drive refused, -werror stop; `stat` shows such a pause)\n"
    "                         crashed (stat's first line, -on-crash stop): CPUs stay stopped; regs,\n"
    "                         read, screen and snapshot save work; reset or poweroff (exit code 1/2)\n"
    "  snapshot save NAME     the whole machine (RAM, CPUs, devices; not disk contents) to NAME, a bare\n"
    "                         file name in -snapdir DIR or the working folder; never overwrites a file\n"
    "  snapshot load NAME     back to that state (same options and disks; refused, unchanged, if not)\n"
    "                         both need the machine paused; after load it stays paused until resume\n"
    "                         (a -config VM with a disk it writes: they hold the disks too)\n"
    "  snapshot check         can a snapshot be taken now? OK, or ERR with what stands in the way and\n"
    "                         what to do (3D in use, host USB devices, -hyperv; no pause needed)\n"
    "  snapshot take NAME [NOTE]  disk snapshot NAME with the running state (-config VM); pauses for it\n"
    "  snapshot restore NAME [KEEP]  disks and machine back to NAME (KEEP: the current state kept first);\n"
    "                         NAME, NOTE, KEEP with %XX for a space, % or line break; runs on if it ran\n"
    "  savestate              save the running state (disk snapshot \"Saved state\", -config VM) and\n"
    "                         switch off; the next start resumes from it and deletes it\n"
    "  regs                   CPU 0's registers\n"
    "  read GPA LEN           hex dump of guest-physical memory (GPA hex, LEN <= 65536)\n"
    "  stat                   where CPU 0 is and what it has been doing (as VSLOP_DEBUG=stat)\n"
    "  debug [FLAGS|off]      show or set VSLOP_DEBUG traces (stat,intr,keys,xhci,ahci,net,msr,frame,tpm,gdb) on vslop's console\n"
    "                         (crashtest: treat the next VM exit as one vslop cannot handle)\n"
    "  agent                  the guest agent (-agent): connected?, transfers, recent events\n"
    "  agent ip               the guest's interfaces: NAME MAC ADDR/PREFIX...; ... (one line; at once\n"
    "                         from the last list, renewed for the next ask when older than 10 s)\n"
    "  agent shutdown|reboot  ask the guest agent to shut the guest down or restart it\n"
    "  agent time-sync        set the guest's clock to the host's (also by itself after a snapshot\n"
    "                         load, a resume or host sleep)\n"
    "  clipboard              the guest's clipboard text, as its agent last sent it\n"
    "  clipboard set TEXT     put TEXT (keys' escapes) on the guest's clipboard, as a copy on the host does\n"
    "  drop NAME              send file NAME from the -agent-dir folder to the guest (a bare name)\n"
    "  mic [on|off]           the sound card's microphone (-mic): show, or switch it; off, the guest\n"
    "                         records silence and the host's capture device is closed\n"
    "  cdrom                  the CD drive's disc: OK cdrom NAME, or OK cdrom empty\n"
    "  cdrom insert tools|FILE  put the bundled guest tools disc, or FILE (a bare name ending in .iso\n"
    "                         in the VM's folder or -snapdir), into the CD drive; the guest sees a new disc\n"
    "  cdrom eject            take the disc out (the drive stays, empty)\n"
    "  disk                   the AHCI ports' disks: OK ahci N NAME; N NAME ...\n"
    "  disk attach FILE [bus=ahci]  a raw, VHD or VHDX disk image FILE (a bare name ending in .img, .raw,\n"
    "                         .vhd or .vhdx in the VM's folder or -snapdir) onto the first free AHCI port, as a\n"
    "                         SATA hot-plug; with -config also into vm.cfg, for the next start\n"
    "  disk detach N          take the extra disk on AHCI port N off (flushed first; refused while\n"
    "                         it has commands in flight), and out of vm.cfg\n"
    "  disk list              every hard disk: its name (hd, virtio1, ahci3...), controller, size in MB,\n"
    "                         \"grow\" or \"fixed\", file name; after a fixed one, a line with why\n"
    "  disk grow DISK SIZE    make the disk with that name larger while the guest runs, to SIZE MB (or\n"
    "                         40G, 1T; never smaller): NVMe and virtio-blk; the guest then extends its\n"
    "                         partition\n"
    "  cpu                    the CPUs: count, most, limit, what they use of the host now\n"
    "  cpu count N            N CPUs from now on, the guest running (-max-cpus M: up to M; Linux guests)\n"
    "  cpu limit PERCENT|off  the most of this computer's CPU time the guest CPUs may use, 100 = all its\n"
    "                         logical processors; any guest. Both go into vm.cfg with -config\n"
    "  memory                 the guest's memory in MB: what it started with, now, asked for, the most\n"
    "  memory set SIZE        ask for SIZE MB (or 6G) of memory in all while the guest runs, between -m and\n"
    "                         -mem-max; its driver (virtio-mem) does the change; kept in vm.cfg (mem-now)\n"
    "  usb                    the host USB devices (-usbdev) and their state\n"
    "  usb list [HOST[:PORT]] the devices a USB/IP server shares (default 127.0.0.1:3240)\n"
    "  usb attach ID [HOST[:PORT]]  plug the shared device with bus ID ID into the guest\n"
    "  usb detach ID          unplug it (it goes back to the host)\n"
    "  capture start [CARD] [NAME]  every frame of network card CARD (default 0) into NAME, a bare\n"
    "                         file name in the capture folder (default vslop-DATE-TIME.pcap); pcap\n"
    "  capture stop [CARD]    end it (the rest of its queue is still written); stat shows captures\n"
    "  nic                    the network cards: model, backend, cable in or out\n"
    "  nic N link on|off      plug network card N's cable in or pull it out (the guest sees the link\n"
    "                         come and go; no frames move while it is out)\n"
    "  dns reload [CARD]      read the dns-hosts= file(s) again (default: every card's); a file that\n"
    "                         does not parse leaves the old entries in use\n"
    "  dns log [CARD] [N]     the last N (default 10, at most 32) DNS queries of card CARD (default 0)\n"
    "                         with dns-log on, as its log file has them\n"
    "  gdb                    stop the machine; this connection then speaks GDB's remote protocol\n"
    "                         (for stock gdb: tools/vslop_ctl.py ... gdb-proxy PORT)\n"
    "  quit                   close this connection (the machine runs on)\n";

static void ctl_cmd_text(CtlConn *c)
{
    int w, h;
    LOCK();
    int fb = vga_fb_mode(&w, &h), m13 = vga_mode == 0x13;
    char rows[25][81];
    if (!fb && !m13)
        for (int r = 0; r < 25; r++) {
            int end = 0;
            for (int col = 0; col < 80; col++) {
                uint8_t ch = (uint8_t)disp_cell(r * 80 + col);
                rows[r][col] = ch >= 0x20 && ch < 0x7F ? (char)ch : ch == 0 ? ' ' : '.';
                if (rows[r][col] != ' ') end = col + 1;
            }
            rows[r][end] = 0;
        }
    UNLOCK();
    if (fb) { ctl_reply(c, "ERR graphics mode %dx%d: use screen", w, h); return; }
    if (m13) { ctl_reply(c, "ERR graphics mode 13h: use screen"); return; }
    CtlOut o = { 0 };
    for (int r = 0; r < 25; r++) co_printf(&o, "%s\n", rows[r]);
    ctl_data(c, &o, "text");
    free(o.p);
}

static void ctl_cmd_screen(CtlConn *c, int ppm, int head)
{
    int w = 0, h = 0;
    LOCK();
    uint32_t *px = display_head_capture(head, &w, &h);
    UNLOCK();
    if (!px && head) { ctl_reply(c, "ERR screen: monitor %d shows nothing now (the guest does not use it)", head + 1); return; }
    if (!px) { ctl_reply(c, "ERR out of memory"); return; }
    CtlOut o = { 0 };
    o.p = img_encode(px, w, h, ppm, &o.n);
    free(px);
    if (!o.p) { ctl_reply(c, "ERR out of memory"); return; }
    char what[48];
    snprintf(what, sizeof what, "%s %dx%d", ppm ? "ppm" : "png", w, h);
    ctl_data(c, &o, what);
    free(o.p);
}

/* Type bytes as key presses, as fast as the guest takes them. */
static void ctl_cmd_keys(CtlConn *c, const char *arg)
{
    static uint8_t buf[CTL_LINE_MAX];
    size_t n = ctl_unescape(arg, strlen(arg), buf);
    if (!n) { ctl_reply(c, "ERR keys: nothing to type"); return; }
    for (size_t i = 0, k; i < n; i += k) {   /* UTF-8; -kbd says which characters have keys */
        uint32_t cp;
        k = utf8_next(buf + i, n - i, &cp);
        if (!kbd_can_type(cp)) { ctl_reply(c, "ERR keys: no key types byte 0x%02X (at %u)", buf[i], (unsigned)i); return; }
    }
    for (size_t i = 0, k; i < n; i += k) {
        uint32_t cp;
        k = utf8_next(buf + i, n - i, &cp);
        int waited = 0;
        while (kbd_backlog() > 6) {
            if (waited >= CTL_WAIT_MS) {
                ctl_reply(c, "ERR keys: %s; typed %u of %u", ctl_paused ? "paused" : "the guest stopped taking keys",
                          (unsigned)i, (unsigned)n);
                return;
            }
            host_sleep_ms(4);
            waited += 4;
        }
        kbd_type_char(cp);
    }
    ctl_reply(c, "OK typed %u", (unsigned)n);
}

/* The BIOS key word for a make code (INT 09h's buffer), as the window gives
 * it: what the US layout types with the modifiers held. */
uint16_t ctl_key_word(uint8_t sc, int ext, uint8_t mods)
{
    if (ext) return (uint16_t)(sc << 8);
    if (sc >= 0x3B && sc <= 0x44) return (uint16_t)((sc + ((mods & 4) ? 0x2D : (mods & 2) ? 0x23 : (mods & 1) ? 0x19 : 0)) << 8);
    if (sc == 0x57) return 0x8500;
    if (sc == 0x58) return 0x8600;
    if (sc >= sizeof SC_PLAIN - 1) return 0;
    uint8_t ch = (uint8_t)((mods & 1) ? SC_SHIFT[sc] : SC_PLAIN[sc]);
    if (ch == 1) return 0;                             /* a modifier: no character */
    if (mods & 4) return (uint16_t)(sc << 8);          /* Alt+key */
    if ((mods & 2) && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'))) ch = (uint8_t)(ch & 0x1F);
    return (uint16_t)((sc << 8) | ch);
}
/* One key event, routed as the window routes a host key. */
static void ctl_key_event(CtlConn *c, uint8_t sc, int ext, int down)
{
    uint8_t bit = sc == 0x2A || sc == 0x36 ? 1 : sc == 0x1D ? 2 : sc == 0x38 ? 4 : 0;
    if (bit) c->mods = (uint8_t)(down ? c->mods | bit : c->mods & ~bit);
    if (input_kbd_active()) { input_kbd_scan(sc, ext, down); return; }
    if (!down) input_kbd_release(sc, ext);              /* went down there: comes up there too */
    kbd_raw(sc, ext, down, down ? ctl_key_word(sc, ext, c->mods) : 0);
}
static void ctl_cmd_key(CtlConn *c, const char *p)
{
    size_t n, an;
    const char *w = ctl_word(&p, &n);
    const char *a = ctl_word(&p, &an);
    size_t xn;
    ctl_word(&p, &xn);
    uint8_t sc;
    int ext;
    if (!ctl_key_find(w, n, &sc, &ext)) { ctl_reply(c, "ERR key: unknown key name (see help)"); return; }
    if (xn) { ctl_reply(c, "ERR key: NAME [down|up|press]"); return; }
    if (!an || ctl_is(a, an, "press")) { ctl_key_event(c, sc, ext, 1); ctl_key_event(c, sc, ext, 0); }
    else if (ctl_is(a, an, "down")) ctl_key_event(c, sc, ext, 1);
    else if (ctl_is(a, an, "up")) ctl_key_event(c, sc, ext, 0);
    else { ctl_reply(c, "ERR key: NAME [down|up|press]"); return; }
    ctl_reply(c, "OK");
}

/* The screen's size in pixels, as "screen" shows it (text: the window's
 * 720x400): display_size(), so a virtio-gpu scanout counts too - with
 * the VGA's mode here, a Windows guest on viogpudo (scanout 1024x768, the
 * VGA still at OVMF's 1280x800) got its clicks scaled to the wrong place. */
void ctl_screen_size(int *w, int *h)
{
    display_size(w, h);
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}
static void ctl_cmd_mouse(CtlConn *c, const char *p)
{
    size_t n[6];
    const char *w[6];
    int head;
    for (int i = 0; i < 6; i++) w[i] = ctl_word(&p, &n[i]);
    if (!ctl_monitor_arg(c, "mouse", w, n, 6, &head)) return;
    int x, y, b = 0, wh = 0;
    if (!ctl_int(w[0], n[0], 0, 65535, &x) || !ctl_int(w[1], n[1], 0, 65535, &y) ||
        (n[2] && !ctl_int(w[2], n[2], 0, 7, &b)) || (n[3] && !ctl_int(w[3], n[3], -127, 127, &wh)) || n[4] || n[5]) {
        ctl_reply(c, "ERR mouse: X Y [BUTTONS 0-7 [WHEEL -127..127]] [monitor=N], X and Y in screen pixels");
        return;
    }
    int sw, sh;
    if (head) {   /* another monitor: the tablet only (PS/2 is relative, it has no monitors) */
        if (!input_tablet_present() || !display_head_size(head, &sw, &sh) || sw < 1 || sh < 1) {
            ctl_reply(c, "ERR mouse: monitor %d needs the tablet and a picture on it", head + 1);
            return;
        }
    } else ctl_screen_size(&sw, &sh);
    if (x >= sw) x = sw - 1;
    if (y >= sh) y = sh - 1;
    if (input_tablet_present()) {
        int tx, ty;
        display_head_tablet(head, x, y, sw, sh, &tx, &ty);   /* one monitor: x * 32767 / (sw - 1), as before */
        input_tablet_event(tx, ty, b, wh);
        ctl_reply(c, "OK tablet %d,%d of %dx%d%s", x, y, sw, sh, input_tablet_active() ? "" : " (the guest is not reading the tablet now)");
        return;
    }
    /* PS/2 mouse: relative only, so move by the difference from the last
     * position given here. (Not atomic against the window's own mouse
     * input; both at once is not a case that matters.) */
    int dx = x - c->mx, dy = y - c->my;
    c->mx = x; c->my = y;
    ATOM_XCHG(&acc_dx, ATOM_XCHG(&acc_dx, 0) + dx);
    ATOM_XCHG(&acc_dy, ATOM_XCHG(&acc_dy, 0) + dy);
    ATOM_XCHG(&m_btn, b);
    kick();
    ctl_reply(c, "OK ps2 moved %d,%d%s", dx, dy, m_en ? "" : " (no guest reads the PS/2 mouse now)");
}

static void ctl_cmd_read(CtlConn *c, const char *p)
{
    size_t an, ln, xn;
    const char *a = ctl_word(&p, &an), *l = ctl_word(&p, &ln);
    ctl_word(&p, &xn);
    uint64_t gpa, len;
    if (!ctl_num(a, an, 1, &gpa) || !ctl_num(l, ln, 0, &len) || xn) { ctl_reply(c, "ERR read: GPA LEN (GPA in hex, LEN decimal or 0x hex)"); return; }
    if (!len || len > CTL_READ_MAX) { ctl_reply(c, "ERR read: LEN must be 1 to %u", (unsigned)CTL_READ_MAX); return; }
    static uint8_t b[CTL_READ_MAX];
    LOCK();
    int ok = gpa_read(gpa, b, len);
    UNLOCK();
    if (!ok) { ctl_reply(c, "ERR read: %llX+%llX is not all guest RAM", (unsigned long long)gpa, (unsigned long long)len); return; }
    CtlOut o = { 0 };
    for (uint64_t i = 0; i < len; i += 16) {
        char hex[16 * 3 + 1], asc[17];
        int k = 0, m = 0;
        for (uint64_t j = i; j < i + 16; j++) {
            if (j < len) {
                k += snprintf(hex + k, sizeof hex - (size_t)k, " %02x", b[j]);
                asc[m++] = b[j] >= 0x20 && b[j] < 0x7F ? (char)b[j] : '.';
            } else k += snprintf(hex + k, sizeof hex - (size_t)k, "   ");
        }
        asc[m] = 0;
        co_printf(&o, "%016llx:%s  %s\n", (unsigned long long)(gpa + i), hex, asc);
    }
    ctl_data(c, &o, "text");
    free(o.p);
}

static void ctl_cmd_regs(CtlConn *c)
{
    CtlOut o = { 0 };
    if (!ctl_cpu0_call(CTL_REQ_REGS, NULL)) { ctl_reply(c, "ERR CPU 0 did not answer within %d ms", CTL_WAIT_MS); return; }
    static const char *const gn[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
    static const char *const sn[6] = { "cs", "ss", "ds", "es", "fs", "gs" };
    const CtlRegs *r = &ctl_req_regs;   /* written by CPU 0 before it said done; no one writes it now */
    for (int i = 0; i < 16; i++) co_printf(&o, "%-3s %016llx%s", gn[i], (unsigned long long)r->gpr[i], i % 4 == 3 ? "\n" : "  ");
    co_printf(&o, "rip %016llx  rflags %016llx\n", (unsigned long long)r->rip, (unsigned long long)r->rflags);
    for (int i = 0; i < 6; i++) co_printf(&o, "%s %04x base %016llx%s", sn[i], r->sel[i], (unsigned long long)r->base[i], i % 2 ? "\n" : "  ");
    co_printf(&o, "cr0 %016llx  cr2 %016llx  cr3 %016llx\ncr4 %016llx  efer %016llx\n",
              (unsigned long long)r->cr0, (unsigned long long)r->cr2, (unsigned long long)r->cr3,
              (unsigned long long)r->cr4, (unsigned long long)r->efer);
    ctl_data(c, &o, "text");
    free(o.p);
}

static void ctl_cmd_stat(CtlConn *c)
{
    CtlOut o = { 0 };
    int w, h;
    LOCK();
    if (vm_crashed) co_printf(&o, "crashed: %s\n", vm_crash_reason());
    co_printf(&o, "paused %d, %d CPU%s, apic %d\n", ctl_paused || disk_hold || vm_crashed, cpu_on_count(), cpu_on_count() > 1 ? "s" : "", g_apic);
    if (vga_fb_mode(&w, &h)) co_printf(&o, "display: framebuffer %dx%d\n", w, h);
    else co_printf(&o, "display: %s\n", vga_mode == 0x13 ? "mode 13h" : "text 80x25");
    co_printf(&o, "pic master irr %02X isr %02X imr %02X, slave irr %02X isr %02X imr %02X\n",
              pic_m.irr, pic_m.isr, pic_m.imr, pic_s.irr, pic_s.isr, pic_s.imr);
    co_printf(&o, "disk since start: %llu reads (%.1f MB), %llu writes (%.1f MB), %llu failed\n",
              (unsigned long long)disk_st_rd, (double)disk_st_rd_b / 1048576.0,
              (unsigned long long)disk_st_wr, (double)disk_st_wr_b / 1048576.0, (unsigned long long)disk_st_fail);
    {
        char m[768];
        if (disk_guard_msg(m, sizeof m)) co_printf(&o, "disk: PAUSED: %s\n", m);
        if (hd.present && hd.path && !hd.ro) {
            char vol[512];
            uint64_t fr = host_free_space(hd.path, vol, sizeof vol);
            if (fr == UINT64_MAX) co_printf(&o, "disk: host drive of %s: free space unknown", hd.path);
            else co_printf(&o, "disk: host drive %s: %llu MB free", vol, (unsigned long long)(fr >> 20));
            co_printf(&o, " (-disk-reserve %llu MB, -werror %s)\n", (unsigned long long)(g_disk_reserve >> 20),
                      g_werror_stop ? "stop" : "report");
        }
    }
    co_printf(&o, "keyboard: %u PS/2 bytes waiting\n", (unsigned)(kq_w - kq_r));
    co_printf(&o, "acpi: pm1 sts %04X en %04X, power button presses %d\n", pm1_sts, pm1_en, (int)pm_pwrbtn_presses);
    if (g_audio) { char as[2048]; hda_stat(as, sizeof as); co_put(&o, as, strlen(as)); co_put(&o, "\n", 1); }   /* four lines */
    if (g_tpm) { char ts[512]; tpm_stat(ts, sizeof ts); co_printf(&o, "%s\n", ts); }
    { char rs[1024]; nr_stat(rs, sizeof rs); if (*rs) co_put(&o, rs, strlen(rs)); }   /* rate= (net_rate.h) */
    {   /* doorbells against exits (core/doorbell.h); on the heap: up to DOORBELL_MAX lines */
        char *ds = (char *)malloc(8192);
        if (ds) { doorbell_stat(ds, 8192); co_put(&o, ds, strlen(ds)); free(ds); }
    }
    UNLOCK();
    { char cs[2048]; ncap_stat(cs, sizeof cs); if (*cs) co_put(&o, cs, strlen(cs)); }   /* takes the lock itself */
    { char ds[2048]; ndc_stat(ds, sizeof ds); if (*ds) co_put(&o, ds, strlen(ds)); }    /* the same */
    { char is[2048]; inet_stat(is, sizeof is); if (*is) co_put(&o, is, strlen(is)); }   /* the same */
    { char bs[1024]; bridge_stat(bs, sizeof bs); if (*bs) co_put(&o, bs, strlen(bs)); }  /* the same */
    {   /* the same; on the heap: a TCP and a pipe connection may ask at once */
        char *ls = (char *)malloc(16384);
        if (ls) { ndl_stat(ls, 16384); if (*ls) co_put(&o, ls, strlen(ls)); free(ls); }
    }
    co_printf(&o, "usb: keyboard %s, tablet %s\n", g_usb ? (usb_kbd_active() ? "read by the guest" : "idle") : "none",
              g_usb ? (usb_tablet_active() ? "read by the guest" : "idle") : "none");
    { char gs[320]; vgpu_stat(gs, sizeof gs); if (g_vga_virtio) co_printf(&o, "%s\n", gs); }
    if (g_vinput) { char vs[256]; vin_stat(vs, sizeof vs); co_printf(&o, "%s\n", vs); }
    if (g_mem_max) { char vs[300]; vmem_stat(vs, sizeof vs); co_printf(&o, "%s\n", vs); }
    if (g_rng) { char rs[200]; vrng_stat(rs, sizeof rs); co_printf(&o, "%s\n", rs); }
    { char us[4096]; usb_pass_stat(us, sizeof us); if (*us) co_put(&o, us, strlen(us)); }
    if (ctl_media) { char rs[600]; ctl_media->stat(rs, sizeof rs); co_printf(&o, "%s\n", rs); }
    { char ms[400]; mem_pages_stat(ms, sizeof ms, (uint64_t)ram_size + ram_high); co_printf(&o, "%s\n", ms); }
    co_printf(&o, "sandbox: %s\n", sandbox_status());
    if (!ctl_cpu0_call(CTL_REQ_STAT, &o)) co_printf(&o, "cpu 0: did not answer within %d ms\n", CTL_WAIT_MS);
    ctl_data(c, &o, "text");
    free(o.p);
}

/* Pause or resume without waiting for the CPUs to stop: the control
 * port's pause/resume and the window's Machine > Pause (vslop.c,
 * ui_sdl.h; any thread, the lock not held). CTL_PAUSE_CRASHED: refused,
 * the machine crashed. Else 1 if it was paused before, 0 if not;
 * *held: a held disk write was being retried (resume). */
int ctl_pause_set(int on, int *held)
{
    LOCK();
    if (!on && vm_crashed) { UNLOCK(); return CTL_PAUSE_CRASHED; }
    int was = ctl_paused;
    if (held) *held = disk_hold != 0;
    ctl_paused = on;
    if (!on) disk_guard_resume();   /* a held disk write: try it again now */
    UNLOCK();
    ctl_plat_kick(1);
    ctl_park_wake();
    return was;
}

/* after a pause: 1 once every CPU is parked, 0 if not within CTL_WAIT_MS */
static int ctl_pause_wait(void)
{
    for (int ms = 0; ms < CTL_WAIT_MS; ms += 10) {
        if (ctl_all_parked()) return 1;
        host_sleep_ms(10);
        ctl_plat_kick(1);
    }
    return 0;
}

/* Before a snapshot save, the machine pausing or paused: a guest-agent
 * message half sent or received cannot be saved (snap_dev_check() refuses
 * it), and while the guest is stopped it stays half way - its agent sends
 * and reads every few seconds, so a pause often lands in one. The guest
 * runs a moment and stops again, until the message is through or about a
 * second has gone by (then the save refuses, as before). Not while a
 * debugger or a held disk write keeps the CPUs stopped anyway.
 * 1 = every CPU parked again (or nothing to wait for). */
#define CTL_SETTLE_MS 1000
static int ctl_agent_settle(void)
{
    for (int ms = 0; ms < CTL_SETTLE_MS && !vm_crashed && !gdb_hold && !disk_hold && agent_mid_message(); ms += 10) {
        if (!ms) log_debug("agent", "snapshot save: the guest agent is mid-message; the guest runs a moment to finish it");
        LOCK(); ctl_paused = 0; UNLOCK();
        ctl_plat_kick(1);
        ctl_park_wake();
        host_sleep_ms(5);
        LOCK(); ctl_paused = 1; UNLOCK();
        ctl_plat_kick(1);
        if (!ctl_pause_wait()) return 0;
    }
    return 1;
}

static void ctl_cmd_pause(CtlConn *c, int on)
{
    int held = 0, was = ctl_pause_set(on, &held);
    if (was == CTL_PAUSE_CRASHED) {
        ctl_reply(c, "ERR crashed: %s (reset or poweroff; snapshot save, regs, read and screen work)", vm_crash_reason());
        return;
    }
    if (!on && held) { ctl_reply(c, "OK resuming: retrying the held disk write (stat says if it is still held)"); return; }
    if (!on && was) agent_time_sync_soon();   /* the guest's clock stood still while paused, on some hypervisors */
    if (!on) { ctl_reply(c, was ? "OK resumed" : "OK was not paused"); return; }
    if (ctl_pause_wait()) { ctl_reply(c, "OK paused"); return; }
    ctl_reply(c, "ERR not every CPU stopped within %d ms (still pausing)", CTL_WAIT_MS);
}

/* Server thread, machine paused: the moment a snapshot's clocks are taken
 * (a save) or set (a load) as of - every CPU's TSC (the platform's
 * ctl_plat_snap_cpus() marks it: WHP's host TSC, KVM's host_ns()) and the
 * devices' clocks (snap_now_ns, snap_fmt.h: PIT, port 61h, CMOS, the ACPI
 * PM timer). One moment for both: whatever runs between the devices and
 * the CPUs (a load applies every device section, then the CPUs take their
 * turns) moves neither against the other. 0.6.5: the load set the
 * devices' clocks as of their own sections and the TSCs as of the CPUs'
 * batch, later; a 4-CPU Linux guest on WHP saw the ACPI PM timer 158 ms
 * ahead of its TSC and dropped the TSC. Kept until ctl_snap_busy is
 * cleared, which ends it. */
static void ctl_snap_moment(int load)
{
    snap_now_ns = host_ns();
    ctl_plat_snap_cpus(1, load);
}
/* A load's devices and CPU states, as of one moment (ctl_snap_moment()):
 * snap_apply_file(sf, 1, ctl_snap_cpus), the CPUs' states then set by
 * ctl_snap_cpu_all(2). */
static int ctl_snap_apply(const SnapFile *sf)
{
    ctl_snap_moment(1);
    char why[200];
    LOCK();
    int ok = cpuhp_load_match(why, sizeof why) ? snap_apply_file(sf, 1, ctl_snap_cpus) : snap_fail("a CPU could not be added: %s", why);
    UNLOCK();
    return ok;
}
/* Server thread, machine paused: every CPU runs `op` (1 read, 2 set) on
 * its own thread. 1 = all did. The CPUs answer one after another, at their
 * next look; every CPU's TSC comes out as of one moment, not each as of
 * its own read or write (0.6.5: a 4-CPU Linux guest on WHP found its CPUs'
 * TSCs apart after a load and dropped the TSC): a read's moment is taken
 * here, a write's by ctl_snap_apply() before the devices were set. */
/* -max-cpus: a save reads the CPUs there are, a load sets those of the
 * snapshot (ctl_snap_apply() made them), a try before that asks those of
 * them that are there already. */
static int ctl_snap_has(int op, int cpu) { return cpu_on(cpu) && (op == 1 || cpuhp_load_has(cpu)); }
static int ctl_snap_cpu_all(int op)
{
    if (!ctl_snap_cpus) {
        ctl_snap_cpus = (CpuState *)calloc(64, sizeof *ctl_snap_cpus);
        if (!ctl_snap_cpus) return 0;
    }
    int n = g_ncpu < 64 ? g_ncpu : 64;
    if (op == 1 || !snap_now_ns) ctl_snap_moment(op == 2);   /* a save's moment: the devices are built as of it */
    for (int i = 0; i < n; i++) if (ctl_snap_has(op, i)) ATOM_XCHG(&ctl_snap_req[i], (atom_t)op);
    ctl_park_wake();   /* parked CPUs answer at their next look */
    int done = 0;
    for (int ms = 0; ms < CTL_WAIT_MS && !done; ms += 10) {
        ctl_plat_kick(1);
        done = 1;
        for (int i = 0; i < n; i++) if (ctl_snap_has(op, i)) done &= ctl_snap_req[i] == 3 || ctl_snap_req[i] == 4;
        if (!done) host_sleep_ms(10);
    }
    int ok = 1;
    for (int i = 0; i < n; i++) if (ctl_snap_has(op, i)) ok &= ATOM_XCHG(&ctl_snap_req[i], 0) == 3;
    return ok;
}
/* After a load's check pass put each CPU's state in ctl_snap_cpus and
 * before anything changes: what the host can be asked without a change
 * (the Hyper-V enlightenments' state, format 6) is asked on each CPU, and
 * the state of a hypervisor that ran in the guest (format 7) is tried on
 * each CPU and the CPU put back, so a state the host refuses changes
 * nothing. 1 = nothing against it (or nothing to ask). */
static int ctl_snap_try(char *err, size_t errn)
{
    int n = g_ncpu < 64 ? g_ncpu : 64, need_hv = 0, need_nest = 0;
    for (int i = 0; ctl_snap_cpus && i < n; i++) {
        need_hv |= ctl_snap_cpus[i].hv_n != 0 || ctl_snap_cpus[i].hv_blob_n[0] || ctl_snap_cpus[i].hv_blob_n[1] ||
                   ctl_snap_cpus[i].hv_blob_n[2];
        need_nest |= ctl_snap_cpus[i].nest_n != 0;
    }
    if (!(need_hv && snap_hv_ops && snap_hv_ops->try_cpu) && !(need_nest && snap_nest_ops && snap_nest_ops->try_set)) return 1;
    for (int i = 0; i < n; i++) ctl_snap_why[i][0] = 0;
    if (ctl_snap_cpu_all(5)) return 1;
    const char *why = "a CPU did not answer";
    for (int i = n - 1; i >= 0; i--) if (ctl_snap_why[i][0]) why = ctl_snap_why[i];
    snprintf(err, errn, "%s; nothing was changed", why);
    return 0;
}
/* Every CPU sets its state from ctl_snap_cpus (op 2). 0: err says which
 * CPU refused and why (the platform's snap_cpu_fail()). */
static int ctl_snap_set_all(char *err, size_t errn)
{
    snap_cpu_why_clear();
    if (ctl_snap_cpu_all(2)) { snap_hv_after_cpus(); return 1; }
    int n = g_ncpu < 64 ? g_ncpu : 64;
    for (int i = 0; i < n; i++)
        if (snap_cpu_why(i)[0]) return snprintf(err, errn, "CPU %d refused its state: %s", i, snap_cpu_why(i)), 0;
    snprintf(err, errn, "a CPU refused its state");
    return 0;
}

/* "snapshot save NAME" / "snapshot load NAME" (docs/ROADMAP.md Stage V,
 * src/core/vslop_snap.c): the whole machine - RAM, every vCPU (registers, MSRs,
 * x87/SSE/AVX, local APIC, pending events) and every device - to a file
 * and back. The machine must be paused (every CPU parked: nothing mutates
 * device state meanwhile). Load reads and checks the whole file first and
 * changes nothing if it is refused (wrong -m, -smp, devices, disks, TPM
 * file, platform); then RAM and devices, then each CPU on its own thread;
 * the machine stays paused until "resume". Disk contents are not part of
 * a snapshot (src/core/vslop_snap_dev.c). Not while gdb is attached.
 * NAME, not a path (fixes bench report 2026-12-17 18:13, security): see
 * src/core/vslop_snap.c's snap_name_ok()/snap_path() and g_snapdir (-snapdir DIR). */
/* The snapshot itself, for the control port and the window's Machine
 * menu (vslop.c; not a vCPU's thread: it waits for them). NAME (n bytes)
 * as snap_path() takes it. 1 = done; *msg (msgn bytes) the reply's text
 * after OK/ERR. */
/* Live snapshots (0.3): a VM started from its folder (-config) with a
 * disk it writes - "snapshot save/load NAME" are its disk snapshot NAME
 * together with the running state (disk/disk_snap.h dsnap_live(); the
 * state file Snapshots/{UUID}.state, linked by its DSN0 section). The
 * disks' side is disk snapshots' crash-safe order; the state is built and
 * checked in full before a disk changes where that can be done first. */
typedef struct { SnapFile sf; int open; } CtlLive;
static int ctl_live_save(void *ctx, const char *path, const DsStateLink *l, char *err, size_t errn)
{
    (void)ctx;
    snap_link_set((uint32_t)l->snap, l->file);
    int ok = snap_save_ex(path, ctl_snap_cpus);
    snap_link_set(0, NULL);
    if (!ok) snprintf(err, errn, "%s", snap_err);
    return ok;
}
static int ctl_live_check(void *ctx, const char *path, const DsStateLink *l, char *err, size_t errn)
{
    CtlLive *c = (CtlLive *)ctx;
    snap_link_set((uint32_t)l->snap, l->file);   /* until ctl_snapshot_live() is done */
    if (!snap_open(path, &c->sf)) { snprintf(err, errn, "%s", snap_err); return 0; }
    c->open = 1;
    LOCK();
    snap_err[0] = 0;
    int ok = snap_apply_file(&c->sf, 0, ctl_snap_cpus);   /* everything checked: nothing changes if refused */
    UNLOCK();
    if (!ok) snprintf(err, errn, "%s", snap_err);
    else ok = ctl_snap_try(err, errn);   /* the host's say on the CPUs' Hyper-V or a guest hypervisor's state, still before any change */
    return ok;
}
static int ctl_live_apply(void *ctx, char *err, size_t errn)
{
    CtlLive *c = (CtlLive *)ctx;
    char qwhy[200];
    if (!snap_dev_quiesce(qwhy, sizeof qwhy)) { snprintf(err, errn, "%s", qwhy); return 0; }   /* before anything is applied */
    if (!snap_load_ram(&c->sf)) { snprintf(err, errn, "%s; RAM is half loaded", snap_err); return 0; }
    int ok = ctl_snap_apply(&c->sf);
    if (!ok) { snprintf(err, errn, "%s", snap_err); return 0; }
    return ctl_snap_set_all(err, errn);
}
static int ctl_snapshot_live(int load, const char *name, const char *extra, char *msg, size_t msgn)
{
    const char *what = load ? "load" : "save";
    if (drives_hot_changed())   /* the running disks are no longer the ones vm.cfg and snapshots.cfg name */
        return snprintf(msg, msgn, "snapshot %s: a disk was attached or detached since the VM started; disk snapshots "
                                   "and save state need the disks it started with: power it off and start it again first", what), 0;
    {   /* the disks' worker threads idle before the disks are flushed and the state is saved or loaded */
        char qwhy[200];
        if (!snap_dev_quiesce(qwhy, sizeof qwhy)) return snprintf(msg, msgn, "snapshot %s: %s", what, qwhy), 0;
    }
    Disk *run[DSNAP_MAX_DISKS];
    int n = 0;
    for (Disk *d; n < DSNAP_MAX_DISKS && (d = drive_writable(n)); n++) run[n] = d;
    for (int k = 0; k < n; k++)   /* what the snapshot's images freeze is on the host's disk */
        if (!disk_flush(run[k])) return snprintf(msg, msgn, "snapshot %s: %s could not be flushed", what, run[k]->path ? run[k]->path : "a disk"), 0;
    if (!load) {
        LOCK();
        snap_err[0] = 0;
        int ok = snap_dev_check();   /* the save's refusals before any disk changes */
        UNLOCK();
        if (!ok) return snprintf(msg, msgn, "snapshot save: %s", snap_err), 0;
        if (!ctl_snap_cpu_all(1)) return snprintf(msg, msgn, "snapshot save: a CPU did not give its state"), 0;
    } else if (!ctl_snap_cpus && !(ctl_snap_cpus = (CpuState *)calloc(64, sizeof *ctl_snap_cpus))) {
        return snprintf(msg, msgn, "snapshot load: out of memory"), 0;
    }
    if (load) {   /* before any disk or machine state changes: host-threaded devices must be idle */
        char qwhy[200];
        if (!snap_dev_quiesce(qwhy, sizeof qwhy)) return snprintf(msg, msgn, "snapshot load: %s", qwhy), 0;
    }
    CtlLive c;
    memset(&c, 0, sizeof c);
    DsLiveOps ops = { &c, run, n, ctl_live_save, ctl_live_check, ctl_live_apply };
    char m[1200];
    int r = dsnap_live(cfg_file, load, name, extra, &ops, m, sizeof m);
    snap_link_set(0, NULL);
    if (c.open) snap_close(&c.sf);
    if (r < 0) {   /* the disks are the new state's, the machine is not: it must not run on (fail closed) */
        vm_crash_set(m);
        return snprintf(msg, msgn, "snapshot %s: %s: the machine is stopped as crashed (reset or poweroff)%s", what, m,
                        load ? "; the snapshot is unchanged and can be loaded again" : ""), 0;
    }
    if (!r) return snprintf(msg, msgn, "snapshot %s: %s", what, m), 0;
    snprintf(msg, msgn, "%s", m);
    return 1;
}

static int ctl_snapshot_held(int load, const char *a, size_t an, char *msg, size_t msgn);
int ctl_snapshot(int load, const char *a, size_t an, char *msg, size_t msgn)
{
    if (!load && ctl_paused && !ctl_agent_settle())
        return snprintf(msg, msgn, "snapshot save: not every CPU stopped within %d ms", CTL_WAIT_MS), 0;
    ctl_snap_busy_set(1);
    int ok = ctl_snapshot_held(load, a, an, msg, msgn);
    ctl_snap_busy_set(0);
    return ok;
}
/* Load: the file is read and checked whole except the RAM's bytes; only
 * then the RAM is read into guest memory, then the devices and CPUs set.
 * A read that fails in the RAM leaves it half loaded: the machine is
 * marked crashed (every CPU stays stopped; reset or poweroff). */
static int ctl_snapshot_held(int load, const char *a, size_t an, char *msg, size_t msgn)
{
    const char *what = load ? "load" : "save";
#define CTL_SNAP_ERR(...) do { snprintf(msg, msgn, __VA_ARGS__); return 0; } while (0)
    if (load && vm_crashed) CTL_SNAP_ERR("snapshot load: the machine crashed; reset it first");
    if (!ctl_paused && !vm_crashed) CTL_SNAP_ERR("snapshot %s: pause the machine first", what);
    if (gdb_session_on()) CTL_SNAP_ERR("snapshot %s: not while gdb is attached", what);
    if (load) {   /* the vCPUs are parked: host-threaded devices must be quiesced before anything is read or applied */
        char qwhy[200];
        if (!snap_dev_quiesce(qwhy, sizeof qwhy)) CTL_SNAP_ERR("snapshot load: %s", qwhy);
    }
    char path[768];
    if (!snap_path(a, an, path, sizeof path))
        CTL_SNAP_ERR("snapshot %s: NAME must be a bare file name (no / \\ : , not . or .., not empty, "
                     "not a Windows device name, not ending in . or space)", what);
    if (cfg_file && drive_writable(0)) {   /* a VM folder with a disk: live snapshots */
        char name[256];
        snprintf(name, sizeof name, "%.*s", (int)(an < sizeof name ? an : sizeof name - 1), a);
        char m[700];
        if (!ctl_snapshot_live(load, name, NULL, m, sizeof m)) return snprintf(msg, msgn, "%s", m), 0;
        snprintf(msg, msgn, load ? "snapshot loaded (paused; resume to run): %s" : "snapshot saved: %s", m);
        return 1;
    }
    if (!load) {
        if (snap_exists(path)) CTL_SNAP_ERR("snapshot save: %.*s already exists", (int)an, a);
        char qwhy[200];   /* the disks' worker threads idle: the RAM is written after the lock is let go */
        if (!snap_dev_quiesce(qwhy, sizeof qwhy)) CTL_SNAP_ERR("snapshot save: %s", qwhy);
        if (!ctl_snap_cpu_all(1)) CTL_SNAP_ERR("snapshot save: a CPU did not give its state");
        if (!snap_save_ex(path, ctl_snap_cpus)) CTL_SNAP_ERR("snapshot save: %s", snap_err);
        snprintf(msg, msgn, "snapshot saved");
        return 1;
    }
    SnapFile sf;
    if (!snap_open(path, &sf)) CTL_SNAP_ERR("snapshot load: %.*s: %s", (int)an, a, snap_err);
    if (!ctl_snap_cpus) ctl_snap_cpus = (CpuState *)calloc(64, sizeof *ctl_snap_cpus);
    if (!ctl_snap_cpus) { snap_close(&sf); CTL_SNAP_ERR("snapshot load: out of memory"); }
    LOCK();
    snap_err[0] = 0;
    int ok = snap_apply_file(&sf, 0, ctl_snap_cpus);  /* check everything: nothing changes if refused */
    UNLOCK();
    if (!ok) { snap_close(&sf); CTL_SNAP_ERR("snapshot load: %s", snap_err); }
    char terr[300];
    if (!ctl_snap_try(terr, sizeof terr)) { snap_close(&sf); CTL_SNAP_ERR("snapshot load: %s", terr); }
    if (!snap_load_ram(&sf)) {
        char why[300];
        snprintf(why, sizeof why, "snapshot load: %s; RAM is half loaded", snap_err);
        vm_crash_set(why);
        snap_close(&sf);
        CTL_SNAP_ERR("%s: the machine is stopped as crashed (reset or poweroff)", why);
    }
    int applied = ctl_snap_apply(&sf);
    snap_close(&sf);
    if (!applied) CTL_SNAP_ERR("snapshot load: %s (the machine is now partly loaded: reset it)", snap_err);
    char serr[300];
    if (!ctl_snap_set_all(serr, sizeof serr)) {   /* RAM and devices are the snapshot's, a CPU is not: it must not run on */
        char why[400];
        snprintf(why, sizeof why, "snapshot load: %s", serr);
        vm_crash_set(why);
        CTL_SNAP_ERR("%s (the machine is now partly loaded and stopped: reset or power it off; the snapshot file "
                     "is unchanged)", why);
    }
#undef CTL_SNAP_ERR
    snprintf(msg, msgn, "snapshot loaded (paused; resume to run)");
    return 1;
}

/* A word of "snapshot take|restore" with %XX decoded (a name or note may
 * hold spaces; vmlib.c's vl_pct() encodes). Bytes below 0x20 other than
 * a tab stay refused by dsnap_live()'s checks. 1 = ok. */
static int ctl_pct(const char *w, size_t n, char *out, size_t outn)
{
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned ch = (unsigned char)w[i];
        if (ch == '%') {
            uint64_t v;
            if (n - i < 3) return 0;
            if (!ctl_num(w + i + 1, 2, 1, &v)) return 0;
            ch = (unsigned)v;
            i += 2;
        }
        if (!ch || k + 1 >= outn) return 0;
        out[k++] = (char)ch;
    }
    out[k] = 0;
    return 1;
}
/* "snapshot take NAME [NOTE]", "snapshot restore NAME [KEEP]": the VM's
 * disk snapshots with the running state (a -config VM with a disk it
 * writes), as `vslop -snapshot VM take|restore` and vslop-manager do it
 * for a running VM (ctl/vmlib.c). Unlike save/load, the machine need not
 * be paused: it is paused for the operation and runs on afterwards if it
 * ran before (a restore: from the restored state). */
static void ctl_cmd_dsnap(CtlConn *c, int restore, const char *p)
{
    const char *what = restore ? "restore" : "take";
    size_t an, en, xn;
    const char *a = ctl_word(&p, &an), *e = ctl_word(&p, &en);
    ctl_word(&p, &xn);
    static char name[DSNAP_NAME_MAX * 3 + 8], extra[DSNAP_NOTE_MAX * 2 + 8];
    if (!an || xn || !ctl_pct(a, an, name, sizeof name) || (en && !ctl_pct(e, en, extra, sizeof extra))) {
        ctl_reply(c, "ERR snapshot %s NAME [%s] (%%XX for a space, %%, or a line break)", what, restore ? "KEEP" : "NOTE");
        return;
    }
    if (!cfg_file || !drive_writable(0)) {
        ctl_reply(c, "ERR snapshot %s: this VM was not started from its folder (-config) with a disk it writes: "
                     "it has no disk snapshots (snapshot save|load NAME hold the running state alone)", what);
        return;
    }
    if (vm_crashed) { ctl_reply(c, "ERR snapshot %s: the machine crashed; reset it first", what); return; }
    if (gdb_session_on()) { ctl_reply(c, "ERR snapshot %s: not while gdb is attached", what); return; }
    if (!restore && !snap_can_save()) { ctl_reply(c, "ERR snapshot take: %s", snap_err); return; }   /* before pausing */
    int was = ctl_pause_set(1, NULL);
    if (was == CTL_PAUSE_CRASHED) { ctl_reply(c, "ERR snapshot %s: the machine crashed; reset it first", what); return; }
    char msg[1400];
    int ok = 0;
    if (!ctl_pause_wait() || (!restore && !ctl_agent_settle()))
        snprintf(msg, sizeof msg, "snapshot %s: not every CPU stopped within %d ms", what, CTL_WAIT_MS);
    else {
        ctl_snap_busy_set(1);
        ok = ctl_snapshot_live(restore, name, en ? extra : NULL, msg, sizeof msg);
        ctl_snap_busy_set(0);
    }
    if (!was && !vm_crashed) ctl_pause_set(0, NULL);   /* it ran before: on it goes */
    ctl_reply(c, "%s %s%s", ok ? "OK" : "ERR", msg, ok && was ? " (still paused, as before)" : "");
}

/* ------------------------------------------------------------ CD disc */
Disk *ctl_cdrom_drive(int tools)
{
    if (tools && tools_cd.drive) return &tools_cd;
    return cd.drive ? &cd : tools_cd.drive ? &tools_cd : NULL;
}
static const char *ctl_cdrom_name(const Disk *d) { return d == &tools_cd ? "the guest tools CD drive" : "the CD drive"; }
static const char *ctl_base_name(const char *p)
{
    const char *b = p;
    for (const char *s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}
int ctl_cdrom_insert(int tools, const char *path, char *msg, size_t msgn)
{
    Disk *d = ctl_cdrom_drive(tools);
    if (!d) return snprintf(msg, msgn, "cdrom: this machine has no CD drive (it started with -cd-drive off, or with no place left for one; "
                                   "start it without -cd-drive off, or with -cdrom FILE)"), 0;
    if (tools) path = vm_opts.tools_default;
    if (!path || !*path) return snprintf(msg, msgn, "cdrom: no guest tools disc (vslop-tools.iso beside vslop) in this build"), 0;
    Disk nd, old;
    char err[300];
    if (!cd_media_open(&nd, path, err, sizeof err))
        return snprintf(msg, msgn, "cdrom: %s: %s%s", ctl_base_name(path), err,
                        tools ? " (vslop-tools.iso belongs beside vslop; tools/make_guest_tools.py builds it)" : ""), 0;
    LOCK();
    int ok = cd_media_swap(d, &nd, &old);
    UNLOCK();
    if (!ok) {
        cd_media_close(&nd);
        return snprintf(msg, msgn, "cdrom: %s holds a VirtualBox image, which cannot be changed while the machine runs", ctl_cdrom_name(d)), 0;
    }
    cd_media_close(&old);
    snprintf(msg, msgn, "cdrom: %s in %s", ctl_base_name(path), ctl_cdrom_name(d));
    return 1;
}
int ctl_cdrom_eject(char *msg, size_t msgn)
{
    Disk *d = ctl_cdrom_drive(0), old;
    if (!d) return snprintf(msg, msgn, "cdrom: this machine has no CD drive"), 0;
    LOCK();
    int was = d->present, ok = cd_media_swap(d, NULL, &old);
    UNLOCK();
    if (!ok) return snprintf(msg, msgn, "cdrom: %s holds a VirtualBox image, which cannot be changed while the machine runs", ctl_cdrom_name(d)), 0;
    cd_media_close(&old);
    snprintf(msg, msgn, "cdrom: %s %s", ctl_cdrom_name(d), was ? "is empty now" : "was empty");
    return 1;
}
static Disk *ctl_tools_drive(void)   /* lock held: the drive the guest tools disc is in, or NULL */
{
    Disk *d[2] = { &tools_cd, &cd };
    for (int i = 0; i < 2; i++)
        if (d[i]->drive && d[i]->present && d[i]->path &&
            ((vm_opts.tools_default && !strcmp(d[i]->path, vm_opts.tools_default)) || (vm_opts.tools_iso && !strcmp(d[i]->path, vm_opts.tools_iso))))
            return d[i];
    return NULL;
}
int ctl_tools_in(void)
{
    LOCK();
    int in = ctl_tools_drive() != NULL;
    UNLOCK();
    return in;
}
int ctl_tools_toggle(char *msg, size_t msgn)
{
    Disk old;
    char note[160];
    LOCK();
    Disk *d = ctl_tools_drive();
    int ok = d && cd_media_swap(d, NULL, &old);
    UNLOCK();
    if (ok) {
        cd_media_close(&old);
        snprintf(msg, msgn, "cdrom: the guest tools disc is out of %s", ctl_cdrom_name(d));
    } else if (d) return snprintf(msg, msgn, "cdrom: %s cannot be changed while the machine runs", ctl_cdrom_name(d)), 0;
    else if (!ctl_cdrom_insert(1, NULL, msg, msgn)) return 0;
    ctl_cfg_set("guest-tools", ok ? NULL : "on", note, sizeof note);
    size_t n = strlen(msg);
    if (n < msgn) snprintf(msg + n, msgn - n, "%s", note);
    return 1;
}
/* "cdrom": what is in the drive; "cdrom insert tools|FILE": FILE a bare
 * name ending in .iso in the VM's folder (-config) or else the -snapdir
 * folder (the working folder by default), as snapshot save's names: a
 * control client must not read arbitrary host files through the guest;
 * "cdrom eject". */
static void ctl_cmd_cdrom(CtlConn *c, const char *p)
{
    size_t an, bn, xn;
    const char *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn);
    ctl_word(&p, &xn);
    char msg[1400];
    if (!an) {
        LOCK();
        Disk *d = ctl_cdrom_drive(0);
        if (!d) snprintf(msg, sizeof msg, "ERR cdrom: this machine has no CD drive");
        else if (!d->present) snprintf(msg, sizeof msg, "OK cdrom empty");
        else snprintf(msg, sizeof msg, "OK cdrom %s", d->path ? ctl_base_name(d->path) : "?");
        UNLOCK();
        ctl_reply(c, "%s", msg);
        return;
    }
    if (ctl_is(a, an, "eject") && !bn) {
        int ok = ctl_cdrom_eject(msg, sizeof msg);
        ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
        return;
    }
    if (!ctl_is(a, an, "insert") || !bn || xn) { ctl_reply(c, "ERR cdrom [insert tools|FILE.iso | eject]"); return; }
    int tools = ctl_is(b, bn, "tools"), ok;
    if (tools) ok = ctl_cdrom_insert(1, NULL, msg, sizeof msg);
    else {
        if (bn < 5 || !snap_name_ok(b, bn) || ((b[bn - 3] | 0x20) != 'i' || (b[bn - 2] | 0x20) != 's' ||
                                              (b[bn - 1] | 0x20) != 'o' || b[bn - 4] != '.')) {
            ctl_reply(c, "ERR cdrom insert: FILE must be a bare file name ending in .iso, in the VM's folder (-config) or the -snapdir folder");
            return;
        }
        char dir[1024], path[1400];
        if (cfg_file) sandbox_parent(cfg_file, dir, sizeof dir);
        else snprintf(dir, sizeof dir, "%s", g_snapdir);
        int k = snprintf(path, sizeof path, "%s/%.*s", dir, (int)bn, b);
        if (k < 0 || (size_t)k >= sizeof path) { ctl_reply(c, "ERR cdrom insert: the path is too long"); return; }
        ok = ctl_cdrom_insert(0, path, msg, sizeof msg);
    }
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

/* ------------------------------------------------------------ disk hot-plug
 * "disk", "disk attach FILE [bus=ahci]", "disk detach N" (0.6); "disk
 * list" and "disk grow DISK SIZE" are ctl_disk.c. FILE is a
 * bare name ending in .img, .raw, .vhd or .vhdx in the VM's folder (-config) or else
 * the -snapdir folder, as cdrom insert's: a control client must not make
 * any host file a disk the guest writes. The image is raw, a VHD
 * (disk_vhd.h) or a VHDX (disk_vhdx_host.h), not a VDI (a VirtualBox image's reader cannot be closed
 * again). The disk goes onto
 * the first free AHCI port as a SATA hot-plug (dev_ahci.h ahci_hotplug());
 * with -config, vm.cfg gets a disk line for it (and loses it at detach),
 * so it is there at the next start. A detach flushes the image first and
 * is refused while the port has commands in flight or the machine is
 * held for a disk (disk_guard.h). */
static int ctl_disk_name_ok(const char *b, size_t bn)
{
    if (bn < 5 || !snap_name_ok(b, bn) || b[0] == ' ' || memchr(b, '"', bn)) return 0;
    if (bn >= 6 && b[bn - 5] == '.' && (b[bn - 4] | 0x20) == 'v' && (b[bn - 3] | 0x20) == 'h' && (b[bn - 2] | 0x20) == 'd' &&
        (b[bn - 1] | 0x20) == 'x') return 1;
    if (b[bn - 4] != '.') return 0;
    char e[4] = { (char)(b[bn - 3] | 0x20), (char)(b[bn - 2] | 0x20), (char)(b[bn - 1] | 0x20), 0 };
    return !strcmp(e, "img") || !strcmp(e, "raw") || !strcmp(e, "vhd");
}
/* the folder's file NAME: beside vm.cfg with its separator (as -config
 * resolves names), else in -snapdir. 1 = fits */
static int ctl_folder_file(const char *name, char *out, size_t n)
{
    int k;
    if (cfg_file) {
        size_t dl = 0;
        for (const char *s = cfg_file; *s; s++)
            if (*s == '/' || (cfg_win_paths && (*s == '\\' || (s == cfg_file + 1 && *s == ':')))) dl = (size_t)(s - cfg_file) + 1;
        k = snprintf(out, n, "%.*s%s", (int)dl, cfg_file, name);
    } else k = snprintf(out, n, "%s/%s", g_snapdir, name);
    return k > 0 && (size_t)k < n;
}
/* vm.cfg: add a disk line for name (add), or drop the one naming file. A
 * note for msg when it could not be changed (the disk itself is attached
 * or detached either way). */
static void ctl_cfg_disk(int add, const char *name, const char *file, char *note, size_t noten)
{
    note[0] = 0;
    if (!cfg_file) return;
    HostFile f;
    int ro = 0;
    char *txt = NULL, *out = NULL;
    size_t n = 0;
    if (host_open(&f, cfg_file, 0, &ro)) {
        uint64_t sz = host_size(f);
        if (sz <= CFG_MAX_FILE && (txt = (char *)malloc((size_t)sz + 1)) && (!sz || host_pread(f, 0, txt, (uint32_t)sz))) n = (size_t)sz;
        else { free(txt); txt = NULL; }
        host_close(f);
    }
    size_t cap = n + CFG_MAX_LINE + 16, on = 0;
    int line = txt ? cfg_disk_line(cfg_file, txt, n, file) : 0;
    if (txt && (add ? !line : line) && (out = (char *)malloc(cap)))
        on = cfg_disk_edit(txt, n, add ? 0 : line, add ? name : NULL, out, cap);
    if (txt && (add ? line : !line)) snprintf(note, noten, add ? " (vm.cfg names it already)" : " (vm.cfg had no line for it)");
    else if (!on || !host_save_file(cfg_file, out, on))
        snprintf(note, noten, "; vm.cfg could not be changed%s", add ? ": add it in the VM's settings to keep it" : ": remove it there");
    else snprintf(note, noten, add ? "; kept in vm.cfg" : "; removed from vm.cfg");
    free(txt);
    free(out);
}
int ctl_disk_attach(const char *name, char *msg, size_t msgn)
{
    char path[1400], why[300], note[160];
    if (!ctl_disk_name_ok(name, strlen(name)))
        return snprintf(msg, msgn, "disk attach: FILE must be a bare file name ending in .img, .raw, .vhd or .vhdx, in the VM's folder "
                                   "(-config) or the -snapdir folder"), 0;
    if (!ctl_folder_file(name, path, sizeof path)) return snprintf(msg, msgn, "disk attach: the path is too long"), 0;
    if (ctl_snap_busy) return snprintf(msg, msgn, "disk attach: a snapshot is being taken or loaded; try again"), 0;
    Disk nd;
    if (!drive_hot_open(&nd, path, why, sizeof why)) return snprintf(msg, msgn, "disk attach: %s: %s", name, why), 0;
    LOCK();
    int port = drive_hot_add(&nd, path, why, sizeof why);
    int cdr;
    if (port >= 0 && !ahci_hotplug(port, drive_at(HD_BUS_AHCI, port, &cdr), why, sizeof why)) {
        Disk back;
        drive_hot_remove(port, &back);
        port = -1;
    }
    UNLOCK();
    if (port < 0) { drive_hot_close(&nd); return snprintf(msg, msgn, "disk attach: %s", why), 0; }
    char line[300];
    snprintf(line, sizeof line, "%s,bus=ahci", name);   /* not where -hda is: that may be virtio */
    ctl_cfg_disk(1, line, path, note, sizeof note);
    snprintf(msg, msgn, "disk: %s on AHCI port %d (%llu MB)%s", name, port,
             (unsigned long long)(nd.nsec * 512 >> 20), note);
    return 1;
}
int ctl_disk_detach(int port, char *msg, size_t msgn)
{
    char why[300], note[160], file[1400];
    if (ctl_snap_busy) return snprintf(msg, msgn, "disk detach: a snapshot is being taken or loaded; try again"), 0;
    LOCK();
    const char *f = drive_file_at(HD_BUS_AHCI, port);
    Disk *d = ahci_port_disk(port);
    int ok = 0;
    if (!f || !d || d->vdi || port < 0 || port >= AHCI_PORTS)
        snprintf(why, sizeof why, f && d && d->vdi ? "the disk on AHCI port %d is a VirtualBox image, which cannot be "
                 "detached while the machine runs" : "AHCI port %d has no disk that can be detached (only extra disks: "
                 "not -hda's, not a CD)", port);
    else if (disk_hold) snprintf(why, sizeof why, "the machine is held for a disk (stat says why): resume it first");
    else { snprintf(file, sizeof file, "%s", f); ok = 1; }
    UNLOCK();
    if (!ok) return snprintf(msg, msgn, "disk detach: %s", why), 0;
    if (!disk_flush(d)) return snprintf(msg, msgn, "disk detach: the image could not be flushed; it stays attached"), 0;
    Disk old;
    LOCK();
    ok = !disk_hold && ahci_port_disk(port) == d && ahci_hotplug(port, NULL, why, sizeof why);
    if (ok) ok = drive_hot_remove(port, &old);
    else if (disk_hold) snprintf(why, sizeof why, "the machine is held for a disk: resume it first");
    UNLOCK();
    if (!ok) return snprintf(msg, msgn, "disk detach: %s", why), 0;
    int fl = disk_flush(&old);   /* what was written between the two */
    drive_hot_close(&old);
    const char *b = file;
    for (const char *s = file; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    ctl_cfg_disk(0, b, file, note, sizeof note);
    snprintf(msg, msgn, "disk: %s off AHCI port %d%s%s", b, port, fl ? "" : " (its last flush failed)", note);
    return 1;
}
static void ctl_disk_list(CtlConn *c)
{
    CtlDiskInfo d[CTL_DISKS_MAX];
    int n = ctl_disks(d, CTL_DISKS_MAX);
    CtlOut o = { 0 };
    for (int i = 0; i < n; i++) {
        co_printf(&o, "%s %s %llu %s %s\n", d[i].id, d[i].bus, (unsigned long long)(d[i].bytes >> 20), d[i].why ? "fixed" : "grow", d[i].name);
        if (d[i].why) co_printf(&o, "why %s %s\n", d[i].id, d[i].why);
    }
    ctl_data(c, &o, "text");
    free(o.p);
}
/* "cpu", "cpu count N", "cpu limit PERCENT|off" (ctl_cpu.h) */
static void ctl_cmd_cpu(CtlConn *c, const char *p)
{
    size_t an, bn, xn;
    const char *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn);
    ctl_word(&p, &xn);
    char msg[700];
    uint64_t v = 0;
    if (!an) {
        CtlOut o = { 0 };
        ctl_cpu_text(&o);
        ctl_data(c, &o, "text");
        free(o.p);
        return;
    }
    int count = ctl_is(a, an, "count"), off = bn && ctl_is(b, bn, "off");
    if ((!count && !ctl_is(a, an, "limit")) || !bn || xn || (count && off)) { ctl_reply(c, "ERR cpu [count N | limit PERCENT|off]"); return; }
    if (!off && (!ctl_num(b, bn, 0, &v) || v < 1 || v > 100)) v = 1000;   /* refused with the range */
    int ok = count ? ctl_cpu_count((int)v, msg, sizeof msg) : ctl_cpu_limit(off ? 0 : (int)v, msg, sizeof msg);
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}
static void ctl_cmd_disk(CtlConn *c, const char *p)
{
    size_t an, bn, en, xn;
    const char *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn), *e = ctl_word(&p, &en);
    ctl_word(&p, &xn);
    char msg[1600];
    if (!an) {
        char list[1400];
        size_t ln = 0;
        LOCK();
        int any = 0;
        for (int i = 0; i < AHCI_PORTS && ln < sizeof list; i++) {
            Disk *d = ahci_port_disk(i);
            if (!d) continue;
            const char *nm = d->path ? d->path : "?";
            for (const char *s = nm; *s; s++) if (*s == '/' || *s == '\\') nm = s + 1;
            int k = snprintf(list + ln, sizeof list - ln, "%s%d %.200s%s", any++ ? "; " : "", i,
                             d == &cd || d == &tools_cd ? (d->present ? nm : "(empty)") : nm,
                             d == &hd ? " (hd)" : d == &cd || d == &tools_cd ? " (CD)" : "");
            if (k > 0) ln += (size_t)k;
        }
        int have = ahci.pci != NULL;
        UNLOCK();
        ctl_reply(c, "OK ahci %s", any ? list : have ? "none" : "(no AHCI controller)");
        return;
    }
    if (ctl_is(a, an, "list") && !bn) { ctl_disk_list(c); return; }
    int ok;
    if (ctl_is(a, an, "grow") && en && !xn && bn < 12 && en < 24) {
        char id[12], size[24];
        memcpy(id, b, bn); id[bn] = 0;
        memcpy(size, e, en); size[en] = 0;
        ok = ctl_disk_grow(id, size, msg, sizeof msg);
    } else if (ctl_is(a, an, "attach") && bn && !xn && (!en || ctl_is(e, en, "bus=ahci")) && bn < 256) {
        char name[256];
        memcpy(name, b, bn); name[bn] = 0;
        ok = ctl_disk_attach(name, msg, sizeof msg);
    } else if (ctl_is(a, an, "detach") && bn && !en) {
        uint64_t v;
        if (!ctl_num(b, bn, 0, &v) || v >= AHCI_PORTS) { ctl_reply(c, "ERR disk detach N: N is an AHCI port, 0-%d", AHCI_PORTS - 1); return; }
        ok = ctl_disk_detach((int)v, msg, sizeof msg);
    } else {
        ctl_reply(c, "ERR disk [list | grow DISK SIZE | attach FILE [bus=ahci] | detach N]");
        return;
    }
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

/* memory [set SIZE]: ctl_memory.h */
static void ctl_cmd_memory(CtlConn *c, const char *p)
{
    size_t an, bn, xn;
    const char *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn);
    ctl_word(&p, &xn);
    char msg[900], size[24];
    if (!an) { ctl_memory_line(msg, sizeof msg); ctl_reply(c, "OK memory %s", msg); return; }
    if (!ctl_is(a, an, "set") || !bn || xn || bn >= sizeof size) { ctl_reply(c, "ERR memory [set SIZE]"); return; }
    memcpy(size, b, bn); size[bn] = 0;
    int ok = ctl_memory_set(size, msg, sizeof msg);
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

/* ------------------------------------------------------------ save state */
int ctl_savestate(char *msg, size_t msgn)
{
    if (!cfg_file || !drive_writable(0))
        return snprintf(msg, msgn, "savestate: this VM was not started from its folder (-config) with a disk it writes; "
                                   "its state cannot be saved with its disks"), 0;
    if (vm_crashed) return snprintf(msg, msgn, "savestate: the machine crashed"), 0;
    if (gdb_session_on()) return snprintf(msg, msgn, "savestate: not while gdb is attached"), 0;
    if (!snap_can_save()) return snprintf(msg, msgn, "savestate: %s", snap_err), 0;   /* before pausing */
    int was = ctl_pause_set(1, NULL);
    if (was == CTL_PAUSE_CRASHED) return snprintf(msg, msgn, "savestate: the machine crashed"), 0;
    char m[1400];
    int ok = 0;
    if (!ctl_pause_wait() || !ctl_agent_settle()) snprintf(m, sizeof m, "not every CPU stopped within %d ms", CTL_WAIT_MS);
    else {
        ctl_snap_busy_set(1);
        ok = ctl_snapshot_live(0, DSNAP_SAVED, "Saved by Save state: the next start resumes from it and deletes it.", m, sizeof m);
        ctl_snap_busy_set(0);
    }
    if (!ok) {
        if (!was && !vm_crashed) ctl_pause_set(0, NULL);   /* refused: it runs on */
        return snprintf(msg, msgn, "savestate: %s", m), 0;
    }
    snprintf(msg, msgn, "state saved; switching off (the next start resumes it)");
    ATOM_XCHG(&g_poweroff, 1);   /* paused until vslop exits: nothing runs after the save */
    ATOM_XCHG(&g_quit, 1);
    ctl_plat_kick(1);
    ctl_park_wake();
    return 1;
}

#define ctl_resume dsnap_resume   /* disk/disk_snap.h: filled by opts_parse() */
static int ctl_resume_load(char *why, size_t whyn)
{
    SnapFile sf;
    if (!ctl_snap_cpus && !(ctl_snap_cpus = (CpuState *)calloc(64, sizeof *ctl_snap_cpus))) return snprintf(why, whyn, "out of memory"), 0;
    snap_link_set(ctl_resume.snap, ctl_resume.file);
    int ok = snap_open(ctl_resume.path, &sf);
    if (!ok) { snprintf(why, whyn, "%s", snap_err); snap_link_set(0, NULL); return 0; }
    LOCK();
    snap_err[0] = 0;
    ok = snap_apply_file(&sf, 0, ctl_snap_cpus);   /* checked whole before anything changes */
    UNLOCK();
    if (ok && !ctl_snap_try(why, whyn)) { snap_close(&sf); snap_link_set(0, NULL); return 0; }
    if (ok && !snap_load_ram(&sf)) ok = 0;
    if (ok) ok = ctl_snap_apply(&sf);
    if (!ok) snprintf(why, whyn, "%s", snap_err);
    snap_close(&sf);
    snap_link_set(0, NULL);
    if (ok && !ctl_snap_set_all(why, whyn)) ok = 0;
    return ok;
}
static void ctl_resume_thread(void *arg)
{
    (void)arg;
    char why[600], msg[800];
    int parked = 0;
    for (int ms = 0; ms < 120000 && !parked && !g_quit; ms += 10) {   /* every CPU at its first stop, after the reset */
        parked = ctl_all_parked();
        if (!parked) { host_sleep_ms(10); ctl_plat_kick(1); }
    }
    ctl_snap_busy_set(1);
    int ok = parked && ctl_resume_load(why, sizeof why);
    ctl_snap_busy_set(0);
    if (!parked) snprintf(why, sizeof why, "the CPUs did not stop to take it");
    /* the file goes either way: a later start must never load it onto disks that changed since */
    int gone = dsnap_host && dsnap_host->remove(ctl_resume.path);
    if (ok && !gone) { ok = 0; snprintf(why, sizeof why, "%s cannot be deleted (it would be loaded again later)", ctl_resume.path); }
    if (!ok) {
        snprintf(msg, sizeof msg, "the saved state could not be resumed: %s; Reset starts the VM fresh (its disks are as they were saved)", why);
        vm_crash_set(msg);
        return;
    }
    fprintf(stderr, "vslop: resumed the saved state\n");
    ctl_pause_set(0, NULL);
}

static void ctl_cmd_snapshot(CtlConn *c, const char *p)
{
    size_t wn, an, xn;
    const char *w = ctl_word(&p, &wn);
    if (ctl_is(w, wn, "take") || ctl_is(w, wn, "restore")) { ctl_cmd_dsnap(c, ctl_is(w, wn, "restore"), p); return; }
    if (ctl_is(w, wn, "check")) {   /* 0.5: can a snapshot be taken now? (the manager says why before a click) */
        ctl_word(&p, &xn);
        if (xn) { ctl_reply(c, "ERR snapshot check (no arguments)"); return; }
        if (snap_can_save()) ctl_reply(c, "OK snapshot possible");
        else ctl_reply(c, "ERR snapshot not possible now: %s", snap_err);
        return;
    }
    const char *a = ctl_word(&p, &an);
    ctl_word(&p, &xn);
    int load = ctl_is(w, wn, "load");
    if ((!ctl_is(w, wn, "save") && !load) || !an || xn) { ctl_reply(c, "ERR snapshot save|load NAME, take|restore NAME, or check"); return; }
    char msg[700];
    int ok = ctl_snapshot(load, a, an, msg, sizeof msg);
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

static void ctl_cmd_debug(CtlConn *c, const char *p)
{
    size_t n, xn;
    const char *w = ctl_word(&p, &n);
    ctl_word(&p, &xn);
    if (!n) { LOCK(); char d[sizeof g_debug]; memcpy(d, g_debug, sizeof d); UNLOCK(); ctl_reply(c, "OK %s", d[0] ? d : "off"); return; }
    if (xn || n >= sizeof g_debug - 1) { ctl_reply(c, "ERR debug: FLAGS (comma-separated, no spaces) or off"); return; }
    for (size_t i = 0; i < n; i++)
        if (!((w[i] >= 'a' && w[i] <= 'z') || (w[i] >= '0' && w[i] <= '9') || w[i] == ',')) {
            ctl_reply(c, "ERR debug: FLAGS are lower-case words separated by commas"); return;
        }
    if (ctl_is(w, n, "off")) n = 0;
    LOCK();
    memset(g_debug, 0, sizeof g_debug);
    memcpy(g_debug, w, n);
    dbg_gen++;
    UNLOCK();
    ctl_reply(c, "OK debug %s", n ? g_debug : "off");
}

/* kbd [us|fi]: the guest keyboard layout used to type text (keys, paste),
 * shown or changed while the machine runs, as -kbd does at start. */
/* "mic [on|off]": the microphone's switch (dev_hda.h); not saved anywhere */
static void ctl_cmd_mic(CtlConn *c, const char *p)
{
    size_t n, xn;
    const char *w = ctl_word(&p, &n);
    ctl_word(&p, &xn);
    if (xn || (n && !ctl_is(w, n, "on") && !ctl_is(w, n, "off"))) { ctl_reply(c, "ERR mic [on|off]"); return; }
    if (!g_audio) { ctl_reply(c, "ERR mic: this machine has no sound card (start it with -audio)"); return; }
    if (n) hda_mic_set(ctl_is(w, n, "on"));
    ctl_reply(c, "OK mic %s", hda_mic_on() ? "on" : "off");
}

static void ctl_cmd_kbd(CtlConn *c, const char *p)
{
    size_t n, xn;
    const char *w = ctl_word(&p, &n);
    ctl_word(&p, &xn);
    if (xn) { ctl_reply(c, "ERR kbd [us|fi]"); return; }
    if (n) {
        int fi;
        if (ctl_is(w, n, "us")) fi = 0;
        else if (ctl_is(w, n, "fi") || ctl_is(w, n, "se")) fi = 1;
        else { ctl_reply(c, "ERR kbd: us or fi (se is the same layout as fi)"); return; }
        LOCK(); g_kbd_fi = fi; UNLOCK();
    }
    LOCK(); int fi = g_kbd_fi; UNLOCK();
    ctl_reply(c, "OK kbd %s", fi ? "fi" : "us");
}

/* resize W H: what resizing the window does - ask the guest (virtio-gpu)
 * for a W x H display. The guest decides whether to follow. */
static void ctl_cmd_resize(CtlConn *c, const char *p)
{
    size_t wn[4];
    const char *ww[4];
    int head;
    for (int i = 0; i < 4; i++) ww[i] = ctl_word(&p, &wn[i]);
    if (!ctl_monitor_arg(c, "resize", ww, wn, 4, &head)) return;
    uint64_t w, h;
    if (!wn[0] || !wn[1] || wn[2] || wn[3] || !ctl_num(ww[0], wn[0], 0, &w) || !ctl_num(ww[1], wn[1], 0, &h) || w > 65536 || h > 65536) {
        ctl_reply(c, "ERR resize W H [monitor=N] (pixels)");
        return;
    }
    uint32_t ow, oh;
    int r = vgpu_request_size_head(head, (int64_t)w, (int64_t)h, &ow, &oh);
    if (r == VGPU_REQ_NONE) ctl_reply(c, "ERR resize: needs the virtio GPU (not -vga std)");
    else ctl_reply(c, "OK resize %ux%u %s", (unsigned)ow, (unsigned)oh,
                   r == VGPU_REQ_SENT ? "asked" : r == VGPU_REQ_SAME ? "unchanged" : "kept for the driver");
}

/* monitor [N on|off]: monitor N (2 to -monitors's N) connected or
 * disconnected, as plugging or pulling its cable (the window's X, Devices >
 * Monitors); alone, each monitor's state. Monitor 1 always stays. */
static void ctl_cmd_monitor(CtlConn *c, const char *p)
{
    size_t n[3];
    const char *w[3];
    for (int i = 0; i < 3; i++) w[i] = ctl_word(&p, &n[i]);
    if (vgpu_monitor_on(0) < 0) { ctl_reply(c, "ERR monitor: needs the virtio GPU (not -vga std)"); return; }
    if (!n[0]) {
        char b[96];
        int k = snprintf(b, sizeof b, "OK monitors");
        for (int m = 0; m < VGPU_MAX_SCANOUTS; m++) {
            int on = vgpu_monitor_on(m);
            if (on < 0) break;
            k += snprintf(b + k, sizeof b - (size_t)k, " %d %s", m + 1, on ? "on" : "off");   /* at most 4 x 7 bytes */
        }
        ctl_reply(c, "%s", b);
        return;
    }
    int m, heads = 0;
    while (heads < VGPU_MAX_SCANOUTS && vgpu_monitor_on(heads) >= 0) heads++;
    int on = n[1] && ctl_is(w[1], n[1], "on"), off = n[1] && ctl_is(w[1], n[1], "off");
    if (n[2] || (!on && !off) || !ctl_int(w[0], n[0], 1, VGPU_MAX_SCANOUTS, &m)) {
        ctl_reply(c, "ERR monitor [N on|off], N from 2 to %d (-monitors)", heads);
        return;
    }
    if (m == 1) { ctl_reply(c, "ERR monitor: monitor 1 cannot be disconnected"); return; }
    int r = vgpu_monitor_set(m - 1, on);
    if (r == VGPU_REQ_NONE) { ctl_reply(c, "ERR monitor: this VM has %d monitor%s (-monitors)", heads, heads == 1 ? "" : "s"); return; }
    ctl_reply(c, "OK monitor %d %s %s", m, on ? "on" : "off",
              r == VGPU_REQ_SENT ? "(the guest was told)" : r == VGPU_REQ_SAME ? "(unchanged)" : "(the guest's driver reads it when it starts)");
}

/* agent [ip | shutdown | reboot | time-sync] / clipboard [set TEXT] / drop
 * NAME: the guest agent (src/ctl/agent.c). The requests wait for the
 * guest's answer here (at most AGENT_REPLY_MS), as usb waits on its server. */
static void ctl_cmd_agent(CtlConn *c, const char *p)
{
    size_t n, xn;
    const char *w = ctl_word(&p, &n);
    ctl_word(&p, &xn);
    if (n && xn) { ctl_reply(c, "ERR agent [ip | shutdown | reboot | time-sync]"); return; }
    if (n && ctl_is(w, n, "ip")) {
        char *t = (char *)malloc(CTL_LINE_MAX);
        if (!t) { ctl_reply(c, "ERR out of memory"); return; }
        int r = agent_ip(t, CTL_LINE_MAX - 8, AGENT_REPLY_MS);
        if (r == AGENT_R_OK) {
            size_t k = strlen(t);
            memmove(t + 6, t, k);
            memcpy(t, "OK ip ", 6);
            t[6 + k] = '\n';
            if (!c->send(c, t, 7 + k)) c->closing = 1;
        } else ctl_reply(c, "ERR agent ip: %s", agent_result_text(r));
        free(t);
        return;
    }
    if (n && (ctl_is(w, n, "shutdown") || ctl_is(w, n, "reboot"))) {
        int reboot = ctl_is(w, n, "reboot");
        int r = agent_wait(AGENT_REQ_POWER, reboot ? AGP_POWER_REBOOT : AGP_POWER_OFF, AGENT_REPLY_MS);
        if (r == AGENT_R_OK) ctl_reply(c, "OK the guest agent is %s the guest", reboot ? "restarting" : "shutting down");
        else ctl_reply(c, "ERR agent %s: %s", reboot ? "reboot" : "shutdown", agent_result_text(r));
        return;
    }
    if (n && ctl_is(w, n, "time-sync")) {
        int r = agent_wait(AGENT_REQ_TIME, 0, AGENT_REPLY_MS);
        if (r == AGENT_R_OK) ctl_reply(c, "OK guest clock set to the host's");
        else ctl_reply(c, "ERR agent time-sync: %s", agent_result_text(r));
        return;
    }
    if (n) { ctl_reply(c, "ERR agent [ip | shutdown | reboot | time-sync]"); return; }
    CtlOut o = { 0 };
    char *t = (char *)malloc(8192);
    if (!t) { ctl_reply(c, "ERR out of memory"); return; }
    agent_status(t, 8192);
    co_put(&o, t, strlen(t));
    free(t);
    ctl_data(c, &o, "text");
    free(o.p);
}
static void ctl_cmd_clipboard(CtlConn *c, const char *p)
{
    size_t n;
    const char *w = ctl_word(&p, &n);
    if (!n) {
        uint32_t gen = 0;
        size_t len = 0;
        char *t = agent_clip_from_guest(&gen, &len);
        if (!t) { ctl_reply(c, "ERR clipboard: nothing from the guest yet"); return; }
        CtlOut o = { 0 };
        co_put(&o, t, len);
        free(t);
        ctl_data(c, &o, "text");
        free(o.p);
        return;
    }
    if (!ctl_is(w, n, "set")) { ctl_reply(c, "ERR clipboard [set TEXT]"); return; }
    if (*p == ' ') p++;
    static uint8_t buf[CTL_LINE_MAX];
    size_t len = ctl_unescape(p, strlen(p), buf);
    int r = agent_clip_to_guest((const char *)buf, len);
    if (r > 0) ctl_reply(c, "OK clipboard sent (%u bytes)", (unsigned)len);
    else if (r == -1) ctl_reply(c, "ERR clipboard: not UTF-8 text (or a NUL byte): send the line as UTF-8");
    else if (r < 0) ctl_reply(c, "ERR clipboard: the guest agent is busy; try again");
    else ctl_reply(c, "ERR clipboard: no guest agent connected, or -agent-clip does not allow it");
}
static void ctl_cmd_drop(CtlConn *c, const char *p)
{
    while (*p == ' ') p++;
    char err[256];
    if (!*p) { ctl_reply(c, "ERR drop NAME"); return; }
    if (agent_send_name(p, err, sizeof err)) ctl_reply(c, "OK queued %s", p);
    else ctl_reply(c, "ERR drop: %s", err);
}

/* usb [list [SERVER] | attach ID [SERVER] | detach ID]: src/dev/usb_pass.c.
 * These wait on the network (the USB/IP server), on this thread. */
static void ctl_cmd_usb(CtlConn *c, const char *p)
{
    size_t n, an, sn, xn;
    const char *w = ctl_word(&p, &n);
    const char *a = ctl_word(&p, &an);
    const char *sv = ctl_word(&p, &sn);
    ctl_word(&p, &xn);
    uint32_t ip = 0x7F000001u;
    uint16_t port = USBIP_PORT;
    char id[32], msg[600];
    if (!n) {
        char st[4096];
        usb_pass_stat(st, sizeof st);
        CtlOut o = { 0 };
        if (*st) co_put(&o, st, strlen(st));
        else co_printf(&o, "no host USB devices (-usbdev, usb attach ID)\n");
        ctl_data(c, &o, "text");
        free(o.p);
        return;
    }
    if (ctl_is(w, n, "list")) {
        if (sn || (an && !usb_pass_parse_server(a, an, &ip, &port))) { ctl_reply(c, "ERR usb list [HOST[:PORT]]"); return; }
        char *t = (char *)malloc(16384);
        if (!t) { ctl_reply(c, "ERR out of memory"); return; }
        int ok = usb_pass_list(ip, port, t, 16384);
        if (!ok) ctl_reply(c, "ERR usb list: %s", t);
        else { CtlOut o = { 0 }; co_put(&o, t, strlen(t)); ctl_data(c, &o, "text"); free(o.p); }
        free(t);
        return;
    }
    int att = ctl_is(w, n, "attach"), det = ctl_is(w, n, "detach");
    if ((!att && !det) || !an || an >= sizeof id || xn || (det && sn) || (sn && !usb_pass_parse_server(sv, sn, &ip, &port))) {
        ctl_reply(c, "ERR usb [list [HOST[:PORT]] | attach ID [HOST[:PORT]] | detach ID]");
        return;
    }
    memcpy(id, a, an);
    id[an] = 0;
    int ok = att ? usb_pass_attach(id, ip, port, msg, sizeof msg) : usb_pass_detach(id, msg, sizeof msg);
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

/* capture start [CARD] [NAME] | capture stop [CARD] (net/net_pcap.h) */
static void ctl_cmd_capture(CtlConn *c, const char *p)
{
    size_t n, an, bn, xn;
    const char *w = ctl_word(&p, &n), *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn);
    ctl_word(&p, &xn);
    int start = ctl_is(w, n, "start"), stop = ctl_is(w, n, "stop"), card = -1, bad = xn != 0;
    if (an && an <= 1 && ctl_int(a, an, 0, NET_CARDS - 1, &card)) { a = b; an = bn; bn = 0; }   /* a card number first */
    char name[256];
    if ((!start && !stop) || bad || bn || (stop && an) || an >= sizeof name) {
        ctl_reply(c, "ERR capture start [CARD] [NAME] | capture stop [CARD]");
        return;
    }
    memcpy(name, a ? a : "", an);
    name[an] = 0;
    char msg[1400];
    int ok = start ? ncap_start(card, name, msg, sizeof msg) : ncap_stop(card, msg, sizeof msg);
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

/* nic | nic N link on|off (net/net_link.h) */
int ctl_nic_link(int card, int up, char *msg, size_t msgn)
{
    if (ctl_snap_busy) return snprintf(msg, msgn, "nic: a snapshot is being taken or loaded; try again"), 0;
    LOCK();
    int ok = nlink_set(card, up, msg, msgn);
    UNLOCK();
    return ok;
}
static void ctl_cmd_nic(CtlConn *c, const char *p)
{
    size_t an, bn, en, xn;
    const char *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn), *e = ctl_word(&p, &en);
    ctl_word(&p, &xn);
    char msg[300];
    if (!an) {
        char list[NET_CARDS * 120 + 8];
        size_t ln = 0;
        LOCK();
        int n = net_ncards();
        for (int i = 0; i < n && ln < sizeof list; i++) {
            char what[100];
            nlink_describe(i, what, sizeof what);
            int k = snprintf(list + ln, sizeof list - ln, "%s%d %s, link %s", i ? "; " : "", i, what, nlink_up(i) ? "up" : "down");
            if (k > 0) ln += (size_t)k;
        }
        UNLOCK();
        ctl_reply(c, "OK nic %s", n ? list : "none");
        return;
    }
    int card;
    if (!ctl_int(a, an, 0, NET_CARDS - 1, &card) || !ctl_is(b, bn, "link") || xn || !(ctl_is(e, en, "on") || ctl_is(e, en, "off"))) {
        ctl_reply(c, "ERR nic [N link on|off]");
        return;
    }
    int ok = ctl_nic_link(card, ctl_is(e, en, "on"), msg, sizeof msg);
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

/* dns reload [CARD] | dns log [CARD] [N] (net/net_dnsctl.h, net_dnslog.h) */
static void ctl_cmd_dns(CtlConn *c, const char *p)
{
    size_t n, an, bn, xn;
    const char *w = ctl_word(&p, &n), *a = ctl_word(&p, &an), *b = ctl_word(&p, &bn);
    ctl_word(&p, &xn);
    int card = -1, last = 10;
    if (ctl_is(w, n, "reload") && !bn && !xn && (!an || ctl_int(a, an, 0, NET_CARDS - 1, &card))) {
        char msg[3000];
        int ok = ndc_reload(card, msg, sizeof msg);
        ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
        return;
    }
    if (ctl_is(w, n, "log") && !xn && (!an || ctl_int(a, an, 0, NET_CARDS - 1, &card)) && (!bn || ctl_int(b, bn, 1, (int)NDL_LAST, &last))) {
        size_t on = NDL_LAST * 1100 + 1;
        char *out = (char *)malloc(on);   /* on the heap: a TCP and a pipe connection may ask at once */
        if (!out) { ctl_reply(c, "ERR out of memory"); return; }
        if (!ndl_text(card < 0 ? 0 : card, (unsigned)last, out, on)) { ctl_reply(c, "ERR %s", out); free(out); return; }
        CtlOut o = { 0 };
        co_put(&o, out, strlen(out));
        free(out);
        ctl_data(c, &o, "text");
        free(o.p);
        return;
    }
    ctl_reply(c, "ERR dns reload [CARD] | dns log [CARD] [N]");
}

/* screenshot [NAME] / record ...: src/host/host_record.c, through ctl_media */
const CtlMedia *ctl_media;
static void ctl_cmd_media(CtlConn *c, int rec, const char *p)
{
    while (*p == ' ') p++;
    if (!ctl_media) { ctl_reply(c, "ERR %s: not in this build", rec ? "record" : "screenshot"); return; }
    char msg[1200];
    int ok;
    if (rec) ok = ctl_media->record(p, msg, sizeof msg);
    else {
        size_t wn[3];
        const char *ww[3];
        int head;
        for (int i = 0; i < 3; i++) ww[i] = ctl_word(&p, &wn[i]);
        if (!ctl_monitor_arg(c, "screenshot", ww, wn, 3, &head)) return;
        char name[256];
        if (wn[1] || wn[2] || wn[0] >= sizeof name) { ctl_reply(c, "ERR screenshot [NAME] [monitor=N]"); return; }
        memcpy(name, wn[0] ? ww[0] : "", wn[0]);
        name[wn[0]] = 0;
        ok = ctl_media->screenshot(head, name, msg, sizeof msg);
    }
    ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
}

int (*ctl_engine_cmd)(const char *line, char *out, size_t outn);
volatile atom_t ctl_engine_agent;

/* -engine hcs: the other engine's commands (control.h) */
static void ctl_engine_command(CtlConn *c, const char *line)
{
    char out[CTL_ENG_OUT];
    out[0] = 0;
    int k = ctl_engine_cmd(line, out, sizeof out);
    out[sizeof out - 1] = 0;
    if (k == CTL_ENG_DATA) { CtlOut o = { 0 }; co_put(&o, out, strlen(out)); ctl_data(c, &o, "text"); free(o.p); }
    else if (k == CTL_ENG_BYE) { ctl_reply(c, "OK %s", out); c->closing = 1; }
    else ctl_reply(c, "%s %s", k == CTL_ENG_OK ? "OK" : "ERR", out);
}

/* One command line (NUL-free, no line end). */
static void ctl_command(CtlConn *c, const char *line)
{
    const char *p = line;
    size_t n;
    const char *w = ctl_word(&p, &n);
    size_t rn;
    const char *rest = p;
    ctl_word(&rest, &rn);                           /* is there anything after the command? */
    int noarg = rn == 0;
    if (!n) return;                                 /* empty line: no reply, as a shell would */
    if (ctl_engine_cmd) {
        int ag = ATOM_LOAD(&ctl_engine_agent);
        if (ag && ctl_is(w, n, "agent")) ctl_cmd_agent(c, p);
        else if (ag && ctl_is(w, n, "clipboard")) ctl_cmd_clipboard(c, p);
        else if (ag && ctl_is(w, n, "drop")) ctl_cmd_drop(c, p);
        else ctl_engine_command(c, line);
        return;
    }
    if (ctl_is(w, n, "help") && noarg) { CtlOut o = { 0 }; co_put(&o, CTL_HELP, sizeof CTL_HELP - 1); ctl_data(c, &o, "text"); free(o.p); }
    else if (ctl_is(w, n, "screen")) {
        size_t sn[3];
        const char *sw[3];
        int head;
        for (int i = 0; i < 3; i++) sw[i] = ctl_word(&p, &sn[i]);
        if (!ctl_monitor_arg(c, "screen", sw, sn, 3, &head)) return;
        const char *a = sw[0];
        size_t an = sn[0];
        if (sn[1] || sn[2] || (an && !ctl_is(a, an, "ppm") && !ctl_is(a, an, "png"))) ctl_reply(c, "ERR screen [png|ppm] [monitor=N]");
        else ctl_cmd_screen(c, an && ctl_is(a, an, "ppm"), head);
    }
    else if (ctl_is(w, n, "text") && noarg) ctl_cmd_text(c);
    else if (ctl_is(w, n, "screenshot")) ctl_cmd_media(c, 0, p);
    else if (ctl_is(w, n, "record")) ctl_cmd_media(c, 1, p);
    else if (ctl_is(w, n, "keys")) {
        if (*p == ' ') p++;                         /* exactly one space; the rest is the text, spaces and all */
        ctl_cmd_keys(c, p);
    }
    else if (ctl_is(w, n, "key")) ctl_cmd_key(c, p);
    else if (ctl_is(w, n, "mouse")) ctl_cmd_mouse(c, p);
    else if (ctl_is(w, n, "reset") && noarg) {
        /* the reply from the state before: woken, CPU 0 may reset (and clear a crash) at once */
        const char *said = vm_crashed ? "OK reset (was crashed)" : ctl_paused ? "OK reset when resumed" : "OK reset";
        ATOM_XCHG(&g_reset, 1);
        ctl_plat_kick(0);
        ctl_park_wake();   /* crashed: CPU 0 leaves its stopping point for the reset */
        ctl_reply(c, "%s", said);
    }
    else if (ctl_is(w, n, "poweroff") && noarg) {   /* as the guest's ACPI S5: the platform's loops end and vslop exits */
        ctl_reply(c, "OK poweroff");
        ATOM_XCHG(&g_poweroff, 1);
        ATOM_XCHG(&g_quit, 1);
        ctl_plat_kick(1);
        ctl_park_wake();
    }
    else if (ctl_is(w, n, "shutdown")) {
        size_t an, xn;
        const char *a = ctl_word(&p, &an);
        int button = an && ctl_is(a, an, "button");
        if (button) a = ctl_word(&p, &an);
        ctl_word(&p, &xn);
        int sec = 0, timer = 1, agent = 0;
        if (xn || (an && !ctl_int(a, an, 1, 3600, &sec))) { ctl_reply(c, "ERR shutdown [button] [SECONDS 1-3600]"); return; }
        if (button) timer = pm_shutdown((unsigned)sec);
        else agent = agent_clean_shutdown((unsigned)sec, &timer);
        const char *how = agent ? "the guest agent is shutting the guest down" : "power button pressed";
        if (!timer) ctl_reply(c, "ERR shutdown: %s, but the timer could not start", how);
        else if (sec) ctl_reply(c, "OK %s; switching off in %d s unless the guest does first", how, sec);
        else ctl_reply(c, "OK %s", how);
    }
    else if (ctl_is(w, n, "pause") && noarg) ctl_cmd_pause(c, 1);
    else if (ctl_is(w, n, "resume") && noarg) ctl_cmd_pause(c, 0);
    else if (ctl_is(w, n, "snapshot")) ctl_cmd_snapshot(c, p);
    else if (ctl_is(w, n, "savestate") && noarg) {
        char msg[1500];
        int ok = ctl_savestate(msg, sizeof msg);
        ctl_reply(c, "%s %s", ok ? "OK" : "ERR", msg);
    }
    else if (ctl_is(w, n, "regs") && noarg) ctl_cmd_regs(c);
    else if (ctl_is(w, n, "read")) ctl_cmd_read(c, p);
    else if (ctl_is(w, n, "stat") && noarg) ctl_cmd_stat(c);
    else if (ctl_is(w, n, "debug")) ctl_cmd_debug(c, p);
    else if (ctl_is(w, n, "kbd")) ctl_cmd_kbd(c, p);
    else if (ctl_is(w, n, "mic")) ctl_cmd_mic(c, p);
    else if (ctl_is(w, n, "resize")) ctl_cmd_resize(c, p);
    else if (ctl_is(w, n, "monitor")) ctl_cmd_monitor(c, p);
    else if (ctl_is(w, n, "agent")) ctl_cmd_agent(c, p);
    else if (ctl_is(w, n, "clipboard")) ctl_cmd_clipboard(c, p);
    else if (ctl_is(w, n, "drop")) ctl_cmd_drop(c, p);
    else if (ctl_is(w, n, "usb")) ctl_cmd_usb(c, p);
    else if (ctl_is(w, n, "cdrom")) ctl_cmd_cdrom(c, p);
    else if (ctl_is(w, n, "disk")) ctl_cmd_disk(c, p);
    else if (ctl_is(w, n, "cpu")) ctl_cmd_cpu(c, p);
    else if (ctl_is(w, n, "memory")) ctl_cmd_memory(c, p);
    else if (ctl_is(w, n, "capture")) ctl_cmd_capture(c, p);
    else if (ctl_is(w, n, "dns")) ctl_cmd_dns(c, p);
    else if (ctl_is(w, n, "nic")) ctl_cmd_nic(c, p);
    else if (ctl_is(w, n, "gdb") && noarg) gdb_attach(c);
    else if (ctl_is(w, n, "version") && noarg) ctl_reply(c, "OK vslop %s api %d", VSLOP_VERSION_NUM, CTL_API);
    else if (ctl_is(w, n, "quit") && noarg) { ctl_reply(c, "OK bye"); c->closing = 1; }
    else if (ctl_is(w, n, "help") || ctl_is(w, n, "text") || ctl_is(w, n, "reset") || ctl_is(w, n, "pause") ||
             ctl_is(w, n, "resume") || ctl_is(w, n, "regs") || ctl_is(w, n, "stat") || ctl_is(w, n, "quit") ||
             ctl_is(w, n, "gdb") || ctl_is(w, n, "poweroff") || ctl_is(w, n, "savestate") || ctl_is(w, n, "version"))
        ctl_reply(c, "ERR %.*s takes no arguments", (int)n, w);
    else ctl_reply(c, "ERR unknown command (try help)");
}

/* Constant-time comparison of n bytes at got with the token want (its
 * length is no secret). An empty want matches nothing. */
int ctl_token_eq(const char *want, const char *got, size_t n)
{
    size_t tn = strlen(want);
    unsigned d = n != tn || !tn;
    for (size_t i = 0; i < tn; i++) d |= (unsigned)((uint8_t)want[i] ^ (uint8_t)(i < n ? got[i] : 0));
    return d == 0;
}

void ctl_conn_init(CtlConn *c, int (*send)(CtlConn *, const void *, size_t), intptr_t sock)
{
    memset(c, 0, sizeof *c);
    c->send = send;
    c->sock = sock;
}

/* Bytes from the client. Returns 0 when the connection is to be closed. */
int ctl_feed(CtlConn *c, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n && !c->closing; i++) {
        if (c->gdb) { gdb_feed(c, p + i, n - i); break; }   /* the rest is RSP */
        uint8_t b = p[i];
        size_t lim = c->authed ? CTL_LINE_MAX : CTL_TOKEN_MAX + 2;
        if (b != '\n') {
            if (c->discard) continue;
            if (c->n >= lim) {
                if (!c->authed) { ctl_reply(c, "ERR auth"); return 0; }
                ctl_reply(c, "ERR line longer than %d bytes", CTL_LINE_MAX);
                c->discard = 1; c->n = 0;
                continue;
            }
            c->line[c->n++] = (char)b;
            continue;
        }
        if (c->discard) { c->discard = 0; continue; }
        size_t len = c->n;
        c->n = 0;
        if (len && c->line[len - 1] == '\r') len--;
        c->line[len] = 0;
        if (!c->authed) {
            if (!ctl_token_eq(c->want ? c->want : ctl_cfg.token, c->line, len)) {
                if (c->remote) ctl_rl_note_fail(c->peer_ip);   /* AUD-11: rate-limit per source */
                host_sleep_ms(200); ctl_reply(c, "ERR auth"); return 0;
            }
            if (c->on_auth && !c->on_auth(c)) return 0;
            c->authed = 1;
            ctl_reply(c, "OK vslop control %d (help lists the commands)", CTL_API);
            continue;
        }
        if (memchr(c->line, 0, len)) { ctl_reply(c, "ERR NUL byte in the line"); continue; }
        ctl_command(c, c->line);
    }
    return !c->closing;
}

/* ------------------------------------------------------------ server */
/* One listener's server thread: TCP (ctl_cfg.ls) or the local pipe
 * (ctl_cfg.pipe_ls). One session at a time over both: ctl_session. */
typedef struct { int local; int remote; intptr_t ls; const char *token; } CtlServer;

/* AUD-11: on a non-loopback TCP listener, cap the unauthenticated window and
 * the number of unauthenticated connections, and rate-limit wrong tokens per
 * source address. The token itself stays a 128-bit random value compared in
 * constant time; this only stops a remote peer from holding the one session
 * slot and guessing fast. */
#define CTL_RL_MAX         16
#define CTL_RL_FAILS       8                   /* wrong tokens ... */
#define CTL_RL_WIN_NS      60000000000ull     /* ... in this window ... */
#define CTL_RL_BLOCK_NS    60000000000ull     /* ... then blocked this long */
#define CTL_RL_UNAUTH_NS   3000000000ull      /* unauthenticated window when remote (10 s otherwise) */
#define CTL_RL_CONNS        64                  /* unauthenticated connections per window when remote */
#define CTL_RL_CONN_WIN_NS  60000000000ull
int ctl_force_remote;                         /* tests: treat a loopback listener as remote too */
static struct { uint32_t ip; uint64_t since, blocked; int fails; } ctl_rl[CTL_RL_MAX];
static int ctl_unauth;                        /* unauthenticated connections in ctl_unauth_win */
static uint64_t ctl_unauth_win;

static int ctl_rl_slot(uint32_t ip)          /* the table entry for ip (oldest replaced) */
{
    for (int i = 0; i < CTL_RL_MAX; i++) if (ctl_rl[i].ip == ip) return i;
    int oldest = 0;
    for (int i = 1; i < CTL_RL_MAX; i++) if (ctl_rl[i].since < ctl_rl[oldest].since) oldest = i;
    ctl_rl[oldest].ip = ip; ctl_rl[oldest].fails = 0; ctl_rl[oldest].blocked = 0;
    return oldest;
}
int ctl_rl_blocked(uint32_t ip)
{
    if (!ip) return 0;
    int b = 0;
    LOCK();
    uint64_t now = host_ns();
    for (int i = 0; i < CTL_RL_MAX; i++)
        if (ctl_rl[i].ip == ip && now < ctl_rl[i].blocked) { b = 1; break; }
    UNLOCK();
    return b;
}
void ctl_rl_note_fail(uint32_t ip)
{
    if (!ip) return;
    LOCK();
    int i = ctl_rl_slot(ip);
    uint64_t now = host_ns();
    if (now - ctl_rl[i].since > CTL_RL_WIN_NS) { ctl_rl[i].since = now; ctl_rl[i].fails = 0; }
    if (++ctl_rl[i].fails >= CTL_RL_FAILS) {
        ctl_rl[i].blocked = now + CTL_RL_BLOCK_NS;
        ctl_rl[i].fails = 0;
        ctl_rl[i].since = now;
    }
    UNLOCK();
}
static volatile atom_t ctl_session;
static int ctl_take_session(CtlConn *c)
{
    if (ATOM_XCHG(&ctl_session, 1)) {
        ctl_reply(c, "ERR busy: another control session is open");
        return 0;
    }
    return 1;
}
static int ctl_sock_send(CtlConn *c, const void *p, size_t n) { return host_send_all(c->sock, p, n); }
static int ctl_local_send(CtlConn *c, const void *p, size_t n) { return host_local_send_all(c->sock, p, n); }
static void ctl_server(void *arg)
{
    const CtlServer *sv = (const CtlServer *)arg;
    CtlConn *conn = (CtlConn *)calloc(1, sizeof *conn);
    if (!conn) return;
    for (;;) {
        intptr_t s = sv->local ? host_local_accept(sv->ls) : host_accept(sv->ls);
        if (s < 0) { host_sleep_ms(100); continue; }
        uint32_t peer = 0;
        int have_peer = !sv->local && host_peer_addr(s, &peer);
        if (sv->remote && have_peer && ctl_rl_blocked(peer)) { host_sock_close(s); continue; }
        if (sv->remote) {   /* cap unauthenticated connections per window (AUD-11) */
            LOCK();
            uint64_t now = host_ns();
            if (now - ctl_unauth_win > CTL_RL_CONN_WIN_NS) { ctl_unauth_win = now; ctl_unauth = 0; }
            int too_many = ctl_unauth >= CTL_RL_CONNS;
            if (!too_many) ctl_unauth++;
            UNLOCK();
            if (too_many) { host_sock_close(s); host_sleep_ms(1000); continue; }
        }
        ctl_conn_init(conn, sv->local ? ctl_local_send : ctl_sock_send, s);
        conn->want = sv->token;
        if (have_peer) { conn->peer_ip = peer; conn->remote = sv->remote; }
        conn->on_auth = ctl_take_session;
        int open = 1;
        if (!sv->token[0]) {   /* a pipe with no token: its access list was the check */
            open = ctl_take_session(conn);
            if (open) { conn->authed = 1; ctl_reply(conn, "OK vslop control %d (help lists the commands)", CTL_API); }
        }
        uint64_t t0 = host_ns();
        while (open) {
            uint8_t b[4096];
            int ms = conn->gdb ? 10 : 1000;
            int k = sv->local ? host_local_recv_wait(s, b, (int)sizeof b, ms) : host_recv_wait(s, b, (int)sizeof b, ms);
            if (k == 0) break;
            if (k < 0) {
                if (!conn->authed && host_ns() - t0 > (sv->remote ? CTL_RL_UNAUTH_NS : 10000000000ULL)) break;   /* no token in time */
                if (conn->gdb) gdb_poll(conn);        /* the guest stopped: tell gdb */
                continue;
            }
            if (!ctl_feed(conn, b, (size_t)k)) break;
        }
        if (conn->gdb) gdb_detach();                  /* gone without D: the guest runs on */
        conn->gdb = 0;
        if (conn->authed) ATOM_XCHG(&ctl_session, 0);
        if (sv->local) host_local_close(s); else host_sock_close(s);
    }
}
/* At start, after the options were parsed: listen, say where. Dies on
 * failure. A token is printed only when vslop made it up. */
void ctl_start(void)
{
    ctl_park_init();
    if (ctl_resume.path) {   /* save state: parked from the first instruction until the state is in */
        ctl_paused = 1;
        if (!host_thread(ctl_resume_thread, NULL)) die("cannot start the thread that resumes the saved state");
    }
    if (!ctl_cfg.on) return;
    static CtlServer tcp_sv, pipe_sv;
    if (ctl_cfg.tcp) {
        if (!ctl_cfg.token[0] && !ctl_make_token()) die("-control: cannot get random bytes for a token; give one with ,token=");
        ctl_cfg.ls = host_listen(ctl_cfg.ip, ctl_cfg.port);
        uint32_t ip = ctl_cfg.ip;
        if (ctl_cfg.ls < 0) die("-control: cannot listen on %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, ctl_cfg.port);
        if (ctl_cfg.token_given)
            fprintf(stderr, "control: listening on %u.%u.%u.%u:%u, with the token given\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                    ctl_cfg.port);
        else
            fprintf(stderr, "control: listening on %u.%u.%u.%u:%u, token %s\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                    ctl_cfg.port, ctl_cfg.token);
        if (ip >> 24 != 127)
            fprintf(stderr, "control: WARNING: not a loopback address; anyone who reaches it and has the token controls this machine\n");
        tcp_sv.local = 0; tcp_sv.remote = ctl_force_remote || ip >> 24 != 127; tcp_sv.ls = ctl_cfg.ls; tcp_sv.token = ctl_cfg.token;
        if (!host_thread(ctl_server, &tcp_sv)) die("-control: cannot start its thread");
    }
    if (ctl_cfg.pipe) {
        char where[300], err[300];
        ctl_cfg.pipe_ls = host_local_listen(ctl_cfg.pipe_name, where, sizeof where, err, sizeof err);
        if (ctl_cfg.pipe_ls < 0) die("-control pipe:%s: %s", ctl_cfg.pipe_name, err);
        fprintf(stderr, "control: listening on %s (this user only%s)\n", where, ctl_cfg.pipe_token[0] ? ", with the token given" : "");
        pipe_sv.local = 1; pipe_sv.ls = ctl_cfg.pipe_ls; pipe_sv.token = ctl_cfg.pipe_token;
        if (!host_thread(ctl_server, &pipe_sv)) die("-control: cannot start its thread");
    }
}
