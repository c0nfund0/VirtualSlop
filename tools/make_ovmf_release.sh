#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The firmware files the release packages ship, built from pinned source:
#
#   tools/make_ovmf_release.sh   -> build/ovmf/OVMF.fd OVMF_CODE.fd OVMF_VARS.fd
#                                     OVMF_VARS_4M.ms.fd BUILD-INFO.txt build.log
#
# Steps: pinned EDK2 build (tools/build_ovmf.sh; the clone must be at the
# commit tools/ovmf.lock pins), pinned certificate downloads (same lock),
# enrollment of Microsoft's Secure Boot keys (db/KEK) and the Ubuntu OVMF
# platform key (PK) into a copy of the built variable store with the pinned
# virt-firmware tools, then verification of every artifact hash against
# tools/ovmf.lock - any mismatch fails the build. Nothing is uploaded or
# committed by this script; the release workflow packages build/ovmf/.
#
# Needs on PATH: the tools/build_ovmf.sh ones (gcc make nasm iasl python3 git,
# uuid-dev) plus curl and dpkg-deb (only for cert-extract pins). Run on Linux
# (the Windows runners cannot build EDK2); about 1.5 GB in build/ovmf/src
# while building, removed with KEEP=0.
set -eu
cd "$(dirname "$0")/.."
OUT=build/ovmf
KEEP=${KEEP:-1} tools/build_ovmf.sh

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

{
    echo "=== make_ovmf_release.sh $(date -u +%Y-%m-%dT%H:%M:%SZ) ==="
    cat "$OUT/BUILD-INFO.txt"
    echo
    echo "enrolled into OVMF_VARS_4M.ms.fd (pinned certs, tools/ovmf.lock):"
    PYTHONPATH="$VFROOT" python3 -m virt.firmware.vars \
        --input "$OUT/OVMF_VARS_4M.ms.fd" --print 2>/dev/null | grep -E '^(PK|KEK|db|SecureBoot)' || true
    echo
    (cd "$OUT" && sha256sum OVMF.fd OVMF_CODE.fd OVMF_VARS.fd OVMF_VARS_4M.ms.fd)
} > "$OUT/build.log"
cat "$OUT/build.log"
echo "Release firmware in $OUT (packaged flat beside the programs; see docs/RELEASING.md)"
