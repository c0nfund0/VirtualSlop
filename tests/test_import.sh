#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-manager's "Import command line" (src/manager_import.h) against
# vslop's real option table and -check-args (src/core/options.c):
# tests/test_import.c + tests/test_import_chk.c with ASan and UBSan; then
# build/vslop -check-args itself on the owner's command.
# covers: src/manager_import.h src/manager_core.h src/core/options.c src/ctl/ctl_options.c src/core/vslop_config.c src/core/vslop_config.h
set -e
cd "$(dirname "$0")/.."
TIDY="build/import-test"; . tests/tidy.sh
B=build/import-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_import \
    tests/test_import.c tests/test_import_chk.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -lm -lpthread
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_import >$B/log 2>&1 || { cat $B/log; echo "FAIL: import unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"
if [ -x build/vslop ]; then
    build/vslop -check-args -bios images:OVMF_CODE_4M.fd -hda disks:win11.img -m 4096 -smp 99 -control auto -bogus >$B/check.txt 2>&1
    for want in "^vslop-check 1 " "^ok	1	2	vm	-bios$" "^bad	7	2	vm	-smp	-smp must be between 1 and 64$" \
                "^bad	9	2	run	-control	" "^unknown	11$" "^end$"; do
        grep -q "$want" $B/check.txt || { cat $B/check.txt; echo "FAIL: build/vslop -check-args: no line $want"; exit 1; }
    done
    msg="$msg; build/vslop -check-args answers"
fi
echo "$msg"
