#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-gpup-test.sh - what the Ubuntu guest reports at each HCS boot
# (docs/GPUP_PLAN.md 6.2): the dxgkrnl module and /dev/dxg, the WSL and
# NVIDIA libraries, nvidia-smi, cudaprobe (CUDA memset + read-back), and
# what Mesa offers on /dev/dxg without a display (d3d12 gallium driver,
# dzn Vulkan). Runs as root from vslop-gpup-boot.sh; a copy named
# vslop-gpup-test.sh in the host's --in folder runs instead of this one.
D=/usr/local/lib/vslop-gpup
W=/usr/lib/wsl/lib
sec() { echo; echo "== $*"; }
sec system
uname -a
grep -E '^(PRETTY_NAME|VERSION_ID)=' /etc/os-release
nproc; free -m | head -2
sec "dxgkrnl"
modinfo -F version dxgkrnl 2>&1; modinfo -F filename dxgkrnl 2>&1
lsmod | grep -E '^dxgkrnl|^hv_' || true
[ -e /dev/dxg ] || modprobe dxgkrnl 2>&1
i=0; while [ ! -e /dev/dxg ] && [ $i -lt 30 ]; do sleep 1; i=$((i + 1)); done
ls -l /dev/dxg 2>&1
dmesg | grep -i -E 'dxg|6e382d18|dde9cbc0' | tail -40
sec "VMBus devices (class ids)"
cat /sys/bus/vmbus/devices/*/class_id 2>/dev/null | sort | uniq -c
sec "libraries"
ls -la $W 2>&1 | head -60
ls -la /usr/lib/wsl/drivers/ 2>&1
ls /usr/lib/wsl/drivers/*/ 2>&1 | head -80
cat /etc/ld.so.conf.d/ld.wsl.conf 2>&1
ldconfig -p | grep -E 'libcuda|libdxcore|libd3d12' | head
sec "nvidia-smi"
timeout 60 $W/nvidia-smi 2>&1 | head -40
sec "cudaprobe"
timeout 120 "$D/cudaprobe" 2>&1 | tail -40
sec "Mesa on /dev/dxg (no display)"
ls -la /usr/lib/x86_64-linux-gnu/dri/d3d12_dri.so 2>&1
ls /usr/share/vulkan/icd.d/ 2>&1
dpkg-query -W -f='${Package} ${Version}\n' libgl1-mesa-dri mesa-vulkan-drivers 2>&1
if command -v eglinfo >/dev/null; then
    GALLIUM_DRIVER=d3d12 timeout 60 eglinfo -B -p surfaceless 2>&1 | head -30
fi
if command -v vulkaninfo >/dev/null; then
    timeout 60 vulkaninfo --summary 2>&1 | head -60
fi
