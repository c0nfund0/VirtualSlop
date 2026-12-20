/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_ip6.h - IPv6 in the NAT (0.4): the link side a guest needs for
 * SLAAC, and the checks every IPv6 packet from the guest passes before
 * net_user.c carries its TCP or UDP through the host's AF_INET6 sockets.
 *
 * Addresses. Card N's network is fd56:736c:6f70:(2+N)::/64, a unique
 * local (ULA, RFC 4193) prefix whose global ID spells "Vslop"; the same
 * on every host and every VM, as 10.0.(2+N).0/24 is:
 *
 *   fe80::2                     the router (Router Advertisements, NDP)
 *   fd56:736c:6f70:2::2         the gateway; with ,host this host's ::1
 *   fd56:736c:6f70:2::3         DNS (RDNSS), forwarded to the host's
 *                               resolver as 10.0.2.3's queries are
 *   fd56:736c:6f70:2::/64       the guest's own (SLAAC: it picks them)
 *
 * What the NAT answers itself:
 *  - Router Solicitation: a Router Advertisement (prefix /64 with the
 *    autonomous flag, MTU 1500, this side's link-layer address, RDNSS
 *    with the DNS address). Also unsolicited, every NIP6_RA_EVERY_NS.
 *    The router lifetime is 0 (the guest makes no default route; the
 *    prefix and DNS still work) unless the guest may leave its link at
 *    all (not restrict=isolated or hostonly) and this host has a route to
 *    the IPv6 internet (host_addr6_check() on a global address, asked
 *    again for each advertisement): a guest of a host without IPv6 tries
 *    no IPv6 destination, so it is never slower than without IPv6.
 *  - Neighbor Solicitation for fe80::2, ::2 or ::3: Neighbor Advertisement.
 *  - ICMPv6 echo to those three: the reply.
 * Everything else ICMPv6 is dropped (pings beyond the router are not
 * carried: no unprivileged ICMPv6 socket on Windows).
 *
 * The guest's packets (who attacks: the guest, every byte). A frame is
 * taken when: version 6, the payload length fits the frame, the source is
 * the guest's (link-local fe80::/64 for NDP and ICMPv6, the card's /64
 * for TCP and UDP - link-local too when sent to the gateway or DNS; ::
 * only in a solicitation), and the chain of extension
 * headers ends in ICMPv6, TCP or UDP within NIP6_EXT_MAX headers. Hop-by-
 * hop, destination options and a routing header with no segments left are
 * skipped; a fragment, a routing header with segments left, ESP, AH and
 * any other header end the packet unanswered (no reassembly: the guest's
 * TCP keeps to the MSS the NAT gives, 1440, and its UDP to the path MTU
 * of 1500). NDP messages need hop limit 255 (RFC 4861).
 *
 * TCP and UDP to anywhere else go to net_user.c (nu6_tcp_in, nu6_udp_in),
 * through the same limits as IPv4. Where they may go: net_nohost.h
 * (nu_net_blocks6()). When they may not, or the host cannot reach the
 * address, the guest hears at once - TCP a reset, UDP an ICMPv6
 * "unreachable" (nip6_unreach()) - so its connection falls back to IPv4
 * without a timeout.
 *
 * `-net user,ipv6=off` (vm.cfg's net lines too) turns all of it off: IPv6
 * frames are dropped unanswered, as before 0.4.
 *
 * Threads: everything runs on a vCPU thread with the device lock held, for
 * the selected card (net_select()).
 */
#ifndef VSLOP_NET_NET_IP6_H
#define VSLOP_NET_NET_IP6_H
#include "core/base.h"

#define NIP6_EXT_MAX      4u                 /* extension headers walked in one packet */
#define NIP6_RA_EVERY_NS  60000000000ull     /* an unsolicited Router Advertisement */
#define NIP6_MSS          1440u              /* TCP over IPv6: 1500 - 40 - 20 */
#define NIP6_PAY          54u                /* where a packet's payload starts in nu.fb */

/* The parsed IPv6 packet: addresses, the final header and its bytes. */
typedef struct Nip6Pkt {
    const uint8_t *src, *dst;   /* into the frame */
    uint8_t nh, hlim;           /* the upper-layer protocol, the hop limit */
    const uint8_t *p;           /* the upper-layer bytes */
    uint32_t n;
    const uint8_t *ip;          /* the IPv6 header, for an ICMPv6 error */
    uint32_t iplen;             /* header + payload */
} Nip6Pkt;
/* ip: the bytes after the Ethernet header (len of them). 1 = a packet to
 * hand on (k filled); 0 = dropped (malformed, a fragment, too many or
 * unknown extension headers). Pure: no state. */
int nip6_parse(const uint8_t *ip, uint32_t len, Nip6Pkt *k);

/* Card N's prefix in p[0..7], p[8..15] zero; with host = 2 or 3 the
 * gateway's or DNS's address. */
void nip6_addr(int card, uint32_t host, uint8_t a[16]);
extern const uint8_t nip6_ll_router[16];   /* fe80::2 */
/* a is in the selected card's /64 (an address the guest may use) */
int nip6_in_prefix(const uint8_t a[16]);
/* a = the selected card's gateway (2) or DNS (3) */
int nip6_is(const uint8_t a[16], uint32_t host);
/* 64:ff9b::/96 (NAT64): the IPv4 address inside, else 0 */
int nip6_nat64(const uint8_t a[16], uint32_t *v4);

/* ipv6=off for a card (net_parse_card()); the selected card's state */
void nip6_set(int card, int on);
int  nip6_on(void);

/* An IPv6 frame from the guest (ethertype 86DD, f/len the whole frame). */
void nip6_rx(const uint8_t *f, uint32_t len);
/* From net_poll(): unsolicited advertisements. */
void nip6_poll(uint64_t now);
/* The card was reset (net_backend_reset()). */
void nip6_reset(void);

/* Sending to the guest: the payload is at nu.fb + NIP6_PAY (plen bytes);
 * the Ethernet and IPv6 headers go in front. 1 = handed to the card. */
int nip6_out(const uint8_t src[16], const uint8_t dst[16], uint8_t nh, uint32_t plen);
/* The pseudo-header's sum for an upper-layer checksum. */
uint32_t nip6_pseudo(const uint8_t src[16], const uint8_t dst[16], uint8_t nh, uint32_t len);
/* ICMPv6 destination unreachable back to the sender of packet k. The NAT
 * sends code 1 ("administratively prohibited") for a refusal and for no
 * route on the host alike: a hard error that ends a connected UDP socket
 * at once (Linux ignores code 0, "no route", there). */
void nip6_unreach(const Nip6Pkt *k, uint8_t code);
/* For a test: the router lifetime the next advertisement carries. */
uint16_t nip6_router_life(void);

#endif /* VSLOP_NET_NET_IP6_H */
