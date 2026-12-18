#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: src/dev/dev_tpm.* src/dev/tpm_ppi* src/dev/dev_fwcfg.*
# TPM physical presence with a real firmware and OS (tests/test_tpm_ppi_linux.py):
# Linux requests a TPM Clear, OVMF asks, F12 confirms, Linux sees Success.
# Needs /dev/kvm, OVMF, a vslop built with libtpms, the test initrd
# (tests/test_linux_boot.sh) and a kernel with tpm_crb + tpm_ppi built in:
# Alpine's "virt" kernel has no TPM drivers, so Ubuntu's generic one, in
# build/ubk/vmlinuz:
#   mkdir -p build/ubk && cd build/ubk && apt-get download linux-image-$(uname -r) &&
#   dpkg-deb -x linux-image-*.deb x && cp x/boot/vmlinuz-* vmlinuz && chmod 644 vmlinuz
# (or VSLOP_TPM_KERNEL=bzImage). Skips without them.
set -e
cd "$(dirname "$0")/.."
K=${VSLOP_TPM_KERNEL:-build/ubk/vmlinuz}
OVMF=/usr/share/ovmf/OVMF.fd
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: TPM PPI with Linux (no usable /dev/kvm)"; exit 0; }
[ -f "$OVMF" ] && [ -s "$K" ] && [ -s build/test-initrd.gz ] ||
    { echo "SKIP: TPM PPI with Linux (needs $OVMF, $K and build/test-initrd.gz; see the top of $0)"; exit 0; }
make -s build/vslop 2>/dev/null
build/vslop -tpm /dev/null -help 2>&1 | grep -q 'no TPM support' && { echo "SKIP: TPM PPI with Linux (vslop built without libtpms)"; exit 0; }
B=build/ppi-linux
rm -rf $B; mkdir -p $B
R=$(python3 tests/test_tpm_ppi_linux.py build/vslop "$OVMF" "$K" build/test-initrd.gz $B/tpm.state 47210 $B) ||
    { echo "$R"; tail -c 1500 $B/ppi-serial.log | tr -d '\000'; echo; echo "FAIL: TPM PPI with Linux (logs in $B)"; exit 1; }
echo "PASS: TPM PPI with Linux and OVMF: $R"
