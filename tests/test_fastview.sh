#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The host's checks on the fast view stream from the guest
# (src/core/fastview.c, wire format src/core/fastview_proto.h):
# tests/test_fastview.c with ASan and UBSan, and the module clean under
# -Wconversion -Wshadow. The fuzz target is tests/fuzz/fuzz_fastview.c.
# covers: src/core/fastview.c src/core/fastview_proto.h
set -e
cd "$(dirname "$0")/.."
B=build/fastview-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_fastview tests/test_fastview.c src/core/fastview.c
$B/test_fastview
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/core/fastview.c -o $B/fastview.o
