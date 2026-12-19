/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * base.h - shared helpers, guest RAM globals, debug switches and the platform contract.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_BASE_H
#define VSLOP_CORE_BASE_H
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdarg.h>
/* ------------------------------------------------------------------ util */
#define L8(x)    ((uint8_t)(x))
#define H8(x)    ((uint8_t)((x) >> 8))
#define W16(x)   ((uint16_t)(x))
#define SETL(x, v) ((x) = ((x) & ~0xFFULL) | (uint8_t)(v))
#define SETH(x, v) ((x) = ((x) & ~0xFF00ULL) | ((uint64_t)(uint8_t)(v) << 8))
#define SETW(x, v) ((x) = ((x) & ~0xFFFFULL) | (uint16_t)(v))
uint8_t bcd(int v);
extern volatile atom_t g_quit, g_reset;
extern uint8_t *ram;   /* guest-ram-setup: the guest RAM buffer; use src/core/guest_mem.h */
#define RAM_HIGH_BASE 0x100000000ull
extern uint32_t ram_size;
extern uint64_t ram_high;
extern uint8_t *fw_img, *fw_mem;
extern uint32_t fw_size;
extern uint32_t fw_flash_len;
void ram_set_mb(uint64_t mb);
#if defined(__GNUC__)
#define MAYBE_UNUSED __attribute__((unused))
#else
#define MAYBE_UNUSED
#endif
extern char g_debug[128];
extern volatile int dbg_gen;
void debug_load(void);
int debug_on(const char *name, int *seen, int *on);
/* ---------------------------------------------------------------- logging
 * Messages for the person running vslop, on stderr, one line each,
 * starting "vslop: " (docs/CODING.md 5.1). Levels: LOG_ERR and LOG_WARN
 * for what went wrong, LOG_NOTE for what vslop decided or did, LOG_DEBUG
 * for a VSLOP_DEBUG trace's lines (log_debug()). VSLOP_LOG=error|warn|
 * note|debug picks the least important level printed (default note;
 * read by debug_load()); a trace's lines also need the trace on. The text
 * is the caller's, without "vslop: " and without the newline; the level
 * adds no words, so a message reads the same as before it moved here.
 *
 * log_once() and log_limit() replace "static int told; if (!told++)
 * fprintf(stderr, ...)": once (n times) per call site, from any thread. */
enum { LOG_ERR, LOG_WARN, LOG_NOTE, LOG_DEBUG };
extern int g_log_level;
#if defined(__MINGW32__)
void vlog(int level, const char *fmt, ...) __attribute__((format(gnu_printf, 2, 3)));   /* %llu, as fprintf takes it there */
#elif defined(__GNUC__)
void vlog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#else
void vlog(int level, const char *fmt, ...);
#endif
int log_take(volatile atom_t *count, int n);   /* 1 = *count was below n (and is one more now) */
#define log_limit(n, level, ...) do { \
        static volatile atom_t log_count_; \
        if (log_take(&log_count_, (n))) vlog(level, __VA_ARGS__); \
    } while (0)
#define log_once(level, ...) log_limit(1, level, __VA_ARGS__)
#define log_debug(name, ...) do { \
        static int log_seen_, log_on_; \
        if (debug_on(name, &log_seen_, &log_on_)) vlog(LOG_DEBUG, __VA_ARGS__); \
    } while (0)

struct xst_state { uint64_t mmio, mmio_ns, io, io_ns, dev_ns, cb_reg, cb_xlate; };
extern struct xst_state xst;
int xt_on(void);

/* ------------------------------------------------------ platform contract */
typedef struct { int year, month, day, dow, hour, min, sec; } HostTime;
extern int g_rtc_utc;
struct Regs;
struct CpuState;
void     die(const char *fmt, ...);
void     kick(void);                      /* wake the vCPU loop from another thread */
uint64_t host_ns(void);                   /* monotonic nanoseconds */
void     host_time(HostTime *t);          /* wall-clock time: local, or UTC when g_rtc_utc */
void     host_sleep_ms(uint32_t ms);
/* host_open(): 1 = ok. With rw, *ro = 1 when only reading was allowed (no
 * write permission, a read-only file or drive): the caller runs that file
 * read-only and must say so. Every open also keeps other programs from
 * writing the file while it is open, and fails if one already is: on
 * Windows through the share mode (FILE_SHARE_READ only), on Linux through
 * flock() (shared for reading, exclusive for writing; held until
 * host_close()). So two vslops never write one disk image, and VirtualBox
 * and vslop never use one together (on Linux only as far as VirtualBox
 * takes such locks). A failure for that reason sets *ro = HOST_OPEN_BUSY;
 * host_open_why(ro) turns it into the end of an error message. Same rule
 * inside one process: a file cannot be opened for writing while vslop
 * itself has it open. */
int      host_open(HostFile *f, const char *path, int rw, int *ro);
#define  HOST_OPEN_BUSY 2
#define  host_open_why(ro) ((ro) == HOST_OPEN_BUSY ? \
    ": it is in use by another program (VirtualBox with this VM running, or another vslop?); close it there first" : "")
uint64_t host_size(HostFile f);
int      host_pread(HostFile f, uint64_t off, void *buf, uint32_t n);        /* 1 = all read */
int      host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n); /* 1 = all written */
void host_close(HostFile f);
/* Is there a file at path, regardless of whether it could be opened? Fixes
 * bench report 2026-12-17 19:29 (src/core/vslop_snap.c's snap_exists()): a file
 * vslop itself holds open exclusively (a running instance's own disk
 * image, say) cannot be opened a second time even just to read, so
 * host_open() alone cannot tell "absent" from "present but locked" apart -
 * this can, since it never opens anything. 1 = something is there. */
int  host_path_exists(const char *path);
/* Call fn(ctx, name) for each file in folder dir (names only, no path)
 * until it returns 0. 0 = the folder cannot be read. */
int  host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx);
/* Replace the file at `path` with these bytes, atomically (a crash leaves the
 * old or the new contents, never a mix); creates it if missing. 1 = ok. */
int  host_save_file(const char *path, const void *p, uint32_t n);
/* Disk safety (src/disk/disk_guard.c, -werror, -disk-reserve, TRIM, -compact).
 * host_io_error(): why the last host_pwrite()/host_save_file()/host_punch()/
 * host_truncate()/host_flush() that failed on this thread failed, and
 * forget it: HOST_IO_OK (nothing failed since the last call), HOST_IO_FULL
 * (no space on the host drive, over quota, or over the file-size limit),
 * HOST_IO_OTHER. */
enum { HOST_IO_OK, HOST_IO_FULL, HOST_IO_OTHER };
int      host_io_error(void);
/* Bytes free for this user on the drive holding `path` (a file or folder);
 * UINT64_MAX = cannot tell. vol (may be NULL): that drive's name for
 * messages ("D:\", "/home"). */
uint64_t host_free_space(const char *path, char *vol, size_t voln);
/* Give bytes [off, off+n) of the file back to the host drive: they read as
 * zeros afterwards and the file keeps its size (Linux: a punched hole;
 * Windows: the file made sparse, then FSCTL_SET_ZERO_DATA). 1 = done; 0 =
 * the file system cannot (contents unchanged) or it failed. */
int      host_punch(HostFile f, uint64_t off, uint64_t n);
uint64_t host_alloc_size(HostFile f);           /* bytes the file really takes on the drive */
int      host_truncate(HostFile f, uint64_t size);   /* 1 = ok */
int      host_flush(HostFile f);                     /* to stable storage; 1 = ok */
void     vm_create(void);                /* fresh VM + vCPU in reset state, `ram` mapped at 0 */
void     hv_msi(uint64_t addr, uint32_t data);   /* send an MSI (APIC message) to the local APICs */
void     vm_destroy(void);
void     regs_get(struct Regs *r);
void     regs_set(const struct Regs *r);
/* Full per-vCPU state for snapshots (src/core/vslop_snap.c, Stage V): GPRs, RIP,
 * RFLAGS, control and segment registers, debug registers, the MSRs in
 * SNAP_MSRS, XSAVE + XCR0, the local APIC and pending events / run state
 * (struct CpuState). On the CPU's own thread, guest not running on it.
 * set() refuses another platform's encoding. 1 = ok. */
int      cpu_state_get(int cpu, struct CpuState *s);
int      cpu_state_set(int cpu, const struct CpuState *s);
int      hv_intr_ready(void);             /* IF=1, no interrupt shadow, nothing pending */
void     hv_intr_inject(uint8_t vec);     /* deliver an external interrupt on next entry */
void     hv_intr_window(void);            /* ask for an exit once hv_intr_ready() would hold */
/* Put the vCPU in 32-bit protected mode, paging off, interrupts off: CS = 10h
 * and DS/ES/SS/FS/GS = 18h, all flat 4 GB, GDT at gdt_base, EIP and ESI as
 * given, every other general register zero. (Linux 32-bit boot protocol.) */
void     cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit);
/* Device memory the guest sees as ordinary RAM (a framebuffer), so using it
 * costs no exits. host_ram_alloc(): zeroed, page-aligned host memory (dies if
 * there is none). hv_map_ram(id, host, gpa, size): map `size` bytes of it at
 * guest-physical `gpa` as mapping number `id` (0-3), removing that mapping's
 * previous place first; size 0 only removes it. The platform keeps the
 * mappings across vm_destroy()/vm_create(). Returns 1 if mapped (or removed). */
void    *host_ram_alloc(uint64_t size);
int      hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size);
/* Host sockets, for user-mode networking (net_user.h). All non-blocking;
 * addresses and ports in host byte order; a socket handle is -1 if invalid. */
int      host_net_init(void);                              /* 1 = ok */
intptr_t host_tcp_connect(uint32_t ip, uint16_t port);     /* connect started */
intptr_t host_udp_open(void);
int      host_sock_send(intptr_t s, const void *p, int n); /* bytes, 0 = would block, -1 = error */
int      host_sock_recv(intptr_t s, void *p, int n);       /* bytes, 0 = end, -1 = would block, -2 = error */
int      host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port);
int      host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port);  /* -1 = none */
void     host_sock_shutdown(intptr_t s);                   /* no more sending */
void     host_sock_close(intptr_t s);
/* want[i]/got[i]: 1 readable (or closed), 2 writable (connected), 4 error. Never waits. */
int      host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n);
uint32_t host_dns_server(void);                            /* the host's resolver, 0 = none */
/* ping from the host, no privileges needed: send an ICMP echo request (whole
 * ICMP message, guest's identifier and sequence; <0 = this host cannot);
 * collect a reply (ICMP message with the guest's identifier restored, length,
 * <0 = none yet); is a request still out? */
int      host_ping_send(uint32_t ip, const uint8_t *icmp, int n);
int      host_ping_recv(uint32_t *ip, uint8_t *icmp, int max);
int      host_ping_busy(void);
/* How many descriptors (Linux) or handles (Windows) this process may
 * hold; Linux raises its soft limit towards the hard one first (at most
 * 16384). For fd_budget.h. In host_fs_posix.c / host_fs_win.c. */
uint32_t host_fd_limit(void);
/* -net user,nohost: 1 = ip (host byte order) is one of the host's own
 * addresses, 0 = not, -1 = cannot tell. host_posix.h / host_win.h. */
int      host_addr_is_local(uint32_t ip);
/* The NAT's sender thread (net_user.h): host_thread() starts a thread
 * (1 = started; the same function control.h uses). An event wakes it: set
 * from any thread, it stays set until a wait returns because of it. */
int      host_thread(void (*fn)(void *), void *arg);
void    *host_event_new(void);                             /* NULL = none */
void     host_event_set(void *e);
void     host_event_wait(void *e, uint32_t ms);
/* The NAT's TCP initial sequence numbers (the same function control.h uses):
 * 1 = n bytes from the OS's secure generator. */
int      host_random(void *p, size_t n);

#endif /* VSLOP_CORE_BASE_H */
