#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# tools/vslop_mgr.py, the host's instance manager, on Linux: a real manager
# process over TCP, driven by tools/vslop_mgrctl.py's code, against a fake
# vslop (tests/mgr_fake_vslop.py) and build/vslop. Uploads, starts, stops,
# path escapes, forbidden options, nohost, protected and shared disks,
# tokens, garbage input. Python's development mode (-X dev) on.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/mgr-test
python3 -X dev tests/test_mgr.py >build/mgr-test.log 2>&1 || { cat build/mgr-test.log; echo "FAIL: vslop_mgr.py"; exit 1; }
echo "PASS: vslop_mgr.py: $(tail -n 1 build/mgr-test.log)"
