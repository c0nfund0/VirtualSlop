#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/control.c src/disk/disk_copy.c src/disk/disk_copy.h src/ctl/vmlib.c src/ctl/vmlib.h src/vmlib_posix.h src/vmlib_win.h src/manager_core.h src/manager_usb.h src/usbipd_win.h tests/test_mgr_child.c tests/usbip_fake.py
# "vslop list|show|start|stop|open|snapshot|set|clone" (src/ctl/vmlib.c,
# clone's files: src/disk/disk_copy.c):
# covers: src/ctl/vmlib.c src/ctl/vmlib.h src/vmlib_posix.h src/vmlib_win.h src/manager_core.h src/manager_usb.h src/usbipd_win.h tests/test_mgr_child.c tests/usbip_fake.py
# "vslop list|show|start|stop|open|snapshot|usb" (src/ctl/vmlib.c):
#  1. tests/test_vmlib.c with ASan+UBSan: the library's location, name
#     matching, start's command line against the manager's mgr_run_args(),
#     list (text, JSON), show, the errors;
#  2. with /dev/kvm: build/vslop start/list/stop/stop --force on a library
#     VM booting tests/bootdemo.img (16 MB, one guest), through its control
#     socket;
#  3. with Wine: build/vslop.exe list/show/start/stop against a library, the
#     manager's stand-in child (tests/test_mgr_child.c) as the VM, all in
#     one Wine session (a cmd batch file: a process another "wine" command
#     started is not visible to OpenProcess here), and no arguments with
#     output to a pipe = the usage (not a double-click). Wine's
#     GetConsoleProcessList() always says 0, so the double-click branch
#     (start vslop-manager.exe, or the message box) cannot run here.
set -e
cd "$(dirname "$0")/.."
TIDY="build/vmlib-test"; . tests/tidy.sh
B=build/vmlib-test
rm -rf $B; mkdir -p $B
fail() { echo "FAIL: vslop commands: $*"; exit 1; }
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_vmlib tests/test_vmlib.c src/core/vslop_config.c src/core/term_filter.c src/disk/ovf_write.c src/core/hcs_doc.c src/core/json_w.c src/core/engine.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
$RUN $B/test_vmlib >$B/log 2>&1 || { cat $B/log; fail "unit test"; }
msg="$(tail -n 1 $B/log | sed 's/^PASS: //')"

# 2. a real VM on KVM
if [ -c /dev/kvm ] && [ -w /dev/kvm ] && [ -x build/vslop ]; then
    L="$PWD/$B/lib"
    mkdir -p "$L/Boot Demo"
    cp tests/bootdemo.img "$L/Boot Demo/"
    truncate -s 1M "$L/Boot Demo/disk.img"   # a disk it writes: live snapshots
    printf 'format = 2\nname = Boot Demo\nos = other\nm = 16\nfda = bootdemo.img\nhda = disk.img\nboot = a\n' >"$L/Boot Demo/vm.cfg"
    export VSLOP_LIBRARY="$L"
    V=build/vslop
    # vslop set with vslop's own option checks: a refusal says why and writes nothing, a change round-trips
    $V set "boot demo" m=32 rtc=bogus >$B/set.txt 2>&1 && fail "set rtc=bogus was taken"
    grep -q "rtc: -rtc: utc or local" $B/set.txt || { cat $B/set.txt; fail "set's refusal from vslop's -rtc"; }
    grep -q "^m = 16$" "$L/Boot Demo/vm.cfg" || fail "a refused set changed vm.cfg"
    $V set "boot demo" guest-tools=tools.iso >$B/set.txt 2>&1 && fail "set guest-tools=FILE was taken (a switch)"
    $V set "boot demo" m=24 rtc=local guest-tools=on >$B/set.txt 2>&1 || { cat $B/set.txt; fail "set m=24 rtc=local"; }
    grep -q "^m = 24$" "$L/Boot Demo/vm.cfg" && grep -q "^rtc = local$" "$L/Boot Demo/vm.cfg" && grep -q "^fda = bootdemo.img$" "$L/Boot Demo/vm.cfg" &&
        grep -q "^guest-tools = on$" "$L/Boot Demo/vm.cfg" ||
        { cat "$L/Boot Demo/vm.cfg"; fail "set's vm.cfg"; }
    $V set "boot demo" m=16 rtc= guest-tools= >$B/set.txt 2>&1 || { cat $B/set.txt; fail "set back"; }
    $V start "boot demo" --headless >$B/start.txt 2>&1 || { cat $B/start.txt; fail "start"; }
    trap '$V stop "Boot Demo" --force --timeout 5 >/dev/null 2>&1 || true' EXIT
    $V list >$B/list.txt
    grep -q "^Boot Demo .*running" $B/list.txt || { cat $B/list.txt; fail "list does not show it running"; }
    $V list --json | grep -q '"state": "running".*"pid": [0-9]' || fail "list --json"
    $V set "Boot Demo" m=32 >$B/set.txt 2>&1 && fail "set on a running VM was taken"
    grep -q "is running: power it off" $B/set.txt || { cat $B/set.txt; fail "set's refusal while running"; }
    $V start "Boot Demo" >$B/again.txt 2>&1 && fail "a second start was not refused"
    grep -q "running already" $B/again.txt || { cat $B/again.txt; fail "second start's message"; }
    # live snapshots through the control pipe (0.3): take, restore (with keep), delete refused
    $V snapshot "boot demo" take "first one" -note 'a 50% note' >$B/snap.txt 2>&1 || { cat $B/snap.txt; fail "live take"; }
    grep -q 'took snapshot "first one" (disks and running state)' $B/snap.txt || { cat $B/snap.txt; fail "live take's answer"; }
    grep -q '^state = Snapshots/{.*}.state$' "$L/Boot Demo/snapshots.cfg" || fail "no state line after a live take"
    grep -q '^note = a 50% note$' "$L/Boot Demo/snapshots.cfg" || { cat "$L/Boot Demo/snapshots.cfg"; fail "the note"; }
    $V snapshot "boot demo" restore "first one" -keep "kept" >$B/snap.txt 2>&1 || { cat $B/snap.txt; fail "live restore -keep"; }
    grep -q 'restored snapshot "first one".*kept as "kept"' $B/snap.txt || { cat $B/snap.txt; fail "live restore's answer"; }
    $V snapshot "boot demo" delete kept >$B/snap.txt 2>&1 && fail "delete while running was not refused"
    grep -q "deleted and repaired with the VM powered off" $B/snap.txt || { cat $B/snap.txt; fail "delete's refusal"; }
    $V list | grep -q "^Boot Demo .*running" || fail "the VM stopped after the live snapshots"
    $V snapshot "boot demo" list >$B/snap.txt 2>&1 && grep -q kept $B/snap.txt || { cat $B/snap.txt; fail "list while running"; }
    # the power button (the guest has no ACPI: it keeps running), then off
    $V stop "boot demo" --timeout 1 >$B/stop.txt 2>&1 && fail "stop of a guest that ignores the button said stopped"
    grep -q "Pressed the power button" $B/stop.txt || { cat $B/stop.txt; fail "stop's power button"; }
    $V stop "boot demo" --force >$B/force.txt 2>&1 || { cat $B/force.txt; fail "stop --force"; }
    grep -q "is stopped" $B/force.txt || fail "stop --force's message"
    trap - EXIT
    $V list | grep -q "^Boot Demo .*stopped" || fail "stopped VM still listed as running"
    grep -q "vslop test OK" "$L/Boot Demo/console.log" || { cat "$L/Boot Demo/console.log"; fail "the guest did not run"; }
    for s in kept "first one"; do $V snapshot "Boot Demo" delete "$s" >>$B/snap.txt 2>&1 || { cat $B/snap.txt; fail "delete $s powered off"; }; done
    [ -z "$(ls "$L/Boot Demo/Snapshots" 2>/dev/null)" ] || { ls -la "$L/Boot Demo/Snapshots"; fail "files left after deleting the live snapshots"; }
    # save state (0.4): keys typed into the guest, stop --save, the next
    # start resumes (the keys are still on the screen: no cold boot)
    if command -v python3 >/dev/null; then
        CTL="python3 tools/vslop_ctl.py pipe:$($V show "Boot Demo" | grep -o 'pipe:[^ ]*' | head -1 | cut -d: -f2) none"
        $V start "Boot Demo" --headless >$B/ss.txt 2>&1 || { cat $B/ss.txt; fail "start for save state"; }
        trap '$V stop "Boot Demo" --force --timeout 5 >/dev/null 2>&1 || true' EXIT
        for i in $(seq 50); do grep -q "vslop test OK" "$L/Boot Demo/console.log" 2>/dev/null && break; sleep 0.2; done
        $CTL keys zqxj >/dev/null && sleep 0.5
        $CTL text | grep -q zqxj || fail "save state: the typed keys are not on the screen"
        $V stop "Boot Demo" --save >$B/ss.txt 2>&1 || { cat $B/ss.txt; fail "stop --save"; }
        grep -q 'Saved the state of "Boot Demo"' $B/ss.txt && grep -q "is stopped" $B/ss.txt || { cat $B/ss.txt; fail "stop --save's output"; }
        $V list | grep -q "^Boot Demo .*saved" || { $V list; fail "list does not show the saved state"; }
        $V list --json | grep -q '"state": "saved"' || fail "list --json: saved"
        $V set "Boot Demo" m=32 >$B/ss.txt 2>&1 && fail "set on a saved VM was taken"
        grep -q "has a saved state" $B/ss.txt || { cat $B/ss.txt; fail "set's refusal on a saved VM"; }
        $V start "Boot Demo" --headless >$B/ss.txt 2>&1 || { cat $B/ss.txt; fail "start from the saved state"; }
        for i in $(seq 50); do grep -q "resumed the saved state" "$L/Boot Demo/console.log" 2>/dev/null && break; sleep 0.2; done
        grep -q "resumed the saved state" "$L/Boot Demo/console.log" || { cat "$L/Boot Demo/console.log"; fail "the saved state was not resumed"; }
        $CTL text | grep -q zqxj || fail "save state: the screen after the resume is not the saved one"
        [ ! -e "$L/Boot Demo/snapshots.cfg" ] && [ -z "$(ls "$L/Boot Demo/Snapshots" 2>/dev/null)" ] || { ls -la "$L/Boot Demo" "$L/Boot Demo/Snapshots"; fail "save state: files left after the resume"; }
        $V stop "Boot Demo" --force >/dev/null 2>&1 || true
        trap - EXIT
        SSMSG=", save state (stop --save, listed saved, set refused, the next start resumes the screen as it was)"
    fi
    $V nosuchcommand 2>$B/unk.txt && fail "an unknown command was taken"
    grep -q 'unknown command "nosuchcommand"' $B/unk.txt || fail "unknown command's hint"
    # a usb-device line: start finds its bus ID in the USB/IP server's list (tests/usbip_fake.py) and passes -usbdev
    if command -v python3 >/dev/null; then
        UP=$((23000 + $$ % 2000))
        rm -f $B/usb-ready
        python3 tests/usbip_fake.py $UP --ready $B/usb-ready --log $B/usb-fake.log 2>$B/usb-fake.err &
        FAKE=$!
        for i in $(seq 100); do [ -f $B/usb-ready ] && break; sleep 0.05; done
        printf 'usb\nusb-device = 1209:0003,server=127.0.0.1:%s\nusb-device = 1209:0001,serial=NOPE,server=127.0.0.1:%s\n' $UP $UP >>"$L/Boot Demo/vm.cfg"
        $V start "Boot Demo" --headless >$B/usb-start.txt 2>&1 || { kill $FAKE; cat $B/usb-start.txt; fail "start with a usb-device line"; }
        trap '$V stop "Boot Demo" --force --timeout 5 >/dev/null 2>&1 || true; kill $FAKE 2>/dev/null' EXIT
        for i in $(seq 100); do grep -q "import 2-1 ok" $B/usb-fake.log 2>/dev/null && break; sleep 0.1; done
        $V stop "Boot Demo" --force >/dev/null 2>&1 || true
        kill $FAKE 2>/dev/null; trap - EXIT
        grep -q "import 2-1 ok" $B/usb-fake.log || { cat $B/usb-start.txt $B/usb-fake.log "$L/Boot Demo/console.log"; fail "the usb-device line's device was not imported"; }
        grep -q "1209:0001 serial NOPE is not plugged in" $B/usb-start.txt || { cat $B/usb-start.txt; fail "no note for the device left out"; }
        USBMSG=", a usb-device line found in a USB/IP server's list and imported"
    fi
    # vslop clone with the real copies: a raw disk and a VDI, both under a
    # snapshot (the clone has their current state, flat, no snapshots), a
    # leftover of an interrupted clone cleaned up, the clone boots
    if command -v qemu-img >/dev/null; then
        C="$L/Cl Src"
        mkdir -p "$C"
        cp tests/bootdemo.img "$C/"
        truncate -s 16M "$C/r.img"
        head -c 3145728 /dev/urandom >$B/rnd.bin
        dd if=$B/rnd.bin of="$C/r.img" bs=1M seek=5 conv=notrunc status=none
        qemu-img convert -O vdi "$C/r.img" "$C/v.vdi"
        printf 'format = 2\nname = Cl Src\nm = 16\nfda = bootdemo.img\nhda = r.img\ndisk = v.vdi\nboot = a\nuuid = 11111111-2222-4333-8444-555555555555\n' >"$C/vm.cfg"
        $V snapshot "cl src" take one >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "snapshot before the clone"; }
        mkdir -p "$L/.Cl Copy.clone"; echo junk >"$L/.Cl Copy.clone/left.img"
        $V clone "cl src" "Cl Copy" >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "clone"; }
        D="$L/Cl Copy"
        grep -q 'Cloned "Cl Src" as "Cl Copy"' $B/clone.txt && grep -q "copying v.vdi: [0-9]*%" $B/clone.txt || { cat $B/clone.txt; fail "clone's output"; }
        [ ! -e "$L/.Cl Copy.clone" ] && [ ! -e "$D/snapshots.cfg" ] && [ ! -e "$D/Snapshots" ] || { ls -la "$L" "$D"; fail "clone's folders"; }
        cmp -s "$C/r.img" "$D/r.img" && cmp -s "$C/bootdemo.img" "$D/bootdemo.img" || fail "the raw disk's copy differs"
        qemu-img check "$D/v.vdi" >$B/qcheck.txt 2>&1 || { cat $B/qcheck.txt; fail "qemu-img check of the VDI copy"; }
        qemu-img compare "$C/v.vdi" "$D/v.vdi" >/dev/null || fail "the VDI copy differs (qemu-img compare)"
        [ "$(qemu-img info --output=json "$D/v.vdi" | grep -c '"format": "vdi"')" = 1 ] || fail "the copy is not a VDI"
        grep -q "^uuid = " "$D/vm.cfg" && ! grep -q "11111111-2222" "$D/vm.cfg" && grep -q "^name = Cl Copy$" "$D/vm.cfg" || { cat "$D/vm.cfg"; fail "clone's vm.cfg"; }
        $V list | grep -q "^Cl Copy " || fail "list does not show the clone"
        $V clone "cl src" "cl copy" >$B/clone.txt 2>&1 && fail "a clone onto an existing VM was taken"
        $V start "Cl Copy" --headless >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "start the clone"; }
        trap '$V stop "Cl Copy" --force --timeout 5 >/dev/null 2>&1 || true' EXIT
        $V clone "cl copy" "Cl Third" >$B/clone.txt 2>&1 && fail "clone of a running VM was taken"
        grep -q "is running: shut it down first" $B/clone.txt || { cat $B/clone.txt; fail "clone's refusal while running"; }
        for i in $(seq 50); do grep -q "vslop test OK" "$D/console.log" 2>/dev/null && break; sleep 0.2; done
        $V stop "Cl Copy" --force >/dev/null 2>&1 || true
        trap - EXIT
        grep -q "vslop test OK" "$D/console.log" || { cat "$D/console.log"; fail "the clone did not boot"; }
        # --linked: differencing images on the source's snapshot (its
        # images in Snapshots/, the chain through the source's list), the
        # snapshot kept while the clone exists, the clone boots
        $V snapshot "cl src" take two >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "second snapshot before the linked clone"; }
        $V clone "cl src" "Cl Link" --linked nope >$B/clone.txt 2>&1 && fail "--linked to no such snapshot was taken"
        grep -q 'no snapshot named "nope"' $B/clone.txt && [ ! -e "$L/Cl Link" ] || { cat $B/clone.txt; fail "--linked nope's refusal"; }
        $V clone "cl src" "Cl Link" --linked two >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "clone --linked"; }
        E="$L/Cl Link"
        grep -q '(linked to snapshot "two")' $B/clone.txt && grep -q "^linked = 1" "$E/snapshots.cfg" && grep -qx "clone = 2,Cl Link" "$C/linked-clones.cfg" && grep -qx "format = 1" "$C/linked-clones.cfg" ||
            { cat $B/clone.txt "$E/snapshots.cfg" "$C/linked-clones.cfg"; fail "clone --linked's files"; }
        grep -q "^hda = $C/Snapshots/{.*}.vdi$" "$E/vm.cfg" && [ "$(ls "$E/Snapshots" | wc -l)" = 2 ] && [ ! -e "$E/r.img" ] || { cat "$E/vm.cfg"; ls -la "$E"; fail "clone --linked copied or named the wrong disks"; }
        $V snapshot "cl src" delete two >$B/clone.txt 2>&1 && fail "the source deleted the linked clone's snapshot"
        grep -q 'the linked clone "Cl Link" is built on snapshot "two"' $B/clone.txt || { cat $B/clone.txt; fail "the source's refusal"; }
        $V snapshot "cl src" restore two >$B/clone.txt 2>&1 && fail "the source restored the linked clone's snapshot"
        $V snapshot "cl link" delete two >$B/clone.txt 2>&1 && fail "the linked clone deleted its base"
        grep -q "linked clone's base" $B/clone.txt || { cat $B/clone.txt; fail "the clone's refusal"; }
        $V start "Cl Link" --headless >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "start the linked clone"; }
        trap '$V stop "Cl Link" --force --timeout 5 >/dev/null 2>&1 || true' EXIT
        for i in $(seq 50); do grep -q "vslop test OK" "$E/console.log" 2>/dev/null && break; sleep 0.2; done
        $V snapshot "cl link" take mine >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "a live snapshot of the linked clone"; }
        $V stop "Cl Link" --force >/dev/null 2>&1 || true
        trap - EXIT
        grep -q "vslop test OK" "$E/console.log" || { cat "$E/console.log"; fail "the linked clone did not boot"; }
        $V snapshot "cl link" delete mine >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "the linked clone's own snapshot"; }
        rm -rf "$E"                                    # the clone gone: its record is stale
        $V snapshot "cl src" delete two >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "a stale record still kept the snapshot"; }
        CLMSG=", clone (raw + VDI under a snapshot: cmp, qemu-img check/compare; the clone boots; refused while running), clone --linked (no copies, the source's snapshot kept from delete/restore, the clone's base kept, boots, takes a live snapshot; stale record ignored)"
        # a VM on a VHD (src/disk/disk_vhd.c): its clone's disk is a new dynamic VHD with the same contents
        H="$L/Vh Src"
        mkdir -p "$H"
        cp tests/bootdemo.img "$H/"
        qemu-img convert -q -f raw -O vpc -o subformat=dynamic,force_size=on "$C/r.img" "$H/d.vhd"
        printf 'format = 2\nname = Vh Src\nm = 16\nfda = bootdemo.img\nhda = d.vhd\nboot = a\n' >"$H/vm.cfg"
        $V clone "vh src" "Vh Copy" >$B/clone.txt 2>&1 || { cat $B/clone.txt; fail "clone of a VM on a VHD"; }
        [ "$(qemu-img info --output=json "$L/Vh Copy/d.vhd" | grep -c '"format": "vpc"')" = 1 ] && qemu-img compare -q -f vpc -F raw "$L/Vh Copy/d.vhd" "$C/r.img" ||
            { cat $B/clone.txt; fail "the VHD's copy is not a VHD with the same contents"; }
        CLMSG="$CLMSG, a VM on a VHD cloned into a new VHD"
    fi
    # a VM folder moved to another place: set writes the paths inside it
    # relative to it, and vslop finds them from vm.cfg's new folder
    M="$L/Moved Demo"
    mkdir -p "$M/disks"
    cp tests/bootdemo.img "$M/disks/"
    truncate -s 1M "$M/disk.img"
    printf 'format = 2\nname = Moved Demo\nm = 16\nfda = %s/disks/bootdemo.img\nhda = %s/disk.img\ncdrom = %s/tests/bootdemo.img\nboot = a\n' "$M" "$M" "$PWD" >"$M/vm.cfg"
    $V set "moved demo" m=16 >$B/set.txt 2>&1 || { cat $B/set.txt; fail "set on the VM to move"; }
    grep -q "^fda = disks/bootdemo.img$" "$M/vm.cfg" && grep -q "^hda = disk.img$" "$M/vm.cfg" && grep -q "^cdrom = $PWD/tests/bootdemo.img$" "$M/vm.cfg" ||
        { cat "$M/vm.cfg"; fail "set did not write the paths inside the folder relative (and the one outside absolute)"; }
    L2="$PWD/$B/lib2"
    mkdir -p "$L2"
    mv "$M" "$L2/"
    M="$L2/Moved Demo"
    VSLOP_LIBRARY="$L2" $V start "moved demo" --headless >$B/moved.txt 2>&1 || { cat $B/moved.txt; fail "start the moved VM"; }
    trap 'VSLOP_LIBRARY="$L2" $V stop "Moved Demo" --force --timeout 5 >/dev/null 2>&1 || true' EXIT
    for i in $(seq 50); do grep -q "vslop test OK" "$M/console.log" 2>/dev/null && break; sleep 0.2; done
    VSLOP_LIBRARY="$L2" $V stop "Moved Demo" --force >/dev/null 2>&1 || true
    trap - EXIT
    grep -q "vslop test OK" "$M/console.log" || { cat "$M/console.log"; fail "the moved VM did not boot from its new folder"; }
    unset VSLOP_LIBRARY
    msg="$msg; KVM: set (vslop's checks, round trip, refused while running), start, list, live snapshot take/restore -keep (delete refused while running), stop (power button), stop --force on bootdemo$SSMSG$USBMSG$CLMSG; a VM folder moved (relative paths from set) boots"
else
    msg="$msg; KVM part skipped (no /dev/kvm or build/vslop)"
fi

# 3. vslop.exe under Wine
if [ "$VMLIB_WINE" != 0 ] && command -v wine >/dev/null && command -v x86_64-w64-mingw32-gcc >/dev/null && [ -f build/vslop.exe ] &&
   WINEDEBUG=-all timeout 60 wine cmd /c echo ok 2>/dev/null | grep -q ok; then
    W=$B/w
    mkdir -p $W/bin "$W/lib/Test VM" "$W/lib/Same Disk"
    cp build/vslop.exe $W/bin/
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -municode -o $W/bin/test_mgr_child.exe tests/test_mgr_child.c
    mkdir -p $W/usbtool
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -municode -o $W/usbtool/usbipd.exe tests/test_usbipd_stub.c
    for dll in winhvplatform winhvemulation; do   # stand-ins: vslop.exe imports WHP
        x86_64-w64-mingw32-objdump -p build/vslop.exe |
            awk -v d="DLL Name: $dll.dll" 'index($0, d) { on = 1; next } /DLL Name:/ { on = 0 } on && NF == 3 && $3 ~ /^WHv/ { print $3 }' |
            sed 's/.*/__declspec(dllexport) long &(void) { return (long)0x80004001; }/' >$W/bin/$dll.c
        x86_64-w64-mingw32-gcc -shared -o $W/bin/$dll.dll $W/bin/$dll.c
    done
    printf 'format = 2\nname = Test VM\nos = linux\nm = 64\nhda = disk.img\n' >"$W/lib/Test VM/vm.cfg"
    printf 'extra = --window --off-on-shutdown\ndebug = stat\n' >"$W/lib/Test VM/manager.cfg"
    printf 'name = Same Disk\nhda = ..\\Test VM\\disk.img\n' >"$W/lib/Same Disk/vm.cfg"
    mkdir -p "$W/lib/Clone Me"
    truncate -s 4M "$W/lib/Clone Me/r.img"
    head -c 1048576 /dev/urandom | dd of="$W/lib/Clone Me/r.img" bs=1M seek=1 conv=notrunc status=none
    printf 'format = 2\nname = Clone Me\nm = 16\nhda = r.img\nshare = s=sub\n' >"$W/lib/Clone Me/vm.cfg"
    cat >$W/t.bat <<'EOF'
@echo off
set S=bin\test_mgr_child.exe
echo == show
bin\vslop.exe show "test vm" --library lib
echo == start
bin\vslop.exe start "TEST VM" --library lib --vslop %S% -- -m 128
echo rc=%ERRORLEVEL%
echo == list
bin\vslop.exe list --library lib
echo == busy
bin\vslop.exe start "same disk" --library lib --vslop %S%
echo rc=%ERRORLEVEL%
rem The stand-in makes its control pipe after start has returned: wait for it
rem (show asks "agent ip" through it), at most 30 tries; only this wait is retried
echo == pipe
set T=0
:pipewait
set /a T+=1
bin\vslop.exe show "Test VM" --library lib >pipe.txt 2>&1
find "10.0.2.15" pipe.txt >nul
if errorlevel 1 if %T% lss 30 (ping -n 2 127.0.0.1 >nul & goto pipewait)
type pipe.txt
echo tries=%T%
echo == snap
bin\vslop.exe snapshot --library lib "Test VM" take "a 50%%" -note "x y"
echo rc=%ERRORLEVEL%
bin\vslop.exe snapshot --library lib "Test VM" delete "a 50%%"
echo rc=%ERRORLEVEL%
echo == stop
bin\vslop.exe stop "Test VM" --library lib --timeout 10
echo rc=%ERRORLEVEL%
echo == list2
bin\vslop.exe list --library lib --json
echo == set
bin\vslop.exe set "Test VM" --library lib m=96 smp=2 rtc=local
echo rc=%ERRORLEVEL%
bin\vslop.exe set "Test VM" --library lib rtc=sometimes
echo rc=%ERRORLEVEL%
echo == clone
bin\vslop.exe clone "clone me" "Clone Two" --library lib
echo rc=%ERRORLEVEL%
echo == usbmissing
bin\vslop.exe usb "Test VM" --library lib
echo rc=%ERRORLEVEL%
echo == start2
set PATH=%CD%\usbtool;%PATH%
echo usb-device = 0781:5581>>"lib\Test VM\vm.cfg"
echo usb-device = dead:beef>>"lib\Test VM\vm.cfg"
bin\vslop.exe start "Test VM" --library lib --vslop %S%
echo == usb
bin\vslop.exe usb "Test VM" --library lib
bin\vslop.exe usb "Test VM" --library lib attach 0781:5581
echo rc=%ERRORLEVEL%
bin\vslop.exe usb "Test VM" --library lib attach 1-7
echo rc=%ERRORLEVEL%
bin\vslop.exe usb "Test VM" --library lib attach 1-7 --share
echo rc=%ERRORLEVEL%
bin\vslop.exe usb "Test VM" --library lib detach 1-4
echo rc=%ERRORLEVEL%
echo == force
bin\vslop.exe stop "Test VM" --library lib --force
echo rc=%ERRORLEVEL%
echo == usage
bin\vslop.exe
echo == end
EOF
    (cd $W && WINEDEBUG=-all timeout 120 wine cmd /c t.bat) 2>&1 | tr -d '\r' >$B/wine.txt || true
    sec() { sed -n "/^== $1\$/,/^== /p" $B/wine.txt; }
    sec show | grep -q 'Start command:.*vslop.exe -config ".*\\lib\\Test VM\\vm.cfg" -attach Test-VM-[0-9a-f]* -control pipe:Test-VM-[0-9a-f]* --window --off-on-shutdown' ||
        { cat $B/wine.txt; fail "Wine: show's start command"; }
    sec start | grep -q "^rc=0" || { cat $B/wine.txt; fail "Wine: start"; }
    sec list | grep -q "^Test VM .*running" || { cat $B/wine.txt; fail "Wine: list after start"; }
    sec busy | grep -q "is in use by the running VM" && sec busy | grep -q "^rc=1" || { cat $B/wine.txt; fail "Wine: the disk check"; }
    sec pipe | grep -q "^Guest IP: *10.0.2.15$" || { cat $B/wine.txt; fail "Wine: the stand-in's control pipe (show's Guest IP) not there after 30 tries"; }
    sec snap | grep -q "^took snapshot (stand-in)" && sec snap | grep -q "deleted and repaired with the VM powered off" &&
        [ "$(sec snap | grep -c '^rc=')" = 2 ] && sec snap | grep -q "^rc=0" && sec snap | grep -q "^rc=1" ||
        { cat $B/wine.txt; fail "Wine: a live snapshot through the control pipe"; }
    sec stop | grep -q "is stopped" && sec stop | grep -q "^rc=0" || { cat $B/wine.txt; fail "Wine: stop"; }
    sec list2 | grep -q '"name": "Test VM".*"state": "stopped"' || { cat $B/wine.txt; fail "Wine: list --json after stop"; }
    sec force | grep -q "is stopped" || { cat $B/wine.txt; fail "Wine: stop --force"; }
    sec set | grep -q '^Changed "Test VM": m=96 smp=2 rtc=local' && sec set | grep -q "rtc: -rtc: utc or local" &&
        [ "$(sec set | grep -c '^rc=')" = 2 ] && sec set | grep -q "^rc=1" ||
        { cat $B/wine.txt; fail "Wine: set"; }
    tr -d '\r' <"$W/lib/Test VM/vm.cfg" | grep -q '^m = 96$' && tr -d '\r' <"$W/lib/Test VM/vm.cfg" | grep -q '^rtc = local$' ||
        { cat "$W/lib/Test VM/vm.cfg"; fail "Wine: set's vm.cfg"; }
    sec clone | grep -q '^Cloned "Clone Me" as "Clone Two"' && sec clone | grep -q "^rc=0" || { cat $B/wine.txt; fail "Wine: clone"; }
    cmp -s "$W/lib/Clone Me/r.img" "$W/lib/Clone Two/r.img" || fail "Wine: clone's disk differs"
    tr -d '\r' <"$W/lib/Clone Two/vm.cfg" | grep -q '^share = s=[A-Z]:\\.*\\lib\\Clone Me\\sub$' || { cat "$W/lib/Clone Two/vm.cfg"; fail "Wine: clone's share path"; }
    [ ! -e "$W/lib/.Clone Two.clone" ] || fail "Wine: clone's temporary folder left"
    sec usage | grep -q "vslop -config vm.cfg" || { cat $B/wine.txt; fail "Wine: no arguments from a console is not the usage"; }
    # the stand-in saw what the manager would have run, in its folder, with manager.cfg's debug flags
    log="$W/lib/Test VM/console.old.log"
    tr -d '\r' <"$log" | grep -q '^arg9=-m$' || { cat "$log"; fail "Wine: the options after --"; }
    tr -d '\r' <"$log" | grep -q '^VSLOP_DEBUG=stat$' || fail "Wine: VSLOP_DEBUG"
    tr -d '\r' <"$log" | grep -q '^control: shutdown 120$' || fail "Wine: stop's command"
    tr -d '\r' <"$log" | grep -q '^control: snapshot take a%2050%25 x%20y$' || { cat "$log"; fail "Wine: the live take's command"; }
    tr -d '\r' <"$W/lib/Test VM/console.log" | grep -q '^control: poweroff$' || fail "Wine: stop --force's command"
    # usb-device lines: usbipd.exe (a stand-in, tests/test_usbipd_stub.c) found on PATH, its bus ID passed, the missing one noted
    tr -d '\r' <"$W/lib/Test VM/console.log" | grep -q '=usbip:127.0.0.1:3240,busid=1-4$' || { cat "$W/lib/Test VM/console.log"; fail "Wine: start's -usbdev from usbipd state"; }
    sec start2 | grep -q "note: USB device dead:beef is not plugged in" || { cat $B/wine.txt; fail "Wine: start's note on a USB device left out"; }
    msg="$msg; Wine: vslop.exe set (vslop.exe's checks), clone (a disk copied, paths made absolute), show (Guest IP through the pipe, $(sec pipe | sed -n 's/^tries=//p') tries)/start/list/snapshot take (control pipe)/stop/stop --force with a stand-in VM, the disk check, usage from a console, usb-device lines through a stand-in usbipd.exe on PATH"
    # vslop usb: without usbipd-win the install text; with the stand-in the list, attach (shared), the
    # unshared one refused with the manual share steps (option B: vslop never runs usbipd bind), detach
    sec usbmissing | grep -q "winget install --exact --id dorssel.usbipd-win" && sec usbmissing | grep -q "^rc=1" ||
        { cat $B/wine.txt; fail "Wine: vslop usb without usbipd-win"; }
    sec usb | grep -q "^1-7 .*10c4:ea60 .*not shared .*CP210x" && sec usb | grep -q "^attached 1-4 as USB port 5" &&
        sec usb | grep -q "usbipd bind --busid 1-7" && sec usb | grep -q -- "--share is gone" &&
        [ "$(sec usb | grep -c '^rc=0')" = 2 ] && [ "$(sec usb | grep -c '^rc=1')" = 2 ] ||
        { cat $B/wine.txt; fail "Wine: vslop usb list/attach/unshared attach/--share/detach"; }
    tr -d '\r' <$W/usbtool/usbipd-stub.log | grep -q '^bind' && fail "Wine: vslop.exe ran usbipd bind (option B: it must not)" || true
    for want in 'usb attach 1-4' 'usb detach 1-4'; do
        tr -d '\r' <"$W/lib/Test VM/console.log" | grep -q "^control: $want\$" || { cat "$W/lib/Test VM/console.log"; fail "Wine: the VM got $want"; }
    done
    tr -d '\r' <"$W/lib/Test VM/console.log" | grep -q 'usb attach 1-7' && fail "Wine: the unshared device was attached anyway" || true
    msg="$msg; Wine: vslop.exe show/start/list/snapshot take (control pipe)/stop/stop --force with a stand-in VM, the disk check, usage from a console, usb-device lines through a stand-in usbipd.exe on PATH, vslop usb list/attach/detach, the unshared one refused with the share steps and --share gone, and its install text"
else
    msg="$msg; Wine part skipped (no wine, MinGW or build/vslop.exe, or Wine does not start)"
fi
echo "PASS: vslop commands: $msg"
