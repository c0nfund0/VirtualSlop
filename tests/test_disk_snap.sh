#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_resize.* src/disk/disk_snap.* src/disk/disk_chain.* src/bios/bios_disk.c src/disk/disk_snap_ops.c src/disk/linked_clones.h src/disk/vdi_diff.* src/disk/disk_vdi.* src/disk/disk_vhd.* src/disk/disk_vhdx.* src/core/vslop_config.*
# Disk snapshots of a powered-off VM (vslop -snapshot; src/disk/disk_snap*.c,
# vdi_diff.c), no hypervisor: tests/test_disk_snap.c runs the same code as
# vslop on real files.
#  1. raw base: take, random writes and TRIMs, take, restore, restore with
#     -keep, delete a leaf, a current one (merge) and the first one (merge
#     into the raw base); every state read back against a model file; the
#     base ends byte-identical to the last state, Snapshots/ empty.
#  2. VDI base (qemu-img's, and an empty one from vslop -create NAME.vdi):
#     the same, then qemu-img check and compare.
#  3. crash safety: take, restore, restore -keep and delete each stopped
#     before every one of their file changes; each time the VM's current
#     state must read as before (or, for restore, as the snapshot), repair
#     must finish, no stray file may stay, and deleting every snapshot
#     afterwards must leave the base equal to the current state.
#  4. safety: a frozen base opened directly gets its writes in memory; a
#     changed raw base and a missing image are refused; a running VM (its
#     image locked) refuses every operation; -compact refuses a frozen base;
#     an empty or missing VM folder is refused with exit status 1. Format 2
#     (0.5): a raw base's identity is its SHA-256 - a byte-identical copy of
#     the VM folder with new file times and a time-only change pass, one
#     changed byte in the middle (with a new time) is refused; a legacy
#     format 1 file keeps the old time check.
#  4b. a VM folder whose snapshots.cfg names files outside it (SECURITY.md
#     AUD-02, AUD-03) is refused, by -hda and by the operations; a disk
#     vm.cfg names outside the folder (imported in place) still works.
#  5. snapshots.cfg as untrusted input: damaged files refused, every good
#     one written back identically.
#  6. live snapshots (0.3): a new top pushed on a running disk, the disk
#     switched to another chain, refusals that change nothing.
#  7. live snapshots through dsnap_live(): take/restore with a stand-in
#     state, refusals, every file change of a live take and restore crashed.
#  8. linked clones' records.
#  9. detach-disk (0.7): a disk with snapshots taken out of vm.cfg - kept
#     set aside (the other disk restores, takes, deletes; the file reads
#     back; the disk merged later), merged (its file ends as its last
#     state, the other disk's snapshots stay), the last disk merged (every
#     snapshot goes), refusals, and every file change of a merge crashed.
# 10. combine (0.7): chains of 1, 2 and 5 snapshots into one image each,
#     byte-identical to the chain; the progress line; refusals; a failed
#     write; a crash before every file change.
# 11. combine and detach-disk together: a disk set aside merged by combine
#     (raw and VDI), one mid-merge finished first at every crash point of
#     the merge, every crash point of a combine with a disk set aside, one
#     outside the folder refused, damaged pending values not misread; the
#     progress line of detach-disk merge.
set -e
cd "$(dirname "$0")/.."
TIDY="build/disk-snap-test"; . tests/tidy.sh
B=build/disk-snap-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -Itests -o $B/t tests/test_disk_snap.c \
    src/disk/disk_vdi.c src/disk/disk_vbox.c src/disk/disk_snap.c src/disk/disk_snap_ops.c src/disk/vdi_diff.c src/disk/disk_resize.c src/disk/disk_vhd.c \
    src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/disk_chain.c \
    src/core/vslop_config.c src/core/log.c src/core/term_filter.c
export ASAN_OPTIONS=detect_leaks=0
T=$(pwd)/$B/t
DIR=$(pwd)
cd $B
fail() { echo "FAIL: disk snapshots: $*"; exit 1; }
q() { "$@" >>log 2>&1 || { tail -n 20 log; fail "$*"; }; }
qn() { if "$@" >>log 2>&1; then tail -n 20 log; fail "should have been refused: $*"; fi; }
# Import in place: startup checks for a saved state even on a .vbox VM.
mkdir imported
printf 'hda = DEV.vbox\n' >imported/vm.cfg
q $T cold imported/vm.cfg
printf 'format = 2\ndisk = DEV.vbox,bus=ahci\n' >imported/vm.cfg
q $T cold imported/vm.cfg
qn $T snap imported take forbidden
grep -q 'is a VirtualBox VM' log || fail ".vbox snapshot refusal"
mkdir imported/Snapshots
marker=imported/Snapshots/resume-1-{11111111-2222-3333-4444-555555555555}.state
touch "$marker"
qn $T cold imported/vm.cfg
grep -q 'cannot use vslop snapshots or saved state' log && [ -f "$marker" ] || fail ".vbox interrupted resume"
mkvm() {   # mkvm DIR raw|vdi|created|vhd|vhdx (created: an empty disk.vdi from vslop -create)
    rm -rf $1; mkdir -p $1
    head -c 8M /dev/urandom >$1/base.raw
    if [ $2 = created ]; then truncate -s 0 $1/base.raw; truncate -s 8M $1/base.raw; q $T create $1/disk.vdi 8; D=disk.vdi
    elif [ $2 = vdi ]; then qemu-img convert -f raw -O vdi $1/base.raw $1/disk.vdi; D=disk.vdi
    elif [ $2 = vhd ]; then qemu-img convert -f raw -O vpc -o subformat=dynamic,force_size=on $1/base.raw $1/disk.vhd; D=disk.vhd
    elif [ $2 = vhdx ]; then qemu-img convert -f raw -O vhdx $1/base.raw $1/disk.vhdx; D=disk.vhdx
    else cp $1/base.raw $1/disk.img; D=disk.img; fi
    printf 'format = 2\nname = t\ndisk = %s,bus=ahci\ndisk = cd.iso,media=cdrom\n' $D >$1/vm.cfg
    cp $1/base.raw $1/m0; rm $1/base.raw
}
mkvm mixed raw
q $T snap mixed take first
printf 'disk = DEV.vbox,bus=ahci\n' >>mixed/vm.cfg
: >log
qn $T cold mixed/vm.cfg
grep -q 'cannot use vslop snapshots or saved state' log || fail ".vbox with snapshots.cfg"
names() { sed -n 's/^name = //p' $1/snapshots.cfg 2>/dev/null; }
delete_all() {   # every snapshot, leaves first: the base must end as the current state
    for round in 1 2 3 4 5 6 7 8; do
        [ -f $1/snapshots.cfg ] || break
        for nm in $(names $1); do $T snap $1 delete "$nm" >>log 2>&1 || true; done
    done
    [ ! -f $1/snapshots.cfg ] || fail "snapshots left in $1"
    [ -z "$(ls $1/Snapshots 2>/dev/null)" ] || fail "files left in $1/Snapshots: $(ls $1/Snapshots)"
}

# ---------------------------------------------------------------- 1, 2
for kind in raw vdi created vhd vhdx; do
    [ $kind != raw ] && ! command -v qemu-img >/dev/null && { echo "note: no qemu-img, $kind base skipped"; continue; }
    V=vm-$kind
    mkvm $V $kind
    q $T snap $V take S1 -note 'first\nsecond line'
    case $kind in vhd|vhdx)   # its snapshot images are of its format, and nothing else
        [ "$(ls $V/Snapshots | sed 's/.*\.//' | sort -u)" = $kind ] || fail "$kind: snapshot images $(ls $V/Snapshots)";;
    esac
    # the format written: 2 only when a raw base carries a content hash;
    # a VDI-only tree stays format 1, so a 0.4 vslop reads it unchanged
    if [ $kind = raw ]; then
        grep -q '^format = 2' $V/snapshots.cfg || fail "raw tree is not format 2"
        awk -F, '/^image = / && NF != 8 {exit 1}' $V/snapshots.cfg || fail "raw: an image line without the hash field"
        grep -qE '^image = 1,0,raw,\{[^}]*\},[0-9]+,[0-9]+,[0-9a-f]{64},' $V/snapshots.cfg || fail "raw: the base has no content hash"
        q $T tree $V/snapshots.cfg                     # format 2 round-trips
    else
        grep -q '^format = 1' $V/snapshots.cfg || fail "VDI-only tree is not format 1"
        awk -F, '/^image = / && NF != 7 {exit 1}' $V/snapshots.cfg || fail "VDI-only: an image line with a hash field"
        q $T tree $V/snapshots.cfg                     # re-reads as 0.4 does, round-trips
    fi
    cp $V/m0 $V/m1; q $T write $V $V/m1 1
    q $T snap $V take S2
    cp $V/m1 $V/m2; q $T write $V $V/m2 2; q $T read $V $V/m2
    q $T snap $V restore S1; q $T read $V $V/m0
    cp $V/m0 $V/m3; q $T write $V $V/m3 3
    q $T snap $V restore S2 -keep B; q $T read $V $V/m1
    q $T snap $V restore B; q $T read $V $V/m3
    qn $T snap $V take S1                         # a name twice
    qn $T snap $V delete S1                       # two branches on it
    q $T snap $V delete S2; q $T read $V $V/m3    # a leaf
    q $T snap $V delete B; q $T read $V $V/m3     # the current one: merged
    q $T snap $V list -files
    q $T snap $V delete S1; q $T read $V $V/m3    # the first: merged into the base
    [ ! -f $V/snapshots.cfg ] || fail "$kind: snapshots.cfg left"
    if [ $kind = raw ]; then cmp $V/disk.img $V/m3 || fail "raw base differs from the last state"
    elif [ $kind = vhd ] || [ $kind = vhdx ]; then
        F=vpc; [ $kind = vhdx ] && { F=vhdx; qemu-img check -q -f vhdx $V/disk.vhdx || fail "qemu-img check of the merged VHDX"; }
        qemu-img compare -q -f $F -F raw $V/disk.$kind $V/m3 || fail "qemu-img compare of the merged $kind"
    else
        qemu-img check -q -f vdi $V/disk.vdi || fail "qemu-img check of the merged VDI"
        qemu-img compare -q -f vdi -F raw $V/disk.vdi $V/m3 || fail "qemu-img compare of the merged VDI"
    fi
    [ -w $V/${D:-disk.img} ] || [ $kind != raw ] || fail "the base stayed read-only"
done
# vslop -create NAME.vdi (0.6.1): an empty dynamic VDI qemu-img reads as
# zeros, grown by -resize; refusals for a size out of range or a name taken
qemu-img compare -q -f vdi -F raw vm-created/disk.vdi vm-created/m3 || fail "the created VDI after its snapshots"
q $T resize vm-created/disk.vdi 64M
qemu-img check -q -f vdi vm-created/disk.vdi || fail "qemu-img check of the created VDI after -resize"
mkdir -p cr; q $T create cr/new.vdi 30720
[ "$(stat -c %s cr/new.vdi)" -lt 200000 ] || fail "a 30 GB VDI from -create is not small"
qemu-img info cr/new.vdi | grep -q "virtual size: 30 GiB" || fail "-create NAME.vdi: size"
qemu-img check -q cr/new.vdi || fail "-create NAME.vdi: qemu-img check"
qn $T create cr/new.vdi 8
qn $T create cr/zero.vdi 0
qn $T create cr/huge.vdi 99999999
[ ! -e cr/zero.vdi ] && [ ! -e cr/huge.vdi ] || fail "-create: a refused size left a file"
rm -rf cr

# ---------------------------------------------------------------- 3
# every file change of take, restore and delete crashed, on a raw base and
# (0.7.0) on VHD and VHDX bases, whose snapshot images are of their format
crashes=0
crash_case() {   # crash_case "OP ARGS" ACCEPT_MODELS...
    op=$1; shift
    rm -rf c; cp -a tpl c
    n=$($T -crash 0 snap c $op 2>>log | sed -n 's/^changes: //p')
    [ -n "$n" ] && [ "$n" -gt 0 ] || fail "no changes counted for $op"
    k=1
    while [ $k -le $n ]; do
        rm -rf c; cp -a tpl c
        set +e; $T -crash $k snap c $op >>log 2>&1; rc=$?; set -e
        [ $rc = 99 ] || fail "$ck $op: crash $k: exit $rc"
        ok=0; for m in "$@"; do $T read c tpl/$m >>log 2>&1 && ok=1; done
        [ $ok = 1 ] || fail "$ck $op: after a crash before change $k of $n the current state reads wrong"
        q $T snap c repair
        grep -q '^pending' c/snapshots.cfg 2>/dev/null && fail "$ck $op: crash $k: still pending after repair"
        ok=0; for m in "$@"; do $T read c tpl/$m >>log 2>&1 && ok=1 && cur=$m; done
        [ $ok = 1 ] || fail "$ck $op: crash $k: wrong after repair"
        for f in $(ls c/Snapshots); do grep -qF "Snapshots/$f" c/snapshots.cfg || fail "$ck $op: crash $k: stray file $f"; done
        delete_all c
        case $ck in
        raw) cmp c/disk.img tpl/$cur || fail "$op: crash $k: the base after deleting every snapshot" ;;
        *) $T read c tpl/$cur >>log 2>&1 || fail "$ck $op: crash $k: the base after deleting every snapshot"
           F=vpc; [ $ck = vhdx ] && F=vhdx
           qemu-img compare -q -f $F -F raw c/$D tpl/$cur || fail "$ck $op: crash $k: qemu-img compare of the base" ;;
        esac
        crashes=$((crashes + 1)); k=$((k + 1))
    done
}
for ck in raw vhd vhdx; do
    [ $ck != raw ] && ! command -v qemu-img >/dev/null && continue
    mkvm tpl $ck
    q $T snap tpl take S1
    cp tpl/m0 tpl/m1; q $T write tpl tpl/m1 11
    q $T snap tpl take S2
    cp tpl/m1 tpl/m2; q $T write tpl tpl/m2 12
    crash_case "take S3" m2
    crash_case "restore S1" m2 m0
    crash_case "restore S1 -keep K" m2 m0
    crash_case "delete S2" m2
    q $T snap tpl restore S1; q $T snap tpl delete S2
    crash_case "delete S1" m0
done

# ---------------------------------------------------------------- 4
mkvm s raw
q $T snap s take S1
cp s/m0 s/m1; q $T write s s/m1 21
[ "$($T open s/disk.img 2>>log)" = memory ] || fail "a frozen raw base opened for writing"
[ "$($T open "$($T current s 2>/dev/null)" 2>>log)" = file ] || fail "the current image is not writable"
# format 2 (0.5): the raw base's identity is its content hash, so a VM folder
# copied byte-identically with new file times still works, and a time-only
# change on the file itself is fine; a real byte change - one byte in the
# middle, with a new time - is refused
rm -rf s-copy; cp -r s s-copy; find s-copy -exec touch {} +
q $T read s-copy s/m1                             # the copied folder, new times
chmod u+w s/disk.img; touch -d '2001-01-01' s/disk.img; chmod a-w s/disk.img
q $T read s s/m1                                  # only the time changed: still fine
# (the disk is random bytes: write X, or Y where X is there already - 1 run in 256)
nb=X; [ "$(dd if=s/disk.img bs=1 skip=4194304 count=1 2>/dev/null)" = X ] && nb=Y
chmod u+w s/disk.img; printf '%s' $nb | dd of=s/disk.img bs=1 seek=4194304 conv=notrunc 2>/dev/null; touch -d '2001-01-01' s/disk.img; chmod a-w s/disk.img
qn $T read s s/m1                                 # one byte in the middle changed
grep -q "contents differ from the recorded hash" log || fail "no message for a changed base"
rm -rf s-copy
# legacy format 1: the old size+time check, unchanged - a time-only change
# on a file without a hash is still refused
mkvm s1f raw; q $T snap s1f take S1
cp s1f/m0 s1f/m1; q $T write s1f s1f/m1 22
sed -i 's/^format = 2$/format = 1/; s/^\(image = [0-9]*,[0-9]*,[a-z]*,{[^}]*},[0-9]*,[0-9]*\),[0-9a-f-]*,/\1,/' s1f/snapshots.cfg
q $T tree s1f/snapshots.cfg                       # format 1 still reads
chmod u+w s1f/disk.img; touch -d '2001-01-01' s1f/disk.img; chmod a-w s1f/disk.img
qn $T read s1f s1f/m1
grep -q "has been written since the snapshot" log || fail "legacy format 1: no message for a changed base"
mkvm s raw; q $T snap s take S1
mv "$($T current s 2>/dev/null)" s/gone.vdi
qn $T read s s/m0
grep -q "is missing" log || fail "no message for a missing image"
mkvm s raw; q $T snap s take S1
cur=$($T current s 2>/dev/null)
( flock -x 9; : >s.locked; i=0; while [ ! -e s.unlock ] && [ $i -lt 600 ]; do sleep 0.1; i=$((i+1)); done ) 9<"$cur" &   # held until told, however slow the host
i=0; while [ ! -e s.locked ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done
qn $T snap s take S2
: >s.unlock
grep -q "the VM is running" log || fail "no message for a VM that runs"
wait
# no VM, or a folder that is not there: refused with a message and exit
# status 1, never through die() (on Windows a message box nobody sees when
# vslop-manager runs the command; the test's die() exits 3)
for vm in "" " " nothere nothere/vm.cfg; do
    : >log; rc=0; $T snap "$vm" list >>log 2>&1 || rc=$?
    [ $rc = 1 ] || { cat log; fail "snapshot of VM '$vm': exit $rc, not a refusal"; }
done
: >log; $T snap "" take S1 >>log 2>&1 || true
grep -q "no VM given" log || fail "no message for an empty VM folder"
: >log; $T snap nothere list >>log 2>&1 || true
grep -q "cannot open nothere/vm.cfg" log || fail "no message for a missing VM folder"
if [ -x ../vslop ]; then
    : >log; rc=0; timeout 20 ../vslop -snapshot "" list >>log 2>&1 </dev/null || rc=$?
    [ $rc = 1 ] && grep -q "no VM given" log || fail "vslop -snapshot \"\": exit $rc"
fi
if [ -x ../vslop ]; then
    qn ../vslop -compact s/disk.img
    q ../vslop -snapshot s list
fi
mkvm s vdi 2>/dev/null && command -v qemu-img >/dev/null && {
    q $T snap s take S1
    [ "$($T open s/disk.vdi 2>>log)" = memory ] || fail "a frozen VDI base opened for writing"
}

# ---------------------------------------------------------------- 4b
# AUD-02/AUD-03: a VM folder (from anywhere) whose snapshots.cfg names a
# file outside it. The "secret" is the size of the disk, so that before the
# fix the guest read it as the raw base.
head -c 8M /dev/zero >secret; printf 'SECRET-KEY' | dd of=secret conv=notrunc 2>/dev/null; chmod 600 secret
SEC=$(pwd)/secret
mkvm a raw; q $T snap a take S1
cur=$($T current a 2>/dev/null)
sed -i "s|disk.img|$SEC|g; s|^\(image = 1,0,raw,{[^}]*},[0-9]*\),[0-9]*,|\1,0,|" a/snapshots.cfg   # base + disk line: the secret, no time check
: >log; qn $T open "$cur"                                     # -hda Snapshots/{..}.vdi
grep -q "outside the VM's folder" log || fail "a raw base outside the folder (snapshots.cfg) was not refused by name"
: >log; qn $T snap a restore S1                               # vm.cfg names disk.img, not the secret
grep -q "outside the VM's folder and not one of vm.cfg's disks" log || fail "snapshot ops followed snapshots.cfg out of the folder"
[ "$(stat -c %a secret)" = 600 ] || fail "the secret's permissions were changed"
# an extra raw entry (not a disk's base) that the child's header points at
mkvm a raw; q $T snap a take S1
cur=$($T current a 2>/dev/null)
X='{99999999-2222-4333-8444-555555555555}'
python3 - "$cur" <<'PY'
import sys
p = sys.argv[1]
f = open(p, "r+b"); f.seek(0x1A8)
u = bytes.fromhex("99999999222243338444555555555555")
f.write(u[3::-1] + u[5:3:-1] + u[7:5:-1] + u[8:]); f.close()
PY
sed -i "s|^current|image = 9,0,raw,$X,0,0,-,$SEC\ncurrent|" a/snapshots.cfg
: >log; qn $T open "$cur"
qn $T snap a list
grep -q "a raw image must be one of the 'disk' lines" log || fail "an extra raw entry was not refused"
# a link out of the folder: the base named relatively, a link to the secret
mkvm a raw; q $T snap a take S1
cur=$($T current a 2>/dev/null)
chmod u+w a/disk.img; rm a/disk.img; ln -s "$SEC" a/disk.img
: >log; qn $T open "$cur"
grep -q "outside the VM's folder" log || fail "a link out of the folder was followed"
# the Snapshots folder itself a link that leads out (with SEC-015): nothing
# is written, resumed or deleted through it
mkvm a raw; rm -rf elsewhere; mkdir elsewhere; ln -s ../elsewhere a/Snapshots
: >log; qn $T snap a take S1
grep -q "leads out of the VM's folder" log && [ -z "$(ls elsewhere)" ] && [ ! -e a/snapshots.cfg ] ||
    fail "a snapshot was taken through a link out of the folder"
R='elsewhere/resume-1-{11111111-2222-3333-4444-555555555555}.state'
touch "$R"
: >log; qn $T cold a/vm.cfg
grep -q "leads out of the VM's folder" log && [ -f "$R" ] || fail "a saved state was used through a link out of the folder"
rm -rf elsewhere
# ... and a link that stays inside is fine
mkvm a raw; mkdir a/snapdir; ln -s snapdir a/Snapshots
q $T snap a take S1; q $T snap a list
# a snapshot image named by any other path than Snapshots/{UUID}.vdi
mkvm a raw; q $T snap a take S1
sed -i "s|,Snapshots/{|,../a/Snapshots/{|" a/snapshots.cfg
: >log; qn $T snap a list
grep -q "a snapshot image is Snapshots/{its UUID}.vdi" log || fail "a snapshot image outside Snapshots/ was accepted"
# the legitimate case: vm.cfg names a disk outside the folder ("in place")
rm -rf out ip; mkdir -p out ip
head -c 8M /dev/urandom >out/base.img; cp out/base.img ip/m0
printf 'format = 2\nname = t\ndisk = %s,bus=ahci\n' "$(pwd)/out/base.img" >ip/vm.cfg
q $T snap ip take S1
cp ip/m0 ip/m1; q $T write ip ip/m1 31; q $T read ip ip/m1
q $T snap ip take S2; q $T snap ip restore S1; q $T read ip ip/m0
q $T snap ip delete S2
# that frozen base given to another VM (-hda): refused at start, naming the
# VM whose snapshot froze it (the library: VSLOP_LIBRARY), not opened for
# the guest to get write errors; read-only (-drive FILE,ro) it still works
DEMO=$DIR/tests/bootdemo.img   # absolute: build may be a link
if [ -x ../vslop ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    : >log; rc=0
    VSLOP_LIBRARY=$(pwd) timeout 30 ../vslop -hda out/base.img -fda "$DEMO" -boot a -m 16 -timeout 10 \
        </dev/null >>log 2>&1 || rc=$?
    [ $rc != 0 ] && grep -q 'out/base.img belongs to a snapshot of VM "t"' log || { cat log; fail "-hda on another VM's frozen base: exit $rc"; }
    : >log
    VSLOP_LIBRARY=$(pwd) timeout 30 ../vslop -drive out/base.img,ro -fda "$DEMO" -boot a -m 16 \
        -keys 'hi\e' -expect 'vslop test OK' -timeout 20 </dev/null >>log 2>&1 || { cat log; fail "-drive FILE,ro on a frozen base"; }
    : >log; rc=0   # outside the library: the warning (with its hint), as before
    VSLOP_LIBRARY=$(pwd)/out timeout 30 ../vslop -hda out/base.img -fda "$DEMO" -boot a -m 16 \
        -keys 'hi\e' -expect 'vslop test OK' -timeout 20 </dev/null >>log 2>&1 || rc=$?
    grep -q "READ-ONLY" log && grep -q "start the VM it belongs to" log || { cat log; fail "the read-only warning's hint"; }
    # vm.cfg names the disk through a linked folder: refused by either name
    mkdir ip2; ln -s out lnk; cp out/base.img out/two.img; chmod u+w out/two.img
    printf 'format = 2\nname = u\ndisk = %s,bus=ahci\n' "$(pwd)/lnk/two.img" >ip2/vm.cfg
    q $T snap ip2 take S1
    for f in out lnk; do
        : >log; rc=0
        VSLOP_LIBRARY=$(pwd) timeout 30 ../vslop -hda $f/two.img -fda "$DEMO" -boot a -m 16 -timeout 10 </dev/null >>log 2>&1 || rc=$?
        [ $rc != 0 ] && grep -q "$f/two.img belongs to a snapshot of VM \"u\"" log || { cat log; fail "a frozen base in a linked folder, given as $f/two.img: exit $rc"; }
    done
    q $T snap ip2 delete S1; rm -rf ip2 lnk
    frozen_checked=", another VM's frozen base refused at start"
fi
q $T snap ip delete S1; q $T read ip ip/m0
[ ! -f ip/snapshots.cfg ] || fail "in place: snapshots left"

# ---------------------------------------------------------------- 5
U='{11111111-2222-4333-8444-555555555555}'
W='{11111111-2222-4333-8444-666666666666}'
good() { printf 'format = 1\ndisk = d.img\nimage = 1,0,raw,%s,10,0,d.img\nimage = 2,1,vdi,%s,0,0,Snapshots/%s.vdi\ncurrent = 1\ntop = 2\n\nsnapshot = 1\nparent = 0\nname = "  spaced  "\nnote = a\nnote = " "\nnote = b\nimages = 1\n' $U $W $W; }
good >g.cfg; q $T tree g.cfg
bad() { printf "$1" >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: $2"; fi; }
bad '' "an empty file"
bad 'disk = d.img\n' "no format line"
bad 'format = 3\n' "a newer format"
# format 2 (0.5): the 8th field of an image line - a raw base's content hash
H64=$(printf 'abcdef0123456789%.0s' 1 2 3 4)      # 64 lowercase hex
HU64=$(printf '%s' "$H64" | tr 'a-f' 'A-F')
HZ64=$(printf 'g%.0s' $(seq 64))
good2() { printf 'format = 2\ndisk = d.img\nimage = 1,0,raw,%s,10,0,%s,d.img\nimage = 2,1,vdi,%s,0,0,-,Snapshots/%s.vdi\ncurrent = 1\ntop = 2\n\nsnapshot = 1\nparent = 0\nname = "  spaced  "\nnote = a\nnote = " "\nnote = b\nimages = 1\n' $U $H64 $W $W; }
good2 >g2.cfg; q $T tree g2.cfg                   # format 2 with a hash round-trips
good3() { printf 'format = 2\ndisk = d.img\nimage = 1,0,raw,%s,10,0,-,d.img\ntop = 1\n' $U; }
good3 >g3.cfg; q $T tree g3.cfg                   # "-": no hash (a format-1 base carried over, or pending)
bad "format = 2\ndisk = d.img\nimage = 1,0,raw,$U,10,0,d.img\ntop = 1\n" "format 2 without the hash field"
bad "format = 2\ndisk = d.img\nimage = 1,0,raw,$U,10,0,0123,d.img\ntop = 1\n" "a short hash"
bad "format = 2\ndisk = d.img\nimage = 1,0,raw,$U,10,0,$HU64,d.img\ntop = 1\n" "an uppercase hash"
bad "format = 2\ndisk = d.img\nimage = 1,0,raw,$U,10,0,$HZ64,d.img\ntop = 1\n" "a non-hex hash"
bad "format = 2\ndisk = d.img\nimage = 1,0,raw,$U,10,0,$H64,d.img\nimage = 2,1,vdi,$W,0,0,$H64,e\ntop = 2\n" "a vdi image with a hash"
# SHA-256 known-answer tests (FIPS 180-4 vectors) and agreement with sha256sum
printf 'abc' >kat3; [ "$($T hash kat3)" = ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad ] || fail "SHA-256 KAT: abc"
: >kat0; [ "$($T hash kat0)" = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 ] || fail "SHA-256 KAT: empty"
printf 'abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq' >kat448
[ "$($T hash kat448)" = 248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1 ] || fail "SHA-256 KAT: 448-bit"
head -c 5000000 /dev/urandom >katr
[ "$($T hash katr)" = "$(sha256sum katr | cut -d' ' -f1)" ] || fail "SHA-256 vs sha256sum"
rm -f kat3 kat0 kat448 katr
bad 'format = 1\ndisk = d.img\nimage = 1,0,raw,{x},10,0,d.img\ntop = 1\n' "a bad UUID"
bad "format = 1\ndisk = d.img\nimage = 1,2,raw,$U,0,0,d.img\nimage = 2,1,vdi,$W,0,0,e\ntop = 1\n" "a loop"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 1,0,raw,$W,0,0,d.img\ntop = 1\n" "an id twice"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,1,vdi,$U,0,0,e\ntop = 2\n" "a UUID twice"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,other.img\ntop = 1\n" "a chain not on its disk"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,1,vdi,$W,0,0,/etc/passwd\ntop = 2\n" "a snapshot image outside Snapshots/"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,0,raw,$W,0,0,/etc/passwd\ntop = 1\n" "a raw image that is no disk's"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,1,vdi,$W,0,0,e\ncurrent = 1\ntop = 2\nsnapshot = 1\nparent = 0\nname = a\nimages = 2\n" "a snapshot holding the current image"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,1,vdi,$W,0,0,e\ncurrent = 1\ntop = 2\nsnapshot = 1\nparent = 1\nname = a\nimages = 1\n" "a snapshot its own parent"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,1,vdi,$W,0,0,e\ncurrent = 1\ntop = 2\nsnapshot = 1\nparent = 0\nimages = 1\n" "no name"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\nimage = 2,1,vdi,$W,0,0,e\ncurrent = 1\ntop = 2\nsnapshot = 1\nparent = 0\nname = a\nimages = 1\nsnapshot = 2\nparent = 0\nname = a\nimages = 1\n" "a name twice"
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,0,0,d.img\ntop = 1\nwhatever = 1\n" "an unknown key"
# 0.7: disks set aside (detach-disk keep): "aside", "aside-top", "aside-images"
V='{11111111-2222-4333-8444-777777777777}'
Y='{11111111-2222-4333-8444-888888888888}'
ga() { printf 'format = 1\ndisk = d.img\naside = e.img\nimage = 1,0,raw,%s,10,0,d.img\nimage = 2,1,vdi,%s,0,0,Snapshots/%s.vdi\nimage = 3,0,raw,%s,10,0,e.img\nimage = 4,3,vdi,%s,0,0,Snapshots/%s.vdi\ncurrent = 1\ntop = 2\naside-top = 4\n\nsnapshot = 1\nparent = 0\nname = a\nimages = 1\naside-images = %s\n' $U $W $W $V $Y $Y "$1"; }
ga 3 >ga.cfg; q $T tree ga.cfg                    # round-trips
ga 0 >ga.cfg; q $T tree ga.cfg                    # 0: the snapshot has no image of it
ga 4 >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: a snapshot holding the image set aside last"; fi
ga 2 >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: a snapshot's image of another disk as the one set aside"; fi
ga 3,3 >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: aside-images with two entries for one disk"; fi
ga 3 | sed 's/^aside-top = 4$/aside-top = 4,4/' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: aside-top with two entries"; fi
ga 3 | sed '/^aside-top/d' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: no aside-top"; fi
ga 3 | sed 's/^aside-top = 4$/aside-top = 2/' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: aside-top the disk in use's"; fi
ga 3 | sed 's/^aside = e.img$/aside = d.img/' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: a disk both in use and set aside"; fi
ga 3 | sed 's/^aside = e.img$/aside = \/etc\/passwd/' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: an aside line its base is not on"; fi
ga 3 | sed 's/^aside-images = 3$/aside-images = 3\naside-images = 3/' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: aside-images twice"; fi
ga 3 | sed 's/^images = 1$/images = 1\naside = f.img/' >b.cfg; if $T tree b.cfg >>log 2>&1; then fail "accepted: aside after the first snapshot"; fi
bad "format = 1\ndisk = d.img\nimage = 1,0,raw,$U,99999999999999999999999,0,d.img\ntop = 1\n" "a size too large"
python3 - <<'EOF' >big.cfg
print("format = 1\ndisk = d.img\nimage = 1,0,raw,{11111111-2222-4333-8444-555555555555},0,0,d.img")
for i in range(2, 64):
    print("image = %d,%d,vdi,{11111111-2222-4333-8444-%012x},0,0,x%d" % (i, i - 1, i, i))
print("top = 63")
EOF
if $T tree big.cfg >>log 2>&1; then fail "accepted a chain of 63 images"; fi

# ---------------------------------------------------------------- AUD-18
# names/notes from snapshots.cfg are untrusted like guest output: printed
# through the terminal filter, a UTF-8 C1 control (U+009B = C2 9B) must not
# reach stdout
mkvm c raw
q $T snap c take S1 -note "$(printf 'zq\302\233qw')"
$T snap c list >c-list.txt 2>>log || fail "list with a C1 control in the note"
if LC_ALL=C grep -q "$(printf '\302\233')" c-list.txt; then fail "AUD-18: a C1 control (U+009B) reached the terminal in 'snapshot list' output"; fi
grep -q 'S1' c-list.txt || fail "AUD-18: the snapshot name was lost"
grep -q 'zqqw' c-list.txt || fail "AUD-18: the note's text around the C1 was lost"

# ---------------------------------------------------------------- 6
# live snapshots' disk side (0.3): vdi_push() puts a new top on the
# running disk, vdi_switch() moves it to another chain; refused ones change
# nothing; the frozen image is never written; qemu-img checks a VDI base
live=""
for kind in raw vdi; do
    [ $kind = vdi ] && ! command -v qemu-img >/dev/null && { echo "note: no qemu-img, live VDI skipped"; continue; }
    mkvm l-$kind $kind
    q $T live l-$kind l-$kind/m0
    grep -q "^switch: reads as the frozen image" log || fail "live $kind: no switch"
    if [ $kind = vdi ]; then
        q qemu-img check -f vdi l-vdi/disk.vdi
        q qemu-img compare -f vdi -F raw l-vdi/disk.vdi l-vdi/m0.frozen
        grep -q "^reopened: " log || fail "live vdi: the chain did not reopen"
    else
        cmp -s l-raw/disk.img l-raw/m0.frozen || fail "live raw: the frozen base is not what it was at the push"
    fi
    live="${live:+$live, }$kind"
done

# ---------------------------------------------------------------- 7
# live snapshots (dsnap_live(); a stand-in machine state): take and restore
# on the running disk, refusals that change nothing, and each file change
# of a live take and restore crashed: repair leaves the disk as before
# the operation or as after it, and no file the list does not name
strays() {   # every file in Snapshots/ is named in snapshots.cfg, every state= exists
    for f in $(ls $1/Snapshots 2>/dev/null); do grep -q "$f" $1/snapshots.cfg 2>/dev/null || fail "$1: stray $f"; done
    for s in $(sed -n 's/^state = //p' $1/snapshots.cfg 2>/dev/null); do [ -f "$1/$s" ] || fail "$1: missing $s"; done
}
lcrash=0
for kind in raw vdi vhd vhdx; do
    [ $kind != raw ] && ! command -v qemu-img >/dev/null && continue
    L=ls-$kind
    mkvm $L $kind
    q $T livesnap $L $L/m0 take A 1
    q $T livesnap $L $L/m0 take B 2
    q $T livesnap $L $L/m0 restore A 3
    q $T read $L $L/m0
    q $T livesnap $L $L/m0 restore B 4
    q $T read $L $L/m0
    strays $L
    # the machine refuses its state after the disks switched: the disks are
    # A's, the bookkeeping finished (no "pending"), nothing stray; then B again
    rc=0; ST_APPLY_FAIL=1 $T livesnap $L $L/m0 restore A 8 >>log 2>&1 || rc=$?
    [ $rc = 3 ] || { tail -n 3 log; fail "live: a refused machine state: exit $rc, not 3"; }
    grep -q "the machine's state was not: a CPU refused its state" log || fail "live: the refusal not said"
    ! grep -q '^pending' $L/snapshots.cfg || fail "live: a refused machine state left the snapshot operation pending"
    strays $L
    cp $L/m0.A $L/m0
    q $T read $L $L/m0
    q $T livesnap $L $L/m0 restore B 4
    q $T read $L $L/m0
    q $T snap $L take C                                  # powered off: no state
    # the VM window's Machine > Load snapshot list (0.5): by name, newest first, which hold a state
    $T list $L > $L.list 2>&1 || { cat $L.list; fail "list: refused"; }
    [ "$(cut -d' ' -f2- $L.list | tr '\n' ,)" = "disks C,state B,state A," ] || { cat $L.list; fail "list: not C B A, newest first"; }
    rm -f $L.list
    qn $T livesnap $L $L/m0 restore C 5
    grep -q 'holds no running state' log || fail "live: a snapshot without a state restored"
    sa=$(sed -n '/^name = A$/,/^$/s/^state = //p' $L/snapshots.cfg | head -n 1)
    [ -n "$sa" ] || fail "live: A has no state line"
    cp $L/$sa $L/sa.bak; printf 'X' | dd of=$L/$sa bs=1 seek=6 conv=notrunc 2>/dev/null
    qn $T livesnap $L $L/m0 restore A 6
    grep -q "not this snapshot's" log || fail "live: a damaged state file was not refused"
    cp $L/sa.bak $L/$sa
    cp $L/snapshots.cfg $L/cfg.bak; sed -i "s#^state = $sa#state = ../outside.state#" $L/snapshots.cfg
    qn $T livesnap $L $L/m0 restore A 7
    grep -q "not one of vslop's own" log || fail "live: a state line outside the folder was not refused"
    cp $L/cfg.bak $L/snapshots.cfg; rm -f $L/cfg.bak $L/sa.bak
    q $T read $L $L/m0                                   # refused: the disks as before
    strays $L
    q $T snap $L delete A                                # its state file goes with it
    [ ! -f "$L/$sa" ] || fail "live: a deleted snapshot's state file stayed"
    strays $L
    # crash points: take D, then restore B
    rm -rf $L.0; cp -a $L $L.0
    for op in "take D" "restore B"; do
        n=1
        while :; do
            rm -rf $L; cp -a $L.0 $L
            rc=0; $T -crash $n livesnap $L $L/m0 $op 9 >>log 2>&1 || rc=$?
            [ $rc = 0 ] && break
            [ $rc = 99 ] || { tail -n 5 log; fail "live $op: exit $rc at change $n"; }
            q $T snap $L repair
            if ! $T read $L $L/m0 >>log 2>&1; then
                [ "$op" = "restore B" ] && $T read $L $L/m0.B >>log 2>&1 || fail "live $op crashed at change $n: the disk is neither before nor after"
            fi
            strays $L
            n=$((n + 1)); lcrash=$((lcrash + 1))
            [ $n -lt 40 ] || fail "live $op: no end"
        done
        rm -rf $L.0; cp -a $L $L.0
    done
    rm -rf $L $L.0                                       # (150 MB a kind)
done

# 8. vslop -resize (0.4): raw and dynamic VDI grown, compared with qemu-img;
#    the VDI's map grown in place, with blocks moved, in two steps; every
#    write of each crashed: the image checks and reads as before (or as
#    after), and running it again finishes; refusals change nothing
R=resize
rm -rf $R; mkdir -p $R
head -c 3M /dev/urandom >$R/r3
truncate -s 64M $R/src.raw
dd if=$R/r3 of=$R/src.raw bs=1M seek=0 conv=notrunc status=none
dd if=$R/r3 of=$R/src.raw bs=1M seek=30 conv=notrunc status=none
dd if=$R/r3 of=$R/src.raw bs=1M seek=61 conv=notrunc status=none
rcrash=0
for target in 100M 2G 16T; do
    qemu-img convert -f raw -O vdi $R/src.raw $R/a0.vdi
    n=1
    while :; do
        cp $R/a0.vdi $R/a.vdi
        rc=0; $T -crash $n resize $R/a.vdi $target >>log 2>&1 || rc=$?
        [ $rc = 0 ] && break
        [ $rc = 99 ] || { tail -n 5 log; fail "resize $target: exit $rc at write $n"; }
        # whole: vslop opens it, qemu-img reads the same data (its check may
        # count a moved block twice: a leak, not a loss - docs/USAGE.md)
        q $T open $R/a.vdi
        q qemu-img compare $R/a.vdi $R/src.raw
        q $T resize $R/a.vdi $target                     # again: it finishes
        q $T open $R/a.vdi
        q qemu-img compare $R/a.vdi $R/src.raw
        q ../vslop -compact $R/a.vdi                     # -compact gives a leaked block back
        q qemu-img check $R/a.vdi
        q qemu-img compare $R/a.vdi $R/src.raw
        n=$((n + 1)); rcrash=$((rcrash + 1))
        [ $n -lt 200 ] || fail "resize $target: no end"
    done
    q qemu-img check $R/a.vdi
    q qemu-img compare $R/a.vdi $R/src.raw
    qemu-img info $R/a.vdi | grep -q "virtual size: $(echo $target | sed 's/M$/ MiB/; s/G$/ GiB/; s/T$/ TiB/')" || { qemu-img info $R/a.vdi; fail "resize $target: size"; }
done
cp $R/src.raw $R/b.raw
q $T resize $R/b.raw 1G
[ "$(stat -c %s $R/b.raw)" = 1073741824 ] && cmp -n 67108864 $R/b.raw $R/src.raw || fail "resize of a raw image"
qn $T resize $R/b.raw 512                            # never smaller
qn $T resize $R/b.raw 2x
cp $R/a0.vdi $R/c.vdi
qn $T resize $R/c.vdi 32M
head -c 8M /dev/urandom >$R/full.raw; qemu-img convert -f raw -O vdi $R/full.raw $R/full.vdi
qn $T resize $R/full.vdi 4G                          # every block allocated, no room in the map
grep -q "every block allocated.*copy it to a new VDI first" log || fail "resize: the full VDI's reason"
qemu-img convert -f raw -O vdi -o static=on $R/full.raw $R/fixed.vdi
qn $T resize $R/fixed.vdi 1G
grep -q "fixed-size VDI" log || fail "resize: the fixed VDI's reason"
mkvm $R/vm vdi                                      # with a snapshot: neither the base nor its top
q $T snap $R/vm take one
cp $R/vm/disk.vdi $R/before.vdi
qn $T resize $R/vm/disk.vdi 1G
grep -q "has snapshots" log || fail "resize: a disk with snapshots"
top=$(ls $R/vm/Snapshots/*.vdi | head -1)
qn $T resize "$top" 1G
cmp -s $R/vm/disk.vdi $R/before.vdi || fail "resize: a refused resize changed the disk"
rm -f $R/vm/snapshots.cfg; chmod u+w $R/vm/disk.vdi   # VirtualBox's way: only the child in Snapshots names it
qn $T resize $R/vm/disk.vdi 1G
grep -q "builds on it" log || fail "resize: a VDI with a child in Snapshots"
for x in vhd vhdx; do                               # the same for a VHD and a VHDX (tests/test_disk_grow.sh grows them)
    mkvm $R/vm $x
    q $T snap $R/vm take one
    cp -f $R/vm/disk.$x $R/before
    : >log; qn $T resize $R/vm/disk.$x 1G
    grep -q "has snapshots" log || fail "resize: a $x disk with snapshots"
    top=$(ls $R/vm/Snapshots/*.$x | head -1)
    rm -f $R/vm/snapshots.cfg; chmod u+w $R/vm/disk.$x "$top"
    : >log; qn $T resize "$top" 1G
    grep -q "differencing image" log || fail "resize: a $x snapshot's own image"
    : >log; qn $T resize $R/vm/disk.$x 1G
    grep -q "builds on it" log || fail "resize: a $x with a child in Snapshots"
    mv "$top" $R/vm/checkpoint.a$x; rmdir $R/vm/Snapshots   # Hyper-V's way: next to it
    : >log; qn $T resize $R/vm/disk.$x 1G
    grep -q "builds on it" log || fail "resize: a $x with a child next to it"
    cmp -s $R/vm/disk.$x $R/before || fail "resize: a refused resize changed the $x"
    rm $R/vm/checkpoint.a$x
    q $T resize $R/vm/disk.$x 1G
done
qemu-img convert -f raw -O vdi $R/src.raw $R/busy.vdi
flock -x $R/busy.vdi sleep 3 & FL=$!
sleep 0.3
qn $T resize $R/busy.vdi 1G
wait $FL
grep -q "in use" log || fail "resize: a disk in use"
rm -rf $R

# ---------------------------------------------------------------- 8
# linked clones (0.4): the source's linked-clones.cfg (untrusted) keeps the
# snapshots a clone builds on; a stale record (no vm.cfg) is ignored; a
# damaged file refuses every delete and restore; the clone's own "linked"
# snapshot is never deleted
L=lib; rm -rf $L; mkdir -p $L
mkvm $L/src raw
q $T snap $L/src take one; q $T snap $L/src take two; q $T snap $L/src take three
mkdir -p "$L/Cl Link"; : >"$L/Cl Link/vm.cfg"
printf '# a comment\nformat = 1\nclone = 2,Cl Link\n' >$L/src/linked-clones.cfg
: >log; qn $T snap $L/src delete two
grep -q 'the linked clone "Cl Link" is built on snapshot "two"; deleting "two"' log || fail "linked: delete of the clone's snapshot"
: >log; qn $T snap $L/src restore two
grep -q 'restoring "two" is refused' log || fail "linked: restore of the clone's snapshot"
: >log; qn $T snap $L/src delete one                # two's images build on one's
grep -q 'whose disks build on this one' log || fail "linked: delete of an ancestor"
q $T snap $L/src delete three; q $T snap $L/src restore one
rm "$L/Cl Link/vm.cfg"                                # the clone deleted: the record is stale
q $T snap $L/src restore two; q $T snap $L/src delete two
for bad in 'clone = 1,../x' 'clone = 1,a/b' 'clone = 1,.hid' 'clone = 0,x' 'clone = 1,' 'clone=1,x' 'clone = 99999999,x' 'other = 1'; do
    printf '%s\n' "$bad" >$L/src/linked-clones.cfg
    : >log; qn $T snap $L/src delete one
    grep -q 'linked-clones.cfg line 1: not "clone = ID,NAME"' log || { cat log; fail "linked: bad record '$bad'"; }
done
i=0; : >$L/src/linked-clones.cfg; while [ $i -lt 65 ]; do echo "clone = 1,c$i" >>$L/src/linked-clones.cfg; i=$((i+1)); done
: >log; qn $T snap $L/src delete one
grep -q "more than 64 linked clones" log || fail "linked: too many records"
head -c 70000 /dev/zero | tr '\0' '#' >$L/src/linked-clones.cfg
: >log; qn $T snap $L/src delete one
grep -q "larger than 64 KB" log || fail "linked: a large record file"
# its format line (0.4: formats frozen): 1 read, a newer one refused,
# only before the records
printf 'format = 2\nclone = 1,x\n' >$L/src/linked-clones.cfg
: >log; qn $T snap $L/src delete one
grep -q "linked-clones.cfg is format 2, written by a newer vslop" log || { cat log; fail "linked: format 2"; }
for bad in 'clone = 1,x\nformat = 1' 'format = 12' 'format = x'; do
    printf "$bad\n" >$L/src/linked-clones.cfg
    : >log; qn $T snap $L/src delete one
    grep -q 'not "format = 1" before the records' log || { cat log; fail "linked: format line '$bad'"; }
done
printf 'clone = 9,x\n\0clone = 1,Cl Link\n' >$L/src/linked-clones.cfg   # a NUL could hide a record
: >log; qn $T snap $L/src delete one
grep -q "is not a text file" log || fail "linked: a record file with a NUL"
rm $L/src/linked-clones.cfg
q $T snap $L/src delete one
# a clone's own snapshot marked linked: the tree round-trips it, delete refuses it
mkvm $L/c raw
q $T snap $L/c take base
sed -i 's/^images = /linked = 1\nimages = /' $L/c/snapshots.cfg
q $T tree $L/c/snapshots.cfg
: >log; qn $T snap $L/c delete base
grep -q "is this linked clone's base" log || fail "linked: the clone's base deleted"
sed 's/^linked = 1/linked = 2/' $L/c/snapshots.cfg >$L/bad.cfg
: >log; qn $T tree $L/bad.cfg; grep -q "linked: 1, once" log || fail "linked: a bad linked value"
rm -rf $L
lnk="linked clones (records keep the snapshot and its ancestors from delete and restore, stale ones ignored, 12 bad files refused, the clone's base kept)"
# a VHD's and a VHDX's linked clone (0.7.0, vslop clone --linked): its own
# image of the source's format, on the source's snapshot image (outside
# its folder: found as vm.cfg names it), written without changing the
# source's files; its snapshots taken and deleted on its own image
if command -v qemu-img >/dev/null && [ -x ../vslop ]; then
    for x in vhd vhdx; do
        L=lib-$x; rm -rf $L; mkdir -p $L
        mkvm $L/vm $x
        q $T snap $L/vm take one
        cp $L/vm/m0 $L/vm/m1; q $T write $L/vm $L/vm/m1 31
        q $T snap $L/vm take two
        cp $L/vm/m1 $L/vm/m2; q $T write $L/vm $L/vm/m2 32
        before=$(cat $L/vm/$D $L/vm/Snapshots/* | sha256sum)
        q ../vslop clone $L/vm link --linked two --library $L
        [ "$(ls $L/link/Snapshots | sed 's/.*\.//')" = $x ] || fail "linked $x: the clone's image $(ls $L/link/Snapshots)"
        q $T read $L/link $L/vm/m1                      # snapshot two's disk, through the source's images
        cp $L/vm/m1 $L/c1; q $T write $L/link $L/c1 33
        q $T snap $L/link take mine; cp $L/c1 $L/c2; q $T write $L/link $L/c2 34
        q $T snap $L/link restore mine; q $T read $L/link $L/c1
        q $T snap $L/link delete mine; q $T read $L/link $L/c1
        [ "$(cat $L/vm/$D $L/vm/Snapshots/* | sha256sum)" = "$before" ] || fail "linked $x: the source's images changed"
        q $T read $L/vm $L/vm/m2                        # the source as it was
        : >log; qn $T snap $L/vm delete two              # the clone builds on it
        rm -rf $L
    done
    lnk="$lnk; VHD and VHDX linked clones (their own format, the source's images unchanged)"
fi

# ---------------------------------------------------------------- 9
# detach-disk (0.7): disk 2 of two taken out of vm.cfg with its snapshots
mk2() {   # mk2 DIR: disk.img (models m*) and data.img (models d*), two snapshots
    rm -rf $1; mkdir -p $1
    head -c 8M /dev/urandom >$1/disk.img; head -c 8M /dev/urandom >$1/data.img
    cp $1/disk.img $1/m0; cp $1/data.img $1/d0
    printf 'format = 2\nname = t\ndisk = disk.img,bus=ahci\ndisk = data.img,bus=ahci\n' >$1/vm.cfg
    q $T snap $1 take S1
    cp $1/m0 $1/m1; q $T write $1 $1/m1 31; cp $1/d0 $1/d1; q env T_DISK=2 $T write $1 $1/d1 32
    q $T snap $1 take S2
    cp $1/m1 $1/m2; q $T write $1 $1/m2 33; cp $1/d1 $1/d2; q env T_DISK=2 $T write $1 $1/d2 34
}
one_disk() { printf 'format = 2\nname = t\ndisk = disk.img,bus=ahci\n' >$1/vm.cfg; }
mk2 dd
cp -a dd dk
# keep: the disk set aside, its images and snapshot entries kept
q $T snap dk detach-disk 2 keep
grep -q '^aside = data.img$' dk/snapshots.cfg && grep -q '^aside-top = ' dk/snapshots.cfg && grep -q '^aside-images = ' dk/snapshots.cfg ||
    fail "keep: no aside lines"
q $T tree dk/snapshots.cfg
cmp dk/data.img dk/d0 || fail "keep: the disk's file changed"
: >log; qn $T snap dk detach-disk data.img keep; grep -q "set aside already" log || fail "keep twice"
: >log; qn $T snap dk detach-disk 1 keep; grep -q "only disk the snapshots hold" log || fail "keep of the last disk"
qn $T snap dk take S3                            # vm.cfg still names data.img
grep -q "detach-disk DISK" log || fail "the mismatch message names detach-disk"
one_disk dk
q $T read dk dk/m2
q $T snap dk take S3
q $T snap dk restore S1; q $T read dk dk/m0      # the other disk restores
q $T snap dk restore S3; q $T read dk dk/m2
q $T snap dk delete S2
q $T snap dk list -files; grep -q "set aside: disk data.img" log || fail "keep: list -files"
q $T tree dk/snapshots.cfg
[ "$($T open dk/data.img 2>>log)" = memory ] || fail "keep: the disk set aside opened for writing"
# ... merged later, by its path: the file holds its last state
q $T snap dk detach-disk data.img merge
cmp dk/data.img dk/d2 || fail "keep then merge: the disk's file is not its last state"
! grep -q '^aside' dk/snapshots.cfg || fail "merged: aside lines left"
q $T read dk dk/m2; q $T snap dk restore S1; q $T read dk dk/m0
for f in $(ls dk/Snapshots); do grep -qF "Snapshots/$f" dk/snapshots.cfg || fail "keep then merge: stray file $f"; done
[ -w dk/data.img ] || fail "merged: the disk stayed read-only"
# merge at once, vm.cfg still naming the disk (the manager's order)
cp -a dd dm
q $T snap dm detach-disk data.img merge
cmp dm/data.img dm/d2 || fail "merge: the disk's file is not its last state"
grep -q '^disk = data.img' dm/snapshots.cfg && fail "merge: the disk still listed"
one_disk dm
q $T read dm dm/m2; q $T snap dm restore S1; q $T read dm dm/m0; q $T snap dm restore S2; q $T read dm dm/m1
for f in $(ls dm/Snapshots); do grep -qF "Snapshots/$f" dm/snapshots.cfg || fail "merge: stray file $f"; done
# the last disk merged: every snapshot goes, the disk is its current state
q $T snap dm detach-disk 1 merge
[ ! -f dm/snapshots.cfg ] || fail "the last disk merged: snapshots.cfg left"
[ -z "$(ls dm/Snapshots 2>/dev/null)" ] || fail "the last disk merged: files left in Snapshots"
cmp dm/disk.img dm/m1 || fail "the last disk merged: the disk is not its current state"
: >log; qn $T snap dd detach-disk 3 merge; grep -q 'no disk "3"' log || fail "detach-disk: a disk that is not there"
qn $T snap dd detach-disk 2 maybe
# crash safety of a merge: before every file change, the other disk reads
# as before, repair finishes, the disk ends as its last state
n=$($T -crash 0 snap dd detach-disk 2 merge 2>>log | sed -n 's/^changes: //p')
[ -n "$n" ] && [ "$n" -gt 0 ] || fail "detach-disk merge: no changes counted"
rm -rf dm; mk2 dd    # (the count's run merged it)
k=1; dcrash=0
while [ $k -le $n ]; do
    rm -rf dc; cp -a dd dc
    set +e; $T -crash $k snap dc detach-disk 2 merge >>log 2>&1; rc=$?; set -e
    [ $rc = 99 ] || fail "detach-disk merge: crash $k: exit $rc"
    q $T read dc dd/m2
    q $T snap dc repair
    grep -q '^pending' dc/snapshots.cfg && fail "detach-disk merge: crash $k: still pending after repair"
    if grep -q '^disk = data.img' dc/snapshots.cfg; then   # before its first commit: nothing changed
        q env T_DISK=2 $T read dc dd/d2
    else
        cmp dc/data.img dd/d2 || fail "detach-disk merge: crash $k: the disk after repair"
    fi
    for f in $(ls dc/Snapshots); do grep -qF "Snapshots/$f" dc/snapshots.cfg || fail "detach-disk merge: crash $k: stray file $f"; done
    dcrash=$((dcrash + 1)); k=$((k + 1))
done
rm -rf dd dk dm dc
detach="detach-disk (keep: the other disk restores, takes, deletes, merged later; merge; the last disk; $dcrash crash points)"

# ---------------------------------------------------------------- 10
# combine (0.7): every snapshot deleted, each disk one image holding its
# current state - byte for byte what the chain read as - at the path vm.cfg
# names. Chains of 1, 2 and 5 snapshots on raw, vslop -create (empty) and
# qemu-img VDI bases, with blocks no layer has, blocks of zeros written as
# data, TRIMmed blocks and blocks overwritten in later layers; the progress
# line goes up to 100% and never back (delete's too); refusals change no
# file; a failed write undoes it; a crash before each file change leaves
# the current state readable, and repair goes back (before the switch) or
# finishes it.
progress_ok() {   # progress_ok FILE WHAT
    tr '\r' '\n' <$1 | sed -n 's/^Merging: .* of .* (\([0-9]*\)%)$/\1/p' >pct
    [ -s pct ] || fail "$2: no progress lines"
    awk 'NR > 1 && $1 < p {exit 1} {p = $1} END {exit p != 100}' pct || fail "$2: progress $(tr '\n' ' ' <pct)"
}
filesum() { find $1 -type f | sort | xargs md5sum; }
combines=0
for kind in raw created vdi; do
    [ $kind = vdi ] && ! command -v qemu-img >/dev/null && { echo "note: no qemu-img, combine of a qemu-img VDI skipped"; continue; }
    for layers in 1 2 5; do
        V=cb-$kind-$layers
        mkvm $V $kind
        cp $V/m0 $V/m
        L=1
        while [ $L -le $layers ]; do
            q $T snap $V take S$L
            q $T fill $V $V/m $((L % 8)) $((L * 17))     # overwritten again by later layers
            q $T fill $V $V/m $(((L + 2) % 8)) 0         # zeros written as data
            [ $kind = raw ] && [ $L = 1 ] && q $T write $V $V/m 41
            q $T trim $V $V/m $(((L + 5) % 8))           # zeros in the map
            L=$((L + 1))
        done
        q $T read $V $V/m
        before=$(filesum $V)
        : >log; qn $T snap $V combine
        grep -q "add -yes to combine" log && grep -q "#1 S1" log || { cat log; fail "$V: combine without -yes"; }
        [ "$(filesum $V)" = "$before" ] || fail "$V: combine without -yes changed a file"
        $T snap $V combine -yes >cb.out 2>cb.err || { cat cb.out cb.err; fail "$V: combine -yes"; }
        progress_ok cb.err "$V: combine"
        [ ! -f $V/snapshots.cfg ] || fail "$V: snapshots.cfg left"
        [ -z "$(ls $V/Snapshots)" ] || fail "$V: files left in Snapshots: $(ls $V/Snapshots)"
        ! ls $V | grep -q vslop-combine || fail "$V: the new image's temporary file left"
        q $T read $V $V/m
        if [ $kind = raw ]; then cmp $V/disk.img $V/m || fail "$V: the combined raw image"
        elif command -v qemu-img >/dev/null; then
            qemu-img check -q -f vdi $V/disk.vdi || fail "$V: qemu-img check"
            qemu-img compare -q -f vdi -F raw $V/disk.vdi $V/m || fail "$V: qemu-img compare"
        fi
        [ -w $V/$D ] || fail "$V: the combined disk is read-only"
        # blocks of zeros are not stored: one block of data in the combined empty VDI
        [ $V != cb-created-1 ] || [ "$(stat -c %s $V/disk.vdi)" -lt 3000000 ] || fail "$V: the VDI stores blocks of zeros"
        q $T snap $V take again; q $T write $V $V/m 9; q $T read $V $V/m   # an ordinary disk again
        q $T snap $V delete again; q $T read $V $V/m
        combines=$((combines + 1))
    done
done
# delete's merge: the same progress line
mkvm dp raw; q $T snap dp take S1; cp dp/m0 dp/m; q $T write dp dp/m 5; q $T snap dp take S2
$T snap dp delete S1 >cb.out 2>cb.err || { cat cb.out cb.err; fail "delete with progress"; }
progress_ok cb.err "delete"; q $T read dp dp/m
# refusals: nothing changes
mkvm r raw
: >log; qn $T snap r combine -yes; grep -q "has no snapshots" log || fail "combine: no snapshots"
q $T snap r take S1; cp r/m0 r/m; q $T write r r/m 6; q $T snap r take S2
before=$(filesum r)
: >log; qn $T snap r combine -force; grep -q 'combine takes only -yes' log || fail "combine: a bad argument"
cur=$($T current r 2>/dev/null)
( flock -x 9; sleep 3 ) 9<"$cur" &
sleep 0.5
: >log; qn $T snap r combine -yes; grep -q "the VM is running" log || fail "combine: a running VM"
wait
[ "$(filesum r)" = "$before" ] || fail "combine: a refusal changed a file"
mkdir -p "Cl Cb"; : >"Cl Cb/vm.cfg"
printf 'format = 1\nclone = 1,Cl Cb\n' >r/linked-clones.cfg; before=$(filesum r)
: >log; qn $T snap r combine -yes; grep -q 'linked clone "Cl Cb" is built on snapshot "S1"; combining is refused' log || fail "combine: a linked clone's source"
[ "$(filesum r)" = "$before" ] || fail "combine: the linked refusal changed a file"
rm -rf r/linked-clones.cfg "Cl Cb"
cp r/snapshots.cfg r/keep.cfg; sed -i '0,/^images = /s//linked = 1\nimages = /' r/snapshots.cfg
: >log; qn $T snap r combine -yes; grep -q "this VM is a linked clone" log || fail "combine: a linked clone itself"
mv r/keep.cfg r/snapshots.cfg
chmod u+w r/disk.img; printf 'X' | dd of=r/disk.img bs=1 seek=4194304 conv=notrunc 2>/dev/null; touch -d '2001-01-01' r/disk.img
before=$(filesum r)
: >log; qn $T snap r combine -yes; grep -q "has been changed since the snapshots were taken" log || fail "combine: a changed raw base"
[ "$(filesum r)" = "$before" ] || fail "combine: the changed-base refusal changed a file"
# a write that fails (a full drive) on the way: undone, every file as before
mkvm wf raw; q $T snap wf take S1; cp wf/m0 wf/m; q $T write wf wf/m 7; q $T snap wf take S2
before=$(filesum wf)
: >log; T_FAIL_WRITE=3 $T snap wf combine -yes >>log 2>&1 && fail "combine: a failing write was not reported"
grep -q "Nothing has changed" log || { cat log; fail "combine: no message for a failed write"; }
[ "$(filesum wf)" = "$before" ] || fail "combine: a failed write left a change"
q $T read wf wf/m
# crashes before every file change, raw and VDI bases
ccrashes=0
for kind in raw created; do
    mkvm cbt $kind; q $T snap cbt take S1; cp cbt/m0 cbt/m; q $T write cbt cbt/m 51; q $T snap cbt take S2
    q $T fill cbt cbt/m 2 0; q $T write cbt cbt/m 52
    rm -rf c; cp -a cbt c
    n=$($T -crash 0 snap c combine -yes 2>>log | sed -n 's/^changes: //p')
    [ -n "$n" ] && [ "$n" -gt 0 ] || fail "combine: no changes counted"
    k=1
    while [ $k -le $n ]; do
        rm -rf c; cp -a cbt c
        set +e; $T -crash $k snap c combine -yes >>log 2>&1; rc=$?; set -e
        [ $rc = 99 ] || fail "combine ($kind): crash $k: exit $rc"
        q $T read c cbt/m
        q $T snap c repair
        grep -q '^pending' c/snapshots.cfg 2>/dev/null && fail "combine ($kind): crash $k: still pending after repair"
        q $T read c cbt/m
        ! ls c | grep -q vslop-combine || fail "combine ($kind): crash $k: the temporary file left"
        if [ -f c/snapshots.cfg ]; then
            for f in $(ls c/Snapshots); do grep -qF "Snapshots/$f" c/snapshots.cfg || fail "combine ($kind): crash $k: stray file $f"; done
            q $T snap c combine -yes; q $T read c cbt/m
        fi
        [ ! -f c/snapshots.cfg ] && [ -z "$(ls c/Snapshots)" ] || fail "combine ($kind): crash $k: snapshots left after finishing"
        ccrashes=$((ccrashes + 1)); k=$((k + 1))
    done
done
# a VHD or VHDX disk: refused with the way out, nothing changed; delete still merges
if command -v qemu-img >/dev/null; then
    for kind in vhd vhdx; do
        rm -rf cv; mkvm cv $kind; cp cv/m0 cv/m
        $T write cv cv/m 7 >>log; $T snap cv take S1 >>log; $T write cv cv/m 8 >>log
        before=$(filesum cv)
        for y in "" -yes; do
            : >log; qn $T snap cv combine $y
            grep -q "is a VHD or VHDX, whose snapshots combine does not handle yet" log || { cat log; fail "combine $y ($kind): not refused"; }
            [ "$(filesum cv)" = "$before" ] || fail "combine $y ($kind): the refusal changed a file"
        done
        for y in merge keep; do
            : >log; qn $T snap cv detach-disk 1 $y
            grep -q "is a VHD or VHDX, whose snapshots detach-disk does not handle yet" log || { cat log; fail "detach-disk $y ($kind): not refused"; }
            [ "$(filesum cv)" = "$before" ] || fail "detach-disk $y ($kind): the refusal changed a file"
        done
        q $T snap cv delete S1; q $T read cv cv/m
    done
    rm -rf cv
fi
cmb="combine (VHD and VHDX refused unchanged, $combines chains of 1, 2 and 5 snapshots byte-identical, progress to 100%, refusals unchanged, a failed write undone, $ccrashes crash points repaired)"

# ---------------------------------------------------------------- 11
# combine and detach-disk together (0.7): a disk set aside is merged into
# its own file by combine and leaves the list (raw and VDI); one mid-merge
# (merge-disk pending) is finished by the repair combine runs first, at
# every crash point of that merge; every crash point of a combine with a
# disk set aside; one set aside outside the folder is refused, naming
# detach-disk PATH merge; damaged pending values are not read as another.
mkav() {   # mkav DIR raw|created: mk2's VM, data disk raw or an empty created VDI; disk 2 set aside (keep), one more snapshot after
    rm -rf $1; mkdir -p $1
    head -c 8M /dev/urandom >$1/disk.img; cp $1/disk.img $1/m0
    if [ $2 = created ]; then q $T create $1/data.vdi 8; A=data.vdi; head -c 8M /dev/zero >$1/d0
    else head -c 8M /dev/urandom >$1/data.img; cp $1/data.img $1/d0; A=data.img; fi
    printf 'format = 2\nname = t\ndisk = disk.img,bus=ahci\ndisk = %s,bus=ahci\n' $A >$1/vm.cfg
    q $T snap $1 take S1
    cp $1/m0 $1/m1; q $T write $1 $1/m1 61; cp $1/d0 $1/d1; q env T_DISK=2 $T write $1 $1/d1 62
    q $T snap $1 take S2
    cp $1/m1 $1/m2; q $T write $1 $1/m2 63; cp $1/d1 $1/d2; q env T_DISK=2 $T write $1 $1/d2 64
    q $T snap $1 detach-disk 2 keep
    printf 'format = 2\nname = t\ndisk = disk.img,bus=ahci\n' >$1/vm.cfg
    q $T snap $1 take S3
    cp $1/m2 $1/m3; q $T write $1 $1/m3 65
}
combined_ok() {   # combined_ok DIR WHAT: no snapshots, disk 1 its current state m3, the disk set aside its last state d2, writable
    [ ! -f $1/snapshots.cfg ] || fail "$2: snapshots.cfg left"
    [ -z "$(ls $1/Snapshots 2>/dev/null)" ] || fail "$2: files left in Snapshots: $(ls $1/Snapshots)"
    ! ls $1 | grep -q vslop-combine || fail "$2: a temporary file left"
    cmp $1/disk.img $1/m3 || fail "$2: disk 1 is not its current state"
    if [ -f $1/data.vdi ]; then
        if command -v qemu-img >/dev/null; then
            qemu-img check -q -f vdi $1/data.vdi || fail "$2: qemu-img check of the disk set aside"
            qemu-img compare -q -f vdi -F raw $1/data.vdi $1/d2 || fail "$2: the disk set aside is not its last state"
        fi
        [ -w $1/data.vdi ] || fail "$2: the disk set aside stayed read-only"
    else
        cmp $1/data.img $1/d2 || fail "$2: the disk set aside is not its last state"
        [ -w $1/data.img ] || fail "$2: the disk set aside stayed read-only"
    fi
}
both=0
for kind in raw created; do
    mkav ca $kind
    before=$(filesum ca)
    : >log; qn $T snap ca combine
    grep -q "(set aside, no longer in vm.cfg) becomes one" log && grep -q "disk data\." log || { cat log; fail "combine ($kind, aside): the list names the disk set aside"; }
    [ "$(filesum ca)" = "$before" ] || fail "combine ($kind, aside): without -yes a file changed"
    $T snap ca combine -yes >cb.out 2>cb.err || { cat cb.out cb.err; fail "combine ($kind, aside) -yes"; }
    progress_ok cb.err "combine ($kind, aside)"
    combined_ok ca "combine ($kind, aside)"
    q $T snap ca take again; q $T write ca ca/m3 9; q $T snap ca delete again   # an ordinary VM again
    both=$((both + 1))
done
# the merge's progress line (detach-disk merge)
mkav pm raw
$T snap pm detach-disk data.img merge >cb.out 2>cb.err || { cat cb.out cb.err; fail "detach-disk merge with progress"; }
progress_ok cb.err "detach-disk merge"; cmp pm/data.img pm/d2 || fail "detach-disk merge: the disk"
# mid-merge: detach-disk merge cut off at each of its file changes, then
# combine -yes at once - its repair finishes the merge, then it combines
mkav cm raw
rm -rf c; cp -a cm c
n=$($T -crash 0 snap c detach-disk data.img merge 2>>log | sed -n 's/^changes: //p')
[ -n "$n" ] && [ "$n" -gt 0 ] || fail "mid-merge: no changes counted"
k=1; mcrash=0
while [ $k -le $n ]; do
    rm -rf c; cp -a cm c
    set +e; $T -crash $k snap c detach-disk data.img merge >>log 2>&1; rc=$?; set -e
    [ $rc = 99 ] || fail "mid-merge: crash $k: exit $rc"
    q $T read c cm/m3
    q $T snap c combine -yes
    combined_ok c "mid-merge: crash $k, then combine"
    mcrash=$((mcrash + 1)); k=$((k + 1))
done
# crash points of a combine with a disk set aside: the current state reads
# as before; repair undoes (combine 1) or finishes (combine 2) it
for kind in raw created; do
    mkav cx $kind
    rm -rf c; cp -a cx c
    n=$($T -crash 0 snap c combine -yes 2>>log | sed -n 's/^changes: //p')
    [ -n "$n" ] && [ "$n" -gt 0 ] || fail "combine with aside: no changes counted"
    k=1
    while [ $k -le $n ]; do
        rm -rf c; cp -a cx c
        set +e; $T -crash $k snap c combine -yes >>log 2>&1; rc=$?; set -e
        [ $rc = 99 ] || fail "combine ($kind, aside): crash $k: exit $rc"
        q $T read c cx/m3
        q $T snap c repair
        grep -q '^pending' c/snapshots.cfg 2>/dev/null && fail "combine ($kind, aside): crash $k: still pending after repair"
        q $T read c cx/m3
        ! ls c | grep -q vslop-combine || fail "combine ($kind, aside): crash $k: a temporary file left"
        if [ -f c/snapshots.cfg ]; then   # undone: the disk still set aside, unchanged
            grep -q '^aside = ' c/snapshots.cfg || fail "combine ($kind, aside): crash $k: undone, but the disk no longer set aside"
            for f in $(ls c/Snapshots); do grep -qF "Snapshots/$f" c/snapshots.cfg || fail "combine ($kind, aside): crash $k: stray file $f"; done
            q $T snap c combine -yes
        fi
        combined_ok c "combine ($kind, aside): crash $k"
        both=$((both + 1)); k=$((k + 1))
    done
done
# a disk set aside outside the folder: refused, naming detach-disk PATH merge; merged by its path, then combined
rm -rf ob oa; mkdir -p ob oa
head -c 8M /dev/urandom >ob/data.img; cp ob/data.img oa/d0
head -c 8M /dev/urandom >oa/disk.img; cp oa/disk.img oa/m0
printf 'format = 2\nname = t\ndisk = disk.img,bus=ahci\ndisk = %s,bus=ahci\n' "$(pwd)/ob/data.img" >oa/vm.cfg
q $T snap oa take S1
cp oa/d0 oa/d1; q env T_DISK=2 $T write oa oa/d1 71
q $T snap oa detach-disk 2 keep
printf 'format = 2\nname = t\ndisk = disk.img,bus=ahci\n' >oa/vm.cfg
before=$(filesum oa); obsum=$(md5sum <ob/data.img)
: >log; qn $T snap oa combine -yes
grep -q "detach-disk PATH merge" log || { cat log; fail "combine: a disk set aside outside the folder not refused by name"; }
[ "$(filesum oa)" = "$before" ] && [ "$(md5sum <ob/data.img)" = "$obsum" ] || fail "combine: the outside refusal changed a file"
q $T snap oa detach-disk "$(pwd)/ob/data.img" merge
cmp ob/data.img oa/d1 || fail "outside: merged by its path"
q $T snap oa combine -yes
[ ! -f oa/snapshots.cfg ] && cmp oa/disk.img oa/m0 || fail "outside: combined after the merge"
# pending values matched whole: a damaged one is not read as another (it only cleans up)
mkav pv raw
for bad in "delete 1x" "delete 01" "combine 12" "merge-disk 1,2" "combine"; do
    rm -rf c; cp -a pv c
    sed -i "s/^current = /pending = $bad\ncurrent = /" c/snapshots.cfg
    q $T snap c repair
    [ "$(names c | tr '\n' ' ')" = "S1 S2 S3 " ] || fail "pending \"$bad\": snapshots changed: $(names c | tr '\n' ' ')"
    grep -q '^aside = data.img' c/snapshots.cfg || fail "pending \"$bad\": the disk set aside changed"
    ! grep -q '^pending' c/snapshots.cfg || fail "pending \"$bad\": still pending"
    q $T read c pv/m3; cmp c/data.img pv/d0 || fail "pending \"$bad\": the disk set aside was written"
done
rm -rf ca pm cm cx c ob oa pv
cmbdet="combine with a disk set aside (raw and VDI, $both runs incl. crash points repaired; $mcrash mid-merge crash points finished by combine; outside the folder refused; damaged pending values not misread)"

cd ..; rm -rf disk-snap-test
echo "PASS: disk snapshots: $detach, $cmb, $cmbdet, $lnk, resize (raw; VDI in place, blocks moved, two steps to 16T, $rcrash crash points each checked by qemu-img, finished, compacted clean; fixed, full, snapshots, busy refused), live snapshots (raw, VDI, VHD, VHDX: take, restore, refusals, $lcrash crash points), live push and switch on a running disk ($live), raw, VDI, vslop -create VDI, VHD and VHDX bases (take, restore, -keep, delete with merges; qemu-img checks the merged VDI and compares the merged VHD and VHDX; the created one resized, size limits refused), $crashes crash points each repaired (raw, VHD and VHDX bases), frozen bases kept unwritten, changed/missing images and a running VM refused, damaged snapshots.cfg refused, a VM folder that names files outside it refused (AUD-02/03), a disk outside named by vm.cfg works${frozen_checked:-}"
