#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The HCS engine's module signing service, on Linux without a VM:
#   - src/ctl/sign_svc.c's answers and the guest's hostile requests, with a
#     stand-in key (tests/test_sign_svc.c units, under ASan/UBSan);
#   - src/core/modsign.c's PKCS#7 equals `openssl cms -sign -noattr
#     -nocerts` byte for byte, and OpenSSL verifies it;
#   - the guest's tools/guest-tools/linux/gpup/vslop-sign-file against the
#     service on 127.0.0.1 (VSLOP_SIGN_TCP; the host's key stood in for by
#     openssl pkeyutl): a module signed as the kernel's scripts/sign-file
#     signs it (compared with it when /usr/src/linux-headers-* has one),
#     signed again in place (the old signature replaced), the certificate
#     fetched, no host = exit code 2.
# Needs cc, openssl and python3 (else skipped).
# covers: src/ctl/sign_svc.* src/core/modsign.* tools/guest-tools/linux/gpup/vslop-sign-file
set -e
cd "$(dirname "$0")/.."
B=build/sign-svc
rm -rf $B; mkdir -p $B
command -v openssl >/dev/null && command -v python3 >/dev/null || { echo "SKIP: signing service (no openssl or python3)"; exit 0; }
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
for f in src/ctl/sign_svc.c src/core/modsign.c; do   # the new code: the strict warnings
    cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c $f -o $B/w.o
done
cc -std=gnu11 -O1 -g -Wall -Wextra -Wshadow -Werror $SAN -Isrc -o $B/t tests/test_sign_svc.c \
    src/ctl/sign_svc.c src/core/modsign.c src/ctl/agent_proto.c
openssl req -new -x509 -nodes -newkey rsa:2048 -keyout $B/k.pem -outform DER -out $B/c.der \
    -subj "/CN=VirtualSlop MOK test" -days 2 2>/dev/null
openssl x509 -inform DER -in $B/c.der -out $B/c.pem
$B/t units $B/c.der >$B/units.log 2>&1 || { cat $B/units.log; echo "FAIL: signing service units"; exit 1; }
msg=$(tail -n 1 $B/units.log | sed 's/^PASS: //')

head -c 200000 /dev/urandom >$B/m.ko
openssl dgst -sha256 -binary $B/m.ko >$B/d.bin
openssl pkeyutl -sign -inkey $B/k.pem -pkeyopt digest:sha256 -in $B/d.bin -out $B/s.bin
$B/t pkcs7 $B/c.der $B/s.bin >$B/p7.der || { echo "FAIL: modsign_pkcs7"; exit 1; }
openssl cms -sign -noattr -nocerts -binary -md sha256 -signer $B/c.pem -inkey $B/k.pem -in $B/m.ko -outform DER -out $B/ref.der
cmp -s $B/p7.der $B/ref.der || { echo "FAIL: the PKCS#7 differs from openssl cms -noattr -nocerts"; exit 1; }
openssl cms -verify -binary -inform DER -in $B/p7.der -content $B/m.ko -certfile $B/c.pem -noverify -out /dev/null 2>/dev/null ||
    { echo "FAIL: OpenSSL does not verify the PKCS#7"; exit 1; }
msg="$msg; PKCS#7 = openssl cms -noattr -nocerts, verified"

. tests/free_port.sh
P=$(free_port)
$B/t serve "$P" $B/c.der $B/k.pem 3 >$B/srv.log 2>&1 &
SRV=$!
trap 'kill $SRV 2>/dev/null || true' EXIT
for _ in $(seq 50); do grep -q ready $B/srv.log 2>/dev/null && break; sleep 0.1; done
SF=tools/guest-tools/linux/gpup/vslop-sign-file
cp $B/m.ko $B/a.ko
VSLOP_SIGN_TCP=$P python3 -I $SF sha512 /nonexistent.key $B/c.der $B/a.ko >$B/sf.log 2>&1 || { cat $B/sf.log; echo "FAIL: vslop-sign-file"; exit 1; }
python3 -I - $B/a.ko $B/m.ko $B/c.pem <<'PY' || { echo "FAIL: the signed module's trailer"; exit 1; }
import struct, subprocess, sys
a, m = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read()
marker = b"~Module signature appended~\n"
assert a.startswith(m) and a.endswith(marker)
info = a[-len(marker) - 12:-len(marker)]
algo, hash_, id_type, signer_len, key_id_len, sig_len = struct.unpack(">BBBBB3xI", info)
assert (algo, hash_, id_type, signer_len, key_id_len) == (0, 0, 2, 0, 0)
p7 = a[len(m):len(a) - len(marker) - 12]
assert len(p7) == sig_len
open(sys.argv[1] + ".p7", "wb").write(p7)
PY
cmp -s $B/a.ko.p7 $B/ref.der || { echo "FAIL: the module's PKCS#7 is not the reference"; exit 1; }
cp $B/a.ko $B/b.ko
VSLOP_SIGN_TCP=$P python3 -I $SF sha256 x $B/c.der $B/b.ko $B/b2.ko >$B/sf2.log 2>&1 || { cat $B/sf2.log; echo "FAIL: re-signing"; exit 1; }
cmp -s $B/a.ko $B/b2.ko || { echo "FAIL: signing a signed module again does not replace its signature"; exit 1; }
VSLOP_SIGN_TCP=$P python3 -I $SF --cert $B/got.der >$B/sf3.log 2>&1 && cmp -s $B/got.der $B/c.der ||
    { cat $B/sf3.log; echo "FAIL: the certificate fetched"; exit 1; }
msg="$msg; vslop-sign-file: trailer as sign-file's, the PKCS#7 the reference, signed again in place, the certificate fetched"
KSF=$(ls /usr/src/linux-headers-*/scripts/sign-file 2>/dev/null | tail -1 || true)
if [ -n "$KSF" ] && [ -x "$KSF" ]; then
    cp $B/m.ko $B/k.ko
    "$KSF" sha256 $B/k.pem $B/c.der $B/k.ko 2>/dev/null && cmp -s $B/k.ko $B/a.ko ||
        { echo "FAIL: the kernel's sign-file makes another module ($KSF)"; exit 1; }
    msg="$msg; equal to the kernel's sign-file"
fi
kill $SRV 2>/dev/null || true; wait $SRV 2>/dev/null || true
trap - EXIT
if VSLOP_SIGN_TCP=$P python3 -I $SF --cert $B/none.der >$B/sf4.log 2>&1; then echo "FAIL: no host, yet success"; exit 1; fi
VSLOP_SIGN_TCP=$P python3 -I $SF --cert $B/none.der >/dev/null 2>&1 || r=$?
[ "${r:-0}" = 2 ] && [ ! -e $B/none.der ] || { echo "FAIL: no host: exit code ${r:-0}, not 2"; exit 1; }
msg="$msg; no host: exit code 2"
echo "PASS: $msg"
