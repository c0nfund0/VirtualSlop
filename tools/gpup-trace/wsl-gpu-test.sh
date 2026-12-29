#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop GPU-P comparison: a few seconds of GPU work in WSL2 (which uses
# Hyper-V's own GPU-P path). Run inside WSL: sh wsl-gpu-test.sh
# Needs: sudo apt install mesa-utils vulkan-tools
# With the dxgdump2 kernel (tools/gpup-wsl-kernel/README.txt) it turns
# the submission dumps on first and saves the kernel log next to itself
# as dxgdump-submit.txt. With another kernel it only renders (for the
# host ETW trace: trace-start.cmd wsl2).
here=$(cd "$(dirname "$0")" && pwd)
P=/sys/module/dxgkrnl/parameters
dump=0
if [ -e $P/dump_sel ]; then
  echo "== dxgdump2 kernel ($(uname -r)): turning submission dumps on"
  echo 1 | sudo tee $P/dump_sel >/dev/null && echo 5000 | sudo tee $P/dump_sum >/dev/null &&
    echo 400 | sudo tee $P/dump >/dev/null && dump=1
fi
echo "== OpenGL (Mesa d3d12 on the host GPU)"
if command -v glxinfo >/dev/null; then glxinfo -B 2>/dev/null | grep -E "OpenGL renderer|OpenGL version"; else echo "glxinfo missing (mesa-utils)"; fi
echo "== Vulkan (Mesa dozen on the host GPU)"
if command -v vulkaninfo >/dev/null; then vulkaninfo --summary 2>/dev/null | grep -E "deviceName|driverName" | head -4; else echo "vulkaninfo missing (vulkan-tools)"; fi
echo "== rendering for 8 seconds each"
if command -v glxgears >/dev/null; then timeout 8 glxgears -info 2>&1 | grep -E "GL_RENDERER|frames in" | head -4; fi
if command -v vkcube >/dev/null; then timeout 8 vkcube >/dev/null 2>&1; echo "vkcube ran (exit $?, 124 = stopped after 8 s)"; fi
if [ $dump = 1 ]; then
  echo 0 | sudo tee $P/dump >/dev/null
  sudo dmesg > "$here/dxgdump-submit.txt"
  echo "wrote $here/dxgdump-submit.txt: $(grep -c 'dxgdump: SUBMIT' "$here/dxgdump-submit.txt") submissions, $(grep -c 'dxgdump: CREATECONTEXTVIRTUAL' "$here/dxgdump-submit.txt") contexts"
fi
echo "done (for the host ETW trace: now trace-stop.cmd wsl2)"
