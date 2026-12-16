#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Run INSIDE a Linux guest started with vslop -nested: does the guest have a
# working hypervisor of its own (KVM)? Prints one line per step and ends with
# a verdict. Needs root for modprobe (run with sudo).
#
#   sh nested_check.sh [path/to/vslop [path/to/bootdemo.img]]
#
# With a vslop binary (build/vslop from `make`, copied into the guest) the
# last step boots tests/bootdemo.img under KVM inside the guest: vslop in
# vslop, the proof that VMX/SVM really works and not only that it is
# advertised. Steps:
#   1 CPU flags     vmx (Intel) or svm (AMD) in /proc/cpuinfo
#   2 modules       modprobe kvm_intel / kvm_amd, and what the kernel said
#   3 /dev/kvm      exists, KVM_GET_API_VERSION = 12, KVM_CREATE_VM works
#   4 nested guest  vslop -fda bootdemo.img -expect 'vslop test OK'
VSLOP=${1:-}
IMG=${2:-}
[ -n "$VSLOP" ] && [ -z "$IMG" ] && IMG=$(dirname "$VSLOP")/bootdemo.img
verdict=""

echo "== kernel: $(uname -r)"
vendor=$(grep -m1 '^vendor_id' /proc/cpuinfo | sed 's/.*: //')
model=$(grep -m1 '^model name' /proc/cpuinfo | sed 's/.*: //')
echo "== CPU: $vendor / $model"

flags=$(grep -m1 '^flags' /proc/cpuinfo)
virt=""
case " $flags " in *" vmx "*) virt=vmx ;; esac
case " $flags " in *" svm "*) virt=svm ;; esac
if [ -z "$virt" ]; then
    echo "1 CPU flags:   FAIL - neither vmx nor svm: the hypervisor gives this guest no VT-x/AMD-V"
    echo "               (vslop started without -nested, or WHP/KVM did not enable it; see vslop's log)"
    echo "VERDICT: no nested virtualization (step 1)"
    exit 1
fi
echo "1 CPU flags:   OK - $virt"
grep -m1 '^flags' /proc/cpuinfo | tr ' ' '\n' | grep -E '^(ept|vpid|npt|nrip_save|vmx_|flexpriority|vnmi|svm_|avic|v_vmsave_vmload|vgif)' \
    | tr '\n' ' ' | sed 's/^/               related: /;s/$/\n/'
grep -m1 '^vmx flags' /proc/cpuinfo | sed 's/^/               /'

mod=kvm_intel; [ "$virt" = svm ] && mod=kvm_amd
if [ "$(id -u)" = 0 ]; then
    if modprobe $mod 2>/tmp/nested_check.err; then echo "2 modules:     OK - modprobe $mod"
    else echo "2 modules:     FAIL - modprobe $mod: $(cat /tmp/nested_check.err)"; verdict="step 2"; fi
else
    echo "2 modules:     (not root: modprobe skipped; run with sudo)"
fi
lsmod 2>/dev/null | grep -E '^kvm' | sed 's/^/               /'
if [ -r /sys/module/$mod/parameters/nested ]; then
    echo "               $mod nested=$(cat /sys/module/$mod/parameters/nested) (a third level would need Y)"
fi
echo "               dmesg (kvm):"
dmesg 2>/dev/null | grep -i -E 'kvm|vmx|svm|virtualiz' | tail -15 | sed 's/^/                 /'

if [ ! -e /dev/kvm ]; then
    echo "3 /dev/kvm:    FAIL - missing (see dmesg above: e.g. 'VMX not supported', 'disabled by bios')"
    echo "VERDICT: no nested virtualization (step 3)"
    exit 1
fi
api=$(python3 - <<'PY' 2>&1
import fcntl, os
fd = os.open("/dev/kvm", os.O_RDWR)
v = fcntl.ioctl(fd, 0xAE00)            # KVM_GET_API_VERSION
vm = fcntl.ioctl(fd, 0xAE01, 0)        # KVM_CREATE_VM
vcpu = fcntl.ioctl(vm, 0xAE41, 0)      # KVM_CREATE_VCPU
print("api %d, created a VM and a vCPU" % v)
PY
)
case "$api" in
    "api 12,"*) echo "3 /dev/kvm:    OK - $api" ;;
    *) echo "3 /dev/kvm:    FAIL - $api"; verdict="${verdict:-step 3}" ;;
esac

if [ -n "$VSLOP" ]; then
    if [ ! -x "$VSLOP" ] || [ ! -r "$IMG" ]; then
        echo "4 nested guest: SKIP - need an executable vslop and $IMG"
    else
        out=$("$VSLOP" -fda "$IMG" -keys 'ABC\e' -expect 'vslop test OK' -timeout 30 2>&1); rc=$?
        if [ $rc = 0 ]; then echo "4 nested guest: OK - bootdemo ran under KVM inside this guest ('vslop test OK')"
        else echo "4 nested guest: FAIL (exit $rc)"; echo "$out" | tail -15 | sed 's/^/               /'; verdict="${verdict:-step 4}"; fi
    fi
else
    echo "4 nested guest: (no vslop given; pass its path to boot a guest inside this one)"
fi

if [ -n "$verdict" ]; then echo "VERDICT: nested virtualization advertised but not working ($verdict)"; exit 1; fi
echo "VERDICT: nested virtualization works"
