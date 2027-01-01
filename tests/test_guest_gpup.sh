#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The guest tools' side of vslop's HCS engine, without a VM:
#   - Linux: tools/guest-tools/linux/gpup/vslop-gpup.sh "boot" in a fake
#     root (VSLOP_ROOT; dkms, modinfo, mokutil are stubs that log): the
#     staged folder's WSL libraries and driver package land in
#     /usr/lib/wsl with ld.wsl.conf; the host's MOK pair is installed 0600
#     with the old pair kept as *.vslop-prev, the delivered private key is
#     gone, and dxgkrnl is signed again only when its signer differs; a
#     staged folder with a link in it or writable by others applies nothing.
#     sh -n / bash -n (and shellcheck when installed) on the gpup scripts.
#   - The disc: tools/make_guest_tools.py's lock file names the Virtual
#     Display Driver, and extract_vdd() takes exactly its four files and
#     refuses a zip with anything else (synthetic zips; no download).
#   - Windows: install.ps1 and hcs-prep.ps1 parse (when pwsh is installed);
#     build/vslop-vdd.exe and build/vslop-screen.exe start under Wine (when
#     installed): the helper prints its usage and refuses an out-of-range
#     mode, the service's capture waits for a host that is not there and
#     exits after -seconds.
# covers: tools/guest-tools/linux/gpup/* tools/guest-tools/linux/install.sh
# covers: tools/guest-tools/windows/install.ps1 tools/guest-tools/windows/hcs-prep.ps1
# covers: tools/guest-tools.lock tools/make_guest_tools.py tools/guest-agent/win/*
# covers: src/core/fastview_proto.h
set -e
cd "$(dirname "$0")/.."
B=$(pwd)/build/guest-gpup-test
rm -rf build/guest-gpup-test
mkdir -p "$B"
fail() { echo "FAIL: guest gpup: $*"; [ -f "$B/out" ] && cat "$B/out"; exit 1; }
G=tools/guest-tools/linux/gpup

# ---- syntax
for s in dash bash; do
    command -v $s >/dev/null || continue
    for f in $G/vslop-gpup.sh $G/fetch-dxgkrnl.sh tools/guest-tools/linux/install.sh; do
        $s -n "$f" || fail "$s -n $f"
    done
done
if command -v shellcheck >/dev/null; then
    shellcheck -s sh $G/vslop-gpup.sh $G/fetch-dxgkrnl.sh || fail "shellcheck"
else
    echo "guest gpup: no shellcheck (skipped)"
fi
grep -q '^ConditionVirtualization=microsoft$' $G/vslop-gpup.service || fail "the unit runs outside Hyper-V"
grep -q '^ExecStart=/bin/sh /usr/local/lib/vslop-gpup/vslop-gpup.sh boot$' $G/vslop-gpup.service || fail "ExecStart"
for f in $G/dxgkrnl/Makefile $G/dxgkrnl/dkms.conf $G/dxgkrnl/dxg_compat.h; do
    grep -q 'SPDX-License-Identifier: GPL-2.0-or-later' "$f" || fail "$f is not GPL-2.0-or-later"
done

# ---- staged apply in a fake root
command -v openssl >/dev/null || { echo "SKIP: guest gpup (no openssl)"; exit 0; }
R=$B/root
S=$R/var/lib/vslop/staged
stubs=$B/bin
mkdir -p "$stubs"
for c in dkms mokutil; do
    printf '#!/bin/sh\necho "%s $*" >> "%s/calls"\n' "$c" "$B" > "$stubs/$c"
    chmod +x "$stubs/$c"
done
# modinfo: dxgkrnl signed by the key in $B/sigkey
printf '#!/bin/sh\necho "modinfo $*" >> "%s/calls"\ncat "%s/sigkey" 2>/dev/null\n' "$B" "$B" > "$stubs/modinfo"
chmod +x "$stubs/modinfo"
PATH=$stubs:$PATH
export PATH

openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj "/CN=test MOK" -outform DER \
    -keyout "$B/MOK.priv" -out "$B/MOK.der" 2>/dev/null || fail "openssl"
serial=$(openssl x509 -inform DER -in "$B/MOK.der" -noout -serial | sed 's/^serial=//; s/^0*//')

stage() {
    rm -rf "$B/root"
    mkdir -p "$S/wsl/lib" "$S/wsl/drivers/nv_dispi.inf_amd64_test" "$S/mok" \
        "$R/usr/lib/wsl/lib" "$R/var/lib/shim-signed/mok"
    chmod 700 "$S"
    echo new > "$S/wsl/lib/libcuda.so.1"
    echo smi > "$S/wsl/lib/nvidia-smi"
    echo drv > "$S/wsl/drivers/nv_dispi.inf_amd64_test/nvwgf2umx.dll"
    echo old > "$R/usr/lib/wsl/lib/stale.so"
    echo oldder > "$R/var/lib/shim-signed/mok/MOK.der"
    echo oldpriv > "$R/var/lib/shim-signed/mok/MOK.priv"
    cp "$B/MOK.der" "$B/MOK.priv" "$S/mok/"
    : > "$B/calls"
}
run() { VSLOP_ROOT=$R sh $G/vslop-gpup.sh boot > "$B/out" 2>&1 || fail "boot exit $?"; }

# 1. everything applied; dxgkrnl signed by another key -> rebuilt
stage
echo "AA:BB" > "$B/sigkey"
run
[ "$(cat "$R/usr/lib/wsl/lib/libcuda.so.1")" = new ] || fail "libcuda not applied"
[ ! -e "$R/usr/lib/wsl/lib/stale.so" ] || fail "wsl/lib not replaced as a whole"
[ -x "$R/usr/lib/wsl/lib/nvidia-smi" ] || fail "nvidia-smi not runnable"
[ -e "$R/usr/lib/wsl/drivers/nv_dispi.inf_amd64_test/nvwgf2umx.dll" ] || fail "driver package not applied"
[ "$(cat "$R/etc/ld.so.conf.d/ld.wsl.conf")" = /usr/lib/wsl/lib ] || fail "ld.wsl.conf"
M=$R/var/lib/shim-signed/mok
cmp -s "$M/MOK.der" "$B/MOK.der" || fail "MOK.der not installed"
cmp -s "$M/MOK.priv" "$B/MOK.priv" || fail "MOK.priv not installed"
[ "$(stat -c %a "$M/MOK.priv")" = 600 ] || fail "MOK.priv mode $(stat -c %a "$M/MOK.priv")"
[ "$(cat "$M/MOK.priv.vslop-prev")" = oldpriv ] && [ "$(cat "$M/MOK.der.vslop-prev")" = oldder ] || fail "old pair not kept"
[ ! -e "$S/mok" ] && [ ! -e "$S/wsl" ] || fail "staged items not deleted"
grep -q '^dkms build -m dxgkrnl -v 6.6.123.2 .* --force$' "$B/calls" || fail "dxgkrnl not signed again"
grep -q '^dkms install -m dxgkrnl' "$B/calls" || fail "dxgkrnl not installed again"

# 2. dxgkrnl already signed with the host's key -> no rebuild; the second
#    delivery of the same pair keeps the first *.vslop-prev
mkdir -p "$S/mok"
cp "$B/MOK.der" "$B/MOK.priv" "$S/mok/"
echo "$serial" | sed 's/../&:/g; s/:$//' > "$B/sigkey"
: > "$B/calls"
run
grep -q 'installed already' "$B/out" || fail "same key not recognised"
grep -q '^dkms' "$B/calls" && fail "dxgkrnl rebuilt though signed with the key"
[ "$(cat "$M/MOK.priv.vslop-prev")" = oldpriv ] || fail "the first old pair was overwritten"
[ ! -e "$S/mok/MOK.priv" ] || fail "delivered private key left"

# 3. a link in the staged folder: nothing applied
stage
ln -s /etc/shadow "$S/wsl/lib/libevil.so"
run
grep -q 'links or special files' "$B/out" || fail "link not refused"
[ -e "$R/usr/lib/wsl/lib/stale.so" ] && [ ! -e "$R/usr/lib/wsl/lib/libcuda.so.1" ] || fail "applied despite a link"
[ "$(cat "$M/MOK.priv")" = oldpriv ] || fail "MOK applied despite a link"

# 4. the folder writable by others: nothing applied
stage
chmod 777 "$S"
run
grep -q 'may be written by others' "$B/out" || fail "group/other-writable folder not refused"
[ ! -e "$R/usr/lib/wsl/lib/libcuda.so.1" ] || fail "applied from a writable folder"

# 5. no staged folder: nothing to do, success
rm -rf "$B/root"
mkdir -p "$R"
run

# 6. the host's signing service (stand-in vslop-sign-file: --cert writes the
#    certificate): the certificate fetched, DKMS set to sign through the
#    host, dxgkrnl signed again; the staged pair not installed (its private
#    key shredded)
stage
SF=$R/usr/local/lib/vslop-gpup/vslop-sign-file
mkdir -p "${SF%/*}"
printf '#!/bin/sh
echo "sign-file $*" >> "%s/calls"
[ "$1" = --cert ] && cp "%s/MOK.der" "$2"
' "$B" "$B" > "$SF"
chmod 755 "$SF"
echo "AA:BB" > "$B/sigkey"
run
V=$R/var/lib/vslop/mok
cmp -s "$V/vslop-mok.der" "$B/MOK.der" || fail "the host's certificate not fetched"
[ "$(stat -c %a "$V/vslop-mok.der")" = 644 ] || fail "the certificate's mode"
C=$R/etc/dkms/framework.conf.d/vslop.conf
grep -qx 'sign_file="/usr/local/lib/vslop-gpup/vslop-sign-file"' "$C" &&
    grep -qx 'mok_certificate="/var/lib/vslop/mok/vslop-mok.der"' "$C" &&
    grep -qx 'mok_signing_key="/var/lib/vslop/mok/key-is-on-the-host"' "$C" || fail "the DKMS signing config"
[ -s "$V/key-is-on-the-host" ] || fail "the placeholder key file"
grep -q '^dkms build -m dxgkrnl .* --force$' "$B/calls" || fail "dxgkrnl not signed again through the host"
[ "$(cat "$M/MOK.priv")" = oldpriv ] || fail "the staged pair installed though the host signs"
[ ! -e "$S/mok" ] || fail "the staged private key left"
# again, the same certificate, dxgkrnl signed with it: nothing rebuilt
echo "$serial" | sed 's/../&:/g; s/:$//' > "$B/sigkey"
: > "$B/calls"
run
grep -q '^dkms' "$B/calls" && fail "dxgkrnl rebuilt though signed with the host's key"
grep -q 'the host.s module signing certificate ->' "$B/out" && fail "the same certificate written again"
# 7. no signing service (exit code 2): the staged pair as before, no DKMS config
stage
mkdir -p "${SF%/*}"
printf '#!/bin/sh
exit 2
' > "$SF"
chmod 755 "$SF"
run
grep -q 'no module signing service' "$B/out" || fail "no service not said"
[ ! -e "$R/etc/dkms/framework.conf.d/vslop.conf" ] || fail "DKMS config without a service"
cmp -s "$M/MOK.priv" "$B/MOK.priv" || fail "the staged pair not installed without a service"
echo "guest gpup: staged apply and host signing ok"

# ---- the disc's Virtual Display Driver
python3 -I - "$(pwd)/tools/make_guest_tools.py" "$B" <<'EOF' > "$B/out" 2>&1 || fail "make_guest_tools VDD checks"
import importlib.util, os, sys, zipfile
spec = importlib.util.spec_from_file_location("mgt", sys.argv[1])
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
b = sys.argv[2]
lock = m.read_lock()
assert lock["vdd"]["file"].endswith(".zip"), lock["vdd"]
assert lock["vdd-license"]["file"] == "LICENSE", lock["vdd-license"]
good = os.path.join(b, "good.zip")
with zipfile.ZipFile(good, "w") as z:
    for n in sorted(m.VDD_FILES):
        z.writestr(n, n)
m.extract_vdd(good, os.path.join(b, "vdd"))
assert sorted(os.listdir(os.path.join(b, "vdd"))) == sorted(m.VDD_FILES)
for i, extra in enumerate(("../evil.dll", "sub/MttVDD.dll", "other.exe")):
    bad = os.path.join(b, "bad%d.zip" % i)
    with zipfile.ZipFile(bad, "w") as z:
        for n in sorted(m.VDD_FILES):
            z.writestr(n, n)
        z.writestr(extra, "x")
    try:
        m.extract_vdd(bad, os.path.join(b, "bad%d" % i))
    except SystemExit:
        continue
    raise AssertionError("%s accepted" % extra)
print("vdd ok")
assert lock["vad"]["url"].startswith("https://github.com/jamesstringer90/appsandbox/releases/download/v" + lock["vad"]["version"] + "/"), lock["vad"]
assert len({i["file"] for i in lock.values()}) == len(lock), "two downloads with one file name"
def vad_zip(path, names, size=3):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for n in names:
            z.writestr(n, b"x" * size)
    return path
full = ["drivers\\" + n for n in m.VAD_FILES] + ["AppSandbox.exe", "..\\evil.sys"]
m.extract_vad(vad_zip(os.path.join(b, "vad.zip"), full), os.path.join(b, "vad"))
assert sorted(os.listdir(os.path.join(b, "vad"))) == sorted(m.VAD_FILES) and not os.path.exists(os.path.join(b, "evil.sys"))
for i, (names, size) in enumerate(((full[1:], 3), (full, m.VAD_FILE_MAX + 1), (full, 0), (full + ["drivers/AppSandboxVAD.sys"], 3))):
    try:
        m.extract_vad(vad_zip(os.path.join(b, "vbad%d.zip" % i), names, size), os.path.join(b, "vbad%d" % i))
    except SystemExit:
        continue
    raise AssertionError("vad zip %d accepted" % i)
print("vad ok")
EOF
echo "guest gpup: disc VDD checks ok"

# ---- PowerShell parse
if command -v pwsh >/dev/null; then
    for f in tools/guest-tools/windows/install.ps1 tools/guest-tools/windows/hcs-prep.ps1; do
        pwsh -NoProfile -NonInteractive -Command "\$e=\$null; [void][System.Management.Automation.Language.Parser]::ParseFile('$f',[ref]\$null,[ref]\$e); if (\$e) { \$e | Out-String | Write-Host; exit 1 }" ||
            fail "$f does not parse"
    done
    echo "guest gpup: PowerShell parse ok"
else
    echo "guest gpup: no pwsh (PowerShell parse skipped)"
fi

# ---- the Windows programs under Wine
if command -v wine >/dev/null && [ -e build/vslop-vdd.exe ] && [ -e build/vslop-screen.exe ]; then
    export WINEDEBUG=-all
    W=$B/wine
    mkdir -p "$W"
    cp build/vslop-vdd.exe build/vslop-screen.exe "$W/"
    timeout 120 wine "$W/vslop-vdd.exe" > "$B/out" 2>&1 && fail "vslop-vdd without arguments exited 0"
    grep -q 'usage: vslop-vdd install' "$B/out" || fail "vslop-vdd usage"
    timeout 120 wine "$W/vslop-vdd.exe" on 100 100 > "$B/out" 2>&1 && fail "vslop-vdd took 100x100"
    grep -q 'W 640..7680' "$B/out" || fail "vslop-vdd range message"
    timeout 120 wine "$W/vslop-vdd.exe" sound-status > "$B/out" 2>&1 && fail "vslop-vdd sound-status found a sound card"
    grep -q 'status: 0 device(s) Root.AppSandboxVAD' "$B/out" || { cat "$B/out"; fail "vslop-vdd sound-status"; }
    timeout 120 wine "$W/vslop-vdd.exe" sound-nonsense > "$B/out" 2>&1 && fail "vslop-vdd sound-nonsense exited 0"
    # port 1 on loopback: nobody listens
    VSLOP_FV_TCP=1 timeout 120 wine "$W/vslop-screen.exe" -seconds 2 -log "Z:$W/s.log" > "$B/out" 2>&1 ||
        fail "vslop-screen -seconds 2 exit $?"
    grep -q 'host not listening yet' "$W/s.log" || { cat "$W/s.log"; fail "vslop-screen log"; }
    echo "guest gpup: Wine smoke ok"
else
    echo "guest gpup: no wine or no build/vslop-*.exe (Windows programs skipped)"
fi
echo "PASS: guest gpup"
