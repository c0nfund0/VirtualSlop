#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The firmware files the release packages ship, built from pinned source:
#
#   tools/make_ovmf_release.sh   -> build/ovmf/OVMF.fd OVMF_CODE.fd OVMF_VARS.fd
#                                     OVMF_VARS_4M.ms.fd OVMF-SHA256SUMS
#                                     NOTICE-ovmf.txt BUILD-INFO.txt build.log
#
# Build pinned EDK2, enroll the pinned certificates, verify the VARS
# templates and record hashes for delivery to the packaging job.
#
# Needs on PATH: the tools/build_ovmf.sh ones (gcc make nasm iasl python3 git,
# uuid-dev) plus curl and dpkg-deb (only for cert-extract pins). Run on Linux
# (the Windows runners cannot build EDK2); about 1.5 GB in build/ovmf/src
# while building, removed with KEEP=0.
set -eu
cd "$(dirname "$0")/.."
OUT=build/ovmf
edk2_pin=$(awk '$1 == "edk2" {print $2, $3}' tools/ovmf.lock)
read -r EDK2_TAG EDK2_COMMIT <<EOF
$edk2_pin
EOF
EDK2_TAG="$EDK2_TAG" EDK2_COMMIT="$EDK2_COMMIT" TARGET=RELEASE KEEP=1 tools/build_ovmf.sh
# Copy the notices from the same pinned tree and submodules as the firmware.
{
    cat tools/release/NOTICE-ovmf.txt
    for licence in License.txt OvmfPkg/License.txt \
        CryptoPkg/Library/OpensslLib/openssl/LICENSE.txt \
        CryptoPkg/Library/MbedTlsLib/mbedtls/LICENSE \
        SecurityPkg/DeviceSecurity/SpdmLib/libspdm/LICENSE.md \
        MdeModulePkg/Library/BrotliCustomDecompressLib/brotli/LICENSE; do
        printf '\n--- EDK2 %s ---\n' "$licence"
        cat "$OUT/src/$licence"
    done
    openssl_notice=CryptoPkg/Library/OpensslLib/openssl/NOTICE
    if [ -f "$OUT/src/$openssl_notice" ]; then
        printf '\n--- EDK2 %s ---\n' "$openssl_notice"
        cat "$OUT/src/$openssl_notice"
    fi
} >"$OUT/NOTICE-ovmf.txt"

python3 tools/ovmf_lock.py fetch "$OUT/certs"
python3 tools/ovmf_lock.py unpack-tool "$OUT"
VFROOT=$(echo "$OUT"/virt-firmware-*/)
[ -d "$VFROOT/virt/firmware" ] || { echo "make_ovmf_release.sh: virt-firmware not unpacked in $OUT" >&2; exit 1; }

# the Microsoft-key VARS template: a copy of the empty store with
#   PK  = Ubuntu OVMF Secure Boot key (from the pinned ovmf deb; the same PK
#         Ubuntu ships in OVMF_VARS_4M.ms.fd)
#   KEK = Microsoft Corporation KEK CA 2011
#   db  = Microsoft Windows Production PCA 2011 + Microsoft UEFI CA 2011
#   SecureBoot = 1
cp "$OUT/OVMF_VARS.fd" "$OUT/OVMF_VARS_4M.ms.fd"
chmod u+w "$OUT/OVMF_VARS_4M.ms.fd"
MS=77fa9abd-0359-4d32-bd60-28f4e78f784b   # Microsoft's signature owner GUID
PYTHONPATH="$VFROOT" python3 -m virt.firmware.vars \
    --inplace "$OUT/OVMF_VARS_4M.ms.fd" \
    --set-pk 8be4df61-93ca-11d2-aa0d-00e098032b8c "$OUT/certs/UbuntuOVMF-SB-PK.der" \
    --add-kek "$MS" "$OUT/certs/MicCorKEKCA2011_2011-06-24.crt" \
    --add-db  "$MS" "$OUT/certs/MicWinProPCA2011_2011-10-19.crt" \
    --add-db  "$MS" "$OUT/certs/MicCorUefCA2011_2011-06-27.crt" \
    --sb

python3 tools/ovmf_lock.py verify-artifacts "$OUT"
(cd "$OUT" && sha256sum -- OVMF.fd OVMF_CODE.fd OVMF_VARS.fd OVMF_VARS_4M.ms.fd NOTICE-ovmf.txt BUILD-INFO.txt >OVMF-SHA256SUMS)

{
    echo "=== make_ovmf_release.sh $(date -u +%Y-%m-%dT%H:%M:%SZ) ==="
    cat "$OUT/BUILD-INFO.txt"
    echo
    echo "enrolled into OVMF_VARS_4M.ms.fd (pinned certs, tools/ovmf.lock):"
    PYTHONPATH="$VFROOT" python3 -m virt.firmware.vars \
        --input "$OUT/OVMF_VARS_4M.ms.fd" --print 2>/dev/null | grep -E '^(PK|KEK|db|SecureBoot)' || true
    echo
    cat "$OUT/OVMF-SHA256SUMS"
} > "$OUT/build.log"
if [ "${KEEP:-1}" = 0 ]; then
    rm -rf "$OUT/src"
fi
cat "$OUT/build.log"
echo "Release firmware in $OUT (packaged flat beside the programs; see docs/RELEASING.md)"
