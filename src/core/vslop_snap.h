/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_snap.h - device-state snapshots (Stage V, docs/ROADMAP.md).
 *
 * Included by vslop_core.h, after every Stage 2 module it touches (PIC, PIT,
 * port 61h, CMOS/RTC, i8042, UART) and after `ram`/`ram_size`/`ram_high`.
 *
 * Scope (third increment, 2026-12-18): the whole machine - guest RAM, every
 * vCPU (registers, MSRs, x87/SSE/AVX through XSAVE, the local APIC, pending
 * interrupts/exceptions and run state: struct CpuState) and every device
 * module (the Stage 2 ones here, the rest in vslop_snap_dev.h). Not in a
 * snapshot, by design (docs/ROADMAP.md Stage V): disk contents and the
 * NAT's open connections (vslop_snap_dev.h's comment says how each is
 * handled). The control port's "snapshot save NAME" / "snapshot load NAME"
 * use it on a paused machine (src/control.h); each CPU reads and sets its
 * own state on its own thread there.
 *
 * Loading is two passes over the file (snap_apply_ex()): the first checks
 * everything - format, sizes, this machine's -m/-smp/devices/disks/TPM
 * file/platform against the snapshot's, every section present - and
 * changes nothing; only then the second writes. A refused file leaves the
 * running machine as it was.
 *
 * Format: a small header, then length-prefixed, tagged sections, one per
 * module, so a future vslop with new or changed modules can skip sections it
 * does not recognise, and a snapshot from an old vslop fails to load with a
 * clear error instead of silently misreading new-format data as old. Every
 * field is written and read at an explicit width (never a raw struct
 * memcpy), so the byte layout does not depend on this build's struct padding.
 *
 * Clocks (the design's "one non-obvious correctness trap"): the PIT
 * counters and the CMOS periodic/update-ended timers do not store wall-clock
 * time, they store a host_ns() instant (t0, or the next-due instant) that
 * every read measures elapsed real time against. Saved as an absolute
 * instant, that instant is in the past by however long the snapshot sat on
 * disk, and the first read after loading would see a huge elapsed time and
 * either report nonsense or fire a storm of "missed" timer interrupts
 * catching up. Fixed by saving every such field as its *offset* from "now"
 * (snap_t_save) and re-anchoring it to the restore instant's "now" on load
 * (snap_t_load) - the offset, not the instant, is what is actually saved.
 * A zero instant means "nothing scheduled" in every one of these fields
 * (checked against each field's own code before relying on it here) and
 * is passed through unchanged, never offset.
 *
 * Size limit (2026-12-17, bench report 18:13): the whole snapshot is built
 * in one in-memory buffer and written/read with a single host_save_file()/
 * host_pread() call, both of which take a 32-bit length. A snapshot whose
 * total size (dominated by RAM) would reach 4 GiB is refused outright by
 * snap_save()/snap_load() rather than silently truncated, which is what a
 * version-1 build of this file did. Lifting this needs a streaming
 * file-write primitive (write the header, then RAM, then the device
 * sections, in bounded chunks at increasing file offsets) that the host
 * contract does not have yet - not attempted this round.
 */

/* Where "snapshot save NAME" (src/control.h) writes, and the only thing
 * that bounds it: by default the directory vslop was started in, or
 * wherever `-snapdir DIR` says. Fixes bench report 2026-12-17 18:13
 * (security): NAME used to be passed straight to host_save_file() as a
 * path, so a token holder could write to any file vslop's process can
 * reach - overwriting another instance's disk, for one. snap_name_ok()
 * below requires a bare file name (no `/`, `\`, `:`, not "." or "..", not
 * empty) and snap_path() joins it to this fixed directory, the same
 * "only the folder named at start, never a path from the client" rule
 * tools/vslop_mgr.py already relies on for disk images.
 * Fixes bench report 2026-12-17 18:33 (Windows): a name Windows treats
 * specially must be refused too, the same rule tools/vslop_mgr.py's
 * WIN_DEVICES already applies to disk image names, ported here so it is
 * enforced (and tested) on both builds rather than only where it would
 * actually bite: a trailing `.` or ` ` (Windows silently drops both, so
 * "snap.bin." would be read back as "snap.bin", not what was asked for),
 * and the part before the first `.`, case-insensitively, being a device
 * name (CON, PRN, AUX, NUL, CONIN$, CONOUT$, CLOCK$, COM0-9, LPT0-9) -
 * `snapshot save COM9` on a Windows host does not create an ordinary file
 * at all. */
#ifndef VSLOP_CORE_VSLOP_SNAP_H
#define VSLOP_CORE_VSLOP_SNAP_H
#include "core/base.h"

extern const char *g_snapdir;
int snap_path(const char *name, size_t n, char *out, size_t outn);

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
 * and pending events; sections for every later device module. */
#define SNAP_VERSION 4u

typedef struct { uint8_t *p; size_t n, cap; } SnapBuf;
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

#define SNAP_TAG4(a, b, c, d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
                                ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
#define SNAP_T_PIC  SNAP_TAG4('P', 'I', 'C', '0')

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
/* MSRs a snapshot keeps, in restore order. Each platform saves the ones it
 * can read and skips the rest; APIC_BASE (1Bh) is set before the local
 * APIC page, the others after it. No TSC_DEADLINE: both platforms hide
 * the TSC-deadline timer from the guest (CPUID), so it holds nothing. */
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
};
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
    uint64_t dr[4], dr6, dr7;   /* the guest's own, if it uses them - not gdb's (src/gdbstub.h keeps those separately) */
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
} CpuState;
#define SNAP_PLAT_NONE 0     /* the test stub */
#define SNAP_PLAT_KVM  'K'
#define SNAP_PLAT_WHP  'W'
/* Whose encoding this build's CPUs use: SNAP_PLAT_KVM or SNAP_PLAT_WHP,
 * defined by the platform file (vslop_kvm.c, vslop.c); the test stub's is
 * SNAP_PLAT_NONE. */
extern const int snap_plat_here;
void snap_ev_put(CpuState *s, uint64_t v);
uint64_t snap_ev_get(const CpuState *s, uint32_t *at);
int snap_msr_find(const CpuState *s, uint32_t idx, uint64_t *v);
void snap_msr_add(CpuState *s, uint32_t idx, uint64_t v);
int snap_build(SnapBuf *out);
int snap_exists(const char *path);
int snap_save_ex(const char *path, const CpuState *cpus);
int snap_save(const char *path);
int snap_apply_ex(const uint8_t *buf, size_t sz, int apply, CpuState *cpus);
int snap_apply(const uint8_t *buf, size_t sz);
int snap_read(const char *path, uint8_t **buf, size_t *n);

#endif /* VSLOP_CORE_VSLOP_SNAP_H */
