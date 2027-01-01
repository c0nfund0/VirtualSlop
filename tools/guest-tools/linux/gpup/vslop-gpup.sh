#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-gpup.sh - the GPU partition (vslop -engine hcs -gpu partition) in a
# Linux guest (docs/HCS_ENGINE.md "Linux guests"). As root:
#
#   vslop-gpup.sh setup    once, under vslop's own engine (it needs the
#                          network): dkms, a compiler, this kernel's headers,
#                          mesa-utils, vulkan-tools, mokutil and openssl from
#                          the distribution; Microsoft's dxgkrnl driver
#                          (fetch-dxgkrnl.sh: pinned, hash-checked) built by
#                          DKMS for this and every later kernel; this script,
#                          vslop-sign-file and vslop-gpup.service installed
#                          and enabled.
#                          Nothing changes under vslop's own engine: the
#                          service runs only in a Hyper-V VM.
#   vslop-gpup.sh boot     run by vslop-gpup.service at every boot in an HCS
#                          VM: the host's module signing (below), what the
#                          host staged in /var/lib/vslop/staged (below),
#                          loads dxgkrnl.
#   vslop-gpup.sh status   what is in place (no change).
#
# Module signing with Secure Boot (docs/HCS_ENGINE.md "Guest state and the
# module signing key"): vslop keeps this VM's module signing key on the host
# (in its TPM when it has one) and has put its certificate into the VM's
# MokList. At boot, vslop-sign-file --cert fetches that certificate from
# the host (Hyper-V socket port 50127) into /var/lib/vslop/mok/vslop-mok.der
# and DKMS is set to sign through the host (/etc/dkms/framework.conf.d/
# vslop.conf: sign_file = vslop-sign-file, which sends only a module's
# digest; mok_signing_key names a placeholder: no private key in the
# guest). dxgkrnl is signed again when its signer is not that key. With no
# signing service (vslop's own engine, Secure Boot off, an older vslop)
# nothing changes; a module built then stays unsigned until the next boot
# under the HCS engine signs it.
#
# The staged folder (filled by the host over the guest channel while the VM
# runs, applied at the next boot):
#   wsl/lib/*               the host's WSL and GPU vendor libraries
#                           (C:\Windows\System32\lxss\lib, C:\Program Files\
#                           WSL\lib) -> /usr/lib/wsl/lib, replaced as a whole
#   wsl/drivers/<package>/  the host's GPU driver store package (NVIDIA:
#                           nv_dispi.inf_amd64_*) -> /usr/lib/wsl/drivers/
#                           <package>, replaced as a whole
#   mok/MOK.der, mok/MOK.priv
#                           (a guest set up by hand, used only when the host
#                           has no signing service, above)
#                           the module signing key the host also wrote into
#                           the VM's MokList (Secure Boot): installed where
#                           Ubuntu's DKMS signs from (/var/lib/shim-signed/
#                           mok, 0600, the old pair kept as *.vslop-prev);
#                           dxgkrnl is signed again when its signer differs;
#                           the delivered private key is shredded
# Files from it end up loaded by every program that uses the GPU and in the
# kernel's trusted keys, so the folder is used only when root owns it and
# nobody else may write to it (made 0700 by setup), and only when it holds
# nothing but plain files and folders owned by root: anything else and
# nothing is applied. Each item is deleted once applied.
#
# Programs choose Mesa's d3d12 driver themselves (README.txt): this sets no
# session-wide GALLIUM_DRIVER.
#
# VSLOP_ROOT (tests only): a folder standing in for /; the programs it runs
# (apt-get, dkms, modprobe, modinfo, mokutil, ...) come from PATH.
set -u
R=${VSLOP_ROOT:-}
here=$(cd "$(dirname "$0")" && pwd)
DXG=dxgkrnl
DXG_VER=6.6.123.2
STAGED="$R/var/lib/vslop/staged"
LIB=/usr/local/lib/vslop-gpup
SIGNER=$LIB/vslop-sign-file
VMOK=/var/lib/vslop/mok

say() { echo "vslop-gpup: $*"; }
die() { say "$*"; exit 1; }
need_root() { [ -n "$R" ] || [ "$(id -u)" = 0 ] || die "run as root (sudo sh $0 $1)"; }

# 0 when the staged folder may be used (see above)
staged_ok() {
    [ -d "$STAGED" ] && [ ! -L "$STAGED" ] || return 1
    own=$(stat -c '%u' "$STAGED") && mode=$(stat -c '%a' "$STAGED") || return 1
    if [ -z "$R" ] && [ "$own" != 0 ]; then say "staged: $STAGED is not root's: nothing applied"; return 1; fi
    case $mode in *[2367]?|*[2367]) say "staged: $STAGED may be written by others ($mode): nothing applied"; return 1 ;; esac
    bad=$(find "$STAGED" -mindepth 1 \( ! -type f ! -type d \) -print 2>/dev/null | head -3)
    [ -z "$bad" ] || { say "staged: links or special files there ($bad ...): nothing applied"; return 1; }
    if [ -z "$R" ]; then
        bad=$(find "$STAGED" -mindepth 1 ! -user 0 -print 2>/dev/null | head -3)
        [ -z "$bad" ] || { say "staged: files not owned by root ($bad ...): nothing applied"; return 1; }
    fi
    return 0
}

apply_wsl() {
    w=0
    if [ -d "$STAGED/wsl/lib" ]; then
        mkdir -p "$R/usr/lib/wsl"
        rm -rf "$R/usr/lib/wsl/lib.vslop-new"
        if cp -R "$STAGED/wsl/lib" "$R/usr/lib/wsl/lib.vslop-new"; then
            rm -rf "$R/usr/lib/wsl/lib"
            mv "$R/usr/lib/wsl/lib.vslop-new" "$R/usr/lib/wsl/lib"
            say "staged: $(find "$R/usr/lib/wsl/lib" -mindepth 1 -maxdepth 1 | wc -l) libraries -> /usr/lib/wsl/lib"
            w=1
        else
            say "staged: wsl/lib could not be applied"
        fi
    fi
    if [ -d "$STAGED/wsl/drivers" ]; then
        mkdir -p "$R/usr/lib/wsl/drivers"
        for d in "$STAGED"/wsl/drivers/*/; do
            [ -d "$d" ] || continue
            n=$(basename "$d")
            case $n in *[!A-Za-z0-9._-]*|.*) say "staged: driver package name '$n' refused"; continue ;; esac
            rm -rf "$R/usr/lib/wsl/drivers/$n"
            cp -R "$d" "$R/usr/lib/wsl/drivers/$n" && say "staged: driver package $n -> /usr/lib/wsl/drivers/$n"
        done
        w=1
    fi
    rm -rf "$R/var/lib/vslop/staged/wsl"
    [ $w = 1 ] || return 0
    chmod -R a+rX,go-w "$R/usr/lib/wsl"
    # programs without an extension (nvidia-smi) stay runnable
    find "$R/usr/lib/wsl" -type f ! -name '*.*' -exec chmod a+x {} + 2>/dev/null
    mkdir -p "$R/etc/ld.so.conf.d"
    echo /usr/lib/wsl/lib > "$R/etc/ld.so.conf.d/ld.wsl.conf"
    [ -n "$R" ] || ldconfig
}

hexs() { tr -d ':\n\t ' | tr a-f A-F | sed 's/^0*//'; }

apply_mok() {
    S="$STAGED/mok"
    M="$R/var/lib/shim-signed/mok"
    if [ -s "$S/MOK.der" ] && [ -s "$S/MOK.priv" ]; then
        chmod 600 "$S/MOK.priv"
        if cmp -s "$S/MOK.der" "$M/MOK.der" && cmp -s "$S/MOK.priv" "$M/MOK.priv"; then
            say "MOK: the host's key is installed already"
        else
            mkdir -p "$M" && chmod 700 "$M"
            for f in MOK.der MOK.priv; do
                [ -e "$M/$f" ] && [ ! -e "$M/$f.vslop-prev" ] && cp -p "$M/$f" "$M/$f.vslop-prev"
            done
            (umask 077 && cp "$S/MOK.priv" "$M/MOK.priv.new") && chmod 600 "$M/MOK.priv.new" &&
                mv "$M/MOK.priv.new" "$M/MOK.priv"
            cp "$S/MOK.der" "$M/MOK.der.new" && chmod 644 "$M/MOK.der.new" && mv "$M/MOK.der.new" "$M/MOK.der"
            say "MOK: installed the host's key into /var/lib/shim-signed/mok (the old pair kept as *.vslop-prev)"
        fi
        shred -u "$S/MOK.priv" 2>/dev/null || rm -f "$S/MOK.priv"
    fi
    rm -rf "$R/var/lib/vslop/staged/mok"
    [ -s "$M/MOK.der" ] || return 0
    resign_dxg "$M/MOK.der"
}

# dxgkrnl signed again (DKMS) when the key certificate $1 names did not sign it
resign_dxg() {
    say "MOK: $(mokutil --test-key "$1" 2>&1 | head -1)"
    want=$(openssl x509 -inform DER -in "$1" -noout -serial 2>/dev/null | sed 's/^serial=//' | hexs)
    ski=$(openssl x509 -inform DER -in "$1" -noout -ext subjectKeyIdentifier 2>/dev/null | tail -n +2 | hexs)
    have=$(modinfo -F sig_key $DXG 2>/dev/null | hexs)
    if [ -n "$want" ] && [ "$want" != "$have" ] && [ "$ski" != "$have" ]; then
        say "MOK: dxgkrnl is signed by key ${have:-none}, not this one: DKMS signs it again"
        dkms build -m $DXG -v $DXG_VER -k "$(uname -r)" --force 2>&1 | tail -3
        dkms install -m $DXG -v $DXG_VER -k "$(uname -r)" --force 2>&1 | tail -3
        say "MOK: dxgkrnl now signed by $(modinfo -F sig_key $DXG 2>&1 | hexs)"
    else
        say "MOK: dxgkrnl is signed with this key"
    fi
}

# the host's module signing service (above): 0 when DKMS now signs through
# it, 1 when it is not there (nothing changed)
apply_signing() {
    [ -x "$R$SIGNER" ] || return 1
    mkdir -p "$R$VMOK" && chmod 755 "$R$VMOK" || return 1
    rm -f "$R$VMOK/vslop-mok.der.new"
    "$R$SIGNER" --cert "$R$VMOK/vslop-mok.der.new" 2>&1
    rc=$?
    if [ $rc != 0 ]; then
        rm -f "$R$VMOK/vslop-mok.der.new"
        if [ $rc = 2 ]; then say "MOK: no module signing service on the host (Secure Boot off, or not vslop's HCS engine)"
        else say "MOK: the host's certificate could not be fetched"; fi
        return 1
    fi
    if cmp -s "$R$VMOK/vslop-mok.der.new" "$R$VMOK/vslop-mok.der"; then rm -f "$R$VMOK/vslop-mok.der.new"
    else
        chmod 644 "$R$VMOK/vslop-mok.der.new"
        mv "$R$VMOK/vslop-mok.der.new" "$R$VMOK/vslop-mok.der" || return 1
        say "MOK: the host's module signing certificate -> $VMOK/vslop-mok.der"
    fi
    if [ ! -s "$R$VMOK/key-is-on-the-host" ]; then
        echo "vslop: this VM's module signing key stays on the host; $SIGNER asks it to sign" > "$R$VMOK/key-is-on-the-host"
        chmod 644 "$R$VMOK/key-is-on-the-host"
    fi
    mkdir -p "$R/etc/dkms/framework.conf.d"
    {
        echo "# vslop-gpup.sh: kernel modules signed by the host (vslop's HCS engine); the key is not in this VM"
        echo "sign_file=\"$SIGNER\""
        echo "mok_certificate=\"$VMOK/vslop-mok.der\""
        echo "mok_signing_key=\"$VMOK/key-is-on-the-host\""
    } > "$R/etc/dkms/framework.conf.d/vslop.conf.new"
    chmod 644 "$R/etc/dkms/framework.conf.d/vslop.conf.new"
    mv "$R/etc/dkms/framework.conf.d/vslop.conf.new" "$R/etc/dkms/framework.conf.d/vslop.conf" || return 1
    resign_dxg "$R$VMOK/vslop-mok.der"
    return 0
}

do_boot() {
    need_root boot
    if [ -z "$R" ] && [ ! -d /sys/bus/vmbus/devices ]; then say "not a Hyper-V VM: nothing to do"; return 0; fi
    ok=0
    if [ -d "$STAGED" ] && staged_ok; then ok=1; fi
    if [ $ok = 1 ]; then apply_wsl; fi
    if apply_signing; then
        if [ -e "$STAGED/mok/MOK.priv" ]; then shred -u "$STAGED/mok/MOK.priv" 2>/dev/null || rm -f "$STAGED/mok/MOK.priv"; fi
        rm -rf "$STAGED/mok"
    elif [ $ok = 1 ]; then
        apply_mok
    fi
    if [ -z "$R" ]; then
        [ -e /dev/dxg ] || modprobe $DXG 2>&1
        if [ -e /dev/dxg ]; then say "/dev/dxg is there (dxgkrnl $(modinfo -F version $DXG 2>/dev/null))"
        else say "no /dev/dxg: the VM has no GPU partition, or dxgkrnl did not load (Secure Boot: is its key in MokList?)"; fi
    fi
    return 0
}

do_setup() {
    need_root setup
    say "kernel $(uname -r)"
    if [ -z "$R" ]; then
        export DEBIAN_FRONTEND=noninteractive
        apt-get update || die "apt-get update failed (setup needs the network: run it under vslop's own engine)"
        apt-get install -y dkms build-essential "linux-headers-$(uname -r)" mesa-utils \
            vulkan-tools mokutil openssl curl python3 ||
            die "apt-get failed (setup needs the network: run it under vslop's own engine)"
    fi
    src="$R/var/lib/vslop/dxgkrnl-src"
    mkdir -p "$R/var/lib/vslop" && chmod 700 "$R/var/lib/vslop"
    rm -rf "$R/var/lib/vslop/dxgkrnl-src"
    mkdir "$src" || die "cannot make $src"
    sh "$here/fetch-dxgkrnl.sh" "$src" >/dev/null || die "fetching dxgkrnl failed"
    dkms remove "$DXG/$DXG_VER" --all >/dev/null 2>&1
    rm -rf "$R/usr/src/dxgkrnl-6.6.123.2"
    mkdir -p "$R/usr/src" || die "cannot make $R/usr/src"
    cp -R "$src/$DXG-$DXG_VER" "$R/usr/src/$DXG-$DXG_VER" || die "cannot copy the source"
    rm -rf "$R/var/lib/vslop/dxgkrnl-src"
    dkms add "$DXG/$DXG_VER" || die "dkms add failed"
    dkms build "$DXG/$DXG_VER" -k "$(uname -r)" || die "dkms build failed (see /var/lib/dkms/$DXG/$DXG_VER/build/make.log)"
    dkms install "$DXG/$DXG_VER" -k "$(uname -r)" || die "dkms install failed"
    mkdir -p "$R$LIB" "$R/etc/systemd/system"
    cp "$here/vslop-gpup.sh" "$R$LIB/vslop-gpup.sh" && chmod 755 "$R$LIB/vslop-gpup.sh"
    cp "$here/vslop-sign-file" "$R$SIGNER" && chmod 755 "$R$SIGNER"
    cp "$here/vslop-gpup.service" "$R/etc/systemd/system/vslop-gpup.service" &&
        chmod 644 "$R/etc/systemd/system/vslop-gpup.service"
    mkdir -p "$STAGED" && chmod 700 "$STAGED"
    if [ -z "$R" ]; then
        systemctl daemon-reload || die "systemctl daemon-reload failed"
        systemctl enable vslop-gpup.service || die "could not enable vslop-gpup.service"
    fi
    say "done. Shut down; started with -engine hcs -gpu partition the guest has /dev/dxg (with Secure Boot, vslop puts the signing key into its MokList)"
}

do_status() {
    say "dxgkrnl: $(modinfo -F version $DXG 2>/dev/null || echo 'not built') (signer: $(modinfo -F signer $DXG 2>/dev/null || echo -))"
    say "/dev/dxg: $([ -e "$R/dev/dxg" ] && echo yes || echo no)"
    say "Secure Boot: $(mokutil --sb-state 2>/dev/null | head -1)"
    say "/usr/lib/wsl/lib: $(find "$R/usr/lib/wsl/lib" -mindepth 1 -maxdepth 1 2>/dev/null | wc -l) files; drivers: $(find "$R/usr/lib/wsl/drivers" -mindepth 1 -maxdepth 1 -exec basename {} \; 2>/dev/null | tr '\n' ' ')"
    say "module signing: $(if [ -s "$R/etc/dkms/framework.conf.d/vslop.conf" ]; then echo "through the host ($SIGNER)"; else echo "DKMS's own key"; fi)"
    say "boot service: $([ -e "$R/etc/systemd/system/vslop-gpup.service" ] && echo installed || echo 'not installed (vslop-gpup.sh setup)')"
}

case ${1:-} in
    setup) do_setup ;;
    boot) do_boot ;;
    status) do_status ;;
    *) echo "usage: vslop-gpup.sh setup | boot | status"; exit 2 ;;
esac
