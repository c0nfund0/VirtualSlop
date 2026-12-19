/* SPDX-License-Identifier: GPL-3.0-or-later */
/* src/core/cpu_topo.h: every -smp CPU is a core of one package, as Windows
 * (Home: one package only) and Linux read CPUID. */
#include <stdio.h>
#include <string.h>
#include "core/cpu_topo.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void q(uint32_t leaf, uint32_t sub, uint32_t id, int n, uint32_t r[4], uint32_t fill)
{
    for (int i = 0; i < 4; i++) r[i] = fill;
    cpuid_topology(leaf, sub, id, n, r);
}

int main(void)
{
    int counts[] = { 1, 2, 3, 4, 5, 8, 16, 33, 64 };
    for (unsigned k = 0; k < sizeof counts / sizeof counts[0]; k++) {
        int n = counts[k];
        uint32_t r[4];
        for (uint32_t id = 0; id < (uint32_t)n; id++) {
            /* leaf 1: logical CPUs per package covers every APIC id, so all are one package */
            q(1, 0, id, n, r, 0xFFFFFFFFu);
            uint32_t per = (r[1] >> 16) & 0xFF, apic = r[1] >> 24;
            CHECK(apic == id, "n=%d: leaf 1 APIC id %u for CPU %u", n, apic, id);
            CHECK(per >= (uint32_t)n && (per & (per - 1)) == 0, "n=%d: leaf 1 logical count %u", n, per);
            CHECK(id / per == 0, "n=%d: CPU %u in package 0 by leaf 1", n, id);
            CHECK(((r[3] >> 28) & 1) == (n > 1), "n=%d: HTT bit", n);
            CHECK((r[1] & 0xFFFF) == 0xFFFF, "n=%d: leaf 1 EBX low bits kept", n);
            /* AMD 80000008h: NC = n-1, ApicIdCoreIdSize covers every id */
            q(0x80000008u, 0, id, n, r, 0);
            uint32_t nc = (r[2] & 0xFF) + 1, sz = (r[2] >> 12) & 0xF;
            CHECK(nc == (uint32_t)n, "n=%d: 80000008h NC+1 = %u", n, nc);
            CHECK((id >> sz) == 0, "n=%d: CPU %u in package 0 by 80000008h (size %u)", n, id, sz);
            /* AMD 8000001Eh: own id, one thread per core, node 0 */
            q(0x8000001Eu, 0, id, n, r, 0xFFFFFFFFu);
            CHECK(r[0] == id && (r[1] & 0xFF) == (id & 0xFF) && ((r[1] >> 8) & 0xFF) == 0 && r[2] == 0,
                  "n=%d: 8000001Eh for CPU %u: %X %X %X", n, id, r[0], r[1], r[2]);
            /* x2APIC leaves: SMT level 1 thread, core level n, package shift covers ids */
            for (uint32_t leaf = 0xB; leaf <= 0x1F; leaf += 0x14) {
                q(leaf, 0, id, n, r, 0);
                CHECK(r[1] == 1 && ((r[2] >> 8) & 0xFF) == 1 && r[3] == id, "n=%d: leaf %X.0 SMT level", n, leaf);
                q(leaf, 1, id, n, r, 0);
                CHECK(r[1] == (uint32_t)n && ((r[2] >> 8) & 0xFF) == 2 && (id >> (r[0] & 0x1F)) == 0 && r[3] == id,
                      "n=%d: leaf %X.1 core level for CPU %u", n, leaf, id);
                q(leaf, 2, id, n, r, 0xFFFFFFFFu);
                CHECK(r[0] == 0 && r[1] == 0 && ((r[2] >> 8) & 0xFF) == 0, "n=%d: leaf %X.2 ends the list", n, leaf);
            }
        }
        /* Intel leaf 4: cores per package - 1 in EAX[31:26] */
        q(4, 0, 0, n, r, 0x00000121u);
        CHECK((r[0] >> 26) + 1 >= (uint32_t)n, "n=%d: leaf 4 cores %u", n, (r[0] >> 26) + 1);
        q(4, 3, 0, n, r, 0);
        CHECK(r[0] == 0, "n=%d: leaf 4 past the last cache stays empty", n);
        q(0x80000001u, 0, 0, n, r, 0);
        CHECK(((r[2] >> 1) & 1) == (n > 1), "n=%d: CmpLegacy", n);
        q(0x80000026u, 0, 0, n, r, 0xFFFFFFFFu);
        CHECK(!r[0] && !r[1] && !r[2] && !r[3], "n=%d: 80000026h cleared", n);
    }
    printf("topology: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
