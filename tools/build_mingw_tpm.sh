#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Cross-compiles OpenSSL and libtpms for Windows with MinGW-w64, static, into
# build/third_party/mingw/ (include/, lib/), where the Makefile looks for them
# to give build/vslop.exe the TPM (-tpm). Needs x86_64-w64-mingw32-gcc, perl,
# autoconf, automake, libtool, and about 1 GB of disk while building (the
# sources are removed afterwards). Run from anywhere; takes several minutes.
set -e
OPENSSL=3.0.15
LIBTPMS=0.9.6
cd "$(dirname "$0")/.."
P=$(pwd)/build/third_party/mingw
W=$(pwd)/build/third_party/mingw-src
mkdir -p "$P" "$W"
J=$(nproc 2>/dev/null || echo 4)

if [ ! -e "$P/lib/libcrypto.a" ]; then
    mkdir -p "$W/openssl"
    curl -fsSL -o "$W/openssl.tar.gz" \
        "https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL/openssl-$OPENSSL.tar.gz"
    tar -xzf "$W/openssl.tar.gz" -C "$W/openssl" --strip-components=1
    ( cd "$W/openssl" &&
      ./Configure mingw64 no-shared no-tests no-module \
          --cross-compile-prefix=x86_64-w64-mingw32- --prefix="$P" --libdir=lib &&
      make -j"$J" build_libs &&
      make install_dev )
fi

if [ ! -e "$P/lib/libtpms.a" ]; then
    mkdir -p "$W/libtpms"
    curl -fsSL -o "$W/libtpms.tar.gz" "https://github.com/stefanberger/libtpms/archive/refs/tags/v$LIBTPMS.tar.gz"
    tar -xzf "$W/libtpms.tar.gz" -C "$W/libtpms" --strip-components=1
    # libtpms supports Linux, the BSDs, macOS and Cygwin, not MinGW. What it
    # misses: glibc's <endian.h>/<byteswap.h>, byte order from <netinet/in.h>,
    # dprintf/vdprintf/asprintf; and its OS checks, which treat Windows like
    # Cygwin once _WIN32 is added (the one change to its source). Its BN radix
    # is set by hand: 64-bit OpenSSL on Windows is SIXTY_FOUR_BIT (long is 32
    # bits), which libtpms' own check does not recognise.
    C="$W/compat"
    mkdir -p "$C/netinet" "$C/sys"
    cat >"$C/endian.h" <<'H'
#pragma once
#include <stdint.h>
#define __LITTLE_ENDIAN 1234
#define __BIG_ENDIAN 4321
#define __BYTE_ORDER __LITTLE_ENDIAN
#define htobe16(x) __builtin_bswap16(x)
#define be16toh(x) __builtin_bswap16(x)
#define htobe32(x) __builtin_bswap32(x)
#define be32toh(x) __builtin_bswap32(x)
#define htobe64(x) __builtin_bswap64(x)
#define be64toh(x) __builtin_bswap64(x)
#define htole16(x) ((uint16_t)(x))
#define le16toh(x) ((uint16_t)(x))
#define htole32(x) ((uint32_t)(x))
#define le32toh(x) ((uint32_t)(x))
#define htole64(x) ((uint64_t)(x))
#define le64toh(x) ((uint64_t)(x))
H
    cat >"$C/byteswap.h" <<'H'
#pragma once
#define bswap_16(x) __builtin_bswap16(x)
#define bswap_32(x) __builtin_bswap32(x)
#define bswap_64(x) __builtin_bswap64(x)
H
    cat >"$C/netinet/in.h" <<'H'
#pragma once
#include <stdint.h>
#define htons(x) __builtin_bswap16(x)
#define ntohs(x) __builtin_bswap16(x)
#define htonl(x) __builtin_bswap32(x)
#define ntohl(x) __builtin_bswap32(x)
H
    echo '/* libtpms includes it for its TCP simulator only */' >"$C/sys/socket.h"
    cat >"$C/mingw_compat.h" <<'H'
#pragma once
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <io.h>
static inline int vdprintf(int fd, const char *f, va_list a)
{
    char b[1024];
    int n = vsnprintf(b, sizeof b, f, a);
    if (n > 0) _write(fd, b, (unsigned)(n < (int)sizeof b ? n : (int)sizeof b - 1));
    return n;
}
static inline int dprintf(int fd, const char *f, ...)
{
    va_list a;
    va_start(a, f);
    int n = vdprintf(fd, f, a);
    va_end(a);
    return n;
}
static inline int compat_asprintf(char **out, const char *f, ...)
{
    va_list a;
    va_start(a, f);
    int n = vsnprintf(NULL, 0, f, a);
    va_end(a);
    *out = NULL;
    if (n < 0 || !(*out = (char *)malloc((size_t)n + 1))) return -1;
    va_start(a, f);
    vsnprintf(*out, (size_t)n + 1, f, a);
    va_end(a);
    return n;
}
#define asprintf compat_asprintf
H
    ( cd "$W/libtpms" &&
      sed -i 's/defined __linux__ || defined __CYGWIN__/& || defined _WIN32/' \
          src/tpm2/TpmProfile.h src/tpm2/CompilerDependencies.h &&
      NOCONFIGURE=1 ./autogen.sh &&
      PKG_CONFIG_PATH="$P/lib/pkgconfig" \
      CPPFLAGS="-I$P/include -I$C -include $C/mingw_compat.h -DRADIX_BITS=64 -D__USE_MINGW_ANSI_STDIO=1" \
      CFLAGS="-O2 -Wno-error" LDFLAGS="-L$P/lib" \
      ./configure --host=x86_64-w64-mingw32 --prefix="$P" --libdir="$P/lib" \
          --with-openssl --with-tpm2 --without-tpm1 --disable-shared --enable-static &&
      make -j"$J" &&
      make install )
fi
rm -rf "$W"
echo "OpenSSL $OPENSSL and libtpms $LIBTPMS for MinGW are in $P"
