#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# xHCI event ring registers on the stub machine (tests/test_xhci.c), under
# ASan and UBSan. No hypervisor needed.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
mkdir -p build
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
   -Isrc -o build/test_xhci tests/test_xhci.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -lm
./build/test_xhci
