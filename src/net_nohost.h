/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * net_nohost.h - `-net user,nohost`: the guest's NAT does not lead to the
 * host itself. Without it a guest reaches the host's 127.0.0.1 as 10.0.2.2
 * (net_user.h), and with it every program on the host that listens on
 * loopback only: other vslop instances' control ports (-control), the
 * instance manager (tools/vslop_mgr.py), anything else.
 *
 * With nohost the NAT refuses (TCP: reset; UDP and ping: dropped):
 *  - 10.0.2.2, the gateway's way to the host's 127.0.0.1 (a ping to
 *    10.0.2.2 is still answered: the NAT answers it, the host never sees it)
 *  - 127.0.0.0/8 and 0.0.0.0 (net_user.h refuses those in any case)
 *  - every address of the host's own: its LAN address(es), and anything
 *    else the host would accept as its own. Tested by binding a UDP socket
 *    to the address (host_addr_is_local()): the host's network stack says
 *    whether the address is its own, so no list of interfaces is kept, and
 *    an address added while vslop runs is seen within NH_TTL_NS.
 * Still allowed: DNS through 10.0.2.3 (to the host's resolver, which may
 * itself be on the host, such as 127.0.0.53; only port 53 goes there), and
 * every other address: the internet and the LAN.
 * What nohost cannot see: a path back to the host from outside it, such as
 * a router that forwards one of its ports to the host ("hairpin" NAT), or
 * another machine on the LAN that relays. Services that listen on loopback
 * only (127.0.0.1, the default for -control and vslop_mgr.py) are not
 * reachable that way either, since the connection then arrives from the
 * LAN; services listening on all addresses are. Broadcasts: 255.255.255.255
 * is refused by net_user.h; a subnet's broadcast address needs SO_BROADCAST,
 * which the NAT's sockets do not set, so the host refuses to send it.
 *
 * Runs where nu_host_addr() and nu_icmp() run (the device lock held). The
 * answers are cached briefly: a UDP flow (QUIC, games) would otherwise cost
 * a socket, a bind and a close per datagram.
 */

static int g_net_nohost;   /* -net user,nohost */

#define NH_GW      0x0A000202u   /* 10.0.2.2, as NU_GW */
#define NH_CACHE   16
#define NH_TTL_NS  2000000000ull

static struct { uint32_t ip; int local; uint64_t t; } nh_cache[NH_CACHE];
static unsigned nh_next;

/* 1 = with nohost, the guest may not reach dst (an address as the guest
 * sends it, host byte order, before net_user.h maps 10.0.2.x to the host's). */
static int nu_nohost_blocks(uint32_t dst)
{
    if (!g_net_nohost) return 0;
    if (dst == NH_GW || (dst >> 24) == 127 || !dst) return 1;
    if ((dst & 0xFFFFFF00u) == (NH_GW & 0xFFFFFF00u)) return 0;   /* 10.0.2.x: the NAT's own, never the host's */
    if ((dst >> 28) >= 14) return 0;                              /* multicast, broadcast: net_user.h refuses */
    uint64_t now = host_ns();
    for (int i = 0; i < NH_CACHE; i++)
        if (nh_cache[i].t && nh_cache[i].ip == dst && now - nh_cache[i].t < NH_TTL_NS) return nh_cache[i].local;
    int local = host_addr_is_local(dst) != 0;   /* "cannot tell" counts as local: refuse */
    unsigned k = nh_next++ % NH_CACHE;
    nh_cache[k].ip = dst; nh_cache[k].local = local; nh_cache[k].t = now ? now : 1;
    return local;
}
