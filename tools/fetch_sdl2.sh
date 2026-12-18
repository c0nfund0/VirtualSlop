#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Puts SDL2's development files where the Makefile looks for them when
# pkg-config does not know SDL2: build/third_party/sdl2/{include/SDL2,lib}.
# For machines with the SDL2 runtime library (libsdl2-2.0-0, which desktop
# systems have) but not libsdl2-dev, and no root to install it. Takes the
# headers from Ubuntu's libsdl2-dev package and links against the installed
# runtime library (SDL2 keeps its ABI within 2.x, so older headers work with
# a newer runtime). With libsdl2-dev installed (pkg-config --exists sdl2)
# none of this is needed. SDL2 is under the zlib licence.
#
# Pinned (docs/CODING.md 8): one exact package version, its SHA-256 checked
# before anything in it is used. Fetched with apt-get download when the
# distribution's archive still has that version, else from Launchpad's
# librarian (which keeps every published version). To update: change VER
# and SHA256 (apt-cache show libsdl2-dev=VER | grep SHA256, the hash in the
# archive's signed index) in a pull request.
set -e
cd "$(dirname "$0")/.."
PKG=libsdl2-dev
VER=2.0.20+dfsg-2ubuntu1.22.04.2            # Ubuntu 22.04 (jammy-updates)
SHA256=7497d289cf29565f62c92e82ed9db06c4439afb0645fac31a4183b754c852831
DEB=${PKG}_${VER}_amd64.deb
URL="https://launchpad.net/ubuntu/+archive/primary/+files/$DEB"
D=build/third_party
MA=$(${CC:-cc} -print-multiarch 2>/dev/null)
RT=$(ls /usr/lib/${MA:-*}/libSDL2-2.0.so.0 2>/dev/null | head -n 1)
[ -n "$RT" ] || { echo "no SDL2 runtime library (libsdl2-2.0-0) installed"; exit 1; }
command -v dpkg >/dev/null || { echo "needs dpkg (to unpack the .deb)"; exit 1; }
rm -rf $D/dl $D/sdl2
mkdir -p $D/dl $D/sdl2/include/SDL2 $D/sdl2/lib
( cd $D/dl && apt-get download "$PKG=$VER" >/dev/null 2>&1 ) ||
    curl -fsSL -o "$D/dl/$DEB" "$URL" ||
    { echo "cannot download $DEB (neither apt-get nor $URL)"; rm -rf $D/dl; exit 1; }
F=$(ls $D/dl/*.deb)
GOT=$(sha256sum "$F" | cut -d' ' -f1)
if [ "$GOT" != "$SHA256" ]; then
    echo "$F: SHA-256 $GOT, expected $SHA256 - refused"
    rm -rf $D/dl
    exit 1
fi
dpkg -x "$F" $D/dl/root
cp $D/dl/root/usr/include/SDL2/*.h $D/sdl2/include/SDL2/
cp $D/dl/root/usr/include/${MA:-*}/SDL2/*.h $D/sdl2/include/SDL2/ 2>/dev/null || true
ln -sf "$RT" $D/sdl2/lib/libSDL2.so
rm -rf $D/dl
echo "SDL2 $VER headers are in $D/sdl2 (SHA-256 checked; linking against $RT)"
