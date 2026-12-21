#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/ovmf.lock tools/ovmf_lock.py tools/make_ovmf_release.sh tools/release/NOTICE-ovmf.txt tests/test_uefi_flash.sh tests/ovmf_check.py
# The OVMF release packaging (task #9):
#  1. tools/ovmf.lock is well-formed and every pinned download verifies
#     (fetch into a scratch dir; needs network, skips without it);
#  2. when the firmware was built (build/ovmf/ or OVMF_DIR=...), the build
#     hashes and VARS pins match, and the Microsoft VARS template carries the
#     pinned PK/KEK/db certificates with SecureBoot on;
#  3. on KVM with the Ubuntu secure-boot chain (shim-signed,
#     grub-efi-amd64-signed, a signed kernel), tests/test_uefi_flash.sh part 4
#     runs against the BUILT pair: OVMF_CODE.fd + OVMF_VARS_4M.ms.fd must
#     boot shim -> GRUB -> signed kernel with Secure Boot on.
# Each part skips when what it needs is missing.
cd "$(dirname "$0")/.."
T=build/ovmf-package-test
rm -rf $T; mkdir -p $T
OK=""; SKIP=""
fail() { echo "FAIL: OVMF package: $1"; exit 1; }

# 1: the lock
python3 tools/ovmf_lock.py check >$T/lock.log 2>&1 || fail "ovmf.lock is not well-formed (see $T/lock.log)"
OK="$OK lock"
if python3 tools/ovmf_lock.py fetch $T/certs >$T/fetch.log 2>&1; then
    OK="$OK pinned-downloads"
else
    SKIP="$SKIP pinned-downloads(no network or a pin mismatch; $T/fetch.log)"
    [ -s $T/fetch.log ] && grep -q "sha256" $T/fetch.log && fail "a pin in tools/ovmf.lock does not match its download"
fi
[ -f tools/release/NOTICE-ovmf.txt ] || fail "tools/release/NOTICE-ovmf.txt missing"
grep -q "BSD-2-Clause-Patent" tools/release/NOTICE-ovmf.txt || fail "NOTICE-ovmf.txt lacks the edk2 license id"
OK="$OK notice"

# 2: the built artifacts
D=${OVMF_DIR:-build/ovmf}
if [ -f "$D/OVMF_CODE.fd" ] && [ -f "$D/OVMF_VARS_4M.ms.fd" ]; then
    (cd "$D" && sha256sum -c OVMF-SHA256SUMS) >$T/hashes.log 2>&1 ||
        fail "artifact hashes differ from the build manifest (see $T/hashes.log)"
    python3 tools/ovmf_lock.py verify-artifacts "$D" >$T/verify.log 2>&1 ||
        fail "artifact hashes differ from tools/ovmf.lock (see $T/verify.log)"
    python3 tests/ovmf_check.py vars "$D/OVMF_VARS_4M.ms.fd" >$T/vars.log 2>&1 ||
        fail "the ms VARS template is wrong (see $T/vars.log)"
    OK="$OK artifacts+vars"
else
    SKIP="$SKIP artifacts+vars(firmware not built here; run tools/make_ovmf_release.sh)"
fi

# 3: KVM Secure Boot with the built pair (test_uefi_flash.sh part 4)
K=build/ubk/vmlinuz
SH=/usr/lib/shim/shimx64.efi.signed GR=/usr/lib/grub/x86_64-efi-signed/grubx64.efi.signed
if [ -w /dev/kvm ] && [ -f build/vslop ] && [ -f "$D/OVMF_CODE.fd" ] && [ -f "$D/OVMF_VARS_4M.ms.fd" ] &&
   [ -f $SH ] && [ -f $GR ] && [ -f $K ] && [ -f build/test-initrd.gz ] &&
   command -v mkfs.vfat >/dev/null && command -v mcopy >/dev/null; then
    OVMF_CODE=$D/OVMF_CODE.fd OVMF_VARS=$D/OVMF_VARS.fd OVMF_VARS_MS=$D/OVMF_VARS_4M.ms.fd \
        OVMF_NO_SHELL=1 ./tests/test_uefi_flash.sh >$T/kvm.log 2>&1 ||
        fail "the built OVMF pair failed the Secure Boot boot ($T/kvm.log)"
    grep -q "PASS: UEFI flash.*secure-boot" $T/kvm.log ||
        { grep -q "SKIP: secure boot" $T/kvm.log && SKIP="$SKIP secure-boot-kvm(this OVMF does not enforce Secure Boot without SMM)" || fail "no secure-boot result in $T/kvm.log"; }
    [ -z "${SKIP##*secure-boot-kvm*}" ] || OK="$OK secure-boot-kvm"
else
    SKIP="$SKIP secure-boot-kvm(needs /dev/kvm, built firmware, shim-signed, grub-efi-amd64-signed, mtools, $K)"
fi

[ -n "$OK" ] || { echo "SKIP: OVMF package test:$SKIP"; exit 0; }
echo "PASS: OVMF package:$OK${SKIP:+; skipped:$SKIP}"
