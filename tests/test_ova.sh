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
#  3. vslop export (src/disk/ova_export.c): tests/test_ova_export.c (the
#     deflate, VMDK and OVF writers); a VM with a VDI under a snapshot
#     (written to after it: the appliance holds the current state) and a raw
#     disk exported, the package's order, manifest and VMDKs checked
#     (qemu-img check and compare when installed), imported again by
#     vslop import with the same disks and settings; refusals: a running
#     VM, an existing file without --force (replaced with it), not .ova, a
#     source gone (nothing left behind); --dry-run writes nothing;
#     terminal escapes in names filtered;
#  4. KVM: tests/bootdemo.img in a streamOptimized VMDK, imported and
#     booted to its marker; exported again, imported, booted.
# VSLOP_OVA_KVM=0 skips part 4.
# covers: src/disk/ova.c src/disk/ova.h src/disk/ovf.c src/disk/ovf.h src/disk/img_read.c src/disk/img_read.h src/disk/inflate.c src/disk/inflate.h src/disk/xml_lite.c src/disk/xml_lite.h src/disk/disk_copy.c src/ctl/vmlib.c tests/make_ova.py src/disk/ova_export.c src/disk/ova_export.h src/disk/ovf_write.c src/disk/ovf_write.h src/disk/vmdk_write.c src/disk/vmdk_write.h src/disk/deflate.c src/disk/deflate.h tests/test_ova_export.c
set -e
cd "$(dirname "$0")/.."
TIDY="build/ova-test"; . tests/tidy.sh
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
mkdir -p $B/wr
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_ova_export \
    tests/test_ova_export.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -lm -lpthread
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_ova_export $B/wr >$B/unit2.log 2>&1 || { cat $B/unit2.log; fail "export's unit test"; }
[ -n "$QEMU" ] && { qemu-img check -q $B/wr/w-70m.vmdk || fail "qemu-img check of the VMDK writer's file"; }
msg="$msg; $(tail -n 1 $B/unit2.log)"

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

# ---- 3. vslop export
X=$B/exp
XL=$X/lib
mkdir -p "$XL/Exp VM" $X/out
# the snapshot tool of tests/test_disk_snap.sh: writes into a VM's current image
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -Itests -o $X/snapt tests/test_disk_snap.c \
    src/disk/disk_vdi.c src/disk/disk_vbox.c src/disk/disk_snap.c src/disk/disk_snap_ops.c src/disk/vdi_diff.c src/disk/disk_resize.c \
    src/disk/disk_vhd.c src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/disk_chain.c \
    src/core/vslop_config.c src/core/log.c src/core/term_filter.c
D="$XL/Exp VM"
cp "$L/Fmt raw/f6-disk1.vdi" "$D/v.vdi"   # a VDI vslop wrote (with its UUIDs): raw.img
cp $FX/raw3m.img "$D/r.img"
cp $FX/raw3m.img $X/m1   # what v.vdi holds
printf 'format = 2\nname = Exp \302\2332J VM <&>\nos = linux\nm = 640\nsmp = 2\nhda = v.vdi\nhd-bus = nvme\ndisk = r.img,bus=ahci\ndisk = none.iso,media=cdrom\nnic = user,model=virtio\nusb = 1\nuuid = 11111111-2222-4333-8444-555555555555\n' >"$D/vm.cfg"
$V snapshot --library $XL "Exp VM" take one >$X/x.txt 2>&1 && grep -q "^name" "$D/snapshots.cfg" || { cat $X/x.txt; fail "the snapshot before the export"; }
(cd $X && ASAN_OPTIONS=detect_leaks=0 ./snapt write "lib/Exp VM" m1 5 >x.txt 2>&1) || { cat $X/x.txt; fail "writes after the snapshot"; }
cmp -s $X/m1 $FX/raw3m.img && fail "the writes changed nothing"
# --dry-run: the summary, no file; a TPM's state does not travel
printf 'tpm = tpm.bin\n' >>"$D/vm.cfg"
$V export "exp vm" $X/out/e.ova --dry-run --library $XL >$X/x.txt 2>&1 || { cat $X/x.txt; fail "export --dry-run"; }
[ ! -e $X/out/e.ova ] && grep -q "^Would export" $X/x.txt && grep -q "qemu-img convert" $X/x.txt && grep -q "VBoxManage clonemedium" $X/x.txt &&
    grep -q "TPM" $X/x.txt && grep -q "BitLocker" $X/x.txt || { cat $X/x.txt; fail "export --dry-run's summary"; }
if grep -q "$(printf '\302\233')" $X/x.txt; then fail "a terminal escape of the VM's name reached the terminal"; fi
# the export
$V export "exp vm" $X/out/e.ova --library $XL >$X/x.txt 2>&1 || { cat $X/x.txt; fail "export"; }
grep -q "exporting e-disk1.vmdk: .* of .* ([0-9]*%)" $X/x.txt && grep -q "^Exported" $X/x.txt || { cat $X/x.txt; fail "export's output"; }
[ -z "$(ls -A $X/out | grep -v '^e.ova$')" ] || { ls -la $X/out; fail "export left a file beside the appliance"; }
python3 -I - $X/out/e.ova $X/pkg <<'EOF' || fail "the package's layout"
import hashlib, os, sys, tarfile
t = tarfile.open(sys.argv[1])
names = t.getnames()
assert names == ["e.ovf", "e.mf", "e-disk1.vmdk", "e-disk2.vmdk"], names
os.makedirs(sys.argv[2])
mf = {}
for m in t.getmembers():
    assert m.isfile() and m.mode == 0o644, m
    data = t.extractfile(m).read()
    open(os.path.join(sys.argv[2], m.name), "wb").write(data)
    mf[m.name] = hashlib.sha256(data).hexdigest()
lines = t.extractfile("e.mf").read().decode().splitlines()
assert lines == ["SHA256(%s)= %s" % (n, mf[n]) for n in names if n != "e.mf"], lines
ovf = t.extractfile("e.ovf").read().decode()
assert "\x9b" not in ovf and "Exp ?2J VM &lt;&amp;&gt;" in ovf, ovf
EOF
if [ -n "$QEMU" ]; then
    for k in 1 2; do qemu-img check -q $X/pkg/e-disk$k.vmdk || fail "qemu-img check e-disk$k.vmdk"; done
    qemu-img compare -q -f vmdk -F raw $X/pkg/e-disk1.vmdk $X/m1 || fail "e-disk1.vmdk is not the VDI's current state"
    qemu-img compare -q -f vmdk -F raw $X/pkg/e-disk2.vmdk $FX/raw3m.img || fail "e-disk2.vmdk is not the raw disk"
fi
# imported again: the same disks and settings
$V import $X/out/e.ova --library $X/lib2 >$X/x.txt 2>&1 || { cat $X/x.txt; fail "import of the exported appliance"; }
E=$(ls -d $X/lib2/*/ | head -n 1)
python3 -I - "$E" $X/m1 $FX/raw3m.img <<'EOF' || fail "the imported disks differ from the exported VM's"
import struct, sys
def vdi(p):
    d = open(p, "rb").read()
    off_map, off_data = struct.unpack_from("<II", d, 0x154)
    size, bs, extra, nb = struct.unpack_from("<QIII", d, 0x170)
    out = bytearray(size)
    for i in range(nb):
        e = struct.unpack_from("<I", d, off_map + 4 * i)[0]
        if e < 0xFFFFFFFE:
            at = off_data + e * (bs + extra) + extra
            n = min(bs, size - i * bs)
            out[i * bs:i * bs + n] = d[at:at + n]
    return bytes(out)
for k, want in ((1, sys.argv[2]), (2, sys.argv[3])):
    got, w = vdi("%s/e-disk%d.vdi" % (sys.argv[1], k)), open(want, "rb").read()
    assert got == w, (k, len(got), len(w))
EOF
for want in "^m = 640$" "^smp = 2$" "^icon = linux$" "^hda = e-disk1.vdi$" "^hd-bus = nvme$" "^disk = bus=ahci,file=e-disk2.vdi$" "^net = user" "^usb$"; do
    grep -q "$want" "$E/vm.cfg" || { cat "$E/vm.cfg"; fail "the imported vm.cfg has no line $want"; }
done
# refusals
$V export "exp vm" $X/out/e.ova --library $XL >$X/x.txt 2>&1 && fail "an existing appliance was replaced without --force"
grep -q "exists already (--force replaces it)" $X/x.txt || { cat $X/x.txt; fail "the existing file's message"; }
: >$X/out/old.ova
$V export "exp vm" $X/out/old.ova --force --library $XL >$X/x.txt 2>&1 && [ "$(tar tf $X/out/old.ova | head -n 1)" = old.ovf ] || { cat $X/x.txt; fail "--force"; }
$V export "exp vm" $X/out/e.tar --library $XL >$X/x.txt 2>&1 && fail "a name without .ova was taken"
grep -q "must end in .ova" $X/x.txt || { cat $X/x.txt; fail "the .ova message"; }
sleep 60 & SP=$!
python3 -I -c 'import sys; s=open("/proc/%s/stat" % sys.argv[1]).read(); print(sys.argv[1], s[s.rindex(")") + 2:].split()[19])' $SP >"$D/running.pid"
$V export "exp vm" $X/out/r.ova --library $XL >$X/x.txt 2>&1 && { kill $SP; fail "a running VM was exported"; }
kill $SP; wait $SP 2>/dev/null || true; rm -f "$D/running.pid"
grep -q "shut it down first" $X/x.txt && [ ! -e $X/out/r.ova ] || { cat $X/x.txt; fail "the running VM's refusal"; }
mv "$D/r.img" $X/r.img   # the base of a snapshot image gone: refused when the plan opens the disks
$V export "exp vm" $X/out/g.ova --library $XL >$X/x.txt 2>&1 && fail "a VM with a disk gone was exported"
mv $X/r.img "$D/r.img"
grep -q "r.img cannot be opened" $X/x.txt && [ -z "$(ls -A $X/out | grep -v -e '^e.ova$' -e '^old.ova$')" ] || { cat $X/x.txt; ls -la $X/out; fail "a failed export left files"; }
mkdir -p "$XL/Miss"
printf 'format = 2\nname = Miss\nhda = gone.img\n' >"$XL/Miss/vm.cfg"
$V export miss $X/out/m.ova --library $XL >$X/x.txt 2>&1 && fail "a VM whose disk is missing was exported"
grep -q "the disk .*gone.img is missing; nothing was written" $X/x.txt && [ ! -e $X/out/m.ova ] && [ ! -e $X/out/.m.ova.part ] || { cat $X/x.txt; fail "the missing disk's refusal"; }
# a VHD and a VHDX under a snapshot (differencing files): their current state
if command -v qemu-img >/dev/null; then
    for fm in vhd:vpc:vpc vhdx:vhdx:vhdx; do
        x=${fm%%:*}; q=${fm##*:}; VD="$XL/Img $x"
        rm -rf "$VD" $X/pkg2; mkdir -p "$VD" $X/pkg2
        opt=""; [ $x = vhd ] && opt="-o subformat=dynamic,force_size=on"
        qemu-img convert -f raw -O $q $opt $FX/raw3m.img "$VD/d.$x"
        cp $FX/raw3m.img $X/m2
        printf 'format = 2\nname = Img %s\nm = 64\nhda = d.%s\n' $x $x >"$VD/vm.cfg"
        $V snapshot --library $XL "Img $x" take one >$X/x.txt 2>&1 || { cat $X/x.txt; fail "the $x snapshot before the export"; }
        (cd $X && ASAN_OPTIONS=detect_leaks=0 ./snapt write "lib/Img $x" m2 9 >x.txt 2>&1) || { cat $X/x.txt; fail "writes after the $x snapshot"; }
        $V export "Img $x" $X/out/i.ova --force --library $XL >$X/x.txt 2>&1 || { cat $X/x.txt; fail "export of a $x"; }
        grep -q "qemu-img convert -p -f $q " $X/x.txt || { cat $X/x.txt; fail "the $x conversion command"; }
        tar xf $X/out/i.ova -C $X/pkg2
        qemu-img compare -q -f vmdk -F raw $X/pkg2/i-disk1.vmdk $X/m2 || fail "the exported $x is not its current state"
        rm -f $X/out/i.ova
    done
    vx="VHD and VHDX under a snapshot (their current state), "
fi
# the HCS engine: the VHD made from vm.cfg's image is the VM's disk
VD="$XL/Hcs VM"; mkdir -p "$VD"
cp $FX/raw3m.img "$VD/h.img"; printf 'format = 2\nname = Hcs VM\nengine = hcs\nm = 64\nhda = h.img\n' >"$VD/vm.cfg"
$V export "Hcs VM" $X/out/h.ova --dry-run --library $XL >$X/x.txt 2>&1 && grep -q "h.img (ahci)" $X/x.txt && grep -q "UEFI, Secure Boot" $X/x.txt ||
    { cat $X/x.txt; fail "an HCS VM not converted yet"; }
cp $FX/raw3m.img "$VD/h.vhd"
$V export "Hcs VM" $X/out/h.ova --dry-run --library $XL >$X/x.txt 2>&1 && grep -q "h.vhd (ahci)" $X/x.txt && grep -q "made from vm.cfg's" $X/x.txt ||
    { cat $X/x.txt; fail "an HCS VM's VHD"; }
rm -rf "$VD"
msg="$msg; build/vslop export: a VDI under a snapshot (its current state) on NVMe + raw on SATA, ${vx:-}an HCS VM's own VHD, package order/manifest/escaping, imported back identical, --dry-run, --force, refusals (running, exists, not .ova, a disk or a snapshot base gone: nothing left)"
[ -n "$QEMU" ] && msg="$msg, VMDKs checked with qemu-img check/compare"

# ---- 4. KVM: the imported appliance boots
if [ "${VSLOP_OVA_KVM:-1}" != 0 ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    head -c 2097152 /dev/zero >$P/boot.img
    dd if=tests/bootdemo.img of=$P/boot.img conv=notrunc status=none
    $MK $P/boot.ova --disk $P/boot.img --name "Boot Demo" --style vmware --os otherGuest --mem 16 --cpus 1 --controller ide
    $V import $P/boot.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "import of the boot demo"; }
    (cd "$L/Boot Demo" && timeout 60 ../../../../$V -config vm.cfg -display none -keys 'ABC\e' -timeout 40 -expect 'vslop test OK' </dev/null) >$B/boot.txt 2>&1 ||
        { cat $B/boot.txt; fail "the imported VM did not boot"; }
    rm -f $P/boot2.ova
    $V export "Boot Demo" $P/boot2.ova --library $L >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "export of the boot demo"; }
    $V import $P/boot2.ova --library $B/lib3 >$B/imp.txt 2>&1 || { cat $B/imp.txt; fail "import of the exported boot demo"; }
    (cd "$B/lib3/Boot Demo" && timeout 60 ../../../../$V -config vm.cfg -display none -keys 'ABC\e' -timeout 40 -expect 'vslop test OK' </dev/null) >$B/boot.txt 2>&1 ||
        { cat $B/boot.txt; fail "the exported and imported VM did not boot"; }
    msg="$msg; KVM: an imported streamOptimized VMDK boots, and again after export + import"
fi
echo "$msg"
