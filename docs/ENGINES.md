# Engines: what each one runs

A vslop VM runs on one of two engines:

- **native** (the default): vslop's own machine, on the Windows Hypervisor
  Platform (vslop.exe) or KVM (Linux).
- **hcs** (`-engine hcs`, vm.cfg `engine = hcs`; vslop.exe only): Hyper-V's
  own machine, created through the Host Compute Service. Its reason is the
  GPU partition (`-gpu partition`). docs/HCS_ENGINE.md.

The VM is still a vslop VM either way. The window, its menus and host key,
the control port, the manager and the guest tools are the same. Each one
asks the engine what it can do (`src/core/engine.h`, `engine_caps()`).
Nothing in them is written for one engine only. A command the engine cannot
run is greyed, and highlighting it shows the reason in the title.

## The rule for new features

A feature is not done until its row below is filled for both engines:
supported, or not with the reason. The reason is the same text
`engine_caps()` returns. The code and this table change in the same commit.
docs/REVIEW_PLAN.md §0 item 9 asks this at review.

Where a feature needs the guest, it goes through the one guest tools
package and the one guest channel protocol (the agent protocol,
`src/ctl/agent_proto.h`). The channel has two transports: virtio-serial
on the native engine and a Hyper-V socket on HCS. The one exception is
the fast view's picture stream (below).

## The table

| Feature | Capability | native | hcs | Why not |
| --- | --- | --- | --- | --- |
| Pause / resume | `pause` | yes | yes (the window, the control port's `pause`/`resume`, the manager's Pause) | |
| Reset | `reset` | yes | no | Hyper-V's compute service has no reset: shut down and start again |
| Power button (guest shuts down) | `power-button` | yes | yes | |
| Power off | `poweroff` | yes | yes | |
| Save state | `save-state` | yes | no | with a GPU partition Hyper-V cannot save the VM; without one, not yet |
| Snapshots | `snapshots` | yes | no (powered off: a VHD or VHDX VM's disk snapshots, taken with `vslop -snapshot`, run on HCS as their chain of differencing files; 0.7.0) | live: as save state; VDI snapshots (raw and VDI disks): the HCS engine runs only VHD/VHDX files |
| Screenshot | `screenshot` | yes | yes | |
| Recording | `record` | yes | no | not yet |
| Ctrl+Alt+Del, Windows key, host-key chords | `send-keys` | yes | yes | |
| Type the clipboard's text | `type-text` | yes | yes | |
| Typing layout | `typing-layout` | yes | no | keys go to Hyper-V as scan codes: the guest's own layout applies |
| Lock the guest (host key+L) | `lock` | no | yes (Windows guests) | native: not yet; Linux guests: not yet |
| Firmware variables kept (UEFI store) | `firmware-variables` | yes (`-bios-vars`) | yes (`<disk>.vmgs`) | |
| Disk hot-plug | `disk-hotplug` | yes | no | not yet |
| Making a disk larger while the VM runs | `disk-grow` | NVMe and virtio-blk | no | not yet |
| CPU limit changed while the VM runs | `cpu-limit` | yes, any guest | no | not yet (docs/CPU_HOTPLUG.md "HCS") |
| CPUs added and taken back while the VM runs | `cpu-count` | Linux guests, with `-max-cpus` | no | HCS: no way found |
| Changing the memory while the VM runs | `memory-size` | with a maximum (`-mem-max`) and a virtio-mem driver in the guest | no | not yet (docs/HCS_ENGINE.md) |
| CD drive, guest tools disc (Insert disc..., Guest Tools CD, Eject; an empty drive without `-cdrom`: `-cd-drive`, 0.7.0) | `cdrom` | yes | yes at start (read-only ISOs on SCSI: `-guest-tools`, `-cdrom`); no changing discs while it runs (the Guest Tools CD tick is for the next start), `-cd-drive` left out with a note | HCS: no eject or insert while running yet |
| Host USB devices | `usb` | yes | no | vslop's own USB controller |
| Guest agent channel | `guest-channel` | yes (virtio-serial) | yes (Hyper-V socket) | |
| Files dropped on the window | - (the guest agent's files, no command) | yes | yes (both views) | off unless file transfer is on for the VM (`agent-files`, 0.7.0); not while vslop runs elevated: Devices > Send files instead |
| Files to and from the guest | `files` | yes | yes (the agent over its Hyper-V socket) | off by default on both since 0.7.0 (`agent-files = both`) |
| Boot view / fast view switch | `display-switch` | no | yes (Windows guests) | native: vslop draws the screen itself; Linux guests: no fast view yet |
| Shared folders | `shared-folders` | yes | no | vslop's own device |
| Sound (`-audio`) | `audio` | yes (vslop's HD Audio card) | yes for Windows guests (`-audio`, 0.7.0: a virtual sound card of the guest tools) | HCS: Hyper-V has no sound card; Linux guests: not yet |
| Several monitors (`-monitors 2-4`; 0.7.0) | `monitors` | yes (virtio-gpu; Linux guests use them all, Windows' viogpudo only the first) | no | not yet: the guest has one monitor |
| Microphone (Devices > Microphone, `-mic`, off by default; 0.7.0) | `microphone` | yes (with `-audio`) | yes for Windows guests (with `-audio`) | HCS: needs the guest tools; Linux guests: not yet |
| Seamless mode (the guest's windows on the host's desktop, host key+S; 0.7.0, Windows hosts) | `seamless` | yes (needs the guest agent and a tablet) | no | not yet: the HCS window always shows the guest's whole screen |
| GPU partition | `gpu-partition` | no | yes | needs `-engine hcs` |
| Network card | `network` | yes (vslop's NAT, internal networks, bridged; port forwards) | yes (one adapter on Hyper-V's Default Switch, NAT, or without it vslop's own ICS network "VirtualSlop"; the card's MAC kept) | HCS: a restricted card (`restrict=`, `nohost`), an internal network, a bridge, DNS control or `-profile secure` gets no adapter (fail closed); port forwards, capture and rates are ignored |
| Network cable in or out while the VM runs (Devices > Network cable, `nic N link on\|off`; 0.7.0) | `network-cable` | yes | no; a card with `link=off` gets no adapter (fail closed) | not yet: the network card is Hyper-V's |
| VHD disk, one file for both engines (`.vhd`, fixed or dynamic) | - (a disk format, no command) | yes (read and written in place: disk_vhd.h; snapshots and linked clones as differencing VHDs, 0.7.0; `-resize`) | yes (Hyper-V opens it as it is, with its parents) | the two engines never open one VHD at once (the file lock) |
| VHDX disk, one file for both engines (`.vhdx`, fixed or dynamic) | - (a disk format, no command) | yes, with 512-byte logical sectors (read and written in place, its log replayed: docs/DISK_FORMATS.md; snapshots and linked clones as differencing VHDXs, 0.7.0; `-resize`) | yes (Hyper-V opens it as it is, with its parents) | native: 4096-byte logical sectors refused (the controllers show 512-byte ones) |
| Export as appliance (`vslop export`, VM powered off; 0.7.0) | - (a library command, no engine runs) | yes (raw, VDI, VHD, VHDX: the current state) | yes (the VHD the engine runs on; exported as UEFI, Secure Boot unless off) | |
| TPM 2.0 | `tpm` | yes (`-tpm FILE`) | yes (Hyper-V's vTPM: on for Windows guests, `-tpm on` for Linux; its state is in the guest state file; Windows 11 24H2+ with full Hyper-V) | a Windows guest may turn on BitLocker: keep the `.vmgs` with the disk |

Options are a separate list: each one is used, left out with a note, or
refused under HCS. That list is in `hcs_args_check()` (`src/core/hcs_doc.c`)
and docs/HCS_ENGINE.md "What this mode refuses".

## The fast view's own connection

On HCS the guest's screen comes from the Hyper-V basic session (RDP) from
boot. Once the guest tools' capture service has a picture, the window
switches to the fast view. The fast view's pixels, pointer shapes and the
host's input go on their own Hyper-V socket, port 50125
(`src/core/fastview_proto.h`), not on the agent channel, for two reasons:

- It carries 100+ MB/s of frames. The agent's messages are bounded at
  1 MB, and clipboard, files and power requests must not wait behind
  frames.
- Its lifetime is the per-session capture process's, not the agent's.

The native engine has no use for it, because vslop draws the guest's
screen itself.

## Tests

- `tests/test_engine.sh`: every capability is named and filled for both
  engines, and the window's commands map onto the table.
- `tests/test_vmwin.sh` (Wine): the VM window greys and explains by the
  table for each engine.
