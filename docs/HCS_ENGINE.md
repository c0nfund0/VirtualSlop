# The HCS engine (`engine = hcs`)

On Windows, vslop.exe can hand a VM to Hyper-V instead of running it on its
own machine. The VM is created and run by Windows' Host Compute Service
(HCS, `computecore.dll`), and vslop shows its screen in a window. The
reason for this mode is the GPU: with `gpu = partition` the guest gets a
partition of the host's GPUs (Hyper-V's GPU-P, the same mechanism WSL2
uses), and runs the host vendor's own driver (NVIDIA, AMD, Intel). vslop
writes no GPU driver of its own.

The default stays the native engine (vslop's own machine on the Windows
Hypervisor Platform, or KVM on Linux). This mode is a first increment:
one Windows guest, one disk, the screen, keyboard and mouse, the GPU
partition, shutdown and power off.

## Requirements

- Windows 11 (or Windows Server 2022 and later) with the **Hyper-V** or
  **Virtual Machine Platform** feature turned on. HCS and its management
  service come with them; no other software is needed.
- **Rights**: a member of the local "Hyper-V Administrators" group, or
  vslop.exe run as administrator. `-gpu partition` always needs
  administrator rights (owner, 2026-12-29). vslop-manager starts an HCS
  VM through one administrator prompt (UAC) when it has a GPU partition,
  and also while the user is not in "Hyper-V Administrators" (owner,
  2026-12-30), explaining that first (below). vslop.exe from a command
  line does not elevate itself: a user who is neither is told the one
  command that adds them (`net localgroup "Hyper-V Administrators"
  %USERNAME% /add`, elevated, then sign out and in). vslop never changes
  groups itself. The group gives control over every Hyper-V VM on the PC.
- **Running as administrator, contained**: an escape from the VM itself
  lands in Hyper-V's VM worker (vmwp.exe), not in vslop. What an elevated
  vslop exposes is its own guest-facing code (the agent, signing service,
  fast view and window). So once the VM has started, and before any of
  those takes data, an elevated vslop removes every privilege but
  SeChangeNotify from its token for good (SeDebug, SeBackup, SeRestore,
  SeTakeOwnership, SeLoadDriver, SeImpersonate, ...). When that fails, or
  Windows does not say whether vslop is elevated, the VM is stopped
  (0.7.0; before, it ran on with the privileges). The Administrators group cannot be
  taken out of a running process, and the integrity level stays High
  (Medium is untried with HCS and the VM worker's pipe;
  `VSLOP_HCS_IL=medium` tries it). The full fix, a small elevated HCS
  broker and an unelevated vslop for everything guest-facing, is planned
  after 0.7.0.
- For the window: the VM worker's **TLS certificate** in the computer's
  certificate store (below). vslop checks it at every start that shows a
  window and says how to add it; it never adds it by itself.
- For `gpu = partition`: a host GPU whose driver supports GPU partitioning
  (as WSL2 needs), and **the host's driver files copied into the guest**
  once (below).
- The guest: Windows 10/11 or Linux (UEFI). A guest that has run under
  vslop's native engine needs the steps under "Preparing the guest".

## Using it

In the VM's `vm.cfg`:

    engine = hcs
    gpu = partition

or on the command line, in an elevated prompt:

    vslop -config "C:\VMs\Win11\vm.cfg" -engine hcs -gpu partition

| Option | Values | |
| --- | --- | --- |
| `-engine` | `native` (default; also `whp` on Windows, `kvm` on Linux), `hcs` | `hcs` only in vslop.exe |
| `-gpu` | `none` (default), `partition` | `partition` only with `-engine hcs` |
| `-guest-os` | `windows`, `linux` | default: vm.cfg's `os`, else windows; picks the Secure Boot template and the guest tools' parts |
| `-secure-boot` | `on` (default), `off` | Hyper-V's UEFI: Microsoft's Windows keys, or the UEFI CA keys (shim) for Linux |
| `-tpm` | `none`, anything else = on | the vTPM: on for Windows guests by default, `-tpm on` for Linux (below) |
| `-guest-state` | a file | the guest state file; default `<disk>.vmgs` |
| `-hcs-cert` | `check`, `create`, `remove` | vslop.exe; create/remove elevated |

The Linux build refuses `-engine hcs` and `-gpu partition` with the reason.

What the VM gets: `-m` MB of memory (4096 when `-m` is not given),
`-smp` processors (2 when not given), the one hard disk on a SCSI
controller, a 1600x900 synthetic display, keyboard and mouse, UEFI with
Secure Boot (the guest OS's template) and its variables kept in the guest
state file `<disk>.vmgs` next to the disk, a vTPM for Windows guests, the
shutdown and heartbeat integration services, the guest tools' Hyper-V
socket services (the guest agent on port 50126, below; the fast view on 50125;
the module signing service on 50127; sound and the microphone on 50128), and
with `-gpu partition` every host GPU (assignment mode "Mirror"). No boot
entry is fixed: the firmware boots what the guest state file names, else
the disk's default loader, and the guest may restart.

### The disk

The VM runs on one VHD file:

- a `.vhd` or `.vhdx` disk is used as it is. A `.vhd` (fixed or dynamic)
  is also a disk vslop's own engine reads and writes in place
  (src/disk/disk_vhd.h), so a VM whose disk line names a `.vhd` switches
  between `engine = hcs` and the native engine with no conversion and no
  second copy. The two engines never have it open at once: each takes
  the file's lock, and the other is refused with what to do (shut that VM
  down first). A `.vhdx` (512-byte logical sectors) is the same since
  0.7.0 (src/disk/disk_vhdx.h, docs/DISK_FORMATS.md); a VHDX with
  4096-byte logical sectors runs only on HCS. Disk snapshots and linked
  clones of a VHD or VHDX VM (0.7.0, taken powered off with `vslop
  -snapshot`) are differencing files of the same format: HCS runs the
  current one with its parents (docs/DISK_FORMATS.md). The current one
  gets Hyper-V's own grant (HcsGrantVmAccess, full control for the VM);
  each parent only read access for this run's VM SID (NT VIRTUAL
  MACHINE\{id}, a new id each start), so a second VM on a shared parent
  (a linked clone) keeps its own entry when the first one stops, and
  neither VM can change a parent. Whether Hyper-V's worker needs more
  than read on a parent is for the owner's PC to confirm (a refusal shows
  as the start failing with the parent named). Snapshots of an HCS VM
  are taken, restored and deleted only while it is off (the manager
  greys them while it runs). The vTPM's state (`.vmgs`, `.vmgs.vsenc`)
  is not part of a snapshot: a restore brings back the disks with the
  vTPM as it is now. BitLocker and Windows Hello keep working after a
  restore (the vTPM's keys are not changed by it); what a restored
  Windows had sealed with a TPM key made after the snapshot is lost to
  it, and a vTPM cleared since then makes BitLocker ask for the recovery
  key. Never delete the `.vmgs` to "match" a snapshot. `-resize` makes a VHD or VHDX larger with the VM off;
- any other image vslop can read (`.vdi`, raw `.img`) is converted once,
  at the first start, into `<VM folder>\<name>.vhd` (`disk.vdi` becomes
  `disk.vhd`), with a progress line per 5%. Empty areas are not stored.
  The file is written under a temporary name and renamed when complete.

From then on the VHD is the VM's disk while `engine = hcs`: the original
image is not written. Changing back means running the native engine on
the original image again (converting the VHD back is a later step); vslop
refuses to start when the original image is newer than the VHD, so a
stale VHD is never booted without you deciding which one holds your work.
To leave the conversion behind, make the VHD the VM's disk: set the disk
line to `<name>.vhd` (the native engine runs it too) and keep the old
image as a backup until you delete it. The manager does not offer this
step yet.

The VM gets access to the VHD for the run only (an entry in its access
list for the VM's id, removed again at the end).

### The window

The title is "VirtualSlop — *VM name*", with "engine: Hyper-V (HCS)" and
the view it shows. One window, two views:

- **The boot view** is Hyper-V's basic session: the VM worker draws the
  guest's screen and passes keyboard and mouse from the firmware on,
  before and after logon, without any software in the guest. It uses
  Windows' own RDP client control over a named pipe that only your user
  may open. After a guest restart it connects again by itself.
- **The fast view** (Windows guests with the guest tools' VSlopScreen
  service): the guest's desktop, with a GPU partition the partition's own
  picture at the guest's refresh rate, sent over a Hyper-V socket that
  only this VM can reach and presented with Direct3D 11. vslop checks
  every message from the guest (src/core/fastview.c) and drops the
  connection on the first bad one.

The window starts on the boot view and switches once to the fast view
when that has its first picture; it goes back only when the guest's
capture is gone for 6 s (a restart) or when you choose View > Boot view
(RDP); choosing the same item again returns to automatic. While it
switches, the picture being left stays, dimmed, under a band that says
so.

The menus and the host key are vslop's own (Right Ctrl, or `-host-key`;
tapped alone it shows the menu bar): Machine > Pause (the picture is shaded
with the pause mark and how to resume, as in the native window, in both
views and whoever paused it: the window, the control port or the manager;
a click on the mark resumes), Power button, Power off; Input > Ctrl+Alt+Del, Lock the guest, the Windows key, Paste (the
clipboard typed in the guest); View > Fast view, Boot view (RDP),
Screenshot (a PNG in the capture folder), Fit, Full screen. Items the
engine cannot do are greyed and say why (docs/ENGINES.md). In the fast
view the Windows key, Alt+Tab, Alt+Esc and Ctrl+Esc go to the guest; Win+L
stays this computer's (Windows lets no program take it): the guest's lock
is the host key + L. The pointer over the window gives the shown view the
keyboard, so the guest gets moves and keys without a click. A game that
hides or clips the pointer gets relative mouse moves; the host key
releases the mouse.

Closing the window asks: **Yes** asks the guest to shut down (the window
closes when it is off), **No** switches the VM off at once, **Cancel**
keeps it running.

`-display none` shows no window: Ctrl-C asks the guest to shut down, a
second Ctrl-C switches it off.

### The certificate

The VM worker serves the basic session as RDP over TLS. Hyper-V's
management service usually has made the certificate it needs; a computer
that never ran Hyper-V Manager may have none, and then every connection
ends at once. vslop checks at start and refuses with the command:

    vslop -hcs-cert check      (lists the certificates; no change)
    vslop -hcs-cert create     (elevated: adds one)
    vslop -hcs-cert remove     (elevated: removes the one vslop added)

`create` adds a self-signed certificate to `LocalMachine\My`: subject the
computer's name, server authentication, the extension
1.3.6.1.4.1.311.62.1.1.1 the VM worker looks for, a 2048-bit RSA key
(not exportable) in a machine key container, valid 10 years, friendly
name "VirtualSlop HCS basic session". The key file is made readable by
the virtual machines group (`NT VIRTUAL MACHINE\Virtual Machines`,
S-1-5-83-0) so the VM worker can use it. `remove` deletes only
certificates with that friendly name, and their keys.

### The control port

`-control` works as with the native engine (TCP with a token, or
`pipe:NAME`; docs/CONTROL_API.md), with these commands:

| Command | |
| --- | --- |
| `help` | the commands |
| `version` | vslop's version |
| `stat` | `paused P, engine hcs` first (as the native engine's `paused P, ...`), then engine, state, disk, memory, processors, GPU |
| `pause`, `resume` | Hyper-V's pause and resume, the same call as the window's Machine > Pause; idempotent (`OK paused`, `OK resumed`, `OK was not paused`) |
| `shutdown [SEC]` | asks the guest to shut down (a paused VM is resumed first, so the guest can); with SEC (1-3600) switches it off after SEC seconds if it has not |
| `poweroff` | switches the VM off now |
| `mic [on\|off]` | the microphone's switch, as with the native engine ("Sound and microphone" below); `ERR mic: ...` when the VM has no sound |
| `window` | brings the VM's window to the front (restored if minimised): the manager's Screen button. `ERR window: ...` says why there is none (started with `-display none`, the window could not be opened, the VM is cleaning up); the window closes only with the VM, so it cannot be reopened while the VM runs |
| `agent [ip \| shutdown \| reboot \| time-sync]`, `clipboard [set TEXT]`, `drop NAME` | the guest agent, as with the native engine (not with `-agent off`) |
| `quit` | closes the connection |

Every other command of the native engine is answered "not available with
-engine hcs". The manager greys what it would send and an HCS VM cannot
take, with the reason: Screenshot (the
window's Machine > Screenshot), Attach/Detach disk, Reset, Record,
Snapshots and Save state.

## From vslop-manager

Settings > **Engine** chooses the engine ("vslop (WHP)" or "Hyper-V
(HCS)", as `engine_desc()` names them) and writes vm.cfg:

| Setting | vm.cfg |
| --- | --- |
| Engine | `engine = hcs`; the native engine writes no line |
| GPU: none or a partition (HCS only; shown with a shield) | `gpu = partition`; none writes no line |
| Secure Boot (HCS only; on by default) | `secure-boot = off` when unticked |
| Guest OS | the VM's Type (`os`), which vslop.exe reads; `guest-os` when vm.cfg has one |
| TPM: the Security page's box (HCS: the vTPM) | off: `tpm = none`; on: no line for Windows (on by default), `tpm = on` for Linux; a native TPM file name is kept |

What the engine cannot do is greyed with `engine_caps()`'s reason: the
GPU with the native engine, Snapshots, Save state, Reset and Record with
HCS (the main window's status line and the right-click menu say why; the
Snapshots window still opens: for a VHD or VHDX VM its powered-off
snapshots, which HCS runs; for a VDI VM to delete snapshots it has from
the native engine, since HCS refuses to start with those). The page lists every capability
the engine turns off. One VM runs on both engines: vslop's own devices
(3D graphics, shared folders, host USB devices) stay in vm.cfg
for the native engine; with HCS their controls are greyed with the
reason, the start does not pass them (no `-usbdev`), and back on the
native engine they are as they were. Sound and the microphone are offered
with both engines (HCS: Windows guests).

The manager stays a normal process. Starting a VM with
`gpu = partition`, or any HCS VM while the user's token is not in
"Hyper-V Administrators" (CheckTokenMembership, S-1-5-32-578; an
administrator token counts), runs vslop.exe through one administrator
prompt (ShellExecuteEx "runas"); declined, the start ends with one
message. Before the first prompt of a manager run that is there only for
the group, the manager explains it (Continue, Cancel, Copy command;
"Don't show this again" is kept in the manager's settings as
`hcs-rights-note = off`): Windows lets only administrators and members of
"Hyper-V Administrators" run Hyper-V VMs; add yourself once with the
command, then sign out and in. An account already in the group whose
token is not yet (added after signing in) is told to sign out and in. An elevated vslop.exe cannot inherit the manager's handles, so
the manager passes `-console-log FILE` first on its command line: vslop
appends its messages to the VM's console.log itself and hides its own
console window (it shows for a moment; hidden, not freed: FreeConsole()
would close the console's std handles by value, which the log's handle
may have taken - the likely cause of 90e6384's console.log that stopped
after its second line); Settings > Debug's traces follow
as `-console-debug WORDS` (VSLOP_DEBUG does not pass an elevation either).
vslop writes its first line ("vslop.exe VERSION (process N) writes its
messages here") into the file at once, then "the messages reach this
file through stderr" through stderr, and checks that the file grew; a
stderr or stdout without a descriptor (a start without std handles) is
bound again first. If the file did not grow, a line says why (the error
and both streams' handles) and every message is written to the file
directly from then on. If it cannot open or write the
file, its messages go to `%LOCALAPPDATA%\VirtualSlop\FOLDER-console.log`
(FOLDER: the VM folder's name) and a message box says so; if that fails
too, its console window stays open with them. When the VM ends and
console.log holds only the manager's own line, the manager says so and
names that other file. Stop switches it off through its
control pipe. If Hyper-V refuses to switch it off, vslop logs the
HRESULT, tries again (5 times, 2 s apart), and `stat` says "switching off
failed"; the manager says so instead of waiting. After the VM has ended,
console.log names each cleaning-up step before it starts (the listeners,
the compute system, the files' access, the network endpoint, the guest
state); the network's step gives up after 30 s (the next start or a
restart removes what is left), the guest state's sealing is never cut
short. Meanwhile `stat` says "off, cleaning up" and the manager shows
that instead of "running". When the VM has ended the window is hidden, not
destroyed (destroying the RDP control hung on the owner's PC), and goes
with the process after the cleanup. The cleanup does not depend on the window:
its own teardown (closed while the VM still runs) is logged step by step too ("the VM's window: taking
down: ..."), and if the window's thread has not returned 5 s after the VM
ended (on the owner's PC a clean guest shutdown left vslop.exe running,
stuck in that teardown), a watchdog hides the window, runs the cleanup
(the sealing included, never cut short) and ends the process. The
process's own exit is bounded the same way (5 s, as a library's unloading
can hang). The fast view's teardown no longer waits for a lock its
receiving thread may hold when that thread did not end in 3 s. Without the GPU, an HCS
VM starts without a prompt for a member of "Hyper-V Administrators". If
vslop says the user is not one, the manager shows once the command to run
in an elevated prompt (`net localgroup "Hyper-V Administrators"
%USERNAME% /add`), then sign out and in. vslop never changes groups itself.

A disk that is not a VHD is converted by the manager before the first
start (asked first, with a progress bar and Cancel), into the same
`<VM folder>\<name>.vhd` vslop.exe would make (`hcs_disk_plan()`; the
image read by `disk/img_read.c`, written by `vhd_write_dynamic()`, as
`<name>.vhd.part` renamed when complete). It is done in the manager
because the conversion needs neither Hyper-V nor administrator rights,
and an elevated vslop.exe has no console.log to show its progress in.

Check and Add on the Engine page run `vslop -hcs-cert check` and, on that
click only, `vslop -hcs-cert create` through one administrator prompt. A
start that fails for want of the certificate offers the same.

Not tested on Windows yet: the elevation prompt, the elevated control
pipe, the shield and the certificate commands (the manager's self-test
runs them under Wine, where "runas" is plain "open").

## What this mode refuses

Options are sorted into three groups, and anything new is refused until
it is decided for this mode (fail closed):

- **used**: `-m`, `-smp`, `-hda`, `-drive` (one disk; a CD drive is left
  out with a note), `-engine`, `-gpu`, `-control`, `-display`, the guest
  agent's (`-agent`, `-noagent`, `-agent-dir`, `-agent-clip`,
  `-agent-files`), `-tpm`, `-net`/`-nic` and `-hcs-mac` (the network
  below: the card's MAC used, its other settings noted as ignored),
  `-audio` and `-mic` (a Windows guest's sound, below; a Linux guest has
  none yet, said in a note);
- **left out, with one note line**: what has no meaning for a Hyper-V VM
  (`-bios`, `-boot`, `-usb`, `-vga`,
  `-uuid`, the window options, `-attach` ...);
- **refused when given by hand** on the command line: what the user would
  expect to work but does not here: `-share`, `-usbdev`,
  `-gpu3d on`, `-virtio-input`, `-kernel`/`-initrd`/`-append`, `-fda`,
  `-serial`, `-vnc`, `-record`, `-service`, `-vbox-snapshot`. The same
  settings coming from `-config`'s vm.cfg (a VM that also runs on vslop's
  own engine), and options this mode does not know from there, are
  ignored with one note line ("ignored with the HCS engine: ...").

Also refused: a VDI or raw VM with disk snapshots (`snapshots.cfg`) or
with linked clones (`linked-clones.cfg`; a VHD or VHDX VM's are its own
differencing files and run), a differencing VDI, a `.vbox` file, more
than one hard disk, and running as a service. vslop's own devices
(virtio, e1000e, xHCI, its TPM) do not exist in this mode.

## Preparing the guest

The guest tools disc (`-guest-tools`, `tools/make_guest_tools.py`) holds
everything the guest needs for this mode. A tools disc of another build
than the one next to vslop.exe (an ISO labelled VSLOP_TOOLS whose bytes
differ from vslop-tools.iso there; an older disc's agent may lack the
Hyper-V socket this engine's guest channel uses) is said in console.log,
and vslop-manager asks before a start whether to put the bundled disc in
its place (Yes saves the VM's settings; No starts as it is and is not
asked again until the manager restarts; Cancel does not start). Prepare the guest once under
vslop's native engine (or under HCS, which has a network since 0.7.0:
below), then switch the engine.

**Under HCS too (0.7.0)**, `-guest-tools [FILE]` (vm.cfg `guest-tools`,
the manager's "Guest tools disc") and `-cdrom FILE` are attached as
read-only ISOs on the synthetic SCSI controller (LUN 1 and 2; Microsoft's
HCS schema: an Attachment of Type `Iso`, `ReadOnly`). The VM gets read
access to that file only: an access entry for the VM's own SID
(`NT VIRTUAL MACHINE\{id}`, GENERIC_READ), added at the start and taken
out when the VM ends (on a volume without access lists, FAT or exFAT,
none is needed). A file that is not there, or that the VM cannot be let
read, is left out with a note and the VM starts without it. This is the
way to put a newer guest agent into a guest that has no network, shares
or CD otherwise: in the guest, run `install.cmd` on the disc as
administrator; it replaces an older `vslop-agent.exe` in place and
restarts it. An agent older than 0.7.0 talks only over vslop's virtio
port, which Hyper-V does not have: the window's title then says "guest
tools not connected", Devices > Send files says why, and the manager's
details show "Guest tools: not connected" with the same advice.
(Confirmed under the stand-in DLL only; that Hyper-V's worker reads the
ISO with just this read entry is for the owner's PC to confirm.)

### Windows guests

A Windows guest installed under the native engine boots from AHCI or
NVMe; under HCS it boots from Hyper-V's synthetic SCSI. From the guest
tools disc, as administrator:

    install.cmd -HcsPrep

runs `windows\hcs-prep.ps1` and then installs the fast view:

1. **BitLocker**: with protection on for C: it stops and changes nothing
   (`manage-bde -off C:`, wait for the decryption, run it again): the HCS
   VM has a different TPM, so the disk would ask for its recovery key.
2. **Boot from Hyper-V's SCSI**: the `vmbus` and `storvsc` services start
   at boot (`Start` = 0 under `HKLM\SYSTEM\CurrentControlSet\Services\vmbus`
   and `...\storvsc`, their `StartOverride` keys removed).
3. **Hibernation** off (`powercfg /h off`): with Fast Startup a shutdown
   leaves a hibernated kernel made for the other hardware.
4. **The fast view** (the `-Screen` component of `install.ps1`; installed
   by default when the guest already runs under HCS, `-NoScreen` skips
   it): the Virtual Display Driver (VirtualDrivers/Virtual-Display-Driver,
   MIT, pinned in `tools/guest-tools.lock`; its catalog and driver must be
   signed by SignPath Foundation, and only that signer's certificate goes
   into the machine's TrustedPublisher store), its settings in
   `C:\VirtualDisplayDriver\vdd_settings.xml` (one monitor on the GPU
   partition's adapter, 1920x1080 and 1600x900 up to 165 Hz), and the
   VSlopScreen service (`vslop-screen.exe`, with `vslop-vdd.exe`, in
   `C:\Program Files\vslop-tools\screen`). Under the native engine the
   service stays idle (no Hyper-V Video) and the virtual monitor's device
   stays off. `install.cmd -UninstallScreen` removes them.
5. **The virtual sound card**, with the fast view (`-NoSound` skips it):
   App Sandbox Virtual Audio ("Sound and microphone" below), off as long
   as the guest runs under the native engine.

Then shut the guest down and start it with `-engine hcs`.

For `gpu = partition` the guest needs **the host's display driver files**:
the vendor's driver from
`C:\Windows\System32\HostDriverStore\FileRepository\<package>`, where
`<package>` is the host driver package's folder in
`C:\Windows\System32\DriverStore\FileRepository` (for NVIDIA a name like
`nv_dispsig.inf_amd64_...`; the adapter's registry key `UserModeDriverName`
names it), plus the files the package puts directly into the host's
`System32` and `SysWOW64` (for NVIDIA the `nv*` files its `.inf` names,
such as `nvapi64.dll`). vslop delivers them into the staged folder (below)
and the VSlopScreen service puts them in place at its next start; restart
the guest after that. After a driver update on the host this repeats: the
folder's name changes with the driver version.

### The fast view

The guest side of a display faster than the RDP window, for Windows
guests: the VSlopScreen service (`tools/guest-agent/win/vslop-screen.c`,
LocalSystem) turns the Virtual Display Driver's monitor on as the only
display, in the GPU partition's adapter, and runs a capture process in
the console session (and on the secure desktop: logon, UAC, Ctrl+Alt+Del).
It captures with DXGI desktop duplication (GDI while there is none, see
below), sends frames and cursor shapes to vslop over a VM socket (hvsocket service
port 50125; the messages are in `src/core/fastview_proto.h`) and replays
the keyboard and mouse vslop sends back (Ctrl+Alt+Del through SendSAS).
`vslop-vdd.exe rdp` gives the display back to Hyper-V Video for the RDP
window, `vslop-vdd.exe on` takes it again. Logs, for support, in
`C:\Program Files\vslop-tools\screen`: `vslop-service.log`,
`vslop-screen.log`, `vslop-display-calls.log` (each kept under 2 MB).

**Which capture gives the picture.** GDI (BitBlt) starts at once and goes
on until a desktop duplication is proven; it reaches every desktop, but
costs about 15 ms a frame. A thread of its own makes the duplications
(0.3 to 2 s each, on its own Direct3D device), watches each one and hands
the picture over when it has delivered a frame and lasted 0.3 s (1 s after
a loss). When one is lost, GDI goes on with the next frame and the thread
tries again after 0.3, 1, 2, 3, then 5 s; a display change or another
foreground program brings the next try forward. A HELLO is sent only for
a new size, another display or a new desktop: vslop keeps its picture on
one of the same size, but lets a fast view chosen by hand wait for the
frames after it. Every try, loss and switch is in `vslop-screen.log`.

**A frame's way.** The duplication's thread copies the frame into one of
three staging textures and asks every 0.5 ms whether the copy is done,
without waiting in Direct3D; the capture thread packs it (24-bit, SSE4.1
with streaming loads where the processor has it) while the next frame is
copied, and the sender thread sends one packed frame while the next is
packed. At most one frame waits. While the socket holds the sending up, a
waiting frame older than 16 ms is replaced by a newer one; its changed
areas go along with the newer. The three threads run in Windows'
multimedia scheduler ("Capture" task), the copy has the highest relative
GPU thread priority. Sending 32 bits saves nothing: packing a 1920x1080
frame took 0.37 ms to 24 bits and 0.32 ms to 32 (Ryzen 7800X3D, not in the
processor's cache; the byte loop before it 1.1 ms), and 2 MB more to send
cost more than that.

On the host one thread receives the frames into vslop's copy of the screen
and another draws the newest: a present can wait for the display or for a
graphics card the game keeps busy (it is the same card), and would hold up
the receiver and, through the full socket, the guest.

**The log's line for a second** (`vslop-screen.log`; also in vslop's own
log with `VSLOP_DEBUG=hcs`), only while the picture changes:
`duplication1: 60.0/s, longest gap 21 ms, game 88/s, 2 replaced, 356 MB/s,
1.0 rects; ms (max): copy 5.0 (9), pack 0.40 (1.2; cpu 99%), socket 0.05,
send 2.20, age 8.1 (15); 12 faults`

| Field | |
| --- | --- |
| `duplication1`, `duplication`, `gdi` | the capture: `DuplicateOutput1`, `DuplicateOutput`, BitBlt |
| `N/s`, `longest gap` | pictures packed; the longest time between two of them sent |
| `game N/s` | how often the screen was presented (Windows' `AccumulatedFrames`), for a full-screen game its frame rate; unknown with GDI |
| `replaced` | pictures a newer one took the place of before they were sent |
| `copy` | from the copy's start until the processor can read it (GDI: the BitBlt); high: the graphics card is busy with the game |
| `pack`, `cpu` | the packing, and how much of it the thread was running; a low `cpu`: it waited for a processor. A high `pack` with a high `cpu`: the memory is slow to read |
| `socket`, `send` | the wait for the picture before to be sent; sending one |
| `age` | from the present to the hand-over to the sender |
| `faults` | the process's page faults in that second |

**Full-screen games and lost duplications.** Microsoft documents that a
duplication ends (`DXGI_ERROR_ACCESS_LOST`) at a desktop switch, a mode
change, and a change to or from another full-screen program, and must be
made again. It does not say why a new one can end at once while a game
runs. `DuplicateOutput1` is documented to give a full-screen program's own
buffer without a conversion, so the thread tries it first and
`DuplicateOutput` after a loss, in turn; the log names the one that held,
and at each loss whether the foreground window covered the screen and
whether Windows reported an exclusive full-screen Direct3D program. OBS
Studio's issue 14021 (a user's report, not Microsoft's word) describes the
same loss on Windows 11 24H2 and later with games in exclusive full
screen, where retrying does not help: if a game stays on GDI, set it to
borderless or windowed full screen.

### Sound and microphone

Hyper-V gives a VM no sound card. A Windows guest started with `-audio`
(vm.cfg `audio`; vslop-manager: Settings > Sound) has sound through the
guest tools; **not run on Windows yet** (0.7.0: tested under Wine with
pretended sound devices, see "How it is built").

- The guest tools install a virtual sound card, **App Sandbox Virtual
  Audio** (github.com/jamesstringer90/appsandbox, MIT, pinned in
  `tools/guest-tools.lock`, unchanged): a speaker and a microphone that
  programs see as any other. It is a kernel driver of the guest; nothing
  is installed on the host. Its catalog is signed by Microsoft's hardware
  program (attestation), so it needs no test signing and is meant to load
  with Secure Boot on; `install.ps1` checks that signature first. Its
  source derives from Microsoft's audio driver sample (MS-PL), which its
  makers do not say: the disc carries Microsoft's notice and licence
  (`NOTICE-Microsoft-samples.txt`) beside it and beside the display driver.
- The VSlopScreen service runs a second process, `vslop-screen.exe
  -sound` (log: `vslop-sound.log` beside the others). It reads what the
  guest's default output plays (WASAPI loopback) and sends it as 48 kHz
  16-bit stereo over a Hyper-V socket of its own, port 50128
  (`src/core/fastaudio_proto.h`). Silence is not sent. It shares nothing
  with the fast view's connection, so neither holds up the other, and
  sound does not depend on which view is shown.
- vslop plays it on the host's default output (WASAPI, shared mode) and
  follows when another becomes the default. A buffer of 25 ms evens out
  the pace; it grows to at most 50 ms when sound arrives unevenly and
  comes down again. With the packet (10 ms) and the host's own buffer
  (about 22 ms) the sound is about 60 ms late by design. The two clocks
  differ a little: vslop resamples by that much (at most 0.5 %), so the
  delay does not grow over hours. Sound that piled up while one side stood
  still is dropped, not played late.
- vslop opens the output with the first sound and closes it 3 s after the
  last.

**The microphone** is off by default, the same switch as the native
engine's: `-mic on` (vm.cfg `mic = on`, Settings > Sound), the window's
Devices > Microphone, or the control port's `mic on|off`; not saved when
switched while the VM runs. vslop opens the host's default microphone only
while the switch is on **and** a program in the guest records from the
virtual microphone (the guest's process asks Windows five times a second,
only while the switch is on), and closes it when either ends.
`console.log` has "microphone: open (the guest records)" and "microphone:
closed". What the guest says about its programs is its own word: the
switch is what keeps a guest from listening. Windows' privacy setting for
desktop apps applies as usual (docs/USAGE.md "Microphone").

With an older guest tools disc, or an older vslop, there is no sound and
everything else is as before. `-audio none` and `-audio wav:FILE` mean no
sound here (a note says so); so does `-profile secure`. The control port's
`stat` has a `sound:` and a `microphone:` line: connected or not, the
buffer, the clocks' difference, gaps, what was dropped.

No sound? In the guest, Settings > System > Sound must show "App Sandbox
Virtual Audio" as the output (Windows makes it the default when it is the
only one); `vslop-vdd.exe sound-status` in
`C:\Program Files\vslop-tools\screen` says whether the device runs
("running"; code 52 = the signature is not accepted), `vslop-sound.log`
whether it reached vslop.

### Linux guests

From the guest tools disc, in a terminal under the native engine:

    sh /path/to/disc/install.sh --gpup

(`linux/gpup/vslop-gpup.sh setup`): dkms, a compiler and the kernel's
headers from the distribution, Microsoft's dxgkrnl driver (the WSL2
kernel's `drivers/hv/dxgkrnl` at a pinned commit, each file hash-checked,
GPL-2.0-only and never on the disc or in git) built by DKMS for every
kernel, and `vslop-gpup.service`, which runs only in a Hyper-V VM. At
every boot under HCS it applies the staged folder (below) and loads
dxgkrnl (`/dev/dxg`). With Secure Boot, vslop writes the module signing
key into the VM's MokList on the host and delivers the same key pair to
the guest, so DKMS signs dxgkrnl with a key the VM's shim trusts.

Programs choose the host's GPU themselves (no session-wide setting):
`GALLIUM_DRIVER=d3d12 MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA program`
draws OpenGL through Mesa's d3d12 driver; CUDA and `nvidia-smi` work
without it.

### The staged folder

What vslop delivers into a running guest is applied there only at the
next start of the guest side, never under a running session. The guest
side trusts the folder only as far as it checks it: a file that fails a
check is refused and logged, and every item is deleted once applied or
refused.

| Windows: `%ProgramData%\VirtualSlop\staged\` | applied by the VSlopScreen service at its start |
| --- | --- |
| `screen\vslop-screen.exe`, `screen\vslop-vdd.exe` | the service's own programs: `vslop-vdd.exe` replaced; the running `vslop-screen.exe` renamed to `.old`, the new one copied in and started with `-restart-service`, which starts the service again |
| `HostDriverStore\FileRepository\<package>\...` | copied into `%SystemRoot%\System32\HostDriverStore\FileRepository\<package>` (a file in use: at the next restart) |
| `System32\<file>`, `SysWOW64\<file>` | copied into the guest's `System32` and `SysWOW64` (files only) |

The service makes the folder, or puts it back, owned by SYSTEM with a
protected DACL giving SYSTEM and Administrators full control and nobody
else anything, at every start. A file is taken only when SYSTEM or the
Administrators group owns it; links and other reparse points, names with
characters outside `A-Z a-z 0-9 space . _ + ( ) -`, more than 8 folder
levels and more than 8192 items are refused.

| Linux: `/var/lib/vslop/staged/` | applied by `vslop-gpup.service` at boot |
| --- | --- |
| `wsl/lib/*` | the host's WSL and GPU libraries (`C:\Windows\System32\lxss\lib`, `C:\Program Files\WSL\lib`): `/usr/lib/wsl/lib` replaced as a whole, `/etc/ld.so.conf.d/ld.wsl.conf`, `ldconfig` |
| `wsl/drivers/<package>/...` | the host's driver store package: `/usr/lib/wsl/drivers/<package>` replaced |
| `mok/MOK.der`, `mok/MOK.priv` | (a guest set up by hand; used only when the host's signing service, below, is not there) the module signing key pair also in the VM's MokList: into `/var/lib/shim-signed/mok/` (the key 0600; the old pair kept once as `*.vslop-prev`); dxgkrnl is rebuilt and signed by DKMS when its `sig_key` is neither the certificate's serial nor its key identifier; the delivered `MOK.priv` is shredded |

The folder (made 0700 by the setup) is used only when root owns it,
neither group nor others may write to it, and it holds nothing but plain
files and folders owned by root; otherwise nothing is applied.

## Guest state and the module signing key

A Linux guest with Secure Boot loads only kernel modules signed by a key
its firmware trusts. Microsoft's dxgkrnl, which the GPU partition needs, is
built in the guest by DKMS and signed there, so the guest's own key must
be in shim's MokList, a UEFI variable. Instead of a MokManager round at
the guest's console, vslop writes MokList from the host while the VM is
off:

- **The guest state file** keeps an HCS VM's UEFI variables (boot entries,
  Secure Boot keys, MokList) between runs: `<disk>.vmgs` next to the VHD.
  Hyper-V's own worker writes version 1 (a GPT partition holding JSON),
  OpenHCL version 3 (a block file system); `src/disk/vmgs.c` reads and
  writes both. It writes the way Hyper-V does (new data first, then the
  other header with the next sequence number), so a crash leaves the old
  state; the first original is kept as `<disk>.vmgs.before-mok`. The file
  must exist and have been booted once (Hyper-V fills it at the first
  boot); a VM with a vTPM has it encrypted, and then MokList cannot be
  written: turn the vTPM off for that VM, or let vslop write MokList
  before its first boot with a vTPM.
- **The key**: one per VM, made by vslop when the VM first needs signed
  guest drivers, behind `src/core/sign_key.h`, and never given to the
  guest. Two providers:
  - "tpm" (`src/host/sign_key_tpm_win.c`), taken when the host has a TPM
    and the VM has no "file" key yet: the key is made inside the host's
    TPM (CNG's Microsoft Platform Crypto Provider, RSA 2048, signing only,
    not exportable) for your Windows user; the VM's folder holds its name
    (`vslop-mok-tpm.id`) and its certificate (`vslop-mok-tpm.der`, CN
    "VirtualSlop TPM MOK *VM name*", signed by the TPM key itself). The
    certificate is checked against the key at every start. Another
    Windows user, another PC or a cleared TPM cannot use it: vslop says so
    and the VM boots without its signing service (delete the two files to
    make a new key; the guest's modules are then signed again at its next
    boot).
  - "file" (`src/host/sign_key_file_win.c`): `vslop-mok.der` (the
    certificate) and `vslop-mok.key` (the private key, encrypted with
    DPAPI for your Windows user, readable by you only) in the VM's folder;
    a VM that has them keeps them; a host without a TPM gets one.
  Both certificates are RSA 2048, SHA-256, code signing plus the kernel's
  module-signing purpose, 10 years.
- **The signing service** (`src/ctl/sign_svc.c`, on Windows
  `src/host/sign_hvsock_win.c`): while a Linux guest with Secure Boot
  runs, vslop listens on Hyper-V socket service port 50127
  (`HCS_PORT_SIGN`), bound to this VM's id. The guest sends a module's
  SHA-256 digest and gets back the PKCS#7 signature (no signed
  attributes, `src/core/modsign.c`), or asks for the certificate. Its
  `vslop-sign-file` (guest tools, `linux/gpup/`) is DKMS's `sign_file`:
  it appends the signature exactly as the kernel's `scripts/sign-file`
  does (`tests/test_sign_svc.sh` compares the two). `vslop-gpup.sh boot`
  fetches the certificate into `/var/lib/vslop/mok/vslop-mok.der`, writes
  `/etc/dkms/framework.conf.d/vslop.conf` (that certificate, `sign_file`
  = vslop-sign-file, a placeholder key file), and has DKMS sign dxgkrnl
  again when another key signed it. A kernel update under vslop's own
  engine (no service there) leaves the module unsigned until the next
  boot under this engine. Requests are bounded (64 bytes, 16 per
  connection, one connection at a time, 10 s receive timeout); any guest
  process can ask, and only root loads modules (SECURITY.md "The HCS
  engine").
- **MokList** (`src/core/uefi_vars.c`, `uefi_mok_add()`): the certificate
  is appended as one X.509 signature list (owner: shim's GUID, as mokutil
  writes it), unless it is there already; a pending MokManager request
  (MokNew, MokAuth) is removed so shim does not stop at the next boot.

`src/core/uefi_vars.h` is the interface for any engine's UEFI variables;
its OVMF backend (vslop's own engine, `-bios-vars`) is not written yet, so
native-engine guests still enroll their key with MokManager.

### The virtual TPM

A Windows guest gets Hyper-V's virtual TPM by default; a Linux guest only
with `-tpm on` (vm.cfg `tpm = on`); `-tpm none` turns it off. (Any other
`-tpm` value, a native VM's TPM file name, also means "on": the vTPM's
state lives in the guest state file, not in a file of its own.) It needs
Windows 11 24H2 or later and the full Hyper-V feature; without them a
default vTPM is left out with a note, and `-tpm on` refuses to start.
`-guest-state FILE` (vm.cfg `guest-state`) names another guest state
file than `<disk>.vmgs` (one a VM already booted with, so its vTPM and
anything sealed to it stay the same). vslop adds the runtime state file
(the guest state file's name with `.vmrs`) next to it and makes
both state files readable by this user only (plus SYSTEM, Administrators
and the VM's own grant). The vTPM's state lies unencrypted in the guest
state file, so where the file cannot be made private, because its volume
keeps no access lists (FAT, exFAT), it is kept sealed there instead:
`<file>.vsenc`, AES-256-GCM under a random key wrapped by an RSA key in
the host's TPM ("VirtualSlop-VMGS-*id*", your Windows user's, decrypt
only, not exportable; DPAPI on a host without a TPM;
`src/host/vmgs_seal_win.c`). While the VM runs, the plain file and the
runtime state file are in `%LOCALAPPDATA%\VirtualSlop\state\<id>\`
(owner-only, NTFS); at the end the file is sealed again, read back and
decrypted before the plain copy is deleted. A run that did not end leaves
the plain copy there and the next start uses it. A plain file found at
the path the first time is moved in and deleted after the first seal (its
old clusters stay on the volume until reused). The sealed file opens only
for the same Windows user on the same PC with the same TPM: copy the VM
elsewhere and its vTPM state is lost (`-tpm none` starts it without).
Other failures to make the files private still refuse the start;
SECURITY.md "The HCS engine".

The guest state file is not encrypted by the vTPM (isolation
"GuestStateOnly"); Hyper-V converts a version 1 file to version 3 on the
first boot with the vTPM, and that boot drops MokList, so vslop puts the
module signing key back before every start of a Linux guest with Secure
Boot. A Windows guest may turn on BitLocker (device encryption) by itself
once it sees a TPM: its disk can then be read only together with its
`.vmgs`. Keep the two together (move and back up both); the recovery key
is in the Microsoft account, or `manage-bde -protectors -get C:` in the
guest.

### Switching the engine of a Windows VM that uses BitLocker

The engines never share a TPM. vslop's native engine keeps its TPM in the
disk's `.tpm` file (or the Security page's file), Hyper-V in the guest
state file (`.vmgs`, sealed as `.vmgs.vsenc` on FAT/exFAT). And an engine
may have no TPM at all: the HCS engine's vTPM needs the full Hyper-V
Windows feature (with only the Virtual Machine Platform, console.log says
"no vTPM: ..." and the VM runs without one), and either engine has none
with the TPM off in Security (`tpm = none`; a vslop built without libtpms
has none either). A Windows whose BitLocker is sealed to one TPM does not
find its key in the other, so after an engine switch it will probably ask
for the BitLocker recovery key at the next start; with no TPM at all, at
every start, until BitLocker is given another protector or suspended in
the guest. Windows Hello PINs may need setting up again.

When the engine is changed in vslop-manager (Settings > Engine, either
way), the manager looks at the VM's disks before saving, read-only: the
boot disk, the other hard disk lines, and from HCS to native also the
VHD the HCS engine made from a VDI or raw disk. It reads each partition
table (MBR with its extended partitions, or GPT; 512-byte or 4 KB
sectors) through the readers it has for VDI, VHD, VHDX and raw images,
and the first sector of each partition, for BitLocker's "-FVE-FS-"
signature (`src/disk/fve_probe.c`; every offset bounded, the disk is
untrusted). A disk the running VM holds is not opened (a disk open for
writing elsewhere is refused by the open itself). If a volume uses
BitLocker, a dialog says so, where the recovery key is (the Microsoft
account, account.microsoft.com/devices/recoverykey, or
`manage-bde -protectors -get C:` in the guest as administrator) and to
have it before switching; **No** (the default) stays on the current
engine, **Yes** switches anyway. A disk that cannot be read (a VDI with
snapshots, a VHDX with a log to replay, a broken partition table, the VM
running) is said to be unchecked, with the same advice; it is not taken
as "no BitLocker".

A switch never deletes, overwrites or converts either engine's TPM state
(the TPM file, `.vmgs`, `.vmrs`, `.vsenc`): switching back finds the old
TPM as it was, and Windows unlocks again without the key. An engine
changed by hand in vm.cfg is not checked; vslop.exe logs one note at the
start when the other engine's TPM state file is newer than this one's
("this VM last ran on the native engine ..."), nothing more.

Not in 0.7.0: preparing Windows for the switch (suspending BitLocker in
the guest first through the agent, so the next start reseals to the new
TPM); docs/ROADMAP.md.

## The guest agent

The guest tools' vslop-agent (docs/GUEST_AGENT.md) talks to vslop over a
Hyper-V socket here instead of the virtio-serial port: vslop listens on
service port 50126 (`HCS_PORT_AGENT`), bound to this VM's id, so only this
VM reaches it; the agent connects there when the guest has no agent port
(Windows: `AF_HYPERV` to the parent; Linux: `AF_VSOCK`, CID 2). The same
protocol and host code as on the native engine run over it, with every
limit: clipboard both ways, files both ways (Devices > Send files, files
dropped on the window, Open received files; `-agent-dir`), `agent ip`, a shutdown or restart through
the agent, setting the guest's clock. One connection at a time.
`-agent off` turns the listener off. Dropped files: on either view (the
RDP view and the fast view are children of the window, which takes the
drop); not while vslop runs as administrator (the GPU partition, or not
yet in Hyper-V Administrators): Windows blocks drops from Explorer into
an elevated window and vslop keeps it so (SECURITY.md); console.log says
so, and Devices > Send files works.

Where later guest requests plug in: a new request type goes into
`src/ctl/agent_proto.h` (a capability bit in HELLO, an id-matched answer as
protocol 2's requests) and its handler into `ag_msg()` in
`src/ctl/agent.c`, which both transports share. Module signing (the guest
sends a module digest, the host's key signs it) is not one of them: the
agent runs as the desktop user, and DKMS runs as root without a session,
so it has its own port (50127, above). Delivering the staged folder (the host's driver files,
the module signing key pair) is the existing file transfer with a target
the guest service accepts: the files go over this channel into the
staged folder's checks (above), not to Downloads; neither is written yet.

## What works and what does not (yet)

Works: start, the window (keyboard, mouse, scaling, reconnect after a
guest restart), the GPU partition, shutdown and power off from the window,
Ctrl-C and the control port, the disk conversion, the guest agent over its
Hyper-V socket (clipboard, files, guest IP, clock, shutdown through it),
the network (one adapter on Hyper-V's Default Switch, below), a Windows
guest's sound and microphone (built, not run on Windows yet).

Not in this increment: snapshots and machine save states, linked clones,
shared folders, USB devices, a Linux guest's sound, port forwards into the guest and the
native network's other settings (modes, DNS control, capture, more than
one card), CD/DVD images, more than one disk, converting the VHD back,
the manager's Open screen, running as a service, changing the memory while
the VM runs.

### Memory of a running VM

Not offered yet: nobody has tried it on Hyper-V. The request, from
Microsoft's HCS schema reference (`hcs_doc_memory()`, src/core/hcs_doc.c):

    {"ResourcePath":"VirtualMachine/ComputeTopology/Memory/SizeInMB",
     "RequestType":"Update","Settings":6144}

To try it, in a throw-away Windows 11 VM with 4096 MB:
1. In `src/host/hcs_win.c`, send this document where `hcs_doc_gpu()` is sent
   (after the start), with 6144, and log the result document.
2. Start the VM. In the guest, Task Manager > Performance > Memory shows
   whether it became 6 GB. Then the same with 3072.
3. If HCS refuses, note the HRESULT and the result document, and repeat with
   `"AllowOvercommit": false` in `hcs_doc_create()`, then with a guest that
   has started completely.

If both directions work, turn `ECAP_MEMORY` on for hcs in
`src/core/engine.c` and connect `ctl_memory_set()` to it.

## Network

A VM with a network card in vm.cfg (any `net` line but `none`; the
manager's Network page) gets one synthetic network adapter on Hyper-V's
**Default Switch**, the NAT Windows makes with the full Hyper-V feature
(Windows Features > Hyper-V). HCS VMs themselves need only the Virtual
Machine Platform, which does not bring the Default Switch: a host with
only that (and WSL, whose network is its own) has no Default Switch, and
there vslop makes **its own network, "VirtualSlop"** (below). The
guest gets an address by DHCP from Windows (172.x, changing with Windows'
own choice of subnet) and reaches the internet and the LAN through this
computer, and reaches this computer too, as a Hyper-V Manager VM on the
Default Switch does (unlike vslop's own NAT, which keeps the guest away
from this computer unless the card says `host`). No card: no adapter, as
with the native engine, and console.log says so ("no network card in
this VM's settings").

**A card that keeps the guest in gets no network under HCS (fail
closed).** The Default Switch cannot enforce vslop's restrictions, so a
first card with `restrict=` (internet only, this computer only,
isolated), `nohost`, an internal network (`internal=`), a bridge, or DNS
control (`dns=sinkhole:`, `dns-hosts=`), and any card under
`-profile secure`, gets no adapter: the VM starts without a network and
console.log says why ("no network adapter: this VM's network card ...").
Remove that setting from the card (Settings > Network) to give the VM
the Default Switch. vslop carries none of the VM's
packets: the adapter is Hyper-V's (netvsc in the guest; Ubuntu's kernel
and Windows have its driver built in, so `install.cmd -HcsPrep` and the
Linux preparation need nothing more for it). The guest sees a new network
card (Windows: "Microsoft Hyper-V Network Adapter"; Linux: `eth0`) and
asks for an address by DHCP, as Windows and NetworkManager (Ubuntu
Desktop) do for any new card. A Linux server whose netplan file names
only the native engine's card (`enp0s3`, `ens3`) needs a match for the
new one too, for example `match: {driver: hv_netvsc}` with
`dhcp4: true`.

At each start vslop (`src/host/hcn_win.c`), through the Host Compute
Network service (computenetwork.dll):

1. deletes an endpoint an earlier run of this VM left (a crash), found by
   its name `VirtualSlop-<16 hex digits of the disk's path>`; other VMs'
   endpoints are never touched;
2. finds the network named "Default Switch" (by name; its id is not
   relied on), or else makes or joins vslop's own network (above), and
   creates an endpoint on it with the VM's MAC;
3. names the endpoint in the create document
   (`Devices.NetworkAdapters`);
4. deletes the endpoint when the VM is off, on every way out (an error
   after it was made too), and vslop's own network when no endpoint is
   left on it.

The MAC: `,mac=` of the card in vm.cfg when given; else `hcs-mac`
(vm.cfg, `-hcs-mac`), which vslop-manager writes at the first HCS start
(Hyper-V's prefix 00:15:5D and three random bytes) so the guest keeps the
same NIC and DHCP lease; else, from a command line without either, one
made from the disk's path (stable while the VM stays where it is). Never
a host MAC.

### vslop's own network (no Default Switch, 0.7.0)

When the Default Switch is missing (the Virtual Machine Platform without
the full Hyper-V feature) and a VM with a network card (not a blocked
one, above) starts, vslop makes a network of its own and puts the VM's
endpoint on it:

- **What it is:** an HCN network of type ICS, the kind WSL uses on the
  same hosts and the Default Switch is: NAT to the internet and the LAN
  through Windows' Internet Connection Sharing. Name **VirtualSlop**,
  fixed id `5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90`, flags 11 =
  EnableDnsProxy (1), **EnableDhcpServer (2)** and EnableNonPersistent
  (8) (Microsoft's published HCN schema 2.0; if this Windows refuses that
  form, the older one WSL sends, with `IsolateSwitch` and the same
  flags). An ICS network gives no DHCP by itself: WSL's own network has
  no DHCP server (WSL sets its guest's address from the endpoint), and
  vslop's first build of this (90e6384) copied WSL's flags 9, so the
  guest got only a 169.254 address; the DHCP flag asks HNS to answer the
  guest's DHCP with the endpoint's address. Non-persistent: Windows drops
  it at a restart.
- **The network's flags are not read back.** On a real Windows HNS
  answers flags 0 for a network made with 11, and DHCP works, so vslop
  joins its network whatever the answer says (2797c4e remade an empty
  one at each start, and would have refused a second VM). The answers'
  key names (never values) are in the debug log (`VSLOP_DEBUG=hcs`), and
  in the normal log when the endpoint's address is not found where vslop
  looks ("its keys: ..."). A network made by 90e6384 without the DHCP
  flag is not told apart: Windows drops it at a restart (non-persistent),
  or `hnsdiag delete networks 5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90`
  removes it.
- **What HNS gave the VM** is in console.log after the endpoint is made:
  "the network (type ICS, flags 11) gave the VM's endpoint address
  A/P, gateway G, DNS D" (addresses and numbers only). If the guest
  still gets no DHCP answer (a 169.254 address), set those by hand in the
  guest: if the internet then works, DHCP is at fault; if not, the NAT
  or the host's firewall is. Windows guest (administrator prompt; the
  adapter's name from `netsh interface ipv4 show interfaces`):
  `netsh interface ipv4 set address name="Ethernet" static A MASK G`
  (MASK from P: 20 = 255.255.240.0, 24 = 255.255.255.0) and
  `netsh interface ipv4 set dnsservers name="Ethernet" static D primary`;
  then `ping G`, `ping 1.1.1.1`, `nslookup example.com`. Back to DHCP:
  `netsh interface ipv4 set address name="Ethernet" dhcp` and
  `netsh interface ipv4 set dnsservers name="Ethernet" dhcp`. Linux:
  `sudo ip addr add A/P dev eth0; sudo ip route add default via G`.
- **Its subnet** is Windows' choice (none is asked for). vslop reads it
  back and compares it with every IPv4 address of the host's adapters
  and every other HCN network (WSL's, Docker's, ...); a clash: deleted
  and made again (three tries), then the VM starts without a network,
  said. console.log names the subnet ("made vslop's own network
  "VirtualSlop" (Windows' ICS NAT, 172.x.x.x/20 ...)").
- **Shared by all HCS VMs.** A machine-wide lock (the named mutex
  `Global\VirtualSlop-HCN`) keeps two vslops from making, joining or
  deleting it at once. A network a crashed run left is joined (and
  checked again for a clash); one with vslop's id but another name is
  left alone and the VM starts without a network.
- **Removed by the last VM on it:** at the end of each run vslop deletes
  its endpoint, lists the endpoints left on the network, and deletes the
  network when there are none. If it cannot be listed or deleted, console.log
  says so and how to remove it; it also goes at the next restart.
- **Never another's.** Only vslop's own id is ever made or deleted; the
  Default Switch, WSL's network and every other network are only read
  (their subnets, for the clash check).
- **By hand:** in an administrator PowerShell, `hnsdiag list networks`
  shows it as `VirtualSlop`; `hnsdiag delete networks
  5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90` removes it (stop the HCS VMs
  first), or restart Windows.
- **Containment:** the same as the Default Switch (above): a card with
  `restrict=`, `nohost`, an internal network, a bridge, `dns=`/`dns-hosts=`
  or `-profile secure` gets no adapter, and no network is made for it.
  vslop opens no firewall rule; what the guest reaches on this computer
  is in SECURITY.md ("HCS engine").
- **Only the owner's PC can confirm** (the stand-in DLL in
  `tests/test_hcs_wine.sh` checks vslop's side: the settings sent, the
  clash retry, the join, two VMs at once, the last one removing it, a
  refusal said): that HNS takes the schema 2.0 ICS form without an
  `Ipams` list (else the older form is used), the subnet it picks, that
  the EnableDhcpServer flag makes HNS answer the guest's DHCP (90e6384
  without it: 169.254 only), DNS on it, and that the delete after the VM is
  off succeeds with the dropped privileges of an elevated run.

If the Default Switch is missing and vslop's own network cannot be
made or used, or HCN refuses (an old Windows, access denied),
vslop says so with the reason, in console.log and in a message box over
the VM's window, and the VM starts without a network. A card that is
blocked (above) is said the same way. Rights: HCN is the Host Network Service's; like HCS it takes
administrators and, by Microsoft's documentation of the group,
"Hyper-V Administrators" (not yet tried on the owner's host without
elevation: an access-denied answer is reported as such, and the VM runs
on).

The card's other settings are vslop's own network's and are ignored
with a note under HCS (kept in vm.cfg for the native engine): port
forwards (`redirect=`), capture, rates, IPv6, DNS logging, and every card
after the first. Port
forwards into an HCS guest are a gap: the Default Switch's NAT has no
forward vslop sets up; reach the guest at its own address from this
computer instead (the agent shows it).

## How it is built (for developers)

| File | |
| --- | --- |
| `src/core/hcs_doc.c` | portable: the option policy, the disk plan, the HCS documents (JSON through `core/json_w.c`, every string escaped) |
| `src/core/json_w.c` | a bounded JSON writer (UTF-8 checked, control characters escaped) |
| `src/disk/vhd_write.c` | portable: a dynamic VHD written from a reader (the disk layer) |
| `src/ctl/hcs_ctl.c` | portable: the control port's commands in this mode (`ctl_engine_cmd` in control.c) |
| `src/host/hcs_win.c` | Windows: elevation, computecore.dll (loaded at run time), the VHD, the compute system's life |
| `src/host/hcs_view_win.c` | Windows: the window, its RDP control on the basic-session pipe, vslop's menus and host key, the switch between the views |
| `src/host/hcs_fast_win.c` | Windows: the fast view's receiver (Hyper-V socket, port 50125) and its D3D11 presenter, a thread each |
| `src/core/fastview.c` | portable: the host's checks on every fast-view message (fuzz target `fastview`) |
| `src/host/hcs_audio_win.c` | Windows: a guest's sound and the microphone (Hyper-V socket, port 50128): receiver, player, capture, a thread each |
| `src/host/wasapi_out_win.c` | Windows: the host's default output with little delay (WASAPI, shared, event driven) |
| `src/core/fastaudio.c`, `fastaudio_proto.h` | portable: the stream's messages, the host's checks on them (fuzz target `fastaudio`), the buffer between two sound clocks; `tests/test_fastaudio.sh` |
| `src/host/hcs_cert_win.c` | Windows: `-hcs-cert` |
| `src/host/agent_hvsock_win.c` | Windows: the guest agent's Hyper-V socket (port 50126), one connection at a time |
| `src/ctl/agent_stream.c` | portable: the guest agent (`src/ctl/agent.c`) over a connected stream; tests in `tests/test_agent_stream.c` |
| `src/manager_engine.h` | portable: the manager's engine settings in vm.cfg, its greying from `engine_caps()`, the elevation decision, the log's hints, the disk's conversion (`tests/test_manager.sh`) |
| `src/manager_hcs_win.h` | Windows: the manager's elevated start, the conversion's progress window, `-hcs-cert` from the Engine page |
| `src/disk/vmgs.c` | portable: the guest state file (.vmgs v1 and v3): UEFI variables read, written in place crash-safe |
| `src/core/uefi_vars.c` | portable: the UEFI variable store interface (the .vmgs backend), MokList |
| `src/host/uefi_vmgs_file.c` | both builds: MokList into a .vmgs by its path (host_open, the backup) |
| `src/core/sign_key.c` | portable: the module signing key providers' table |
| `src/host/sign_key_file_win.c` | Windows: the "file" key provider (CryptoAPI, DPAPI) |
| `src/host/sign_key_tpm_win.c` | Windows: the "tpm" key provider (NCrypt, the host's TPM) |
| `src/ctl/sign_svc.c` | portable: the module signing service's requests and answers (port 50127) |
| `src/core/modsign.c` | portable: a module signature's PKCS#7 from a certificate and an RSA signature |
| `src/host/sign_hvsock_win.c` | Windows: the module signing service's Hyper-V socket, one connection at a time |
| `src/host/vmgs_seal_win.c` | Windows: a vTPM VM's guest state sealed at rest (TPM-wrapped AES-256-GCM) where it cannot be made private |
| `tests/test_vmgs.sh` | synthetic v1/v3 files, hostile files, the research reader as a cross-check, the key provider under Wine checked by OpenSSL; fuzz target `vmgs` |
| `src/core/fastview_proto.h` | the fast view's stream between the guest's VSlopScreen service and vslop (hvsocket service port 50125) |
| `tools/guest-agent/win/vslop-screen.c` | the guest's VSlopScreen service: GDI capture, cursor, input replay, sending, the staged folder |
| `tools/guest-agent/win/screen_dup.c`, `screen_dxgi.c` | its desktop duplication: the thread that makes and watches them; the DXGI and Direct3D calls |
| `tools/guest-agent/win/screen_core.c` | portable: its decisions (when to try and when to trust a duplication); `tests/test_screen_core.sh` |
| `tests/test_screen_wine.sh` | the capture's threads, GDI and socket under Wine with a stand-in duplication that is lost again and again; then the same program against the host's receiver and presenter (`hcs_fast_win.c`) |
| `tools/guest-agent/win/screen_sound.c`, `sound_wasapi.c` | `vslop-screen.exe -sound`: the guest's sound out, the microphone in; its WASAPI loopback and the virtual microphone's feed |
| `tests/test_sound_wine.sh` | both ends of the sound, their threads and sockets, under Wine with pretended sound devices: delay, gaps, a stall, lost devices, hostile messages, when the microphone opens. The two WASAPI files are only compiled there |
| `tools/guest-agent/win/vslop-vdd.c` | the guest's helper for the Virtual Display Driver (install, layout, on/off) and the virtual sound card (`sound-...`) |
| `tools/guest-tools/windows/hcs-prep.ps1`, `install.ps1` (`-Screen`, `-HcsPrep`) | the Windows guest's preparation and the fast view's install |
| `tools/guest-tools/linux/gpup/` | the Linux guest's dxgkrnl (fetch, DKMS), its boot service and staged folder |
| `tests/test_guest_gpup.sh` | the guest side without a VM: the Linux staged folder in a fake root, the disc's VDD extraction, the Windows programs under Wine |
| `tests/test_hcs_wine.sh`, `tests/stub_computecore.c` | vslop.exe -engine hcs end to end under Wine, Hyper-V's compute service stood in for by a logging computecore.dll in a test-only Wine prefix: the calls, their order, the documents, grants and revokes |
| `tests/test_hcs.sh` | the portable parts on Linux: documents (exact text, JSON parse), escaping, every refusal, the VHD read back by qemu-img, the control commands |

The order of HCS calls: grant the VM access to the VHD, create the compute
system (schema 2.7, owner "VirtualSlop", ended when vslop's last handle
closes), start, add the GPU partition (a modify request on
`VirtualMachine/ComputeTopology/Gpu` after the start; a refusal ends the
run: asked for, never silently dropped), wait for the exit, close, revoke.
Shutdown asks through the guest's shutdown integration service first (HcsShutDownComputeSystem with its options), then without options (that form fails on Windows 11 with 0x80070032); power off terminates.

A faster display without RDP was tried on the research branch: a guest
program (no driver) sending the screen over a VM socket to a host viewer,
60 frames a second. On the owner's host it felt as fast as the RDP window,
which needs nothing in the guest, so the RDP window is this mode's
display. The guest-program view stays a later option (games, refresh rates
above 60 Hz).

The code was moved from the research branch's probe programs
(`tools/gpup-hcs/`, research/gpup-hcs), which ran on a Windows 11 host
with an NVIDIA GPU (docs/GPUP_PLAN.md there). The RDP and certificate
details are facts read from NanaBox (MIT); no code was copied.
