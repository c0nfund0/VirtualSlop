/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * control.h - the control port: another program (a script, an agent in a
 * second vslop guest, vslop-manager.exe) drives and inspects this machine
 * over TCP or a local pipe.
 *
 *   -control [ADDR:]PORT[,token=SECRET]     TCP
 *   -control pipe:NAME[,token=SECRET]       Windows: \\.\pipe\vslop-NAME;
 *                                           Linux: AF_UNIX socket
 *                                           $XDG_RUNTIME_DIR/vslop-NAME (NAME
 *                                           with a '/': that path)
 * Both may be given (one of each). Off unless asked for.
 *
 * TCP listens on 127.0.0.1 unless ADDR says otherwise. A guest with -net
 * user,host reaches the host's 127.0.0.1 as 10.0.2.2, so the first line a
 * client sends must be the token, or the connection is closed. Without
 * token= a random one is made and printed at start (a token the owner gave
 * is never printed). An unauthenticated client is dropped after 10 s.
 *
 * The local pipe is for this user only: on Windows an access list with only
 * SYSTEM, the Administrators and the owner (-attach-owner SID, else the
 * user vslop runs as), FILE_FLAG_FIRST_PIPE_INSTANCE (a name another
 * process holds is refused, never shared) and PIPE_REJECT_REMOTE_CLIENTS;
 * on Linux a socket file of mode 0600 in a folder only the user can enter
 * ($XDG_RUNTIME_DIR, else /tmp/vslop-UID, made 0700), and a peer of another
 * user (SO_PEERCRED) is refused. That is the authentication: without
 * token= no token is asked for, and vslop greets the client at once with
 * its "OK vslop control 1 ..." line; with token= it is as on TCP.
 *
 * One session at a time: each listener serves one client at a time (the
 * next waits to be accepted), and across the two a client that logs in
 * while the other listener's session is open gets "ERR busy ..." and is
 * closed.
 *
 * Protocol: lines of text, '\n' (or "\r\n") at the end, at most CTL_LINE_MAX
 * bytes. Each command gets exactly one reply:
 *   OK [text]\n            done
 *   ERR text\n             not done, and why
 *   DATA n [what]\n        followed by exactly n bytes (text or an image)
 * "help" lists the commands; "version" answers "OK vslop VERSION api N".
 * The protocol is a stable API since 0.4 (docs/CONTROL_API.md): CTL_API,
 * the N in the greeting and in "version", changes only when a command's
 * form or meaning does; new commands, new words at the end of a reply and
 * new lines of stat/help leave it as it is. Everything from the client is untrusted:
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
#include "bios/bios_disk.h"   /* Disk: ctl_cdrom_drive() */
#define CTL_API        1             /* the protocol's version (docs/CONTROL_API.md) */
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
/* Local listeners (pipe:NAME, see above), for one client at a time. A
 * connection is used only through the host_local_* calls below; the
 * listener's own thread does all of them. where: what to show (the pipe
 * or socket path). -1 = failed, the reason in err. */
#define CTL_PIPE_MAX   100           /* longest NAME (a path on Linux) */
intptr_t host_local_listen(const char *name, char *where, size_t wn, char *err, size_t errn);
intptr_t host_local_accept(intptr_t ls);            /* waits for the next client; -1 = failed */
int      host_local_recv_wait(intptr_t c, void *p, int n, int ms);   /* as host_recv_wait */
int      host_local_send_all(intptr_t c, const void *p, size_t n);   /* 1 = all sent */
void     host_local_close(intptr_t c);              /* this client is done (the listener stays) */
int      ctl_pipe_name_ok(const char *name);        /* NAME's form, the same on every host */
intptr_t host_accept(intptr_t ls);                  /* next connection, -1 = failed */
int      host_peer_addr(intptr_t s, uint32_t *ip);    /* the peer's IPv4, host byte order; 0 = unknown */
int      host_recv_wait(intptr_t s, void *p, int n, int ms);  /* bytes; 0 = closed or failed; -1 = none within ms */
int      host_send_all(intptr_t s, const void *p, size_t n);  /* 1 = all sent */
int      host_thread(void (*fn)(void *), void *arg);         /* start a thread; 1 = started */
int      host_random(void *p, size_t n);                      /* 1 = n bytes from the OS's secure generator */
/* On CPU 0's thread, device lock held, guest not running: */
int      ctl_plat_regs(CtlRegs *r);                 /* 1 = read */
void     ctl_plat_stat(CtlOut *o);                  /* append CPU 0's state, as VSLOP_DEBUG=stat shows it */
/* Any thread: get CPU 0 (all = 1: every CPU) out of the guest soon. */
void     ctl_plat_kick(int all);
/* Server thread, every CPU parked: a snapshot's moment (control.c
 * ctl_snap_moment()) begins (begin 1: before a save's CPU state reads, or
 * before a load applies its devices and then sets the CPUs; load 1 for a
 * load) or has ended (begin 0). The CPUs' cpu_state_get()/cpu_state_set()
 * run on their own threads in between. The platform keeps every CPU's
 * TSC as of the moment, the one the devices' clocks are saved or loaded
 * as of (snap_now_ns): each value is moved by the time between the moment
 * and that CPU's turn (core/tsc_sync.h; WHP in host TSC ticks, KVM in
 * the guest's from host_ns()). */
void     ctl_plat_snap_cpus(int begin, int load);
CTL_PRINTF(2, 3) void co_printf(CtlOut *o, const char *fmt, ...);
struct ctl_cfg_state {
    int on;                          /* any -control (TCP or pipe) */
    int tcp;                         /* the TCP listener: */
    uint32_t ip;
    uint16_t port;
    char token[CTL_TOKEN_MAX + 1];
    int token_given;                 /* the owner gave it: never printed */
    intptr_t ls;
    int pipe;                        /* the local listener (pipe:NAME): */
    char pipe_name[CTL_PIPE_MAX + 1];
    char pipe_token[CTL_TOKEN_MAX + 1];   /* empty: none asked for */
    intptr_t pipe_ls;
};
extern struct ctl_cfg_state ctl_cfg;
/* Another engine runs the VM (-engine hcs, src/host/hcs_win.c): set before
 * ctl_start(), it takes every authenticated command line instead of the
 * machine's commands (which would touch a machine that does not exist).
 * The listeners, tokens, access lists, rate limit and session rule stay
 * this file's. Returns CTL_ENG_OK / CTL_ENG_ERR ("OK " / "ERR " + out),
 * CTL_ENG_DATA (out is a text block: DATA n text) or CTL_ENG_BYE ("OK " +
 * out, then the session ends). Runs on the server thread. */
enum { CTL_ENG_OK, CTL_ENG_ERR, CTL_ENG_DATA, CTL_ENG_BYE };
#define CTL_ENG_OUT 2048
extern int (*ctl_engine_cmd)(const char *line, char *out, size_t outn);
/* ... and with it, set: the guest agent runs on the engine's own channel
 * (ctl/agent.h on a Hyper-V socket), so `agent`, `clipboard` and `drop`
 * stay this file's commands (ATOM_XCHG/ATOM_LOAD). */
extern volatile atom_t ctl_engine_agent;
int ctl_parse_addr(const char *s, size_t len, uint32_t *ip, uint16_t *port);
int ctl_parse_token(const char *opt, const char *t, char *out, char *err, size_t errn);
int ctl_token_eq(const char *want, const char *got, size_t n);
int ctl_parse_opt(const char *arg, char *err, size_t errn);
int ctl_make_token(void);
extern volatile int ctl_paused;
#define CTL_PAUSE_CRASHED (-1)
int ctl_pause_set(int on, int *held);   /* pause/resume, no wait: was paused (1/0), or CTL_PAUSE_CRASHED */
int ctl_snapshot(int load, const char *name, size_t n, char *msg, size_t msgn);   /* 1 = done; msg says */
extern volatile atom_t ctl_parked[64];
extern volatile atom_t gdb_hold;
extern volatile atom_t gdb_released[64];
void ctl_service(void);
int ctl_park_step(int cpu, int go);
void ctl_cpu0_point(void (*idle)(void));
void ctl_ap_point(int cpu, volatile atom_t *stop);
/* Parked CPUs sleep on an event (control.c "Waiting parked"). Whoever
 * changes what a parked CPU looks at - a hold ending, work for it, g_quit,
 * g_reset while crashed, a CPU's stop flag - calls ctl_park_wake() after
 * the change; any thread, lock held or not. A missed call costs latency
 * (CTL_PARK_WAIT_MS), never a hang. */
#define CTL_PARK_WAIT_MS 100         /* longest sleep of a parked CPU between looks */
void ctl_park_wake(void);
int ctl_all_parked(void);            /* 1 = every CPU sits at its stopping point */
int ctl_machine_held(void);          /* 1 = CPU 0 is held or parked: device threads leave the machine be */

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
    const char *want;                /* the token to ask for; NULL: ctl_cfg.token */
    int (*on_auth)(struct CtlConn *c);   /* NULL, or 0 = refuse this login (it said why) */
    uint32_t peer_ip;                /* TCP peer's IPv4 (host byte order), 0 = unknown; for the rate limit */
    int remote;                       /* the listener is not loopback: cap unauth time/connections (AUD-11) */
} CtlConn;

void ctl_reply(CtlConn *c, const char *fmt, ...) CTL_PRINTF(2, 3);
void ctl_reply(CtlConn *c, const char *fmt, ...);
uint16_t ctl_key_word(uint8_t sc, int ext, uint8_t mods);
void ctl_screen_size(int *w, int *h);
void ctl_conn_init(CtlConn *c, int (*send)(CtlConn *, const void *, size_t), intptr_t sock);
int ctl_feed(CtlConn *c, const uint8_t *p, size_t n);
void ctl_start(void);
/* Save state (0.4): when opts_parse() found a state to resume
 * (disk/disk_snap.h dsnap_resume), ctl_start() keeps every CPU parked
 * from the first instruction, loads the file once all are (after
 * machine_reset()), deletes it and lets them run; a load that fails
 * stops the machine as crashed (Reset: a cold start, the disks as saved). */
/* "savestate" (the control port, the window's menu): a live snapshot
 * DSNAP_SAVED, then power off. 1 = saved (vslop is switching off); 0 =
 * refused, msg says why, the machine runs on as before. */
int ctl_savestate(char *msg, size_t msgn);
/* The CD drive's disc (0.5: `cdrom ...` here, the window's Devices >
 * Insert Guest Tools CD / Eject CD). Any thread, the lock NOT held.
 * ctl_cdrom_drive(): the drive changed - the -cdrom drive, else the
 * -guest-tools one; with tools the -guest-tools drive first - or NULL
 * (the machine has no CD drive: -cd-drive off; none is added while it
 * runs). Without -cdrom the -cdrom drive is -cd-drive's empty one.
 * ctl_cdrom_insert(): path (a file the user picked, trusted; NULL with
 * tools: the bundled vslop-tools.iso) into that drive, read-only;
 * ctl_cdrom_eject(): the drive empty. 1 = done; msg says what or why. */
Disk *ctl_cdrom_drive(int tools);
int ctl_cdrom_insert(int tools, const char *path, char *msg, size_t msgn);
int ctl_cdrom_eject(char *msg, size_t msgn);
/* The window's tick Devices > Guest Tools CD: is the guest tools disc in a
 * drive, and put it in or take it out (the other of the two), which
 * vm.cfg's guest-tools keeps for the next start. */
int ctl_tools_in(void);
int ctl_tools_toggle(char *msg, size_t msgn);
/* Disk hot-plug (0.6: `disk attach|detach` here, the window's Devices >
 * Attach disk / Detach disk). Any thread, the lock NOT held.
 * ctl_disk_attach(): name, a bare file name ending in .img, .raw or .vhd in the
 * VM's folder (-config) or -snapdir, onto the first free AHCI port; with
 * -config a disk line for it in vm.cfg. ctl_disk_detach(): the extra disk
 * on AHCI port `port` off (flushed; refused while busy or held), its line
 * out of vm.cfg. 1 = done; msg says what or why. */
int ctl_disk_attach(const char *name, char *msg, size_t msgn);
int ctl_disk_detach(int port, char *msg, size_t msgn);
/* Network cables (0.7.0: `nic N link on|off` here, the window's Devices >
 * Network cable; net/net_link.h). Any thread, the lock NOT held: card's
 * cable in (up 1) or out, refused while a snapshot is taken or loaded.
 * 1 = done (or so already); msg says what or why. */
int ctl_nic_link(int card, int up, char *msg, size_t msgn);
/* A snapshot is being taken or loaded (ctl_snapshot()). After setting it
 * the snapshot waits for the device lock once: 0 read with the lock held
 * means none looks at the devices or disks before the lock is let go. */
int ctl_snapshot_busy(void);
/* Rate limit for a non-loopback TCP listener (AUD-11): wrong tokens per source
 * address. ctl_force_remote makes even a loopback listener take the remote
 * path (tests). */
extern int ctl_force_remote;
void ctl_rl_note_fail(uint32_t ip);
int  ctl_rl_blocked(uint32_t ip);   /* 1 = this source is blocked right now */

/* Screenshots and recording: `screenshot [NAME]`, `record ...` and stat's
 * line. src/host/host_record.c points this at its functions
 * (host_record_register()); NULL - a test without them - answers ERR. */
typedef struct CtlMedia {
    int (*screenshot)(int head, const char *name, char *msg, size_t n);   /* head 0 = monitor 1; 1 = OK msg, 0 = ERR msg */
    int (*record)(const char *args, char *msg, size_t n);
    void (*stat)(char *out, size_t n);
} CtlMedia;
extern const CtlMedia *ctl_media;

#endif /* VSLOP_CTL_CONTROL_H */
