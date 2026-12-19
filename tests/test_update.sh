#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: src/manager_update_core.h src/manager_update.h
# vslop-manager's update check (src/manager_update_core.h): the JSON reader,
# version order, the channels, the settings file; tests/test_update.c with
# ASan and UBSan. The Windows side (WinHTTP against a local fake server,
# Preferences > Updates, the update dialog) runs in tests/test_manager.sh's
# --selftest under Wine.
set -e
cd "$(dirname "$0")/.."
B=build/update-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -Wno-unused-function $SAN -Isrc -o $B/test_update tests/test_update.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
$RUN $B/test_update >$B/log 2>&1 || { cat $B/log; echo "FAIL: update check logic"; exit 1; }
echo "PASS: update check logic: $(tail -n 1 $B/log)"
