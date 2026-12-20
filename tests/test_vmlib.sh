#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/vmlib.c src/ctl/vmlib.h src/vmlib_posix.h src/vmlib_win.h src/manager_core.h src/manager_usb.h src/usbipd_win.h src/usb_helper_win.h tests/test_mgr_child.c tests/usbip_fake.py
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
B=build/vmlib-test
rm -rf $B; mkdir -p $B
fail() { echo "FAIL: vslop commands: $*"; exit 1; }
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_vmlib tests/test_vmlib.c src/core/vslop_config.c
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
    $V start "boot demo" --headless >$B/start.txt 2>&1 || { cat $B/start.txt; fail "start"; }
    trap '$V stop "Boot Demo" --force --timeout 5 >/dev/null 2>&1 || true' EXIT
    $V list >$B/list.txt
    grep -q "^Boot Demo .*running" $B/list.txt || { cat $B/list.txt; fail "list does not show it running"; }
    $V list --json | grep -q '"state": "running".*"pid": [0-9]' || fail "list --json"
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
    unset VSLOP_LIBRARY
    msg="$msg; KVM: start, list, live snapshot take/restore -keep (delete refused while running), stop (power button), stop --force on bootdemo$USBMSG"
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
    printf 'state\nbind 1;x\nfrob\n' >$W/helper-req.txt   # vslop.exe -usb-helper, the VM window's USB helper (src/usb_helper_win.h)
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
echo == usbmissing
bin\vslop.exe usb "Test VM" --library lib
echo rc=%ERRORLEVEL%
echo == start2
set PATH=%CD%\usbtool;%PATH%
echo usb-device = 0781:5581>>"lib\Test VM\vm.cfg"
echo usb-device = dead:beef>>"lib\Test VM\vm.cfg"
bin\vslop.exe start "Test VM" --library lib --vslop %S%
echo == usb
bin\vslop.exe -usb-helper <helper-req.txt >helper-out.bin
bin\vslop.exe usb "Test VM" --library lib
bin\vslop.exe usb "Test VM" --library lib attach 0781:5581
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
    sec snap | grep -q "^took snapshot (stand-in)" && sec snap | grep -q "deleted and repaired with the VM powered off" &&
        [ "$(sec snap | grep -c '^rc=')" = 2 ] && sec snap | grep -q "^rc=0" && sec snap | grep -q "^rc=1" ||
        { cat $B/wine.txt; fail "Wine: a live snapshot through the control pipe"; }
    sec stop | grep -q "is stopped" && sec stop | grep -q "^rc=0" || { cat $B/wine.txt; fail "Wine: stop"; }
    sec list2 | grep -q '"name": "Test VM".*"state": "stopped"' || { cat $B/wine.txt; fail "Wine: list --json after stop"; }
    sec force | grep -q "is stopped" || { cat $B/wine.txt; fail "Wine: stop --force"; }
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
    # vslop usb: without usbipd-win the install text; with the stand-in the list, attach, share-and-attach, detach on the control pipe
    sec usbmissing | grep -q "winget install --exact --id dorssel.usbipd-win" && sec usbmissing | grep -q "^rc=1" ||
        { cat $B/wine.txt; fail "Wine: vslop usb without usbipd-win"; }
    sec usb | grep -q "^1-7 .*10c4:ea60 .*not shared .*CP210x" && sec usb | grep -q "^attached 1-4 as USB port 5" &&
        sec usb | grep -q "^Sharing 1-7" && [ "$(sec usb | grep -c '^rc=0')" = 3 ] || { cat $B/wine.txt; fail "Wine: vslop usb list/attach/--share/detach"; }
    tr -d '\0\a\020\023\027' <$W/helper-out.bin | grep -a -q 'dev 1-4 0781 5581 1 0 USB Mass Storage Device' &&
        grep -a -q 'err not a bus ID' $W/helper-out.bin && grep -a -q 'err unknown request' $W/helper-out.bin ||
        { od -c $W/helper-out.bin | head -20; fail "Wine: vslop.exe -usb-helper's answers"; }
    tr -d '\r' <$W/usbtool/usbipd-stub.log | grep -q '^bind 1-7$' || fail "Wine: vslop usb attach --share ran usbipd bind --busid 1-7"
    for want in 'usb attach 1-4' 'usb attach 1-7' 'usb detach 1-4'; do
        tr -d '\r' <"$W/lib/Test VM/console.log" | grep -q "^control: $want\$" || { cat "$W/lib/Test VM/console.log"; fail "Wine: the VM got $want"; }
    done
    msg="$msg; Wine: vslop.exe show/start/list/snapshot take (control pipe)/stop/stop --force with a stand-in VM, the disk check, usage from a console, usb-device lines through a stand-in usbipd.exe on PATH, vslop usb list/attach (--share)/detach and its install text, vslop.exe -usb-helper"
else
    msg="$msg; Wine part skipped (no wine, MinGW or build/vslop.exe, or Wine does not start)"
fi
echo "PASS: vslop commands: $msg"
