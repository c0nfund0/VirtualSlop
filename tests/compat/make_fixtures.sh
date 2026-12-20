#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Writes tests/compat/VER/: files an older vslop wrote, which
# tests/test_compat.sh loads with this one (formats frozen since 0.4:
# docs/VM_FORMAT.md, docs/CONTROL_API.md). Run once per release, by hand,
# with that release built in a scratch worktree; the fixtures are then
# committed and never written again:
#
#   git worktree add --detach build/old-0.3.0 v0.3.0
#   ln -s "$PWD/build/third_party" build/old-0.3.0/build/third_party   # libtpms
#   make -C build/old-0.3.0 build/vslop build/test_tpm
#   tests/compat/make_fixtures.sh build/old-0.3.0 0.3
#
# What it writes (VER/README lists it too):
#   vmcfg/*.cfg + *.args   vm.cfg as that vslop-manager writes it (each
#                          preset and one with every field), a format 1 file,
#                          and the options that vslop's -config made of each
#   machine/*.snap.gz + *.args + *.tpm   machine snapshots (snapshot save) of
#                          the bootdemo floppy after typing "ab"; the options
#                          to load each with
#   diskvm/               a VM folder with disk snapshots (snapshots.cfg,
#                          differencing VDIs written by that vslop through a
#                          guest, tests/compat/diskmark.S); 0.3 also a live
#                          snapshot (a state file); list.txt is that vslop's
#                          "-snapshot VM list"
#   tpm/state              a TPM state file with an NV index (that release's
#                          tests/test_tpm.c "first")
#   uefi/vars.fd.gz        a UEFI variable store (OVMF_VARS_4M.fd) with the
#                          variable VCompat set through the UEFI shell
#   control/help.txt       the control port's help
# No secrets, no host paths: every path is relative or a made-up one.
set -e
cd "$(dirname "$0")/../.."
[ $# = 2 ] || { echo "usage: tests/compat/make_fixtures.sh OLD_TREE VER"; exit 2; }
OLD=$(cd "$1" && pwd) VER=$2
O=$OLD/build/vslop
[ -x "$O" ] || { echo "no $O: build that tree first"; exit 1; }
[ -w /dev/kvm ] || { echo "needs /dev/kvm"; exit 1; }
OUT=$PWD/tests/compat/$VER
W=$PWD/build/compat-gen/$VER
RUN="python3 $PWD/tests/compat/compat_run.py"
rm -rf "$OUT" "$W"; mkdir -p "$OUT" "$W"
unset DISPLAY WAYLAND_DISPLAY
"$O" -version 2>&1 | head -n 1 >"$OUT/VERSION"

# --- vm.cfg
mkdir -p "$OUT/vmcfg"
cc -std=gnu11 -O1 -Wno-unused-function -I"$OLD/src" -o "$W/compat_cfg" tests/compat/compat_cfg.c "$OLD/src/core/vslop_config.c"
"$W/compat_cfg" write "$OUT/vmcfg"
cat >"$OUT/vmcfg/format1.cfg" <<'EOF'
# Windows 11 (format 1: no format line, hda/cdrom/net as in the first vm.cfg)
m      = 8192
smp    = 2
bios   = C:\vslop\OVMF.fd
hda    = win11.img
cdrom  = D:\iso\Win11 23H2.iso
tpm    = win11.tpm
usb
net    = user
nested = off
sandbox
-rtc local
EOF
for f in "$OUT"/vmcfg/*.cfg; do "$W/compat_cfg" expand "$f" >"${f%.cfg}.args"; done

# --- machine snapshots
mkdir -p "$OUT/machine"
cp tests/bootdemo.img "$W/"
snap() {   # snap NAME OPTIONS...: the options (one per line) and the snapshot
    n=$1; shift
    printf '%s\n' "$@" >"$OUT/machine/$n.args"
    (cd "$W" && $RUN "$O" "$n.log" "text vslop test OK" "cmd keys ab" "text OK.*\\nab" "cmd pause" \
        "cmd snapshot save $n.snap" -- "$@") || { cat "$W/$n.log"; exit 1; }
    gzip -9 -n -c "$W/$n.snap" >"$OUT/machine/$n.snap.gz"
}
snap basic -m 16 -fda bootdemo.img
snap devices -m 16 -smp 2 -usb -tpm devices.tpm -net user,model=e1000e -fda bootdemo.img
cp "$W/devices.tpm" "$OUT/machine/devices.tpm"
(cd "$W" && $RUN "$O" help.log "cmd help" "save help.txt" -- -m 16 -fda bootdemo.img)
mkdir -p "$OUT/control"; cp "$W/help.txt" "$OUT/control/help.txt"

# --- disk snapshots
gcc -m16 -c tests/compat/diskmark.S -o "$W/diskmark.o"
ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o "$W/diskmark.img" "$W/diskmark.o"
truncate -s 1474560 "$W/diskmark.img"
V="$W/diskvm"
mkdir -p "$V"
cp "$W/diskmark.img" "$V/"
(cd "$V" && "$O" -create disk.img 1)
printf AAAAAAAA | dd of="$V/disk.img" conv=notrunc 2>/dev/null
printf '# a VM with disk snapshots, written by vslop %s\nformat = 2\nname = Disk VM\nm = 16\nfda = diskmark.img\nhda = disk.img\nboot = a\n' "$VER" >"$V/vm.cfg"
mark() {   # mark K [STEPS...]: start the VM, type K, more steps, switch off
    k=$1; shift
    $RUN "$O" "$W/mark-$k.log" "text disk: " "cmd keys $k" "text disk: $k$k$k$k$k$k$k$k" "$@" -- -config "$V/vm.cfg" ||
        { cat "$W/mark-$k.log"; exit 1; }
}
"$O" -snapshot "$V" take first -note 'the raw disk\nAAAAAAAA'
mark B
"$O" -snapshot "$V" take second
mark C
if [ "$VER" != 0.2 ]; then   # 0.3: a live snapshot (running state), then one more write
    mark D "cmd snapshot take live" "cmd keys E" "text disk: EEEEEEEE"
fi
"$O" -snapshot "$V" list >"$W/list.txt"
mkdir -p "$OUT/diskvm/Snapshots"
cp "$V/vm.cfg" "$V/snapshots.cfg" "$W/list.txt" "$OUT/diskvm/"
gzip -9 -n -c "$V/disk.img" >"$OUT/diskvm/disk.img.gz"
gzip -9 -n -c "$V/diskmark.img" >"$OUT/diskvm/diskmark.img.gz"
for f in "$V"/Snapshots/*; do gzip -9 -n -c "$f" >"$OUT/diskvm/Snapshots/$(basename "$f").gz"; done

# --- TPM state
if [ -x "$OLD/build/test_tpm" ]; then
    mkdir -p "$OUT/tpm"
    "$OLD/build/test_tpm" first "$W/tpm.state" >"$W/tpm.log"
    cp "$W/tpm.state" "$OUT/tpm/state"
else echo "no $OLD/build/test_tpm: no TPM fixture (make build/test_tpm there)"; fi

# --- UEFI variables
C4=/usr/share/OVMF/OVMF_CODE_4M.fd V4=/usr/share/OVMF/OVMF_VARS_4M.fd
if [ -f $C4 ] && [ -f $V4 ]; then
    mkdir -p "$OUT/uefi"
    cp $V4 "$W/vars.fd"; chmod u+w "$W/vars.fd"
    G=11111111-2222-3333-4444-555555555555
    "$O" -bios $C4 -bios-vars "$W/vars.fd" -waitfor 'Shell> ' -keys "setvar VCompat -guid $G -nv -rt -bs =\"val-$VER\"\rdmpstore -guid $G\r" \
        -timeout 60 -settle 1500 -expect "*val-$VER*" </dev/null >"$W/uefi.log" 2>&1 || { cat "$W/uefi.log"; exit 1; }
    gzip -9 -n -c "$W/vars.fd" >"$OUT/uefi/vars.fd.gz"
else echo "no $C4: no UEFI fixture"; fi
du -sh "$OUT"
