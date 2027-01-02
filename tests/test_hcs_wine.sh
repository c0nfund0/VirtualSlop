#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop.exe -engine hcs end to end under Wine, with Hyper-V's compute
# service stood in for: tests/stub_computecore.c is built as
# computecore.dll into a Wine prefix of this test's own (build/hcs-wine,
# made once; vslop loads computecore.dll from system32 only), and logs
# every call. With -display none (the window needs Windows' RDP control)
# each run must: create the guest state file next to the disk and grant
# the VM access to the disk and to it; create the VM with the guest OS's
# Secure Boot template, the guest state file and the guest tools'
# Hyper-V socket ports; with -gpu partition, add the GPU; and at the end
# revoke what it granted. A Linux guest asks for no vTPM; -guest-state
# names another file; a host without a vTPM leaves a Windows guest's
# default one out with a note and refuses -tpm on. Skipped without wine, mingw or qemu-img
# (HCS_WINE=0 skips it too).
# covers: src/host/hcs_win.c src/host/hcn_win.c src/core/hcs_doc.c src/vslop.c
set -e
cd "$(dirname "$0")/.."
TIDY="build/hcs-wine"; . tests/tidy.sh
MINGW=x86_64-w64-mingw32-gcc
if [ "$HCS_WINE" = 0 ] || ! command -v wine >/dev/null || ! command -v $MINGW >/dev/null || ! command -v qemu-img >/dev/null ||
   [ ! -f build/vslop.exe ]; then
    echo "SKIP: hcs under Wine (needs wine, mingw, qemu-img and build/vslop.exe)"; exit 0
fi
B=build/hcs-wine
mkdir -p $B/win $B/vm
export WINEPREFIX="$PWD/$B/prefix" WINEDEBUG=-all
trap 'wineserver -k 2>/dev/null || true' EXIT   # (a prefix of its own)
[ -d "$WINEPREFIX/drive_c/windows/system32" ] || wineboot -i >/dev/null 2>&1
$MINGW -shared -O2 -Wall -Wextra -Werror -o "$WINEPREFIX/drive_c/windows/system32/computecore.dll" tests/stub_computecore.c
$MINGW -shared -O2 -Wall -Wextra -Werror -o "$WINEPREFIX/drive_c/windows/system32/computenetwork.dll" tests/stub_computenetwork.c -lole32
cp build/vslop.exe $B/win/
for dll in winhvplatform winhvemulation; do   # the hypervisor's DLLs: every import, failing (not used by -engine hcs)
    x86_64-w64-mingw32-objdump -p build/vslop.exe |
        awk -v d="DLL Name: $dll.dll" 'index($0, d) { on = 1; next } /DLL Name:/ { on = 0 } on && NF == 3 && $3 ~ /^WHv/ { print $3 }' |
        sed 's/.*/__declspec(dllexport) long &(void) { return (long)0x80004001; }/' >$B/win/$dll.c
    $MINGW -shared -o $B/win/$dll.dll $B/win/$dll.c
done

export VSLOP_TEST_NOBOX=1   # what vslop shows in a message box goes to stderr: "vslop: (message box) ..."
# run NAME ARGS...: one start of the VM; its calls in $B/NAME.log, its output in $B/NAME.out
run() {
    name=$1; shift
    rm -f $B/$name.log
    VSLOP_STUB_HCS_LOG="$(winepath -w $B/$name.log)" timeout 120 wine $B/win/vslop.exe -engine hcs -display none "$@" \
        >$B/$name.out 2>&1 || { cat $B/$name.out; echo "FAIL: $name: vslop.exe -engine hcs ended with an error"; exit 1; }
    [ -s $B/$name.log ] || { cat $B/$name.out; echo "FAIL: $name: no call reached the stand-in computecore.dll"; exit 1; }
}

rm -f $B/vm/*
qemu-img create -q -f vpc $B/vm/disk.vhd 64M
VHD="$(winepath -w $B/vm/disk.vhd)"
run win -hda "$VHD" -m 2048 -gpu partition
run linux -hda "$VHD" -guest-os linux -tpm none
run gs -hda "$VHD" -guest-os linux -guest-state "$(winepath -w $B/vm)\\other.vmgs"
# the network: an endpoint on the Default Switch, named in the document, deleted at the end
run net -hda "$VHD" -guest-os linux -tpm none -net user,redirect=10.1.2.3:80-8080,mac=52:54:00:12:34:56
run net2 -hda "$VHD" -guest-os linux -tpm none -net user -hcs-mac 00:15:5d:aa:bb:cc
run contained -hda "$VHD" -guest-os linux -tpm none -net user,restrict=isolated
# the guest tools disc and a CD: read-only ISOs on SCSI, the VM's read access given and taken back; a missing one left out
printf 'CD001' >$B/vm/tools.iso
run tools -hda "$VHD" -guest-os linux -tpm none -guest-tools "$(winepath -w $B/vm/tools.iso)" -cdrom "$(winepath -w $B/vm)\\nothere.iso"
VSLOP_STUB_HCN=stale run stale -hda "$VHD" -guest-os linux -tpm none -net user
# no Default Switch (the Virtual Machine Platform without the full Hyper-V feature; WSL's network only):
# vslop's own network, made (its first subnet clashes with WSL's: made again), used, removed at the end
export VSLOP_STUB_HCN_STATE="$(winepath -w $B/hcnstate.txt)"
rm -f $B/hcnstate.txt
VSLOP_STUB_HCN=noswitch run noswitch -hda "$VHD" -guest-os linux -tpm none -net user
[ ! -s $B/hcnstate.txt ] || { cat $B/hcnstate.txt; echo "FAIL: vslop's network or its endpoint left behind"; exit 1; }
# a crashed run's network: joined, then removed
printf 'own 172.29.16.0/20 11\n' >$B/hcnstate.txt
VSLOP_STUB_HCN=noswitch run ownleft -hda "$VHD" -guest-os linux -tpm none -net user
[ ! -s $B/hcnstate.txt ] || { cat $B/hcnstate.txt; echo "FAIL: a leftover network not removed"; exit 1; }
# the network's flags as HNS reads them back (0 on the owner's PC for a network made with 11, DHCP working):
# joined whatever they say, never remade for them; with another VM on it too (its endpoint kept)
printf 'own 172.29.16.0/20 0\n' >$B/hcnstate.txt
VSLOP_STUB_HCN=noswitch run owndhcp -hda "$VHD" -guest-os linux -tpm none -net user
[ ! -s $B/hcnstate.txt ] || { cat $B/hcnstate.txt; echo "FAIL: the joined network not removed by its last user"; exit 1; }
printf 'own 172.29.16.0/20 0\nep 11111111-2222-3333-4444-555555555555\n' >$B/hcnstate.txt
VSLOP_STUB_HCN=noswitch run owndhcpbusy -hda "$VHD" -guest-os linux -tpm none -net user
grep -q "^own 172.29.16.0/20 0" $B/hcnstate.txt && grep -q "^ep 1111" $B/hcnstate.txt ||
    { cat $B/hcnstate.txt; echo "FAIL: a network in use touched"; exit 1; }
# an endpoint answer of another shape: its key names in the log (no values), for the next look
: >$B/hcnstate.txt
VSLOP_STUB_HCN=noswitch-epshape run epshape -hda "$VHD" -guest-os linux -tpm none -net user
grep -q "the endpoint's address was not found in HNS's answer; its keys: {ID Name Health{Data} ?}" $B/epshape.out &&
    ! grep -q "S-1-5-21\|VirtualSlop-user" $B/epshape.out ||
    { cat $B/epshape.out; echo "FAIL: the endpoint's shape"; exit 1; }
: >$B/hcnstate.txt
rm -f $B/hcnstate.txt
# two VMs at once: the one that ends first leaves the network to the other, which removes it
rm -f $B/hcnstate.txt $B/twoa.log
VSLOP_STUB_HCN=noswitch VSLOP_STUB_HCS_RUN_MS=9000 VSLOP_STUB_HCS_LOG="$(winepath -w $B/twoa.log)" timeout 120 wine $B/win/vslop.exe -engine hcs \
    -display none -hda "$VHD" -guest-os linux -tpm none -net user >$B/twoa.out 2>&1 &
TWOA=$!
for i in $(seq 100); do grep -q "^ep " $B/hcnstate.txt 2>/dev/null && break; sleep 0.2; done
printf 'x' >$B/vm/disk2.vhd; cp $B/vm/disk.vhd $B/vm/disk2.vhd
VSLOP_STUB_HCN=noswitch run twob -hda "$(winepath -w $B/vm/disk2.vhd)" -guest-os linux -tpm none -net user
wait $TWOA || { cat $B/twoa.out; echo "FAIL: the first of two VMs"; exit 1; }
grep -q "stays: 1 other VM is on it" $B/twob.out && grep -q "joined vslop's own network" $B/twob.out &&
    grep -q "vslop's network \"VirtualSlop\" is removed" $B/twoa.out && [ ! -s $B/hcnstate.txt ] &&
    ! grep -q "hcn-delete-network" $B/twob.log ||
    { cat $B/twoa.out $B/twob.out $B/hcnstate.txt; echo "FAIL: two VMs on vslop's network"; exit 1; }
rm -f $B/vm/disk2.vhd $B/vm/disk2.vmgs
# it cannot be made, or Windows gives it a subnet in use every time: said, no network; the older form taken
rm -f $B/hcnstate.txt
VSLOP_STUB_HCN=noswitch-createfail run nsfail -hda "$VHD" -guest-os linux -tpm none -net user
VSLOP_STUB_HCN=noswitch-clash run nsclash -hda "$VHD" -guest-os linux -tpm none -net user
[ ! -s $B/hcnstate.txt ] || { cat $B/hcnstate.txt; echo "FAIL: a clashing network left behind"; exit 1; }
VSLOP_STUB_HCN=noswitch-v1 run nsv1 -hda "$VHD" -guest-os linux -tpm none -net user
VSLOP_STUB_HCN=noswitch run nscontained -hda "$VHD" -guest-os linux -tpm none -net user,restrict=internet
unset VSLOP_STUB_HCN_STATE
VSLOP_STUB_HCN=denied run denied -hda "$VHD" -guest-os linux -tpm none -net user
unset VSLOP_STUB_HCN
rm -f $B/fail.log
if VSLOP_STUB_HCS_FAIL=create VSLOP_STUB_HCS_LOG="$(winepath -w $B/fail.log)" timeout 120 wine $B/win/vslop.exe -engine hcs -display none \
     -hda "$VHD" -guest-os linux -tpm none -net user >$B/fail.out 2>&1; then
    cat $B/fail.out; echo "FAIL: a refused create did not end with an error"; exit 1
fi

python3 - "$B" <<'EOF' || { echo "FAIL: the calls vslop.exe made"; exit 1; }
import json, sys
B = sys.argv[1]
def calls(name):
    out = []
    for line in open(f"{B}/{name}.log", encoding="utf-8"):
        k, _, v = line.rstrip("\n").partition(" ")
        out.append((k, v))
    return out
def doc(c):
    return json.loads(next(v for k, v in c if k == "create"))
def order(c, *keys):
    seen = [k for k, _ in c]
    idx = [seen.index(k) for k in keys]
    assert idx == sorted(idx), (keys, seen)

w = calls("win")
grants = [v for k, v in w if k == "grant"]
assert any(g.lower().endswith("disk.vhd") for g in grants) and any(g.lower().endswith("disk.vmgs") for g in grants), grants
assert [v for k, v in w if k == "guest-state"][0].lower().endswith("disk.vmgs")
vm = doc(w)["VirtualMachine"]
assert vm["Chipset"]["Uefi"]["SecureBootTemplateId"] == "1734c6e8-3154-4dda-ba5f-a874cc483422", vm["Chipset"]
assert vm["GuestState"]["GuestStateFilePath"].lower().endswith("disk.vmgs")
assert any(k == "modify" and "ComputeTopology/Gpu" in v for k, v in w), "no GPU partition asked for"
order(w, "grant", "create", "start", "modify", "exit", "close", "revoke")
revokes = [v for k, v in w if k == "revoke"]
assert sorted(map(str.lower, revokes)) == sorted(map(str.lower, grants)), (grants, revokes)

l = calls("linux")
vm = doc(l)["VirtualMachine"]
assert vm["Chipset"]["Uefi"]["SecureBootTemplateId"] == "272e7447-90a4-4563-a4b9-8e4ab00526ce"
assert "SecuritySettings" not in vm and "RuntimeStateFilePath" not in vm["GuestState"]
assert not any(k == "modify" for k, _ in l)

def net_ok(name, mac):
    c = calls(name)
    vm = doc(c)["VirtualMachine"]
    nic = vm["Devices"]["NetworkAdapters"]["nic0"]
    ep = next(v for k, v in c if k == "hcn-endpoint-id")
    s = json.loads(next(v for k, v in c if k == "hcn-create-endpoint"))
    assert s["HostComputeNetwork"] == "c08cb7b8-9b3c-408e-8e30-5e16a3aeb444" and s["Name"].startswith("VirtualSlop-"), s
    assert nic["EndpointId"] == ep and nic["MacAddress"] == s["MacAddress"], (nic, s)
    if mac: assert nic["MacAddress"] == mac, nic
    else: assert nic["MacAddress"].startswith("00-15-5D-"), nic
    order(c, "hcn-enum-endpoints", "hcn-enum-networks", "hcn-create-endpoint", "create", "exit")
    assert ("hcn-delete-endpoint", ep) in c and c.index(("hcn-delete-endpoint", ep)) > [k for k, _ in c].index("exit"), \
        "the endpoint was not deleted after the VM was off"
    return s
s1 = net_ok("net", "52-54-00-12-34-56")
net_ok("net2", "00-15-5D-AA-BB-CC")
s3 = net_ok("stale", None)
assert s3["Name"] == s1["Name"], "one name per VM"
st = calls("stale")
assert st.index(("hcn-delete-endpoint", "99999999-8888-7777-6666-555555555555")) < [k for k, _ in st].index("hcn-create-endpoint")
assert not any(k == "hcn-create-endpoint" for k, _ in calls("contained")), "a restricted card got the Default Switch"
for name in ("noswitch", "ownleft", "twob", "nsv1"):   # on vslop's own network
    c = calls(name)
    ep = json.loads(next(v for k, v in c if k == "hcn-create-endpoint"))
    assert ep["HostComputeNetwork"] == "5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90", (name, ep)
    assert "NetworkAdapters" in doc(c)["VirtualMachine"]["Devices"], name
    assert not any(k == "hcn-delete-network" and v != "5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90" for k, v in c), "another network deleted"
made = [json.loads(v) for k, v in calls("noswitch") if k == "hcn-create-network"]
assert len(made) == 2 and made[0]["Type"] == "ICS" and made[0]["Name"] == "VirtualSlop" and made[0]["Flags"] == 11 and \
    made[0]["SchemaVersion"] == {"Major": 2, "Minor": 0}, made
assert not any(k == "hcn-create-network" for k, _ in calls("ownleft")), "a leftover network made again"
od = calls("owndhcp")
assert not any(k == "hcn-create-network" for k, _ in od) and any(k == "hcn-create-endpoint" for k, _ in od) and \
    od[-1] == ("hcn-delete-network", "5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90"), "a network read back with flags 0 not joined"
ob = calls("owndhcpbusy")
assert not any(k in ("hcn-delete-network", "hcn-create-network") for k, _ in ob) and any(k == "hcn-create-endpoint" for k, _ in ob), ob
v1 = [json.loads(v) for k, v in calls("nsv1") if k == "hcn-create-network"]
assert len(v1) == 4 and "SchemaVersion" in v1[0] and "SchemaVersion" not in v1[1] and v1[1]["IsolateSwitch"] is True and \
    all(x["Flags"] == 11 for x in v1), v1
for name in ("noswitch", "ownleft", "nsv1"):
    assert calls(name)[-1][0] != "hcn-create-endpoint" and ("hcn-delete-network", "5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90") in calls(name), name
assert not any(k.startswith("hcn-create") for k, _ in calls("nscontained")), "a restricted card made vslop's network"
for name in ("nsfail", "nsclash", "denied", "contained", "nscontained"):
    c = calls(name)
    assert "NetworkAdapters" not in doc(c)["VirtualMachine"]["Devices"] and not any(k == "hcn-create-endpoint" for k, _ in c), name
assert not any(k.startswith("hcn-") for k, _ in calls("win")), "no card in vm.cfg: no network"
f = calls("fail")
ep = next(v for k, v in f if k == "hcn-endpoint-id")
assert ("hcn-delete-endpoint", ep) in f, "the error path left the endpoint"

t = doc(calls("tools"))["VirtualMachine"]["Devices"]["Scsi"]["Primary"]["Attachments"]
assert t["1"]["Type"] == "Iso" and t["1"]["ReadOnly"] is True and t["1"]["Path"].lower().endswith("tools.iso"), t
assert "2" not in t and t["0"]["Type"] == "VirtualDisk", t
assert not any(k == "grant" and v.lower().endswith(".iso") for k, v in calls("tools")), "the ISO went through HcsGrantVmAccess"
g = calls("gs")
vm = doc(g)["VirtualMachine"]
assert vm["GuestState"]["GuestStateFilePath"].lower().endswith("other.vmgs"), vm["GuestState"]
assert any(k == "grant" and v.lower().endswith("other.vmgs") for k, v in g)
EOF
grep -q "no Default Switch on this computer: made vslop's own network \"VirtualSlop\" (Windows' ICS NAT, 172.29.16.0/20" $B/noswitch.out &&
    grep -q "had the subnet 172.20.0.0/20, which the network \"WSL (Hyper-V firewall)\" uses: made again" $B/noswitch.out &&
    grep -q "vslop's network \"VirtualSlop\" is removed" $B/noswitch.out && ! grep -q "(message box)" $B/noswitch.out &&
    grep -q "the network (type ICS, flags 11) gave the VM's endpoint address 172.29.16.5/20, gateway 172.29.16.1, DNS 172.29.16.1" $B/noswitch.out &&
    ! grep -q "S-1-5-21\|VirtualSlop-user" $B/noswitch.out $B/net.out &&
    ! grep -q "no DHCP server\|older vslop" $B/owndhcp.out $B/owndhcpbusy.out && ! grep -q "(message box)" $B/owndhcp.out $B/owndhcpbusy.out &&
    grep -q "network: vslop's own network \"VirtualSlop\" (Hyper-V's NAT with its DHCP server; this PC has no Default Switch)" $B/owndhcpbusy.out &&
    grep -q "network: Hyper-V's Default Switch (NAT), MAC" $B/net.out &&
    grep -q "Default Switch\" network is not on this computer" $B/nsfail.out && grep -q "stand-in: refused" $B/nsfail.out &&
    grep -q "(message box) The VM starts without a network: Hyper-V's \"Default Switch\" network is not on this computer (it comes only with the full Hyper-V feature" $B/nsfail.out &&
    grep -q "Virtual Machine Platform" $B/nsfail.out &&
    grep -q "got the subnet 127.0.0.0/24, which the host's adapter .* uses too" $B/nsclash.out && grep -q "(message box)" $B/nsclash.out &&
    grep -q "no network adapter: this VM's network card it is restricted" $B/nscontained.out &&
    grep -q "access denied" $B/denied.out && grep -q "port forwards" $B/net.out &&
    grep -q "no network adapter: this VM's network card it is restricted" $B/contained.out &&
    grep -q "no network card in this VM's settings: no network adapter" $B/win.out &&
    grep -q "(message box) The VM starts without a network: its network card it is restricted" $B/contained.out &&
    ! grep -q "(message box)" $B/win.out $B/net.out ||
    { cat $B/noswitch.out $B/owndhcp.out $B/owndhcpbusy.out $B/nsfail.out $B/nsclash.out $B/denied.out $B/net.out $B/contained.out $B/win.out; echo "FAIL: the network's messages"; exit 1; }
# -attach-owner counts for this engine too (the pipes' access list, private files): one that is no SID is refused at
# the start, before any file is made with it (rc2 review)
if timeout 60 wine $B/win/vslop.exe -engine hcs -display none -hda "$VHD" -guest-os linux -tpm none \
    -attach-owner nobody >$B/owner.out 2>&1 || ! grep -q -- "-attach-owner: not a SID" $B/owner.out; then
    cat $B/owner.out; echo "FAIL: -attach-owner with the Hyper-V engine"; exit 1
fi
run owner -hda "$VHD" -guest-os linux -tpm none -attach-owner S-1-5-21-11-22-33-1001
! grep -q "left out:.*-attach-owner" $B/owner.out || { cat $B/owner.out; echo "FAIL: -attach-owner said to be left out"; exit 1; }
# the control port's pause and resume (as the manager's Pause button): Hyper-V's calls, idempotent, stat says so;
# shutdown while paused resumes first
CP=$((20000 + RANDOM % 20000))
rm -f $B/ctlp.log
VSLOP_STUB_HCS_RUN_MS=60000 VSLOP_STUB_HCS_LOG="$(winepath -w $B/ctlp.log)" timeout 120 wine $B/win/vslop.exe -engine hcs -display none \
    -hda "$VHD" -guest-os linux -tpm none -control 127.0.0.1:$CP,token=SECRETSECRET >$B/ctlp.out 2>&1 &
CPID=$!
python3 - "$CP" >$B/ctlp.talk 2>&1 <<'PYEOF' || { cat $B/ctlp.talk $B/ctlp.out; kill $CPID 2>/dev/null; echo "FAIL: the guest tools disc and -cdrom as read-only ISOs (a tools disc of another build said), pause and resume through the control port"; exit 1; }
import socket, sys, time
port = int(sys.argv[1])
for _ in range(150):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=5); break
    except OSError: time.sleep(0.2)
else: raise SystemExit("no control port")
f = s.makefile("rwb")
def ask(line):
    f.write((line + "\n").encode()); f.flush()
    out = f.readline().decode().rstrip("\r\n")
    if out.startswith("DATA "):
        out += "\n" + f.read(int(out.split()[1])).decode()
    print(line, "->", repr(out))
    return out
ask("SECRETSECRET")
r = ask("stat"); assert "paused 0" in r, r
r = ask("window"); assert r.startswith("ERR window: this VM was started without a window (-display none)"), r
r = ask("pause"); assert r.startswith("OK paused"), r
r = ask("pause"); assert r.startswith("OK paused"), r
r = ask("stat"); assert "paused 1" in r and "state: paused" in r, r
r = ask("resume"); assert r.startswith("OK resumed"), r
r = ask("resume"); assert r.startswith("OK was not paused"), r
r = ask("pause"); assert r.startswith("OK paused"), r
r = ask("shutdown"); assert r.startswith("OK"), r
PYEOF
wait $CPID || { cat $B/ctlp.out; echo "FAIL: the paused VM did not shut down"; exit 1; }
[ "$(grep -c '^pause' $B/ctlp.log)" = 2 ] && [ "$(grep -c '^resume' $B/ctlp.log)" = 2 ] && grep -q "resumed, so the guest can shut down" $B/ctlp.out ||
    { cat $B/ctlp.talk; cat $B/ctlp.log | cut -c1-80; cat $B/ctlp.out; echo "FAIL: pause/resume: the calls to Hyper-V"; exit 1; }
# vm.cfg's engine changed by hand: the native TPM state newer than HCS's: one note; none without it
printf 'x' >$B/vm/disk.vhd.tpm
run engnote -hda "$VHD" -guest-os linux -tpm none
rm -f $B/vm/disk.vhd.tpm
run engnone -hda "$VHD" -guest-os linux -tpm none
[ "$(grep -c "last ran on the native engine" $B/engnote.out)" = 1 ] && ! grep -q "last ran on" $B/engnone.out ||
    { cat $B/engnote.out; echo "FAIL: the engine switch note"; exit 1; }
# poweroff when Hyper-V refuses to switch the VM off: tried again, said in stat and the log, never a silent OK;
# refused for good (terminate-never): stat says so, the VM still runs. Then a network delete that hangs: bounded, the
# run goes on to the end
for tf in terminate terminate-never; do
    CP=$((20000 + RANDOM % 20000))
    VSLOP_STUB_HCS_FAIL=$tf VSLOP_STUB_HCS_RUN_MS=25000 VSLOP_STUB_HCS_LOG="$(winepath -w $B/ctlt.log)" timeout 120 wine $B/win/vslop.exe \
        -engine hcs -display none -hda "$VHD" -guest-os linux -tpm none -control 127.0.0.1:$CP,token=SECRETSECRET >$B/ctlt-$tf.out 2>&1 &
    CPID=$!
    python3 - "$CP" "$tf" >$B/ctlt.talk 2>&1 <<'PYEOF' || { cat $B/ctlt.talk $B/ctlt-$tf.out; kill $CPID 2>/dev/null; echo "FAIL: a refused poweroff ($tf)"; exit 1; }
import socket, sys, time
port, tf = int(sys.argv[1]), sys.argv[2]
for _ in range(150):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=5); break
    except OSError: time.sleep(0.2)
else: raise SystemExit("no control port")
f = s.makefile("rwb")
def ask(line):
    f.write((line + "\n").encode()); f.flush()
    out = f.readline().decode().rstrip("\r\n")
    if out.startswith("DATA "):
        out += "\n" + f.read(int(out.split()[1])).decode()
    print(line, "->", repr(out))
    return out
ask("SECRETSECRET")
r = ask("poweroff"); assert r.startswith("OK"), r
time.sleep(1.5)
r = ask("stat")
if tf == "terminate":
    assert "switching off failed: trying again" in r or "state: off" in r, r
else:
    time.sleep(11)
    r = ask("stat"); assert "state: running" in r and "switching off failed" in r and "trying again" not in r, r
PYEOF
    wait $CPID || { cat $B/ctlt-$tf.out; echo "FAIL: $tf run"; exit 1; }
done
grep -q "switching the VM off failed (0x80070005): trying again (2 of 5)" $B/ctlt-terminate.out &&
    ! grep -q "failed 5 times" $B/ctlt-terminate.out &&
    grep -q "switching the VM off failed 5 times (0x80070005): the VM still runs" $B/ctlt-terminate-never.out ||
    { cat $B/ctlt-terminate.out $B/ctlt-terminate-never.out; echo "FAIL: a refused poweroff: the log"; exit 1; }
printf 'own 172.29.16.0/20 11\n' >$B/hcnstate.txt   # joined (no clash to delete at the start): only the last delete hangs
export VSLOP_STUB_HCN_STATE="$(winepath -w $B/hcnstate.txt)"
VSLOP_HCS_TEST_NET_MS=3000 VSLOP_STUB_HCN=noswitch-hang run nshang -hda "$VHD" -guest-os linux -tpm none -net user
unset VSLOP_STUB_HCN_STATE
rm -f $B/hcnstate.txt
grep -q "cleaning up: the network endpoint" $B/nshang.out &&
    grep -q "the Host Network Service did not answer in 3 s: going on" $B/nshang.out &&
    grep -q "cleaning up: the guest state" $B/nshang.out && grep -q "the VM is off" $B/nshang.out ||
    { cat $B/nshang.out; echo "FAIL: a hanging network delete"; exit 1; }
# -console-log FILE (vslop-manager's elevated start): every message in FILE after the manager's note, vslop's own
# first line at once, an early error too; FILE not writable: %LOCALAPPDATA%\VirtualSlop\FOLDER-console.log, and said
printf 'vslop-manager: note\r\n' >$B/vm/console.log
VSLOP_STUB_HCS_LOG="$(winepath -w $B/clog.log)" timeout 120 wine $B/win/vslop.exe -console-log "$(winepath -w $B/vm/console.log)" \
    -engine hcs -display none -hda "$VHD" -guest-os linux -tpm none >$B/clog.out 2>&1 || { cat $B/clog.out $B/vm/console.log; echo "FAIL: -console-log run"; exit 1; }
head -1 $B/vm/console.log | grep -q "^vslop-manager: note" && sed -n 2p $B/vm/console.log | grep -q "^vslop: vslop.exe .* writes its messages here" &&
    grep -q "the VM is off" $B/vm/console.log && ! grep -q "vslop:" $B/clog.out ||
    { echo "-- out:"; cat $B/clog.out; echo "-- console.log:"; cat $B/vm/console.log; echo "FAIL: -console-log: the messages are not in the file"; exit 1; }
grep -q "^vslop: the messages reach this file through stderr" $B/vm/console.log ||
    { cat $B/vm/console.log; echo "FAIL: -console-log: no proof line"; exit 1; }
# the start states seen on users' PCs: fd 2 closed, no handle behind stdout and stderr, a shell that gives none
# (bound again, then through stderr); stderr that does not reach the file: the messages written directly
for st in close2 nostderr shell nogrow; do
    printf 'vslop-manager: note\r\n' >$B/vm/console.log
    if [ $st = shell ]; then
        VSLOP_STUB_HCS_LOG="$(winepath -w $B/clog-$st.log)" timeout 120 wine $B/win/vslop.exe -console-log "$(winepath -w $B/vm/console.log)" \
            -engine hcs -display none -hda "$VHD" -guest-os linux -tpm none >&- 2>&- </dev/null || { cat $B/vm/console.log; echo "FAIL: -console-log $st"; exit 1; }
    else
        VSLOP_TEST_CONSOLE_LOG=$st VSLOP_STUB_HCS_LOG="$(winepath -w $B/clog-$st.log)" timeout 120 wine $B/win/vslop.exe \
            -console-log "$(winepath -w $B/vm/console.log)" -engine hcs -display none -hda "$VHD" -guest-os linux -tpm none >$B/clog-$st.out 2>&1 ||
            { cat $B/clog-$st.out $B/vm/console.log; echo "FAIL: -console-log $st"; exit 1; }
    fi
    if [ $st = nogrow ]; then
        grep -q "^vslop: stderr does not reach this file (error [0-9]*; stdout fd .*written here directly from now on" $B/vm/console.log
    else grep -q "^vslop: the messages reach this file through stderr" $B/vm/console.log; fi &&
        grep -q "^vslop: -engine hcs: the VM is off" $B/vm/console.log ||
        { cat $B/vm/console.log; echo "FAIL: -console-log with $st: the messages are not in the file"; exit 1; }
done
printf 'vslop-manager: note\r\n' >$B/vm/console.log
if timeout 120 wine $B/win/vslop.exe -console-log "$(winepath -w $B/vm/console.log)" -engine hcs -display none \
     -hda "$VHD" -tpm on >$B/clog2.out 2>&1; then cat $B/clog2.out; echo "FAIL: -tpm on without a vTPM started"; exit 1; fi
grep -q "^vslop: .*tpm" $B/vm/console.log && ! grep -q "vslop:" $B/clog2.out ||
    { cat $B/clog2.out $B/vm/console.log; echo "FAIL: -console-log: an early error is not in the file"; exit 1; }
LA="$(wine cmd /c echo %LOCALAPPDATA% 2>/dev/null | tr -d '\r')"
FB="$(winepath -u "$LA\\VirtualSlop\\gone-console.log" 2>/dev/null)"
rm -f "$FB"
VSLOP_STUB_HCS_LOG="$(winepath -w $B/clog3.log)" timeout 120 wine $B/win/vslop.exe -console-log "$(winepath -w $B/vm)\\gone\\console.log" \
    -engine hcs -display none -hda "$VHD" -guest-os linux -tpm none >$B/clog3.out 2>&1 || { cat $B/clog3.out; echo "FAIL: -console-log fallback run"; exit 1; }
[ -n "$FB" ] && grep -q "(message box) vslop cannot write its messages to .*gone.console.log (error [0-9]*).*They are in .*VirtualSlop.gone-console.log instead" "$FB" &&
    grep -q "cannot open or write it" "$FB" && grep -q "the VM is off" "$FB" ||
    { cat $B/clog3.out; [ -n "$FB" ] && cat "$FB"; echo "FAIL: -console-log: an unwritable file is not said, or the fallback is empty"; exit 1; }
rm -f "$FB"
grep -q "the guest tools disc: .*tools.iso, read-only (SCSI LUN 1)" $B/tools.out && grep -q "the CD (-cdrom) .*nothere.iso is not there: the VM starts without it" $B/tools.out &&
    ! grep -q "cannot take back" $B/tools.out || { cat $B/tools.out; echo "FAIL: the guest tools disc under HCS"; exit 1; }
# a guest tools disc of another build than the one next to vslop.exe: said; the same one: not
python3 - $B/vm/oldtools.iso $B/win/vslop-tools.iso <<'PYT'
import sys
img = bytearray(40 * 2048)
img[16 * 2048:16 * 2048 + 7] = b"\x01CD001\x01"
img[16 * 2048 + 40:16 * 2048 + 72] = b"VSLOP_TOOLS".ljust(32)
open(sys.argv[2], "wb").write(img)
img[39 * 2048] = 1
open(sys.argv[1], "wb").write(img)
PYT
run oldtools -hda "$VHD" -guest-os linux -tpm none -guest-tools "$(winepath -w $B/vm/oldtools.iso)"
cp $B/win/vslop-tools.iso $B/vm/sametools.iso
run sametools -hda "$VHD" -guest-os linux -tpm none -cdrom "$(winepath -w $B/vm/sametools.iso)"
rm -f $B/win/vslop-tools.iso $B/vm/sametools.iso $B/vm/oldtools.iso
grep -q "oldtools.iso is a VirtualSlop guest tools disc of another build than this vslop's: an older agent may not connect" $B/oldtools.out &&
    ! grep -q "another build" $B/sametools.out $B/tools.out ||
    { cat $B/oldtools.out $B/sametools.out; echo "FAIL: a guest tools disc of another build"; exit 1; }
grep -q "no vTPM" $B/win.out || { echo "FAIL: a Windows guest's default vTPM on a host without one is not left out with a note"; exit 1; }
if VSLOP_STUB_HCS_LOG="$(winepath -w $B/tpm.log)" timeout 120 wine $B/win/vslop.exe -engine hcs -display none -hda "$VHD" -tpm on >$B/tpm.out 2>&1 ||
   ! grep -q "tpm" $B/tpm.out; then
    cat $B/tpm.out; echo "FAIL: -tpm on on a host without a vTPM must refuse"; exit 1
fi
# one VM for both engines: vm.cfg's native-engine settings (3D, a shared folder) ignored with a note
printf 'name = both\nengine = hcs\nhda = %s\ngpu3d = on\naudio = host\nshare = s=%s\n' "$(winepath -w $B/vm/disk.vhd | sed 's/\\/\//g')" \
    "$(winepath -w $B/vm | sed 's/\\/\//g')" >$B/vm/vm.cfg
run cfg -config "$(winepath -w $B/vm/vm.cfg)" -tpm none
grep -q "ignored with the HCS engine.*-gpu3d.*-share" $B/cfg.out || { cat $B/cfg.out; echo "FAIL: vm.cfg's native settings not ignored with a note"; exit 1; }
# a VHD VM with a snapshot (a differencing VHD over its base): the top granted by Hyper-V's call, the base only
# read access for this VM's SID (not HcsGrantVmAccess's full control); both taken back
if command -v qemu-img >/dev/null && [ -x build/vslop ]; then
    rm -rf $B/snapvm; mkdir -p $B/snapvm
    qemu-img create -q -f vpc -o subformat=dynamic,force_size=on $B/snapvm/disk.vhd 8M
    printf 'format = 2\nname = snapvm\nhda = disk.vhd\n' >$B/snapvm/vm.cfg
    build/vslop -snapshot $B/snapvm take S1 >/dev/null 2>&1 || { echo "FAIL: a snapshot of the VHD VM"; exit 1; }
    run chain -config "$(winepath -w $B/snapvm/vm.cfg)" -guest-os linux -tpm none
    grep -q "the disk is a differencing image: the VM may read its 1 parent image, not change them" $B/chain.out &&
        grep -q '^grant .*Snapshots.{.*}\.vhd' $B/chain.log && ! grep -q '^grant .*snapvm.disk\.vhd' $B/chain.log &&
        grep -q '^revoke .*Snapshots.{.*}\.vhd' $B/chain.log ||
        { cat $B/chain.out; grep -a "grant\|revoke" $B/chain.log; echo "FAIL: a differencing VHD's parent"; exit 1; }
    rm -rf $B/snapvm
else echo "note: no qemu-img or build/vslop: the differencing VHD case skipped"; fi
if timeout 120 wine $B/win/vslop.exe -engine hcs -display none -hda "$VHD" -usbdev 1-2 >$B/hand.out 2>&1 ||
   ! grep -q "\-usbdev cannot be used" $B/hand.out; then cat $B/hand.out; echo "FAIL: -usbdev by hand not refused"; exit 1; fi
# an elevated vslop drops its privileges before the guest-facing services start; when that fails, or Windows does not
# say whether it is elevated, the VM is stopped (security review R2)
VSLOP_HCS_TEST_DROP=1 run drop -hda "$VHD" -guest-os linux -tpm none
grep -q "privileges removed for good" $B/drop.out && grep -q "the VM is off" $B/drop.out || { cat $B/drop.out; echo "FAIL: no privilege drop"; exit 1; }
for how in fail:5 query:1; do
    rm -f $B/dropfail.log
    VSLOP_HCS_TEST_DROP=${how%:*} VSLOP_STUB_HCS_LOG="$(winepath -w $B/dropfail.log)" timeout 120 wine $B/win/vslop.exe -engine hcs \
        -display none -hda "$VHD" -guest-os linux -tpm none >$B/dropfail.out 2>&1 && { cat $B/dropfail.out; echo "FAIL: a failed drop (${how%:*}): no error"; exit 1; }
    grep -q "rights could not be given up.*(error ${how#*:}): the VM was stopped" $B/dropfail.out &&
        grep -q "^terminate" $B/dropfail.log && ! grep -q "the VM is off" $B/dropfail.out ||
        { cat $B/dropfail.out $B/dropfail.log; echo "FAIL: a failed drop (${how%:*}) did not stop the VM"; exit 1; }
done
unset VSLOP_HCS_TEST_DROP   # (dash keeps a function call's assignments)
grep -q "without libtpms" $B/tpm.out && { cat $B/tpm.out; echo "FAIL: -engine hcs -tpm asked for libtpms"; exit 1; }
# a %LOCALAPPDATA% too long for the private folder's path is refused, and no folder is made (security review R4)
LONG='C:\\'$(head -c 1085 /dev/zero | tr '\0' 'x')
VSLOP_HCS_TEST_SEAL=1 timeout 120 wine cmd /c "set LOCALAPPDATA=$LONG&& $(winepath -w $B/win/vslop.exe) -engine hcs -display none -hda $VHD -guest-os windows" >$B/long.out 2>&1 || true
grep -q "LOCALAPPDATA% is too long a path" $B/long.out || { cat $B/long.out; echo "FAIL: a too long LOCALAPPDATA"; exit 1; }
# the vTPM's state on a volume without access lists (VSLOP_HCS_TEST_SEAL=1 acts as FAT): the plain disk.vmgs
# moves into %LOCALAPPDATA%'s private folder, is sealed into disk.vmgs.vsenc after the run (DPAPI: Wine has no
# TPM key provider) and deleted; the next start unseals it, runs from the private copy, seals it again
[ -f $B/vm/disk.vmgs ] || { echo "FAIL: no disk.vmgs before the seal test"; exit 1; }
head -c 65536 /dev/urandom >$B/vm/disk.vmgs   # the stand-in made it empty
find "$WINEPREFIX/drive_c/users" -type d -path '*VirtualSlop/state' -prune -exec rm -rf {} + 2>/dev/null
rm -f $B/vm/disk.vmgs.vsenc
export VSLOP_HCS_TEST_SEAL=1
run seal1 -hda "$VHD" -m 2048
[ -s $B/vm/disk.vmgs.vsenc ] && [ ! -e $B/vm/disk.vmgs ] && grep -q "kept sealed" $B/seal1.out && grep -q "is sealed in" $B/seal1.out ||
    { cat $B/seal1.out; echo "FAIL: the guest state was not sealed and its plain file deleted"; exit 1; }
grep -q 'grant .*VirtualSlop.state.[0-9a-f]\{16\}.disk.vmgs' $B/seal1.log ||
    { cat $B/seal1.log; echo "FAIL: the VM did not get the private copy"; exit 1; }
run seal2 -hda "$VHD" -m 2048
[ -s $B/vm/disk.vmgs.vsenc ] && [ ! -e $B/vm/disk.vmgs ] && ! grep -q "did not end" $B/seal2.out && grep -q "is sealed in" $B/seal2.out ||
    { cat $B/seal2.out; echo "FAIL: the second start (unseal, run, seal)"; exit 1; }
# the window's thread never returning (a teardown hanging in RDP/D3D/OLE on the owner's PC): the watchdog
# cleans up 5 s after the VM ended - sealing included - and ends the process; for the guest shutting itself
# down, the control port's shutdown and poweroff; and a hanging process exit (a DLL's detach) bounded too
hangrun() {   # NAME COMMAND (empty: the guest ends by itself)
    name=$1 cmd=$2 cp=$((20000 + RANDOM % 20000)) ms=60000
    [ -n "$cmd" ] || ms=1500
    rm -f $B/$name.log
    VSLOP_HCS_TEST_VIEW_HANG=1 VSLOP_STUB_HCS_RUN_MS=$ms VSLOP_STUB_HCS_LOG="$(winepath -w $B/$name.log)" timeout 90 \
        wine $B/win/vslop.exe -engine hcs -display none -hda "$VHD" -m 2048 -control 127.0.0.1:$cp,token=SECRETSECRET >$B/$name.out 2>&1 &
    hp=$!
    if [ -n "$cmd" ]; then
        python3 - "$cp" "$cmd" <<'PYH' >>$B/$name.out 2>&1 || { kill $hp 2>/dev/null; cat $B/$name.out; echo "FAIL: $name: the control port"; exit 1; }
import socket, sys, time
for _ in range(150):
    try: s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5); break
    except OSError: time.sleep(0.2)
else: raise SystemExit("no control port")
f = s.makefile("rwb")
for line in ("SECRETSECRET", sys.argv[2]):
    f.write((line + "\n").encode()); f.flush(); r = f.readline().decode()
    print(line.split()[0], "->", r.strip())
PYH
    fi
    wait $hp || { cat $B/$name.out; echo "FAIL: $name: vslop.exe did not end cleanly with the window's thread hanging"; exit 1; }
    grep -q "test: the window's thread hangs" $B/$name.out && grep -q "window has not closed 5 s after the VM ended" $B/$name.out &&
        grep -q "cleaning up: closing the compute system" $B/$name.out && grep -q "is sealed in" $B/$name.out &&
        grep -q "the VM is off" $B/$name.out && grep -q '^revoke' $B/$name.log &&
        [ -s $B/vm/disk.vmgs.vsenc ] && [ ! -e $B/vm/disk.vmgs ] ||
        { cat $B/$name.out; echo "FAIL: $name: the cleanup without the window (sealed, revoked, ended)"; exit 1; }
}
hangrun hangself ""
hangrun hangshut "shutdown 5"
hangrun hangoff poweroff
VSLOP_HCS_TEST_EXIT_HANG=1 run exithang -hda "$VHD" -m 2048
grep -q "test: the process's exit hangs" $B/exithang.out && grep -q "did not end 5 s after the cleanup" $B/exithang.out &&
    grep -q "is sealed in" $B/exithang.out ||
    { cat $B/exithang.out; echo "FAIL: a hanging process exit was not bounded"; exit 1; }
unset VSLOP_HCS_TEST_SEAL
priv=$(find "$WINEPREFIX/drive_c/users" -path '*VirtualSlop/state/*' -name disk.vmgs 2>/dev/null | head -1)
[ -z "$priv" ] || { echo "FAIL: the plain copy $priv was left after sealing"; exit 1; }
rm -f $B/vm/disk.vmgs.vsenc   # (the data's round trip: tests/test_vmgs_seal_win.c in test_vmgs.sh)
grep -q "ServiceTable" $B/win.log || { echo "FAIL: no Hyper-V socket service table"; exit 1; }
echo "PASS: vslop.exe -engine hcs under Wine with a stand-in computecore.dll: Windows guest with a GPU partition, Linux guest, -guest-state (grants, Secure Boot templates, guest state, revokes), the guest state sealed at rest on a volume without access lists (moved in, sealed, unsealed, sealed again), the elevated run's privileges dropped (a failed drop said, the VM runs on), the network on the Default Switch (endpoint made, named, deleted, a stale one removed, no switch or access denied: no network; a restricted card: no adapter, said; no card: said; no Default Switch (WSL's network only): vslop's own ICS network made, a clashing subnet made again, joined by a second VM and after a crash, removed by the last one; cannot be made or clashes: said in a message box too; made with HNS's DHCP server, joined whatever flags HNS reads back; what HNS gave the endpoint logged, addresses only, or its key names when the address is not found; which network the log line names), the guest tools disc and -cdrom as read-only ISOs, pause and resume through the control port (idempotent, stat, shutdown resumes first), an engine changed by hand (one note when the other engine's TPM state is newer), a refused poweroff (tried again, said in stat and the log), a hanging network delete (bounded, the cleanup goes on, each step logged), the window's thread hanging after the VM ended (cleanup, sealing and exit without it: the guest's own shutdown, shutdown, poweroff; a hanging process exit bounded), -console-log (vslop's first line at once, a proof line through stderr; fd 2 closed, no std handles, a shell without them: bound again; stderr not reaching the file: written directly, an early error in the file, an unwritable file: the fallback in %LOCALAPPDATA%, said)"
