/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The CPUID and MSR decisions behind -nested (src/core/cpu_nested.h), with no
 * hypervisor: VT-x/AMD-V reach the guest only with -nested, nothing else in
 * a CPUID result changes, and the VMX/SVM MSRs are recognised. Run by
 * tests/test_nested.sh. */
#include <stdio.h>
#include <string.h>
#include "core/cpu_nested.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void run(uint32_t leaf, const uint32_t in[4], int nested, uint32_t out[4])
{
    memcpy(out, in, 16);
    cpuid_nested_filter(leaf, out, nested);
}

int main(void)
{
    const uint32_t ones[4] = { ~0u, ~0u, ~0u, ~0u };
    uint32_t r[4];

    /* -nested: every leaf passes unchanged */
    const uint32_t leaves[] = { 0, 1, 7, 0xD, 0x40000000u, 0x80000001u, 0x8000000Au, 0x80000008u };
    for (unsigned i = 0; i < sizeof leaves / sizeof leaves[0]; i++) {
        run(leaves[i], ones, 1, r);
        EXPECT(!memcmp(r, ones, 16));
    }
    run(1, ones, 1, r);           EXPECT(cpuid_has_virt(1, r));
    run(0x80000001u, ones, 1, r); EXPECT(cpuid_has_virt(0x80000001u, r));

    /* without: VMX, SVM and the SVM leaf go, and nothing else */
    run(1, ones, 0, r);
    EXPECT(r[0] == ~0u && r[1] == ~0u && r[3] == ~0u && r[2] == ~(1u << 5));
    EXPECT(!cpuid_has_virt(1, r));
    run(0x80000001u, ones, 0, r);
    EXPECT(r[0] == ~0u && r[1] == ~0u && r[3] == ~0u && r[2] == ~(1u << 2));
    EXPECT(!cpuid_has_virt(0x80000001u, r));
    run(0x8000000Au, ones, 0, r);
    EXPECT(!r[0] && !r[1] && !r[2] && !r[3]);
    const uint32_t other[] = { 0, 7, 0xD, 0x80000000u, 0x80000008u, 0x8000000Bu };
    for (unsigned i = 0; i < sizeof other / sizeof other[0]; i++) {
        run(other[i], ones, 0, r);
        EXPECT(!memcmp(r, ones, 16));
    }
    /* bit 5 of leaf 80000001h and bit 2 of leaf 1 are other features */
    run(1, (const uint32_t[4]){ 0, 0, 1u << 2, 0 }, 0, r);           EXPECT(r[2] == 1u << 2);
    run(0x80000001u, (const uint32_t[4]){ 0, 0, 1u << 5, 0 }, 0, r); EXPECT(r[2] == 1u << 5);

    /* MSRs */
    EXPECT(msr_virt_name(0x3A) && !strcmp(msr_virt_name(0x3A), "IA32_FEATURE_CONTROL"));
    EXPECT(!strcmp(msr_virt_name(0x480), "IA32_VMX_BASIC"));
    EXPECT(!strcmp(msr_virt_name(0x48B), "IA32_VMX_PROCBASED_CTLS2"));
    EXPECT(!strcmp(msr_virt_name(0x48C), "IA32_VMX_EPT_VPID_CAP"));
    EXPECT(!strcmp(msr_virt_name(0x490), "IA32_VMX_TRUE_ENTRY_CTLS"));
    EXPECT(!strcmp(msr_virt_name(0x493), "IA32_VMX_EXIT_CTLS2"));
    EXPECT(!msr_virt_name(0x494) && !msr_virt_name(0x47F) && !msr_virt_name(0x1B));
    EXPECT(!strcmp(msr_virt_name(0xC0010114u), "VM_CR"));
    EXPECT(!strcmp(msr_virt_name(0xC0010117u), "VM_HSAVE_PA"));
    EXPECT(!msr_virt_name(0xC0011029u));   /* DE_CFG: not a virtualization MSR */

    printf(fails ? "test_nested: %d FAILED\n" : "test_nested: OK\n", fails);
    return fails != 0;
}
