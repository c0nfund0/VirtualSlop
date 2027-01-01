#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-gpup-prep.sh - prepares the Ubuntu guest for GPU-P in an HCS VM
# (docs/GPUP_PLAN.md 6.2). Run ONCE in the guest booted in vslop's own
# engine (it needs the network for apt), from the shared folder:
#     sudo sh /PATH/TO/SHARE/.../guest/vslop-gpup-prep.sh
# 1. apt: dkms, build-essential, the headers of the running kernel,
#    mesa-utils and vulkan-tools (glxinfo, eglinfo, vkcube, vulkaninfo)
# 2. dxgkrnl (next to this script, from tools/guest-tools/linux/gpup/fetch-dxgkrnl.sh) through DKMS,
#    for this kernel and every later one; it loads by itself when the
#    Hyper-V vGPU appears (its VMBus alias), so nothing changes under vslop
# 3. wsl/lib and wsl/drivers (staged by hcs-u2-stage.ps1 on the host: the
#    host's WSL and NVIDIA libraries) to /usr/lib/wsl, as WSL lays them
#    out, with /etc/ld.so.conf.d/ld.wsl.conf
# 4. cudaprobe, vslop-hv.py, the boot test and vslop-gpup.service, which
#    reports to the host at each HCS boot and does nothing under vslop
# Log: /var/log/vslop-gpup-prep.log (also copied next to this script).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
if [ "$(id -u)" != 0 ]; then exec sudo sh "$0" "$@"; fi
D=/usr/local/lib/vslop-gpup
DXG=dxgkrnl-6.6.123.2
KVER=$(uname -r)
LOG=/var/log/vslop-gpup-prep.log
if [ -z "${VSLOP_PREP_LOGGED:-}" ]; then
    # everything to the terminal and to the log; the log also next to this script
    rm -f /run/vslop-gpup-prep.done
    VSLOP_PREP_LOGGED=1 sh "$0" "$@" 2>&1 | tee "$LOG"
    cp "$LOG" "$HERE/prep-log.txt" 2>/dev/null || true
    [ -e /run/vslop-gpup-prep.done ] && exit 0
    echo "vslop-gpup-prep: FAILED, see $LOG"; exit 1
fi
say() { echo "== vslop-gpup-prep: $*"; }
say "kernel $KVER, from $HERE"
for f in "$DXG/dkms.conf" vslop-hv.py vslop-gpup-boot.sh vslop-gpup-test.sh vslop-gpup.service cudaprobe.c; do
    [ -e "$HERE/$f" ] || { say "missing $HERE/$f"; exit 3; }
done
[ -d "$HERE/wsl/lib" ] || { say "missing $HERE/wsl/lib: run hcs-u2-stage.ps1 on the host first"; exit 3; }

say "apt (dkms, build tools, headers, mesa-utils, vulkan-tools) ..."
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y dkms build-essential "linux-headers-$KVER" mesa-utils vulkan-tools python3

say "dxgkrnl through DKMS ..."
dkms remove "dxgkrnl/6.6.123.2" --all >/dev/null 2>&1 || true
rm -rf "/usr/src/$DXG"
cp -r "$HERE/$DXG" "/usr/src/$DXG"
dkms add "dxgkrnl/6.6.123.2"
dkms build "dxgkrnl/6.6.123.2" -k "$KVER" || { cat /var/lib/dkms/dxgkrnl/6.6.123.2/build/make.log; exit 4; }
dkms install "dxgkrnl/6.6.123.2" -k "$KVER"
modinfo dxgkrnl | head -12
dkms status

say "the WSL and NVIDIA libraries to /usr/lib/wsl ..."
rm -rf /usr/lib/wsl/lib /usr/lib/wsl/drivers
mkdir -p /usr/lib/wsl/lib /usr/lib/wsl/drivers
cp -r "$HERE/wsl/lib/." /usr/lib/wsl/lib/
[ -d "$HERE/wsl/drivers" ] && cp -r "$HERE/wsl/drivers/." /usr/lib/wsl/drivers/
chmod -R a+rX,go-w /usr/lib/wsl
chmod a+x /usr/lib/wsl/lib/nvidia-smi 2>/dev/null || true
find /usr/lib/wsl/drivers -maxdepth 2 -type f ! -name '*.*' -exec chmod a+x {} + 2>/dev/null || true
echo /usr/lib/wsl/lib > /etc/ld.so.conf.d/ld.wsl.conf
ldconfig
du -sh /usr/lib/wsl/lib /usr/lib/wsl/drivers/*

say "the boot test ..."
mkdir -p "$D"
gcc -O2 -Wall -o "$D/cudaprobe" "$HERE/cudaprobe.c" -ldl
install -m 0644 "$HERE/vslop-hv.py" "$HERE/vslop-gpup-boot.sh" "$HERE/vslop-gpup-test.sh" "$D/"
install -m 0644 "$HERE/vslop-gpup.service" /etc/systemd/system/vslop-gpup.service
systemctl daemon-reload
systemctl enable vslop-gpup.service
date -Is > /run/vslop-gpup-prep.done
say "done: shut Ubuntu down, then run hcs-u2.cmd on the host"
