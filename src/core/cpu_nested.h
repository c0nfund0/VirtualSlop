/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Nested virtualization (-nested): which CPUID bits and MSRs belong to the
 * CPU's own virtualization extensions, Intel VMX and AMD SVM. Shared by both
 * platform files and tests/test_nested.c; no host or hypervisor calls.
 *
 * With -nested the guest sees what the hypervisor offers (WHP with
 * WHvPartitionPropertyCodeNestedVirtualization set, or KVM with the host's
 * kvm_intel/kvm_amd nested=1). Without it the extensions are hidden, so a
 * guest takes the same path on KVM as on WHP, where a partition without the
 * property has no VMX or SVM at all. docs/WHP_VERIFY.md item 8. */
#ifndef VSLOP_CORE_CPU_NESTED_H
#define VSLOP_CORE_CPU_NESTED_H
#include "core/base.h"
#include <stdint.h>

#define CPUID_1_ECX_VMX        (1u << 5)    /* leaf 1: Intel VT-x */
#define CPUID_80000001_ECX_SVM (1u << 2)    /* leaf 80000001h: AMD-V */
#define CPUID_SVM_LEAF         0x8000000Au  /* AMD: SVM revision, ASIDs, features */

/* Change one CPUID result (r[0..3] = EAX, EBX, ECX, EDX) in place. */
static inline void cpuid_nested_filter(uint32_t leaf, uint32_t r[4], int nested)
{
    if (nested) return;
    if (leaf == 1) r[2] &= ~CPUID_1_ECX_VMX;
    else if (leaf == 0x80000001u) r[2] &= ~CPUID_80000001_ECX_SVM;
    else if (leaf == CPUID_SVM_LEAF) r[0] = r[1] = r[2] = r[3] = 0;
}

/* Does this CPUID result advertise VMX or SVM? (for the -nested report) */
static inline int cpuid_has_virt(uint32_t leaf, const uint32_t r[4])
{
    if (leaf == 1) return (r[2] & CPUID_1_ECX_VMX) != 0;
    if (leaf == 0x80000001u) return (r[2] & CPUID_80000001_ECX_SVM) != 0;
    return 0;
}

/* The MSRs a guest hypervisor reads or writes to set itself up: Intel's
 * feature control and VMX capability MSRs, AMD's VM_CR and host save area.
 * If one reaches vslop as "not implemented by the hypervisor", nested
 * virtualization is not really there, which is worth saying. */
static inline const char *msr_virt_name(uint32_t msr)
{
    static const char *const vmx[] = {
        "IA32_VMX_BASIC", "IA32_VMX_PINBASED_CTLS", "IA32_VMX_PROCBASED_CTLS",
        "IA32_VMX_EXIT_CTLS", "IA32_VMX_ENTRY_CTLS", "IA32_VMX_MISC",
        "IA32_VMX_CR0_FIXED0", "IA32_VMX_CR0_FIXED1", "IA32_VMX_CR4_FIXED0",
        "IA32_VMX_CR4_FIXED1", "IA32_VMX_VMCS_ENUM", "IA32_VMX_PROCBASED_CTLS2",
        "IA32_VMX_EPT_VPID_CAP", "IA32_VMX_TRUE_PINBASED_CTLS",
        "IA32_VMX_TRUE_PROCBASED_CTLS", "IA32_VMX_TRUE_EXIT_CTLS",
        "IA32_VMX_TRUE_ENTRY_CTLS", "IA32_VMX_VMFUNC", "IA32_VMX_PROCBASED_CTLS3",
        "IA32_VMX_EXIT_CTLS2",
    };
    if (msr == 0x3A) return "IA32_FEATURE_CONTROL";
    if (msr >= 0x480 && msr < 0x480 + sizeof vmx / sizeof vmx[0]) return vmx[msr - 0x480];
    if (msr == 0xC0010114u) return "VM_CR";
    if (msr == 0xC0010115u) return "IGNNE";
    if (msr == 0xC0010117u) return "VM_HSAVE_PA";
    return 0;
}

#endif /* VSLOP_CORE_CPU_NESTED_H */
