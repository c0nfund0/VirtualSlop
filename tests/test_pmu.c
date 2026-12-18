/* SPDX-License-Identifier: GPL-2.0-or-later */
/* src/core/cpu_pmu.h: a WHP guest must find no performance counters. */
#include <stdio.h>
#include <string.h>
#include "core/cpu_pmu.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* msr_exit() as src/vslop.c has it: unknown MSRs keep the last write,
 * except the counters', which read 0. */
static unsigned long long kept;
static void wrmsr(unsigned msr, unsigned long long v) { if (!msr_is_pmu(msr)) kept = v; }
static unsigned long long rdmsr(unsigned msr) { return msr_is_pmu(msr) ? 0 : kept; }

/* Linux's check_hw_exists() (arch/x86/events/core.c): write a counter
 * with its low 16 bits flipped and read it back. 1 = "PMU present". */
static int linux_sees_pmu(unsigned counter)
{
    unsigned long long val = rdmsr(counter) ^ 0xffffULL;
    wrmsr(counter, val);
    return rdmsr(counter) == val;
}

int main(void)
{
    uint32_t r[4];
    memset(r, 0xFF, sizeof r);
    cpuid_pmu_filter(0x80000001u, r);
    CHECK(!(r[2] & (1u << 23)) && !(r[2] & (1u << 24)) && !(r[2] & (1u << 28)), "80000001h ECX perf bits cleared: %08X", r[2]);
    CHECK(r[2] & (1u << 2), "80000001h ECX SVM bit kept");
    CHECK(r[0] == 0xFFFFFFFFu && r[1] == 0xFFFFFFFFu && r[3] == 0xFFFFFFFFu, "80000001h other registers kept");
    memset(r, 0xFF, sizeof r);
    cpuid_pmu_filter(0xAu, r);
    CHECK(!r[0] && !r[1] && !r[2] && !r[3], "leaf 0Ah (Intel architectural perfmon) zeroed");
    memset(r, 0xFF, sizeof r);
    cpuid_pmu_filter(0x80000022u, r);
    CHECK(!r[0] && !r[1] && !r[2] && !r[3], "leaf 80000022h (AMD PerfMonV2) zeroed");
    memset(r, 0xFF, sizeof r);
    cpuid_pmu_filter(1, r);
    CHECK(r[0] == 0xFFFFFFFFu && r[2] == 0xFFFFFFFFu, "leaf 1 untouched");

    unsigned pmu[] = { 0xC0010000u, 0xC0010004u, 0xC0010007u, 0xC0010200u, 0xC001020Bu, 0xC0010240u,
                       0xC0000300u, 0xC1, 0xC8, 0x186, 0x18D, 0x309, 0x38D, 0x38F, 0x390, 0x3F1, 0x4C1, 0x345 };
    for (unsigned i = 0; i < sizeof pmu / sizeof pmu[0]; i++)
        CHECK(msr_is_pmu(pmu[i]), "MSR %X is a counter MSR", pmu[i]);
    unsigned other[] = { 0xC0011029u /* DE_CFG */, 0xC0010008u, 0xC0010114u /* VM_CR */, 0xC0010117u,
                         0x1B, 0x3A, 0x480, 0xC0000080u, 0xC0000100u, 0x10, 0x8B, 0x570, 0xD90, 0xE1 };
    for (unsigned i = 0; i < sizeof other / sizeof other[0]; i++)
        CHECK(!msr_is_pmu(other[i]), "MSR %X is not a counter MSR", other[i]);

    CHECK(!linux_sees_pmu(0xC0010004u), "Linux's check finds no AMD K7 counter");
    CHECK(!linux_sees_pmu(0xC0010201u), "Linux's check finds no AMD core counter");
    CHECK(!linux_sees_pmu(0xC1), "Linux's check finds no Intel counter");
    CHECK(linux_sees_pmu(0xC0011029u), "(the same check on another unknown MSR still reads back)");

    /* boot probes reported only with VSLOP_DEBUG=msr: the ones seen on the
     * owner's AMD host (2026-12-17); nested-virtualization MSRs and other
     * unknown ones must stay visible */
    unsigned quiet[] = { 0x0, 0xC0010000u, 0xC0010003u, 0xC0010007u, 0xC0010015u, 0xC001001Fu, 0xC0011029u,
                         0xC001102Eu, 0xC001029Au, 0xC001029Bu, 0xC0010140u, 0xC0010141u, 0xC1,
                         0x560, 0x561, 0x570, 0x571, 0x572, 0x580, 0x587, 0xE1, 0x1C4, 0x1C5 };
    for (unsigned i = 0; i < sizeof quiet / sizeof quiet[0]; i++)
        CHECK(msr_is_quiet(quiet[i]), "MSR %X is a known boot probe", quiet[i]);
    unsigned loud[] = { 0xC0010114u /* VM_CR */, 0xC0010117u /* VM_HSAVE_PA */, 0x480 /* VMX_BASIC */, 0x3A,
                        0xC0010008u, 0xC0010016u, 0xC001029Cu, 0xC0011028u, 0x2, 0x55F, 0x588, 0x1C6 };
    for (unsigned i = 0; i < sizeof loud / sizeof loud[0]; i++)
        CHECK(!msr_is_quiet(loud[i]), "MSR %X is still reported", loud[i]);

    printf("PMU: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
