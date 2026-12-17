#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# src/attach.h (the screen/input protocol for viewers of a headless vslop):
# a writer and a reader thread, ASan + UBSan. No hypervisor needed.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/attach-test
cc -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -pthread -o build/attach-test/test_attach tests/test_attach.c
build/attach-test/test_attach
