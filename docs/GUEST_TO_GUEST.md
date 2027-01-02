<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Sending files from one guest to another: design

Written 2027-01-01 by reading the 0.7.0 code; approved by the owner the same day.
Planned for 0.8.0 (docs/ROADMAP_1.0.md). Done so far: the messages of section 5.1 with
their tests. "file:line" = seen in the code of that day, so lines may have moved.
**[inferred]** = follows from the code or from general knowledge, not tested. Names of
options and files that do not exist yet are proposals.

## 0. Short answer

- The file goes **straight from A's vslop process to B's vslop process**, over
  a TCP connection on 127.0.0.1, with keys found in a folder only this user
  can read. That is how internal networks already connect vslops. No manager
  is needed, no host file is written, and no sandbox system call is opened.
- One new setting per VM, **off by default**: `agent-vms = off | send | receive
  | both`. A file passes only if A may send and B may receive.
- In the guest: **one** new "Send to" entry, which opens a list of the VMs that
  would take the file now. The list is asked for at that moment; VM names are
  not written to the guest's disk by us.
- It is built on one new "send a tree" message family that folder sending also
  uses. Target 0 is the host, other numbers are VMs.

## 1. What exists today (checked)

| Fact | Where |
|---|---|
| The agent session is one state machine under the device lock, same code on virtio-serial and the Hyper-V socket | agent.h:16-21, agent_stream.c |
| Guest bytes are always consumed at once: `from_guest` returns nothing, so the host cannot say "wait" | dev_virtio_serial.c:117-144, agent.c:642-660 |
| One incoming file at a time; 16 GiB a file, 64 GiB and 10000 files a run, 2 GiB left free | agent.h:45-51, agent.c:227-264 |
| A file for the host lands on the host's disk; refused unless `agent-files` allows it | agent.c:239 |
| An unknown message: the host skips it; a protocol 2+ agent answers "unknown request" | agent.c:623, vslop-agent.c on_msg() default |
| The Windows agent service relays only listed frame types, and refuses a desktop agent with another AGP_VERSION | vslop-agent.c:181-194, pipe_on_msg() |
| Windows `send` reports nothing back: `send_over()` is empty | vslop-agent.c:620 |
| Linux `send --wait/--notify` has results, 15 files a group | vslop-agent.c:2806-2823, 2948- |
| Folders are refused everywhere | agent.c:365, vslop-agent.c send_mode(); "nodirs" in the Nemo entry |
| A snapshot is refused while a transfer runs | agent.c:958-968, vslop_snap_dev.c:88 |
| vslops of one user already find each other: a folder private to the user, a file with a port and a 256-bit key, 127.0.0.1, ChaCha20-Poly1305 | net_inet.h:17-30, net_seal.h, host_win.c (hin_dir), host_posix.c (hin_dir) |
| vslop knows its VM's name for the title, from vm.cfg, not from the guest | ui_vmwin.h:379, vslop.c:5972 |
| Linux seccomp after start: `socket` only AF_INET/AF_INET6, `connect` and `accept` allowed, no `bind`, no `listen` | sandbox_posix.c:294-302, 337 |
| Windows sandbox: no child processes, no privileges; files, pipes and sockets are not limited. None of it with HCS | sandbox_win.c:1-43, SEC-017 |
| The control port serves one session at a time, and a session can type, read guest memory and switch off | control.c:2289-2296, docs/CONTROL_API.md |
| A guest with `-net user,host` reaches the host's 127.0.0.1 TCP ports | SEC-011, AUD-10 |

Two VMs can already exchange files through a writable share of the same host
folder, or over an internal network. This feature adds convenience, not a new
possibility. It is also the narrower channel: A cannot read anything in B.

## 2. Who carries the file

| | 1. vslop to vslop, direct | 2. manager as broker | 3. host folder (spool) | 4. B's control port |
|---|---|---|---|---|
| Works without a manager (`vslop start`, by hand) | **yes** | no | **yes** | yes |
| Two managers, or the GTK one | no matter | who is the broker? | no matter | no matter |
| Linux sandbox | TCP: no new call. Needs read access to one small folder | none | read and write on a folder shared by all VMs | AF_UNIX `socket()` is refused |
| Windows, native and HCS | yes | yes | yes | yes |
| Elevated beside normal | yes (sec. 2.2) | yes | needs care: an elevated process opens paths in a folder a normal one writes | yes |
| Guest data on the host's disk | **none** | none or a temporary file | all of it, twice the writing | `-agent-dir`, so needs `agent-files` |
| What an escaped A gains | may send to VMs that receive | may talk to the manager | reads and plants in the spool | **full control of B** |
| B off or paused | refused at once | refused | could wait, delivered later | refused |
| Effort | medium | large: a service inside a GUI | smallest data path | small, wrong |

**Option 4 is ruled out.** Giving A's process access to B's control port gives
an escaped guest B's keyboard, memory and power. It is also one session at a
time, and the manager uses it.

**Option 2 is ruled out as the carrier**: it fails whenever no manager runs,
and it would put a guest-driven parser into a process that has no sandbox.

**Option 1 is my choice. Option 3 is second**: it reuses today's receive and
send code almost unchanged, and it solves "B is slower than A" for free. I
still put it second because:
- a VM whose owner keeps `agent-files = off` ("no file from this guest on my
  host") would still fill a host folder;
- antivirus on the host would scan and maybe remove files in the spool
  **[inferred]**;
- leftovers after a crash need cleaning;
- under Landlock the shared folder must be writable by every sender, so an
  escaped guest could read other VMs' files in transit.

### 2.1 Pipe or socket?

Named pipe / AF_UNIX looks natural (the access list is the check), but on Linux
`socket(AF_UNIX)` is refused after start. Allowing it would let an escaped
guest talk to the user's D-Bus session, which can start programs
**[inferred]**. TCP on loopback needs no change to seccomp, and
`host_listen()`, `host_accept()`, `host_recv_wait()` and
`host_tcp_connect_wait()` exist on both systems (control.h:111-125,
usbip.h:120). The price is that TCP has no access list, so **the connection
must prove a key before anything else is read**: other users' programs and
guests with `,host` can reach the port.

### 2.2 Finding and authenticating

Folder: `vslop/peers` beside the internal networks' folder, made and checked by
the same code (Linux `$XDG_RUNTIME_DIR/...`, 0700; Windows
`%LOCALAPPDATA%\vslop\...`, owner-only list, no reparse point).

- **Only a VM that may receive** has a listener and a file in the folder. The
  file holds port and key, nothing else: no name, no path. With the setting off
  there is no listener, no file and no sandbox rule.
- Listener and file are made before the sandbox applies, as for internal
  networks. A file whose port can be bound is stale and removed at the next
  start (net_inet.h).
- **Only a VM that may send** gets a rule to read the folder (`SBX_READ |
  SBX_DIR`). This is the one sandbox change: internal networks read it only
  before the sandbox applies. At most 32 files of 256 bytes are read per look.
- Login, three messages: B sends a random challenge. A answers with a message
  sealed under B's key: challenge, two fresh session keys, A's run id, A's VM
  name. B answers sealed under a session key. So A proved it can read the
  folder, B proved it owns the key (a squatter on a dead VM's port learns
  nothing), and a recording cannot be replayed. Everything after is sealed
  with the session keys and a counting nonce, using `net_seal.c`.
- Before login: 3 s, 256 bytes, 4 connections at a time, then closed.

This proves "a vslop of this user", not *which* vslop. A program running as the
user could pose as any VM. The threat model already trusts such programs
(SECURITY.md, "Trusted"), and internal networks make the same assumption. The
**guest** cannot choose the name: it comes from vm.cfg.

**Elevated beside normal.** TCP does not look at integrity levels, and an
elevation of the same account has the same `%LOCALAPPDATA%` **[inferred]**.
Unlike drag and drop (refused when elevated, agent_win.h:236-252), no path
crosses: only bytes do, and they go to guest B only. So an elevated vslop cannot
be used to read a host file. What does grow: a normal program can now reach a
parser in an elevated process. That parser must be small and fuzzed.
If a *different* administrator account was typed at the prompt, the two vslops
have different folders and do not see each other: the target is not listed.

**Service VMs** (`-service`) run as their own account and have another folder:
not supported at first, and said so in Settings.

**HCS and native** need no difference: all of this sits above
`AgentTransport`.

### 2.3 Flow control: the one real technical problem

A's guest can send faster than B's guest takes. Today the host has no way to
slow a guest: `from_guest` cannot refuse. Holding the port instead is wrong: the
Windows agent writes from its message loop, so the clipboard, the address list
and shutdown would stop too, and after 30 s it drops the connection
(GUEST_AGENT.md, "Service mode").

So the receiver grants **credits**: the sender may have at most 1 MiB not yet
acknowledged. vslop keeps a 1 MiB buffer per transfer and passes credits on
only as B takes data. A guest that ignores credits has its transfer ended.
Sockets are served by threads of their own; nothing waits while holding the
device lock.

## 3. The list of targets in the guest

### 3.1 What it reveals

The names of VMs, and that they run and receive, to **every program in A**.
Names can say a lot ("Client X", "Malware lab"). Limits:
- only VMs that receive, run now and answer; nothing at all about the others;
- only to a VM that may send; otherwise the request is answered "off";
- asked for when the user opens the list, at most once a second; a target is a
  number that is valid for this session only;
- no state of refused VMs: a wrong or old number is always "not available".

B learns A's name when a file arrives. That is intended.

**Names never in the guest at all** is possible: the guest entry says only
"another VM", and **A's vslop window on the host** shows the list. It is also
the one confirmation a program in the guest cannot fake. It does not work for
VMs without a window, and the user may be connected to the guest remotely. I
keep it as a later setting, `ask` (4.3).

### 3.2 What shows it

Only one pattern works everywhere: **one fixed entry, "VirtualSlop VM...", that
opens a small list.**

| Where | One entry + list | An entry per VM |
|---|---|---|
| Windows Send to | one shortcut, made as `sendto_shortcut()` does today. `send --to-vm` passes the files to the running agent with WM_COPYDATA; the agent asks the host and shows a pop-up menu at the pointer | possible: the agent can write .lnk files. But entries get old, names must become file names, and VM names stay on A's disk. A real submenu needs a shell extension DLL loaded into Explorer: no |
| Nautilus, Caja | a second script: `vslop-agent send --pick --notify --uri` | possible, the scripts folder is the user's; same drawbacks |
| Nemo | a second action; its `Exec` is fixed | not practical: installed by root for all users |
| Dolphin | a second action in the service menu | not practical, same reason |
| Thunar | a second `sendto` file | not practical, same reason |
| Terminal | `vslop-agent targets`, `vslop-agent send --to NAME FILE...` | - |

- On Linux the list is `zenity --list`, else `kdialog --menu`, started without
  a shell, names as arguments. `ubuntu-desktop-minimal` depends on zenity
  (checked in the package list here). Neither there: a notification names the
  terminal command.
- On Windows the agent itself shows menu and result, so results need no way
  back to the `send` process. `send` must pass the right to the foreground
  (`AllowSetForegroundWindow`), or the menu may open behind **[to test]**.
- The Windows entry is made only while the host offers the feature, and removed
  when it does not. On Linux the root-owned entries cannot follow that: they
  stay, and choosing one says "sending to other VMs is off for this VM".
- Names are cleaned to one line, 64 bytes, no control or bidi characters. `&`
  is doubled in Windows menus. Two VMs with one name get " (2)".

## 4. Settings, and what they protect

### 4.1 The switch

`agent-vms = off | send | receive | both` in vm.cfg; `-agent-vms MODE`; default
`off`; off under `-profile secure` unless given. Shape and words follow
`agent-files`, seen from the VM. In the managers, on Shared folders:

    [ ] This VM may send files to other VMs (it sees their names)
    [ ] This VM takes files from other VMs

It does **not** depend on `agent-files`, which is about the host's disk; here
the host stores nothing.

An older vslop refuses a vm.cfg with an option it does not know
(vslop_config.c:247), as for every option added in 0.7. So the line is written
only when it is not off.

### 4.2 Is "off, and needed on both" right?

Off by default: **yes**, clearly. 0.7.0 turned `agent-files` off for the same
reason, and today no VM can do anything to another unless the owner connects
them.

Both sides: yes, but the two are not equal, and the pair of switches gives less
than it seems to:
- **Receive protects B**: nothing lands in B unless its owner said so. It is
  the essential one. With it alone the feature would still be safe for B.
- **Send protects the names, and keeps A contained.** It hardly protects A's
  own data: a program in A with a network can send that anywhere.
- **It is not per pair.** With three or more VMs, every sender reaches every
  receiver. Turning on "send" for an untrusted VM because of one harmless
  target opens all other receivers to it. Two switches are good enough for a
  first version if Settings says this; a list, `agent-vms-from = NAME, NAME`,
  is the real answer and comes next.
- **A switch is not a user's action.** Any program in A can send; "right-click"
  is only how it looks. Consent per file exists only with a question on the
  host.

### 4.3 Confirmation on the host

First version: **none**. The owner's switch on B is the consent, and B shows who
sent what. Asking every time trains people to click Yes, and VMs without a
window cannot ask.

Later: `receive = ask`. B's vslop window asks once per sender and run: "VM 'A'
wants to send 3 files (20 MB) to this VM", with Allow once / Allow until it
stops / Refuse. The question belongs to **B's** window, since B is the one at
risk. No window: refused. The buttons work only after a second, so that a
guest cannot time the question to a click.

### 4.4 A malicious A

| Attack | Answer |
|---|---|
| Flooding | one transfer at a time into B, one waiting; 20 transfers a minute per sender, then refused; credits; work per poll bounded |
| Filling disks | 16 GiB a file, 64 GiB and 10000 entries per run of B, counted in B's vslop. **B's disk image grows on the host**, so this protects the host too. B's agent keeps 2 GiB free in B |
| Blocking B's snapshots with an endless transfer | a snapshot or save state in B **ends** a transfer from another VM instead of being refused. Without this the rule at agent.c:963 would hand A a way to block B |
| Faked sender | the name is A's vm.cfg name; two VMs may have the same name, then a short id is added |
| Names | cleaned by A's vslop, again by B's, again by B's agent. **Also defused** (`agp_name_defuse()`): shortcuts and other files Explorer acts on by itself |
| Programs | never opened or run. Linux: mode 0600. Windows: marked as coming from the internet (`Zone.Identifier`), so SmartScreen warns. It can still fool B's user: this is the risk that stays |
| Stealing the focus in B | the folder does **not** open by itself, unlike for files from the host; a notification only, one per transfer |
| Finding VMs | 3.1. A can still measure when a receiving VM runs |
| A escaped into its vslop | may send: reads the keys, and may send to every receiver under any name. May not send: on Linux it cannot read the folder; on Windows the sandbox does not stop it (SEC-017) |

### 4.5 A malicious B

- Its answers go to A's vslop and then to A: fixed-size messages, a known
  status number, never text. So B cannot write a message on A's screen.
- It can take slowly, or say "done" when nothing was saved. 30 s without
  progress ends the transfer; the result says "B's agent took it", nothing more.
- It gets A's name and the file, which A chose to send.
- It cannot ask A for anything: nothing flows back but credits and statuses.
- B escaped: it holds one connection with A's vslop, so A's side must parse as
  strictly as B's.

### 4.6 What the user gives up (text for Settings and docs)

> Normally a VM cannot reach another VM unless you connect them. With this on,
> any program in a sending VM, also malware, can put files into every receiving
> VM at any time, without asking, and can see those VMs' names. vslop never
> opens the files, but someone in that VM might. Leave it off for VMs you do
> not trust.

## 5. Protocol

### 5.1 One family for trees, with a target

Today's FILE_* stay for old peers, unchanged (the format promise, GUEST_AGENT.md
"Stable since 0.4"). New, used by folder sending and by this feature:

| type | name | body | from |
|---|---|---|---|
| 17 | XFER_BEGIN | u32 id, u32 target, u32 entries, u32 flags, u64 bytes, sender's name (<= 64) | sender |
| 18 | XFER_ENTRY | u32 id, u8 kind (1 file, 2 folder), 3 zero bytes, u64 size, path (<= 1024, `/` between parts) | sender |
| 19 | XFER_DATA | u32 id, data (1..64 KiB): the current file, in order | sender |
| 20 | XFER_END | u32 id, u32 0 done / 1 cancelled | sender |
| 21 | XFER_CREDIT | u32 id, u32 more bytes allowed | receiver |
| 22 | XFER_STATUS | u32 id, u32 status, u32 files taken: the end, or the reason it stops | receiver |
| 23 | TARGETS_REQ | u32 id | guest |
| 24 | TARGETS | u32 id, u16 status, u16 count (<= 32), each: u32 target, u8 state, u8 length, name | host |

Caps (256 is the last one used): **512** = takes and sends XFER_*, **1024** =
VM targets (guest: has the list; host: the owner lets this VM send).

`target`: **0 = the host**, else a number from TARGETS. Towards a receiving
guest it is 0 and the name says who sends ("" = the host). Guest to guest then
differs from a folder to the host in two places only: where vslop passes the
entries (a folder writer or a peer connection), and the list.

Path rule: every part goes through the name cleaning (and defusing), no empty
part, no `.` or `..`, at most 32 deep, no links sent or made. The receiver
builds the tree in a partial folder, by handles, and renames the top folder at
the end; an existing one is never replaced.

Both agents must know cap 512. Old agents *could* take plain FILE_* from another
VM, since they do not check where a file comes from. I advise against using
that: no sender name, no internet mark, and the folder would
pop up in B.

### 5.2 Between two vslops

After login, the same messages, sealed, in frames of at most 64 KiB + header.
Two requests: "who are you, and can you take files" (for the list, 300 ms per
VM, all asked at once) and a transfer. A version number in the login; another
version is "not available" plus a log line. Both ends are vslop on one PC, but
not always the same release, so this format needs the version from day one.

### 5.3 Errors, and what A shows

| Case | Found by | Shown in A |
|---|---|---|
| A may not send | the host's HELLO, TARGETS status | "Sending to other VMs is off for this VM (Settings, Shared folders)" |
| No receiver runs | empty list | "No other VM takes files now. It must run and allow it in its settings" |
| B off, switched off in between, setting off in B | connect or login fails | "B is not available" (one text for all three, on purpose) |
| B paused | `ctl_paused` / HCS pause flag | listed grey, "paused" |
| B has no agent, or it went away | agent_connected() | "the guest tools are not running in B" |
| B's agent is too old | no cap 512 | "update the guest tools in B" |
| A's agent or vslop too old | caps | no entry (Windows); "update ..." in the terminal |
| No room in B, too big, too many | statuses 3, 4, 9 | "no room in B" and so on |
| B busy | status 7 | "B is receiving from another VM; try again" |
| No progress for 30 s, B paused or reset in the middle | timer | "B stopped answering; nothing was kept of NAME" |
| Snapshot in B | new status 10 | "stopped: B is being saved" |
| A is snapshotted | agent_busy() as today | the snapshot is refused, as now |

Success: "Sent to B: 3 files". In B: "3 files from VM A, in Downloads/vslop".
A setting changed in the manager counts from the VM's next start, as
`agent-files` does.

## 6. Steps

**Step 0, folder sending.** The XFER_* family above, with `target` always 0 and
credits from the start, and a visible result in the Windows agent. Nothing else about
VMs. The messages exist; nothing sends or takes them yet.

**Step 1, first useful version.** `agent-vms`, peers folder and login,
TARGETS, files *and* folders (free after step 0), one transfer at a time, the
list in Windows, Nautilus/Caja and the terminal, budgets, results. Both
engines, both hosts.

**Step 2.** Entries for Nemo, Dolphin, Thunar; `agent-vms-from`; `ask`.

**Step 3, only if wanted.** Service VMs; progress in both windows; sending from
the host's side ("Devices > Send files to another VM").

Not planned: delivery to a VM that is off (that is the spool), dragging from one
VM window to another.

### Files

| Part | Files |
|---|---|
| Messages | src/ctl/agent_proto.h, .c |
| Session | src/ctl/agent.c, .h: XFER_* in and out, credits, TARGETS, agent_busy() |
| New | src/ctl/vm_peers.c, .h (folder, login, list, two threads); perhaps a pure vm_peers_proto.c as net_inet_proto.c is |
| Shared with internal networks | the folder code in host_win.c and host_posix.c (`hin_dir`), made general; net_seal.c as it is |
| Options | vslop_config.h, options.c, profile.c, hcs_doc.c (option list), engine.c (a capability), sandbox.c (the folder), tools/vslop_mgr.py |
| Start and stop | vslop.c, vslop_kvm.c, hcs_win.c, agent_hvsock_win.c |
| Managers | manager_core.h, manager_win.c, manager_res.h, manager_gtk_set.c |
| Guest | vslop-agent.c (relay list, picker, results), install.sh, file-manager/*, install.ps1's texts |
| Docs | GUEST_AGENT.md, SECURITY.md (trust table, a section), ENGINES.md, USAGE.md, CHANGELOG |

The Windows agent service (0.7.0) accepts any program in the guest's console session.
That fits this design, which trusts nothing in the guest.

**Removing a partial folder** after a cancelled transfer deletes files on the host by
names a guest chose. AGENTS.md working rule 12 applies: the function itself refuses
`.`, `..`, empty names and separators, follows no links, stays inside the partial
folder, and is tested with the real name checks, where there are only throwaway files.

### Tests

- `test_agent.sh`: bodies cut and too long; paths (`..`, empty parts, 33 deep,
  separators, bidi); credits ignored; entries and bytes that do not add up;
  cancel and session end at every step; old peers see nothing new.
- New `test_vm_peers.sh` (ASan, UBSan): two and three sides in one process, real
  sockets; wrong key, replay, squatted port, stale and hostile files, 33
  files, slow and silent peers, both directions at once; with TSan too.
- "Off" tests: with `agent-vms` off no listener, no file, no sandbox rule, and
  TARGETS says off. With send alone, no listener.
- Fuzz: `fuzz_agent.c` extended; a new target for the bytes before and after
  login. Needed before it is allowed in an elevated process.
- `test_sandbox.sh`: a vslop that may not send cannot read the folder.
- `test_guest_send.sh`: `--pick`, `--to`, stand-ins for zenity and kdialog,
  hostile VM names. `test_guest_install.sh`: new entries placed and removed.
- `test_agent_svc.sh`: the relay list. `test_config`, `test_manager`,
  `test_manager_gtk`, `test_vmlib`: the setting.
- KVM: two small Alpine guests, a tree each way, MD5 compared; pause, kill and
  snapshot of B in the middle.

## 7. What only real Windows can tell

1. Whether the pop-up menu opens in front after "Send to", also with Windows
   11's new right-click menu (Send to is under "Show more options").
2. An elevated and a normal vslop in the same folder: who owns folder and files,
   and whether each can make them private and delete the other's stale file.
   Internal networks use this code but never ran on Windows with HCS's elevated
   process (SECURITY.md says "Not run on Windows yet").
3. Whether Windows Firewall or antivirus minds vslop.exe listening on 127.0.0.1.
4. Whether SmartScreen reacts to the internet mark the agent writes.
5. Speed: every byte crosses two guest channels and is sealed in plain C. Not
   measured. Also whether a big transfer makes B's picture stutter, since
   agent work holds the device lock.
6. The service and desktop agent with transfers of many GB.
7. Whether two HCS guests, or HCS beside native, differ at all (expected: no).

On Linux, in real desktops: zenity started from a Nautilus script under Wayland,
and the focus it gets.

## 8. Decisions (approved by the owner, 2027-01-01)

1. **Off by default, and needed on both VMs?** Yes, as one setting with
   directions (`agent-vms`), not tied to drag and drop.
2. **Is it fine that every sender reaches every receiver at first?** Yes, if
   Settings says so; a list per receiver comes in step 2.
3. **Ask on the host for each transfer?** Not in the first version; `ask` later.
4. **May a sending VM see the other VMs' names?** Yes: only VMs that run and
   receive.
5. **Does folder sending use the new message family?** Yes.
