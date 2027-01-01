#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers-all: src/*
# Guest memory access goes through src/core/guest_mem.c and nowhere else.
#  1. tests/test_guest_mem.c checks the helpers themselves (with ASan and
#     UBSan when the compiler has them).
#  2. No other source file may use the `ram` pointer directly: no `ram + x`,
#     no `ram[x]`, no passing `ram` around. The platform layers' RAM setup
#     (allocation, mapping it into the hypervisor) is the only exception;
#     those lines carry the comment "guest-ram-setup". See SECURITY.md
#     (SEC-001/002: both escapes were hand-written checks next to `ram + a`).
#  3./4. Virtqueue ring fields: single 16/32-bit accesses (below).
set -e
cd "$(dirname "$0")/.."
B=build/guest-mem-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-function $SAN -Isrc -pthread -o $B/test_guest_mem tests/test_guest_mem.c src/core/guest_mem.c
ASAN_OPTIONS=detect_leaks=0 $B/test_guest_mem

python3 - <<'PY'
import re, sys, glob
bad = []
use = re.compile(r'(?<![\w.>])ram\b(?!_)')
for path in sorted(glob.glob('src/**/*.c', recursive=True) + glob.glob('src/**/*.h', recursive=True)):
    if path.endswith('guest_mem.h') or path.endswith('guest_mem.c'):
        continue
    if path.startswith('src/manager_gtk'):   # the Linux manager has no guest memory: its `ram` is a dialog's field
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

# 3. Virtqueue ring indexes and event words change under vslop's feet (the
#    driver runs on another CPU): src/dev/dev_virtio.c reads and writes every
#    2-byte ring field with gpa_ld16()/gpa_st16(), never a gpa_read() or
#    gpa_write() copy, which may move the bytes one at a time (msvcrt's
#    memcpy in the Windows build: a torn index broke virtio-net on WHP).
python3 - <<'PY'
import re, sys
bad = []
for path in ('src/dev/dev_virtio.c', 'src/dev/dev_virtio.h'):
    text = open(path).read()
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text, flags=re.S)
    bad += [f'{path}:{i + 1}: {l.strip()}' for i, l in enumerate(text.split('\n'))
            if re.search(r'gpa_(read|write)\([^;]*,\s*2\s*\)', l)]
if bad:
    print('FAIL: 2-byte ring fields copied with gpa_read/gpa_write (use gpa_ld16/gpa_st16):')
    print('\n'.join('  ' + b for b in bad))
    sys.exit(1)
print('PASS: virtqueue ring indexes read and written with single 16-bit accesses')
PY

# 4. ...and those accessors really are single moves once compiled (host cc,
#    and the Windows build's MinGW-w64 when installed): a 16-bit load/store
#    in gpa_ld16/gpa_st16, a 32-bit one in gm_ld32/gm_st32, no memcpy call.
ring_check() {   # $1 compiler, $2 objdump
    $1 -O2 -std=gnu11 -Isrc -c -o $B/ring_access.o tests/test_ring_access.c || return 1
    $2 -d --no-show-raw-insn $B/ring_access.o > $B/ring_access.dis || return 1
    python3 - $B/ring_access.dis "$1" <<'PY'
import re, sys
dis, cc = open(sys.argv[1]).read(), sys.argv[2]
funcs = dict(re.findall(r'<(probe_\w+)>:\n(.*?)(?=\n\n|\Z)', dis, re.S))
A = r'(?:0x[0-9a-f]+)?\(%'   # a memory operand, any displacement
want = {'probe_ld16': r'movzwl\s+' + A, 'probe_st16': r'mov\w*\s+%(?:[a-d]x|[sd]i|r\d+w),' + A,
        'probe_ld32': r'mov\s+' + A + r'\w+\),%(?:e\w+|r\d+d)', 'probe_st32': r'mov\s+%(?:e\w+|r\d+d),' + A}
bad = []
for f, pat in want.items():
    body = funcs.get(f)
    if body is None: bad.append(f + ': not found'); continue
    if re.search(r'call.*memcpy', body): bad.append(f + ': calls memcpy')
    if not re.search(pat, body): bad.append(f + ': no single move matching ' + pat)
if bad:
    print('FAIL (%s): ring field accessors:' % cc); print('\n'.join('  ' + b for b in bad)); sys.exit(1)
print('PASS (%s): ring field accessors are single 16/32-bit moves, no memcpy' % cc)
PY
}
ring_check cc objdump
if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then ring_check x86_64-w64-mingw32-gcc x86_64-w64-mingw32-objdump; fi
