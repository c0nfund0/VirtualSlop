#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/usb_pass.* src/net/usbip.* src/dev/dev_xhci.* src/dev/usb_hid.h tests/usbip_fake.py tests/uvc_capture.c
# Isochronous USB passthrough (docs/USB_PASSTHROUGH.md "Isochronous IN")
# in a real Linux guest on KVM: tests/usbip_fake.py's two UVC cameras
# (3-1, 3-2: MJPEG, 10 fps, a frame counter in every frame) imported with
# -usbdev; uvcvideo binds both; tests/uvc_capture.c sets manual exposure
# 60, gain 255 and an extension unit control, then captures both cameras
# at once. Pass: FRAMES frames from each, counters without gaps, the
# exposure and gain the guest set, the extension unit's SET_CUR on the
# server, and vslop's stat (read while streaming) with no packet dropped.
#
# The kernel: Alpine's virt kernel has no media drivers, so this uses
# Ubuntu's 6.8 generic kernel (usbcore and the xHCI built in; xhci-pci,
# videodev, uvcvideo as modules). Downloaded once into build/ from
# Launchpad's librarian (which keeps every published version), pinned by
# version and SHA-256 below; only the kernel and the modules used are
# kept (about 16 MB), the packages (122 MB) are deleted. Or give your own:
# VSLOP_UVC_KERNEL=vmlinuz VSLOP_UVC_MODULES=/lib/modules/VER.
# Not part of `make test` (the download, about a minute of guest time);
# make test-changed and CI's pull requests run it when its files change.
# FRAMES (default 50), SIZE (default 1280x1024). Loading modules may
# crash the guest kernel on a nested-KVM development machine
# (QUESTIONS.md 11): up to 3 tries.
set -e
cd "$(dirname "$0")/.."
. tests/free_port.sh
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: isochronous USB passthrough under Linux (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] || { echo "SKIP: isochronous USB passthrough under Linux (needs busybox-static)"; exit 0; }
W=build/usb-isoch-linux
mkdir -p $W
KVER=6.8.0-149-generic
PVER=6.8.0-149.149~22.04.1
K=${VSLOP_UVC_KERNEL:-}; MD=${VSLOP_UVC_MODULES:-}
if [ -z "$K" ]; then
    K=$W/k/boot/vmlinuz-$KVER; MD=$W/k/lib/modules/$KVER
    if [ ! -s "$K" ] || [ ! -f $W/k/done ]; then
        command -v dpkg-deb >/dev/null || { echo "SKIP: isochronous USB passthrough under Linux (needs dpkg-deb to unpack the kernel)"; exit 0; }
        rm -rf $W/k; mkdir -p $W/k
        for p in linux-image-unsigned:5e496b5c1f3af311258b59143a57849013b9310629f10b342b468521eb926912 \
                 linux-modules:0227eed9e3908fb33815944adca143b4659a68bf88a8ad79de0979966e5856ac \
                 linux-modules-extra:750b45b09a458b2b1b597bc39c05c3d7c46d50ce68b08a28cd06d6ce3dd9bfb2; do
            n=${p%%:*}; h=${p#*:}; deb=$W/$n.deb
            curl -sSfL -m 600 -o $deb.part "https://launchpad.net/ubuntu/+archive/primary/+files/${n}-${KVER}_${PVER}_amd64.deb" ||
                { rm -f $deb.part; echo "SKIP: isochronous USB passthrough under Linux (could not download $n)"; exit 0; }
            echo "$h  $deb.part" | sha256sum -c --quiet - || { rm -f $deb.part; echo "FAIL: $n-$KVER: SHA-256 differs from the pin"; exit 1; }
            dpkg-deb --fsys-tarfile $deb.part | tar -x -C $W/k --wildcards './boot/vmlinuz-*' \
                '*/drivers/media/mc/*' '*/drivers/media/v4l2-core/videodev.ko*' '*/drivers/media/common/videobuf2/*' \
                '*/drivers/media/common/uvc.ko*' '*/drivers/media/usb/uvc/*' '*/drivers/usb/host/xhci-pci*' 2>/dev/null || true
            rm -f $deb.part
        done
        [ -s "$K" ] || { echo "FAIL: no kernel in the unpacked packages"; exit 1; }
        : >$W/k/done
    fi
fi
[ -s "$K" ] && [ -d "$MD/kernel/drivers/media" ] || { echo "SKIP: isochronous USB passthrough under Linux ($K or $MD/kernel/drivers/media missing)"; exit 0; }
FRAMES=${FRAMES:-50}
SIZE=${SIZE:-1280x1024}
make -s build/vslop
cc -static -O1 -Wall -Wextra -o $W/uvc_capture tests/uvc_capture.c
A="uvc_capture=$W/uvc_capture"
MODS=""
for m in media/mc/mc media/v4l2-core/videodev media/common/videobuf2/videobuf2-common media/common/videobuf2/videobuf2-memops \
         media/common/videobuf2/videobuf2-v4l2 media/common/videobuf2/videobuf2-vmalloc media/common/uvc media/usb/uvc/uvcvideo \
         usb/host/xhci-pci-renesas usb/host/xhci-pci; do
    f=$MD/kernel/drivers/$m.ko
    [ -f "$f" ] || f=$f.zst
    [ -f "$f" ] || { echo "SKIP: isochronous USB passthrough under Linux ($MD has no $m.ko)"; exit 0; }
    case $f in *.zst) zstd -qdf "$f" -o "$W/${m##*/}.ko"; f=$W/${m##*/}.ko ;; esac
    A="$A lib/modules/${m##*/}.ko=$f"; MODS="$MODS ${m##*/}"
done
python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
P=$(free_port); C=$(free_port); TOK=isoch-test-$$
rm -f $W/fake.log $W/ready
python3 tests/usbip_fake.py "$P" --log $W/fake.log --ready $W/ready 2>$W/fake.err &
FAKE=$!
VS=""
trap 'kill $FAKE $VS 2>/dev/null || true' EXIT INT TERM
for i in $(seq 100); do [ -f $W/ready ] && break; sleep 0.05; done
WD=${SIZE%x*}; HT=${SIZE#*x}
KEYS="for m in$MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL \$m; done; sleep 4; ls /dev/video*; cp /uvc_capture /tmp/c; chmod +x /tmp/c; /tmp/c $FRAMES $WD $HT 60 255; echo end-\$((6*7))\r"
LOG=$W/vslop.log
for try in 1 2 3; do
    : >$W/fake.log; : >$W/stat.txt
    build/vslop -m 1024 -usbdev "usbip:127.0.0.1:$P,busid=3-1" -usbdev "usbip:127.0.0.1:$P,busid=3-2" -control "127.0.0.1:$C,token=$TOK" \
        -kernel "$K" -initrd $W/initrd.gz -append "console=ttyS0 quiet" -timeout $((FRAMES / 10 + 90)) -settle 3000 \
        -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' </dev/null >"$LOG" 2>&1 &
    VS=$!
    # vslop's drop counters, read while both cameras stream
    for i in $(seq 240); do grep -q 'UVCCAP video[0-9]*:' "$LOG" 2>/dev/null && break; kill -0 $VS 2>/dev/null || break; sleep 0.5; done
    sleep 2
    python3 tools/vslop_ctl.py "127.0.0.1:$C" "$TOK" stat 2>/dev/null | grep '^usb device' >$W/stat.txt || true
    if wait $VS; then VS=""; break; fi
    VS=""
    grep -q 'FAIL: guest printed' "$LOG" && [ $try -lt 3 ] && continue
    tail -40 "$LOG"; echo "FAIL: isochronous USB passthrough under Linux (log: $LOG, server log: $W/fake.log)"; exit 1
done
cat $W/stat.txt
grep 'UVCCAP' "$LOG" | tr -d '\r'
n=$(grep -c "UVCCAP video[0-9]* cam [01] frames $FRAMES first [0-9]* last [0-9]* gaps 0 bad 0 lum 255 fps [0-9.]* exp 60 gain 255 ae 1" "$LOG" || true)
xu=$(grep -c '^set 3-[12] unit 3 control 1 305419896' $W/fake.log || true)
z=$(grep -c 'streaming, .*dropped: 0 guest too slow (queue full), 0 server errors, 0 bad replies' $W/stat.txt || true)
if [ "$n" -eq 2 ] && [ "$xu" -eq 2 ] && [ "$z" -eq 2 ]; then
    echo "PASS: two UVC cameras over isochronous USB/IP in a Linux guest: $FRAMES frames each at $SIZE, no gaps, none dropped, exposure/gain/extension unit set"
    exit 0
fi
echo "FAIL: isochronous USB passthrough under Linux ($n of 2 cameras complete, $xu extension unit writes, $z streams without drops; log: $LOG, server log: $W/fake.log, stat: $W/stat.txt)"; exit 1
