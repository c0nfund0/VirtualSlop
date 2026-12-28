<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# 3D for Windows guests: a study (0.7.0)

The owner wants hardware 3D for Windows 10/11 guests in 0.7.0 (2026-12-28).
Until now this was listed under "Not in 1.0" (docs/ROADMAP_1.0.md). This
study changes no code. It lists the ways a Windows guest could get 3D,
what each costs vslop, and recommends one. Written 2026-12-28 from web
sources (listed at the end with the date read) and from vslop's sources at
0620dc8. **Nothing here has run**: every guest driver below is described
from its own pages, not tested in vslop.

**Short answer:**
- No Windows 3D driver for a virtual GPU loads in a Windows 11 guest with
  Secure Boot on, except the proprietary ones VMware and Oracle sign for
  their own products. Every free driver is test-signed. The guest must run
  with Secure Boot off and `bcdedit /set testsigning on`. So 0.7.0's
  Windows 3D can only be **experimental, for disposable VMs**.
- The cheapest path uses what vslop already has: virglrenderer's OpenGL
  renderer (vrend). The 2023 `viogpu3d` driver with Mesa's virgl WGL and
  D3D10 drivers talks to exactly that. The guest gets OpenGL and Direct3D
  10 (Direct3D 11 at feature level 10). The host part has been merged in
  virglrenderer since August 2023, so vslop's pinned 1.3.0 has it. The
  driver itself is abandoned upstream and has known crashes.
- Where all current work goes is Venus (Vulkan) with blob resources: a
  WDDM 2 driver, Mesa's Venus ICD for Windows, and a Direct3D 11/12 user
  driver on top (DXVK-based, or UTM's Triton/Neptune). That gives Vulkan,
  D3D11, D3D12 and OpenGL (Zink). On a Windows host nobody runs Venus yet;
  vslop would be first. It is weeks of host work and depends on drivers
  that are weeks old.
- **Recommendation:** 0.7.0 ships the virgl path as "experimental, test
  mode", after a zero-code trial on the bench. In parallel, 0.7.0 adds the
  device groundwork every modern path needs (blob resources, the
  host-visible memory region, context types), gated by one WHP experiment.
  Venus and Direct3D 11/12 follow in 0.8.x or after 1.0.

## 1. What vslop has today

Read from `src/` at 0620dc8.

- `src/dev/dev_virtio_gpu.c`: virtio-gpu 2D, plus the 3D commands
  (GET_CAPSET_INFO/GET_CAPSET, CTX_CREATE/DESTROY, CTX_ATTACH/DETACH,
  RESOURCE_CREATE_3D, TRANSFER_TO/FROM_HOST_3D, SUBMIT_3D). Feature bits:
  VIRGL and EDID. **No** RESOURCE_BLOB, CONTEXT_INIT or RESOURCE_UUID, and
  no host-visible shared-memory region (the virtio "SHM" BAR). The command
  names for blobs are in the trace table, but the commands are refused.
- `src/host/host_gpu3d.c`: virglrenderer 1.3.0's vrend (OpenGL) on one GL
  thread. Contexts are vslop's own: WGL on a hidden window (Windows),
  surfaceless EGL (Linux). Capsets VIRGL and VIRGL2 (1408 bytes). SUBMIT_3D
  is queued, fences are honest (`vgpu_held_flush()`).
- `tools/build_mingw_virgl.sh`: libepoxy + virglrenderer, MinGW, static,
  built with `-Dvenus=false`. Reason (CHANGELOG 0.4.3): in 1.3.0 Venus runs
  only in the separate render server, and it needs the GPU's memory mapped
  into the guest. `tools/patch_virgl.py` carries vslop's fixes (UCMP for
  Firefox's text).
- Windows guests get `viogpudo` (display only, 2D). Their 3D is Microsoft's
  software renderer (WARP).
- With `-gpu3d on` the sandbox runs lite (SECURITY.md "3D GPU");
  `-profile secure` refuses `-gpu3d`.

## 2. The candidates

### A. viogpu3d + Mesa virgl (WGL and D3D10), on vrend

What it is: a WDDM 1.x kernel driver (`viogpu3d.sys`, derived from
viogpudo) plus Mesa's gallium virgl driver built for Windows: an OpenGL
ICD (WGL) and Mesa's `d3d10umd` as the Direct3D user-mode driver. Author
max8rr8, July 2023: kvm-guest-drivers-windows PR #943, Mesa MR 24223,
virglrenderer MR 1185.

- **Guest sees:** OpenGL through WGL (the version vrend offers on the
  host, typically 4.3-4.5 on a recent GPU); Direct3D 10, and Direct3D 11
  only at feature levels 10_0/10_1. No Vulkan, no D3D12, no D3D11 feature
  level 11 (many games and tools need 11_0). D3D9 apps depend on Windows'
  own mapping layers and are not confirmed.
- **Host work in vslop:** small. The protocol is the virgl one vslop
  already speaks. MR 1185 (the host part) was merged 2023-08-03, so
  1.3.0 has it. Known host-side gaps from the PR: Electron apps (VS Code)
  draw black until vrend implements `PIPE_QUERY_TIMESTAMP_DISJOINT`;
  NVIDIA hosts draw black because of a vrend bug with
  `GL_PRIMITIVE_RESTART_NV` (a workaround exists). Both would go into
  `tools/patch_virgl.py`. No blob resources needed (WDDM 1.x).
- **Guest driver and signing:** test-signed only. The PR's prebuilt zip
  (2023) exists; building it needs the WDK and a virgl-only Mesa build
  (MSVC + meson, `-Dgallium-d3d10umd=true`). Secure Boot must be off.
- **Licence:** the kernel driver is under virtio-win's BSD-3-Clause; Mesa
  is MIT. Both may be shipped on vslop's tools disc with their source
  (separate programs in the guest; no licence mixing with vslop).
- **Maturity:** abandoned. PR #943 is still open, a maintainer asked for
  changes, and in December 2026 a contributor wrote "I think this PR is
  dead and everyone should move on". Reported: black screen and hard lock
  on Windows 10 22H2, DRIVER_CORRUPTED_EXPOOL, a bugcheck at 4K modes (a
  fix exists on the author's branch), an out-of-bounds EDID read,
  WinUI3 glitches, preemption turned off system-wide. Tested by its author
  on Windows 10 22H2 only. Mesa's newer Venus work says "d3d10umd is no
  more", though its old branch "should still work with a lot of known
  issues".
- **Risk:** medium-high in the guest (bugchecks), low on the host.
- **Size:** host fixes 3-5 agent-days; a pinned, reproducible guest build
  (WDK + Mesa on a Windows CI runner, hash-checked like
  `tools/third_party.lock`) 4-6; guest driver fixes for the reported
  crashes 5-10, each needing owner runs on WHP. **12-20 agent-days.**
  A first trial with the existing prebuilt needs no code at all.

### B. Venus (Vulkan) + a Direct3D user driver, WDDM 2.x

What it is: the current wave of work, all from 2025-2026.
- anonymix007: a WDDM 2.0 kernel driver in Rust
  (`virtio-drivers-windows-rs`), Mesa MR 38731 "Introduce Windows support
  for Venus" (open, updated 2026-12-09: "very early state... basically
  only works on my machine"), and `virtio-d3d11`, a D3D11 user-mode driver
  built on DXVK. Both repositories: AGPL-3.0-or-later. Host: mainline
  QEMU with `virtio-vga-gl,hostmem=4G,blob=on,venus=on`.
- osy / UTM: Neptune, a Venus-like protocol that serialises Direct3D 11
  calls into a ring; the host runs them through DXVK (Linux) or DXMT /
  D3DMetal (macOS). Triton is the Windows user-mode driver (the D3D DDI).
  The kernel driver builds on anonymix007's work. Releases v0.1 (July
  2026) to v0.6 (17 Nov 2026) on `osy/kvm-guest-drivers-windows`
  (BSD-2-Clause), with D3D9 (through D3D9On12), D3D11, D3D12 and Vulkan
  (Venus). Host: UTM's QEMU and virglrenderer forks
  (`hostmem=8G,blob=true,venus=true,neptune=true`). Not upstream. "These
  drivers are still very unstable."
- milesbuckton's fork packages both variants for Windows 11 ARM64 only,
  "alpha... only use it in disposable test VMs".
- PR #1753 (a WDDM 2.0 Venus driver, December 2026) was closed after
  three days.

- **Guest sees:** Vulkan (the host's, through Venus); D3D11 (DXVK UMD or
  Triton), D3D12 (Triton, later vkd3d-proton), D3D9 via D3D9On12, OpenGL
  through Zink on Venus. This is the full set, eventually.
- **Host work in vslop:** large.
  1. The device: VIRTIO_GPU_F_RESOURCE_BLOB, F_CONTEXT_INIT (context
     types), RESOURCE_CREATE_BLOB / MAP_BLOB / UNMAP_BLOB / SET_SCANOUT_BLOB,
     RESOURCE_ASSIGN_UUID, and a 64-bit BAR for the host-visible memory
     region (4-8 GB) into which host memory is mapped at run time. On WHP
     that is `WHvMapGpaRange` of the pointer virglrenderer returns, and
     `WHvUnmapGpaRange` before the memory is freed. 5-8 agent-days.
  2. Venus on a Windows host. In 1.3.0 Venus runs only in the render
     server (a separate process reached through a socket, file
     descriptors for memory). vslop would have to run it in-process (the
     `render-server-worker=thread` mode) and replace the fd-based memory
     sharing with Win32 handles or plain pointers. No one has run Venus
     on a Windows host as far as found. 10-20 agent-days.
  3. For Direct3D through Neptune: UTM's host module, retargeted from
     DXVK to the host's own D3D11 (a Windows host needs no translation, but
     shared textures go through D3D11 shared handles, not dma-bufs).
     15-30 agent-days, on an unmerged fork that changes every month. The
     DXVK-based UMD (anonymix007) needs no Direct3D host code: it runs
     D3D11 as Vulkan in the guest.
- **The deciding unknown:** whether WHP can map memory that the host's
  Vulkan driver gave out (`vkMapMemory`) into the guest. Host-visible
  system-memory heaps are probably ordinary sections and fine; device-local
  "BAR"/ReBAR heaps are I/O space and may be refused. This is a small test
  program on the owner's machine (1-2 agent-days), and it decides whether
  B is possible without a copy path.
- **Guest driver and signing:** test-signed only; the kernel driver also
  needs WDDM 2.x. Secure Boot off.
- **Licence:** AGPL-3.0-or-later (anonymix007), BSD-2-Clause (osy),
  MIT (Mesa, virglrenderer, DXVK's zlib licence). All can go on the tools
  disc with their source; vslop's own code stays GPL-3.0-or-later.
- **Maturity:** weeks old, moving fast, unstable by its authors' words.
  Tested mostly on macOS hosts and ARM64 guests; x64 builds exist (osy).
- **Risk:** high, on both sides.
- **Size:** device 5-8 + Venus host 10-20 + guest packaging 3-5 = **18-33
  agent-days for Vulkan + D3D11 (DXVK UMD) + OpenGL (Zink)**; Neptune
  for D3D12 another 15-30.

### C. DXVK / vkd3d-proton inside the guest, per application

The same Venus host as B, but without a Direct3D user driver: the user
copies DXVK's `d3d11.dll`/`dxgi.dll` next to a game. It works per
program only; the desktop (DWM) and other programs stay on WARP. It is B
minus the user driver and adds nothing B lacks. Not a separate path;
anonymix007's `virtio-d3d11` already turns this into a system-wide driver.

### D. VMware SVGA3D with VMware's guest driver

- **Guest sees:** D3D11 and OpenGL (VMware's `vm3dmp` WDDM driver, from
  VMware Tools).
- **Host work:** the SVGA II device and its SVGA3D/DX command set, the
  host-side translation to D3D11 or OpenGL. VirtualBox's version of this
  is tens of thousands of lines of C++. 40-80 agent-days.
- **Signing:** signed by VMware: it loads with Secure Boot on.
- **Licence:** proprietary (the free open-vm-tools code does not cover the
  Windows 3D driver). We may not ship it. Its terms were not found; they
  are written for VMware's products. Telling users to
  install it in vslop is at best unclear (a question for a lawyer, not
  for us). The protocol has no public specification beyond Mesa's
  `svga` headers.
- **Verdict:** no.

### E. VirtualBox VMSVGA with Oracle's Guest Additions

- **Guest sees:** VirtualBox 7's WDDM driver offers D3D9 and an
  experimental D3D11 path (VBoxSVGA); Oracle's docs still call 3D
  experimental.
- **Host work:** VMSVGA (an SVGA II-compatible device) and SVGA3D, as in
  D. VirtualBox's host code (`DevVGA-SVGA3d-dx-dx11.cpp`, D3D11 on
  Windows hosts) is GPLv3 and C++. Copying it is licence-compatible but
  would make the combined vslop.exe GPL-3.0 only. 40-80 agent-days.
- **Signing:** Oracle-signed, loads with Secure Boot on: the only real
  advantage of D and E.
- **Licence of what the user installs:** the Guest Additions ISO is under
  Oracle's PUEL (Debian: redistribution only of "unmodified copies of the
  ISO installation medium"), written for VirtualBox. Building the
  Additions from their GPL source loses Oracle's signature, which was the
  point. Unverified as well: whether VBoxWddm starts without VirtualBox's
  VMMDev device (80EE:CAFE).
- **Verdict:** no, unless the owner wants a Secure Boot answer badly
  enough to pay the host work and the legal question.

### F. vslop's own API remoting

Forwarding D3D11 calls to the host's D3D11 is what Neptune does. Writing
our own would repeat B's guest drivers and their signing problem, with no
community. 60+ agent-days. **No**; if Direct3D remoting is wanted, it is
B.3 on Neptune.

### G. GPU paravirtualization (GPU-P / GPU-PV) or passthrough on WHP

- GPU-PV (WDDM 2.4+) runs over VMBus between Hyper-V's own worker and the
  guest. WHP gives a user-mode VMM no VMBus and no GPU-PV interface;
  Microsoft's GPU-PV page describes only Hyper-V. Nothing found changes
  docs/ROADMAP.md's finding of 2026-12-21. GPU-P on Hyper-V is aimed at
  Windows Server 2025 and data-centre GPUs.
- WHP's device assignment (`WHvAllocateVpciResource`,
  `WHvCreateVpciDevice`; docs/Q35_STUDY.md "Passthrough on WHP") could in
  principle give a whole second GPU to the guest. Undocumented on client
  Windows, needs administrator rights, and takes the GPU away from the
  host. Not a general 3D feature.
- No host kernel driver is proposed (owner's rule).
- **Verdict:** nothing to build. Worth one line in the user guide: "for
  GPU-P use Hyper-V itself".

## 3. Comparison

| | Guest APIs | Host work | Secure Boot on | Licence | Maturity | Agent-days |
|---|---|---|---|---|---|---|
| A. viogpu3d + virgl | GL 4.x, D3D10 (D3D11 FL 10) | small (vrend exists) | no, test mode | BSD-3 + MIT | abandoned, crashes | 12-20 |
| B. Venus + D3D UMD | Vulkan, D3D11, GL (Zink); D3D12 via Neptune | large (blobs, hostmem, Venus on Windows) | no, test mode | AGPL / BSD-2 + MIT | weeks old, unstable | 18-33 (+15-30 D3D12) |
| C. DXVK per app | as B, per program | as B | no | zlib + B | as B | part of B |
| D. VMware SVGA3D | D3D11, GL | very large | yes | proprietary | mature (in VMware) | 40-80, and no |
| E. VBox VMSVGA | D3D9, D3D11 (exp.) | very large | yes | PUEL binaries | experimental | 40-80, and no |
| F. own remoting | D3D11 | very large | no | ours | none | 60+ |
| G. GPU-P / VPCI | - | not offered by WHP | - | - | - | - |

## 4. Recommendation for 0.7.0

1. **Bench trial, no code (first, 0.5 agent-day of writing steps).** A
   disposable Windows 10 22H2 and a Windows 11 VM with Secure Boot off
   (a variable store without Microsoft's keys) and test signing on. Start
   with `-vga virtio -gpu3d on`, install the PR #943 prebuilt
   `viogpu3d.zip` by hand, run `wglgears`, a D3D10 sample, DWM, Edge,
   VS Code. Note bugchecks with their codes. This decides A.
2. **WHP mapping experiment (1-2 agent-days).** A test program on the
   owner's machine: create a Vulkan device, allocate host-visible memory
   from each heap, `vkMapMemory`, `WHvMapGpaRange` it into a partition,
   read it from a tiny guest. Report per heap. This decides B.
3. **If 1 works or fails only in fixable ways: ship A in 0.7.0 as
   "Windows 3D (experimental, test mode)".** Host fixes in
   `tools/patch_virgl.py` (timestamp-disjoint query, NVIDIA primitive
   restart); a pinned guest build from source (driver + Mesa) on a
   Windows CI runner, put on the guest tools disc in a folder that says
   experimental, with its sources; `install.ps1` refuses to install it
   while Secure Boot is on and explains how to turn test mode on. The
   manager's "3D acceleration" box shows a warning for Windows guests.
   12-20 agent-days.
4. **If 2 passes: the device groundwork in 0.7.0** (blob resources,
   context types, the host-visible region on WHP and KVM), behind
   `-gpu3d on`, tested with Linux's Venus driver on KVM first (Mesa's
   Venus in a Linux guest needs the same device features). 5-8
   agent-days. This is needed by every path after A.
5. **0.8.x or after 1.0:** Venus on the Windows host, then Vulkan, D3D11
   and Zink for Windows guests with whichever WDDM 2 driver has settled
   (anonymix007's or osy's), then D3D12. 15-25 agent-days plus the
   guest drivers' own progress.

**Fallback.** If the trial in step 1 bugchecks in ways we cannot fix in
a few days: 0.7.0 ships only step 4 and a documented "how to try the
community Windows 3D drivers" page for testers, labelled unsupported;
Windows 3D moves to 0.8.x. Do not ship A at all if it can bugcheck a
guest at boot: a user cannot easily recover a VM whose display driver
crashes before the desktop (safe mode works, but we would have to
document it).

**Total for 0.7.0** (steps 1-4): about **20-30 agent-days**, plus two or
three owner test rounds on WHP. Step 5 is not in that figure.

## 5. Security notes (for the review, not SECURITY.md)

- A adds no new host input: the guest already reaches vrend through
  SUBMIT_3D. Windows' d3d10umd will use vrend paths Linux guests rarely
  use, so the `virtio_gpu` fuzz target should get Windows-shaped streams.
- B adds a big one: guest-controlled mapping of host memory into guest
  physical space. Every MAP_BLOB must map only memory created for this
  guest, at an offset inside the region, checked once; UNMAP must happen
  before the memory is freed (a guest reading freed host memory would be
  Critical); a reset, snapshot or load must unmap everything first.
  Snapshots stay refused with 3D state.
- Venus runs the host's Vulkan driver on guest-chosen inputs, as vrend
  runs its OpenGL driver today; the sandbox stays lite with `-gpu3d on`.
- Test-signed guests run with Secure Boot off and test mode on. That
  weakens the guest, not the host. The user guide must say so plainly,
  and the analysis-session preset (1.1.0) must refuse `-gpu3d`.

## 6. Questions for the owner

1. Is "experimental, test mode, Secure Boot off" acceptable for 0.7.0's
   Windows 3D? Nothing else is possible in 0.7.0.
2. Signing: attestation signing would let our own build of a free driver
   load with Secure Boot on (Windows 10/11 client, not Server). It needs
   an EV code-signing certificate and a Microsoft Partner Center
   (Hardware Dev Center) account in the owner's name, and Microsoft now
   documents attestation as "for testing scenarios". Do you want this
   for 0.8.0 next to the Authenticode signing? It also means vslop takes
   responsibility for a kernel driver it did not write.
3. Which guest APIs matter first: OpenGL + D3D10 (A, soon) or Vulkan +
   D3D11 (B, later)? Games and modern tools need D3D11 feature level 11.
4. May we ship AGPL-3.0 guest drivers (anonymix007's) on the tools disc?
   Licence-wise it is fine as a separate program with its source; it is
   a policy choice.
5. Should "Not in 1.0" in docs/ROADMAP_1.0.md drop "3D for Windows
   guests", and 0.7.0 gain the items in section 4?

## 7. Sources (all read 2026-12-28)

- kvm-guest-drivers-windows PR #943 (viogpu3d):
  https://github.com/virtio-win/kvm-guest-drivers-windows/pull/943
- kvm-guest-drivers-windows PR #1753 (WDDM 2.0 on Venus, closed):
  https://github.com/virtio-win/kvm-guest-drivers-windows/pull/1753
- virglrenderer MR 1185 (merged 2023-08-03), via the GitLab API:
  https://gitlab.freedesktop.org/virgl/virglrenderer/-/merge_requests/1185
- Mesa MR 24223 (draft, virgl/win), via the GitLab API:
  https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/24223
- Mesa MR 38731 (Windows support for Venus), via the GitLab API:
  https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/38731
- anonymix007's kernel driver: https://github.com/anonymix007/virtio-drivers-windows-rs
- anonymix007's D3D11 user driver: https://github.com/anonymix007/virtio-d3d11
- osy's drivers (Neptune/Triton, releases v0.1-v0.6):
  https://github.com/osy/kvm-guest-drivers-windows and
  https://github.com/osy/kvm-guest-drivers-windows/releases
- UTM, "Introducing Neptune" (2026-05-16):
  https://blog.getutm.app/2026/introducing-neptune-direct3d-virtualization-for-qemu/
- UTM, "Introducing Triton" (2026-07-24):
  https://blog.getutm.app/2026/introducing-triton-directx-11-driver-for-qemu/
- Triton v0.3 news (2026-09-01):
  https://www.linuxcompatible.org/story/triton-v03-lands-critical-fix-for-directx-gpu-acceleration-in-qemu-kvm-windows-vms/
- milesbuckton's ARM64 fork: https://github.com/milesbuckton/kvm-guest-drivers-windows
- Mesa Venus docs: https://docs.mesa3d.org/drivers/venus.html
- Microsoft, GPU paravirtualization:
  https://learn.microsoft.com/windows-hardware/drivers/display/gpu-paravirtualization
- Microsoft, driver signing options and attestation signing:
  https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings
  and https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-attestation
- VirtualBox Guest Additions ISO licence (Debian copyright, PUEL):
  https://metadata.ftp-master.debian.org/changelogs/non-free/v/virtualbox-guest-additions-iso/virtualbox-guest-additions-iso_7.0.20-1_copyright
- Oracle, VirtualBox 7.1 Guest Additions (3D marked experimental):
  https://docs.oracle.com/en/virtualization/virtualbox/7.1/user/guestadditions.html
- Mesa, VMware SVGA3D guest driver: https://docs.mesa3d.org/vmware-guest.html
- vslop: docs/ROADMAP.md (Stage 3D items 4-5), docs/STATE.md ("3D GPU"),
  CHANGELOG.md 0.4.3, docs/Q35_STUDY.md ("Passthrough on WHP").

Not verified: VMware Tools' licence text; whether VBoxWddm needs VMMDev;
whether the 2023 viogpu3d prebuilt still installs on Windows 11 24H2;
the GL version Windows guests get from vrend on the owner's GPUs.
