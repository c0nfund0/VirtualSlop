#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_vhdx.* src/disk/disk_vhdx_host.* src/bios/bios_disk.c
# Hyper-V VHDX images (src/disk/disk_vhdx.c): the unit test (hostile
# headers, region tables, metadata, BAT and log entries; a crash at every
# step of a write) under ASan and UBSan, then against qemu-img's own VHDX
# code in both directions: qemu-img's files read and written by vslop,
# vslop's files checked, compared and converted by qemu-img; a file left
# with a log to replay; and a VHDX floppy booted by build/vslop on KVM.
# Scratch goes to $TMPDIR (small, sparse images).
set -e
cd "$(dirname "$0")/.."
# one fixed folder in build/ (a killed test's is used again), its full path: the trap runs from any folder
B=$(pwd)/build/vhdx-unit; [ -z "$TMPDIR" ] || B=$(cd "$TMPDIR" && pwd)/vhdx-test.$$
rm -rf "$B"; mkdir -p "$B"
trap 'RC=$?; [ $RC != 0 ] || rm -rf "$B"' EXIT
cc -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc \
    -o "$B/test_vhdx" tests/test_vhdx.c src/disk/disk_vhdx.c
"$B/test_vhdx" unit

command -v qemu-img >/dev/null || { echo "PASS: VHDX unit test (SKIP: the qemu-img part needs qemu-img)"; exit 0; }

# 40 MB of data with holes: random 1 MB pieces, zeros elsewhere
python3 - "$B/data.raw" <<'EOF'
import os, random, sys
random.seed(11)
with open(sys.argv[1], "wb") as f:
    f.truncate(40 << 20)
    for i in range(12):
        f.seek(random.randrange(0, 39) << 20 | random.randrange(0, 2048) * 512)
        f.write(os.urandom(1 << 20))
EOF

# qemu-img's files, read by vslop: dynamic (default and 1 MB blocks) and fixed
for opts in "" "-o block_size=1M" "-o subformat=fixed" "-o block_size=256M"; do
    rm -f "$B/q.vhdx"
    qemu-img convert -f raw -O vhdx $opts "$B/data.raw" "$B/q.vhdx"
    "$B/test_vhdx" read "$B/q.vhdx" "$B/data.raw" || { echo "FAIL: reading qemu-img's VHDX ($opts)"; exit 1; }
done

# writes into qemu-img's files (with data, and empty), checked and compared by qemu-img
for start in data empty; do
    rm -f "$B/w.vhdx"
    if [ $start = empty ]; then
        qemu-img create -q -f vhdx -o block_size=2M "$B/w.vhdx" 40M; rm -f "$B/model.raw"; truncate -s 40M "$B/model.raw"
    else
        qemu-img convert -f raw -O vhdx "$B/data.raw" "$B/w.vhdx"; cp "$B/data.raw" "$B/model.raw"
    fi
    "$B/test_vhdx" write "$B/w.vhdx" "$B/model.raw" 150
    qemu-img check -q -f vhdx "$B/w.vhdx" || { echo "FAIL: qemu-img check after vslop wrote into a qemu-img VHDX ($start)"; exit 1; }
    qemu-img compare -q -f vhdx -F raw "$B/w.vhdx" "$B/model.raw" || { echo "FAIL: qemu-img compare ($start)"; exit 1; }
done

# vslop's own files: made, written, checked, compared and converted by qemu-img
for blk in 32 1 256; do
    rm -f "$B/v.vhdx" "$B/model.raw" "$B/back.raw"
    "$B/test_vhdx" create "$B/v.vhdx" 40 $blk
    qemu-img check -q -f vhdx "$B/v.vhdx" || { echo "FAIL: qemu-img check of a new vslop VHDX (${blk} MB blocks)"; exit 1; }
    [ "$(qemu-img info -f vhdx --output=json "$B/v.vhdx" | python3 -c 'import json,sys; print(json.load(sys.stdin)["virtual-size"])')" = 41943040 ] ||
        { echo "FAIL: qemu-img sees another size"; exit 1; }
    cp "$B/data.raw" "$B/model.raw"
    qemu-img convert -n -f raw -O vhdx "$B/data.raw" "$B/v.vhdx"   # qemu-img writes into vslop's file
    "$B/test_vhdx" read "$B/v.vhdx" "$B/data.raw" || { echo "FAIL: qemu-img's writes into a vslop VHDX"; exit 1; }
    "$B/test_vhdx" write "$B/v.vhdx" "$B/model.raw" 150
    qemu-img check -q -f vhdx "$B/v.vhdx" || { echo "FAIL: qemu-img check after vslop's writes (${blk} MB blocks)"; exit 1; }
    qemu-img compare -q -f vhdx -F raw "$B/v.vhdx" "$B/model.raw" || { echo "FAIL: qemu-img compare (${blk} MB blocks)"; exit 1; }
    qemu-img convert -f vhdx -O raw "$B/v.vhdx" "$B/back.raw"
    cmp "$B/back.raw" "$B/model.raw" || { echo "FAIL: qemu-img convert of vslop's VHDX"; exit 1; }
done

# never closed (vslop's process ends without closing its disks): the log
# GUID is still set but no entry is valid, so qemu-img opens it as it is
rm -f "$B/n.vhdx" "$B/model.raw"; truncate -s 40M "$B/model.raw"
"$B/test_vhdx" create "$B/n.vhdx" 40
VHDX_TEST_NOCLOSE=1 ASAN_OPTIONS=detect_leaks=0 "$B/test_vhdx" write "$B/n.vhdx" "$B/model.raw" 50
qemu-img check -q -f vhdx "$B/n.vhdx" || { echo "FAIL: qemu-img check of a VHDX vslop did not close"; exit 1; }
qemu-img compare -q -f vhdx -F raw "$B/n.vhdx" "$B/model.raw" || { echo "FAIL: qemu-img compare of a VHDX vslop did not close"; exit 1; }

# a write stopped after its log entry: qemu-img (read-only) refuses the
# file, vslop read-only opens it with the replay in memory (the file
# unchanged), vslop read-write replays the log, and then qemu-img checks it
# and sees the data
rm -f "$B/d.vhdx"
"$B/test_vhdx" create "$B/d.vhdx" 40
ASAN_OPTIONS=detect_leaks=0 "$B/test_vhdx" dirty "$B/d.vhdx" $((3 << 20))   # (ends without a close: leaks on purpose)
sum0=$(sha256sum <"$B/d.vhdx")
if ! "$B/test_vhdx" open "$B/d.vhdx" >"$B/ro.log" 2>&1 || ! grep -q "replayed 1" "$B/ro.log"; then
    cat "$B/ro.log"; echo "FAIL: a VHDX with a log to replay did not open read-only"; exit 1
fi
[ "$(sha256sum <"$B/d.vhdx")" = "$sum0" ] || { echo "FAIL: a read-only open changed the file"; exit 1; }
if qemu-img info -f vhdx "$B/d.vhdx" >/dev/null 2>&1; then echo "FAIL: the stopped write left no log (qemu-img opened it)"; exit 1; fi
"$B/test_vhdx" open "$B/d.vhdx" rw | grep -q "replayed 1" || { echo "FAIL: the log was not replayed"; exit 1; }
qemu-img check -q -f vhdx "$B/d.vhdx" || { echo "FAIL: qemu-img check after the replay"; exit 1; }
qemu-img convert -f vhdx -O raw "$B/d.vhdx" "$B/d.raw"
python3 - "$B/d.raw" <<'EOF' || { echo "FAIL: the replayed write's data"; exit 1; }
import sys
b = open(sys.argv[1], "rb").read(4096)
want = bytes((4242 * 31 + i * 7 + (i >> 9)) & 0xFF for i in range(4096))
sys.exit(0 if b == want else 1)
EOF

# a VHDX boot floppy (bios_disk.c's disk_open() through disk_vhdx_host.c)
if [ -e /dev/kvm ] && [ -x build/vslop ]; then
    qemu-img convert -f raw -O vhdx tests/bootdemo.img "$B/bootdemo.vhdx"
    build/vslop -fda "$B/bootdemo.vhdx" -keys 'hi\e' -expect 'vslop test OK' -timeout 20 >"$B/boot.log" 2>&1 ||
        { cat "$B/boot.log"; echo "FAIL: booting a VHDX floppy"; exit 1; }
    qemu-img check -q -f vhdx "$B/bootdemo.vhdx" || { echo "FAIL: qemu-img check after the boot"; exit 1; }
    B2=", a VHDX floppy boots on KVM"
fi
echo "PASS: VHDX images: unit test, qemu-img's files read and written, vslop's checked by qemu-img, log replay${B2:-}"
