#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: src/bios/* src/dev/i8042.* src/dev/pic_pit.* src/core/kbd_layout.*
# Boots tests/bootdemo.img and checks its banner and key echo. Uses vslop's
# real machine on KVM when /dev/kvm exists; otherwise the pure-software
# emulator, which runs only the boot sector and none of the C code. Neither
# substitutes for running vslop.exe on Windows (AGENTS.md rule 1).
set -e
cd "$(dirname "$0")/.."

if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    make -s build/vslop
    [ $# -gt 0 ] && exec build/vslop -fda tests/bootdemo.img "$@"
    exec build/vslop -fda tests/bootdemo.img -keys 'ABC\e' -expect 'vslop test OK'
else
    echo "No usable /dev/kvm: using tools/vslop_emu.py (pure software)"
    exec python3 tools/vslop_emu.py tests/bootdemo.img "$@"
fi
