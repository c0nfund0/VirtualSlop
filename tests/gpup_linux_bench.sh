#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# gpup_linux_bench.sh - the GPU-PV bench on Linux/KVM (docs/GPUP_PLAN.md,
# "The Linux bench"). Not part of make test: it downloads and builds a
# kernel (once, about 1.5 GB of source and 1 GB of objects).
#
# Microsoft's WSL2 kernel (GPL-2.0) carries dxgkrnl, the Linux side of the
# GPU-PV protocol, with hv_vmbus and pci-hyperv. Booted under vslop's KVM
# build with VSLOP_DEBUG=gpup and -hyperv, it talks to vslop's VMBus, vPCI
# bus and vGPU channel the way a WSL2 guest talks to Windows, and prints
# what it does (a local patch, tools/gpup-wsl-kernel/dxgdump.py, prints
# dxgkrnl's traces and hex dumps of every message and reply). The
# guest's init lists the VMBus and PCI devices and runs gpup_dxgprobe
# (/dev/dxg: adapters and their type).
#
#   sh tests/gpup_linux_bench.sh            build what is missing, boot, log in build/gpup-bench/boot.log
#   sh tests/gpup_linux_bench.sh boot       boot only
#   sh tests/gpup_linux_bench.sh replug     boot, gpup replug over the control port once the first probe ran, probe again
#   GPUP_BENCH_APPEND=dxgkrnl.dump_ifver=44 sh tests/gpup_linux_bench.sh boot   more on the kernel command line
#
# Work directory: $GPUP_BENCH_DIR (default ~/.cache/wsl-kernel); the host
# tools the kernel build needs (flex, bison, libelf headers) come from
# Ubuntu's packages with apt-get download, unpacked there, if missing.
# The host adapter vslop describes is the owner's RTX 3080 of test43, as
# VSLOP_GPUP_* values (override them in the environment).
set -e
cd "$(dirname "$0")/.."
R=$(pwd)
D=${GPUP_BENCH_DIR:-$HOME/.cache/wsl-kernel}
BRANCH=linux-msft-wsl-6.6.y
KSRC=$D/WSL2-Linux-Kernel-$BRANCH
KOUT=$D/build
S=$D/sysroot
mkdir -p $D

tools() {
    if command -v flex >/dev/null && command -v bison >/dev/null && [ -e /usr/include/gelf.h ]; then return; fi
    if [ ! -x $S/usr/bin/bison ]; then
        mkdir -p $D/debs && (cd $D/debs && apt-get download flex bison libelf-dev zlib1g-dev)
        for d in $D/debs/*.deb; do dpkg-deb -x "$d" $S; done
        ln -sf /usr/lib/x86_64-linux-gnu/libelf.so.1 $S/usr/lib/x86_64-linux-gnu/libelf.so.1
    fi
    export PATH=$S/usr/bin:$PATH BISON_PKGDATADIR=$S/usr/share/bison
    export PKG_CONFIG_SYSROOT_DIR=$S PKG_CONFIG_PATH=$S/usr/lib/x86_64-linux-gnu/pkgconfig
    export HOSTCFLAGS="-I$S/usr/include" HOSTLDFLAGS="-L$S/usr/lib/x86_64-linux-gnu"
}

kernel() {
    [ -s $KOUT/arch/x86/boot/bzImage ] && return
    tools
    if [ ! -d $KSRC ]; then
        curl -sSfL -o $D/wsl.tar.gz https://github.com/microsoft/WSL2-Linux-Kernel/archive/refs/heads/$BRANCH.tar.gz
        (cd $D && tar xzf wsl.tar.gz && rm -f wsl.tar.gz)
    fi
    # the local patch (not part of vslop): dxgkrnl's traces and hex dumps, tools/gpup-wsl-kernel/dxgdump.py
    python3 -I tools/gpup-wsl-kernel/dxgdump.py $KSRC
    mkdir -p $KOUT
    (cd $KSRC && make O=$KOUT tinyconfig >/dev/null)
    $KSRC/scripts/config --file $KOUT/.config -e 64BIT -e PRINTK -e EARLY_PRINTK -e PRINTK_TIME -e TTY -e SERIAL_8250 \
        -e SERIAL_8250_CONSOLE -e BLK_DEV_INITRD -e RD_GZIP -e BINFMT_ELF -e BINFMT_SCRIPT -e PROC_FS -e SYSFS -e DEVTMPFS \
        -e DEVTMPFS_MOUNT -e TMPFS -e SHMEM -e PCI -e PCI_MSI -e ACPI -e HYPERVISOR_GUEST -e PARAVIRT -e HYPERV -e HYPERV_TIMER \
        -e PCI_HYPERV -e DXGKRNL -e FUTEX -e MULTIUSER -e EVENTFD -e FILE_LOCKING -e SMP -e X86_X2APIC -e X86_IO_APIC \
        -e X86_LOCAL_APIC -e UNWINDER_FRAME_POINTER -d UNWINDER_ORC -e DMA_SHARED_BUFFER -e SYNC_FILE -e POSIX_TIMERS -e SYSVIPC
    (cd $KSRC && make O=$KOUT olddefconfig >/dev/null && nice -n 15 make O=$KOUT -j3 bzImage)
}

initramfs() {
    W=$D/initramfs
    rm -rf $W && mkdir -p $W/bin $W/dev $W/proc $W/sys
    gcc -static -O2 -Wall -Wextra -o $W/bin/dxgprobe tests/gpup_dxgprobe.c
    cp "$(command -v busybox)" $W/bin/busybox
    cat > $W/init <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev 2>/dev/null
echo "bench: up"
sleep 3
echo "bench: vmbus devices:"; ls /sys/bus/vmbus/devices 2>&1
echo "bench: pci devices:"; for d in /sys/bus/pci/devices/*; do echo "$d $(cat $d/vendor 2>/dev/null):$(cat $d/device 2>/dev/null)"; done
ls -l /dev/dxg 2>&1
/bin/dxgprobe
if grep -q bench.replug /proc/cmdline; then
    echo "bench: replug now"
    sleep 12
    echo "bench: after replug, vmbus devices:"; ls /sys/bus/vmbus/devices 2>&1
    echo "bench: pci devices:"; for d in /sys/bus/pci/devices/*; do echo "$d $(cat $d/vendor 2>/dev/null):$(cat $d/device 2>/dev/null)"; done
    /bin/dxgprobe
fi
echo "bench: done"
poweroff -f
EOF
    chmod +x $W/init
    (cd $W && find . | cpio -o -H newc 2>/dev/null | gzip -1 > $D/initramfs.gz)
}

boot() {
    make -s build/vslop
    mkdir -p build/gpup-bench
    : "${VSLOP_GPUP_ADAPTER:=0:13F1D}" "${VSLOP_GPUP_NAME:=NVIDIA GeForce RTX 3080}" "${VSLOP_GPUP_TYPES:=C03}" "${VSLOP_GPUP_DDI:=11007}" "${VSLOP_GPUP_KMTTYPE:=31B}"
    : "${VSLOP_GPUP_INSTANCE:=PCI\\VEN_10DE&DEV_2216&SUBSYS_38961462&REV_A1\\4&20c46444&0&0009}"
    export VSLOP_DEBUG=${VSLOP_DEBUG:-gpup} VSLOP_GPUP_ADAPTER VSLOP_GPUP_NAME VSLOP_GPUP_TYPES VSLOP_GPUP_DDI VSLOP_GPUP_INSTANCE VSLOP_GPUP_KMTTYPE
    timeout 150 build/vslop -hyperv on -m 1024 -kernel $KOUT/arch/x86/boot/bzImage -initrd $D/initramfs.gz \
        -append "console=ttyS0 earlyprintk=serial loglevel=8 panic=-1 dxgkrnl.trace=1 $GPUP_BENCH_APPEND" -timeout 120 -failon 'Kernel panic' \
        -expect 'bench: done' </dev/null >build/gpup-bench/boot.log 2>&1 || true
    grep -a -E 'dxgdump: [A-Za-z]|dxgk|hv_vmbus|hv_pci|vmbus|vpci|gpup|bench:|dxgprobe' build/gpup-bench/boot.log | head -300
    echo "log: $R/build/gpup-bench/boot.log"
}

# boot, and once the guest's first probe is done: gpup replug over the
# control port (the three offers rescinded and offered again), a second probe
replug() {
    make -s build/vslop
    mkdir -p build/gpup-bench
    : "${VSLOP_GPUP_ADAPTER:=0:13F1D}" "${VSLOP_GPUP_NAME:=NVIDIA GeForce RTX 3080}" "${VSLOP_GPUP_TYPES:=C03}" "${VSLOP_GPUP_DDI:=11007}" "${VSLOP_GPUP_KMTTYPE:=31B}"
    : "${VSLOP_GPUP_INSTANCE:=PCI\\VEN_10DE&DEV_2216&SUBSYS_38961462&REV_A1\\4&20c46444&0&0009}"
    export VSLOP_DEBUG=${VSLOP_DEBUG:-gpup} VSLOP_GPUP_ADAPTER VSLOP_GPUP_NAME VSLOP_GPUP_TYPES VSLOP_GPUP_DDI VSLOP_GPUP_INSTANCE VSLOP_GPUP_KMTTYPE
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
    VSLOP_TOKEN=bench-$$-token; export VSLOP_TOKEN
    L=build/gpup-bench/replug.log
    timeout 150 build/vslop -hyperv on -m 1024 -kernel $KOUT/arch/x86/boot/bzImage -initrd $D/initramfs.gz \
        -append "console=ttyS0 earlyprintk=serial loglevel=8 panic=-1 dxgkrnl.trace=1 bench.replug $GPUP_BENCH_APPEND" -timeout 120 \
        -failon 'Kernel panic' -expect 'bench: done' -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN </dev/null >$L 2>&1 &
    VP=$!
    i=0
    while [ $i -lt 100 ] && ! grep -aq 'bench: replug now' $L; do sleep 1; i=$((i + 1)); done
    python3 tools/vslop_ctl.py 127.0.0.1:$PORT env gpup replug
    sleep 4
    python3 tools/vslop_ctl.py 127.0.0.1:$PORT env gpup log 30
    wait $VP || true
    grep -a -E 'dxgk.*(adapter|probe|remove|rescind)|hv_vmbus|hv_pci|RESCIND|RELID|replug|bench:|dxgprobe' $L | head -200
    echo "log: $R/$L"
}

case "${1:-all}" in
    boot) boot ;;
    replug) initramfs; replug ;;
    *) kernel; initramfs; boot ;;
esac
