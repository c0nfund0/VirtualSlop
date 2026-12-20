/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_nohost.h - where the guest's NAT (net_user.h) may lead: the host
 * itself only when asked, the LAN unless told not to.
 *
 * The host (owner's decision, 2026-12-18; SEC-011, review F1). `-net user`
 * does not lead to the host: the guest cannot reach 10.0.2.2 or any of the
 * host's own addresses, and so none of the programs on the host that
 * listen on loopback only (other vslop instances' control ports and COM1
 * ports, the instance manager tools/vslop_mgr.py, anything else).
 * `-net user,host` opens the host to the guest again: 10.0.2.2 is then the
 * host's 127.0.0.1 (net_user.h), as it was before 2026-12-18 and as in
 * QEMU. `,nohost`, the old way of asking for today's default, is still
 * accepted and changes nothing.
 *
 * Without host access the NAT refuses (TCP: reset; UDP and ping: dropped):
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
 * What this cannot see: a path back to the host from outside it, such as
 * a router that forwards one of its ports to the host ("hairpin" NAT), or
 * another machine on the LAN that relays. Services that listen on loopback
 * only (127.0.0.1, the default for -control and vslop_mgr.py) are not
 * reachable that way either, since the connection then arrives from the
 * LAN; services listening on all addresses are. Broadcasts: 255.255.255.255
 * is refused by net_user.h; a subnet's broadcast address needs SO_BROADCAST,
 * which the NAT's sockets do not set, so the host refuses to send it.
 *
 * The LAN (review S6). `-net user,restrict=internet` also refuses every
 * address that is not on the public internet: the private ranges of RFC
 * 1918 (10/8, 172.16/12, 192.168/16: the home LAN, its router, a NAS),
 * link-local 169.254/16 (a cloud host's metadata service at
 * 169.254.169.254), carrier-grade NAT 100.64/10 (RFC 6598), 192.0.0/24
 * (RFC 6890) and the benchmarking range 198.18/15; datagrams from them are
 * not handed to the guest either. DNS through 10.0.2.3 still works, even
 * when the host's resolver is the LAN's router: that one path is the
 * NAT's own. `restrict=internet` and `host` combine: the host through
 * 10.0.2.2, the internet, nothing else. IPv6 (0.4): nu_net_blocks6()
 * below, the same rules for IPv6 addresses.
 *
 * This host only, or nothing (0.4). `restrict=hostonly`: the guest
 * reaches this host and nothing else: 10.0.2.2 (the host's 127.0.0.1, as
 * with `,host`, which it implies; `,nohost` beside it is refused), DNS
 * through 10.0.2.3, DHCP; not the host's LAN addresses, not the LAN, not
 * the internet; UDP replies only from the host's loopback or the
 * resolver. `restrict=isolated`: nothing outside at all: DHCP, ping to
 * 10.0.2.2/.3 and DNS through 10.0.2.3 answered by the NAT itself
 * (net_dns.h: NXDOMAIN unless DNS control has an entry), every other
 * packet dropped (TCP: reset), `,host` ignored. `-profile secure` keeps the
 * stricter of its own (internet only, no host) and these: with
 * hostonly, as the profile takes the host away, only DNS is left.
 *
 * Runs where nu_host_addr(), nu_udp_poll() and nu_icmp() run (the device
 * lock held). The host answers are cached briefly: a UDP flow (QUIC,
 * games) would otherwise cost a socket, a bind and a close per datagram.
 */
#ifndef VSLOP_NET_NET_NOHOST_H
#define VSLOP_NET_NET_NOHOST_H
#include "core/base.h"

/* 1 = the guest may not reach the host (the default; -net user,host: 0).
 * Starts at 1, so a program that switches the card on without
 * net_option() is closed too. */
extern int g_net_nohost;
/* -net user,restrict=...: one of these (0 = none: internet and LAN) */
enum { NET_RESTRICT_NONE, NET_RESTRICT_INTERNET, NET_RESTRICT_HOSTONLY, NET_RESTRICT_ISOLATED };
extern int g_net_restrict;
#define NH_CACHE   16
#define NH_TTL_NS  2000000000ull
struct nh_cache_state { uint32_t ip; int local; uint64_t t; };
extern struct nh_cache_state nh_cache[NH_CACHE];
/* 1 = without host access, the guest may not reach dst (an address as the
 * guest sends it, host byte order, before net_user.h maps 10.0.2.x). */
int nu_nohost_blocks(uint32_t dst);
/* 1 = dst is not a public internet address (the ranges above); the
 * NAT's own 10.0.2.0/24 is not, and is left to net_user.h. */
int nu_private_addr(uint32_t dst);
/* 1 = the guest may not reach dst: by restrict= (isolated: nothing;
 * hostonly: 10.0.2.2 and 10.0.2.3 only; internet: nu_private_addr()),
 * then nu_nohost_blocks(). The one check net_user.h asks. */
int nu_net_blocks(uint32_t dst);

/* IPv6 (net_ip6.h), for an address outside the card's own /64 (the
 * gateway and DNS there are net_user.c's, with nu_net_blocks(NU_GW) and
 * (NU_DNS) deciding as over IPv4). Never reached: ::, ::1, IPv4-mapped and
 * -compatible (::ffff:0:0/96, ::/96: the guest has IPv4 for those),
 * link-local fe80::/10 and site-local fec0::/10 (no zone to send them
 * on), multicast ff00::/8, 6to4 2002::/16 and Teredo 2001::/32 (tunnels
 * to IPv4 addresses the rules could not see). NAT64 64:ff9b::/96: the
 * IPv4 address inside, under IPv4's rules (nu_net_blocks()). The LAN
 * (restrict=internet refuses it): unique local fc00::/7, local-use NAT64
 * 64:ff9b:1::/48, and any address on one of this host's networks (the
 * same /64 as the host's own source address for it, host_addr6_check()).
 * The host (refused without ,host): every address of its own. hostonly
 * and isolated: nothing outside the card's /64. Answers are cached like
 * the IPv4 ones (NH6_CACHE, NH_TTL_NS). */
#define NH6_CACHE 16
int nu_net_blocks6(const uint8_t dst[16]);
/* 1 = src is not a public internet address (the never-reached classes
 * and the LAN prefixes above, without asking the host): a datagram from
 * it is not handed to a restrict=internet guest. */
int nu_private6(const uint8_t a[16]);

#endif /* VSLOP_NET_NET_NOHOST_H */
