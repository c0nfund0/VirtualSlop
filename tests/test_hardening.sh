#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: build.bat src/vslop.rc src/*.manifest src/manager.rc src/version.h
# The programs we ship are built hardened (docs/CODING.md 6, Makefile
# HARDEN_*): checks the built files with tools/check_hardening.py.
#   Linux (vslop, vslop-agent): PIE, full RELRO, non-executable stack, stack
#   canaries, FORTIFY (vslop-agent is static and stripped: "?" there).
#   Windows (vslop.exe, vslop-manager.exe, vslop-agent.exe, when MinGW-w64
#   is installed): ASLR with relocations, high-entropy ASLR, DEP, no
#   libssp-0.dll, canaries where the symbol table tells.
# Fails when a hardened property is missing; skips when the build was made
# with HARDEN=0 or readelf is missing.
set -e
cd "$(dirname "$0")/.."
[ "${HARDEN:-1}" = 1 ] || { echo "SKIP: hardening check (HARDEN=$HARDEN)"; exit 0; }
command -v readelf >/dev/null || { echo "SKIP: hardening check (no readelf)"; exit 0; }
make -s build/vslop build/vslop-agent windows >/dev/null
set -- build/vslop build/vslop-agent
for f in build/vslop.exe build/vslop-manager.exe build/vslop-agent.exe; do
    [ -f "$f" ] && set -- "$@" "$f"
done
python3 tools/check_hardening.py --require default "$@" ||
    { echo "FAIL: hardening check (see MISSING above)"; exit 1; }
# The checker itself must see a missing property: a plain build of a
# small program without any of them.
T=build/hardening-test
mkdir -p $T
printf '#include <string.h>\n#include <stdio.h>\nint main(int c, char **v) { char b[16]; (void)c; strcpy(b, v[0]); puts(b); return 0; }\n' > $T/t.c
${CC:-cc} -O2 -fno-stack-protector -U_FORTIFY_SOURCE -no-pie -Wl,-z,norelro -Wl,-z,execstack -o $T/weak $T/t.c
if python3 tools/check_hardening.py --require default $T/weak >/dev/null; then
    echo "FAIL: hardening check accepted an unhardened program"; exit 1
fi
echo "hardening check: OK ($# programs)"
