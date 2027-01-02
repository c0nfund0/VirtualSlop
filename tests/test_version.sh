#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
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
# vX.Y.Z or a release candidate's vX.Y.Z-rcN (docs/RELEASING.md), then
# perhaps -N-gHASH and -dirty; nothing else
version_ok() { printf '%s\n' "$1" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+(-rc[1-9][0-9]*)?(-[0-9]+-g[0-9a-f]{10})?(-dirty)?$'; }
for v in v0.7.0 v0.7.0-dirty v0.7.0-rc1 v0.7.0-rc12-dirty v0.7.0-4-gc2a961ca19 v0.7.0-rc1-4-gc2a961ca19 v0.7.0-rc1-4-gc2a961ca19-dirty; do
    version_ok "$v" || fail "the pattern refuses $v"
done
for v in "" 0.7.0 v0.7 v0.7.0.1 v0.7.0-rc v0.7.0-rc0 v0.7.0-rc1.2 v0.7.0-RC1 v0.7.0rc1 v0.7.0-rc1-rc2 v0.7.0-beta1 v0.7.0-rc1-4 \
         v0.7.0-4-rc1-gc2a961ca19 v0.7.0-rc1-gc2a961ca19 v0.7.0-rc1-4-gc2a961c v0.7.0-rc1-4-gc2a961cz19 v0.7.0-rc1-4-gc2a961ca19-dirty-x "v0.7.0-rc1 "; do
    if version_ok "$v"; then fail "the pattern takes '$v'"; fi
done
rm -f $B/v.h
sh tools/version_info.sh $B/v.h >/dev/null
num=$(sed -n 's/^#define VSLOP_VERSION_NUM "\(.*\)"/\1/p' src/version.h)
git=$(sed -n 's/^#define VSLOP_GIT "\(.*\)"/\1/p' $B/v.h)
if git rev-parse HEAD >/dev/null 2>&1; then
    version_ok "$git" || fail "VSLOP_GIT $git"
    # N commits after a tag: HEAD's hash; the tag alone: a tag on HEAD
    tag=${git%-dirty}
    case $tag in
    *-g*) [ "${tag##*-g}" = "$(git rev-parse --short=10 HEAD)" ] || fail "not HEAD: $git" ;;
    *) [ "$(git rev-parse -q --verify "refs/tags/$tag^{commit}")" = "$(git rev-parse HEAD)" ] || fail "not HEAD's tag: $git" ;;
    esac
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
