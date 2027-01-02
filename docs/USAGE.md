# Using vslop

The full user guide and option reference. The [README](../README.md) has
the overview and a short quick start; the [website's guide](guide.html)
walks through common scenarios. `vslop -help` lists every option of the
build at hand.

Contents:

- [Installing and first run](#installing-and-first-run)
  - [Windows](#windows)
  - [The VM manager (Windows)](#the-vm-manager-windows)
  - [Linux](#linux)
  - [Build hardening and versions](#build-hardening-and-versions)
- [Usage](#usage)
  - [IPv6](#ipv6)
  - [Bandwidth limits](#bandwidth-limits)
  - [Bridged networking](#bridged-networking)
  - [Internal networks](#internal-networks)
  - [Large pages for guest memory (-mem-pages)](#large-pages-for-guest-memory--mem-pages)
  - [USB devices from the host](#usb-devices-from-the-host)
  - [The secure profile](#the-secure-profile)
  - [Sound (-audio)](#sound--audio)
  - [Screenshots and recording](#screenshots-and-recording)
  - [The process sandbox](#the-process-sandbox)
  - [UEFI variables and Secure Boot](#uefi-variables-and-secure-boot)
  - [Config files](#config-files)
  - [Booting Linux](#booting-linux)
  - [VirtualBox disks](#virtualbox-disks)
  - [Disk snapshots](#disk-snapshots)
  - [Disk space](#disk-space)
  - [Shared folders](#shared-folders)
  - [Guest tools disc](#guest-tools-disc)
  - [Adding a disk to a running VM](#adding-a-disk-to-a-running-vm)
  - [Changing the memory while the VM runs](#changing-the-memory-while-the-vm-runs)
  - [Moving Windows to virtio-blk](#moving-windows-to-virtio-blk)
  - [Clipboard and files with the guest (guest agent)](#clipboard-and-files-with-the-guest-guest-agent)
  - [Background VMs: headless, and as Windows services](#background-vms-headless-and-as-windows-services)
  - [VNC](#vnc)
  - [Remote control](#remote-control)
  - [Running test instances from a guest (vslop_mgr.py)](#running-test-instances-from-a-guest-vslop_mgrpy)
  - [Debugging the guest with gdb](#debugging-the-guest-with-gdb)
- [Repository layout](#repository-layout)
- [Testing](#testing)

## Installing and first run

### Windows

1. Enable the hypervisor feature, then reboot. In an Administrator PowerShell:

       Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All

2. Build, from an "x64 Native Tools Command Prompt" (Visual Studio with the
   Windows SDK) or with MinGW-w64 `gcc` on the PATH:

       build.bat

3. Run:

       build\vslop -fda build\bootdemo.img

   A window opens, prints "vslop test OK" and echoes what you type.
   Clicking the window captures the mouse; Right Ctrl releases it. The
   menus and keys are under "The VM window" below.
   Text mode is drawn with vslop's own VGA font (the same pixels as on Linux
   and in screenshots); `-gditext` draws it with Windows' Consolas font
   instead, as earlier versions did.

#### The VM window

The title says which VM this is and which vslop version runs it
(`NAME - vslop 0.6.5`: NAME is the folder of a vslop-manager VM's
`vm.cfg`, or the `-config` file's, or the disk's name)
and what is going on: `Paused`, `CRASHED: why`, a held disk write, a
shutdown under way, `mouse captured (Right Ctrl releases)`, and for a few
seconds what a command did (a screenshot saved and where); `[REC]` in
front while the screen is recorded. Nothing is drawn over the picture.

**The menu bar shows only when asked for** (2026-12-19; `-menu auto`, the
default): the window is its title bar and the guest's picture, and for
the first seconds the title ends in `Right Ctrl: menu`. **Press Right
Ctrl and let it go** (no other key between): the menu bar appears and is
open for the keyboard, as Alt does in Explorer - Machine highlighted,
the arrow keys and Enter or the underlined letters choose. Esc, choosing
a command, clicking into the picture or tapping Right Ctrl again hides
it. The window grows by the bar's height while it shows, so the picture
keeps its size (and moves up if it would leave the screen; a maximized
window cannot grow, there the picture shrinks a little for that time).
The same tap releases a captured mouse. Right Ctrl + a key (below) runs
the command without showing the bar. In full screen the tap opens the
menus as a pop-up in the top-left corner. `-menu always` (vm.cfg `menu =
always`, vslop-manager: Settings > General > "Always show the VM
window's menu bar") keeps the bar shown as before; the tap then only
opens it for the keyboard.

**Every key goes to the guest** - F11, F12, Alt, Alt+F4, F10, Ctrl+Shift+V
- except the **host key, Right Ctrl** (as VirtualBox's default; another
key with `-host-key`, below). Pressed
and let go alone it shows the menu (above) and releases a captured mouse;
held down, the next key is one of the window's commands, and neither key
reaches the guest:

| Right Ctrl + | Does |
|---|---|
| R | Reset the machine - asks first (Reset / Cancel, Cancel the default) |
| P | Pause / resume |
| H | Press the power button: the guest shuts itself down |
| Q | Close the window, as its X (the close dialog below) |
| Del | Send Ctrl+Alt+Del (Windows keeps the real one for itself) |
| V | Type the clipboard's text into the guest (the `-kbd` layout) |
| K | Switch that layout between US and Finnish/Swedish |
| F | Full screen on / off (no frame, no menu bar) |
| A | Fit the window to the guest's screen again |
| E | Save a screenshot (PNG, into the capture folder: "Screenshots and recording") |
| C | Start / stop recording the screen and sound (the same folder) |
| T | Save a snapshot (pauses, saves, resumes) |
| Home | Open the menu as a pop-up |
| W | Send the guest a Windows key (its Start menu; 0.5) |
| D | Insert the guest tools disc into the CD drive (0.5) |
| S | Seamless mode on / off: the guest's windows on the host's desktop (0.7, Windows hosts, native engine) |
| drag (left mouse button) | In seamless mode: move the guest's windows together |

Alt and F10 do not open the window's menu (DOS and Windows programs use
them); Right Ctrl alone or Right Ctrl+Home do.

**Another host key** (0.4.3): a laptop with no Right Ctrl, or a guest
that needs it, picks another with `-host-key K` (vm.cfg `host-key = K`;
vslop-manager: Settings, General, "Host key"). The menu, the title and
Help > Keyboard shortcuts then name that key:

| K | Key | Note |
|---|---|---|
| `rctrl` | Right Ctrl | the default |
| `win` | the Windows key (left) | 0.5; good on a laptop without Right Ctrl. The Windows window takes it before Windows does while it has the focus, so Win+P is vslop's, not Windows' Project panel. Win+L and Ctrl+Alt+Del stay Windows' own. Host+W sends the guest a Windows key (its Start menu) |
| `ralt+rshift` | AltGr and Right Shift held together | 0.5; each alone still reaches the guest (AltGr types @, Right Shift capitals); the shortcut is AltGr+Right Shift+letter |
| `ralt` | Right Alt (AltGr) | the guest no longer gets AltGr: on a Finnish or German layout @, { and the like cannot be typed |
| `rshift` | Right Shift | not advised: a capital letter typed with the right Shift runs a shortcut (P pauses, R resets); vslop warns at start |
| `menu` | the context-menu key | |
| `scrolllock` | Scroll Lock | |
| `lctrl` | Left Ctrl | the guest still has Right Ctrl |
| `lalt` | Left Alt | the guest still has Right Alt (AltGr) |

The Linux window (SDL) takes the same values; with `win` the desktop may
still act on the Super key while the mouse is not captured. Host+W (any
host key) and Input > Send the Windows key give the guest a Windows key.

On a Windows host, Alt+Tab, Alt+Esc and Ctrl+Esc go to the guest while the
VM's window is the active one (0.7), and Alt+Tab and Alt+Esc also while
the mouse pointer is over the guest's picture, without a click. To get to
another program of the host, click it, or switch this off: Input >
Alt+Tab goes to the guest (on again at the VM's next start). In seamless mode they stay the host's.

While the machine is paused the picture is shaded dark with a large
pause mark and "Press HOST+P to resume" below it (0.5).

The menu bar:

- **Machine**: Pause, Reset... (asks), Press the power button, Power off...
  (asks: like pulling the plug), Save state and power off, Save snapshot /
  Load snapshot... (a VM started from its folder, `-config`, with a disk it
  writes: live snapshots in that folder, its disks included, listed by
  name; otherwise files in the `-snapdir` folder, default the working
  folder, which hold no disk contents - loading one asks, and reminds of
  that), CPUs (the CPU limit and count, "Changing the CPUs while the VM
  runs"), Close... (the close dialog).
- **Input**: Send Ctrl+Alt+Del, Type the clipboard's text, Send the
  Windows key, the typing layout (US or Finnish/Swedish, as `-kbd`), Release the mouse.
- **Devices**: USB devices (attach or detach a device that is already
  shared, by its bus ID, and the steps to share one; "USB devices from
  the host" below), Send
  files to the guest... (needs the guest agent and file transfer on for
  the VM: `-agent-files both`), Open received files, Insert disc..., Guest Tools CD (a tick), Eject CD, Attach disk..., Detach
  disk ("Adding a disk to a running VM"), Grow disk ("Making a disk larger
  while the VM runs").
- **View**: Full screen, Fit the window to the guest screen, Seamless
  mode ("Seamless mode" below), Save a screenshot, Start recording / Stop recording ("Screenshots and
  recording").
- **Help**: Keyboard shortcuts, Project website, About vslop (the exact
  version and build date, the features it was built with, the licence).

The menus only use what can change while a VM runs; network changes at
run time are not there yet. In the window's crashed state
(`-on-crash stop`) Reset asks too, and is the way on.

#### Closing the window

The window's close button (X; also the title bar's menu and the taskbar's
"Close window") asks what to do:

- **Keep running in the background**: the window goes away, the VM keeps
  running. vslop puts an icon in the notification area (next to the clock;
  it may be under the "^" overflow arrow): click it to show the window
  again, right-click it for Show window / Shut down the guest / Turn off
  now. vslop-manager's **Open screen** and the control port keep working.
- **Shut down the guest**: presses the VM's ACPI power button; the guest
  shuts itself down and vslop exits when it switches off. The window stays
  open meanwhile (the title says "shutting down"); a guest that does not
  react (DOS, a Linux without logind/acpid) needs the X again and **Turn
  off now**.
- **Turn off now**: what X did before - like pulling the plug.
- **Cancel**.

`-close background|shutdown|poweroff` (`close = ...` in a config file,
vslop-manager's Settings "Closing the window") does one of them without
asking; `-close ask` is the default. Alt+F4 is not the close button: it
goes to the guest, as every other key does. A `WM_CLOSE` from another
program (vslop-manager's **Stop**, `taskkill` without `/f`) still turns the
VM off at once, without a dialog.

The console: vslop.exe is a console program. Started from Explorer it has
a console window of its own, which hides and comes back together with the
VM's window. Started from `cmd` or PowerShell it shares that console:
closing that console window (or pressing Ctrl-C in it) ends vslop and turns
the VM off, also while the VM runs in the background - start it with
`start "" vslop ...` (its own console) or from vslop-manager (no console)
to keep it independent of the shell. If vslop cannot add its icon (no
Explorer running) and the VM has no `-attach` viewer, the window stays
open: there would be no way back to its screen.

### The VM manager (Windows)

`vslop-manager.exe` is a window for people who would rather not type command
lines, like VirtualBox's manager. Run on Windows for 0.2 (2026-12-19):
creating, configuring, starting and stopping VMs, both imports, disk
snapshots, screenshots and recording, the update check. (The script-driven
`tools/vslop_mgr.py` below is a different program.)

1. Extract the Windows ZIP into one folder and start
   `vslop-manager.exe`. **New...** detects the bundled `OVMF_CODE.fd` and
   `OVMF_VARS.fd` beside the manager. On first start, vslop creates a
   private variable store in the VM folder. The **Secure Boot** checkbox
   uses the bundled `OVMF_VARS_4M.ms.fd` template. A single `OVMF.fd`
   remains available for Settings and VirtualBox import.
2. **New...**: a name, the type (Windows 11, Linux (UEFI), Other (BIOS),
   or Linux with the secure profile), a new disk (size
   in GB; it grows as the guest writes) or an existing `.img`/`.vdi`/`.vbox`, and an install
   ISO. With an existing disk, choose **Keep in current location** (the
   default: vm.cfg names the file where it is) or **Move into this VM's
   folder** (a rename on the same drive - nothing is copied; the disk's
   default TPM state, `DISK.tpm` beside it, follows). Move is not offered
   for a `.vbox` (a VirtualBox VM with its own snapshots), for a disk with
   `snapshots.cfg` beside it, for a VirtualBox differencing (snapshot)
   `.vdi` or one that other images use as their parent (its snapshots are
   found where it is), for a `.vdi` whose header is damaged, whose
   dependents cannot be ruled out (a partial scan fails closed), or which
   VirtualBox may know through a nearby `.vbox` or its media registry (the
   checks mirror vslop's own VDI parser and fail closed), for a disk whose
   file name (long or 8.3 alias) is one the VM's own files use, for a
   read-only or otherwise not writable disk, one that is in use, or one on
   another drive; the reason is shown, and when Move was selected but can
   no longer be done, the dialog asks whether to Keep in place explicitly
   (a `.vbox` is always kept in place). If a move or the saving of the new vm.cfg/manager.cfg
   fails, what was moved is moved back, the config files are removed (a
   folder without vm.cfg is not listed as a VM), the new folder is removed
   when possible, and a file that cannot be moved back is named in the
   message with where it stayed. **Import** > VirtualBox is unchanged: it
   always uses the disks where they are.
   The new disk is `disk.img`, a sparse raw image, where the library's
   drive has sparse files (NTFS), and `disk.vdi`, a growing VDI image,
   where it has none (exFAT, FAT32: most USB disks, where a raw image
   would be written out in full) - the dialog says so under the size. The
   disk is made in a small window with a bar and **Cancel** (which stops
   `vslop -create` and removes the new folder); the main window keeps
   drawing meanwhile. **Size...** in Settings works the same way.
3. **Start**. The VM's window opens; its console output goes to
   `console.log` (**Log** shows it). **Stop** closes the VM's window, which
   is like pulling the plug: shut the guest down from inside first (or use
   **Shut down**). The VM window's own X asks first (see "Closing the
   window" above); a VM sent to the background is still listed as running,
   and **Open screen**, **Shut down** and **Stop** work on it.

The main window (2026-12-19) has a toolbar (New, Import, Settings, Service,
Snapshots (see "Disk snapshots" below), Start, Pause (Resume while the VM is paused; 0.5), Shut down, Stop, Reset, Screen, Screenshot, Record (Stop recording
while it records), Captures (see "Screenshots and recording"), Log, Folder, Delete, Preferences;
hover for a tip), the VM list with a tile per guest type and a state dot
(green running, grey stopped, amber in between and paused, red: vm.cfg has an error),
and beside it a details pane with the selected VM's memory, CPUs,
firmware, TPM, disks, network cards, shared folders, display and remote
access. The icons are drawn by the manager itself for the screen's DPI.

**Groups and tags** (0.6): Settings > General gives a VM one group (pick
one the library has, or type a new one) and tags (comma-separated, e.g.
`ci, windows`). The list then has a Group column and is ordered by group
(VMs without one first); a click on a column header orders by that
column, a second click reverses it. **Show:** above the list shows all
VMs, one group or one tag. A group is at most 48 bytes, a tag 32 (16
tags); spaces at the ends are dropped, control and invisible characters
(direction overrides, zero-width spaces) and a comma in a tag are
refused. They are kept in `labels.cfg` in the VM's folder, not in vm.cfg:
vslop and older managers never read it, so the VM starts and loads in
them unchanged ([VM_FORMAT.md](VM_FORMAT.md) "labels.cfg"). `vslop show
NAME` and `vslop list --json` show them too.

**Moving a VM folder.** A VM is its folder: copy or move it whole - to
another drive too - into the library (Preferences) or another library,
and it starts from there. The manager writes every path inside the VM's
folder relative to it (`hda = disk.vdi`, `disk = file=Snapshots/{...}.vdi`,
`tpm = tpm.state`), and the bundled UEFI firmware as `bundled:NAME`
(`bios = bundled:OVMF_CODE.fd`: the file next to vslop-manager.exe, so a
newer vslop unpacked into another folder takes over its VMs). Paths
outside the folder (a shared ISO folder, a VirtualBox disk where it lies)
stay absolute: those files must still be there. A VM saved by an older
manager with absolute paths into its old place is repaired at its next
Start: each missing file found inside the VM's folder now is written
relative to it, a missing firmware of an older vslop folder becomes the
bundled one; the old vm.cfg is kept as `vm.cfg.bak`, and a message (and
console.log's first line) lists what changed. For a VirtualBox VM started
from its `.vbox`, vslop finds the images VirtualBox's registry still names
by their old absolute paths in the `.vbox`'s folder and its `Snapshots`
folder, checked by their UUID ([VM_FORMAT.md](VM_FORMAT.md)).

**Show command line...** (0.6; the VM list's right-click menu, and the
details pane's "Command line" > Show and copy...) shows the exact command
the manager starts the VM with, `vslop.exe -config "...\vm.cfg" -attach ID
-control pipe:ID [extra options]`, quoted for Command Prompt or
PowerShell, with **Copy**. Run it in a terminal to start the VM by hand or
from a script (`vslop start NAME` does the same and also looks up the
VM's USB devices, whose bus IDs change). **Expanded** shows instead the
options vm.cfg turns into, in place of `-config`, for reading: started
that way, vslop uses none of the VM's disk snapshots or a saved state. A
token or password (the control port's token, a VNC password file, a
`token=` in the extra options) is never shown: it reads `<hidden>`. A `%`
in a path is pointed out (cmd.exe expands `%NAME%` even inside quotes).

**Pause** (also in the VM list's right-click menu) stops the selected
running VM's CPUs through its control pipe's `pause`, as the VM window's
Machine > Pause (Host+P) does; nothing is lost, the VM's memory stays,
and **Resume** (the same button) lets it run on. The list then says
"paused". A pause made in the VM window shows there too: the manager asks
the selected VM (`stat`) when it is selected and every 10 seconds.

Each VM is a folder in the library (`%USERPROFILE%\vslop VMs` unless
**Preferences** says otherwise) holding `vm.cfg` (the VM's options in
format 2, see [VM_FORMAT.md](VM_FORMAT.md); older files still load), its
disks, TPM state and `console.log`. **Settings** has a page per category:

| Page | What it sets |
|---|---|
| General | type (Windows 11, Linux, ...), a one-line description (`note =`), the group and tags (0.6, `labels.cfg`), what the window's X does, on a crash, run without a window, always show the VM window's menu bar, `VSLOP_DEBUG` traces (tick boxes: stat, net, keys, intr, ahci, xhci, and exits, vpcount, gpuflush, boot), extra command-line options |
| System | memory, CPUs, whether their number can change while a Linux guest runs (`max-cpus`; off by default), CPU limit, firmware (built-in BIOS or UEFI with OVMF.fd), boot order, keyboard layout, SMBIOS UUID (**Generate**; keep it for the VM's life), nested virtualization, large RAM pages, hardware clock in local time (`rtc = local`: tick it for Windows guests), Hyper-V enlightenments (`hyperv = on`; a feature list already in vm.cfg is kept while ticked) |
| Display | virtio-gpu or the standard VGA only, 3D acceleration (`gpu3d = on`, Linux guests; 0.4.3), USB tablet and keyboard, virtio keyboard and tablet |
| Storage | a list of the boot disk, the CD and up to 8 more disks and CDs (`disk =` lines, vslop's `-drive`): **Add disk...** (an existing `.img`/`.vdi`), **Create disk...** (a new sparse image in the VM's folder, through `vslop -create`; a growing `.vdi` when that drive has no sparse files), **Add CD/DVD...**, **Change...**, **Size...** (makes the selected disk larger at once, through `vslop -resize`, not under a snapshot; while the VM runs through the VM itself, NVMe and virtio-blk disks only, else greyed with the reason below the list), **Remove** (takes it out of the VM, never deletes the file); per disk the controller (IDE, SATA/AHCI, virtio-blk) and read-only; the boot disk's controller (also NVMe, 0.6); the guest tools disc |
| Network | up to 4 cards (`net =` lines): model (virtio-net or Intel e1000e, at most one e1000e), whether the guest may reach this computer, the network (internet and LAN, internet only, this computer only, isolated, an internal network by name, or bridged to a TAP adapter), the DNS box (log, hosts file, sinkhole) and speed limits in and out. Each NAT card has its own NAT (10.0.2.15, 10.0.3.15, ...) |
| Shared folders | a list of folders: the folder (with a folder picker), its name in the guest, read-only, and for Linux guests the owner (uid, gid) |
| Sound | the HD Audio card, its microphone (`mic = on`; off by default) |
| Security | the TPM and its state file, the UEFI variable store (`-bios-vars`, for Secure Boot) |
| Remote display | VNC (`vnc =`, see "VNC" below): the port, whether other computers may connect (then a password file is required), the password file; the control port (127.0.0.1, random token) |
| USB devices | this computer's USB devices the VM gets (`usb-device =`, "USB devices from the host" below) |

Changes take effect at the next start. **Run without a window** starts the
VM headless (`display = none`): **Screen** shows it in a window of
its own, which can be closed while the VM runs on (every VM the manager
starts gets `-attach`, so this works for windowed ones too). **Shut down**
asks the guest agent to shut the guest down, or else presses the guest's
ACPI power button (through the VM's control pipe, else through the
screen's pipe), and offers to terminate after about two minutes;
**Stop** pulls the plug, after asking (No is the default). Every VM the manager starts also gets
`-control pipe:ID` (the same ID as `-attach`): the manager's own **Reset**
and **Shut down** go through that pipe, which only you, SYSTEM and
administrators can open, with no token; the TCP control port in Settings
is only for your own scripts. vslop is started with only its console.log
and NUL handles passed on, none of the manager's other handles.

**Right-click a VM** (0.4) for a menu: Start, Settings..., Snapshots...,
**Save state and power off** (a running VM: `vslop stop DIR --save`; the
list then shows it as `saved` and Start resumes it), **Clone...** (a
powered-off VM: `vslop clone`, with the new name, a progress bar and
Cancel, which deletes what was copied), Delete.... The VM's own window has
**Machine > Save state and power off** too, and its close dialog offers
**Save the state and turn off** for a VM started from its folder with a
disk it writes (see "Save state" under "Disk snapshots"). Settings of a
saved VM can be changed only after a question: a changed setting can keep
the saved state from loading.

**Import** offers three things: a VirtualBox VM, an appliance (OVA/OVF,
0.7.0: "Importing an appliance" below), or a vslop command line.

**Import > vslop command line...** (2026-12-19) turns a command that
starts vslop into a VM in the library. Paste it (`vslop.exe ...`,
`build\vslop ...`, `"C:\path\vslop.exe" ...`, a few lines of a `.bat`
file, or just the options), or **Open...** a `.bat`/`.cmd` file. The text
is read as cmd.exe would run it: `^` (and PowerShell's `` ` ``, sh's `\`)
line continuations, `^` escapes, cmd and C runtime quoting (backslashes
before quotes), `%VAR%` and `%~dp0`; a `cd`/`pushd`/`start /d` line gives
the folder relative paths are from, `set VSLOP_DEBUG=...` the VM's debug
flags; whatever follows an unquoted `&`, `|`, `>` or `<` is the shell's
and is left out (said so).

Every option is then checked by vslop.exe itself (`vslop -check-args
OPTIONS...`: the same option table and value checks a run uses, nothing
started, no file made), and the dialog lists, one line each:

- **Error**: an option vslop does not know, a missing or bad value (with
  vslop's own reason), options that do not go together (`-profile
  secure`'s rules, `-nested` with `-noapic`, nothing to start from), a
  file name vm.cfg cannot hold, `images:`/`disks:` without their folders,
  a relative path without the folder it was run in, a name already in the
  library. Import stays off until none is left.
- **Left out**: options of one run, not of a VM - `-control` (the manager
  gives each VM its own control pipe), `-serial`, `-record`, `-attach`,
  `-service`, `-keys`, `-expect`, `-timeout`, `-trace`, `-create`,
  `-version`... (the option table's `run` flag, and platform options
  vm.cfg has no key for), each with why.
- **Warning**: a file the command names that does not exist (not the
  files vslop makes itself: the TPM state, `-bios-vars`, a recording, the
  capture/snapshot folders), a guessed `images:`/`disks:` folder.
- **Note**: defaults that changed and matter here: UTC is the hardware
  clock's default since 2026-12-19 (for a Windows guest - its name or a
  disk's says "win" - the box "rtc = local" is ticked; untick it if not),
  nested virtualization off, the guest agent on, the `-kbd fi` default,
  the default TPM file DISK.tpm, virtio-net for a Windows guest; options
  kept as extra options (`-vbox-snapshot`, `-guest-tools` without a
  file: vm.cfg has no line for them).

`images:NAME` and `disks:NAME` are `tools/vslop_mgr.py`'s folder names,
not paths: the dialog asks which folders they are (filled in with
`D:\vslop-bench\iso` and `D:\vslop-bench\disks` as a guess when those
exist, with a warning). The **Name** defaults to the disk's file name.

Below the list are the `vm.cfg` that will be written (with the command
it came from as a comment at its top, and the manager.cfg extras) and the
exact command line the manager will run for the VM (`vslop.exe -config
...\vm.cfg -attach ID -control pipe:ID [extra options]`, the same code
Start uses); both read-only and copyable.

Why the disks were in another folder than vm.cfg: an import uses them
where they are unless asked otherwise. The choice:

- **Use the disks where they are** (default): vm.cfg names their paths.
- **Move them into the VM's folder**: a rename, nothing is copied, so
  only when they are on the library's drive; refused while a running VM
  of this manager uses one or any program has it open (another vslop).
- **Copy them into the VM's folder**: only when they fit with 2 GB to
  spare.

With a move or a copy the TPM state (`-tpm`, or vslop's default
DISK.tpm) and the UEFI variable store (`-bios-vars`) go along with the
disk; CDs and read-only disks stay where they are. If a step fails,
what was moved is moved back and the new folder removed.

**Import > VirtualBox VM (.vbox)...** reads a VirtualBox `.vbox` file (read only: the manager never
writes VirtualBox's files) and shows what it found: memory, CPUs,
firmware, TPM, USB, sound, every disk and DVD with its controller, the
network cards and shared folders, and a list of what could not be taken
over or was taken over differently (port forwards, bridged, host-only and
internal networks, network card types vslop does not have, USB filters,
serial ports, VirtualBox's remote display, its UEFI variable store, more
than 4 cards, virtio-SCSI and other controllers). Then either:

- **Use the disks where they are** (the default): nothing is copied; the
  new VM's `vm.cfg` names VirtualBox's `.vdi` files. Never run the VM in
  VirtualBox and vslop at the same time. A disk with VirtualBox snapshots
  is opened through its `.vbox` (vslop reads the chain). A disk the `.vbox`
  names outside its own folder (another drive, a network path) is marked
  `[OUTSIDE the VM's folder]`, and the import asks before using it, in
  place or copied (SECURITY.md AUD-15).
- **Copy the disks into the new VM's folder**: only offered when the disks
  fit on the library's drive with 2 GB to spare; a disk with snapshots is
  never copied.

**Import > Appliance (OVA/OVF)...** (0.7.0) reads an `.ova` or `.ovf`
exported by VirtualBox, VMware Workstation, OVF Tool and others through
`vslop import --dry-run` and shows what it found and the VM it becomes:
system, firmware, memory and CPUs, each disk with its controller, the
network cards, whether the manifest's digests will be checked, and what
is not taken over (or taken over differently). Give the new VM's name and
press **Import**: vslop.exe checks the files, converts the disks into VDI
files in the new VM's folder with a progress bar, and the VM appears in
the list. **Cancel** stops it and removes what was made. An appliance
that asks for Secure Boot when no variables template with Microsoft's
keys is next to vslop is offered without Secure Boot. Details:
"Importing an appliance" below.

**Export as appliance (OVA)...** (0.7.0, in a powered-off VM's right-click
menu) asks where to save the `.ova` (replacing a file there only after
Save As asked), then shows through `vslop export --dry-run` what the
appliance will hold, what does not travel (a TPM's state - suspend
BitLocker first -, snapshots and a saved state), and for each of the VM's
own disks the commands that convert it by hand for QEMU, VirtualBox and
VMware (`qemu-img convert`, `VBoxManage clonemedium`/`convertfromraw`).
**Export** writes the appliance with a progress bar; **Cancel** stops it
and deletes the unfinished file. Details: "Exporting an appliance" below.

The manager refuses to start a VM whose writable disk (the boot disk or a
`disk =` line) another running VM uses; VMs keep running when the manager
is closed and are found again when it starts.

**Double-clicking `vslop.exe`** (2026-12-19) starts `vslop-manager.exe`
from the same folder: vslop.exe is the program that runs one VM from a
command line, and started from Explorer with no arguments it has nothing
to run. If the manager is not in that folder, a message box says so.
From Command Prompt, PowerShell or Terminal, `vslop` alone prints its
options as before. (The test: vslop.exe started with no arguments in a
console no other process shares.)

#### vslop commands

The manager's VMs are also reachable from a command line, as VBoxManage
does it for VirtualBox: a bare word as vslop's first argument is a
command; options for a VM still start with a dash.

    vslop list                       every VM: name, type, state, memory, CPUs, folder
    vslop list --json                the same as JSON (name, folder, os, type, state,
                                     service, memory_mb, cpus, pid)
    vslop show "Windows 11"          its settings, and the command line start runs
    vslop start "Windows 11"         as the manager's Start; returns at once
    vslop start debian --headless    no window (vslop open shows the screen)
    vslop start debian -- -m 4096 -serial tcp:4555   more options for this run
    vslop stop "Windows 11"          a clean shutdown: the guest agent, else the power
                                     button (the manager's Shut down); waits
                                     until it is off (at most 150 s, --timeout S; 0: no wait)
    vslop stop "Windows 11" --force  off now (the manager's Stop)
    vslop open debian                the screen of a VM running without a window
    vslop snapshot debian list       disk snapshots (see "Disk snapshots"):
    vslop snapshot debian take before-update -note "kernel 6.8"
    vslop set debian m=8192 smp=4 rtc=local   change vm.cfg (VM powered off)
    vslop set debian net=user net=user,model=e1000e   two network cards
    vslop set debian --list          every key with its value now
    vslop clone debian "debian 2"    a copy of the VM (powered off)
    vslop import web.ova             an OVA/OVF appliance as a new VM ("Importing an appliance")
    vslop export debian debian.ova   the VM as an OVA appliance (powered off; "Exporting an appliance")
    vslop stop debian --save         save its running state; start resumes it
    vslop usb debian                 this computer's USB devices ("USB devices from the host")
    vslop usb debian attach 0781:5581      plug one into the running VM (shared already)
    vslop usb debian detach 0781:5581
    vslop help

**NAME** is the VM's name as the manager shows it, in any letter case, or
the VM's folder (or its `vm.cfg`). Two VMs whose names differ only in case
are told apart by the exact spelling, or by folder.

**The library** is the manager's: `--library DIR` first, else the
environment variable `VSLOP_LIBRARY`, else the folder in the manager's
Preferences (`%APPDATA%\vslop\manager.cfg`), else `%USERPROFILE%\vslop
VMs`. On Linux: `--library`, `VSLOP_LIBRARY`, the `library` line of
`~/.config/vslop/manager.cfg` (`$XDG_CONFIG_HOME`), else `~/vslop VMs`.

`start` does what the manager does, from the same code: the same command
line (`vslop -config DIR\vm.cfg -attach ID -control pipe:ID` and the VM's
extra options from its Settings), the same refusal when another running VM
writes one of its disks, `console.log` in the VM's folder, and
`running.pid` there, so the manager lists the VM as running (it looks
again when its window is activated) and its Screen, Shut down, Stop and
Reset work on it; a VM the manager started, `vslop stop` stops. A VM
installed as a Windows service is started and stopped through its
service. If vslop ends within 1.5 seconds (a bad option, a missing disk),
`start` prints the end of `console.log` and fails. On Windows the VM is
started outside the terminal's job where Windows allows it, so closing the
terminal does not end the VM.

**`vslop set NAME KEY=VALUE ...`** changes a powered-off VM's `vm.cfg`, as
`VBoxManage modifyvm` and `Set-VM` do. Every key of the VM format
(docs/VM_FORMAT.md; `vslop set NAME --list` shows them with their values)
can be set; an empty value (`smp=`) removes the line, back to vslop's
default. Each value goes through the checks of the manager's Settings
dialog (memory 16 to 1048576 MB, 1 to 64 CPUs, the boot order's letters,
an SMBIOS UUID's form, a control port with a token of 8 characters or
more, a VNC address other than 127.0.0.1 only with a password file that
exists, the disk, shared folder and USB device forms) and then through
vslop's own option table, so a value vslop would refuse at start is
refused here, with vslop's reason (`vslop set: rtc: -rtc: utc or local`).
The keys that repeat (`disk`, `net`, `share`, `usb-device`, `usbdev`):
the first `KEY=VALUE` of a command replaces every line of that key, each
further one adds a line (`net=user net=user,model=e1000e` is two cards;
`disk=` removes every disk line). Switches take `on` or `off`. One
refused value changes nothing; otherwise vm.cfg is written whole as the
manager writes it (its comment lines and the keys not named kept), read
back, and then replaces the old file atomically. A running VM is refused
(it read vm.cfg at its start); so is a vm.cfg that does not read. The
manager's own per-VM extras (debug flags, extra options: manager.cfg) are
not vm.cfg keys and stay in its Settings.

**`vslop clone NAME NEWNAME [--keep-mac] [--linked SNAPSHOT]`** makes a new VM in the library from a
powered-off one (a running VM is refused: its disks change while it
runs). What the clone gets:
- each disk the VM writes (`hda`, `disk` lines that are not CDs or `ro`)
  copied as it is now: through its snapshots (the current state, flat),
  into one image without snapshots - a VDI as a new dynamic VDI with a new
  UUID (`.vbox` disks too: VirtualBox's current state as a `.vdi`), a raw
  image as a raw file; blocks of zeros are not written (the copy is
  sparse). The VM's snapshots are not copied;
- the floppy (`fda`), the UEFI variables (`bios-vars`) and manager.cfg
  copied;
- a new TPM: its state is not copied (`tpm = FILE` gets a file of its own
  name in the new folder, which vslop creates at the first start), so
  BitLocker or Windows Hello in a Windows guest do not carry over;
- a new SMBIOS UUID (`uuid`): to the guest it is another machine
  (Windows may ask to be activated again);
- the same CDs, read-only disks, firmware, kernel, shared folders and VNC
  password file, named by their full path; the output folders (`snapdir`,
  `capture-dir`, `agent-dir`) stay relative: the clone's own.
Each network card of the copy gets a new MAC address (`mac=` on its
`net` line, 52:54:00 and three random bytes), so the two VMs never share
one; `--keep-mac` keeps the source's (each VM has its own NAT, so today
they would not meet anyway).
The copy goes into a temporary folder (`.NEWNAME.clone` in the library)
that is renamed to `NEWNAME` at the end: an interrupted clone leaves no
half VM (the next clone to that name removes the leftover). Before
anything is written, the drive must have room for what the disks hold
plus 256 MB. Progress: `copying FILE: N%` lines; Ctrl-C cancels.

**A linked clone** (`--linked SNAPSHOT`, 0.4; in the manager's Clone...
dialog the "Linked clone" tick box, offered when the VM has snapshots)
copies no disk: each disk the VM writes gets a new differencing VDI in the
clone's `Snapshots` folder on the image that SNAPSHOT of the source froze,
and the clone's vm.cfg names that image by its full path. The clone
starts as the source was when SNAPSHOT was taken, and it takes only the
room its own changes need. Its snapshots.cfg has one snapshot, SNAPSHOT
(marked `linked = 1`), which the clone can restore to but never delete.
The source keeps a list of its linked clones, `linked-clones.cfg` in its
folder; while a clone is in the library, the source refuses to delete or
restore SNAPSHOT and to delete a snapshot SNAPSHOT builds on (the message
names the clone), and vslop-manager refuses to delete the source VM
(naming the clones: delete them first, or make full copies of them with
Clone..., which copies a linked clone's disks as they are now). Deleting
the clone (the manager's Delete...) ends that: a record whose folder has
no vm.cfg is ignored. A `linked-clones.cfg` that does not read refuses
all of these until it is fixed or removed. The two VMs
must stay in the same library folder, and the source must stay where it
is. A linked clone is refused for the `Saved state` snapshot (the next
start uses it up), for a disk added after SNAPSHOT, and while a snapshot
operation of the source is unfinished. Everything else (floppy, UEFI
variables, TPM, UUID, MACs) is as for a full clone.

The other commands only read and start things: none of them makes a VM in
the process they run in, and the process sandbox applies to the started VM
as to any run. Exit status: 0 done, 1 refused or failed (the message says
why).

Linux: `list`, `show`, `start`, `stop`, `snapshot`, `set`, `clone`,
`import`, `export` and `usb` work the same (`usb` lists the USB/IP server's shared devices; vslop never runs `usbipd bind` itself);
`start` without `-attach`: the Linux build has none; the VM's window is
SDL's unless `--headless`); `open` is Windows only (use a window, or
`vnc =`). A bare image name as the first argument (`vslop disk.img`, the
old floppy shortcut) is now an unknown command: use `-fda disk.img`.

#### Importing an appliance

**`vslop import FILE.ova|FILE.ovf [--name NAME] [--dry-run] [--firmware CODE.fd [--vars-template VARS.fd]] [--no-secure-boot]`**
(0.7.0; in vslop-manager: Import > Appliance (OVA/OVF)...) makes a new VM
in the library from an OVF appliance as VirtualBox (File > Export
Appliance), VMware Workstation, OVF Tool and others write it: an `.ova`
(a tar holding the `.ovf` descriptor, an optional `.mf` manifest and the
disks) or an `.ovf` with its files beside it. Only the first virtual
machine of an appliance is imported. `--dry-run` prints what would be
made and makes nothing; without `--name` the VM takes the appliance's
name (characters a VM name cannot hold become `_`; " 2", " 3"... when the
name is taken).

What is taken over, and how:

| In the appliance | In the new VM |
|---|---|
| name (VirtualSystem's id, Name) | the VM's name |
| CPUs, memory (any AllocationUnits) | `smp` (at most 64), `m` |
| UEFI firmware (VirtualBox `Firmware type="EFI"`, VMware `firmware = "efi"`) | `bios = bundled:OVMF_CODE.fd` and a variable store of its own (`bios-vars = OVMF_VARS.fd`, from `bundled:OVMF_VARS.fd`): the firmware that comes with vslop, found next to it or in its `firmware` folder; else vslop-manager's firmware setting; `--firmware`/`--vars-template` name others |
| BIOS | vslop's built-in BIOS |
| Secure Boot (VMware `uefi.secureBoot.enabled`) | the template with Microsoft's keys (`OVMF_VARS_4M.ms.fd`); refused without one, `--no-secure-boot` imports without |
| TPM 2.0 (VirtualBox), a TPM item, Windows 11 or Server 2022 and later | `tpm = tpm.state` (a new, empty TPM) |
| operating system (CIM id, `vbox:OSType`, `vmw:osType`) | the icon; Windows: `rtc = local` and the USB tablet |
| IDE controller | `ide` |
| SATA/AHCI controller | `ahci` |
| NVMe controller | `nvme` for the first disk (one namespace), `ahci` for the others |
| SCSI and other controllers | `ahci` (noted: a Windows guest may need its AHCI driver turned on before the export) |
| hard disks | VDI files in the VM's folder (the first boots); a disk without a file: a new, empty VDI |
| CD/DVD drives | the image from the appliance copied as it is; an empty drive is left out (vslop's CD drive is there) |
| network cards (at most 4) | NAT; the first Intel card `e1000e`, the others virtio-net (vslop has one e1000e); bridged, host-only or named networks noted |
| USB controller, sound card | `usb`, `audio` |
| floppy, serial and parallel ports, other hardware | not taken over (noted) |

The first disk's controller sets `hd-bus` when it is not vslop's default
for the firmware (IDE with the BIOS, AHCI with UEFI). Paths in the new
vm.cfg are relative to its folder, as vslop-manager writes them.

Disk formats read (the format is taken from the file's bytes, and must
match what the descriptor says): VMDK streamOptimized (VirtualBox's and
VMware's export format: deflate-compressed grains) and monolithicSparse,
a VMDK text descriptor with FLAT, SPARSE and ZERO extents in the package,
VHD fixed and dynamic, VDI, and raw images; a file compressed with gzip
(`ovf:compression`) or cut into pieces (`ovf:chunkSize`). Refused with a
message: snapshot deltas (a VMDK with a parent, a differencing VHD or
VDI: export the VM with its snapshots merged), QCOW2, VHDX, and disks
larger than 16 TB (vslop's largest VDI). Blocks of zeros are not written:
the copy takes the room the data needs, and a disk's empty areas are
skipped without being read.

Checks, before anything is written:
- **The manifest**: when the package has one (`.mf`), every file the
  import reads - the descriptor, each disk, each piece - must be listed
  with a SHA-1, SHA-256 or SHA-512 digest that matches, or nothing is
  imported (the message names the file). Without a manifest the import
  says it could not check the files. A signature (`.cert`) is not
  checked; the output says so.
- **The package is untrusted**: a tar member that is a link, a folder or
  a device, a name with a folder part, `..` or an absolute path, two
  members of one name, a descriptor file name (`ovf:href`) that is not a
  plain name in the package (a folder, `..`, a URL), and next to an
  `.ovf` a file that is a link out of its folder are refused; the XML is
  read without DTDs or entities (no external files); sizes and counts are
  bounded (the descriptor 16 MB, the manifest 1 MB, 256 members, 16
  drives), and a compressed grain or file may never unpack to more than
  its declared size, nor a gzip file to more than the drive's free space
  less 256 MB.
- **The space**: the drive must have room for what the disks hold plus
  256 MB.

The work goes into a temporary folder (`.NAME.import` in the library)
renamed to `NAME` at the end; a failure or Ctrl-C leaves no half VM.
Progress: `checking FILE: N%` while the digests are computed, then
`copying FILE: N%`. Exit status: 0 done, 1 refused or failed.

#### Exporting an appliance

**`vslop export NAME FILE.ova [--force] [--dry-run]`** (0.7.0; in
vslop-manager: a VM's right-click menu, Export as appliance (OVA)...)
writes a powered-off VM as an OVA appliance that VirtualBox (File >
Import Appliance), VMware Workstation (File > Open) and vslop import
read: a tar holding the OVF 1.0 descriptor (`NAME.ovf`), a manifest
(`NAME.mf`, a SHA-256 digest of every other file) and each hard disk as a
streamOptimized VMDK (`NAME-disk1.vmdk`, ...: 64 KB grains,
deflate-compressed, grains of zeros left out, so an empty area costs
nothing). The file names inside come from FILE's name (letters, digits,
`-`, `_`, `.`). `--dry-run` prints the summary below and writes nothing.

Each disk goes as the VM sees it now: under disk snapshots
(snapshots.cfg) or VirtualBox snapshots (a `.vbox`), the current state of
the chain, not the base file. Raw images, VDI files, `.vbox` chains and
one-file VMDKs (monolithicSparse, streamOptimized) are read, and so are
VHD and VHDX disks with their differencing files. A VM of the HCS engine
(`engine = hcs`) goes with the VHD made from its image, once there is one,
as UEFI with Secure Boot (unless `secure-boot = off`).

What goes into the descriptor:

| In the VM | In the appliance |
|---|---|
| name | VirtualSystem's id and Name (XML-escaped; control characters become `?`) |
| `os` / icon | the CIM operating system id, VMware's `vmw:osType` and VirtualBox's `vbox:OSType` (Windows 11, Windows, Linux, other) |
| `smp`, `m` | CPUs, memory in MB |
| UEFI (`bios =` an OVMF file) | VMware's `firmware = "efi"`; Secure Boot (a variables template with Microsoft's keys) as `uefi.secureBoot.enabled`; older VirtualBox versions do not read these keys: check EFI in the VM's settings after the import |
| boot disk and `disk =` lines | hard disks on IDE, SATA (AHCI; virtio-blk disks go here too) or NVMe controllers, as in the VM |
| CD drives | empty CD drives (the image is not exported) |
| network cards | NAT cards, Intel E1000 (the card both VirtualBox and VMware have) |
| `usb`, `audio` | a USB controller, a sound card |

What does not travel, and the summary says so: **the TPM's state** (the
VM gets a new, empty TPM: suspend BitLocker in a Windows guest first,
`manage-bde -protectors -disable C:`, or have its recovery key at hand),
**snapshots and a saved state** (the memory: each disk goes as it is
now), shared folders, USB devices from the host, floppies.

The summary also gives, for each of the VM's own disk files, the commands
that convert it by hand instead: `qemu-img convert -f FMT -O qcow2` for
QEMU, `VBoxManage clonemedium disk` (a VDI, VMDK, VHD or VHDX) or `VBoxManage
convertfromraw` (a raw image) for VirtualBox, and `qemu-img convert -O
vmdk -o subformat=monolithicSparse` for VMware. These read the file
vm.cfg names: under disk snapshots that is the state before the first
snapshot (the summary says so); the appliance has the current state.

Refused: a running VM (its disks change while it runs: shut it down
first), a FILE not ending in `.ova`, an existing FILE without `--force`, a
disk missing or in use, a disk larger than 16 TB. The appliance is
written to a temporary file beside FILE (`.FILE.part`) and renamed at the
end: a failure, a full drive or Ctrl-C leaves FILE as it was (with
`--force`, the old file is removed just before the rename). Progress:
`exporting NAME-disk1.vmdk: 1.2 GB of 3.4 GB (35%)`. Exit status: 0 done,
1 refused or failed.

#### Updates

At its first start the manager asks whether it should check for new
versions once a day; until you answer, and after No, it contacts nobody.
**Preferences > Updates** changes that and has:

- **Channel**: **Stable releases** (the default), **Release candidates**
  (test versions of the next release, plus the stable releases; a short
  note when you choose it) or **Development builds** (built from every
  change that passes the automatic tests, untested on the Windows
  hypervisor, and they may break your VMs or their files: you are warned
  and Cancel is the default). docs/RELEASING.md explains the channels.
- **Check now**: checks the channel shown, even with daily checks off,
  and shows a version you skipped again.

A check asks `api.github.com` over HTTPS which releases of VirtualSlop
exist (`/repos/c0nfund0/VirtualSlop/releases/latest` for Stable,
`/releases?per_page=20` otherwise). The request carries the User-Agent
`vslop-manager/VERSION` and nothing else about you or your VMs: no
cookies, no Windows credentials, no identifiers; like every connection it
shows your IP address to GitHub. A newer version opens a window with its
number, date and release notes, and three buttons: **Open release page**
(the browser, on github.com), **Later** (asks again at the next check),
**Skip this version** (not offered again; a newer one is). Nothing is
downloaded or installed: you download from the release page and replace
the programs yourself. A failed automatic check only leaves a note in the
status line at the bottom. The settings are in `manager-update.cfg` next
to the manager's own settings (`%APPDATA%\vslop`).

### Linux

Needs `gcc`, `make` and read/write access to `/dev/kvm`.

    make
    build/vslop -fda tests/bootdemo.img

With SDL2 (optional, see below) and a desktop, a window opens like the
Windows one: the same picture and the same host key (Right Ctrl, see "The
VM window" below), but no menu bar: Right Ctrl+Home lists the keys on the
terminal, and Right Ctrl+R resets only when pressed twice within 5 s (the
title asks). No snapshots from this window: the control port does those;
Right Ctrl+E saves a screenshot and Right Ctrl+C starts or stops a
recording, as on Windows. Closing it presses
the guest's power button (the title then says "shutting down"); closing it
again turns the VM off at once (`-close poweroff`: at once the first time,
`-close shutdown`: the power button every time). There is no "background"
on Linux: SDL has no notification area to come back from - use `-display
none` and the control port for that.
Without SDL2, without a desktop, with `-display term`, or for scripted runs
(`-keys`, `-expect`, ...), the guest's text screen is drawn in the terminal
instead; Ctrl-] quits.

SDL2 is used when `pkg-config --exists sdl2` (Debian/Ubuntu: `libsdl2-dev`).
With only the SDL2 runtime library installed and no root,
`tools/fetch_sdl2.sh` puts the headers into `build/third_party/sdl2`, where
`make` finds them (from one pinned libsdl2-dev package, its SHA-256
checked). `make NOSDL=1` builds without.

`make` also cross-compiles `build/vslop.exe` and `build/vslop-manager.exe`
when MinGW-w64 is installed, so `build/` can be copied to a Windows machine
as it is.

### The VM manager (Linux)

`vslop-manager` (0.7; in the Linux release archive) is the Windows
manager's counterpart for a Linux desktop: the same window, toolbar,
details pane, dialogs and words, on the same VM folders and `vm.cfg` (see
"The VM manager (Windows)" above for what each button does). It is a
native GTK 3 program and needs no Wine. Build it with GTK's headers
(Ubuntu and Debian: `libgtk-3-dev`) and, for VMs with a window, SDL2's:

    sudo apt install gcc make pkg-config libgtk-3-dev libsdl2-dev
    make build/vslop build/vslop-manager
    build/vslop-manager

`make` alone does not build it, and nothing else needs GTK.

- It runs the `vslop` next to it, else the one in `PATH`. A bar above the
  list says when there is none, when it is too old or was built without
  SDL2 (its VMs then have no window: use VNC), and when `/dev/kvm` cannot
  be used, with the group to join (`sudo usermod -aG kvm $USER`, then log
  out and in).
- The library is the one `vslop list` shows: `--library DIR`, or the
  folder in Preferences (`~/.config/vslop/manager.cfg`). VMs are started,
  stopped, copied and snapshotted by running `vslop start`, `vslop stop`,
  `vslop snapshot` and so on, so both can be used on the same VMs at the
  same time. A VM keeps running when the manager is closed.
- **Start** (or a double click) opens the VM's window; the menu under the
  right mouse button also has **Start without a window**, **Save state
  and power off**, **CPUs...**, **Memory...**, **Clone...**, **Export as
  appliance (OVA)...** and **Show command line...**.
- **Settings** has the pages General, System, Display, Storage, Network,
  Shared folders, Sound, Security and Remote display. Options of `vm.cfg`
  that no page shows (USB devices of the host, the Windows engines) are
  kept as they are.
- **Delete** asks first, names what it would delete, and offers to take
  the VM off the list only. Disks outside the VM's folder are never
  deleted.

Not there yet, compared with Windows: the USB page, the check for new
versions, and importing a VirtualBox VM or a vslop command line (appliances
in OVA and OVF files can be imported). There are no `.deb` or `.rpm`
packages.

### Build hardening and versions

Every program is built hardened: on Linux with stack canaries,
`_FORTIFY_SOURCE`, PIE, full RELRO, a non-executable stack and CET
markers; with MinGW-w64 with stack canaries (GCC's libssp, linked in
statically) and 64-bit ASLR and DEP; with MSVC (`build.bat`) with `/sdl
/GS /guard:cf` and `/DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT`.
`make HARDEN=0` builds without, for debugging or comparison (`make
bench` showed no measurable difference). `python3 tools/check_hardening.py
build/vslop build/*.exe` shows what a built file has (`--msvc` for the
MSVC build's CFG and CET); `tests/test_hardening.sh` checks it in `make
test`.

`vslop -version` prints the version: the release number (`src/version.h`)
and, for a build from a checkout, which commit it is - `0.2.0
(v0.2.0-13-g2373ce10c0)` is 13 commits after 0.2.0, at commit
2373ce10c0, with `-dirty` when the tree had uncommitted changes (until the
first tag exists the count starts at the commit that set the number). A
second line says what the build was linked with: `features: tpm sdl`
(`tpm`: libtpms, so `-tpm` works; `sdl`: the Linux window); a third the
build date, `built: 2026-12-19`. The same is in the help text, the VM
window's Help > About, vslop-manager's title, and on Windows in
Explorer's Properties > Details of `vslop.exe` and `vslop-manager.exe`
(the file's version is X.Y.Z.N, N the commit count).
`tools/version_info.sh` (build.bat on Windows) works it out. Changes are listed in [CHANGELOG.md](../CHANGELOG.md); how a release
is made, in [docs/RELEASING.md](RELEASING.md).

## Usage

    vslop [-m MB] [-fda floppy.img] [-hda disk.img] [-cdrom disc.iso] [-boot cda]
    vslop -kernel bzImage [-initrd FILE] [-append "CMDLINE"] [-m MB]
    vslop -bios OVMF.fd [-cdrom disc.iso] [-hda disk.img] [-kernel bzImage ...]
    vslop -config vm.cfg [more options]
    vslop -create disk.img|disk.vdi|disk.vhdx SIZE_MB
    vslop -compact disk.img|disk.vdi
    vslop -resize disk.img|disk.vdi|disk.vhd|disk.vhdx SIZE

**Defaults (changed 2026-12-19):** what a VM gets without asking, and how
to turn each off.

- **Nested virtualization stays off** unless asked for: `-nested` (config
  `nested = on`; vslop-manager: Settings, "Nested virtualization") gives
  the guest VT-x / AMD-V so it can run its own hypervisor (Hyper-V, WSL2,
  KVM). Not on by default because a Windows 11 guest that sees VT-x/AMD-V
  turns on VBS / Memory integrity by itself, which runs Hyper-V inside the
  guest: slower, and its snapshots then carry the guest hypervisor's
  state (format 7; see `-nested` below).
- **The guest agent's port is on** (virtio-serial, PCI 00:06.0: clipboard
  and files with `vslop-agent` in the guest). `-agent off` (or `-noagent`;
  config `agent = off`). Not with `-profile secure` unless `-agent`.
- **The hardware clock is UTC** (`-rtc utc`). **Windows guests need `-rtc
  local`** (config `rtc = local`), or their clock is off by the host's UTC
  offset: Windows keeps local time in the hardware clock. Add it to every
  existing Windows VM's command line or vm.cfg (vslop-manager writes it
  into new Windows 11 VMs), or set Windows to UTC once from inside the
  guest: `reg add HKLM\System\CurrentControlSet\Control\TimeZoneInformation
  /v RealTimeIsUniversal /t REG_DWORD /d 1` and restart.
- **The keyboard layout for typed text is Finnish/Swedish** (`-kbd fi`):
  Right Ctrl+V in the window and the control port's `keys`. `-kbd us` for a guest set to
  the US layout.
- **A TPM comes with UEFI and a disk**: with `-bios` and `-hda` and no
  `-tpm`, the TPM's state is kept next to the disk in the disk's name +
  `.tpm` (`win11.img.tpm`, `DEV.vbox.tpm`), created if missing, owner-only
  like any `-tpm` file. `-tpm none` (config `tpm = none`): no TPM; `-tpm
  FILE` as before. None for a read-only disk or `-vbox-snapshot` (a note
  says why), none under `-profile secure` unless `-tpm FILE`, and none in a
  build without libtpms (a note). An existing VM that used `-tpm FILE`
  keeps using FILE; one that had no TPM gets one (`-tpm none` to keep it
  without).

| Option     | Meaning |
|------------|---------|
| `-config FILE` | Options from a config file (below); options after it on the command line win |
| `-check-args OPTIONS...` | First on the line: check the options with the same table and value checks a run uses, start nothing, make no file; one tab-separated line per option on stdout (`ok I N CLASS -name`, `bad I N CLASS -name WHY`, `unknown I`, then `error WHY` for options that do not go together, `end`). CLASS: `vm` (a vm.cfg setting), `run` (one run's: `-control`, `-serial`, `-record`, `-keys`...), `extra`. vslop-manager's command-line import reads it (`src/core/options.h`) |
| `-fda`, `-hda`, `-cdrom` | Floppy image, hard disk image (raw, a VirtualBox `.vdi`, or a VM's `.vbox`), ISO image |
| `-cd-drive [on\|off]` | Without `-cdrom` or `-guest-tools`, an empty CD drive all the same, for a disc put in while the VM runs (0.7; on by default; "Changing the disc while the VM runs"). `off`: no CD drive |
| `-drive FILE[,bus=ide\|ahci\|virtio\|nvme][,media=disk\|cdrom][,ro]` | One more disk or CD, up to 8 `-drive`s (2026-12-19). The first disk is the boot disk (as `-hda`), the first CD the boot CD (as `-cdrom`) when nothing else took those places; the rest go on the first free AHCI port (0-5), IDE position (4) or virtio-blk slot (3: PCI 00:12.0-00:14.0, one device each). `bus=` defaults to the hard disk's controller (`-hd-bus`; AHCI when that is NVMe); a CD goes on `ide` or `ahci`; `bus=nvme` only for the first disk (the NVMe controller has one namespace, 0.6). `ro` opens the image read-only. Raw images and VirtualBox `.vdi` files. The serial numbers the guest sees count up (`VSLOP-HD-0002`, `VSLOP-VD-0003`, ...), so Linux's `/dev/disk/by-id` names stay put. `FILE` may also be given as `file=FILE` after the options. In a VM file: `disk = ...` lines (docs/VM_FORMAT.md). Machine snapshots (`snapshot save`) hold them (0.3) |
| `-vbox-snapshot NAME` | With a VirtualBox VM: start from this older snapshot, writes kept in memory (see "VirtualBox disks") |
| `-boot`    | Boot order, letters `a` floppy, `c` hard disk, `d` CD (default `cda`) |
| `-m`       | Guest RAM in MB (default 512) |
| `-kernel`, `-initrd`, `-append` | Start a Linux kernel directly; see below |
| `-bios`    | Start a UEFI firmware image (OVMF) instead of the built-in BIOS; the window shows its screen, the console its serial port |
| `-bios-vars FILE` | UEFI variables (boot entries, Secure Boot keys) kept in FILE across runs: the firmware's variable store becomes a flash chip and FILE holds just that store. See "UEFI variables and Secure Boot" below. Without it, every run starts from `-bios`'s own variables, as before |
| `-bios-vars-from T` | With `-bios-vars FILE`: while FILE does not exist, create it from the store T (read only, e.g. `OVMF_VARS_4M.ms.fd`), so no copy is needed first; once FILE exists T is not used |
| `-ahci`, `-ide` | Controller for the hard disk and CD: AHCI (SATA; default with `-bios`) or IDE (default otherwise) |
| `-hd-bus ide\|ahci\|virtio\|nvme` | Controller for the hard disk (`-hda`) alone. `nvme` (0.6): an NVMe 1.4 controller at PCI 00:10.0 (1B36:0010, class 010802h) with `-hda` as namespace 1 - Windows 10/11 (stornvme) and Linux (`/dev/nvme0n1`) have the driver built in, OVMF boots from it, the built-in BIOS reads the same image through INT 13h; TRIM (Dataset Management), Write Zeroes, real flushes; a full or pulled host drive pauses the machine as for the other controllers; machine snapshots hold it. Other `-drive` disks cannot go on it. `virtio`: a virtio-blk disk at PCI 00:07.0 (1AF4:1042) - fewer VM exits per request, TRIM and write-zeroes, real flushes to the host drive; the CD stays where `-ahci`/`-ide` put it. Linux has the driver (`/dev/vda`); OVMF boots from it, and so does the built-in BIOS (INT 13h reads the same image). Windows needs viostor from the guest tools disc first - see "Moving Windows to virtio-blk" below. `ahci`/`ide` as `-ahci`/`-ide` for the hard disk. In `-config`: `hd-bus = virtio`; vslop-manager: Settings, Storage, "Boot disk controller". Default unchanged (AHCI with `-bios`, else IDE) |
| `-virtio-blk-empty` | An empty, read-only virtio-blk disk at 00:07.0 while `-hda` stays on AHCI/IDE: Windows installs viostor on it before its disk moves to `-hd-bus virtio` (see "Moving Windows to virtio-blk"). Ignored with `-hd-bus virtio` |
| `-net user` | virtio-net network card with built-in NAT: the guest gets 10.0.2.15 by DHCP and reaches the internet and the LAN through the host's ordinary sockets; no admin rights needed. **To the outside, the guest's traffic is this host's traffic**: it leaves from the host's own IP address (and, on a LAN, as the host), so servers, firewalls, logs and abuse reports see the host doing whatever the guest does. It **cannot reach this host** (since 2026-12-18): 10.0.2.2 and the host's own addresses (its LAN address too) are refused, so it reaches no control port, COM1 port or other service listening on the host. DNS through 10.0.2.3 works. The NAT's limits, so a guest cannot use up the host's sockets: 1024 TCP connections (at the limit the one quiet longest is reset if quiet for 10 s, else the new one is refused), 100 new connections a second in bursts of 400, 128 connects in progress, 512 UDP sockets (the quietest is closed). `VSLOP_DEBUG=net` counts what the limits did. Default `-net none` |
| `-net user,host` | The same, and the guest may reach this host: 10.0.2.2 is the host's 127.0.0.1 (what `-net user` did before 2026-12-18, and QEMU's default). Only for a guest that needs it, such as the stable development instance that drives `vslop_mgr.py` (see below). **Any VM with `,host` reaches this host's loopback services**: 10.0.2.2 is 127.0.0.1, so the guest can connect to anything listening there - this VM's and every other VM's `-vnc` (a passwordless one gives it their keyboard and screen; vslop refuses a passwordless `-vnc` while `,host` is on), `-control` and `-serial tcp:` ports (they need their token), `vslop_mgr.py`, and anything else on 127.0.0.1. In `-config`: `net = user,host`; in vslop-manager: Settings, Network, a card's "Guest can reach this computer". `,nohost`, the old way to ask for today's default, is still accepted and changes nothing |
| `-net user,restrict=internet` | The public internet only: also refuses the LAN (10/8, 172.16/12, 192.168/16: router, NAS, printers), link-local 169.254/16 (a cloud host's metadata service at 169.254.169.254), carrier-grade NAT 100.64/10, 192.0.0/24 and 198.18/15. DNS through 10.0.2.3 still works. Combines with `host`. vslop-manager: a card's Network "Internet only, not the local network". Over IPv6 (0.4) it refuses the unique local addresses fc00::/7 and any address on one of this host's own IPv6 networks; see "IPv6" below |
| `-net user,restrict=hostonly` | This computer only (0.4): the guest reaches 10.0.2.2 (this host's 127.0.0.1, as with `,host`, which it implies) and DNS through 10.0.2.3, nothing else - no LAN, no internet, not the host's other addresses (TCP is reset, UDP and ping dropped). For a guest that should talk to a service on this computer and nowhere else. `,nohost` with it is refused. With `-profile secure` (which never gives the host) only DNS is left. vslop-manager: "This computer only" |
| `-net user,restrict=isolated` | No network at all (0.4): DHCP still gives the guest its address, ping to 10.0.2.2/.3 is answered, and DNS through 10.0.2.3 (and the IPv6 one, ::3) is answered by the NAT itself - every name "does not exist" (NXDOMAIN) - so nothing, not even a DNS query, leaves this computer. Every other packet is dropped (TCP reset); `,host` is ignored. vslop-manager: "Isolated" |
| `-net user,capture=FILE[,capture-max=MB]` | Packet capture (0.4): every Ethernet frame the card sends and receives, into FILE as pcap (Wireshark, tcpdump), from the start. FILE is made new (Linux mode 0600, Windows readable by you only); an existing FILE is emptied and reused only if it is a plain file of yours with one link - a link, folder, device or pipe is refused and vslop does not start. FILE cannot contain a comma. The file stops at `capture-max` MB (1-1048576, default 1024) with one log line. Frames are written by a thread of their own; if the disk falls behind by more than 4 MB, frames are dropped and counted (`stat`), the guest is never slowed. A virtio-net card's 64 KB TCP segments appear whole, their checksums not filled in (Wireshark: turn off checksum validation). Per card: also on `-nic`. In a VM file: `net = user,capture=FILE` (FILE inside the VM's folder: an absolute path or `..` is refused; vslop-manager's import keeps the file name only). While running: the control port's `capture start|stop` |
| `-net user,dns-hosts=FILE` | DNS control (0.4): the card's DNS server 10.0.2.3 answers names in FILE itself, a hosts file: `IP name ...` (`10.1.2.3 intranet.example`), `IP *.example.com` (every name under example.com, not example.com itself; the longest matching wildcard wins, an exact name before any wildcard), `block name` or `0.0.0.0 name` (the name does not exist: NXDOMAIN). `#` starts a comment. IPv6 addresses too (0.4): `2001:db8::7 intranet.example`; a name may have one IPv4 and one IPv6 address (two lines), and gets the IPv4 one for A queries, the IPv6 one for AAAA queries, an empty answer for a family it has no address of and for any other type; otherwise the first entry for a name wins. An IPv6 address with a `%zone` (link-local, `fe80::1%eth0`) is left out with a note. At most 1 MB and 10000 names, a name at most 253 characters, labels 63; a file over that, a NUL byte or a malformed line stops vslop with the line's number. Read at start (before the sandbox); the control port's `dns reload` reads it again (a file that does not parse leaves the old entries in use). FILE cannot contain a comma. In a VM file: `net = user,dns-hosts=FILE` (inside the VM's folder); vslop-manager: a card's "Hosts file", which copies a file from elsewhere into the VM's folder as `dns-hosts.txt` |
| `-net user,dns=sinkhole:IP` | Every A query that the hosts file does not answer gets IP (other types an empty answer). IP may be an IPv6 address (0.4): AAAA queries get it; give `dns=sinkhole:` twice for one address of each family: a malware lab's fake internet, with `redirect=` to a server on this computer. With `restrict=isolated` it is the only way a name resolves; without it, nothing reaches the real resolver either. vslop-manager: a card's "Sinkhole" |
| `-net user,redirect=IP:PORT-HOSTPORT` | The guest's TCP connections and UDP datagrams to IP:PORT go to this computer's 127.0.0.1:HOSTPORT instead (0.4), replies come back from IP:PORT. IPv4 only: an IPv6 connection is never redirected (with a sinkhole, give it an IPv4 address only, so the guest connects over IPv4). Allowed with every `restrict=` mode, isolated too (the one way out of it), and without `,host`; vslop listens on nothing for it. IP: an IPv4 address, not 0/8, 127/8, 224/4 and up, nor the card's own 10.0.N.0/24; ports 1-65535; at most 16 per card, each IP:PORT and each HOSTPORT once. Example: `-net user,restrict=isolated,dns=sinkhole:192.0.2.80,redirect=192.0.2.80:80-8080` sends every web request by name to the web server on this computer's port 8080 |
| `-net user,dns-log[=FILE][,dns-log-max=MB]` | The guest's DNS queries to 10.0.2.3 (and ::3 over IPv6) in a text file (0.4), a line each once its answer is known: `2026-12-20T12:34:56Z A example.com 93.184.216.34 resolver` - time (`Z`: UTC, with `-rtc utc`), type, name, answer (the address, an AAAA query's IPv6 address, `NXDOMAIN`, `NODATA` for an answer with no address, `SERVFAIL`, `REFUSED`, `FORMERR`, `NOTIMP`, `no-reply` after 5 s, `sent-on` for a query the NAT could not read and passed on), source (`hosts`, `sinkhole`, `resolver`, `isolated`, `nat`). Every byte of a name other than letters, digits, `-`, `_` and `.` is written `\xHH`, so a line is printable text. Without FILE: `vslop-YYYYMMDD-HHMMSS-dns.log` (`-cardN-dns.log` for cards after the first) in the capture folder. FILE is made as `capture=` makes its file (new, yours only; a link refused). At most 100 lines a second (bursts of 500): the rest is counted in one `# N queries not logged` line; the file stops at `dns-log-max` MB (1-4096, default 64) with one log line. Only logging changes no answer. While running: `dns log [CARD] [N]`, `stat`. vslop-manager: a card's "Log the guest's DNS queries" |
| `-net internal=NAME[,model=virtio\|e1000e][,mac=M][,capture=FILE[,capture-max=MB]]` | A card on internal network NAME (0.4): every VM of this user on this computer with a card on NAME is on one virtual switch with it, and the guests reach each other and nothing else - no NAT, no DHCP, no DNS, no host, no internet. Give the guests static addresses, for example 192.168.200.1, .2, ... with netmask 255.255.255.0, or run a DHCP server in one of them. NAME: 1 to 32 letters, digits, `-`, `_` or `.` (not first or last), not a Windows device name (`con`, `nul`, `com1`...). At most 16 cards on one network. `model=`, `mac=` and `capture=` as for `-net user` (an explicit `mac=` replaces the address made from the VM's UUID); the NAT's options (`host`, `restrict=`, `dns...`, `redirect=`) are refused here. `-nic internal=NAME` adds such a card beside others; a VM can have NAT cards and internal cards. See "Internal networks" below. In a VM file: `net = internal=NAME`; vslop-manager: a card's Network "Internal network" and its name |
| `-net bridge,ifname=NAME[,model=virtio\|e1000e][,mac=M][,capture=FILE]` | A card on this computer's LAN (0.6): the guest is a machine of its own there, with its own MAC address (from the VM's UUID) and an address from the LAN's DHCP server. NAME is a TAP adapter the owner made and bridged with the LAN adapter once (Linux: a tap owned by your user; Windows: a TAP-Windows adapter). **The guest is reachable from the LAN.** See docs/BRIDGED_NET.md. In a VM file: `net = bridge,ifname=NAME` |
| `-net ...,rate=10M`, `rate-in=`, `rate-out=` | Bandwidth limit of the card (0.6), in bits a second with k, M or G (64k to 100G): `rate=` both ways, `rate-in=` to the guest, `rate-out=` from it. Every card kind; each card has its own. Frames over the rate wait (up to a fifth of a second's worth) instead of being dropped; `stat` shows "rate card N: ..." |
| `-nic user[,host][,restrict=...][,model=virtio\|e1000e][,mac=M][,capture=FILE][,dns-...][,redirect=...]`, `-nic internal=NAME[,...]` | One more network card, up to 4 cards with `-net`'s (2026-12-19). Each card has its own NAT and its own network: the second gets 10.0.3.15 (gateway 10.0.3.2, DNS 10.0.3.3), the third 10.0.4.x, and so on, and its own MAC (52:54:00:12:34:57, ...58, ...). `host`, `restrict=`, `model=`, `capture=`, `dns-hosts=`, `dns=`, `dns-log` and `redirect=` per card, as for `-net`; a typical use is one card that may reach this computer and one that may not. Only one card can be an e1000e; the second to fourth cards sit at PCI 00:15.0-00:17.0 (the first at 00:04.0). `-net none` drops them. In a VM file: a second `net = ...` line. Machine snapshots (`snapshot save`) hold every card (0.3) |
| `-net user,ipv6=on\|off` | IPv6 in the NAT (0.4), **on by default**; `ipv6=off` drops every IPv6 frame, as before 0.4. Also on `-nic` and in a `net =` line. See "IPv6" below |
| `-net user,mac=52:54:00:AB:CD:EF` | The card's MAC address (0.4; also on `-nic` and in a `net =` line): six hex bytes with colons, a unicast address, not all zero. Without it card 0 is 52:54:00:12:34:56 and each further card one more. `vslop clone` gives each card of the copy a new random one (52:54:00:xx:xx:xx) unless `--keep-mac` |
| `-net user,model=e1000e` | the Intel e1000e instead of virtio-net, the default since 2026-12-18 (combines with the options above). virtio-net has far fewer VM exits per packet and 64 KB TCP packets both ways; Linux has its driver, Windows needs NetKVM from the guest tools disc (`-guest-tools`) - use `model=e1000e` for a Windows guest without it, or for Windows setup |
| `-kbd fi\|us` | The guest's keyboard layout, for text typed into it (Right Ctrl+V in the window, the control port's `keys`): Finnish/Swedish (default since 2026-12-19) or US. `-keys` on the Linux build always types US key words |
| `-rtc utc\|local` | The guest's hardware clock: UTC (default since 2026-12-19, as Linux expects) or the host's local time (`local`: **Windows guests need it**, or Windows' RealTimeIsUniversal; see "Defaults" above) |
| `-monitors N` | Monitors for `-vga virtio`, 1 (the default) to 4 (0.7): the guest sees N connected displays (virtio-gpu scanouts), each 1280x800 until its window or the control port asks for another size, first offered side by side from left to right. On a Windows host monitor 1 is the VM window and monitors 2-4 each get a window of their own, titled "NAME - Monitor 2" and so on: it shows that monitor (a "not in use" line until the guest uses it), follows the guest's mode until you resize it and then asks the guest for the window's size, as the main window does; keys typed into it go to the guest as in the main window (there is one keyboard; the guest gives it to whichever of its windows has focus). **Its X disconnects that monitor**, as pulling its cable: the guest sees the display unplugged and moves its windows off it, and the window goes away; **Devices > Monitors** in the VM window's menu (also in the host key's menu, Right Ctrl+Home) lists monitors 2-N, ticked while connected, and a click connects one again (its window comes back) or disconnects it. Minimize a monitor window to keep the monitor and get the window out of the way: it stays minimized until you restore it. Monitor 1 cannot be disconnected; `-monitors` sets how many there can be; the control port's `monitor N on\|off` does the same from a script, and a snapshot keeps which monitors are connected. The pointer needs the tablet (`-usb` or `-virtio-input`; the PS/2 mouse is relative and has no monitors): its absolute position covers the whole desktop. **Arranging monitors in the guest works on X11** (Ubuntu's "GNOME on Xorg" session, other X11 desktops, the Linux console): such a guest shows every monitor from one shared framebuffer and tells vslop where each monitor sits in it, so after you drag monitors around in Settings > Displays the pointer still lands where you point. **On Wayland** (Ubuntu's default GNOME session) each monitor has its own buffer and vslop cannot see the arrangement: it assumes the monitors side by side with their tops aligned, left to right in number order (monitor 1 left), so keep them in that order in Settings > Displays, or use the Xorg session. (A later guest-agent report could tell vslop the Wayland arrangement.) **Linux guests** (virtio_gpu) use every monitor. **Windows guests with viogpudo show monitor 1 only**: that driver presents on its first output alone, so in a Windows guest keep `-monitors 1`. Works with and without `-gpu3d`. Linux host: no windows for monitors 2-4 yet; see them with `-vnc ...,monitor=N` or the control port's `screen monitor=N`. Snapshots keep each monitor; a snapshot taken with more monitors than this VM has is refused, and one from before 0.7 loads as one monitor until the guest's driver restarts. In a VM file: `monitors = 2`; vslop-manager: Settings > Display, "Monitors" |
| `-gpu3d [on\|off]` | 3D acceleration for `-vga virtio` (off by default): the guest's OpenGL runs on the host GPU through virglrenderer (the virtio-gpu VIRGL/VIRGL2 capsets: Mesa's virgl driver, in every Linux distribution; no Vulkan in the guest). The guest's 3D commands run on a renderer thread of vslop's while the guest goes on (at most 64 jobs and 16 MB of commands queued). Needs a build with virglrenderer (the release vslop.exe links it; Linux: `tools/build_virgl_linux.sh`, then `make`) and OpenGL 3.3 on the host; without them the guest sees no 3D and 3D commands are refused. The GPU driver runs in vslop, so the sandbox runs lite (SECURITY.md "3D GPU"), `-profile secure` refuses it, and live snapshots hold the guest's 3D state (0.6: its GL contexts' state and its 3D resources' contents, saved and made again on load; docs/GPU3D_SNAPSHOTS.md). Such a snapshot loads only with `-gpu3d on` on a host that can render it. A snapshot is refused while the guest's 3D state cannot be saved (a video codec in use, a 1D array texture, a YUV or ASTC texture, more than 768 MB of 3D resources); `snapshot check` and vslop-manager's Snapshots window say which and what to do. The control port's `stat` says whether the guest uses it (`3D on: N contexts, ... submits`). In a VM file: `gpu3d = on`; vslop-manager: Settings > Display, "3D acceleration". Diagnostics (environment variables): `VSLOP_GPU3D_DEBUG=1` makes debug GL contexts and prints each distinct GL error the host driver reports after start-up (at most 100); `VSLOP_GPU3D_SHADERS=FILE` appends every distinct shader the guest's programs compile to FILE (up to 64 MB), to compare a misdrawn program's shaders; `VSLOP_DEBUG=gpuflush` measures the screen's read-backs ("Measuring the 3D screen"). Firefox's GPU renderer (WebRender) drew no text with vslop 0.5.1 and older, and the 0.6.0 test builds (an integer select in its text shader, flushed to zero by host drivers such as the Intel UHD 620's on Windows; fixed in the renderer, tools/patch_virgl.py); on those versions set `gfx.text.subpixel-position.force-disabled = true` in about:config, or `gfx.webrender.software = true` |
| `-engine native\|hcs` | What runs the VM (vslop.exe): `native` (default; also `whp`, or `kvm` on Linux) is vslop's own machine; `hcs` hands a Windows guest to Hyper-V's Host Compute Service, with its screen in vslop's window. Needs Windows 11 with Hyper-V or the Virtual Machine Platform and an elevated vslop; the VM's image is converted once into a VHD in its folder, which is its disk from then on; snapshots, shared folders, USB devices, sound and vslop's own devices are refused. In a VM file: `engine = hcs`. The engines never share a TPM (and the HCS engine has none without the full Hyper-V feature): vslop-manager checks a VM's disks for BitLocker before an engine change and asks first, as Windows will probably want its recovery key (docs/HCS_ENGINE.md "Switching the engine of a Windows VM that uses BitLocker"). See docs/HCS_ENGINE.md. The Linux build refuses `hcs` |
| `-gpu none\|partition` | With `-engine hcs`: `partition` gives the guest a partition of every host GPU (Hyper-V's GPU-P; the guest runs the host vendor's driver, whose files are copied into it once: docs/HCS_ENGINE.md "Preparing the guest"). A refusal by HCS ends the start. In a VM file: `gpu = partition` |
| `-hcs-cert check\|create\|remove` | vslop.exe: the TLS certificate the `-engine hcs` window needs (LocalMachine\My, the extension Hyper-V's VM worker looks for). `check` lists them; `create` adds one and `remove` deletes vslop's (both elevated). Never added without this command (docs/HCS_ENGINE.md "The certificate") |
| `-agent [on\|off]` | The guest agent's port (virtio-serial at PCI 00:06.0, 1AF4:1043): clipboard and files with `vslop-agent` in the guest. On by default since 2026-12-19 (before: only with `-guest-tools`); `-agent off` or `-noagent`: no port; under `-profile secure` only with `-agent`. See "Clipboard and files with the guest" |
| `-usb`     | USB 3 controller with a tablet and keyboard: once the guest has a USB driver, the pointer follows the host's without capture |
| `-usbdev ID` | a USB device of the host, shared by a USB/IP server (usbipd-win: `usbipd bind --busid ID` once as administrator); `usbip:HOST[:PORT],busid=ID` for another server; up to 4; see "USB devices from the host" |
| `-virtio-input` | virtio keyboard and tablet (PCI 00:10.0 and 00:11.0; with `-hd-bus nvme` the keyboard is at 00:19.0, as NVMe has 00:10.0 - 0.6.1). Keys and the pointer go to them once the guest's driver runs (Linux has it built in or as `virtio_input`; Windows: vioinput from the guest tools disc), before that to USB (`-usb`) or PS/2 as without them; the pointer follows the host's without capture. On by itself with `-profile secure`. vslop-manager: Settings, "virtio keyboard and tablet" |
| `-mic on\|off\|tone` | The sound card's microphone (needs `-audio`): off by default (the guest records silence); `on`: this computer's default microphone, opened only while the guest records; `tone`: a 1 kHz test tone. See "Microphone" below. With `-engine hcs`: Windows guests. vslop-manager: Settings > Sound, "Microphone" |
| `-audio [host\|none\|wav:FILE]` | Sound card: Intel HD Audio (PCI 00:1B.0) with a line-out codec; Linux (`snd-hda-intel`) and Windows have the driver built in (Windows: not tried yet). `host` (default): the host's speakers (Windows: waveOut; Linux: ALSA, only in builds made with its headers), `none`: the card works and the sound is dropped, `wav:FILE`: written to FILE. See "Sound" below. With `-engine hcs`: Windows guests, through the guest tools, `host` only (docs/HCS_ENGINE.md "Sound and microphone"). Off by default; refused by `-profile secure`. vslop-manager: Settings, "Sound card (HD Audio)" |
| `-profile secure` | Only paravirtual devices, for guests you do not trust (see "The secure profile" below): needs `-bios`; virtio-gpu, virtio-input, virtio-net (internet only), the hard disk on virtio-blk; AHCI only for `-cdrom`/`-guest-tools`; no IDE, e1000e, USB. Options that would add a legacy device are refused |
| `-tpm FILE\|none` | TPM 2.0 (for UEFI firmware and the OS; Windows 11 needs one). Its permanent state (keys, NV memory) is kept in FILE, created if missing. Default with `-bios` and a writable `-hda`: FILE = the disk's name + `.tpm` (since 2026-12-19); `-tpm none`: no TPM. **Keep FILE as safe as the disk image itself**: it holds the TPM's secrets, among them what protects BitLocker's keys and Windows Hello, so whoever has FILE and the disk can unlock the disk. Copy, back up and delete the two together; vslop makes FILE readable by its owner only: on Linux mode 0600, on Windows an access list of SYSTEM, Administrators and the user vslop runs as (and `-attach-owner`), cut from the folder's; a later save keeps it. vslop-manager also gives each VM's folder (vm.cfg, the TPM state, the disk, console.log) such an access list. FILE is written at most once a second while the guest changes the TPM, and at exit: if vslop itself is killed or crashes, the last second's TPM changes can be missing. Only in builds made with libtpms (see "Licences of linked libraries") |
| `-tpm-protect user\|none` | (0.6.5, Windows) `user`: the TPM's state file encrypted for the Windows user vslop runs as, with Windows' DPAPI, and bound to the VM's `-uuid` (needed); vm.cfg `tpm-protect = user`, vslop-manager Settings > Security "Encrypt the TPM's state for this Windows user". Off by default (`none`). Turned on or off, the file is converted at the next start. See "Encrypting the TPM's state". The Linux build takes only `none` |
| `-share TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]` | Shared folder: host folder DIR appears in the guest under the name TAG (virtio-fs; see "Shared folders" below). `,ro` makes it read-only; `,reserve=MB`: the guest's writes there fail (no space) while the host drive has less than MB free; `,uid=`/`,gid=` (Windows hosts): the guest user every entry belongs to (default: the user that mounted it). Up to 8 |
| `-smp`     | Number of virtual CPUs (needs the APIC; default 1) |
| `-priority auto\|normal\|above\|highest\|critical\|mmcss\|high` | Windows: how the threads that run the guest CPUs compete with the host's other programs. Only those threads are raised; the window, the 3D renderer and the disk and file helpers stay at normal priority (and the timer thread, which delivers the guest's timer interrupts, goes to above normal whenever the guest CPUs are raised). Why: on the owner's 8-core host (SMT off), a browser speed test took 10-27% of every guest CPU's time at normal priority, stalls up to 19 ms. Measured with 4 guest CPUs and vslbench64-monitor.iso (lost time, longest stall): `normal` 4.4%, 18.8 ms; `highest` (THREAD_PRIORITY_HIGHEST) 6.6%, 10.4 ms, no help, because Windows' temporary boosts of other normal-class threads reach 15 and pass base 10; `mmcss` (the Multimedia Class Scheduler's Games task, from avrt.dll; `highest` when the service refuses, with a note) 3.2%, but every stall about 2 ms: MMCSS runs a thread that never sleeps 80% of the time and holds it back the rest; `high` (the whole process in the high priority class, as `start /high`) 1.0%, 1.3 ms. `above` is THREAD_PRIORITY_ABOVE_NORMAL, `critical` THREAD_PRIORITY_TIME_CRITICAL (base 15, the most a normal-class thread gets, above every boost). `auto` (the default): `critical` while the guest has at least two fewer CPUs than the host has logical processors, otherwise `above`, so a 4-thread laptop with `-smp 3` or `-smp 4` keeps time for its own desktop. vslop prints what the threads got: `vslop: guest CPU threads: priority critical (time critical) (auto: 4 guest CPUs, 8 logical processors here)`. Linux: accepted; the threads stay at normal priority (a note for any other value). Config `priority`, manager Settings > System "Guest CPU priority" |
| `-cpu-limit PERCENT` | The guest CPUs together get at most PERCENT (1-100) of this computer's CPU time; none by default, 100 is none. Counted over all logical processors: on an 8-thread host, 50 is 4 threads' worth (a `-smp 4` guest is not slowed by it), 25 is half of that; never less than 0.1 processor. Once the share of a moment is used up the guest CPUs wait, so a busy guest stutters by design: for background VMs, not for a desktop guest. The window and the disk and network helpers are not held back. Changes while the VM runs: "Changing the CPUs while the VM runs". Until 0.7 it was Windows only and capped the whole vslop process. Config `cpu-limit`, manager Settings > System "CPU limit (%)" |
| `-max-cpus M` | The CPU count can change while a **Linux** guest runs, up to M (1-64, at least `-smp`); it starts with `-smp`. Each CPU is then a socket of its own, and the firmware tables say ACPI 6.3 with hot-plug. Not for Windows guests. Default: the count is fixed and the machine as before. Config `max-cpus` |
| `-mem-pages small\|large\|auto` | Guest RAM in large (2 MB) host pages; **off by default** (`small`). Meant for guests that work through a lot of memory (fewer TLB misses, shorter nested page walks); the gain is not measured yet (`tools/memlat` measures it). `large`: Windows needs the "Lock pages in memory" right, Linux transparent huge pages (see "Large pages for guest memory" below); when they cannot be had vslop explains why and what to do, then stops (in the Windows window it asks whether to continue with normal pages). `auto`: large when possible, otherwise normal pages with a one-line note. `stat` has a `memory:` line. Config `mem-pages`, manager Settings "Large RAM pages" |
| `-mem-max MB` | The most memory the VM can be given while it runs, at least 128 MB above `-m`; off by default (the memory is fixed). Needs a virtio-mem driver in the guest (see "Changing the memory while the VM runs" below). Config `mem-max`, manager Settings > System |
| `-mem-now MB` | With `-mem-max`: the size asked for from the start, between `-m` and the maximum. `memory set` keeps it current in vm.cfg (`mem-now`) |
| `-noapic`  | No local or I/O APIC, no ACPI tables: the 8259 PIC only. PCI devices interrupt through it (IRQ 10 and 11, level-triggered; the built-in BIOS, and `-kernel`, route them and leave a `$PIR` table). Refused with `-bios`: a UEFI firmware gets no ACPI tables without the APIC, so its guest would have no PCI interrupt routing it can use |
| `-x2apic [on\|off]` | The CPUs' local APICs offer x2APIC mode (CPUID): **on by default**; `-x2apic off` (vm.cfg `x2apic = off`, vslop-manager: Settings, System, "x2APIC") gives the xAPIC-only machine of 0.6 and before. A guest that turns it on reaches the APIC through MSRs instead of memory-mapped registers, which the hypervisor answers more cheaply: interrupts' end-of-interrupt and IPIs between CPUs (benchmark OS on Windows: IPI round trip 13.8 -> 3.7 µs). Windows: the hypervisor's x2APIC emulation; a Windows that refuses it gets xAPIC with a note (vslop stops only for an explicit `-x2apic on`). Linux: KVM's. Many guests stay in xAPIC mode anyway (Linux turns x2APIC on only with interrupt remapping or a hypervisor that recommends it). Off with `-noapic` (x2APIC is a mode of the local APIC; a note if `-x2apic on` was given). Snapshots taken in xAPIC mode (every one before 0.7) load with it on or off; one taken with a CPU in x2APIC mode loads only with it on. Config `x2apic` |
| `-rng [on\|off]` | virtio-rng, **on by default** (since 0.4; also under `-profile secure`): an entropy device at PCI 00:18.0 (1AF4:1044) that hands the guest's kernel random bytes from the host's random source (BCryptGenRandom, getrandom), so a fresh guest's SSH host keys and TLS secrets never come from a weak pool. Linux: `virtio_rng` (built in or a module; `/dev/hwrng`, `cat /sys/class/misc/hw_random/rng_current` shows `virtio_rng.0`); Windows: viorng from the guest tools disc (without it Device Manager shows an unknown PCI device, nothing else). At most 64 KB per request round and 1 MB/s on average; `stat` on the control port counts the bytes. `-rng off` (config `rng = off`): no device. A machine snapshot taken by vslop 0.3 or older (no virtio-rng), or with `-rng off`, loads with it on: the device starts as at power-on, as that guest never saw it. One taken with virtio-rng does not load with `-rng off` |
| `-nested [on\|off]` | Nested virtualization, **off by default** (only when asked for: `-nested`, `-nested on`, config `nested = on`); works on Windows with AMD (2026-12-17) and Intel processors (the owner's i5-8250U, 2026-12-25) and a Linux guest, and on a KVM host with `nested=1`. The guest gets VT-x or AMD-V and can run its own hypervisor (KVM in a Linux guest; Hyper-V, WSL2 or VBS in a Windows guest). Windows: Intel on Windows 10+, AMD on Windows 11 / Server 2022+; needs the APIC. Linux: the host's `kvm_intel`/`kvm_amd` must have `nested=1`. `-nested` is an error with `-noapic` or `-profile secure` and on a Windows that refuses it; on a KVM host with `nested=0` the guest runs without it and a note says why. `-nested off` is accepted (the default). A Windows 11 guest that sees VT-x/AMD-V turns on VBS / Memory integrity by itself (Hyper-V in the guest: slower). Snapshots (save, load, live snapshots, save state) while a hypervisor runs in the guest (VMX/SVM on: KVM, VirtualBox, WSL2, Hyper-V or VBS in the guest) keep that hypervisor's state since 0.7 - on AMD the host save area and, with a nested VM running, its VMCB; on Intel the VMXON region and current VMCS: snapshot format 7, which loads only with `-nested` and which older vslops do not load; a snapshot with VMX/SVM off is format 5 or 6 as before. KVM hosts: KVM_GET/SET_NESTED_STATE; a load the host's KVM refuses (another processor maker, a VMCB or VMCS it does not accept) is refused with nothing changed. Windows: `WHvGetVirtualProcessorState`'s nested state (Windows 10 20H2 and later); a Windows that lacks it refuses the save with the reason (`snapshot check` still says possible: it cannot see whether the guest has VMX/SVM on without pausing it), and a load Windows refuses there can leave the VM partly loaded: load another snapshot or restart. `tools/nested_check.sh` checks from inside the guest |
| `-hyperv [on\|off\|LIST]` | Hyper-V enlightenments, **off by default**: the guest sees Microsoft's hypervisor interface (CPUID "Hv#1") and uses its paravirtual reference clock and TSC page, synthetic interrupt controller (SynIC) and timers, hypercall page, frequency and APIC MSRs, instead of emulated timers and APIC registers. Meant for Windows guests (less CPU at idle; to be measured, docs/HYPERV_ENLIGHTENMENTS.md). Windows: the hypervisor implements them (Windows 11 / Server 2022 and later); Linux: KVM does. `-hyperv` alone or `on`: every feature this host offers and the options allow, the rest left out with a note. `LIST`, comma-separated: exactly those, or vslop refuses to start and says what is missing. Features: `relaxed` (no watchdog on late timer interrupts), `vpindex`, `runtime`, `time` (reference counter and TSC page), `synic` (needs vpindex), `stimer` (needs vpindex, synic, time), `stimer-direct` (needs stimer), `frequencies`, `vapic` (APIC MSRs, VP assist page), `ipi`, `tlbflush` (both need vpindex), `idle`. Those from `synic` on, except `frequencies`, need the APIC: with `-noapic` a list naming one is refused, `on` leaves them out. vslop prints `vslop: Hyper-V enlightenments: LIST` (what the guest got). Snapshots (save, load, live snapshots, save state) keep the enlightenments' state since 0.7 (snapshot format 6, which older vslops do not load); such a snapshot loads only with the same `-hyperv` features, and one taken without `-hyperv` only without it. Config `hyperv = on` (or a list; `hyperv` alone is on), manager Settings > System "Hyper-V enlightenments". `VSLOP_DEBUG=hyperv` (Windows) logs the hypervisor CPUID leaves the guest reads and, at a snapshot load, each synthetic register: its value before, the snapshot's, and whether Windows took it |
| `-control [ADDR:]PORT[,token=SECRET]` | Control port: another program types, clicks, takes screenshots, pauses the machine and reads registers and memory over TCP (see "Remote control" below). Off by default |
| `-control pipe:NAME[,token=SECRET]` | The same on a local pipe only this user can open: Windows `\\.\pipe\vslop-NAME`, Linux the socket `$XDG_RUNTIME_DIR/vslop-NAME` (NAME with a `/`: that path); no token needed. May be given besides a TCP port; one session at a time over both |
| `-vnc [ADDR:]PORT[,password=FILE]` | The screen, keyboard and mouse over VNC, for any VNC viewer (2026-12-19; see "VNC" below). 127.0.0.1 unless ADDR is given; another address needs `,password=FILE` too. Off by default |
| `-capture-dir DIR` | Where screenshots and recordings go (the window menu, vslop-manager, the control port's `screenshot`/`record`): default `screenshots` next to the `-config` file, else Windows `Pictures\vslop`, Linux the working folder. See "Screenshots and recording" |
| `-record FILE[,fps=N][,size=WxH]` | Record the screen (and `-audio`'s sound) from the start into FILE: `.mp4` (Windows: H.264 + AAC) or `.avi` (MJPEG + PCM); never replaces a file. See "Screenshots and recording" |
| `-snapdir DIR` | Where the control port's `snapshot save NAME` / `snapshot load NAME` keep their files (see "Remote control" below); default the working folder. NAME is always a bare file name, never a path |
| `-serial tcp:[ADDR:]PORT[,token=T]` | COM1 on a TCP port (one client) instead of the console: a Linux serial console, or Windows' kernel debugger over serial. With `token=`, the client's first line must be T |
| `-serial pipe:NAME[,token=T]` | COM1 on a local pipe only this user can open (as `-control pipe:`): WinDbg opens it directly (`-k com:pipe,port=\\.\pipe\vslop-NAME`) |
| `-create FILE SIZE_MB` | Make a blank disk image and exit. `disk.img`: a raw image, sparse where the drive has sparse files (NTFS, ext4); on a drive without them (exFAT, FAT32: most USB disks) Windows writes the whole size out, which takes minutes for tens of GB - vslop says so first. `disk.vdi` (a name ending in `.vdi`): a growing (dynamic) VDI image, a few hundred KB at once on any drive, 1 MB to 16 TB; it snapshots, clones, resizes and compacts as any VDI. vslop-manager's New VM picks `disk.vdi` by itself when the library's drive has no sparse files |
| `-resize IMAGE SIZE` | Make a disk image larger (SIZE in MB, or `40G`, `1T`), then exit (see "Disk space" below). Never smaller. The VM must not be running |
| `-compact IMAGE` | Give the host drive back the space a disk image does not need, then exit (see "Disk space" below). The VM must not be running |
| `-werror stop\|report` | When the host refuses a disk write (its drive is full, or another error): `stop` (default) holds the write and pauses the machine until it can be done - the guest never sees an error; `report` gives the guest a disk error, as a real disk would |
| `-on-crash stop\|exit` | When the hypervisor fails or the guest does something vslop cannot handle (an exit it does not know, an instruction the hypervisor cannot emulate on a device's memory): `stop` keeps vslop running with every CPU stopped and the reason kept, so the control port, the window (title "CRASHED"; Machine > Reset or Right Ctrl+R resets) and `-attach` stay up - see "A crashed machine" below; `exit` ends vslop with the message, as before. Default: `stop` with `-control`, a window, `-attach` or `-service`, else `exit` (scripted runs). vslop-manager: Settings, "On a crash" |
| `-disk-reserve MB` | Pause the machine (as `-werror stop`) before a disk write when the hard disk image's host drive has less than MB free; resumes by itself once there is space again. Default 2048; 0 turns it off |
| `-nofast`  | Answer every BIOS call in the host (slower; for comparison) |
| `-accel`   | Hypervisor: `whp` on Windows, `kvm` on Linux. Each build has only its own, and uses it by default |
| `-display sdl\|term` | Linux: the screen in a window (SDL2; default when built with it, on a desktop, and not scripted) or in the terminal |
| `-menu M` | The Windows VM window's menu bar: `auto` (default: hidden, Right Ctrl pressed and let go alone shows it) or `always`. Accepted by the Linux build (its window has no menu bar). See "The VM window" |
| `-host-key K` | The VM window's host key (0.4.3): `rctrl` (default), `win`, `ralt+rshift`, `ralt`, `menu`, `scrolllock`, `rshift`, `lctrl` or `lalt`. Both the Windows and the Linux window. See "Another host key" |
| `-close C` | What the window's close button does: `ask` (default), `background` (Windows: the VM runs on, a notification-area icon brings the window back), `shutdown` (the guest's power button), `poweroff` (at once). See "Closing the window" |
| `-gditext` | Windows: text mode drawn by GDI with the Consolas font (the old way) instead of vslop's built-in VGA font |

The Linux build adds options for scripted runs (`-keys`, `-expect`,
`-timeout`, `-trace`, `-screenshot FILE.png` - any mode, text included);
`build/vslop` with no arguments lists them.
With `-control` and none of those, and no terminal, it runs until stopped.
`-timeout` is enforced twice: the run loop stops at it, and a watchdog
thread that does not depend on that loop steps in if it does not: 5 s
past the timeout it prints where CPU 0's loop is and wakes it once, 10 s
past it (2 minutes while a control-port request such as `snapshot save`
runs) it ends vslop with exit code 3 (1 is a failed `-expect`/`-failon`
or a timeout, 2 a crash). `VSLOP_DEBUG=loop` prints the watchdog's line
once a second; `VSLOP_DEBUG=hangtest` keeps the loop stuck on purpose (its
test, tests/test_timeout_watchdog.sh).

**Measuring exits.** Every time the guest touches a device it leaves the
hypervisor and vslop answers (an "exit"). `VSLOP_DEBUG=exits` prints a
block of lines every 5 seconds and one at the end. For each kind of exit:
its count and rate, then, in average microseconds, `handler` (vslop's
answer; `regs`: of that, the hypervisor's register calls, Windows only),
`exit->entry` (from the hypervisor's return to the next entry: the
handler, the wait for the device lock, CPU 0's loop) and `in run` (inside
the hypervisor's run call: its own exit and entry, plus the guest's time
since the exit before). The kinds: `io fast` (IN/OUT answered directly),
`io quick` (port 80h writes and ACPI PM timer reads, answered without the
device lock and straight back into the guest), `io emulator` (string I/O
through the hypervisor's instruction emulator), `io bios` (the built-in
BIOS), `mmio fast` (a device's memory read or write decoded by vslop
itself; under KVM by KVM), `mmio emulator` (the hypervisor's emulator: an
instruction vslop does not decode; the first 24 are listed with their
instruction bytes), `doorbell` (a virtio queue notify that did not stop
the guest, run afterwards on vslop's doorbell thread: KVM's ioeventfd,
WHP's doorbell events on Windows 10 2004 and later), `cpuid`, `msr`, `halt` (with the time asleep),
`irq window`, `eoi`, `cancel`; then `cpu0 loop` (CPU 0's work between two
runs) split into `control point`, `machine_poll` and `inject`, `lock wait`
(an exit waiting for another thread to finish with the devices), and the
devices' polls that take measurable time. At start it also says whether
guest RAM is 2 MB-aligned. For comparing: `VSLOP_DEBUG=exits,nofast`
sends every port and device memory access through the hypervisor's
emulator, as vslop 0.6 did; `VSLOP_DEBUG=noquickio` turns off only the
quick ports, `VSLOP_DEBUG=noalign2m` (Windows) allocates guest RAM in
normal pages without the 2 MB alignment, as before.
**Doorbells.** On Linux, virtio-blk's and virtio-net's queue notifies are
doorbells (on Windows only with `VSLOP_DEBUG=doorbells`: there the
doorbell thread woke too slowly, 152.5 us for a 4 KB read at queue depth 1
against 9.4 us through the exit, 2026-12-27): the hypervisor takes the guest's write without an exit to
vslop, and vslop's doorbell thread runs the queue (it keeps looking for
the next one for 50 us before it sleeps, so a request at queue depth 1
does not wait for it to wake). `VSLOP_DEBUG=doorbells` makes every
virtio device's notifies doorbells, `VSLOP_DEBUG=dboff` none (every notify
exits, as before 0.6.5), `VSLOP_DEBUG=dbnospin` keeps the thread from
looking (to compare). The control port's `stat` says which path
they take: a line `doorbells: WHP doorbell events (...); 4 of 4 armed;
queue notifies D as doorbells, T exited to vslop; thread rounds L while
looking, S after sleeping`, then one line per queue with its address and
its own two counts. D growing means the doorbells work; T growing on an
armed queue means the hypervisor does not take the guest's write as a
doorbell; `NOT armed` or `doorbells: off` means there are none. A
doorbell the hypervisor refuses is a note in the log with its code,
whatever `VSLOP_LOG` says. `VSLOP_DEBUG=dbcount` also logs whether the
hypervisor has doorbells, how many are armed, and every 5 seconds each
queue's counts. NVMe's and AHCI's
doorbell registers always exit: the hypervisor's doorbell event does not
carry the value written, and their devices need it.

**Measuring the boot.** `VSLOP_DEBUG=boot` shows where a boot spends its
time before the guest OS runs: from each machine start or guest reset
until the OS's own driver takes the boot disk, one `boot:` line per
milestone on stderr (console.log under vslop-manager), in milliseconds
since the CPUs were made, each with what happened since the one before
(disk reads vslop made from the images, MB and the time they took, writes,
and returns from the hypervisor, "exits"), then a summary line, and the
trace stops (it costs nothing afterwards, nor when off). The milestones:
`start`; `first exit` (the firmware runs); every line of console text
(COM1, port E9h: OVMF prints its boot manager's lines there; at most 48 a
trace, escape sequences left out) and the first of them; `boot option`
(OVMF's `BdsDxe: loading`), `loader starts` (`BdsDxe: starting`: shim,
GRUB or Windows Boot Manager runs; GRUB itself shows nothing there with
its graphical terminal, so this is its start as vslop sees it);
`EFI stub` (a Linux kernel's `EFI stub:` line, when its EFI stub prints;
not with `quiet`); `ExitBootServices` (a virtio device the firmware ran is
reset: OVMF's virtio drivers do that when the OS loader leaves the
firmware; virtio-rng, on by default, is always there); `OS virtio driver`
(the first virtio device set up after that: the OS's PCI drivers run);
`OS disk driver`, the end: the NVMe controller disabled (CC.EN 1 -> 0, as
Linux's and Windows' drivers do with the one the firmware left on), an
AHCI controller reset or a virtio-blk disk set up again after the loader
started. A boot without them (the built-in BIOS, `-kernel`, an IDE disk)
stops being traced after 120 s; a snapshot load ends it. A guest that
resets during the trace starts a new one (at most 16 a run). Disk reads
are counted as vslop makes them: a request split over several memory
pages counts more than once. Switched on through the control port's
`debug boot`, it starts at the next reset. On a 4-CPU nested KVM host,
OVMF 2024.02 with shim, GRUB and Ubuntu's 6.8 kernel on NVMe:
`boot: summary: 0 ms start, 3 ms first exit, 864 ms console, 864 ms boot
option, 869 ms loader starts, 1158 ms ExitBootServices, 1587 ms OS virtio
driver, 1863 ms OS disk driver; in all 19.6 MB read in 520 disk reads
taking 5 ms, 0.0 MB written, 112358 exits`.

**Tracing the virtio GPU.** `VSLOP_DEBUG=vgpu` (or `debug vgpu` on the
control port, to start it just before the moment that matters, and
`debug` with other flags to stop it) writes a `vgpu:` line on stderr (the
manager's console.log) for every command the guest's driver sends: its
type, resource, scanout and context ids, rectangle, fence id and the
answer, and whether a fenced answer was held behind queued 3D work (then
another line when it goes back); cursor image changes (moves are only
counted), display-size events, `events_clear`, device resets, and batches
cut short by the work budget. At most 2 million lines a run. The `stat`
line of virtio-gpu says the same at a glance: the scanout, the commands
waiting in the control and cursor queues (`left for the poll` if vslop
has them), the last fence answered and the answers held.

**Measuring the 3D screen.** With `-gpu3d on` the guest's 3D command
streams and the read-backs of its 3D screen (RESOURCE_FLUSH) run on
vslop's renderer thread while the guest goes on; the guest's fences are
answered once what came before them has run. `VSLOP_DEBUG=gpuflush`
prints a line every 5 seconds: how many read-backs reached the window and
their delay from the guest's flush (average and worst), how many switches
of the screen to a new 3D resource were held until that resource's first
read-back arrived and how many were shown by the 100 ms fallback instead,
the 3D resources (of 1024) and 3D memory in use, how many fenced 3D
transfers were queued, and how long a held fence answer took to reach the
guest after its job had run (average and worst). Every 5 seconds' worth
of queued jobs a `gpu3d:` line also says how long they waited for the
renderer thread and how long they ran there. Independently of it,
the first 8 3D resources refused in a run print why (the 3D memory budget
used up, every resource slot in use, or the host's renderer refused it):
a program whose resource was refused stops drawing.

**The hypervisor's own counters (Windows).** `VSLOP_DEBUG=vpcount` prints
one line per CPU every 5 seconds from the counters the Windows hypervisor
keeps for each virtual processor (`WHvGetVirtualProcessorCounters`), so it
says where a CPU's time goes without the guest's help: `ran` (the share
of the wall-clock time the CPU ran guest code or the hypervisor for it;
the rest it was halted, or Windows ran something else on its core),
`hypervisor` (the hypervisor's part of that), `thread` (the CPU time
Windows gave that CPU's thread in vslop, `kernel` its part in the Windows
kernel), each kind of intercept with its rate and average cost in
microseconds (`io`, `hlt`, `cpuid`, `msr`, `npf`, `hypercall`, ...), the
APIC's IPIs, self-IPIs, EOIs and memory-mapped accesses a second, and the
interrupts and exceptions the guest took. A guest CPU that spins showed
`ran` 94-97% with the hypervisor at 1-2% (owner's Windows, 2026-12-26).
After a guest reset, when a CPU's counters start again, that CPU's next
line is left out. What vslop itself does with each exit is
`VSLOP_DEBUG=exits` (on both platforms; vslop 0.6.1 and older printed
nothing for it on Windows).

**Guest RAM kept in memory (Windows).** With normal pages (no
`-mem-pages large`) vslop asks Windows at start to keep the guest's RAM in
memory (a working-set minimum of its size) and says how much it got, as
`vslop: guest RAM: Windows keeps 3072 MB of it in memory` for a 3 GB
guest. Without it Windows trims a VM that looks idle like any program and
the guest then waits for every page it touches again. It is a soft
minimum: under memory pressure Windows may still page some out. When
Windows refuses all of it, vslop asks for 3/4, 1/2, then 1/4 and says
so; large pages are locked in memory anyway.

**Which options are stable (since 0.4).** The command line is frozen with
the formats (docs/VM_FORMAT.md "Stable since 0.4"): a **stable** option
keeps its name, its values and their meaning in every later vslop, and
`vslop -help` keeps describing it the same way; later releases add
options and values, never rename them. An option that loses its use is
still accepted (with a note) or refused with the reason, never silently
taken to mean something else. An **experimental** option may still change
its values or go away; scripts and vm.cfg files that use one may need a
change after an update (CHANGELOG.md says when); a vm.cfg line with a
value an option no longer takes is refused with the reason, and the VM
starts again once the line is changed (vslop-manager's Settings).

| | Options |
|---|---|
| Stable | `-config`, `-m`, `-smp`, `-fda`, `-hda`, `-cdrom`, `-drive`, `-boot`, `-kernel`, `-initrd`, `-append`, `-bios`, `-bios-vars`, `-bios-vars-from`, `-tpm`, `-ahci`, `-ide`, `-hd-bus`, `-vbox-snapshot`, `-net` and `-nic` (every value in the table above, `internal=` too), `-usb`, `-usbdev`, `-share`, `-vga`, `-kbd`, `-rtc`, `-uuid`, `-audio`, `-agent`, `-noagent`, `-agent-dir`, `-agent-clip`, `-agent-files`, `-rng`, `-nested`, `-noapic`, `-profile`, `-virtio-input`, `-control`, `-serial`, `-vnc`, `-snapdir`, `-capture-dir`, `-record`, `-on-crash`, `-werror`, `-disk-reserve`, `-display`, `-close`, `-menu`, `-host-key`, `-guest-tools`; the commands `-create`, `-resize`, `-compact`, `-snapshot VM ...`, `-check-args` (its output's first line is `vslop-check 1 VERSION`), `-version`, `-help`, and `vslop list\|show\|start\|stop\|open\|snapshot\|set\|clone NAME` |
| Experimental | `-hyperv` (until its benefit is measured on WHP), `-mem-max` and `-mem-now` (0.7), `-mem-pages` (until it has run on WHP), `-x2apic` (on by default; experimental until Windows guests have run with it), `-virtio-blk-empty`, `-max-cpus` (0.7), `-priority` and `-cpu-limit` (0.6.4; the default and the values follow the measurements on Windows), `-tpm-protect` (0.7, until it has run on Windows); for debugging and tests: `-nofast`, `-gditext`, `-accel`, `-trace`, `-iotrace`, `-keys`, `-expect`, `-failon`, `-waitfor`, `-settle`, `-timeout`, `-batch`, `-screenshot`; used by vslop-manager and the service between themselves: `-attach`, `-attach-owner`, `-service`, `-service-timeout` |

`-sandbox` is refused since 2026-12-19 (the sandbox is always on); a
vm.cfg's `sandbox` line is read and ignored.

### IPv6

Since 0.4 the NAT (`-net user`) carries IPv6 as well as IPv4. Nothing to
set up: a Linux or Windows guest configures itself from the NAT's Router
Advertisement (SLAAC).

| Address | What it is |
|---|---|
| `fd56:736c:6f70:2::/64` | card 0's network (card 1 `...:3::/64`, card 2 `...:4::/64`, ...): the guest picks its own address in it, usually from its MAC (`fd56:736c:6f70:2:5054:ff:fe12:3456`). A unique local prefix: the same on every computer, never routed outside |
| `fe80::2` | the router (the NAT), the guest's default route when there is one |
| `fd56:736c:6f70:2::2` | the gateway: with `,host` this computer's `::1` (as 10.0.2.2 is its 127.0.0.1), without it refused |
| `fd56:736c:6f70:2::3` | DNS, in the Router Advertisement (RDNSS): the same server as 10.0.2.3 - hosts file, sinkhole, log, `isolated` - asked over IPv4 when it goes to the resolver |

**Never slower than no IPv6.** The NAT offers itself as a default router
only when this computer has a route to the IPv6 internet (checked again at
most every 10 s) and the card's `restrict=` lets the guest out. Without
it, the guest has its local address and no route, so programs go straight
to IPv4. If a guest sends to an outside IPv6 address anyway (its own
route, or this computer lost its IPv6), the NAT answers at once: a TCP
reset, or "destination unreachable" for UDP. Because the prefix is a
unique local one, guests prefer IPv4 for names that have both addresses
(RFC 6724); they use IPv6 for names with only an AAAA record.

**The same rules as IPv4.** Without `,host`, this computer's own
addresses are refused; `restrict=internet` also refuses unique local
addresses (fc00::/7) and every address on one of this computer's IPv6
networks; `hostonly` reaches `::2` and `::3` only; `isolated` nothing but
`::3` (answered by the NAT itself). `-profile secure` gives no `,host`,
as for IPv4. Always refused: link-local and multicast destinations,
`::1` and other special addresses, IPv4-mapped and -compatible addresses,
6to4 (2002::/16) and Teredo (2001::/32), which would carry IPv4 past the
IPv4 rules. NAT64 addresses (64:ff9b::/96) follow the IPv4 rules for the
IPv4 address inside.

**Limits.** At most 4 extension headers (hop-by-hop, destination
options, routing with no segments left); fragments, IPsec (ESP, AH) and
anything else are dropped, so the guest keeps its packets under 1500
bytes (the advertised MTU) and TCP under 1440 bytes of data. Ping
(ICMPv6 echo) is answered for the router, gateway and DNS addresses, not
carried outside. `redirect=` is IPv4 only. The TCP and UDP limits
(connections, rate, sockets) are shared with IPv4.

`ipv6=off` (`-net user,ipv6=off`, `-nic`, or a `net =` line) turns it
off: the NAT drops IPv6 frames, as before 0.4. vslop-manager has no
switch for it; edit the `net =` line.

### Bandwidth limits

`rate=10M` on a card (`-net user,rate=10M`, `-nic internal=lab,rate-out=1M`,
`net = bridge,ifname=vslop0,rate-in=50M`) holds it to 10 megabits a
second each way (0.6). `rate-in=` limits what the guest receives,
`rate-out=` what it sends; both may be given, and either beside `rate=`
overrides it for its direction. Units: k, M, G (powers of 1000); 64k to
100G. Each card is limited on its own. Frames over the limit wait in a
queue of about a fifth of a second's worth and are dropped only when it
is full; the NAT also slows its TCP to the guest instead of losing data.
The control port's `stat` has a line per limited card (frames passed,
waited, dropped).

### Network cable

Each card's cable can be pulled out and plugged in again while the VM
runs (0.7.0): the VM window's Devices > Network cable lists the cards
("Card 1 (e1000e, NAT)", ...), ticked while the cable is in, and a
click toggles it (the host key's pop-up menu, Right Ctrl+Home, has the
same menu); the control port's `nic N link on|off` does the same (cards
counted from 0 there, as in `capture`; `nic` alone lists them). The
guest sees what real hardware reports: the link goes down (an e1000e's
STATUS.LU and PHY bits, with its link-change interrupt; virtio-net's
LINK_UP status with a configuration interrupt) and comes back up, so
Linux shows `NO-CARRIER` in `ip link` and Windows "Network cable
unplugged". While the cable is out no frame moves either way; the NAT's
connections stay open and the guest's TCP carries on once it is back.
`link=off` on a card (`-net user,link=off`, `-nic ...,link=off`, a `net
=` line) starts it with the cable out. A reset keeps the cable as it is.
A snapshot taken with a cable out keeps that; older snapshots load with
every cable in.

### Bridged networking

`-net bridge,ifname=NAME` puts the guest on the LAN with its own MAC and
DHCP address (0.6). The TAP adapter NAME is set up once by the owner;
docs/BRIDGED_NET.md has the steps for Linux and Windows, and why Windows
needs the TAP-Windows driver. A bridged guest is reachable from the LAN:
its own firewall protects it.

### Internal networks

`-net internal=NAME` (or `-nic internal=NAME`, or `net = internal=NAME`
in a VM file) puts a card on a virtual switch that every vslop of this
user on this computer joins when one of its cards names the same NAME
(0.4). Two VMs on `internal=lab` see each other's frames as on one
Ethernet; a VM on `internal=other` sees none of them; nothing on the
switch reaches the host, the LAN or the internet.

    vslop -hda server.vdi -net internal=lab
    vslop -hda client.vdi -net internal=lab -nic user     (a second card, with the NAT)

There is no DHCP server on the switch: give each guest an address, for
example (Linux) `ip addr add 192.168.200.2/24 dev eth0; ip link set eth0
up`, or (Windows) Settings > Network > the adapter > IP assignment >
Manual. 192.168.200.0/24 is a good choice: the NAT's networks are
10.0.2.0/24 and up, so a VM with both kinds of card has no clash. A guest
may also run its own DHCP server for the others.

How it works, and what it costs:

- Each card has a UDP socket on 127.0.0.1 and a member file in the
  network's folder (Linux: `$XDG_RUNTIME_DIR/vslop-net/NAME`, else
  `/tmp/vslop-UID/vslop-net/NAME`; Windows:
  `%LOCALAPPDATA%\vslop\net\NAME`), readable by this user only. The file
  holds the socket's port and a random key. No admin rights, no drivers.
- Every frame between two vslops is encrypted and authenticated with the
  sender's key (ChaCha20-Poly1305, RFC 8439), so another user or program
  on this computer can neither read the frames nor send any in; a frame
  seen twice is refused. The switch learns where each MAC address is, so
  a frame for one guest goes to that vslop only; broadcasts go to all.
- At most 16 cards on one network (a 17th is refused at start); frames up
  to 9018 bytes (jumbo frames); members announce themselves once a
  second, and one silent for 5 s gets no frames until it speaks again.
  A vslop that ended without tidying up leaves a member file the next
  one removes.
- The card's MAC address is 52:54:00 and three bytes from the VM's UUID
  (every VM made by vslop-manager has one), so it stays the same across
  starts; without `-uuid` it is random each start.
- `stat` on the control port shows, per internal card, the network, the
  peers heard from and the frames and bytes each way, and what was
  dropped and why (a peer's full socket, a refused datagram, a guest that
  had no room). `capture=FILE` records the card's frames as on a NAT card.
- Machine snapshots hold an internal card as they hold a NAT card; after
  `snapshot load` the switch forgets the MAC addresses it learnt.

### Large pages for guest memory (-mem-pages)

Off by default. With `-mem-pages large` the guest's RAM sits in 2 MB pages
of the host instead of 4 KB ones, so the hypervisor's second level of
address translation (EPT/NPT) can use 2 MB entries: the TLB covers 512
times as much memory and a TLB miss walks one level less. Programs in the
guest that jump around a large working set (decompression, databases,
compilers) may gain; others see no difference. Whether WHP maps such memory
with 2 MB entries is not documented: `tools/memlat` (its README) measures
it.

**Windows.** Large pages need the Windows right **"Lock pages in memory"**
(SeLockMemoryPrivilege). Large-page memory is locked in RAM and cannot be
paged out, so Windows keeps it for accounts an administrator allows.
vslop itself does not need to run as administrator: an administrator
grants the right once, then you sign out and in again:

    secpol.msc > Local Policies > User Rights Assignment > Lock pages in memory
      > Add User or Group: your user   (sign out and in afterwards)

(Windows Home has no secpol.msc.) A VM run as a service (`-service`) needs
the right for the service's account. What it costs: the VM's whole RAM is
taken from Windows when it starts and stays in physical memory until it
stops - `-m 8192` is 8 GB that nothing else can use, and never swapped.
Windows must find that much free memory in whole 2 MB pieces; after the
computer has run for a while it may not (vslop says so: close programs,
use fewer MB, or start the VM soon after a restart). vslop enables the
right only for the one allocation and then removes it from its own token.

When `large` cannot be had, vslop explains why and what to do and does not
start; in the window it asks instead whether to continue with normal pages.
`-mem-pages auto` tries and quietly falls back (one line says why).
vslop-manager: Settings > "Large RAM pages" (writes `mem-pages = large`);
its "Why?" button explains the right and can open secpol.msc (Windows asks
for the administrator there; vslop elevates nothing).

**Linux.** Transparent huge pages: the RAM buffer is aligned to 2 MB and
marked `MADV_HUGEPAGE`; KVM then maps 2 MB pages. No privilege needed, but
the host's THP setting must be `madvise` or `always`
(`/sys/kernel/mm/transparent_hugepage/enabled`; if it is `never`, vslop
says so: switching it is root's choice). The kernel fills guest RAM as the
guest touches it and may use 4 KB pages where it finds no free 2 MB piece,
so `stat` reports how much is huge right now:

    memory: 2048 MB, large pages: yes (2 MB, 1302 of 2048 MB in them now)

### USB devices from the host

A USB device plugged into the host (a stick, a serial adapter, a security
key, a phone) can be handed to the guest. vslop does not drive host USB
hardware itself: a USB/IP server shares the device, and vslop imports it
and plugs it into the guest's USB 3 controller. How it works and its
limits: docs/USB_PASSTHROUGH.md.

**Windows: usbipd-win** (free, GPL-3.0 like vslop, its own signed
driver; the same program WSL uses for USB). vslop says when it is missing:
the manager's USB page offers to install it, the VM window's Devices >
USB devices and `vslop usb` show the steps; by hand:

    winget install --exact --id dorssel.usbipd-win

or download the `.msi` from https://github.com/dorssel/usbipd-win/releases
(the newest release's Assets) and run it. vslop never downloads or runs
an installer itself: "Install usbipd-win" opens a console window in which
winget does it, with its own questions and Windows' elevation prompt.

**Sharing, for VirtualBox users.** VirtualBox installs its own USB capture
driver and takes a device straight from Windows. vslop has no driver of
its own: usbipd-win holds the device and lends it to vslop over USB/IP (a
local network connection). usbipd-win lends only devices that were
**shared** ("bound") with it, and sharing needs administrator rights,
**once per device**: it stays shared across reboots until you unshare it
(`usbipd unbind --busid ID`). Windows keeps using a shared device until a
VM attaches it, and gets it back when the VM detaches it or stops. In
vslop-manager the sharing is one click (Settings > USB devices > Share):
Windows asks for administrator rights, then the device is shared. By
hand, in a terminal:

    usbipd list
    usbipd bind --busid 1-4          (as administrator, once)

Instead of sharing each device, usbipd-win 4.2 and later can be told once
(as administrator) that devices of a kind may be shared on demand:
`usbipd policy add --effect Allow --operation AutoBind --hardware-id
0781:5581`. A device a policy allows is shared by usbipd-win itself the
moment a client attaches it (and stays shared). vslop does not set
policies; docs/USB_PASSTHROUGH.md "Policies" has the details.

**In the VM window** (Windows): Right Ctrl, then Devices > USB devices.
The window runs in the process sandbox, which cannot start programs, so
(option B) the menu only attaches and detaches devices that are **already
shared**: "Attach a shared device..." lists the devices shared on this
computer by name, "Detach a device..." those the VM has; choose one. A
device that is not in the list is shared first in vslop-manager
(Settings > USB devices). The title says what happened ("attached 1-4 ..."), a message box
why it did not - with the share steps if the device was not shared.
"Share a device / install usbipd-win..." shows the manual steps: share and
install in **vslop-manager** (Settings > USB devices, which is not
sandboxed), or by hand as administrator (`usbipd bind --busid 1-4`,
`winget install --exact --id dorssel.usbipd-win`, the .msi from the
releases page).

**From a terminal** (`vslop usb`, on a VM of the manager's library):

    vslop usb debian                       this computer's USB devices: bus ID, VID:PID,
                                           shared / not shared / in use, name
    vslop usb debian attach 0781:5581      plug it into the running VM (or by bus ID: 1-4)
    vslop usb debian detach 1-4            back to this computer

Attaching a device that is not shared yet is refused with the manual share
steps (vslop never runs `usbipd bind` itself): share it in vslop-manager
(Settings > USB devices > Share) or as administrator (`usbipd bind -b
BUSID`), then attach again. Without usbipd-win, `vslop usb` prints the
winget command and the download page.

**Linux** (as root): `modprobe usbip-host; usbipd -D; usbip list -l;
usbip bind -b 1-4`.

**Giving it to the guest:**

    vslop ... -usbdev 1-4
    vslop ... -usbdev usbip:192.168.1.5:3240,busid=1-4

`-usbdev ID` uses the server on this machine (127.0.0.1, port 3240);
`usbip:HOST[:PORT],busid=ID` another one (HOST as four numbers). Up to 4
devices; `-usbdev` turns on `-usb`. In vm.cfg: `usbdev = 1-4` (one line per
device). If the device cannot be attached at start (usbipd not running,
not bound, in use elsewhere) vslop says why and starts without it.

**In vslop-manager:** Settings > USB devices lists the host's devices
(from `usbipd state`; usbipd-win 2.2.0 or later), adds one to the VM by
its vendor and product ID and serial number, and offers to share
("bind") a device that is not shared yet: it runs exactly `usbipd bind
--busid ID` as administrator after asking, and Windows asks too. In
vm.cfg such a device is a line `usb-device = 0781:5581,serial=4C53...`
(docs/VM_FORMAT.md). At every start the manager - and `vslop start
NAME` - looks up which bus ID the device has now (another USB port,
another bus ID) and passes `-usbdev usbip:127.0.0.1:3240,busid=ID`; a
device not plugged in, not shared, in use or matching twice (two
identical devices without a serial) is left out with a note, and the VM
starts without it. "Attach now" / "Detach now" on the page do `usb
attach` / `usb detach` on a running VM. Without usbipd-win the page says
so and offers "Install usbipd-win" (winget), "Manual install..." (the
download page and the steps) and "Check again". A VM installed as a Windows
service gets only its `usbdev` lines; `vslop -config vm.cfg` alone
ignores `usb-device` lines.

**Linux, `vslop start NAME`:** with the kernel's `usbipd` running (`modprobe
usbip-host; usbipd -D; usbip bind -b 1-4`), the usb-device lines are
found in its device list on 127.0.0.1 (port 3240, or `server=` in the
line) by VID:PID and serial. The SDL window has no menus: on Linux use
`vslop usb NAME` (it lists what the server shares; sharing is `usbip
bind` as root) or the control port.

At run time, on the control port: `usb` (what is attached, with transfer
counts), `usb list [HOST[:PORT]]` (what the server shares: bus ID,
VID:PID, speed, interface classes), `usb attach ID [HOST[:PORT]]`,
`usb detach ID`. The guest sees a plug-in and an unplug, as with a real
device. `stat` has one line per device.

Limits: USB 1.1/2.0 devices go to the controller's USB 2 ports 3 and 4,
USB 3 devices to ports 5-8, so at most two USB 2 devices at once (four in
all). Isochronous OUT transfers (USB speakers) do not work. Snapshots are
refused while a host device is attached (`usb detach` first). Bulk transfer
speed is below native: one transfer per endpoint at a time over TCP.

**Webcams** (UVC) work: their isochronous IN stream is carried too, and
their controls (exposure, gain, a vendor's extension unit) reach the
camera unchanged. Two cameras need the two USB 2 ports, so no other USB 2
host device at the same time. In a Linux guest:

    v4l2-ctl --list-devices
    v4l2-ctl -d /dev/video0 -c auto_exposure=1,exposure_time_absolute=60,gain=255
    v4l2-ctl -d /dev/video0 --set-fmt-video=width=1280,height=1024,pixelformat=MJPG --stream-mmap --stream-count=100

`stat` (or `usb`) has a line per camera stream: packets from the server,
packets to the guest, and every packet dropped by reason ("guest too
slow" when the guest fell more than about 256 ms behind). Isochronous OUT
(USB speakers, the playback side of headsets) does not work: use
`-audio`. Run on Windows with two cameras in an Ubuntu 24.04 guest; not
yet tried with a Windows guest's camera driver.

### The secure profile

    vslop -profile secure -bios OVMF.fd -cdrom ubuntu.iso -net user -m 4096 -smp 2

A machine with the smallest set of devices a modern guest needs, all of
them virtio: the legacy device models (IDE, the e1000e, USB, the
std-VGA alone) are not on the bus at all, so a hostile guest cannot reach
their code (SECURITY.md, "The secure profile"). What it turns on and off:

- needs `-bios` (UEFI firmware, OVMF); `-kernel` works with it
- on: virtio-gpu (`-vga virtio`), virtio-input (keyboard and tablet),
  virtio-net for `-net user` - always `restrict=internet`, never the host
- CD-ROMs (`-cdrom`, `-guest-tools`) on AHCI, which is there only when
  one is given; no IDE controller
- the hard disk (`-hda`) on virtio-blk (`-hd-bus virtio`; another
  `-hd-bus` is refused)
- refused: `-usb` (and so `-usbdev`), `-ide`, `-fda`, `-vga std`, `-nested`, `-noapic`,
  `-net user,host`, `model=e1000e`, `-share` without `,ro`, `-audio`, `-control` or
  `-serial tcp:` on another address than 127.x (on 127.0.0.1 they work,
  with a warning)
- the guest agent only with `-agent` (not because of `-guest-tools`); its
  file transfer is off as everywhere since 0.7.0 (`-agent-files both`, or
  `to-guest`, `from-guest`, turns it on)
- kept: the platform devices (PIC, PIT, I/O APIC, CMOS, PCI bridges, ACPI,
  fw_cfg, the firmware's flash, the PS/2 keyboard controller for the
  firmware and the reset line, COM1), `-tpm`, `-bios-vars`

vslop prints what the profile turned on and off when it starts. A guest
needs virtio drivers: Linux has them; Windows needs NetKVM, viogpudo and
vioinput and viostor from the guest tools disc,
so install Windows without the profile first. In `-config`: `profile =
secure`; in vslop-manager: the "Linux, secure profile (virtio only)"
preset for a new VM.

### Sound (-audio)

    vslop -audio -bios OVMF.fd -hda disk.vdi -net user -m 4096

(With `-engine hcs` a Windows guest's sound goes another way:
docs/HCS_ENGINE.md "Sound and microphone".)

`-audio` adds an Intel HD Audio controller (ICH6, 8086:2668, PCI 00:1B.0,
MSI) with one codec: a stereo DAC behind a line-out jack, 44.1 and 48 kHz,
8/16/20/24/32-bit, with volume and mute, and an ADC behind a microphone
jack (see "Microphone" below). Linux's `snd-hda-intel` (with the generic
codec driver) uses it, and Windows' own HD Audio driver should (not tried
yet). Where the sound goes:

- `-audio` or `-audio host`: the host's speakers. Windows: waveOut (the
  default output device; by design about 90 ms behind the guest: three
  20 ms buffers and about 30 ms in the card's buffer; not yet measured).
  Linux: ALSA's
  `default` device (PulseAudio/PipeWire through their ALSA plugin), only in
  a build made where ALSA's headers were installed (`make` says so;
  `NOALSA=1` leaves it out); without it, or when the host has no sound
  device, vslop prints a note and drops the sound.
- `-audio none`: the card is there, the sound goes nowhere.
- `-audio wav:FILE`: 48 kHz 16-bit stereo into FILE (made or replaced;
  silent stretches between the guest's streams are left out; at most 2 GB).
  For tests: what the guest played, without a speaker.

The guest's sound is turned to 48 kHz stereo; when the host falls behind
vslop drops the newest sound, when the guest falls behind it plays
silence - the guest is never slowed down. The card's streams are run
every 2 ms by a thread of vslop's own (the sound clock), not only when a
guest CPU leaves the guest, so a busy or idle guest does not starve them.
The host's speakers and microphone tick on their own crystals, a little
faster or slower than vslop's clock; vslop learns the difference and
corrects the rate by up to 0.5 % (inaudible) to keep its buffers at a
steady level. The control port's `stat` has four lines about it (see
"Sound statistics" below). In
`-config`: `audio`, `audio = wav:out.wav` (inside the VM file's folder: an absolute path
or `..` is refused, SEC-014) or
`audio = off`. vslop-manager: Settings, "Sound card (HD Audio)".

#### Microphone (-mic)

    vslop -audio -mic on -bios OVMF.fd -hda disk.vdi -m 4096

The sound card's microphone input is **off by default**: the guest sees a
microphone jack, and records silence from it. With `-mic on` the guest
hears this computer's default microphone, under these rules:

- vslop opens the microphone only while the guest records (its HD Audio
  input stream runs) and the microphone is on, and closes it as soon as
  either stops. While it is open Windows shows its microphone-in-use
  icon in the notification area.
- Switched off, the guest gets silence from the next sample on; nothing
  captured before reaches it later.
- Whether it is on is not part of a snapshot: loading one never switches
  it on.

Switch it while the VM runs: the VM window's Devices > Microphone (ticked
while on), or the control port's `mic on` / `mic off` (`mic` shows it).
That lasts until the VM stops; the next start has what vm.cfg or the
command line say. In `-config`: `mic = on` (no line: off). vslop-manager:
Settings > Sound, "Microphone" (offered when the sound card is ticked).
`-mic` needs `-audio`.

Where the sound comes from: Windows: WASAPI, the default capture device,
converted to 48 kHz stereo by Windows. If Windows' privacy settings do not
let desktop apps use the microphone (Settings > Privacy & security >
Microphone), vslop says so and the guest records silence. Linux: ALSA's
`default` capture device (PulseAudio/PipeWire), in a build made with
ALSA's headers. ALSA cannot run inside the full process sandbox, so start
the VM with `-mic on` (or `-audio host`) if you want to use the
microphone. A microphone switched on later under the full sandbox stays
silent, and vslop prints a note. `-mic tone` gives the guest a 1 kHz test
tone instead of a device (for tests).

#### Sound statistics

The control port's `stat` (or `vslop_ctl.py ADDR stat`) has four lines
for the sound card. Counters run from vslop's start; frames are 48 kHz
frames (48 = 1 ms).

`audio:` - the card, the sink and the microphone:

- `frames played`: frames the guest's output stream put into the buffer
  for the speakers (after the conversion to 48 kHz), silence included
  while a stream runs and the guest has nothing to play.
- `dropped (sink behind)`: frames lost because that buffer (341 ms) was
  full - the speakers took sound more slowly than the guest made it.
- `underruns (N ms of silence)`: how often the speakers found the buffer
  empty while the guest's stream ran (each time vslop plays silence until
  the buffer has refilled), and how much silence that was in all.
- `frames recorded`: microphone frames that reached the guest.
- `underruns (N ms of silence)` (microphone): how often its buffer ran
  dry while the guest recorded; the guest then got silence until 40 ms
  were queued again.
- `skipped (N times over 200 ms queued)`: frames thrown away because more
  than 200 ms had piled up (the guest's stream was not run for that long):
  the oldest are dropped down to 40 ms so the delay stays short.
- `dropped (ring full)`: frames the microphone delivered when its buffer
  (341 ms) was full.
- `thrown away (not recording or paused)`: frames captured while nothing
  was to take them - the machine paused or in a snapshot, the guest's
  input not on the microphone, the start of a recording. Not a loss.

`audio out:` and `audio in:` - how the streams run, one line each way:

- `ring A/B/C ms (min/avg/max, target T)`: the buffer's level, looked at
  every 10 ms after each stream's first second. A minimum near 0 means
  underruns are close; the average should sit near the target.
- `rate correction N ppm (clock difference learnt M ppm, S s at the
  +-5000 limit)`: the correction now (parts per million; + = the buffer
  is above its target, or the host device's clock is faster than
  vslop's), made of a fast part that brings the level back after a step
  and a slow part that learns the clock difference (M; it settles within
  a few minutes and is kept for the next stream). M is the host device's
  real drift - a few hundred ppm is common for USB microphones and
  webcams. Time at the limit means the device is further off than vslop
  corrects (a log line says so once).
- `longest without a run Z ms`: the longest time the stream went without
  being moved - by the sound clock (every 2 ms), CPU 0, or the guest
  reading its position (which happens many times a millisecond in a busy
  guest). `late stretches over 20 ms` counts such gaps longer than 20 ms;
  `ms not caught up` is the time of gaps over 100 ms that the stream
  skipped (the host was stalled). For the input, the microphone's frames
  of that time are dropped as well (shown when it happened), so its
  buffer does not jump.

`audio clock:` - the sound clock thread itself: how many runs it made
while a stream ran, the time between two runs (p50, p99, longest; 2 ms
when the host keeps up), and the longest it waited for the device lock
(and how often over 20 ms). A long gap on both `audio out:` and
`audio in:` together with a long gap here means the thread itself was
held up: by the host's scheduler (the gap is long, the lock wait short)
or by a guest CPU holding the device lock (the lock wait is long).

What to look for after a test: `underruns` and the microphone's
`skipped`/`dropped` should not grow while the guest plays or records;
if they do, the `audio out:`/`audio in:` line says whether the stream was
not run in time (late stretches, longest gap, `audio clock:`) or the
host device's clock is further off than the correction reaches (time at
the limit).

The guest asks for its own rate and format (44.1 or 48 kHz, 16-bit,
stereo; mono where the driver offers it); vslop converts. The control
port's `stat` line `audio:` also says whether the microphone is on, whether
a capture device is open now and how often one was opened.

### Screenshots and recording

    vslop -config "%USERPROFILE%\vslop VMs\My VM\vm.cfg"     (View > Save a screenshot, Start recording)
    vslop -audio -bios OVMF.fd -hda disk.vdi -record demo.mp4,fps=30
    python3 tools/vslop_ctl.py pipe:myvm none screenshot
    python3 tools/vslop_ctl.py pipe:myvm none record start
    python3 tools/vslop_ctl.py pipe:myvm none record stop

**Where.** The VM window's View menu: "Save a screenshot" (Right Ctrl+E)
and "Start recording (screen and sound)" / "Stop recording" (Right
Ctrl+C); the Linux SDL window has the same keys. The title shows "[REC]"
while a recording runs and the saved file's name for 5 seconds. vslop-manager: **Screenshot** and
**Record** / **Stop recording** for the selected running VM (through its
control pipe); its State column says "running, recording" and the status
line shows the file. Scripts: the control port's commands below.

**The Captures window** (vslop-manager's **Captures** button, the VM
running or not) lists the selected VM's capture folder: its `.png`,
`.jpg`/`.jpeg`, `.mp4` and `.avi` files with a thumbnail (pictures;
recordings get an icon), kind, date and size, newest first (click a
column to sort by it). **Open** (double-click, Enter) opens the file in
Windows' program for it; **Rename** (F2) keeps the extension and refuses
a name that is taken, a path, `..` or a device name such as `CON`;
**Delete** (Del) asks, then moves the file to the Recycle Bin; **Show in
folder** opens Explorer on it. Only plain files are listed: folders,
links, other extensions and names with control or text-direction
characters are not, and at most 10000 files are shown. Thumbnails are
made by Windows' own picture codecs, for files up to 64 MB. Not yet run
on Windows (Wine only).

**Files.** Into the capture folder: `-capture-dir DIR` (`capture-dir =`
in `-config`), else `screenshots` next to the `-config` file (vslop-manager's
VMs: the VM's folder), else Windows `%USERPROFILE%\Pictures\vslop`, Linux
the working folder. Made if missing. Names are `vslop-YYYYMMDD-HHMMSS.png`
(`.mp4`, `.avi`), or a NAME you give - always a bare file name, never a
path. An existing file is never replaced (the command fails instead); new
files are readable by you only (Linux mode 0600; Windows an access list of
you, SYSTEM and the administrators).

**Control port commands** (`-control`; every answer is one line, the
path first):

| Command | |
|---|---|
| `screenshot [NAME]` | The screen as a PNG (text modes included; the guest's own resolution). `OK PATH (WxH)` |
| `record start [NAME] [fps=N] [size=WxH]` | Start recording; NAME's extension picks the format (`.mp4` Windows only, `.avi`), none: the build's default. `OK recording to PATH (WxH, N fps, FORMAT, with sound)` |
| `record stop` | Stop and finish the file. `OK stopped PATH: seconds, size, frames (new pictures, dropped), MB` |
| `record status` | The same line while it runs; after a recording, how it ended |
| `capture start [CARD] [NAME]` | Packet capture of network card CARD (0-3, default 0; see `-net user,capture=`) into NAME, a bare file name in the capture folder (default `vslop-YYYYMMDD-HHMMSS.pcap`; an existing file is never replaced). `OK capturing card N's frames into PATH (at most M MB)`; refused while that card captures already. The size limit is the card's `capture-max` |
| `dns reload [CARD]` | Read the `dns-hosts=` file of card CARD (default: every card that has one) again: `OK card N: E names from FILE`; a file that cannot be read or does not parse leaves the old entries in use (`ERR card N: kept the old entries: line L: ...`) |
| `dns log [CARD] [N]` | The last N (1-32, default 10) queries of card CARD (default 0) with `dns-log` on, as the log file has them |
| `capture stop [CARD]` | End it; what is queued is still written. `OK capture of card N stopped: F frames, D dropped; PATH is finished once written` |

`stat` has a `record:` line too, and a `capture card N:` line for each card captured since the start (state, file, frames and MB, dropped, MB written), a `dns card N:` line for each card with DNS control (hosts entries, sinkhole, redirects, how many queries each source answered) and a `dns-log card N:` line with the last 3 queries for each logging card. `-record FILE[,fps=N][,size=WxH]` records
from the start (FILE is a path there; not a `-config` key).

**Formats.**

| | Windows | Linux |
|---|---|---|
| Default | `.mp4`: H.264 video + AAC sound (Media Foundation, part of Windows) | `.avi`: Motion JPEG video + PCM sound |
| Also | `.avi` as on Linux; and when Media Foundation cannot start (Windows N without the Media Feature Pack, Server without Desktop Experience), vslop records `.avi` instead and says so | - |
| Plays in | Windows' own players, VLC, browsers, editors (not yet tried on a real Windows machine) | VLC, mpv, ffmpeg and editors that read Motion JPEG (checked with ffmpeg); Windows' own players: not tried |

Nothing new has to be installed for either: Media Foundation comes with
Windows and is loaded from System32 when a recording starts; the AVI
writer and its JPEG encoder are vslop's own. The Linux build does not use
ffmpeg (the process sandbox does not let vslop start other programs); for
an MP4 from an AVI: `ffmpeg -i in.avi -c:v libx264 -c:a aac out.mp4`.

**How it records.** A separate thread takes the same picture as
`screenshot` at a fixed rate (30 fps, `fps=1..60`), scales it into the
recording's size and hands it to a writer thread through a short queue;
the guest's CPUs never wait for either. When the writer falls behind the
queue fills and pictures are dropped - counted in the stop line - and the
video's timing stays right (the previous picture lasts longer). A screen
that did not change costs almost nothing (a repeat, a few bytes).

- **Size.** Fixed when the recording starts: the screen's size then (at
  most 3840x2160), or `size=WxH`. When the guest changes resolution later,
  the new picture is scaled into that size with black bars where the shape
  differs (one file, no restart). For a recording of an installation that
  begins in text mode, give `size=1280x800` (or the desktop's size).
- **Sound** is the guest's `-audio` output (whatever sink it goes to,
  `-audio none` included), 48 kHz stereo, placed by the time it was played:
  silence where the guest played nothing. Without `-audio`: video only.
- **Ending.** `record stop`, the menu, closing or quitting vslop, and the
  guest powering off all finish the file so it plays. A write error (the
  drive full) or less than 512 MB free on the folder's drive stops the
  recording by itself with the file finished; the machine runs on, and
  `record status` says why. AVI files go on in a new part (`NAME-2.avi`)
  every 1 GB (the AVI 1.0 limit).

**Size per minute** (AVI: from picture sizes measured with vslop's
encoder - a recorded Linux text screen, the Ubuntu desktop screenshot on
the website; MP4: the bitrate vslop sets, not yet measured on Windows;
"moving" means the picture changes every frame):

| Screen | AVI (MJPEG, quality 80) | MP4 (H.264; bitrate set, Windows) |
|---|---|---|
| Text 720x400, still | 0.05 MB | under 0.1 MB |
| Text 720x400, scrolling at 30 fps | ~35 MB (~20 KB a picture) | up to 7.8 MB (1.0 Mbit/s) |
| Desktop 1280x800, still | 0.05 MB | under 0.1 MB |
| Desktop 1280x800, all moving at 30 fps | ~90 MB (~50 KB a picture), more for photos and video | up to 28 MB (3.7 Mbit/s) |
| Desktop 1920x1080, all moving at 30 fps | ~180 MB (estimated) | up to 56 MB (7.5 Mbit/s) |
| Sound | +11.5 MB (PCM) | +1.4 MB (AAC 192 kbit/s) |

The H.264 bitrate is 0.12 bit per pixel per frame (0.5-20 Mbit/s) and is
an upper bound: unchanged frames are not encoded again. A desktop where
only the mouse and a few windows move records far below these numbers.

### The process sandbox

vslop always restricts its own process once the guest runs; there is no
option to turn that off (`-sandbox` is refused; a `sandbox = ...` line
left in an older `-config` file is ignored with a note). A
guest that escapes a device model then holds a process that can do little
more than vslop itself needs (SECURITY.md, "The process sandbox"):

- **Linux:** no new privileges; Landlock (kernel 5.13+): files only beneath
  what the options named - the `-tpm` and `-bios-vars` files' folders,
  `-share` folders (read-only ones read-only), `-snapdir` (with
  `-control`), the guest agent's folder, `-screenshot`'s folder, the local
  sockets' folder - and no new TCP listening socket (kernel 6.7+); images,
  firmware and the kernel were opened before. A seccomp filter allows only
  the system calls vslop uses: no programs started, no executable memory,
  only KVM's ioctls, IPv4 and IPv6 sockets only (no local or raw ones). A blocked call ends vslop with
  exit code 159 and a line naming it. (Only a developer build made with
  `make SANDBOX_DEBUG=1` has a log mode, `VSLOP_DEBUG=sandbox`, that logs
  the call and lets it through, to find a missing one; `vslop -version`
  then lists `sandbox-debug`.)
  What reduces it, for technical reasons only: with the SDL window, and
  with `-audio host` (ALSA), only "no new privileges" applies (their
  libraries load code and open files at run time); the start-up line and
  `stat` say so. A step the kernel does not have (old kernels without
  Landlock) is noted, never fatal. A kernel that has Landlock and then
  refuses a thread stops vslop (since 0.7.0): it would run on with that
  thread outside the file rules.
- **Windows:** vslop joins a job object of its own (no child processes,
  no desktop switching or system settings changes), turns on process
  mitigation policies (no dynamic code, strict handle checks, no extension
  points or remote images, system fonts only, no child processes) and
  removes every privilege from its token except SeChangeNotify. Each step
  that Windows refuses is noted, never fatal.

The first line vslop prints says what applied (`vslop: sandbox: ...`);
the control port's `stat` repeats it. Under the sandbox the window's
"Open received files" may not open Explorer (no child processes).
`VSLOP_DEBUG=escapetest` (or `debug escapetest` on the control port) tries
what an escaped guest would - read `/etc/passwd`, start a program - and
reports the result; on Linux, vslop stops there.

### UEFI variables and Secure Boot

With `-bios-vars FILE`, OVMF finds a flash chip where its variable store
is (vslop emulates the command set of QEMU's `pflash_cfi01`, which OVMF
probes for) and writes its variables there; vslop saves the store to FILE
a second after the firmware or the OS last wrote one, and at exit. FILE
holds the store only, the same format as QEMU's `OVMF_VARS.fd`.

    vslop -bios OVMF.fd -bios-vars my.vars ...                 one image: my.vars made from its store
    cp OVMF_VARS_4M.ms.fd my.vars                              split images: copy the store first
    vslop -bios OVMF_CODE_4M.fd -bios-vars my.vars ...
    vslop -bios OVMF_CODE_4M.fd -bios-vars my.vars -bios-vars-from OVMF_VARS_4M.ms.fd ...
                                                               ... or let vslop make the copy on the first run
    vslop -bios bundled:OVMF_CODE.fd -bios-vars my.vars -bios-vars-from bundled:OVMF_VARS.fd ...
                                                               the firmware that comes with vslop

`bundled:NAME` (for `-bios` and `-bios-vars-from`, and in vm.cfg) names a
firmware file shipped with vslop: next to vslop.exe in the Windows zip, in
`firmware/` beside `vslop` in the Linux tarball. Only `OVMF.fd`,
`OVMF_CODE.fd`, `OVMF_VARS.fd` and `OVMF_VARS_4M.ms.fd` are taken, never a
path; a VM that says `bundled:` follows vslop to a new version's folder.

**Secure Boot** works this way with Ubuntu's (22.04) `ovmf` package, no
firmware build needed: `OVMF_CODE_4M.fd` (the plain one, not `.secboot`,
which needs SMM that vslop does not have) with a copy of
`OVMF_VARS_4M.ms.fd` (Microsoft's KEK and db, Canonical's PK, Secure Boot
on). On KVM it boots Microsoft-signed shim, signed GRUB and Ubuntu's signed
kernel ("Secure boot enabled", kernel lockdown) and refuses the unsigned
UEFI shell (`tests/test_uefi_flash.sh`). On Windows/WHP (2026-12-19) the
same two files boot Ubuntu 24.04.1's live ISO with Secure Boot on (shim,
GRUB, signed kernel: `mokutil --sb-state` says "SecureBoot enabled",
kernel lockdown "integrity") and an installed Windows 11 (below):

    vslop -bios OVMF_CODE_4M.fd -bios-vars ubuntu-sb.vars -bios-vars-from OVMF_VARS_4M.ms.fd ^
          -cdrom ubuntu-24.04.1-desktop-amd64.iso -m 4096 -smp 2 -usb -net user

The two files come from Ubuntu's `ovmf` package (`/usr/share/OVMF/` on
Ubuntu 22.04); copy them to the Windows machine. The Windows ZIPs include a matching split pair from pinned EDK2 (`tools/make_ovmf_release.sh`, pins and
VARS hashes in `tools/ovmf.lock`): `OVMF_CODE.fd` with `OVMF_VARS_4M.ms.fd`
(Microsoft's KEK and db, the Ubuntu platform key as PK, Secure Boot on).
`tools/build_ovmf.sh` alone builds a firmware from a pinned
EDK2 release (Secure Boot, TPM 2.0, no SMM) for when no package is at hand
(run on Linux 2026-12-19: Secure Boot boots on KVM with Ubuntu's
`OVMF_VARS_4M.ms.fd` as the template, the store layouts match; it has no
UEFI shell, which EDK2 leaves out of Secure Boot builds).

vslop refuses a FILE that is not a variable store, or that does not match
the firmware's store size; one saved by vslop before 2026-12-18 (the whole
image) is refused with a note to delete it. Changing a VM's `-bios` to
another firmware build usually needs a new FILE.
Snapshots (`snapshot save/load`) hold the store too: a load puts the
variables back as they were and FILE follows a second later.

**Without `-bios-vars`** (vm.cfg without a `bios-vars` line) the variables
live in memory for the run only: they survive a guest reboot, but every
start begins again from the firmware image's own store, so boot entries
and Secure Boot keys the guest set are gone. The sign: every start shows
"BdsDxe: loading Boot0002 ... Disk" and "Reset System" (the disk's fallback
loader making the boot entries again) before the OS's own entry. vslop says
so when the guest first writes a variable ("UEFI variables are not kept:
this VM has no -bios-vars store"). vslop-manager gives every new UEFI VM a
store (since 0.6.5 also with the one-image `OVMF.fd`, the store made from
the image's own at the first start); for an existing VM tick Settings >
Security, "Keep UEFI variables" (the details pane says "UEFI variables:
not kept between starts" while it is off). A FILE that exists but cannot
be read (open in another program, no permission) is refused at start,
never replaced by a fresh store. `VSLOP_DEBUG=fwvars` traces it: where the
store came from, the firmware's first flash reads and writes (its flash
probe), then every 1024th write, each save to FILE and what was left at
exit. The boot menu timeout is not one to test with: OVMF writes its own
`Timeout` at every boot (its default; QEMU's `-boot menu=on,splash-time=`
sets it there, vslop has no such option), so `efibootmgr -t N` lasts until
the next boot whatever the store. A boot entry (`efibootmgr -c`) or a
variable of one's own in `/sys/firmware/efi/efivars` shows the store at
work. Since 0.6.5 the store is mapped read-only into the guest while the
firmware reads it (fewer exits); `VSLOP_DEBUG=noromd` turns that off, as
before, to tell a problem there from others. A save that holds the machine
for half a second or more is said in the log.

**Windows 11 with Secure Boot.** An installed Windows that so far ran with
`-bios OVMF.fd` keeps its disk; only the firmware changes. The new store
has no "Windows Boot Manager" entry, so the first boot goes through the
disk's fallback loader `\EFI\BOOT\BOOTX64.EFI` (Microsoft-signed, which the
store's keys accept), and Windows then writes its own "Windows Boot
Manager" entry into FILE. Run on WHP (2026-12-19) with an installed
Windows 11 Home 23H2 that had run with `-bios OVMF.fd` until then: it
boots, `Confirm-SecureBootUEFI` says True, `Get-Tpm` TpmReady, and boots
again from the same FILE; the old command line (`-bios OVMF.fd`, no
`-bios-vars`) still boots the disk, with Secure Boot off:

    vslop -bios OVMF_CODE_4M.fd -bios-vars win11-sb.vars -bios-vars-from OVMF_VARS_4M.ms.fd ^
          -hda win11.img -tpm win11.tpm -rtc local -m 4096 -smp 2 -usb -net user,model=e1000e

(`model=e1000e` because that Windows has no NetKVM driver yet; the
firmware does not depend on it.)

Check in Windows (PowerShell as administrator): `Confirm-SecureBootUEFI`
says True. Turn BitLocker off (or have its recovery key at hand) before the
first boot with a different firmware: the TPM's measurements change with
it. Going back to `-bios OVMF.fd` (no `-bios-vars`) boots the same disk as
before, with Secure Boot off.

### Encrypting the TPM's state

The TPM's state file (`-tpm`, or the default DISK.tpm) holds the TPM's
secrets: what BitLocker's key is sealed with, Windows Hello's keys. It
is readable by its owner only, but anyone who gets a copy of the VM's
folder - a backup, a copied disk, another administrator - gets the TPM
with it, and with the disk can unlock BitLocker. On Windows,
`-tpm-protect user` (vm.cfg `tpm-protect = user`; vslop-manager:
Settings > Security, "Encrypt the TPM's state for this Windows user")
encrypts the file for the Windows user vslop runs as, with Windows'
DPAPI, and binds it to the VM's SMBIOS UUID (`-uuid`; vslop-manager gives
every VM one).

**Before turning it on, save the guest's BitLocker recovery key outside
the VM** (in the guest: Settings > Privacy & security > Device encryption
> BitLocker recovery key, or `manage-bde -protectors -get C:` as
administrator). vslop-manager asks for this when the box is ticked, and
vslop's console says it when it encrypts the file.

- **What it protects against:** a copied VM folder or backup: on another
  computer, as another Windows user, or as the state file of another VM,
  the file does not open, so the TPM's keys stay locked away.
- **What it does not:** malware running as the same Windows user can
  decrypt it just as vslop does, and it does not encrypt the disk (use
  BitLocker in the guest for that). Machine snapshots and saved states
  (`snapshot save`, `stop --save`) hold a copy of the TPM's state, and
  that copy is encrypted as the file is (this user, this VM's UUID):
  such a snapshot loads only for this user on this computer, in this VM.
  The rest of the snapshot is not encrypted: it holds the guest's
  memory, where BitLocker's unlocked key is in plain form anyway.
  Snapshots taken before the option was turned on hold the TPM's state
  in plain form: delete those you do not need.
- **What you lose:** the VM now starts only for this user on this
  computer. Moving it to another user or computer, a reinstalled Windows,
  or an administrator's reset of the user's password (DPAPI's key goes
  with it) makes the TPM unreadable. Keep BitLocker's recovery key, and
  turn the option off (vslop then decrypts the file at its next start)
  before moving the VM. Changing the VM's UUID has the same effect, so
  `vslop set NAME uuid=...` and vslop-manager refuse it while the file is
  encrypted (or cannot be read with the option on): turn the option off,
  start the VM once (that decrypts the file), then change the UUID. A
  clone gets a new UUID and a new, empty TPM; its state is not copied, and
  `vslop clone` says so.

Turned on, the existing plain file is encrypted at the next start and
replaced in one step (no plain copy is left beside it); the old plain
bytes may stay in the drive's free space, in backups and in shadow copies
taken before, so turn it on before the TPM holds keys that matter (when
the VM is made) where you can. Turned off, the file is decrypted again at
the next start, which only the same user on the same computer can do.
When the file cannot be decrypted vslop does not start and says why; it
never starts with a new, empty TPM in its place, which would lose
BitLocker's keys. If the old keys are not needed (with BitLocker's
recovery key at hand), move the file away and the VM gets a new TPM.

### Config files

The VM's folder and its `vm.cfg` - format 2, with any number of `disk` and
`net` lines, a name, a note, an icon - are described in full in
[VM_FORMAT.md](VM_FORMAT.md), with why vslop has its own format rather
than VirtualBox's `.vbox`. In short:

`-config FILE` reads a VM's options from a text file (UTF-8), one per line,
named as on the command line without the dash. A switch is the bare name (or
`= on`/`= off`); `#` at the start of a line is a comment. Paths that are not
absolute are relative to the file's folder, and may contain spaces, `#` and
any characters; a value in double quotes keeps spaces at its ends.

    # Windows 11
    name   = Windows 11
    m      = 8192
    smp    = 2
    bios   = C:\vslop\OVMF.fd
    hda    = win11.img
    cdrom  = D:\iso\Win11_23H2.iso
    tpm    = win11.tpm
    usb
    net    = user
    kbd    = fi
    control = 5555,token=0123456789abcdef

    vslop -config "C:\Users\me\vslop VMs\Windows 11\vm.cfg" -m 4096

Keys: `m smp bios kernel initrd append hda fda cdrom boot tpm net kbd
control serial accel display close share usb nested hyperv ahci ide noapic nofast
gditext virtio-input profile mem-pages` (and the others in `src/core/vslop_config.h`), plus `name` and `os`, which describe the VM for the manager and
are ignored by vslop. Anything else is refused with the line number; a config
file cannot load another one or create files. Limits: 64 KB, 4096 bytes a
line, 256 options. The manager writes these files; they can be edited by
hand too.

### Booting Linux

    vslop -kernel bzImage -initrd initrd.gz

The kernel is started directly, with no BIOS and no window: the terminal
`vslop` was started from is the guest's serial console, and Ctrl-] quits.
With `-bios OVMF.fd` as well, the UEFI firmware starts the kernel instead.
`tests/test_linux_boot.sh` does this end to end: it downloads Alpine Linux's
kernel, builds a BusyBox initrd with `tests/make_initrd.py`, and boots it to a
shell.

### VHD disks

`-hda disk.vhd` (or a `-drive`, a vm.cfg disk line, Attach disk) uses a
VHD as it is, fixed or dynamic, reading and writing it in place: the
format is taken from the file's bytes, whatever its name. It is the
format the HCS engine runs (docs/HCS_ENGINE.md), so a VM on a `.vhd`
switches between `engine = hcs` and the native engine with no conversion;
the two never open the file at once (the lock below). A dynamic VHD grows
by whole blocks (2 MB in the ones Hyper-V makes) as the guest writes; TRIM does not
shrink it. Disk snapshots and linked clones of a VHD disk (0.7.0) are
differencing VHDs in the VM's `Snapshots` folder, which the HCS engine
runs too; a differencing VHD made elsewhere opens with its parents when
they are in the VM's folder (docs/DISK_FORMATS.md says which parent paths
vslop follows). Refused, with the reason: a damaged VHD, and a parent
outside the VM's folder. `vslop clone` copies it into a new VHD;
`-resize` makes it larger ("Disk space" below).

### VHDX disks

`-hda disk.vhdx` (or a `-drive`, a vm.cfg disk line, Attach disk) uses a
VHDX as it is, fixed or dynamic, reading and writing it in place (0.7.0):
the format Hyper-V gives new disks, and one the HCS engine runs as it is,
so a VM on a `.vhdx` switches engines with no conversion, as with a VHD.
A Hyper-V VM's disk can be the disk of a vslop VM this way (with `-bios`
for a Generation 2 VM; docs/DISK_FORMATS.md "Importing a Hyper-V VM").

`vslop -create disk.vhdx 65536` makes a new, empty one (a few MB, growing
by 32 MB blocks as the guest writes; TRIM does not shrink it), and `vslop
clone` copies a disk into a new VHDX when the copy's name ends in
`.vhdx`. If vslop or the host stopped in the middle of a write, the
file's log is replayed at the next start (vslop says so; opened
read-only, the replay is held in memory and the file left as it is).
Disk snapshots and linked clones of a VHDX disk (0.7.0) are differencing
VHDXs in the VM's `Snapshots` folder, which the HCS engine runs too; a
differencing VHDX made elsewhere opens with its parents when they are in
the VM's folder. Refused, with the reason: a VHDX with 4096-byte logical
sectors (vslop's disk controllers show 512-byte sectors: run that VM with
`engine = hcs`; its snapshots too), a damaged one, and a parent outside
the VM's folder. `-resize` makes it larger ("Disk space" below).
Details: docs/DISK_FORMATS.md.

### VirtualBox disks

`-hda MyVM.vdi` uses a VirtualBox disk as it is, reading and writing it in
place (shut the VM down in VirtualBox first, and keep a copy).

**A disk image in use elsewhere is refused**, not opened: vslop says "it is
in use by another program (VirtualBox with this VM running, or another
vslop?)" and does not start. While vslop runs, nothing else may write its
images. On Windows the file's share mode does this against every program,
VirtualBox included; on Linux it is an `flock()` lock, which another vslop
respects (VirtualBox there only as far as it takes such locks itself, so
still shut the VM down first). A disk vslop may only read (no write
permission, a read-only file or drive) runs with a WARNING on the console:
every write the guest makes to it then fails as a disk error.

VMs with snapshots work too. Each snapshot freezes the disk image it was
taken on and puts a differencing image on top (in the VM's `Snapshots`
folder); the VM runs on the newest one. vslop reads a block from the newest
image that has it, down to the base image, and writes only to the newest:

    vslop -hda "VirtualBox VMs/MyVM/MyVM.vbox"                    # the VM as it is now
    vslop -hda "VirtualBox VMs/MyVM/Snapshots/{uuid}.vdi"         # the same, by its newest disk
    vslop -hda "VirtualBox VMs/MyVM/MyVM.vbox" -vbox-snapshot "Snapshot 1"

- **The current state** (`-hda MyVM.vbox`, or the newest `.vdi`): the disk
  the VM would boot (the first hard disk attached, if it has several; vslop
  says so). Writes go to the newest image only, as in VirtualBox; the older
  images are opened read-only and never changed. The parents are found
  through the `.vbox` file (given, or found next to the disk), else by
  looking at the `.vdi` files in the disk's folder, its `Snapshots` folder
  and the folder above.
- **An older snapshot** (`-vbox-snapshot NAME`, the name shown in
  VirtualBox, or the snapshot's UUID): starts from the disk as it was when
  the snapshot was taken. Nothing in the VM's folder is written: the guest's
  writes are kept in memory and lost when vslop exits. A snapshot taken
  while the VM was running starts like after a power cut (vslop does not
  restore the saved memory).
- **An image with snapshots on top** (`-hda MyVM.vdi` when the VM has
  snapshots, or any older image of the chain) is never written: changing it
  would change every snapshot above it. vslop says so and keeps the guest's
  writes in memory, as for an older snapshot. Pass the `.vbox` file or the
  newest disk to run the VM's current state.
- Refused, with a message: a parent image that is missing, one that has
  been changed since the snapshot was taken (its modification UUID differs
  from the one the snapshot recorded), more than 64 images, a chain that
  loops, and damaged headers or block maps. An image whose snapshots live
  somewhere vslop does not look (a VM with a snapshot folder elsewhere, and
  no `.vbox` next to the disk) cannot be recognised as having snapshots:
  pass the `.vbox` file.
- Where a `.vbox` may send vslop (SECURITY.md AUD-03): a `.vbox` you give
  may name parent images anywhere (read-only, checked by UUID), but the
  image vslop writes - the VM's current disk - must be in the `.vbox`'s
  folder (where VirtualBox keeps a VM's disk and Snapshots) or in
  VirtualBox's own `VirtualBox.xml`; otherwise vslop stops and says to pass
  that disk itself (`-hda DISK`). A `.vbox` vslop finds next to a disk you
  gave is followed only inside its own folder. Likewise a VM folder's
  `snapshots.cfg` names only files in the folder, or the disks `vm.cfg`
  names (AUD-02).

Only VDI images: a VM whose disk is a `.vmdk` or `.vhd` is refused. Tested
against images and `.vbox` files written to VirtualBox's format by
`tests/test_vdi_chain.py`, and on Windows with a real VirtualBox VM (Ubuntu
22.04, three snapshots and a linked clone, disks in VirtualBox's global
registry; 2026-12-17).

A copy of a `.vdi` keeps the original's UUID. If VirtualBox has that UUID
registered with snapshots or clones on top, vslop sees an image with
children and opens the copy read-only (writes in memory). Give the copy a
UUID of its own first and it runs writable and independent:

    VBoxManage internalcommands sethduuid copy.vdi

### Disk snapshots

A VM made by the manager (a folder with `vm.cfg`) can keep snapshots of
its disks: the disks as they were at a moment you can go back to. Taken
with the VM powered off, a snapshot holds the disks; taken while it runs
(0.3), it holds the running machine too, and restoring it goes back to
that moment with the VM running.

    vslop -snapshot "%USERPROFILE%\vslop VMs\My VM" list [-files]
    vslop -snapshot "My VM" take "Before the update" -note "Windows 11 23H2\nclean install"
    vslop -snapshot "My VM" restore "Before the update" [-keep "After the update"]
    vslop -snapshot "My VM" delete "Before the update"
    vslop -snapshot "My VM" combine [-yes]
    vslop -snapshot "My VM" repair
    vslop -snapshot "My VM" detach-disk data.vdi merge|keep   (a disk taken out of vm.cfg; 0.7)
    vslop snapshot "My VM" take "Before the update"      (by name, from the library; also while it runs)

The first argument is the VM's folder (or its `vm.cfg`). In the manager:
the **Snapshots** button opens the same as a window, with the tree of
snapshots, the current state under the one it builds on, a snapshot's
description, and Take, Restore, Delete and Combine.

**While the VM runs** (0.3): `vslop snapshot NAME take|restore ...` (the
library command, by the VM's name) and the manager's Take and Restore ask
the running VM, through its control pipe, to do it itself: it pauses,
takes or restores its disks together with its running state, and runs on
(after a restore, from the restored moment). Restore of a snapshot taken
powered off, Delete and repair still need the VM powered off; the
manager shows those buttons off, with the reason. `vslop -snapshot DIR`
(the folder form) does not reach a running VM: it is refused as before.
The control port's own commands for this are `snapshot take NAME [NOTE]`
and `snapshot restore NAME [KEEP]` (spaces and `%` as `%20`, `%25`).

**Save state** (as VirtualBox's "Save the machine state"): `vslop stop
NAME --save`, the control port's `savestate`. The running state and the
disks are kept as a live snapshot named `Saved state`, then vslop
switches off; `vslop list` shows the VM as `saved`. The next start
(`vslop start`, the manager, `vslop -config vm.cfg`) resumes it: the
snapshot is deleted (its disks are the VM's again, as saved) and the
machine continues from the saved moment; the saved state is used once.
Refused, with the reason, where a live snapshot is refused (a VM not
started from its folder, no disk it writes, nested virtualization on, a
crashed machine, gdb attached, a "Saved state" snapshot already there).
If the disks changed after the save (a snapshot restored, a later
snapshot taken) the start is a cold start with a note, and the snapshot
stays. Settings cannot be changed while the VM is saved (`vslop set`
refuses; the resume needs the settings it was saved with): start it and
shut it down, or discard the saved state with `vslop snapshot NAME
delete "Saved state"`. If the state cannot be loaded at the start (the
settings were changed by hand, say), the machine stops as crashed with
the reason; Reset starts it fresh, from the disks as saved.

- **Take** freezes every writable disk of the VM - the boot disk and every
  `disk =` line that is not a CD, not `ro` - and puts a new, empty
  differencing image on top of each in the VM's `Snapshots` folder
  (`Snapshots\{UUID}.vdi`, VirtualBox's own format and naming). The VM
  then runs on those; the frozen images get the read-only attribute and
  are never written again. A snapshot costs nothing at first; it grows
  with what the guest writes after it.
- **Restore** puts new empty images on top of the snapshot's and drops the
  current ones: what was written since is gone. `-keep NAME` (the
  manager's "Yes, keep them") takes the current state as a snapshot
  first, so you can come back to it.
- **Delete** removes a snapshot without changing any disk the guest sees:
  what only that snapshot held is merged into the state after it (data is
  copied, so it takes a while on a large disk; vslop checks the drive has
  room for it and keeps `-disk-reserve`, 2 GB by default, free). A
  snapshot with two branches after it (after a restore and new snapshots)
  cannot be deleted, as in VirtualBox: delete one branch first. Deleting
  the last snapshot merges everything back into the original disk files.
- **Removing a disk that has snapshots (0.7).** The snapshots hold every
  writable disk, so a disk taken out of vm.cfg makes the next Take refuse
  until the snapshots let go of it: `vslop -snapshot VM detach-disk DISK
  merge|keep`, DISK its number in `list -files` or its path as vm.cfg
  names it. The manager asks when you remove such a disk in Settings >
  Storage (Yes: merge, No: keep, Cancel: keep the disk) and runs it before
  it saves vm.cfg.
  - `merge` deletes that disk's snapshots: its layers are merged, one
    image at a time, into the disk's own file, which then holds the disk
    as it was last and is no longer part of the snapshots. The other
    disks keep their snapshots. When it is the last disk the snapshots
    hold, every snapshot goes. Refused while a linked clone builds on the
    disk's images. Merging in place writes only the blocks the snapshots
    changed, so it needs room only for what the file grows by; Combine
    instead writes a whole new copy of each disk.
  - `keep` sets the disk's snapshots aside: they stay in snapshots.cfg
    and in `Snapshots`, untouched, and take, restore and delete go on
    with the other disks (a snapshot taken while the VM ran still needs
    the same disks to load running; powered off it restores the others).
    The disk's file stays as it was at its first snapshot and frozen (it
    opens read-only); `detach-disk PATH merge` merges its snapshots into
    it later, and so does Combine. `list -files` shows the disks set
    aside.
  A VHD or VHDX disk is refused by both (nothing changes): keep it in
  vm.cfg, delete the snapshots (each delete merges), then take it out.
  A vslop older than 0.7 refuses a snapshots.cfg with a disk set aside
  (docs/VM_FORMAT.md).
- **Combine** (0.7) deletes every snapshot at once and leaves each disk
  one image holding its current state, at the path vm.cfg names: a raw
  base stays a raw file, a VDI base becomes a growing (dynamic) VDI with
  the same UUID. What the VM sees does not change. Use it to drop the
  history, or before copying the disk somewhere else as a single file.
  Without `-yes` vslop lists what it would delete - every snapshot,
  their saved running states - and changes nothing; the manager's
  **Combine...** asks with the same list. It is refused for a VM with a
  VHD or VHDX disk (delete its snapshots one by one; each delete merges),
  while the VM runs, for a linked clone (vslop clone makes a full copy instead), and
  for a VM a linked clone builds on. It writes a new copy of each disk
  next to it first (`BASE.vslop-combine`, the disk's data without its
  blocks of zeros; vslop checks the room and `-disk-reserve` first), then
  renames it over the old file; the old snapshot images go only after
  that. Cut off before the renames, nothing has changed (the next
  operation or `repair` deletes the new files); cut off during them, the
  VM still starts with its current state and `repair` finishes the
  combine.
  A disk set aside (`detach-disk ... keep`, below) is combined too: its
  file then holds the disk as it was last, it is writable again and no
  longer part of the snapshots. The list (and the manager's question)
  names each such disk. When a disk set aside lies outside the VM's
  folder, combine refuses and changes nothing; merge it first by its
  path (`detach-disk PATH merge`), then combine. A `detach-disk merge`
  that was cut off is finished first, as any interrupted operation.
- **Progress** (0.7). Delete, Combine and `detach-disk merge` print how
  much of the snapshot images they have read, on one line that updates
  itself: `Merging: 1.2 GB of 3.4 GB (35%)`. It counts the blocks that
  hold data, so it ends at 100%. The manager's Snapshots window shows
  the same line under the tree with a bar that fills (the Storage
  page's detach-disk merge still shows a moving bar).
- **Safety.** Every operation opens the VM's current disk images
  exclusively, so it is refused while the VM (or anything else) uses
  them. Each one changes files in an order that survives a crash or a
  power cut at any point: the VM starts from either the old or the new
  state, and the next operation (or `repair`) finishes what was cut off.
  vslop deletes only `{UUID}.vdi` files in `Snapshots` whose header
  carries the UUID snapshots.cfg gives them.
- **vm.cfg does not change.** It keeps naming the original disks; the
  list of snapshots and which image is current are in `snapshots.cfg`
  next to it (docs/VM_FORMAT.md). `vslop -config vm.cfg` runs the current
  state. Opening a frozen disk directly (`-hda disk.img`) runs with the
  writes kept in memory, as for a VirtualBox disk with snapshots, and
  `-compact` refuses it. A frozen disk that lies outside its VM folder (a
  disk imported in place), given to another VM or to `-hda`, is refused
  at start - "DISK belongs to a snapshot of VM X: start that VM, or
  restore or delete its snapshot" - when VM X is in the manager's library
  (`vslop list`'s; `VSLOP_LIBRARY`); elsewhere vslop warns that the disk
  is read-only. `-drive DISK,ro` still opens it read-only, on purpose.
  A missing image or a raw base of the wrong size stops startup.
- **Copying raw disk snapshots (0.5).** Power off the VM and copy the
  whole VM folder, including `Snapshots` and `snapshots.cfg`. Disks
  stored outside that folder still need their original paths. Preserve
  file times for older raw bases without a recorded hash. For newly
  frozen raw bases, a changed timestamp makes vslop read the whole
  base and compare its contents on each open. This can take minutes
  for large disks. A byte-identical copy passes. Changing the contents
  while preserving both size and timestamp can go undetected.
  Older vslop builds cannot read format 2. VDI-only trees stay in format 1.
- **VirtualBox.** On a `.vdi` base the chain is a normal VirtualBox
  snapshot chain (qemu-img can read the base but not the differencing
  images). A raw `.img` base cannot be the parent of a VirtualBox
  differencing image (it has no UUID; vslop gives it one in
  snapshots.cfg), so such a chain is for vslop only. TRIM in the guest
  frees blocks in the newest image only; it never reaches a frozen one.

### Disk space

**A full host drive pauses the guest instead of breaking it.** When the
host refuses a write to the hard disk image (its drive is full, or another
write error), vslop does not hand the guest a disk error - which is what
corrupts a guest's file system. It holds the write (the controller stays
busy, as a slow disk would) and pauses the whole machine:

    vslop: PAUSED: host disk full writing D:\VMs\win.vdi: free space on D:\, then the machine resumes by itself within seconds (or `resume` on the control port)

The window's title and the control port's `stat` say the same. vslop tries
the write again every 5 seconds; once it goes through the machine runs on
by itself and the guest never knows. `resume` on the control port tries at
once. This covers the IDE, AHCI (PIO, DMA and NCQ writes), virtio-blk and NVMe
disks, raw and VirtualBox images. Writes that cannot wait - the built-in BIOS's INT 13h
(DOS, floppies) - still get the error, with a note on the console; the UEFI
variable store (`-bios-vars`) and TPM state (`-tpm`) stay in memory and are
saved again every 5 seconds until it works; a snapshot (`snapshot save`) is
refused before writing anything when the drive lacks room for it. `-werror
report` turns the pausing off.

**It pauses before the drive is full, too**: below `-disk-reserve` (2 GB
by default) free on the hard disk image's drive, the next write pauses the
machine with "host drive ... has N MB free, less than the 2048 MB kept free"
until space is freed; the check costs one free-space query every 2 seconds
or 64 MB written. `resume` goes on anyway (until the drive has the reserve
again, then the floor counts once more).

**TRIM**: the hard disk tells the guest it supports TRIM (ATA DATA SET
MANAGEMENT on IDE and AHCI, DISCARD on virtio-blk, Dataset Management on
NVMe) when its image is writable, so a guest's
`fstrim`, `discard` mount option or Windows' "Optimize Drives" frees space:
in a raw image vslop punches holes (the file becomes sparse, smaller on
the host drive; Linux and NTFS); in a VirtualBox `.vdi` whole blocks (1 MB)
the guest discarded are unmapped and their space released - in a
snapshot's image they then read as zeros, not as the older snapshot's data.
Parts of a block stay as they are (reading them back still gives the old
data, which TRIM allows: vslop reports "deterministic read", not "reads
zeros"). Images opened read-only and the older images of a snapshot chain
are never trimmed.

**`vslop -compact IMAGE`** (VM stopped): for a raw image, every 4 KB run of
zeros becomes a hole; for a `.vdi`, blocks that are all zeros are dropped,
the remaining ones moved down and the file shortened - the same as
`VBoxManage modifymedium --compact`. Prints the size on the drive before and
after. Refused for a `.vdi` with snapshots on top. A `.vdi` that had blocks
trimmed while running keeps their room inside the file (reused for new
blocks, holes on the host drive) and counts them as allocated until it is
compacted; `qemu-img check` reports "allocated blocks mismatch" for such an
image until then (harmless, and gone after `-compact`).

**`vslop -resize IMAGE SIZE`** (VM stopped - a running one: "Making a disk
larger while the VM runs"; vslop-manager: Settings > Storage > Size...): makes a disk larger - as `VBoxManage modifymedium
--resize` and `qemu-img resize` do. SIZE is the new size in MB, or with
`M`, `G` or `T` (`40G`), at most 16 TB. Never smaller: a smaller size is
refused (the guest's partitions would be cut; shrink the partition in the
guest and copy the disk instead). The guest sees the new space as
unpartitioned room at the end: make the partition larger in the guest
(Windows: Disk Management > Extend Volume; Linux: `growpart` and
`resize2fs`).
- A raw image grows as a sparse file (no space taken until written).
- A dynamic `.vdi` (VirtualBox's default) gets more blocks, which read as
  zeros. When its bigger block map does not fit in front of the data, the
  first data blocks move to the end of the file (that much free space is
  needed) and the map takes their place; done in an order that leaves the
  image whole if vslop or the host stops midway (running `-resize` again
  finishes it; `qemu-img check` may then report "allocated blocks
  mismatch" for a moved block counted twice: room in the file that is not
  used, no data lost; `vslop -compact` gives it back). With very few
  unused blocks it grows in two steps.
- A `.vhd`, dynamic or fixed, up to 2040 GB (the format's limit; a disk
  that must be larger: `vslop clone` into a `.vhdx`). A dynamic one
  grows like a `.vdi`: a few blocks may move to the end of the file. A
  fixed one gets its new space at the end of the file.
- A `.vhdx`, dynamic or fixed (all of a fixed one's new blocks are in the
  file at once). The change goes through the file's log.
- Each is done in an order that leaves the disk whole, at its old or new
  size, if vslop or the host stops midway; running `-resize` again
  finishes it. One case needs that second run: after a power failure
  while a fixed `.vhd` grew, the file can be left without its footer
  (vslop then takes it for a raw image a sector larger); `-resize` with
  the same SIZE writes the footer again.
- Refused: a fixed-size `.vdi`; a disk with snapshots or linked clones
  (vslop's, or an image in the `Snapshots` folder - for a `.vhd` or
  `.vhdx` also in its own folder - that builds on it: they would no
  longer match - delete them first); a disk next to a `snapshots.cfg` or
  `linked-clones.cfg` that cannot be read (whether they need it is not
  known); a snapshot's own image; a disk in use; and a `.vdi` with every block allocated and no
  room for its map: copy it to a new VDI first (`vslop clone` of the VM,
  or `VBoxManage clonemedium`) and resize the copy, or use `qemu-img
  resize`.

### Shared folders

    vslop -bios OVMF.fd -m 4096 -usb -net user -hda ubuntu.vdi -share work=C:\Users\me\work
    vslop ... -share iso=D:\images,ro -share work=C:\Users\me\work

Each `-share TAG=DIR` adds a virtio-fs device (PCI 1AF4:105A, one per share,
up to 8) that serves host folder DIR to the guest, like VirtualBox's shared
folders. Guests use their standard drivers:

- **Linux** (kernel 5.4 or newer with `CONFIG_VIRTIO_FS`, which Ubuntu has):

      sudo mount -t virtiofs work /mnt/work
      # /etc/fstab:
      work  /mnt/work  virtiofs  defaults,nofail  0  0

- **Windows** (10/11): install the virtio-fs driver from the virtio-win
  drivers (https://github.com/virtio-win/virtio-win-pkg-scripts, the
  `virtio-win.iso`; in Device Manager the device shows as "Mass storage
  controller", update its driver from the ISO's `viofs\w11\amd64` folder) and
  WinFsp (https://winfsp.dev/rel/). The virtio-win guest tools installer
  (`virtio-win-guest-tools.exe` on the ISO) installs both the driver and the
  VirtioFsSvc service; with the driver alone, register the service by hand
  (PowerShell as administrator, path to where `virtiofs.exe` is):

      sc.exe create VirtioFsSvc binpath= "C:\Program Files\Virtio-Win\VioFS\virtiofs.exe" start= auto depend= "WinFsp.Launcher/VirtioFsDrv" DisplayName= "Virtio FS Service"
      sc.exe start VirtioFsSvc

  The folder appears as drive Z:. See
  https://github.com/virtio-win/kvm-guest-drivers-windows/wiki/Virtiofs:-Shared-file-system
  for several shares and drive letters.

What the guest can and cannot do: it reads, writes, creates, renames and
deletes files and folders in DIR, and changes sizes, times and (Linux hosts)
permission bits; it cannot change owners, create symbolic or hard links, or
reach anything outside DIR. Symbolic links, junctions and other special files
inside DIR show as empty files that cannot be opened. With `,ro` nothing can
be changed. Names must be valid UTF-8; on a Windows host the guest also
cannot use names Windows forbids (`:`, `CON`, trailing dots...).

Owners and permissions on a Windows host (Windows files have no Unix
owner): every file and folder shows as owned by one guest user - the one
that mounted the share (usually root), or the one given with `,uid=N` and
`,gid=N` - with folders 0755, files 0644, and files with Windows'
read-only attribute 0444; no file is executable (run scripts as `sh
script.sh`). So only that user (and root) can change the share; give your
own user write access with e.g. `-share work=C:\Users\me\work,uid=1000,gid=1000`.
`chmod` maps the owner's write bit to the read-only attribute and ignores
the rest; `chown` works only to the owner the share already shows. A
`,ro` share shows no write bits at all. On a Linux host the guest sees
the host's own owners and modes, and `,uid=`/`,gid=` change nothing.

Host resources: without `,reserve=MB` a writable share can fill the host
drive (disk images have their own floor, `-disk-reserve`; shares do not).
`-share work=C:\Users\me\work,reserve=4096` keeps 4 GB free there: past
it the guest's writes, new files and folders fail with "no space left"
until there is room again (vslop looks at the drive about once a second).
Open files are host file handles: all shares together and the network's
connections share one budget (Linux: about three quarters of vslop's
descriptor limit, which vslop raises up to 16384; Windows: 16384), past
which opening another file fails with "too many open files". Status: the
device and its FUSE server are tested without a hypervisor (see SECURITY.md,
"Shared folders"), and on Windows with Linux's own virtiofs driver in an
Ubuntu 22.04 guest (2026-12-17: read, write, mkdir, rename, truncate,
delete, a 64 MB file with matching md5, `cp -r`; links and `..` refused),
and with Windows 11's viofs driver and WinFsp (2026-12-17, docs/STATE.md).

Snapshots (0.4.3): a live snapshot can be taken while the guest uses a
share. It holds the guest's view of the share - the files and folders it
knows and those it has open - but not the files: they stay the host's.
Loading the snapshot opens those files again by name, never truncating
or creating one, so the restored guest reads and writes on where it was;
a file that is gone by then answers the guest's next read or write with
an error, and vslop says how many it could not open. Refused: a snapshot
while the guest holds open a file that was deleted or replaced since (it
cannot be found by name again) - close it, then save. vslop older than
0.4.3 cannot load such a snapshot (one taken with no share in use it
can).

### Guest tools disc

Drivers and an install script for guests, as a second CD drive beside
`-cdrom` (AHCI port 2, or the IDE secondary slave):

    python3 tools/make_guest_tools.py        # writes build/vslop-tools.iso (about 10 MB)
    vslop ... -guest-tools                   # vslop-tools.iso next to vslop(.exe)

In vslop-manager: Settings > Storage, tick "Guest tools disc in the VM"
(vm.cfg `guest-tools = on`). It is always the `vslop-tools.iso` next to
vslop, so after an update of vslop the VM gets the new disc at its next
start; there is no file to choose (since 0.7.0; a file named in an older
vm.cfg is read as `on`). In the VM window: Devices > Guest Tools CD, ticked
while the disc is in; a click puts it in or takes it out, and the next
start does the same. With `-engine hcs` the tick is for the next start: that
engine changes no disc while the VM runs. Only on the command line, for
tests, `-guest-tools FILE` takes another disc.

The Windows ZIPs and Linux tarball carry `vslop-tools.iso` next to the
programs, so `-guest-tools` works offline from an unpacked release; the
standalone `vslop-tools-VERSION.iso` is published for a source build.

In a Windows 10/11 guest, run `install.cmd` from the disc as
administrator: it installs the virtio-fs driver, WinFsp and the
VirtioFsSvc service (shared folders as drive letters) and the virtio-gpu
display driver, the virtio keyboard/tablet driver (vioinput,
`-virtio-input`), the vioserial driver and the guest agent (clipboard and
files, `-agent`), refusing any driver whose signature does not check out
(Microsoft's hardware signature for drivers, the publisher's for WinFsp).
It also installs viostor, the virtio-blk disk driver (`-hd-bus virtio`;
`-NoDisk` skips it), and viomem, for changing the VM's memory while it
runs (`-mem-max`). `windows\serial-console.ps1` optionally turns on Windows' serial console.
Linux guests need nothing (in-kernel drivers); `linux/README.txt` has the
mount commands.

**Ubuntu's boot splash.** `sh install.sh` (as your desktop user, see
`linux/README.txt`) also makes the boot splash show the VirtualSlop logo
instead of the firmware's, with Ubuntu's own logo below it, from the next
boot. It adds a Plymouth theme
"vslop" and rebuilds the initramfs. A splash theme you chose yourself, and
any distribution but Ubuntu, is left as it is; Ubuntu flavours with a theme
of their own (Kubuntu, Xubuntu) need `--logo`. `--no-logo` skips it;
`sh install.sh --remove-logo` brings the previous splash back, and later runs
then leave it. Under the HCS engine the picture Hyper-V's firmware draws
before GRUB stays.

The disc is built from pinned versions in `tools/guest-tools.lock`
(virtio-win 0.1.302, BSD-3-Clause; WinFsp 2.2, GPLv3 with a FLOSS
exception), each download checked against its SHA-256; no third-party
binary is in this repository, and vslop never downloads anything at run
time. Updates are manual and reviewed: `make_guest_tools.py
--check-updates` reports newer versions; the lock file is changed in a
commit of its own and the disc tested in a guest before use. See
docs/guide.html, "Guest tools disc". The install script ran in Windows 11
23H2 on WHP (2026-12-19); after it, restart Windows once for the guest
agent (it opens the agent's port to the desktop user, which takes effect
at the next start).

**Changing the disc while the VM runs** (0.5). The VM window's Devices >
Insert disc... (0.7) opens a file picker for any disc image (an ISO in
any folder: the virtio-win drivers, an installer) and puts it into the
CD drive; Devices > Guest Tools CD puts `vslop-tools.iso` (beside vslop) into the CD
drive of a running VM or takes it out (also Host+D, in the Linux SDL window too), and
Devices > Eject CD takes the disc out; the
control port does the same with `cdrom insert tools`, `cdrom insert
FILE.iso` (a bare name in the VM's folder or `-snapdir`) and `cdrom
eject` (docs/CONTROL_API.md "CD drive"). The guest sees a disc change as
with a real drive (Linux reads the new disc at its next open; Windows
shows it in Explorer).

Every VM has a CD drive for this since 0.7: one started without `-cdrom`
or `-guest-tools` gets an empty drive (`-cd-drive on`, the default). It
sits on the highest free AHCI port (port 5 when only the boot disk is
there) or, without AHCI, on the IDE secondary master (else its slave);
`-drive` disks keep the places they had, and a disk attached while the
VM runs goes elsewhere. An empty drive boots nothing, so the boot order
is as before. A machine snapshot or saved state taken without the drive
(by vslop 0.6 or earlier, or with `-cd-drive off`) still loads: the
drive goes away until the VM is started again. The disc in the drive is
not part of a snapshot: one taken with a disc in it loads with the drive
as it is now, and the guest sees a disc change. `-cd-drive off` (vm.cfg
`cd-drive = off`) leaves the drive out; no drive is added while a VM
runs, and the menu items are greyed without one. `-profile secure` adds
no drive without `-cdrom`.

### Adding a disk to a running VM

A raw, VHD or VHDX disk image can be attached to a running VM and taken off again
(0.6), as a SATA disk plugged into a free AHCI port: the VM window's
Devices > Attach disk... and Devices > Detach disk, the manager's
right-click Attach disk... / Detach disk..., or the control port's `disk
attach FILE` / `disk detach N` (docs/CONTROL_API.md "Disks"). The image
must be in the VM's folder (or `-snapdir` without `-config`): vslop takes
only a bare file name ending in `.img`, `.raw`, `.vhd` or `.vhdx` there, so a control
client cannot make any other host file a disk the guest writes. Make one
with `vslop -create data.img 20480` (MB) in that folder. Linux sees a new
`/dev/sdX` at once; Windows a new disk in Disk Management (initialise
it there the first time). With a VM folder the disk is kept in vm.cfg,
so it is there at the next start; Detach removes it from vm.cfg again
(the image file stays). Stop using a disk in the guest before detaching
it (unmount it, or Safely Remove it in Windows): the guest loses it at
once, as an unplugged disk. The VM needs an AHCI controller (`-ahci`, or
`-bios`, which has one); disk snapshots and Save state wait until the VM
was restarted after a change of its disks.

### Making a disk larger while the VM runs

A disk on NVMe or virtio-blk can be made larger without restarting the
guest: the VM window's Devices > Grow disk, vslop-manager's Settings >
Storage > Size..., or the control port's `disk list` and `disk grow DISK
SIZE` (docs/CONTROL_API.md). Only larger: it cannot be undone.

1. Choose the disk and its new size. In the window a bare number is GB
   (`64`, or `64G`, `65536M`, `1T`); on the control port it is MB, as with
   `-resize`.
2. The guest is told and sees a larger disk. If the answer says that it
   runs no driver that listens, it sees the size after a rescan or its
   next start.
3. The new room is unused at the end of the disk. Extend the partition in
   the guest: Windows: Disk Management > Extend Volume; Linux: `growpart
   /dev/nvme0n1 1`, then `resize2fs /dev/nvme0n1p1` (ext4) or the file
   system's own tool.

A SATA (AHCI) or IDE disk is greyed, or refused with the reason: those
controllers have no way to tell the guest that a disk in use changed its
size, and Linux drops a disk whose size it finds changed. Power the VM off
and change the size then. Not yet with `-engine hcs`. A machine snapshot
(`snapshot save`) taken before does not load afterwards, as the disk had
another size.

Tested with Linux guests on KVM (both controllers, while the guest wrote
to the disks). Not tested yet with a Windows guest.

### Changing the CPUs while the VM runs

Two things can change: how much of this computer's CPU time the VM may use
(every guest), and how many CPUs it has (Linux guests).

In the VM window Machine > CPUs..., in vslop-manager a right-click on the
running VM > CPUs...: a slider for each, with what there is now and what you
chose. What cannot change is greyed and says why. Apply shows whether the
guest has done it.

**The limit.** That slider, vslop-manager's Settings > System "CPU limit (%)"
(on a running VM it applies on OK), or the control port's `cpu limit 25`,
`cpu limit off`. It is a percentage of all of this computer's processors together: on 16 logical processors, 25 gives the
VM 4 processors' worth, whatever its number of CPUs. The answer says it in
processors too, and whether it slows this VM at all. For a **Windows 11**
guest this is the one that can change while it runs.

**The count.** Windows takes no CPU away while it runs, and an added one only
at its next start: change its CPUs with the VM off. For a Linux
guest, on Windows and Linux hosts:

1. With the VM off, set the most it may ever get: vslop-manager's Settings >
   System, "CPUs can be changed while running", which saves this PC's number
   of logical processors, or `max-cpus = 8` in vm.cfg (`vslop set NAME
   max-cpus=8`). The saved number stays when the VM moves to another PC. A VM
   without it has a fixed count, as always. A snapshot taken while the VM ran
   loads only with the setting it was taken with.
2. While it runs: the slider, or `cpu count 6` on the control port.
3. Most guests leave an added CPU switched off. The guest tools'
   `linux/install.sh` sets up a rule that switches it on; without it:
   `echo 1 | sudo tee /sys/devices/system/cpu/cpu[1-9]*/online`.
   A CPU is given back by the guest itself; if it does not, the answer says
   so, nothing is forced, and the next reset or start has the new count.

Both are written to vm.cfg, so the next start keeps them. Not yet with
`-engine hcs`. More: docs/CONTROL_API.md "CPUs", docs/CPU_HOTPLUG.md.

Tested on KVM with small Linux guests (`tests/test_cpu_hotplug_linux.sh`):
1 to 4 CPUs under load, the limit measured, pause, snapshot, reset. On a
Windows host: 1 to 4 CPUs with an Ubuntu guest. The limit has not run on a
Windows host yet.

### Changing the memory while the VM runs

Set a maximum before the start: vslop-manager's Settings > System > "can
grow to", or `-mem-max MB` (vm.cfg `mem-max`), at least 128 MB above `-m`. Then,
while the VM runs, use the slider in the VM window's Machine > Memory... or
vslop-manager's right-click > Memory..., or the control port's `memory set SIZE`
(docs/CONTROL_API.md). The size goes from `-m` to the maximum and back, and
is kept for the next start (vm.cfg `mem-now`). Below `-m`: change Memory in
Settings, for the next start.

The guest needs a virtio-mem driver:
- Linux: `virtio_mem`, in most distributions' kernels (`modprobe
  virtio_mem`). To get memory back well, run this before the module loads:
  `echo online_movable > /sys/devices/system/memory/auto_online_blocks`.
- Windows 10 and 11: `viomem`, on vslop's guest tools disc;
  `install.cmd` installs it.

The guest makes the change, in its own time, and gives back only memory it
can empty, so it may keep more than you asked for; memory it gave back
returns to the host. The slider is grey, with the reason,
without a maximum, without a driver, and with `-engine hcs`. A machine
snapshot taken with added memory needs the same `-m` and `-mem-max` to load.

Tested with a Linux guest on KVM. Not tested yet on Windows hosts or with
Windows guests. How it works: docs/LIVE_MEMORY.md.

### Moving Windows to virtio-blk

`-hd-bus virtio` gives the guest a virtio-blk disk instead of a SATA one.
Windows has no driver for it, so a Windows that was installed on AHCI/IDE
stops at boot with INACCESSIBLE_BOOT_DEVICE if it is simply switched over.
Nothing is lost then: start it with the old controller again.

An existing Windows installation (run on WHP with Windows 11 23H2,
2026-12-19):
1. Start it as before (AHCI) with `-guest-tools`, and run
   `install.cmd` from the tools disc as administrator. Besides
   the other drivers it adds viostor to the driver store and registers
   it as a boot driver.
2. That is not enough on its own: Windows has never seen a virtio-blk
   device, and switching straight over stops at INACCESSIBLE_BOOT_DEVICE
   (0x7B) even with viostor registered. So start it once more on AHCI
   with `-virtio-blk-empty` added: an empty, read-only virtio-blk disk
   appears beside the SATA one and Windows installs viostor on it
   ("Red Hat VirtIO SCSI controller" in Device Manager). Shut Windows
   down (a full shutdown, not a restart).
3. Start it with `-hd-bus virtio` (vslop-manager: Settings, Storage, "Boot
   disk controller": virtio-blk). Windows boots from its disk through viostor.
   OVMF's boot entry for Windows names the SATA disk, so OVMF may stop
   at its shell: type `fs0:\EFI\Microsoft\Boot\bootmgfw.efi` (or add an
   entry once: `bcfg boot add 0 fs0:\EFI\Microsoft\Boot\bootmgfw.efi
   "Windows Boot Manager"`). Moving back to AHCI works the same way and
   needs nothing.

A fresh installation onto virtio-blk: start setup with `-hd-bus virtio
-guest-tools`; at "Where do you want to install Windows?" there is no
disk. Choose Load driver, Browse, the tools disc, then
`windows\drivers\viostor\w11\amd64` (`w10` for Windows 10); the disk
appears and setup goes on as usual. Run `install.cmd` afterwards for the
other drivers.

The fresh installation has not been run in a Windows guest yet; Linux
guests need nothing (the kernel's virtio_blk).

### Clipboard and files with the guest (guest agent)

Every VM has a virtio-serial port (since 2026-12-19; `-agent off` takes it
away) for a small program in the guest, `vslop-agent`, which shares the
clipboard (text, both ways) and moves files. `-guest-tools` carries the
agent:
in Windows run the disc's `install.cmd` as administrator (it
installs the vioserial driver and starts the agent at every logon); in
Linux run `sh install.sh` from the disc as your desktop user, in a
terminal of the desktop: it installs the clipboard tool your session needs
(`wl-clipboard` on Wayland, `xclip` on X11) and udev rules for the
agent's port and for CPUs added while it runs with one `sudo` call, then
starts the agent and tells you whether it is connected.

- Copy on the host, click into the vslop window, paste in the guest; copy
  in the guest, paste on the host. Text copied while the vslop window is
  not focused is sent when you click into it.
**Drag and drop and file transfer are off by default** (since 0.7.0),
per VM: tick Settings > Shared folders > "Drag and drop" in
vslop-manager, or give `-agent-files both` (vm.cfg `agent-files = both`;
`to-guest` or `from-guest` for one direction only). Off, the window
takes no drops and the guest can put no file on the host.

- Drop files on the vslop window (or Devices > Send files to the
  guest...): they land in the guest's `Downloads\vslop` (Windows) or
  `~/Downloads/vslop` (Linux). Files dropped together are one batch: the
  title shows "to the guest: file 2 of 5, NAME 40%", then how many
  arrived, and the guest agent of the 0.7 guest tools opens the folder
  once when they are all in (Linux: with `xdg-open` on a desktop;
  `vslop-agent --no-open` turns that off). At most 64 files at once.
- From the guest: right-click > Send to > VirtualSlop host (Windows); in
  Linux right-click > Scripts > Send to VirtualSlop host (GNOME Files,
  Caja), Send To > VirtualSlop host (Thunar) or Send to VirtualSlop host
  (Nemo, Dolphin), which `install.sh` adds for the file managers it
  finds, or `vslop-agent send FILE...`. In Linux a notification says
  whether the files arrived, and if not why. Files land in the host's
  `-agent-dir` folder (the manager's "Files from the guest go to"; default
  `vslop-transfer` next to where vslop runs, the VM's folder for the
  manager; the window's title-bar menu has "Open received files"). The
  host never takes a path from the guest: only the name, cleaned
  (separators, `:`, `..`, device names such as `CON` and control
  characters cannot get through), never replacing a file; shortcut and
  shell files that Explorer would read just by showing the folder
  (`.lnk`, `.url`, `.scf`, `desktop.ini`, ...) get a `_` at the end of
  their name (`x.url_`); at most 16 GiB a file, 64 GiB and 10000 files a
  run. Folders are not sent; zip them first.
- Linux on an X11 desktop that does not follow the VM window's size by
  itself (Xfce, as in Kali): the agent switches the screen to that size
  with `xrandr`: on Xfce at once, elsewhere after 1.5 seconds. Desktops
  that do it themselves (GNOME) are left alone, and so is a resolution you
  choose in the guest, until the window is resized again.
  `vslop-agent --no-resize` turns it off. It needs the virtio-gpu display.

With the agent of the 0.4 guest tools (protocol 2) the host also learns
the guest's addresses (`vslop show NAME` and the manager's details pane
show them as "Guest IP"), Shut down (manager, `vslop stop NAME`, control
port `shutdown`) asks the agent first and presses the power button only
when that does not work, and the guest's clock is set to the host's
after a snapshot is loaded, after a resume or host sleep (at most every
10 s). Setting the clock needs a right the desktop user lacks by
default: in Windows `install.cmd` grants that user `SeSystemtimePrivilege`
(from the next logon; not in an administrator's everyday token under UAC;
`-NoClock` skips it, `install.cmd -UninstallAgent` takes it back); in
Linux `install.sh` installs a small root clock service (systemd; since
0.5, `--no-clock` skips it) which also moves the clock on by itself after
the guest stood still, with no one logged in (docs/GUEST_AGENT.md "Clock
service (Linux)"). Without it the control port's `agent` says so. An older agent keeps working for
the clipboard and files; vslop says "update the guest tools" for the rest.
In the guest, `vslop-agent --no-power` and `--no-time` turn shutdown and
clock setting off.

Since 0.5 the Windows agent is one binary with three modes: the
`vslop-agent-svc` service (`--service`, installed by `install.cmd` under
its own virtual account with only `SeShutdownPrivilege` and
`SeSystemtimePrivilege`) owns the agent port and answers shutdown and
clock sync itself - so both work with no user logged on - while the
logon agent (`--interactive`) relays clipboard and files through the
service's local pipe; `--standalone` keeps the 0.4 behavior of opening
the port directly. See docs/GUEST_AGENT.md "Service mode" for the pipe
ACL, the port-ACL transaction and rollback.

Options: `-agent-dir DIR`, `-agent-clip both|to-guest|from-guest|off`,
`-agent-files both|to-guest|from-guest|off` (default off since 0.7.0), `-agent off` (or `-noagent`). The control port
has `agent` (status), `clipboard` / `clipboard set TEXT`, `drop NAME`
(a file in `-agent-dir`; needs `-agent-files both` or `to-guest`), `agent ip` (the guest's interfaces, one line:
`OK ip NAME MAC ADDR/PREFIX ...; ...`), `agent shutdown`, `agent reboot`
and `agent time-sync`. These replies are a stable format from 0.4 on. Design and protocol: docs/GUEST_AGENT.md;
what a hostile guest can and cannot do: SECURITY.md "Guest agent".

### Seamless mode (Windows hosts)

View > Seamless mode (Host+S) shows the guest's windows on the host's
desktop without the rest of the guest's screen: the VM window loses its
frame and menu bar, takes the guest screen's size (one guest pixel to one
host pixel) and only the parts where the guest has windows -
including its own taskbar - show. Clicks beside them reach the host's
desktop and programs; click a guest window to type into it. Host+S again
brings the normal window back.

The picture stays where it was when you switch seamless mode on, so put
the window in its place first; if the guest's screen would reach past the
monitor's edge, it moves just far enough to fit (a guest screen larger
than the monitor hangs over the edge). To move it later, hold the host key
and drag any of the guest's windows with the left mouse button: all of
them move together, to another monitor too, and the guest sees nothing of
it. Esc during the drag puts them back (with a Ctrl key as the host key,
let that go first: Ctrl+Esc is Windows' Start menu); with the Windows key
as the host key, click a guest window first. A part of a guest window
always stays on a screen. The normal window then comes back where you
moved the picture to, and seamless mode starts there again. To move one
guest window alone, drag its title bar as usual; it stays within the
guest's screen.

It needs the 0.7 guest tools' agent running in the guest, a USB or
virtio tablet (`-usb` or `-virtio-input`: the mouse is never captured in
seamless mode) and a graphical screen; the menu item is greyed otherwise
and Host+S says why in the title. Windows guests and Linux guests on X11
work (the Linux agent uses `wmctrl`, `xwininfo` and `xprop`, which the guest
tools' `install.sh` installs); a Wayland desktop cannot tell any program
where the other windows are, so it cannot. Seamless mode ends by itself
when the agent goes away or the guest screen changes size. Windows are
shown as rectangles (rounded corners show a little of the guest's
desktop), at most 64, following a moved window within a fraction of a
second; menus of X11 programs show only over their window. The Linux SDL
window has no seamless mode. Design and limits: docs/SEAMLESS_DESIGN.md.

### Background VMs: headless, and as Windows services

Every VM vslop-manager starts gets `-attach` (and **Run without a
window** gives `display = none`), so these run on Windows whenever the
manager is used. `-service` and the manager's service install were tested
under Wine (the screen/input transport, the manager's dialogs and the
service plan) and on KVM (the power button); no Windows run of a service
is recorded yet (AGENTS.md).

    vslop -config vm.cfg -display none -attach myvm

`-display none` runs a VM with no window (Ctrl-C presses its power button,
a second Ctrl-C switches it off). `-attach NAME` lets a viewer show its
screen and type into it while it runs: vslop-manager's **Open screen**
(the VM's own pipe `\\.\pipe\vslop-attach-NAME` and shared memory
`vslop-screen-NAME`; only the VM's owner and administrators may open them,
`-attach-owner SID` names the owner when that is not the user vslop runs
as). Closing the viewer leaves the VM running. In the viewer every key goes
to the guest; Ctrl+Alt+End sends Ctrl+Alt+Del; the window's menu has "Press
the power button".

**Install as service...** in vslop-manager makes a VM start with Windows,
without anyone logged in. It asks for administrator rights (UAC) for that
step only, shows what it will do, and creates the service `vslop-NAME`:
delayed automatic start, running as its own virtual account `NT
SERVICE\vslop-NAME` (not LocalSystem; without SeImpersonatePrivilege), which
gets modify access to the VM's folder and read (or modify, for disks, TPM
state and writable shares) access to each file vm.cfg names elsewhere; write
access inside the Windows or Program Files folders, or to a whole drive, is
refused. You (the user who installed it) may start, stop and query it, and
**Open screen** works as above. Stopping the service - **Shut down**, **Stop**,
`sc stop vslop-NAME`, or Windows shutting down - presses the guest's power
button and gives it two minutes before vslop switches it off. Its output is
in `service.log` in the VM's folder (8 MB at most, the previous one kept as
`service.log.old`); COM1 is not logged unless `-serial tcp:` gives it a
port. **Remove service...** (the VM must be shut down) takes back the
access it gave (listed in `service.grants`) and deletes the service; the VM
stays.

Windows guests turn the power button into "shut down" by default (also at
the lock screen, nobody logged in). A Linux guest needs something listening
for it: systemd-logind on desktops and servers, `acpid` on small systems.

### VNC

    vslop -bios OVMF.fd -hda win11.img -usb -net user -vnc 5901
    vnc: listening on 127.0.0.1:5901 (display :1), no password

`-vnc` serves the VM's screen, keyboard and mouse to a VNC viewer (any:
TigerVNC, RealVNC, TightVNC, UltraVNC, Remmina, virt-viewer...): connect
to `127.0.0.1:5901` (or display `:1` - port 5900 + N). It works with the
window open or with `-display none` and background VMs, and up to 2 viewers
can watch at once.

- **Screen**: whatever the window shows (text mode, the BIOS, OVMF, a
  desktop on the VGA or virtio-gpu), sent as raw pixels or Hextile, only
  the parts that changed. With `-monitors`, `-vnc PORT,monitor=N` serves
  monitor N instead (before `,password=FILE` when both are given; black
  until the guest uses that monitor); the pointer then lands on that
  monitor. When the guest changes resolution, viewers that
  know the DesktopSize extension (all common ones) resize with it.
- **Keyboard**: viewers that send PC scan codes (the QEMU key extension:
  TigerVNC, Remmina, gvncviewer, virt-viewer) type exactly as a local
  keyboard would, through the guest's own layout. Others send characters;
  vslop presses the key that makes the character in the `-kbd` layout
  (`fi` for a Finnish/Swedish guest), with the viewer's Shift/AltGr.
- **Mouse**: absolute (follows the viewer's pointer) when the guest has a
  tablet - `-usb` or `-virtio-input` - otherwise relative PS/2 moves, which
  a guest's pointer acceleration can make drift.
- Not supported: the clipboard (use `-agent`), sound, resizing the guest
  from the viewer, colour-map (256-colour) viewers.

**Security.** A VNC viewer has this VM's keyboard and screen: anything a
person at the console can do. vslop listens on 127.0.0.1 unless told
otherwise, so only programs on this computer can connect. To listen on
another address, give both the address and a password file:

    vslop ... -vnc 192.168.1.10:5901,password=C:\vslop\vnc-password.txt

The password is the file's first line, 1-8 characters (VNC uses 8; a
longer one is refused rather than silently cut). **VNC's password check is
weak** (a DES challenge from the 1990s): it keeps out a casual connection,
but someone who can see the traffic can try passwords offline, and the
screen and keystrokes are sent unencrypted. Across machines, prefer an SSH
tunnel to the loopback port:

    ssh -L 5901:127.0.0.1:5901 user@vm-host       # then connect the viewer to 127.0.0.1:5901

`-profile secure` allows `-vnc` on 127.0.0.1 only. In a VM file: `vnc =
5901` (vslop-manager: Settings, "Remote display").

### Remote control

    vslop -bios OVMF.fd -cdrom win11.iso -usb -net user -control 5555
    control: listening on 127.0.0.1:5555, token 3f0c...e91a

`-control` lets another program drive this machine: a script on the host,
or an agent in a second vslop guest that tests the first. The client sends
the token, then one command per line; `tools/vslop_ctl.py` (Python 3,
standard library only) does that:

    python3 tools/vslop_ctl.py 127.0.0.1:5555 TOKEN screen shot.png
    python3 tools/vslop_ctl.py 127.0.0.1:5555 TOKEN keys 'dir\r'
    python3 tools/vslop_ctl.py 127.0.0.1:5555 TOKEN key shift down
    python3 tools/vslop_ctl.py 127.0.0.1:5555 TOKEN key f10
    python3 tools/vslop_ctl.py 127.0.0.1:5555 TOKEN key shift up
    python3 tools/vslop_ctl.py 127.0.0.1:5555 TOKEN mouse 640 400 1

On the same machine a pipe needs no token and no port: `-control
pipe:myvm` (Windows `\\.\pipe\vslop-myvm`, only you, SYSTEM and the
administrators can open it; Linux `$XDG_RUNTIME_DIR/vslop-myvm`, mode
0600, peers of other users refused), then

    python3 tools/vslop_ctl.py pipe:myvm none screen shot.png

(`none`: no token; vslop greets the client first. `pipe:NAME,token=T`
asks for one as on TCP; `unix:PATH` reaches a socket by path.) A TCP port
and a pipe may both be given; one session runs at a time (on one
listener the next client waits; a login on the other gets `ERR busy`). A token you give with `token=` is never
printed (only one vslop made up).

From inside another vslop guest with `-net user,host`, use `10.0.2.2:5555`:
that address reaches the host's 127.0.0.1 (plain `-net user` cannot reach
the host at all). The protocol is a stable API since 0.4: every command,
its replies and what may change are in docs/CONTROL_API.md; `version`
answers `OK vslop VERSION api 1`, for example `OK vslop 0.6.0 api 1`. Commands (`help` lists them): `screen`
(PNG or PPM), `text` (the text screen), `keys`, `key NAME down|up|press`,
`mouse X Y [BUTTONS [WHEEL]]` (pixels; the virtio tablet with `-virtio-input` or the USB tablet with `-usb`), `reset`,
`poweroff` (vslop exits, as when the guest switches itself off),
`savestate` (save the running state and the disks as the snapshot "Saved
state", then switch off: the next start resumes it; see "Save state"),
`shutdown [SECONDS]` (asks the guest agent to shut the guest down, and
presses the ACPI power button when there is no agent with that ability, it
refuses or does not answer in 3 s, or 30 s after it agreed if the guest
still runs; `shutdown button [SECONDS]` presses the button alone; with
SECONDS, vslop switches the machine off then if the guest
has not - the button on WHP, 2026-12-18: Windows 11 at its lock screen shut down
cleanly in 6-7 s, event 1074 from winlogon; Ubuntu 24.04's live session
went straight to its shutdown and then waited at "remove the installation
medium", so the timeout switched it off), `pause`, `resume`, `snapshot save NAME` and `snapshot load NAME` (see
"Snapshots" below), `screenshot [NAME]` and `record start|stop|status`
(files in the capture folder: "Screenshots and recording" above), `usb`, `usb list`,
`usb attach ID`, `usb detach ID` ("USB devices from the host" above), `regs` (CPU 0), `read GPA LEN` (hex dump
of guest memory), `stat`, `debug FLAGS` (switch `VSLOP_DEBUG` traces on and
off while running), `gdb` (see below), `quit`. Replies are `OK ...`,
`ERR ...`, or `DATA n` followed by n bytes, so `nc` works too. Pass `env`
instead of the token to read it from `$VSLOP_TOKEN`. Used on Windows
(2026-12-17) against Windows 11 and Ubuntu guests from another vslop guest:
`keys` (also with `-kbd fi`), `key`, `mouse`, `screen` (framebuffer and text
mode), `stat`, `regs`, `pause` (no exits while paused), `resume`,
`snapshot save`, `debug`, `poweroff` and `gdb`.

**Snapshots.** `snapshot save NAME` writes the whole machine - RAM, every
CPU (registers, MSRs, x87/SSE/AVX, local APIC, pending interrupts) and
every device - to NAME, a bare file name in `-snapdir DIR` or the working
folder; it never replaces a file. `snapshot load NAME` puts the machine
back to that moment. Both need the machine `pause`d; after a load it stays
paused until `resume`. A load is checked whole first and refused, with
nothing changed, if vslop was started differently (`-m`, `-smp`, devices,
disk sizes) or the file comes from the other platform (KVM and WHP
files do not mix). With a TPM, a snapshot holds the TPM's state too (its
keys, NV memory and counters, since 0.6.5): a load puts it back with the
rest of the machine and writes it to the `-tpm` file before it says OK,
so loading a snapshot also rolls back the TPM, its dictionary-attack
lockout and counters included. Such a snapshot file holds the TPM's
secrets like the `-tpm` file: it is made readable by its owner only, and
with `-tpm-protect user` that part of it is encrypted ("Encrypting the
TPM's state"). An older vslop's snapshot holds only a hash of the TPM's
state and loads only while the `-tpm` file is unchanged since; vslop
0.6 and older refuse a snapshot with the TPM's state as incomplete.
What a snapshot does not hold:
**disk contents** - load a snapshot only while the disks are as they were
when it was saved (for example: save, then load at once, or a guest that
has not written to its disk since); and open network connections, which
the guest sees closed. A save is refused while a disk command is in flight
(pause again a moment later) and while the guest's driver uses a `-share`
folder. A guest-agent message half way through when the machine paused
is let finish first: the guest runs a moment (at most a second) before
the save; a file transfer with the agent is refused. Any amount of RAM (0.3): the file is about the size of the RAM;
it is written from and read into the guest's memory directly, so no extra
host memory is needed. A load checks everything else in the file before
it touches the RAM; if reading the RAM then fails part-way, the machine is
stopped as crashed (reset it). Extra disks
and CDs (`-drive`) and extra network cards (`-nic`), virtio-net
included, are saved; a load refuses a machine whose drives or cards
differ. A snapshot saved by vslop 0.2 is refused on a machine with a
virtio-net card, `-nic` cards or `-drive` extras (0.2 did not save them):
take a new snapshot.

**Live snapshots (0.3): disks and running state together.** A VM started
from its folder (`-config DIR/vm.cfg`, as vslop-manager starts it) with
a disk it writes: `snapshot save NAME` takes the disk snapshot NAME (as
`vslop -snapshot VM take NAME` does, see "Disk snapshots") together with
the machine's running state, and `snapshot load NAME` puts disks and
machine back to that moment - the guest's later disk writes are undone
too. The state is `Snapshots/{UUID}.state` in the VM folder, named in
snapshots.cfg (docs/VM_FORMAT.md); `-snapdir` is not used for such a VM.
`vslop -snapshot VM list` shows these snapshots; restoring one with the
VM powered off restores its disks and starts the VM cold. A snapshot
taken with the VM powered off has no running state: `snapshot load`
refuses it. Deleting snapshots still needs the VM powered off. `snapshot
take`/`restore` do the same without a pause first (see "Disk
snapshots": the manager and `vslop snapshot NAME` use them). If a load
fails after the disks were switched, the machine is stopped as crashed
(reset it: it starts cold from the snapshot's disks).

> [!WARNING]
> The control port gives **full control of the guest**: anything a person at
> the keyboard could do, plus reading its memory. It listens on 127.0.0.1
> only, unless you give another address, but **every vslop guest with `-net
> user,host` on this host reaches the host's 127.0.0.1 through 10.0.2.2** -
> the controlled guest itself included, if it has `,host`. Plain `-net user`
> (since 2026-12-18) cannot. The token is what keeps them out: keep
> it secret, and give it to the agent's guest only. A random token is made at
> each start unless `token=` sets one (8 to 128 characters). The traffic is
> not encrypted. `-serial tcp:` has no token unless you give one
> (`,token=T`): without it, whoever connects is on the serial line. On the
> same machine prefer the pipes (`-control pipe:`, `-serial pipe:`), which
> no guest can reach.

**A crashed machine.** When the hypervisor fails or the guest does
something vslop cannot handle (an unknown exit reason, an instruction the
hypervisor's emulator gives up on, KVM's internal errors), vslop no longer
ends (`-on-crash stop`, the default with `-control`): every CPU stops where
it is and the machine is "crashed". `stat`'s first line says
`crashed: REASON`; `regs`, `read`, `text`, `screen`, `gdb` (reading) and
`snapshot save` (no `pause` needed) work on the stopped machine; `resume`
and `snapshot load` are refused; `reset` (or Machine > Reset in the window) starts it
afresh and `poweroff` ends vslop with a nonzero exit code (Windows 1,
Linux 2, as the old exit). The window's title says `CRASHED: REASON`.
Errors before the guest starts (options, files, creating the VM) still end
vslop. For tests, `debug crashtest` (or `VSLOP_DEBUG=crashtest`) treats
the next VM exit as one vslop cannot handle; `tests/crash_mmio.S` is a
boot sector that makes the hypervisor's emulator fail for real.

`-serial tcp:5556` puts COM1 on a TCP port (`tcp:5556,token=T`: the
client's first line must be T, within 10 s; vslop answers nothing and a
wrong token closes the connection; `vslop_serial.py --token T` sends it),
`-serial pipe:NAME` on a pipe as above. One client at a time, bytes
unchanged. While a client is connected no byte is lost: when it reads more
slowly than the guest writes, the UART tells the guest to wait. With no
client the newest 64 KB of output are kept for the next one. For Windows'
kernel debugger over serial (`bcdedit /debug on`, `bcdedit /dbgsettings
serial debugport:1 baudrate:115200` in the guest), give `-serial pipe:kd`
and start WinDbg with `-k com:pipe,port=\\.\pipe\vslop-kd,resets=0,reconnect`
(not yet tried); for a Linux guest, `console=ttyS0` and `nc
127.0.0.1 5556`. Used on Windows for hours as an Ubuntu guest's login shell
(serial-getty on ttyS0, 2026-12-17).

### Running test instances from a guest (vslop_mgr.py)

`tools/vslop_mgr.py` runs on the Windows host and starts and stops vslop
instances there for a client inside a vslop guest: a development
VM runs in one long-lived ("stable") vslop, and from inside it an agent
uploads new vslop builds, starts test guests with them (Windows 11, Ubuntu),
drives them through their control ports and stops them, without ever
restarting the stable instance. Python 3.8 or later, standard library only.
Runs on Windows (2026-12-17, in daily use: upload, deploy, start, stop,
list, log, files, with `-share`, `-nested` and `-kbd`); also tested on
Linux (`tests/test_mgr.sh`).

On the host (PowerShell; folders are examples):

    python tools\vslop_mgr.py --dir D:\vslop-mgr --port 5599 `
        --images D:\iso --disks D:\vm-test --protect D:\vm\dev.vdi
    vslop_mgr: listening on 127.0.0.1:5599, token 5be1...07c2, folder D:\vslop-mgr
    .\vslop.exe -bios OVMF.fd -m 8192 -smp 4 -usb -net user,host -hda D:\vm\dev.vdi

> [!IMPORTANT]
> The stable instance needs **`-net user,host`** (in a `-config` file:
> `net = user,host`; in vslop-manager: "Guest can reach this computer").
> Since 2026-12-18 plain `-net user` cannot reach the host, so with a new
> vslop build and the old command line the stable guest no longer reaches
> the manager at 10.0.2.2. Older builds refuse `,host`: change the command
> line when the stable instance moves to a new build.

In the stable guest (10.0.2.2 is the host's 127.0.0.1):

    export VSLOP_MGR=10.0.2.2:5599 VSLOP_MGR_TOKEN=5be1...07c2
    python3 tools/vslop_mgrctl.py env env deploy build/vslop.exe w11 -- \
        -bios images:OVMF.fd -m 8192 -smp 2 -usb -net user \
        -hda disks:w11.vdi -tpm w11.tpm
    OK started w11 pid 4242 control 127.0.0.1:50123 token 9d0e...
    python3 tools/vslop_ctl.py 10.0.2.2:50123 9d0e... screen w11.png
    python3 tools/vslop_mgrctl.py env env stop w11

`deploy` uploads the build (stored once under its SHA256) and starts it,
adding `-control auto`; `start NAME BUILD -- ARGS` starts a stored build
(`latest`, or 8+ digits of its SHA256). Also `list` (no tokens: `token *`),
`token NAME` (the instance's control and serial tokens), `log NAME`, `kill
NAME`, `builds`, `rmbuild`, `files` (what is in the image folders),
`rminst NAME`. Every command and its result go to `DIR\audit.log`
(tokens left out).

Waiting for a test guest to boot: watch its serial line instead of
sleeping. Start it with `-serial tcp:auto` (the manager gives the line a
random token when the build knows serial tokens; `mgr:NAME` asks for it
with `token NAME`), then
`vslop_mgrctl.py env env serial NAME STEP...` (or `tools/vslop_serial.py
mgr:NAME STEP...`, or `HOST:PORT` for any `-serial tcp:`) returns as soon as
the text appears, fails at once on a panic or bug check, and keeps a log:

    python3 tools/vslop_mgrctl.py env env serial w11 windows-ready --log boot.log
    python3 tools/vslop_mgrctl.py env env serial lnx linux-login 'send:root\r' linux-shell
    python3 tools/vslop_mgrctl.py env env serial w11 --fresh windows-shutdown

Steps: `expect:REGEX`, `send:TEXT`, `sleep:S`, `eof` (vslop exited), and
presets `windows-kernel`, `windows-ready` (services up; logon screen a few
seconds later), `windows-shutdown` and `windows-restart` (through SAC),
`grub-skip`, `linux-login`, `linux-shell`. Commands in a Windows guest,
with their output as text and no screenshots or sleeps: `sac-login:USER:PASSWORD`
(an elevated cmd.exe in a SAC channel; `env` reads `$VSLOP_SAC_PASSWORD` -
use it: a password on the command line shows in every user's process list),
then `run:COMMAND` for each command; each returns when cmd's prompt is back.
The password never reaches `--log`, stdout or stderr (an echo of it shows
as `****`), and what is printed of the guest's output has its control
characters removed, so a guest cannot drive your terminal through it:

    VSLOP_SAC_PASSWORD=... python3 tools/vslop_mgrctl.py env env serial w11 \
        sac-login:Admin:env 'run:sc query VirtioFsSvc' 'run:powershell -NoProfile -Command "Get-Tpm"'
 A Linux guest needs `console=ttyS0` (or a getty on ttyS0);
a Windows guest needs Emergency Management Services (SAC), once, as
administrator, then a restart:

    bcdedit /emssettings EMSPORT:1 EMSBAUDRATE:115200
    bcdedit /ems {current} on
    bcdedit /bootems {current} on
    bcdedit /set {bootmgr} bootems yes
    Add-WindowsCapability -Online -Name Windows.Desktop.EMS-SAC.Tools~~~~0.0.1.0

Measured on WHP (2026-12-17, Windows 11 23H2): SAC up 3.3 s and services
12 s after start, logon screen by 18 s; `windows-shutdown` powers off
cleanly (vslop exits 0) in about 50 s. The line takes one client at a
time and hands a new one the newest 64 KB first; use one call for a whole
sequence, or `--fresh` to ignore output from before connecting.

What the manager enforces, and why: a guest that can reach the manager can
run vslop builds on the host - that is its purpose - so only the stable
development instance may reach the host at all. Every test instance runs
with `-net user,nohost` (added to `-net user`; `,restrict=internet` and
`,model=` are kept, `,host` and anything else refused; `,nohost` is spelled
out for older uploaded builds, whose default was still host access), so
it cannot reach the manager, its own control port or anyone else's, or any
other service on the host. Further:

- Only vslop's own options; every file argument must resolve (symlinks and
  junctions followed) inside `--images` (read only), `--disks` or the
  instance's own folder `DIR\instances\NAME` (writable: `-hda`, `-fda`,
  `-tpm`, `-create`, `-screenshot`). Paths are absolute, relative to the
  instance folder, or `images:REL` / `disks:REL`.
- `-share TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]`: DIR must be a folder below (not equal to)
  `--disks` or in the instance's folder; with `,ro` also below `--images`.
  Not under `--protect` nor holding it, and not holding a file another
  running instance uses (nor overlapping its writable share). `-nested`,
  `-kbd us|fi` and `-gditext` pass through; `-config` and `-vbox-snapshot`
  are refused (a VirtualBox chain can name parent disks anywhere).
- Nothing under `--protect` (the stable instance's disk), hard links
  included; no file another running instance uses.
- `-control` and `-serial tcp:` on 127.0.0.1 only; `-control` gets a random
  token if none is given, and so does `-serial` (builds from 2026-12-19
  on; older builds would refuse `,token=`, so they get none). `auto`
  picks a free port. `list` shows no tokens; `token NAME` does.
- The manager listens on 127.0.0.1 only (`--listen ADDR:PORT` for another
  address, with a warning) and serves only clients from loopback and the
  address it listens on; `--allow ADDR[,ADDR]` (addresses or networks,
  e.g. `--allow 127.0.0.1,192.168.1.0/24`; repeatable) replaces that
  list. Any other source gets `ERR not allowed` before anything it sent
  is read (one audit line per source a minute). The stable guest comes
  through vslop's NAT and so from 127.0.0.1: the default fits it.
- It wants the token first (compared in constant time over its SHA-256,
  so neither content nor length shows; `--token`, `--token-file`, or a
  random one printed at start); the token line must arrive within 10 s,
  each later line within 600 s; a connection may send at most
  `--max-input-kb` (1024) of commands in all. Clients at once:
  `--max-clients` (4).
- Uploads: one at most `--max-upload-mb` (64), 64-bit PE files only,
  checked against their SHA256, never overwriting a stored build; at most
  2 at once, each at 1 MB/s or better (plus 60 s) or the connection is
  closed; refused when the builds would number more than `--max-builds`
  (32) or take more than `--max-builds-mb` (1024 MB) in all, or leave
  less than `--min-free-mb` (1024 MB) free on the manager's drive
  (uploads in progress counted). `rmbuild` makes room. Running instances:
  `--max-instances` (4). Processes start from an argument list, never
  through a shell. Refused connections, timeouts and limits go to
  `audit.log` without the token. The protocol is unchanged: older
  `vslop_mgrctl.py` copies work with it.
- `stop` asks the instance's control port to `poweroff`, then terminates
  it, then kills it. Instances keep running when the manager ends; a new
  manager does not know them.
- The traffic is not encrypted; the token travels in clear between the
  stable guest and the host, which is the same machine.

### Debugging the guest with gdb

The control port has a GDB stub. Stock gdb cannot send the token, so
`vslop_ctl.py` logs in for it and relays, best over gdb's stdin/stdout
(no port that anyone else could use):

    vslop -kernel bzImage -initrd initrd.gz -smp 2 -control pipe:dbg
    gdb vmlinux -ex 'target remote | python3 tools/vslop_ctl.py pipe:dbg none gdb-stdio'

(or `-control 5555,token=SECRET123` and `127.0.0.1:5555 SECRET123`).
`gdb-proxy 1234` instead listens on 127.0.0.1:1234 for `target remote
:1234`; that port has no token, so it refuses any address but loopback and
warns on a Windows host, where every guest with `-net user,host` reaches
it as 10.0.2.2. When gdb connects, every
virtual CPU stops; each is a gdb thread (`info threads`, `thread 2`). Then:
registers (`info registers`, also `$cr0`, `$cr3`, `$cr4`, `$efer`,
`$fs_base`, `$gs_base`), memory (`x`, `set *(int *)ADDR = 1`), `break`
(an INT3 written into guest memory; on Windows a free debug register
first, see below), `hbreak`, `watch` and `awatch` (the
four debug registers; no `rwatch`, x86 has no read-only watchpoint),
`continue`, `stepi` (only the selected CPU moves), Ctrl-C, `detach` or
quitting gdb (breakpoints removed, the guest runs on; it is never killed).

Notes:
- Addresses are linear. In 64-bit and protected mode gdb's `$pc` is RIP; in
  real and virtual-8086 mode it is CS base + IP, the linear address, so
  `break *0x7c00` and `x/i $pc` agree (`monitor realmode off` for the bare
  IP, then `maintenance flush register-cache`). Memory
  addresses go through the selected CPU's page tables (none, 32-bit, PAE,
  4- or 5-level). `monitor phys` makes them guest-physical, `monitor virt`
  turns that off, `monitor v2p ADDR` translates one. A software breakpoint
  sits at the physical page its address mapped to when it was set, so in a
  user process it stops in that process only.
- The register layout is always x86-64's, so `x/i` decodes as 64-bit code;
  gdb 12 refuses `set architecture i8086` before `target remote` with this
  layout ("'g' packet reply is too long").
- x87/SSE registers read as zero. Writable: the general registers, RIP and
  EFLAGS.
- A guest reset (Machine > Reset, `reset`) clears memory and with it the software
  breakpoints; continue once more for gdb to put them back.
- On Windows (WHP), `break` uses one of the four debug registers while one
  is free (shared with `hbreak` and watchpoints, which take precedence) and
  INT3 only after that, because WHP cannot hand an intercepted INT3 back to
  the guest. With at most four breakpoints and watchpoints the guest's own
  INT3s (Linux's text_poke and kprobes, user-space debuggers, Windows'
  debug breaks) never reach vslop. With more, a guest INT3 stops the session
  as `SIGTRAP` at the INT3; delete breakpoints until four are left (INT3
  ones move into registers as they come free) and continue, and the guest
  gets it. `monitor swbp int3` / `monitor swbp dr` choose for new
  breakpoints. On KVM, `break` is always INT3, and the guest's own INT3s
  are handed back to it.
- The guest's own debug registers are replaced while gdb uses hardware
  breakpoints (on Windows: also software ones), and its own debug
  exceptions during a session are handed back where the hypervisor allows,
  else reported to gdb.
- A `stepi` of a CPU sitting on a HLT with interrupts on ends at once, past
  the HLT (it would otherwise wait for an interrupt that an idle guest with
  the other CPUs stopped may never get).
- `VSLOP_DEBUG=gdb` (or the control port's `debug gdb`) traces the debug
  exceptions vslop sees and which CPU a stop is waiting for.
- For the Windows kernel, WinDbg over `-serial pipe:` (above) understands
  Windows and its symbols far better; the stub is for firmware, boot loaders,
  Linux and anything without a debugger of its own.
- On WHP (test bench, 2026-12-17/18): registers, memory, threads,
  breakpoints, hardware breakpoints, watchpoints and single-step work with
  1 and 2 CPUs on Linux and Windows 11, and in real mode (built-in BIOS);
  the guest's own INT3 runs undisturbed while gdb has a breakpoint set.

## Repository layout

| Path     | Contents |
|----------|----------|
| `src/`   | The program: the machine as one module per `.c`/`.h` in `core/`, `bios/` (built-in BIOS), `dev/` (devices), `net/`, `disk/`, `ctl/` (control port, GDB stub); `vslop.c` (Windows) and `vslop_kvm.c` (Linux) with `host/`; the VM manager: `manager_win.c` (window), `manager_core.h` (its logic), `manager.rc`. See docs/CODING.md 1.3a |
| `tests/` | Test scripts, the device model tests and the test boot image |
| `tools/` | Scripts that generate or run test material; `vslop_ctl.py`, the control port's client |
| `bench/` | The benchmark image and its results |
| `docs/`  | Design documents and the project website |
| `build/` | All build output (not in git) |

## Testing

    make test

runs everything that can run on the machine at hand: device model tests,
the BIOS fast-path check (under QEMU), the boot image, real Linux guests
on KVM, the fuzz targets' reproducers and the Windows builds under Wine.
Tests skip themselves when something they need is missing. While
working, `make test-changed` runs only the tests that cover the files you
changed (docs/CODING.md 7.4a).

CI ([CI_RUNNER.md](CI_RUNNER.md)) builds every pull request into
`bootstrap` and runs the tests that cover its files
(`tools/test_changed.py --ci-plan`; the whole suite when it touches the
files everything is built on). The whole suite - all of `make test` on a
Linux runner with KVM, sanitizer builds, the MSVC and MinGW builds, the
Windows test programs natively on Windows - runs nightly when `bootstrap`
moved, before every release and by hand; fuzzing runs nightly.
Hosted runners have no Windows Hypervisor Platform, so the WHP layer
(`src/vslop.c`) is tested on a Windows host by the test bench
([BENCH_REPORTS.md](BENCH_REPORTS.md)).
