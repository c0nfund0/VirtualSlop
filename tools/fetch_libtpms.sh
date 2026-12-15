#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Puts libtpms (headers + static library) where the Makefile looks for it,
# build/third_party/libtpms/{include,lib}, from the distribution's packages
# (Debian/Ubuntu: libtpms-dev, libtpms0; no root needed). OpenSSL's
# development files (libssl-dev) must be installed separately.
# Elsewhere, build libtpms yourself and run make LIBTPMS_DIR=its/prefix.
set -e
cd "$(dirname "$0")/.."
D=build/third_party
mkdir -p $D/dl $D/libtpms/include $D/libtpms/lib
( cd $D/dl && apt-get download libtpms-dev libtpms0 )
for f in $D/dl/libtpms*.deb; do dpkg -x "$f" $D/dl/root; done
cp -r $D/dl/root/usr/include/libtpms $D/libtpms/include/
cp $D/dl/root/usr/lib/*/libtpms.a $D/libtpms/lib/
rm -rf $D/dl
echo "libtpms is in $D/libtpms"
