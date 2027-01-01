/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_link.h - each network card's cable, plugged in or pulled out
 * (0.7.0): the VM window's Devices > Network cable, the control port's
 * `nic N link on|off`, and `-net/-nic ...,link=off` to start with it out.
 *
 * What the guest sees is what the card's own hardware reports when its
 * cable goes:
 *  - e1000e (dev_e1000e.c): STATUS.LU clear, the PHY's link bits clear
 *    (basic status bit 2, autonegotiation complete, PHY specific status
 *    "link up"), and the LSC interrupt cause; again with the bits set
 *    when the cable comes back;
 *  - virtio-net (dev_virtio_net.c): VIRTIO_NET_S_LINK_UP clear in the
 *    configuration's status field (the device offers VIRTIO_NET_F_STATUS),
 *    the configuration generation moved and a configuration-change
 *    interrupt.
 * While a card's cable is out no frame moves: the card drops what the
 * guest sends before it reaches the backend (the NAT, an internal network,
 * a bridge) and what the backend has for the guest before it reaches the
 * receive ring (both counted in nlink_dropped). Frames waiting in the
 * card's bandwidth queues (net_rate.h) go when it is pulled, as a cable
 * drops them. The NAT's connections stay: a guest TCP that waits sends
 * again once the cable is back. A reset of the machine leaves the cable
 * as it is (a reset does not plug a cable in).
 *
 * Threads: the state is read and written with the device lock held
 * (cards read it from their register handlers and the backend's calls).
 *
 * Snapshots: section LNK0 (snap_fmt.h), written only while a card's cable
 * is out, so a snapshot of a machine with every cable in stays readable by
 * an older vslop. A snapshot without it (every older one) loads with every
 * cable in (nlink_absent()).
 */
#ifndef VSLOP_NET_NET_LINK_H
#define VSLOP_NET_NET_LINK_H
#include "core/base.h"
#include "core/snap_fmt.h"

int nlink_up(int card);              /* 1 = the cable is in (the default; also for a card that does not exist) */
void nlink_start(int card, int up);  /* -net/-nic's link=on|off, before the machine is made */
/* Plug (up 1) or pull (0) card's cable while the machine runs, with the
 * device lock held: the card tells the guest. 1 = done (also when it was
 * so already: msg says), 0 = no such card (msg says why). */
int nlink_set(int card, int up, char *msg, size_t msgn);
/* "virtio-net, NAT" / "e1000e, internal network NAME" / "virtio-net,
 * bridged to NAME": the card's model and backend, for menus and replies */
void nlink_describe(int card, char *out, size_t n);
extern uint64_t nlink_dropped[2];    /* frames dropped while a cable was out: [0] from the guest, [1] to it */

void snap_save_nlink(SnapBuf *out);
int snap_load_nlink(SnapRd *r, int apply);
void nlink_absent(void);             /* a snapshot without LNK0 was loaded: every cable in */

#endif /* VSLOP_NET_NET_LINK_H */
