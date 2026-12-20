/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_ip6.c - see net_ip6.h. */
#include "net/net_ip6.h"
#include "net/net_user.h"
#include "net/net_nohost.h"
#include "dev/dev_e1000e.h"   /* csum_add, csum_fold */

const uint8_t nip6_ll_router[16] = { 0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
static const uint8_t nip6_all_nodes[16] = { 0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
/* A global address to ask the host's routing table about (nothing is sent
 * to it): a route there means the host reaches the IPv6 internet. */
static const uint8_t nip6_probe[16] = { 0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0x88, 0x88 };

/* Per card, under the device lock. */
static struct {
    int off;                 /* ipv6=off */
    uint64_t t_ra;           /* the last advertisement (0: none yet) */
    uint64_t t_route; int route;   /* the host's route, as last asked */
} n6[NET_CARDS];

void nip6_set(int card, int on) { if (card >= 0 && card < NET_CARDS) n6[card].off = !on; }
int nip6_on(void) { return !n6[net_cur].off; }
void nip6_reset(void) { n6[net_cur].t_ra = 0; n6[net_cur].t_route = 0; }

void nip6_addr(int card, uint32_t host, uint8_t a[16])
{
    static const uint8_t pfx[6] = { 0xFD, 0x56, 0x73, 0x6C, 0x6F, 0x70 };   /* fd56:736c:6f70 ("Vslop") */
    memset(a, 0, 16);
    memcpy(a, pfx, 6);
    a[7] = (uint8_t)(2 + card);
    a[15] = (uint8_t)host;
}
int nip6_in_prefix(const uint8_t a[16])
{
    uint8_t p[16];
    nip6_addr(net_cur, 0, p);
    return !memcmp(a, p, 8);
}
int nip6_is(const uint8_t a[16], uint32_t host)
{
    uint8_t p[16];
    nip6_addr(net_cur, host, p);
    return !memcmp(a, p, 16);
}
int nip6_nat64(const uint8_t a[16], uint32_t *v4)
{
    static const uint8_t wkp[12] = { 0, 0x64, 0xFF, 0x9B, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (memcmp(a, wkp, 12)) return 0;
    *v4 = nu_get32(a + 12);
    return 1;
}
static int nip6_zero(const uint8_t a[16]) { for (int i = 0; i < 16; i++) if (a[i]) return 0; return 1; }
static int nip6_ll(const uint8_t a[16]) { return a[0] == 0xFE && (a[1] & 0xC0) == 0x80; }

int nip6_parse(const uint8_t *ip, uint32_t len, Nip6Pkt *k)
{
    memset(k, 0, sizeof *k);
    if (len < 40 || (ip[0] >> 4) != 6) return 0;
    uint32_t pl = nu_get16(ip + 4), end = 40 + pl, off = 40;
    if (pl > len - 40) return 0;   /* (bytes after it, an Ethernet pad, are ignored) */
    uint8_t nh = ip[6];
    for (uint32_t i = 0; nh != 58 && nh != 6 && nh != 17; i++) {
        /* hop-by-hop (first only, RFC 8200 4.1), destination options,
         * routing with no segments left: skipped; anything else ends it */
        if (i >= NIP6_EXT_MAX || !(nh == 60 || nh == 43 || (nh == 0 && i == 0))) return 0;
        if (end - off < 8) return 0;
        uint32_t hl = ((uint32_t)ip[off + 1] + 1) * 8;
        if (hl > end - off || (nh == 43 && ip[off + 3])) return 0;
        nh = ip[off];
        off += hl;
    }
    k->src = ip + 8; k->dst = ip + 24; k->hlim = ip[7];
    k->nh = nh; k->p = ip + off; k->n = end - off;
    k->ip = ip; k->iplen = end;
    return 1;
}

uint32_t nip6_pseudo(const uint8_t src[16], const uint8_t dst[16], uint8_t nh, uint32_t len)
{
    return csum_add(csum_add(0, src, 16), dst, 16) + (len >> 16) + (len & 0xFFFF) + nh;
}
static int nip6_send(const uint8_t src[16], const uint8_t dst[16], uint8_t nh, uint32_t plen, uint8_t hlim)
{
    struct nu_state *s = nu_selected();
    if (!s->gmac_known || plen > 1500 - 40) return 0;
    uint8_t *f = s->fb, *ip = f + 14;
    if (dst[0] == 0xFF) { f[0] = 0x33; f[1] = 0x33; memcpy(f + 2, dst + 12, 4); }   /* multicast (RFC 2464 7) */
    else memcpy(f, s->gmac, 6);
    memcpy(f + 6, nu_mac, 6); nu_put16(f + 12, 0x86DD);
    ip[0] = 0x60; ip[1] = ip[2] = ip[3] = 0;
    nu_put16(ip + 4, plen); ip[6] = nh; ip[7] = hlim;
    memcpy(ip + 8, src, 16); memcpy(ip + 24, dst, 16);
    return nu_to_guest(f, 54 + plen);
}
int nip6_out(const uint8_t src[16], const uint8_t dst[16], uint8_t nh, uint32_t plen)
{
    return nip6_send(src, dst, nh, plen, 64);
}
/* An ICMPv6 message at nu.fb + NIP6_PAY (n bytes): checksum, then out. */
static int nip6_icmp_out(const uint8_t src[16], const uint8_t dst[16], uint32_t n, uint8_t hlim)
{
    uint8_t *r = nu_selected()->fb + NIP6_PAY;
    r[2] = r[3] = 0;
    nu_put16(r + 2, csum_fold(csum_add(nip6_pseudo(src, dst, 58, n), r, n)));
    return nip6_send(src, dst, 58, n, hlim);
}

uint16_t nip6_router_life(void)
{
    if (g_net_restrict >= NET_RESTRICT_HOSTONLY) return 0;   /* nowhere to go beyond the link */
    uint64_t now = host_ns();
    if (!n6[net_cur].t_route || now - n6[net_cur].t_route > 10000000000ull) {
        int r = host_addr6_check(nip6_probe);
        n6[net_cur].route = r >= 0 && !(r & NH6_NOROUTE);
        n6[net_cur].t_route = now ? now : 1;
    }
    return n6[net_cur].route ? 1800 : 0;
}
/* A Router Advertisement to all nodes. */
static void nip6_ra(void)
{
    uint8_t *r = nu_selected()->fb + NIP6_PAY, *o = r + 16;
    memset(r, 0, 16 + 8 + 8 + 32 + 24);
    r[0] = 134; r[4] = 64;                          /* hop limit for the guest's packets */
    nu_put16(r + 6, nip6_router_life());
    o[0] = 1; o[1] = 1; memcpy(o + 2, nu_mac, 6); o += 8;                  /* source link-layer address */
    o[0] = 5; o[1] = 1; nu_put32(o + 4, 1500); o += 8;                    /* MTU */
    o[0] = 3; o[1] = 4; o[2] = 64; o[3] = 0xC0;                           /* prefix: on-link, autonomous */
    nu_put32(o + 4, 86400); nu_put32(o + 8, 14400); nip6_addr(net_cur, 0, o + 16); o += 32;
    o[0] = 25; o[1] = 3; nu_put32(o + 4, 1800); nip6_addr(net_cur, 3, o + 8); o += 24;   /* RDNSS (RFC 8106) */
    if (nip6_icmp_out(nip6_ll_router, nip6_all_nodes, (uint32_t)(o - r), 255)) n6[net_cur].t_ra = host_ns() | 1;
}
void nip6_poll(uint64_t now)
{
    if (!nip6_on() || !nu_selected()->gmac_known) return;
    if (!n6[net_cur].t_ra || now - n6[net_cur].t_ra > NIP6_RA_EVERY_NS) nip6_ra();
}

/* Is a one of the NAT's own (fe80::2, the gateway, DNS)? */
static int nip6_ours(const uint8_t a[16]) { return !memcmp(a, nip6_ll_router, 16) || nip6_is(a, 2) || nip6_is(a, 3); }

static void nip6_icmp(const Nip6Pkt *k, int unspec)
{
    if (k->n < 4) return;
    uint8_t t = k->p[0], *r = nu_selected()->fb + NIP6_PAY;
    if (t == 133) {   /* Router Solicitation */
        if (k->hlim == 255 && k->n >= 8 && !k->p[1]) nip6_ra();
        return;
    }
    if (t == 135) {   /* Neighbor Solicitation for one of ours */
        if (k->hlim != 255 || k->n < 24 || k->p[1] || !nip6_ours(k->p + 8) || (k->dst[0] != 0xFF && memcmp(k->dst, k->p + 8, 16))) return;
        memset(r, 0, 32);
        r[0] = 136; r[4] = (uint8_t)(0xA0 | (unspec ? 0 : 0x40));   /* router, override; solicited */
        memcpy(r + 8, k->p + 8, 16);
        r[24] = 2; r[25] = 1; memcpy(r + 26, nu_mac, 6);           /* target link-layer address */
        uint8_t tgt[16];
        memcpy(tgt, k->p + 8, 16);
        nip6_icmp_out(tgt, unspec ? nip6_all_nodes : k->src, 32, 255);
        return;
    }
    if (t == 128 && !unspec && nip6_ours(k->dst) && k->n >= 8 && k->n <= 1500 - 40) {   /* echo */
        uint8_t src[16], dst[16];
        memcpy(src, k->dst, 16); memcpy(dst, k->src, 16);
        memmove(r, k->p, k->n);
        r[0] = 129; r[1] = 0;
        nip6_icmp_out(src, dst, k->n, 64);
    }
}

void nip6_unreach(const Nip6Pkt *k, uint8_t code)
{
    /* never about an error, to a multicast address or from :: (RFC 4443 2.4) */
    if (k->dst[0] == 0xFF || nip6_zero(k->src) || (k->nh == 58 && k->n && k->p[0] < 128)) return;
    uint8_t *r = nu_selected()->fb + NIP6_PAY, gw[16], dst[16];
    uint32_t n = k->iplen < 1280 - 48 ? k->iplen : 1280 - 48;   /* the whole error within IPv6's minimum MTU */
    memcpy(dst, k->src, 16);
    memmove(r + 8, k->ip, n);
    r[0] = 1; r[1] = code; memset(r + 4, 0, 4);
    nip6_addr(net_cur, 2, gw);
    nip6_icmp_out(gw, dst, 8 + n, 64);
}

void nip6_rx(const uint8_t *f, uint32_t len)
{
    Nip6Pkt k;
    if (!nip6_on() || len < 14 || !nip6_parse(f + 14, len - 14, &k)) return;
    int unspec = nip6_zero(k.src), mine = nip6_in_prefix(k.src);
    if (k.nh == 58) {
        if (unspec || mine || nip6_ll(k.src)) nip6_icmp(&k, unspec);
        return;
    }
    /* TCP, UDP: from the guest's /64 to one address; or from its link-local
     * address to the gateway or DNS (a guest whose address is still in
     * duplicate address detection has no other source for them) */
    if (k.dst[0] == 0xFF || !(mine || (nip6_ll(k.src) && nip6_in_prefix(k.dst)))) return;
    if (k.nh == 6) nu6_tcp_in(&k);
    else nu6_udp_in(&k);
}
