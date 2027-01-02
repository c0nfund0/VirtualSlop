#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# TPM 2.0 (src/dev/dev_tpm.c + libtpms): tests/test_tpm.c drives the CRB device
# like a guest driver; then a second process starts from the saved state
# file and finds the NV index the first one wrote. No hypervisor needed.
# TPM_WINE=1: also the Windows build of the test (MinGW libtpms from
# tools/build_mingw_tpm.sh) under Wine. Off by default: a new Wine prefix
# takes about 1 GB.
set -e
cd "$(dirname "$0")/.."
TIDY="build/tpm-snap-kvm build/tpm-test-state"; . tests/tidy.sh
make -s tpm-check 2>/dev/null || { echo "SKIP: TPM test (built without libtpms: see tools/fetch_libtpms.sh)"; exit 0; }
make -s build/test_tpm
S=build/tpm-test-state
rm -f $S $S.new
build/test_tpm first $S
[ -s $S ] || { echo "FAIL: no TPM state file written"; exit 1; }
build/test_tpm again $S
N=$(wc -c <$S)
rm -f $S
TPM_SYNC=1 build/test_tpm first $S >/dev/null   # no worker thread: in the START write, as before
TPM_SYNC=1 build/test_tpm again $S >/dev/null
rm -f $S
# -tpm-protect user (stand-in for DPAPI here; the real one under Wine below)
protect_round() {   # $1: how to run the test program
    rm -f $S
    $1 first $S >/dev/null
    head -c 8 $S | grep -q vslopTPM && { echo "FAIL: TPM: encrypted without -tpm-protect"; exit 1; }
    TPM_PROTECT=user $1 again $S >$S.log 2>&1      # plain -> encrypted at the start, NV index still there
    grep -q "is now encrypted for this Windows user" $S.log || { cat $S.log; echo "FAIL: TPM: the conversion was not said"; exit 1; }
    [ "$(head -c 8 $S)" = vslopTPM ] || { echo "FAIL: TPM: -tpm-protect user did not encrypt the plain state file"; exit 1; }
    TPM_PROTECT=user $1 again $S >$S.log 2>&1      # encrypted, kept encrypted (the exit save too)
    grep -q "is encrypted for this Windows user" $S.log || { cat $S.log; echo "FAIL: TPM: an encrypted start did not say so"; exit 1; }
    [ "$(head -c 8 $S)" = vslopTPM ] || { echo "FAIL: TPM: the encrypted state was saved plain"; exit 1; }
    cp $S $S.enc
    if TPM_PROTECT=user TPM_UUID=b $1 again $S >$S.log 2>&1; then echo "FAIL: TPM: another VM's UUID opened the state"; exit 1; fi
    grep -q "BitLocker" $S.log || { cat $S.log; echo "FAIL: TPM: no reason given for the refusal"; exit 1; }
    cmp -s $S $S.enc || { echo "FAIL: TPM: a refused start changed the state file"; exit 1; }
    $1 again $S >$S.log 2>&1                       # protection off: decrypted back, NV index still there
    grep -q "is now plain again" $S.log || { cat $S.log; echo "FAIL: TPM: the decryption was not said"; exit 1; }
    head -c 8 $S | grep -q vslopTPM && { echo "FAIL: TPM: -tpm-protect none did not decrypt the state file"; exit 1; }
    $1 again $S >/dev/null
    rm -f $S
    TPM_PROTECT=user $1 first $S >$S.log 2>&1      # a new TPM, encrypted from its first save
    grep -q "encrypted for this Windows user (-tpm-protect user); a new TPM" $S.log || { cat $S.log; echo "FAIL: TPM: a new encrypted TPM was not said"; exit 1; }
    [ "$(head -c 8 $S)" = vslopTPM ] || { echo "FAIL: TPM: a new encrypted TPM was saved plain"; exit 1; }
    TPM_PROTECT=user $1 again $S >/dev/null
    rm -f $S $S.enc $S.log
}
protect_round build/test_tpm
TPM_SYNC=1 protect_round build/test_tpm
# machine snapshots: the TPM1 section (the permanent state, rolled back on
# load; sealed under -tpm-protect user), damaged ones refused, TPM0's hash rule
snap_round() {   # $1: how to run the test program
    for p in none user; do
        rm -f $S
        TPM_PROTECT=$p $1 snap $S >$S.log 2>&1 || { cat $S.log; echo "FAIL: TPM: snapshot test (-tpm-protect $p)"; exit 1; }
    done
    rm -f $S $S.log
}
snap_round build/test_tpm
TPM_SYNC=1 snap_round build/test_tpm
# the worker thread against CPU 0's poll, which writes the state file
# (SEC-013), under ThreadSanitizer (libtpms itself is not instrumented)
L=${LIBTPMS_DIR:-build/third_party/libtpms}
if cc -O1 -g -fsanitize=thread -std=gnu11 -DVSLOP_TPM -I$L/include -Isrc -Wno-unused-function -pthread \
      -Itests -o build/test_tpm_tsan tests/test_tpm.c src/dev/dev_tpm.c src/dev/tpm_file.c src/dev/dev_acpi.c src/core/guest_mem.c \
      src/core/snap_fmt.c $L/lib/libtpms.a -lcrypto 2>/dev/null; then
    RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"
    $RUN build/test_tpm_tsan first $S >/dev/null 2>build/test_tpm_tsan.log &&
        $RUN build/test_tpm_tsan again $S >/dev/null 2>>build/test_tpm_tsan.log &&
        TPM_PROTECT=user $RUN build/test_tpm_tsan again $S >/dev/null 2>>build/test_tpm_tsan.log &&
        TPM_PROTECT=user $RUN build/test_tpm_tsan again $S >/dev/null 2>>build/test_tpm_tsan.log &&
        rm -f $S && $RUN build/test_tpm_tsan snap $S >/dev/null 2>>build/test_tpm_tsan.log &&
        rm -f $S && TPM_PROTECT=user $RUN build/test_tpm_tsan snap $S >/dev/null 2>>build/test_tpm_tsan.log ||
        { cat build/test_tpm_tsan.log; echo "FAIL: TPM test under TSan"; exit 1; }
    ! grep -q "ThreadSanitizer" build/test_tpm_tsan.log || { cat build/test_tpm_tsan.log; echo "FAIL: TPM: TSan report"; exit 1; }
    rm -f $S
    T=", under TSan"
fi
if [ "$TPM_WINE" = 1 ]; then
    command -v wine >/dev/null || { echo "FAIL: TPM_WINE=1 but no wine"; exit 1; }
    make -s build/test_tpm.exe
    WINEDEBUG=-all wine build/test_tpm.exe first $S
    WINEDEBUG=-all wine build/test_tpm.exe again $S
    rm -f $S
    protect_round "env WINEDEBUG=-all wine build/test_tpm.exe"   # the real DPAPI
    snap_round "env WINEDEBUG=-all wine build/test_tpm.exe"
    W=", and the Windows build under Wine (with -tpm-protect user through DPAPI)"
fi
# review D24: the real vslop leaves the state file readable by its user
# only (host_file_private(): mode 0600), new or found world-readable
if [ -r /dev/kvm ] && [ -w /dev/kvm ] && [ -x build/vslop ]; then
    for how in new old; do
        rm -f $S; [ $how = old ] && { : >$S; chmod 644 $S; }
        build/vslop -fda tests/bootdemo.img -tpm $S -keys 'hi\e' -expect 'vslop test OK' -timeout 20 >/dev/null 2>&1 ||
            { echo "FAIL: TPM: vslop -tpm ($how file) did not boot bootdemo"; exit 1; }
        [ "$(stat -c %a $S)" = 600 ] || { echo "FAIL: TPM: $how state file is mode $(stat -c %a $S), not 600"; exit 1; }
    done
    rm -f $S
    # AUD-13: host_save_file must not write through a pre-planted NAME.new
    # symlink: the temp name is random, O_EXCL|O_NOFOLLOW (POSIX) /
    # CREATE_NEW + reparse-point open (Windows)
    rm -f $S $S.new $S.victim
    echo KEEPME >$S.victim
    ln -s $S.victim $S.new
    build/vslop -fda tests/bootdemo.img -tpm $S -keys 'hi\\e' -expect 'vslop test OK' -timeout 20 >/dev/null 2>&1 ||
        { echo "FAIL: TPM: vslop -tpm (planted .new symlink) did not boot bootdemo"; exit 1; }
    [ -L $S.new ] || { echo "FAIL: AUD-13: $S.new was replaced (old code renamed the symlink away)"; exit 1; }
    [ "$(cat $S.victim)" = KEEPME ] || { echo "FAIL: AUD-13: the planted $S.new symlink was followed, victim clobbered"; exit 1; }
    [ -s $S ] && [ ! -L $S ] || { echo "FAIL: AUD-13: no real state file written"; exit 1; }
    rm -f $S $S.new $S.victim
    # -tpm-protect: the Linux build refuses user, and an encrypted state file
    # (here from the stand-in DPAPI) with the reason, leaving it as it was
    if build/vslop -fda tests/bootdemo.img -tpm $S -tpm-protect user -timeout 5 >$S.log 2>&1; then
        echo "FAIL: TPM: the Linux build took -tpm-protect user"; exit 1; fi
    grep -q "only none in this build" $S.log || { cat $S.log; echo "FAIL: TPM: -tpm-protect user refused without the reason"; exit 1; }
    TPM_PROTECT=user build/test_tpm first $S >/dev/null 2>&1
    cp $S $S.enc
    if build/vslop -fda tests/bootdemo.img -tpm $S -keys 'hi\e' -expect 'vslop test OK' -timeout 20 >$S.log 2>&1; then
        echo "FAIL: TPM: the Linux build started with an encrypted TPM state"; exit 1; fi
    grep -q "only vslop on Windows" $S.log && grep -q "BitLocker" $S.log || { cat $S.log; echo "FAIL: TPM: encrypted state refused without the reason"; exit 1; }
    cmp -s $S $S.enc || { echo "FAIL: TPM: the refused start changed the encrypted state file"; exit 1; }
    rm -f $S $S.enc $S.log
    # a machine snapshot with a TPM, saved under the sandbox (e47ee30
    # chmod-ed the file there: a blocked system call, vslop stopped), then
    # loaded into a VM whose -tpm file holds another TPM since: the load
    # writes the snapshot's state back to the file
    D=$PWD/build/tpm-snap-kvm
    CR="python3 $PWD/tests/compat/compat_run.py" VS=$PWD/build/vslop
    rm -rf $D; mkdir -p $D; cp tests/bootdemo.img $D/
    (cd $D && $CR $VS a.log "cmd pause" "cmd snapshot save s.snap" "cmd resume" "cmd keys ab" "text OK.*\\nab" \
        -- -m 16 -tpm t.tpm -fda bootdemo.img) || { tail -n 5 $D/a.log; echo "FAIL: TPM: snapshot save with a TPM on KVM"; exit 1; }
    grep -a -q TPM1 $D/s.snap && [ "$(stat -c %a $D/s.snap)" = 600 ] || { echo "FAIL: TPM: the snapshot has no TPM1 or is not mode 600"; exit 1; }
    cp $D/t.tpm $D/t.orig
    cp tests/compat/0.6/tpm/state $D/t.tpm
    cmp -s $D/t.tpm $D/t.orig && { echo "FAIL: TPM: the other TPM state is the same"; exit 1; }
    (cd $D && $CR $VS b.log "cmd pause" "cmd snapshot load s.snap" "cmd resume" "cmd keys cd" "text OK.*\\ncd" \
        -- -m 16 -tpm t.tpm -fda bootdemo.img) || { tail -n 5 $D/b.log; echo "FAIL: TPM: snapshot load with a TPM on KVM"; exit 1; }
    cmp -s $D/t.tpm $D/t.orig || { echo "FAIL: TPM: the snapshot load did not write its TPM state to the -tpm file"; exit 1; }
    rm -rf $D
    W="${W:-}; state file mode 0600, planted .new symlink not followed (AUD-13), -tpm-protect user and an encrypted file refused by the Linux build, a snapshot with a TPM saved and loaded back over another TPM state (vslop on KVM)"
fi
echo "PASS: TPM 2.0: commands through the CRB registers (worker thread and inline${T:-}), ACPI tables, state kept in a file ($N bytes, written at most once a second: SEC-013), -tpm-protect user: encrypted, converted both ways, another VM's UUID refused, machine snapshots with the permanent state (TPM1; TPM0 by its hash)${W:-}"
