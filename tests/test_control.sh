#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The control port (src/ctl/control.c) and COM1 over TCP (src/ctl/serial_tcp.c)
# without a hypervisor: tests/test_control.c drives the protocol on the real
# machine model with a stub platform (tests/control_stub.h) - every command,
# authentication, malformed and oversized input, option parsing, and the
# UART's back-pressure. With ASan and UBSan when the compiler has them. The
# "screen" reply's PNG is then decoded with Python's zlib, CRCs checked.
set -e
cd "$(dirname "$0")/.."
B=build/control-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
. tests/srcs.sh
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_control tests/test_control.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
# setarch -R: some ASan builds crash at start with address randomisation on
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_control $B/screen.png >$B/log 2>&1 || { cat $B/log; echo "FAIL: control port unit test"; exit 1; }
python3 - $B/screen.png <<'PY'
import struct, sys, zlib
d = open(sys.argv[1], 'rb').read()
assert d[:8] == b'\x89PNG\r\n\x1a\n', 'PNG signature'
i, idat, ihdr = 8, b'', None
while i < len(d):
    n, = struct.unpack('>I', d[i:i + 4]); t = d[i + 4:i + 8]; body = d[i + 8:i + 8 + n]
    crc, = struct.unpack('>I', d[i + 8 + n:i + 12 + n])
    assert zlib.crc32(t + body) & 0xffffffff == crc, 'CRC of %r' % t
    if t == b'IHDR': ihdr = struct.unpack('>IIBBBBB', body)
    if t == b'IDAT': idat += body
    i += 12 + n
assert ihdr == (64, 48, 8, 2, 0, 0, 0), ihdr
raw = zlib.decompress(idat)
assert len(raw) == 48 * (1 + 64 * 3) and raw[1:4] == bytes([0x10, 0x20, 0x30]), 'pixels'
PY
echo "PASS: control port and serial over TCP: $(tail -n 1 $B/log); screen PNG decodes"
