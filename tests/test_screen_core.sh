#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/guest-agent/win/screen_core.*
# The decisions of the guest's screen capture (the fast view): when to try
# a desktop duplication and when to trust it. tests/test_screen_core.c
# with ASan and UBSan, and the module clean under -Wconversion -Wshadow.
set -e
cd "$(dirname "$0")/.."
B=build/screen-core-test
W=tools/guest-agent/win
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -I$W -o $B/test_screen_core tests/test_screen_core.c $W/screen_core.c
$B/test_screen_core
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -I$W -c $W/screen_core.c -o $B/screen_core.o
