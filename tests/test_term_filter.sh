#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# src/core/term_filter.c (SEC-010: guest console output to the host terminal):
# tests/test_term_filter.c with ASan and UBSan. No hypervisor.
set -e
cd "$(dirname "$0")/.."
B=build/term-filter-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_term_filter tests/test_term_filter.c src/core/term_filter.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
$RUN $B/test_term_filter >$B/log 2>&1 || { cat $B/log; echo "FAIL: terminal filter"; exit 1; }
echo "PASS: terminal filter: $(tail -n 1 $B/log)"
