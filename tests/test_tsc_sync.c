/* SPDX-License-Identifier: GPL-3.0-or-later */
/* src/core/tsc_sync.h: a snapshot's CPUs read and set their TSCs one
 * after another while the guest's TSCs go on counting; every CPU's value
 * must come out as of one moment (0.6.5: a 4-CPU Linux guest on WHP saw
 * its CPUs' TSCs apart after a load and dropped the TSC as its clock).
 * A simulated guest whose TSCs follow the host's: guest = host + off[i]. */
#include "core/tsc_sync.h"
#include <stdio.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    /* save: 4 CPUs, TSCs together (one offset), each read 50 us later than the last */
    uint64_t off = 123456789000ull, ref = 1000000000ull, saved[4];
    for (int i = 0; i < 4; i++) {
        uint64_t h = ref + 150000ull * (uint64_t)i;   /* 50 us at 3 GHz */
        saved[i] = tsc_sync_saved(h + off, h, ref);
    }
    for (int i = 1; i < 4; i++) CHECK(saved[i] == saved[0], "save: CPU %d as of the same moment (%llu vs %llu)", i,
                                      (unsigned long long)saved[i], (unsigned long long)saved[0]);
    CHECK(saved[0] == ref + off, "save: the value as of the batch's start");
    /* the old way (each read as is): apart by the time between the reads */
    CHECK((ref + 450000ull + off) - saved[0] == 450000ull, "without it, CPU 3 is 450000 ticks ahead");
    /* load: written at staggered host times, each CPU's offset must come out the same */
    uint64_t lref = 9000000000ull, newoff[4];
    for (int i = 0; i < 4; i++) {
        uint64_t h = lref + 210000ull * (uint64_t)i;
        uint64_t w = tsc_sync_load(saved[i], h, lref);   /* the guest's TSC from this moment */
        newoff[i] = w - h;
    }
    for (int i = 1; i < 4; i++) CHECK(newoff[i] == newoff[0], "load: CPU %d's TSC runs with CPU 0's", i);
    CHECK(newoff[0] + lref == saved[0], "load: at the batch's start every TSC stands where it was saved");
    /* a CPU's host reading a little before ref (another core): no move back */
    CHECK(tsc_sync_since(1000, 990) == 0 && tsc_sync_saved(5000, 990, 1000) == 5000 &&
          tsc_sync_load(5000, 990, 1000) == 5000, "a reading before ref counts as ref");
    /* no batch (ref 0): values as they are */
    CHECK(tsc_sync_saved(777, 123456, 0) == 777 && tsc_sync_load(777, 123456, 0) == 777, "ref 0: unchanged");
    /* the TSC wraps: arithmetic modulo 2^64 */
    CHECK(tsc_sync_since(UINT64_MAX - 10, 20) == 31, "host TSC across 2^64");
    CHECK(tsc_sync_load(UINT64_MAX - 5, 1100, 1000) == 94, "guest TSC across 2^64");
    CHECK(tsc_sync_saved(50, 1100, 1000) == UINT64_MAX - 49, "saved value across 2^64");
    /* A TSC that, once written, stands still until its CPU next runs (what
     * the owner's WHP report fits, src/vslop.c whp_tsc_first_run()): the
     * load at host 9e9, the resume 158 ms later, CPU 0 entering 30 ms after
     * the others. Guest TSC at host t >= entry_i: written_i + (t - entry_i). */
    {
        const uint64_t lr = 9000000000ull, resume = lr + 158000000ull, S = 777000000000ull, t = resume + 500000000ull;
        uint64_t entry[4], once[4], again[4];
        for (int i = 0; i < 4; i++) {
            entry[i] = resume + (i ? 1000ull * (uint64_t)i : 30000000ull);
            uint64_t w = tsc_sync_load(S, lr + 40000ull * (uint64_t)i, lr);   /* the load's write */
            once[i] = w + (t - entry[i]);
            uint64_t w2 = tsc_sync_load(S, entry[i], lr);                     /* written again at entry */
            again[i] = w2 + (t - entry[i]);
        }
        CHECK(once[1] - once[0] > 29000000ull, "written once: CPU 0 behind the others (%lld)", (long long)(once[1] - once[0]));
        CHECK((S + (t - lr)) - once[1] > 157000000ull, "written once: the TSC behind the devices' clocks by the pause");
        for (int i = 0; i < 4; i++)
            CHECK(again[i] == S + (t - lr), "written again at entry: CPU %d where the devices' clocks are", i);
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
