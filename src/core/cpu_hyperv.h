/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hyper-V enlightenments for the guest (-hyperv; off by default): the
 * paravirtual interfaces Windows (and Linux) use when CPUID says they run on
 * Microsoft's hypervisor - relaxed timing, the VP index, the partition
 * reference counter and TSC page, SynIC, synthetic timers, the frequency
 * MSRs, the APIC access MSRs, IPI and TLB-flush hypercalls, guest idle.
 *
 * vslop implements none of them itself. On WHP the hypervisor does, when the
 * partition's synthetic processor features (bank 0) name them before
 * WHvSetupPartition(); on KVM the kernel does, when the CPUID leaves
 * 40000000h-40000005h say so (and SynIC is switched on per CPU). This file
 * is the policy both platform files share: the feature names, which needs
 * which, the WHP bank bits and the Hyper-V CPUID leaves for KVM.
 * No host or hypervisor calls; tests/test_hyperv.c.
 *
 * Sources (docs/HYPERV_ENLIGHTENMENTS.md): bank 0's bit layout is
 * WHV_SYNTHETIC_PROCESSOR_FEATURES as in mingw-w64's winhvplatformdefs.h
 * (master, 2026-12) and Windows SDK 10.0.20348+; the CPUID bits are the
 * Hyper-V TLFS "Feature discovery" (HV_PARTITION_PRIVILEGE_MASK and the
 * recommendation bits, also in Linux's hyperv-tlfs.h); the dependencies are
 * QEMU's (docs/system/i386/hyperv.rst). */
#ifndef VSLOP_CORE_CPU_HYPERV_H
#define VSLOP_CORE_CPU_HYPERV_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum {
    HVF_RELAXED      = 1u << 0,   /* no watchdog on late timer interrupts (CPUID only) */
    HVF_VPINDEX      = 1u << 1,   /* HV_X64_MSR_VP_INDEX */
    HVF_RUNTIME      = 1u << 2,   /* HV_X64_MSR_VP_RUNTIME */
    HVF_TIME         = 1u << 3,   /* reference counter + reference TSC page */
    HVF_SYNIC        = 1u << 4,   /* synthetic interrupt controller */
    HVF_STIMER       = 1u << 5,   /* synthetic timers */
    HVF_STIMER_DIRECT = 1u << 6,  /* synthetic timers that interrupt directly */
    HVF_FREQUENCIES  = 1u << 7,   /* TSC and APIC frequency MSRs */
    HVF_VAPIC        = 1u << 8,   /* EOI/ICR/TPR MSRs and the VP assist page */
    HVF_IPI          = 1u << 9,   /* IPIs by hypercall */
    HVF_TLBFLUSH     = 1u << 10,  /* remote TLB flushes by hypercall */
    HVF_IDLE         = 1u << 11,  /* the guest idle MSR */
    HVF_ALL          = (1u << 12) - 1,
};

/* One row per feature: its -hyperv name, the features it needs, whether it
 * needs the hypervisor's local APIC (QEMU's WHPX enables these only with
 * its in-kernel irqchip; KVM's SynIC needs the in-kernel local APIC), and
 * the WHP synthetic feature bits (bank 0) it turns on. */
typedef struct { const char *name; uint32_t bit, needs; int apic; uint64_t whp; } HvFeat;

/* WHV_SYNTHETIC_PROCESSOR_FEATURES bank 0 (bit numbers; the MinGW-w64
 * headers this project builds with predate them, so they are numbers). */
#define HVW_HYPERVISOR_PRESENT  (1ull << 0)
#define HVW_HV1                 (1ull << 1)
#define HVW_VP_RUNTIME          (1ull << 2)
#define HVW_REF_COUNTER         (1ull << 3)
#define HVW_SYNIC               (1ull << 4)
#define HVW_STIMER              (1ull << 5)
#define HVW_INTR_CTRL           (1ull << 6)
#define HVW_HYPERCALL           (1ull << 7)
#define HVW_VP_INDEX            (1ull << 8)
#define HVW_REF_TSC             (1ull << 9)
#define HVW_GUEST_IDLE          (1ull << 10)
#define HVW_FREQUENCY           (1ull << 11)
#define HVW_EXT_GVA_FLUSH       (1ull << 15)
#define HVW_FAST_HC_OUTPUT      (1ull << 18)
#define HVW_DIRECT_STIMER       (1ull << 22)
#define HVW_TB_FLUSH            (1ull << 25)
#define HVW_CLUSTER_IPI         (1ull << 26)
#define HVW_SIGNAL_EVENTS       (1ull << 29)   /* HvSignalEvent: the VMBus's guest -> host signals (VSLOP_DEBUG=gpup) */
/* What every -hyperv partition gets: "Hv#1" in CPUID, the hypercall page
 * and guest OS id MSRs (Linux refuses Hyper-V without them). */
#define HVW_BASE (HVW_HYPERVISOR_PRESENT | HVW_HV1 | HVW_HYPERCALL | HVW_FAST_HC_OUTPUT)

static const HvFeat HV_FEATS[] = {
    { "relaxed",      HVF_RELAXED,       0,                                  0, 0 },
    { "vpindex",      HVF_VPINDEX,       0,                                  0, HVW_VP_INDEX },
    { "runtime",      HVF_RUNTIME,       0,                                  0, HVW_VP_RUNTIME },
    { "time",         HVF_TIME,          0,                                  0, HVW_REF_COUNTER | HVW_REF_TSC },
    { "synic",        HVF_SYNIC,         HVF_VPINDEX,                        1, HVW_SYNIC },
    { "stimer",       HVF_STIMER,        HVF_VPINDEX | HVF_SYNIC | HVF_TIME, 1, HVW_STIMER },
    { "stimer-direct", HVF_STIMER_DIRECT, HVF_STIMER,                        1, HVW_DIRECT_STIMER },
    { "frequencies",  HVF_FREQUENCIES,   0,                                  0, HVW_FREQUENCY },
    { "vapic",        HVF_VAPIC,         0,                                  1, HVW_INTR_CTRL },
    { "ipi",          HVF_IPI,           HVF_VPINDEX,                        1, HVW_CLUSTER_IPI },
    { "tlbflush",     HVF_TLBFLUSH,      HVF_VPINDEX,                        1, HVW_TB_FLUSH | HVW_EXT_GVA_FLUSH },
    { "idle",         HVF_IDLE,          0,                                  1, HVW_GUEST_IDLE },
};
#define HV_NFEATS ((int)(sizeof HV_FEATS / sizeof HV_FEATS[0]))
#define HV_LIST_MAX 200   /* longest -hyperv value taken: every name once fits in 120 */

static inline const HvFeat *hv_feat(uint32_t bit)
{
    for (int i = 0; i < HV_NFEATS; i++) if (HV_FEATS[i].bit == bit) return &HV_FEATS[i];
    return 0;
}

/* The features that need the hypervisor's local APIC. */
static inline uint32_t hv_apic_feats(void)
{
    uint32_t m = 0;
    for (int i = 0; i < HV_NFEATS; i++) if (HV_FEATS[i].apic) m |= HV_FEATS[i].bit;
    return m;
}

/* Features in mask whose needs are not all in mask. */
static inline uint32_t hv_unmet(uint32_t mask)
{
    uint32_t bad = 0;
    for (int i = 0; i < HV_NFEATS; i++)
        if ((mask & HV_FEATS[i].bit) && (HV_FEATS[i].needs & ~mask)) bad |= HV_FEATS[i].bit;
    return bad;
}

/* mask without every feature whose needs went missing, repeated until
 * nothing more drops (stimer-direct goes with stimer, stimer with synic). */
static inline uint32_t hv_close(uint32_t mask)
{
    uint32_t bad;
    while ((bad = hv_unmet(mask)) != 0) mask &= ~bad;
    return mask;
}

/* "a,b,c" for a mask, in table order ("none" for 0). */
static inline const char *hv_names(uint32_t mask, char *buf, size_t n)
{
    size_t at = 0;
    if (n) buf[0] = 0;
    for (int i = 0; i < HV_NFEATS && n; i++) {
        if (!(mask & HV_FEATS[i].bit)) continue;
        int w = snprintf(buf + at, n - at, "%s%s", at ? "," : "", HV_FEATS[i].name);
        if (w < 0 || (size_t)w >= n - at) break;
        at += (size_t)w;
    }
    if (n && !buf[0]) snprintf(buf, n, "none");
    return buf;
}

/* -hyperv's value: "on" (every feature, *named = 0: those this host or the
 * options cannot give are left out with a note), "off" (none), or a list of
 * names (*named = 1: exactly those, or refuse to start). Each name at most
 * once; a list must hold what its features need. 1 = good; else 0 with err. */
static inline int hv_parse(const char *v, uint32_t *mask, int *named, char *err, size_t errn)
{
    char tmp[HV_LIST_MAX + 1];
    *mask = 0; *named = 0;
    if (!strcmp(v, "on")) { *mask = HVF_ALL; return 1; }
    if (!strcmp(v, "off")) return 1;
    size_t len = strlen(v);
    if (len == 0 || len > HV_LIST_MAX) { snprintf(err, errn, "-hyperv: give on, off or a list of features"); return 0; }
    memcpy(tmp, v, len + 1);
    char *s = tmp;
    for (;;) {
        char *comma = strchr(s, ',');
        if (comma) *comma = 0;
        const HvFeat *f = 0;
        for (int i = 0; i < HV_NFEATS && !f; i++) if (!strcmp(s, HV_FEATS[i].name)) f = &HV_FEATS[i];
        if (!f) {   /* the word is echoed only if it is plain a-z, 0-9, '-' (it may come from a vm.cfg) */
            char known[160];
            int plain = *s != 0;
            for (const char *c = s; *c && plain; c++)
                plain = (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-';
            snprintf(err, errn, "-hyperv: %s%.40s%s (known: %s; or on, off)", plain ? "unknown feature \"" : "",
                     plain ? s : "not a feature name", plain ? "\"" : "", hv_names(HVF_ALL, known, sizeof known));
            return 0;
        }
        if (*mask & f->bit) { snprintf(err, errn, "-hyperv: %s named twice", f->name); return 0; }
        *mask |= f->bit;
        if (!comma) break;
        s = comma + 1;
    }
    uint32_t bad = hv_unmet(*mask);
    if (bad) {
        for (int i = 0; i < HV_NFEATS; i++) if (bad & HV_FEATS[i].bit) {
            char need[120];
            snprintf(err, errn, "-hyperv: %s needs %s", HV_FEATS[i].name, hv_names(HV_FEATS[i].needs & ~*mask, need, sizeof need));
            return 0;
        }
    }
    *named = 1;
    return 1;
}

/* Does a word look like -hyperv's value (so "-hyperv" alone can be "on"
 * and still be followed by a disk name in the Linux build)? Lower-case
 * letters, '-' and ',' only, not starting with '-'. */
static inline int hv_is_value(const char *w)
{
    if (!w || !*w || *w == '-') return 0;
    for (const char *c = w; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || *c == '-' || *c == ',')) return 0;
    return 1;
}

/* What the guest gets: wanted features minus those the host lacks (avail)
 * and, without the local APIC, those that need it; then minus what lost its
 * needs. A named list must come through whole: 0 with err naming what is
 * missing and why. On success *got and *dropped (wanted, not given). */
static inline int hv_settle(uint32_t want, int named, uint32_t avail, int apic,
                            uint32_t *got, uint32_t *dropped, char *err, size_t errn)
{
    uint32_t g = want & avail;
    if (!apic) g &= ~hv_apic_feats();
    g = hv_close(g);
    *got = g; *dropped = want & ~g;
    if (named && *dropped) {
        char miss[160];
        uint32_t no_host = want & ~avail, no_apic = apic ? 0 : (want & avail & hv_apic_feats());
        hv_names(*dropped, miss, sizeof miss);
        if (no_host) snprintf(err, errn, "-hyperv: this host's hypervisor does not offer %s", miss);
        else if (no_apic) snprintf(err, errn, "-hyperv: %s needs the APIC (no -noapic)", miss);
        else snprintf(err, errn, "-hyperv: %s cannot be given here", miss);
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- WHP */
/* The synthetic processor features bank 0 for a feature mask (0 for none:
 * the partition is left as without -hyperv). */
static inline uint64_t hv_whp_bank(uint32_t mask)
{
    if (!mask) return 0;
    uint64_t b = HVW_BASE;
    for (int i = 0; i < HV_NFEATS; i++) if (mask & HV_FEATS[i].bit) b |= HV_FEATS[i].whp;
    return b;
}
/* The features a WHP bank 0 (as WHvGetCapability reports what this Windows
 * supports) can give: those whose bits are all in it. relaxed is CPUID
 * only, so it needs just the base. */
static inline uint32_t hv_from_whp_bank(uint64_t have)
{
    if ((have & HVW_BASE) != HVW_BASE) return 0;
    uint32_t m = 0;
    for (int i = 0; i < HV_NFEATS; i++) if ((have & HV_FEATS[i].whp) == HV_FEATS[i].whp) m |= HV_FEATS[i].bit;
    return m;
}

/* -------------------------------------------------------- CPUID (KVM) */
/* Hyper-V TLFS: leaf 40000003h EAX (HV_PARTITION_PRIVILEGE_MASK bits 0-31) */
#define HVC3A_VP_RUNTIME   (1u << 0)
#define HVC3A_TIME_REF     (1u << 1)
#define HVC3A_SYNIC        (1u << 2)
#define HVC3A_STIMER       (1u << 3)
#define HVC3A_APIC_ACCESS  (1u << 4)
#define HVC3A_HYPERCALL    (1u << 5)
#define HVC3A_VP_INDEX     (1u << 6)
#define HVC3A_REF_TSC      (1u << 9)
#define HVC3A_GUEST_IDLE   (1u << 10)
#define HVC3A_FREQUENCY    (1u << 11)
/* 40000003h EBX (privilege bits 32-63): post messages, signal events */
#define HVC3B_POST_MSG     (1u << 4)
#define HVC3B_SIGNAL_EV    (1u << 5)
/* 40000003h EDX */
#define HVC3D_GUEST_IDLE   (1u << 5)
#define HVC3D_FREQUENCY    (1u << 8)
#define HVC3D_DIRECT_STIMER (1u << 19)
/* 40000004h EAX: recommendations */
#define HVC4A_REMOTE_FLUSH (1u << 2)
#define HVC4A_APIC_ACCESS  (1u << 3)
#define HVC4A_RELAXED      (1u << 5)
#define HVC4A_CLUSTER_IPI  (1u << 10)

#define HV_CPUID_MAX_LEAF  0x40000005u   /* TLFS: at least 40000005h */

/* The Hyper-V CPUID leaf for a feature mask (r = EAX, EBX, ECX, EDX):
 * 40000000h-40000005h, zero above and for mask 0. ncpu: 40000005h's
 * virtual processor limit. Version (40000002h): Windows 10, as QEMU
 * reports by default. */
static inline void hv_cpuid(uint32_t leaf, uint32_t mask, int ncpu, uint32_t r[4])
{
    r[0] = r[1] = r[2] = r[3] = 0;
    if (!mask) return;
    switch (leaf) {
    case 0x40000000u:   /* max leaf, "Microsoft Hv" */
        r[0] = HV_CPUID_MAX_LEAF; r[1] = 0x7263694Du; r[2] = 0x666F736Fu; r[3] = 0x76482074u;
        break;
    case 0x40000001u:   /* "Hv#1" */
        r[0] = 0x31237648u;
        break;
    case 0x40000002u:   /* build 14393, version 10.0 */
        r[0] = 14393; r[1] = 0x000A0000u;
        break;
    case 0x40000003u:
        r[0] = HVC3A_HYPERCALL;
        if (mask & HVF_RUNTIME) r[0] |= HVC3A_VP_RUNTIME;
        if (mask & HVF_TIME) r[0] |= HVC3A_TIME_REF | HVC3A_REF_TSC;
        if (mask & HVF_SYNIC) { r[0] |= HVC3A_SYNIC; r[1] |= HVC3B_POST_MSG | HVC3B_SIGNAL_EV; }
        if (mask & HVF_STIMER) r[0] |= HVC3A_STIMER;
        if (mask & HVF_STIMER_DIRECT) r[3] |= HVC3D_DIRECT_STIMER;
        if (mask & HVF_VAPIC) r[0] |= HVC3A_APIC_ACCESS;
        if (mask & HVF_VPINDEX) r[0] |= HVC3A_VP_INDEX;
        if (mask & HVF_IDLE) { r[0] |= HVC3A_GUEST_IDLE; r[3] |= HVC3D_GUEST_IDLE; }
        if (mask & HVF_FREQUENCIES) { r[0] |= HVC3A_FREQUENCY; r[3] |= HVC3D_FREQUENCY; }
        break;
    case 0x40000004u:
        if (mask & HVF_RELAXED) r[0] |= HVC4A_RELAXED;
        if (mask & HVF_VAPIC) r[0] |= HVC4A_APIC_ACCESS;
        if (mask & HVF_TLBFLUSH) r[0] |= HVC4A_REMOTE_FLUSH;
        if (mask & HVF_IPI) r[0] |= HVC4A_CLUSTER_IPI;
        r[1] = 0xFFFFFFFFu;   /* spinlock retries: never notify */
        break;
    case 0x40000005u:   /* limits */
        r[0] = (uint32_t)(ncpu > 0 ? ncpu : 1);
        break;
    }
}

/* The features a set of Hyper-V CPUID leaves offers (KVM's
 * KVM_GET_SUPPORTED_HV_CPUID: 40000003h EAX/EDX, 40000004h EAX). relaxed
 * needs nothing from the host; the hypercall MSR is needed for any. */
static inline uint32_t hv_from_cpuid(uint32_t c3a, uint32_t c3d, uint32_t c4a)
{
    if (!(c3a & HVC3A_HYPERCALL)) return 0;
    uint32_t m = HVF_RELAXED;
    if (c3a & HVC3A_VP_INDEX) m |= HVF_VPINDEX;
    if (c3a & HVC3A_VP_RUNTIME) m |= HVF_RUNTIME;
    if ((c3a & (HVC3A_TIME_REF | HVC3A_REF_TSC)) == (HVC3A_TIME_REF | HVC3A_REF_TSC)) m |= HVF_TIME;
    if (c3a & HVC3A_SYNIC) m |= HVF_SYNIC;
    if (c3a & HVC3A_STIMER) m |= HVF_STIMER;
    if (c3d & HVC3D_DIRECT_STIMER) m |= HVF_STIMER_DIRECT;
    if ((c3a & HVC3A_FREQUENCY) && (c3d & HVC3D_FREQUENCY)) m |= HVF_FREQUENCIES;
    if (c3a & HVC3A_APIC_ACCESS) m |= HVF_VAPIC;
    if (c4a & HVC4A_CLUSTER_IPI) m |= HVF_IPI;
    if (c4a & HVC4A_REMOTE_FLUSH) m |= HVF_TLBFLUSH;
    if ((c3a & HVC3A_GUEST_IDLE) && (c3d & HVC3D_GUEST_IDLE)) m |= HVF_IDLE;
    return m;
}

/* ------------------------------------------------ snapshots (format 6)
 * The synthetic MSRs a snapshot keeps per CPU, in restore order, each with
 * the feature that brings it (0: every -hyperv partition has it). The
 * guest OS id goes before the hypercall page (KVM ignores the hypercall MSR
 * until the guest OS id is set), the SynIC's control and pages before its
 * SINTs, the synthetic timers last (each config before its count: a count
 * written with the timer on starts it). Not kept: VP_INDEX (vslop's, set at
 * start), SVERSION, the frequencies and TIME_REF_COUNT (read-only), EOM
 * (write-only), the APIC MSRs (the local APIC's own state), GUEST_IDLE.
 * WHP has no registers for the synthetic timers; there the timers are one
 * block of the hypervisor's (WHvVirtualProcessorStateTypeSynicTimerState). */
typedef struct { uint32_t idx, feat; } HvSnapMsr;
#define HVM_GUEST_OS_ID   0x40000000u
#define HVM_HYPERCALL     0x40000001u
#define HVM_VP_RUNTIME    0x40000010u
#define HVM_REFERENCE_TSC 0x40000021u
#define HVM_VP_ASSIST     0x40000073u
#define HVM_SCONTROL      0x40000080u
#define HVM_SIEFP         0x40000082u
#define HVM_SIMP          0x40000083u
#define HVM_SINT0         0x40000090u   /* .. SINT15 0x4000009F */
#define HVM_STIMER0_CONFIG 0x400000B0u  /* CONFIG, COUNT pairs to STIMER3_COUNT 0x400000B7 */
static const HvSnapMsr HV_SNAP_MSRS[] = {
    { HVM_GUEST_OS_ID, 0 }, { HVM_HYPERCALL, 0 },
    { HVM_REFERENCE_TSC, HVF_TIME }, { HVM_VP_RUNTIME, HVF_RUNTIME }, { HVM_VP_ASSIST, HVF_VAPIC },
    { HVM_SCONTROL, HVF_SYNIC }, { HVM_SIEFP, HVF_SYNIC }, { HVM_SIMP, HVF_SYNIC },
    { HVM_SINT0 + 0, HVF_SYNIC }, { HVM_SINT0 + 1, HVF_SYNIC }, { HVM_SINT0 + 2, HVF_SYNIC }, { HVM_SINT0 + 3, HVF_SYNIC },
    { HVM_SINT0 + 4, HVF_SYNIC }, { HVM_SINT0 + 5, HVF_SYNIC }, { HVM_SINT0 + 6, HVF_SYNIC }, { HVM_SINT0 + 7, HVF_SYNIC },
    { HVM_SINT0 + 8, HVF_SYNIC }, { HVM_SINT0 + 9, HVF_SYNIC }, { HVM_SINT0 + 10, HVF_SYNIC }, { HVM_SINT0 + 11, HVF_SYNIC },
    { HVM_SINT0 + 12, HVF_SYNIC }, { HVM_SINT0 + 13, HVF_SYNIC }, { HVM_SINT0 + 14, HVF_SYNIC }, { HVM_SINT0 + 15, HVF_SYNIC },
    { HVM_STIMER0_CONFIG + 0, HVF_STIMER }, { HVM_STIMER0_CONFIG + 1, HVF_STIMER },
    { HVM_STIMER0_CONFIG + 2, HVF_STIMER }, { HVM_STIMER0_CONFIG + 3, HVF_STIMER },
    { HVM_STIMER0_CONFIG + 4, HVF_STIMER }, { HVM_STIMER0_CONFIG + 5, HVF_STIMER },
    { HVM_STIMER0_CONFIG + 6, HVF_STIMER }, { HVM_STIMER0_CONFIG + 7, HVF_STIMER },
};
#define HV_SNAP_NMSRS ((int)(sizeof HV_SNAP_MSRS / sizeof HV_SNAP_MSRS[0]))

/* An MSR from HV_SNAP_MSRS that a partition with these features has. */
static inline int hv_snap_msr_known(uint32_t idx, uint32_t feats)
{
    if (!feats) return 0;
    for (int i = 0; i < HV_SNAP_NMSRS; i++)
        if (HV_SNAP_MSRS[i].idx == idx) return !HV_SNAP_MSRS[i].feat || (feats & HV_SNAP_MSRS[i].feat) != 0;
    return 0;
}

/* A value from a snapshot file (untrusted) is one the guest itself could
 * have written to that MSR (Hyper-V TLFS: "Hypercall page", "Partition
 * reference TSC", "SynIC MSRs", "Synthetic timer MSRs", "VP assist page";
 * the same reserved bits KVM's kvm_hv_set_msr() refuses for a guest), on a
 * partition with these features. Page MSRs: enable (and, for the hypercall
 * page, locked) bits, reserved bits 11:1 zero, a page below 2^52. 1 = ok. */
#define HV_PAGE_MSR_OK(v, low) (((v) & 0xFFEull & ~(uint64_t)(low)) == 0 && ((v) >> 52) == 0)
static inline int hv_snap_msr_ok(uint32_t idx, uint64_t v, uint32_t feats)
{
    if (!hv_snap_msr_known(idx, feats)) return 0;
    switch (idx) {
    case HVM_GUEST_OS_ID: case HVM_VP_RUNTIME: return 1;
    case HVM_HYPERCALL: return HV_PAGE_MSR_OK(v, 0x2);   /* bit 1: locked */
    case HVM_REFERENCE_TSC: case HVM_VP_ASSIST: case HVM_SIEFP: case HVM_SIMP: return HV_PAGE_MSR_OK(v, 0);
    case HVM_SCONTROL: return (v & ~1ull) == 0;
    default: break;
    }
    if (idx >= HVM_SINT0 && idx < HVM_SINT0 + 16) {
        /* vector 7:0, masked 16, auto-EOI 17, polling 18; an unmasked SINT
         * needs a vector of 16 or more (TLFS "SINTx registers") */
        if (v & ~0x700FFull) return 0;
        return (v & (1ull << 16)) || (v & 0xFF) >= 16;
    }
    if (idx >= HVM_STIMER0_CONFIG && idx < HVM_STIMER0_CONFIG + 8) {
        if ((idx - HVM_STIMER0_CONFIG) & 1) return 1;   /* a count: any */
        /* enable 0, periodic 1, lazy 2, auto-enable 3, APIC vector 11:4,
         * direct mode 12, SINTx 19:16; direct mode needs stimer-direct */
        if (v & ~0xF1FFFull) return 0;
        return !(v & (1ull << 12)) || (feats & HVF_STIMER_DIRECT);
    }
    return 0;
}

/* The per-CPU blocks of the hypervisor's own a WHP snapshot keeps (KVM
 * keeps the SynIC's pages in guest RAM and the timers in the MSRs above):
 * the SynIC message page and event flag page (4 KB each: 16 SINTs x 256
 * bytes), the synthetic timers' state. Each at most HV_SNAP_BLOB_MAX. */
enum { HV_BLOB_MSG_PAGE, HV_BLOB_EVENT_PAGE, HV_BLOB_TIMERS, HV_NBLOBS };
#define HV_SNAP_BLOB_MAX 4096u
/* 1 = a block of n bytes is one this partition could have: the pages
 * exactly 4 KB and only with synic, the timers only with stimer. */
static inline int hv_snap_blob_ok(int which, uint32_t n, uint32_t feats)
{
    if (!n) return 1;
    if (n > HV_SNAP_BLOB_MAX) return 0;
    if (which == HV_BLOB_TIMERS) return (feats & HVF_STIMER) != 0;
    return (which == HV_BLOB_MSG_PAGE || which == HV_BLOB_EVENT_PAGE) && n == HV_SNAP_BLOB_MAX && (feats & HVF_SYNIC);
}

/* After a load sets the partition's reference time (want, 100 ns units),
 * the CPUs' TSCs are written. Whether the hypervisor's reference time
 * then moves with a TSC write is not documented: the TLFS defines it
 * through the TSC (reference TSC page: ReferenceTime = ((VirtualTsc *
 * TscScale) >> 64) + TscOffset), and a fresh partition's TSC that jumps
 * from 0 to the saved value would carry the reference time that far
 * ahead (T22-21). now: the reference time read back, elapsed: the host's
 * time since want was set (100 ns units). Kept: now from want to
 * elapsed + HV_REF_SLACK past it (the time stood still - a partition
 * whose CPUs have not run since - or ran on with the host). Anything
 * else moved with something written meanwhile: 1, and *fix is the value
 * to set again (want, plus the host's time since: never behind what a
 * running time would show). Modulo 2^64, as the counter is. */
#define HV_REF_SLACK 100000ull   /* 10 ms */
static inline int hv_ref_moved(uint64_t want, uint64_t now, uint64_t elapsed, uint64_t *fix)
{
    uint64_t lim = elapsed > ~0ull - HV_REF_SLACK ? ~0ull : elapsed + HV_REF_SLACK;
    if (now - want <= lim) return 0;
    *fix = want + elapsed;
    return 1;
}

#endif /* VSLOP_CORE_CPU_HYPERV_H */
