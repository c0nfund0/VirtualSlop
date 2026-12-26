/* SPDX-License-Identifier: GPL-3.0-or-later */
/* src/core/cpu_timer.h: a WHP guest is told its APIC timer always runs. */
#include <stdio.h>
#include <string.h>
#include "core/cpu_timer.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Windows 11's HAL on Intel (ntkrnlmp, stamp FDA9ED74): the APIC timer is
 * usable as the clock only with CPUID 6 EAX bit 2. */
static int win11_apic_timer_ok(const uint32_t r6[4]) { return (r6[0] >> 2) & 1; }

int main(void)
{
    uint32_t r[4] = { 0, 0, 1, 0 };   /* leaf 6 as WHP gave it on the Intel host */
    CHECK(!win11_apic_timer_ok(r), "the unfiltered leaf has no ARAT");
    cpuid_timer_filter(6, r);
    CHECK(win11_apic_timer_ok(r), "leaf 6 EAX has ARAT: %08X", r[0]);
    CHECK(r[1] == 0 && r[2] == 1 && r[3] == 0, "leaf 6 EBX/ECX/EDX kept: %08X %08X %08X", r[1], r[2], r[3]);

    uint32_t full[4] = { 0x77, 2, 9, 0 };   /* bits already there stay */
    cpuid_timer_filter(6, full);
    CHECK(full[0] == 0x77 && full[1] == 2 && full[2] == 9, "leaf 6 other bits kept: %08X", full[0]);

    static const uint32_t other[] = { 0, 1, 5, 7, 0xA, 0x15, 0x16, 0x40000000u, 0x80000001u };
    for (unsigned i = 0; i < sizeof other / sizeof other[0]; i++) {
        uint32_t o[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
        cpuid_timer_filter(other[i], o);
        CHECK(o[0] == 0x11111111u && o[1] == 0x22222222u && o[2] == 0x33333333u && o[3] == 0x44444444u,
              "leaf %Xh untouched", other[i]);
    }
    printf("%d checks%s\n", checks, fails ? ", FAILED" : "");
    return fails != 0;
}
