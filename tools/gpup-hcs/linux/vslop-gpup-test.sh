#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-gpup-test.sh - what the Ubuntu guest reports at each HCS boot
# (docs/GPUP_PLAN.md 6.2): the dxgkrnl module and /dev/dxg, the WSL and
# NVIDIA libraries, nvidia-smi, cudaprobe (CUDA memset + read-back), and
# what Mesa offers on /dev/dxg without a display (d3d12 gallium driver,
# dzn Vulkan), then why Mesa's d3d12 does or does not start (6.4:
# d3d12probe, Mesa on the NVIDIA adapter). Runs as root from
# vslop-gpup-boot.sh (the desktop part, "desktop", as its own unit); a copy named
# vslop-gpup-test.sh in the host's --in folder runs instead of this one.
D=/usr/local/lib/vslop-gpup
IN=/var/lib/vslop-gpup/in
# Mesa's d3d12 prefers an integrated adapter: with Mirror that is the AMD
# iGPU, whose driver is not in the guest. Pick the RTX 3080 by name.
NV="MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA"
MESADBG="D3D12_DEBUG=verbose MESA_LOG_LEVEL=debug EGL_LOG_LEVEL=info LIBGL_DEBUG=verbose"
# a newer unit from the host's --in folder (takes effect at the next boot)
if [ -s "$IN/vslop-gpup.service" ] && ! cmp -s "$IN/vslop-gpup.service" /etc/systemd/system/vslop-gpup.service; then
    install -m 0644 "$IN/vslop-gpup.service" /etc/systemd/system/vslop-gpup.service
    systemctl daemon-reload
    echo "vslop-gpup.service updated from the host (next boot)"
fi
W=/usr/lib/wsl/lib
sec() { echo; echo "== $*"; }
if [ "${1:-}" != desktop ]; then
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
ls $W 2>&1 | tr "\n" " "; echo
ls -la /usr/lib/wsl/drivers/ 2>&1
cat /etc/ld.so.conf.d/ld.wsl.conf 2>&1
ldconfig -p | grep -E 'libcuda|libdxcore|libd3d12' | head
sec "nvidia-smi"
timeout 60 $W/nvidia-smi 2>&1 | head -20
sec "cudaprobe"
timeout 120 "$D/cudaprobe" 2>&1 | tail -40
sec "d3d12probe (DXCore adapters, D3D12CreateDevice without Mesa)"
# /run is noexec: build where it may run
P=; PD=/var/lib/vslop-gpup
mkdir -p "$PD"
if [ -s "$IN/d3d12probe.c" ]; then
    gcc -O2 -Wall -o "$PD/d3d12probe" "$IN/d3d12probe.c" -ldl 2>&1 && P="$PD/d3d12probe"
elif [ -x "$D/d3d12probe" ]; then P="$D/d3d12probe"; fi
PROBE_OK=0
if [ -n "$P" ]; then
    timeout 60 "$P" > "$PD/probe.txt" 2>&1
    cat "$PD/probe.txt"
    grep -q 'D3D12CreateDevice(.*OK' "$PD/probe.txt" && PROBE_OK=1
else
    echo "no d3d12probe.c in the --in folder"
fi

sec "Mesa"
dpkg-query -W -f='${Package} ${Version}\n' libgl1-mesa-dri mesa-vulkan-drivers 2>&1

sec "eglinfo surfaceless, d3d12 on the NVIDIA adapter"
env $NV LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=d3d12 $MESADBG timeout 60 eglinfo -B -p surfaceless 2>&1 | head -40

# Step 3 (docs/GPUP_PLAN.md 6.3): OpenGL in the desktop session. Waits up
# to 15 minutes for someone to log in on the live window, then runs
# glxinfo, eglinfo and glxgears as that user in the session (glxgears
# shows on the desktop for 20 s each).
if [ "$PROBE_OK" != 1 ]; then echo; echo "== no desktop tests: d3d12probe made no D3D12 device"; exit 0; fi
    # the desktop part waits for a login: its own unit, so neither this
    # report nor the boot waits; it sends text-NNNN-linux-desktop.txt
    systemd-run --no-block --collect --unit=vslop-gpup-desktop \
        sh -c "sh '$0' desktop > /var/log/vslop-gpup-desktop.log 2>&1; python3 -I $D/vslop-hv.py send linux-desktop /var/log/vslop-gpup-desktop.log" 2>&1
    echo "desktop tests started (vslop-gpup-desktop): log in on the live window within 10 minutes"
    exit 0
fi
sec "desktop session (waiting up to 10 min for a login)"
journalctl -b -o cat _COMM=gnome-shell 2>/dev/null | grep -i -E 'renderer|llvmpipe|d3d12|kms|gpu' | head -20
U=; i=0
while [ $i -lt 120 ]; do
    for id in $(loginctl list-sessions --no-legend 2>/dev/null | awk '{print $1}'); do
        t=$(loginctl show-session "$id" -p Type --value 2>/dev/null)
        c=$(loginctl show-session "$id" -p Class --value 2>/dev/null)
        u=$(loginctl show-session "$id" -p Name --value 2>/dev/null)
        if [ "$c" = user ] && { [ "$t" = wayland ] || [ "$t" = x11 ]; }; then U=$u; fi
    done
    if [ -n "$U" ]; then
        UID_=$(id -u "$U")
        ENV=$(runuser -u "$U" -- env XDG_RUNTIME_DIR=/run/user/$UID_ \
              DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$UID_/bus systemctl --user show-environment 2>/dev/null)
        echo "$ENV" | grep -q '^DISPLAY=' && break
    fi
    sleep 5; i=$((i + 1))
done
if [ -z "$U" ]; then
    echo "nobody logged in within 10 minutes"
    exit 0
fi
sleep 10 # let the session settle
echo "session of $U (type $t):"
echo "$ENV" | grep -E '^(DISPLAY|WAYLAND_DISPLAY|XAUTHORITY|XDG_SESSION_TYPE)='
get() { echo "$ENV" | sed -n "s/^$1=//p" | head -1; }
asuser() {
    runuser -u "$U" -- env -i HOME="$(getent passwd "$U" | cut -d: -f6)" PATH=/usr/bin:/bin \
        XDG_RUNTIME_DIR=/run/user/$UID_ DISPLAY="$(get DISPLAY)" XAUTHORITY="$(get XAUTHORITY)" \
        WAYLAND_DISPLAY="$(get WAYLAND_DISPLAY)" DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$UID_/bus "$@"
}
sec "glxinfo -B, Mesa's own order (d3d12 first), NVIDIA adapter"
asuser $NV timeout 60 glxinfo -B 2>&1 | head -40
sec "glxinfo -B, GALLIUM_DRIVER=d3d12, NVIDIA adapter, debug"
asuser $NV GALLIUM_DRIVER=d3d12 $MESADBG timeout 60 glxinfo -B 2>&1 | head -50
sec "eglinfo -B wayland, NVIDIA adapter"
asuser $NV timeout 60 eglinfo -B -p wayland 2>&1 | head -40
sec "glxgears 20 s, NVIDIA adapter (vsync off)"
asuser $NV vblank_mode=0 timeout 20 glxgears -info 2>&1 | grep -E 'GL_RENDERER|GL_VERSION|frames|rror' | head -10
sec "glxgears 20 s, llvmpipe for comparison (vsync off)"
asuser GALLIUM_DRIVER=llvmpipe vblank_mode=0 timeout 20 glxgears -info 2>&1 | grep -E 'GL_RENDERER|frames' | head -10
