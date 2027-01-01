#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-mok.sh (docs/GPUP_PLAN.md 6.7) - for Secure Boot in the HCS VM:
# dxgkrnl is signed by DKMS with this guest's own key (MOK,
# /var/lib/shim-signed/mok/MOK.der); the kernel loads it under Secure Boot
# only once that key is in shim's MokList. This asks shim to enroll it
# (mokutil --import, one-time password "vslopvslop") and restarts the
# guest: shim's MokManager then shows in the live window, where the owner
# picks Enroll MOK, Continue, Yes, types the password, and Reboot. The
# MokList lives in the VM's UEFI variables, so the run needs a kept guest
# state file (hcs-u3.cmd: --guest-state) to keep it for later runs.
# Does nothing when the key is enrolled already or a request is pending.
# vslop-mok.sh auto (6.8): a random one-time password instead, sent to the
# host ("mok-request" over HvSocket), which answers MokManager on COM1 by
# itself (gpup_hcs_probe --auto-mok --uefi-console com1).
K=/var/lib/shim-signed/mok/MOK.der
PW=vslopvslop
AUTO=0
if [ "${1:-}" = auto ]; then
    AUTO=1
    PW=$(tr -dc 'a-z0-9' < /dev/urandom | head -c 12)
fi
echo "vslop-mok: $(mokutil --sb-state 2>&1 | head -1)"
echo "vslop-mok: dxgkrnl signer: $(modinfo -F signer dxgkrnl 2>&1)"
[ -s "$K" ] || { echo "vslop-mok: no $K"; exit 3; }
t=$(mokutil --test-key "$K" 2>&1)
echo "vslop-mok: $t"
case "$t" in *"already enrolled"*) exit 0 ;; esac
if mokutil --list-new 2>/dev/null | grep -q .; then
    if [ $AUTO = 0 ]; then
        echo "vslop-mok: an enrollment is pending already: restart the guest to see MokManager"
        exit 0
    fi
    # auto: the host knows only a password sent in this run: ask again
    echo "vslop-mok: an older request is pending: revoked, asking again"
    mokutil --revoke-import 2>&1
fi
printf '%s\n%s\n' "$PW" "$PW" | mokutil --import "$K" 2>&1
if mokutil --list-new 2>/dev/null | grep -q . && [ $AUTO = 1 ]; then
    f=/var/lib/vslop-gpup/mok-request
    umask 077
    printf '%s' "$PW" > "$f"
    if python3 -I /usr/local/lib/vslop-gpup/vslop-hv.py send mok-request "$f"; then
        echo "vslop-mok: REQUESTED, the host answers MokManager itself; restarting in 5 s"
        rm -f "$f"; sync
        (sleep 5; systemctl reboot) >/dev/null 2>&1 &
    else
        rm -f "$f"
        echo "vslop-mok: the host did not take the request; mokutil --revoke-import"
        mokutil --revoke-import 2>&1
    fi
elif mokutil --list-new 2>/dev/null | grep -q .; then
    echo "vslop-mok: REQUESTED. The guest restarts in 20 s; in the live window shim's"
    echo "vslop-mok: MokManager (blue) asks: Enroll MOK > Continue > Yes > password $PW > Reboot"
    sync
    (sleep 20; systemctl reboot) >/dev/null 2>&1 &
else
    echo "vslop-mok: mokutil --import did not leave a request"
fi
