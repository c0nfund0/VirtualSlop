/* SPDX-License-Identifier: GPL-3.0-or-later */
/* CPU topology in CPUID: all -smp CPUs are cores of one package.
 *
 * The local APIC id of CPU n is n (the MADT says so). CPUID must agree and
 * describe one package with -smp cores, one thread each: the logical count
 * in leaf 1 with HTT, Intel's leaf 4 and x2APIC leaves 0Bh/1Fh, AMD's
 * CmpLegacy, 80000008h and 8000001Eh. AMD's extended topology leaf
 * 80000026h is cleared, so the guest falls back to those.
 *
 * Why it matters: on WHP these leaves came from the hypervisor's defaults,
 * which made CPU 1 a second package for Windows. Windows 11 Home uses one
 * package only, and ran on one CPU with -smp 2 (found from the bench,
 * 2026-12-17: Environment.ProcessorCount 1, CPU 1 still parked in OVMF).
 * Shared by src/vslop.c and src/vslop_kvm.c (which did this already);
 * tests/test_topo.c. No host or hypervisor calls. */
#ifndef VSLOP_CORE_CPU_TOPO_H
#define VSLOP_CORE_CPU_TOPO_H
#include "core/base.h"
#include <stdint.h>

/* The CPUID leaves this changes (the WHP build asks for exits on them). */
static const uint32_t CPUID_TOPO_LEAVES[] = { 4, 0xB, 0x1F, 0x80000008u, 0x8000001Eu, 0x80000026u };

/* Change one CPUID result (r[0..3] = EAX, EBX, ECX, EDX) in place: leaf,
 * subleaf (ECX at CPUID), this CPU's APIC id and the CPU count. Leaves
 * 1 and 80000001h are listed with the others' callers already. */
static inline void cpuid_topology(uint32_t leaf, uint32_t sub, uint32_t id, int ncpu, uint32_t r[4])
{
    uint32_t bits = 0;
    while ((1u << bits) < (uint32_t)ncpu) bits++;          /* APIC id bits for the core number */
    switch (leaf) {
    case 1:
        r[1] = (r[1] & 0x0000FFFFu) | (id << 24) | ((1u << bits) << 16);
        if (ncpu > 1) r[3] |= 1u << 28; else r[3] &= ~(1u << 28);   /* HTT: several logical CPUs */
        break;
    case 4:                                                 /* Intel: cores per package */
        if (r[0] & 0x1F) r[0] = (r[0] & 0x03FFFFFFu) | (((1u << bits) - 1) << 26);
        break;
    case 0xB: case 0x1F:                                    /* x2APIC topology: SMT, then core */
        r[3] = id;
        if (sub == 0) { r[0] = 0; r[1] = 1; r[2] = 0x100; }
        else if (sub == 1) { r[0] = bits; r[1] = (uint32_t)ncpu; r[2] = 0x201; }
        else { r[0] = r[1] = 0; r[2] = sub & 0xFF; }
        break;
    case 0x80000001u:
        if (ncpu > 1) r[2] |= 1u << 1;                      /* AMD CmpLegacy: cores, not threads */
        break;
    case 0x80000008u:                                       /* AMD: cores per package */
        r[2] = (r[2] & ~0xF0FFu) | (bits << 12) | (uint32_t)(ncpu - 1);
        break;
    case 0x8000001Eu:                                       /* AMD: this CPU's ids, one thread per core */
        r[0] = id; r[1] = id & 0xFF; r[2] = 0;
        break;
    case 0x80000026u:                                       /* AMD extended topology: none */
        r[0] = r[1] = r[2] = r[3] = 0;
        break;
    }
}

#endif /* VSLOP_CORE_CPU_TOPO_H */
