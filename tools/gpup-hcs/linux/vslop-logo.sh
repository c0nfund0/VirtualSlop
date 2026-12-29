#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-logo.sh on LOGO.png | off  (docs/GPUP_PLAN.md 6.6) - the VSlop
# logo instead of the firmware's (Hyper-V) logo in Ubuntu's boot splash.
# on: a Plymouth theme "vslop" made from Ubuntu's spinner theme (same
#     two-step module and spinner images, its own dark background, LOGO
#     as the centred watermark, no firmware background), made the default
#     with update-alternatives (the previous choice is kept in
#     /var/lib/vslop-gpup/plymouth-prev), and the initramfs rebuilt.
# off: the previous default back (bgrt and spinner are never removed),
#     the theme folder removed, the initramfs rebuilt.
# Refuses (changes nothing) when a part is missing. Runs as root.
set -eu
TH=/usr/share/plymouth/themes
DST=$TH/vslop
PREV=/var/lib/vslop-gpup/plymouth-prev
cur() { update-alternatives --query default.plymouth 2>/dev/null | sed -n 's/^Value: //p'; }
case "${1:-}" in
on)
    logo=${2:?usage: vslop-logo.sh on LOGO.png}
    [ -s "$TH/spinner/spinner.plymouth" ] || { echo "vslop-logo: no spinner theme, nothing changed"; exit 3; }
    mod=$(ls /usr/lib/*/plymouth/two-step.so /usr/lib/plymouth/two-step.so 2>/dev/null | head -1)
    [ -n "$mod" ] || { echo "vslop-logo: no two-step module, nothing changed"; exit 3; }
    head -c 8 "$logo" | od -An -tx1 | grep -q '89 50 4e 47' || { echo "vslop-logo: $logo is no PNG, nothing changed"; exit 3; }
    rm -rf "$DST.new"
    mkdir -p "$DST.new"
    cp "$TH"/spinner/*.png "$DST.new/"
    cp "$logo" "$DST.new/watermark.png"
    # spinner.plymouth with our name, folder, background and placement
    sed -e 's/^Name=.*/Name=VSlop/' \
        -e 's/^Description=.*/Description=VirtualSlop boot splash (two-step, spinner images)/' \
        -e "s|^ImageDir=.*|ImageDir=$DST|" \
        -e 's/^UseFirmwareBackground=.*/UseFirmwareBackground=false/' \
        -e '/^BackgroundStartColor=/d' -e '/^BackgroundEndColor=/d' \
        -e '/^WatermarkHorizontalAlignment=/d' -e '/^WatermarkVerticalAlignment=/d' \
        -e '/^HorizontalAlignment=/d' -e '/^VerticalAlignment=/d' \
        -e 's/^\[two-step\]$/[two-step]\nBackgroundStartColor=0x0b1020\nBackgroundEndColor=0x0b1020\nWatermarkHorizontalAlignment=.5\nWatermarkVerticalAlignment=.42\nHorizontalAlignment=.5\nVerticalAlignment=.75/' \
        "$TH/spinner/spinner.plymouth" > "$DST.new/vslop.plymouth"
    if ! grep -q '^ModuleName=two-step' "$DST.new/vslop.plymouth" || ! grep -q "^ImageDir=$DST\$" "$DST.new/vslop.plymouth"; then
        echo "vslop-logo: spinner.plymouth is not the expected two-step theme, nothing changed"
        rm -rf "$DST.new"; exit 3
    fi
    rm -rf "$DST"
    mv "$DST.new" "$DST"
    mkdir -p "$(dirname "$PREV")"
    c=$(cur)
    if [ -n "$c" ] && [ "$c" != "$DST/vslop.plymouth" ]; then echo "$c" > "$PREV"; fi
    update-alternatives --install "$TH/default.plymouth" default.plymouth "$DST/vslop.plymouth" 150
    update-alternatives --set default.plymouth "$DST/vslop.plymouth"
    echo "vslop-logo: theme file:"; cat "$DST/vslop.plymouth"
    ;;
off)
    update-alternatives --remove default.plymouth "$DST/vslop.plymouth" 2>/dev/null || true
    p=$(cat "$PREV" 2>/dev/null || true)
    if [ -n "$p" ] && [ -e "$p" ]; then update-alternatives --set default.plymouth "$p"
    else update-alternatives --auto default.plymouth; fi
    rm -rf "$DST" "$PREV"
    ;;
*)
    echo "usage: vslop-logo.sh on LOGO.png | off"; exit 1 ;;
esac
echo "vslop-logo: default theme now $(cur); rebuilding the initramfs ..."
update-initramfs -u 2>&1 | tail -3
echo "vslop-logo: done (from the next boot)"
