#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds libtpms (headers + static library) where the Makefile looks for it,
# build/third_party/libtpms/{include,lib}, from the upstream release pinned
# in tools/third_party.lock (version and commit; tools/fetch_pinned.sh
# refuses anything else; needs git). Links the distribution's OpenSSL: its development
# files (Debian/Ubuntu: libssl-dev) must be installed. Needs autoconf,
# automake, libtool, pkg-config; no root. To move to a new version, delete
# build/third_party/libtpms first.
#
# Not the distribution's package any more (2026-12-18): Ubuntu 22.04's
# libtpms0 0.9.3-0ubuntu1.22.04.2 has the CVE-2025-49133 fix but none of
# libtpms' 2026 advisories (state unmarshalling, CVE-2026-85769, ...), and
# the Windows build uses the same pinned version, so a -tpm state file means
# the same to both programs.
set -e
cd "$(dirname "$0")/.."
P=$(pwd)/build/third_party/libtpms
W=$(pwd)/build/third_party/libtpms-src
LOCK=$(pwd)/tools/third_party.lock
J=$(nproc 2>/dev/null || echo 4)

lock() { awk -v n="$1" -v f="$2" '$1 == n { print $f }' "$LOCK"; }
LIBTPMS=$(lock libtpms 2)
[ -n "$LIBTPMS" ] || { echo "no libtpms line in $LOCK" >&2; exit 1; }
[ -e /usr/include/openssl/evp.h ] || { echo "OpenSSL's headers are missing (libssl-dev)" >&2; exit 1; }

rm -rf "$W"
mkdir -p "$W/src"
rmdir "$W/src"
mv "$(tools/fetch_pinned.sh libtpms "$W")" "$W/src"
rm -rf "$P"
( cd "$W/src" &&
  NOCONFIGURE=1 ./autogen.sh &&
  CFLAGS="-O2 -fPIE" ./configure --prefix="$P" --libdir="$P/lib" \
      --with-openssl --with-tpm2 --without-tpm1 --disable-shared --enable-static &&
  make -j"$J" &&
  make install )
rm -rf "$W" "$P/lib/pkgconfig" "$P/lib/libtpms.la" "$P/share"
echo "libtpms $LIBTPMS" >"$P/VERSIONS"
echo "libtpms $LIBTPMS is in $P"
