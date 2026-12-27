/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The policy behind -hyperv (src/core/cpu_hyperv.h), with no hypervisor:
 * -hyperv's values (on, off, lists, hostile words), the dependencies, what
 * survives a host that lacks a feature or the APIC, the WHP synthetic
 * feature bank for a feature set and back, and the Hyper-V CPUID leaves
 * given to KVM. Run by tests/test_hyperv.sh. */
#include <stdio.h>
#include <string.h>
#include "core/cpu_hyperv.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static int parse(const char *v, uint32_t *m, int *named)
{
    char err[300];
    err[0] = 0;
    int ok = hv_parse(v, m, named, err, sizeof err);
    if (!ok) EXPECT(err[0] != 0);   /* a refusal always says why */
    return ok;
}

static void test_parse(void)
{
    uint32_t m; int named;
    char err[300];
    EXPECT(parse("on", &m, &named) && m == HVF_ALL && !named);
    EXPECT(parse("off", &m, &named) && m == 0 && !named);
    EXPECT(parse("relaxed", &m, &named) && m == HVF_RELAXED && named);
    EXPECT(parse("relaxed,vpindex,time,synic,stimer,frequencies", &m, &named) && named &&
           m == (HVF_RELAXED | HVF_VPINDEX | HVF_TIME | HVF_SYNIC | HVF_STIMER | HVF_FREQUENCIES));
    /* every name, once, in any order */
    char all[HV_LIST_MAX + 1];
    hv_names(HVF_ALL, all, sizeof all);
    EXPECT(parse(all, &m, &named) && m == HVF_ALL && named);
    EXPECT(parse("idle,tlbflush,ipi,vapic,frequencies,stimer-direct,stimer,synic,time,runtime,vpindex,relaxed", &m, &named) && m == HVF_ALL);
    /* refused: unknown, twice, empty items, case, too long, needs missing */
    EXPECT(!parse("", &m, &named));
    EXPECT(!parse("fast", &m, &named));
    EXPECT(!parse("relaxed,relaxed", &m, &named));
    EXPECT(!parse("relaxed,", &m, &named));
    EXPECT(!parse(",relaxed", &m, &named));
    EXPECT(!parse("relaxed,,time", &m, &named));
    EXPECT(!parse("Relaxed", &m, &named));
    EXPECT(!parse("ON", &m, &named));
    EXPECT(!parse("on,relaxed", &m, &named));
    char longv[400];
    memset(longv, 'a', sizeof longv - 1); longv[sizeof longv - 1] = 0;
    EXPECT(!parse(longv, &m, &named));
    EXPECT(!hv_parse("synic", &m, &named, err, sizeof err) && strstr(err, "synic needs vpindex"));
    EXPECT(!hv_parse("vpindex,synic,stimer", &m, &named, err, sizeof err) && strstr(err, "stimer needs time"));
    EXPECT(!parse("vpindex,synic,time,stimer-direct", &m, &named));
    EXPECT(!parse("ipi", &m, &named));
    EXPECT(!parse("tlbflush", &m, &named));
    EXPECT(parse("vpindex,synic,time,stimer,stimer-direct", &m, &named));
    /* a name with other characters (a vm.cfg is untrusted) is not echoed */
    EXPECT(!hv_parse("relaxed,\x1b]0;x\x07", &m, &named, err, sizeof err) && !strchr(err, 0x1b) && !strchr(err, 0x07) &&
           strstr(err, "not a feature name"));
    EXPECT(!hv_parse("Relaxed", &m, &named, err, sizeof err) && !strstr(err, "Relaxed"));
    EXPECT(!hv_parse("fast", &m, &named, err, sizeof err) && strstr(err, "unknown feature \"fast\""));
    /* a hostile name is quoted shortened in the message, not overflowing it */
    char small[24];
    EXPECT(!hv_parse("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz", &m, &named, small, sizeof small) && strlen(small) < sizeof small);
}

/* Random words from -hyperv's own alphabet (and a few strangers): never a
 * crash (ASan), a refusal always says why, an accepted list has no unmet
 * needs and names exactly what it set. */
static void test_parse_random(void)
{
    static const char abc[] = "abcdeilmnoprstvxyz-,,,ABC.\x01";
    uint32_t seed = 12345;
    char w[HV_LIST_MAX + 40], err[300], back[HV_LIST_MAX + 1];
    for (int it = 0; it < 200000; it++) {
        seed = seed * 1103515245u + 12345u;
        size_t len = (seed >> 8) % (sizeof w - 1);
        for (size_t k = 0; k < len; k++) {
            seed = seed * 1103515245u + 12345u;
            w[k] = abc[(seed >> 16) % (sizeof abc - 1)];
        }
        w[len] = 0;
        if (it % 7 == 0) {   /* mostly real names, to reach the dependency checks */
            uint32_t m = (seed >> 4) & HVF_ALL;
            hv_names(m ? m : HVF_RELAXED, w, sizeof w);
        }
        uint32_t m = 0; int named = 0;
        err[0] = 0;
        if (hv_parse(w, &m, &named, err, sizeof err)) {
            EXPECT(hv_unmet(m) == 0 && (m & ~(uint32_t)HVF_ALL) == 0);
            uint32_t m2 = 0; int named2 = 0;   /* the names of what it set read back as the same set */
            if (named) EXPECT(hv_parse(hv_names(m, back, sizeof back), &m2, &named2, err, sizeof err) && m2 == m);
        } else EXPECT(err[0] != 0);
        if (fails > 20) break;
    }
}

static void test_value_word(void)
{
    EXPECT(hv_is_value("on") && hv_is_value("relaxed,stimer-direct"));
    EXPECT(!hv_is_value(NULL) && !hv_is_value("") && !hv_is_value("-m"));
    EXPECT(!hv_is_value("disk.img") && !hv_is_value("/tmp/x") && !hv_is_value("C:\\x") && !hv_is_value("Relaxed"));
}

static void test_settle(void)
{
    uint32_t got, dropped;
    char err[300];
    /* "on" on a host with everything and the APIC: everything */
    EXPECT(hv_settle(HVF_ALL, 0, HVF_ALL, 1, &got, &dropped, err, sizeof err) && got == HVF_ALL && !dropped);
    /* without the APIC: what needs it goes, the rest stays */
    EXPECT(hv_settle(HVF_ALL, 0, HVF_ALL, 0, &got, &dropped, err, sizeof err));
    EXPECT(got == (HVF_ALL & ~hv_apic_feats()) && dropped == hv_apic_feats());
    EXPECT(got & HVF_TIME && got & HVF_RELAXED && !(got & HVF_SYNIC) && !(got & HVF_STIMER));
    /* a host without synic: stimer and stimer-direct go with it */
    EXPECT(hv_settle(HVF_ALL, 0, HVF_ALL & ~HVF_SYNIC, 1, &got, &dropped, err, sizeof err));
    EXPECT(!(got & (HVF_SYNIC | HVF_STIMER | HVF_STIMER_DIRECT)) && (got & HVF_TIME) && (got & HVF_IPI));
    /* a host without vpindex: everything needing it goes */
    EXPECT(hv_settle(HVF_ALL, 0, HVF_ALL & ~HVF_VPINDEX, 1, &got, &dropped, err, sizeof err));
    EXPECT(!(got & (HVF_SYNIC | HVF_STIMER | HVF_STIMER_DIRECT | HVF_IPI | HVF_TLBFLUSH)));
    /* a host with nothing: none, and "on" still starts */
    EXPECT(hv_settle(HVF_ALL, 0, 0, 1, &got, &dropped, err, sizeof err) && got == 0 && dropped == HVF_ALL);
    /* a named list: whole or refused, saying what and why */
    uint32_t want = HVF_RELAXED | HVF_VPINDEX | HVF_TIME | HVF_SYNIC | HVF_STIMER;
    EXPECT(hv_settle(want, 1, HVF_ALL, 1, &got, &dropped, err, sizeof err) && got == want && !dropped);
    EXPECT(!hv_settle(want, 1, HVF_ALL & ~HVF_STIMER, 1, &got, &dropped, err, sizeof err) && strstr(err, "stimer") && strstr(err, "does not offer"));
    EXPECT(!hv_settle(want, 1, HVF_ALL, 0, &got, &dropped, err, sizeof err) && strstr(err, "APIC"));
    EXPECT(hv_settle(HVF_RELAXED | HVF_TIME, 1, HVF_ALL, 0, &got, &dropped, err, sizeof err) && got == (HVF_RELAXED | HVF_TIME));
    /* nothing asked: nothing given, never refused */
    EXPECT(hv_settle(0, 1, 0, 0, &got, &dropped, err, sizeof err) && !got && !dropped);
    /* hv_close() never keeps a feature without its needs, for every subset */
    for (uint32_t m = 0; m <= HVF_ALL; m++) {
        uint32_t c = hv_close(m);
        EXPECT((c & ~m) == 0 && hv_unmet(c) == 0);
        if (hv_unmet(m) == 0) EXPECT(c == m);
        if (fails > 20) break;
    }
}

static void test_whp(void)
{
    /* nothing asked: the bank stays empty (the partition as without -hyperv) */
    EXPECT(hv_whp_bank(0) == 0);
    /* every feature set: base bits always, and the bank reads back as the set */
    for (uint32_t m = 1; m <= HVF_ALL; m++) {
        uint64_t b = hv_whp_bank(m);
        EXPECT((b & HVW_BASE) == HVW_BASE);
        EXPECT((hv_from_whp_bank(b) & m) == m);
        if (fails > 20) break;
    }
    /* the bits QEMU's WHPX sets with its in-kernel irqchip are all reachable */
    const uint64_t qemu = HVW_HYPERVISOR_PRESENT | HVW_HV1 | HVW_FAST_HC_OUTPUT | HVW_VP_RUNTIME | HVW_REF_COUNTER |
                          HVW_REF_TSC | HVW_HYPERCALL | HVW_FREQUENCY | HVW_VP_INDEX | HVW_SYNIC | HVW_STIMER |
                          HVW_INTR_CTRL | HVW_CLUSTER_IPI | HVW_DIRECT_STIMER | HVW_GUEST_IDLE | HVW_TB_FLUSH | HVW_EXT_GVA_FLUSH;
    EXPECT(hv_whp_bank(HVF_ALL) == qemu);
    EXPECT(hv_from_whp_bank(qemu) == HVF_ALL);
    /* the bit numbers of WHV_SYNTHETIC_PROCESSOR_FEATURES (Windows SDK 20348+) */
    EXPECT(HVW_VP_INDEX == 1ull << 8 && HVW_REF_TSC == 1ull << 9 && HVW_DIRECT_STIMER == 1ull << 22 && HVW_CLUSTER_IPI == 1ull << 26);
    /* a Windows without the base offers nothing; a bank without SynIC no SynIC */
    EXPECT(hv_from_whp_bank(qemu & ~HVW_HV1) == 0);
    EXPECT(hv_from_whp_bank(0) == 0);
    EXPECT(!(hv_from_whp_bank(qemu & ~HVW_SYNIC) & HVF_SYNIC));
    EXPECT(!(hv_from_whp_bank(qemu & ~HVW_REF_TSC) & HVF_TIME));
    EXPECT(hv_from_whp_bank(HVW_BASE) == HVF_RELAXED);
}

static void test_cpuid(void)
{
    uint32_t r[4];
    /* none: every leaf zero */
    for (uint32_t l = 0x40000000u; l <= 0x40000010u; l++) { hv_cpuid(l, 0, 2, r); EXPECT(!r[0] && !r[1] && !r[2] && !r[3]); }
    hv_cpuid(0x40000000u, HVF_RELAXED, 1, r);
    EXPECT(r[0] == HV_CPUID_MAX_LEAF && !memcmp(&r[1], "Microsoft Hv", 12));
    hv_cpuid(0x40000001u, HVF_RELAXED, 1, r);
    EXPECT(!memcmp(&r[0], "Hv#1", 4));
    hv_cpuid(0x40000004u, HVF_RELAXED, 1, r);
    EXPECT(r[0] == HVC4A_RELAXED && r[1] == 0xFFFFFFFFu);
    hv_cpuid(0x40000003u, HVF_RELAXED, 1, r);
    EXPECT(r[0] == HVC3A_HYPERCALL && !r[3]);   /* Linux needs the hypercall MSR for any */
    hv_cpuid(0x40000005u, HVF_RELAXED, 4, r);
    EXPECT(r[0] == 4);
    hv_cpuid(0x40000006u, HVF_ALL, 4, r);
    EXPECT(!r[0] && !r[1] && !r[2] && !r[3]);
    /* every set survives the round trip through the leaves */
    for (uint32_t m = 1; m <= HVF_ALL; m++) {
        uint32_t c3[4], c4[4];
        hv_cpuid(0x40000003u, m, 1, c3);
        hv_cpuid(0x40000004u, m, 1, c4);
        uint32_t back = hv_from_cpuid(c3[0], c3[3], c4[0]);
        EXPECT((back & m) == m);
        if (fails > 20) break;
    }
    /* KVM's answer as Linux 6.8 gives it on AMD (no guest idle) */
    EXPECT(!(hv_from_cpuid(0xBFFu & ~HVC3A_GUEST_IDLE, HVC3D_FREQUENCY | HVC3D_DIRECT_STIMER, 0xE2Cu) & HVF_IDLE));
    EXPECT(hv_from_cpuid(0, ~0u, ~0u) == 0);   /* no hypercall MSR: nothing */
}

/* Snapshots (format 6): the MSRs kept, their order, the values a file may
 * hold (each as the guest could have written it), the blocks' sizes. */
static void test_snap(void)
{
    const uint32_t all = HVF_ALL & ~(uint32_t)HVF_STIMER_DIRECT;
    int at_os = -1, at_hc = -1, last_synic = -1, first_stimer = HV_SNAP_NMSRS;
    for (int i = 0; i < HV_SNAP_NMSRS; i++) {
        uint32_t x = HV_SNAP_MSRS[i].idx;
        if (x == HVM_GUEST_OS_ID) at_os = i;
        if (x == HVM_HYPERCALL) at_hc = i;
        if (HV_SNAP_MSRS[i].feat == HVF_SYNIC) last_synic = i;
        if (HV_SNAP_MSRS[i].feat == HVF_STIMER && i < first_stimer) first_stimer = i;
        if (HV_SNAP_MSRS[i].feat == HVF_STIMER) EXPECT((x & 1) == (uint32_t)((i - first_stimer) & 1));   /* config, count */
    }
    EXPECT(at_os == 0 && at_hc == 1);                       /* guest OS id before the hypercall page */
    EXPECT(last_synic >= 0 && last_synic < first_stimer);   /* SynIC before the timers */
    EXPECT(first_stimer == HV_SNAP_NMSRS - 8);              /* the timers last */
    EXPECT(hv_snap_msr_known(HVM_GUEST_OS_ID, HVF_RELAXED));
    EXPECT(!hv_snap_msr_known(HVM_GUEST_OS_ID, 0));
    EXPECT(!hv_snap_msr_known(HVM_SIMP, HVF_RELAXED | HVF_VPINDEX));
    EXPECT(!hv_snap_msr_known(0x40000002u, all));           /* VP_INDEX: not kept */
    EXPECT(hv_snap_msr_ok(HVM_HYPERCALL, 0x7F000003ull, all));   /* enabled, locked */
    EXPECT(!hv_snap_msr_ok(HVM_HYPERCALL, 0x7F000005ull, all));
    EXPECT(!hv_snap_msr_ok(HVM_REFERENCE_TSC, 0x7F000003ull, all));
    EXPECT(!hv_snap_msr_ok(HVM_SIEFP, 1ull << 52, all));
    EXPECT(hv_snap_msr_ok(HVM_SCONTROL, 1, all) && !hv_snap_msr_ok(HVM_SCONTROL, 2, all));
    EXPECT(hv_snap_msr_ok(HVM_SINT0 + 15, 0x10000, all));        /* masked, vector 0 */
    EXPECT(hv_snap_msr_ok(HVM_SINT0, 0x300F2, all));             /* auto-EOI, masked, F2h */
    EXPECT(!hv_snap_msr_ok(HVM_SINT0, 0x0F, all));               /* unmasked below 16 */
    EXPECT(!hv_snap_msr_ok(HVM_SINT0 + 16, 0x10000, all));       /* no SINT16 */
    EXPECT(hv_snap_msr_ok(HVM_STIMER0_CONFIG + 6, 0xF000F, all));
    EXPECT(!hv_snap_msr_ok(HVM_STIMER0_CONFIG, 1ull << 12, all));
    EXPECT(hv_snap_msr_ok(HVM_STIMER0_CONFIG, 1ull << 12, all | HVF_STIMER_DIRECT));
    EXPECT(!hv_snap_msr_ok(HVM_STIMER0_CONFIG, 1ull << 13, all | HVF_STIMER_DIRECT));
    EXPECT(hv_snap_msr_ok(HVM_STIMER0_CONFIG + 7, ~0ull, all));   /* a count: any */
    EXPECT(!hv_snap_msr_ok(HVM_STIMER0_CONFIG + 1, 5, HVF_RELAXED | HVF_VPINDEX | HVF_SYNIC));
    EXPECT(hv_snap_blob_ok(HV_BLOB_MSG_PAGE, 4096, HVF_SYNIC) && !hv_snap_blob_ok(HV_BLOB_MSG_PAGE, 4095, HVF_SYNIC));
    EXPECT(!hv_snap_blob_ok(HV_BLOB_EVENT_PAGE, 4096, HVF_TIME) && hv_snap_blob_ok(HV_BLOB_EVENT_PAGE, 0, HVF_TIME));
    EXPECT(hv_snap_blob_ok(HV_BLOB_TIMERS, 200, HVF_STIMER) && !hv_snap_blob_ok(HV_BLOB_TIMERS, 4097, HVF_STIMER));
    EXPECT(!hv_snap_blob_ok(HV_NBLOBS, 16, HVF_ALL));
}

/* T22-21: the reference time after a load's TSC writes */
static void test_ref_moved(void)
{
    uint64_t fix = 0;
    EXPECT(!hv_ref_moved(1000000, 1000000, 50, &fix));                  /* stood still */
    EXPECT(!hv_ref_moved(1000000, 1000050, 50, &fix));                  /* ran on with the host */
    EXPECT(!hv_ref_moved(1000000, 1000000 + 50 + HV_REF_SLACK, 50, &fix));
    EXPECT(hv_ref_moved(1000000, 1000000 + 51 + HV_REF_SLACK, 50, &fix) && fix == 1000050);   /* carried ahead by a TSC */
    EXPECT(hv_ref_moved(1000000, 999999, 50, &fix) && fix == 1000050);  /* went back */
    EXPECT(hv_ref_moved(1000000, 0, 0, &fix) && fix == 1000000);        /* a fresh partition's 0: the set did not hold */
    EXPECT(!hv_ref_moved(~0ull - 10, 5, 20, &fix));                     /* across the wrap */
    EXPECT(!hv_ref_moved(7, 7 + 1000, ~0ull, &fix));                     /* no overflow in the limit */
}

int main(void)
{
    test_parse();
    test_parse_random();
    test_value_word();
    test_settle();
    test_whp();
    test_cpuid();
    test_snap();
    test_ref_moved();
    if (fails) { printf("test_hyperv: %d failure(s)\n", fails); return 1; }
    printf("test_hyperv: all checks passed\n");
    return 0;
}
