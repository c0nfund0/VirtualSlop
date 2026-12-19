#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_pci.* src/dev/dev_acpi.* src/dev/dev_ioapic.* src/dev/dev_smbios.*
# Firmware tables in guest memory (MP, ACPI, SMBIOS; src/dev/fseg_layout.h)
# for -smp 1..64 and PCI capability headers: tests/test_fw_tables.c on the
# stub machine (tests/control_stub.h), no hypervisor. ASan/UBSan when the
# compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/fw-tables-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_fw_tables tests/test_fw_tables.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_fw_tables >$B/log 2>&1 || { tail -n 40 $B/log; echo "FAIL: firmware tables unit test"; exit 1; }
echo "PASS: firmware tables (MP/ACPI/SMBIOS, -smp 1..64) and PCI capability headers: $(tail -n 1 $B/log)"
