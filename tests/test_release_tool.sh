#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/release_tool.py .github/workflows/*.yml
# The release helpers (tools/release_tool.py): tag names against
# src/version.h, the CHANGELOG section that becomes the release notes, the
# version check on built files; then the workflow files with actionlint when
# it is on PATH or in build/actionlint/ (CI's workflow-lint job fetches it).
# The licence download is not run here (network); CI's release build runs it.
set -e
cd "$(dirname "$0")/.."
B=build/release-tool-test
rm -rf $B; mkdir -p $B/src
T="python3 tools/release_tool.py"
fail() { echo "FAIL: release tool: $*"; exit 1; }

printf '#define VSLOP_VERSION_NUM "0.2.0"\n' >$B/src/version.h
out=$($T tag-check v0.2.0 $B) || fail "v0.2.0 refused"
[ "$out" = "$(printf 'version=0.2.0\nprerelease=false')" ] || fail "tag-check output: $out"
out=$($T tag-check v0.2.0-rc1 $B) || fail "v0.2.0-rc1 refused"
echo "$out" | grep -qx 'prerelease=true' || fail "rc not a pre-release"
for bad in v0.2.1 v0.2.0-rc0 0.2.0 v0.2 v0.2.0-beta v02.0.0 "v0.2.0 " dev v0.2.0-rc1-3-gabcd; do
    if $T tag-check "$bad" $B >/dev/null 2>&1; then fail "tag '$bad' taken"; fi
done
$T tag-check "v$(sed -n 's/^#define VSLOP_VERSION_NUM "\(.*\)"/\1/p' src/version.h)" >/dev/null || fail "the repository's own version"

cat >$B/CHANGELOG.md <<'EOF'
# Changelog

## [Unreleased]

### Added
- next thing

## [0.2.0] - 2026-12-19

### Added
- thing one

### Fixed
- thing two

## [0.1.0] - 2026-12-01

- first

[Unreleased]: https://example/compare/v0.2.0...HEAD
[0.2.0]: https://example/compare/v0.1.0...v0.2.0
EOF
out=$($T notes 0.2.0 --changelog $B/CHANGELOG.md)
[ "$out" = "$(printf '### Added\n- thing one\n\n### Fixed\n- thing two')" ] || fail "notes 0.2.0: $out"
out=$($T notes 0.1.0 --changelog $B/CHANGELOG.md)
[ "$out" = "- first" ] || fail "notes 0.1.0 (the last section, before the links): $out"
out=$($T notes 0.3.0 --changelog $B/CHANGELOG.md)
[ "$out" = "$(printf '### Added\n- next thing')" ] || fail "an rc without its section takes Unreleased: $out"
printf '# Changelog\n\n## [Unreleased]\n\n## [0.1.0]\n- x\n' >$B/empty.md
if $T notes 0.3.0 --changelog $B/empty.md >/dev/null 2>&1; then fail "empty notes taken"; fi
$T notes "$(sed -n 's/^#define VSLOP_VERSION_NUM "\(.*\)"/\1/p' src/version.h)" >/dev/null || fail "notes from the repository's CHANGELOG"

printf 'xx0.2.0 (v0.2.0)yy' >$B/elf
python3 -c 'import sys; open(sys.argv[1],"wb").write(b"MZ.."+"0.2.0 (v0.2.0)".encode("utf-16-le"))' $B/pe
$T check-version "0.2.0 (v0.2.0)" $B/elf $B/pe >/dev/null || fail "check-version ASCII and UTF-16"
if $T check-version "0.2.0 (v0.2.0-1-gabcd)" $B/elf >/dev/null 2>&1; then fail "check-version wrong version taken"; fi
if $T check-version "0.2.0 (v0.2.0-dirty)" $B/elf >/dev/null 2>&1; then fail "a dirty version taken"; fi
msg="tag names, notes, version check"

AL=$(command -v actionlint || true)
[ -z "$AL" ] && [ -x build/actionlint/actionlint ] && AL=build/actionlint/actionlint
if [ -n "$AL" ]; then
    $AL -no-color || fail "actionlint"
    msg="$msg; actionlint clean"
else
    msg="$msg; actionlint not here (CI's workflow-lint job runs it)"
fi
echo "PASS: release tool: $msg"
