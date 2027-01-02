#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# -engine hcs's portable half (docs/HCS_ENGINE.md): tests/test_hcs.c with
# ASan and UBSan; every document it writes must parse as JSON (Python's
# json module); the VHD it writes must read back as the raw image under
# qemu-img (skipped without qemu-img); then the Linux build refuses
# -engine hcs and -gpu partition with the reason. The HCS calls, the window
# and the certificate are Windows-only and need the owner's host.
# covers: src/core/json_w.c src/core/hcs_doc.c src/disk/vhd_write.c src/ctl/hcs_ctl.c src/ctl/control.c
set -e
cd "$(dirname "$0")/.."
TIDY="build/hcs-test"; . tests/tidy.sh
B=build/hcs-test
rm -rf $B; mkdir -p $B/out
SRCS="tests/test_hcs.c src/core/json_w.c src/core/hcs_doc.c src/core/engine.c src/core/vslop_config.c src/disk/vhd_write.c src/ctl/hcs_ctl.c"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_hcs $SRCS
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=1 $RUN $B/test_hcs $B/out >$B/log 2>&1 || { cat $B/log; echo "FAIL: hcs unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"
# the new modules build without warnings under -Wconversion -Wshadow too (docs/CODING.md 6)
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/core/json_w.c -o $B/j.o
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/core/hcs_doc.c -o $B/h.o
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/disk/vhd_write.c -o $B/v.o
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/ctl/hcs_ctl.c -o $B/c.o

for f in $B/out/doc-*.json; do
    python3 -c 'import json,sys; json.load(open(sys.argv[1], encoding="utf-8"))' "$f" ||
        { echo "FAIL: $f is not valid JSON"; exit 1; }
done
msg="$msg; $(ls $B/out/doc-*.json | wc -l | tr -d ' ') documents parse as JSON"
python3 - "$B/out/doc-create.json" <<'EOF' || { echo "FAIL: the create document's values"; exit 1; }
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
vm = d["VirtualMachine"]
assert vm["Devices"]["Scsi"]["Primary"]["Attachments"]["0"]["Path"] == 'C:\\VMs\\W\u00f6rk "1"\\disk.vhd'
assert vm["Devices"]["VideoMonitor"]["ConnectionOptions"]["AccessSids"] == ["S-1-5-21-1111-2222-3333-1001"]
assert d["ShouldTerminateOnLastHandleClosed"] is True and vm["ComputeTopology"]["Memory"]["SizeInMB"] == 8192
EOF

if command -v qemu-img >/dev/null; then
    qemu-img compare -q -f raw -F vpc $B/out/disk.raw $B/out/disk.vhd || { echo "FAIL: qemu-img: the VHD differs from the raw image"; exit 1; }
    qemu-img check -q -f vpc $B/out/disk.vhd >/dev/null 2>&1 || true   # qemu's vpc driver has no check; compare is the test
    msg="$msg; qemu-img reads the VHD as the raw image"
else
    msg="$msg; (no qemu-img: VHD read back by the unit test only)"
fi

if [ -x build/vslop ]; then
    err() { build/vslop "$@" 2>&1 >/dev/null | head -1; }
    case "$(err -engine hcs -hda x.vdi)" in *"hcs is vslop.exe's on Windows"*) ;; *) echo "FAIL: Linux -engine hcs: $(err -engine hcs -hda x.vdi)"; exit 1;; esac
    case "$(err -gpu partition -hda x.vdi)" in *"partition is vslop.exe's"*) ;; *) echo "FAIL: Linux -gpu partition: $(err -gpu partition -hda x.vdi)"; exit 1;; esac
    msg="$msg; build/vslop refuses -engine hcs and -gpu partition with the reason"
fi
echo "$msg"
