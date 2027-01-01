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
for l in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libgcc_s.so.1 libstdc++.so.6 libz.so.1 libutil.so.1; do
    [ -e /lib/x86_64-linux-gnu/$l ] && cp -L /lib/x86_64-linux-gnu/$l "$W/lib/x86_64-linux-gnu/"
done
# strace for the diagnosis of the NVIDIA user-mode stack (hcs-4: nvidia-smi
# and cuInit failed before any /dev/dxg traffic), with its libraries.
if command -v strace >/dev/null; then
    cp -L "$(command -v strace)" "$W/bin/strace"
    ldd "$(command -v strace)" | awk '/=> \//{print $3}' | while read -r l; do
        cp -L "$l" "$W/lib/x86_64-linux-gnu/"
    done
fi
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
    echo "hcs: /usr/lib/wsl/lib:"; ls -la /usr/lib/wsl/lib
    echo "hcs: /usr/lib/wsl/drivers:"; ls -laR /usr/lib/wsl/drivers
    echo "hcs: libraries with missing dependencies:"
    for f in /usr/lib/wsl/lib/*.so* /usr/lib/wsl/drivers/*/*.so*; do
        m=$(/lib64/ld-linux-x86-64.so.2 --list "$f" 2>&1 | grep -E 'not found|error')
        [ -n "$m" ] && echo "  $f: $m"
    done
    P=/sys/module/dxgkrnl/parameters
    # nvidia-smi: every message to the host dumped (driver store queries)
    if [ -e $P/dump_sel ]; then echo 0 > $P/dump_sel; echo 400 > $P/dump; fi
    echo "hcs: nvidia-smi under strace:"
    strace -f -s 160 -e trace=%file,ioctl,mmap -o /tmp/smi.st /usr/lib/wsl/lib/nvidia-smi 2>&1 | head -30
    grep -E 'dxg|wsl|ENOENT|EACCES|EPERM|EINVAL|ioctl' /tmp/smi.st | grep -v -E 'locale|gconv|/etc/ld.so|glibc-hwcaps|/tls"|/x86_64"|haswell|/usr/lib/wsl/lib/lib(c|m|dl|pthread|rt|gcc_s|stdc\+\+|z)\.so' | head -400
    # cudaprobe (hcs-7): hcs-6 died with SIGSEGV inside cuInit right after
    # libcuda failed to open nvcubins.bin from the driver store folder.
    # Once on its own (its output, exit code, 60 s limit), then under strace
    # with the exit/signal lines kept. dump_sel=1 dumps CREATECONTEXTVIRTUAL,
    # SUBMITCOMMAND, CREATEHWQUEUE and SUBMITCOMMANDTOHWQUEUE; dump_sum
    # prints one "dxgdump: NAME ..." line for each.
    echo "hcs: driver store files libcuda looks for:"
    ls -la /usr/lib/wsl/drivers/*/*.bin 2>&1 | head -20
    if [ -e $P/dump_sel ]; then echo 1 > $P/dump_sel; echo 5000 > $P/dump_sum; echo 400 > $P/dump; fi
    echo "hcs: cudaprobe (no strace, 60 s limit):"
    timeout 60 cudaprobe 2>&1
    echo "hcs: cudaprobe exit $? (124 = timed out, 128+N = signal N)"
    echo "hcs: dxgdump summary lines so far:"
    dmesg | grep -E 'dxgdump: [A-Z]' | tail -200
    if [ -e $P/dump ]; then echo 0 > $P/dump; echo 5000 > $P/dump_sum; fi
    echo "hcs: cudaprobe under strace -f (60 s limit):"
    timeout 60 strace -f -s 160 -e trace=%file,ioctl,mmap,munmap,mprotect -o /tmp/cuda.st cudaprobe 2>&1
    echo "hcs: strace exit $?"
    echo "hcs: strace file/ioctl lines:"
    grep -E 'dxg|wsl|ENOENT|EACCES|EPERM|EINVAL|ioctl' /tmp/cuda.st | grep -v -E 'locale|gconv|/etc/ld.so|glibc-hwcaps|/tls"|/x86_64"|haswell|/usr/lib/wsl/lib/lib(c|m|dl|pthread|rt|gcc_s|stdc\+\+|z)\.so' | head -600
    echo "hcs: strace exit/signal lines:"
    grep -E '\+\+\+|---|killed|exited|SIG' /tmp/cuda.st | head -40
    echo "hcs: strace last 40 lines:"
    tail -40 /tmp/cuda.st
else
    echo "hcs: no NVIDIA libraries in this initrd (gpup_hcs_probe --wsl-libs/--nv-store adds them)"
fi
echo "hcs: dxgdump summary lines:"; dmesg | grep -E 'dxgdump: [A-Z]' | tail -400
echo "hcs: kernel faults/oops:"; dmesg | grep -i -E 'segfault|trap|oops|BUG|call trace' | head -40
echo "hcs: dxgkrnl log (last 1500 lines):"; dmesg | grep -i dxg | tail -1500
echo "hcs: done"
}
# Everything to COM1 (stdout) and to the host over an HvSocket.
main 2>&1 | hvlog 50123
poweroff -f
EOF
chmod +x "$W/init"
(cd "$W" && find . | cpio -o -H newc 2>/dev/null | gzip -9 > ../initramfs-hcs.gz)
ls -l "$OUT/initramfs-hcs.gz"
