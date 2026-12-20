#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_inet.* src/net/net_inet_proto.* src/net/net_seal.* tests/inet_aead_vectors.py src/net/net_user.* src/host/host_posix.c src/host/host_win.c
# Internal networks (-net internal=NAME: src/net/net_inet.c, the formats in
# net_inet_proto.c, the seal in net_seal.c) without a hypervisor:
# tests/test_net_inet.c - four cards of one process as members of real
# networks over real UDP sockets on 127.0.0.1, member files in a scratch
# XDG_RUNTIME_DIR; the AEAD against RFC 8439's vectors and, when Python's
# cryptography module is installed, 300 random vectors from it
# (tests/inet_aead_vectors.py). With ASan and UBSan when the compiler has them.
# Then, when MinGW-w64 and Wine are installed, the Windows side
# (src/host/host_win.c's folder and sockets) with tests/test_net_inet_win.c
# under Wine; INET_WINE=0 leaves it out, INET_WINE=1 fails without them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/net-inet-test
rm -rf $B; mkdir -p $B/run
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -Itests -o $B/test_net_inet tests/test_net_inet.c \
    $(srcs_except src/net/net_inet.c) $HOST_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
# ChaCha20-Poly1305 against Python's cryptography on random inputs, when it is installed
VEC=/dev/null
if python3 -I tests/inet_aead_vectors.py $B/aead.txt 300; then
    VEC=$B/aead.txt
else
    [ "$?" = 2 ] || exit 1
fi
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/test_net_inet "$PWD/$B/run" <"$VEC" >$B/log 2>&1 || { cat $B/log; echo "FAIL: internal networks"; exit 1; }
if [ "$VEC" != /dev/null ]; then
    grep -q '^crypto: 300 vectors ' $B/log || { echo "FAIL: missing generated vectors"; exit 1; }
fi
grep -q 'is not a member file; left alone' $B/log || { cat $B/log; echo "FAIL: the bad member file was not reported"; exit 1; }
echo "PASS: internal networks: $(tail -n 1 $B/log) ($(grep '^crypto:' $B/log))"
if [ "${INET_WINE:-}" != 0 ]; then
    if command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null && command -v winepath >/dev/null; then
        mkdir -p $B/win
        x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -Isrc -o $B/test_net_inet_win.exe tests/test_net_inet_win.c src/host/host_win.c \
            -lws2_32 -lbcrypt -ladvapi32
        WD=$(WINEDEBUG=-all winepath -w "$PWD/$B/win" 2>/dev/null)
        WINEDEBUG=-all timeout 120 wine $B/test_net_inet_win.exe "$WD" >$B/win.log 2>&1 || { cat $B/win.log; echo "FAIL: internal networks, Windows side (Wine)"; exit 1; }
        echo "PASS: internal networks, Windows side under Wine: $(tail -n 1 $B/win.log)"
    elif [ "${INET_WINE:-}" = 1 ]; then
        echo "FAIL: INET_WINE=1 but no MinGW-w64 or Wine"; exit 1
    else
        echo "SKIP: internal networks, Windows side (needs MinGW-w64 and Wine)"
    fi
fi
