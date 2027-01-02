#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Shared folders (src/dev/dev_virtio.c, src/dev/dev_virtiofs.c, src/host/host_fs_posix.c)
# without a hypervisor: tests/test_virtiofs.c drives the virtio transport
# and the FUSE server like a guest driver against real folders in
# build/virtiofs-test/ - round trips, a read-only share, and the escape
# suite (.., /, links pointing out, a link swapped in after lookup, FIFOs,
# forged ids, table limits, malformed chains and headers). ASan + UBSan.
# VIRTIOFS_WINE=1: also the Windows build (src/host/host_fs_win.c) under Wine.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/virtiofs-test
rm -rf $B
mkdir -p $B/share $B/outside $B/roshare
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_virtiofs tests/test_virtiofs.c $(srcs_except src/dev/dev_virtiofs.c) $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtiofs $B/share $B/outside $B/roshare >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: virtio-fs unit test"; exit 1; }
# the same where the file system has no RENAME_NOREPLACE (NFS; review R7)
rm -rf $B/share $B/outside $B/roshare; mkdir -p $B/share $B/outside $B/roshare
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -DHFS_TEST_NO_NOREPLACE -Isrc -o $B/test_virtiofs_nr tests/test_virtiofs.c $(srcs_except src/dev/dev_virtiofs.c) $CTL_SRCS $HOST_FS_POSIX
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtiofs_nr $B/share $B/outside $B/roshare >$B/log-nr 2>&1 ||
    { cat $B/log-nr; echo "FAIL: virtio-fs unit test without RENAME_NOREPLACE"; exit 1; }
W=""
if [ "$VIRTIOFS_WINE" = 1 ]; then
    command -v wine >/dev/null || { echo "FAIL: VIRTIOFS_WINE=1 but no wine"; exit 1; }
    WB=build/virtiofs-test-wine   # (slow: several minutes under Wine)
    rm -rf $WB; mkdir -p $WB/share $WB/outside $WB/roshare
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $WB/test_virtiofs.exe tests/test_virtiofs.c $(srcs_except src/dev/dev_virtiofs.c) $CTL_SRCS $HOST_FS_WIN
    WINEDEBUG=-all wine $WB/test_virtiofs.exe "$WB/share" "$WB/outside" "$WB/roshare" >$WB/log 2>&1 ||
        { cat $WB/log; echo "FAIL: virtio-fs unit test, Windows build under Wine"; exit 1; }
    W="; Windows build under Wine: $(tail -n 1 $WB/log | tr -d '\r')"
fi
echo "PASS: virtio-fs shared folders: $(tail -n 1 $B/log)$W"
