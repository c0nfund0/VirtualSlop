/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_link.c - see net_link.h. */
#include "net/net_link.h"
#include "net/net_user.h"
#include "net/net_inet.h"
#include "net/net_bridge.h"
#include "net/net_rate.h"
#include "dev/dev_e1000e.h"
#include "dev/dev_virtio_net.h"

/* 1 = card i's cable is out. Device lock (net_link.h); -net/-nic set it
 * before the machine exists. */
static uint8_t nlink_down[NET_CARDS];
uint64_t nlink_dropped[2];

int nlink_up(int card) { return card < 0 || card >= NET_CARDS || !nlink_down[card]; }
void nlink_start(int card, int up) { if (card >= 0 && card < NET_CARDS) nlink_down[card] = (uint8_t)!up; }

/* The card's model shows the change to the guest (the card selected). */
static void nlink_tell(int card)
{
    if (net_card_virtio(card)) vnet_link_changed();
    else e1k_link_changed();
}

void nlink_describe(int card, char *out, size_t n)
{
    const char *model = net_card_virtio(card) ? "virtio-net" : "e1000e";
    if (inet_on(card)) snprintf(out, n, "%s, internal network", model);
    else if (bridge_on(card)) snprintf(out, n, "%s, bridged to %.64s", model, bridge_name(card));
    else snprintf(out, n, "%s, NAT", model);
}

int nlink_set(int card, int up, char *msg, size_t msgn)
{
    if (card < 0 || card >= net_ncards()) {
        if (!net_ncards()) snprintf(msg, msgn, "this machine has no network card");
        else snprintf(msg, msgn, "no network card %d: this machine has cards 0-%d", card, net_ncards() - 1);
        return 0;
    }
    char what[100];
    nlink_describe(card, what, sizeof what);
    if (nlink_up(card) == !!up) {
        snprintf(msg, msgn, "card %d (%s): the cable is %s already", card, what, up ? "in" : "out");
        return 1;
    }
    nlink_down[card] = (uint8_t)!up;
    int was = net_cur;
    net_select(card);
    if (!up) nr_reset(card);   /* frames waiting for the bandwidth limit go with the cable */
    nlink_tell(card);
    net_select(was);
    snprintf(msg, msgn, "card %d (%s): cable %s", card, what, up ? "plugged in" : "pulled out");
    return 1;
}

/* ---------------------------------------------------------- snapshot
 * LNK0: u8 cards, then per card u8 1 = the cable in. Only written while
 * a cable is out (net_link.h). */
void snap_save_nlink(SnapBuf *out)
{
    int n = net_ncards(), any = 0;
    for (int i = 0; i < n && i < NET_CARDS; i++) any |= nlink_down[i];
    if (!any) return;
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)n);
    for (int i = 0; i < n && i < NET_CARDS; i++) snap_pu8(&b, (uint8_t)!nlink_down[i]);
    snap_section(out, SNAP_T_NLNK, &b);
}
int snap_load_nlink(SnapRd *r, int apply)
{
    uint8_t n, up[NET_CARDS] = { 0 };
    if (!snap_gu8(r, &n)) return 0;
    if (n != net_ncards())
        return snap_fail("the snapshot's cable states are for %u network card(s); this machine has %d (-net, -nic)", n, net_ncards());
    for (int i = 0; i < n; i++)
        if (!snap_gu8(r, &up[i]) || up[i] > 1) return snap_fail("the snapshot's cable state of card %d is damaged", i);
    if (!apply) return 1;
    LOCK();
    int was = net_cur;
    for (int i = 0; i < n; i++) {
        nlink_down[i] = (uint8_t)!up[i];
        net_select(i);
        if (net_card_virtio(i)) vnet_link_loaded();   /* the configuration's status field as the cable is */
    }
    net_select(was);
    UNLOCK();
    return 1;
}
void nlink_absent(void)
{
    LOCK();
    int was = net_cur;
    for (int i = 0; i < NET_CARDS; i++) {
        if (!nlink_down[i]) continue;
        nlink_down[i] = 0;
        if (i >= net_ncards()) continue;
        net_select(i);
        if (net_card_virtio(i)) vnet_link_loaded();
    }
    net_select(was);
    UNLOCK();
}
