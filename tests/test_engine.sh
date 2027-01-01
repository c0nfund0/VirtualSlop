#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The engines' capability table (src/core/engine.c) and the VM window's
# command -> capability map (src/ui_vmwin.h): tests/test_engine.c with
# ASan and UBSan, and engine.c clean under -Wconversion -Wshadow.
# covers: src/core/engine.c src/ui_vmwin.h
set -e
cd "$(dirname "$0")/.."
B=build/engine-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_engine tests/test_engine.c src/core/engine.c src/core/vslop_config.c
$B/test_engine
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/core/engine.c -o $B/engine.o
