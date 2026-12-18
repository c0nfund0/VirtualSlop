#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# -bios-vars persistence (src/dev/dev_fw.c, docs/ROADMAP.md Stage 4b, Secure
# Boot): tests/test_fw_vars.c drives fw_load()/fw_vars_save() with real
# file I/O (not tests/control_stub.h's stubs, which always fail/no-op) in a
# temp directory. No hypervisor needed. With ASan and UBSan when available.
set -e
cd "$(dirname "$0")/.."
B=build/fw-vars-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_fw_vars tests/test_fw_vars.c src/dev/dev_fw.c src/dev/dev_pflash.c src/core/snap_fmt.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_fw_vars >$B/log 2>&1 || { cat $B/log; echo "FAIL: -bios-vars unit test"; exit 1; }
echo "PASS: -bios-vars persistence: $(tail -n 1 $B/log)"
