#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Puts SDL2's development files where the Makefile looks for them when
# pkg-config does not know SDL2: build/third_party/sdl2/{include/SDL2,lib}.
# For machines with the SDL2 runtime library (libsdl2-2.0-0, which desktop
# systems have) but not libsdl2-dev, and no root to install it. Takes the
# headers from the distribution's libsdl2-dev package (Debian/Ubuntu,
# apt-get download, no root) and links against the installed runtime
# library. With libsdl2-dev installed (pkg-config --exists sdl2) none of
# this is needed. SDL2 is under the zlib licence.
set -e
cd "$(dirname "$0")/.."
D=build/third_party
MA=$(${CC:-cc} -print-multiarch 2>/dev/null)
RT=$(ls /usr/lib/${MA:-*}/libSDL2-2.0.so.0 2>/dev/null | head -n 1)
[ -n "$RT" ] || { echo "no SDL2 runtime library (libsdl2-2.0-0) installed"; exit 1; }
rm -rf $D/dl $D/sdl2
mkdir -p $D/dl $D/sdl2/include/SDL2 $D/sdl2/lib
( cd $D/dl && apt-get download libsdl2-dev )
dpkg -x $D/dl/libsdl2-dev*.deb $D/dl/root
cp $D/dl/root/usr/include/SDL2/*.h $D/sdl2/include/SDL2/
cp $D/dl/root/usr/include/${MA:-*}/SDL2/*.h $D/sdl2/include/SDL2/ 2>/dev/null || true
ln -sf "$RT" $D/sdl2/lib/libSDL2.so
rm -rf $D/dl
echo "SDL2 headers are in $D/sdl2 (linking against $RT)"
