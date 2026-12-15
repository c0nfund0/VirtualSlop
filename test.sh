#!/bin/sh
# Runs the bootdemo.img test with the best backend available: vmmin's real
# machine on KVM if /dev/kvm exists, otherwise the pure-software emulator
# (which runs only the boot sector, none of the C code). Neither substitutes
# for running vmmin.exe on Windows; see AGENTS.md rule 1.
set -e
cd "$(dirname "$0")"

if [ -e /dev/kvm ]; then
    echo "Using vmmin_kvm (KVM found at /dev/kvm)"
    make -s build/vmmin_kvm
    [ $# -gt 0 ] && exec build/vmmin_kvm -fda bootdemo.img "$@"
    exec build/vmmin_kvm -fda bootdemo.img -keys 'ABC\e' -expect 'vmmin test OK'
else
    echo "No /dev/kvm, falling back to vmmin_emu.py (pure software)"
    exec python3 vmmin_emu.py bootdemo.img "$@"
fi
