#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The boot splash logo of Ubuntu guests: the real
# tools/guest-tools/linux/vslop-logo.sh, alone and run by install.sh, in a
# made-up root (VSLOP_ROOT) with stand-ins for update-alternatives,
# update-initramfs and sudo: nothing touches the real system. Checks: the
# guest tools disc gets the script and the logo; install.sh sets the theme;
# a second run rebuilds nothing; a theme of the user's own, --no-logo, off
# and its memory; a failed rebuild; missing parts; another distribution.
set -e
cd "$(dirname "$0")/.."
B=$(pwd)/build/guest-logo-test
rm -rf "$B"; mkdir -p "$B"
fail() { echo "FAIL: guest boot splash logo: $*"; [ -f "$B/out" ] && cat "$B/out"; exit 1; }

if command -v shellcheck >/dev/null; then
    shellcheck -s sh tools/guest-tools/linux/vslop-logo.sh tools/guest-tools/linux/install.sh || fail "shellcheck"
fi
grep -q '"vslop-logo.png"' tools/make_guest_tools.py && grep -q '"vslop-icon.png"' tools/make_guest_tools.py ||
    fail "make_guest_tools.py does not put the logo on the disc"

D=$B/disc            # the disc's linux/ folder
S=$B/stub
R=$B/root
mkdir -p "$D" "$S" "$B/home"
cp tools/guest-tools/linux/install.sh tools/guest-tools/linux/vslop-logo.sh "$D/"
cp docs/assets/vslop-icon.png "$D/vslop-logo.png"
printf '#!/bin/sh\necho 0.0\n' > "$D/vslop-agent"

TH=/usr/share/plymouth/themes
OURS=$TH/vslop/vslop.plymouth
BGRT=$TH/bgrt/bgrt.plymouth
MINE=$TH/mine/mine.plymouth

# update-alternatives: the default theme and auto|manual in two files
cat > "$S/update-alternatives" <<'EOF'
#!/bin/sh
v=$STUB/value m=$STUB/mode
case $1 in
--query) echo "Name: default.plymouth"; echo "Status: $(cat "$m")"; echo "Value: $(cat "$v")" ;;
--install) echo "alt $*" >> "$STUB/log"; [ "$(cat "$m")" = manual ] || echo "$4" > "$v" ;;
--set) echo "alt $*" >> "$STUB/log"; echo "$3" > "$v"; echo manual > "$m" ;;
--auto) echo "alt $*" >> "$STUB/log"; echo /usr/share/plymouth/themes/bgrt/bgrt.plymouth > "$v"; echo auto > "$m" ;;
--remove) echo "alt $*" >> "$STUB/log"
    if [ "$(cat "$v")" = "$3" ]; then echo /usr/share/plymouth/themes/bgrt/bgrt.plymouth > "$v"; echo auto > "$m"; fi ;;
esac
EOF
cat > "$S/update-initramfs" <<'EOF'
#!/bin/sh
echo "initramfs $*" >> "$STUB/log"
[ ! -e "$STUB/fail-initramfs" ] || { echo "update-initramfs: No space left on device"; exit 1; }
EOF
cat > "$S/sudo" <<'EOF'
#!/bin/sh
echo "sudo" >> "$STUB/log"
exec "$@"
EOF
# install.sh's other steps: nothing real
for p in apt-get udevadm systemctl pkill wl-copy wl-paste xclip; do printf '#!/bin/sh\nexit 0\n' > "$S/$p"; done
printf '#!/bin/sh\nexit 1\n' > "$S/pkill"
cat > "$S/cp" <<'EOF'
#!/bin/sh
[ ! -e "$STUB/fail-cp" ] || { echo "cp: No space left on device" >&2; exit 1; }
exec /usr/bin/cp "$@"
EOF
chmod 755 "$S"/*

reset() {   # a fresh Ubuntu guest with Ubuntu's own default theme
    rm -rf "$R"; rm -f "$S/fail-initramfs" "$S/fail-cp"
    mkdir -p "$R/etc" "$R$TH/spinner" "$R$TH/bgrt" "$R$TH/mine" "$R/usr/lib/x86_64-linux-gnu/plymouth"
    printf 'NAME="Ubuntu"\nID=ubuntu\nID_LIKE=debian\n' > "$R/etc/os-release"
    printf '%s\n' '[Plymouth Theme]' 'Name=Spinner' 'Description=x' 'ModuleName=two-step' '' '[two-step]' \
        "ImageDir=$TH/spinner" 'WatermarkVerticalAlignment=.96' 'UseFirmwareBackground=true' > "$R$TH/spinner/spinner.plymouth"
    echo frame > "$R$TH/spinner/animation-0001.png"
    echo ubuntu > "$R$TH/spinner/watermark.png"
    : > "$R$BGRT"; : > "$R$MINE"
    : > "$R/usr/lib/x86_64-linux-gnu/plymouth/two-step.so"
    echo "$BGRT" > "$S/value"; echo auto > "$S/mode"
}
logo() {   # logo ARGS: vslop-logo.sh; output in $B/out, status in $rc
    : > "$S/log"
    set +e
    env -i PATH="$S:/usr/bin:/bin" STUB="$S" VSLOP_ROOT="$R" sh "$D/vslop-logo.sh" "$@" > "$B/out" 2>&1
    rc=$?
    set -e
}
inst() {
    : > "$S/log"
    set +e
    env -i PATH="$S:/usr/bin:/bin" STUB="$S" HOME="$B/home" XDG_SESSION_TYPE=wayland VSLOP_ROOT="$R" \
        sh "$D/install.sh" --no-send --no-clock --no-start "$@" > "$B/out" 2>&1
    rc=$?
    set -e
}
is() { [ "$(cat "$S/value")" = "$1" ]; }
rebuilds() { grep -c '^initramfs -u$' "$S/log" || true; }
on_ok() {
    is "$OURS" && cmp -s "$D/vslop-logo.png" "$R$TH/vslop/header-image.png" &&
        cmp -s "$R$TH/spinner/watermark.png" "$R$TH/vslop/watermark.png" && grep -qx 'WatermarkVerticalAlignment=.96' "$R$OURS" &&
        grep -qx "ImageDir=$TH/vslop" "$R$OURS" && grep -qx 'UseFirmwareBackground=false' "$R$OURS" &&
        [ -f "$R$TH/vslop/animation-0001.png" ] && [ ! -e "$R$TH/vslop.new" ] && [ ! -e "$R$TH/vslop.old" ]
}

# install.sh, as documented: the logo, one sudo call, one rebuild
reset
inst
on_ok || fail "install.sh did not set the logo"
[ "$(grep -c '^sudo$' "$S/log")" = 1 ] && [ "$(rebuilds)" = 1 ] || fail "one sudo call and one rebuild expected"
grep -q "shows from the next boot" "$B/out" || fail "next boot not said"
inst
grep -q "already in place" "$B/out" && [ "$(rebuilds)" = 0 ] && ! grep -q '^alt ' "$S/log" || fail "second run changed something"
grep -q '^sudo$' "$S/log" && fail "second run asked sudo"
echo x >> "$D/vslop-logo.png"   # a newer disc
inst
on_ok && [ "$(rebuilds)" = 1 ] || fail "a new logo not taken"
# --remove-logo, and later runs leave it
inst --remove-logo
[ $rc = 0 ] && is "$BGRT" && [ "$(cat "$S/mode")" = auto ] && [ ! -e "$R$TH/vslop" ] && [ "$(rebuilds)" = 1 ] ||
    fail "--remove-logo"
inst
is "$BGRT" && [ "$(rebuilds)" = 0 ] || fail "set again after --remove-logo"
inst --logo
on_ok || fail "--logo after --remove-logo"

# --no-logo
reset
inst --no-logo
is "$BGRT" && [ ! -e "$R$TH/vslop" ] && [ "$(rebuilds)" = 0 ] || fail "--no-logo"
# --no-root: only says the command
inst --no-root
is "$BGRT" && grep -q "vslop-logo.sh' on '" "$B/out" || fail "--no-root"

# the user's own theme stays; --logo replaces it, off gives it back
reset
echo "$MINE" > "$S/value"; echo manual > "$S/mode"
inst
is "$MINE" && [ ! -e "$R$TH/vslop" ] && grep -q "left as it is" "$B/out" || fail "a theme of the user's own replaced"
inst --logo
on_ok || fail "--logo over the user's theme"
logo off
is "$MINE" && [ "$(cat "$S/mode")" = manual ] || fail "off: the user's theme not back"
# a theme chosen after ours stays when ours is removed
reset
logo on "$D/vslop-logo.png"
echo "$MINE" > "$S/value"; echo manual > "$S/mode"
logo off
is "$MINE" && [ ! -e "$R$TH/vslop" ] || fail "off took a theme chosen later"
logo off
[ $rc = 0 ] && [ "$(rebuilds)" = 0 ] || fail "off twice"

# the rebuild fails: the previous theme back, and install.sh goes on
reset
: > "$S/fail-initramfs"
logo on "$D/vslop-logo.png"
[ $rc = 3 ] && is "$BGRT" && [ "$(cat "$S/mode")" = auto ] && [ ! -e "$R$TH/vslop" ] || fail "failed rebuild: not put back"
grep -q "previous one is back: .*No space left" "$B/out" || fail "failed rebuild: not said"
inst
is "$BGRT" && grep -q "previous one is back" "$B/out" && ! grep -q "a system step failed" "$B/out" ||
    fail "failed rebuild stops install.sh"
[ $rc = 2 ] || fail "install.sh: exit $rc, expected 2 (no agent port here)"

# a newer logo whose rebuild fails: the older one of ours again, and it counts as in place
reset
logo on "$D/vslop-logo.png"
cp "$D/vslop-logo.png" "$B/newer.png"; echo y >> "$B/newer.png"
: > "$S/fail-initramfs"
logo on "$B/newer.png"
[ $rc = 3 ] && on_ok || fail "a failed newer logo: the older one is not back"
logo on "$D/vslop-logo.png"
[ $rc = 0 ] && [ "$(rebuilds)" = 0 ] || fail "the older one does not count as in place"
# the first rebuild was stopped (no marker), the next fails: back to Ubuntu's
reset
logo on "$D/vslop-logo.png"
rm "$R/var/lib/vslop-gpup/logo-built"
logo on "$D/vslop-logo.png"
on_ok && [ "$(rebuilds)" = 1 ] || fail "a stopped rebuild is not made up for"
rm "$R/var/lib/vslop-gpup/logo-built"; : > "$S/fail-initramfs"
logo on "$D/vslop-logo.png"
[ $rc = 3 ] && is "$BGRT" && [ ! -e "$R$TH/vslop" ] || fail "stopped, then failed: Ubuntu's theme is not back"
# stopped between the two renames: the old files are used, not deleted
reset
logo on "$D/vslop-logo.png"
mv "$R$TH/vslop" "$R$TH/vslop.old"; : > "$S/fail-cp"
logo on "$D/vslop-logo.png" --force
[ $rc = 3 ] && on_ok || fail "stopped between the renames: our theme is lost"
# the disk is full: nothing changed, nothing left behind
reset; : > "$S/fail-cp"
logo on "$D/vslop-logo.png"
[ $rc = 3 ] && is "$BGRT" && [ ! -e "$R$TH/vslop" ] && [ ! -e "$R$TH/vslop.new" ] && [ "$(rebuilds)" = 0 ] || fail "full disk"
# links in our places: replaced, what they lead to stays
reset; mkdir "$R/keep"; echo k > "$R/keep/file"
ln -s "$R/keep" "$R$TH/vslop"; ln -s /nowhere "$R$TH/vslop.old"
logo on "$D/vslop-logo.png"
on_ok && [ ! -L "$R$TH/vslop" ] && [ -s "$R/keep/file" ] || fail "a link in our place"
reset; ln -s /nowhere "$R$TH/vslop"
logo on "$D/vslop-logo.png"
on_ok || fail "a link that leads nowhere"
# off whose rebuild fails can be run again
reset
logo on "$D/vslop-logo.png"
: > "$S/fail-initramfs"; logo off
[ $rc = 3 ] && is "$BGRT" || fail "off: a failed rebuild not reported"
rm "$S/fail-initramfs"; logo off
[ $rc = 0 ] && [ "$(rebuilds)" = 1 ] || fail "off again does not rebuild"
logo off
[ $rc = 0 ] && [ "$(rebuilds)" = 0 ] || fail "off a third time"
# Ubuntu's own theme chosen by hand is a choice too
for t in "$BGRT" "$TH/spinner/spinner.plymouth"; do
    reset; echo "$t" > "$S/value"; echo manual > "$S/mode"
    logo on "$D/vslop-logo.png"
    [ $rc = 0 ] && is "$t" && [ ! -e "$R$TH/vslop" ] && grep -q "chosen by hand" "$B/out" || fail "$t chosen by hand: replaced"
done
# remove_theme() itself refuses every other name (AGENTS.md working rule 12)
reset; mkdir "$R$TH/vslop"
{ echo 'say() { :; }'; sed -n '/^remove_theme() {/,/^}/p' tools/guest-tools/linux/vslop-logo.sh; echo 'remove_theme "$1"'; } > "$B/remove.sh"
for n in "" . .. / vslop/ vslop/.. ../themes mine spinner '*'; do
    if R="$R" TH="$TH" sh "$B/remove.sh" "$n"; then fail "remove_theme takes '$n'"; fi
done
[ -d "$R$TH/vslop" ] && [ -e "$R$MINE" ] && [ -s "$R$TH/spinner/spinner.plymouth" ] || fail "remove_theme removed something"
R="$R" TH="$TH" sh "$B/remove.sh" vslop && [ ! -e "$R$TH/vslop" ] || fail "remove_theme vslop"

# missing parts: one line, nothing changed
missing() {   # missing WHAT MESSAGE
    logo on "$D/vslop-logo.png"
    [ $rc = 3 ] && grep -q "$2" "$B/out" && [ "$(wc -l < "$B/out")" = 1 ] && is "$BGRT" &&
        [ ! -e "$R$TH/vslop" ] && [ "$(rebuilds)" = 0 ] || fail "missing $1"
}
reset; rm "$R$TH/spinner/spinner.plymouth"; missing "spinner theme" "no spinner theme"
reset; rm "$R/usr/lib/x86_64-linux-gnu/plymouth/two-step.so"; missing "module" "no two-step module"
reset; sed -i 's/two-step/script/' "$R$TH/spinner/spinner.plymouth"; missing "two-step theme" "not the expected"
reset; mv "$D/vslop-logo.png" "$B/logo"; missing "logo" "no logo"
echo text > "$D/vslop-logo.png"; missing "PNG" "no PNG"
mv "$B/logo" "$D/vslop-logo.png"

# not Ubuntu: untouched
reset
printf 'ID=linuxmint\nID_LIKE=ubuntu\n' > "$R/etc/os-release"
logo on "$D/vslop-logo.png" --force
[ $rc = 0 ] && is "$BGRT" && [ ! -e "$R$TH/vslop" ] && [ "$(rebuilds)" = 0 ] || fail "another distribution changed"

echo "PASS: guest boot splash logo (install.sh, twice, --remove-logo, --no-logo, own theme, failed and stopped runs, full disk, links, missing parts, not Ubuntu)"
