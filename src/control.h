/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * control.h - the control port: another program (a script, an agent in a
 * second vslop guest) drives and inspects this machine over TCP.
 *
 *   -control [ADDR:]PORT[,token=SECRET]
 *
 * Off unless asked for. Listens on 127.0.0.1 unless ADDR says otherwise. A
 * guest with -net user reaches the host's 127.0.0.1 as 10.0.2.2, so every
 * such guest on this host - this machine's own included - can connect: the
 * first line a client sends must be the token, or the connection is closed.
 * Without token= a random one is made and printed at start. One client at a
 * time; an unauthenticated one is dropped after 10 s.
 *
 * Protocol: lines of text, '\n' (or "\r\n") at the end, at most CTL_LINE_MAX
 * bytes. Each command gets exactly one reply:
 *   OK [text]\n            done
 *   ERR text\n             not done, and why
 *   DATA n [what]\n        followed by exactly n bytes (text or an image)
 * "help" lists the commands. Everything from the client is untrusted:
 * lengths are bounded, numbers are parsed strictly, guest memory is read
 * only through guest_mem.h.
 *
 * GDB: the "gdb" command stops the machine and switches an authenticated
 * connection to GDB's remote protocol (src/gdbstub.h, included at the end
 * of this file), so the stub inherits the token check; tools/vslop_ctl.py
 * gdb-proxy relays a plain local port for stock gdb.
 *
 * Threads. The server runs on its own thread. Commands that only feed input
 * (keys, mouse) or read device state take the device lock like any host
 * input. Registers and statistics must be read on CPU 0's own thread while
 * the guest is out (WHP and KVM both want that), so those requests are left
 * for it: the platform's CPU 0 loop calls ctl_cpu0_point() between runs, with
 * the lock held, and the server waits for the answer without holding the
 * lock. "pause" makes every CPU wait at that point (ctl_cpu0_point() for
 * CPU 0, ctl_ap_point() for the others) until "resume".
 *
 * Included by the platform files after vslop_core.h; tests/test_control.c
 * and tests/fuzz/fuzz_control.c include it with a stub platform.
 */

#define CTL_LINE_MAX   4096          /* longest command line */
#define CTL_TOKEN_MAX  128
#define CTL_READ_MAX   65536         /* most bytes one "read" returns */
#define CTL_OUT_MAX    (96u << 20)   /* most bytes one reply may hold (a 4K screen as PNG is ~25 MB) */
#define CTL_WAIT_MS    2000          /* how long to wait for CPU 0 or for the guest to take keys */

#if defined(__MINGW32__)
#define CTL_PRINTF(a, b) __attribute__((format(__MINGW_PRINTF_FORMAT, a, b)))
#elif defined(__GNUC__)
#define CTL_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define CTL_PRINTF(a, b)
#endif

/* A reply under construction. */
typedef struct { uint8_t *p; size_t n, cap; int bad; } CtlOut;

/* CPU 0's registers, for "regs" */
typedef struct {
    uint64_t gpr[16];                /* rax rcx rdx rbx rsp rbp rsi rdi r8-r15 */
    uint64_t rip, rflags, cr0, cr2, cr3, cr4, efer;
    uint16_t sel[6];                 /* cs ss ds es fs gs */
    uint64_t base[6];
} CtlRegs;

/* For the GDB stub (gdbstub.h): one CPU's registers, as a debugger sees them */
typedef struct {
    uint64_t gpr[16];                /* as CtlRegs: rax rcx rdx rbx rsp rbp rsi rdi r8-r15 */
    uint64_t rip, rflags;
    uint16_t sel[6];                 /* cs ss ds es fs gs */
    uint64_t base[6];
    uint64_t k_gs_base, cr0, cr2, cr3, cr4, cr8, efer;
    int bits;                        /* code size now: 16, 32 or 64 */
} GdbRegs;
/* ... and the debug set-up a CPU is to run with (all zero: none) */
typedef struct {
    int sw;                          /* software breakpoints exist: intercept #BP */
    int step;                        /* single-step this CPU */
    int steps_any;                   /* some CPU steps (WHP: #DB interception is per machine) */
    uint64_t dr[4], dr7;             /* hardware breakpoints; dr7 0 = none */
} GdbDebug;

/* ------------------------------------------------- platform contract
 * Sockets for the listening ports (this one and serial_tcp.h), blocking: */
static intptr_t host_listen(uint32_t ip, uint16_t port);   /* listening TCP socket, -1 = failed */
static intptr_t host_accept(intptr_t ls);                  /* next connection, -1 = failed */
static int      host_recv_wait(intptr_t s, void *p, int n, int ms);  /* bytes; 0 = closed or failed; -1 = none within ms */
static int      host_send_all(intptr_t s, const void *p, size_t n);  /* 1 = all sent */
static int      host_thread(void (*fn)(void *), void *arg);         /* start a thread; 1 = started */
static int      host_random(void *p, size_t n);                      /* 1 = n bytes from the OS's secure generator */
/* On CPU 0's thread, device lock held, guest not running: */
static int      ctl_plat_regs(CtlRegs *r);                 /* 1 = read */
static void     ctl_plat_stat(CtlOut *o);                  /* append CPU 0's state, as VSLOP_DEBUG=stat shows it */
/* Any thread: get CPU 0 (all = 1: every CPU) out of the guest soon. */
static void     ctl_plat_kick(int all);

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
CTL_PRINTF(2, 3) static void co_printf(CtlOut *o, const char *fmt, ...)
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
static struct {
    int on;
    uint32_t ip;
    uint16_t port;
    char token[CTL_TOKEN_MAX + 1];
    intptr_t ls;
} ctl_cfg;

/* "[ADDR:]PORT": ADDR dotted IPv4, empty or missing = 127.0.0.1. 1 = ok. */
static int ctl_parse_addr(const char *s, size_t len, uint32_t *ip, uint16_t *port)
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
/* The -control argument. 1 = ok; else a message in err. */
static int ctl_parse_opt(const char *arg, char *err, size_t errn)
{
    const char *comma = strchr(arg, ',');
    size_t alen = comma ? (size_t)(comma - arg) : strlen(arg);
    if (!ctl_parse_addr(arg, alen, &ctl_cfg.ip, &ctl_cfg.port)) {
        snprintf(err, errn, "-control: expected [ADDR:]PORT[,token=SECRET], ADDR as 1.2.3.4, PORT 1-65535");
        return 0;
    }
    ctl_cfg.token[0] = 0;
    if (comma) {
        const char *t = comma + 1;
        if (strncmp(t, "token=", 6)) { snprintf(err, errn, "-control: unknown setting after ',' (only token=SECRET)"); return 0; }
        t += 6;
        size_t n = strlen(t);
        if (n < 8 || n > CTL_TOKEN_MAX) { snprintf(err, errn, "-control: the token must be 8 to %d characters", CTL_TOKEN_MAX); return 0; }
        for (size_t i = 0; i < n; i++)
            if (!ctl_token_char(t[i])) { snprintf(err, errn, "-control: the token may hold letters, digits and - _ . ~ + / = only"); return 0; }
        memcpy(ctl_cfg.token, t, n + 1);
    }
    ctl_cfg.on = 1;
    return 1;
}
/* No token given: 128 random bits as 32 hex digits. 1 = ok. */
static int ctl_make_token(void)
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
static volatile int ctl_paused;                 /* written under LOCK(), read anywhere */
static volatile atom_t ctl_parked[64];          /* CPU i is waiting in a ctl_*_point() */
static volatile atom_t gdb_hold;                /* the debugger stopped the machine */
static volatile atom_t gdb_released[64];        /* ... but lets CPU i run (one step) */
/* gdbstub.h's side of the stopping point */
static void gdb_park_enter(int cpu);
static void gdb_park_leave(int cpu);
static void gdb_sync(int cpu);
static int  gdb_parked_ready(int cpu);

/* CPU 0, lock held: answer a waiting request. */
static void ctl_service(void)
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
static int ctl_held(int cpu) { return (ctl_paused || gdb_hold) && !gdb_released[cpu]; }
static int gdb_session_on(void);
/* Snapshots (src/vslop_snap.h): a parked CPU reads or sets its own state on
 * its own thread, as KVM and WHP want vCPU calls made. The server thread
 * puts a request in ctl_snap_req[cpu] (1 read into ctl_snap_cpus[cpu], 2
 * set from it); the CPU answers 3 (done) or 4 (failed) at its next look
 * at the stopping point. ctl_snap_cpus is allocated once and never freed,
 * so a CPU that answers after the server gave up writes nothing stale. */
static CpuState *ctl_snap_cpus;
static volatile atom_t ctl_snap_req[64];
static void ctl_snap_service(int cpu)
{
    atom_t q = ctl_snap_req[cpu];
    if ((q != 1 && q != 2) || !ctl_snap_cpus) return;
    int ok = q == 1 ? cpu_state_get(cpu, &ctl_snap_cpus[cpu]) : cpu_state_set(cpu, &ctl_snap_cpus[cpu]);
    ATOM_XCHG(&ctl_snap_req[cpu], ok ? 3 : 4);
}
/* One look at the stopping point for CPU `cpu`, on its own thread: park
 * (saving its registers for the debugger first), stay, or leave (writing
 * back what the debugger changed). 1 = stays parked. `go`: leave now
 * (quitting, or the CPU is being taken down).
 * Whoever stops the machine sets the hold and then reads ctl_parked; a CPU
 * clears ctl_parked and then reads the hold again before it really leaves.
 * Both are full barriers (ATOM_XCHG), so once every CPU reads as parked,
 * none can slip into the guest. */
static int ctl_park_step(int cpu, int go)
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
 * (lock released between looks), answering requests; `idle` is the
 * platform's own housekeeping meanwhile (or NULL). */
static void ctl_cpu0_point(void (*idle)(void))
{
    ctl_service();
    while (ctl_park_step(0, g_quit != 0)) {
        if (idle) idle();
        UNLOCK();
        host_sleep_ms(2);
        LOCK();
        ctl_service();
    }
    gdb_sync(0);
}
/* Another CPU's loop, lock NOT held, before each guest entry. */
MAYBE_UNUSED static void ctl_ap_point(int cpu, volatile atom_t *stop)
{
    if (cpu < 1 || cpu >= 64) return;
    while (ctl_park_step(cpu, *stop || g_quit)) host_sleep_ms(2);
    gdb_sync(cpu);
}
/* Server thread, lock NOT held: have CPU 0 run a request. 1 = answered. */
static int ctl_cpu0_call(int req, CtlOut *o)
{
    LOCK();
    ctl_req = req; ctl_req_done = 0; ctl_req_ok = 0; ctl_req_out = o;
    UNLOCK();
    ctl_plat_kick(0);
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

/* ---------------------------------------------------------- key names
 * Scan code set 1 (what the PS/2 path and usb_kbd_scan() take), E0 prefix
 * for the extended ones. */
typedef struct { const char *name; uint8_t sc, ext; } CtlKey;
static const CtlKey CTL_KEYS[] = {
    { "esc", 0x01, 0 }, { "escape", 0x01, 0 }, { "backspace", 0x0E, 0 }, { "tab", 0x0F, 0 },
    { "enter", 0x1C, 0 }, { "return", 0x1C, 0 }, { "space", 0x39, 0 },
    { "minus", 0x0C, 0 }, { "equals", 0x0D, 0 }, { "lbracket", 0x1A, 0 }, { "rbracket", 0x1B, 0 },
    { "semicolon", 0x27, 0 }, { "quote", 0x28, 0 }, { "backquote", 0x29, 0 }, { "backslash", 0x2B, 0 },
    { "comma", 0x33, 0 }, { "period", 0x34, 0 }, { "slash", 0x35, 0 },
    { "shift", 0x2A, 0 }, { "lshift", 0x2A, 0 }, { "rshift", 0x36, 0 },
    { "ctrl", 0x1D, 0 }, { "lctrl", 0x1D, 0 }, { "rctrl", 0x1D, 1 },
    { "alt", 0x38, 0 }, { "lalt", 0x38, 0 }, { "ralt", 0x38, 1 }, { "altgr", 0x38, 1 },
    { "win", 0x5B, 1 }, { "lwin", 0x5B, 1 }, { "rwin", 0x5C, 1 }, { "menu", 0x5D, 1 },
    { "capslock", 0x3A, 0 }, { "numlock", 0x45, 0 }, { "scrolllock", 0x46, 0 },
    { "f1", 0x3B, 0 }, { "f2", 0x3C, 0 }, { "f3", 0x3D, 0 }, { "f4", 0x3E, 0 }, { "f5", 0x3F, 0 },
    { "f6", 0x40, 0 }, { "f7", 0x41, 0 }, { "f8", 0x42, 0 }, { "f9", 0x43, 0 }, { "f10", 0x44, 0 },
    { "f11", 0x57, 0 }, { "f12", 0x58, 0 },
    { "up", 0x48, 1 }, { "down", 0x50, 1 }, { "left", 0x4B, 1 }, { "right", 0x4D, 1 },
    { "home", 0x47, 1 }, { "end", 0x4F, 1 }, { "pgup", 0x49, 1 }, { "pgdn", 0x51, 1 },
    { "insert", 0x52, 1 }, { "delete", 0x53, 1 }, { "del", 0x53, 1 },
    { "kpenter", 0x1C, 1 }, { "kpslash", 0x35, 1 }, { "kpstar", 0x37, 0 }, { "kpminus", 0x4A, 0 }, { "kpplus", 0x4E, 0 },
};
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

/* --------------------------------------------------------- a session */
typedef struct CtlConn {
    int authed;
    int discard;                     /* inside an over-long line: drop up to its end */
    int closing;
    size_t n;
    char line[CTL_LINE_MAX + 1];
    int (*send)(struct CtlConn *c, const void *p, size_t n);   /* 1 = sent */
    intptr_t sock;
    int mx, my;                      /* PS/2 pointer: where the last "mouse" put it */
    uint8_t mods;                    /* modifiers "key" holds down: 1 shift, 2 ctrl, 4 alt */
    int gdb;                         /* speaking GDB's remote protocol (gdbstub.h) */
} CtlConn;
static void gdb_attach(CtlConn *c);
static void gdb_feed(CtlConn *c, const uint8_t *p, size_t n);
static void gdb_poll(CtlConn *c);
static void gdb_detach(void);

static void ctl_reply(CtlConn *c, const char *fmt, ...) CTL_PRINTF(2, 3);
static void ctl_reply(CtlConn *c, const char *fmt, ...)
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
    "  screen [ppm]           the display as a PNG (or PPM) image (text mode: 720x400)\n"
    "  text                   the 80x25 text screen as text; not in graphics modes\n"
    "  keys STRING            type STRING in the kbd layout; escapes \\r \\n \\t \\e \\\\ \\xHH\n"
    "  kbd [us|fi]            show or set the guest keyboard layout for keys and paste (as -kbd)\n"
    "  resize W H             ask the guest for a W x H display, as resizing the window does\n"
    "                         (virtio-gpu only; 640x480..3840x2160, W rounded down to a multiple of 8)\n"
    "  key NAME [down|up|press]  one key by name: a-z 0-9 f1-f12 esc enter tab space backspace\n"
    "                         shift rshift ctrl rctrl alt ralt win menu up down left right home end\n"
    "                         pgup pgdn insert delete capslock ... (press = down then up, the default)\n"
    "  mouse X Y [BUTTONS [WHEEL]]  pointer to pixel X,Y of the screen; BUTTONS bit 0 left, 1 right,\n"
    "                         2 middle; USB tablet with -usb, else PS/2 (relative, DOS only)\n"
    "  reset                  reset the machine (F11)\n"
    "  poweroff               switch the machine off now, as pulling the plug: vslop exits\n"
    "  shutdown [SECONDS]     press the ACPI power button: the guest OS shuts down (if it is set to);\n"
    "                         with SECONDS (1-3600), switch the machine off then if it has not\n"
    "  pause / resume         stop / restart every virtual CPU\n"
    "  snapshot save NAME     the whole machine (RAM, CPUs, devices; not disk contents) to NAME, a bare\n"
    "                         file name in -snapdir DIR or the working folder; never overwrites a file\n"
    "  snapshot load NAME     back to that state (same options and disks; refused, unchanged, if not)\n"
    "                         both need the machine paused; after load it stays paused until resume\n"
    "  regs                   CPU 0's registers\n"
    "  read GPA LEN           hex dump of guest-physical memory (GPA hex, LEN <= 65536)\n"
    "  stat                   where CPU 0 is and what it has been doing (as VSLOP_DEBUG=stat)\n"
    "  debug [FLAGS|off]      show or set VSLOP_DEBUG traces (stat,intr,keys,xhci,ahci,net,msr,frame,tpm,gdb) on vslop's console\n"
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

static void ctl_cmd_screen(CtlConn *c, int ppm)
{
    int w = 0, h = 0;
    LOCK();
    uint32_t *px = vga_capture(&w, &h);
    UNLOCK();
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
static uint16_t ctl_key_word(uint8_t sc, int ext, uint8_t mods)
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
    if (usb_kbd_active()) { usb_kbd_scan(sc, ext, down); return; }
    if (!down && g_usb) usb_kbd_scan(sc, ext, 0);       /* went down there: comes up there too */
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

/* The screen's size in pixels, as "screen" shows it (text: the window's 720x400). */
static void ctl_screen_size(int *w, int *h)
{
    LOCK();
    if (!vga_fb_mode(w, h)) { if (vga_mode == 0x13) { *w = 320; *h = 200; } else { *w = 720; *h = 400; } }
    UNLOCK();
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}
static void ctl_cmd_mouse(CtlConn *c, const char *p)
{
    size_t n[5];
    const char *w[5];
    for (int i = 0; i < 5; i++) w[i] = ctl_word(&p, &n[i]);
    int x, y, b = 0, wh = 0;
    if (!ctl_int(w[0], n[0], 0, 65535, &x) || !ctl_int(w[1], n[1], 0, 65535, &y) ||
        (n[2] && !ctl_int(w[2], n[2], 0, 7, &b)) || (n[3] && !ctl_int(w[3], n[3], -127, 127, &wh)) || n[4]) {
        ctl_reply(c, "ERR mouse: X Y [BUTTONS 0-7 [WHEEL -127..127]], X and Y in screen pixels");
        return;
    }
    int sw, sh;
    ctl_screen_size(&sw, &sh);
    if (x >= sw) x = sw - 1;
    if (y >= sh) y = sh - 1;
    if (g_usb) {
        int tx = sw > 1 ? (int)((int64_t)x * 32767 / (sw - 1)) : 0, ty = sh > 1 ? (int)((int64_t)y * 32767 / (sh - 1)) : 0;
        usb_tablet_event(tx, ty, b, wh);
        ctl_reply(c, "OK tablet %d,%d of %dx%d%s", x, y, sw, sh, usb_tablet_active() ? "" : " (the guest is not reading the tablet now)");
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
    co_printf(&o, "paused %d, %d CPU%s, apic %d\n", ctl_paused, g_ncpu, g_ncpu > 1 ? "s" : "", g_apic);
    if (vga_fb_mode(&w, &h)) co_printf(&o, "display: framebuffer %dx%d\n", w, h);
    else co_printf(&o, "display: %s\n", vga_mode == 0x13 ? "mode 13h" : "text 80x25");
    co_printf(&o, "pic master irr %02X isr %02X imr %02X, slave irr %02X isr %02X imr %02X\n",
              pic_m.irr, pic_m.isr, pic_m.imr, pic_s.irr, pic_s.isr, pic_s.imr);
    co_printf(&o, "disk since start: %llu reads (%.1f MB), %llu writes (%.1f MB), %llu failed\n",
              (unsigned long long)disk_st_rd, (double)disk_st_rd_b / 1048576.0,
              (unsigned long long)disk_st_wr, (double)disk_st_wr_b / 1048576.0, (unsigned long long)disk_st_fail);
    co_printf(&o, "keyboard: %u PS/2 bytes waiting\n", (unsigned)(kq_w - kq_r));
    co_printf(&o, "acpi: pm1 sts %04X en %04X, power button presses %d\n", pm1_sts, pm1_en, (int)pm_pwrbtn_presses);
    UNLOCK();
    co_printf(&o, "usb: keyboard %s, tablet %s\n", g_usb ? (usb_kbd_active() ? "read by the guest" : "idle") : "none",
              g_usb ? (usb_tablet_active() ? "read by the guest" : "idle") : "none");
    if (!ctl_cpu0_call(CTL_REQ_STAT, &o)) co_printf(&o, "cpu 0: did not answer within %d ms\n", CTL_WAIT_MS);
    ctl_data(c, &o, "text");
    free(o.p);
}

static void ctl_cmd_pause(CtlConn *c, int on)
{
    LOCK();
    int was = ctl_paused;
    ctl_paused = on;
    UNLOCK();
    ctl_plat_kick(1);
    if (!on) { ctl_reply(c, was ? "OK resumed" : "OK was not paused"); return; }
    for (int ms = 0; ms < CTL_WAIT_MS; ms += 10) {
        int n = 0;
        for (int i = 0; i < g_ncpu && i < 64; i++) n += ctl_parked[i] != 0;
        if (n == g_ncpu) { ctl_reply(c, "OK paused"); return; }
        host_sleep_ms(10);
        ctl_plat_kick(1);
    }
    ctl_reply(c, "ERR not every CPU stopped within %d ms (still pausing)", CTL_WAIT_MS);
}

/* Server thread, machine paused: every CPU runs `op` (1 read, 2 set) on
 * its own thread. 1 = all did. */
static int ctl_snap_cpu_all(int op)
{
    if (!ctl_snap_cpus) {
        ctl_snap_cpus = (CpuState *)calloc(64, sizeof *ctl_snap_cpus);
        if (!ctl_snap_cpus) return 0;
    }
    int n = g_ncpu < 64 ? g_ncpu : 64;
    for (int i = 0; i < n; i++) ATOM_XCHG(&ctl_snap_req[i], (atom_t)op);
    int done = 0;
    for (int ms = 0; ms < CTL_WAIT_MS && !done; ms += 10) {
        ctl_plat_kick(1);
        done = 1;
        for (int i = 0; i < n; i++) done &= ctl_snap_req[i] >= 3;
        if (!done) host_sleep_ms(10);
    }
    int ok = 1;
    for (int i = 0; i < n; i++) ok &= ATOM_XCHG(&ctl_snap_req[i], 0) == 3;
    return ok;
}

/* "snapshot save NAME" / "snapshot load NAME" (docs/ROADMAP.md Stage V,
 * src/vslop_snap.h): the whole machine - RAM, every vCPU (registers, MSRs,
 * x87/SSE/AVX, local APIC, pending events) and every device - to a file
 * and back. The machine must be paused (every CPU parked: nothing mutates
 * device state meanwhile). Load reads and checks the whole file first and
 * changes nothing if it is refused (wrong -m, -smp, devices, disks, TPM
 * file, platform); then RAM and devices, then each CPU on its own thread;
 * the machine stays paused until "resume". Disk contents are not part of
 * a snapshot (src/vslop_snap_dev.h). Not while gdb is attached.
 * NAME, not a path (fixes bench report 2026-12-17 18:13, security): see
 * src/vslop_snap.h's snap_name_ok()/snap_path() and g_snapdir (-snapdir DIR). */
static void ctl_cmd_snapshot(CtlConn *c, const char *p)
{
    size_t wn, an, xn;
    const char *w = ctl_word(&p, &wn);
    const char *a = ctl_word(&p, &an);
    ctl_word(&p, &xn);
    int load = ctl_is(w, wn, "load");
    if ((!ctl_is(w, wn, "save") && !load) || !an || xn) { ctl_reply(c, "ERR snapshot save|load NAME"); return; }
    const char *what = load ? "load" : "save";
    if (!ctl_paused) { ctl_reply(c, "ERR snapshot %s: pause the machine first", what); return; }
    if (gdb_session_on()) { ctl_reply(c, "ERR snapshot %s: not while gdb is attached", what); return; }
    char path[768];
    if (!snap_path(a, an, path, sizeof path)) {
        ctl_reply(c, "ERR snapshot %s: NAME must be a bare file name (no / \\ : , not . or .., not empty, "
                     "not a Windows device name, not ending in . or space)", what);
        return;
    }
    if (!load) {
        if (snap_exists(path)) { ctl_reply(c, "ERR snapshot save: %.*s already exists", (int)an, a); return; }
        if (!ctl_snap_cpu_all(1)) { ctl_reply(c, "ERR snapshot save: a CPU did not give its state"); return; }
        int ok = snap_save_ex(path, ctl_snap_cpus);
        if (ok) ctl_reply(c, "OK snapshot saved");
        else ctl_reply(c, "ERR snapshot save: %s", snap_err);
        return;
    }
    uint8_t *buf = NULL; size_t n = 0;
    if (!snap_read(path, &buf, &n)) { ctl_reply(c, "ERR snapshot load: %.*s: %s", (int)an, a, snap_err); return; }
    if (!ctl_snap_cpus) ctl_snap_cpus = (CpuState *)calloc(64, sizeof *ctl_snap_cpus);
    if (!ctl_snap_cpus) { free(buf); ctl_reply(c, "ERR snapshot load: out of memory"); return; }
    LOCK();
    snap_err[0] = 0;
    int ok = snap_apply_ex(buf, n, 0, NULL);           /* check everything: nothing changes if refused */
    int applied = ok && snap_apply_ex(buf, n, 1, ctl_snap_cpus);
    UNLOCK();
    free(buf);
    if (!ok) { ctl_reply(c, "ERR snapshot load: %s", snap_err); return; }
    if (!applied) { ctl_reply(c, "ERR snapshot load: %s (the machine is now partly loaded: reset it)", snap_err); return; }
    if (!ctl_snap_cpu_all(2)) { ctl_reply(c, "ERR snapshot load: a CPU refused its state (the machine is now partly loaded: reset it)"); return; }
    ctl_reply(c, "OK snapshot loaded (paused; resume to run)");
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
    size_t wn, hn, xn;
    const char *ws = ctl_word(&p, &wn), *hs = ctl_word(&p, &hn);
    ctl_word(&p, &xn);
    uint64_t w, h;
    if (!wn || !hn || xn || !ctl_num(ws, wn, 0, &w) || !ctl_num(hs, hn, 0, &h) || w > 65536 || h > 65536) {
        ctl_reply(c, "ERR resize W H (pixels)");
        return;
    }
    uint32_t ow, oh;
    int r = vgpu_request_size((int64_t)w, (int64_t)h, &ow, &oh);
    if (r == VGPU_REQ_NONE) ctl_reply(c, "ERR resize: needs the virtio GPU (not -vga std)");
    else ctl_reply(c, "OK resize %ux%u %s", (unsigned)ow, (unsigned)oh,
                   r == VGPU_REQ_SENT ? "asked" : r == VGPU_REQ_SAME ? "unchanged" : "kept for the driver");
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
    if (ctl_is(w, n, "help") && noarg) { CtlOut o = { 0 }; co_put(&o, CTL_HELP, sizeof CTL_HELP - 1); ctl_data(c, &o, "text"); free(o.p); }
    else if (ctl_is(w, n, "screen")) {
        size_t an; const char *a = ctl_word(&p, &an);
        size_t xn; ctl_word(&p, &xn);
        if (xn || (an && !ctl_is(a, an, "ppm") && !ctl_is(a, an, "png"))) ctl_reply(c, "ERR screen [png|ppm]");
        else ctl_cmd_screen(c, an && ctl_is(a, an, "ppm"));
    }
    else if (ctl_is(w, n, "text") && noarg) ctl_cmd_text(c);
    else if (ctl_is(w, n, "keys")) {
        if (*p == ' ') p++;                         /* exactly one space; the rest is the text, spaces and all */
        ctl_cmd_keys(c, p);
    }
    else if (ctl_is(w, n, "key")) ctl_cmd_key(c, p);
    else if (ctl_is(w, n, "mouse")) ctl_cmd_mouse(c, p);
    else if (ctl_is(w, n, "reset") && noarg) {
        ATOM_XCHG(&g_reset, 1);
        ctl_plat_kick(0);
        ctl_reply(c, ctl_paused ? "OK reset when resumed" : "OK reset");
    }
    else if (ctl_is(w, n, "poweroff") && noarg) {   /* as the guest's ACPI S5: the platform's loops end and vslop exits */
        ctl_reply(c, "OK poweroff");
        ATOM_XCHG(&g_poweroff, 1);
        ATOM_XCHG(&g_quit, 1);
        ctl_plat_kick(1);
    }
    else if (ctl_is(w, n, "shutdown")) {
        size_t an, xn;
        const char *a = ctl_word(&p, &an);
        ctl_word(&p, &xn);
        int sec = 0;
        if (xn || (an && !ctl_int(a, an, 1, 3600, &sec))) ctl_reply(c, "ERR shutdown [SECONDS 1-3600]");
        else if (!pm_shutdown((unsigned)sec)) ctl_reply(c, "ERR shutdown: power button pressed, but the timer could not start");
        else if (sec) ctl_reply(c, "OK power button pressed; switching off in %d s unless the guest does first", sec);
        else ctl_reply(c, "OK power button pressed");
    }
    else if (ctl_is(w, n, "pause") && noarg) ctl_cmd_pause(c, 1);
    else if (ctl_is(w, n, "resume") && noarg) ctl_cmd_pause(c, 0);
    else if (ctl_is(w, n, "snapshot")) ctl_cmd_snapshot(c, p);
    else if (ctl_is(w, n, "regs") && noarg) ctl_cmd_regs(c);
    else if (ctl_is(w, n, "read")) ctl_cmd_read(c, p);
    else if (ctl_is(w, n, "stat") && noarg) ctl_cmd_stat(c);
    else if (ctl_is(w, n, "debug")) ctl_cmd_debug(c, p);
    else if (ctl_is(w, n, "kbd")) ctl_cmd_kbd(c, p);
    else if (ctl_is(w, n, "resize")) ctl_cmd_resize(c, p);
    else if (ctl_is(w, n, "gdb") && noarg) gdb_attach(c);
    else if (ctl_is(w, n, "quit") && noarg) { ctl_reply(c, "OK bye"); c->closing = 1; }
    else if (ctl_is(w, n, "help") || ctl_is(w, n, "text") || ctl_is(w, n, "reset") || ctl_is(w, n, "pause") ||
             ctl_is(w, n, "resume") || ctl_is(w, n, "regs") || ctl_is(w, n, "stat") || ctl_is(w, n, "quit") ||
             ctl_is(w, n, "gdb") || ctl_is(w, n, "poweroff"))
        ctl_reply(c, "ERR %.*s takes no arguments", (int)n, w);
    else ctl_reply(c, "ERR unknown command (try help)");
}

/* Constant-time comparison with the token (its length is no secret). */
static int ctl_token_ok(const char *got, size_t n)
{
    size_t tn = strlen(ctl_cfg.token);
    unsigned d = n != tn || !tn;
    for (size_t i = 0; i < tn; i++) d |= (unsigned)((uint8_t)ctl_cfg.token[i] ^ (uint8_t)(i < n ? got[i] : 0));
    return d == 0;
}

static void ctl_conn_init(CtlConn *c, int (*send)(CtlConn *, const void *, size_t), intptr_t sock)
{
    memset(c, 0, sizeof *c);
    c->send = send;
    c->sock = sock;
}

/* Bytes from the client. Returns 0 when the connection is to be closed. */
static int ctl_feed(CtlConn *c, const uint8_t *p, size_t n)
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
            if (!ctl_token_ok(c->line, len)) { host_sleep_ms(200); ctl_reply(c, "ERR auth"); return 0; }
            c->authed = 1;
            ctl_reply(c, "OK vslop control 1 (help lists the commands)");
            continue;
        }
        if (memchr(c->line, 0, len)) { ctl_reply(c, "ERR NUL byte in the line"); continue; }
        ctl_command(c, c->line);
    }
    return !c->closing;
}

/* ------------------------------------------------------------ server */
static int ctl_sock_send(CtlConn *c, const void *p, size_t n) { return host_send_all(c->sock, p, n); }
static void ctl_server(void *arg)
{
    (void)arg;
    static CtlConn conn;
    for (;;) {
        intptr_t s = host_accept(ctl_cfg.ls);
        if (s < 0) { host_sleep_ms(100); continue; }
        ctl_conn_init(&conn, ctl_sock_send, s);
        uint64_t t0 = host_ns();
        for (;;) {
            uint8_t b[4096];
            int k = host_recv_wait(s, b, (int)sizeof b, conn.gdb ? 10 : 1000);
            if (k == 0) break;
            if (k < 0) {
                if (!conn.authed && host_ns() - t0 > 10000000000ULL) break;   /* no token within 10 s */
                if (conn.gdb) gdb_poll(&conn);        /* the guest stopped: tell gdb */
                continue;
            }
            if (!ctl_feed(&conn, b, (size_t)k)) break;
        }
        if (conn.gdb) gdb_detach();                  /* gone without D: the guest runs on */
        conn.gdb = 0;
        host_sock_close(s);
    }
}
/* At start, after the option was parsed: listen, say where. Dies on failure. */
static void ctl_start(void)
{
    if (!ctl_cfg.on) return;
    if (!ctl_cfg.token[0] && !ctl_make_token()) die("-control: cannot get random bytes for a token; give one with ,token=");
    ctl_cfg.ls = host_listen(ctl_cfg.ip, ctl_cfg.port);
    uint32_t ip = ctl_cfg.ip;
    if (ctl_cfg.ls < 0) die("-control: cannot listen on %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, ctl_cfg.port);
    fprintf(stderr, "control: listening on %u.%u.%u.%u:%u, token %s\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
            ctl_cfg.port, ctl_cfg.token);
    if (ip >> 24 != 127)
        fprintf(stderr, "control: WARNING: not a loopback address; anyone who reaches it and has the token controls this machine\n");
    if (!host_thread(ctl_server, NULL)) die("-control: cannot start its thread");
}

#include "gdbstub.h"
