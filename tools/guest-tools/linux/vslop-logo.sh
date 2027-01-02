#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-logo.sh check|on LOGO.png [--force] | off  (docs/GPUP_PLAN.md 6.6) -
# the VirtualSlop logo instead of the firmware's (Hyper-V) logo in Ubuntu's
# boot splash. Run by install.sh beside it and by the research probe
# (tools/gpup-hcs/linux/vslop-gpup-test.sh); this is the only copy.
# on:    a Plymouth theme "vslop" made from Ubuntu's spinner theme (same
#        two-step module and spinner images, its own dark background, LOGO
#        as the centred watermark, no firmware background), made the default
#        with update-alternatives (a manual choice before it is kept in
#        /var/lib/vslop-gpup/plymouth-prev), and the initramfs rebuilt. If the
#        rebuild fails, the previous theme is put back. Nothing changed since
#        the last time: no rebuild. Without --force, a theme chosen by hand
#        or other than Ubuntu's bgrt or spinner is left alone, and so is a
#        guest where "off" was run.
# check: changes nothing, needs no root; exit 0 when "on" would change
#        something, 1 when not (the reason is printed).
# off:   the previous default back (bgrt and spinner are never removed), the
#        theme folder removed, the initramfs rebuilt.
# Changes nothing when a part is missing or the guest is not Ubuntu. Exit
# status of on and off: 0 done or nothing to do, 3 not done (said why).
#
# VSLOP_ROOT (tests only): a folder standing in for /; update-alternatives and
# update-initramfs come from PATH.
set -eu
R=${VSLOP_ROOT:-}
TH=/usr/share/plymouth/themes   # the paths as the guest sees them
DST=$TH/vslop
OURS=$DST/vslop.plymouth
STATE=$R/var/lib/vslop-gpup
PREV=$STATE/plymouth-prev
BUILT=$STATE/logo-built         # the initramfs has this theme
PENDING=$STATE/logo-rebuild     # "off" has removed the theme, the initramfs still has it
OFF=$STATE/logo-off             # "off" was run: only --force sets it again

say() { echo "vslop-logo: $*"; }
query() { update-alternatives --query default.plymouth 2>/dev/null | sed -n "s/^$1: //p" | head -n 1; }
is_ubuntu() { grep -Eqx 'ID="?ubuntu"?' "$R/etc/os-release" 2>/dev/null; }
# remove one of our own theme folders; no other name, and rm follows no link
remove_theme() {
    case $1 in
    vslop|vslop.new|vslop.old) rm -rf -- "$R${TH:?}/${1:?}" ;;
    *) say "not removing '$1'"; return 1 ;;
    esac
}

# spinner.plymouth with our name, folder, background and placement
theme_file() {
    sed -e 's/^Name=.*/Name=VirtualSlop/' \
        -e 's/^Description=.*/Description=VirtualSlop boot splash (two-step, spinner images)/' \
        -e "s|^ImageDir=.*|ImageDir=$DST|" \
        -e 's/^UseFirmwareBackground=.*/UseFirmwareBackground=false/' \
        -e '/^BackgroundStartColor=/d' -e '/^BackgroundEndColor=/d' \
        -e '/^WatermarkHorizontalAlignment=/d' -e '/^WatermarkVerticalAlignment=/d' \
        -e '/^HorizontalAlignment=/d' -e '/^VerticalAlignment=/d' \
        -e 's/^\[two-step\]$/[two-step]\nBackgroundStartColor=0x0b1020\nBackgroundEndColor=0x0b1020\nWatermarkHorizontalAlignment=.5\nWatermarkVerticalAlignment=.42\nHorizontalAlignment=.5\nVerticalAlignment=.75/' \
        "$R$TH/spinner/spinner.plymouth"
}

# 0 when the theme in place is the one "on" would make, and the initramfs has it
up_to_date() {
    [ "$(query Value)" = "$OURS" ] && [ -e "$BUILT" ] && cmp -s "$logo" "$R$DST/watermark.png" || return 1
    theme_file | cmp -s - "$R$OURS" || return 1
    for f in "$R$TH"/spinner/*.png; do
        [ "${f##*/}" = watermark.png ] || [ ! -e "$f" ] || cmp -s "$f" "$R$DST/${f##*/}" || return 1
    done
}

# 0: go on. 1: a part is missing. 2: nothing to do. 1 and 2 say why.
preflight() {
    is_ubuntu || { say "only Ubuntu's boot splash is changed: left as it is"; return 2; }
    for c in update-alternatives update-initramfs; do
        command -v $c >/dev/null 2>&1 || { say "no $c: boot splash not changed"; return 1; }
    done
    [ -s "$R$TH/spinner/spinner.plymouth" ] || { say "no spinner theme: boot splash not changed"; return 1; }
    # shellcheck disable=SC2012  # only whether one of them is there
    mod=$(ls "$R"/usr/lib/*/plymouth/two-step.so "$R"/usr/lib/plymouth/two-step.so 2>/dev/null | head -n 1)
    [ -n "$mod" ] || { say "no two-step module: boot splash not changed"; return 1; }
    { [ -s "$logo" ] && head -c 8 "$logo" | od -An -tx1 | grep -q '89 50 4e 47'; } ||
        { say "no logo, or no PNG ($logo): boot splash not changed"; return 1; }
    t=$(theme_file)
    { echo "$t" | grep -q '^ModuleName=two-step' && echo "$t" | grep -qx "ImageDir=$DST"; } ||
        { say "spinner.plymouth is not the expected two-step theme: boot splash not changed"; return 1; }
    if [ "$force" = 0 ]; then
        [ ! -e "$OFF" ] || { say "the boot splash logo was removed here: left as it is (install.sh --logo sets it again)"; return 2; }
        c=$(query Value)
        case $c in
        "$OURS") ;;
        "$TH/bgrt/bgrt.plymouth"|"$TH/spinner/spinner.plymouth")
            [ "$(query Status)" != manual ] ||
                { say "the boot splash theme here ($c) was chosen by hand: left as it is (install.sh --logo replaces it)"; return 2; } ;;
        *) say "the boot splash theme here (${c:-none}) is not Ubuntu's default: left as it is (install.sh --logo replaces it)"; return 2 ;;
        esac
    fi
    if up_to_date; then say "the VirtualSlop boot splash is already in place"; return 2; fi
    return 0
}

rebuild() {   # 0, or 1 with the last line of the output in $why
    if out=$(update-initramfs -u 2>&1); then return 0; fi
    why=$(echo "$out" | tail -n 1)
    return 1
}

restore() {   # restore MODE THEME: the default as it was
    if [ "$1" = manual ] && [ -e "$R$2" ] && update-alternatives --set default.plymouth "$2" >/dev/null 2>&1; then return 0; fi
    update-alternatives --auto default.plymouth >/dev/null 2>&1 || true
}

# The theme's files, then the swap. Each step is checked here: "set -e" does
# not work in a function whose result is tested.
there() { [ -e "$1" ] || [ -L "$1" ]; }   # also a link that leads nowhere
make_theme() {
    remove_theme vslop.new && mkdir "$R$DST.new" &&
        cp "$R$TH"/spinner/*.png "$R$DST.new/" &&
        rm -f "$R$DST.new/watermark.png" &&
        cp "$logo" "$R$DST.new/watermark.png" &&
        theme_file > "$R$DST.new/vslop.plymouth" &&
        chmod 755 "$R$DST.new" && chmod 644 "$R$DST.new"/*
}
swap_theme() {
    remove_theme vslop.old || return 1
    if there "$R$DST"; then mv "$R$DST" "$R$DST.old" || return 1; fi
    mv "$R$DST.new" "$R$DST"
}

do_on() {
    before=$(query Value)
    mode=$(query Status)
    mkdir -p "$STATE" && chmod 755 "$STATE"
    # a run that was stopped between the two renames of swap_theme()
    if ! there "$R$DST" && [ -d "$R$DST.old" ]; then mv "$R$DST.old" "$R$DST"; fi
    if ! make_theme; then
        remove_theme vslop.new
        say "boot splash not changed: the theme's files could not be written"
        return 3
    fi
    if [ "$before" != "$OURS" ]; then
        rm -f "$PREV"
        if [ "$mode" = manual ] && [ -n "$before" ]; then echo "$before" > "$PREV"; fi
    fi
    was_built=0
    if [ "$before" = "$OURS" ] && [ -e "$BUILT" ] && [ -e "$R$OURS" ]; then was_built=1; fi
    rm -f "$BUILT"
    say "setting the boot splash and rebuilding the initramfs (this takes a while) ..."
    why="the theme could not be set"
    if swap_theme &&
       update-alternatives --install "$TH/default.plymouth" default.plymouth "$OURS" 150 >/dev/null &&
       update-alternatives --set default.plymouth "$OURS" >/dev/null && rebuild; then
        : > "$BUILT"
        rm -f "$OFF" "$PENDING"
        remove_theme vslop.old
        say "the VirtualSlop logo shows from the next boot"
        return 0
    fi
    if [ $was_built = 1 ]; then   # a whole one of ours before: its files again
        if there "$R$DST.old"; then
            remove_theme vslop
            mv "$R$DST.old" "$R$DST"
        fi
        : > "$BUILT"
    else   # also when ours was only half set up: back to what was before it
        if [ "$before" = "$OURS" ]; then
            before=$(cat "$PREV" 2>/dev/null || true)
            if [ -n "$before" ]; then mode=manual; else mode=auto; fi
        fi
        update-alternatives --remove default.plymouth "$OURS" >/dev/null 2>&1 || true
        restore "$mode" "$before"
        remove_theme vslop
        remove_theme vslop.old
        rm -f "$PREV"
    fi
    remove_theme vslop.new
    say "boot splash not changed, the previous one is back: $why"
    return 3
}

do_off() {
    if is_ubuntu; then mkdir -p "$STATE" && chmod 755 "$STATE" && : > "$OFF"; fi
    before=$(query Value)
    if ! there "$R$DST" && [ "$before" != "$OURS" ] && [ ! -e "$PENDING" ]; then say "the VirtualSlop boot splash is not installed"; return 0; fi
    mkdir -p "$STATE"
    : > "$PENDING"   # until the rebuild has worked: then "off" can be run again
    p=$(cat "$PREV" 2>/dev/null || true)
    update-alternatives --remove default.plymouth "$OURS" >/dev/null 2>&1 || true
    if [ "$before" = "$OURS" ]; then   # a theme chosen since then stays
        if [ -n "$p" ]; then restore manual "$p"; else restore auto ""; fi
    fi
    remove_theme vslop
    remove_theme vslop.old
    remove_theme vslop.new
    rm -f "$PREV" "$BUILT"
    say "rebuilding the initramfs ..."
    rebuild || { say "the theme is removed, but rebuilding the initramfs failed ($why): run install.sh --remove-logo again, or sudo update-initramfs -u"; return 3; }
    rm -f "$PENDING"
    say "boot splash logo removed (from the next boot: $(query Value))"
}

usage() { echo "usage: vslop-logo.sh check|on LOGO.png [--force] | off"; exit 1; }
case "${1:-}" in
check|on)
    logo=${2:-}
    [ -n "$logo" ] || usage
    force=0
    case ${3:-} in "") ;; --force) force=1 ;; *) usage ;; esac
    rc=0
    preflight || rc=$?
    if [ "$1" = check ]; then
        if [ $rc = 0 ]; then exit 0; fi
        exit 1
    fi
    case $rc in 1) exit 3 ;; 2) exit 0 ;; esac
    # not "do_on || ...": that would switch "set -e" off inside it
    do_on
    ;;
off) do_off ;;
*) usage ;;
esac
