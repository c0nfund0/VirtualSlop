#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: src/core/sandbox.* src/host/sandbox_posix.c src/host/sandbox_win.c
# -sandbox (WP-H; SECURITY.md "The process sandbox"):
#  1. tests/test_sandbox.c: the option, the folder rules, the paths taken
#     from the options (ASan+UBSan); then the same program built for
#     Windows with src/host/sandbox_win.c under Wine: the job object,
#     mitigations and privilege removal run and fail soft (Wine accepts
#     most of it without enforcing it; real Windows: the bench).
#  2. On KVM, a Linux guest with the sandbox on (the default): it boots,
#     the start-up line names what applied, the control port's `stat` has a
#     "sandbox:" line, a snapshot is saved into -snapdir and loaded, the
#     -tpm file is written beside its folder's other files (builds with
#     libtpms; tests/vslop_features.sh).
#  3. The escape probe (VSLOP_DEBUG=escapetest, src/host/sandbox_posix.c):
#     opening /etc/passwd is refused (Landlock, when the kernel has it) and
#     execve() stops vslop (seccomp: exit 159, the call named); through the
#     control port's `debug escapetest` too, while the guest runs. With
#     VSLOP_DEBUG=sandbox the call is logged and let through instead; with
#     -sandbox off both are allowed.
# Needs /dev/kvm, a static busybox, python3 for part 2-3 (skipped without).
set -e
cd "$(dirname "$0")/.."
B=build/sandbox-test
rm -rf $B; mkdir -p $B
fails=0
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }

# 1. unit test, native and under Wine
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/test_sandbox tests/test_sandbox.c src/core/sandbox.c
$B/test_sandbox | grep -q '^PASS' && ok "unit checks" || { $B/test_sandbox; bad "unit checks"; }
if [ "$SANDBOX_WINE" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Isrc -o $B/test_sandbox.exe \
        tests/test_sandbox.c src/core/sandbox.c src/host/sandbox_win.c
    WINEDEBUG=-all timeout 120 wine $B/test_sandbox.exe 2>&1 | tr -d '\r' >$B/wine.log || true
    if grep -q '^PASS' $B/wine.log && grep -q '^status: .*\(job object\|mitigations\)' $B/wine.log &&
       grep -q 'escapetest: start a program' $B/wine.log; then ok "Windows side under Wine: $(grep '^status:' $B/wine.log | cut -c1-160)"
    else cat $B/wine.log; bad "Windows side under Wine"; fi
else
    echo "  skip: the Windows side (needs MinGW-w64 and Wine)"
fi

# 2-3. a real guest on KVM
K=build/test-vmlinuz
BB=$(command -v busybox || true)
if ! [ -r /dev/kvm ] || ! [ -w /dev/kvm ] || ! [ -s "$K" ] || [ -z "$BB" ] || ! command -v python3 >/dev/null; then
    echo "  skip: the guest parts (needs /dev/kvm, $K from tests/test_linux_boot.sh, busybox, python3)"
else
    make -s build/vslop
    python3 tests/make_initrd.py build/test-initrd.gz "$BB" >/dev/null
    unset DISPLAY WAYLAND_DISPLAY
    LL=$(python3 -c 'import ctypes; print(ctypes.CDLL(None, use_errno=True).syscall(444, None, 0, 1))' 2>/dev/null || echo -1)
    boot() {   # boot LOG [ARGS]: Linux to a shell, then poweroff
        log=$1; shift
        set +e
        timeout 90 build/vslop "$@" -kernel $K -initrd build/test-initrd.gz -timeout 60 -settle 2500 \
            -keys 'echo vslop-$((6*7)); poweroff -f\r' -expect 'vslop-42' </dev/null >"$log" 2>&1
        rc=$?
        set -e
    }
    boot $B/on.log -smp 2
    if [ $rc = 0 ] && grep -q '^vslop: sandbox: no new privileges' $B/on.log && grep -q 'seccomp allow-list' $B/on.log; then
        ok "guest runs with the sandbox: $(grep '^vslop: sandbox:' $B/on.log)"
    else bad "guest with the sandbox (exit $rc)"; tail -5 $B/on.log; fi
    if [ "$LL" -ge 1 ] 2>/dev/null; then
        grep -q "Landlock ABI $LL" $B/on.log && ok "Landlock ABI $LL applied" || bad "Landlock not applied (kernel ABI $LL)"
    else echo "  note: this kernel has no Landlock; file rules not checked"; fi

    VSLOP_DEBUG=escapetest boot $B/probe.log
    if [ $rc = 159 ] && grep -q 'blocked system call 59 (execve); vslop stops' $B/probe.log; then ok "execve stops vslop (exit 159)"
    else bad "execve probe: exit $rc"; tail -5 $B/probe.log; fi
    if [ "$LL" -ge 1 ] 2>/dev/null; then
        grep -q 'escapetest: open /etc/passwd: Permission denied' $B/probe.log && ok "/etc/passwd refused (Landlock)" ||
            bad "/etc/passwd was not refused"
    fi
    VSLOP_DEBUG=sandbox,escapetest boot $B/log.log
    if [ $rc = 0 ] && grep -q 'would block system call 59 (execve)' $B/log.log && grep -q 'escapetest: execve: No such file' $B/log.log; then
        ok "VSLOP_DEBUG=sandbox: execve logged and let through, the guest runs on"
    else bad "log mode: exit $rc"; tail -5 $B/log.log; fi
    VSLOP_DEBUG=escapetest boot $B/off.log -sandbox off
    if [ $rc = 0 ] && grep -q 'open /etc/passwd: allowed' $B/off.log && ! grep -q '^vslop: sandbox:' $B/off.log; then ok "-sandbox off: nothing restricted"
    else bad "-sandbox off: exit $rc"; tail -5 $B/off.log; fi

    # the control port: stat, snapshots into -snapdir, the TPM's file, debug escapetest at run time
    . tests/free_port.sh; PORT=$(free_port)
    . tests/vslop_features.sh
    TPM=; vslop_has tpm && TPM="-tpm $B/vm/t.tpm"   # a build without libtpms refuses -tpm
    TOK=sandbox-$$-token
    CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
    mkdir -p $B/snaps $B/vm
    timeout 120 build/vslop -kernel $K -initrd build/test-initrd.gz -smp 2 -net user,model=e1000e $TPM -snapdir $B/snaps \
        -control 127.0.0.1:$PORT,token=$TOK </dev/null >$B/ctl.log 2>&1 &
    pid=$!
    i=0; until $CTL help >/dev/null 2>&1 || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
    i=0; until grep -q '^/ #' $B/ctl.log || [ $i -ge 300 ]; do sleep 0.1; i=$((i + 1)); done
    $CTL stat | grep -q '^sandbox: no new privileges.*seccomp' && ok "stat: $($CTL stat | grep '^sandbox:' | cut -c1-120)" || bad "stat has no sandbox line"
    $CTL pause >/dev/null
    $CTL snapshot save s1 >/dev/null && [ -s $B/snaps/s1 ] && ok "snapshot save into -snapdir" || bad "snapshot save"
    $CTL snapshot load s1 >/dev/null && ok "snapshot load" || bad "snapshot load"
    $CTL resume >/dev/null
    if [ -z "$TPM" ]; then echo "  skip: the -tpm file (vslop built without libtpms)"
    else [ -s $B/vm/t.tpm ] && ok "the -tpm file was written" || bad "no -tpm file"; fi
    $CTL debug escapetest >/dev/null || true
    set +e; wait $pid; rc=$?; set -e
    [ $rc = 159 ] && grep -q 'blocked system call 59' $B/ctl.log && ok "debug escapetest at run time: stopped (exit 159)" ||
        { bad "debug escapetest at run time: exit $rc"; tail -5 $B/ctl.log; }
fi

if [ $fails = 0 ]; then
    echo "PASS: sandbox (unit, Wine, KVM guest, escape probe)"
    rm -rf $B
else
    echo "FAIL: sandbox: $fails checks (logs in $B)"
    exit 1
fi
