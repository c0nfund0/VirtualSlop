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
# the worker thread against CPU 0's poll, which writes the state file
# (SEC-013), under ThreadSanitizer (libtpms itself is not instrumented)
L=${LIBTPMS_DIR:-build/third_party/libtpms}
if cc -O1 -g -fsanitize=thread -std=gnu11 -DVSLOP_TPM -I$L/include -Isrc -Wno-unused-function -pthread \
      -o build/test_tpm_tsan tests/test_tpm.c src/dev/dev_tpm.c src/dev/dev_acpi.c src/core/guest_mem.c \
      src/core/snap_fmt.c $L/lib/libtpms.a -lcrypto 2>/dev/null; then
    RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"
    $RUN build/test_tpm_tsan first $S >/dev/null 2>build/test_tpm_tsan.log &&
        $RUN build/test_tpm_tsan again $S >/dev/null 2>>build/test_tpm_tsan.log ||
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
    W=", and the Windows build under Wine"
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
    W="${W:-}; state file mode 0600, planted .new symlink not followed (AUD-13, vslop on KVM)"
fi
echo "PASS: TPM 2.0: commands through the CRB registers (worker thread and inline${T:-}), ACPI tables, state kept in a file ($N bytes, written at most once a second: SEC-013)${W:-}"
