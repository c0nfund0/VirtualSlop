<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Can WHP map the host GPU driver's memory into a guest?

This is the experiment from docs/WIN3D_STUDY.md (branch `study/win3d`, "the
deciding unknown"). Venus (Vulkan through virtio-gpu) needs host-visible
GPU memory in the guest's physical address space. That memory is what
`vkMapMemory` returns, and it would be mapped as a blob in the device's
host-visible memory region. On KVM the region is a memslot over that
pointer; on WHP it would be `WHvMapGpaRange` (or `WHvMapGpaRange2`). If WHP
refuses the mapping, or maps it but guest accesses do not reach the GPU
memory coherently, Venus on a Windows host needs a copy path (slow) or
cannot work. A host kernel driver is not an option (owner's rule).

**State: written and built, not yet run on Windows.** Here it only
compiled: MinGW-w64 and Linux gcc, both also checked against the real
Vulkan header. No WHP or Windows GPU was available. The owner has asked for
no test runs on the development machine yet, so the Linux/KVM build has not
run either.

## What the program does

`tools/probe/whp_gpu_map.c` is one file with no dependencies. It loads
`vulkan-1.dll` and `WinHvPlatform.dll` from System32 when it runs.

1. It creates a Vulkan instance and device on the GPU: the first discrete
   GPU, or the one chosen with `-gpu N`. It prints every device, every
   memory heap and every memory type.
2. For every HOST_VISIBLE memory type it allocates 2 MB and maps it with
   `vkMapMemory`. On Windows it also does the following:
   - It makes a second allocation of the same type, mapped with
     `WHvMapGpaRange2` and this process's own handle (when this Windows
     offers that function).
   - It makes a third allocation as an exportable allocation
     (`VK_KHR_external_memory_win32`, opaque Win32 handle). It maps that one
     with `vkMapMemory` too, and also tries `MapViewOfFile` on the exported
     handle.
   - VirtualAlloc memory is the control, mapped both ways.
3. It creates a WHP partition with one vCPU and 64 KB of RAM. Each 2 MB
   pointer is mapped at its own guest address (from 256 MB, one every
   4 MB). The exact HRESULT is printed.
4. A 32-bit guest of 146 bytes (`tools/probe/whp_gpu_map_guest.S`) runs
   once for each mapping. It:
   - copies what the host CPU wrote (**g<cpu**),
   - writes its own pattern, which the host CPU reads (**cpu<g**) and the
     GPU copies out with `vkCmdCopyBuffer` (**gpu<g**),
   - reads again after the host CPU (**g<cpu2**) and the GPU (**g<gpu**)
     have written new data,
   - writes 1 MB twice and reads it twice. Every byte is checked (**1MB**),
     and the second pass is timed (**wr/rd MB/s**).
5. **Paging.** On a discrete GPU it then allocates device-local memory equal
   to 1.25 times the GPU's own memory, in 256 MB pieces. The GPU fills each
   piece (`vkCmdFillBuffer`), so the driver has to evict or page. With that
   memory still held, it runs step 4 again on every mapping. On an
   integrated GPU this second run is off unless you give `-pressure MB`,
   because there that memory is system RAM.
6. It unmaps everything from the guest before freeing it, deletes the
   partition, and prints a PASS/FAIL table and a summary.

The memory type names in the table are built from these flags:
- **DL** = DEVICE_LOCAL. When combined with HV, this is the GPU's own
  memory seen through the PCI BAR (ReBAR, or the 256 MB window).
- **HV** = HOST_VISIBLE.
- **HC** = HOST_COHERENT.
- **CA** = HOST_CACHED. HV without CA is write-combined or uncached memory:
  this answers the question about write-combined and uncached types. The
  MB/s columns show what the guest gets from that memory.

The program touches only its own process: its own partition, its own
memory, and `GetCurrentProcess()` for `WHvMapGpaRange2`. It needs no
administrator rights. It needs the "Windows Hypervisor Platform" feature,
which vslop needs anyway. vslop itself must not be running a VM at the same
time.

## How to run it (owner)

You need one file: `build\whp_gpu_map.exe` (about 530 KB) from the branch
`study/whp-gpu-map`. Build it with `make probe-gpu-map`, or copy the one
already built.

1. Copy `whp_gpu_map.exe` to a folder, for example `C:\vslop-test`.
2. Close games and other 3D programs. The paging step uses more memory
   than the GPU has, and takes about a minute.
3. Open PowerShell in that folder and run:

       .\whp_gpu_map.exe -o result-pc.txt

   On the laptop, run:

       .\whp_gpu_map.exe -o result-laptop.txt

   The output appears on the screen and is written to the named file. The
   program refuses to overwrite an existing file, so pick a new name for a
   second run.
4. Send the text files back, or paste them into a bench report.

Options:
- `-gpu N` uses another Vulkan device. The list at the top shows the
  numbers.
- `-pressure 0` skips the paging step.
- `-pressure 4096` runs the paging step with 4 GB. Use this to test paging
  on the laptop.

If something goes wrong:
- "WinHvPlatform.dll not found" or "the hypervisor is not running": turn
  on the Windows feature "Windows Hypervisor Platform" and reboot.
- A row that stops with "no exit for 20 s (stuck)" is a result, not a
  crash. It means the guest hung on that memory.
- If the program itself crashes inside the driver, re-run with
  `-pressure 0`. If it crashes again, also note which row it reached; the
  rows are printed before the guest runs.

## How to read the result

- **map** shows `ok`, or the HRESULT from `WHvMapGpaRange`. This answers
  "does WHP accept such a mapping?" for each memory type.
- **g<cpu, cpu<g, gpu<g, g<gpu, g<cpu2, 1MB** must all be PASS for Venus
  to work without a copy path. A FAIL line underneath gives the first wrong
  dword. `n/a` in the GPU columns means a buffer cannot use that memory
  type.
- **Second run (under pressure)**: if this run is PASS everywhere, the
  mapping survives the driver's own paging. A FAIL here, or a stuck row,
  means the driver moved the memory behind WHP's back.
- **wr/rd MB/s** compare each memory type with the "host RAM (control)"
  row. Reads from write-combined or uncached memory are expected to be very
  slow. That matters for how Venus places guest-read buffers.
- The exported-handle note says whether the exported handle is a section
  (`MapViewOfFile` worked). If it is, that handle is another way to share
  the memory.

## Results

Fill in from the two result files: one row per memory type the program
lists, plus the controls. Fill in the "under pressure" columns only for
runs that did the paging step.

### AMD Ryzen 7 7800X3D + NVIDIA RTX 3080 (desktop)

Windows build: ___ · NVIDIA driver: ___ · `WHvMapGpaRange2`: ___

| # | memory | map | g<cpu | cpu<g | gpu<g | g<gpu | g<cpu2 | 1MB | wr MB/s | rd MB/s | under pressure | MapViewOfFile on export |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0 | host RAM (control) | | | | n/a | n/a | | | | | | n/a |
| 1 | host RAM, Map2 | | | | n/a | n/a | | | | | | n/a |
| | vk type _ __ | | | | | | | | | | | |
| | vk type _ __ | | | | | | | | | | | |
| | vk type _ __ | | | | | | | | | | | |

### Intel Core i5-8250U, UHD 620 (laptop)

Windows build: ___ · Intel driver: ___ · `WHvMapGpaRange2`: ___

| # | memory | map | g<cpu | cpu<g | gpu<g | g<gpu | g<cpu2 | 1MB | wr MB/s | rd MB/s | under pressure | MapViewOfFile on export |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0 | host RAM (control) | | | | n/a | n/a | | | | | | n/a |
| 1 | host RAM, Map2 | | | | n/a | n/a | | | | | | n/a |
| | vk type _ __ | | | | | | | | | | | |
| | vk type _ __ | | | | | | | | | | | |

### Conclusion

(to be written after the runs) Possible outcomes:
- **All PASS, also under pressure**: Venus's host-visible memory region can
  map driver memory directly on WHP, and docs/WIN3D_STUDY.md step 4 (the
  device groundwork) can go ahead.
- **System-memory types PASS, DL+HV refused or failing**: the region must
  use only non-device-local host-visible types. Note the throughput cost.
- **Mapping refused, or failing under pressure**: Venus on WHP needs a copy
  path (guest RAM shadowing with explicit transfers) or `VK_EXT_external_memory_host`
  (import guest RAM into Vulkan instead of the other way round). This needs
  a follow-up probe.

## Building and checking (developers)

    make probe-gpu-map        # build/whp_gpu_map (Linux, KVM) and build/whp_gpu_map.exe (MinGW)

The Vulkan declarations in the probe are a minimal copy. Check their layout
against a real `vulkan_core.h` (virglrenderer's source carries one in
`src/venus/venus-protocol/`) like this:

    x86_64-w64-mingw32-gcc -fsyntax-only -Wall -Wextra -DWGM_VK_HEADER='"vulkan_core.h"' -I<dir> tools/probe/whp_gpu_map.c

Then follow the regeneration steps in the guest source's header comment, and
compare the bytes with `GUEST_CODE[]`.

The Linux build does the same on KVM: memslots over `vkMapMemory` pointers.
That is also what a Venus device needs on KVM. It has the same table, with
no Map2 or export rows.
