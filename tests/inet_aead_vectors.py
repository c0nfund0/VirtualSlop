#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Random Poly1305 and ChaCha20-Poly1305 vectors from Python's cryptography
module, for tests/test_net_inet.c (INET_AEAD_VECTORS=FILE): one line each,
`kind key nonce aad pt ct tag` in hex, '-' for an empty field. Exit 2 when
the module is not installed (the test then runs on RFC 8439's vectors only).

    python3 tests/inet_aead_vectors.py FILE [COUNT]
"""
import os, sys
try:
    from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
    from cryptography.hazmat.primitives.poly1305 import Poly1305
except ImportError:
    sys.exit(2)

def h(b):
    return b.hex() if b else "-"

def main():
    path, count = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 200
    lines = []
    for i in range(count):
        key = os.urandom(32)
        n = (i * 37) % 1060 if i % 4 else int.from_bytes(os.urandom(2), "little") % 1060
        pt = os.urandom(n)
        if i % 3 == 0:
            lines.append("poly %s - - %s - %s" % (key.hex(), h(pt), Poly1305.generate_tag(key, pt).hex()))
        else:
            nonce, aad = os.urandom(12), os.urandom(i % 70)
            ct = ChaCha20Poly1305(key).encrypt(nonce, pt, aad if aad else None)
            lines.append("aead %s %s %s %s %s %s" % (key.hex(), nonce.hex(), h(aad), h(pt), h(ct[:-16]), ct[-16:].hex()))
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write("\n".join(lines) + "\n")

if __name__ == "__main__":
    main()
