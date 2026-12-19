#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The TPM's physical presence / memory clear _DSM (src/dev/tpm_ppi.asl):
#  1. src/dev/tpm_ppi_aml.h is what iasl makes of the .asl today
#     (tools/make_tpm_ppi.py), so the two cannot drift apart;
#  2. acpiexec runs the _DSM the way an OS calls it, against a DSDT that
#     fills the PPI area as the firmware would (tests/tpm_ppi_test.asl):
#     every function's answer and what it leaves in the area.
# Needs ACPICA's iasl and acpiexec: on PATH, or unpacked into
# build/acpica (cd build/acpica && apt-get download acpica-tools &&
# dpkg-deb -x acpica-tools_*.deb x); skips without them.
set -e
cd "$(dirname "$0")/.."
B=build/ppi
mkdir -p $B
IASL=$(command -v iasl || true); AEXEC=$(command -v acpiexec || true)
[ -n "$IASL" ] || IASL=build/acpica/x/usr/bin/iasl
[ -n "$AEXEC" ] || AEXEC=build/acpica/x/usr/bin/acpiexec
if [ ! -x "$IASL" ] || [ ! -x "$AEXEC" ]; then
    echo "SKIP: TPM PPI _DSM test (needs ACPICA's iasl and acpiexec; see the top of $0)"; exit 0
fi
python3 tools/make_tpm_ppi.py "$IASL" - >$B/tpm_ppi_aml.h
cmp -s $B/tpm_ppi_aml.h src/dev/tpm_ppi_aml.h ||
    { diff $B/tpm_ppi_aml.h src/dev/tpm_ppi_aml.h | head; echo "FAIL: src/dev/tpm_ppi_aml.h is not src/dev/tpm_ppi.asl compiled (run tools/make_tpm_ppi.py)"; exit 1; }
"$IASL" -p $B/tpm_ppi src/dev/tpm_ppi.asl >$B/iasl.log 2>&1 && "$IASL" -p $B/test tests/tpm_ppi_test.asl >>$B/iasl.log 2>&1 ||
    { cat $B/iasl.log; echo "FAIL: iasl"; exit 1; }
"$AEXEC" -b 'execute \TST_' $B/test.aml $B/tpm_ppi.aml >$B/acpiexec.log 2>&1 || true
R=$(grep -A1 'returned object' $B/acpiexec.log | sed -n 's/.*\[Integer\] = //p')
[ "$R" = 0000000000000000 ] ||
    { tail -20 $B/acpiexec.log; echo "FAIL: TPM PPI _DSM: check $R of tests/tpm_ppi_test.asl's TST_ failed"; exit 1; }
echo "PASS: TPM PPI _DSM: the header matches src/dev/tpm_ppi.asl; acpiexec ($("$AEXEC" -v 2>/dev/null | grep -o 'version [0-9]*' | head -1)) runs 25 checks of PPI 1.3 and memory clear"
