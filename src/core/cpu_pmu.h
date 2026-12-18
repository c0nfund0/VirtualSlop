/* SPDX-License-Identifier: GPL-2.0-or-later */
/* No performance counters (WHP): a guest must find none.
 *
 * A WHP partition has no performance monitoring unit: RDPMC raises #GP,
 * and the counter MSRs are not implemented by the hypervisor, so they come
 * to vslop's msr_exit(). Kept like other unknown MSRs (a read returns the
 * last write), they passed Linux's check_hw_exists() - it writes a counter
 * and reads it back - and Linux then used counters that do not exist. On
 * the first RDPMC (x86_perf_event_update(), e.g. when KVM inside the guest
 * stops its perf events at a task switch) the guest took #GP inside
 * __schedule() with its run-queue lock held, printed the oops through
 * fbcon, whose queue_work() wanted the same lock: the whole guest hung
 * (nested KVM in a vslop guest, 2026-12-17). The NMI watchdog had a
 * "hardware" counter too.
 *
 * So: the counter MSRs read 0 and drop writes (check_hw_exists() then sees
 * no PMU: "PMU not available ... using software events only"), and CPUID
 * does not advertise counters: AMD's PerfCtrExtCore/NB/L2I bits, AMD
 * PerfMonV2 (leaf 80000022h) and Intel's architectural performance
 * monitoring (leaf 0Ah). Shared by src/vslop.c and tests/test_pmu.c; no
 * host or hypervisor calls. KVM has a virtual PMU of its own and does not
 * use this. */
#ifndef VSLOP_CORE_CPU_PMU_H
#define VSLOP_CORE_CPU_PMU_H
#include "core/base.h"
#include <stdint.h>

#define CPUID_80000001_ECX_PERF (1u << 23 | 1u << 24 | 1u << 28)  /* PerfCtrExtCore, NB, L2I */

/* Change one CPUID result (r[0..3] = EAX, EBX, ECX, EDX) in place. */
static inline void cpuid_pmu_filter(uint32_t leaf, uint32_t r[4])
{
    if (leaf == 0x80000001u) r[2] &= ~CPUID_80000001_ECX_PERF;
    else if (leaf == 0xAu || leaf == 0x80000022u) r[0] = r[1] = r[2] = r[3] = 0;
}

/* 1 if MSR msr belongs to the performance counters (counters, event
 * selects, global control), AMD or Intel. */
static inline int msr_is_pmu(uint32_t msr)
{
    return (msr >= 0xC0010000u && msr <= 0xC0010007u) ||   /* AMD K7 counters + event selects */
           (msr >= 0xC0010200u && msr <= 0xC001020Bu) ||   /* AMD core counters (PerfCtrExtCore) */
           (msr >= 0xC0010230u && msr <= 0xC001024Fu) ||   /* AMD L2I and northbridge/DF counters */
           (msr >= 0xC0000300u && msr <= 0xC0000303u) ||   /* AMD PerfMonV2 global */
           (msr >= 0x0C1u && msr <= 0x0C8u) ||             /* Intel IA32_PMCx */
           (msr >= 0x186u && msr <= 0x18Du) ||             /* Intel IA32_PERFEVTSELx */
           (msr >= 0x309u && msr <= 0x30Cu) ||             /* Intel fixed counters */
           msr == 0x345u ||                                /* Intel IA32_PERF_CAPABILITIES */
           (msr >= 0x38Du && msr <= 0x391u) ||             /* Intel fixed ctrl, global status/ctrl/ovf */
           msr == 0x3F1u ||                                /* Intel PEBS enable */
           (msr >= 0x4C1u && msr <= 0x4C8u);               /* Intel full-width PMCs */
}

/* 1 if an unimplemented MSR is one guests are known to probe at boot and
 * cope with reading 0 (Linux and Windows on the owner's AMD host,
 * 2026-12-17): the counters above, and configuration and energy MSRs a VM
 * has nothing behind. msr_exit() reports these only with VSLOP_DEBUG=msr;
 * any other unimplemented MSR is still reported once, as something new. */
static inline int msr_is_quiet(uint32_t msr)
{
    return msr_is_pmu(msr) ||
           msr == 0x0u || msr == 0x1u ||                    /* P5 machine-check address/type */
           msr == 0xC0010015u ||                            /* AMD HWCR */
           msr == 0xC001001Fu ||                            /* AMD NB_CFG */
           msr == 0xC0011029u ||                            /* AMD DE_CFG */
           msr == 0xC001102Eu ||                            /* AMD LS_CFG2 */
           msr == 0xC0010140u || msr == 0xC0010141u ||      /* AMD OS Visible Workaround length/status */
           (msr >= 0xC0010299u && msr <= 0xC001029Bu) ||    /* AMD RAPL: power unit, core and package energy */
           /* Linux's KVM module probing which MSRs exist (msrs_to_save) on
            * an AMD CPU (WHP, 2026-12-18): Intel PT, UMWAIT, XFD */
           (msr >= 0x560u && msr <= 0x587u) ||              /* IA32_RTIT_* (Intel PT) */
           msr == 0xE1u ||                                  /* IA32_UMWAIT_CONTROL */
           msr == 0x1C4u || msr == 0x1C5u;                  /* IA32_XFD, IA32_XFD_ERR */
}

#endif /* VSLOP_CORE_CPU_PMU_H */
