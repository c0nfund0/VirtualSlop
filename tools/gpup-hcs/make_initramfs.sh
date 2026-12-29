#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the Linux guest for gpup_hcs_probe's linux mode (docs/GPUP_PLAN.md
# "Option C"): a busybox initramfs whose init waits for the GPU-PV
# adapter, lists the VMBus/PCI devices, runs gpup_dxgprobe (adapters
# through /dev/dxg) and, when the host's NVIDIA WSL libraries were added
# by gpup_hcs_probe --wsl-libs/--nv-store, nvidia-smi and cudaprobe (real
# GPU work). Everything goes to COM1 and, through hvlog, to an HvSocket
# the host tool listens on; then it powers off.
#
# The NVIDIA files are not in this image: gpup_hcs_probe appends them on
# the host as a second, uncompressed cpio archive (the kernel unpacks
# concatenated archives), so they never leave the owner's machine. The
# glibc they need comes from this build machine.
#
#   sh tools/gpup-hcs/make_initramfs.sh [OUTDIR]   (default build/gpup-hcs)
# Writes OUTDIR/initramfs-hcs.gz. Needs gcc, a static busybox
# (busybox-static), cpio, gzip.
set -e
cd "$(dirname "$0")/../.."
OUT=${1:-build/gpup-hcs}
W=$OUT/root
rm -rf "$W"
mkdir -p "$W/bin" "$W/dev" "$W/proc" "$W/sys" "$W/tmp" "$W/lib64" \
    "$W/lib/x86_64-linux-gnu" "$W/usr/lib/wsl/lib" "$W/usr/lib/wsl/drivers"
gcc -static -O2 -Wall -Wextra -o "$W/bin/dxgprobe" tests/gpup_dxgprobe.c
gcc -O2 -Wall -o "$W/bin/cudaprobe" tools/gpup-hcs/cudaprobe.c -ldl
gcc -static -O2 -Wall -o "$W/bin/hvlog" tools/gpup-hcs/hvlog.c
BB=$(command -v busybox)
file -L "$BB" | grep -q 'statically linked' || { echo "busybox is not static (apt install busybox-static)"; exit 1; }
cp "$BB" "$W/bin/busybox"
cp -L /lib64/ld-linux-x86-64.so.2 "$W/lib64/"
for l in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libgcc_s.so.1 libstdc++.so.6 libz.so.1; do
    [ -e /lib/x86_64-linux-gnu/$l ] && cp -L /lib/x86_64-linux-gnu/$l "$W/lib/x86_64-linux-gnu/"
done
cat > "$W/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev 2>/dev/null
mkdir -p /dev/shm; mount -t tmpfs tmpfs /dev/shm
main() {
echo "hcs: up, kernel $(uname -r)"
# The GPU is added after the VM starts: wait for dxgkrnl's adapter.
i=0
while [ $i -lt 40 ]; do
    [ -e /dev/dxg ] && dxgprobe 2>/dev/null | grep -q 'adapter 0:' && break
    sleep 1; i=$((i+1))
done
echo "hcs: waited ${i} s"
echo "hcs: vmbus devices (device_id class_id):"
for d in /sys/bus/vmbus/devices/*; do echo "  $(cat $d/device_id 2>/dev/null) $(cat $d/class_id 2>/dev/null)"; done
echo "hcs: pci devices:"
for d in /sys/bus/pci/devices/*; do echo "  $d $(cat $d/vendor 2>/dev/null):$(cat $d/device 2>/dev/null) class $(cat $d/class 2>/dev/null)"; done
ls -l /dev/dxg 2>&1
echo "hcs: dxgkrnl log:"; dmesg | grep -i -E 'dxg|hv_pci|vmbus' | head -80
dxgprobe
if [ -e /usr/lib/wsl/lib/libcuda.so.1 ]; then
    export LD_LIBRARY_PATH=/usr/lib/wsl/lib
    echo "hcs: driver store:"; ls /usr/lib/wsl/drivers
    P=/sys/module/dxgkrnl/parameters
    if [ -e $P/dump_sel ]; then echo 1 > $P/dump_sel; echo 50 > $P/dump_sum; echo 400 > $P/dump; fi
    [ -x /usr/lib/wsl/lib/nvidia-smi ] && /usr/lib/wsl/lib/nvidia-smi 2>&1 | head -30
    cudaprobe
    [ -e $P/dump ] && echo 0 > $P/dump
else
    echo "hcs: no NVIDIA libraries in this initrd (gpup_hcs_probe --wsl-libs/--nv-store adds them)"
fi
echo "hcs: full dxgkrnl log:"; dmesg | grep -i dxg
echo "hcs: done"
}
# Everything to COM1 (stdout) and to the host over an HvSocket.
main 2>&1 | hvlog 50123
poweroff -f
EOF
chmod +x "$W/init"
(cd "$W" && find . | cpio -o -H newc 2>/dev/null | gzip -9 > ../initramfs-hcs.gz)
ls -l "$OUT/initramfs-hcs.gz"
