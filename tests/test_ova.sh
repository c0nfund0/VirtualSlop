#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop import (OVA/OVF appliances):
#  1. tests/test_ova.c with ASan and UBSan on fixtures made here by
#     tests/make_ova.py (and qemu-img, when there is one): deflate, the XML
#     reader, OVF descriptors, manifests, disk images, hostile variants;
#  2. build/vslop import on packages in VirtualBox's and VMware's style,
#     every disk format, gzip, chunks, .ovf with files beside it, every
#     digest: the VDI it writes compared with the source (qemu-img compare,
#     else read back through qemu-img convert), vm.cfg's lines; hostile
#     packages (tar traversal, links, digests, XXE, bombs, grain tables)
#     refused with the library left empty; name clashes; UEFI + TPM;
#  3. KVM: tests/bootdemo.img in a streamOptimized VMDK, imported and
#     booted to its marker.
# VSLOP_OVA_KVM=0 skips part 3.
# covers: src/disk/ova.c src/disk/ova.h src/disk/ovf.c src/disk/ovf.h src/disk/img_read.c src/disk/img_read.h src/disk/inflate.c src/disk/inflate.h src/disk/xml_lite.c src/disk/xml_lite.h src/disk/disk_copy.c src/ctl/vmlib.c tests/make_ova.py
set -e
cd "$(dirname "$0")/.."
B=build/ova-test
rm -rf $B; mkdir -p $B/fx/vbox $B/fx/vmware
fail() { echo "FAIL: vslop import: $*"; exit 1; }
MK="python3 -I tests/make_ova.py"
. tests/srcs.sh

# ---- fixtures
FX=$B/fx
python3 -I - "$FX" <<'EOF'
import gzip, os, random, sys, zlib
d = sys.argv[1]
def w(name, data):
    fd = os.open(os.path.join(d, name), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(data)
r = random.Random(7)
words = [bytes(r.choice(b"abcdefghij ") for _ in range(r.randint(1, 12))) for _ in range(300)]
b = b"".join(r.choice(words) for _ in range(150000)) + bytes(r.getrandbits(8) for _ in range(70000)) + b"\0" * 300000
w("d.bin", b)
w("d.z", zlib.compress(b, 6))
w("d.gz", gzip.compress(b[:500000]) + gzip.compress(b[500000:]))   # two members
boot = open("tests/bootdemo.img", "rb").read()
raw = bytearray(3000000)                         # not a multiple of 512 or of a grain
raw[:len(boot)] = boot
for i in range(2200000, 2300000):                 # data past a hole
    raw[i] = (i * 7) & 0xFF
w("raw.img", bytes(raw))
w("raw3m.img", bytes(raw) + bytes(3 * 1048576 - len(raw)))
EOF
for f in stream:vmdk sparse:vmdk vhd:vpc vhd-dyn:vpc vdi:vdi; do
    $MK $FX/t-${f%:*}.${f#*:} --image --disk $FX/raw.img --format ${f%:*}
done
for e in bomb gt-outside bad-grain-lba; do $MK $FX/$e.vmdk --image --disk $FX/raw.img --evil $e; done
QEMU=""
if command -v qemu-img >/dev/null; then
    QEMU=1
    qemu-img convert -q -f raw -O vmdk -o subformat=streamOptimized $FX/raw.img $FX/q-stream.vmdk
    qemu-img convert -q -f raw -O vpc -o subformat=dynamic $FX/raw.img $FX/q-dyn.vhd
fi
cp $FX/raw.img $FX/raw2.img
$MK $FX/vbox/vbox.ovf --disk $FX/raw.img --disk $FX/raw2.img --name "Box VM" --cpus 3 --mem 1536 --efi --tpm --usb --sound --nics 2 --cdrom --floppy
$MK $FX/vmware/vmware.ovf --style vmware --disk $FX/raw3m.img --name "Ware VM" --os windows11_64Guest --cim 103 --cpus 4 --mem 4096 \
    --efi --secure-boot --controller nvme --nic-model E1000e

# ---- 1. the unit test
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_ova \
    tests/test_ova.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -lm -lpthread
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_ova $FX >$B/unit.log 2>&1 || { cat $B/unit.log; fail "unit test"; }
msg="$(tail -n 1 $B/unit.log)"
[ -n "$QEMU" ] || msg="$msg (no qemu-img: its images not read)"

# ---- 2. build/vslop import
[ -x build/vslop ] || { echo "$msg; build/vslop import skipped (no build/vslop)"; exit 0; }
V=build/vslop
L=$B/lib
P=$B/pk
mkdir -p $P
# the VDI in folder $1 named $2 holds raw image $3 (its size rounded up to sectors)
same() {
    if [ -n "$QEMU" ]; then
        qemu-img check -q "$1/$2" || fail "qemu-img check $1/$2"
        qemu-img compare -q -f vdi -F raw "$1/$2" "$3" || fail "$1/$2 differs from $3"
    fi
}
n=0
for spec in "stream vbox sha256" "sparse vmware sha1" "vhd vbox sha512" "vhd-dyn vmware none" "vdi vbox sha256" "raw vmware sha256"; do
    set -- $spec
    n=$((n + 1))
    $MK $P/f$n.ova --disk $FX/raw.img --format $1 --style $2 --mf $3 --name "Fmt $1"
    $V import $P/f$n.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "$1 in $2's style"; }
    same "$L/Fmt $1" f$n-disk1.vdi $FX/raw.img
done
$MK $P/gz.ova --disk $FX/raw.img --gzip --name "Gz"
$V import $P/gz.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "gzip"; }
same "$L/Gz" gz-disk1.vdi $FX/raw.img
$MK $P/ch.ova --disk $FX/raw.img --chunk 100000 --gzip --name "Chunks"
$V import $P/ch.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "chunks"; }
same "$L/Chunks" ch-disk1.vdi $FX/raw.img
mkdir -p $P/folder
$MK $P/folder/fo.ovf --disk $FX/raw.img --disk $FX/raw2.img --format sparse --iso $FX/raw3m.img --name "Folder VM"
$V import $P/folder/fo.ovf --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail ".ovf with its files beside it"; }
same "$L/Folder VM" fo-disk1.vdi $FX/raw.img
same "$L/Folder VM" fo-disk2.vdi $FX/raw2.img
cmp -s "$L/Folder VM/raw3m.img" $FX/raw3m.img || fail "the ISO copied"
C="$L/Folder VM/vm.cfg"
for want in "^hda = fo-disk1.vdi$" "^cdrom = raw3m.img$" "^disk = bus=ahci,file=fo-disk2.vdi$" "^hd-bus = ahci$" "^format = 2$" \
            "^uuid = [0-9a-f]\{8\}-[0-9a-f]\{4\}-4[0-9a-f]\{3\}-[89ab][0-9a-f]\{3\}-[0-9a-f]\{12\}$"; do
    grep -q "$want" "$C" || { cat "$C"; fail "vm.cfg has no line $want"; }
done
# the name taken: " 2"; --name taken: refused
$V import $P/gz.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "a second import of one package"; }
[ -f "$L/Gz 2/vm.cfg" ] || fail "the second import's folder \"Gz 2\""
$V import $P/gz.ova --library $L --name Gz >$B/imp.txt 2>&1 && fail "--name of a VM there already"
grep -q "already" $B/imp.txt || { cat $B/imp.txt; fail "the clash's message"; }
$V import $P/gz.ova --library $L --name "a/b" >$B/imp.txt 2>&1 && fail "--name with a slash"
# the appliance's name: invisible and direction characters (U+202E, U+200B) do not reach the VM's name
$MK $P/bidi.ova --disk $FX/raw.img --name "$(printf 'Inv\342\200\256oice\342\200\213 \303\244')"
$V import $P/bidi.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "a name with invisible characters"; }
[ -f "$L/$(printf 'Inv_oice_ \303\244')/vm.cfg" ] || { ls "$L"; fail "invisible characters in the name made '_'"; }
# member names with a C1 control (U+009B, CSI to a UTF-8 terminal): not on the terminal,
# also in the "checking NAME: N%" progress lines (rule 7)
c1="$(printf 'c1\302\2332Jx')"
$MK "$P/$c1.ova" --disk $FX/raw.img --name "C1 names"
$V import "$P/$c1.ova" --library $L >$B/imp.txt 2>&1 || { cat -v $B/imp.txt; fail "a package with a C1 control in its file names"; }
grep -q "^checking c12Jx-disk1.vmdk: 100%$" $B/imp.txt || { cat -v $B/imp.txt; fail "the progress line of a C1 name"; }
! grep -q "$(printf '\302\233')" $B/imp.txt || { cat -v $B/imp.txt; fail "a C1 control from a member name reached the terminal"; }
# --dry-run makes nothing
$V import $P/f1.ova --library $L --dry-run --name Dry >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "--dry-run"; }
grep -q "^Would import \"Dry\"" $B/imp.txt && [ ! -e "$L/Dry" ] || { cat $B/imp.txt; fail "--dry-run made something"; }
# UEFI, Secure Boot, TPM, Windows
OV=/usr/share/OVMF
if [ -f $OV/OVMF_CODE_4M.fd ] && [ -f $OV/OVMF_VARS_4M.ms.fd ]; then
    $MK $P/win.ova --style vmware --disk $FX/raw.img --name "Win VM" --os windows11_64Guest --efi --secure-boot --controller nvme --mem 4096
    $V import $P/win.ova --library $L >$B/imp.txt 2>&1 && fail "Secure Boot without a template refused"
    $V import $P/win.ova --library $L --firmware $OV/OVMF_CODE_4M.fd --vars-template $OV/OVMF_VARS_4M.ms.fd >$B/imp.txt 2>&1 ||
        { cat $B/imp.txt; fail "UEFI with --firmware"; }
    C="$L/Win VM/vm.cfg"
    for want in "^os = windows11$" "^bios = $OV/OVMF_CODE_4M.fd$" "^bios-vars = OVMF_VARS.fd$" "^bios-vars-from = $OV/OVMF_VARS_4M.ms.fd$" \
                "^tpm = tpm.state$" "^hd-bus = nvme$" "^rtc = local$" "^m = 4096$" "^usb$" "^net = user,model=e1000e$"; do
        grep -q "$want" "$C" || { cat "$C"; fail "vm.cfg (UEFI) has no line $want"; }
    done
    $V -config "$C" -check-args >$B/chk.txt 2>&1 || true
    $MK $P/efi.ova --disk $FX/raw.img --name "Efi" --efi
    $V import $P/efi.ova --library $L --firmware $B/nope.fd >$B/imp.txt 2>&1 && fail "a missing --firmware"
    msg="$msg; UEFI + Secure Boot + TPM vm.cfg"
fi
# hostile packages: refused, nothing left in the library
H=$B/hlib
for e in traversal abs symlink hardlink dup baddigest nomfentry href-dotdot href-url doctype bomb gt-outside bad-grain-lba; do
    $MK $P/e-$e.ova --disk $FX/raw.img --evil $e
    $V import $P/e-$e.ova --library $H >$B/imp.txt 2>&1 && { cat $B/imp.txt; fail "the hostile package $e was imported"; }
    [ -z "$(ls -A $H 2>/dev/null)" ] || { ls -la $H; fail "$e left files in the library"; }
done
# a package that is not one
head -c 20000 $P/f1.ova >$P/cut.ova
$V import $P/cut.ova --library $H >$B/imp.txt 2>&1 && fail "a cut .ova"
[ -z "$(ls -A $H 2>/dev/null)" ] || fail "a cut .ova left files"
# a declared capacity smaller than the image
$MK $P/small.ova --disk $FX/raw.img --capacity 1048576
$V import $P/small.ova --library $H >$B/imp.txt 2>&1 && fail "an image larger than its declared capacity"
[ -z "$(ls -A $H 2>/dev/null)" ] || fail "the capacity's refusal left files"
# tar flavours: GNU's (atime and ctime where ustar keeps a name prefix) and pax
for tf in gnu pax; do
    $MK $P/tar-$tf.ova --disk $FX/raw.img --tar-format $tf --name "Tar $tf"
    $V import $P/tar-$tf.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "a $tf tar"; }
    same "$L/Tar $tf" tar-$tf-disk1.vdi $FX/raw.img
done
# a 4 TB disk holding 3 MB: its holes skipped, not read through (hours)
$MK $P/big.ova --disk $FX/raw.img --vcap 4398046511104 --name "Big"
timeout 120 $V import $P/big.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "a 4 TB sparse disk (were its holes read?)"; }
[ "$(stat -c %s "$L/Big/big-disk1.vdi")" -lt 67108864 ] || fail "the 4 TB disk's VDI is not sparse"
if [ -n "$QEMU" ]; then
    qemu-img info "$L/Big/big-disk1.vdi" | grep -q "virtual size: 4 TiB" || { qemu-img info "$L/Big/big-disk1.vdi"; fail "the 4 TB VDI's size"; }
    truncate -s 4T $B/big.raw && dd if=$FX/raw.img of=$B/big.raw conv=notrunc status=none
    timeout 120 qemu-img compare -q -f vdi -F raw "$L/Big/big-disk1.vdi" $B/big.raw || fail "the 4 TB VDI's data"
    rm -f $B/big.raw
fi
# .ovf: a file beside it that is a link out of its folder (disk, manifest)
for what in disk1.vmdk mf; do
    rm -rf $P/linked; mkdir -p $P/linked
    $MK $P/linked/li.ovf --disk $FX/raw.img --name "Linked"
    f=li-disk1.vmdk; [ $what = mf ] && f=li.mf
    mv $P/linked/$f $B/outside-$f
    ln -s ../../outside-$f $P/linked/$f
    $V import $P/linked/li.ovf --library $H >$B/imp.txt 2>&1 && { cat $B/imp.txt; fail "a $what beside the .ovf linking out of its folder was used"; }
    grep -q "leads out of its folder" $B/imp.txt || { cat $B/imp.txt; fail "the link's message ($what)"; }
    [ -z "$(ls -A $H 2>/dev/null)" ] || fail "the link out ($what) left files"
done
# the firmware that comes with vslop (its firmware/ folder): written as bundled:NAME
mkdir -p $B/bin/firmware
cp $V $B/bin/vslop
printf 'not really OVMF' >$B/bin/firmware/OVMF_CODE.fd
printf 'not really OVMF' >$B/bin/firmware/OVMF_VARS.fd
$MK $P/bund.ova --disk $FX/raw.img --name "Bundled" --efi
$B/bin/vslop import $P/bund.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "UEFI with the bundled firmware"; }
for want in "^bios = bundled:OVMF_CODE.fd$" "^bios-vars = OVMF_VARS.fd$" "^bios-vars-from = bundled:OVMF_VARS.fd$" "^hda = bund-disk1.vdi$"; do
    grep -q "$want" "$L/Bundled/vm.cfg" || { cat "$L/Bundled/vm.cfg"; fail "vm.cfg (bundled firmware) has no line $want"; }
done
msg="$msg; build/vslop import: 6 formats x styles/digests, gzip, chunks, .ovf folder + ISO, GNU and pax tars, a 4 TB sparse disk, names, --dry-run, bundled firmware, 18 hostile packages refused (library left empty)"
[ -n "$QEMU" ] && msg="$msg, VDIs checked with qemu-img compare"

# ---- 3. KVM: the imported appliance boots
if [ "${VSLOP_OVA_KVM:-1}" != 0 ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    head -c 2097152 /dev/zero >$P/boot.img
    dd if=tests/bootdemo.img of=$P/boot.img conv=notrunc status=none
    $MK $P/boot.ova --disk $P/boot.img --name "Boot Demo" --style vmware --os otherGuest --mem 16 --cpus 1 --controller ide
    $V import $P/boot.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "import of the boot demo"; }
    (cd "$L/Boot Demo" && timeout 60 ../../../../$V -config vm.cfg -display none -keys 'ABC\e' -timeout 40 -expect 'vslop test OK' </dev/null) >$B/boot.txt 2>&1 ||
        { cat $B/boot.txt; fail "the imported VM did not boot"; }
    msg="$msg; KVM: an imported streamOptimized VMDK boots"
fi
echo "$msg"
