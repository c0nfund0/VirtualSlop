#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# modsign-check.sh - checks modsign.h's module signature on Linux against
# OpenSSL and the kernel's scripts/sign-file (docs/GPUP_PLAN.md 6.10):
# the PKCS#7 must equal `openssl cms -sign -noattr -nocerts`, and a module
# signed by vslop-hv.py sign-file (through a stand-in host on 127.0.0.1)
# must equal sign-file's output. Needs gcc, openssl, python3; sign-file
# from /usr/src/linux-headers-* when present. Writes only to a temp dir.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
trap 'kill $SRV 2>/dev/null || true; rm -rf "$T"' EXIT
SRV=
cd "$T"
gcc -O2 -Wall -Wextra -o check "$HERE/modsign_check.c"
openssl req -new -x509 -nodes -newkey rsa:2048 -keyout k.pem -outform DER -out c.der \
    -subj "/CN=modsign check" -days 2 2>/dev/null
openssl x509 -inform DER -in c.der -out c.pem
head -c 100000 /dev/urandom > m.ko
openssl dgst -sha256 -binary m.ko > d.bin
openssl pkeyutl -sign -inkey k.pem -pkeyopt digest:sha256 -in d.bin -out s.bin
./check c.der s.bin > p7.der
openssl cms -sign -noattr -nocerts -binary -md sha256 -signer c.pem -inkey k.pem \
    -in m.ko -outform DER -out ref.der
cmp p7.der ref.der && echo "PKCS#7 equals openssl cms -noattr -nocerts"
openssl cms -verify -binary -inform DER -in p7.der -content m.ko -certfile c.pem \
    -noverify -out /dev/null 2>/dev/null && echo "openssl verifies it"
SF=$(ls /usr/src/linux-headers-*/scripts/sign-file 2>/dev/null | tail -1)
[ -n "$SF" ] || { echo "no kernel sign-file here: module check skipped"; exit 0; }
PORT=$((40000 + $$ % 20000))
cat > host.py <<'EOS'
import socket, struct, subprocess, sys
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1])))
s.listen(1)
for _ in range(2):
    c, _a = s.accept()
    h = c.recv(16, socket.MSG_WAITALL)
    t, nl, dl = struct.unpack("<III", h[4:])
    c.recv(nl, socket.MSG_WAITALL)
    open("rq.bin", "wb").write(c.recv(dl, socket.MSG_WAITALL))
    subprocess.run(["openssl", "pkeyutl", "-sign", "-inkey", "k.pem", "-pkeyopt",
                    "digest:sha256", "-in", "rq.bin", "-out", "rs.bin"], check=True)
    p7 = subprocess.run(["./check", "c.der", "rs.bin"], capture_output=True, check=True).stdout
    c.sendall(b"VSR1" + struct.pack("<III", 1, 5, len(p7)) + b"pkcs7" + p7)
    c.close()
EOS
python3 -I host.py "$PORT" & SRV=$!
sleep 0.5
cp m.ko a.ko; cp m.ko b.ko
VSLOP_HV_TCP=$PORT python3 -I "$HERE/linux/vslop-hv.py" sign-file sha512 unused c.der a.ko
"$SF" sha256 k.pem c.der b.ko
cmp a.ko b.ko && echo "vslop-hv.py sign-file equals $SF"
VSLOP_HV_TCP=$PORT python3 -I "$HERE/linux/vslop-hv.py" sign-file sha256 unused c.der a.ko a2.ko
cmp a2.ko b.ko && echo "signing a signed module replaces its signature"
