#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/sandbox.* src/host/sandbox_posix.c src/host/sandbox_win.c src/host/tpm_dpapi_win.c
# The process sandbox, always on (WP-H; SECURITY.md "The process sandbox"):
#  1. tests/test_sandbox.c: the folder rules, the paths taken from the
#     options (ASan+UBSan); then the same program built for Windows with
#     src/host/sandbox_win.c under Wine: the job object, mitigations and
#     privilege removal run and fail soft (Wine accepts most of it without
#     enforcing it; real Windows: the bench). build/vslop: `-sandbox` is
#     refused, and an old -config file's `sandbox = off` is ignored with a
#     note.
#  2. On KVM, a Linux guest with the sandbox (always on): it boots,
#     the start-up line names what applied, the control port's `stat` has a
#     "sandbox:" line, a snapshot is saved into -snapdir and loaded, the
#     -tpm file is written beside its folder's other files (builds with
#     libtpms; tests/vslop_features.sh).
#  3. The escape probe (VSLOP_DEBUG=escapetest, src/host/sandbox_posix.c):
#     opening /etc/passwd is refused (Landlock, when the kernel has it),
#     bind() of a TCP port stops vslop (seccomp, any Landlock ABI; AUD-23),
#     execve() stops vslop (seccomp: exit 159, the call named); through the
#     control port's `debug escapetest` too, while the guest runs; also
#     with VSLOP_DEBUG=sandbox (a default build has no log mode) and with a
#     -config file saying `sandbox = off` (ignored). Only a build made with
#     make SANDBOX_DEBUG=1 (into build/sandbox-debug) logs the call and
#     lets it through, and says so in -version's features line.
# Needs /dev/kvm, a static busybox, python3 for part 2-3 (skipped without).
set -e
cd "$(dirname "$0")/.."
TIDY="build/sandbox-test build/sandbox-debug"; . tests/tidy.sh
B=build/sandbox-test
rm -rf $B; mkdir -p $B
fails=0
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }

# 1. unit test, native and under Wine
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/test_sandbox tests/test_sandbox.c src/core/sandbox.c
$B/test_sandbox | grep -q '^PASS' && ok "unit checks" || { $B/test_sandbox; bad "unit checks"; }
# which threads are inside the Landlock rules (review R3)
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all -Isrc -o $B/test_sandbox_thread \
    tests/test_sandbox_thread.c -lpthread
# and vslop starts every thread that way: a plain pthread_create() made before the sandbox stays outside
# the file rules (the doorbell thread was; the CPUs' threads start after it and inherit them)
raw=$(grep -n 'pthread_create(' src/vslop_kvm.c src/core/*.c src/dev/*.c src/net/*.c src/disk/*.c src/ctl/*.c src/host/*.c |
      grep -v '^src/host/host_posix.c:.*host_thread_main\|ap_main, a)' || true)
[ -z "$raw" ] && ok "every thread is started by host_thread()" || bad "a thread started without host_thread(): $raw"
$B/test_sandbox_thread >$B/thread.log 2>&1 && ok "$(tail -n 1 $B/thread.log)" || { cat $B/thread.log; bad "threads and Landlock"; }
if [ "$SANDBOX_WINE" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Isrc -o $B/test_sandbox.exe \
        tests/test_sandbox.c src/core/sandbox.c src/core/cpu_prio.c src/host/sandbox_win.c src/dev/tpm_file.c src/host/tpm_dpapi_win.c
    WINEDEBUG=-all timeout 120 wine $B/test_sandbox.exe 2>&1 | tr -d '\r' >$B/wine.log || true
    if grep -q '^PASS' $B/wine.log && grep -q '^status: .*\(job object\|mitigations\)' $B/wine.log &&
       grep -q 'escapetest: start a program' $B/wine.log && grep -q 'DPAPI under the sandbox: encrypt and decrypt work' $B/wine.log; then ok "Windows side under Wine: $(grep '^status:' $B/wine.log | cut -c1-160)"
    else cat $B/wine.log; bad "Windows side under Wine"; fi
else
    echo "  skip: the Windows side (needs MinGW-w64 and Wine)"
fi

# no off switch: -sandbox refused, `sandbox = off` in -config ignored with a note
make -s build/vslop
set +e
build/vslop -sandbox off -fda tests/bootdemo.img </dev/null >$B/opt.log 2>&1; rc=$?
set -e
[ $rc != 0 ] && grep -q -- '-sandbox: the sandbox is always on' $B/opt.log && ok "-sandbox off refused: $(head -1 $B/opt.log)" ||
    { bad "-sandbox off was not refused (exit $rc)"; cat $B/opt.log; }
printf 'sandbox = off\n' >$B/old.cfg
set +e
build/vslop -config $B/old.cfg -version </dev/null >$B/cfg.log 2>&1; rc=$?
set -e
[ $rc = 0 ] && grep -q "the sandbox is always on; 'sandbox' in $B/old.cfg ignored" $B/cfg.log && ok "sandbox = off in -config: ignored with a note" ||
    { bad "sandbox = off in -config (exit $rc)"; cat $B/cfg.log; }
build/vslop -version | grep -q '^features:.*sandbox-debug' && bad "the default build has the sandbox's log mode" || ok "the default build has no log mode"

# 2-3. a real guest on KVM
K=build/test-vmlinuz
BB=$(command -v busybox || true)
if ! [ -r /dev/kvm ] || ! [ -w /dev/kvm ] || ! [ -s "$K" ] || [ -z "$BB" ] || ! command -v python3 >/dev/null; then
    echo "  skip: the guest parts (needs /dev/kvm, $K from tests/test_linux_boot.sh, busybox, python3)"
else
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
    # AUD-23: no new port, whatever the Landlock ABI: seccomp refuses bind()
    VSLOP_DEBUG=escapetest,escapebind boot $B/bind.log
    if [ $rc = 159 ] && grep -q 'blocked system call 49 (bind); vslop stops' $B/bind.log && ! grep -q 'escapetest: bind: ' $B/bind.log; then
        ok "bind() of a TCP port stops vslop (exit 159)"
    else bad "bind probe: exit $rc"; tail -5 $B/bind.log; fi
    VSLOP_DEBUG=sandbox,escapetest boot $B/log.log -config $B/old.cfg
    if [ $rc = 159 ] && grep -q 'blocked system call 59 (execve); vslop stops' $B/log.log && grep -q "'sandbox' in $B/old.cfg ignored" $B/log.log &&
       grep -q '^vslop: sandbox: no new privileges.*seccomp allow-list' $B/log.log && ! grep -q 'LOG mode' $B/log.log; then
        ok "sandbox = off in -config and VSLOP_DEBUG=sandbox: still enforced (exit 159)"
    else bad "config sandbox = off / VSLOP_DEBUG=sandbox: exit $rc"; tail -5 $B/log.log; fi

    # the developer build (make SANDBOX_DEBUG=1): log mode
    D=build/sandbox-debug
    if make -s B=$D SANDBOX_DEBUG=1 NOSDL=1 NOALSA=1 $D/vslop >$B/dbg-build.log 2>&1; then
        $D/vslop -version | grep -q '^features:.*sandbox-debug' && ok "SANDBOX_DEBUG build: -version says sandbox-debug" || bad "SANDBOX_DEBUG build: no features mark"
        set +e
        VSLOP_DEBUG=sandbox,escapetest timeout 90 $D/vslop -kernel $K -initrd build/test-initrd.gz -timeout 60 -settle 2500 \
            -keys 'echo vslop-$((6*7)); poweroff -f\r' -expect 'vslop-42' </dev/null >$B/dbg.log 2>&1
        rc=$?
        set -e
        if [ $rc = 0 ] && grep -q 'would block system call 59 (execve)' $B/dbg.log && grep -q 'escapetest: execve: No such file' $B/dbg.log &&
           grep -q 'LOG mode' $B/dbg.log; then
            ok "SANDBOX_DEBUG build, VSLOP_DEBUG=sandbox: execve logged and let through, the guest runs on"
        else bad "SANDBOX_DEBUG log mode: exit $rc"; tail -5 $B/dbg.log; fi
    else bad "make SANDBOX_DEBUG=1"; tail -20 $B/dbg-build.log; fi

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
