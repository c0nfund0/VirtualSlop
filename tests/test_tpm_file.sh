#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/tpm_file.c src/dev/tpm_file.h src/host/tpm_dpapi_win.c
# The TPM state file's two forms (-tpm-protect; src/dev/tpm_file.c): the
# header, the encryption round trip, a blob from another VM, changed and
# cut-short files refused, the conversion decisions, hostile files. POSIX
# with a stand-in for DPAPI (tests/stub_tpm_crypt.h), plain and under
# ASan+UBSan; then the Windows build with the real DPAPI
# (src/host/tpm_dpapi_win.c) under Wine, when MinGW and Wine are there.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
CF="-std=gnu11 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -Itests"
cc -O2 $CF -o build/test_tpm_file tests/test_tpm_file.c src/dev/tpm_file.c
build/test_tpm_file
if cc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined $CF -o build/test_tpm_file_asan \
      tests/test_tpm_file.c src/dev/tpm_file.c 2>/dev/null; then
    build/test_tpm_file_asan >/dev/null || { echo "FAIL: TPM state file test under ASan+UBSan"; exit 1; }
    A=", ASan+UBSan"
fi
MINGW=${MINGW:-x86_64-w64-mingw32-gcc}
if command -v $MINGW >/dev/null && command -v wine >/dev/null; then
    $MINGW -O2 $CF -DREAL_DPAPI -o build/test_tpm_file.exe tests/test_tpm_file.c src/dev/tpm_file.c src/host/tpm_dpapi_win.c
    WINEDEBUG=-all wine build/test_tpm_file.exe || { echo "FAIL: TPM state file test with DPAPI under Wine"; exit 1; }
    W="; real DPAPI (CryptProtectData) under Wine"
else
    W="; DPAPI under Wine skipped (no MinGW or no wine)"
fi
echo "PASS: TPM state file: plain and encrypted forms, refusals, conversions (stand-in DPAPI${A:-})${W}"
