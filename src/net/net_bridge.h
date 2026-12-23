/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_bridge.h - bridged networking (0.6): the card's cable goes to a TAP
 * adapter of the host, which the owner has bridged with the host's LAN
 * adapter, so the guest is a machine of its own on the LAN, with its own
 * MAC address and the LAN's DHCP address:
 *
 *   -net bridge,ifname=NAME[,model=virtio|e1000e][,mac=M][,capture=FILE][,rate=...]
 *   -nic bridge,ifname=NAME...        vm.cfg: net = bridge,ifname=NAME
 *
 * No NAT, DHCP or DNS of vslop's: the frames go to the adapter as the
 * guest sent them, and every frame the adapter gets reaches the guest.
 * The card's MAC is 52:54:00 and three bytes from the VM's -uuid (the same
 * at every start, another for each VM and card; random without -uuid), as
 * on an internal network; ,mac= sets one.
 *
 * The host's part (docs/BRIDGED_NET.md has the setup):
 *  - Linux: an existing TAP device NAME (/dev/net/tun, IFF_TAP |
 *    IFF_NO_PI), made beforehand by the owner, given to this user and put
 *    on a bridge with the LAN adapter:
 *        sudo ip tuntap add dev vslop0 mode tap user $USER
 *        sudo ip link set vslop0 master br0 up
 *    vslop needs no root and no capability for that: only the tap's owner
 *    may attach to it. vslop never makes a device (a NAME that does not
 *    exist is refused).
 *  - Windows: a TAP-Windows adapter (OpenVPN's tap-windows6 driver, NDIS
 *    6; the owner installs it), bridged with the LAN adapter in Network
 *    Connections ("Bridge Connections"); NAME is the adapter's name there
 *    ("Ethernet 3") or its GUID ({...}). Hyper-V's switch (the HCN API)
 *    cannot carry frames for a process outside Hyper-V's own worker, and
 *    Windows has no driver-free way to send an Ethernet frame: see
 *    docs/BRIDGED_NET.md.
 * The device is opened at start-up, before the sandbox; afterwards vslop
 * only reads and writes the handle it holds (Linux: read() and write() on
 * the descriptor; no ioctl, no path opened), so the sandbox allows nothing
 * new for it.
 *
 * Who attacks it (CODING.md 2.3-2.5; SECURITY.md "Bridged networking"):
 *  - the LAN: every frame anyone on it sends reaches the guest's card,
 *    which takes it as from the NAT or an internal network: 14 to
 *    BRIDGE_FRAME_MAX bytes (else dropped, counted), at most
 *    BRIDGE_RX_BUDGET per card per poll, and only while the card has room
 *    (else they wait in the host's queue, which drops when full). The
 *    guest is reachable from the LAN as any machine on it: its own
 *    firewall is what protects it.
 *  - the guest: every frame it sends goes on the LAN, with any source
 *    address, as a machine plugged into it could send (14 to
 *    BRIDGE_FRAME_MAX bytes; the cards' transmit budgets bound the frames
 *    per doorbell). A full host queue drops the frame (counted), never waits.
 *  - the adapter: an error on read or write ends the card's link (one log
 *    line; the guest sees no more frames), never vslop.
 *
 * Threads: as net_inet.h - everything on a vCPU thread with the device
 * lock held and the card selected (bridge_tx() from the card's transmit,
 * bridge_poll() from net_poll()); bridge_start() at start-up before any
 * vCPU; bridge_active() read by the platform's timer thread without the
 * lock (one int per card); bridge_stat() takes the lock.
 */
#ifndef VSLOP_NET_NET_BRIDGE_H
#define VSLOP_NET_NET_BRIDGE_H
#include "core/base.h"

#define BRIDGE_NAME_MAX   63u              /* NAME: 1..63 bytes (Linux: 15) */
#define BRIDGE_FRAME_MAX  (9018u + 4u)     /* a jumbo frame and a VLAN tag */
#define BRIDGE_RX_BUDGET  256u             /* frames read per card per poll */

/* The platform's part (src/host/host_posix.c, host_win.c), set before
 * bridge_start(); NULL: no bridged networking in this build. */
typedef struct {
    /* Attach to adapter NAME: a handle, non-blocking; -1 = cannot (err). */
    intptr_t (*open)(const char *name, char *err, size_t errn);
    /* One frame into buf (n bytes of room): its length; 0 = none now;
     * -1 = the adapter failed. A longer frame is cut to n (the caller
     * drops it: it asked for one byte more than it takes). */
    int (*read)(intptr_t h, uint8_t *buf, uint32_t n);
    /* One frame: 1 = sent, 0 = the queue is full (dropped), -1 = failed. */
    int (*write)(intptr_t h, const uint8_t *f, uint32_t n);
    void (*close)(intptr_t h);
} BridgeHost;
extern const BridgeHost *bridge_host;
extern const BridgeHost host_bridge;      /* the platform's */

/* NAME's characters: letters, digits, space, - _ . : { } (no comma, no
 * slash), 1..BRIDGE_NAME_MAX bytes, not starting or ending with a space. */
int  bridge_name_ok(const char *name, size_t n);
/* -net/-nic (net_user.c): card's adapter name (n bytes), or NULL: the card
 * is not bridged. 1 = ok, else err. */
int  bridge_set(int card, const char *name, size_t n, char *err, size_t errn);
int  bridge_on(int card);
const char *bridge_name(int card);
/* Platform, at start before the sandbox: open every bridged card's
 * adapter. 1 = ok (or none); 0 = vslop must not start (err says why). */
int  bridge_start(char *err, size_t errn);
void bridge_exit(void);
/* Lock held, the card selected (net_select()): */
void bridge_tx(int card, const uint8_t *f, uint32_t n);   /* a frame from the guest */
void bridge_poll(int card);                               /* frames from the adapter */
int  bridge_active(void);   /* an open adapter: the platform polls often (no lock needed) */
void bridge_stat(char *out, size_t n);   /* one line per bridged card ("" = none); takes the lock */

#endif /* VSLOP_NET_NET_BRIDGE_H */
