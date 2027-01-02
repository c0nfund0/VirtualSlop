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
sec() { echo; echo "== $*"; }
GEN=/usr/lib/systemd/user-environment-generators/90-vslop-d3d12
# Switches from the host's --in folder, at boot only (not in "desktop").
if [ "${1:-}" != desktop ]; then
    # newer units and helpers (take effect at the next boot)
    up() { # up SRC-NAME DEST MODE
        if [ -s "$IN/$1" ] && ! cmp -s "$IN/$1" "$2"; then
            install -D -m "$3" "$IN/$1" "$2" && echo "updated $2 from the host"
            return 0
        fi
        return 1
    }
    r=0
    up vslop-gpup.service /etc/systemd/system/vslop-gpup.service 0644 && r=1
    up vslop-gpup-early.service /etc/systemd/system/vslop-gpup-early.service 0644 && r=1
    up vslop-gpup-early.sh "$D/vslop-gpup-early.sh" 0644
    up vslop-hv.py "$D/vslop-hv.py" 0644
    if [ $r = 1 ]; then
        systemctl daemon-reload
        [ -e /etc/systemd/system/vslop-gpup-early.service ] && systemctl enable vslop-gpup-early.service 2>&1
    fi

    # d3d12-env-off: removes a session-wide d3d12 setting (6.6; the owner
    # chose none for now); vslop-gpup-early.service applies it before the
    # login screen from the next boot on
    SH1=/etc/systemd/user/org.gnome.Shell@wayland.service.d/vslop-d3d12.conf
    SH2=/etc/systemd/user/org.gnome.Shell@x11.service.d/vslop-d3d12.conf
    if [ -e "$IN/d3d12-env-off" ]; then
        if [ -e "$GEN" ] || [ -e "$SH1" ]; then
            rm -f "$GEN" "$SH1" "$SH2"
            echo "removed the session-wide d3d12 setting"
            # the login screen may hang on it (version 1): restart it when
            # nobody is logged in
            if ! loginctl list-sessions --no-legend 2>/dev/null | awk '{print $1}' | while read -r id; do
                    [ "$(loginctl show-session "$id" -p Class --value)" = user ] && echo y; done | grep -q y; then
                systemctl restart display-manager.service 2>&1 && echo "restarted the login screen"
            fi
        fi
    fi

    # Secure Boot with the host's key (6.9): vmgs-mok keygen made MOK.der
    # and MOK.priv, vmgs-mok add put MOK.der into shim's MokList in the
    # guest state. DKMS signs with this pair from now on; dxgkrnl, still
    # signed with the old key, is signed again and loaded in this boot.
    M=/var/lib/shim-signed/mok
    chmod 700 "$IN" 2>/dev/null
    if [ -s "$IN/MOK.der" ] && [ -s "$IN/MOK.priv" ]; then
        chmod 600 "$IN/MOK.priv"
        if cmp -s "$IN/MOK.der" "$M/MOK.der" && cmp -s "$IN/MOK.priv" "$M/MOK.priv"; then
            echo "MOK: the host's key is installed already"
        else
            mkdir -p "$M"
            for f in MOK.der MOK.priv; do
                [ -e "$M/$f" ] && [ ! -e "$M/$f.vslop-prev" ] && cp -p "$M/$f" "$M/$f.vslop-prev"
            done
            install -m 0600 -o root -g root "$IN/MOK.priv" "$M/MOK.priv"
            install -m 0644 -o root -g root "$IN/MOK.der" "$M/MOK.der"
            echo "MOK: installed the host's key into $M (the old pair kept as *.vslop-prev)"
        fi
        shred -u "$IN/MOK.priv" 2>/dev/null || rm -f "$IN/MOK.priv"
        echo "MOK: $(mokutil --test-key "$M/MOK.der" 2>&1 | head -1)"
        hexs() { tr -d ':\n\t ' | tr a-f A-F | sed 's/^0*//'; }
        want=$(openssl x509 -inform DER -in "$M/MOK.der" -noout -serial 2>/dev/null | sed 's/^serial=//' | hexs)
        have=$(modinfo -F sig_key dxgkrnl 2>/dev/null | hexs)
        ski=$(openssl x509 -inform DER -in "$M/MOK.der" -noout -ext subjectKeyIdentifier 2>/dev/null | tail -n +2 | hexs)
        if [ -n "$want" ] && [ "$want" != "$have" ] && [ "$ski" != "$have" ]; then
            V=$(sed -n 's/^PACKAGE_VERSION="\{0,1\}\([^"]*\)"\{0,1\}$/\1/p' /usr/src/dxgkrnl-*/dkms.conf 2>/dev/null | tail -1)
            echo "MOK: dxgkrnl is signed by key ${have:-none}, not $want: DKMS signs it again (dxgkrnl $V)"
            dkms build -m dxgkrnl -v "$V" -k "$(uname -r)" --force 2>&1 | tail -5
            dkms install -m dxgkrnl -v "$V" -k "$(uname -r)" --force 2>&1 | tail -5
            echo "MOK: dxgkrnl now signed by $(modinfo -F sig_key dxgkrnl 2>&1 | hexs)"
        else
            echo "MOK: dxgkrnl is signed with this key"
        fi
    fi

    # Secure Boot with the host TPM's key (6.10): vmgs-mok tpm-keygen made
    # the key inside the host's TPM and MOK-TPM.der, its certificate, and
    # vmgs-mok add put that into MokList. No private key comes here: DKMS
    # signs through vslop-sign-file, which asks the host over HvSocket
    # (the probe's --sign-key). dxgkrnl is signed again and loaded now.
    if [ -s "$IN/MOK-TPM.der" ]; then
        T=/var/lib/vslop/mok
        mkdir -p "$T" && chmod 755 "$T"
        if ! cmp -s "$IN/MOK-TPM.der" "$T/MOK-TPM.der"; then
            install -m 0644 -o root -g root "$IN/MOK-TPM.der" "$T/MOK-TPM.der"
            echo "MOK: installed the host TPM key's certificate into $T"
        fi
        # DKMS wants a key file to exist (else it makes one): a placeholder
        echo "not a key: this VM's module signing key is in the host's TPM (VirtualSlop)" > "$T/host-tpm.key"
        chmod 0644 "$T/host-tpm.key"
        cat > /usr/local/sbin/vslop-sign-file.tmp <<'EOS'
#!/bin/sh
# kernel sign-file arguments; the host's TPM signs (docs/GPUP_PLAN.md 6.10)
exec python3 -I /usr/local/lib/vslop-gpup/vslop-hv.py sign-file "$@"
EOS
        chmod 0755 /usr/local/sbin/vslop-sign-file.tmp && mv -f /usr/local/sbin/vslop-sign-file.tmp /usr/local/sbin/vslop-sign-file
        mkdir -p /etc/dkms/framework.conf.d
        printf '%s\n' "# VirtualSlop: modules are signed by the host's TPM key (docs/GPUP_PLAN.md 6.10)" \
            'sign_file="/usr/local/sbin/vslop-sign-file"' \
            "mok_signing_key=\"$T/host-tpm.key\"" \
            "mok_certificate=\"$T/MOK-TPM.der\"" > /etc/dkms/framework.conf.d/vslop-host-sign.conf
        echo "MOK: DKMS signs through the host (dkms $(dkms --version 2>/dev/null | sed 's/^dkms-*//'))"
        echo "MOK: $(mokutil --test-key "$T/MOK-TPM.der" 2>&1 | head -1)"
        echo "MOK: kernel keyrings: $(grep -i 'VirtualSlop' /proc/keys 2>/dev/null | sed 's/.*asymmetri[c]*: *//' | tr '\n' ';')"
        hexs() { tr -d ':\n\t ' | tr a-f A-F | sed 's/^0*//'; }
        want=$(openssl x509 -inform DER -in "$T/MOK-TPM.der" -noout -serial 2>/dev/null | sed 's/^serial=//' | hexs)
        have=$(modinfo -F sig_key dxgkrnl 2>/dev/null | hexs)
        if [ -n "$want" ] && [ "$want" != "$have" ]; then
            V=$(sed -n 's/^PACKAGE_VERSION="\{0,1\}\([^"]*\)"\{0,1\}$/\1/p' /usr/src/dxgkrnl-*/dkms.conf 2>/dev/null | tail -1)
            echo "MOK: dxgkrnl is signed by key ${have:-none}, not the TPM key $want: DKMS signs it again (dxgkrnl $V)"
            dkms build -m dxgkrnl -v "$V" -k "$(uname -r)" --force 2>&1 | grep -i -E 'sign|key|certificate|error|fail' | head -12
            dkms install -m dxgkrnl -v "$V" -k "$(uname -r)" --force 2>&1 | tail -3
            echo "MOK: dxgkrnl now signed by $(modinfo -F sig_key dxgkrnl 2>&1 | hexs), signer $(modinfo -F signer dxgkrnl 2>&1)"
            # the copy of the u5 state still trusts the older key, which may
            # have loaded dxgkrnl already: load the new file now, when unused
            if lsmod | awk '$1 == "dxgkrnl" && $3 == 0 { f = 1 } END { exit !f }'; then
                modprobe -r dxgkrnl 2>&1 && echo "MOK: unloaded the older dxgkrnl"
            fi
            [ -e /sys/module/dxgkrnl ] || { modprobe dxgkrnl 2>&1 && echo "MOK: loaded the TPM-signed dxgkrnl"; }
        else
            echo "MOK: dxgkrnl is signed with the TPM key"
        fi
    fi

    # Secure Boot: enroll the DKMS key with shim (vslop-mok-on, with
    # vslop-mok.sh; hcs-u3.cmd adds it); restarts the guest once
    if [ -s "$IN/vslop-mok-on" ] && [ -s "$IN/vslop-mok.sh" ] && [ ! -s "$IN/MOK.der" ]; then
        if [ -s "$IN/vslop-mok-auto" ]; then sh "$IN/vslop-mok.sh" auto 2>&1
        else sh "$IN/vslop-mok.sh" 2>&1; fi
    fi

    # the VSlop boot splash: vslop-logo-on (with vslop-logo.sh, from
    # tools/guest-tools/linux, and vslop-logo.png) or vslop-logo-off; from
    # the next boot
    TH=/usr/share/plymouth/themes
    if [ -e "$IN/vslop-logo-off" ] && [ -e "$TH/vslop/vslop.plymouth" ] && [ -s "$IN/vslop-logo.sh" ]; then
        sh "$IN/vslop-logo.sh" off 2>&1
    elif [ -s "$IN/vslop-logo-on" ] && [ -s "$IN/vslop-logo.sh" ] && [ -s "$IN/vslop-logo.png" ] &&
         ! cmp -s "$IN/vslop-logo.png" "$TH/vslop/header-image.png"; then
        sh "$IN/vslop-logo.sh" on "$IN/vslop-logo.png" --force 2>&1
    fi
fi
W=/usr/lib/wsl/lib
if [ "${1:-}" != desktop ]; then
sec system
uname -a
grep -E '^(PRETTY_NAME|VERSION_ID)=' /etc/os-release
nproc; free -m | head -2
echo "module signing: $(grep -h -E '^CONFIG_(MODULE_SIG_HASH|CRYPTO_ECDSA|MODULE_SIG_KEY_TYPE_ECDSA)=' /boot/config-$(uname -r) 2>/dev/null | tr '\n' ' ')"
sec "TPM (6.11)"
ls -l /dev/tpm* 2>&1 | head -4
cat /sys/class/tpm/tpm0/tpm_version_major 2>/dev/null | sed 's/^/TPM version major: /'
cat /sys/class/tpm/tpm0/device/description 2>/dev/null
dmesg | grep -i -E 'tpm' | head -8
# TPM2_ReadClock: resetCount goes up by one per boot when the vTPM's state
# is kept (in the .vmgs); back to a small number when it was lost
for t in /dev/tpmrm0 /dev/tpm0; do
    [ -c "$t" ] || continue
    timeout 10 python3 -I -c '
import os, struct, sys
fd = os.open(sys.argv[1], os.O_RDWR)
os.write(fd, struct.pack(">HII", 0x8001, 10, 0x181))
r = os.read(fd, 4096)
tag, size, rc = struct.unpack(">HII", r[:10])
if rc or len(r) < 35:
    print("TPM2_ReadClock: response code 0x%x" % rc)
else:
    t, clock, reset, restart, safe = struct.unpack(">QQIIB", r[10:35])
    print("TPM2_ReadClock: clock %d ms, resetCount %d, restartCount %d, safe %d" % (clock, reset, restart, safe))
' "$t" 2>&1
    break
done
sec "dxgkrnl"
mokutil --sb-state 2>&1 | head -1; echo "signer: $(modinfo -F signer dxgkrnl 2>&1)"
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
sec "eglinfo gbm on /dev/dri/card0 (the path gnome-shell takes), d3d12 on the NVIDIA adapter"
env $NV GALLIUM_DRIVER=d3d12 timeout 30 eglinfo -B -p gbm 2>&1 | head -30; echo "exit $? (124: hung, killed after 30 s)"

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
D3D="GALLIUM_DRIVER=d3d12 $NV"
sec "session-wide d3d12 setting"
ls -l "$GEN" 2>&1
echo "$ENV" | grep -E '^(GALLIUM_DRIVER|MESA_D3D12_DEFAULT_ADAPTER_NAME)=' || echo "not set in the session"
sec "gnome-shell: which Mesa back end it has loaded"
GS=$(pgrep -u "$U" -x gnome-shell | head -1)
if [ -n "$GS" ]; then
    tr '\0' '\n' < /proc/$GS/environ | grep -E '^(GALLIUM_DRIVER|MESA_D3D12|LIBGL)' || echo "no Mesa variables in its environment"
    grep -o -E '[^/ ]*(libLLVM|libd3d12|libdxcore|libgallium|dri/[a-z_]*)[^ ]*' /proc/$GS/maps | sort -u
    echo "(libLLVM mapped: llvmpipe; libd3d12/libdxcore mapped: d3d12)"
fi
sec "glxinfo -B, d3d12 on the NVIDIA adapter"
asuser $D3D timeout 60 glxinfo -B 2>&1 | grep -E 'renderer|Device|Accelerated|Video memory|version string' | head -12
for m in "d3d12:$D3D" "llvmpipe:GALLIUM_DRIVER=llvmpipe"; do
    name=${m%%:*}; vars=${m#*:}
    sec "glxgears 20 s windowed, $name (vsync off)"
    asuser $vars vblank_mode=0 timeout 20 glxgears -info 2>&1 | grep -E 'GL_RENDERER|frames|rror' | head -8
    sec "glxgears 20 s fullscreen, $name (vsync off)"
    asuser $vars vblank_mode=0 timeout 20 glxgears -fullscreen 2>&1 | grep -E 'frames|rror' | head -8
done
sec "eglinfo -B wayland, d3d12 on the NVIDIA adapter (GTK4 apps take this path)"
asuser $D3D timeout 30 eglinfo -B -p wayland 2>&1 | head -30; echo "exit $? (124: hung)"
if command -v es2gears_wayland >/dev/null; then
    sec "es2gears_wayland 15 s, d3d12"
    asuser $D3D vblank_mode=0 timeout 15 es2gears_wayland 2>&1 | grep -E 'GL_RENDERER|frames|rror' | head -8
fi
if command -v es2gears_x11 >/dev/null; then
    sec "es2gears_x11 15 s, d3d12 (vsync off)"
    asuser $D3D vblank_mode=0 timeout 15 es2gears_x11 2>&1 | grep -E 'GL_RENDERER|frames|rror' | head -8
fi
