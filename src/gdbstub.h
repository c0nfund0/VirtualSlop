/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * gdbstub.h - a GDB remote stub on the control port: gdb (x86-64) debugs
 * the guest. Included at the end of control.h.
 *
 * Reached only through an authenticated control connection: the command
 * "gdb" stops every virtual CPU and switches that connection to GDB's
 * remote serial protocol (RSP). Stock gdb cannot send the token itself, so
 * tools/vslop_ctl.py relays: `vslop_ctl.py HOST:PORT TOKEN gdb-proxy 1234`
 * then `gdb -ex 'target remote :1234'`. Off unless -control is given; with
 * no debugger attached nothing here runs and no exception is intercepted.
 *
 * What gdb gets:
 *  - one thread per virtual CPU (thread id = CPU number + 1); Hg picks the
 *    CPU whose registers and page tables g/G/p/P/m/M/Z use
 *  - registers: the x86-64 layout from a target description (qXfer):
 *    rax..r15, rip, eflags, segment selectors, x87 and SSE (read as zero,
 *    writes ignored), fs_base, gs_base, k_gs_base, cr0, cr2, cr3, cr4,
 *    cr8, efer. Writable: the 16 general registers, rip, eflags.
 *  - memory: addresses are linear (segment bases are not added), turned
 *    into guest-physical ones through the selected CPU's page tables (none,
 *    32-bit, PAE, 4- and 5-level) by gdb_v2p() below, which reads them
 *    through guest_mem.h. "monitor phys" makes m/M/Z0 addresses physical,
 *    "monitor virt" goes back; "monitor v2p ADDR" translates one.
 *  - Z0 software breakpoints (an INT3 byte written into guest RAM, at the
 *    physical address the linear one mapped to when it was set; on WHP a
 *    free debug register first, see GDB_CAN_SW_DR), Z1
 *    hardware breakpoints and Z2/Z4 write/access watchpoints (debug
 *    registers, 4 in all; Z3 read-only watchpoints do not exist on x86).
 *  - real mode / virtual-8086: rip is reported as CS base + IP (the linear
 *    address, which is what m/Z0 addresses are), "monitor realmode off" for
 *    the raw IP.
 *  - a step over HLT ends at once, past it (a halted CPU in an idle guest
 *    may wait a long time for its next interrupt).
 *  - c, s, vCont (one CPU steps while the others stay stopped), ^C, ?,
 *    D (detach: breakpoints out, guest runs on), k (= detach; the machine
 *    is not killed), qRcmd (monitor), QStartNoAckMode.
 *
 * How stopping works: the CPUs wait at the control port's stopping point
 * (ctl_cpu0_point / ctl_ap_point) while gdb_hold is set. A CPU that parks
 * there saves its registers into gdb.cpu[] (gdb_park_enter, on its own
 * thread, as KVM and WHP want), and writes back what gdb changed when it
 * leaves (gdb_park_leave). Before entering the guest it applies the debug
 * set-up gdb asked for (gdb_sync -> gdb_plat_debug: intercept #BP while
 * software breakpoints exist, #DB while stepping or with debug registers in
 * use). A #BP or #DB exit goes to gdb_exit(): ours -> the CPU stops and the
 * server thread tells gdb once every CPU is parked; the guest's own -> the
 * platform re-injects it.
 *
 * Everything from the client is untrusted: packet length bounded
 * (GDB_PKT_MAX), checksum verified, numbers parsed strictly, memory only
 * through guest_mem.h. The client can of course read and write all guest
 * memory and registers: that is what a debugger is for, and why the
 * control port wants its token.
 */

#define GDB_PKT_MAX   16384          /* longest packet body taken or sent ("PacketSize") */
#define GDB_MEM_MAX   (GDB_PKT_MAX / 2 - 32)  /* most bytes one m/M moves */
#define GDB_SWBP_MAX  256
#define GDB_CPUS      64

/* ------------------------------------------------- platform contract
 * On CPU `cpu`'s own thread, guest not running on it: */
static int  gdb_plat_get(int cpu, GdbRegs *r);            /* 1 = read */
static int  gdb_plat_set(int cpu, const GdbRegs *r);      /* gpr, rip, rflags only; 1 = written */
static void gdb_plat_debug(int cpu, const GdbDebug *d);   /* single step, DR0-3/DR7: this CPU's own registers only */
/* Which exceptions (#BP, #DB) the whole partition exits on. Call only
 * under LOCK() at a point every CPU is already confirmed parked (after
 * gdb_stop_all() returns 1, or at detach) - gdb_attach(), the Z/z
 * handler and gdb_detach() are the only call sites, all three. Bench
 * report 2026-12-17 19:29 (crash): this used to be recomputed and applied
 * per CPU, from gdb_sync() right before that CPU's own next entry -
 * unsynchronized across CPUs, so one CPU's WHvSetPartitionProperty could
 * race another CPU's WHvRunVirtualProcessor and leave it unrunnable
 * (WHV_E_INVALID_VP_STATE) on WHP. One call, only once every CPU is
 * confirmed stopped, has no such race. #DB stays on for the whole
 * session once attached (hardware breakpoints, watchpoints and
 * single-step all need it, and the bench's own 8-session experiment
 * validated exactly this - set once at setup, never toggled at runtime,
 * zero crashes) rather than being toggled on each watchpoint add/remove;
 * #BP (software breakpoints) still turns on and off, but only from the
 * Z/z handler, which is always reached with the session already stopped,
 * never from gdb_sync()'s per-CPU, unsynchronized path. */
static void gdb_plat_intercepts(int bp, int db);
/* Any thread: what this platform can do, GDB_CAN_* bits. */
static int  gdb_plat_caps(void);
#define GDB_CAN_SW   1     /* software breakpoints (#BP exits) */
#define GDB_CAN_HW   2     /* debug registers */
#define GDB_CAN_STEP 4     /* single step */
#define GDB_CAN_SW_DR 8    /* Z0 goes into a free debug register while there is
                            * one, INT3 only after that: no #BP intercept, so the
                            * guest's own INT3 never exits. WHP, which would not
                            * take a #BP back (docs/BENCH_REPORTS.md 2026-12-17
                            * 21:46; gdb_sw_dr()) */

/* ------------------------------------------------------------- state */
typedef struct { uint64_t va, pa; uint8_t orig; int used, phys; } GdbSwBp;   /* phys: set with "monitor phys" */
typedef struct { uint64_t addr; int type, len, used, z0; } GdbHwBp;   /* type: 0 exec, 1 write, 3 access; z0: gdb set it with Z0 */
enum { GDB_EV_NONE, GDB_EV_INT, GDB_EV_SW, GDB_EV_HW, GDB_EV_WATCH, GDB_EV_STEP, GDB_EV_ATTACH, GDB_EV_GUEST };

static struct {
    int on;                          /* a debugger is attached */
    volatile atom_t gen;             /* debug set-up generation; CPUs re-apply when it changes */
    GdbSwBp sw[GDB_SWBP_MAX];
    int nsw;
    GdbHwBp hw[4];
    struct {
        GdbRegs r;
        int valid, dirty, rewind, step;
        volatile atom_t applied;     /* the gen this CPU last applied */
    } cpu[GDB_CPUS];
    int ev, ev_cpu, ev_hw;           /* the stop to report: GDB_EV_*, which CPU, which debug register */
} gdb;

/* One debugger connection (one client at a time). */
static struct {
    int state;                       /* 0 between packets, 1 in one, 2/3 the checksum digits */
    size_t n;
    uint8_t sum, want;
    int overflow, noack, running, phys, raw_ip, no_sw_dr;
    int gcpu, ccpu;                  /* Hg: registers and memory; Hc: c/s (-1 = all) */
    char pkt[GDB_PKT_MAX + 1];
    char last[GDB_PKT_MAX + 8];      /* the last packet sent, for a '-' */
    size_t last_n;
    int stop_tries;
} gdbc;

static int gdb_ncpu(void) { return g_ncpu < GDB_CPUS ? g_ncpu : GDB_CPUS; }

/* -------------------------------------------- linear -> guest physical
 * Through r's page tables. 1 = mapped: *pa, and *left bytes from there on
 * in the same page. No permission checks (a debugger may look anywhere). */
#define GDB_PA_MASK 0x000FFFFFFFFFF000ull
static int gdb_pte(uint64_t a, uint64_t *e) { return gpa_read(a, e, 8) && (*e & 1); }
static int gdb_v2p(const GdbRegs *r, uint64_t va, uint64_t *pa, uint64_t *left)
{
    uint64_t size, base, e;
    if (!(r->cr0 & 0x80000000u)) {                 /* no paging */
        if (va >> 32) return 0;
        *pa = va; *left = 0x1000 - (va & 0xFFF);
        return 1;
    }
    if (r->efer & 0x400) {                         /* long mode: 4 or 5 levels */
        int levels = (r->cr4 & 0x1000) ? 5 : 4, top = 12 + 9 * levels;
        if ((uint64_t)((int64_t)(va << (64 - top)) >> (64 - top)) != va) return 0;   /* not canonical */
        uint64_t t = r->cr3 & GDB_PA_MASK;
        for (int l = levels; l >= 1; l--) {
            int shift = 12 + 9 * (l - 1);
            if (!gdb_pte(t + ((va >> shift) & 511) * 8, &e)) return 0;
            if (l == 1 || ((l == 2 || l == 3) && (e & 0x80))) {
                size = 1ull << shift; base = e & GDB_PA_MASK & ~(size - 1);
                goto found;
            }
            t = e & GDB_PA_MASK;
        }
        return 0;
    }
    if (va >> 32) return 0;
    if (r->cr4 & 0x20) {                           /* PAE: 3 levels */
        if (!gdb_pte((r->cr3 & 0xFFFFFFE0u) + ((va >> 30) & 3) * 8, &e)) return 0;
        if (!gdb_pte((e & GDB_PA_MASK) + ((va >> 21) & 511) * 8, &e)) return 0;
        if (e & 0x80) { size = 1u << 21; base = e & GDB_PA_MASK & ~(size - 1); goto found; }
        if (!gdb_pte((e & GDB_PA_MASK) + ((va >> 12) & 511) * 8, &e)) return 0;
        size = 4096; base = e & GDB_PA_MASK;
        goto found;
    }
    {                                              /* 32-bit: 2 levels, 4 MB pages with PSE */
        uint32_t d, t;
        if (!gpa_read((r->cr3 & 0xFFFFF000u) + ((va >> 22) & 1023) * 4, &d, 4) || !(d & 1)) return 0;
        if ((d & 0x80) && (r->cr4 & 0x10)) {
            size = 1u << 22; base = (d & 0xFFC00000u) | ((uint64_t)((d >> 13) & 0xFF) << 32);   /* PSE-36 */
            goto found;
        }
        if (!gpa_read((d & 0xFFFFF000u) + ((va >> 12) & 1023) * 4, &t, 4) || !(t & 1)) return 0;
        size = 4096; base = t & 0xFFFFF000u;
    }
found:
    *pa = base | (va & (size - 1));
    *left = size - (va & (size - 1));
    return 1;
}

/* Guest memory at linear (or, phys, physical) address a, as gdb sees it:
 * software breakpoints show their original byte. Returns how many bytes
 * from the start were done (stops at the first one that is not RAM). */
static size_t gdb_mem(const GdbRegs *r, int phys, uint64_t a, uint8_t *buf, size_t n, int write)
{
    size_t done = 0;
    if (n > UINT64_MAX - a) n = (size_t)(UINT64_MAX - a);   /* no wrap at the top */
    while (done < n) {
        uint64_t pa, left;
        if (phys) { pa = a + done; left = n - done; }
        else if (!gdb_v2p(r, a + done, &pa, &left)) break;
        size_t k = left < n - done ? (size_t)left : n - done;
        size_t got = 0;
        uint8_t *g = gpa_ptr(pa, k);
        if (g) got = k;
        else while (got < k && gpa_ptr(pa + got, 1)) got++;   /* up to where RAM ends */
        if (!got) break;
        g = gpa_ptr(pa, got);
        if (write) memcpy(g, buf + done, got);
        else memcpy(buf + done, g, got);
        for (int i = 0; i < GDB_SWBP_MAX; i++) {
            GdbSwBp *b = &gdb.sw[i];
            if (!b->used || b->pa < pa || b->pa - pa >= got) continue;
            size_t o = (size_t)(b->pa - pa);
            if (write) { b->orig = g[o]; g[o] = 0xCC; }  /* new code under a breakpoint: keep the breakpoint */
            else buf[done + o] = b->orig;
        }
        done += got;
        if (got < k) break;
    }
    return done;
}

/* ------------------------------------------------------- breakpoints */
static int gdb_sw_find(uint64_t pa)
{
    for (int i = 0; i < GDB_SWBP_MAX; i++) if (gdb.sw[i].used && gdb.sw[i].pa == pa) return i;
    return -1;
}
/* 0 ok, else an errno-style code for the E reply */
static int gdb_sw_insert(const GdbRegs *r, int phys, uint64_t va)
{
    uint64_t pa = va, left;
    if (!phys && !gdb_v2p(r, va, &pa, &left)) return 14;
    uint8_t *g = gpa_ptr(pa, 1);
    if (!g) return 14;                             /* not RAM (firmware ROM...): use hbreak */
    if (gdb_sw_find(pa) >= 0) return 0;
    for (int i = 0; i < GDB_SWBP_MAX; i++)
        if (!gdb.sw[i].used) {
            GdbSwBp b = { va, pa, *g, 1, phys };
            gdb.sw[i] = b;
            *g = 0xCC;
            gdb.nsw++;
            return 0;
        }
    return 28;                                     /* table full */
}
static void gdb_sw_drop(int i)
{
    uint8_t *g = gpa_ptr(gdb.sw[i].pa, 1);
    if (g && *g == 0xCC) *g = gdb.sw[i].orig;      /* the guest wrote over it: leave its byte */
    gdb.sw[i].used = 0;
    gdb.nsw--;
}
static int gdb_sw_remove(const GdbRegs *r, int phys, uint64_t va)
{
    for (int i = 0; i < GDB_SWBP_MAX; i++)          /* by the address it was set with */
        if (gdb.sw[i].used && gdb.sw[i].va == va) { gdb_sw_drop(i); return 0; }
    uint64_t pa = va, left;
    if (!phys && !gdb_v2p(r, va, &pa, &left)) return 14;
    int i = gdb_sw_find(pa);
    if (i < 0) return 0;                           /* not there: fine */
    gdb_sw_drop(i);
    return 0;
}
/* gdb's Z1..Z4 -> a debug register slot. 0 ok, else E code. Z1-Z4 come
 * first: when every slot is taken and one holds a Z0 (gdb_sw_dr()), that
 * Z0 moves to an INT3 (through r's page tables) to make room. */
static int gdb_hw_insert(const GdbRegs *r, int z, uint64_t a, uint64_t kind)
{
    int type = z == 1 ? 0 : z == 2 ? 1 : 3;
    int len = z == 1 ? 1 : (int)kind;
    if (len != 1 && len != 2 && len != 4 && len != 8) return 22;
    if (a & (uint64_t)(len - 1)) return 22;        /* x86 wants it aligned */
    for (int i = 0; i < 4; i++)
        if (gdb.hw[i].used && !gdb.hw[i].z0 && gdb.hw[i].addr == a && gdb.hw[i].type == type && gdb.hw[i].len == len) return 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 4; i++) {
            if (gdb.hw[i].used && !(pass && gdb.hw[i].z0 && r && !gdb_sw_insert(r, 0, gdb.hw[i].addr))) continue;
            GdbHwBp h = { a, type, len, 1, 0 };
            gdb.hw[i] = h;
            return 0;
        }
    return 28;
}
/* WHP (GDB_CAN_SW_DR): a Z0 into a free debug register as an execute
 * breakpoint, reported to gdb as the software breakpoint it is. 0 ok, -1 no
 * free register (use INT3), else E code. */
static int gdb_sw_dr(uint64_t a)
{
    for (int i = 0; i < 4; i++) if (gdb.hw[i].used && gdb.hw[i].z0 && gdb.hw[i].addr == a) return 0;
    for (int i = 0; i < 4; i++)
        if (!gdb.hw[i].used) { GdbHwBp h = { a, 0, 1, 1, 1 }; gdb.hw[i] = h; return 0; }
    return -1;
}
/* After a removal: INT3 breakpoints move into debug registers that came
 * free, so the #BP intercept can go off again (GDB_CAN_SW_DR). */
static void gdb_sw_to_dr(void)
{
    if (!(gdb_plat_caps() & GDB_CAN_SW_DR) || gdbc.no_sw_dr) return;
    for (int i = 0; i < GDB_SWBP_MAX && gdb.nsw; i++) {
        if (!gdb.sw[i].used || gdb.sw[i].phys) continue;
        int k = 0;
        while (k < 4 && gdb.hw[k].used) k++;
        if (k == 4) return;
        GdbHwBp h = { gdb.sw[i].va, 0, 1, 1, 1 };
        gdb.hw[k] = h;
        gdb_sw_drop(i);
    }
}
static int gdb_sw_dr_remove(uint64_t a)
{
    for (int i = 0; i < 4; i++) if (gdb.hw[i].used && gdb.hw[i].z0 && gdb.hw[i].addr == a) { gdb.hw[i].used = 0; return 1; }
    return 0;
}
static void gdb_hw_remove(int z, uint64_t a, uint64_t kind)
{
    int type = z == 1 ? 0 : z == 2 ? 1 : 3;
    int len = z == 1 ? 1 : (int)kind;
    for (int i = 0; i < 4; i++)
        if (gdb.hw[i].used && !gdb.hw[i].z0 && gdb.hw[i].addr == a && gdb.hw[i].type == type && gdb.hw[i].len == len) gdb.hw[i].used = 0;
}
/* The DR7 that puts gdb.hw into the debug registers (local enables). */
static uint64_t gdb_dr7(void)
{
    uint64_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (!gdb.hw[i].used) continue;
        unsigned len = gdb.hw[i].len == 1 ? 0 : gdb.hw[i].len == 2 ? 1 : gdb.hw[i].len == 8 ? 2 : 3;
        unsigned rw = gdb.hw[i].type == 0 ? 0 : (unsigned)gdb.hw[i].type;
        v |= 1ull << (2 * i);
        v |= (uint64_t)(rw | len << 2) << (16 + 4 * i);
    }
    return v ? v | 0x100 : 0;                      /* LE: exact data breakpoints */
}

/* ---------------------------------------------- the CPUs' side (hooks) */
static void gdb_changed(void) { ATOM_XCHG(&gdb.gen, gdb.gen + 1); }
static void gdb_fence(void) { static volatile atom_t f; ATOM_XCHG(&f, 0); }   /* full barrier */

/* At the stopping point, before marking the CPU parked. */
static void gdb_park_enter(int cpu)
{
    if (!gdb.on || cpu < 0 || cpu >= GDB_CPUS) return;
    GdbRegs r;
    memset(&r, 0, sizeof r);
    if (!gdb_plat_get(cpu, &r)) return;
    if (gdb.cpu[cpu].rewind) { r.rip -= 1; gdb.cpu[cpu].dirty = 1; gdb.cpu[cpu].rewind = 0; }
    gdb.cpu[cpu].r = r;
    gdb_fence();                                   /* the registers before the flag that says they are there */
    gdb.cpu[cpu].valid = 1;
}
/* Parked: are its registers saved (or is no debugger asking)? */
static int gdb_session_on(void) { return gdb.on; }
static int gdb_parked_ready(int cpu) { return !gdb.on || cpu < 0 || cpu >= GDB_CPUS || gdb.cpu[cpu].valid; }
/* Leaving the stopping point to run the guest: what gdb changed goes in. */
static void gdb_park_leave(int cpu)
{
    if (cpu < 0 || cpu >= GDB_CPUS) return;
    gdb_fence();
    if (gdb.cpu[cpu].valid && gdb.cpu[cpu].dirty) gdb_plat_set(cpu, &gdb.cpu[cpu].r);
    gdb.cpu[cpu].valid = gdb.cpu[cpu].dirty = 0;
}
/* Before each guest entry: the debug set-up, if it changed. */
static void gdb_sync(int cpu)
{
    if (cpu < 0 || cpu >= GDB_CPUS) return;
    atom_t g = gdb.gen;
    if (gdb.cpu[cpu].applied == g) return;
    ATOM_XCHG(&gdb.cpu[cpu].applied, g);
    GdbDebug d;
    memset(&d, 0, sizeof d);
    if (gdb.on) {
        d.sw = gdb.nsw > 0;
        d.step = gdb.cpu[cpu].step;
        for (int i = 0; i < gdb_ncpu(); i++) d.steps_any |= gdb.cpu[i].step;
        for (int i = 0; i < 4; i++) d.dr[i] = gdb.hw[i].used ? gdb.hw[i].addr : 0;
        d.dr7 = gdb_dr7();
    }
    gdb_plat_debug(cpu, &d);
}
/* The platform made a new machine (reset): its CPUs have no debug set-up,
 * and RAM was cleared, so the software breakpoints are gone. */
static void gdb_vm_created(void)
{
    if (!gdb.gen) return;                          /* never used */
    memset(gdb.sw, 0, sizeof gdb.sw);
    gdb.nsw = 0;
    for (int i = 0; i < GDB_CPUS; i++) ATOM_XCHG(&gdb.cpu[i].applied, -1);
    gdb_changed();
}

/* A #BP (vector 3) or #DB (vector 1) exit on CPU `cpu`, on its thread, lock
 * held. dr6: what the hardware said (for #DB). Returns 1 if it was the
 * debugger's: the CPU stops at its next stopping point. 0: the guest's own;
 * the platform gives it to the guest. *at_insn = 1 when RIP points at the
 * INT3 byte (KVM's convention; then a re-injected #BP needs RIP + 1 on WHP). */
static int gdb_exit(int cpu, int vector, uint64_t dr6, int *at_insn)
{
    *at_insn = 0;
    if (!gdb.on || cpu < 0 || cpu >= GDB_CPUS) return 0;
    int kind = 0, hw = 0;
    GdbRegs r;
    memset(&r, 0, sizeof r);
    if (vector == 3) {
        if (!gdb_plat_get(cpu, &r)) return 0;
        uint64_t lin = r.base[0] + r.rip, pa, left;
        uint8_t b = 0;
        if (gdb_v2p(&r, lin, &pa, &left)) {
            const uint8_t *g = gpa_ptr(pa, 1);
            if (g) b = *g;
            if (gdb_sw_find(pa) >= 0) kind = GDB_EV_SW;
        }
        *at_insn = b == 0xCC;
        if (!kind && gdb_v2p(&r, lin - 1, &pa, &left) && gdb_sw_find(pa) >= 0) {
            kind = GDB_EV_SW;
            gdb.cpu[cpu].rewind = 1;               /* RIP is past the INT3: back onto it */
        }
    } else if (vector == 1) {
        for (int i = 0; i < 4; i++)
            if (gdb.hw[i].used && (dr6 & (1u << i))) {
                kind = gdb.hw[i].z0 ? GDB_EV_SW : gdb.hw[i].type ? GDB_EV_WATCH : GDB_EV_HW;
                hw = i;
                break;
            }
        if (!kind && gdb.cpu[cpu].step) kind = GDB_EV_STEP;
    }
    if (!kind) return 0;
    if (gdb.cpu[cpu].step) { gdb.cpu[cpu].step = 0; gdb_changed(); }
    if (!gdb.ev) { gdb.ev = kind; gdb.ev_cpu = cpu; gdb.ev_hw = hw; }
    ATOM_XCHG(&gdb_released[cpu], 0);
    ATOM_XCHG(&gdb_hold, 1);
    return 1;
}
/* The guest's own #BP/#DB on CPU `cpu` that the platform could not hand
 * back to the guest (WHP refused it): rather than lose the machine, stop
 * and tell gdb (SIGTRAP, no breakpoint named). Lock held, CPU's thread.
 * 1 = a debugger took it. */
MAYBE_UNUSED static int gdb_guest_exc(int cpu)
{
    if (!gdb.on || cpu < 0 || cpu >= GDB_CPUS) return 0;
    if (gdb.cpu[cpu].step) { gdb.cpu[cpu].step = 0; gdb_changed(); }
    if (!gdb.ev) { gdb.ev = GDB_EV_GUEST; gdb.ev_cpu = cpu; gdb.ev_hw = 0; }
    ATOM_XCHG(&gdb_released[cpu], 0);
    ATOM_XCHG(&gdb_hold, 1);
    return 1;
}

/* --------------------------------------------------------- the wire */
static const char GDB_HEX[] = "0123456789abcdef";
static int gdb_hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
/* Strict hex number of 1-16 digits, up to a stop character or the end. */
static int gdb_num(const char **p, const char *end, uint64_t *v)
{
    const char *s = *p;
    uint64_t x = 0;
    int n = 0;
    while (s < end && gdb_hexval(*s) >= 0) {
        if (++n > 16) return 0;
        x = x << 4 | (uint64_t)gdb_hexval(*s++);
    }
    if (!n) return 0;
    *v = x; *p = s;
    return 1;
}
/* Thread id: -1 (all), 0 (any) or hex. -> CPU number, -1 all/any; 1 = ok. */
static int gdb_tid(const char **p, const char *end, int *cpu)
{
    if (*p + 2 <= end && (*p)[0] == '-' && (*p)[1] == '1') { *p += 2; *cpu = -1; return 1; }
    uint64_t v;
    if (!gdb_num(p, end, &v)) return 0;
    if (v == 0) { *cpu = -1; return 1; }
    if (v > (uint64_t)gdb_ncpu()) return 0;
    *cpu = (int)v - 1;
    return 1;
}
static int gdb_send_raw(CtlConn *c, const void *p, size_t n)
{
    if (!c->send(c, p, n)) { c->closing = 1; return 0; }
    return 1;
}
/* One packet: $body#xx. Body bytes are sent as given (callers escape). */
static void gdb_put(CtlConn *c, const char *body, size_t n)
{
    if (n > GDB_PKT_MAX) n = GDB_PKT_MAX;
    char *o = gdbc.last;
    uint8_t sum = 0;
    o[0] = '$';
    for (size_t i = 0; i < n; i++) { o[1 + i] = body[i]; sum = (uint8_t)(sum + (uint8_t)body[i]); }
    o[1 + n] = '#'; o[2 + n] = GDB_HEX[sum >> 4]; o[3 + n] = GDB_HEX[sum & 15];
    gdbc.last_n = n + 4;
    gdb_send_raw(c, o, gdbc.last_n);
}
static void gdb_puts(CtlConn *c, const char *s) { gdb_put(c, s, strlen(s)); }

/* A reply under construction (bounded; too long = truncated, callers size requests to fit). */
typedef struct { char b[GDB_PKT_MAX + 1]; size_t n; } GdbOut;
static void go_c(GdbOut *o, char ch) { if (o->n < GDB_PKT_MAX) o->b[o->n++] = ch; }
static void go_s(GdbOut *o, const char *s) { while (*s) go_c(o, *s++); }
static void go_hex(GdbOut *o, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { go_c(o, GDB_HEX[b[i] >> 4]); go_c(o, GDB_HEX[b[i] & 15]); }
}
static void go_le(GdbOut *o, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) { uint8_t b = (uint8_t)(v >> (8 * i)); go_hex(o, &b, 1); }
}
static void go_x(GdbOut *o, uint64_t v)          /* plain hex number */
{
    char t[17];
    int k = 0;
    do { t[k++] = GDB_HEX[v & 15]; v >>= 4; } while (v);
    while (k) go_c(o, t[--k]);
}
CTL_PRINTF(2, 3) static void go_f(GdbOut *o, const char *fmt, ...)
{
    char t[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(t, sizeof t, fmt, a);
    va_end(a);
    go_s(o, t);
}
static void gdb_err(CtlConn *c, int code)
{
    char t[4] = { 'E', GDB_HEX[(code >> 4) & 15], GDB_HEX[code & 15], 0 };
    gdb_puts(c, t);
}

/* ------------------------------------------------- target description */
static const char GDB_XML[] =
    "<?xml version=\"1.0\"?>"
    "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
    "<target version=\"1.0\"><architecture>i386:x86-64</architecture>"
    "<feature name=\"org.gnu.gdb.i386.core\">"
    "<flags id=\"i386_eflags\" size=\"4\">"
    "<field name=\"CF\" start=\"0\" end=\"0\"/><field name=\"\" start=\"1\" end=\"1\"/>"
    "<field name=\"PF\" start=\"2\" end=\"2\"/><field name=\"AF\" start=\"4\" end=\"4\"/>"
    "<field name=\"ZF\" start=\"6\" end=\"6\"/><field name=\"SF\" start=\"7\" end=\"7\"/>"
    "<field name=\"TF\" start=\"8\" end=\"8\"/><field name=\"IF\" start=\"9\" end=\"9\"/>"
    "<field name=\"DF\" start=\"10\" end=\"10\"/><field name=\"OF\" start=\"11\" end=\"11\"/>"
    "<field name=\"NT\" start=\"14\" end=\"14\"/><field name=\"RF\" start=\"16\" end=\"16\"/>"
    "<field name=\"VM\" start=\"17\" end=\"17\"/><field name=\"AC\" start=\"18\" end=\"18\"/>"
    "<field name=\"VIF\" start=\"19\" end=\"19\"/><field name=\"VIP\" start=\"20\" end=\"20\"/>"
    "<field name=\"ID\" start=\"21\" end=\"21\"/></flags>"
    "<reg name=\"rax\" bitsize=\"64\" type=\"int64\"/><reg name=\"rbx\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"rcx\" bitsize=\"64\" type=\"int64\"/><reg name=\"rdx\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"rsi\" bitsize=\"64\" type=\"int64\"/><reg name=\"rdi\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"rbp\" bitsize=\"64\" type=\"data_ptr\"/><reg name=\"rsp\" bitsize=\"64\" type=\"data_ptr\"/>"
    "<reg name=\"r8\" bitsize=\"64\" type=\"int64\"/><reg name=\"r9\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"r10\" bitsize=\"64\" type=\"int64\"/><reg name=\"r11\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"r12\" bitsize=\"64\" type=\"int64\"/><reg name=\"r13\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"r14\" bitsize=\"64\" type=\"int64\"/><reg name=\"r15\" bitsize=\"64\" type=\"int64\"/>"
    "<reg name=\"rip\" bitsize=\"64\" type=\"code_ptr\"/><reg name=\"eflags\" bitsize=\"32\" type=\"i386_eflags\"/>"
    "<reg name=\"cs\" bitsize=\"32\" type=\"int32\"/><reg name=\"ss\" bitsize=\"32\" type=\"int32\"/>"
    "<reg name=\"ds\" bitsize=\"32\" type=\"int32\"/><reg name=\"es\" bitsize=\"32\" type=\"int32\"/>"
    "<reg name=\"fs\" bitsize=\"32\" type=\"int32\"/><reg name=\"gs\" bitsize=\"32\" type=\"int32\"/>"
    "<reg name=\"st0\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st1\" bitsize=\"80\" type=\"i387_ext\"/>"
    "<reg name=\"st2\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st3\" bitsize=\"80\" type=\"i387_ext\"/>"
    "<reg name=\"st4\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st5\" bitsize=\"80\" type=\"i387_ext\"/>"
    "<reg name=\"st6\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st7\" bitsize=\"80\" type=\"i387_ext\"/>"
    "<reg name=\"fctrl\" bitsize=\"32\" type=\"int\" group=\"float\"/><reg name=\"fstat\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
    "<reg name=\"ftag\" bitsize=\"32\" type=\"int\" group=\"float\"/><reg name=\"fiseg\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
    "<reg name=\"fioff\" bitsize=\"32\" type=\"int\" group=\"float\"/><reg name=\"foseg\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
    "<reg name=\"fooff\" bitsize=\"32\" type=\"int\" group=\"float\"/><reg name=\"fop\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
    "</feature><feature name=\"org.gnu.gdb.i386.sse\">"
    "<vector id=\"v4f\" type=\"ieee_single\" count=\"4\"/><vector id=\"v2d\" type=\"ieee_double\" count=\"2\"/>"
    "<vector id=\"v16i8\" type=\"int8\" count=\"16\"/><vector id=\"v8i16\" type=\"int16\" count=\"8\"/>"
    "<vector id=\"v4i32\" type=\"int32\" count=\"4\"/><vector id=\"v2i64\" type=\"int64\" count=\"2\"/>"
    "<union id=\"vec128\"><field name=\"v4_float\" type=\"v4f\"/><field name=\"v2_double\" type=\"v2d\"/>"
    "<field name=\"v16_int8\" type=\"v16i8\"/><field name=\"v8_int16\" type=\"v8i16\"/>"
    "<field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v2_int64\" type=\"v2i64\"/>"
    "<field name=\"uint128\" type=\"uint128\"/></union>"
    "<reg name=\"xmm0\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm1\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm2\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm3\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm4\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm5\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm6\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm7\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm8\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm9\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm10\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm11\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm12\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm13\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"xmm14\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm15\" bitsize=\"128\" type=\"vec128\"/>"
    "<reg name=\"mxcsr\" bitsize=\"32\" type=\"int\" group=\"vector\"/>"
    "</feature><feature name=\"org.gnu.gdb.i386.segments\">"
    "<reg name=\"fs_base\" bitsize=\"64\" type=\"int\"/><reg name=\"gs_base\" bitsize=\"64\" type=\"int\"/>"
    "</feature><feature name=\"org.vslop.x86.sys\">"
    "<reg name=\"k_gs_base\" bitsize=\"64\" type=\"int\" group=\"system\"/>"
    "<reg name=\"cr0\" bitsize=\"64\" type=\"int\" group=\"system\"/><reg name=\"cr2\" bitsize=\"64\" type=\"int\" group=\"system\"/>"
    "<reg name=\"cr3\" bitsize=\"64\" type=\"int\" group=\"system\"/><reg name=\"cr4\" bitsize=\"64\" type=\"int\" group=\"system\"/>"
    "<reg name=\"cr8\" bitsize=\"64\" type=\"int\" group=\"system\"/><reg name=\"efer\" bitsize=\"64\" type=\"int\" group=\"system\"/>"
    "</feature></target>";

/* The program counter gdb sees. In real mode and virtual-8086 mode it is
 * CS base + IP, the linear address memory and breakpoint addresses use, so
 * gdb recognises its own breakpoints and `x/i $pc` shows the right bytes
 * (QEMU reports the bare IP there instead). "monitor realmode off": bare IP. */
static int gdb_pc_linear(const GdbRegs *r) { return !gdbc.raw_ip && (!(r->cr0 & 1) || (r->rflags & 0x20000)); }
static uint64_t gdb_pc(const GdbRegs *r) { return gdb_pc_linear(r) ? (r->base[0] + r->rip) & 0xFFFFFFFFull : r->rip; }
static void gdb_pc_set(GdbRegs *r, uint64_t v)
{
    if (gdb_pc_linear(r)) v = (v - r->base[0]) & 0xFFFF;
    r->rip = v;
}

/* Register n of the layout above: its size in bytes and value (wider ones
 * are zero). 0 = no such register. */
#define GDB_NREGS 66
static int gdb_reg(const GdbRegs *r, int n, uint64_t *v)
{
    static const uint8_t gdb2ctl[16] = { 0, 3, 1, 2, 6, 7, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15 };
    *v = 0;
    if (n < 0 || n >= GDB_NREGS) return 0;
    if (n < 16) { *v = r->gpr[gdb2ctl[n]]; return 8; }
    if (n == 16) { *v = gdb_pc(r); return 8; }
    if (n == 17) { *v = (uint32_t)r->rflags; return 4; }
    if (n < 24) { *v = r->sel[n - 18]; return 4; }
    if (n < 32) return 10;                        /* st0-st7 */
    if (n < 40) return 4;                         /* fctrl..fop */
    if (n < 56) return 16;                        /* xmm0-15 */
    if (n == 56) return 4;                        /* mxcsr */
    const uint64_t rest[9] = { r->base[4], r->base[5], r->k_gs_base, r->cr0, r->cr2, r->cr3, r->cr4, r->cr8, r->efer };
    *v = rest[n - 57];
    return 8;
}
/* Write register n from little-endian bytes; registers gdb may not change
 * are left alone. 1 = it was a writable one. */
static int gdb_reg_set(GdbRegs *r, int n, const uint8_t *b)
{
    static const uint8_t gdb2ctl[16] = { 0, 3, 1, 2, 6, 7, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15 };
    uint64_t v = 0;
    int sz = n < 17 ? 8 : 4;
    for (int i = 0; i < sz; i++) v |= (uint64_t)b[i] << (8 * i);
    if (n >= 0 && n < 16) r->gpr[gdb2ctl[n]] = v;
    else if (n == 16) gdb_pc_set(r, v);
    else if (n == 17) r->rflags = (r->rflags & ~0xFFFFFFFFull) | v | 2;
    else return 0;
    return 1;
}
static int gdb_reg_size(int n) { uint64_t v; GdbRegs z; memset(&z, 0, sizeof z); return gdb_reg(&z, n, &v); }

/* Hex digits -> bytes; exactly n bytes from 2n digits. 1 = ok. */
static int gdb_unhex(const char *s, size_t digits, uint8_t *out, size_t n)
{
    if (digits != 2 * n) return 0;
    for (size_t i = 0; i < n; i++) {
        int h = gdb_hexval(s[2 * i]), l = gdb_hexval(s[2 * i + 1]);
        if (h < 0 || l < 0) return 0;
        out[i] = (uint8_t)(h << 4 | l);
    }
    return 1;
}

/* ---------------------------------------------------- stop and resume */
static int gdb_all_parked(void)
{
    for (int i = 0; i < gdb_ncpu(); i++) if (!ctl_parked[i] || !gdb.cpu[i].valid) return 0;
    return 1;
}
/* Stop every CPU and wait (up to CTL_WAIT_MS). 1 = all stopped. */
static int gdb_stop_all(void)
{
    LOCK();
    for (int i = 0; i < GDB_CPUS; i++) ATOM_XCHG(&gdb_released[i], 0);
    UNLOCK();
    ATOM_XCHG(&gdb_hold, 1);
    for (int ms = 0; ms < CTL_WAIT_MS; ms += 5) {
        ctl_plat_kick(1);
        LOCK();
        int all = gdb_all_parked();
        UNLOCK();
        if (all) return 1;
        host_sleep_ms(5);
    }
    return 0;
}
static void gdb_stop_reply(CtlConn *c)
{
    GdbOut o;
    o.n = 0;
    /* The CPU that stopped becomes the one g/p/m/Z use, as gdbserver does:
     * gdb (12) sends Hg0 once at attach and then reads registers after a
     * stop with a bare "g", expecting the stopped thread's. Without this a
     * stop on CPU 1 was answered with CPU 0's registers; gdb found no
     * breakpoint at that PC, took it for one already removed and silently
     * continued - for ever (WHP, 2026-12-18; the bench's odd stepi results
     * of 2026-12-17 21:46 item 5 and the "Thread 2 ... rip of thread 1"
     * stops likely have the same cause). */
    if (gdb.ev_cpu >= 0 && gdb.ev_cpu < gdb_ncpu()) gdbc.gcpu = gdb.ev_cpu;
    int sig = gdb.ev == GDB_EV_INT ? 2 : 5;
    go_f(&o, "T%02x", sig);
    if (gdb.ev == GDB_EV_SW) go_s(&o, "swbreak:;");
    if (gdb.ev == GDB_EV_HW) go_s(&o, "hwbreak:;");
    if (gdb.ev == GDB_EV_WATCH) {
        go_s(&o, gdb.hw[gdb.ev_hw].type == 1 ? "watch:" : "awatch:");
        go_x(&o, gdb.hw[gdb.ev_hw].addr);
        go_c(&o, ';');
    }
    go_s(&o, "thread:");
    go_x(&o, (uint64_t)gdb.ev_cpu + 1);
    go_c(&o, ';');
    gdb_put(c, o.b, o.n);
}
/* A step of CPU `cpu` whose next instruction is HLT ends at once, RIP past
 * it, without running the CPU: run, it would sleep until its next
 * interrupt, which in a tickless idle guest with the other CPUs stopped
 * may never come, and gdb would wait forever (bench report 2026-12-17
 * 18:51). A HLT that returns at once is one an interrupt woke: every OS
 * idle loop allows for that. With interrupts off (a deliberate stop) the
 * CPU steps onto it as usual. Lock held. 1 = done. */
static int gdb_step_hlt(int cpu)
{
    GdbRegs *r = &gdb.cpu[cpu].r;
    uint64_t pa, left;
    if (!gdb.cpu[cpu].valid || !(r->rflags & 0x200)) return 0;
    uint64_t lin = r->base[0] + r->rip;
    if (r->bits != 64) lin &= 0xFFFFFFFFull;
    if (!gdb_v2p(r, lin, &pa, &left)) return 0;
    const uint8_t *g = gpa_ptr(pa, 1);
    if (!g || *g != 0xF4 || gdb_sw_find(pa) >= 0) return 0;
    r->rip += 1;
    if (r->bits == 16) r->rip &= 0xFFFF;
    gdb.cpu[cpu].dirty = 1;
    return 1;
}
/* Let the guest run: all CPUs (step < 0), or only CPU `step` for one instruction. */
static void gdb_resume(CtlConn *c, int step, const char *addr, const char *end)
{
    int cpu = step >= 0 ? step : gdbc.gcpu;
    if (addr && addr < end) {                       /* "c ADDR" / "s ADDR": resume there */
        uint64_t a;
        if (!gdb_num(&addr, end, &a) || addr != end) { gdb_err(c, 22); return; }
        if (cpu >= 0 && gdb.cpu[cpu].valid) { gdb_pc_set(&gdb.cpu[cpu].r, a); gdb.cpu[cpu].dirty = 1; }
    }
    if (step >= 0 && !(gdb_plat_caps() & GDB_CAN_STEP)) { gdb_err(c, 1); return; }
    LOCK();
    gdb.ev = GDB_EV_NONE;
    gdbc.running = 1;
    gdbc.stop_tries = 0;
    if (step >= 0 && gdb_step_hlt(step)) {         /* done without running: see gdb_step_hlt() */
        gdb.ev = GDB_EV_STEP; gdb.ev_cpu = step; gdb.ev_hw = 0;
        UNLOCK();
    } else if (step >= 0) {
        gdb.cpu[step].step = 1;
        gdb_changed();
        UNLOCK();
        ATOM_XCHG(&gdb_released[step], 1);
    } else {
        UNLOCK();
        ATOM_XCHG(&gdb_hold, 0);
    }
}
/* Server thread, while the guest runs: once something stopped it and every
 * CPU is parked, tell gdb. */
static void gdb_poll(CtlConn *c)
{
    if (!gdbc.running) return;
    LOCK();
    int ev = gdb.ev;
    UNLOCK();
    if (!ev) return;
    ATOM_XCHG(&gdb_hold, 1);
    LOCK();
    int all = gdb_all_parked();
    UNLOCK();
    if (!all) {
        static int seen, on;
        static uint64_t last;
        if (debug_on("gdb", &seen, &on) && host_ns() - last > 1000000000ull) {   /* VSLOP_DEBUG=gdb: who keeps it waiting */
            last = host_ns();
            fprintf(stderr, "gdb: stop (event %d on CPU %d) waits for:", ev, gdb.ev_cpu);
            for (int i = 0; i < gdb_ncpu(); i++)
                if (!ctl_parked[i] || !gdb.cpu[i].valid) fprintf(stderr, " CPU %d (%s)", i, ctl_parked[i] ? "no registers" : "not parked");
            fprintf(stderr, "\n");
        }
        ctl_plat_kick(1);
        return;
    }
    gdbc.running = 0;
    gdb_stop_reply(c);
}
static void gdb_interrupt(void)
{
    LOCK();
    if (!gdb.ev) { gdb.ev = GDB_EV_INT; gdb.ev_cpu = gdbc.ccpu >= 0 ? gdbc.ccpu : 0; }
    int stepping = 0;
    for (int i = 0; i < GDB_CPUS; i++) { stepping |= gdb.cpu[i].step; gdb.cpu[i].step = 0; ATOM_XCHG(&gdb_released[i], 0); }
    if (stepping) gdb_changed();
    UNLOCK();
    ATOM_XCHG(&gdb_hold, 1);
    ctl_plat_kick(1);
}

/* Debugger gone (D, k, or the connection closed): breakpoints out, guest runs. */
static void gdb_detach(void)
{
    if (!gdb.on) return;
    if (gdbc.running) gdb_stop_all();              /* best effort: memory is restored either way */
    LOCK();
    for (int i = 0; i < GDB_SWBP_MAX; i++) if (gdb.sw[i].used) gdb_sw_drop(i);
    memset(gdb.hw, 0, sizeof gdb.hw);
    for (int i = 0; i < GDB_CPUS; i++) { gdb.cpu[i].step = 0; gdb.cpu[i].rewind = 0; ATOM_XCHG(&gdb_released[i], 0); }
    gdb.on = 0;
    gdb.ev = GDB_EV_NONE;
    gdb_changed();
    gdb_plat_intercepts(0, 0);
    UNLOCK();
    gdbc.running = 0;
    ATOM_XCHG(&gdb_hold, 0);
}

/* The "gdb" control command: stop the machine, switch to RSP. */
static void gdb_attach(CtlConn *c)
{
    LOCK();
    memset(&gdbc, 0, sizeof gdbc);
    gdbc.ccpu = -1;
    memset(gdb.sw, 0, sizeof gdb.sw);
    gdb.nsw = 0;
    memset(gdb.hw, 0, sizeof gdb.hw);
    for (int i = 0; i < GDB_CPUS; i++) gdb.cpu[i].valid = gdb.cpu[i].dirty = gdb.cpu[i].rewind = gdb.cpu[i].step = 0;
    gdb.on = 1;
    gdb.ev = GDB_EV_ATTACH; gdb.ev_cpu = 0;
    gdb_changed();
    UNLOCK();
    /* CPUs already parked by "pause" saved no registers: let them through once */
    if (ctl_paused) { LOCK(); ctl_paused = 0; UNLOCK(); }
    if (!gdb_stop_all()) {
        gdb_detach();
        ctl_reply(c, "ERR gdb: not every CPU stopped within %d ms", CTL_WAIT_MS);
        return;
    }
    /* #DB stays on for the whole session (hardware breakpoints, watchpoints
     * and single-step all need it, and recomputing it per state change -
     * even synchronized - buys nothing a guest is likely to notice: see
     * gdb_plat_intercepts()'s comment). #BP starts off; the Z/z handler
     * turns it on only once a software breakpoint actually exists. */
    LOCK(); gdb_plat_intercepts(0, 1); UNLOCK();
    int caps = gdb_plat_caps();
    ctl_reply(c, "OK gdb: %d CPU%s stopped, now speaking the GDB remote protocol%s", gdb_ncpu(), gdb_ncpu() > 1 ? "s" : "",
              (caps & 7) == 7 ? "" : " (this system cannot do every kind of breakpoint or stepping)");
    if (!c->closing) c->gdb = 1;
}

/* ------------------------------------------------------------ monitor */
static void gdb_monitor(CtlConn *c, const char *cmd)
{
    GdbOut t;
    t.n = 0;
    char txt[512];
    const GdbRegs *r = &gdb.cpu[gdbc.gcpu].r;
    uint64_t a = 0;
    const char *p = cmd + 4, *end = cmd + strlen(cmd);
    if (!strcmp(cmd, "phys")) { gdbc.phys = 1; snprintf(txt, sizeof txt, "memory addresses are now guest-physical\n"); }
    else if (!strcmp(cmd, "virt")) { gdbc.phys = 0; snprintf(txt, sizeof txt, "memory addresses are now linear (through CPU %d's page tables)\n", gdbc.gcpu); }
    else if (!strncmp(cmd, "v2p ", 4)) {
        if (p[0] == '0' && p[1] == 'x') p += 2;
        if (!gdb_num(&p, end, &a) || p != end) snprintf(txt, sizeof txt, "usage: monitor v2p ADDR (hex)\n");
        else {
            uint64_t pa, left;
            if (gdb_v2p(r, a, &pa, &left)) snprintf(txt, sizeof txt, "%llx -> physical %llx\n", (unsigned long long)a, (unsigned long long)pa);
            else snprintf(txt, sizeof txt, "%llx is not mapped by CPU %d's page tables\n", (unsigned long long)a, gdbc.gcpu);
        }
    } else if (!strcmp(cmd, "realmode on") || !strcmp(cmd, "realmode off")) {
        gdbc.raw_ip = cmd[10] == 'f';
        snprintf(txt, sizeof txt, gdbc.raw_ip ? "real mode: pc is the bare IP (re-read registers: maintenance flush register-cache)\n"
                                              : "real mode: pc is CS base + IP, a linear address (re-read registers: maintenance flush register-cache)\n");
    } else if (!strcmp(cmd, "swbp dr") || !strcmp(cmd, "swbp int3")) {
        gdbc.no_sw_dr = cmd[5] == 'i';
        snprintf(txt, sizeof txt, !(gdb_plat_caps() & GDB_CAN_SW_DR) ? "software breakpoints are INT3 on this system\n"
                 : gdbc.no_sw_dr ? "new software breakpoints are INT3 (the guest's own INT3 then exits to vslop)\n"
                                 : "new software breakpoints go to a free debug register first, then INT3\n");
    } else if (!strcmp(cmd, "help") || !*cmd)
        snprintf(txt, sizeof txt, "vslop monitor commands:\n  phys        m/M/Z0 addresses are guest-physical\n"
                 "  virt        ... linear, through the selected CPU's page tables (the default)\n"
                 "  v2p ADDR    translate a linear address (hex)\n"
                 "  realmode on|off  real/vm86 mode pc: CS base + IP (on, the default) or bare IP\n"
                 "  swbp dr|int3     where new software breakpoints go (WHP: dr, a free debug register, first)\n");
    else snprintf(txt, sizeof txt, "unknown monitor command (try: monitor help)\n");
    go_c(&t, 'O');
    go_hex(&t, txt, strlen(txt));
    gdb_put(c, t.b, t.n);
    gdb_puts(c, "OK");
}

/* ----------------------------------------------------------- packets */
static int gdb_starts(const char *p, const char *end, const char *s)
{
    size_t n = strlen(s);
    return (size_t)(end - p) >= n && !memcmp(p, s, n);
}
/* "ADDR,LEN" with LEN <= max. 1 = ok; *p is past it. */
static int gdb_addr_len(const char **p, const char *end, uint64_t *a, uint64_t *n, uint64_t max)
{
    if (!gdb_num(p, end, a) || *p >= end || **p != ',') return 0;
    (*p)++;
    return gdb_num(p, end, n) && *n <= max;
}

static void gdb_vcont(CtlConn *c, const char *p, const char *end)
{
    int step = -2, cont = 0;
    while (p < end) {
        if (*p++ != ';' || p >= end) { gdb_err(c, 22); return; }
        char a = *p++;
        if (a == 'C' || a == 'S') {                /* a signal number: ignored */
            uint64_t sig;
            if (!gdb_num(&p, end, &sig)) { gdb_err(c, 22); return; }
        } else if (a != 'c' && a != 's') { gdb_err(c, 22); return; }
        int cpu = -1;
        if (p < end && *p == ':') { p++; if (!gdb_tid(&p, end, &cpu)) { gdb_err(c, 22); return; } }
        if (a == 's' || a == 'S') { if (step == -2) step = cpu >= 0 ? cpu : gdbc.gcpu; }
        else cont = 1;
    }
    if (step >= 0) gdb_resume(c, step, NULL, NULL);
    else if (cont) gdb_resume(c, -1, NULL, NULL);
    else gdb_err(c, 22);
}

static void gdb_query(CtlConn *c, const char *p, const char *end)
{
    GdbOut o;
    o.n = 0;
    if (gdb_starts(p, end, "qSupported")) {
        go_f(&o, "PacketSize=%x;qXfer:features:read+;swbreak+;hwbreak+;QStartNoAckMode+;vContSupported+", GDB_PKT_MAX);
    } else if (gdb_starts(p, end, "qXfer:features:read:")) {
        const char *q = p + 20;
        if (!gdb_starts(q, end, "target.xml:")) { gdb_err(c, 0); return; }
        q += 11;
        uint64_t off, n;
        if (!gdb_addr_len(&q, end, &off, &n, UINT64_MAX) || q != end) { gdb_err(c, 22); return; }
        uint64_t total = sizeof GDB_XML - 1;
        if (n > GDB_PKT_MAX / 2) n = GDB_PKT_MAX / 2;   /* room for escapes */
        if (off >= total) { gdb_puts(c, "l"); return; }
        if (n > total - off) n = total - off;
        go_c(&o, off + n >= total ? 'l' : 'm');
        for (uint64_t i = off; i < off + n; i++) {
            char ch = GDB_XML[i];
            if (ch == '$' || ch == '#' || ch == '}' || ch == '*') { go_c(&o, '}'); go_c(&o, (char)(ch ^ 0x20)); }
            else go_c(&o, ch);
        }
    } else if (gdb_starts(p, end, "qfThreadInfo")) {
        go_c(&o, 'm');
        for (int i = 0; i < gdb_ncpu(); i++) { if (i) go_c(&o, ','); go_x(&o, (uint64_t)i + 1); }
    } else if (gdb_starts(p, end, "qsThreadInfo")) {
        go_c(&o, 'l');
    } else if (p + 2 == end && p[1] == 'C') {      /* qC */
        go_s(&o, "QC");
        go_x(&o, (uint64_t)gdbc.gcpu + 1);
    } else if (gdb_starts(p, end, "qThreadExtraInfo,")) {
        const char *q = p + 17;
        int cpu;
        if (!gdb_tid(&q, end, &cpu) || q != end || cpu < 0) { gdb_err(c, 22); return; }
        char t[64];
        const GdbRegs *r = &gdb.cpu[cpu].r;
        snprintf(t, sizeof t, "CPU %d, %d-bit", cpu, gdb.cpu[cpu].valid ? r->bits : 0);
        go_hex(&o, t, strlen(t));
    } else if (gdb_starts(p, end, "qAttached")) {
        go_c(&o, '1');                             /* detach, never kill, when gdb quits */
    } else if (gdb_starts(p, end, "qRcmd,")) {
        const char *q = p + 6;
        char cmd[128];
        size_t digits = (size_t)(end - q);
        if (digits % 2 || digits / 2 >= sizeof cmd || !gdb_unhex(q, digits, (uint8_t *)cmd, digits / 2)) { gdb_err(c, 22); return; }
        cmd[digits / 2] = 0;
        if (strlen(cmd) != digits / 2) { gdb_err(c, 22); return; }
        gdb_monitor(c, cmd);
        return;
    } else if (gdb_starts(p, end, "qSymbol")) {
        go_s(&o, "OK");
    }
    gdb_put(c, o.b, o.n);                          /* empty: not supported */
}

/* One packet body (checksum already good). */
static void gdb_packet(CtlConn *c, const char *p, size_t len)
{
    const char *end = p + len;
    GdbOut o;
    o.n = 0;
    if (!len) { gdb_puts(c, ""); return; }
    char k = p[0];
    if (gdbc.running) { gdb_err(c, 5); return; }   /* all-stop: nothing but ^C while it runs */
    if (gdbc.gcpu < 0 || gdbc.gcpu >= gdb_ncpu()) gdbc.gcpu = 0;
    GdbRegs *r = &gdb.cpu[gdbc.gcpu].r;
    int rv = gdb.cpu[gdbc.gcpu].valid;
    switch (k) {
    case '?':
        if (!gdb.ev) { gdb.ev = GDB_EV_ATTACH; gdb.ev_cpu = 0; }
        gdb_stop_reply(c);
        return;
    case 'q':
        gdb_query(c, p, end);
        return;
    case 'Q':
        if (gdb_starts(p, end, "QStartNoAckMode") && len == 15) { gdb_puts(c, "OK"); gdbc.noack = 1; return; }
        break;
    case 'v':
        if (len == 6 && gdb_starts(p, end, "vCont?")) { gdb_puts(c, "vCont;c;C;s;S"); return; }
        if (gdb_starts(p, end, "vCont;")) { gdb_vcont(c, p + 5, end); return; }
        break;                                     /* vMustReplyEmpty and the rest */
    case 'H': {
        const char *q = p + 2;
        int cpu;
        if (len < 3 || (p[1] != 'g' && p[1] != 'c') || !gdb_tid(&q, end, &cpu) || q != end) { gdb_err(c, 22); return; }
        if (p[1] == 'g') { if (cpu >= 0) gdbc.gcpu = cpu; }
        else gdbc.ccpu = cpu;
        gdb_puts(c, "OK");
        return; }
    case 'T': {
        const char *q = p + 1;
        int cpu;
        if (gdb_tid(&q, end, &cpu) && q == end) gdb_puts(c, "OK"); else gdb_err(c, 1);
        return; }
    case 'g':
        if (!rv) { gdb_err(c, 5); return; }
        for (int n = 0; n < GDB_NREGS; n++) {
            uint64_t v;
            int sz = gdb_reg(r, n, &v);
            if (sz <= 8) go_le(&o, v, sz);
            else for (int i = 0; i < sz; i++) go_s(&o, "00");
        }
        gdb_put(c, o.b, o.n);
        return;
    case 'G': {
        if (!rv) { gdb_err(c, 5); return; }
        size_t at = 1;
        GdbRegs nr = *r;
        for (int n = 0; n < GDB_NREGS; n++) {
            int sz = gdb_reg_size(n);
            uint8_t b[16];
            if (len - at < (size_t)sz * 2 || !gdb_unhex(p + at, (size_t)sz * 2, b, (size_t)sz)) { gdb_err(c, 22); return; }
            gdb_reg_set(&nr, n, b);
            at += (size_t)sz * 2;
        }
        if (at != len) { gdb_err(c, 22); return; }
        *r = nr;
        gdb.cpu[gdbc.gcpu].dirty = 1;
        gdb_puts(c, "OK");
        return; }
    case 'p': case 'P': {
        const char *q = p + 1;
        uint64_t n;
        if (!rv) { gdb_err(c, 5); return; }
        if (!gdb_num(&q, end, &n) || n >= GDB_NREGS || (k == 'p' && q != end) || (k == 'P' && (q >= end || *q != '='))) {
            gdb_err(c, 22); return;
        }
        uint64_t v;
        int sz = gdb_reg(r, (int)n, &v);
        if (k == 'p') {
            if (sz <= 8) go_le(&o, v, sz); else for (int i = 0; i < sz; i++) go_s(&o, "00");
            gdb_put(c, o.b, o.n);
            return;
        }
        q++;
        uint8_t b[16];
        if (!gdb_unhex(q, (size_t)(end - q), b, (size_t)sz)) { gdb_err(c, 22); return; }
        if (!gdb_reg_set(r, (int)n, b)) { gdb_err(c, 1); return; }
        gdb.cpu[gdbc.gcpu].dirty = 1;
        gdb_puts(c, "OK");
        return; }
    case 'm': case 'M': {
        const char *q = p + 1;
        uint64_t a, n;
        static uint8_t buf[GDB_MEM_MAX];
        if (!gdb_addr_len(&q, end, &a, &n, GDB_MEM_MAX)) { gdb_err(c, 22); return; }
        if (!rv && !gdbc.phys) { gdb_err(c, 5); return; }
        if (k == 'm') {
            if (q != end) { gdb_err(c, 22); return; }
            LOCK();
            size_t got = gdb_mem(r, gdbc.phys, a, buf, (size_t)n, 0);
            UNLOCK();
            if (!got && n) { gdb_err(c, 14); return; }
            go_hex(&o, buf, got);
            gdb_put(c, o.b, o.n);
            return;
        }
        if (q >= end || *q != ':' || !gdb_unhex(q + 1, (size_t)(end - q - 1), buf, (size_t)n)) { gdb_err(c, 22); return; }
        LOCK();
        size_t put = gdb_mem(r, gdbc.phys, a, buf, (size_t)n, 1);
        UNLOCK();
        if (put != n) gdb_err(c, 14); else gdb_puts(c, "OK");
        return; }
    case 'Z': case 'z': {
        const char *q = p + 1;
        uint64_t z, a, kind;
        if (!gdb_num(&q, end, &z) || q >= end || *q++ != ',' || !gdb_addr_len(&q, end, &a, &kind, 16)) { gdb_err(c, 22); return; }
        if (q != end && *q != ';') { gdb_err(c, 22); return; }   /* ";cond..." lists: ignored */
        if (z > 4 || z == 3) break;                /* not supported: empty reply */
        int caps = gdb_plat_caps(), e = 0;
        if (z == 0 && !(caps & GDB_CAN_SW)) { gdb_err(c, 1); return; }
        if (z != 0 && !(caps & GDB_CAN_HW)) { gdb_err(c, 1); return; }
        if (z == 0 && !rv && !gdbc.phys) { gdb_err(c, 5); return; }
        LOCK();
        if (z == 0 && k == 'Z' && (caps & GDB_CAN_SW_DR) && !gdbc.phys && !gdbc.no_sw_dr && gdb_sw_dr(a) == 0) e = 0;
        else if (z == 0 && k == 'z' && gdb_sw_dr_remove(a)) e = 0;
        else if (z == 0) e = k == 'Z' ? gdb_sw_insert(r, gdbc.phys, a) : gdb_sw_remove(r, gdbc.phys, a);
        else if (k == 'Z') e = gdb_hw_insert(rv ? r : NULL, (int)z, a, kind);
        else gdb_hw_remove((int)z, a, kind);
        if (k == 'z') gdb_sw_to_dr();
        gdb_changed();
        if (!e) gdb_plat_intercepts(gdb.nsw > 0, 1);   /* #BP only while an INT3 breakpoint exists */
        UNLOCK();
        if (e) gdb_err(c, e); else gdb_puts(c, "OK");
        return; }
    case 'c': gdb_resume(c, -1, p + 1, end); return;
    case 's': gdb_resume(c, gdbc.ccpu >= 0 ? gdbc.ccpu : gdbc.gcpu, p + 1, end); return;
    case 'C': case 'S': {                          /* with a signal: ignored */
        const char *q = p + 1;
        uint64_t sig;
        if (!gdb_num(&q, end, &sig)) { gdb_err(c, 22); return; }
        if (q < end && *q == ';') q++;
        gdb_resume(c, k == 'C' ? -1 : (gdbc.ccpu >= 0 ? gdbc.ccpu : gdbc.gcpu), q, end);
        return; }
    case 'D':
        gdb_puts(c, "OK");
        gdb_detach();
        c->gdb = 0;
        c->closing = 1;
        return;
    case 'k':
        gdb_detach();
        c->gdb = 0;
        c->closing = 1;
        return;
    default:
        break;
    }
    gdb_puts(c, "");
}

/* Bytes from the client while in GDB mode. */
static void gdb_feed(CtlConn *c, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n && !c->closing && c->gdb; i++) {
        uint8_t b = p[i];
        switch (gdbc.state) {
        case 0:
            if (b == '$') { gdbc.state = 1; gdbc.n = 0; gdbc.sum = 0; gdbc.overflow = 0; }
            else if (b == 0x03) { if (gdbc.running) gdb_interrupt(); }
            else if (b == '-' && !gdbc.noack && gdbc.last_n) gdb_send_raw(c, gdbc.last, gdbc.last_n);
            break;                                 /* '+' and noise: nothing */
        case 1:
            if (b == '#') { gdbc.state = 2; break; }
            if (b == '$') { gdbc.n = 0; gdbc.sum = 0; gdbc.overflow = 0; break; }   /* starts over */
            gdbc.sum = (uint8_t)(gdbc.sum + b);
            if (gdbc.n < GDB_PKT_MAX) gdbc.pkt[gdbc.n++] = (char)b; else gdbc.overflow = 1;
            break;
        case 2: case 3: {
            int v = gdb_hexval((char)b);
            if (v < 0) { gdbc.state = 0; if (!gdbc.noack) gdb_send_raw(c, "-", 1); break; }
            if (gdbc.state == 2) { gdbc.want = (uint8_t)(v << 4); gdbc.state = 3; break; }
            gdbc.want |= (uint8_t)v;
            gdbc.state = 0;
            if (gdbc.want != gdbc.sum) { if (!gdbc.noack) gdb_send_raw(c, "-", 1); break; }
            if (!gdbc.noack) gdb_send_raw(c, "+", 1);
            if (gdbc.overflow) { gdb_err(c, 22); break; }
            gdbc.pkt[gdbc.n] = 0;
            gdb_packet(c, gdbc.pkt, gdbc.n);
            break; }
        }
    }
    if (c->gdb) gdb_poll(c);
}
