#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/vmgs.c src/core/uefi_vars.c src/host/uefi_vmgs_file.c
# The guest state file's UEFI variables (docs/HCS_ENGINE.md "Guest state
# and the module signing key"):
# tests/test_vmgs.c with ASan+UBSan on synthetic v1 and v3 files; the v1
# JSON it wrote parsed by Python's json module; with MinGW and Wine, the
# research tool tools/gpup-hcs/vmgs_mok.c (an independent reader, the one
# that ran on the owner's files) dumps what vslop wrote.
set -e
cd "$(dirname "$0")/.."
B=build/vmgs-test
rm -rf $B; mkdir -p $B/out $B/sk
SRCS="tests/test_vmgs.c src/disk/vmgs.c src/core/uefi_vars.c src/host/uefi_vmgs_file.c src/disk/inflate.c"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_vmgs $SRCS
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=1 $RUN $B/test_vmgs $B/out >$B/log 2>&1 || { cat $B/log; echo "FAIL: vmgs unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"
for f in src/disk/vmgs.c src/core/uefi_vars.c src/host/uefi_vmgs_file.c; do
    cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c $f -o $B/w.o
done

python3 - $B/out/v1-after.vmgs <<'PY' || { echo "FAIL: the v1 guest state vslop wrote"; exit 1; }
import json, struct, sys
d = open(sys.argv[1], "rb").read()
part = 34 * 512
hs = [d[part + 512 * i:part + 512 * i + 0x60] for i in (0, 1)]
h = max(hs, key=lambda x: struct.unpack_from("<I", x, 16)[0])
a = struct.unpack_from("<I", h, 28)[0]
sec, cnt, val = struct.unpack_from("<QQQ", h, 32 + 32 * a)
j = json.loads(d[part + sec * 512:part + sec * 512 + val].decode("utf-16-le").rstrip("\0"))
v = j["Devices"]["AC6B8DC1-3257-4A70-B1B2-A9C9215659AD"]["States"]["Nvram"]["Vendors"]
m = v["605dab50-e046-4300-abb6-3dd810dd8b23"]["Variables"]
assert sorted(m) == ["MokList", 'OddA"name'], sorted(m)
assert len(m["MokList"]["Data"]) == (28 + 16 + 300) + (28 + 16 + 200)
assert j["Devices"]["other"]["keep"] == "caf\u00e9 \u00e9 \U0001F600"
PY
msg="$msg; Python parses the v1 JSON"

MINGW=${MINGW:-x86_64-w64-mingw32-gcc}
if command -v $MINGW >/dev/null && command -v wine >/dev/null; then
    $MINGW -municode -O2 -Wall -o $B/vmgs-mok.exe tools/gpup-hcs/vmgs_mok.c -lcrypt32 -ladvapi32 -lole32
    for v in v1 v3; do
        out=$(cd $B/out && WINEDEBUG=-all wine ../vmgs-mok.exe dump $v-after.vmgs 2>&1)
        n=$(printf '%s\n' "$out" | grep -c "owner 605dab50-e046-4300-abb6-3dd810dd8b23:" || true)
        printf '%s\n' "$out" | grep -q "MokList .* attr 0x03   588 bytes" && [ "$n" = 2 ] ||
            { printf '%s\n' "$out"; echo "FAIL: the research reader does not see MokList in the $v file vslop wrote"; exit 1; }
    done
    msg="$msg; tools/gpup-hcs/vmgs_mok.c reads both files back (Wine)"
else
    msg="$msg; (no MinGW or Wine: the research reader skipped)"
fi
echo "$msg"
