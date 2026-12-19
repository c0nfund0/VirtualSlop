#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-compiles OpenSSL and libtpms for Windows with MinGW-w64, static, into
# build/third_party/mingw/ (include/, lib/), where the Makefile looks for them
# to give build/vslop.exe the TPM (-tpm). Needs x86_64-w64-mingw32-gcc, perl,
# autoconf, automake, libtool, and about 1 GB of disk while building (the
# sources are removed afterwards). Run from anywhere; takes several minutes.
# Versions, URLs and SHA-256 hashes are pinned in tools/third_party.lock; a
# download whose hash differs is refused. To move to a new version, delete
# build/third_party/mingw first.
set -e
cd "$(dirname "$0")/.."
P=$(pwd)/build/third_party/mingw
W=$(pwd)/build/third_party/mingw-src
LOCK=$(pwd)/tools/third_party.lock
mkdir -p "$P" "$W"
J=$(nproc 2>/dev/null || echo 4)

# lock NAME FIELD: version (2), sha256 (3) or url (4) from the lock file
lock() { awk -v n="$1" -v f="$2" '$1 == n { print $f }' "$LOCK"; }
# fetch NAME FILE: download NAME's pinned URL to FILE and check its hash
fetch() {
    curl -fsSL --retry 4 --retry-all-errors --connect-timeout 30 -o "$2" "$(lock "$1" 4)"
    echo "$(lock "$1" 3)  $2" | sha256sum -c - >/dev/null ||
        { echo "$1: SHA-256 of the download does not match $LOCK; refused" >&2; rm -f "$2"; exit 1; }
}
OPENSSL=$(lock openssl 2)
LIBTPMS=$(lock libtpms 2)
TRE=$(lock tre 2)
[ -n "$OPENSSL" ] && [ -n "$LIBTPMS" ] && [ -n "$TRE" ] ||
    { echo "no openssl/libtpms/tre lines in $LOCK" >&2; exit 1; }

if [ ! -e "$P/lib/libcrypto.a" ]; then
    mkdir -p "$W/openssl"
    fetch openssl "$W/openssl.tar.gz"
    tar -xzf "$W/openssl.tar.gz" -C "$W/openssl" --strip-components=1
    ( cd "$W/openssl" &&
      ./Configure mingw64 no-shared no-tests no-module \
          --cross-compile-prefix=x86_64-w64-mingw32- --prefix="$P" --libdir=lib &&
      make -j"$J" build_libs &&
      make install_dev )
fi

# POSIX regular expressions, which libtpms 0.10 uses to read TPM profiles
# (JSON, also stored in the state file) and MinGW does not have: TRE
# (BSD-2-Clause; musl's regex is derived from it), only its library.
if [ ! -e "$P/lib/libtre.a" ]; then
    mkdir -p "$W/tre"
    fetch tre "$W/tre.tar.gz"
    tar -xzf "$W/tre.tar.gz" -C "$W/tre" --strip-components=1
    ( cd "$W/tre" &&
      ./configure --host=x86_64-w64-mingw32 --prefix="$P" --libdir="$P/lib" \
          --disable-shared --enable-static --disable-agrep --disable-nls \
          --disable-approx --disable-wchar --disable-multibyte --without-libutf8 \
          --without-libiconv-prefix &&
      make -C lib -j"$J" &&
      make -C lib install &&
      make -C local_includes install )
fi

if [ ! -e "$P/lib/libtpms.a" ]; then
    mkdir -p "$W/libtpms"
    fetch libtpms "$W/libtpms.tar.gz"
    tar -xzf "$W/libtpms.tar.gz" -C "$W/libtpms" --strip-components=1
    # libtpms supports Linux, the BSDs, macOS and Cygwin, not MinGW. What it
    # misses: glibc's <endian.h>/<byteswap.h>, byte order from <netinet/in.h>,
    # dprintf/vdprintf/asprintf/vasprintf/strndup/index, <regex.h> (TRE,
    # above); and its OS checks, which treat Windows like Cygwin (or Unix,
    # for its simulator's system headers) once _WIN32 is added (the only
    # changes to its source). LIBS: what a static libcrypto needs on
    # Windows; without it configure's link tests fail and libtpms quietly
    # uses its own code instead of OpenSSL's functions (0.9.6 was built that
    # way). Its BN radix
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
    cat >"$C/regex.h" <<'H'
#pragma once
#include <tre/tre.h>
#define regcomp  tre_regcomp
#define regexec  tre_regexec
#define regerror tre_regerror
#define regfree  tre_regfree
H
    cat >"$C/mingw_compat.h" <<'H'
#pragma once
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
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
static inline int compat_vasprintf(char **out, const char *f, va_list a)
{
    va_list c;
    va_copy(c, a);
    int n = vsnprintf(NULL, 0, f, c);
    va_end(c);
    *out = NULL;
    if (n < 0 || !(*out = (char *)malloc((size_t)n + 1))) return -1;
    vsnprintf(*out, (size_t)n + 1, f, a);
    return n;
}
static inline int compat_asprintf(char **out, const char *f, ...)
{
    va_list a;
    va_start(a, f);
    int n = compat_vasprintf(out, f, a);
    va_end(a);
    return n;
}
static inline char *compat_strndup(const char *s, size_t n)
{
    size_t l = strnlen(s, n);
    char *d = (char *)malloc(l + 1);
    if (d) { memcpy(d, s, l); d[l] = 0; }
    return d;
}
#define asprintf compat_asprintf
#define vasprintf compat_vasprintf
#define strndup compat_strndup
#define index(s, c) strchr(s, c)
H
    ( cd "$W/libtpms" &&
      sed -i 's/defined __linux__ || defined __CYGWIN__/& || defined _WIN32/' \
          src/tpm2/TpmProfile_Common.h src/tpm2/CompilerDependencies_gcc.h &&
      grep -q _WIN32 src/tpm2/TpmProfile_Common.h &&
      grep -q _WIN32 src/tpm2/CompilerDependencies_gcc.h &&
      sed -i 's/defined(__unix__) || defined(__APPLE__)/& || defined(_WIN32)/' \
          src/tpm2/simulator_sysheaders.h &&
      grep -q _WIN32 src/tpm2/simulator_sysheaders.h &&
      NOCONFIGURE=1 ./autogen.sh &&
      PKG_CONFIG_PATH="$P/lib/pkgconfig" \
      CPPFLAGS="-I$P/include -I$C -include $C/mingw_compat.h -DRADIX_BITS=64 -D__USE_MINGW_ANSI_STDIO=1" \
      CFLAGS="-O2 -Wno-error" LDFLAGS="-L$P/lib" \
      LIBS="-lcrypt32 -lbcrypt -ladvapi32 -lws2_32 -luser32" \
      ./configure --host=x86_64-w64-mingw32 --prefix="$P" --libdir="$P/lib" \
          --with-openssl --with-tpm2 --without-tpm1 --disable-shared --enable-static &&
      make -j"$J" &&
      make install )
fi
rm -rf "$W"
printf 'openssl %s\nlibtpms %s\ntre %s\n' "$OPENSSL" "$LIBTPMS" "$TRE" >"$P/VERSIONS"
echo "OpenSSL $OPENSSL, libtpms $LIBTPMS and TRE $TRE for MinGW are in $P"
