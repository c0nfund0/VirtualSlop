/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * tsc_sync.h - every CPU's TSC as of one moment across a snapshot's batch
 * of CPU state reads or writes (control.h ctl_plat_snap_cpus()): the
 * moment the devices' clocks are saved or loaded as of too (snap_now_ns).
 * Header-only, used by src/vslop.c (WHP: host TSC ticks) and
 * src/vslop_kvm.c (host_ns() in the guest's TSC ticks); tests/test_tsc_sync.sh,
 * tests/test_snapshot.c test_tsc_as_of_devices.
 *
 * The CPUs read or set their state one after another, each on its own
 * thread, while the guest's TSCs keep counting with the host's. A guest's
 * TSCs run together (same rate, the same value at the same moment), so,
 * with ref the host TSC at the batch's start:
 *  - save: CPU i reads T_i at host TSC h_i; as of ref it was
 *    T_i - (h_i - ref);
 *  - load: CPU i writes at host TSC h_i; to stand as of ref where the
 *    saved values stood, it writes S_i + (h_i - ref).
 * The guest's TSC counts at the host's rate (WHP does not scale it on the
 * host it runs on); host TSC readings come from any core (invariant TSC,
 * kept together by the host). A host reading before ref (another core a
 * little behind) counts as ref: nothing moves back. Arithmetic modulo
 * 2^64, as the TSC wraps.
 */
#ifndef VSLOP_CORE_TSC_SYNC_H
#define VSLOP_CORE_TSC_SYNC_H
#include <stdint.h>

/* host ticks from ref to h, 0 if h is not after ref or ref is 0 (no
 * batch: a value read or written outside one stays as it is) */
static inline uint64_t tsc_sync_since(uint64_t ref, uint64_t h)
{
    if (!ref) return 0;
    uint64_t d = h - ref;
    return (int64_t)d > 0 ? d : 0;
}
/* save: CPU's TSC read as tsc at host h, as of ref */
static inline uint64_t tsc_sync_saved(uint64_t tsc, uint64_t h, uint64_t ref) { return tsc - tsc_sync_since(ref, h); }
/* load: what to write at host h for a CPU saved as saved (as of the save's
 * reference moment), so that every CPU stands as of this batch's ref */
static inline uint64_t tsc_sync_load(uint64_t saved, uint64_t h, uint64_t ref) { return saved + tsc_sync_since(ref, h); }

/* KVM's reference is host_ns(): ns of a TSC counting at khz kHz in
 * ticks, split to keep the product inside 64 bits */
static inline uint64_t tsc_sync_ns_ticks(uint64_t ns, uint32_t khz)
{
    return (ns / 1000000ull) * khz + (ns % 1000000ull) * khz / 1000000ull;
}

#endif /* VSLOP_CORE_TSC_SYNC_H */
