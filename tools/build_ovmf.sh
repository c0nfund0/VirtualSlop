#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build OVMF (UEFI firmware for vslop's -bios) from a pinned EDK2 release,
# with Secure Boot and TPM 2.0 and without SMM (vslop and WHP have none):
#
#   tools/build_ovmf.sh            -> build/ovmf/OVMF_CODE.fd, OVMF_VARS.fd, OVMF.fd
#
# NOT NEEDED for Secure Boot on vslop today: Ubuntu's own non-SMM
# OVMF_CODE_4M.fd with a copy of OVMF_VARS_4M.ms.fd (Microsoft keys
# enrolled) boots with Secure Boot on since -bios-vars became a flash chip
# (tests/test_uefi_flash.sh, docs/USAGE.md "UEFI variables and Secure Boot"). This
# script is for a known, reproducible firmware - e.g. on Windows hosts,
# where no distribution package is at hand, or to pick up a newer EDK2.
#
# First run 2026-12-19 (Ubuntu 22.04, gcc 11): about a minute to build
# after the clone; tests/test_uefi_flash.sh with OVMF_CODE=/OVMF_VARS= and
# OVMF_NO_SHELL=1 boots shim -> GRUB -> Ubuntu's signed kernel with Secure
# Boot on through the result on KVM. Run it on a Linux machine:
#   - about 1.5 GB in build/ovmf/src while building (deleted with KEEP=0)
#   - network: git clones github.com/tianocore/edk2 and its submodules
#     (OpenSSL, Brotli, MbedTLS, ...); nothing else is downloaded
#   - packages (Ubuntu/Debian names): build-essential uuid-dev nasm
#     acpica-tools (iasl) python3 git. Without root, nasm and iasl can be
#     unpacked from `apt-get download nasm acpica-tools` (dpkg-deb -x) and
#     put on PATH. EDK2 runs PYTHON_COMMAND (python3 unless set).
#
# EDK2 leaves the UEFI shell out of Secure Boot builds (an unsigned way
# around the checks), so this firmware has none: with no bootable disk it
# stops in its setup menu.
#
# Options (environment): EDK2_TAG and EDK2_COMMIT (default below; another
# tag needs its commit too), JOBS, KEEP=0 to remove the sources afterwards,
# TARGET=RELEASE|DEBUG.
#
# The release is pinned by its commit, not only its tag (a tag can be moved;
# SECURITY.md AUD-20): the clone must be at EDK2_COMMIT or the script stops.
# The submodules are pinned by EDK2's own tree at that commit. To move to a
# newer release: git ls-remote https://github.com/tianocore/edk2.git
# 'refs/tags/edk2-stable*' gives each tag's commit (for an annotated tag,
# the line ending in ^{}).
#
# The result has no keys enrolled (Secure Boot off) in OVMF_VARS.fd. For
# Microsoft's keys, either use a distribution's OVMF_VARS_4M.ms.fd (the
# 4 MB layout is the same: 540672-byte store), or enroll them yourself in
# the firmware's setup (Device Manager > Secure Boot Configuration) with
# -bios-vars, which now keeps what you enroll.
set -eu
cd "$(dirname "$0")/.."
if [ -n "${EDK2_TAG:-}" ] && [ -z "${EDK2_COMMIT:-}" ]; then
    echo "build_ovmf.sh: EDK2_TAG=$EDK2_TAG needs EDK2_COMMIT (the commit it points at; see the comment at the top)" >&2
    exit 1
fi
EDK2_TAG=${EDK2_TAG:-edk2-stable202411}
# the commit edk2-stable202411 points at (git ls-remote, 2026-12-19)
EDK2_COMMIT=${EDK2_COMMIT:-0f3867fa6ef0553e26c42f7d71ff6bdb98429742}
TARGET=${TARGET:-RELEASE}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
KEEP=${KEEP:-1}
OUT=build/ovmf
SRC=$OUT/src

for t in gcc make nasm iasl python3 git; do
    command -v $t >/dev/null || { echo "build_ovmf.sh: $t missing (see the comment at the top)" >&2; exit 1; }
done
export PYTHON_COMMAND=${PYTHON_COMMAND:-python3}
[ -f /usr/include/uuid/uuid.h ] || { echo "build_ovmf.sh: uuid-dev missing" >&2; exit 1; }

mkdir -p $OUT
if [ ! -d $SRC/.git ]; then
    git clone --depth 1 --branch "$EDK2_TAG" https://github.com/tianocore/edk2.git $SRC
    if [ "$(git -C $SRC rev-parse HEAD)" != "$EDK2_COMMIT" ]; then
        echo "build_ovmf.sh: $EDK2_TAG is at $(git -C $SRC rev-parse HEAD), not the pinned $EDK2_COMMIT: refusing to build (delete $SRC to start over)" >&2
        exit 1
    fi
    git -C $SRC submodule update --init --depth 1 --recommend-shallow
fi
[ "$(git -C $SRC rev-parse HEAD 2>/dev/null || true)" = "$EDK2_COMMIT" ] || {
    echo "build_ovmf.sh: $SRC is not at $EDK2_TAG ($EDK2_COMMIT); delete it to start over" >&2
    exit 1
}

# our logo instead of TianoCore's: the firmware shows it, and the guest's
# boot splash takes it from the BGRT table (Ubuntu, Windows)
python3 -I tools/make_icon.py --boot-logo "$SRC/MdeModulePkg/Logo/Logo.bmp"

# EDK2's own build environment; edksetup.sh needs to be sourced from its folder
(
    cd $SRC
    make -C BaseTools -j"$JOBS"
    # edksetup.sh reads variables that may be unset (WORKSPACE, ...)
    set +u
    . ./edksetup.sh
    set -u
    build -a X64 -t GCC5 -b "$TARGET" -n "$JOBS" -p OvmfPkg/OvmfPkgX64.dsc \
        -D SECURE_BOOT_ENABLE=TRUE -D SMM_REQUIRE=FALSE -D TPM2_ENABLE=TRUE \
        -D FD_SIZE_4MB -D NETWORK_HTTP_BOOT_ENABLE=FALSE
)
FV=$SRC/Build/OvmfX64/${TARGET}_GCC5/FV
for f in OVMF.fd OVMF_CODE.fd OVMF_VARS.fd; do cp "$FV/$f" $OUT/$f; done
{
    echo "EDK2 $EDK2_TAG ($(git -C $SRC rev-parse HEAD)), $TARGET, GCC5"
    echo "SECURE_BOOT_ENABLE=TRUE SMM_REQUIRE=FALSE TPM2_ENABLE=TRUE FD_SIZE_4MB"
    echo "Changed from EDK2: the logo (tools/make_icon.py --boot-logo)"
    (cd $OUT && sha256sum OVMF.fd OVMF_CODE.fd OVMF_VARS.fd)
} >$OUT/BUILD-INFO.txt
[ "$KEEP" = 0 ] && rm -rf $SRC
cat $OUT/BUILD-INFO.txt
echo "Use:  build/vslop -bios $OUT/OVMF_CODE.fd -bios-vars MY.vars -bios-vars-from $OUT/OVMF_VARS.fd"
