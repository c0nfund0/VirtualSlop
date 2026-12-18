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
 * connection to GDB's remote protocol (src/ctl/gdbstub.c, included at the end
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
#ifndef VSLOP_CTL_CONTROL_H
#define VSLOP_CTL_CONTROL_H
#include "core/base.h"
#define CTL_LINE_MAX   4096          /* longest command line */
#define CTL_TOKEN_MAX  128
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
intptr_t host_listen(uint32_t ip, uint16_t port);   /* listening TCP socket, -1 = failed */
intptr_t host_accept(intptr_t ls);                  /* next connection, -1 = failed */
int      host_recv_wait(intptr_t s, void *p, int n, int ms);  /* bytes; 0 = closed or failed; -1 = none within ms */
int      host_send_all(intptr_t s, const void *p, size_t n);  /* 1 = all sent */
int      host_thread(void (*fn)(void *), void *arg);         /* start a thread; 1 = started */
int      host_random(void *p, size_t n);                      /* 1 = n bytes from the OS's secure generator */
/* On CPU 0's thread, device lock held, guest not running: */
int      ctl_plat_regs(CtlRegs *r);                 /* 1 = read */
void     ctl_plat_stat(CtlOut *o);                  /* append CPU 0's state, as VSLOP_DEBUG=stat shows it */
/* Any thread: get CPU 0 (all = 1: every CPU) out of the guest soon. */
void     ctl_plat_kick(int all);
CTL_PRINTF(2, 3) void co_printf(CtlOut *o, const char *fmt, ...);
struct ctl_cfg_state {
    int on;
    uint32_t ip;
    uint16_t port;
    char token[CTL_TOKEN_MAX + 1];
    intptr_t ls;
};
extern struct ctl_cfg_state ctl_cfg;
int ctl_parse_addr(const char *s, size_t len, uint32_t *ip, uint16_t *port);
int ctl_parse_opt(const char *arg, char *err, size_t errn);
int ctl_make_token(void);
extern volatile int ctl_paused;
extern volatile atom_t ctl_parked[64];
extern volatile atom_t gdb_hold;
extern volatile atom_t gdb_released[64];
void ctl_service(void);
int ctl_park_step(int cpu, int go);
void ctl_cpu0_point(void (*idle)(void));
void ctl_ap_point(int cpu, volatile atom_t *stop);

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

void ctl_reply(CtlConn *c, const char *fmt, ...) CTL_PRINTF(2, 3);
void ctl_reply(CtlConn *c, const char *fmt, ...);
uint16_t ctl_key_word(uint8_t sc, int ext, uint8_t mods);
void ctl_screen_size(int *w, int *h);
void ctl_conn_init(CtlConn *c, int (*send)(CtlConn *, const void *, size_t), intptr_t sock);
int ctl_feed(CtlConn *c, const uint8_t *p, size_t n);
void ctl_start(void);

#endif /* VSLOP_CTL_CONTROL_H */
