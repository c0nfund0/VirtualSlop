#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build OVMF (UEFI firmware for vslop's -bios) from a pinned EDK2 release,
# with Secure Boot and TPM 2.0 and without SMM (vslop and WHP have none):
#
#   tools/build_ovmf.sh            -> build/ovmf/OVMF_CODE.fd, OVMF_VARS.fd, OVMF.fd
#
# NOT NEEDED for Secure Boot on vslop today: Ubuntu's own non-SMM
# OVMF_CODE_4M.fd with a copy of OVMF_VARS_4M.ms.fd (Microsoft keys
# enrolled) boots with Secure Boot on since -bios-vars became a flash chip
# (tests/test_uefi_flash.sh, README "UEFI variables and Secure Boot"). This
# script is for a known, reproducible firmware - e.g. on Windows hosts,
# where no distribution package is at hand, or to pick up a newer EDK2.
#
# Never run by an agent so far (its first try was stopped by the session's
# permission rules); the owner runs it, on a Linux machine:
#   - about 1.5 GB in build/ovmf/src while building (deleted with KEEP=0)
#   - network: git clones github.com/tianocore/edk2 and its submodules
#     (OpenSSL, Brotli, MbedTLS, ...); nothing else is downloaded
#   - packages (Ubuntu/Debian names): build-essential uuid-dev nasm iasl
#     python3 python-is-python3 git
#
# Options (environment): EDK2_TAG (default below), JOBS, KEEP=0 to remove
# the sources afterwards, TARGET=RELEASE|DEBUG.
#
# The result has no keys enrolled (Secure Boot off) in OVMF_VARS.fd. For
# Microsoft's keys, either use a distribution's OVMF_VARS_4M.ms.fd (the
# 4 MB layout is the same: 540672-byte store), or enroll them yourself in
# the firmware's setup (Device Manager > Secure Boot Configuration) with
# -bios-vars, which now keeps what you enroll.
set -eu
cd "$(dirname "$0")/.."
EDK2_TAG=${EDK2_TAG:-edk2-stable202411}
TARGET=${TARGET:-RELEASE}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
KEEP=${KEEP:-1}
OUT=build/ovmf
SRC=$OUT/src

for t in gcc make nasm iasl python3 git; do
    command -v $t >/dev/null || { echo "build_ovmf.sh: $t missing (see the comment at the top)" >&2; exit 1; }
done
[ -f /usr/include/uuid/uuid.h ] || { echo "build_ovmf.sh: uuid-dev missing" >&2; exit 1; }

mkdir -p $OUT
if [ ! -d $SRC/.git ]; then
    git clone --depth 1 --branch "$EDK2_TAG" https://github.com/tianocore/edk2.git $SRC
    git -C $SRC submodule update --init --depth 1 --recommend-shallow
fi
[ "$(git -C $SRC describe --tags --exact-match 2>/dev/null || true)" = "$EDK2_TAG" ] ||
    echo "build_ovmf.sh: note: $SRC is not at $EDK2_TAG; delete it to start over" >&2

# EDK2's own build environment; edksetup.sh needs to be sourced from its folder
(
    cd $SRC
    make -C BaseTools -j"$JOBS"
    . ./edksetup.sh
    build -a X64 -t GCC5 -b "$TARGET" -n "$JOBS" -p OvmfPkg/OvmfPkgX64.dsc \
        -D SECURE_BOOT_ENABLE=TRUE -D SMM_REQUIRE=FALSE -D TPM2_ENABLE=TRUE \
        -D FD_SIZE_4MB -D NETWORK_HTTP_BOOT_ENABLE=FALSE
)
FV=$SRC/Build/OvmfX64/${TARGET}_GCC5/FV
for f in OVMF.fd OVMF_CODE.fd OVMF_VARS.fd; do cp "$FV/$f" $OUT/$f; done
{
    echo "EDK2 $EDK2_TAG ($(git -C $SRC rev-parse HEAD)), $TARGET, GCC5"
    echo "SECURE_BOOT_ENABLE=TRUE SMM_REQUIRE=FALSE TPM2_ENABLE=TRUE FD_SIZE_4MB"
    (cd $OUT && sha256sum OVMF.fd OVMF_CODE.fd OVMF_VARS.fd)
} >$OUT/BUILD-INFO.txt
[ "$KEEP" = 0 ] && rm -rf $SRC
cat $OUT/BUILD-INFO.txt
echo "Use:  build/vslop -bios $OUT/OVMF_CODE.fd -bios-vars MY.vars   (cp $OUT/OVMF_VARS.fd MY.vars first)"
