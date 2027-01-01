/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * snap_fmt.h - the snapshot file format: buffers, sections, tags, CPU state, snap_fail().
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_SNAP_FMT_H
#define VSLOP_CORE_SNAP_FMT_H
#include "core/base.h"
#define SNAP_MAGIC 0x504E5356u   /* "VSNP" little-endian */
/* Version 2 (2026-12-17, bench report 18:13): section lengths widened from
 * u32 to u64 - a RAM section at exactly 4 GiB wrote a u32 length of 0 under
 * version 1, truncating the file to a few hundred bytes while still
 * replying "OK snapshot saved". No version-1 file has ever been produced
 * outside a small (16 MB) bench test, so this is a clean break, not a
 * migration.
 * Version 3 (2026-12-17): added SNAP_T_CPU, one section per vCPU. Loading a
 * version-2 file now fails the version check instead of silently treating
 * it as having zero CPU sections (which snap_apply()'s own required-section
 * check would also now catch, since cpu_required is never 0 - g_ncpu is at
 * least 1 - but failing at the header is the clearer error). No version-2
 * file has been produced outside this repository's own tests either. */
/* Version 4 (2026-12-18): CPU sections gain MSRs, XSAVE, the local APIC
 * and pending events; sections for every later device module.
 * Version 5 (2026-12-18): SNAP_T_FWV, the UEFI variable store (-bios-vars). */
#define SNAP_VERSION 5u
/* Version 6 (0.6.5): Hyper-V enlightenments (-hyperv) - section HYV0 (the
 * features and the partition's reference time) before the CPUs, and each
 * CPU section followed by its synthetic MSRs and the hypervisor's SynIC
 * pages and timer block (snap_save_cpu()). Written only while -hyperv is
 * on, so every other snapshot stays format 5 and loads in older vslops;
 * those refuse a format 6 file by its number. */
#define SNAP_VERSION_HV 6u
/* Version 7 (0.6.5): nested virtualization (-nested) with a hypervisor
 * running in the guest - each CPU section ends with the guest
 * hypervisor's state (snap_save_cpu(): the nested MSRs, then the
 * platform's nested-state block), after the Hyper-V part when HYV0 is
 * there (format 7 has HYV0 exactly when -hyperv is on). Written only
 * when a CPU carries such state, so every other snapshot stays format 5
 * or 6 and loads in older vslops; those refuse a format 7 file by its
 * number. */
#define SNAP_VERSION_NEST 7u
/* Everything in a snapshot but RAM is below this (virtio-gpu's resources,
 * the VGA framebuffer, the UEFI store, 64 CPUs): snap_read() refuses a larger file
 * before allocating for it. */
#define SNAP_DEV_BYTES_MAX (1ull << 30)
#define SNAP_RAM_AT 32u   /* header (magic, version, RAM sizes) + the RAM section's tag and length */

typedef struct { uint8_t *p; size_t n, cap; } SnapBuf;
uint8_t *snap_reserve(SnapBuf *b, size_t n);
void snap_put(SnapBuf *b, const void *d, size_t n);
void snap_pu8(SnapBuf *b, uint8_t v);
void snap_pu16(SnapBuf *b, uint16_t v);
void snap_pu32(SnapBuf *b, uint32_t v);
void snap_pu64(SnapBuf *b, uint64_t v);
void snap_section(SnapBuf *out, uint32_t tag, SnapBuf *body);

typedef struct { const uint8_t *p; size_t n, i; int bad; } SnapRd;
int snap_gu8(SnapRd *r, uint8_t *v);
int snap_gu16(SnapRd *r, uint16_t *v);
int snap_gu32(SnapRd *r, uint32_t *v);
int snap_gu64(SnapRd *r, uint64_t *v);
int snap_get(SnapRd *r, void *d, size_t n);
uint64_t snap_t_save(uint64_t now, uint64_t t);
uint64_t snap_t_load(uint64_t now, uint64_t off);

#define SNAP_TAG4(a, b, c, d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
                                ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
#define SNAP_T_RAM  SNAP_TAG4('R', 'A', 'M', '0')
#define SNAP_T_PIC  SNAP_TAG4('P', 'I', 'C', '0')
#define SNAP_T_PIT  SNAP_TAG4('P', 'I', 'T', '0')
#define SNAP_T_P61  SNAP_TAG4('P', '6', '1', '0')
#define SNAP_T_CMOS SNAP_TAG4('C', 'M', 'S', '0')
#define SNAP_T_KBD  SNAP_TAG4('K', 'B', 'D', '0')
#define SNAP_T_UART SNAP_TAG4('U', 'R', 'T', '0')
#define SNAP_T_CPU  SNAP_TAG4('C', 'P', 'U', '0')   /* one section per vCPU; the index is its first field */

/* Per-vCPU state (Stage V design's own checklist). A segment or table
 * register's `attrib` is the standard hardware "access rights" encoding
 * (Intel SDM Vol 3C 24.4.1, also what VMX/VMCB and WHV_X64_SEGMENT_REGISTER.
 * Attributes use): bits 3:0 type, 4 S, 6:5 DPL, 7 present, 12 AVL, 13 L,
 * 14 D/B, 15 G. Both platforms' cpu_state_get()/cpu_state_set() convert
 * their own register shape into and out of this one.
 *
 * Third increment (2026-12-18): everything else a running CPU holds.
 *  - msr[]: the MSRs in SNAP_MSRS below that this platform can read (TSC
 *    first, so a restore sets it before anything measured against it).
 *  - xsave[]: x87, SSE, AVX... as the processor's own XSAVE area
 *    (KVM_GET_XSAVE; WHvGetVirtualProcessorXsaveState), with XCR0.
 *  - lapic[]: the local APIC's register page, timer and IRR/ISR/TMR included
 *    (KVM_GET_LAPIC; WHvGetVirtualProcessorInterruptControllerState2).
 *  - ev[]: the interrupt/exception/NMI the CPU is about to take, interrupt
 *    shadow, NMI masking, and the CPU's run state (halted, waiting for
 *    SIPI...): KVM_GET_VCPU_EVENTS + KVM_GET_MP_STATE; WHP's
 *    PendingInterruption, InterruptState, PendingEvent,
 *    DeliverabilityNotifications and InternalActivityState registers.
 * lapic[] and ev[] are each platform's own encoding (written field by field
 * by the platform, never as a raw struct), so `plat` says whose: a
 * snapshot from a KVM host refuses to load on WHP and the other way round,
 * rather than being misread. The plain registers above stay
 * platform-neutral. */
#define SNAP_MSR_MAX   64
#define SNAP_LAPIC_MAX 4096
#define SNAP_XSAVE_MAX 16384
#define SNAP_EV_MAX    256
#define SNAP_HV_MSR_MAX  40     /* >= HV_SNAP_NMSRS (core/cpu_hyperv.h) */
#define SNAP_HV_NBLOBS   3      /* HV_NBLOBS */
#define SNAP_HV_BLOB_MAX 4096   /* HV_SNAP_BLOB_MAX */
#define SNAP_NEST_MSR_MAX 4     /* SNAP_NEST_MSRS below */
#define SNAP_NEST_MAX 16384     /* the platform's nested-state block: KVM's is at most 128 + 8192 bytes, WHP's 8192 */
/* The MSRs of the guest's own hypervisor a format 7 snapshot keeps besides
 * the platform's nested-state block, in restore order (each platform
 * saves the ones it can read): Intel's feature control (KVM leaves VMX
 * operation when it is written 0, so it goes first, as QEMU does), AMD's
 * VM_CR and host save area (VM_HSAVE_PA: not in KVM's nested state). */
static const uint32_t SNAP_NEST_MSRS[] = { 0x3A, 0xC0010114u, 0xC0010117u };
#define SNAP_NEST_NMSRS ((int)(sizeof SNAP_NEST_MSRS / sizeof SNAP_NEST_MSRS[0]))
/* MSRs a snapshot keeps, in restore order. Each platform saves the ones it
 * can read and skips the rest; APIC_BASE (1Bh) is set before the local
 * APIC page, the others after it. No TSC_DEADLINE: both platforms hide
 * the TSC-deadline timer from the guest (CPUID), so it holds nothing.
 * Since 0.6.5 (T22-21, format unchanged: a list of index/value pairs, an
 * index a vslop does not know is skipped): SPEC_CTRL, XSS and the CET
 * MSRs. A load into the partition the guest runs in found them already
 * as the guest had set them; a fresh partition (a saved state resumed in
 * a new process) has them 0 - XSS 0 under an XSAVE area whose
 * supervisor parts (CET's user state) the guest's XRSTORS then loads
 * faults (#GP) in the kernel. XSS goes before the XSAVE area (WHP: see
 * whp_snap_set()). */
static const uint32_t SNAP_MSRS[] = {
    0x10,                                   /* TSC */
    0x1B,                                   /* APIC_BASE */
    0x174, 0x175, 0x176,                    /* SYSENTER_CS/ESP/EIP */
    0x277,                                  /* PAT */
    0x2FF, 0x250, 0x258, 0x259,             /* MTRR default type, fixed ranges */
    0x268, 0x269, 0x26A, 0x26B, 0x26C, 0x26D, 0x26E, 0x26F,
    0x200, 0x201, 0x202, 0x203, 0x204, 0x205, 0x206, 0x207,   /* variable MTRRs */
    0x208, 0x209, 0x20A, 0x20B, 0x20C, 0x20D, 0x20E, 0x20F,
    0xC0000081u, 0xC0000082u, 0xC0000083u, 0xC0000084u,     /* STAR LSTAR CSTAR FMASK */
    0xC0000102u, 0xC0000103u,               /* KERNEL_GS_BASE, TSC_AUX */
    0x1A0,                                  /* MISC_ENABLE (KVM) */
    0x48,                                   /* SPEC_CTRL */
    0xDA0,                                  /* XSS */
    0x6A0, 0x6A2,                           /* U_CET, S_CET */
    0x6A4, 0x6A5, 0x6A6, 0x6A7,             /* PL0_SSP .. PL3_SSP */
    0x6A8,                                  /* INTERRUPT_SSP_TABLE_ADDR */
};
/* Not an MSR: the CPU's shadow-stack pointer (SSP), which WHP gives as a
 * register; kept in the MSR list under this index (no MSR has it). */
#define SNAP_MSR_SSP 0xFFFF0001u
#define SNAP_NMSRS ((int)(sizeof SNAP_MSRS / sizeof SNAP_MSRS[0]))
typedef struct { uint16_t selector, attrib; uint32_t limit; uint64_t base; } SegState;
typedef struct CpuState {
    uint64_t gpr[16];       /* rax rcx rdx rbx rsp rbp rsi rdi r8-r15 */
    uint64_t rip, rflags;
    uint64_t cr0, cr2, cr3, cr4, cr8, efer;
    SegState seg[6];        /* cs ss ds es fs gs, in that order */
    SegState ldtr, tr;
    uint64_t gdtr_base, idtr_base;
    uint16_t gdtr_limit, idtr_limit;
    uint64_t dr[4], dr6, dr7;   /* the guest's own, if it uses them - not gdb's (src/ctl/gdbstub.c keeps those separately) */
    int halted;              /* parked in HLT: KVM_MP_STATE_HALTED / WHP's HaltSuspend */
    uint8_t plat;            /* SNAP_PLAT_*: whose encoding lapic[] and ev[] are in */
    uint64_t xcr0;
    uint32_t nmsr;
    uint32_t msr_idx[SNAP_MSR_MAX];
    uint64_t msr_val[SNAP_MSR_MAX];
    uint32_t lapic_n, xsave_n, ev_n;   /* 0 = none (no APIC; a platform that cannot) */
    uint8_t lapic[SNAP_LAPIC_MAX];
    uint8_t xsave[SNAP_XSAVE_MAX];
    uint8_t ev[SNAP_EV_MAX];
    /* Hyper-V enlightenments (format 6; zero without -hyperv): the
     * synthetic MSRs (core/cpu_hyperv.h HV_SNAP_MSRS; on WHP read through
     * its register names) and the hypervisor's per-CPU blocks (WHP only:
     * HV_BLOB_MSG_PAGE, _EVENT_PAGE, _TIMERS), each at most 4 KB. */
    uint32_t hv_n;
    uint32_t hv_idx[SNAP_HV_MSR_MAX];
    uint64_t hv_val[SNAP_HV_MSR_MAX];
    uint32_t hv_blob_n[SNAP_HV_NBLOBS];
    uint8_t hv_blob[SNAP_HV_NBLOBS][SNAP_HV_BLOB_MAX];
    /* Nested virtualization (format 7; zero without a hypervisor in the
     * guest): the nested MSRs (SNAP_NEST_MSRS) and the platform's own
     * nested-state block, `plat`'s encoding - KVM: struct
     * kvm_nested_state as KVM_GET_NESTED_STATE gives it; WHP:
     * WHV_X64_NESTED_STATE from WHvGetVirtualProcessorState. The platform
     * fills nest[] only when the guest's hypervisor holds state (VMX on,
     * SVM on, or a nested guest running), never otherwise. */
    uint32_t nx_n;
    uint32_t nx_idx[SNAP_NEST_MSR_MAX];
    uint64_t nx_val[SNAP_NEST_MSR_MAX];
    uint32_t nest_n;
    uint8_t nest[SNAP_NEST_MAX];
} CpuState;
#define SNAP_PLAT_NONE 0     /* the test stub */
#define SNAP_PLAT_KVM  'K'
#define SNAP_PLAT_WHP  'W'
/* Whose encoding this build's CPUs use: SNAP_PLAT_KVM or SNAP_PLAT_WHP,
 * defined by the platform file (vslop_kvm.c, vslop.c); the test stub's is
 * SNAP_PLAT_NONE. */
extern const int snap_plat_here;
#define SNAP_PLAT_HERE snap_plat_here
/* The Hyper-V enlightenments' partition-wide state (section HYV0): the
 * partition's reference time in the platform's own unit (KVM: the
 * kvmclock in ns, KVM_GET_CLOCK; WHP: 100 ns units, the partition
 * property ReferenceTime), which the reference counter, the TSC page and
 * the synthetic timers count in. */
typedef struct { uint8_t plat, has_time; uint64_t time; } SnapHvPart;
/* What the platform file gives for -hyperv's snapshots (vslop_kvm.c,
 * vslop.c set snap_hv_ops at start; NULL: this build cannot save them and
 * a snapshot is refused while -hyperv is on). can_save: 0 = this host
 * cannot (why says what is missing). get: at save, every CPU parked.
 * set: at load, before any CPU's state is set (the timers count against
 * the reference time). 1 = done. */
typedef struct {
    int (*can_save)(char *why, size_t n);
    int (*get)(SnapHvPart *p);
    int (*set)(const SnapHvPart *p);
    /* try_cpu: at load, after the file was checked and before anything
     * changes, on the CPU's own thread: whether this host will take s's
     * Hyper-V state on that CPU, from what can be checked without changing
     * it - 1 = nothing against it, 0 = refused (why says what; nothing was
     * changed). NULL: no such check. */
    int (*try_cpu)(int cpu, const struct CpuState *s, char *why, size_t n);
    /* after_cpus: at load, once every CPU's state is in (their TSCs
     * written), every CPU parked: the reference time checked once more
     * and set again if a TSC write moved it (cpu_hyperv.h
     * hv_ref_moved()). NULL: nothing to do. */
    void (*after_cpus)(void);
} SnapHvOps;
/* snap_hv_ops->after_cpus(), where there is one and -hyperv is on. */
void snap_hv_after_cpus(void);
extern const SnapHvOps *snap_hv_ops;
/* What the platform file gives for snapshots with a hypervisor running in
 * the guest (format 7; vslop_kvm.c, vslop.c set snap_nest_ops at start
 * with -nested; NULL: a CPU with VMX or SVM on refuses the save, and a
 * format 7 file the load). can_save: 0 = this host cannot read that state
 * (why says what is missing). try_set: at load, after the file was
 * checked and before anything changes, on the CPU's own thread: s's
 * nested state is set on the CPU and the CPU's own state put back - 1 =
 * the host accepts it, 0 = refused (why says what; the CPU is as it was).
 * NULL: no such trial (a refusal then comes while the state is set). */
typedef struct {
    int (*can_save)(char *why, size_t n);
    int (*try_set)(int cpu, const struct CpuState *s, char *why, size_t n);
} SnapNestOps;
extern const SnapNestOps *snap_nest_ops;
/* A CPU section's nested part as the file gives it, checked as far as
 * vslop can without the host: 1 = fine, 0 = snap_err says what is wrong
 * (vslop_snap.c; tests call it). */
int snap_nest_check(uint32_t cpu, const struct CpuState *s);
void snap_nx_put(struct CpuState *s, uint32_t idx, uint64_t v);
int snap_nx_find(const struct CpuState *s, uint32_t idx, uint64_t *v);
void snap_hv_put(CpuState *s, uint32_t idx, uint64_t v);
int snap_hv_find(const CpuState *s, uint32_t idx, uint64_t *v);
void snap_ev_put(CpuState *s, uint64_t v);
uint64_t snap_ev_get(const CpuState *s, uint32_t *at);
int snap_msr_find(const CpuState *s, uint32_t idx, uint64_t *v);
void snap_msr_add(CpuState *s, uint32_t idx, uint64_t v);
void snap_put_seg(SnapBuf *b, const SegState *s);
int snap_get_seg(SnapRd *r, SegState *s);
extern char snap_err[256];
int snap_fail(const char *fmt, ...);
/* Why a CPU refused its state at a load: the platform's cpu_state_set()
 * says it on the CPU's own thread (snap_cpu_fail(): returns 0), the
 * control port reads it after every CPU answered (snap_cpu_why(): "" =
 * nothing said) and clears them all before the next load. */
int snap_cpu_fail(int cpu, const char *fmt, ...);
const char *snap_cpu_why(int cpu);
void snap_cpu_why_clear(void);
/* A device's save could not be completed (snap_err says why, from
 * snap_fail()): the whole save fails. snap_build() clears and checks it. */
extern int snap_save_bad;
/* host_ns() of a snapshot's moment (control.c ctl_snap_moment(), 0
 * outside one): a save's CPU states are read and a load's set as of it
 * (every CPU's TSC), and the devices' clocks (PIT, port 61h, CMOS, the
 * ACPI PM timer) are saved and loaded as of it too, so that after a load
 * every guest clock continues from the same instant. Before 0.6.5 the
 * devices were saved later (after a live snapshot's disk work: about
 * 0.2 s) and loaded earlier (each as its section was applied, the TSCs
 * only after every section), and a Linux guest's clocksource watchdog saw
 * the PM timer jump ahead of the TSC and marked the TSC unstable. */
extern uint64_t snap_now_ns;
void snap_save_refuse(void);

#define SNAP_T_IOA  SNAP_TAG4('I', 'O', 'A', '0')
#define SNAP_T_PCI  SNAP_TAG4('P', 'C', 'I', '0')
#define SNAP_T_PM   SNAP_TAG4('P', 'M', '_', '0')
#define SNAP_T_FWC  SNAP_TAG4('F', 'W', 'C', '0')
#define SNAP_T_BIOS SNAP_TAG4('B', 'I', 'O', '0')
#define SNAP_T_VGA  SNAP_TAG4('V', 'G', 'A', '0')
#define SNAP_T_DISK SNAP_TAG4('D', 'S', 'K', '0')
#define SNAP_T_ATA  SNAP_TAG4('A', 'T', 'A', '0')
#define SNAP_T_AHCI SNAP_TAG4('A', 'H', 'C', '0')
#define SNAP_T_XHCI SNAP_TAG4('X', 'H', 'C', '0')
#define SNAP_T_E1K  SNAP_TAG4('E', '1', 'K', '0')
#define SNAP_T_VGPU SNAP_TAG4('V', 'G', 'P', '0')
#define SNAP_T_VGP1 SNAP_TAG4('V', 'G', 'P', '1')   /* virtio-gpu with the guest's 3D state (0.6), in VGP0's place */
#define SNAP_T_VGPM SNAP_TAG4('V', 'G', 'M', '0')   /* virtio-gpu's monitors 2-4 (-monitors, 0.7); only with more than one */
#define SNAP_T_VFS  SNAP_TAG4('V', 'F', 'S', '0')
#define SNAP_T_TPM  SNAP_TAG4('T', 'P', 'M', '0')   /* no TPM; or, until 2026-12-27, a hash of its permanent state */
#define SNAP_T_TPM1 SNAP_TAG4('T', 'P', 'M', '1')   /* a TPM with its permanent state (2026-12-27), in TPM0's place */
#define SNAP_T_FWV  SNAP_TAG4('F', 'W', 'V', '0')
#define SNAP_T_VSER SNAP_TAG4('V', 'S', 'R', '0')   /* virtio-serial (-agent); optional section */
#define SNAP_T_VIN  SNAP_TAG4('V', 'I', 'N', '0')   /* virtio-input (-virtio-input); optional section */
#define SNAP_T_VBLK SNAP_TAG4('V', 'B', 'K', '0')   /* virtio-blk (-hd-bus virtio); optional section */
#define SNAP_T_HDA  SNAP_TAG4('H', 'D', 'A', '0')   /* HD Audio (-audio); optional section */
#define SNAP_T_VNET SNAP_TAG4('V', 'N', 'T', '0')   /* every network card (-net, -nic), virtio-net's transport; optional */
#define SNAP_T_DRV  SNAP_TAG4('D', 'R', 'V', '0')   /* -drive's extra drives: where each is, its size; optional */
#define SNAP_T_VBX  SNAP_TAG4('V', 'B', 'X', '0')   /* -drive's extra virtio-blk devices' transports; optional */
#define SNAP_T_VRNG SNAP_TAG4('R', 'N', 'G', '0')   /* virtio-rng (-rng, on by default since 0.4); optional section */
#define SNAP_T_NVME SNAP_TAG4('N', 'V', 'M', '0')   /* NVMe (-hd-bus nvme), versioned inside; optional section */
#define SNAP_T_VMEM SNAP_TAG4('V', 'M', 'M', '0')   /* virtio-mem (-mem-max); optional section */
#define SNAP_T_HRAM SNAP_TAG4('H', 'R', 'M', '0')   /* the memory virtio-mem had added, right after RAM0; only when there is some */
#define SNAP_T_DSN  SNAP_TAG4('D', 'S', 'N', '0')   /* a live snapshot's state: its snapshot in snapshots.cfg; optional */
#define SNAP_T_CPUHP SNAP_TAG4('C', 'P', 'H', '0')  /* which CPUs there are (-max-cpus); optional */
#define SNAP_T_NLNK SNAP_TAG4('L', 'N', 'K', '0')  /* the network cables (net_link.h), only while one is out; optional */
#define SNAP_T_HYV  SNAP_TAG4('H', 'Y', 'V', '0')   /* -hyperv's features and reference time: format 6 only, before the CPUs */
void snap_pbytes(SnapBuf *b, const void *p, uint32_t n);
int snap_gfixed(SnapRd *r, void *d, uint32_t n);

#endif /* VSLOP_CORE_SNAP_FMT_H */
