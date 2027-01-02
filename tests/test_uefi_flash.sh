#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_fwcfg.* src/core/fw_bundled.h
# -bios-vars on KVM with real OVMF builds (src/dev/dev_fw.c, src/dev/dev_pflash.c):
#  1. one image (/usr/share/ovmf/OVMF.fd, which has a UEFI shell): a
#     variable set with the shell's setvar is there on the next run, and
#     not without -bios-vars;
#  2. split OVMF_CODE_4M.fd + a copy of OVMF_VARS_4M.fd: the same;
#  3. Linux writes a variable through efivarfs (UEFI runtime services, so
#     the flash after ExitBootServices) and reads it back on the next run;
#  4. Secure Boot: OVMF_CODE_4M.fd + a copy of OVMF_VARS_4M.ms.fd
#     (Microsoft's KEK/db enrolled) boots Microsoft-signed shim -> signed
#     GRUB -> Canonical-signed kernel with "Secure boot enabled", and the
#     unsigned UEFI shell is refused (Security Violation).
# Needs /dev/kvm; each part is skipped when what it needs is missing:
# Ubuntu's ovmf package, Ubuntu's signed kernel in build/ubk/vmlinuz
# (see tests/test_tpm_ppi_linux.sh), shim-signed, grub-efi-amd64-signed,
# mtools and dosfstools, build/test-initrd.gz (tests/test_linux_boot.sh).
# OVMF_CODE=FILE OVMF_VARS=FILE run parts 2-4 with another split firmware,
# e.g. tools/build_ovmf.sh's build/ovmf/OVMF_CODE.fd + OVMF_VARS.fd (4 MB
# layout, so part 4 still uses Ubuntu's OVMF_VARS_4M.ms.fd for the keys
# (OVMF_VARS_MS=FILE overrides that template).
#  5. bios = bundled:OVMF.fd in a vm.cfg (core/fw_bundled.h): a copy of
#     vslop with the firmware in its firmware/ folder, as in the Linux
#     tarball, boots it to the UEFI shell; without the file, refused.
# Add OVMF_NO_SHELL=1 for a build without the UEFI shell (EDK2 leaves it out
# of Secure Boot builds since 2024): part 2 and part 4's shell check skip.
cd "$(dirname "$0")/.."
TIDY="build/uefi-flash-test"; . tests/tidy.sh
[ -w /dev/kvm ] || { echo "SKIP: UEFI flash test (no /dev/kvm)"; exit 0; }
[ -x build/vslop ] || { echo "FAIL: build/vslop missing (make)"; exit 1; }
T=build/uefi-flash-test
rm -rf $T; mkdir -p $T
G=11111111-2222-3333-4444-555555555555
OK=""; SKIP=""
fail() { echo "FAIL: UEFI flash: $1 (logs in $T)"; exit 1; }
shell() {  # $1 log, $2 keys, $3 expected text, then vslop options
    log=$1 k=$2 e=$3; shift 3
    build/vslop "$@" -waitfor 'Shell> ' -keys "$k" -timeout ${TMO:-60} -settle 1500 -expect "$e" </dev/null >"$T/$log" 2>&1
}

# 1 + 2: the UEFI shell's setvar / dmpstore
persist() {  # $1 name, then -bios ... options
    n=$1; shift
    shell $n-1.log "setvar V$n -guid $G -nv -rt -bs =\"val-$n\"\rdmpstore -guid $G\r" "*val-$n*" "$@" ||
        fail "$n: setvar did not take"
    shell $n-2.log "dmpstore -guid $G\r" "*val-$n*" "$@" || fail "$n: the variable is gone on the next run"
}
O1=/usr/share/ovmf/OVMF.fd
if [ -f $O1 ] && build/vslop -bios $O1 -batch -timeout 30 -settle 8000 2>&1 | grep -q 'Shell>'; then
    persist one -bios $O1 -bios-vars $T/one.vars
    # (it passes by not finding the text: a short timeout, the shell is up in ~10 s)
    TMO=25 shell one-3.log "dmpstore -guid $G\r" "*val-one*" -bios $O1 && fail "one: a variable kept without -bios-vars"
    OK="$OK one-image"
else SKIP="$SKIP one-image(no OVMF.fd with a shell)"; fi
C4=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd} V4=${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}
if [ -f $C4 ] && [ -f $V4 ] && [ "${OVMF_NO_SHELL:-0}" != 1 ]; then
    build/vslop -bios $C4 -bios-vars $T/split.vars -batch -timeout 5 2>&1 | grep -q 'copy the OVMF_VARS' ||
        fail "split: a missing vars file was not refused"
    cp $V4 $T/split.vars; chmod u+w $T/split.vars
    persist split -bios $C4 -bios-vars $T/split.vars
    OK="$OK split"
else SKIP="$SKIP split(no OVMF_CODE_4M.fd or no shell)"; fi

# 3: Linux, efivarfs
K=build/ubk/vmlinuz
lx() {  # $1 log, $2 keys, then options
    log=$1 k=$2; shift 2
    build/vslop "$@" -smp 2 -timeout 120 -settle 3000 -failon 'Oops|Kernel panic' -keys "$k" \
        -expect 'vslop-42' </dev/null >"$T/$log" 2>&1
}
if [ -f $O1 ] && [ -f $K ] && [ -f build/test-initrd.gz ]; then
    F=/sys/firmware/efi/efivars/VslopLx-$G
    M="mount -t efivarfs none /sys/firmware/efi/efivars"
    lx linux-1.log "$M; printf '\\\\007\\\\000\\\\000\\\\000linuxnv' > $F && echo vslop-\$((6*7)); poweroff -f\r" \
        -bios $O1 -bios-vars $T/linux.vars -kernel $K -initrd build/test-initrd.gz -append console=ttyS0 ||
        fail "linux: writing an efivarfs variable failed"
    lx linux-2.log "$M; [ \$(tail -c 7 $F) = linuxnv ] && echo vslop-\$((6*7)); poweroff -f\r" \
        -bios $O1 -bios-vars $T/linux.vars -kernel $K -initrd build/test-initrd.gz -append console=ttyS0 ||
        fail "linux: the variable is not there on the next run"
    OK="$OK linux-efivarfs"
else SKIP="$SKIP linux(no $K or initrd)"; fi

# 4: Secure Boot
SH=/usr/lib/shim/shimx64.efi.signed GR=/usr/lib/grub/x86_64-efi-signed/grubx64.efi.signed
VMS=${OVMF_VARS_MS:-/usr/share/OVMF/OVMF_VARS_4M.ms.fd}
if [ -f $C4 ] && [ -f $VMS ] && [ -f $SH ] && [ -f $GR ] && [ -f $K ] && [ -f build/test-initrd.gz ] &&
   command -v mkfs.vfat >/dev/null && command -v mcopy >/dev/null; then
    D=$T/sb.img
    export MTOOLS_SKIP_CHECK=1
    mkfs.vfat -C $D 65536 >/dev/null && mmd -i $D ::/EFI ::/EFI/BOOT ::/EFI/ubuntu &&
    mcopy -i $D $SH ::/EFI/BOOT/BOOTX64.EFI && mcopy -i $D $GR ::/EFI/BOOT/grubx64.efi &&
    printf 'set timeout=0\nmenuentry sb {\n linux /vmlinuz console=ttyS0\n initrd /initrd.gz\n}\n' >$T/grub.cfg &&
    mcopy -i $D $T/grub.cfg ::/EFI/ubuntu/grub.cfg && mcopy -i $D $K ::/vmlinuz &&
    mcopy -i $D build/test-initrd.gz ::/initrd.gz || fail "secure boot: cannot build the boot disk"
    cp $VMS $T/sb.vars; chmod u+w $T/sb.vars
    for run in 1 2; do
        lx sb-$run.log "dmesg | grep -q 'Secure boot enabled' && echo vslop-\$((6*7)); poweroff -f\r" \
            -bios $C4 -bios-vars $T/sb.vars -hda $D && continue
        # Ubuntu 24.04's OVMF (2024.02) boots this with Secure Boot off: its
        # non-SMM OVMF_CODE_4M.fd does not enforce it (docs/QUESTIONS.md).
        # 22.04's (2022.02, the one run on Windows) does.
        if [ $run = 1 ] && grep -a -q 'secureboot: Secure boot disabled' $T/sb-1.log; then
            echo "SKIP: secure boot: this OVMF ($(dpkg-query -W -f '${Version}' ovmf 2>/dev/null || echo ?)) boots with Secure Boot off without SMM"
            SB_OFF=1; break
        fi
        fail "secure boot: run $run did not boot with Secure Boot on"
    done
    if [ -z "${SB_OFF:-}" ]; then
        [ "${OVMF_NO_SHELL:-0}" = 1 ] || grep -a -q 'Internal Shell.*Security Violation' $T/sb-1.log ||
            fail "secure boot: the unsigned shell was not refused"
        OK="$OK secure-boot"
    else SKIP="$SKIP secure-boot(this OVMF does not enforce it without SMM)"; fi
else SKIP="$SKIP secure-boot(needs ovmf, shim-signed, grub-efi-amd64-signed, mtools, $K)"; fi

# 5: bundled:NAME, the firmware that comes with vslop
if [ -f $O1 ]; then
    mkdir -p $T/inst/firmware $T/vm
    cp build/vslop $T/inst/vslop
    printf 'bios = bundled:OVMF.fd\n' >$T/vm/vm.cfg
    $T/inst/vslop -config $T/vm/vm.cfg -batch -timeout 5 >$T/bundled-0.log 2>&1 && fail "bundled: started without the firmware"
    grep -q "OVMF.fd is not in .*inst nor in its firmware folder" $T/bundled-0.log || fail "bundled: the missing firmware's message"
    cp $O1 $T/inst/firmware/OVMF.fd
    $T/inst/vslop -config $T/vm/vm.cfg -batch -timeout 30 -settle 8000 2>&1 | grep -q 'Shell>' || fail "bundled: bios = bundled:OVMF.fd did not boot"
    printf 'bios = bundled:../OVMF.fd\n' >$T/vm/vm.cfg
    $T/inst/vslop -config $T/vm/vm.cfg -batch -timeout 5 >$T/bundled-1.log 2>&1 && fail "bundled: a path after bundled: was taken"
    grep -q "not a firmware file vslop comes with" $T/bundled-1.log || fail "bundled: a path's message"
    OK="$OK bundled"
else SKIP="$SKIP bundled(no $O1)"; fi

[ -n "$OK" ] || { echo "SKIP: UEFI flash test:$SKIP"; exit 0; }
echo "PASS: UEFI flash (-bios-vars):$OK${SKIP:+; skipped:$SKIP}"
rm -f $T/*.img
