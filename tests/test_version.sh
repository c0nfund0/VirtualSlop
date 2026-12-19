#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Which build this is (docs/RELEASING.md): tools/version_info.sh's header
# (git describe, or vX.Y.Z-N-gHASH counted from the commit that set the
# number when there is no tag; the build date; VERSIONINFO's values),
# vslop -version's three lines, and the VERSIONINFO resource windres makes
# of src/vslop.rc and src/manager.rc with that header.
# covers: tools/version_info.sh src/version.h src/versioninfo.rc src/vslop.rc src/manager.rc
set -e
cd "$(dirname "$0")/.."
B=build/version-test
mkdir -p $B
fail() { echo "FAIL: version: $*"; exit 1; }
rm -f $B/v.h
sh tools/version_info.sh $B/v.h >/dev/null
num=$(sed -n 's/^#define VSLOP_VERSION_NUM "\(.*\)"/\1/p' src/version.h)
git=$(sed -n 's/^#define VSLOP_GIT "\(.*\)"/\1/p' $B/v.h)
if git rev-parse HEAD >/dev/null 2>&1; then
    echo "$git" | grep -Eq "^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9]+-g[0-9a-f]{10})?(-dirty)?$" || fail "VSLOP_GIT $git"
    echo "$git" | grep -q "g$(git rev-parse --short=10 HEAD)" || echo "$git" | grep -Eq "^v[0-9.]+(-dirty)?$" || fail "not HEAD: $git"
    n=$(echo "$git" | sed -n 's/^v[0-9.]*-\([0-9]*\)-g.*/\1/p')
    grep -q "^#define VSLOP_RC_FILEVERSION $(echo "$num" | tr . ,),${n:-0}\$" $B/v.h || fail "FILEVERSION: $(cat $B/v.h)"
    grep -q "^#define VSLOP_RC_VERSION \"$num ($git)\"\$" $B/v.h || fail "RC_VERSION"
fi
grep -Eq '^#define VSLOP_BUILD_DATE "[0-9]{4}-[0-9]{2}-[0-9]{2}"$' $B/v.h || fail "date"
SOURCE_DATE_EPOCH=0 sh tools/version_info.sh $B/v0.h >/dev/null
grep -q '"1970-01-01"' $B/v0.h || fail "SOURCE_DATE_EPOCH"
cp $B/v.h $B/v2.h; touch -d '2001-01-01' $B/v2.h
sh tools/version_info.sh $B/v2.h >/dev/null
[ "$(stat -c %Y $B/v2.h)" = "$(date -d 2001-01-01 +%s)" ] || fail "rewritten though unchanged (rebuilds every time)"
RES="header $git"
if [ -x build/vslop ]; then
    build/vslop -version >$B/out
    head -1 $B/out | grep -q "^vslop $num" || fail "-version: $(head -1 $B/out)"
    sed -n 2p $B/out | grep -q "^features:" || fail "-version line 2"
    sed -n 3p $B/out | grep -Eq "^built: [0-9]{4}-[0-9]{2}-[0-9]{2}$" || fail "-version line 3: $(sed -n 3p $B/out)"
    RES="$RES; $(head -1 $B/out)"
fi
if command -v x86_64-w64-mingw32-windres >/dev/null; then
    mkdir -p $B/gen && cp $B/v.h $B/gen/vslop_build.h
    for r in vslop manager; do
        x86_64-w64-mingw32-windres -Isrc -I$B/gen -DVSLOP_BUILD_INFO src/$r.rc -O res -o $B/$r.res
        x86_64-w64-mingw32-windres -i $B/$r.res -O rc >$B/$r.rc.txt
        grep -q "FILEVERSION $(echo "$num" | sed 's/\./, /g')" $B/$r.rc.txt || fail "$r FILEVERSION"
        grep -q "VALUE \"ProductVersion\", \"$num" $B/$r.rc.txt || fail "$r ProductVersion"
        grep -q "VALUE \"OriginalFilename\", \"$r" $B/$r.rc.txt || grep -q 'OriginalFilename", "vslop-manager' $B/$r.rc.txt || fail "$r name"
    done
    RES="$RES; VERSIONINFO in vslop.rc and manager.rc"
fi
echo "PASS: version: $RES"
