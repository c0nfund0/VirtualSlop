# Bridged networking

`-net bridge,ifname=NAME` (or `-nic bridge,ifname=NAME`, or `net =
bridge,ifname=NAME` in vm.cfg) puts the guest on this computer's LAN as a
machine of its own:
- it has its own MAC address: `52:54:00` and three bytes made from the
  VM's UUID, the same at every start and different for each VM and card
  (`mac=` sets one);
- it gets its address from the LAN's DHCP server (the router), as a
  laptop plugged into the same network would;
- other machines on the LAN can reach it.

vslop has no NAT, DHCP or DNS of its own on a bridged card. Frames go to
the adapter as the guest sent them, and every frame the adapter receives
reaches the guest. The card takes `model=`, `mac=`, `capture=`,
`capture-max=` and the bandwidth limits `rate=`, `rate-in=` and
`rate-out=`. The NAT's options (`host`, `restrict=`, `dns...`,
`redirect=`, `ipv6=`) are refused.

The module is `src/net/net_bridge.c`. The host's part is `host_bridge` in
`src/host/host_posix.c` and `src/host/host_win.c`. The tests are
`tests/test_net_bridge.sh` and `tests/test_net_bridge_linux.sh`.

## Security

**A bridged guest is reachable from the LAN.** Anyone on the network can
connect to the services it runs, exactly as they can to any other machine
there. The guest's own firewall is what protects it, not vslop. For a
guest you do not trust, or one that must not be seen, use the NAT (the
default) or an internal network.

The parts that are attacked:
- **The LAN.** Every frame from the LAN reaches the guest's network card
  model (virtio-net or e1000e). This is the same untrusted input the
  cards already take from the NAT and from internal networks.
  - Frames must be 14 to 9022 bytes (a jumbo frame plus a VLAN tag);
    others are dropped and counted.
  - At most 256 frames are read per card per poll, and only while the
    card has room. Otherwise frames wait in the host's queue, which
    drops them when it is full.
- **The guest.** The guest can send any frame on the LAN, with any source
  address, as a machine plugged into it could. Frames are bounded the
  same way. A full host queue drops the frame and counts it; vslop never
  waits for room.
- **The adapter.** A read or write error ends the card's link and logs
  one line. It never ends vslop.
- **A vm.cfg naming a bridge.** A VM file can ask for a bridged card,
  just as it can ask for `user,host`. It can only use a TAP adapter that
  the owner made and handed to their user account. A downloaded VM
  cannot create one, and without one it does not start ("no such network
  interface").
- **The sandbox (Linux).** vslop opens the adapter at start-up, before
  the sandbox applies, as it does for internal networks. After that it
  only reads and writes the descriptor it already holds. It makes no
  `ioctl` and opens no path. The seccomp allow-list and the Landlock
  rules therefore gain nothing for this feature; `/dev/net/tun` stays
  out of them. `tests/test_net_bridge_linux.sh` runs its guests under
  the sandbox.

## Linux: a TAP device on a bridge

Set it up once, as root. vslop itself never needs root or a capability:
the kernel lets a TAP device's owner attach to it.

```sh
# a bridge holding the LAN adapter (skip if you have one, e.g. from libvirt or NetworkManager)
sudo ip link add br0 type bridge
sudo ip link set eth0 master br0      # your LAN adapter; move its IP configuration to br0
sudo ip link set br0 up
# the VM's tap, owned by you
sudo ip tuntap add dev vslop0 mode tap user $USER
sudo ip link set vslop0 master br0 up
vslop -net bridge,ifname=vslop0 ...
```

- **One tap per card.** Each running card needs its own tap: a second
  vslop on the same tap is refused ("in use by another program").
- **Make the setup survive a reboot.** A tap made with `ip tuntap` is
  gone after a reboot. To keep it, use systemd-networkd (a `.netdev`
  with `Kind=tap` and `User=`) or NetworkManager (`nmcli connection add
  type tun mode tap owner $(id -u) ...` with a bridge port).
- **Give the tap an owner.** Always pass `user $USER`. Linux lets *any*
  user attach to a tap that has neither an owner nor a group set.
- **Wi-Fi:** most Wi-Fi adapters cannot join a bridge. An access point
  accepts only frames from the MAC addresses associated with it. Use a
  wired adapter, or the NAT.

vslop attaches with `TUNSETIFF` (`IFF_TAP | IFF_NO_PI`) to a device that
must already exist. A name with no device behind it is refused before
`TUNSETIFF`, which would otherwise create one. The error messages say
what to do:
- "no such network interface; make the TAP device first: ..."
- "not allowed to attach to it: give the tap to this user ..."
- "not a TAP device"
- "in use by another program"

## Windows

### Research: what can carry Ethernet frames for vslop

vslop runs the guest under the Windows Hypervisor Platform (WHP). Its
network cards are emulated in vslop's own process. Bridging needs a way
for an ordinary user-mode process to send and receive whole Ethernet
frames, with the guest's own source MAC, on the LAN. Researched 2026-12-23.

In the list below, **verified** means read in the cited source, and
**assumed** means inferred.

1. **Hyper-V's virtual switch through the Host Compute Network API
   (HCN, computenetwork.dll). Not usable.**
   - The HCN functions are `HcnCreateNetwork`, `HcnCreateEndpoint`,
     `HcnOpenEndpoint`, and the modify, query, enumerate and delete
     calls, plus notification callbacks.
     - `HcnOpenEndpoint` returns only a handle; there is no data path
       on it. (Verified: [1].)
     - No function in the reference sends or receives a packet.
       (Assumed: the overview page was unavailable, so this is from the
       individual reference pages.)
   - An endpoint reaches a VM by being named in a Host Compute Service
     (HCS) compute system's `VirtualMachine.Devices.NetworkAdapters`,
     through its `EndpointId`. (Verified: [2].)
     - That adapter is a synthetic NIC that Hyper-V's own worker process
       (vmwp.exe) serves over VMBus. (Assumed: the standard
       architecture.)
   - WHP offers partitions, memory, virtual processors, the APIC, SynIC
     messages, doorbells, triggers, notification ports and VPCI for a
     *physical* PCI device. It has no virtual NIC and no VMBus channel,
     and device emulation is left to the user-mode stack. (Verified:
     [3].)
   - So an HCN endpoint is usable only by a VM that Hyper-V itself runs,
     not by vslop's process.
2. **Raw sockets. Not usable.**
   - Winsock `SOCK_RAW` exists for `AF_INET` and `AF_INET6` only,
     carries IP packets rather than Ethernet frames, and needs
     Administrator rights. Client Windows also refuses TCP over raw
     sockets and UDP with a spoofed source. (Verified: [18].)
   - Windows has no `AF_PACKET`. (Assumed: nothing documents one.)
   - So "an external Hyper-V switch, a host vNIC and raw sockets"
     cannot carry the guest's frames.
3. **Wintun. Not usable.** It is a layer-3 TUN driver: IP packets, no
   Ethernet frames, so it cannot bridge. (Verified that it is
   L3/TUN: [17]; "no Ethernet frames" follows from that.)
4. **Npcap. Possible, with limits.**
   - `pcap_sendpacket()` and `pcap_inject()` send whole link-layer
     frames, but "the source link-layer address ... might be changed" on
     some platforms. (Verified: [7].)
   - Capture with promiscuous mode receives frames addressed to the
     guest's MAC on wired Ethernet. Most Wi-Fi adapters cannot do that,
     and access points drop frames from MAC addresses that have not
     associated. (Verified: [6], [8].)
   - **Licence.** The free edition is "usually limited to installation
     on five systems" and "may not be redistributed or used in other
     software without special permission". The Nmap project advises
     free software authors to have their users install Npcap
     themselves. (Verified: [9], [10].)
     - vslop could load `wpcap.dll` at run time from
       `System32\Npcap` [11] and never ship it.
     - We assume that is compatible with vslop's GPL, because no Npcap
       code is distributed. This needs the owner's decision before it is
       built.
5. **A TAP adapter: OpenVPN's tap-windows6. Usable. This is the choice.**
   - **Licence.** The driver is GPL-2.0; its user-mode header,
     `tap-windows.h`, is also MIT. (Verified: [12], [13].)
   - **Installing it.** The OpenVPN or TAP-Windows installer installs it
     (`tapinstall`/`devcon install OemVista.inf tap0901`, verified [14]).
     OpenVPN's `tapctl create --hwid root\tap0901` adds an adapter
     (verified [15]).
     - We assume release builds are signed by Microsoft. The README
       only says that local builds are unsigned.
   - **Bridging.** In Network Connections, select the TAP adapter and
     the LAN adapter, then choose "Bridge Connections". (Verified:
     OpenVPN's bridging guide [16].)
   - **User-mode interface.** Open `\\.\Global\{GUID}.tap` for
     overlapped I/O, set `TAP_WIN_IOCTL_SET_MEDIA_STATUS` (`CTL_CODE(
     FILE_DEVICE_UNKNOWN, 6, METHOD_BUFFERED, FILE_ANY_ACCESS)`) to 1,
     then `ReadFile`/`WriteFile` whole Ethernet frames. (Verified: the
     IOCTL codes in `tap-windows.h` [12] and QEMU's `net/tap-win32.c`
     [4].)
     - One frame per call is assumed, as QEMU does it.
     - QEMU with WHPX uses this path for bridged networking. (Verified:
       [5].)
6. **Other options.** These all need a kernel driver of their own:
   - an NDIS protocol or filter driver (the WDK's ndisprot sample;
     VirtualBox's bridged mode uses its own filter driver [6]);
   - a Hyper-V extensible switch extension (an NDIS filter driver that
     needs HLK certification [19]).

No user-mode-only option exists. Every route needs a kernel driver (TAP,
Npcap, a filter driver) or the VM running inside Hyper-V's own stack.
Requiring no third-party driver, as the roadmap hoped for HCN, is
therefore not possible.

### Decision and use

vslop.exe uses a **TAP-Windows adapter**. It is the driver QEMU uses, its
licence fits, it needs no Wi-Fi tricks for a wired LAN, and its interface
is a plain device handle. Npcap remains a possible second backend (wired
Ethernet only, installed by the user) if the owner wants one.

The owner's setup, done once with Administrator rights:
1. Install the TAP-Windows driver: the OpenVPN Community installer
   ("TAP Virtual Ethernet Adapter"), or OpenVPN's tap-windows6 release.
2. Add one adapter per bridged card, if the installer made none:
   `tapctl create --hwid root\tap0901` (OpenVPN's tapctl), or
   `tapinstall install OemVista.inf tap0901`.
3. In Network Connections (`ncpa.cpl`), select the new adapter (for
   example "Ethernet 3", "TAP-Windows Adapter V9") and the wired LAN
   adapter, right-click, and choose "Bridge Connections".
4. `vslop.exe -net "bridge,ifname=Ethernet 3" ...`. The name is the
   adapter's name in Network Connections; its GUID `{...}` also works.

vslop.exe finds the adapter by name or GUID through
`GetAdaptersAddresses()`, looked up in iphlpapi.dll at run time. It then
opens the device and sets the media status to connected. It keeps one
overlapped read pending and checks it without waiting at each poll.
Writes go through 32 buffers; a frame that finds none free is dropped.

The error messages:
- "no network adapter of that name"
- "not a TAP-Windows adapter (install OpenVPN's tap-windows6 driver and
  bridge its adapter)"
- "the TAP adapter is in use by another program"

Wi-Fi: Windows' Network Bridge over Wi-Fi rewrites MAC addresses, and
DHCP through it often fails (assumed). Use a wired adapter.

What the owner must check on WHP (none of this has run on Windows):
- the adapter opens by name and by GUID;
- the guest gets a LAN DHCP address, and another LAN machine can ping it;
- `stat` shows "bridge card 0: ..., up";
- a second vslop on the same adapter is refused;
- the VM keeps working under vslop.exe's process sandbox: the handle is
  opened before the sandbox applies;
- unplugging the LAN cable does not end vslop.

### Sources

1. https://learn.microsoft.com/en-us/virtualization/api/hcn/reference/hcnopenendpoint
2. https://learn.microsoft.com/en-us/virtualization/api/hcs/schemareference
3. https://learn.microsoft.com/en-us/virtualization/api/hypervisor-platform/hypervisor-platform
4. https://github.com/qemu/qemu/blob/master/net/tap-win32.c
5. https://lists.gnu.org/archive/html/qemu-discuss/2021-07/msg00091.html
6. https://www.virtualbox.org/manual/topics/networkingdetails.html
7. https://npcap.com/guide/wpcap/pcap_inject.html
8. https://www.winpcap.org/pipermail/winpcap-users/2007-July/001962.html
9. https://github.com/nmap/npcap/blob/master/LICENSE
10. https://npcap.com/oem/redist
11. https://npcap.com/guide/npcap-devguide.html
12. https://github.com/OpenVPN/tap-windows6/blob/master/src/tap-windows.h
13. https://github.com/OpenVPN/tap-windows6/blob/master/COPYRIGHT.MIT
14. https://github.com/OpenVPN/tap-windows6
15. https://github.com/OpenVPN/openvpn/blob/master/src/tapctl/main.c
16. https://openvpn.net/community-docs/ethernet-bridging.html
17. https://www.wintun.net/
18. https://learn.microsoft.com/en-us/windows/win32/winsock/tcp-ip-raw-sockets-2
19. https://learn.microsoft.com/en-us/windows-hardware/drivers/network/overview-of-the-hyper-v-extensible-switch
