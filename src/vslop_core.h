/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_core.h - the portable machine: device bus, legacy device modules,
 * built-in BIOS (INT 10h/13h/15h/16h/1Ah...), boot logic, interrupt queue.
 *
 * Included exactly once by a platform file, which supplies the hypervisor and
 * the host side:
 *   vslop.c      Windows: WHP + a Win32 window          (the real target)
 *   vslop_kvm.c  Linux:   KVM + a terminal / batch mode (headless testing)
 * Nothing in here may call a host or hypervisor API directly. Because both
 * platforms compile this same file, anything exercised under KVM on Linux is
 * the code that runs on Windows too - only the thin platform layer differs.
 *
 * The platform must define, BEFORE including this file:
 *   LOCK() / UNLOCK()      guards state shared between host threads
 *   atom_t, ATOM_XCHG(p,v) integer type + atomic exchange for cross-thread flags
 *   SegReg                 segment register type with .Selector and .Base
 *   HostFile               host file handle type
 * and, AFTER it, the functions declared under "platform contract" below.
 */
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
static uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static volatile atom_t g_quit, g_reset;
static uint8_t *ram;   /* guest-ram-setup */
/* Guest RAM is one host buffer, `ram`, mapped in two parts as on a PC:
 * ram_size bytes from address 0 (at most RAM_LOW_MAX, so the top 1 GB below
 * 4 GB stays free for devices), and ram_high bytes from 4 GB, stored in the
 * buffer right after the low part. Everything the core touches is low. */
#define RAM_LOW_MAX   0xC0000000u
#define RAM_HIGH_BASE 0x100000000ull
static uint32_t ram_size = 512u << 20;   /* default -m 512 */
static uint64_t ram_high;
/* -m: split a total size in MB into the two parts */
/* An external firmware image (-bios), see fw_load(); fw_size 0 = built-in BIOS. */
static uint8_t *fw_img, *fw_mem;
static uint32_t fw_size;
/* -bios-vars: the image's lowest fw_flash_len bytes are a flash chip
 * (dev_fw.h, dev_pflash.h), not memory; the platforms map only the rest. */
static uint32_t fw_flash_len;

static void ram_set_mb(uint64_t mb)
{
    uint64_t total = mb << 20;
    ram_size = (uint32_t)(total > RAM_LOW_MAX ? RAM_LOW_MAX : total);
    ram_high = total - ram_size;
}

/* Helpers for device modules that may not all be in use yet. */
#if defined(__GNUC__)
#define MAYBE_UNUSED __attribute__((unused))
#else
#define MAYBE_UNUSED
#endif

/* VSLOP_DEBUG: names of the traces to switch on ("stat,keys"). Read from the
 * environment once at start (debug_load()); the control port (control.h) can
 * replace it while the machine runs, and bumps dbg_gen so that each trace's
 * debug_on() looks at it again. g_debug[127] is never written: the string
 * always ends inside the array, even while being replaced. */
static char g_debug[128];
static volatile int dbg_gen = 1;
static void debug_load(void)
{
    const char *e = getenv("VSLOP_DEBUG");
    if (e) snprintf(g_debug, sizeof g_debug - 1, "%s", e);
}
/* Is trace `name` on? `seen` and `on` are the caller's own statics. */
static int debug_on(const char *name, int *seen, int *on)
{
    if (*seen != dbg_gen) {
        *seen = dbg_gen;
        *on = strstr(g_debug, name) != NULL;
        static int unbuffered;
        if (*on && !unbuffered++) setvbuf(stderr, NULL, _IONBF, 0);   /* nothing lost if vslop hangs or is closed */
    }
    return *on;
}

/* VSLOP_DEBUG=net also times exits (the platform layer fills these; the
 * network's line prints them): memory-mapped and port I/O exits, the time
 * spent emulating them, the part of it in vslop's device code, and the
 * emulator's calls back for registers and address translation. Debug
 * counters only: CPU threads add to them without a lock. */
static struct { uint64_t mmio, mmio_ns, io, io_ns, dev_ns, cb_reg, cb_xlate; } xst;
static int xt_dbg, xt_seen;
MAYBE_UNUSED static int xt_on(void) { return debug_on("net", &xt_seen, &xt_dbg); }

/* ------------------------------------------------------ platform contract */
typedef struct { int year, month, day, dow, hour, min, sec; } HostTime;  /* dow: 0 = Sunday */
/* -rtc utc: the CMOS clock shows UTC instead of the host's local time.
 * Windows expects local time there (the default); Linux distributions
 * normally expect UTC, and run hours off with local time. Read by each
 * platform's host_time(); set once from the command line. */
MAYBE_UNUSED static int g_rtc_utc;
struct Regs;
struct CpuState;
static void     die(const char *fmt, ...);
static void     kick(void);                      /* wake the vCPU loop from another thread */
static uint64_t host_ns(void);                   /* monotonic nanoseconds */
static void     host_time(HostTime *t);          /* wall-clock time: local, or UTC when g_rtc_utc */
static void     host_sleep_ms(uint32_t ms);
static int      host_open(HostFile *f, const char *path, int rw, int *ro);  /* 1 = ok */
static uint64_t host_size(HostFile f);
static int      host_pread(HostFile f, uint64_t off, void *buf, uint32_t n);        /* 1 = all read */
static int      host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n); /* 1 = all written */
MAYBE_UNUSED static void host_close(HostFile f);
/* Is there a file at path, regardless of whether it could be opened? Fixes
 * bench report 2026-12-17 19:29 (src/vslop_snap.h's snap_exists()): a file
 * vslop itself holds open exclusively (a running instance's own disk
 * image, say) cannot be opened a second time even just to read, so
 * host_open() alone cannot tell "absent" from "present but locked" apart -
 * this can, since it never opens anything. 1 = something is there. */
MAYBE_UNUSED static int  host_path_exists(const char *path);
/* Call fn(ctx, name) for each file in folder dir (names only, no path)
 * until it returns 0. 0 = the folder cannot be read. */
MAYBE_UNUSED static int  host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx);
/* Replace the file at `path` with these bytes, atomically (a crash leaves the
 * old or the new contents, never a mix); creates it if missing. 1 = ok. */
MAYBE_UNUSED static int  host_save_file(const char *path, const void *p, uint32_t n);
static void     vm_create(void);                 /* fresh VM + vCPU in reset state, `ram` mapped at 0 */
static void     hv_msi(uint64_t addr, uint32_t data);   /* send an MSI (APIC message) to the local APICs */
static void     vm_destroy(void);
static void     regs_get(struct Regs *r);
static void     regs_set(const struct Regs *r);
/* Full per-vCPU state for snapshots (src/vslop_snap.h, Stage V): GPRs, RIP,
 * RFLAGS, control and segment registers, debug registers, the MSRs in
 * SNAP_MSRS, XSAVE + XCR0, the local APIC and pending events / run state
 * (struct CpuState). On the CPU's own thread, guest not running on it.
 * set() refuses another platform's encoding. 1 = ok. */
static int      cpu_state_get(int cpu, struct CpuState *s);
static int      cpu_state_set(int cpu, const struct CpuState *s);
static int      hv_intr_ready(void);             /* IF=1, no interrupt shadow, nothing pending */
static void     hv_intr_inject(uint8_t vec);     /* deliver an external interrupt on next entry */
static void     hv_intr_window(void);            /* ask for an exit once hv_intr_ready() would hold */
/* Put the vCPU in 32-bit protected mode, paging off, interrupts off: CS = 10h
 * and DS/ES/SS/FS/GS = 18h, all flat 4 GB, GDT at gdt_base, EIP and ESI as
 * given, every other general register zero. (Linux 32-bit boot protocol.) */
static void     cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit);
/* Device memory the guest sees as ordinary RAM (a framebuffer), so using it
 * costs no exits. host_ram_alloc(): zeroed, page-aligned host memory (dies if
 * there is none). hv_map_ram(id, host, gpa, size): map `size` bytes of it at
 * guest-physical `gpa` as mapping number `id` (0-3), removing that mapping's
 * previous place first; size 0 only removes it. The platform keeps the
 * mappings across vm_destroy()/vm_create(). Returns 1 if mapped (or removed). */
static void    *host_ram_alloc(uint64_t size);
static int      hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size);
/* Host sockets, for user-mode networking (net_user.h). All non-blocking;
 * addresses and ports in host byte order; a socket handle is -1 if invalid. */
static int      host_net_init(void);                              /* 1 = ok */
static intptr_t host_tcp_connect(uint32_t ip, uint16_t port);     /* connect started */
static intptr_t host_udp_open(void);
static int      host_sock_send(intptr_t s, const void *p, int n); /* bytes, 0 = would block, -1 = error */
static int      host_sock_recv(intptr_t s, void *p, int n);       /* bytes, 0 = end, -1 = would block, -2 = error */
static int      host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port);
static int      host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port);  /* -1 = none */
static void     host_sock_shutdown(intptr_t s);                   /* no more sending */
static void     host_sock_close(intptr_t s);
/* want[i]/got[i]: 1 readable (or closed), 2 writable (connected), 4 error. Never waits. */
static int      host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n);
static uint32_t host_dns_server(void);                            /* the host's resolver, 0 = none */
/* ping from the host, no privileges needed: send an ICMP echo request (whole
 * ICMP message, guest's identifier and sequence; <0 = this host cannot);
 * collect a reply (ICMP message with the guest's identifier restored, length,
 * <0 = none yet); is a request still out? */
static int      host_ping_send(uint32_t ip, const uint8_t *icmp, int n);
static int      host_ping_recv(uint32_t *ip, uint8_t *icmp, int max);
static int      host_ping_busy(void);
/* -net user,nohost: 1 = ip (host byte order) is one of the host's own
 * addresses, 0 = not, -1 = cannot tell. host_posix.h / host_win.h. */
static int      host_addr_is_local(uint32_t ip);
/* The NAT's sender thread (net_user.h): host_thread() starts a thread
 * (1 = started; the same function control.h uses). An event wakes it: set
 * from any thread, it stays set until a wait returns because of it. */
static int      host_thread(void (*fn)(void *), void *arg);
static void    *host_event_new(void);                             /* NULL = none */
static void     host_event_set(void *e);
static void     host_event_wait(void *e, uint32_t ms);            /* until set (and clears it) or ms passed */

/* guest memory: the only code that turns guest addresses into host pointers */
#include "guest_mem.h"
#include "term_filter.h"   /* what a guest may write to the host terminal (SEC-010) */

/* ------------------------------------------------------- device registry */
/* Optional modules register I/O port ranges here, and memory-mapped ranges
 * with bus_add_mmio() below. */
typedef struct {
    uint16_t lo, hi;
    uint32_t (*in)(void *ctx, uint16_t port, int size);
    void (*out)(void *ctx, uint16_t port, int size, uint32_t val);
    void *ctx;
} PortDev;
static PortDev devs[64];
static int ndevs;

/* Returns a handle for bus_move_port(). */
static int bus_add_port(uint16_t lo, uint16_t hi,
                        uint32_t (*in)(void *, uint16_t, int),
                        void (*out)(void *, uint16_t, int, uint32_t), void *ctx)
{
    if (ndevs >= 64) die("too many devices");
    devs[ndevs].lo = lo; devs[ndevs].hi = hi;
    devs[ndevs].in = in; devs[ndevs].out = out; devs[ndevs].ctx = ctx;
    return ndevs++;
}
/* A PCI device whose base address register the guest reprogrammed: claim the
 * new range instead (lo > hi claims nothing). */
static void bus_move_port(int h, uint16_t lo, uint16_t hi) { devs[h].lo = lo; devs[h].hi = hi; }
static int g_iotrace;   /* -iotrace: log every port access to stderr */
static uint32_t bus_in(uint16_t p, int sz)
{
    uint32_t v = sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && devs[i].in) {
            v = devs[i].in(devs[i].ctx, p, sz);
            break;
        }
    if (g_iotrace) fprintf(stderr, "in%d  %04X = %X\n", sz, p, v);
    return v;
}
static void bus_out(uint16_t p, int sz, uint32_t v)
{
    if (g_iotrace) fprintf(stderr, "out%d %04X , %X\n", sz, p, v);
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && devs[i].out) {
            devs[i].out(devs[i].ctx, p, sz, v);
            return;
        }
}

/* Memory-mapped devices: any guest-physical range outside RAM. The platform
 * decodes the guest's instruction (KVM does it itself, Windows through the
 * WHP emulator) and calls mmio_read()/mmio_write() with the address and an
 * access size of 1, 2, 4 or 8 bytes. Unclaimed reads return all ones and
 * unclaimed writes are dropped, as on a PC; the first few are reported. */
typedef struct {
    uint64_t lo, hi;
    uint64_t (*rd)(void *ctx, uint64_t addr, int size);
    void (*wr)(void *ctx, uint64_t addr, int size, uint64_t val);
    void *ctx;
} MmioDev;
static MmioDev mmio_devs[32];
static int nmmio, mmio_unclaimed;

/* Returns a handle for bus_move_mmio(). */
static int bus_add_mmio(uint64_t lo, uint64_t hi,
                        uint64_t (*rd)(void *, uint64_t, int),
                        void (*wr)(void *, uint64_t, int, uint64_t), void *ctx)
{
    if (nmmio >= 32) die("too many memory-mapped devices");
    MmioDev m = { lo, hi, rd, wr, ctx };
    mmio_devs[nmmio] = m;
    return nmmio++;
}
/* Move a range, e.g. when the guest reprograms a PCI BAR; lo > hi = off. */
MAYBE_UNUSED static void bus_move_mmio(int h, uint64_t lo, uint64_t hi) { mmio_devs[h].lo = lo; mmio_devs[h].hi = hi; }
static MmioDev *mmio_find(uint64_t a)
{
    for (int i = 0; i < nmmio; i++)
        if (a >= mmio_devs[i].lo && a <= mmio_devs[i].hi) return &mmio_devs[i];
    return NULL;
}
static void mmio_note(const char *what, uint64_t a, int sz, uint64_t v)
{
    if (mmio_unclaimed++ < 8)
        fprintf(stderr, "vslop: unclaimed memory %s at 0x%llX, %d bytes, value 0x%llX\n",
                what, (unsigned long long)a, sz, (unsigned long long)v);
}
static uint64_t mmio_read(uint64_t a, int sz)
{
    MmioDev *m = mmio_find(a);
    if (m && m->rd) return m->rd(m->ctx, a, sz);
    uint64_t v = sz >= 8 ? ~0ull : (1ull << (8 * sz)) - 1;
    mmio_note("read", a, sz, v);
    return v;
}
static void mmio_write(uint64_t a, int sz, uint64_t v)
{
    MmioDev *m = mmio_find(a);
    if (m && m->wr) { m->wr(m->ctx, a, sz, v); return; }
    mmio_note("write", a, sz, v);
}

/* example module: debug console, port 0xE9 (bochs style). To stderr, which
 * is often a terminal or a log file (the manager's console.log): filtered
 * like COM1 (term_filter.h, SEC-010) and stopped after DEBUGCON_MAX bytes,
 * so a guest cannot fill the host's disk through it. */
#define DEBUGCON_MAX (16u << 20)
static void debugcon_out(void *c, uint16_t p, int sz, uint32_t v)
{
    static TermFilter tf;
    static uint32_t sent;
    (void)c; (void)p; (void)sz;
    if (sent >= DEBUGCON_MAX) return;
    uint8_t ob[TF_SEQ_MAX + 2];
    size_t n = term_filter(&tf, (uint8_t)v, ob);
    if (!n) return;
    sent += (uint32_t)n;
    fwrite(ob, 1, n, stderr);
    if (sent >= DEBUGCON_MAX) fprintf(stderr, "\nvslop: port E9h debug output stopped after %u MB\n", DEBUGCON_MAX >> 20);
}
static void debugcon_register(void) { bus_add_port(0xE9, 0xE9, NULL, debugcon_out, NULL); }

/* ---------------------------------------- PIC (8259), ports 20h/21h, A0h/A1h
 * Stage 2 module, and the only way interrupts reach the guest: devices raise
 * lines with pic_set_irq(), and inject() delivers whatever the PIC has
 * pending at the vector the guest programmed (the built-in BIOS programs
 * 08h and 70h, as a PC BIOS does). Edge-triggered, fully nested, cascade on
 * IR2; no auto-EOI, special mask mode or rotation. vCPU thread only: other
 * threads hand their input to a device's queue and kick() the vCPU. */
typedef struct {
    uint8_t irr, isr, imr;
    int init, icw_idx, icw_n;
    uint8_t vector_base;
    int read_isr;  /* OCW3 read-select: 0 = next command-port read gives IRR, 1 = ISR */
    uint8_t line;  /* current level of each IR input, for edge detection */
} Pic;
static Pic pic_m, pic_s;  /* master (20h/21h), slave (A0h/A1h) */


static void ioapic_isa_irq(int irq, int level);   /* dev_ioapic.h */
static void pic_set_irq(int irq, int level)
{
    ioapic_isa_irq(irq, level);   /* the same line goes to the I/O APIC, if there is one */
    Pic *p = irq < 8 ? &pic_m : &pic_s;
    uint8_t m = (uint8_t)(1u << (irq & 7));
    if (level) { if (!(p->line & m)) p->irr |= m; p->line |= m; }
    else p->line &= (uint8_t)~m;
}
/* highest-priority unmasked request not blocked by one in service, or -1 */
static int pic_top(const Pic *p, uint8_t irr)
{
    uint8_t req = irr & (uint8_t)~p->imr;
    for (int i = 0; i < 8; i++) {
        if (p->isr & (1u << i)) return -1;
        if (req & (1u << i)) return i;
    }
    return -1;
}
static int pic_pending(void)
{
    return pic_top(&pic_m, (uint8_t)(pic_m.irr | (pic_top(&pic_s, pic_s.irr) >= 0 ? 4 : 0))) >= 0;
}
/* end of interrupt, as the BIOS's own handlers send it */
static void pic_eoi(int irq)
{
    if (irq >= 8) { pic_s.isr &= (uint8_t)~(1u << (irq & 7)); irq = 2; }
    pic_m.isr &= (uint8_t)~(1u << irq);
}
/* the CPU's interrupt acknowledge: returns the vector to deliver */
static uint8_t pic_ack(void)
{
    int s = pic_top(&pic_s, pic_s.irr);
    int i = pic_top(&pic_m, (uint8_t)(pic_m.irr | (s >= 0 ? 4 : 0)));
    if (i < 0) return (uint8_t)(pic_m.vector_base + 7);  /* spurious */
    pic_m.isr |= (uint8_t)(1u << i);
    if (i == 2 && s >= 0) {
        pic_s.isr |= (uint8_t)(1u << s); pic_s.irr &= (uint8_t)~(1u << s);
        return (uint8_t)(pic_s.vector_base + s);
    }
    pic_m.irr &= (uint8_t)~(1u << i);
    return (uint8_t)(pic_m.vector_base + i);
}

static void pic_reset(Pic *p)
{
    memset(p, 0, sizeof *p);
    p->imr = 0xFF;  /* real 8259 powers up with every line masked */
}
static uint32_t pic_in(void *ctx, uint16_t port, int sz)
{
    (void)sz;
    Pic *p = (Pic *)ctx;
    if (port & 1) return p->imr;
    return p->read_isr ? p->isr : p->irr;
}
static void pic_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)sz;
    Pic *p = (Pic *)ctx;
    uint8_t val = (uint8_t)v;
    if (port & 1) {
        if (p->init) {
            if (p->icw_idx == 0) p->vector_base = val & 0xF8;  /* ICW2 */
            p->icw_idx++;
            if (p->icw_idx >= p->icw_n) p->init = 0;
            return;
        }
        p->imr = val;  /* OCW1 */
        return;
    }
    if (val & 0x10) {  /* ICW1: starts the init sequence */
        p->init = 1; p->icw_idx = 0;
        /* ICW2 always follows; ICW3 always follows too (both PC PICs are
         * wired cascaded); ICW4 follows only if IC4 (bit 0) is set. */
        p->icw_n = 1 + 1 + (val & 1);
        p->irr = p->isr = 0;
        return;
    }
    if (val & 0x08) {  /* OCW3 */
        if (val & 2) p->read_isr = val & 1;
        return;
    }
    if ((val & 0xE0) == 0x60) p->isr &= (uint8_t)~(1u << (val & 7));        /* specific EOI */
    else if (val & 0x20) for (int i = 0; i < 8; i++)                        /* non-specific EOI */
        if (p->isr & (1u << i)) { p->isr &= (uint8_t)~(1u << i); break; }
}
static void pic_register(Pic *p, uint16_t base)
{
    pic_reset(p);
    bus_add_port(base, (uint16_t)(base + 1), pic_in, pic_out, p);
}

/* ---------------------------------------------- PIT (8254), ports 40h-43h
 * Stage 2 module. Counts down in real time (host_ns()-based)
 * so "programs that read the timer directly" (polling counter 0/2 instead of
 * waiting for an IRQ0 that nothing generates yet) get a correct answer, with
 * no interrupt wiring needed for that to work. Modeled as a free-running
 * periodic countdown for every mode; exact for modes 2/3 (system tick, PC
 * speaker - overwhelmingly the common case) and an approximation for the
 * one-shot modes (0,1,4,5), which don't auto-restart on real hardware the
 * way this always does. BCD mode (command register bit 0) is accepted but
 * ignored; counting is always binary. */
typedef struct {
    uint16_t reload;      /* 0 means 65536, per real 8254 semantics */
    uint8_t rl;           /* 1 = LSB only, 2 = MSB only, 3 = LSB then MSB */
    uint8_t mode;
    uint8_t write_phase;  /* rl==3 writes: 0 = next byte is LSB, 1 = next is MSB */
    uint8_t write_lo;
    uint8_t read_phase;   /* rl==3 reads: 0 = next byte is LSB, 1 = next is MSB */
    int latched;
    uint16_t latch_val;
    uint64_t t0;          /* host_ns() when the count was last (re)loaded */
} Counter;
static Counter pit_ctr[3];
/* host_ns() at which counter 0 next raises IRQ0, 0 = nothing scheduled.
 * Written on the vCPU thread; a platform's timer thread may read it to know
 * when to wake the vCPU loop. */
static volatile uint64_t pit_irq_at;

static uint64_t pit_ticks(const Counter *c)  /* input clock ticks since the count was loaded */
{ return (uint64_t)((double)(host_ns() - c->t0) / 1e9 * 1193182.0); }
static int pit_periodic(const Counter *c) { return (c->mode & 3) >= 2; }  /* modes 2, 3 (and aliases 6, 7) */
static uint64_t pit_period_ns(const Counter *c)
{ return (uint64_t)((double)(c->reload ? c->reload : 65536u) * 1e9 / 1193182.0); }

static uint16_t pit_count(const Counter *c)
{
    uint32_t reload = c->reload ? c->reload : 65536u;
    uint64_t ticks = pit_ticks(c);
    if (!pit_periodic(c)) return (uint16_t)(reload - ticks);  /* one-shot: runs on through zero */
    return (uint16_t)(reload - (ticks % reload));
}
/* Counter 2's output pin, readable at port 61h bit 5. Operating systems time
 * a known interval with it to measure the CPU's clock rate. */
static int pit_out2(void)
{
    const Counter *c = &pit_ctr[2];
    uint32_t reload = c->reload ? c->reload : 65536u;
    uint64_t ticks = pit_ticks(c);
    if ((c->mode & 3) == 3) return (ticks % reload) < (reload + 1) / 2;
    if (c->mode == 0) return ticks >= reload;
    return 1;
}
/* Raise IRQ0 when counter 0's time has come. Called from machine_poll(). */
static void pit_poll(void)
{
    uint64_t at = pit_irq_at, now;
    if (!at || (now = host_ns()) < at) return;
    pic_set_irq(0, 0);
    pic_set_irq(0, 1);
    const Counter *c = &pit_ctr[0];
    if (!pit_periodic(c)) { pit_irq_at = 0; return; }
    /* One tick per call: the PIC holds only one pending IRQ0, and the loop
     * calls again before every guest entry, so missed ticks are made up one
     * at a time - unless we are hopelessly behind, then drop them. */
    uint64_t period = pit_period_ns(c);
    at += period;
    if (now > at + 200000000ULL) at = now + period;
    pit_irq_at = at;
}
static uint32_t pit_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x43) return 0xFF;  /* command register is write-only */
    Counter *c = &pit_ctr[port - 0x40];
    uint16_t v = c->latched ? c->latch_val : pit_count(c);
    uint8_t byte;
    if (c->rl == 2) byte = H8(v);
    else if (c->rl == 1) byte = L8(v);
    else { byte = c->read_phase ? H8(v) : L8(v); c->read_phase ^= 1; }
    if (c->rl != 3 || c->read_phase == 0) c->latched = 0;  /* fully consumed */
    return byte;
}
static void pit_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    if (port == 0x43) {
        int sel = val >> 6;
        if (sel == 3) return;  /* 8254-only read-back command: not implemented */
        Counter *c = &pit_ctr[sel];
        int rl = (val >> 4) & 3;
        if (rl == 0) {  /* latch current count; does not touch rl/mode */
            if (!c->latched) { c->latch_val = pit_count(c); c->latched = 1; c->read_phase = 0; }
            return;
        }
        c->rl = (uint8_t)rl;
        c->mode = (val >> 1) & 7;
        c->write_phase = c->read_phase = 0;
        c->latched = 0;
        if (sel == 0) pit_irq_at = 0;  /* nothing fires until a count is written */
        return;
    }
    Counter *c = &pit_ctr[port - 0x40];
    if (c->rl == 2) c->reload = (uint16_t)(val << 8);
    else if (c->rl == 1) c->reload = val;
    else if (!c->write_phase) { c->write_lo = val; c->write_phase = 1; return; }
    else { c->reload = (uint16_t)((val << 8) | c->write_lo); c->write_phase = 0; }
    c->t0 = host_ns();
    if (c == &pit_ctr[0]) pit_irq_at = c->t0 + pit_period_ns(c);
}
static void pit_init(void)
{
    uint64_t now = host_ns();
    for (int i = 0; i < 3; i++) {
        memset(&pit_ctr[i], 0, sizeof pit_ctr[i]);
        pit_ctr[i].rl = 3;
        pit_ctr[i].t0 = now;
    }
    bus_add_port(0x40, 0x43, pit_in, pit_out, NULL);
}

/* ------------------------------------------------------- port 61h (PC/XT)
 * Stage 2 module. Bit 0 = PIT channel 2 gate, bit 1 = speaker data enable
 * (both just stored, no audio output exists to drive). Bit 4 = DRAM refresh
 * toggle, which flips roughly every 15us on real hardware; some old DOS
 * programs busy-loop on it as a crude timing source instead of the PIT.
 * Speaker-output-state readback bits vary across chipset generations and
 * aren't confidently implemented here - unwritten bits just echo back
 * whatever was last written. */
static uint8_t port61;
static uint64_t port61_t0;
static uint64_t port61_read_at;  /* host_ns() of the last read: a guest polling this port is timing something */

static uint32_t port61_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)port; (void)sz;
    port61_read_at = host_ns();
    double secs = (double)(port61_read_at - port61_t0) / 1e9;
    uint64_t toggles = (uint64_t)(secs / 15e-6);
    uint8_t refresh = (toggles & 1) ? 0x10 : 0;
    return (uint8_t)((port61 & ~0x30u) | refresh | (pit_out2() ? 0x20 : 0));
}
static void port61_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)port; (void)sz;
    port61 = (uint8_t)v;
}
static void port61_init(void)
{
    port61_t0 = host_ns();
    bus_add_port(0x61, 0x61, port61_in, port61_out, NULL);
}

/* ------------------------------------------------------- CMOS/RTC, ports 70h/71h
 * Stage 2 module. 128-byte NVRAM (MC146818-compatible baseline), index/data
 * port pair. The RTC date/time fields (00h,02h,04h,06h-09h) are computed
 * fresh from the host clock on every read rather than stored - same policy
 * as int1a()'s existing time handling elsewhere in this file: the host
 * clock is authoritative and not actually settable from the guest, so
 * writes to those offsets are accepted (so guest code doesn't choke on a
 * failing I/O write) but silently don't stick. Status B's BCD/binary (bit
 * 2) and 24h/12h (bit 1) mode bits are honored since guest RTC drivers
 * commonly check them. Update-in-progress (status A bit 7) always reads
 * as clear: every read is computed atomically from host_time(), so
 * there's no tearing for a guest to need to avoid. The 0x2E/0x2F checksum
 * is computed correctly over 0x10-0x2D but nothing on the host side
 * validates it; it exists so guest code that *does* check it sees something
 * consistent rather than garbage.
 *
 * Interrupts (IRQ 8): the periodic interrupt at status A's rate (PIE), the
 * update-ended interrupt once a second (UIE) and an alarm whose fields are
 * all "don't care" (AIE), with their flags in status C (read clears them
 * and drops IRQ 8). Status A's update-in-progress bit is set for the last
 * 244 us of each second. Windows, with no HPET, times its clocks with these;
 * without them its kernel waited forever (owner's Windows 11 test,
 * 2026-12-16). Seconds here follow host_ns(), not the wall clock's second
 * boundary. */
static uint8_t cmos[128];
static uint8_t cmos_idx;
static uint64_t rtc_per_next, rtc_upd_next;   /* host_ns() of the next periodic / update event, 0 = none */
static volatile uint64_t rtc_irq_at;          /* host_ns() at which IRQ 8 is next due, 0 = nothing scheduled */

static uint64_t rtc_period_ns(void)
{
    int rate = cmos[0x0A] & 0x0F;
    if (!rate || ((cmos[0x0A] >> 4) & 7) != 2) return 0;   /* off, or the divider not at 32.768 kHz */
    if (rate < 3) rate += 7;
    return (1000000000ULL << (rate - 1)) / 32768;
}
/* bring status C up to now and raise IRQ 8 if an enabled flag is set */
static void rtc_poll(void)
{
    uint64_t now = host_ns(), per = rtc_period_ns();
    if (!per) rtc_per_next = 0;
    else {
        if (!rtc_per_next) rtc_per_next = now + per;
        if (now >= rtc_per_next) {
            cmos[0x0C] |= 0x40;
            rtc_per_next += per * ((now - rtc_per_next) / per + 1);
        }
    }
    if (!rtc_upd_next) rtc_upd_next = (now / 1000000000ULL + 1) * 1000000000ULL;
    if (now >= rtc_upd_next && !(cmos[0x0B] & 0x80)) {
        cmos[0x0C] |= 0x10;
        if (cmos[0x01] >= 0xC0 && cmos[0x03] >= 0xC0 && cmos[0x05] >= 0xC0) cmos[0x0C] |= 0x20;
        rtc_upd_next = (now / 1000000000ULL + 1) * 1000000000ULL;
    }
    if ((cmos[0x0C] & cmos[0x0B] & 0x70) && !(cmos[0x0C] & 0x80)) {
        cmos[0x0C] |= 0x80;
        pic_set_irq(8, 1);
    }
    uint64_t at = 0;
    if ((cmos[0x0B] & 0x40) && rtc_per_next) at = rtc_per_next;
    if ((cmos[0x0B] & 0x30) && (!at || rtc_upd_next < at)) at = rtc_upd_next;
    rtc_irq_at = at;
}
/* the earliest timer interrupt due, PIT or RTC: platform layers sleep until it */
static uint64_t timer_next_at(void)
{
    uint64_t a = pit_irq_at, b = rtc_irq_at;
    return !a ? b : !b ? a : a < b ? a : b;
}

static uint32_t cmos_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x70) return 0xFF;  /* index register is conventionally write-only */
    uint8_t idx = cmos_idx & 0x7F;
    switch (idx) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x07: case 0x08: case 0x09: {
        HostTime t;
        host_time(&t);
        int bcd_mode = !(cmos[0x0B] & 4);  /* status B bit 2: 0 = BCD, 1 = binary */
        int h24 = cmos[0x0B] & 2;          /* status B bit 1: 24-hour mode */
        int val;
        switch (idx) {
        case 0x00: val = t.sec; break;
        case 0x02: val = t.min; break;
        case 0x04: val = h24 ? t.hour : (t.hour % 12 ? t.hour % 12 : 12); break;
        case 0x06: val = t.dow + 1; break;
        case 0x07: val = t.day; break;
        case 0x08: val = t.month; break;
        default:   val = t.year % 100; break;  /* 0x09 */
        }
        return bcd_mode ? bcd(val) : (uint8_t)val;
    }
    case 0x0A: {
        uint64_t ns = host_ns() % 1000000000ULL;
        return (uint8_t)((cmos[idx] & 0x7F) | (ns >= 1000000000ULL - 244000 && !(cmos[0x0B] & 0x80) ? 0x80 : 0));
    }
    case 0x0C: {
        rtc_poll();
        uint8_t v = cmos[0x0C];
        cmos[0x0C] = 0;
        pic_set_irq(8, 0);
        rtc_poll();   /* reschedule */
        return v;
    }
    default: return cmos[idx];
    }
}
static void cmos_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    if (port == 0x70) { cmos_idx = (uint8_t)v; return; }
    uint8_t idx = cmos_idx & 0x7F;
    if (idx == 0x0C || idx == 0x0D) return;   /* status C and D are read-only (D: "valid RAM and time") */
    cmos[idx] = (uint8_t)v;  /* writes to the RTC fields don't stick, see above */
    if (idx == 0x0A) rtc_per_next = 0;   /* new rate: restart the periodic timer */
    if (idx == 0x0A || idx == 0x0B) rtc_poll();
}
static void cmos_register(void)
{
    memset(cmos, 0, sizeof cmos);
    cmos[0x0A] = 0x26;  /* status A: conventional default divider/rate */
    cmos[0x0B] = 0x02;  /* status B: 24-hour mode, BCD data mode */
    cmos[0x0D] = 0x80;  /* status D: battery/CMOS data valid */
    cmos_idx = 0;
    rtc_per_next = rtc_upd_next = 0;
    rtc_irq_at = 0;
    bus_add_port(0x70, 0x71, cmos_in, cmos_out, NULL);
}

/* ------------------------------------------------------- i8042, ports 60h/64h
 * Stage 2 module: the keyboard controller, with a keyboard and a PS/2 mouse
 * behind it. Every byte for the guest - a scan code, a reply to a command -
 * waits in a short queue, moves into the one-byte output buffer when that is
 * free, and raises IRQ1 (keyboard) or IRQ12 (mouse) if the command byte
 * enables it. That is how both DOS and Linux expect to receive keys.
 *
 * Keys come from the platform as BIOS key words (scan code << 8 | ASCII)
 * through kbd_push(). Each becomes a make code and a break code (scan code
 * set 1, which is what a PC controller delivers with translation on). The
 * BIOS's own INT 09h handler (int09() below) puts the key word into the BIOS
 * keyboard buffer when it reads the make code, so a program that takes over
 * INT 09h sees the same scan codes it would on a real PC, and DOS still gets
 * exact characters without the BIOS translating scan codes itself.
 *
 * The keyboard and mouse answer the commands drivers send while probing
 * (reset, identify, set LEDs/rate/scan set, enable/disable) with the replies a
 * real device gives. The mouse reports no movement through this path: DOS
 * gets mouse packets through INT 15h/C2 instead (see the mouse section). The
 * reset line (command FEh, or the output port's bit 0) resets the machine. */
typedef struct { uint8_t b; uint8_t aux; uint8_t has_key; uint16_t key; } KbdByte;
static KbdByte i8042_q[16];                  /* replies to commands, ahead of keys */
static int i8042_qn;
static KbdByte i8042_out;                    /* the output buffer */
static int i8042_obf, i8042_last_cmd, i8042_pending, i8042_dev_arg;
static uint8_t i8042_cmdbyte, i8042_outport;
static uint16_t kbd_last_key;                /* key word of the make code the guest last read */
static int kbd_last_valid;
static int kbd_e0_pending;                   /* last scan code int09() saw was E0 (extended prefix) */

static KbdByte kq[128];                      /* keys from the host; any thread */
static unsigned kq_r, kq_w;

static void i8042_irq(void)
{
    pic_set_irq(1, i8042_obf && !i8042_out.aux && (i8042_cmdbyte & 1));
    pic_set_irq(12, i8042_obf && i8042_out.aux && (i8042_cmdbyte & 2));
}
static void i8042_reply(uint8_t b, int aux)
{
    if (i8042_qn < 16) { KbdByte k = { b, (uint8_t)aux, 0, 0 }; i8042_q[i8042_qn++] = k; }
}
/* Move the next waiting byte into the output buffer. vCPU thread only. */
static void i8042_fill(void)
{
    if (i8042_obf) return;
    if (i8042_qn) {
        i8042_out = i8042_q[0];
        memmove(i8042_q, i8042_q + 1, (size_t)(--i8042_qn) * sizeof *i8042_q);
    } else {
        if (i8042_cmdbyte & 0x10) return;    /* keyboard disabled */
        LOCK();
        int have = kq_r != kq_w;
        if (have) i8042_out = kq[kq_r++ % 128];
        UNLOCK();
        if (!have) return;
    }
    i8042_obf = 1;
    i8042_irq();
}

/* Host -> guest keyboard. Any thread. */
/* The modifier a key word implies: a guest that decodes scan codes itself
 * (Linux) must see Shift held for 'A' or '|', and Ctrl for Ctrl+C. Returns
 * the modifier's make code, or 0. */
static uint8_t kbd_modifier(uint16_t key)
{
    uint8_t sc = H8(key), c = L8(key);
    if (!sc) return 0;
    if (c >= 'A' && c <= 'Z') return 0x2A;                       /* left Shift */
    if (c && strchr("!@#$%^&*()_+{}:\"~|<>?", c)) return 0x2A;
    if (c >= 1 && c <= 26 && sc != 0x0E && sc != 0x0F && sc != 0x1C) return 0x1D;  /* Ctrl, not BS/Tab/Enter */
    return 0;
}
static int usb_kbd_take(uint16_t key);   /* dev_xhci.h */
static const char SC_PLAIN[] = "\1\0331234567890-=\b\tqwertyuiop[]\r\1asdfghjkl;'`\1\\zxcvbnm,./\1*\1 ";
static const char SC_SHIFT[] = "\1\033!@#$%^&*()_+\b\tQWERTYUIOP{}\r\1ASDFGHJKL:\"~\1|ZXCVBNM<>?\1*\1 ";

/* A character as a BIOS key word (scan code << 8 | ASCII), US layout: what
 * -keys and paste-by-typing send. */
MAYBE_UNUSED static uint16_t key_from_char(uint8_t c)
{
    if (c == '\n') c = '\r';
    if (c == 0x7F) c = 8;
    if (c != 1)
        for (int sc = 1; sc < (int)sizeof SC_PLAIN - 1; sc++)
            if ((uint8_t)SC_PLAIN[sc] == c || (uint8_t)SC_SHIFT[sc] == c) return (uint16_t)((sc << 8) | c);
    if (c >= 1 && c <= 26)  /* Ctrl+letter: that letter's scan code, control character as ASCII */
        for (int sc = 1; sc < (int)sizeof SC_PLAIN - 1; sc++)
            if (SC_PLAIN[sc] == (char)('a' + c - 1)) return (uint16_t)((sc << 8) | c);
    return c;  /* no scan code known; ASCII alone still works for most software */
}

static void kbd_push(uint16_t key)
{
    if (usb_kbd_take(key)) return;           /* the guest is reading the USB keyboard */
    uint8_t sc = H8(key), mod = kbd_modifier(key);
    LOCK();
    if (kq_w - kq_r <= 124) {
        KbdByte mk = { sc, 0, 1, key }, br = { (uint8_t)(sc | 0x80), 0, 0, 0 };
        KbdByte mm = { mod, 0, 0, 0 }, mb = { (uint8_t)(mod | 0x80), 0, 0, 0 };
        if (mod) kq[kq_w++ % 128] = mm;
        kq[kq_w++ % 128] = mk;
        if (sc) kq[kq_w++ % 128] = br;
        if (mod) kq[kq_w++ % 128] = mb;
    }
    UNLOCK();
    kick();
}

/* Host -> guest keyboard, one real key event: the make or break scan code
 * (set 1, E0 prefix for extended keys) exactly as the host keyboard sent it,
 * with `key` - the BIOS key word, 0 for none - riding on a make code for
 * INT 09h. Modifiers come as their own events, so a guest that decodes scan
 * codes (Windows, Linux) sees Shift+F10 or Ctrl+Alt+Del as typed. Any thread. */
MAYBE_UNUSED static void kbd_raw(uint8_t sc, int ext, int down, uint16_t key)
{
    LOCK();
    if (kq_w - kq_r <= 125) {
        if (ext) { KbdByte e = { 0xE0, 0, 0, 0 }; kq[kq_w++ % 128] = e; }
        KbdByte b = { (uint8_t)(down ? sc & 0x7F : sc | 0x80), 0, (uint8_t)(down && key), down ? key : 0 };
        kq[kq_w++ % 128] = b;
    }
    UNLOCK();
    kick();
}

/* ------------------------------------------ typing text for a layout
 * -kbd LAYOUT: the keyboard layout the guest is set to, so that text typed
 * into it (Ctrl+Shift+V, the control port's "keys") comes out as written.
 * us (default: the BIOS key words above, unchanged) or fi (Finnish and
 * Swedish, as Windows and Linux lay them out). A character is a key - its
 * set 1 make code, i.e. its place on a PC keyboard - with Shift and/or
 * AltGr held, and for a dead key a Space after it. */
static int g_kbd_fi;
#define KT_SHIFT 1
#define KT_ALTGR 2
#define KT_DEAD  4
typedef struct { uint16_t ch; uint8_t sc, how; } KbdType;
static const KbdType KBD_FI[] = {
    { 0xA7, 0x29, 0 }, { 0xBD, 0x29, KT_SHIFT },                                  /* section, half */
    { '!', 0x02, KT_SHIFT }, { '"', 0x03, KT_SHIFT }, { '#', 0x04, KT_SHIFT }, { 0xA4, 0x05, KT_SHIFT },
    { '%', 0x06, KT_SHIFT }, { '&', 0x07, KT_SHIFT }, { '/', 0x08, KT_SHIFT }, { '(', 0x09, KT_SHIFT },
    { ')', 0x0A, KT_SHIFT }, { '=', 0x0B, KT_SHIFT },
    { '@', 0x03, KT_ALTGR }, { 0xA3, 0x04, KT_ALTGR }, { '$', 0x05, KT_ALTGR }, { '{', 0x08, KT_ALTGR },
    { '[', 0x09, KT_ALTGR }, { ']', 0x0A, KT_ALTGR }, { '}', 0x0B, KT_ALTGR },
    { '+', 0x0C, 0 }, { '?', 0x0C, KT_SHIFT }, { '\\', 0x0C, KT_ALTGR },
    { 0xB4, 0x0D, KT_DEAD }, { '`', 0x0D, KT_SHIFT | KT_DEAD },                   /* acute, grave */
    { 0xE5, 0x1A, 0 }, { 0xC5, 0x1A, KT_SHIFT },                                  /* a ring */
    { 0xA8, 0x1B, KT_DEAD }, { '^', 0x1B, KT_SHIFT | KT_DEAD }, { '~', 0x1B, KT_ALTGR | KT_DEAD },
    { 0xF6, 0x27, 0 }, { 0xD6, 0x27, KT_SHIFT }, { 0xE4, 0x28, 0 }, { 0xC4, 0x28, KT_SHIFT },   /* o, a umlaut */
    { '\'', 0x2B, 0 }, { '*', 0x2B, KT_SHIFT },
    { '<', 0x56, 0 }, { '>', 0x56, KT_SHIFT }, { '|', 0x56, KT_ALTGR },
    { ',', 0x33, 0 }, { ';', 0x33, KT_SHIFT }, { '.', 0x34, 0 }, { ':', 0x34, KT_SHIFT },
    { '-', 0x35, 0 }, { '_', 0x35, KT_SHIFT },
    { 0x20AC, 0x12, KT_ALTGR }, { 0xB5, 0x32, KT_ALTGR },                         /* euro, micro */
};
/* The key for a character in the -kbd layout. 1 = it can be typed. */
static int kbd_type_find(uint32_t ch, uint8_t *sc, uint8_t *how)
{
    if (!g_kbd_fi || ch == '\n' || ch == '\r' || ch == 27 || ch == '\t' || ch == ' ' || ch == 8 || (ch >= '0' && ch <= '9') ||
        (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
        if (ch >= 0x80) return 0;
        uint16_t k = key_from_char((uint8_t)ch);
        *sc = H8(k);
        *how = kbd_modifier(k) == 0x2A ? KT_SHIFT : 0;
        return *sc != 0;
    }
    for (size_t i = 0; i < sizeof KBD_FI / sizeof KBD_FI[0]; i++)
        if (KBD_FI[i].ch == ch) { *sc = KBD_FI[i].sc; *how = KBD_FI[i].how; return 1; }
    return 0;
}
MAYBE_UNUSED static int kbd_can_type(uint32_t ch) { uint8_t s, h; return kbd_type_find(ch, &s, &h); }

static int g_usb;                                        /* -usb (declared again below) */
static int usb_kbd_active(void);                         /* dev_xhci.h */
static void usb_kbd_scan(uint8_t sc, int ext, int down); /* usb_hid.h */
static void kbd_type_ev(int usb, uint8_t sc, int ext, int down, uint16_t key)
{
    if (usb) usb_kbd_scan(sc, ext, down);
    else kbd_raw(sc, ext, down, key);
}
/* Type one character, as the -kbd layout needs it. 1 = typed. Any thread. */
MAYBE_UNUSED static int kbd_type_char(uint32_t ch)
{
    uint8_t sc, how;
    if (!kbd_type_find(ch, &sc, &how)) return 0;
    if (!g_kbd_fi) { kbd_push(key_from_char((uint8_t)ch)); return 1; }   /* us: as before */
    uint16_t key = ch < 0x80 ? key_from_char((uint8_t)ch) : 0;       /* for the BIOS: ASCII only */
    int usb = g_usb && usb_kbd_active();
    if (how & KT_SHIFT) kbd_type_ev(usb, 0x2A, 0, 1, 0);
    if (how & KT_ALTGR) kbd_type_ev(usb, 0x38, 1, 1, 0);             /* right Alt */
    kbd_type_ev(usb, sc, 0, 1, key);
    kbd_type_ev(usb, sc, 0, 0, 0);
    if (how & KT_ALTGR) kbd_type_ev(usb, 0x38, 1, 0, 0);
    if (how & KT_SHIFT) kbd_type_ev(usb, 0x2A, 0, 0, 0);
    if (how & KT_DEAD) { kbd_type_ev(usb, 0x39, 0, 1, 0x3920); kbd_type_ev(usb, 0x39, 0, 0, 0); }
    return 1;
}
/* One character from UTF-8: its length (1 for a bad byte, which gives
 * U+FFFD). n >= 1. */
MAYBE_UNUSED static size_t utf8_next(const uint8_t *s, size_t n, uint32_t *cp)
{
    uint8_t b = s[0];
    size_t len = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
    if (len == 1) { *cp = b; return 1; }
    if (!len || len > n) { *cp = 0xFFFD; return 1; }
    uint32_t v = b & (0x7F >> len);
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        v = v << 6 | (s[i] & 0x3F);
    }
    static const uint32_t min[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    *cp = v < min[len] || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF) ? 0xFFFD : v;
    return len;
}

static void kick(void);   /* platform: wake the vCPU loop */
/* Keys still waiting for the guest (PS/2 bytes, USB reports): paste-by-
 * typing waits while there are many. */
static int usb_kbd_pending(void);
MAYBE_UNUSED static int kbd_backlog(void)
{
    LOCK();
    int n = (int)(kq_w - kq_r);
    UNLOCK();
    return n + 3 * usb_kbd_pending();
}

static uint32_t i8042_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x60) {
        /* Reading empties the buffer; reading again returns the same byte,
         * as on real hardware (a hooked INT 09h often reads, then chains). */
        if (i8042_obf) {
            i8042_obf = 0;
            kbd_last_valid = i8042_out.has_key;
            kbd_last_key = i8042_out.key;
            i8042_irq();
            /* More bytes waiting (a key's break code, a modifier): get the
             * vCPU loop to hand over the next one now. On WHP an idle CPU 0
             * can stay halted inside the hypervisor; without this a key's
             * release could arrive late enough for the guest to auto-repeat. */
            if (i8042_qn || kq_r != kq_w) kick();
        }
        return i8042_out.b;
    }
    uint8_t st = 0x14;                         /* bit 4: keyboard not inhibited; bit 2: self-test passed */
    if (i8042_obf) st |= 0x01;
    if (i8042_obf && i8042_out.aux) st |= 0x20;
    if (i8042_last_cmd) st |= 0x08;
    return st;
}
/* A byte the guest wrote to port 60h for the keyboard or the mouse. */
static void i8042_device(uint8_t v, int aux)
{
    if (i8042_dev_arg) { i8042_dev_arg = 0; i8042_reply(0xFA, aux); return; }  /* argument of the last command */
    i8042_reply(0xFA, aux);
    switch (v) {
    case 0xFF:                                  /* reset: self-test passed (+ mouse ID) */
        i8042_reply(0xAA, aux);
        if (aux) i8042_reply(0x00, 1);
        break;
    case 0xF2:                                  /* identify: MF2 keyboard / standard mouse */
        if (aux) i8042_reply(0x00, 1);
        else { i8042_reply(0xAB, 0); i8042_reply(0x41, 0); }   /* 41h: as seen through translation */
        break;
    case 0xE9:                                  /* mouse status: stream mode, 100 samples/s */
        if (aux) { i8042_reply(0x00, 1); i8042_reply(0x02, 1); i8042_reply(0x64, 1); }
        break;
    case 0xEB:                                  /* mouse: read data, nothing moved */
        if (aux) { i8042_reply(0x08, 1); i8042_reply(0x00, 1); i8042_reply(0x00, 1); }
        break;
    case 0xED: case 0xF3: case 0xF0:            /* keyboard LEDs / typematic / scan set: one argument byte */
        if (!aux) i8042_dev_arg = 1;
        break;
    case 0xE8:                                  /* mouse resolution / sample rate: one argument byte */
        if (aux) i8042_dev_arg = 1;
        break;
    default: break;                             /* enable, disable, defaults, scaling: ACK only */
    }
}
static void i8042_out_fn(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    if (port == 0x60) {
        i8042_last_cmd = 0;
        int p = i8042_pending;
        i8042_pending = 0;
        switch (p) {
        case 1: i8042_cmdbyte = val; i8042_irq(); break;                         /* command byte */
        case 2: i8042_outport = val; if (!(val & 1)) ATOM_XCHG(&g_reset, 1); break;  /* output port */
        case 3: i8042_reply(val, 0); break;                                       /* echo as keyboard data */
        case 4: i8042_reply(val, 1); break;                                       /* echo as mouse data */
        case 5: i8042_device(val, 1); break;                                      /* to the mouse */
        default: i8042_device(val, 0); break;                                     /* to the keyboard */
        }
        i8042_fill();
        return;
    }
    i8042_last_cmd = 1;
    switch (val) {
    case 0x20: i8042_reply(i8042_cmdbyte, 0); break;               /* read command byte */
    case 0x60: i8042_pending = 1; break;                            /* write command byte next */
    case 0xA7: i8042_cmdbyte |= 0x20; break;                        /* disable mouse port */
    case 0xA8: i8042_cmdbyte &= (uint8_t)~0x20; break;              /* enable mouse port */
    case 0xA9: i8042_reply(0x00, 0); break;                         /* test mouse port: no error */
    case 0xAA: i8042_reply(0x55, 0); break;                         /* controller self-test: passed */
    case 0xAB: i8042_reply(0x00, 0); break;                         /* test keyboard interface: no error */
    case 0xAD: i8042_cmdbyte |= 0x10; break;                        /* disable keyboard */
    case 0xAE: i8042_cmdbyte &= (uint8_t)~0x10; break;              /* enable keyboard */
    case 0xD0: i8042_reply(i8042_outport, 0); break;                /* read output port */
    case 0xD1: i8042_pending = 2; break;                            /* write output port next */
    case 0xD2: i8042_pending = 3; break;                            /* next data byte comes back as keyboard input */
    case 0xD3: i8042_pending = 4; break;                            /* ... as mouse input */
    case 0xD4: i8042_pending = 5; break;                            /* next data byte goes to the mouse */
    case 0xFE: ATOM_XCHG(&g_reset, 1); break;                       /* pulse the reset line: how a PC OS reboots */
    default: break;
    }
    i8042_fill();
}
static void i8042_reset(void)
{
    i8042_qn = 0; i8042_obf = 0; i8042_last_cmd = i8042_pending = i8042_dev_arg = 0;
    memset(&i8042_out, 0, sizeof i8042_out);
    i8042_cmdbyte = 0x45;  /* keyboard interrupt on, system flag, translation on */
    i8042_outport = 0x03;  /* bit 0 = 1: reset line not asserted; bit 1: A20 on */
    kbd_last_valid = 0;
    LOCK(); kq_r = kq_w = 0; UNLOCK();
}
static void i8042_register(void)
{
    i8042_reset();
    bus_add_port(0x60, 0x60, i8042_in, i8042_out_fn, NULL);
    bus_add_port(0x64, 0x64, i8042_in, i8042_out_fn, NULL);
}

/* ---------------------------------------------- 16550 UART, COM1 (3F8h-3FFh)
 * Stage 2 module. Transmit is instant: a byte written to THR goes straight
 * to com1_tx (stderr unless the platform points it elsewhere), so the
 * transmitter always reads as empty. Receive: the platform hands bytes to
 * com1_push(), the guest reads them from RBR. With the PIC live (a directly
 * booted kernel), receive-data and transmitter-empty interrupts are raised on
 * IRQ4, gated by MCR's OUT2 bit as on a PC; a BIOS guest gets no serial
 * interrupts and can only poll. The FIFO is reported present (IIR bits 6-7)
 * so drivers identify a 16550A, loopback mode reflects MCR into MSR because
 * drivers probe with it, and outside loopback MSR reports carrier, DSR and
 * CTS so the far end always looks connected. Baud rate divisor and line
 * format are stored and read back but mean nothing.
 * A transmit sink that can fill up (serial_tcp.h, -serial tcp:) sets
 * com1_tx_room: while it returns 0 the transmitter reads as busy (LSR THRE
 * and TEMT clear), so a driver waits as on a slow line, and the sink calls
 * com1_tx_resume() once it has room, which raises the transmitter-empty
 * interrupt the guest was owed. */
typedef struct {
    uint8_t ier, lcr, mcr, scr, dll, dlm, fcr;
    int thr_ipending;          /* "transmitter empty" interrupt condition not yet seen by the guest */
    int tx_held;               /* ... owed, but the sink is full: raised by com1_tx_resume() */
    uint8_t rx[1024];          /* bytes from the host waiting to be read */
    unsigned rx_r, rx_w;       /* free-running; index is % sizeof rx */
} Uart;
static Uart com1;
static void com1_tx_stderr(uint8_t c) { fputc(c, stderr); }
static void (*com1_tx)(uint8_t) = com1_tx_stderr;
static int (*com1_tx_room)(void);  /* NULL: the sink always has room */
static int com1_thre(void) { return !com1_tx_room || com1_tx_room(); }
/* The transmitter is empty: interrupt now if the sink has room, else later. */
static void com1_thr_empty(void)
{
    if (com1_thre()) com1.thr_ipending = 1;
    else com1.tx_held = 1;
}

/* Host -> guest. May be called from any thread; the interrupt follows at the
 * vCPU loop's next machine_poll(). Returns 0 if the buffer is full. */
static int com1_push(uint8_t c)
{
    LOCK();
    int ok = com1.rx_w - com1.rx_r < sizeof com1.rx;
    if (ok) com1.rx[com1.rx_w++ % sizeof com1.rx] = c;
    UNLOCK();
    if (ok) kick();
    return ok;
}
static int com1_rx_ready(void) { LOCK(); int n = com1.rx_w != com1.rx_r; UNLOCK(); return n; }
/* The sink has room again (any thread). */
MAYBE_UNUSED static void com1_tx_resume(void)
{
    LOCK();
    int was = com1.tx_held;
    if (was) { com1.tx_held = 0; com1.thr_ipending = 1; }
    UNLOCK();
    if (was) kick();
}
static uint8_t com_iir(void)
{
    if ((com1.ier & 1) && com1_rx_ready()) return 0x04;
    if ((com1.ier & 2) && com1.thr_ipending) return 0x02;
    return 0x01;  /* nothing pending */
}
static void com_irq(void)
{
    pic_set_irq(4, (com1.mcr & 0x08) && com_iir() != 0x01);
}
static uint32_t com_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    switch (port - 0x3F8) {
    case 0: {
        if (com1.lcr & 0x80) return com1.dll;
        uint8_t c = 0;
        LOCK();
        if (com1.rx_w != com1.rx_r) c = com1.rx[com1.rx_r++ % sizeof com1.rx];
        UNLOCK();
        com_irq();
        return c; }
    case 1: return (com1.lcr & 0x80) ? com1.dlm : com1.ier;
    case 2: {
        uint8_t v = com_iir();
        if (v == 0x02) { com1.thr_ipending = 0; com_irq(); }  /* reading it acknowledges it */
        return (uint8_t)(v | ((com1.fcr & 1) ? 0xC0 : 0)); }
    case 3: return com1.lcr;
    case 4: return com1.mcr;
    case 5: return (uint8_t)((com1_thre() ? 0x60 : 0) | (com1_rx_ready() ? 1 : 0));   /* THRE+TEMT, DR when data waits */
    case 6:
        if (com1.mcr & 0x10)   /* loopback: DTR->DSR, RTS->CTS, OUT1->RI, OUT2->DCD */
            return (uint8_t)(((com1.mcr & 0x0C) << 4) | ((com1.mcr & 0x02) << 3) | ((com1.mcr & 0x01) << 5));
        return 0xB0;           /* DCD, DSR, CTS */
    case 7: return com1.scr;
    default: return 0xFF;
    }
}
static void com_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    switch (port - 0x3F8) {
    case 0:
        if (com1.lcr & 0x80) { com1.dll = val; return; }
        if (!(com1.mcr & 0x10)) com1_tx(val);
        com1_thr_empty();         /* sent at once, so the transmitter is empty again */
        com_irq();
        return;
    case 1:
        if (com1.lcr & 0x80) { com1.dlm = val; return; }
        if ((val & 2) && !(com1.ier & 2)) com1_thr_empty();  /* enabling it while empty raises it */
        com1.ier = val & 0x0F;
        com_irq();
        return;
    case 2:
        com1.fcr = val & 0xC9;
        if (val & 0x02) { LOCK(); com1.rx_r = com1.rx_w; UNLOCK(); }  /* clear receive FIFO */
        com_irq();
        return;
    case 3: com1.lcr = val; return;
    case 4: com1.mcr = val & 0x1F; com_irq(); return;
    case 5: case 6: return;   /* LSR/MSR are read-only on real hardware */
    case 7: com1.scr = val; return;
    default: return;
    }
}
static void com1_register(void)
{
    memset(&com1, 0, sizeof com1);
    bus_add_port(0x3F8, 0x3FF, com_in, com_out, NULL);
}

static void pci_register(void);   /* dev_pci.h */
static void ata_register(void);   /* dev_ata.h */
static void ahci_register(void);  /* dev_ahci.h */
static void crtc_register(void);  /* video section */
static void ioapic_register(void); /* dev_ioapic.h */
static void vga_register(void);    /* dev_vga.h */
static void e1k_register(void);    /* dev_e1000e.h */

/* Call after the disk images are opened: the IDE controller attaches them. */
static void fwcfg_register(void);
static void xhci_register(void);   /* dev_xhci.h, with -usb */
static void tpm_register(void);    /* dev_tpm.h, with -tpm */
static void virtiofs_register(void); /* dev_virtiofs.h, with -share */
static void virtio_gpu_register(void); /* dev_virtio_gpu.h, with -vga virtio */
static void virtio_net_register(void); /* dev_virtio_net.h, with -net user,model=virtio */
static int g_usb;                  /* -usb: xHCI controller with a USB tablet and keyboard */
static void legacy_devices_register(void)
{
    debug_load();
    pic_register(&pic_m, 0x20);
    pic_register(&pic_s, 0xA0);
    pit_init();
    port61_init();
    cmos_register();
    i8042_register();
    com1_register();
    vga_register();     /* PCI 00:02.0, before pci_register() creates the functions */
    virtio_gpu_register(); /* -vga virtio: the same function as virtio-vga */
    pci_register();
    ata_register();
    ahci_register();
    crtc_register();
    ioapic_register();
    fwcfg_register();   /* only with -bios */
    e1k_register();     /* only with -net user */
    virtio_net_register(); /* -net user,model=virtio: in the e1000e's place */
    if (g_usb) xhci_register();
    tpm_register();     /* only with -tpm */
    virtiofs_register(); /* one device per -share */
}

/* ------------------------------------------------------------- registers */
typedef struct Regs {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, rip, rfl;
    SegReg es, cs, ss, ds;
} Regs;

static void set_seg(SegReg *s, uint16_t sel)
{ s->Selector = sel; s->Base = (uint64_t)sel << 4; }

static void push16(Regs *r, uint16_t v)
{
    uint16_t sp = (uint16_t)r->rsp - 2;
    SETW(r->rsp, sp);
    wr16(((uint32_t)r->ss.Selector << 4) + sp, v);
}
/* edit the FLAGS image that IRET will restore */
static void stk_flags(Regs *r, uint16_t set, uint16_t clr)
{
    uint32_t a = ((uint32_t)r->ss.Selector << 4) + (uint16_t)(r->rsp + 4);
    wr16(a, (uint16_t)((rd16(a) & ~clr) | set));
}
#define CF_SET(r) stk_flags(r, 1, 0)
#define CF_CLR(r) stk_flags(r, 0, 1)
#define ZF(r, on) do { if (on) stk_flags(r, 0x40, 0); else stk_flags(r, 0, 0x40); } while (0)

/* ------------------------------------------------ interrupt injection */
/* Deliver the PIC's highest-priority request if the CPU can take it now,
 * else ask the hypervisor for an exit as soon as it can. vCPU thread. */
static void inject(void)
{
    if (!pic_pending()) return;
    if (hv_intr_ready()) hv_intr_inject(pic_ack());
    else hv_intr_window();
}

/* push an INT frame and enter guest vector `vec`, returning to F000:retoff */
static void guest_int(Regs *r, int vec, uint16_t retoff)
{
    push16(r, (uint16_t)r->rfl);
    push16(r, 0xF000);
    push16(r, retoff);
    uint32_t t = rd32((uint32_t)vec * 4);
    r->rip = t & 0xFFFF;
    set_seg(&r->cs, (uint16_t)(t >> 16));
    r->rfl &= ~0x300ULL;
}

/* ------------------------------------------------------------------ video */
static int vga_mode = 3;
static uint8_t dac[256][3];  /* 6-bit */
static uint8_t blink_on = 1;
static const uint8_t EGA[16][3] = {
    {0,0,0},{0,0,170},{0,170,0},{0,170,170},{170,0,0},{170,0,170},{170,85,0},{170,170,170},
    {85,85,85},{85,85,255},{85,255,85},{85,255,255},{255,85,85},{255,85,255},{255,255,85},{255,255,255} };

static uint16_t *vram(void) { return (uint16_t *)gpa_fixed(0xB8000, 0x8000); }
static void get_cur(int *row, int *col) { *col = rd8(0x450); *row = rd8(0x451); }

/* VGA CRT controller, ports 3D4h/3D5h, and input status at 3DAh: only what
 * a text console programs directly - the display start address (an OS
 * scrolls by moving it) and the cursor position. Everything else is stored
 * and read back. The displays draw through disp_cell()/disp_cursor(). */
static uint8_t crtc_idx, crtc[0x19];
static int crtc_cursor_set;            /* the guest moved the cursor itself, not through INT 10h */
static int crtc_shape_set;             /* ... or set its shape (0Ah/0Bh) */
static uint32_t crtc_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    static uint8_t flip;
    if (port == 0x3D4) return crtc_idx;
    if (port == 0x3D5) return crtc_idx < sizeof crtc ? crtc[crtc_idx] : 0xFF;
    flip ^= 0x09;                      /* 3DAh: retrace bits toggle, for programs that wait on them */
    return flip;
}
static void crtc_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    if (port == 0x3D4) {
        crtc_idx = (uint8_t)v;
        if (sz == 2) crtc_out(ctx, 0x3D5, 1, v >> 8);  /* outw: index and data together */
        return;
    }
    if (port == 0x3D5 && crtc_idx < sizeof crtc) {
        crtc[crtc_idx] = (uint8_t)v;
        if (crtc_idx == 0x0E || crtc_idx == 0x0F) crtc_cursor_set = 1;
        if (crtc_idx == 0x0A || crtc_idx == 0x0B) crtc_shape_set = 1;
    }
}
static void crtc_reset(void) { memset(crtc, 0, sizeof crtc); crtc_idx = 0; crtc_cursor_set = crtc_shape_set = 0; }
static void crtc_register(void)
{
    crtc_reset();
    bus_add_port(0x3D4, 0x3D5, crtc_in, crtc_out, NULL);
    bus_add_port(0x3DA, 0x3DA, crtc_in, NULL, NULL);
}
static uint32_t disp_start(void) { return ((uint32_t)crtc[0x0C] << 8) | crtc[0x0D]; }
/* text cell i (0-1999) of what is on screen now */
static uint16_t disp_cell(int i) { return rd16(0xB8000 + ((disp_start() + (uint32_t)i) & 0x3FFF) * 2); }
static void disp_cursor(int *row, int *col)
{
    if (!crtc_cursor_set) { get_cur(row, col); return; }
    uint32_t c = ((((uint32_t)crtc[0x0E] << 8) | crtc[0x0F]) - disp_start()) & 0x3FFF;
    *row = (int)(c / 80); *col = (int)(c % 80);
    if (*row > 24) { *row = 24; *col = 79; }
}
static void set_cur(int row, int col) { wr8(0x450, (uint8_t)col); wr8(0x451, (uint8_t)row); }

/* The VGA BIOS's default 256-colour palette (6-bit DAC values): the 16
 * EGA colours, 16 greys, then nine rings of 24 hues - three brightnesses
 * (top 63, 28, 16) times three saturations, each ring built from five
 * levels lo..hi - and 8 blacks. Mode 13h programs that draw with palette
 * indexes without loading a palette expect exactly this (a gray ramp here
 * before 2026-12-17 made them grey). */
static void dac_init(void)
{
    static const uint8_t grey[16] = { 0, 5, 8, 11, 14, 17, 20, 24, 28, 32, 36, 40, 45, 50, 56, 63 };
    static const uint8_t lv[9][5] = {
        { 0, 16, 31, 47, 63 }, { 31, 39, 47, 55, 63 }, { 45, 49, 54, 58, 63 },
        { 0, 7, 14, 21, 28 },  { 14, 17, 21, 24, 28 }, { 20, 22, 24, 26, 28 },
        { 0, 4, 8, 12, 16 },   { 8, 10, 12, 14, 16 },  { 11, 12, 13, 15, 16 } };
    /* one ring, as level indexes (0 = lo .. 4 = hi): blue, through magenta,
     * red, yellow, green and cyan, back towards blue */
    static const uint8_t ring[24][3] = {
        {0,0,4},{1,0,4},{2,0,4},{3,0,4},{4,0,4},{4,0,3},{4,0,2},{4,0,1},
        {4,0,0},{4,1,0},{4,2,0},{4,3,0},{4,4,0},{3,4,0},{2,4,0},{1,4,0},
        {0,4,0},{0,4,1},{0,4,2},{0,4,3},{0,4,4},{0,3,4},{0,2,4},{0,1,4} };
    memset(dac, 0, sizeof dac);
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) { dac[i][c] = (uint8_t)(EGA[i][c] >> 2); dac[16 + i][c] = grey[i]; }
    for (int r = 0; r < 9; r++)
        for (int h = 0; h < 24; h++)
            for (int c = 0; c < 3; c++) dac[32 + r * 24 + h][c] = lv[r][ring[h][c]];
}

static void scroll(int up, int n, uint8_t attr, int t, int l, int b, int rt)
{
    uint16_t *v = vram(), blank = (uint16_t)(0x20 | (attr << 8));
    if (b > 24) b = 24;
    if (rt > 79) rt = 79;
    if (t > b || l > rt) return;
    int h = b - t + 1;
    if (n == 0 || n >= h) {
        for (int r = t; r <= b; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
        return;
    }
    if (up) {
        for (int r = t; r <= b - n; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = v[(r + n) * 80 + c];
        for (int r = b - n + 1; r <= b; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
    } else {
        for (int r = b; r >= t + n; r--) for (int c = l; c <= rt; c++) v[r * 80 + c] = v[(r - n) * 80 + c];
        for (int r = t; r < t + n; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
    }
}

static void tty_at(uint8_t ch, uint8_t attr)
{
    int row, col;
    get_cur(&row, &col);
    uint16_t *v = vram();
    switch (ch) {
    case 7: break;
    case 8: if (col) col--; break;
    case 10: row++; break;
    case 13: col = 0; break;
    default: {
        uint8_t at = attr ? attr : (uint8_t)(v[row * 80 + col] >> 8);
        if (!at) at = 7;
        v[row * 80 + col] = (uint16_t)(ch | (at << 8));
        if (++col >= 80) { col = 0; row++; }
    }
    }
    if (row >= 25) { scroll(1, 1, 7, 0, 0, 24, 79); row = 24; }
    set_cur(row, col);
}
static void tty(uint8_t ch) { tty_at(ch, 0); }
static void tty_str(const char *s) { while (*s) tty((uint8_t)*s++); }

static void set_mode(int m)
{
    if (m == 0x13) {
        vga_mode = 0x13;
        memset(gpa_fixed(0xA0000, 64000), 0, 64000);
        dac_init();
    } else if (m <= 3 || m == 7) {
        vga_mode = 3;
        uint16_t *v = vram();
        for (int i = 0; i < 2000; i++) v[i] = 0x0720;
        set_cur(0, 0);
        wr16(0x460, 0x0E0F);
    } else return;  /* other graphics modes unsupported */
    wr8(0x449, (uint8_t)m);
}

static void int10(Regs *r)
{
    uint8_t ah = H8(r->rax), al = L8(r->rax);
    int row, col;
    uint16_t *v = vram();
    switch (ah) {
    case 0x00: set_mode(al & 0x7F); break;
    case 0x01: wr16(0x460, W16(r->rcx)); break;
    case 0x02: set_cur(H8(r->rdx) < 25 ? H8(r->rdx) : 24, L8(r->rdx) < 80 ? L8(r->rdx) : 79); break;
    case 0x03: get_cur(&row, &col);
        SETW(r->rax, 0); SETW(r->rcx, rd16(0x460)); SETW(r->rdx, (row << 8) | col); break;
    case 0x05: break;
    case 0x06: scroll(1, al, H8(r->rbx), H8(r->rcx), L8(r->rcx), H8(r->rdx), L8(r->rdx)); break;
    case 0x07: scroll(0, al, H8(r->rbx), H8(r->rcx), L8(r->rcx), H8(r->rdx), L8(r->rdx)); break;
    case 0x08: get_cur(&row, &col); SETW(r->rax, v[row * 80 + col]); break;
    case 0x09: case 0x0A: {
        get_cur(&row, &col);
        int pos = row * 80 + col;
        for (int i = 0; i < W16(r->rcx) && pos + i < 2000; i++) {
            uint8_t at = (ah == 0x09) ? L8(r->rbx) : (uint8_t)(v[pos + i] >> 8);
            v[pos + i] = (uint16_t)(al | (at << 8));
        }
        break; }
    case 0x0C: if (vga_mode == 0x13 && W16(r->rcx) < 320 && W16(r->rdx) < 200)
                   wr8(0xA0000 + W16(r->rdx) * 320 + W16(r->rcx), al);
        break;
    case 0x0D: if (vga_mode == 0x13 && W16(r->rcx) < 320 && W16(r->rdx) < 200)
                   SETL(r->rax, rd8(0xA0000 + W16(r->rdx) * 320 + W16(r->rcx)));
        break;
    case 0x0E: tty(al); break;
    case 0x0F: SETL(r->rax, rd8(0x449)); SETH(r->rax, 80); SETH(r->rbx, 0); break;
    case 0x10:
        switch (al) {
        case 0x03: blink_on = (L8(r->rbx) & 1) ? 1 : 0; break;
        case 0x10: { int i = W16(r->rbx) & 255;
            dac[i][0] = H8(r->rdx) & 63; dac[i][1] = H8(r->rcx) & 63; dac[i][2] = L8(r->rcx) & 63; break; }
        case 0x12: { uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdx);
            int s = W16(r->rbx) & 255, n = W16(r->rcx);
            for (int i = 0; i < n && s + i < 256 && chk(a + i * 3, 3); i++)
                for (int c = 0; c < 3; c++) dac[s + i][c] = rd8(a + i * 3 + c) & 63;
            break; }
        case 0x15: { int i = W16(r->rbx) & 255;
            SETH(r->rdx, dac[i][0]); SETH(r->rcx, dac[i][1]); SETL(r->rcx, dac[i][2]); break; }
        case 0x17: { uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdx);
            int s = W16(r->rbx) & 255, n = W16(r->rcx);
            for (int i = 0; i < n && s + i < 256 && chk(a + i * 3, 3); i++)
                for (int c = 0; c < 3; c++) wr8(a + i * 3 + c, dac[s + i][c]);
            break; }
        }
        break;
    case 0x11: if (al == 0x30) { SETW(r->rcx, 16); SETL(r->rdx, 24); } break;
    case 0x12: if (L8(r->rbx) == 0x10) { SETH(r->rbx, 0); SETL(r->rbx, 3); SETW(r->rcx, 0); } break;
    case 0x13: {
        uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rbp);
        int n = W16(r->rcx), r0, c0;
        get_cur(&r0, &c0);
        set_cur(H8(r->rdx) < 25 ? H8(r->rdx) : 24, L8(r->rdx) < 80 ? L8(r->rdx) : 79);
        for (int i = 0; i < n && chk(a, 2); i++) {
            uint8_t ch = rd8(a++), at = L8(r->rbx);
            if (al & 2) at = rd8(a++);
            tty_at(ch, at ? at : 7);
        }
        if (!(al & 1)) set_cur(r0, c0);
        break; }
    case 0x1A: if (al == 0) { SETL(r->rax, 0x1A); SETL(r->rbx, 8); SETH(r->rbx, 0); } break;
    default: break;
    }
}

/* --------------------------------------------------------------- keyboard */
/* The BIOS keyboard buffer in the BDA. Keys reach it through int09() (from
 * the keyboard controller) or INT 16h AH=05h; guests and the in-guest fast
 * path read it directly. vCPU thread. */
static void bda_key_put(uint16_t key)
{
    uint16_t head = rd16(0x41A), tail = rd16(0x41C), next = (uint16_t)(tail + 2);
    if (next >= 0x3E) next = 0x1E;
    if (next != head) { wr16(0x400 + tail, key); wr16(0x41C, next); }
}
/* Scan code set 1 make/break -> the BDA shift state (bench report
 * 2026-12-17 10:50: these bytes were never written at all). 0417h is the
 * classic "either" flags INT 16h AH=02h returns; 0418h adds the left-specific
 * bits AH=12h also returns. An E0 prefix (its own scan code, its own int09()
 * call - kbd_raw() always sends it separately, see kbd_push()/kbd_raw()
 * above) means the Ctrl/Alt that follows is the right-hand key; still folds
 * into 0417h's single "either" bit, since nothing needs the two sides told
 * apart beyond that. Bit assignments are the standard IBM BIOS ones
 * (Ralf Brown's Interrupt List), recalled rather than checked against a
 * reference BIOS - the one part of this fix genuinely worth confirming
 * against real DOS (e.g. DEBUG's "d 40:17") if anything here looks off. */
static void kbd_track_shift(uint8_t sc)
{
    int ext = kbd_e0_pending;
    kbd_e0_pending = (sc == 0xE0);
    if (sc == 0xE0) return;
    int down = !(sc & 0x80);
    uint8_t code = sc & 0x7F;
    uint8_t f1 = rd8(0x417), f2 = rd8(0x418);
    switch (code) {
    case 0x2A: f1 = (uint8_t)(down ? f1 | 0x02 : f1 & ~0x02); break;         /* left shift */
    case 0x36: f1 = (uint8_t)(down ? f1 | 0x01 : f1 & ~0x01); break;         /* right shift */
    case 0x1D:                                                               /* ctrl */
        if (!ext) f2 = (uint8_t)(down ? f2 | 0x01 : f2 & ~0x01);            /* left ctrl bit */
        f1 = (uint8_t)(down ? f1 | 0x04 : f1 & ~0x04);                      /* either ctrl */
        break;
    case 0x38:                                                               /* alt */
        if (!ext) f2 = (uint8_t)(down ? f2 | 0x02 : f2 & ~0x02);            /* left alt bit */
        f1 = (uint8_t)(down ? f1 | 0x08 : f1 & ~0x08);                      /* either alt */
        break;
    case 0x3A: if (down) { f1 ^= 0x40; f2 |= 0x40; } else f2 &= (uint8_t)~0x40; break;  /* caps lock */
    case 0x45: if (down) { f1 ^= 0x20; f2 |= 0x20; } else f2 &= (uint8_t)~0x20; break;  /* num lock */
    case 0x46: if (down) { f1 ^= 0x10; f2 |= 0x10; } else f2 &= (uint8_t)~0x10; break;  /* scroll lock */
    default: return;   /* not a modifier: nothing to update */
    }
    wr8(0x417, f1); wr8(0x418, f2);
}
/* IRQ1: read the scan code like a PC BIOS; a make code that came from
 * kbd_push() carries its key word, which goes into the buffer - overridden
 * here to the Alt/Ctrl/Shift BIOS convention while any of those are held,
 * since the host-computed ASCII (plain 'f' for Alt+F, say) is wrong for
 * those: real DOS programs that check AH/AL or the shift state directly
 * (FreeDOS EDIT among them, bench report 2026-12-17 10:50) need the
 * convention, not the letter. Alt takes priority over Ctrl, which takes
 * priority over Shift, same as real BIOSes.
 * Bench report 2026-12-17 13:09 (code nit): the number row and the top
 * digit-row punctuation (0x02-0x0D: 1234567890-=) use a separate table
 * under Alt instead of plain `scan<<8`, and F1-F10 (0x3B-0x44) use a
 * separate table under each of Shift/Ctrl/Alt - both now handled below. */
static void int09(void)
{
    uint8_t sc = (uint8_t)i8042_in(NULL, 0x60, 1);
    kbd_track_shift(sc);
    if (kbd_last_valid) {
        kbd_last_valid = 0;
        uint16_t key = kbd_last_key;
        uint8_t f1 = rd8(0x417), code = sc & 0x7F;
        char c = code < sizeof SC_PLAIN - 1 ? SC_PLAIN[code] : 0;
        if (f1 & 0x08) {                                                    /* Alt */
            if (code >= 0x02 && code <= 0x0D) key = (uint16_t)((0x78 + (code - 0x02)) << 8);
            else if (code >= 0x3B && code <= 0x44) key = (uint16_t)((0x68 + (code - 0x3B)) << 8);
            else key = (uint16_t)(code << 8);                               /* AH=scan, AL=0 */
        } else if (f1 & 0x04) {                                             /* Ctrl */
            if (code >= 0x3B && code <= 0x44) key = (uint16_t)((0x5E + (code - 0x3B)) << 8);
            else if (c >= 'a' && c <= 'z')
                key = (uint16_t)((code << 8) | (uint8_t)(c - 'a' + 1));     /* AL=1-26 */
        } else if ((f1 & 0x03) && code >= 0x3B && code <= 0x44) {           /* Shift */
            key = (uint16_t)((0x54 + (code - 0x3B)) << 8);
        }
        bda_key_put(key);
    }
    pic_eoi(1);
}
/* returns 1 and the key if available; pops if `pop` */
static int kbd_get(uint16_t *key, int pop)
{
    uint16_t head = rd16(0x41A), tail = rd16(0x41C);
    int have = head != tail;
    if (have) {
        *key = rd16(0x400 + head);
        if (pop) { head += 2; if (head >= 0x3E) head = 0x1E; wr16(0x41A, head); }
    }
    return have;
}

static int int16(Regs *r)
{
    uint8_t ah = H8(r->rax);
    uint16_t key;
    switch (ah) {
    case 0x00: case 0x10:
        if (kbd_get(&key, 1)) { SETW(r->rax, key); return 0; }
        return 1;  /* block: wait in guest with sti;hlt */
    case 0x01: case 0x11:
        if (kbd_get(&key, 0)) { SETW(r->rax, key); ZF(r, 0); } else ZF(r, 1);
        return 0;
    case 0x02: SETL(r->rax, rd8(0x417)); return 0;
    case 0x12: SETL(r->rax, rd8(0x417)); SETH(r->rax, rd8(0x418)); return 0;
    case 0x05: bda_key_put(W16(r->rcx)); SETL(r->rax, 0); return 0;
    default: return 0;
    }
}

/* ------------------------------------------------------------------ mouse */
typedef struct { uint8_t st; int16_t x, y; } MPkt;
static MPkt mq[16];
static int mq_n;
static uint16_t mh_seg, mh_off;
static volatile atom_t m_en;
static volatile atom_t acc_dx, acc_dy, m_btn;
static atom_t m_last_btn;

static void mouse_flush(void)
{
    atom_t dx = ATOM_XCHG(&acc_dx, 0), dy = ATOM_XCHG(&acc_dy, 0);
    atom_t b = m_btn;
    if (!m_en || (!dx && !dy && b == m_last_btn)) { if (!m_en) m_last_btn = b; return; }
    m_last_btn = b;
    int first = 1;
    while (first || dx || dy) {
        first = 0;
        int sx = (int)(dx > 255 ? 255 : dx < -255 ? -255 : dx);
        int sy = (int)(dy > 255 ? 255 : dy < -255 ? -255 : dy);
        dx -= sx; dy -= sy;
        MPkt p;
        p.st = (uint8_t)(8 | (b & 7) | (sx < 0 ? 0x10 : 0) | (-sy < 0 ? 0x20 : 0));
        p.x = (int16_t)sx;
        p.y = (int16_t)(-sy);  /* PS/2: Y up is positive */
        LOCK();
        if (mq_n < 16) mq[mq_n++] = p;
        UNLOCK();
    }
    kick();
}
/* One mouse packet per IRQ12; the next is raised once int74() has handled
 * this one (vCPU thread, from machine_poll()). These packets bypass the
 * keyboard controller: only DOS, through INT 15h/C2, asks for them. */
static void mouse_poll(void)
{
    LOCK(); int n = mq_n; UNLOCK();
    if (!n || (pic_s.irr | pic_s.isr) & 0x10) return;
    pic_set_irq(12, 0); pic_set_irq(12, 1); pic_set_irq(12, 0);
}

static void int74(Regs *r)
{
    MPkt p;
    int have = 0;
    LOCK();
    if (mq_n) { p = mq[0]; memmove(mq, mq + 1, (size_t)(mq_n - 1) * sizeof(MPkt)); mq_n--; have = 1; }
    UNLOCK();
    pic_eoi(12);
    if (!have || !m_en || (!mh_seg && !mh_off)) return;
    push16(r, p.st);
    push16(r, (uint16_t)p.x);
    push16(r, (uint16_t)p.y);
    push16(r, 0);
    push16(r, 0xF000);
    push16(r, 0x0A00);  /* stub: add sp,8 ; iret */
    r->rip = mh_off;
    set_seg(&r->cs, mh_seg);
}

/* ------------------------------------------------------------------ disks */
typedef struct {
    HostFile h; uint64_t off, nsec; uint32_t ssz, cyl, heads, spt; int present, ro, type;
    struct Vdi *vdi;   /* a VirtualBox image (disk_vdi.h), or NULL for a raw one */
} Disk;
#include "disk_vdi.h"
static Disk hd, fd_user, fd, cd;
/* -guest-tools: the guest tools disc (drivers, scripts; tools/make_guest_tools.sh),
 * a second, read-only CD drive beside -cdrom: AHCI port 2, or the IDE
 * secondary channel's slave. Never booted from (INT 13h and El Torito use cd). */
static Disk tools_cd;
/* Which controller -hda and -cdrom are on: -ahci (1), -ide (0), or by
 * default (-1) the AHCI one with a UEFI firmware (-bios), else IDE. */
static int g_ahci = -1;
static int ahci_has_disks(void) { return g_ahci > 0 || (g_ahci < 0 && fw_size); }
static const char *boot_order = "cda";
static int et_valid, et_media, et_seg, et_cnt;
static uint32_t et_rba;

static int disk_open(Disk *d, const char *path, int rw, uint32_t ssz)
{
    memset(d, 0, sizeof *d);
    d->ssz = ssz;
    if (!vdi_open(d, path, rw)) {   /* a VirtualBox image or VM (disk_vdi.h), else a raw image */
        if (!host_open(&d->h, path, rw, &d->ro)) return 0;
        d->nsec = host_size(d->h) / ssz;
    }
    if (!d->nsec) fprintf(stderr, "vslop: warning: %s is empty (smaller than one %u-byte sector); the guest sees a 0-byte disk\n", path, ssz);
    if (d->ro && rw) fprintf(stderr, "vslop: warning: %s opened read-only (in use, or no write permission)\n", path);
    d->present = 1;
    return 1;
}
static void hd_geom(Disk *d)
{
    d->heads = 16; d->spt = 63;
    uint64_t c = d->nsec / (16 * 63);
    d->cyl = (uint32_t)(c < 1 ? 1 : c > 1024 ? 1024 : c);
}
static void fd_geom(Disk *d)
{
    static const struct { uint64_t sz; int c, h, s, t; } t[] = {
        {163840,40,1,8,1},{184320,40,1,9,1},{327680,40,2,8,1},{368640,40,2,9,1},
        {737280,80,2,9,3},{1228800,80,2,15,2},{1474560,80,2,18,4},{2949120,80,2,36,5} };
    uint64_t bytes = d->nsec * 512;
    int k = 6;
    for (int i = 0; i < 8; i++) if (t[i].sz == bytes) k = i;
    d->cyl = t[k].c; d->heads = t[k].h; d->spt = t[k].s; d->type = t[k].t;
}
/* Totals for VSLOP_DEBUG=stat: is the guest still using its disks? */
static uint64_t disk_st_rd, disk_st_wr, disk_st_rd_b, disk_st_wr_b, disk_st_fail;
static int disk_rw_do(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr);
static int disk_rw(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr)
{
    int ok = disk_rw_do(d, lba, cnt, buf, wr);
    if (!ok) disk_st_fail++;
    else if (wr) { disk_st_wr++; disk_st_wr_b += (uint64_t)cnt * d->ssz; }
    else { disk_st_rd++; disk_st_rd_b += (uint64_t)cnt * d->ssz; }
    return ok;
}
static int disk_rw_do(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr)
{
    /* SECURITY.md SEC-008: lba is guest-controlled (INT 13h AH=42h/43h's
     * packet carries a 64-bit LBA) and "lba + cnt" wraps for lba near 2^64,
     * same class of bug as SEC-001/SEC-002's address checks - no sum, so
     * nothing to wrap. */
    if (!d->present || lba > d->nsec || cnt > d->nsec - lba || (wr && d->ro)) return 0;
    uint64_t off = d->off + lba * d->ssz;
    uint32_t n = cnt * d->ssz;
    if (d->vdi) return vdi_rw(d, off, buf, n, wr);
    return wr ? host_pwrite(d->h, off, buf, n) : host_pread(d->h, off, buf, n);
}

static int last13;
static void fail(Regs *r, int code) { SETH(r->rax, code); last13 = code; CF_SET(r); }
static void okr(Regs *r) { SETH(r->rax, 0); last13 = 0; CF_CLR(r); }

static void int13(Regs *r)
{
    uint8_t ah = H8(r->rax), dl = L8(r->rdx);
    Disk *d = NULL;
    if (dl == 0x80 && hd.present) d = &hd;
    else if (dl == 0x00 && fd.present) d = &fd;
    else if (dl == 0xE0 && cd.present) d = &cd;
    switch (ah) {
    case 0x00: if (!d) fail(r, 1); else okr(r); break;
    case 0x01: SETH(r->rax, last13); CF_CLR(r); break;
    case 0x02: case 0x03: case 0x04: {
        if (!d || d == &cd) { fail(r, 1); break; }
        uint32_t cnt = L8(r->rax), cyl = H8(r->rcx) | ((L8(r->rcx) & 0xC0u) << 2);
        uint32_t sec = L8(r->rcx) & 0x3F, head = H8(r->rdx);
        if (!cnt || !sec || sec > d->spt || head >= d->heads || cyl >= d->cyl) { fail(r, 4); break; }
        uint64_t lba = ((uint64_t)cyl * d->heads + head) * d->spt + sec - 1;
        if (ah == 4) { if (lba + cnt <= d->nsec) okr(r); else fail(r, 4); break; }
        uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rbx);
        uint8_t *g = gpa_low(a, (uint64_t)cnt * 512);
        if (!g) { fail(r, 9); break; }
        if (disk_rw(d, lba, cnt, g, ah == 3)) { okr(r); SETL(r->rax, cnt); }
        else fail(r, ah == 3 && d->ro ? 3 : 4);
        break; }
    case 0x08:
        if (!d || d == &cd) { fail(r, 1); break; }
        SETW(r->rax, 0);
        SETH(r->rcx, (d->cyl - 1) & 0xFF);
        SETL(r->rcx, d->spt | (((d->cyl - 1) >> 2) & 0xC0));
        SETH(r->rdx, d->heads - 1);
        SETL(r->rdx, 1);
        if (d == &fd) { SETL(r->rbx, fd.type); set_seg(&r->es, 0xF000); SETW(r->rdi, 0x0B00); }
        /* hard disk: ES:DI and BX are left alone, as real BIOSes do; DOS
         * programs keep variables in DI (FreeDOS FDISK fails otherwise) */
        CF_CLR(r);
        break;
    case 0x15:
        if (!d || d == &cd) { fail(r, 1); break; }
        if (d == &hd) { SETH(r->rax, 3); SETW(r->rcx, (uint32_t)d->nsec >> 16); SETW(r->rdx, (uint32_t)d->nsec); }
        else SETH(r->rax, 1);
        CF_CLR(r);
        break;
    case 0x16: SETH(r->rax, 0); CF_CLR(r); break;
    case 0x41:
        if (!d || dl < 0x80) { fail(r, 1); break; }
        SETW(r->rbx, 0xAA55); SETH(r->rax, 0x30); SETW(r->rcx, 5); CF_CLR(r);
        break;
    case 0x42: case 0x43: case 0x44: case 0x47: {
        if (!d || dl < 0x80) { fail(r, 1); break; }
        if (ah >= 0x44) { okr(r); break; }
        uint32_t pk = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
        if (!chk(pk, 16)) { fail(r, 1); break; }
        uint32_t cnt = rd16(pk + 2);
        uint64_t lba = rd32(pk + 8) | ((uint64_t)rd32(pk + 12) << 32);
        uint64_t a = (rd16(pk + 4) == 0xFFFF && rd16(pk + 6) == 0xFFFF && rd8(pk) >= 0x18)
                     ? (rd32(pk + 0x10) | ((uint64_t)rd32(pk + 0x14) << 32))
                     : (((uint32_t)rd16(pk + 6) << 4) + rd16(pk + 4));
        uint8_t *g = gpa_low(a, (uint64_t)cnt * d->ssz);
        if (!g) { fail(r, 9); break; }
        if (!cnt || disk_rw(d, lba, cnt, g, ah == 0x43)) okr(r); else fail(r, 4);
        break; }
    case 0x48: {
        if (!d || dl < 0x80) { fail(r, 1); break; }
        uint32_t b = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
        if (!chk(b, 0x1A) || rd16(b) < 0x1A) { fail(r, 1); break; }
        wr16(b, 0x1A);
        wr16(b + 2, d == &hd ? 2 : 0);
        wr32(b + 4, d == &hd ? d->cyl : 0xFFFFFFFFu);
        wr32(b + 8, d == &hd ? d->heads : 0xFFFFFFFFu);
        wr32(b + 12, d == &hd ? d->spt : 0xFFFFFFFFu);
        wr32(b + 16, (uint32_t)d->nsec); wr32(b + 20, (uint32_t)(d->nsec >> 32));
        wr16(b + 24, (uint16_t)d->ssz);
        okr(r);
        break; }
    case 0x4B:
        if (!et_valid || dl < 0x80) { fail(r, 1); break; }
        if (L8(r->rax) == 1) {
            uint32_t b = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
            uint8_t *g = gpa_low(b, 0x13);
            if (g) {
                memset(g, 0, 0x13);
                wr8(b, 0x13); wr8(b + 1, (uint8_t)et_media); wr8(b + 2, 0xE0);
                wr32(b + 4, et_rba); wr16(b + 0xC, (uint16_t)et_seg); wr16(b + 0xE, (uint16_t)et_cnt);
            }
        }
        okr(r);
        break;
    default: fail(r, 1); break;
    }
}

/* Devices that live in their own files */
#include "dev_pci.h"
#include "dev_ata.h"
#include "dev_ahci.h"
#include "dev_pm.h"
#include "dev_ioapic.h"
#include "dev_tpm.h"
#include "dev_acpi.h"
#include "dev_smbios.h"
#include "dev_fwcfg.h"
#include "dev_vga.h"
#include "dev_display.h"
#include "dev_e1000e.h"
#include "net_nohost.h"
#include "net_user.h"
#include "usb_hid.h"
#include "dev_xhci.h"
#include "dev_virtio.h"
#include "dev_virtiofs.h"
#include "dev_virtio_gpu.h"
#include "dev_virtio_net.h"
#include "vslop_snap.h"

/* ------------------------------------------------------------------ boot */
/* Equipment word (BDA 40:10, also what INT 11h returns) and the CMOS bytes
 * that describe the same hardware. Called again when El Torito floppy
 * emulation makes a floppy drive appear. */
/* Bit 2: a PS/2 pointing device (INT 15h/C2 below). DOS mouse drivers such
 * as CuteMouse check it before they try the BIOS interface: without it,
 * "device not found" (FreeDOS on WHP, 2026-12-17). Not a CMOS bit. */
static uint16_t equip_word(void) { return (uint16_t)((fd.present ? 1 : 0) | 2 | 4 | 0x20); }
static void equip_update(void)
{
    wr16(0x410, equip_word());
    cmos[0x10] = fd.present ? (uint8_t)(fd.type << 4) : 0;  /* drive A type, none for B */
    cmos[0x14] = (uint8_t)(equip_word() & ~4);
    uint16_t sum = 0;
    for (int i = 0x10; i <= 0x2D; i++) sum = (uint16_t)(sum + cmos[i]);
    cmos[0x2E] = H8(sum); cmos[0x2F] = L8(sum);
}

static void guest_start(Regs *r, uint16_t cs, uint16_t ip, uint8_t dl)
{
    r->rax = r->rbx = r->rcx = r->rbp = r->rsi = r->rdi = 0;
    r->rdx = dl; r->rsp = 0x7C00; r->rip = ip; r->rfl = 0x202;
    set_seg(&r->cs, cs); set_seg(&r->es, 0); set_seg(&r->ss, 0); set_seg(&r->ds, 0);
}
static void guest_halt(Regs *r)
{
    set_seg(&r->cs, 0xF000); r->rip = 0x0A10; r->rfl = 0x2;  /* cli; hlt; jmp */
}
static int boot_sector(Disk *d, int drive, Regs *r, int check)
{
    uint8_t *b = gpa_fixed(0x7C00, 512);
    if (!disk_rw(d, 0, 1, b, 0)) return 0;
    if (check && (b[510] != 0x55 || b[511] != 0xAA)) return 0;
    guest_start(r, 0, 0x7C00, (uint8_t)drive);
    return 1;
}
static int boot_cd(Regs *r)
{
    static uint8_t s[2048];
    if (!cd.present || !disk_rw(&cd, 17, 1, s, 0)) return 0;
    if (s[0] != 0 || memcmp(s + 1, "CD001", 5) || memcmp(s + 7, "EL TORITO SPECIFICATION", 23)) return 0;
    uint32_t cat; memcpy(&cat, s + 0x47, 4);
    if (!disk_rw(&cd, cat, 1, s, 0)) return 0;
    if (s[0] != 1 || s[0x1E] != 0x55 || s[0x1F] != 0xAA || s[0x20] != 0x88) return 0;
    int media = s[0x21] & 0xF;
    uint16_t seg, cnt; uint32_t rba;
    memcpy(&seg, s + 0x22, 2); memcpy(&cnt, s + 0x26, 2); memcpy(&rba, s + 0x28, 4);
    if (!seg) seg = 0x7C0;
    et_valid = 1; et_media = media; et_seg = seg; et_cnt = cnt; et_rba = rba;
    if (media == 0) {
        if (!cnt) cnt = 1;
        uint32_t bytes = (uint32_t)cnt * 512, secs = (bytes + 2047) / 2048;
        uint8_t *tmp = (uint8_t *)malloc((size_t)secs * 2048);
        uint8_t *g = gpa_low((uint32_t)seg << 4, bytes);
        if (!tmp || !g || !disk_rw(&cd, rba, secs, tmp, 0)) { free(tmp); return 0; }
        memcpy(g, tmp, bytes);
        free(tmp);
        guest_start(r, seg, 0, 0xE0);
        return 1;
    }
    if (media >= 1 && media <= 3) {
        fd = cd; fd.off = cd.off + (uint64_t)rba * 2048; fd.ssz = 512;
        fd.nsec = media == 1 ? 2400 : media == 2 ? 2880 : 5760;
        fd_geom(&fd);
        equip_update();
        return boot_sector(&fd, 0, r, 0);
    }
    return 0;
}
static void do_boot(Regs *r)
{
    for (const char *o = boot_order; *o; o++) {
        if (*o == 'c' && hd.present && boot_sector(&hd, 0x80, r, 1)) return;
        if (*o == 'a' && fd.present && boot_sector(&fd, 0x00, r, 1)) return;
        if (*o == 'd' && boot_cd(r)) return;
    }
    tty_str("No bootable device.\r\n");
    guest_halt(r);
}

/* -------------------------------------------------------------- system */
static void int15(Regs *r)
{
    uint8_t ah = H8(r->rax), al = L8(r->rax);
    switch (ah) {
    case 0x24:
        if (al == 3) { SETW(r->rbx, 3); SETH(r->rax, 0); CF_CLR(r); }
        else if (al <= 2) { SETH(r->rax, 0); if (al == 2) SETL(r->rax, 1); CF_CLR(r); }
        else { SETH(r->rax, 1); CF_SET(r); }
        return;
    case 0x86: {   /* wait CX:DX microseconds: up to 71 minutes */
        /* SEC-006: never with the device lock held (the other CPUs, the
         * window and the control port would wait too), and in 10 ms steps
         * so that a reset or quit ends it. The BIOS runs on CPU 0's thread,
         * which holds the lock exactly once while it handles an exit. */
        uint32_t left = (((uint32_t)W16(r->rcx) << 16) | W16(r->rdx)) / 1000;
        UNLOCK();
        while (left && !g_quit && !g_reset) {
            uint32_t k = left < 10 ? left : 10;
            host_sleep_ms(k);
            left -= k;
        }
        LOCK();
        CF_CLR(r); return; }
    case 0x87: {
        uint32_t g = ((uint32_t)r->es.Selector << 4) + W16(r->rsi);
        if (!chk(g, 0x20)) { SETH(r->rax, 2); CF_SET(r); return; }
        uint32_t src = rd16(g + 0x12) | ((uint32_t)rd8(g + 0x14) << 16) | ((uint32_t)rd8(g + 0x17) << 24);
        uint32_t dst = rd16(g + 0x1A) | ((uint32_t)rd8(g + 0x1C) << 16) | ((uint32_t)rd8(g + 0x1F) << 24);
        uint32_t n = (uint32_t)W16(r->rcx) * 2;
        uint8_t *gs = gpa_low(src, n), *gd = gpa_low(dst, n);
        if (!gs || !gd) { SETH(r->rax, 2); CF_SET(r); return; }
        memmove(gd, gs, n);
        SETH(r->rax, 0); CF_CLR(r); return; }
    case 0x88: { uint32_t kb = ram_size / 1024 - 1024; SETW(r->rax, kb > 0x3C00 ? 0x3C00 : kb);
        CF_CLR(r); return; }
    case 0xC2:
        switch (al) {
        case 0: m_en = (H8(r->rbx) == 1); okr(r); return;
        case 1: m_en = 0; SETH(r->rbx, 0); SETL(r->rbx, 0xAA); okr(r); return;
        case 2: case 3: case 5: okr(r); return;
        case 4: SETH(r->rbx, 0); okr(r); return;
        case 6: if (H8(r->rbx) == 0) { SETL(r->rbx, m_en ? 0x20 : 0); SETL(r->rcx, 2); SETL(r->rdx, 100); }
            okr(r); return;
        case 7: mh_seg = r->es.Selector; mh_off = W16(r->rbx); okr(r); return;
        default: fail(r, 1); return;
        }
    case 0xE8:
        if (W16(r->rax) == 0xE820) {
            if ((uint32_t)r->rdx != 0x534D4150 || W16(r->rcx) < 20) { SETH(r->rax, 0x86); CF_SET(r); return; }
            static const uint64_t tab[4][3] = {
                {0, 0x9FC00, 1}, {0x9FC00, 0x60400, 2}, {0x100000, 0, 1}, {RAM_HIGH_BASE, 0, 1} };
            uint32_t i = (uint32_t)r->rbx, last = ram_high ? 3 : 2;
            if (i > last) { SETH(r->rax, 0x86); CF_SET(r); return; }
            uint64_t e[3] = { tab[i][0], tab[i][1], tab[i][2] };
            if (i == 2) e[1] = ram_size - 0x100000;
            if (i == 3) e[1] = ram_high;
            uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdi);
            uint8_t *g = gpa_low(a, 20);
            if (!g) { SETH(r->rax, 0x86); CF_SET(r); return; }
            memcpy(g, &e[0], 8); memcpy(g + 8, &e[1], 8);
            uint32_t ty = (uint32_t)e[2]; memcpy(g + 16, &ty, 4);
            r->rax = 0x534D4150; r->rcx = 20; r->rbx = (i == last) ? 0 : i + 1;
            CF_CLR(r);
            return;
        }
        if (W16(r->rax) == 0xE801) {
            uint32_t lo = ram_size > (16u << 20) ? 0x3C00 : (ram_size / 1024 - 1024);
            uint32_t hi = ram_size > (16u << 20) ? (ram_size - (16u << 20)) / 65536 : 0;
            SETW(r->rax, lo); SETW(r->rcx, lo); SETW(r->rbx, hi); SETW(r->rdx, hi);
            CF_CLR(r);
            return;
        }
        /* fallthrough */
    default: SETH(r->rax, 0x86); CF_SET(r); return;
    }
}

static void int1a(Regs *r)
{
    HostTime t;
    switch (H8(r->rax)) {
    case 0x00: { uint32_t k = rd32(0x46C);
        SETW(r->rcx, k >> 16); SETW(r->rdx, k); SETL(r->rax, rd8(0x470)); wr8(0x470, 0); break; }
    case 0x01: wr32(0x46C, ((uint32_t)W16(r->rcx) << 16) | W16(r->rdx)); SETH(r->rax, 0); break;
    case 0x02: host_time(&t);
        SETH(r->rcx, bcd(t.hour)); SETL(r->rcx, bcd(t.min));
        SETH(r->rdx, bcd(t.sec)); SETL(r->rdx, 0); CF_CLR(r); break;
    case 0x04: host_time(&t);
        SETH(r->rcx, bcd(t.year / 100)); SETL(r->rcx, bcd(t.year % 100));
        SETH(r->rdx, bcd(t.month)); SETL(r->rdx, bcd(t.day)); CF_CLR(r); break;
    default: break;
    }
}

static void int08(Regs *r)
{
    pic_eoi(0);
    uint32_t t = rd32(0x46C) + 1;
    if (t >= 0x1800B0) { t = 0; wr8(0x470, 1); }
    wr32(0x46C, t);
    if (rd32(0x1C * 4) != (((uint32_t)0xF000 << 16) | (0x100 + 0x1C * 8)))
        guest_int(r, 0x1C, 0x100 + 8 * 8 + 2);
}

/* Device work that depends on time or on other threads' input. The platform
 * calls it on the vCPU thread before each guest entry, ahead of inject(). */
static void fw_vars_poll(void);   /* dev_fw.h: -bios-vars saves */
static void machine_poll(void)
{
    pit_poll();
    pm_poll();
    if (rtc_irq_at && host_ns() >= rtc_irq_at) rtc_poll();
    com_irq();
    i8042_fill();
    mouse_poll();
    net_poll();
    xhci_poll();
    fw_vars_poll();
}

static int bios_call(Regs *r, int vec)
{
    switch (vec) {
    case 0x08: int08(r); break;
    case 0x09: int09(); break;
    case 0x10: int10(r); break;
    case 0x11: SETW(r->rax, equip_word()); break;
    case 0x12: SETW(r->rax, 639); break;
    case 0x13: int13(r); break;
    case 0x15: int15(r); break;
    case 0x16: return int16(r);
    case 0x18: tty_str("No bootable device.\r\n"); guest_halt(r); break;
    case 0x19: ATOM_XCHG(&g_reset, 1); break;
    case 0x1A: int1a(r); break;
    case 0x74: int74(r); break;
    case 0x00: case 0x06: case 0x0D: {
        /* Nothing here raises these as IRQs, so the guest hit a CPU exception
         * (#DE, #UD, #GP) that it hasn't hooked. The stub's IRET returns to
         * the faulting instruction, so the guest would spin forever with no
         * sign of why - say so instead of failing silently. */
        static int warned[256];
        if (warned[vec]++ < 3) {
            uint32_t sp = ((uint32_t)r->ss.Selector << 4) + (uint16_t)r->rsp;
            fprintf(stderr, "vslop: guest took unhandled CPU exception %02Xh at %04X:%04X\n",
                    vec, rd16(sp + 2), rd16(sp));
        }
        break; }
    default: break;
    }
    return 0;
}

/* BIOS calls answered inside the guest with no VM exit: INT 16h AH=01h/11h
 * (key waiting?) and AH=02h (shift flags), INT 1Ah AH=00h (tick count). An
 * exit costs about 3 microseconds and DOS polls the keyboard constantly, so
 * these are worth a few bytes of real-mode code; every other function jumps
 * on to the vector's ordinary trap stub. Assembled from bios_fast.S, which
 * has the source and commentary; tests/test_bios_fast.sh checks that these
 * bytes match it and runs them under QEMU. Loaded at F000:0C00, with the
 * INT 16h entry at +00h and the INT 1Ah entry at +50h. */
static const uint8_t BIOS_FAST[] = {
    0x80,0xFC,0x01,0x74,0x0D,0x80,0xFC,0x11,0x74,0x08,0x80,0xFC,0x02,0x74,0x2D,0xE9,
    0x9E,0xF5,0x1E,0x53,0x31,0xDB,0x8E,0xDB,0x8B,0x1E,0x1A,0x04,0x3B,0x1E,0x1C,0x04,
    0x74,0x0F,0x8B,0x87,0x00,0x04,0x5B,0x1F,0x55,0x89,0xE5,0x80,0x66,0x06,0xBF,0x5D,
    0xCF,0x5B,0x1F,0x55,0x89,0xE5,0x80,0x4E,0x06,0x40,0x5D,0xCF,0x1E,0x53,0x31,0xDB,
    0x8E,0xDB,0xA0,0x17,0x04,0x5B,0x1F,0xCF,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x08,0xE4,0x74,0x03,0xE9,0x79,0xF5,0x1E,0x31,0xD2,0x8E,0xDA,0x8B,0x16,0x6C,0x04,
    0x8B,0x0E,0x6E,0x04,0xA0,0x70,0x04,0xC6,0x06,0x70,0x04,0x00,0x1F,0xCF
};
static int g_bios_fast = 1;  /* 0: every BIOS call traps, as before (for comparison and for -trace) */

/* CMOS memory-size bytes. They mirror the BDA/INT 15h-88h values rather
 * than being computed independently, so the two can't disagree. */
static void cmos_mem_sizes(void)
{
    cmos[0x15] = L8(639); cmos[0x16] = H8(639);  /* base memory KB, matches 0x413 */
    { uint32_t ext_kb = ram_size / 1024 - 1024;
      if (ext_kb > 0x3C00) ext_kb = 0x3C00;       /* same cap as INT 15h/88h */
      cmos[0x17] = L8(ext_kb); cmos[0x18] = H8(ext_kb); }
    { /* RAM above 16 MB (below 4 GB) in 64 KB units, and above 4 GB in the
       * same units over three bytes - where SeaBIOS and OVMF look */
      uint32_t above16 = ram_size > (16u << 20) ? (ram_size - (16u << 20)) >> 16 : 0;
      if (above16 > 0xFFFF) above16 = 0xFFFF;
      cmos[0x34] = L8(above16); cmos[0x35] = H8(above16);
      uint64_t hi = ram_high >> 16;
      cmos[0x5B] = (uint8_t)hi; cmos[0x5C] = (uint8_t)(hi >> 8); cmos[0x5D] = (uint8_t)(hi >> 16); }
}

#include "dev_fw.h"   /* external firmware (-bios) and its NVRAM (-bios-vars) */

static void bios_init(void)
{
    /* The floppy the guest sees starts as the user's image; booting a CD in
     * floppy-emulation mode replaces it. Set before anything below reports
     * whether a floppy drive exists (this used to happen later, in do_boot(),
     * so the BDA equipment word always claimed "no floppy drive"). */
    fd = fd_user;
    et_valid = 0;
    static const uint8_t stub[8] = { 0xE6, 0xE0, 0xCF, 0xFB, 0xF4, 0xEB, 0xF9, 0x90 };
    for (int n = 0; n < 256; n++) {
        memcpy(gpa_fixed(0xF0000 + 0x100 + n * 8, 8), stub, 8);
        wr16((uint32_t)n * 4, (uint16_t)(0x100 + n * 8));
        wr16((uint32_t)n * 4 + 2, 0xF000);
    }
    static const uint8_t ms[] = { 0x83, 0xC4, 0x08, 0xCF };   /* add sp,8 ; iret */
    static const uint8_t hs[] = { 0xFA, 0xF4, 0xEB, 0xFD };   /* cli ; hlt ; jmp  */
    static const uint8_t fdt[] = { 0xDF, 0x02, 0x25, 0x02, 18, 0x1B, 0xFF, 0x54, 0xF6, 0x0F, 0x08 };
    memcpy(gpa_fixed(0xF0A00, sizeof ms), ms, sizeof ms);
    memcpy(gpa_fixed(0xF0A10, sizeof hs), hs, sizeof hs);
    memcpy(gpa_fixed(0xF0B00, sizeof fdt), fdt, sizeof fdt);
    wr16(0x1E * 4, 0x0B00); wr16(0x1E * 4 + 2, 0xF000);
    if (hd.present) {   /* fixed disk parameter table for the first hard disk, at INT 41h */
        uint32_t t = 0xF0B20;
        memset(gpa_fixed(t, 16), 0, 16);
        wr16(t, (uint16_t)hd.cyl); wr8(t + 2, (uint8_t)hd.heads);
        wr16(t + 5, 0xFFFF);                          /* no write precompensation */
        wr8(t + 8, hd.heads > 8 ? 0x08 : 0);
        wr16(t + 12, (uint16_t)hd.cyl); wr8(t + 14, (uint8_t)hd.spt);
        wr16(0x41 * 4, 0x0B20); wr16(0x41 * 4 + 2, 0xF000);
    }
    if (g_bios_fast) {
        memcpy(gpa_fixed(0xF0C00, sizeof BIOS_FAST), BIOS_FAST, sizeof BIOS_FAST);
        wr16(0x16 * 4, 0x0C00);  /* segment stays F000, set by the loop above */
        wr16(0x1A * 4, 0x0C50);
    }
    wr16(0x413, 639);
    wr16(0x40E, 0x9FC0); wr8(0x9FC00, 1);  /* EBDA: segment in the BDA, size (KB) in its first byte */
    wr16(0x41A, 0x1E); wr16(0x41C, 0x1E);
    wr16(0x480, 0x1E); wr16(0x482, 0x3E);
    wr8(0x449, 3); wr16(0x44A, 80); wr16(0x44C, 0x1000);
    wr16(0x460, 0x0E0F); wr16(0x463, 0x3D4);
    wr8(0x475, hd.present ? 1 : 0);
    wr8(0x484, 24); wr16(0x485, 16);
    cmos_mem_sizes();
    equip_update();
    /* Interrupt hardware set up the way a PC BIOS leaves it: IRQ 0-7 at
     * vectors 08h-0Fh, 8-15 at 70h-77h, timer at 18.2 Hz, and only the
     * timer, keyboard, cascade and mouse lines unmasked. */
    static const uint8_t pic_init[2][4] = { { 0x11, 0x08, 0x04, 0x01 }, { 0x11, 0x70, 0x02, 0x01 } };
    for (int i = 0; i < 2; i++) {
        uint16_t base = i ? 0xA0 : 0x20;
        pic_out(i ? &pic_s : &pic_m, base, 1, pic_init[i][0]);
        for (int k = 1; k < 4; k++) pic_out(i ? &pic_s : &pic_m, (uint16_t)(base + 1), 1, pic_init[i][k]);
    }
    pic_out(&pic_m, 0x21, 1, 0xF8);
    pic_out(&pic_s, 0xA1, 1, 0xEF);
    pit_out(NULL, 0x43, 1, 0x36);   /* counter 0, LSB then MSB, mode 3 */
    pit_out(NULL, 0x40, 1, 0);
    pit_out(NULL, 0x40, 1, 0);      /* reload 0 = 65536: 18.2 Hz */
    dac_init();
    vga_mode = 3;
    uint16_t *v = vram();
    for (int i = 0; i < 2000; i++) v[i] = 0x0720;
}

/* Entry point for the platform's I/O-exit handler when the guest executes a
 * BIOS stub's `out 0E0h,al`. r->rip must already point just past that OUT
 * (at the stub's IRET); a handler that needs to block redirects it to the
 * stub's `sti ; hlt ; jmp retry` tail instead. */
static int g_trace;  /* log every BIOS call to stderr (a debugging aid; the platform decides how to switch it on) */
static void bios_trap(Regs *r, int vec)
{
    Regs in = *r;
    int blocked = bios_call(r, vec);
    if (blocked) r->rip = 0x100 + (uint64_t)vec * 8 + 3;
    if (g_trace && vec != 0x08 && vec != 0x09 && !blocked) {
        uint32_t sp = ((uint32_t)in.ss.Selector << 4) + (uint16_t)in.rsp;
        fprintf(stderr, "int %02X ax=%04X bx=%04X cx=%04X dx=%04X es=%04X from %04X:%04X -> ax=%04X bx=%04X cx=%04X dx=%04X cf=%d\n",
                vec, W16(in.rax), W16(in.rbx), W16(in.rcx), W16(in.rdx), in.es.Selector,
                rd16(sp + 2), rd16(sp), W16(r->rax), W16(r->rbx), W16(r->rcx), W16(r->rdx), rd16(sp + 4) & 1);
    }
}

/* ------------------------------------------------- direct Linux boot
 * `-kernel bzImage [-initrd file] [-append "..."]`: start a Linux kernel
 * the way a boot loader would, with no BIOS involved at all (Linux "32-bit
 * boot protocol", Documentation/arch/x86/boot.rst). The kernel is entered in
 * protected mode, finds its memory map and command line in a "zero page" we
 * fill in, and from then on uses only real hardware interfaces: PIC, PIT,
 * CMOS clock, serial port. Nothing here emulates a display or a disk; the
 * console is COM1 and the root filesystem is the initrd. */
#define LX_GDT   0x8000u
#define LX_ZP    0x10000u    /* boot_params, the "zero page" */
#define LX_CMD   0x20000u    /* command line */
#define LX_LOAD  0x100000u   /* protected-mode kernel image */
static uint8_t *lx_kernel, *lx_initrd;
static uint32_t lx_kernel_n, lx_initrd_n;
static const char *lx_cmdline = "console=ttyS0";

static uint8_t *file_load(const char *path, uint32_t *n)
{
    HostFile f;
    int ro;
    if (!host_open(&f, path, 0, &ro)) die("cannot open %s", path);
    uint64_t sz = host_size(f);
    if (!sz || sz > 0x7FFFFFFFu) die("%s: empty or too large", path);
    uint8_t *p = malloc((size_t)sz);
    if (!p || !host_pread(f, 0, p, (uint32_t)sz)) die("cannot read %s", path);
    *n = (uint32_t)sz;
    return p;   /* the file stays open; it is loaded once per run */
}
/* Call before guest RAM is allocated. ram_given: the user chose -m. */
static void linux_setup(const char *kernel, const char *initrd, const char *append, int ram_given)
{
    lx_kernel = file_load(kernel, &lx_kernel_n);
    if (lx_kernel_n < 0x1000 || memcmp(lx_kernel + 0x202, "HdrS", 4) || rd16_p(lx_kernel + 0x206) < 0x020A ||
        !(lx_kernel[0x211] & 1))
        die("%s is not a Linux bzImage this loader can start (needs boot protocol 2.10 or later)", kernel);
    if (initrd) lx_initrd = file_load(initrd, &lx_initrd_n);
    if (append) lx_cmdline = append;
    (void)ram_given;     /* the default (512 MB) suits Linux too */
}
/* With a UEFI firmware (-bios), -kernel/-initrd/-append go to it through
 * fw_cfg, as QEMU does: the firmware starts the kernel as a UEFI program.
 * The bzImage is split into its real-mode setup part and the rest. */
static void fwcfg_kernel(void)
{
    if (!lx_kernel) return;
    uint32_t setup = ((lx_kernel[0x1F1] ? lx_kernel[0x1F1] : 4u) + 1) * 512;
    if (setup >= lx_kernel_n) die("kernel image is truncated");
    uint32_t ksz = lx_kernel_n - setup, isz = lx_initrd_n, csz = (uint32_t)strlen(lx_cmdline) + 1;
    fwcfg_add(0x17, NULL, &setup, 4);                       /* setup size, data */
    fwcfg_add(0x18, NULL, lx_kernel, setup);
    fwcfg_add(0x08, NULL, &ksz, 4);                         /* kernel size, data */
    fwcfg_add(0x11, NULL, lx_kernel + setup, ksz);
    fwcfg_add(0x0B, NULL, &isz, 4);                         /* initrd size, data */
    if (lx_initrd) fwcfg_add(0x12, NULL, lx_initrd, isz);
    fwcfg_add(0x14, NULL, &csz, 4);                         /* command line size, text */
    fwcfg_add(0x15, NULL, lx_cmdline, csz);
}

static void linux_boot(void)
{
    const uint8_t *k = lx_kernel;
    uint32_t pm_off = ((k[0x1F1] ? k[0x1F1] : 4u) + 1) * 512;
    if (pm_off >= lx_kernel_n) die("kernel image is truncated");
    uint32_t pm_n = lx_kernel_n - pm_off;
    /* The kernel unpacks itself into init_size bytes at its preferred
     * address (or where it was loaded, if that is higher). */
    uint64_t pref = rd32_p(k + 0x258) | ((uint64_t)rd32_p(k + 0x25C) << 32);
    uint64_t need = (pref > LX_LOAD ? pref : LX_LOAD) + rd32_p(k + 0x260);
    if (need < (uint64_t)LX_LOAD + pm_n) need = (uint64_t)LX_LOAD + pm_n;
    uint64_t top = ram_size, rd_max = (uint64_t)rd32_p(k + 0x22C) + 1;
    if (top > rd_max) top = rd_max;
    uint64_t rd_at = lx_initrd ? (top - lx_initrd_n) & ~0xFFFULL : top;
    if (need > ram_size || rd_at < need || rd_at > top)
        die("this kernel%s needs more than %u MB of guest RAM (-m)", lx_initrd ? " and initrd" : "", ram_size >> 20);

    memcpy(gpa_fixed(LX_LOAD, pm_n), k + pm_off, pm_n);
    if (lx_initrd) memcpy(gpa_fixed(rd_at, lx_initrd_n), lx_initrd, lx_initrd_n);

    /* zero page: the kernel's own setup header, plus what a loader fills in */
    uint32_t hdr_end = 0x202u + k[0x201];
    if (hdr_end > 0x290) hdr_end = 0x290;
    memcpy(gpa_fixed(LX_ZP + 0x1F1, hdr_end - 0x1F1), k + 0x1F1, hdr_end - 0x1F1);
    wr8(LX_ZP + 0x210, 0xFF);                 /* type_of_loader: not a registered one */
    wr16(LX_ZP + 0x1FA, 0xFFFF);              /* vid_mode: leave the display alone */
    wr32(LX_ZP + 0x228, LX_CMD);
    uint32_t cmd_max = rd32_p(k + 0x238);
    if (strlen(lx_cmdline) > cmd_max || strlen(lx_cmdline) >= 0x10000) die("kernel command line is too long");
    memcpy(gpa_fixed(LX_CMD, strlen(lx_cmdline) + 1), lx_cmdline, strlen(lx_cmdline) + 1);
    if (lx_initrd) { wr32(LX_ZP + 0x218, (uint32_t)rd_at); wr32(LX_ZP + 0x21C, lx_initrd_n); }
    /* memory map (E820 format), same shape the BIOS reports */
    static const struct { uint32_t a, n, type; } fixed[3] =
        { { 0, 0x9FC00, 1 }, { 0x9FC00, 0x400, 2 }, { 0xE0000, 0x20000, 2 } };   /* E0000h: ACPI tables */
    uint32_t e = LX_ZP + 0x2D0;
    for (int i = 0; i < 4; i++, e += 20) {
        uint32_t a = i < 3 ? fixed[i].a : 0x100000, n = i < 3 ? fixed[i].n : ram_size - 0x100000;
        wr32(e, a); wr32(e + 4, 0); wr32(e + 8, n); wr32(e + 12, 0); wr32(e + 16, i < 3 ? fixed[i].type : 1);
    }
    if (ram_high) {   /* the part above 4 GB */
        wr32(e, 0); wr32(e + 4, 1); wr32(e + 8, (uint32_t)ram_high); wr32(e + 12, (uint32_t)(ram_high >> 32)); wr32(e + 16, 1);
    }
    wr8(LX_ZP + 0x1E8, ram_high ? 5 : 4);

    static const uint8_t gdt[32] = { 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
        0xFF,0xFF,0,0,0,0x9B,0xCF,0,      /* 10h: 4 GB code */
        0xFF,0xFF,0,0,0,0x93,0xCF,0 };    /* 18h: 4 GB data */
    memcpy(gpa_fixed(LX_GDT, sizeof gdt), gdt, sizeof gdt);

    /* There is no display in this mode; say so for anyone looking at one. */
    static const char note[] = "Linux direct boot: the console is on the serial port (this program's terminal).";
    for (int i = 0; i < 2000; i++) wr16(0xB8000 + (uint32_t)i * 2, 0x0720);
    for (int i = 0; note[i]; i++) wr8(0xB8000 + (uint32_t)i * 2, (uint8_t)note[i]);

    cpu_enter_pm32(LX_LOAD, LX_ZP, LX_GDT, sizeof gdt - 1);
}

static void machine_reset(void)
{
    LOCK();
    vm_destroy();
    gpa_clear_all();
    mq_n = 0; mh_seg = mh_off = 0; m_en = 0;
    /* devices back to power-on state */
    pic_reset(&pic_m); pic_reset(&pic_s);
    pit_irq_at = 0;
    i8042_reset();
    pci_reset();
    ata_reset();
    crtc_reset();
    ioapic_reset();
    tpm_reset();          /* a TPM power cycle */
    vm_create();          /* the platform sets g_apic here */
    if (!fw_size) { pm_enable_default(); pci_bios_place(); }   /* a firmware places these itself */
    if (fw_size) {
        fw_init();        /* the CPU starts at its reset vector, in the firmware */
        fwcfg_reset();    /* the firmware gets the ACPI tables from it */
        fwcfg_kernel();
    } else if (lx_kernel) {
        linux_boot();
        mp_table_write();
        acpi_tables_write();
        smbios_tables_write();
    } else {
        bios_init();
        mp_table_write();
        acpi_tables_write();
        smbios_tables_write();
        Regs r;
        regs_get(&r);
        do_boot(&r);
        regs_set(&r);
    }
    UNLOCK();
}
