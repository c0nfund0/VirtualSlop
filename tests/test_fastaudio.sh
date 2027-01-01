#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The HCS engine's guest sound, the portable part (src/core/fastaudio.c,
# wire format src/core/fastaudio_proto.h): tests/test_fastaudio.c with
# ASan and UBSan, and the module clean under -Wconversion -Wshadow. The
# fuzz target is tests/fuzz/fuzz_fastaudio.c; the threads and the sockets
# are tested under Wine by tests/test_sound_wine.sh.
# covers: src/core/fastaudio.c src/core/fastaudio.h src/core/fastaudio_proto.h
set -e
cd "$(dirname "$0")/.."
B=build/fastaudio-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_fastaudio tests/test_fastaudio.c src/core/fastaudio.c -lm
$B/test_fastaudio
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/core/fastaudio.c -o $B/fastaudio.o
