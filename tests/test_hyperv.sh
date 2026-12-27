#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/cpu_hyperv.h src/core/options.c src/core/vslop_snap.c
# -hyperv without a hypervisor: the policy in src/core/cpu_hyperv.h
# (tests/test_hyperv.c: values, needs, what a host without a feature or the
# APIC keeps, the WHP bank and the KVM CPUID leaves), that both platform
# files apply it, the option and vm.cfg key exist, and - where the MinGW-w64
# headers are new enough to name them - that vslop.c's numbers for the WHP
# property and capability match the headers.
set -e
cd "$(dirname "$0")/.."
B=build/hyperv-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -Isrc -o $B/test_hyperv tests/test_hyperv.c
$B/test_hyperv
grep -q 'hv_whp_bank(' src/vslop.c && grep -q '0x0000100C' src/vslop.c && grep -q '0x00001008' src/vslop.c ||
    { echo "FAIL: src/vslop.c does not set the synthetic processor features"; exit 1; }
grep -q 'hv_cpuid(' src/vslop_kvm.c && grep -q 'KVM_CAP_HYPERV_SYNIC2' src/vslop_kvm.c && grep -q 'KVM_EXIT_HYPERV:' src/vslop_kvm.c ||
    { echo "FAIL: src/vslop_kvm.c does not give -hyperv's leaves, SynIC or handle KVM_EXIT_HYPERV"; exit 1; }
grep -q '"-hyperv"' src/core/options.c || { echo "FAIL: src/core/options.c has no -hyperv option"; exit 1; }
grep -q '"hyperv", CFG_VALUE' src/core/vslop_config.h || { echo "FAIL: vm.cfg has no hyperv key"; exit 1; }
grep -q 'snap_hv_ops = &' src/vslop_kvm.c && grep -q 'snap_hv_ops = &' src/vslop.c && grep -q 'SNAP_VERSION_HV' src/core/vslop_snap.c ||
    { echo "FAIL: a platform does not save -hyperv's state in snapshots (format 6)"; exit 1; }
# The WHP numbers against a header that names them (newer MinGW-w64 or the SDK)
if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 &&
   printf '#include <windows.h>\n#include <WinHvPlatform.h>\nint x = WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks;\n' |
       x86_64-w64-mingw32-gcc -fsyntax-only -x c - 2>/dev/null; then
    cat > $B/hdr.c <<'C'
#include <windows.h>
#include <WinHvPlatform.h>
#include "core/cpu_hyperv.h"
_Static_assert(WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks == 0x100C, "property");
_Static_assert(WHvCapabilityCodeSyntheticProcessorFeaturesBanks == 0x1008, "capability");
_Static_assert(sizeof(WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS) == 16, "banks");
static int bit(WHV_SYNTHETIC_PROCESSOR_FEATURES f) { return f.AsUINT64 == 0 ? -1 : __builtin_ctzll(f.AsUINT64); }
int main(void)
{
    WHV_SYNTHETIC_PROCESSOR_FEATURES f;
#define CHK(field, mask) do { f.AsUINT64 = 0; f.field = 1; if (1ull << bit(f) != (mask)) return 1; } while (0)
    CHK(HypervisorPresent, HVW_HYPERVISOR_PRESENT); CHK(Hv1, HVW_HV1); CHK(AccessVpRunTimeReg, HVW_VP_RUNTIME);
    CHK(AccessPartitionReferenceCounter, HVW_REF_COUNTER); CHK(AccessSynicRegs, HVW_SYNIC);
    CHK(AccessSyntheticTimerRegs, HVW_STIMER); CHK(AccessIntrCtrlRegs, HVW_INTR_CTRL);
    CHK(AccessHypercallRegs, HVW_HYPERCALL); CHK(AccessVpIndex, HVW_VP_INDEX);
    CHK(AccessPartitionReferenceTsc, HVW_REF_TSC); CHK(AccessGuestIdleReg, HVW_GUEST_IDLE);
    CHK(AccessFrequencyRegs, HVW_FREQUENCY); CHK(EnableExtendedGvaRangesForFlushVirtualAddressList, HVW_EXT_GVA_FLUSH);
    CHK(FastHypercallOutput, HVW_FAST_HC_OUTPUT); CHK(DirectSyntheticTimers, HVW_DIRECT_STIMER);
    CHK(TbFlushHypercalls, HVW_TB_FLUSH); CHK(SyntheticClusterIpi, HVW_CLUSTER_IPI);
    return 0;
}
C
    x86_64-w64-mingw32-gcc -Isrc -o $B/hdr.exe $B/hdr.c && echo "test_hyperv: WHP header values compiled OK"
    if command -v wine >/dev/null 2>&1; then
        WINEDEBUG=-all wine $B/hdr.exe >/dev/null 2>&1 && echo "test_hyperv: WHP bit positions OK" ||
            { echo "FAIL: WHV_SYNTHETIC_PROCESSOR_FEATURES bits differ from cpu_hyperv.h"; exit 1; }
    fi
else
    echo "test_hyperv: SKIP header check (this MinGW-w64 does not name the synthetic processor features)"
fi
echo "test_hyperv.sh: PASS"
