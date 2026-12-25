/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The APIC timer always runs (WHP): CPUID says so.
 *
 * CPUID leaf 6, EAX bit 2 (ARAT, "APIC timer always running") tells a guest
 * that the local APIC timer keeps counting in deep C-states. A WHP partition
 * answers leaf 6 with EAX = 0 (Intel i5-8250U host, 2026-12-25), though its
 * emulated APIC timer is virtual and never stops.
 *
 * Windows 11's HAL on an Intel CPU registers the APIC timer as unreliable
 * when ARAT is missing (flags 6863h instead of 863h); its clock timer
 * selection then excludes it. With no HPET here, and no RTC or PIT timer
 * registered by that HAL, nothing was left: bug check 5C
 * (HAL_INITIALIZATION_FAILED, 110h, 5250631h, progress 14h) right after
 * the CD's "Press any key", then nested 0Ah bug checks while unwinding.
 * Windows 10 was not affected; on AMD the HAL takes another path; with
 * -hyperv Windows uses the synthetic timers instead. Setting ARAT made
 * Windows 11 24H2 and 26H2 boot without enlightenments (owner's test,
 * 2026-12-25).
 *
 * Shared by src/vslop.c and tests/test_cpu_timer.c; no host or hypervisor
 * calls. KVM reports ARAT itself (KVM_GET_SUPPORTED_CPUID). */
#ifndef VSLOP_CORE_CPU_TIMER_H
#define VSLOP_CORE_CPU_TIMER_H
#include <stdint.h>

#define CPUID_6_EAX_ARAT (1u << 2)

/* Change one CPUID result (r[0..3] = EAX, EBX, ECX, EDX) in place. */
static inline void cpuid_timer_filter(uint32_t leaf, uint32_t r[4])
{
    if (leaf == 6) r[0] |= CPUID_6_EAX_ARAT;
}
#endif
