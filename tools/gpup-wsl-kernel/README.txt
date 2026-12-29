GPU-PV dump kernel for WSL2 (vslop, docs/GPUP_PLAN.md)
=======================================================

What this is
------------
bzImage-dxgdump is Linux built from Microsoft's own public WSL2 kernel
source (github.com/microsoft/WSL2-Linux-Kernel, branch linux-msft-wsl-6.6.y,
GPL-2.0), with Microsoft's WSL config (Microsoft/config-wsl), plus one small
trace patch (dxgdump.patch / dxgdump.py, next to this file). The patch
changes nothing in how the GPU driver (dxgkrnl) works; it only prints to
the kernel log what Windows answers: the VMBus offers of the GPU channels,
the GPU's DXGK config area, and a hex dump of each message and reply
(OPENADAPTER, GETINTERNALADAPTERINFO, QUERYADAPTERINFO, ...). vslop
compares those bytes with its own answers.

WSL1 distros (for example podman's) do not use a Linux kernel at all: this
setting does not affect them. It applies to WSL2 distros only, and is
undone by removing the kernel line (step 6).

Steps
-----
1. Enable WSL2 (Virtual Machine Platform), in an admin PowerShell:
     wsl.exe --install --no-distribution
   then reboot.
2. Install Ubuntu:
     wsl --install -d Ubuntu
   (set a user name and password when asked; then type exit)
3. Copy bzImage-dxgdump to C:\vslop-wsl\bzImage-dxgdump
4. Put the lines of wslconfig.txt in %UserProfile%\.wslconfig
   (create the file if it is not there; if it has a [wsl2] section,
   add the two lines under it).
5. In PowerShell:
     wsl --shutdown
     wsl -d Ubuntu
   In Ubuntu:
     uname -r          (should end in -microsoft-standard-WSL2+)
     sudo dmesg > /mnt/c/<the share folder>/vslop-test/wsl-kernel/dxgdump.txt
   Optional second run with interface version 44 (as Windows guests use):
   change the kernelCommandLine line to
     kernelCommandLine=log_buf_len=16M dxgkrnl.dump=400 dxgkrnl.dump_ifver=44
   then wsl --shutdown, wsl -d Ubuntu, and save dmesg as dxgdump44.txt.
   (With 44 the GPU in WSL may not work in that session; it is only for
   the dump.)
6. Back to Microsoft's kernel: delete the kernel= and kernelCommandLine=
   lines from %UserProfile%\.wslconfig, then wsl --shutdown.

Submission dump (bzImage-dxgdump2, the same patch plus dump_sel/dump_sum)
-----------------------------------------------------------------------
Shows the GPU submissions WSL2's dxgkrnl sends to the real Hyper-V host
(which accepts them): each one's private data size, and each
CREATECONTEXTVIRTUAL with its private data and the host's reply, to
compare with what vslop's Windows guest sends.

1. Copy bzImage-dxgdump2 to C:\vslop-wsl\bzImage-dxgdump2
2. Put the lines of wslconfig-submit.txt in %UserProfile%\.wslconfig
   (in place of an earlier kernel= / kernelCommandLine= pair).
3. PowerShell: wsl --shutdown ; then wsl -d Ubuntu
4. In Ubuntu (once: sudo apt install mesa-utils vulkan-tools):
     sh /mnt/c/<the share folder>/vslop-test/wsl-kernel/wsl-gpu-test.sh
   It turns the dumps on just before the GPU work (it asks for the sudo
   password), runs a few seconds of OpenGL and Vulkan, and writes
   dxgdump-submit.txt next to itself.
Knobs (also under /sys/module/dxgkrnl/parameters/, writable as root):
  dxgkrnl.dump_sel=1  dump only CREATECONTEXTVIRTUAL, SUBMITCOMMAND,
                      CREATEHWQUEUE, SUBMITCOMMANDTOHWQUEUE, whole
  dxgkrnl.dump=N      hex dumps left (0 at boot, the script sets 400)
  dxgkrnl.dump_sum=N  one-line summaries left (default 5000)
Back to Microsoft's kernel: step 6 above.
