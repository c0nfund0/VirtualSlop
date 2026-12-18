#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# TPM 2.0 (src/dev/dev_tpm.c + libtpms): tests/test_tpm.c drives the CRB device
# like a guest driver; then a second process starts from the saved state
# file and finds the NV index the first one wrote. No hypervisor needed.
# TPM_WINE=1: also the Windows build of the test (MinGW libtpms from
# tools/build_mingw_tpm.sh) under Wine. Off by default: a new Wine prefix
# takes about 1 GB.
set -e
cd "$(dirname "$0")/.."
make -s tpm-check 2>/dev/null || { echo "SKIP: TPM test (built without libtpms: see tools/fetch_libtpms.sh)"; exit 0; }
make -s build/test_tpm
S=build/tpm-test-state
rm -f $S $S.new
build/test_tpm first $S
[ -s $S ] || { echo "FAIL: no TPM state file written"; exit 1; }
build/test_tpm again $S
N=$(wc -c <$S)
rm -f $S
TPM_SYNC=1 build/test_tpm first $S >/dev/null   # no worker thread: in the START write, as before
TPM_SYNC=1 build/test_tpm again $S >/dev/null
rm -f $S
if [ "$TPM_WINE" = 1 ]; then
    command -v wine >/dev/null || { echo "FAIL: TPM_WINE=1 but no wine"; exit 1; }
    make -s build/test_tpm.exe
    WINEDEBUG=-all wine build/test_tpm.exe first $S
    WINEDEBUG=-all wine build/test_tpm.exe again $S
    rm -f $S
    W=", and the Windows build under Wine"
fi
echo "PASS: TPM 2.0: commands through the CRB registers (worker thread and inline), ACPI tables, state kept in a file ($N bytes)${W:-}"
