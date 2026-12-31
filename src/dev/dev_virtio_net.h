/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_net.h - network card: virtio-net (-net user,model=virtio).
 * Written from the OASIS virtio 1.2 specification, section 5.1 (network
 * device); no code from other emulators. Included by vslop_core.h after
 * dev_virtio.h.
 *
 * Why it exists: the e1000e (dev_e1000e.h) costs about seven register
 * accesses - VM exits, 5-8 us each on WHP - per packet the guest sends, and
 * an interrupt per batch each way. A virtio driver writes its packets into
 * memory and kicks once per batch (often not at all while vslop is still
 * working through the queue), and the device takes whole 64 KB TCP packets
 * in both directions, so a guest's network costs a few exits per 64 KB.
 *
 * What the guest sees: PCI 00:04.0 (the e1000e's place; a machine has one
 * card or the other), 1AF4:1041, class 0200h, with dev_virtio.h's modern
 * transport (BAR0, MSI-X). Linux's virtio_net, OVMF's VirtioNetDxe and
 * virtio-win's netkvm drive it.
 *   features: MAC, STATUS (link up, unless the cable is out: net_link.h), CSUM (the guest leaves
 *   checksums to us), GUEST_CSUM (frames from us carry DATA_VALID),
 *   HOST_TSO4/HOST_TSO6 (the guest sends TCP packets up to 64 KB),
 *   GUEST_TSO4 (we send TCP packets up to 64 KB, with MRG_RXBUF only),
 *   MRG_RXBUF (a frame may fill several receive buffers), EVENT_IDX.
 *   queues: 0 receive, 1 transmit, 256 entries each. No control queue, no
 *   multiqueue, no VLAN filtering, no UFO/USO, no GUEST_TSO6 (the NAT
 *   speaks IPv4 only), no MTU, no RSS.
 * Transmit: a kick turns further kicks off, takes every packet waiting
 * (and those that arrive meanwhile), hands them back, turns kicks on again
 * and raises one interrupt if the driver wants it; net_backend_flush()
 * follows the batch. IPv4 TCP packets with GSO go to the NAT whole (as the
 * e1000e's TSO packets do); other GSO packets are cut into segments here.
 * Receive: the NAT's frames go into the receive queue; kicks on it are off
 * for good (the NAT retries refused frames at its next poll, as with the
 * e1000e), so filling the queue costs the guest no exits.
 *
 * Security (the guest writes the rings and every header field):
 *  - dev_virtio.h's checks on queues and chains apply (bounded chains,
 *    every range checked at the time of the copy, a broken ring marks the
 *    device DEVICE_NEEDS_RESET);
 *  - a packet larger than VNET_TX_MAX is dropped without being read; its
 *    header's csum_start/csum_offset, hdr_len and gso_size are checked
 *    against the packet's own length before use; segmentation has at most
 *    VNET_TX_MAX / 8 segments (gso_size of 8 or less is refused);
 *  - a received frame uses at most VNET_RX_MAXBUF buffers; one that needs
 *    more is dropped, and the buffers it took are given back unused;
 *  - per kick, at most VNET_TX_PASSES passes of a queue's worth of packets
 *    and VNET_TX_WORK_MAX bytes copied in and sent (the e1000e's
 *    E1K_TX_WORK_MAX; AUD-08): a guest that keeps adding cannot keep the
 *    vCPU here (net_poll() finishes what is left, CPU 0 kicked to it).
 * Snapshots: section VNT0 holds every card of the machine (-net and
 * -nic): its model, and a virtio-net card's transport (dev_virtio.h's
 * snap_put_vio()) and whether a transmit batch was left for the poll.
 * The NAT's connections are not in it (closed on load). A load refuses a
 * machine with other cards (count or model).
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_NET_H
#define VSLOP_DEV_DEV_VIRTIO_NET_H
#include "core/base.h"
#include "dev/dev_virtio.h"

#define VNET_TX_MAX      (65536u + 256u)
#define VNET_RX_MAXBUF   128u
#define VNET_TX_WORK_MAX (4u << 20)   /* bytes per vnet_tx_run() (AUD-08) */

#define VNET_F_CSUM        (1ull << 0)
#define VNET_F_GUEST_CSUM  (1ull << 1)
#define VNET_F_MAC         (1ull << 5)
#define VNET_F_GUEST_TSO4  (1ull << 7)
#define VNET_F_HOST_TSO4   (1ull << 11)
#define VNET_F_HOST_TSO6   (1ull << 12)
#define VNET_F_MRG_RXBUF   (1ull << 15)
#define VNET_F_STATUS      (1ull << 16)

#define VNET_HDR_F_NEEDS_CSUM 1
#define VNET_HDR_F_DATA_VALID 2
#define VNET_GSO_NONE  0
#define VNET_GSO_TCPV4 1
#define VNET_GSO_UDP   3
#define VNET_GSO_TCPV6 4
struct vn_state {
    VirtioDev v;
    VioChain ch;                       
    VioChain rx_first;                 
    VioChain rx_more;                  
    uint8_t txb[VNET_TX_MAX];          
    uint8_t seg[VNET_TX_MAX];          
    uint8_t rxb[65536 + 128];          
    struct { uint16_t head; uint32_t len; } rxu[VNET_RX_MAXBUF];
    int tx_more;                       /* packets left for vnet_poll() (net_poll()) */
    uint64_t tx_work;                  /* bytes copied in + sent out in this vnet_tx_run() */
    uint64_t rx_frames, tx_frames, notifies, tx_pauses;
};
extern struct vn_state vn;
#ifndef VNET_TO_BACKEND             /* a test may catch the frames instead */
#define VNET_TO_BACKEND(p, n) net_backend_tx((p), (n))
#endif
int vnet_rx_room(uint32_t frames);
uint32_t vnet_tso_max(void);
int vnet_receive(const uint8_t *f, uint32_t n);
void vnet_poll(void);
void vnet_link_changed(void);        /* net_link.c, the card selected: the cable went in or out */
void vnet_link_loaded(void);         /* ... the status field set to it, no interrupt (a snapshot load) */
void virtio_net_register(void);
void vnet_select(int card);          /* net_select()'s part: card's state becomes `vn` here */
void snap_save_vnet(SnapBuf *out);
int snap_load_vnet(SnapRd *r, int apply);
const char *snap_vnet_needed(void);  /* for a snapshot without VNT0 (older): why this machine cannot load it */

#endif /* VSLOP_DEV_DEV_VIRTIO_NET_H */
