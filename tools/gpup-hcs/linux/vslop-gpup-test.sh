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
ls /dev/dri 2>&1
dpkg-query -W -f='${Package} ${Version}\n' libgl1-mesa-dri mesa-vulkan-drivers 2>&1
if command -v eglinfo >/dev/null; then
    # surfaceless needs a render node unless forced to the software path,
    # where Mesa's sw screen takes d3d12 first when it can load libd3d12.so
    echo "-- eglinfo surfaceless, software path, d3d12"
    LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=d3d12 EGL_LOG_LEVEL=info timeout 60 \
        eglinfo -B -p surfaceless 2>&1 | head -30
fi

# Step 3 (docs/GPUP_PLAN.md 6.3): OpenGL in the desktop session. Waits up
# to 15 minutes for someone to log in on the live window, then runs
# glxinfo, eglinfo and glxgears as that user in the session (glxgears
# shows on the desktop for 20 s each).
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
sec "glxinfo -B (Mesa's own choice)"
asuser timeout 60 glxinfo -B 2>&1 | head -30
sec "glxinfo -B with GALLIUM_DRIVER=d3d12, LIBGL_DEBUG=verbose"
asuser GALLIUM_DRIVER=d3d12 LIBGL_DEBUG=verbose timeout 60 glxinfo -B 2>&1 | head -40
sec "eglinfo -B wayland"
asuser timeout 60 eglinfo -B -p wayland 2>&1 | head -30
sec "glxgears 20 s (Mesa's own choice, vsync off)"
asuser vblank_mode=0 timeout 20 glxgears -info 2>&1 | grep -E 'GL_RENDERER|GL_VERSION|frames' | head -10
sec "glxgears 20 s with GALLIUM_DRIVER=d3d12 (vsync off)"
asuser GALLIUM_DRIVER=d3d12 vblank_mode=0 timeout 20 glxgears -info 2>&1 | grep -E 'GL_RENDERER|GL_VERSION|frames' | head -10
sec "glxgears 20 s on llvmpipe for comparison"
asuser GALLIUM_DRIVER=llvmpipe vblank_mode=0 timeout 20 glxgears -info 2>&1 | grep -E 'GL_RENDERER|frames' | head -10
