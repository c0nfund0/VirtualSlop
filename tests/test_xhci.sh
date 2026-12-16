#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# xHCI event ring registers on the stub machine (tests/test_xhci.c), under
# ASan and UBSan. No hypervisor needed.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
   -o build/test_xhci tests/test_xhci.c -lm
./build/test_xhci
