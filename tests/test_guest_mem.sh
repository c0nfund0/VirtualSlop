#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Guest memory access goes through src/core/guest_mem.c and nowhere else.
#  1. tests/test_guest_mem.c checks the helpers themselves (with ASan and
#     UBSan when the compiler has them).
#  2. No other source file may use the `ram` pointer directly: no `ram + x`,
#     no `ram[x]`, no passing `ram` around. The platform layers' RAM setup
#     (allocation, mapping it into the hypervisor) is the only exception;
#     those lines carry the comment "guest-ram-setup". See SECURITY.md
#     (SEC-001/002: both escapes were hand-written checks next to `ram + a`).
set -e
cd "$(dirname "$0")/.."
B=build/guest-mem-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-function $SAN -Isrc -o $B/test_guest_mem tests/test_guest_mem.c src/core/guest_mem.c
ASAN_OPTIONS=detect_leaks=0 $B/test_guest_mem

python3 - <<'PY'
import re, sys, glob
bad = []
use = re.compile(r'(?<![\w.>])ram\b(?!_)')
for path in sorted(glob.glob('src/**/*.c', recursive=True) + glob.glob('src/**/*.h', recursive=True)):
    if path.endswith('guest_mem.h') or path.endswith('guest_mem.c'):
        continue
    text = open(path).read()
    # drop comments, keep line numbers
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text, flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    raw = open(path).read().split('\n')
    for i, line in enumerate(text.split('\n')):
        if use.search(line) and 'guest-ram-setup' not in raw[i]:
            bad.append(f'{path}:{i + 1}: {raw[i].strip()}')
if bad:
    print('FAIL: guest RAM used outside src/core/guest_mem.c (use gpa_ptr/gpa_read/gpa_write/gpa_fixed):')
    print('\n'.join('  ' + b for b in bad))
    sys.exit(1)
print('PASS: no direct use of guest RAM outside src/core/guest_mem.c and the marked RAM setup')
PY
