/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_user.c - see net_user.h. */
#include "net/net_user.h"
#include "core/fd_budget.h"
#include "dev/dev_e1000e.h"
#include "net/net_nohost.h"
#include "dev/dev_virtio_net.h"
#include "net/net_pcap.h"
#include "net/net_dnsctl.h"
#include "net/net_dnslog.h"
#include "net/net_inet.h"
#include "net/net_rate.h"
#include "net/net_link.h"
#include "net/net_bridge.h"
#include "net/net_ip6.h"

#define NU_BUF_MIN  (64u << 10)   /* a connection's buffer, each direction, while in use... */
#define NU_TXMAX    (256u << 10)  /* ...growing to this (host -> guest) */
#define NU_RXMAX    (256u << 10)  /* and this (guest -> host) for bulk transfers */
#define NU_WS       2u            /* our window scale: 65535 << 2 covers NU_RXMAX */

#ifndef NU_BUF_BUDGET

#endif
typedef char nu_ws_check[NU_RXMAX <= (65535u << NU_WS) + 4 ? 1 : -1];
#define NU_MSS      1460u

#ifndef NU_SEND_MAX

#endif
enum { NU_CONNECTING = 1, NU_OPEN };

/* kind: NU_UDP4 an IPv4 flow; NU_UDP6 IPv6 through an AF_INET6 socket;
 * NU_UDP64 IPv6 from the guest to the DNS address, through an IPv4 socket
 * to the host's resolver. gip6: the guest's address of an IPv6 flow. */
enum { NU_UDP4, NU_UDP6, NU_UDP64 };
typedef struct NuUdp { struct NuUdp *hnext; int used; intptr_t s; uint16_t gport; uint64_t t_active; int kind; uint8_t gip6[16]; } NuUdp;

struct nu_state nu;   /* card 0's NAT; the header's `nu` */
/* -nic's cards (net_user.h): the code below works on the selected card's */
static struct nu_state nux[NET_CARDS - 1];
static struct nu_state *const nu_all[NET_CARDS] = { &nu, &nux[0], &nux[1], &nux[2] };
static struct nu_state *nu_cur = &nu;
#define nu (*nu_cur)
uint32_t g_net_base = 0x0A000200u;
NetCard net_cards[NET_CARDS];
int net_nextra, net_cur;
static int net_card0_known;

int net_ncards(void) { return g_net ? 1 + net_nextra : 0; }
int net_card_virtio(int card) { return card && card <= net_nextra ? net_cards[card].virtio : net_card0_known ? net_cards[0].virtio : g_net_virtio; }
static int net_mac0_set;   /* -net's ,mac= (card 0) */
static uint8_t net_mac0[6];
void net_card_mac(int card, uint8_t mac[6])
{
    static const uint8_t base[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    if (card == 0 && net_mac0_set) { memcpy(mac, net_mac0, 6); return; }   /* an explicit mac= wins, also on an internal card */
    if (card > 0 && card <= net_nextra && card < NET_CARDS && net_cards[card].has_mac) { memcpy(mac, net_cards[card].mac, 6); return; }
    if (inet_on(card) || bridge_on(card)) { inet_card_mac(card, mac); return; }   /* its own, not card N's of every VM (on a LAN too) */
    memcpy(mac, base, 6);
    mac[5] = (uint8_t)(base[5] + card);
}
/* "XX:XX:XX:XX:XX:XX" (N bytes of text, hex either case): a unicast
 * address that is not all zero. 1 = taken. */
static int net_mac_parse(const char *p, size_t n, uint8_t mac[6])
{
    if (n != 17) return 0;
    for (int i = 0; i < 6; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = p[i * 3 + k];
            unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) :
                         c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;
            if (d > 15) return 0;
            v = v << 4 | d;
        }
        if (i < 5 && p[i * 3 + 2] != ':') return 0;
        mac[i] = (uint8_t)v;
    }
    if (mac[0] & 1) return 0;   /* multicast */
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
}
void net_select(int card)
{
    if (!net_nextra) return;              /* one card: nothing to switch */
    if (!net_card0_known) {               /* card 0's settings as -net and -profile left them */
        net_cards[0].virtio = g_net_virtio; net_cards[0].nohost = g_net_nohost; net_cards[0].restrict_ = g_net_restrict;
        net_card0_known = 1;
    }
    if (card < 0 || card > net_nextra) card = 0;
    net_cur = card;
    nu_cur = nu_all[card];
    g_net_base = 0x0A000200u + ((uint32_t)card << 8);
    g_net_virtio = net_cards[card].virtio; g_net_nohost = net_cards[card].nohost; g_net_restrict = net_cards[card].restrict_;
    vnet_select(card);
}

/* ---------------------------------------------------------- tables */
static uint32_t nu_hash3(uint32_t ip, uint16_t a, uint16_t b)
{
    uint32_t h = ip * 0x9E3779B1u ^ ((uint32_t)a << 16 | b) * 0x85EBCA77u;
    return h ^ h >> 15;
}
/* An IPv6 connection's two addresses, folded (its rip, for the hash) */
static uint32_t nu6_fold(const uint8_t r[16], const uint8_t g[16])
{
    uint32_t h = 6;
    for (int i = 0; i < 16; i += 4) h = (h ^ nu_get32(r + i)) * 0x9E3779B1u ^ nu_get32(g + i);
    return h;
}
static const uint8_t nu6_zero[16];
#define NU_TCP_H(c) nu_hash3((c)->rip, (c)->gport, (c)->rport)
#define NU_UDP_H(u) nu_hash3((u)->kind ? nu6_fold(nu6_zero, (u)->gip6) ^ (uint32_t)(u)->kind : 0, (u)->gport, 0)
/* hnext is the first member of both record kinds, `used` the second */
typedef char nu_layout_check[offsetof(NuTcp, used) == sizeof(void *) && offsetof(NuUdp, used) == sizeof(void *) ? 1 : -1];
static int nu_rec_used(void *r) { return *(int *)((char *)r + sizeof(void *)); }
static void **nu_hnext(void *r) { return (void **)r; }
static void nu_hash_add(NuPool *p, void *r, uint32_t h)
{
    void **b = &p->hash[h & (p->hn - 1)];
    *nu_hnext(r) = *b; *b = r;
}
static void nu_hash_del(NuPool *p, void *r, uint32_t h)
{
    for (void **b = &p->hash[h & (p->hn - 1)]; *b; b = nu_hnext(*b))
        if (*b == r) { *b = *nu_hnext(r); return; }
}
/* Room for one more live record: bigger hash table, bigger index. 0 = no memory. */
static int nu_pool_grow(NuPool *p, int tcp)
{
    if (p->live + 1 > p->hn) {   /* keep chains short: at most one record per bucket on average */
        uint32_t hn = p->hn ? p->hn * 2 : 256;
        void **nh = (void **)calloc(hn, sizeof *nh);
        if (!nh) return 0;
        void **old = p->hash; uint32_t on = p->hn;
        p->hash = nh; p->hn = hn;
        for (uint32_t i = 0; i < on; i++)
            for (void *r = old[i], *nx; r; r = nx) {
                nx = *nu_hnext(r);
                nu_hash_add(p, r, tcp ? NU_TCP_H((NuTcp *)r) : NU_UDP_H((NuUdp *)r));
            }
        free(old);
    }
    return 1;
}
/* A free record (zeroed, socket -1), new or reused. NULL = no memory. */
static void *nu_pool_take(NuPool *p, size_t sz, int tcp)
{
    if (!nu_pool_grow(p, tcp)) return NULL;
    void *r = NULL;
    if (p->live < p->n)   /* a closed one to reuse (not one the sender still holds) */
        for (uint32_t i = 0; i < p->n && !r; i++)
            if (!nu_rec_used(p->rec[i]) && !(tcp && ((NuTcp *)p->rec[i])->sbusy)) r = p->rec[i];
    if (!r) {
        if (p->n == p->cap) {
            uint32_t cap = p->cap ? p->cap * 2 : 64;
            void **nr = (void **)realloc(p->rec, cap * sizeof *nr);
            if (!nr) return NULL;
            p->rec = nr; p->cap = cap;
        }
        if (!(r = malloc(sz))) return NULL;
        p->rec[p->n++] = r;
    }
    memset(r, 0, sz);
    return r;
}
/* Can a ring of capacity `cap` grow to `to` within the budget? */
static int nu_budget_ok(uint32_t cap, uint32_t to) { return nu.buf_bytes - cap + to <= NU_BUF_BUDGET; }
/* Make the ring's capacity at least `want` (NU_BUF_MIN, doubled as needed,
 * at most `max`), within the budget. Returns the capacity now; 0 = none.
 * keep: the old buffer is still being read (by the sender): hand it over in
 * *keep instead of freeing it; it stays counted in the budget until the
 * keeper frees it. */
static uint32_t nu_ring_reserve(NuRing *r, uint32_t want, uint32_t max, uint8_t **keep)
{
    if (want > max) want = max;
    if (r->cap >= want) return r->cap;
    uint32_t cap = r->cap ? r->cap : NU_BUF_MIN;
    while (cap < want) cap *= 2;
    if (cap > max) cap = max;
    if (cap <= r->cap) return r->cap;
    uint64_t grow = keep ? cap : cap - r->cap;   /* what the budget gains */
    if (nu.buf_bytes + grow > NU_BUF_BUDGET) {
        if (!nu.budget_warned++) fprintf(stderr, "net: %u MB of connection buffers in use; slowing connections down\n",
                                         (unsigned)(NU_BUF_BUDGET >> 20));
        return r->cap;
    }
    uint8_t *np = (uint8_t *)malloc(cap);
    if (!np) return r->cap;
    for (uint32_t i = 0; i < r->n; ) {   /* the old contents, from the front */
        uint32_t p = (r->head + i) % r->cap, k = r->cap - p < r->n - i ? r->cap - p : r->n - i;
        memcpy(np + i, r->p + p, k);
        i += k;
    }
    if (keep) *keep = r->p; else free(r->p);
    nu.buf_bytes += grow;
    r->p = np; r->cap = cap; r->head = 0;
    return cap;
}
/* Append n bytes (n <= cap - r->n). */
static void nu_ring_put(NuRing *r, const uint8_t *d, uint32_t n)
{
    for (uint32_t i = 0, p = (r->head + r->n) % (r->cap ? r->cap : 1); i < n; ) {
        uint32_t k = r->cap - p < n - i ? r->cap - p : n - i;
        memcpy(r->p + p, d + i, k);
        i += k; p = (p + k) % r->cap;
    }
    r->n += n;
}
/* Copy n bytes starting `at` bytes after the head (at + n <= r->n). */
static void nu_ring_get(const NuRing *r, uint32_t at, uint8_t *d, uint32_t n)
{
    for (uint32_t i = 0, p = (r->head + at) % (r->cap ? r->cap : 1); i < n; ) {
        uint32_t k = r->cap - p < n - i ? r->cap - p : n - i;
        memcpy(d + i, r->p + p, k);
        i += k; p = (p + k) % r->cap;
    }
}
/* Drop n bytes from the head (n <= r->n). */
static void nu_ring_drop(NuRing *r, uint32_t n)
{
    r->n -= n;
    r->head = r->n ? (r->head + n) % r->cap : 0;   /* empty: from the front again, so the next burst is in one piece */
}
static void nu_ring_free(NuRing *r)
{
    if (r->p) { free(r->p); nu.buf_bytes -= r->cap; }
    memset(r, 0, sizeof *r);
}
#define NU_FOR_UDP(u) for (uint32_t nu_i_ = 0; nu_i_ < nu.udp.n; nu_i_++) \
                          for (NuUdp *u = (NuUdp *)nu.udp.rec[nu_i_]; u; u = NULL)

uint16_t nu_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t nu_get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
void nu_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
void nu_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
/* How long since t: 0 if t is later than now. Clocks read on different
 * threads can disagree by microseconds (seen on a VM's CLOCK_MONOTONIC),
 * and the sender stamps t_active on its own thread. */
static uint64_t nu_age(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }
static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
/* The card itself (a test may put its own in) */
#ifndef NET_CARD_DELIVER
#define NET_CARD_DELIVER(f, n) (g_net_virtio ? vnet_receive((f), (n)) : e1k_receive((f), (n)))
#define NET_CARD_SPACE(k)      (g_net_virtio ? vnet_rx_room(k) : e1k_rx_room(k))
#endif
static int net_card_deliver(const uint8_t *f, uint32_t n)
{
    int r = NET_CARD_DELIVER(f, n);
    if (r) ncap_frame(f, n);   /* capture= (net_pcap.h): what the guest was given */
    return r;
}
/* A frame for the guest. With rate-in= (net_rate.h) it may wait in the
 * card's queue first: 1 = given to the card or queued, 0 = not (the card
 * is full, or the queue: a TCP segment then goes again later). */
int net_card_receive(const uint8_t *f, uint32_t n)
{
    if (!nr_limited(net_cur, NR_IN)) return net_card_deliver(f, n);
    switch (nr_admit(net_cur, NR_IN, f, n, vnet_rx_gso)) {
    case NR_PASS:
        if (net_card_deliver(f, n)) return 1;
        nr_refund(net_cur, NR_IN, n);
        return 0;
    case NR_QUEUED: return 1;
    default: return 0;
    }
}
/* Room for `frames` now; with rate-in=, also nothing waiting and credit
 * left, so the NAT leaves the host's data in its sockets meanwhile. */
int net_card_room(uint32_t frames)
{
    if (nr_limited(net_cur, NR_IN) && !nr_clear(net_cur, NR_IN)) return 0;
    return NET_CARD_SPACE(frames);
}
/* The rate queues' frames that may go now (net_rate.h), from net_poll():
 * to the guest while the card has room, then from the guest to the backend. */
static void net_backend_tx_now(const uint8_t *f, uint32_t len);
static uint8_t nr_buf[NR_FRAME_MAX];
static void net_rate_drain(void)
{
    uint32_t n;
    uint16_t gso;
    if (nr_limited(net_cur, NR_IN))
        for (int k = 0; k < 256 && NET_CARD_SPACE(1) && (n = nr_next(net_cur, NR_IN, nr_buf, &gso)) != 0; k++) {
            uint16_t keep = vnet_rx_gso;
            vnet_rx_gso = gso;   /* the frame's own MSS, as when it was made */
            int r = net_card_deliver(nr_buf, n);
            vnet_rx_gso = keep;
            if (!r) break;
            nr_take(net_cur, NR_IN, n);
        }
    if (nr_limited(net_cur, NR_OUT)) {
        int any = 0;
        for (int k = 0; k < 256 && (n = nr_next(net_cur, NR_OUT, nr_buf, NULL)) != 0; k++) {
            nr_take(net_cur, NR_OUT, n);
            net_backend_tx_now(nr_buf, n);
            any = 1;
        }
        if (any) net_backend_flush();
    }
}
/* The longest frame the card takes for one TCP segment of many MSS (0: one MSS only). */
static uint32_t net_card_tso_max(void) { return g_net_virtio ? vnet_tso_max() : 0; }

/* Ethernet + IPv4 header around nu.fb[34...34+plen), from `src` to the guest; send it. */

#ifndef NU_TO_GUEST                  /* a test may catch the frames instead */

#endif
/* 1 = handed to the card; 0 = not sent (card full, or no guest MAC yet:
 * nothing to address it to; AUD-24: a TCP segment dropped here is not
 * counted as sent, so it goes again instead of waiting for a retransmit) */
static int nu_ip_out(uint32_t src, uint8_t proto, uint32_t plen)
{
    if (!nu.gmac_known) return 0;
    uint8_t *f = nu.fb, *ip = f + 14;
    memcpy(f, nu.gmac, 6); memcpy(f + 6, nu_mac, 6); nu_put16(f + 12, 0x0800);
    ip[0] = 0x45; ip[1] = 0; nu_put16(ip + 2, 20 + plen); nu_put16(ip + 4, nu.ip_id++);
    nu_put16(ip + 6, 0x4000); ip[8] = 64; ip[9] = proto; ip[10] = ip[11] = 0;
    nu_put32(ip + 12, src); nu_put32(ip + 16, NU_GUEST);
    nu_put16(ip + 10, csum_fold(csum_add(0, ip, 20)));
    return NU_TO_GUEST(f, 34 + plen);
}
struct nu_state *nu_selected(void) { return &nu; }
int nu_to_guest(const uint8_t *f, uint32_t n) { return NU_TO_GUEST(f, n); }
static uint32_t nu_pseudo(uint32_t src, uint32_t dst, uint8_t proto, uint32_t len)
{
    return (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto + len;
}
/* UDP datagram (payload already at nu.fb + 42) to the guest */
static int nu_udp_out(uint32_t src, uint16_t sport, uint16_t dport, uint32_t dst, uint32_t n)
{
    uint8_t *u = nu.fb + 34;
    nu_put16(u, sport); nu_put16(u + 2, dport); nu_put16(u + 4, 8 + n); u[6] = u[7] = 0;
    uint16_t c = csum_fold(csum_add(nu_pseudo(src, dst, 17, 8 + n), u, 8 + n));
    nu_put16(u + 6, c ? c : 0xFFFF);
    if (dst != NU_GUEST) {   /* DHCP's broadcast: build by hand with the other destination */
        if (!nu.gmac_known) return 0;
        uint8_t *f = nu.fb, *ip = f + 14;
        memcpy(f, nu.gmac, 6); memcpy(f + 6, nu_mac, 6); nu_put16(f + 12, 0x0800);
        ip[0] = 0x45; ip[1] = 0x10; nu_put16(ip + 2, 28 + n); nu_put16(ip + 4, nu.ip_id++);
        nu_put16(ip + 6, 0); ip[8] = 64; ip[9] = 17; ip[10] = ip[11] = 0;
        nu_put32(ip + 12, src); nu_put32(ip + 16, dst);
        nu_put16(ip + 10, csum_fold(csum_add(0, ip, 20)));
        return net_card_receive(f, 42 + n);
    }
    return nu_ip_out(src, 17, 8 + n);
}

/* ---------------------------------------------------------------- DHCP */
static void nu_dhcp(const uint8_t *b, uint32_t n)
{
    if (n < 240 || b[0] != 1 || nu_get32(b + 236) != 0x63825363u) return;
    int type = 0;
    uint32_t req = 0;
    for (uint32_t i = 240; i < n && b[i] != 255; ) {
        if (b[i] == 0) { i++; continue; }
        if (i + 1 >= n || i + 2 + b[i + 1] > n) break;
        if (b[i] == 53 && b[i + 1] >= 1) type = b[i + 2];
        if (b[i] == 50 && b[i + 1] == 4) req = nu_get32(b + i + 2);
        i += 2u + b[i + 1];
    }
    int reply = type == 1 ? 2 : type == 3 ? (req && req != NU_GUEST ? 6 : 5) : 0;   /* OFFER, ACK or NAK */
    if (!reply) return;
    uint8_t *d = nu.fb + 42;
    memset(d, 0, 300);
    d[0] = 2; d[1] = 1; d[2] = 6;                 /* reply, Ethernet */
    memcpy(d + 4, b + 4, 4);                      /* transaction id */
    memcpy(d + 10, b + 10, 2);                    /* flags */
    if (reply != 6) nu_put32(d + 16, NU_GUEST);   /* your address */
    nu_put32(d + 20, NU_GW);                      /* server */
    memcpy(d + 28, b + 28, 16);                   /* client hardware address */
    nu_put32(d + 236, 0x63825363u);
    uint8_t *o = d + 240;
    *o++ = 53; *o++ = 1; *o++ = (uint8_t)reply;
    *o++ = 54; *o++ = 4; nu_put32(o, NU_GW); o += 4;
    if (reply != 6) {
        *o++ = 51; *o++ = 4; nu_put32(o, 86400); o += 4;          /* lease: a day */
        *o++ = 1; *o++ = 4; nu_put32(o, 0xFFFFFF00u); o += 4;     /* netmask */
        *o++ = 3; *o++ = 4; nu_put32(o, NU_GW); o += 4;           /* router */
        *o++ = 6; *o++ = 4; nu_put32(o, NU_DNS); o += 4;          /* DNS */
        *o++ = 28; *o++ = 4; nu_put32(o, NU_NET | 0xFF); o += 4;  /* broadcast */
    }
    *o++ = 255;
    uint32_t len = (uint32_t)(o - d) < 300 ? 300 : (uint32_t)(o - d);
    nu_udp_out(NU_GW, 67, 68, 0xFFFFFFFFu, len);
}

/* ---------------------------------------------------------------- UDP */
/* Where a guest datagram or connection to dst:*port goes on the host;
 * *port may change (a redirect). */
static uint32_t nu_host_addr(uint32_t dst, uint16_t *port, int *ok)
{
    *ok = 1;
    if (ndc_redirect(dst, port)) return 0x7F000001u;   /* redirect= (net_dnsctl.h): the owner's port, in every mode */
    if (nu_net_blocks(dst)) { *ok = 0; return dst; }   /* no host access, restrict=internet (net_nohost.h) */
    if (dst == NU_GW) return 0x7F000001u;
    if (dst == NU_DNS) { *ok = *port == 53 && nu.dns; return nu.dns; }
    if ((dst & 0xFFFFFF00u) == NU_NET || (dst >> 24) == 127 || (dst >> 28) >= 14 || !dst) *ok = 0;
    return dst;
}
static void nu_udp_close(NuUdp *u)
{
    host_sock_close(u->s);
    nu_hash_del(&nu.udp, u, NU_UDP_H(u));
    u->used = 0; u->s = -1; nu.udp.live--;
}
/* At the UDP cap: close the socket quiet for longest. A guest's flow that
 * comes back later gets a new socket (a new host port; for UDP that is
 * what a home router's NAT does too). */
static void nu_udp_evict(void)
{
    NuUdp *old = NULL;
    NU_FOR_UDP(u)
        if (u->used && (!old || u->t_active < old->t_active)) old = u;
    if (!old) return;
    nu.udp_evicted++;
    if (!nu.udp_cap_warned++)
        fprintf(stderr, "net: the guest has %u UDP sockets open, the most it may; closing the quietest for new ones\n",
                (unsigned)nu.udp_max);
    nu_udp_close(old);
}
static NuUdp *nu_udp_find(int kind, const uint8_t *gip6, uint16_t gport)
{
    if (!nu.udp.hn) return NULL;
    uint32_t h = nu_hash3(kind ? nu6_fold(nu6_zero, gip6) ^ (uint32_t)kind : 0, gport, 0);
    for (NuUdp *u = (NuUdp *)nu.udp.hash[h & (nu.udp.hn - 1)]; u; u = u->hnext)
        if (u->gport == gport && u->kind == kind && (!kind || !memcmp(u->gip6, gip6, 16))) return u;
    return NULL;
}
/* The flow's socket, made when it is new (within the cap and the shared
 * descriptor budget: the longest-quiet one goes). NULL = none: the
 * datagram is lost. */
static NuUdp *nu_udp_get(int kind, const uint8_t *gip6, uint16_t sport)
{
    NuUdp *s = nu_udp_find(kind, gip6, sport);
    if (s) return s;
    if (nu.udp.live >= nu.udp_max || (nu.udp.live && !fd_budget_room(1))) nu_udp_evict();
    if (!fd_budget_room(1)) { nu.budget_refused++; return NULL; }   /* none of ours to give back */
    intptr_t h = kind == NU_UDP6 ? host_udp_open6() : host_udp_open();
    if (h == -1) return NULL;   /* the host has no socket for us */
    if (!(s = (NuUdp *)nu_pool_take(&nu.udp, sizeof *s, 0))) { host_sock_close(h); return NULL; }
    s->used = 1; s->s = h; s->gport = sport; s->kind = kind;
    if (kind) memcpy(s->gip6, gip6, 16);
    nu_hash_add(&nu.udp, s, NU_UDP_H(s));
    nu.udp.live++;
    return s;
}
static void nu_udp_in(uint32_t dst, const uint8_t *u, uint32_t n)
{
    uint16_t sport = nu_get16(u), dport = nu_get16(u + 2), ul = nu_get16(u + 4);
    if (ul < 8 || ul > n) return;
    if (dport == 67) { nu_dhcp(u + 8, ul - 8u); return; }
    uint32_t k;   /* the NAT's own DNS answers: restrict=isolated, DNS control (net_dnsctl.h) */
    if (dst == NU_DNS && dport == 53 && ndc_udp_query(sport, u + 8, ul - 8u, nu.fb + 42, 1472, &k, g_net_restrict == NET_RESTRICT_ISOLATED)) {
        if (k) nu_udp_out(NU_DNS, 53, sport, NU_GUEST, k);
        return;
    }
    int ok;
    uint32_t hip = nu_host_addr(dst, &dport, &ok);
    if (!ok) return;
    NuUdp *s = nu_udp_get(NU_UDP4, NULL, sport);
    if (!s) return;
    s->t_active = host_ns();
    host_sock_sendto(s->s, u + 8, ul - 8u, hip, dport);
}
static void nu6_udp_poll(NuUdp *u);
static void nu_udp_poll(NuUdp *u)
{
    if (u->kind) { nu6_udp_poll(u); return; }
    for (int k = 0; k < 16; k++) {
        if (!net_card_room(2)) return;   /* leave it in the socket until the guest has buffers */
        uint32_t ip; uint16_t port;
        int n = host_sock_recvfrom(u->s, nu.fb + 42, 1472, &ip, &port);
        if (n < 0) return;
        /* the reply's source, as the guest addressed it */
        uint32_t src = ip;
        int dns = ip == nu.dns && port == 53;
        if (!dns && ndc_redirect_from(&src, &port)) {   /* a redirect's host port: from the address the guest wrote to */
            u->t_active = host_ns();
            nu_udp_out(src, port, u->gport, NU_GUEST, (uint32_t)n);
            continue;
        }
        if (!dns && g_net_restrict == NET_RESTRICT_INTERNET && nu_private_addr(ip)) continue;   /* not from the LAN either */
        if (!dns && g_net_restrict >= NET_RESTRICT_HOSTONLY && (ip >> 24) != 127) continue;    /* this host's loopback only */
        if (dns) { src = NU_DNS; if (ndl_on()) ndl_reply(u->gport, nu.fb + 42, (uint32_t)n); }   /* dns-log (net_dnslog.h) */
        else if ((ip >> 24) == 127) src = NU_GW;
        u->t_active = host_ns();
        nu_udp_out(src, port, u->gport, NU_GUEST, (uint32_t)n);
    }
}

/* ---------------------------------------------------------------- UDP over IPv6 */
static const uint8_t nu6_loop[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
/* Where a guest's IPv6 datagram or connection to dst:*port goes on the
 * host: 6 = hip6 (an AF_INET6 socket), 4 = *hip4 (the resolver, for the
 * DNS address), 0 = nowhere (refused). Redirects (redirect=) are IPv4's. */
static int nu6_host_addr(const uint8_t dst[16], uint16_t port, uint8_t hip6[16], uint32_t *hip4)
{
    if (nip6_in_prefix(dst)) {   /* the card's own /64: the gateway and DNS only */
        if (nip6_is(dst, 2) && !nu_net_blocks(NU_GW)) { memcpy(hip6, nu6_loop, 16); return 6; }   /* ,host: this host's ::1 */
        if (nip6_is(dst, 3) && port == 53 && nu.dns && !nu_net_blocks(NU_DNS)) { *hip4 = nu.dns; return 4; }
        return 0;
    }
    if (nu_net_blocks6(dst)) return 0;
    memcpy(hip6, dst, 16);
    return 6;
}
/* UDP datagram (payload already at nu.fb + NIP6_PAY + 8) to the guest */
static int nu6_udp_out(const uint8_t src[16], uint16_t sport, uint16_t dport, const uint8_t dst[16], uint32_t n)
{
    uint8_t *u = nu.fb + NIP6_PAY;
    nu_put16(u, sport); nu_put16(u + 2, dport); nu_put16(u + 4, 8 + n); u[6] = u[7] = 0;
    uint16_t c = csum_fold(csum_add(nip6_pseudo(src, dst, 17, 8 + n), u, 8 + n));
    nu_put16(u + 6, c ? c : 0xFFFF);
    return nip6_out(src, dst, 17, 8 + n);
}
void nu6_udp_in(const Nip6Pkt *k)
{
    const uint8_t *u = k->p;
    if (k->n < 8) return;
    uint16_t sport = nu_get16(u), dport = nu_get16(u + 2), ul = nu_get16(u + 4);
    if (ul < 8 || ul > k->n) return;
    uint32_t alen;   /* the NAT's own DNS answers, as over IPv4 */
    if (nip6_is(k->dst, 3) && dport == 53 &&
        ndc_udp_query(sport, u + 8, ul - 8u, nu.fb + NIP6_PAY + 8, 1500 - 48, &alen, g_net_restrict == NET_RESTRICT_ISOLATED)) {
        uint8_t src[16], dst[16];
        memcpy(src, k->dst, 16); memcpy(dst, k->src, 16);
        if (alen) nu6_udp_out(src, 53, sport, dst, alen);
        return;
    }
    uint8_t hip6[16];
    uint32_t hip4 = 0;
    int fam = nu6_host_addr(k->dst, dport, hip6, &hip4);
    if (!fam) { nip6_unreach(k, 1); return; }   /* refused: the guest hears at once */
    NuUdp *s = nu_udp_get(fam == 6 ? NU_UDP6 : NU_UDP64, k->src, sport);
    if (!s) return;
    s->t_active = host_ns();
    int r = fam == 6 ? host_sock_sendto6(s->s, u + 8, ul - 8u, hip6, dport) : host_sock_sendto(s->s, u + 8, ul - 8u, hip4, dport);
    if (r == -2) nip6_unreach(k, 1);   /* the host has no route there (code 1: a hard error, see nip6_unreach) */
}
static void nu6_udp_poll(NuUdp *u)
{
    for (int k = 0; k < 16; k++) {
        if (!net_card_room(2)) return;
        uint8_t ip6[16], src[16];
        uint16_t port;
        int n;
        if (u->kind == NU_UDP64) {   /* the resolver's answers only, from the DNS address */
            uint32_t ip;
            if ((n = host_sock_recvfrom(u->s, nu.fb + NIP6_PAY + 8, 1500 - 48, &ip, &port)) < 0) return;
            if (ip != nu.dns || port != 53) continue;
            if (ndl_on()) ndl_reply(u->gport, nu.fb + NIP6_PAY + 8, (uint32_t)n);
            nip6_addr(net_cur, 3, src);
        } else {
            if ((n = host_sock_recvfrom6(u->s, nu.fb + NIP6_PAY + 8, 1500 - 48, ip6, &port)) < 0) return;
            int loop = !memcmp(ip6, nu6_loop, 16);
            if (g_net_restrict >= NET_RESTRICT_HOSTONLY && !loop) continue;            /* this host's loopback only */
            if (g_net_restrict == NET_RESTRICT_INTERNET && !loop && nu_private6(ip6)) continue;   /* not from the LAN */
            if (loop) nip6_addr(net_cur, 2, src); else memcpy(src, ip6, 16);
        }
        u->t_active = host_ns();
        nu6_udp_out(src, port, u->gport, u->gip6, (uint32_t)n);
    }
}

/* ---------------------------------------------------------------- TCP */
/* VSLOP_DEBUG=net: the NAT's side of the counters (nst is the card's) */
struct nus_state nus;

#define TH_FIN 0x01
#define TH_RST 0x04
#define TH_PSH 0x08

/* The window we offer the guest, in bytes: what the rx ring can still take,
 * counting the growth the budget allows now. */
uint32_t nu_wnd(const NuTcp *c)
{
    uint32_t cap = c->rx.cap < NU_BUF_MIN ? NU_BUF_MIN : c->rx.cap;
    if (c->ws_ok && cap < NU_RXMAX && nu_budget_ok(c->rx.cap, NU_RXMAX)) cap = NU_RXMAX;
    uint32_t w = cap > c->rx.n ? cap - c->rx.n : 0, top = 65535u << (c->ws_ok ? NU_WS : 0);
    return w > top ? top : w;
}
/* How big the tx ring should be: grown while the guest's window is at least
 * as big as the ring and the ring is full. */
static uint32_t nu_tx_want(const NuTcp *c)
{
    if (!c->tx.cap) return NU_BUF_MIN;
    if (c->tx.n < c->tx.cap || c->gwnd < c->tx.cap || c->tx.cap >= NU_TXMAX) return c->tx.cap;
    return c->tx.cap * 2 > NU_TXMAX ? NU_TXMAX : c->tx.cap * 2;
}

/* A segment to the guest: `n` bytes of data from the tx ring at offset `at`
 * (from snd_una), sequence number `seq`. 1 = handed to the card. */
static int nu_tcp_send(NuTcp *c, uint8_t flags, uint32_t seq, uint32_t at, uint32_t n)
{
    uint8_t *t = nu.fb + (c->v6 ? NIP6_PAY : 34);
    uint32_t hl = (flags & TH_SYN) ? (c->ws_ok ? 28 : 24) : 20;
    nu_put16(t, c->rport); nu_put16(t + 2, c->gport);
    nu_put32(t + 4, seq); nu_put32(t + 8, (flags & TH_ACK) ? c->rcv_nxt : 0);
    t[12] = (uint8_t)((hl / 4) << 4); t[13] = flags;
    uint32_t w = (flags & TH_RST) ? 0 : nu_wnd(c);
    /* a SYN's window is never scaled (RFC 7323) */
    uint32_t wf = (flags & TH_SYN) ? (w > 65535 ? 65535 : w) : w >> (c->ws_ok ? NU_WS : 0);
    nu_put16(t + 14, wf); t[16] = t[17] = 0; t[18] = t[19] = 0;
    if (flags & TH_SYN) {
        t[20] = 2; t[21] = 4; nu_put16(t + 22, c->v6 ? NIP6_MSS : NU_MSS);          /* our MSS */
        if (c->ws_ok) { t[24] = 1; t[25] = 3; t[26] = 3; t[27] = (uint8_t)NU_WS; }   /* window scale */
    }
    if (n) nu_ring_get(&c->tx, at, t + hl, n);   /* data, from the ring */
    uint32_t ps = c->v6 ? nip6_pseudo(c->rip6, c->gip6, 6, hl + n) : nu_pseudo(c->rip, NU_GUEST, 6, hl + n);
    nu_put16(t + 16, csum_fold(csum_add(ps, t, hl + n)));
    if (!(c->v6 ? nip6_out(c->rip6, c->gip6, 6, hl + n) : nu_ip_out(c->rip, 6, hl + n))) return 0;
    c->wnd_told = w;
    if (flags & TH_ACK) c->ack_due = 0;
    return 1;
}
/* The remote end of a guest's segment, as it addressed it: IPv4 ip, or
 * IPv6 ip6 with the guest's own address g6 (net_ip6.h). */
typedef struct { int v6; uint32_t ip; const uint8_t *ip6, *g6; } NuEnd;
/* A reply to a segment with no connection: RST, from e's address. */
static void nu_tcp_rst(const NuEnd *e, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, int with_ack)
{
    NuTcp t;
    memset(&t, 0, sizeof t);
    t.rip = e->ip; t.rport = sport; t.gport = dport; t.rcv_nxt = ack;
    if (e->v6) { t.v6 = 1; memcpy(t.rip6, e->ip6, 16); memcpy(t.gip6, e->g6, 16); }
    nu_tcp_send(&t, (uint8_t)(TH_RST | (with_ack ? TH_ACK : 0)), seq, 0, 0);
}
/* When the next pass over the host sockets is due (net_user.h t_wake):
 * no later than `at`. Device lock held. */
static void nu_wake_by(uint64_t at)
{
    if (!nu.t_wake || at < nu.t_wake) nu.t_wake = at;
}
/* The platform's way to wake CPU 0 when it watches the NAT's sockets
 * (net_watch_set(): set once before the first NAT starts, then only read);
 * net_watch_lost_: a socket it could not watch (ATOM_XCHG, ATOM_LOAD). */
static void (*net_wake_fn)(void);
static atom_t net_watch_lost_;
void net_watch_set(void (*wake)(void)) { net_wake_fn = wake; }
void net_watch_lost(void) { ATOM_XCHG(&net_watch_lost_, 1); }

/* Passes over the host sockets for what the network sent (net_user.h
 * NU_POLL_GAP, NU_POLL_BURST). Before 2026-12-26 a pass came at most every
 * NU_POLL_GAP: in a request-reply exchange the reply waited up to one gap
 * for its pass (vslbench64 net_udp_rtt ~1 ms on WHP). Now a token bucket:
 * credit in ns, NU_POLL_GAP of it per pass, up to NU_POLL_BURST passes'
 * worth. Two of them, the same size: the watching thread's (its kicks of
 * CPU 0) and CPU 0's (its passes, device lock held), each touched by one
 * thread only. CPU 0's is also spent by the passes the NAT's timers ask
 * for, so a flood plus the timers stays within the rate. */
typedef struct { uint64_t credit, t; int on; } NuPassBucket;
/* 0: a pass taken; else the ns until there is one */
static uint64_t nu_pass_take(NuPassBucket *b, uint64_t now)
{
    const uint64_t cap = NU_POLL_BURST * NU_POLL_GAP;
    /* first use, or the clock went back (only a test's or a fuzz input's
     * clock does: each thread's host_ns() runs forwards): full */
    if (!b->on || now < b->t) { b->on = 1; b->credit = cap; b->t = now; }
    if (now > b->t) {
        uint64_t d = now - b->t;
        b->credit = d >= cap - b->credit ? cap : b->credit + d;
        b->t = now;
    }
    if (b->credit < NU_POLL_GAP) return NU_POLL_GAP - b->credit;
    b->credit -= NU_POLL_GAP;
    return 0;
}
static NuPassBucket nu_kick_bucket;   /* the watching thread's */
static NuPassBucket nu_pass_bucket;   /* CPU 0's (device lock held) */
/* net_news_: the watcher spent a token on news, a pass is owed (it needs
 * one of CPU 0's too); net_news_paid_: news the guest paid for (below),
 * a pass without a token; net_guest_turn_: the guest sent a frame since
 * the watcher last looked, so the next news is its reply. Flags between
 * the watcher and CPU 0 (ATOM_XCHG, ATOM_LOAD). */
static atom_t net_news_, net_news_paid_, net_guest_turn_;
/* CPU 0 found its bucket empty: when it has a token again (host_ns();
 * 0 = it had one), so net_next_at() never asks for a wake before that
 * (no spinning on a timer due, should one ever find it empty); and when
 * news it could not take yet gets that token (0 = none waits). Written
 * by CPU 0, read without the lock (aligned 64-bit: a stale value moves
 * one wake by up to one gap). */
static volatile uint64_t net_pass_hold, net_news_at;
/* net_user.h. The guest's frame pays first: a reply to it is the guest's
 * own work (one pass per frame it sent, its CPU's rate), and leaves the
 * bucket to traffic nobody asked for. */
uint64_t net_watch_news(uint64_t now)
{
    if (ATOM_XCHG(&net_guest_turn_, 0)) { ATOM_XCHG(&net_news_paid_, 1); return 0; }
    uint64_t ns = nu_pass_take(&nu_kick_bucket, now);
    if (!ns) ATOM_XCHG(&net_news_, 1);
    return ns;
}

/* The sender's lists (device lock held). A record is on one only while
 * used: nu_tcp_free() takes it off both. */
#define NU_LINK(c, off) ((NuLink *)((char *)(c) + (off)))
static void nu_list_add(NuList *l, NuTcp *c, size_t off)
{
    NuLink *k = NU_LINK(c, off);
    if (k->on) return;
    k->on = 1; k->next = NULL; k->prev = l->tail;
    if (l->tail) NU_LINK(l->tail, off)->next = c; else l->head = c;
    l->tail = c;
}
static void nu_list_del(NuList *l, NuTcp *c, size_t off)
{
    NuLink *k = NU_LINK(c, off);
    if (!k->on) return;
    if (k->prev) NU_LINK(k->prev, off)->next = k->next; else l->head = k->next;
    if (k->next) NU_LINK(k->next, off)->prev = k->prev; else l->tail = k->prev;
    memset(k, 0, sizeof *k);
}
#define nu_sq_add(c) nu_list_add(&nu.sq, (c), offsetof(NuTcp, sq))
#define nu_sq_del(c) nu_list_del(&nu.sq, (c), offsetof(NuTcp, sq))
#define nu_aq_add(c) nu_list_add(&nu.aq, (c), offsetof(NuTcp, aq))
#define nu_aq_del(c) nu_list_del(&nu.aq, (c), offsetof(NuTcp, aq))
/* Close: the record stays (used = 0) for callers that still hold it. If the
 * sender is in send() with it, the socket and the rx ring stay too, for
 * nu_job_done() to close and free: nothing else may touch them meanwhile. */
static void nu_tcp_free(NuTcp *c)
{
    if (!c->used) return;
    nu_sq_del(c); nu_aq_del(c);
    nu_hash_del(&nu.tcp, c, NU_TCP_H(c));
    nu.tcp.live--;
    if (c->state == NU_CONNECTING) nu.tcp_connecting--;
    nu_ring_free(&c->tx);
    if (c->sbusy) {
        nus.busy_close++;
        c->used = 0; c->state = 0;
        return;
    }
    if (c->s != -1) host_sock_close(c->s);
    nu_ring_free(&c->rx);
    memset(c, 0, sizeof *c);
    c->s = -1;
}
NuTcp *nu_tcp_find(uint32_t rip, uint16_t gport, uint16_t rport)
{
    if (!nu.tcp.hn) return NULL;
    for (NuTcp *c = (NuTcp *)nu.tcp.hash[nu_hash3(rip, gport, rport) & (nu.tcp.hn - 1)]; c; c = c->hnext)
        if (c->gport == gport && c->rport == rport && c->rip == rip && !c->v6) return c;
    return NULL;
}
static NuTcp *nu_tcp_find_end(const NuEnd *e, uint16_t gport, uint16_t rport)
{
    if (!e->v6) return nu_tcp_find(e->ip, gport, rport);
    if (!nu.tcp.hn) return NULL;
    for (NuTcp *c = (NuTcp *)nu.tcp.hash[nu_hash3(e->ip, gport, rport) & (nu.tcp.hn - 1)]; c; c = c->hnext)
        if (c->v6 && c->gport == gport && c->rport == rport && !memcmp(c->rip6, e->ip6, 16) && !memcmp(c->gip6, e->g6, 16)) return c;
    return NULL;
}
static void nu_tcp_pend(NuTcp *c);
static void nu_tcp_abort(NuTcp *c)   /* the host side failed: reset the guest's connection */
{
    nu_tcp_send(c, TH_RST | TH_ACK, c->snd_nxt, 0, 0);
    nu_tcp_free(c);
}

/* Send what the guest's window allows; then a FIN once the host side ended
 * and everything before it is out. */
static void nu_tcp_output(NuTcp *c)
{
    if (c->state != NU_OPEN || !c->syn_acked) return;
    uint64_t now = host_ns();
    for (;;) {
        uint32_t inflight = c->snd_nxt - c->snd_una, unsent = c->tx.n - (inflight <= c->tx.n ? inflight : c->tx.n);
        if (c->fin_sent || c->fin_acked) break;
        if (!unsent) {
            if (c->host_eof) {
                if (!nu_tcp_send(c, TH_FIN | TH_ACK, c->snd_nxt, 0, 0)) break;
                if (c->snd_nxt == c->snd_una) c->t_sent = now;
                c->snd_nxt++; c->fin_sent = 1;
                if (seq_lt(c->snd_max, c->snd_nxt)) c->snd_max = c->snd_nxt;
            }
            break;
        }
        uint32_t room = c->gwnd > inflight ? c->gwnd - inflight : 0;
        /* a card that takes TCP whole (virtio-net's GUEST_TSO4) gets up to
         * 64 KB in one frame; the guest sees c->mss-sized segments */
        uint32_t big = c->v6 ? 0 : net_card_tso_max(), seg = big > 54 + c->mss ? big - 54 : c->mss;   /* (IPv6: one MSS a frame) */
        uint32_t n = unsent < seg ? unsent : seg;
        if (n > room) n = room;
        if (!n) break;
        vnet_rx_gso = (uint16_t)(n > c->mss ? c->mss : 0);
        int sent = nu_tcp_send(c, (uint8_t)(TH_ACK | (n == unsent ? TH_PSH : 0)), c->snd_nxt, inflight, n);
        vnet_rx_gso = 0;
        if (!sent) { if (nu.gmac_known) nu.out_blocked = 1; break; }   /* the card is full: retry soon (nu_wake_at()) */
        if (c->snd_nxt == c->snd_una) c->t_sent = now;
        c->snd_nxt += n;
        if (seq_lt(c->snd_max, c->snd_nxt)) c->snd_max = c->snd_nxt;
    }
}
static int net_dbg, net_seen;
static void nu_stat_line(uint64_t now)
{
    static uint64_t last;
    if (!debug_on("net", &net_seen, &net_dbg)) { last = now; return; }
    if (nu_age(now, last) < 1000000000ULL) return;
    double s = last ? (double)(now - last) / 1e9 : 1.0;
    last = now;
    uint32_t open = 0, ws = 0, gwmax = 0, held = 0, full = 0;
    NU_FOR_TCP(c) {
        if (!c->used) continue;
        open++;
        if (c->ws_ok) ws++;
        if (c->gwnd > gwmax) gwmax = c->gwnd;
        if (c->rx.n) held++;
        if (c->sblocked) full++;
    }
#define PER(x) ((double)(x) / s)
#define MBS(x) ((double)(x) / s / 1048576.0)
    fprintf(stderr, "net: from guest %.0f pk/s %.1f MB/s (avg %llu B; TSO %.0f/s, %.0f whole) -> %.0f frames/s"
            " | to guest %.0f/s %.1f MB/s, %.0f refused | exits rd %.0f wr %.0f/s, irqs %.0f/s, tx passes %.0f/s\n",
            PER(nst.pk), MBS(nst.pk_b), (unsigned long long)(nst.pk ? nst.pk_b / nst.pk : 0), PER(nst.tso),
            PER(nst.tso_whole), PER(nst.out), PER(nst.in), MBS(nst.in_b), PER(nst.in_refused), PER(nst.rd),
            PER(nst.wr), PER(nst.irqs), PER(nst.batches));
    fprintf(stderr, "     tcp segs from guest %.0f/s (avg %llu B) | host send %.0f/s %.1f MB/s, %.0f full, avg %.1f us (%s)"
            " | recv %.0f/s %.1f MB/s | conns %u, scaled %u, waiting to send %u (socket full %u), guest window max %u"
            " | closed/grown mid-send %llu/%llu | at the limits: reset %llu, SYNs held %llu\n",
            PER(nus.seg), (unsigned long long)(nus.seg ? nus.seg_b / nus.seg : 0), PER(nus.snd), MBS(nus.snd_b),
            PER(nus.snd_full), nus.snd ? (double)nus.snd_ns / (double)nus.snd / 1000.0 : 0.0,
            nu.sthread ? "sender thread" : "on the vCPU", PER(nus.rcv), MBS(nus.rcv_b), open, ws, held, full, gwmax,
            (unsigned long long)nus.busy_close, (unsigned long long)nus.busy_grow,
            (unsigned long long)nus.evicted, (unsigned long long)nus.slowed);
    if (xst.mmio || xst.io)   /* filled by the Windows layer only */
        fprintf(stderr, "     exits timed: mmio %.0f/s avg %.1f us (device code %.1f us; emulator callbacks %.1f regs + %.1f translate each)"
                " | port io %.0f/s avg %.1f us\n",
                PER(xst.mmio), xst.mmio ? (double)xst.mmio_ns / (double)xst.mmio / 1000.0 : 0.0,
                xst.mmio ? (double)xst.dev_ns / (double)xst.mmio / 1000.0 : 0.0,
                xst.mmio ? (double)xst.cb_reg / (double)xst.mmio : 0.0, xst.mmio ? (double)xst.cb_xlate / (double)xst.mmio : 0.0,
                PER(xst.io), xst.io ? (double)xst.io_ns / (double)xst.io / 1000.0 : 0.0);
    memset(&xst, 0, sizeof xst);
    /* every 5 s: each connection, to see which side a stalled one waits for */
    static uint64_t last_conn;
    if (nu_age(now, last_conn) >= 5000000000ULL) {
        last_conn = now;
        fprintf(stderr, "     buffers %llu KB of %llu MB; connections (guest port > remote, state, to guest: "
                "ring/in flight/unsent, guest window; to host: waiting; flags; idle):\n",
                (unsigned long long)(nu.buf_bytes >> 10), (unsigned long long)(NU_BUF_BUDGET >> 20));
        int k = 0;
        NU_FOR_TCP(c) {
            if (!c->used) continue;
            if (k++ == 16) { fprintf(stderr, "       ... and more\n"); break; }
            uint32_t inflight = c->snd_nxt - c->snd_una;
            fprintf(stderr, "       %u > %u.%u.%u.%u:%u %s%s | %u/%u/%u of %u, wnd %u | %u | %s%s%s%s%s%s%s%s | %.1f s\n",
                    c->gport, c->rip >> 24, (c->rip >> 16) & 255, (c->rip >> 8) & 255, c->rip & 255, c->rport,
                    c->state == NU_OPEN ? "open" : "connecting", c->syn_acked ? "" : " (SYN not acked)",
                    c->tx.n, inflight, c->tx.n > inflight ? c->tx.n - inflight : 0, c->tx.cap, c->gwnd, c->rx.n,
                    c->host_eof ? "host-eof " : "", c->fin_sent ? "fin-sent " : "", c->fin_acked ? "fin-acked " : "",
                    c->guest_fin ? "guest-fin " : "", c->host_shut ? "host-shut " : "", c->sblocked ? "sock-full " : "",
                    c->sbusy ? "sending " : "", c->serr ? "send-error " : "",
                    (double)nu_age(now, c->t_data) / 1e9);
        }
    }
#undef PER
#undef MBS
    memset(&nst, 0, sizeof nst);
    memset(&nus, 0, sizeof nus);
}

/* Read from the host socket into the tx ring, as far as there is room. */
static void nu_tcp_read_host(NuTcp *c)
{
    while (c->state == NU_OPEN && !c->host_eof) {
        if (c->tx.n == c->tx.cap && nu_ring_reserve(&c->tx, nu_tx_want(c), NU_TXMAX, NULL) <= c->tx.n) break;
        uint32_t p = (c->tx.head + c->tx.n) % c->tx.cap, k = c->tx.cap - c->tx.n;
        if (k > c->tx.cap - p) k = c->tx.cap - p;
        int r = host_sock_recv(c->s, c->tx.p + p, (int)k);
        if (r == -1) break;                       /* nothing more for now */
        if (r == -2) { nu_tcp_abort(c); return; }
        if (r == 0) { c->host_eof = 1; break; }
        nus.rcv++; nus.rcv_b += (uint32_t)r;
        c->tx.n += (uint32_t)r;
        c->t_active = c->t_data = host_ns();
    }
}

/* Is the window worth a segment of its own? When the guest was told less
 * than half the ring (it may be waiting) and it has opened by a quarter of
 * the ring since. Its ordinary ACKs carry the window too, so while the
 * guest sends and the sender keeps up this does not come up. */
static int nu_wnd_news(const NuTcp *c)
{
    uint32_t cap = c->rx.cap > NU_BUF_MIN ? c->rx.cap : NU_BUF_MIN;
    return c->wnd_told < cap / 2 && nu_wnd(c) >= c->wnd_told + cap / 4;
}
/* vCPU, lock held: is there someone to wake? */
static void nu_sender_wake(void)
{
    if (nu.sthread && nu.sidle) { nu.sidle = 0; host_event_set(nu.sev); }
}
/* vCPU, lock held: the connection's bytes go to the sender; once there are
 * none left and the guest has sent its FIN, the host socket is half-closed
 * (never while the sender has the connection: it does that itself when it
 * hands back an empty ring). */
static void nu_tcp_queue(NuTcp *c)
{
    if (!c->used || c->state != NU_OPEN || c->serr || c->sbusy) return;
    if (c->rx.n) {
        if (!c->sblocked && !c->sq.on) { nu_sq_add(c); nu_sender_wake(); }
    } else if (c->guest_fin && !c->host_shut) { host_sock_shutdown(c->s); c->host_shut = 1; }
}
/* Sender, lock held: the oldest queued connection, now busy; 0 = none (the
 * sender is then idle until woken). */
int nu_job_take(NuJob *j)
{
    NuTcp *c;
    while ((c = nu.sq.head)) {
        nu_sq_del(c);
        if (!c->used || c->state != NU_OPEN || c->sbusy || c->serr || c->sblocked || !c->rx.n) continue;
        c->sbusy = 1;
        j->c = c; j->s = c->s;
        j->k = c->rx.cap - c->rx.head < c->rx.n ? c->rx.cap - c->rx.head : c->rx.n;
        if (j->k > NU_SEND_MAX) j->k = NU_SEND_MAX;
        j->p = c->rx.p + c->rx.head;
        nu.sidle = 0;
        return 1;
    }
    nu.sidle = 1;
    return 0;
}
/* Sender, NO lock held: only the job's copies are used. */
int nu_job_send(const NuJob *j)
{
    return host_sock_send(j->s, j->p, (int)j->k);
}
/* Sender, lock held: hand the connection back after the send returned r
 * (bytes taken, 0 = socket full, < 0 = failed) in ns. 1 = the vCPU thread
 * has something to tell the guest: kick() it (after dropping the lock). */
int nu_job_done(NuJob *j, int r, uint64_t ns)
{
    NuTcp *c = j->c;
    c->sbusy = 0;
    if (c->rx_old) {   /* rx grew meanwhile: the old buffer is ours to free */
        free(c->rx_old);
        nu.buf_bytes -= c->rx_old_cap;
        c->rx_old = NULL; c->rx_old_cap = 0;
    }
    if (!c->used) {    /* closed meanwhile: nu_tcp_free() left these for us */
        if (c->s != -1) host_sock_close(c->s);
        nu_ring_free(&c->rx);
        memset(c, 0, sizeof *c);
        c->s = -1;
        return 0;
    }
    nus.snd++; nus.snd_ns += ns;
    if (r < 0) { c->serr = 1; nu_aq_add(c); return 1; }
    if (r == 0) {
        nus.snd_full++; c->sblocked = 1;
        /* the socket's "room again" may have come before sblocked was set,
         * and a watching platform hears it once: one pass soon asks again */
        nu_wake_by(host_ns() + NU_POLL_GAP);
        return 0;
    }
    uint32_t k = (uint32_t)r < j->k ? (uint32_t)r : j->k;
    nus.snd_b += k;
    nu_ring_drop(&c->rx, k);
    c->t_active = c->t_data = host_ns();
    if (c->rx.n) nu_sq_add(c);
    else if (c->guest_fin && !c->host_shut) { host_sock_shutdown(c->s); c->host_shut = 1; }
    /* the guest may be waiting for room: it should hear soon */
    if (nu_wnd_news(c)) { c->wupd = 1; nu_aq_add(c); return 1; }
    return 0;
}
/* vCPU, lock held: act on what the sender left in the record. */
static void nu_tcp_attn(NuTcp *c)
{
    if (c->serr) { nu_tcp_abort(c); return; }
    if (c->wupd) {
        c->wupd = 0;
        if (nu_wnd_news(c)) nu_tcp_send(c, TH_ACK, c->snd_nxt, 0, 0);
    }
}
/* vCPU, lock held, no sender thread: work through the queue here. */
static void nu_send_sync(void)
{
    NuJob j;
    while (nu_job_take(&j)) {
        uint64_t t0 = host_ns();
        int r = nu_job_send(&j);
        nu_job_done(&j, r, host_ns() - t0);
        if (j.c->used) { nu_aq_del(j.c); nu_tcp_attn(j.c); }
    }
}
/* The sender thread. Never returns; holds the device lock only between
 * sends. */
static void nu_sender_main(void *arg)
{
    int card = (int)(intptr_t)arg;   /* this sender's NAT (net_user.h "more cards") */
    struct nu_state *me = nu_all[card];
    for (;;) {
        NuJob j;
        LOCK();
        net_select(card);
        int got = nu_job_take(&j);
        UNLOCK();
        if (!got) { host_event_wait(me->sev, 100); continue; }
        uint64_t t0 = host_ns();
        int r = nu_job_send(&j);
        uint64_t ns = host_ns() - t0;
        LOCK();
        net_select(card);
        int tell = nu_job_done(&j, r, ns);
        UNLOCK();
        if (tell) { if (net_wake_fn) net_wake_fn(); else kick(); }
    }
}
static int nu_tcp_done(const NuTcp *c)
{
    return c->guest_fin && c->host_shut && c->fin_acked;
}

/* An initial sequence number for a new connection: from the OS's secure
 * generator (review D10: an LCG seeded by the clock was guessable); the
 * old generator only if that fails. */
static uint32_t nu_iss(void)
{
    uint32_t v;
    if (host_random(&v, sizeof v)) return v;
    nu.iss_seed = nu.iss_seed * 1103515245u + 12345u + (uint32_t)host_ns();
    return nu.iss_seed;
}
/* At the TCP cap: reset the connection quiet for longest, if it has been
 * quiet for NU_EVICT_IDLE_NS. 1 = there is room now. */
static int nu_tcp_evict(void)
{
    NuTcp *old = NULL;
    NU_FOR_TCP(c)
        if (c->used && (!old || c->t_active < old->t_active)) old = c;
    if (!old || nu_age(host_ns(), old->t_active) < NU_EVICT_IDLE_NS) return 0;
    nus.evicted++;
    nu_tcp_abort(old);
    return 1;
}
/* May the guest open one more host connection now? (Review S5, CODING.md
 * 2.5: the guest must not use up the host's sockets, its ephemeral ports
 * or its file descriptors.) Three limits:
 *  - a rate: nu.conn_rate new connections a second, bursts of up to
 *    nu.conn_burst (a token bucket; a page load opens dozens at once)
 *  - connects in progress: at most nu.connecting_max (a scan of closed or
 *    silent addresses would otherwise hold a socket each for 30 s)
 *  - open connections: at most nu.tcp_max; at the cap the one quiet for
 *    longest is reset, if it has been quiet a while (a home router's NAT
 *    table does the same), else the new one is refused.
 * Over the first two the SYN gets no answer (0): the guest's TCP sends it
 * again a second later, so a burst only slows down. Over the third it is
 * reset by the caller (-1 from host_tcp_connect() is the same answer). */
static int nu_tcp_admit(void)
{
    uint64_t now = host_ns(), unit = 1000000000ull;   /* one connection's worth of credit */
    uint64_t full = (uint64_t)nu.conn_burst * unit, dt = nu_age(now, nu.conn_t);
    nu.conn_t = now;
    if (dt > full / (nu.conn_rate ? nu.conn_rate : 1)) nu.conn_credit = full;   /* long enough to fill up */
    else { nu.conn_credit += dt * nu.conn_rate; if (nu.conn_credit > full) nu.conn_credit = full; }
    const char *why = NULL;
    if (nu.conn_credit < unit) why = "rate";
    else if (nu.tcp_connecting >= nu.connecting_max) why = "connecting";
    if (why) {
        nus.slowed++;
        if (!nu.conn_warned++)
            fprintf(stderr, "net: the guest opens connections faster than %u a second or has %u connecting at once; slowing it down\n",
                    (unsigned)nu.conn_rate, (unsigned)nu.connecting_max);
        return 0;
    }
    nu.conn_credit -= unit;
    return 1;
}
static void nu_tcp_in(const NuEnd *e, const uint8_t *t, uint32_t n)
{
    if (n < 20) return;
    uint32_t hl = (uint32_t)(t[12] >> 4) * 4;
    if (hl < 20 || hl > n) return;
    uint16_t sport = nu_get16(t), dport = nu_get16(t + 2);
    uint32_t seq = nu_get32(t + 4), ack = nu_get32(t + 8), len = n - hl;
    uint8_t fl = t[13];
    const uint8_t *data = t + hl;
    NuTcp *c = nu_tcp_find_end(e, sport, dport);
    uint32_t seg_len = len + ((fl & TH_SYN) ? 1 : 0) + ((fl & TH_FIN) ? 1 : 0);
    if (!c) {
        if (fl & TH_RST) return;
        if ((fl & (TH_SYN | TH_ACK)) != TH_SYN) {   /* not a connection we know */
            if (fl & TH_ACK) nu_tcp_rst(e, dport, sport, ack, 0, 0);
            else nu_tcp_rst(e, dport, sport, 0, seq + seg_len, 1);
            return;
        }
        int ok, fam = 4;
        uint16_t hport = dport;
        uint8_t hip6[16];
        uint32_t hip = 0;
        if (e->v6) ok = (fam = nu6_host_addr(e->ip6, hport, hip6, &hip)) != 0;
        else hip = nu_host_addr(e->ip, &hport, &ok);
        if (ok && !nu_tcp_admit()) return;   /* too fast or too many at once: no answer, the guest's TCP asks again */
        /* at the cap, or out of the descriptor budget shared with
         * virtio-fs (fd_budget.h): the quietest goes, if quiet long enough */
        int full = ok && (nu.tcp.live >= nu.tcp_max || !fd_budget_room(1)) && !nu_tcp_evict();
        if (full && nu.tcp.live < nu.tcp_max && !nu.budget_refused++)
            fprintf(stderr, "net: %u connections open and the host descriptor budget (%u, shared with shared folders) "
                    "is used up; refusing new ones while all are busy\n", (unsigned)nu.tcp.live, (unsigned)fd_budget_limit());
        else if (full && nu.tcp.live >= nu.tcp_max && !nu.tcp_cap_warned++)
            fprintf(stderr, "net: the guest has %u connections open, the most it may; refusing new ones while all are busy\n",
                    (unsigned)nu.tcp_max);
        intptr_t h = !ok || full ? -1 : fam == 6 ? host_tcp_connect6(hip6, hport) : host_tcp_connect(hip, hport);
        if (h == -2) ok = 0;   /* IPv6, no route on the host: reset, as a refusal (the guest falls back to IPv4) */
        if (h >= 0 && !(c = (NuTcp *)nu_pool_take(&nu.tcp, sizeof *c, 1))) { host_sock_close(h); h = -1; }
        if (h < 0) {   /* not allowed, or the host has no socket for us */
            static int warned;
            if (ok && !full && !warned++) fprintf(stderr, "net: the host refused a socket (%u connections open); resetting new ones\n",
                                         (unsigned)nu.tcp.live);
            nu_tcp_rst(e, dport, sport, 0, seq + 1, 1);
            return;
        }
        c->used = 1; c->state = NU_CONNECTING; c->s = h;
        c->gport = sport; c->rport = dport; c->rip = e->ip;
        if (e->v6) { c->v6 = 1; memcpy(c->rip6, e->ip6, 16); memcpy(c->gip6, e->g6, 16); }
        nu_hash_add(&nu.tcp, c, NU_TCP_H(c));
        nu.tcp.live++;
        nu.tcp_connecting++;
        c->rcv_nxt = seq + 1;
        c->iss = nu_iss();
        c->snd_una = c->snd_nxt = c->iss;
        c->mss = 536; c->gwnd = nu_get16(t + 14);   /* a SYN's window: not scaled */
        for (uint32_t i = 20; i < hl; ) {   /* the guest's MSS and window scale options */
            if (t[i] == 0) break;
            if (t[i] == 1) { i++; continue; }
            if (i + 1 >= hl || t[i + 1] < 2) break;
            if (t[i] == 2 && t[i + 1] == 4 && i + 4 <= hl) c->mss = nu_get16(t + i + 2);
            if (t[i] == 3 && t[i + 1] == 3 && i + 3 <= hl) { c->ws_ok = 1; c->gws = t[i + 2] > 14 ? 14 : t[i + 2]; }
            i += t[i + 1];
        }
        if (c->mss > (c->v6 ? NIP6_MSS : NU_MSS)) c->mss = c->v6 ? NIP6_MSS : NU_MSS;
        if (c->mss < 64) c->mss = 64;
        c->t_start = c->t_active = c->t_data = host_ns();
        return;   /* the SYN-ACK goes out once the host's connect() completes */
    }
    c->t_active = host_ns();
    if (fl & TH_RST) { nu_tcp_free(c); return; }
    if (c->state == NU_CONNECTING) return;   /* a repeated SYN: still connecting */
    if (fl & TH_SYN) {   /* our SYN-ACK was lost */
        if (!c->syn_acked) { nu_tcp_send(c, TH_SYN | TH_ACK, c->iss, 0, 0); c->t_sent = host_ns(); }
        return;
    }
    if (!(fl & TH_ACK)) return;
    /* acknowledgement of what we sent */
    if (seq_lt(c->snd_una, ack) && seq_le(ack, c->snd_max)) {
        uint32_t k = ack - c->snd_una;
        if (!c->syn_acked) { c->syn_acked = 1; k--; }     /* our SYN */
        if (k > c->tx.n) { c->fin_acked = 1; k = c->tx.n; }   /* our FIN, after all the data */
        nu_ring_drop(&c->tx, k);
        c->snd_una = ack;
        if (seq_lt(c->snd_nxt, ack)) c->snd_nxt = ack;
        c->t_sent = host_ns();
        c->una_moved = 1;
    }
    if (c->syn_acked) c->gwnd = (uint32_t)nu_get16(t + 14) << (c->ws_ok ? c->gws : 0);
    /* the guest's data */
    if (len) { nus.seg++; nus.seg_b += len; }
    if (len || (fl & TH_FIN)) {
        c->ack_due = 1;
        if (seq == c->rcv_nxt && !c->guest_fin) {
            /* into the rx ring, for the sender; what does not fit is not
             * acknowledged and the guest sends it again */
            uint32_t take = len;
            if (take) {
                uint32_t cap;
                if (!c->sbusy) cap = nu_ring_reserve(&c->rx, c->rx.n + take, NU_RXMAX, NULL);
                else if (c->rx_old || c->rx.n + take <= c->rx.cap) cap = c->rx.cap;   /* (grown once during this send already) */
                else {   /* the sender reads the buffer now: a new one, the old one freed when it is
                          * done; straight to the most the window offers, so once is enough */
                    uint32_t old = c->rx.cap;
                    cap = nu_ring_reserve(&c->rx, NU_RXMAX, NU_RXMAX, &c->rx_old);
                    if (c->rx_old) { c->rx_old_cap = old; nus.busy_grow++; }
                }
                uint32_t room = cap - c->rx.n;
                if (take > room) take = room;
                nu_ring_put(&c->rx, data, take);
                c->t_data = c->t_active;
            }
            c->rcv_nxt += take;
            if ((fl & TH_FIN) && take == len) { c->rcv_nxt++; c->guest_fin = 1; }
        }
    }
    nu_tcp_pend(c);
}

/* An IPv6 segment from the guest (net_ip6.c checked the packet). */
void nu6_tcp_in(const Nip6Pkt *k)
{
    NuEnd e = { 1, nu6_fold(k->dst, k->src), k->dst, k->src };
    nu_tcp_in(&e, k->p, k->n);
}

/* The rest of the work for a connection the guest sent to: once per batch
 * of frames, not per frame, so a burst of segments costs one host send()
 * and one ACK. */
static void nu_tcp_finish(NuTcp *c)
{
    nu_tcp_queue(c);
    if (!nu.sthread) { nu_send_sync(); if (!c->used) return; }
    if (c->una_moved) {   /* room in the tx ring: more from the host */
        c->una_moved = 0;
        nu_tcp_read_host(c);
        if (!c->used) return;
    }
    nu_tcp_output(c);                                           /* data carries the ACK, */
    if (c->ack_due) nu_tcp_send(c, TH_ACK, c->snd_nxt, 0, 0);   /* or a bare one */
    if (nu_tcp_done(c)) nu_tcp_free(c);
}
static void nu_tcp_pend(NuTcp *c)
{
    if (c->pend) return;
    if (nu.pend_n == nu.pend_cap) {
        uint32_t cap = nu.pend_cap ? nu.pend_cap * 2 : 64;
        NuTcp **np = (NuTcp **)realloc(nu.pend, cap * sizeof *np);
        if (!np) { nu_tcp_finish(c); return; }   /* no memory: do it now */
        nu.pend = np; nu.pend_cap = cap;
    }
    c->pend = 1;
    nu.pend[nu.pend_n++] = c;
}
/* The guest's batch of frames is over (the card has gone through its
 * transmit ring): finish what those frames started. */
void net_backend_flush(void)
{
    /* a record on the list may have closed (pend is then 0) or closed and
     * been reused by a new connection that put itself on the list again
     * (pend 1, listed twice: the first visit clears it) */
    for (uint32_t i = 0; i < nu.pend_n; i++) {
        NuTcp *c = nu.pend[i];
        if (!c->used || !c->pend) continue;
        c->pend = 0;
        nu_tcp_finish(c);
    }
    nu.pend_n = 0;
}

/* Timers: retransmission after NU_RTO_NS without progress (go back to the
 * oldest unacknowledged byte); give up on connections stuck for long.
 * nu_wake_at() asks for a pass when the next of them is due. */
#define NU_RTO_NS      300000000ULL     /* retransmission (and the SYN-ACK's) */
#define NU_PERSIST_NS  500000000ULL     /* zero-window probe */
#define NU_OPEN_MAX_NS 30000000000ULL   /* connect, or the guest's ACK of our SYN-ACK */
#define NU_LINGER_NS   60000000000ULL   /* one side closed and nothing heard */
#define NU_BUF_IDLE_NS 1000000000ULL    /* an empty buffer given back */
#define NU_UDP_IDLE_NS 60000000000ULL   /* a UDP flow closed */
#define NU_RETRY_NS    1000000ULL       /* the card had no room: try again */
static void nu_tcp_timers(NuTcp *c, uint64_t now)
{
    if (c->state == NU_CONNECTING) {
        if (nu_age(now, c->t_start) > NU_OPEN_MAX_NS) nu_tcp_abort(c);
        return;
    }
    if (!c->syn_acked) {
        if (nu_age(now, c->t_sent) > NU_RTO_NS) { nu_tcp_send(c, TH_SYN | TH_ACK, c->iss, 0, 0); c->t_sent = now; }
        if (nu_age(now, c->t_start) > NU_OPEN_MAX_NS) nu_tcp_abort(c);
        return;
    }
    if (c->snd_nxt != c->snd_una && nu_age(now, c->t_sent) > NU_RTO_NS) {
        c->snd_nxt = c->snd_una;
        c->fin_sent = 0;
        c->t_sent = now;
        /* the resend goes now: net_poll_one()'s output came before the
         * timers, and with nothing in flight any more and the window
         * open, nu_wake_at() asked for no pass after this one - the
         * connection waited for good (lost segments, then a window
         * smaller than what was in flight: virtio-net with doorbells,
         * 2026-12-28; tests/test_nat_persist.sh) */
        if (!c->gwnd) nu_tcp_send(c, TH_ACK, c->snd_nxt, 0, 0);
        else nu_tcp_output(c);
    }
    /* Persist (RFC 1122 4.2.2.17): data waits, the guest's window is 0 and
     * nothing is in flight. Its window update is one segment that nobody
     * repeats; lost, or never sent, the connection waited for good (a
     * Windows guest's download, 2026-12-17). So every 0.5 s one byte goes
     * past the window: the guest drops it and answers with its window, or
     * takes it once there is room again. tests/test_nat_persist.sh */
    if (!c->gwnd && c->snd_nxt == c->snd_una && !c->fin_sent && c->tx.n &&
        nu_age(now, c->t_sent) > NU_PERSIST_NS) {
        if (nu_tcp_send(c, TH_ACK, c->snd_nxt, 0, 1)) {
            c->snd_nxt++;
            if (seq_lt(c->snd_max, c->snd_nxt)) c->snd_max = c->snd_nxt;
        }
        c->t_sent = now;
    }
    /* both sides closed, or the guest went quiet with one side closed */
    if ((c->guest_fin || c->host_eof) && nu_age(now, c->t_active) > NU_LINGER_NS) nu_tcp_abort(c);
}
/* After a pass at `now`: when the next one is due (0: nothing waits). The
 * deadlines are the ones nu_tcp_timers() and net_poll_one() test against
 * ("more than T after t": t + T + 1); never sooner than NU_POLL_GAP. */
static uint64_t nu_wake_at(uint64_t now)
{
    uint64_t at = 0;
#define NU_AT(t) do { uint64_t t_ = (t); if (!at || t_ < at) at = t_; } while (0)
    if (nu.out_blocked || (!net_card_room(2) && (nu.udp.live || (!nu.ping_off && host_ping_busy()))))
        NU_AT(now + NU_RETRY_NS);   /* what waits for the card: the guest may not say when it has room */
    nu.out_blocked = 0;
    NU_FOR_TCP(c) {
        if (!c->used) continue;
        if (c->state == NU_CONNECTING) { NU_AT(c->t_start + NU_OPEN_MAX_NS + 1); continue; }
        if (!c->syn_acked) { NU_AT(c->t_sent + NU_RTO_NS + 1); NU_AT(c->t_start + NU_OPEN_MAX_NS + 1); continue; }
        if (c->snd_nxt != c->snd_una) NU_AT(c->t_sent + NU_RTO_NS + 1);
        if (!c->gwnd && !c->fin_sent && c->tx.n) NU_AT(c->t_sent + NU_PERSIST_NS + 1);
        if (c->guest_fin || c->host_eof) NU_AT(c->t_active + NU_LINGER_NS + 1);
        if ((c->tx.p && !c->tx.n) || (c->rx.p && !c->rx.n && !c->sbusy)) NU_AT(c->t_data + NU_BUF_IDLE_NS + 1);
    }
    NU_FOR_UDP(u) if (u->used) NU_AT(u->t_active + NU_UDP_IDLE_NS + 1);
#undef NU_AT
    return at && at < now + NU_POLL_GAP ? now + NU_POLL_GAP : at;
}

/* ---------------------------------------------------------------- input */
static void nu_arp(const uint8_t *a, uint32_t n)
{
    if (n < 28 || nu_get16(a) != 1 || nu_get16(a + 2) != 0x0800 || nu_get16(a + 6) != 1) return;
    uint32_t sip = nu_get32(a + 14), tip = nu_get32(a + 24);
    if ((tip != NU_GW && tip != NU_DNS) || !sip) return;
    uint8_t *f = nu.fb, *r = f + 14;
    memcpy(f, a + 8, 6); memcpy(f + 6, nu_mac, 6); nu_put16(f + 12, 0x0806);
    nu_put16(r, 1); nu_put16(r + 2, 0x0800); r[4] = 6; r[5] = 4; nu_put16(r + 6, 2);
    memcpy(r + 8, nu_mac, 6); nu_put32(r + 14, tip);
    memcpy(r + 18, a + 8, 6); nu_put32(r + 24, sip);
    net_card_receive(f, 42);
}
static void nu_icmp(uint32_t dst, const uint8_t *p, uint32_t n)
{
    if (n < 8 || p[0] != 8 || n > 1472) return;   /* echo requests only */
    if (dst != NU_GW && dst != NU_DNS) {          /* to the outside: the host pings it */
        if ((dst & 0xFFFFFF00u) != NU_NET && !nu_net_blocks(dst) && !nu.ping_off && host_ping_send(dst, p, (int)n) < 0 && !nu.ping_off++)
            fprintf(stderr, "vslop: ping to the outside is not available on this host\n");
        return;
    }
    uint8_t *r = nu.fb + 34;
    memcpy(r, p, n);
    r[0] = 0; r[2] = r[3] = 0;
    nu_put16(r + 2, csum_fold(csum_add(0, r, n)));
    nu_ip_out(dst, 1, n);
}

/* The card may hand over a TSO packet unsegmented: TCP from the guest ends
 * here, so one 64 KB segment is as good as 45 small ones, and cheaper. Its
 * TCP checksum is not filled in (nothing here checks checksums). */
int net_backend_whole_tso(void) { return !inet_on(net_cur) && !bridge_on(net_cur); }   /* an internal network or a bridge carries real frames */

/* A frame the guest sent; with rate-out= (net_rate.h) it may wait first. */
void net_backend_tx(const uint8_t *f, uint32_t len)
{
    if (nr_limited(net_cur, NR_OUT) && nr_admit(net_cur, NR_OUT, f, len, 0) != NR_PASS) return;   /* queued or dropped */
    net_backend_tx_now(f, len);
}
static void net_backend_tx_now(const uint8_t *f, uint32_t len)
{
    if (inet_on(net_cur)) { ncap_frame(f, len); inet_tx(net_cur, f, len); return; }   /* net_inet.h */
    if (bridge_on(net_cur)) { bridge_tx(net_cur, f, len); return; }   /* net_bridge.h (it captures) */
    if (!nu.ready || len < 14) return;
    nu.guest_sent = 1;    /* a pass now: what the frame changed may need one (net_poll_one()) */
    ATOM_XCHG(&net_guest_turn_, 1);   /* and its reply's pass is on the guest (net_watch_news()) */
    ncap_frame(f, len);   /* capture= (net_pcap.h): every frame the guest sent */
    if (!(f[6] & 1)) { memcpy(nu.gmac, f + 6, 6); nu.gmac_known = 1; }
    uint16_t type = nu_get16(f + 12);
    if (type == 0x0806) { nu_arp(f + 14, len - 14); return; }
    if (type == 0x86DD) { nip6_rx(f, len); return; }   /* net_ip6.h */
    if (type != 0x0800 || len < 34) return;   /* IPv4 only */
    const uint8_t *ip = f + 14;
    uint32_t ihl = (uint32_t)(ip[0] & 15) * 4, tl = nu_get16(ip + 2);
    if ((ip[0] >> 4) != 4 || ihl < 20 || tl < ihl || tl > len - 14) return;
    if (nu_get16(ip + 6) & 0x3FFF) return;    /* a fragment */
    uint32_t src = nu_get32(ip + 12), dst = nu_get32(ip + 16);
    const uint8_t *p = ip + ihl;
    uint32_t n = tl - ihl;
    /* Only from the address the NAT gave the guest (AUD-24); 0.0.0.0 only
     * for DHCP, before it has one. Replies go to that address anyway; a
     * guest with another address reaches nothing, as TCP always did. */
    switch (ip[9]) {
    case 1: if (src == NU_GUEST) nu_icmp(dst, p, n); break;
    case 6: if (src == NU_GUEST) { NuEnd e = { 0, dst, NULL, NULL }; nu_tcp_in(&e, p, n); } break;
    case 17: if (n >= 8 && (src == NU_GUEST || (!src && nu_get16(p + 2) == 67))) nu_udp_in(dst, p, n); break;
    }
}

/* Socket work, from machine_poll() (net_user.h NU_POLL_GAP). When CPU 0
 * last took a token for a pass (host_ns()): a platform that does not
 * watch the sockets gets one every NU_POLL_GAP, on whatever exit comes. */
static uint64_t net_polled_at;
/* Whether this call looks at every NAT's host sockets for the network:
 * news the guest paid for; else news, a NAT timer due, or (sockets not
 * watched) the gap gone by - each for a token. A watched platform gets
 * no pass on other exits: its watcher, the timers and the guest's frames
 * say when one is needed. A timer is never kept waiting: each pass sets
 * the timers no sooner than NU_POLL_GAP after it (nu_wake_at()), and by
 * then the bucket has a token again. */
static int net_pass_due(uint64_t now)
{
    if (now < net_polled_at) net_polled_at = net_pass_hold = net_news_at = 0;   /* a test's clock went back */
    if (ATOM_XCHG(&net_news_paid_, 0)) { ATOM_XCHG(&net_news_, 0); net_news_at = 0; return 1; }   /* it reads all news */
    int watched = net_wake_fn && !ATOM_LOAD(&net_watch_lost_), news = ATOM_LOAD(&net_news_) != 0;
    uint64_t at = 0;
    for (int i = 0; i <= net_nextra && i < NET_CARDS; i++) {
        uint64_t t = nu_all[i]->t_wake;
        if (t && (!at || t < at)) at = t;
    }
    if (!news && !(at && now >= at) && (watched || nu_age(now, net_polled_at) < NU_POLL_GAP)) return 0;
    uint64_t ns = nu_pass_take(&nu_pass_bucket, now);
    if (ns) {   /* the platform's timer comes back then (net_next_at()) */
        net_pass_hold = now + ns;
        if (news) net_news_at = now + ns;
        return 0;
    }
    ATOM_XCHG(&net_news_, 0);
    net_news_at = net_pass_hold = 0;
    net_polled_at = now;
    return 1;
}
static void net_poll_one(int sock);
void net_poll(void)
{
    int sock = net_pass_due(host_ns());
    if (!net_nextra) { net_poll_one(sock); return; }
    for (int i = 0; i <= net_nextra; i++) { net_select(i); net_poll_one(sock); }
    net_select(0);
}
static void net_poll_one(int sock)
{
    net_rate_drain();   /* bandwidth limits (net_rate.h): every backend */
    if (inet_on(net_cur)) {   /* an internal network (net_inet.h), no NAT */
        if (g_net_virtio) vnet_poll(); else e1k_poll();
        inet_poll(net_cur);
        return;
    }
    if (bridge_on(net_cur)) {   /* a bridged card (net_bridge.h), no NAT */
        if (g_net_virtio) vnet_poll(); else e1k_poll();
        bridge_poll(net_cur);
        return;
    }
    if (!nu.ready) return;
    if (g_net_virtio) vnet_poll(); else e1k_poll();   /* a long transmit batch's rest */
    net_backend_flush();   /* frames that came in without a flush after them */
    for (NuTcp *c; (c = nu.aq.head); ) { nu_aq_del(c); nu_tcp_attn(c); }   /* what the sender left */
    uint64_t now = host_ns();
    nu_stat_line(now);
    ndl_poll(now);   /* dns-log: queries the resolver left unanswered */
    nip6_poll(now);  /* IPv6: Router Advertisements */
    /* the guest's frames: a pass now, no token (it can only spend its own
     * CPU this way), for what they changed (a window opened, a timer) */
    if (!sock && !nu.guest_sent) return;
    nu.guest_sent = 0;
    nus.polls++;
    if (nu_age(now, nu.t_dns_refresh) >= NU_DNS_REFRESH_NS) {   /* the host joined a network, or changed it */
        nu.t_dns_refresh = now;
        uint32_t d = host_dns_server();
        if (d) nu.dns = d;   /* none found (offline, or the file replaced under the sandbox): keep the last one */
    }
    if (net_card_room(2)) {   /* echo replies from the outside */
        uint32_t from;
        int k;
        while ((k = host_ping_recv(&from, nu.fb + 34, 1472)) >= 8) {
            uint8_t *r = nu.fb + 34;
            r[0] = 0; r[1] = 0; r[2] = r[3] = 0;
            nu_put16(r + 2, csum_fold(csum_add(0, r, (uint32_t)k)));
            nu_ip_out(from, 1, (uint32_t)k);
            if (!net_card_room(2)) break;
        }
    }
    /* the sockets to ask about: arrays as big as both pools (the device
     * lock serialises callers, so one set of them serves) */
    static intptr_t *hs; static uint8_t *want, *got; static void **who; static uint32_t hcap;
    uint32_t need = nu.tcp.n + nu.udp.n;
    if (need > hcap) {
        intptr_t *a = (intptr_t *)realloc(hs, need * sizeof *a); if (a) hs = a;
        uint8_t *b = (uint8_t *)realloc(want, need); if (b) want = b;
        uint8_t *g = (uint8_t *)realloc(got, need); if (g) got = g;
        void **w = (void **)realloc(who, need * sizeof *w); if (w) who = w;
        if (a && b && g && w) hcap = need;
    }
    int nh = 0;
    NU_FOR_TCP(c) {
        if (!c->used || (uint32_t)nh >= hcap) continue;
        uint8_t w = 0;
        if (c->state == NU_CONNECTING) w = 2;
        else {
            if (!c->host_eof && (c->tx.n < c->tx.cap || (nu_tx_want(c) > c->tx.cap && nu_budget_ok(c->tx.cap, nu_tx_want(c))))) w |= 1;
            if (c->sblocked) w |= 2;   /* full when the sender tried: room again? */
        }
        if (!w) continue;
        hs[nh] = c->s; want[nh] = w; who[nh] = c; nh++;
    }
    int nt = nh;
    if (net_card_room(2))
        NU_FOR_UDP(u)
            if (u->used && (uint32_t)nh < hcap) { hs[nh] = u->s; want[nh] = 1; who[nh] = u; nh++; }
    if (nh && host_sock_poll(hs, want, got, nh) > 0) {
        for (int i = 0; i < nh; i++) {
            if (!got[i]) continue;
            if (i >= nt) { if (((NuUdp *)who[i])->used) nu_udp_poll((NuUdp *)who[i]); continue; }
            NuTcp *c = (NuTcp *)who[i];
            if (!c->used) continue;
            if (c->state == NU_CONNECTING) {
                if (got[i] & 4) {   /* refused or unreachable */
                    nu_tcp_send(c, TH_RST | TH_ACK, 0, 0, 0);   /* (ACK: c->rcv_nxt) */
                    nu_tcp_free(c);
                    continue;
                }
                c->state = NU_OPEN;
                nu.tcp_connecting--;
                nu_tcp_send(c, TH_SYN | TH_ACK, c->iss, 0, 0);
                c->snd_nxt = c->snd_max = c->iss + 1;
                c->t_sent = now;
                continue;
            }
            if ((got[i] & 2) && c->sblocked) { c->sblocked = 0; nu_tcp_queue(c); }
            if (c->used && (got[i] & 5)) nu_tcp_read_host(c);
        }
    }
    NU_FOR_TCP(c) {
        if (!c->used) continue;
        if (c->serr) { nu_tcp_abort(c); continue; }
        nu_tcp_queue(c);   /* nothing is queued twice; this only catches what waits */
        nu_tcp_output(c);
        if (c->used) nu_tcp_timers(c, now);
        if (c->used && nu_tcp_done(c)) { nu_tcp_free(c); continue; }
        /* Buffers back once empty and no more can come that way (FIN), or
         * after a second with no data through them. Pure ACKs (keepalives,
         * window probes) do not keep a buffer: at the budget, idle
         * connections holding buffers could otherwise starve the ones that
         * need one to finish (reading the host's EOF needs tx room). */
        if (c->used) {
            int idle = nu_age(now, c->t_data) > NU_BUF_IDLE_NS;
            if (c->tx.p && !c->tx.n && (idle || c->host_eof)) nu_ring_free(&c->tx);
            if (c->rx.p && !c->rx.n && !c->sbusy && (idle || c->guest_fin)) nu_ring_free(&c->rx);
        }
    }
    if (!nu.sthread) nu_send_sync();
    NU_FOR_UDP(u)
        if (u->used && nu_age(now, u->t_active) > NU_UDP_IDLE_NS) nu_udp_close(u);
    nu.t_wake = nu_wake_at(now);
}

/* net_user.h. A watched NAT needs no polling: the platform wakes CPU 0
 * for its sockets, net_next_at() for its timers. */
int net_active(void)
{
    int ready = 0, watched = net_wake_fn && !ATOM_LOAD(&net_watch_lost_);
    for (int i = 0; i <= net_nextra && i < NET_CARDS && !watched; i++) {
        const struct nu_state *s = nu_all[i];
        if (!s->ready) continue;
        ready = 1;
        if (s->tcp.live || s->udp.live) return 1;
    }
    return (ready && host_ping_busy()) || inet_active() || bridge_active() || nr_active();
}
uint64_t net_next_at(void)
{
    uint64_t at = net_news_at, hold = net_pass_hold;
    for (int i = 0; i <= net_nextra && i < NET_CARDS; i++) {
        uint64_t t = nu_all[i]->t_wake;
        if (t && (!at || t < at)) at = t;
    }
    return at && at < hold ? hold : at;
}

void net_backend_reset(void)
{
    nr_reset(net_cur);   /* frames waiting for the bandwidth limit (net_rate.h) go */
    if (inet_on(net_cur)) { inet_reset(net_cur); return; }
    if (bridge_on(net_cur)) return;   /* nothing of its own to forget: the LAN keeps its state */
    nu.pend_n = 0;
    nu.t_wake = 0; nu.guest_sent = nu.out_blocked = 0;
    nip6_reset();
    NU_FOR_TCP(c) if (c->used) nu_tcp_free(c);
    NU_FOR_UDP(u) if (u->used) nu_udp_close(u);
    nu.gmac_known = 0;
    if (nu.ready) return;
    if (!host_net_init()) { fprintf(stderr, "vslop: cannot start host networking; the network card has no connection\n"); return; }
    nu.t_dns_refresh = host_ns();
    nu.dns = host_dns_server();
    if (!nu.dns) fprintf(stderr, "vslop: no DNS server found on the host; retrying DNS discovery while the guest runs\n");
    nu.iss_seed = (uint32_t)host_ns();
    static int budget_added;
    if (!budget_added++) fd_budget_add(nu_sockets_open);   /* one count for every card's NAT */
    if (net_cur) nu.ping_off = 1;   /* one host ping socket: its replies are card 0's */
    if (!nu.tcp_max) nu.tcp_max = NU_TCP_MAX;   /* a test may have set its own */
    if (!nu.udp_max) nu.udp_max = NU_UDP_MAX;
    if (!nu.connecting_max) nu.connecting_max = NU_CONNECTING_MAX;
    if (!nu.conn_rate) nu.conn_rate = NU_CONN_RATE;
    if (!nu.conn_burst) nu.conn_burst = NU_CONN_BURST;
    nu.conn_credit = (uint64_t)nu.conn_burst * 1000000000ull;
    nu.conn_t = host_ns();
    nu.ready = 1;
    /* the sender: its event first (it reads nu.sev without the lock), then the thread */
    if ((nu.sev = host_event_new()) != NULL && host_thread(nu_sender_main, (void *)(intptr_t)net_cur)) nu.sthread = 1;
    else fprintf(stderr, "vslop: no thread for network sends; they run on the virtual CPU's thread\n");
}

/* -net VALUE: "none", "internal=NAME" with only ,model=, ,capture= and
 * ,capture-max= after it (net_inet.h), or "user" followed by any of ",host" (the guest
 * may reach this host; net_nohost.h), ",nohost" (the default, accepted for
 * old command lines), ",restrict=internet", ",model=e1000e",
 * ",model=virtio", ",mac=XX:XX:XX:XX:XX:XX" (0.4, at most one), ",restrict=hostonly|isolated" (net_nohost.h),
 * ",ipv6=on|off" (net_ip6.h, 0.4; on by default), ",capture=FILE" and
 * ",capture-max=MB" (net_pcap.h; FILE without commas). 0 = not
 * understood (also: host and nohost together); err says why when it can. */
int net_parse_card(const char *m, int card, NetCard *c, char *err, size_t errn)
{
    err[0] = 0;
    memset(c, 0, sizeof *c);
    /* "user..." (the NAT), "internal=NAME..." (net_inet.h) or "bridge,ifname=NAME..." (net_bridge.h) */
    const char *iname = NULL, *rest = m + 4, *bname = NULL;
    size_t inl = 0, bnl = 0;
    int bridged = 0;
    if (!strncmp(m, "bridge", 6) && (!m[6] || m[6] == ',')) {
        bridged = 1; rest = m + 6;
    } else if (!strncmp(m, "internal=", 9)) {
        iname = m + 9; inl = strcspn(iname, ","); rest = iname + inl;
        if (!inet_name_ok(iname, inl)) {
            snprintf(err, errn, "internal=NAME: 1 to %u letters, digits, '-', '_' or '.' (not first or last; not a Windows device name)", INET_NAME_MAX);
            return 0;
        }
    } else if (strncmp(m, "user", 4) || (m[4] && m[4] != ',')) return 0;
    int host = 0, nohost = 0, restrict_ = 0, virt = VNET_DEFAULT, has_mac = 0, ip6 = 1, link_up = 1;
    uint8_t mac[6] = { 0 };
    const char *cap = NULL;
    size_t capn = 0;
    uint32_t cap_mb = 0;
    uint64_t rate_in = 0, rate_out = 0;
    NdcCfg dc;   /* DNS control (net_dnsctl.h) */
    memset(&dc, 0, sizeof dc);
    for (const char *p = rest; *p; ) {
        p++;   /* the comma */
        size_t n = strcspn(p, ",");
        int rr = nr_parse_opt(p, n, &rate_in, &rate_out, err, errn);   /* rate=, rate-in=, rate-out= (net_rate.h): every backend */
        if (rr < 0) return 0;
        if (rr > 0) { p += n; continue; }
        if (n >= 5 && !strncmp(p, "link=", 5)) {   /* the cable (net_link.h, 0.7.0): every backend */
            if (n == 7 && !strncmp(p + 5, "on", 2)) link_up = 1;
            else if (n == 8 && !strncmp(p + 5, "off", 3)) link_up = 0;
            else { snprintf(err, errn, "link=on or link=off (the cable in or out at the start)"); return 0; }
            p += n;
            continue;
        }
        if (bridged && n > 7 && !strncmp(p, "ifname=", 7) && !bname) {
            bname = p + 7; bnl = n - 7;
            if (!bridge_name_ok(bname, bnl)) {
                snprintf(err, errn, "ifname=NAME: 1 to %u letters, digits, spaces, '-', '_', '.', ':', '{' or '}'", BRIDGE_NAME_MAX);
                return 0;
            }
            p += n;
            continue;
        }
        if (bridged && !(n > 6 && !strncmp(p, "model=", 6)) && !(n > 4 && !strncmp(p, "mac=", 4)) && !(n > 8 && !strncmp(p, "capture", 7))) {
            snprintf(err, errn, "%.*s: not on a bridged card (no NAT there); it takes ifname=, model=, mac=, capture=, capture-max=, rate= and link=", (int)(n > 60 ? 60 : n), p);
            return 0;
        }
        if (iname && !(n > 6 && !strncmp(p, "model=", 6)) && !(n > 4 && !strncmp(p, "mac=", 4)) && !(n > 8 && !strncmp(p, "capture", 7))) {
            snprintf(err, errn, "%.*s: not on an internal network (no NAT there); it takes model=, mac=, capture=, capture-max=, rate= and link=", (int)(n > 60 ? 60 : n), p);
            return 0;
        }
        if (n == 4 && !strncmp(p, "host", 4)) host = 1;
        else if (n == 6 && !strncmp(p, "nohost", 6)) nohost = 1;
        else if (n == 17 && !strncmp(p, "restrict=internet", 17)) restrict_ = NET_RESTRICT_INTERNET;
        else if (n == 17 && !strncmp(p, "restrict=hostonly", 17)) restrict_ = NET_RESTRICT_HOSTONLY;
        else if (n == 17 && !strncmp(p, "restrict=isolated", 17)) restrict_ = NET_RESTRICT_ISOLATED;
        else if (n == 12 && !strncmp(p, "model=virtio", 12)) virt = 1;
        else if (n == 12 && !strncmp(p, "model=e1000e", 12)) virt = 0;
        else if (n > 4 && !strncmp(p, "mac=", 4) && !has_mac && net_mac_parse(p + 4, n - 4, mac)) has_mac = 1;
        else if (n == 7 && !strncmp(p, "ipv6=on", 7)) ip6 = 1;
        else if (n == 8 && !strncmp(p, "ipv6=off", 8)) ip6 = 0;
        else if (n > 8 && !strncmp(p, "capture=", 8)) cap = p + 8, capn = n - 8;
        else if (n > 12 && !strncmp(p, "capture-max=", 12)) {
            uint32_t v = 0;
            size_t i = 12;
            for (; i < n && i < 20 && p[i] >= '0' && p[i] <= '9'; i++) v = v * 10 + (uint32_t)(p[i] - '0');
            if (i != n || !v || v > NCAP_MB_MAX) { snprintf(err, errn, "capture-max=: 1 to %u (MB)", NCAP_MB_MAX); return 0; }
            cap_mb = v;
        }
        else {
            int r = ndc_parse_opt(&dc, card, p, n, err, errn);
            if (r <= 0) return 0;
        }
        p += n;
    }
    if (bridged && !bname) { snprintf(err, errn, "bridge: which adapter? bridge,ifname=NAME (docs/BRIDGED_NET.md)"); return 0; }
    if (!ndc_cfg_check(&dc, err, errn)) return 0;
    if (host && nohost) return 0;
    if (restrict_ == NET_RESTRICT_HOSTONLY) {   /* this host is the point of it */
        if (nohost) { snprintf(err, errn, "restrict=hostonly is this host only: not with nohost"); return 0; }
        host = 1;
    }
    c->nohost = !host; c->restrict_ = restrict_; c->virtio = virt;
    if (cap_mb && !cap) { snprintf(err, errn, "capture-max= without capture=FILE"); return 0; }
    char *path = cap ? (char *)malloc(capn + 1) : NULL;   /* the option's, kept for good */
    if (cap && !path) { snprintf(err, errn, "out of memory"); return 0; }
    if (path) { memcpy(path, cap, capn); path[capn] = 0; }
    ncap_set(card, path, cap_mb);
    ndc_set(card, &dc);
    nip6_set(card, ip6);
    nr_set(card, rate_in, rate_out);
    nlink_start(card, link_up);
    c->has_mac = has_mac;
    memcpy(c->mac, mac, 6);
    inet_set(card, iname, inl, err, errn);   /* NULL: not internal; the name was checked above */
    bridge_set(card, bname, bnl, err, errn); /* NULL: not bridged; the same */
    return 1;
}
int net_option(const char *m)
{
    char err[300];
    NetCard c;
    if (!strcmp(m, "none")) {
        g_net = 0; g_net_nohost = 1; g_net_restrict = 0; net_nextra = 0; net_mac0_set = 0;
        ncap_set(0, NULL, 0);
        ndc_set(0, NULL);
        inet_set(0, NULL, 0, NULL, 0);
        bridge_set(0, NULL, 0, NULL, 0);
        nr_set(0, 0, 0);
        nlink_start(0, 1);
        return 1;
    }
    if (!net_parse_card(m, 0, &c, err, sizeof err)) {
        if (err[0]) die("-net %s: %s", m, err);
        return 0;
    }
    net_mac0_set = c.has_mac;
    memcpy(net_mac0, c.mac, 6);
    g_net = 1; g_net_nohost = c.nohost; g_net_restrict = c.restrict_; g_net_virtio = c.virtio;
    return 1;
}
int nic_option(const char *m)
{
    char err[300];
    NetCard c;
    if (net_nextra >= NET_CARDS - 1) die("-nic: at most %d network cards in all", NET_CARDS);
    if (!net_parse_card(m, net_nextra + 1, &c, err, sizeof err)) {
        if (err[0]) die("-nic %s: %s", m, err);
        return 0;
    }
    net_cards[++net_nextra] = c;
    return 1;
}

/* Host sockets the NAT holds now (TCP and UDP; pings are the platform's
 * own, one socket at most): for a descriptor budget shared with other
 * modules (virtio-fs, review D2). */
uint32_t nu_sockets_open(void)
{
    uint32_t n = 0;
    for (int i = 0; i < NET_CARDS; i++) n += nu_all[i]->tcp.live + nu_all[i]->udp.live;
    return n;
}
