#!/bin/sh
# Runs the Linux-side bootdemo.img test with the best backend available:
# KVM if /dev/kvm exists (closer to how vmmin.c behaves on real hardware),
# otherwise the pure-software emulator (always works, no hardware virt
# needed). Neither one substitutes for testing vmmin.c itself on Windows;
# see AGENTS.md rule 1.
set -e
cd "$(dirname "$0")"

if [ -e /dev/kvm ]; then
    echo "Using vmmin_kvm (KVM found at /dev/kvm)"
    [ -x ./vmmin_kvm ] || gcc -O2 -Wall -o vmmin_kvm vmmin_kvm.c
    exec ./vmmin_kvm bootdemo.img "$@"
else
    echo "No /dev/kvm, falling back to vmmin_emu.py (pure software)"
    exec python3 vmmin_emu.py bootdemo.img "$@"
fi
