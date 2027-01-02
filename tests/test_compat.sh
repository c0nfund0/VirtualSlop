#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tests/compat/* src/core/vslop_config.* src/manager_labels.h src/manager_core.h src/core/vslop_snap* src/core/snap_fmt.* src/disk/disk_snap* src/disk/disk_vdi.* src/disk/vdi_diff.* src/dev/dev_tpm.* src/dev/dev_fw.* src/ctl/control.*
# Formats frozen since 0.4 (docs/VM_FORMAT.md, docs/CONTROL_API.md): this
# vslop loads the files vslop 0.2, 0.3, 0.4, 0.5 and 0.6 wrote, kept in tests/compat/VER/
# (tests/compat/make_fixtures.sh wrote them with those releases):
#  1. vm.cfg as each release's manager wrote it: the options -config makes
#     of it are the ones that release made, and the manager reads and
#     writes it back to the same options (no hypervisor needed);
#  2. TPM state: the NV index that release's tests/test_tpm.c wrote reads
#     back (tests/test_tpm.c "again"; needs libtpms);
#  3. machine snapshots of the bootdemo floppy, one with -smp 2, -usb, a TPM
#     and an e1000e: loaded, resumed, the guest echoes the next keys;
#  4. disk snapshot trees: -snapshot VM list as that release listed it;
#     the VM starts on its current state, restores to each snapshot read the
#     disk as it was (differencing VDIs that release wrote), a live
#     snapshot of 0.3 restores into the running VM, a delete merges;
#  5. UEFI variables: OVMF's shell finds the variable set under that
#     release (needs OVMF_CODE_4M.fd);
#  6. the control port: every command line in that release's help is in
#     this one's, and "version" says API 1.
# 3-6 need /dev/kvm (else skipped, as 2 without libtpms).
set -e
cd "$(dirname "$0")/.."
TIDY="build/compat-test"; . tests/tidy.sh
T=build/compat-test
rm -rf $T; mkdir -p $T
RUN="python3 $PWD/tests/compat/compat_run.py"
OK=""; SKIP=""
fail() { echo "FAIL: compat: $1 (files in $T)"; exit 1; }

# 1. vm.cfg
cc -std=gnu11 -O1 -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $T/compat_cfg tests/compat/compat_cfg.c \
    src/core/vslop_config.c src/net/net_inet_proto.c src/net/net_seal.c
for V in 0.2 0.3 0.4 0.5 0.6; do
    n=0
    for f in tests/compat/$V/vmcfg/*.cfg; do
        b=$(basename "$f" .cfg)
        $T/compat_cfg expand "$f" >$T/$V-$b.args 2>$T/$V-$b.err || fail "$V $b.cfg: not read"
        cmp -s "tests/compat/$V/vmcfg/$b.args" $T/$V-$b.args ||
            { diff "tests/compat/$V/vmcfg/$b.args" $T/$V-$b.args; fail "$V $b.cfg: other options than vslop $V made of it"; }
        $T/compat_cfg rewrite "$f" >$T/$V-$b.rw.cfg || fail "$V $b.cfg: the manager does not read it"
        $T/compat_cfg expand $T/$V-$b.rw.cfg | sort >$T/$V-$b.rw.args
        # the same options; the manager orders them its own way and leaves
        # out "nested = off", the default (a hand-written format 1 file)
        grep -v '^-nested off$' "tests/compat/$V/vmcfg/$b.args" | sort >$T/$V-$b.sorted.args
        cmp -s $T/$V-$b.sorted.args $T/$V-$b.rw.args ||
            { diff $T/$V-$b.sorted.args $T/$V-$b.rw.args; fail "$V $b.cfg: written back by the manager, it means something else"; }
        n=$((n + 1))
    done
    OK="$OK $V:vm.cfg($n)"
done

# 1b. 0.6's groups and tags: a VM with them has the same vm.cfg and
# manager.cfg as one without (labels.cfg is a file of its own), which this
# tree's readers - and, when git has the tag, v0.4.3's, the formats being
# frozen since 0.4 - read as before
L=$T/labels
mkdir -p $L
$T/compat_cfg labels $L || fail "labels: the manager's files"
cmp -s $L/with/vm.cfg $L/without/vm.cfg || { diff $L/without/vm.cfg $L/with/vm.cfg; fail "labels: a group changes vm.cfg"; }
cmp -s $L/with/manager.cfg $L/without/manager.cfg || fail "labels: a group changes manager.cfg"
[ -f $L/with/labels.cfg ] && [ ! -f $L/without/labels.cfg ] || fail "labels: labels.cfg only with labels"
$T/compat_cfg expand $L/with/vm.cfg >$L/new.args && $T/compat_cfg side $L/with/manager.cfg >$L/new.side || fail "labels: not read"
OK="$OK labels"
if V43=$(git rev-parse -q --verify "v0.4.3^{commit}" 2>/dev/null) && mkdir -p $T/v0.4.3 && git archive "$V43" src | tar -x -C $T/v0.4.3 2>/dev/null &&
   cc -std=gnu11 -O1 -Wno-unused-function -I$T/v0.4.3/src -o $T/compat_cfg_043 tests/compat/compat_cfg.c $T/v0.4.3/src/core/vslop_config.c 2>$T/v0.4.3.err; then
    $T/compat_cfg_043 expand $L/with/vm.cfg >$L/old.args || fail "labels: vslop 0.4.3 refuses the vm.cfg of a VM with a group"
    cmp -s $L/new.args $L/old.args || { diff $L/old.args $L/new.args; fail "labels: vslop 0.4.3 reads other options"; }
    $T/compat_cfg_043 rewrite $L/with/vm.cfg >/dev/null || fail "labels: the 0.4.3 manager refuses the vm.cfg"
    $T/compat_cfg_043 side $L/with/manager.cfg >$L/old.side && cmp -s $L/new.side $L/old.side || fail "labels: the 0.4.3 manager reads manager.cfg otherwise"
    OK="$OK labels(0.4.3)"
else SKIP="$SKIP labels(0.4.3: no tag v0.4.3 in git)"; fi

# 2. TPM state
if make -s tpm-check 2>/dev/null && make -s build/test_tpm 2>/dev/null; then
    for V in 0.2 0.3 0.4 0.5 0.6; do
        cp tests/compat/$V/tpm/state $T/$V.tpm
        build/test_tpm again $T/$V.tpm >$T/$V-tpm.log 2>&1 || { cat $T/$V-tpm.log; fail "$V: the TPM state"; }
    done
    OK="$OK tpm"
else SKIP="$SKIP tpm(no libtpms)"; fi

if ! { [ -r /dev/kvm ] && [ -w /dev/kvm ]; }; then
    echo "PASS: compat:$OK (SKIP:$SKIP machine snapshots, disk snapshots, UEFI, control: no /dev/kvm)"
    exit 0
fi
make -s build/vslop
unset DISPLAY WAYLAND_DISPLAY
VS=$PWD/build/vslop

# 3. machine snapshots
for V in 0.2 0.3 0.4 0.5 0.6; do
    D=$T/$V-machine
    mkdir -p $D
    cp tests/bootdemo.img $D/
    for a in tests/compat/$V/machine/*.args; do
        n=$(basename "$a" .args)
        gzip -dc tests/compat/$V/machine/$n.snap.gz >$D/$n.snap
        [ -f tests/compat/$V/machine/$n.tpm ] && cp tests/compat/$V/machine/$n.tpm $D/
        # shellcheck disable=SC2046  # one option per line, none with spaces
        (cd $D && $RUN $VS $n.log "cmd pause" "cmd snapshot load $n.snap" "cmd resume" "cmd keys cd" \
            "text OK.*\\nabcd" -- $(cat "$OLDPWD/$a")) || { tail -n 5 $D/$n.log; fail "$V: machine snapshot $n"; }
    done
    OK="$OK $V:snapshots(basic,devices)"
done

# 4. disk snapshots
for V in 0.2 0.3 0.4 0.5 0.6; do
    D=$T/$V-diskvm
    cp -r tests/compat/$V/diskvm $D
    for f in $(find $D -name '*.gz'); do gzip -d "$f"; done
    # the raw base's modification time, as snapshots.cfg recorded it (git
    # does not keep it): on Linux nanoseconds since 1970, plus 1 (never 0)
    mt=$(sed -n 's/^image = [0-9]*,0,raw,{[^}]*},[0-9]*,\([0-9]*\),disk\.img$/\1/p' $D/snapshots.cfg)
    mt=$((mt - 1))
    touch -d "@$(echo "$mt" | sed 's/\([0-9]\{9\}\)$/.\1/')" $D/disk.img
    $VS -snapshot $D list >$T/$V-list.txt 2>&1 || { cat $T/$V-list.txt; fail "$V: -snapshot list"; }
    cmp -s $D/list.txt $T/$V-list.txt || { diff $D/list.txt $T/$V-list.txt; fail "$V: -snapshot list differs from $V's"; }
    disk() {   # disk TEXT [STEPS]: start the VM, its disk shows TEXT
        w=$1; shift
        $RUN $VS $D.log "text disk: $w" "$@" -- -config $D/vm.cfg || { tail -n 5 $D.log; fail "$V: $w"; }
    }
    if [ $V = 0.2 ]; then disk CCCCCCCC; else disk EEEEEEEE; fi
    $VS -snapshot $D restore first >>$D.ops 2>&1 || fail "$V: restore first"
    disk AAAAAAAA "cmd keys X" "text disk: XXXXXXXX"
    $VS -snapshot $D restore second >>$D.ops 2>&1 || fail "$V: restore second"
    disk BBBBBBBB
    if [ $V != 0.2 ]; then   # the live snapshot (0.3 on), into the running VM: its screen and its disk come back
        disk BBBBBBBB "cmd snapshot restore live" "text wrote D\\ndisk: DDDDDDDD" "cmd keys Y" "text disk: YYYYYYYY"
    fi
    $VS -snapshot $D delete second >>$D.ops 2>&1 || { cat $D.ops; fail "$V: delete second"; }
    $VS -snapshot $D repair >>$D.ops 2>&1 || { cat $D.ops; fail "$V: repair"; }
    if [ $V != 0.2 ]; then disk YYYYYYYY; else disk BBBBBBBB; fi
    $VS -snapshot $D restore first >>$D.ops 2>&1 || fail "$V: restore first after the delete"
    disk AAAAAAAA
    OK="$OK $V:disk-snapshots"
done

# 5. UEFI variables
C4=/usr/share/OVMF/OVMF_CODE_4M.fd
if [ -f $C4 ]; then
    G=11111111-2222-3333-4444-555555555555
    for V in 0.2 0.3 0.4 0.5 0.6; do
        gzip -dc tests/compat/$V/uefi/vars.fd.gz >$T/$V.vars
        $VS -bios $C4 -bios-vars $T/$V.vars -waitfor 'Shell> ' -keys "dmpstore -guid $G\r" -timeout 60 -settle 1500 \
            -expect "*val-$V*" </dev/null >$T/$V-uefi.log 2>&1 || { tail -n 20 $T/$V-uefi.log; fail "$V: the UEFI variable store"; }
    done
    OK="$OK uefi"
else SKIP="$SKIP uefi(no $C4)"; fi

# 6. the control port
$RUN $VS $T/help.log "cmd help" "save $T/help.txt" "cmd version" "reply ^vslop [0-9][^ ]* api 1$" \
    -- -m 16 -fda tests/bootdemo.img || fail "help, version"
for V in 0.2 0.3 0.4 0.5 0.6; do
    # each command's form: a help line's text up to two spaces, the
    # alternatives split at " / " and " | " forms kept whole
    sed -n 's/^  \([a-z][^ ]*\( [^ ][^ ]*\)*\)  .*/\1/p' tests/compat/$V/control/help.txt | while IFS= read -r c; do
        grep -q "^  $(printf '%s' "$c" | sed 's/[][\\.*^$]/\\&/g')  " $T/help.txt || { echo "missing: $c"; exit 1; }
    done || fail "$V: a control command of $V is not in this help any more"
done
OK="$OK control"
echo "PASS: compat:$OK${SKIP:+ (SKIP:$SKIP)}"
