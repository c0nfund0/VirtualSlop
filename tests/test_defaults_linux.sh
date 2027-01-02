#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/options.c src/ctl/agent.c src/dev/dev_tpm.c src/core/machine.c src/core/vslop_snap.c
# The defaults of 2026-12-19 with real guests on KVM:
#  1. Linux (Alpine's kernel, -kernel, nothing else): no SVM/VMX in
#     /proc/cpuinfo (nested is off by default), and the guest agent's
#     virtio-serial (1AF4:1043) on the PCI bus. With -nested: SVM/VMX when
#     this host's kvm_amd/kvm_intel has nested=1 (else vslop's note says
#     why). With -nested off -agent off: neither. -noapic -nested: refused.
#  2. tests/nested_on.S with -nested switches SVM (EFER.SVME) or VMX
#     (CR4.VMXE) on: "snapshot save" works and writes format 7 (the guest
#     hypervisor's state, KVM_GET_NESTED_STATE; since 0.6.5 - before, it was
#     refused); without -nested the CPU has neither and the save writes
#     format 5. tests/test_nested_snap_linux.sh loads such snapshots.
#  3. -bios + -hda (Ubuntu's kernel in build/ubk/vmlinuz, tpm_crb built in):
#     DISK.tpm is created (owner-only) and Linux finds the TPM; -tpm none:
#     no file, no TPM; a read-only disk: no TPM and a note.
# Needs /dev/kvm, build/test-vmlinuz + build/test-initrd.gz
# (tests/test_linux_boot.sh); part 2 gcc -m16 and ld; part 3 OVMF, a vslop
# built with libtpms and build/ubk/vmlinuz (see tests/test_tpm_ppi_linux.sh).
# Parts skip without what they need.
set -e
cd "$(dirname "$0")/.."
TIDY="build/defaults-test"; . tests/tidy.sh
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: defaults on KVM (no usable /dev/kvm)"; exit 0; }
[ -s build/test-vmlinuz ] && [ -s build/test-initrd.gz ] ||
    { echo "SKIP: defaults on KVM (needs build/test-vmlinuz and build/test-initrd.gz: run tests/test_linux_boot.sh)"; exit 0; }
make -s build/vslop
W=build/defaults-test
rm -rf $W; mkdir -p $W
unset DISPLAY WAYLAND_DISPLAY
fails=0; skipped=""
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }

# 1. Linux sees no nested virtualization unless asked for, and the agent's port
KEYS='echo V$(grep -c -w -E "svm|vmx" /proc/cpuinfo)V; for d in /sys/bus/pci/devices/*; do echo P$(cat $d/vendor):$(cat $d/device)P; done; echo vslop-$((6*7)); poweroff -f\r'
boot() {   # boot LOG ARGS...
    log=$1; shift
    build/vslop "$@" -kernel build/test-vmlinuz -initrd build/test-initrd.gz -timeout 90 -settle 2500 \
        -failon 'Kernel panic' -keys "$KEYS" -expect 'vslop-42' </dev/null >"$log" 2>&1 || true
}
virt() { grep -a -o 'V[0-9]*V' "$1" | tail -1 | tr -d V; }
NESTED=$(cat /sys/module/kvm_amd/parameters/nested /sys/module/kvm_intel/parameters/nested 2>/dev/null | head -1)
boot $W/default.log
[ "$(virt $W/default.log)" = 0 ] && ! grep -q 'nested virtualization' $W/default.log &&
    ok "no options: no SVM/VMX in the guest, no note" || bad "no options: SVM/VMX $(virt $W/default.log), $(grep nested $W/default.log)"
grep -a -q 'P0x1af4:0x1043P' $W/default.log && ok "no options: the agent's virtio-serial (1af4:1043) is there" ||
    bad "no options: no 1af4:1043 on the PCI bus"
boot $W/off.log -nested off -agent off
[ "$(virt $W/off.log)" = 0 ] && ! grep -a -q 'P0x1af4:0x1043P' $W/off.log && ! grep -q 'nested virtualization' $W/off.log &&
    ok "-nested off -agent off: no SVM/VMX, no agent port, no note" || bad "-nested off -agent off: $(virt $W/off.log) / $(grep -a -c 1043 $W/off.log)"
boot $W/on.log -nested
if [ "$NESTED" = 1 ] || [ "$NESTED" = Y ]; then
    n=$(virt $W/on.log)
    [ -n "$n" ] && [ "$n" -ge 1 ] && grep -q 'nested virtualization: on' $W/on.log &&
        ok "-nested: the guest sees SVM/VMX ($n CPU line(s))" || bad "-nested: no SVM/VMX in the guest (${n:-no answer})"
else
    [ "$(virt $W/on.log)" = 0 ] && grep -q 'nested virtualization: off: this host' $W/on.log &&
        ok "-nested: host without nested=1, vslop says so" || bad "-nested: no note about the host's nested=0"
fi
set +e; build/vslop -noapic -nested -kernel build/test-vmlinuz -timeout 5 </dev/null >$W/both.log 2>&1; rc=$?; set -e
[ $rc != 0 ] && grep -q 'needs the APIC' $W/both.log && ok "-noapic -nested: refused" || bad "-noapic -nested: exit $rc"

# 2. snapshot save while the guest has SVM/VMX on
if gcc -m16 -c tests/nested_on.S -o $W/n.o 2>/dev/null && ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o $W/n.img $W/n.o 2>/dev/null; then
    truncate -s 1474560 $W/n.img
    . tests/free_port.sh; PORT=$(free_port)
    TOK=nested-$$-token
    CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
    snaptry() {   # snaptry LOG NAME ARGS...: boot n.img, wait for its line, try a snapshot; $r = the answer, $line
        log=$1; name=$2; shift 2
        timeout 60 build/vslop -fda $W/n.img -snapdir $W "$@" -control 127.0.0.1:$PORT,token=$TOK </dev/null >"$log" 2>&1 &
        pid=$!
        i=0; until $CTL text 2>/dev/null | grep -q 'nested test:' || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
        line=$($CTL text 2>/dev/null | grep -o 'nested test: [A-Za-z ]*' | head -1)
        $CTL pause >/dev/null 2>&1 || true
        r=$($CTL snapshot save $name 2>&1 || true)
        $CTL poweroff >/dev/null 2>&1 || true
        wait $pid 2>/dev/null || true
    }
    snaptry $W/snap-on.log on.snap -nested
    case "$line" in
    *"SVME on"*|*"VMXE on"*)
        f=$(od -An -tu4 -j4 -N4 $W/on.snap 2>/dev/null | tr -d ' ')
        echo "$r" | grep -q '^OK snapshot saved' && [ "$f" = 7 ] && ok "$line: snapshot saved, format 7" ||
            bad "$line: snapshot save: $r (format ${f:-none})";;
    *"none"*) skipped="$skipped snapshot-refusal(host offers no SVM/VMX)"; echo "  skip: the CPU shows no SVM/VMX (nested=0 on this host)";;
    *) bad "nested_on.S printed nothing: $line";;
    esac
    snaptry $W/snap-off.log off.snap
    case "$line" in
    *"none"*) f=$(od -An -tu4 -j4 -N4 $W/off.snap 2>/dev/null | tr -d ' ')
        echo "$r" | grep -q '^OK snapshot saved' && [ "$f" = 5 ] && ok "no -nested: $line, snapshot saved (format 5)" || bad "no -nested: $r (format ${f:-none})";;
    *) bad "no -nested: the guest still found SVM/VMX: $line";;
    esac
else
    skipped="$skipped snapshot-refusal(gcc -m16/ld)"
fi

# 3. the default TPM: -bios + -hda
OVMF=/usr/share/ovmf/OVMF.fd
. tests/vslop_features.sh
if [ -f $OVMF ] && [ -s build/ubk/vmlinuz ] && vslop_has tpm; then
    TKEYS='echo T$(ls /sys/class/tpm 2>/dev/null | tr -d "\n")T; echo vslop-$((6*7)); poweroff -f\r'
    tboot() {   # tboot LOG ARGS...
        log=$1; shift
        build/vslop -bios $OVMF -m 1024 "$@" -kernel build/ubk/vmlinuz -initrd build/test-initrd.gz -append console=ttyS0 \
            -timeout 240 -settle 2500 -failon 'Kernel panic' -keys "$TKEYS" -expect 'vslop-42' </dev/null >"$log" 2>&1 || true
    }
    truncate -s 64M $W/disk.img
    tboot $W/tpm.log -hda $W/disk.img
    mode=$(stat -c %a $W/disk.img.tpm 2>/dev/null || echo none)
    grep -a -q 'Ttpm0T' $W/tpm.log && [ -s $W/disk.img.tpm ] && [ "$mode" = 600 ] &&
        grep -q "TPM 2.0, state in $W/disk.img.tpm" $W/tpm.log &&
        ok "-bios -hda: $W/disk.img.tpm made (mode $mode), Linux has tpm0" ||
        bad "-bios -hda: default TPM ($(grep -a -o 'T[a-z0-9]*T' $W/tpm.log | tail -1), file mode $mode)"
    rm -f $W/disk.img.tpm
    tboot $W/none.log -hda $W/disk.img -tpm none
    grep -a -q 'TT' $W/none.log && [ ! -e $W/disk.img.tpm ] && ok "-tpm none: no file, no TPM in Linux" ||
        bad "-tpm none: $(grep -a -o 'T[a-z0-9]*T' $W/none.log | tail -1)"
    cp $W/disk.img $W/ro.img; chmod 444 $W/ro.img
    tboot $W/ro.log -hda $W/ro.img
    grep -a -q 'TT' $W/ro.log && [ ! -e $W/ro.img.tpm ] && grep -q 'no TPM: the disk is opened read-only' $W/ro.log &&
        ok "read-only disk: no default TPM, a note" || bad "read-only disk: $(grep -a -o 'T[a-z0-9]*T' $W/ro.log | tail -1)"
    chmod 644 $W/ro.img
else
    skipped="$skipped default-TPM(needs $OVMF, build/ubk/vmlinuz, vslop with libtpms)"
fi

if [ $fails = 0 ]; then
    echo "PASS: defaults on KVM (nested off unless -nested, agent port, -noapic -nested refused, snapshot with SVM/VMX on, default TPM)${skipped:+; skipped:$skipped}"
    rm -rf $W
else
    echo "FAIL: defaults on KVM: $fails checks (logs in $W)"
    exit 1
fi
