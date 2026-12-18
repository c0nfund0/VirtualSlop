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
#ifndef VSLOP_CTL_GDBSTUB_H
#define VSLOP_CTL_GDBSTUB_H
#include "core/base.h"
#include "ctl/control.h"
#define GDB_PKT_MAX   16384          /* longest packet body taken or sent ("PacketSize") */
#define GDB_MEM_MAX   (GDB_PKT_MAX / 2 - 32)  /* most bytes one m/M moves */
#define GDB_SWBP_MAX  256
#define GDB_CPUS      64

/* ------------------------------------------------- platform contract
 * On CPU `cpu`'s own thread, guest not running on it: */
int  gdb_plat_get(int cpu, GdbRegs *r);            /* 1 = read */
int  gdb_plat_set(int cpu, const GdbRegs *r);      /* gpr, rip, rflags only; 1 = written */
void gdb_plat_debug(int cpu, const GdbDebug *d);   /* single step, DR0-3/DR7: this CPU's own registers only */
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
void gdb_plat_intercepts(int bp, int db);
/* Any thread: what this platform can do, GDB_CAN_* bits. */
int  gdb_plat_caps(void);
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
typedef struct { uint64_t addr; int type, len, used, z0; } GdbHwBp;
struct gdb_state {
    int on;                           
    volatile atom_t gen;              
    GdbSwBp sw[GDB_SWBP_MAX];
    int nsw;
    GdbHwBp hw[4];
    struct {
        GdbRegs r;
        int valid, dirty, rewind, step;
        volatile atom_t applied;      
    } cpu[GDB_CPUS];
    int ev, ev_cpu, ev_hw;            
};
extern struct gdb_state gdb;
struct gdbc_state {
    int state;                        
    size_t n;
    uint8_t sum, want;
    int overflow, noack, running, phys, raw_ip, no_sw_dr;
    int gcpu, ccpu;                   
    char pkt[GDB_PKT_MAX + 1];
    char last[GDB_PKT_MAX + 8];       
    size_t last_n;
    int stop_tries;
};
extern struct gdbc_state gdbc;
int gdb_v2p(const GdbRegs *r, uint64_t va, uint64_t *pa, uint64_t *left);
uint64_t gdb_dr7(void);
void gdb_park_enter(int cpu);
int gdb_session_on(void);
int gdb_parked_ready(int cpu);
void gdb_park_leave(int cpu);
void gdb_sync(int cpu);
void gdb_vm_created(void);
int gdb_exit(int cpu, int vector, uint64_t dr6, int *at_insn);
int gdb_guest_exc(int cpu);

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

/* Register n of the layout above: its size in bytes and value (wider ones
 * are zero). 0 = no such register. */
#define GDB_NREGS 66
int gdb_reg_size(int n);
void gdb_poll(CtlConn *c);
void gdb_detach(void);
void gdb_attach(CtlConn *c);
void gdb_feed(CtlConn *c, const uint8_t *p, size_t n);

#endif /* VSLOP_CTL_GDBSTUB_H */
