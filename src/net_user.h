/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * net_user.h - user-mode networking (`-net user`): the network card's cable
 * ends in a small NAT inside vslop, so a guest reaches the outside world
 * through the host's ordinary sockets, with no administrator rights and no
 * host network setup. Same addresses as QEMU's "user" networking:
 *
 *   10.0.2.15  the guest (handed out by DHCP)
 *   10.0.2.2   gateway; connections to it go to the host itself (127.0.0.1)
 *   10.0.2.3   DNS; queries are forwarded to the host's resolver
 *
 * What it does:
 *  - ARP: answers for 10.0.2.2 and 10.0.2.3.
 *  - DHCP: offers and acknowledges 10.0.2.15/24, router 10.0.2.2, DNS 10.0.2.3.
 *  - ICMP echo (ping) to 10.0.2.2 and 10.0.2.3, answered here; to anywhere
 *    else, sent from the host with host_ping_send() (no raw sockets: on
 *    Windows IcmpSendEcho2, on Linux an unprivileged ping socket) and the
 *    replies handed back with the guest's own identifier and sequence.
 *  - UDP: each guest port gets a host socket; datagrams to anywhere go out
 *    through it and replies come back. Port 53 at 10.0.2.3 goes to the host's
 *    DNS server (host_dns_server()).
 *  - TCP: the guest's connections are terminated here, in a small TCP of our
 *    own (window scaling both ways when the guest offers it; no SACK or
 *    timestamps; go-back-N retransmission), and their data is relayed over
 *    a host socket connected to the same address and port.
 * Not done: IPv6, IP fragments, ICMP other than echo (no "unreachable" or
 * "time exceeded" back to the guest, so traceroute shows nothing),
 * connections from the outside in (port forwarding).
 *
 * How many connections: no fixed number (a Windows desktop with a browser
 * keeps hundreds open; a fixed table of 64 refused the rest and broke web
 * pages). What bounds it instead:
 *  - the host: a connection is a host socket; when the host will not give
 *    one, the guest's connection is reset.
 *  - memory: a connection's two buffers (one each way) exist only while it
 *    moves data: one goes back once empty and closed that way (FIN/EOF), or
 *    after a second with no data through it (pure ACKs do not count). Each starts at 64 KB and
 *    grows, up to 256 KB, only when a bulk transfer keeps it full; all of
 *    them together stay under NU_BUF_BUDGET. At the budget, connections slow down (no reading from the
 *    host; the guest's data is not taken and its TCP sends it again), none
 *    is refused.
 *  - records are never freed while vslop runs, only reused once closed, so a
 *    pointer to a closed connection still points at a valid record whose
 *    `used` is 0 (callers check it after anything that may close).
 * Lookups go through hash tables, not a scan.
 *
 * Everything except one thing runs on a vCPU thread with the device lock
 * held: frames from the card through net_backend_tx(), socket work from
 * net_poll() (called by machine_poll()). Work a TCP segment from the guest
 * causes (the ACK) waits for net_backend_flush(), which the card calls after
 * each pass over its transmit ring: a burst of segments costs one ACK per
 * connection, not one each. Host sockets are non-blocking, behind the
 * host_sock_*() functions of the platform contract.
 *
 * The one thing: TCP data from the guest goes to the host from a thread of
 * its own, the sender (one per vslop, started with -net user), so the guest
 * is not stopped while the host's send() runs (on Windows about 30 us per
 * 16 KB, inside the guest's write to the card's TDT register). The vCPU
 * thread copies the guest's bytes into the connection's rx ring, ACKs them
 * with a window of the ring's free space, puts the connection on the send
 * queue (nu.sq) and wakes the sender. Without a thread (host_thread()
 * failed) the same queue is worked through on the vCPU thread instead
 * (nu_send_sync()), as before.
 *
 * Threads, precisely. Every field of `nu`, of every record and every ring is
 * read and written only with the device lock held, by either side. The one
 * exception is a job (NuJob) the sender has taken: it copies the socket
 * handle and a pointer + length into the rx ring under the lock, sets
 * c->sbusy, drops the lock for host_sock_send(), and takes it again to hand
 * the connection back (nu_job_done()). Only one connection is ever busy.
 * While c->sbusy is set:
 *  - the bytes the sender reads, rx.p[head .. head+k), are written by no one:
 *    the vCPU side only appends past head + rx.n (rx.n >= k, and appends
 *    stop at the ring's capacity), and only the sender drops from the head.
 *    They were written under the lock before the sender took them, so the
 *    lock orders the writes before the send() that reads them.
 *  - the socket is not closed or shut down, the rx buffer is not freed, and
 *    the record is not reused: nu_tcp_free() of a busy connection takes it
 *    off the tables (used = 0) but leaves the socket and the rx ring for
 *    nu_job_done() to close and free; nu_pool_take() skips busy records.
 *  - growing the rx ring makes a new buffer (the old one is only read, to
 *    copy it) and parks the old one in c->rx_old, freed at the hand-back;
 *    a second growth waits until then.
 * The sender never touches the card or guest memory: what it finds out (the
 * host refused the data, the socket is full, there is room to tell the guest
 * about) it leaves in the record (serr, sblocked, wupd) for net_poll() on the
 * vCPU thread, and kick()s it when the guest should hear soon. Lock order:
 * the sender holds nothing but the device lock, never across send() or
 * kick(); the vCPU side sets the wake-up event with the device lock held
 * (the event's own lock is taken last). SECURITY.md has the threat notes.
 */

#define NU_NET      0x0A000200u   /* 10.0.2.0/24 */
#define NU_GW       0x0A000202u
#define NU_DNS      0x0A000203u
#define NU_GUEST    0x0A00020Fu
#define NU_BUF_MIN  (64u << 10)   /* a connection's buffer, each direction, while in use... */
#define NU_TXMAX    (256u << 10)  /* ...growing to this (host -> guest) */
#define NU_RXMAX    (256u << 10)  /* and this (guest -> host) for bulk transfers */
#define NU_WS       2u            /* our window scale: 65535 << 2 covers NU_RXMAX */
#ifndef NU_BUF_BUDGET
#define NU_BUF_BUDGET (256u << 20)   /* all connections' buffers together (tests make it smaller) */
#endif
typedef char nu_ws_check[NU_RXMAX <= (65535u << NU_WS) + 4 ? 1 : -1];
#define NU_MSS      1460u
#ifndef NU_SEND_MAX
#define NU_SEND_MAX (64u << 10)   /* most bytes one host send() takes: the window reopens as they go */
#endif

/* A byte ring: head is the oldest byte, n bytes from there are in it. */
typedef struct { uint8_t *p; uint32_t cap, head, n; } NuRing;
/* Links of a connection on a list (nu.sq, nu.aq) */
struct NuTcp;
typedef struct { struct NuTcp *prev, *next; int on; } NuLink;
typedef struct { struct NuTcp *head, *tail; } NuList;

typedef struct NuTcp {
    struct NuTcp *hnext;          /* hash chain */
    int used, state;
    intptr_t s;
    uint16_t gport, rport;
    uint32_t rip;                 /* the remote address as the guest sees it */
    /* host -> guest: tx ring holds bytes from snd_una on (sent but unacked, then unsent) */
    NuRing tx;
    uint32_t iss, snd_una, snd_nxt, snd_max;   /* snd_max: the highest sequence sent so far */
    uint32_t gwnd, mss;           /* gwnd in bytes (scaled) */
    int ws_ok, gws;               /* window scaling agreed; the guest's shift */
    int syn_acked, host_eof, fin_sent, fin_acked;
    /* guest -> host: rx ring of bytes accepted from the guest, not yet sent on */
    NuRing rx;
    uint32_t rcv_nxt, wnd_told;
    int guest_fin, host_shut;
    int pend;                     /* on nu.pend: work left from this batch of guest frames */
    int ack_due;                  /* the guest's last segment wants an ACK (cleared by any ACK sent) */
    int una_moved;                /* the guest acknowledged data: room in tx, maybe more to read */
    uint64_t t_sent, t_active, t_start;
    uint64_t t_data;              /* last time bytes moved through a buffer (t_active: any segment) */
    /* the sender (see the top of the file; all under the device lock) */
    NuLink sq;                    /* on nu.sq: bytes for the sender */
    NuLink aq;                    /* on nu.aq: the sender left something for the vCPU side */
    int sbusy;                    /* the sender is in send() with this socket and rx's bytes */
    int sblocked;                 /* the host socket was full: net_poll() waits until it is writable */
    int serr;                     /* the host socket failed a send: net_poll() resets the connection */
    int wupd;                     /* the sender made room: net_poll() may tell the guest */
    uint8_t *rx_old; uint32_t rx_old_cap;   /* rx's buffer before it grew during a send */
} NuTcp;
enum { NU_CONNECTING = 1, NU_OPEN };

typedef struct NuUdp { struct NuUdp *hnext; int used; intptr_t s; uint16_t gport; uint64_t t_active; } NuUdp;

/* A pool of records of one kind: grows, never shrinks, never frees one. */
typedef struct {
    void **rec; uint32_t n, cap;  /* rec[0..n): every record made so far */
    void **hash; uint32_t hn;     /* buckets, a power of two (0 = none yet) */
    uint32_t live;                /* records in use */
} NuPool;

static struct {
    NuPool tcp, udp;
    uint64_t buf_bytes;           /* all buffers now allocated */
    int budget_warned;
    uint8_t gmac[6]; int gmac_known;
    uint16_t ip_id;
    uint32_t dns;                 /* host's DNS server, host byte order */
    uint64_t t_poll;
    int ready, ping_off;          /* ping_off: the host cannot ping, stop trying */
    uint8_t fb[65536 + 128];      /* frame being built (up to 64 KB: TCP to a card that takes it whole) */
    uint32_t iss_seed;
    /* connections with work left from the guest's current batch of frames,
     * done by net_backend_flush() (at the end of the batch) */
    NuTcp **pend; uint32_t pend_n, pend_cap;
    /* the sender's lists */
    NuList sq;                    /* connections with bytes for the host, oldest first */
    NuList aq;                    /* connections the sender wants net_poll() to look at */
    void *sev;                    /* wakes the sender; set once, before its thread starts */
    int sthread;                  /* the sender thread runs (0: sends happen on the vCPU thread) */
    int sidle;                    /* the sender found nothing and waits for sev */
} nu;
static const uint8_t nu_mac[6] = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 };

/* ---------------------------------------------------------- tables */
static uint32_t nu_hash3(uint32_t ip, uint16_t a, uint16_t b)
{
    uint32_t h = ip * 0x9E3779B1u ^ ((uint32_t)a << 16 | b) * 0x85EBCA77u;
    return h ^ h >> 15;
}
#define NU_TCP_H(c) nu_hash3((c)->rip, (c)->gport, (c)->rport)
#define NU_UDP_H(u) nu_hash3(0, (u)->gport, 0)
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
#define NU_FOR_TCP(c) for (uint32_t nu_i_ = 0; nu_i_ < nu.tcp.n; nu_i_++) \
                          for (NuTcp *c = (NuTcp *)nu.tcp.rec[nu_i_]; c; c = NULL)
#define NU_FOR_UDP(u) for (uint32_t nu_i_ = 0; nu_i_ < nu.udp.n; nu_i_++) \
                          for (NuUdp *u = (NuUdp *)nu.udp.rec[nu_i_]; u; u = NULL)

static uint16_t nu_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t nu_get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void nu_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void nu_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
/* How long since t: 0 if t is later than now. Clocks read on different
 * threads can disagree by microseconds (seen on a VM's CLOCK_MONOTONIC),
 * and the sender stamps t_active on its own thread. */
static uint64_t nu_age(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }
static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

/* The card in the machine: the e1000e (dev_e1000e.h) or virtio-net
 * (dev_virtio_net.h, -net user,model=virtio). */
static int vnet_receive(const uint8_t *f, uint32_t n);
static int vnet_rx_room(uint32_t frames);
static uint32_t vnet_tso_max(void);
static void vnet_poll(void);
static int net_card_receive(const uint8_t *f, uint32_t n) { return g_net_virtio ? vnet_receive(f, n) : e1k_receive(f, n); }
static int net_card_rx_room(uint32_t frames) { return g_net_virtio ? vnet_rx_room(frames) : e1k_rx_room(frames); }
/* The longest frame the card takes for one TCP segment of many MSS (0: one MSS only). */
static uint32_t net_card_tso_max(void) { return g_net_virtio ? vnet_tso_max() : 0; }

/* Ethernet + IPv4 header around nu.fb[34...34+plen), from `src` to the guest; send it. */
#ifndef NU_TO_GUEST                  /* a test may catch the frames instead */
#define NU_TO_GUEST(f, n) net_card_receive((f), (n))
#endif
static int nu_ip_out(uint32_t src, uint8_t proto, uint32_t plen)
{
    if (!nu.gmac_known) return 1;
    uint8_t *f = nu.fb, *ip = f + 14;
    memcpy(f, nu.gmac, 6); memcpy(f + 6, nu_mac, 6); nu_put16(f + 12, 0x0800);
    ip[0] = 0x45; ip[1] = 0; nu_put16(ip + 2, 20 + plen); nu_put16(ip + 4, nu.ip_id++);
    nu_put16(ip + 6, 0x4000); ip[8] = 64; ip[9] = proto; ip[10] = ip[11] = 0;
    nu_put32(ip + 12, src); nu_put32(ip + 16, NU_GUEST);
    nu_put16(ip + 10, csum_fold(csum_add(0, ip, 20)));
    return NU_TO_GUEST(f, 34 + plen);
}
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
        if (!nu.gmac_known) return 1;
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
static uint32_t nu_host_addr(uint32_t dst, uint16_t port, int *ok)
{
    *ok = 1;
    if (nu_nohost_blocks(dst)) { *ok = 0; return dst; }   /* -net user,nohost (net_nohost.h) */
    if (dst == NU_GW) return 0x7F000001u;
    if (dst == NU_DNS) { *ok = port == 53 && nu.dns; return nu.dns; }
    if ((dst & 0xFFFFFF00u) == NU_NET || (dst >> 24) == 127 || (dst >> 28) >= 14 || !dst) *ok = 0;
    return dst;
}
static void nu_udp_close(NuUdp *u)
{
    host_sock_close(u->s);
    nu_hash_del(&nu.udp, u, NU_UDP_H(u));
    u->used = 0; u->s = -1; nu.udp.live--;
}
static NuUdp *nu_udp_find(uint16_t gport)
{
    if (!nu.udp.hn) return NULL;
    for (NuUdp *u = (NuUdp *)nu.udp.hash[nu_hash3(0, gport, 0) & (nu.udp.hn - 1)]; u; u = u->hnext)
        if (u->gport == gport) return u;
    return NULL;
}
static void nu_udp_in(uint32_t dst, const uint8_t *u, uint32_t n)
{
    uint16_t sport = nu_get16(u), dport = nu_get16(u + 2), ul = nu_get16(u + 4);
    if (ul < 8 || ul > n) return;
    if (dport == 67) { nu_dhcp(u + 8, ul - 8u); return; }
    int ok;
    uint32_t hip = nu_host_addr(dst, dport, &ok);
    if (!ok) return;
    NuUdp *s = nu_udp_find(sport);
    if (!s) {
        intptr_t h = host_udp_open();
        if (h == -1) return;   /* the host has no socket for us: the datagram is lost */
        if (!(s = (NuUdp *)nu_pool_take(&nu.udp, sizeof *s, 0))) { host_sock_close(h); return; }
        s->used = 1; s->s = h; s->gport = sport;
        nu_hash_add(&nu.udp, s, NU_UDP_H(s));
        nu.udp.live++;
    }
    s->t_active = host_ns();
    host_sock_sendto(s->s, u + 8, ul - 8u, hip, dport);
}
static void nu_udp_poll(NuUdp *u)
{
    for (int k = 0; k < 16; k++) {
        if (!net_card_rx_room(2)) return;   /* leave it in the socket until the guest has buffers */
        uint32_t ip; uint16_t port;
        int n = host_sock_recvfrom(u->s, nu.fb + 42, 1472, &ip, &port);
        if (n < 0) return;
        /* the reply's source, as the guest addressed it */
        uint32_t src = ip;
        if (ip == nu.dns && port == 53) src = NU_DNS;
        else if ((ip >> 24) == 127) src = NU_GW;
        u->t_active = host_ns();
        nu_udp_out(src, port, u->gport, NU_GUEST, (uint32_t)n);
    }
}

/* ---------------------------------------------------------------- TCP */
/* VSLOP_DEBUG=net: the NAT's side of the counters (nst is the card's) */
static struct {
    uint64_t seg, seg_b;                  /* TCP segments with data from the guest, their bytes */
    uint64_t snd, snd_b, snd_full, snd_ns;   /* host send() calls, bytes taken, calls that took nothing, time in them */
    uint64_t rcv, rcv_b;                  /* host recv() calls that returned data, bytes */
    uint64_t polls;                       /* net_poll() passes that did socket work */
    uint64_t busy_close, busy_grow;       /* connections closed / rx rings grown while the sender had them */
} nus;

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

/* The window we offer the guest, in bytes: what the rx ring can still take,
 * counting the growth the budget allows now. */
static uint32_t nu_wnd(const NuTcp *c)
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
    uint8_t *t = nu.fb + 34;
    uint32_t hl = (flags & TH_SYN) ? (c->ws_ok ? 28 : 24) : 20;
    nu_put16(t, c->rport); nu_put16(t + 2, c->gport);
    nu_put32(t + 4, seq); nu_put32(t + 8, (flags & TH_ACK) ? c->rcv_nxt : 0);
    t[12] = (uint8_t)((hl / 4) << 4); t[13] = flags;
    uint32_t w = (flags & TH_RST) ? 0 : nu_wnd(c);
    /* a SYN's window is never scaled (RFC 7323) */
    uint32_t wf = (flags & TH_SYN) ? (w > 65535 ? 65535 : w) : w >> (c->ws_ok ? NU_WS : 0);
    nu_put16(t + 14, wf); t[16] = t[17] = 0; t[18] = t[19] = 0;
    if (flags & TH_SYN) {
        t[20] = 2; t[21] = 4; nu_put16(t + 22, NU_MSS);                           /* our MSS */
        if (c->ws_ok) { t[24] = 1; t[25] = 3; t[26] = 3; t[27] = (uint8_t)NU_WS; }   /* window scale */
    }
    if (n) nu_ring_get(&c->tx, at, t + hl, n);   /* data, from the ring */
    nu_put16(t + 16, csum_fold(csum_add(nu_pseudo(c->rip, NU_GUEST, 6, hl + n), t, hl + n)));
    if (!nu_ip_out(c->rip, 6, hl + n)) return 0;
    c->wnd_told = w;
    if (flags & TH_ACK) c->ack_due = 0;
    return 1;
}
/* A reply to a segment with no connection: RST. */
static void nu_tcp_rst(uint32_t src, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, int with_ack)
{
    NuTcp t;
    memset(&t, 0, sizeof t);
    t.rip = src; t.rport = sport; t.gport = dport; t.rcv_nxt = ack;
    nu_tcp_send(&t, (uint8_t)(TH_RST | (with_ack ? TH_ACK : 0)), seq, 0, 0);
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
static NuTcp *nu_tcp_find(uint32_t rip, uint16_t gport, uint16_t rport)
{
    if (!nu.tcp.hn) return NULL;
    for (NuTcp *c = (NuTcp *)nu.tcp.hash[nu_hash3(rip, gport, rport) & (nu.tcp.hn - 1)]; c; c = c->hnext)
        if (c->gport == gport && c->rport == rport && c->rip == rip) return c;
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
        uint32_t big = net_card_tso_max(), seg = big > 54 + c->mss ? big - 54 : c->mss;
        uint32_t n = unsent < seg ? unsent : seg;
        if (n > room) n = room;
        if (!n) break;
        vnet_rx_gso = (uint16_t)(n > c->mss ? c->mss : 0);
        int sent = nu_tcp_send(c, (uint8_t)(TH_ACK | (n == unsent ? TH_PSH : 0)), c->snd_nxt, inflight, n);
        vnet_rx_gso = 0;
        if (!sent) break;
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
            " | closed/grown mid-send %llu/%llu\n",
            PER(nus.seg), (unsigned long long)(nus.seg ? nus.seg_b / nus.seg : 0), PER(nus.snd), MBS(nus.snd_b),
            PER(nus.snd_full), nus.snd ? (double)nus.snd_ns / (double)nus.snd / 1000.0 : 0.0,
            nu.sthread ? "sender thread" : "on the vCPU", PER(nus.rcv), MBS(nus.rcv_b), open, ws, held, full, gwmax,
            (unsigned long long)nus.busy_close, (unsigned long long)nus.busy_grow);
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
/* ------------------------------------------------- the sender
 * Guest bytes to the host. The vCPU side: nu_tcp_queue(). The sender's
 * side: nu_job_take(), the send with no lock held, nu_job_done(). See the
 * top of the file for who may touch what. */
typedef struct { NuTcp *c; intptr_t s; const uint8_t *p; uint32_t k; } NuJob;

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
static int nu_job_take(NuJob *j)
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
static int nu_job_send(const NuJob *j)
{
    return host_sock_send(j->s, j->p, (int)j->k);
}
/* Sender, lock held: hand the connection back after the send returned r
 * (bytes taken, 0 = socket full, < 0 = failed) in ns. 1 = the vCPU thread
 * has something to tell the guest: kick() it (after dropping the lock). */
static int nu_job_done(NuJob *j, int r, uint64_t ns)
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
    if (r == 0) { nus.snd_full++; c->sblocked = 1; return 0; }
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
    (void)arg;
    for (;;) {
        NuJob j;
        LOCK();
        int got = nu_job_take(&j);
        UNLOCK();
        if (!got) { host_event_wait(nu.sev, 100); continue; }
        uint64_t t0 = host_ns();
        int r = nu_job_send(&j);
        uint64_t ns = host_ns() - t0;
        LOCK();
        int tell = nu_job_done(&j, r, ns);
        UNLOCK();
        if (tell) kick();
    }
}
static int nu_tcp_done(const NuTcp *c)
{
    return c->guest_fin && c->host_shut && c->fin_acked;
}

static void nu_tcp_in(uint32_t src, uint32_t dst, const uint8_t *t, uint32_t n)
{
    if (n < 20) return;
    uint32_t hl = (uint32_t)(t[12] >> 4) * 4;
    if (hl < 20 || hl > n) return;
    uint16_t sport = nu_get16(t), dport = nu_get16(t + 2);
    uint32_t seq = nu_get32(t + 4), ack = nu_get32(t + 8), len = n - hl;
    uint8_t fl = t[13];
    const uint8_t *data = t + hl;
    (void)src;
    NuTcp *c = nu_tcp_find(dst, sport, dport);
    uint32_t seg_len = len + ((fl & TH_SYN) ? 1 : 0) + ((fl & TH_FIN) ? 1 : 0);
    if (!c) {
        if (fl & TH_RST) return;
        if ((fl & (TH_SYN | TH_ACK)) != TH_SYN) {   /* not a connection we know */
            if (fl & TH_ACK) nu_tcp_rst(dst, dport, sport, ack, 0, 0);
            else nu_tcp_rst(dst, dport, sport, 0, seq + seg_len, 1);
            return;
        }
        int ok;
        uint32_t hip = nu_host_addr(dst, dport, &ok);
        intptr_t h = ok ? host_tcp_connect(hip, dport) : -1;
        if (h != -1 && !(c = (NuTcp *)nu_pool_take(&nu.tcp, sizeof *c, 1))) { host_sock_close(h); h = -1; }
        if (h == -1) {   /* not allowed, or the host has no socket for us */
            static int warned;
            if (ok && !warned++) fprintf(stderr, "net: the host refused a socket (%u connections open); resetting new ones\n",
                                         (unsigned)nu.tcp.live);
            nu_tcp_rst(dst, dport, sport, 0, seq + 1, 1);
            return;
        }
        c->used = 1; c->state = NU_CONNECTING; c->s = h;
        c->gport = sport; c->rport = dport; c->rip = dst;
        nu_hash_add(&nu.tcp, c, NU_TCP_H(c));
        nu.tcp.live++;
        c->rcv_nxt = seq + 1;
        nu.iss_seed = nu.iss_seed * 1103515245u + 12345u + (uint32_t)host_ns();
        c->iss = nu.iss_seed; c->snd_una = c->snd_nxt = c->iss;
        c->mss = 536; c->gwnd = nu_get16(t + 14);   /* a SYN's window: not scaled */
        for (uint32_t i = 20; i < hl; ) {   /* the guest's MSS and window scale options */
            if (t[i] == 0) break;
            if (t[i] == 1) { i++; continue; }
            if (i + 1 >= hl || t[i + 1] < 2) break;
            if (t[i] == 2 && t[i + 1] == 4 && i + 4 <= hl) c->mss = nu_get16(t + i + 2);
            if (t[i] == 3 && t[i + 1] == 3 && i + 3 <= hl) { c->ws_ok = 1; c->gws = t[i + 2] > 14 ? 14 : t[i + 2]; }
            i += t[i + 1];
        }
        if (c->mss > NU_MSS) c->mss = NU_MSS;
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
static void net_backend_flush(void)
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

/* Timers: retransmission after 300 ms without progress (go back to the
 * oldest unacknowledged byte); give up on connections stuck for long. */
static void nu_tcp_timers(NuTcp *c, uint64_t now)
{
    if (c->state == NU_CONNECTING) {
        if (nu_age(now, c->t_start) > 30000000000ULL) nu_tcp_abort(c);
        return;
    }
    if (!c->syn_acked) {
        if (nu_age(now, c->t_sent) > 300000000ULL) { nu_tcp_send(c, TH_SYN | TH_ACK, c->iss, 0, 0); c->t_sent = now; }
        if (nu_age(now, c->t_start) > 30000000000ULL) nu_tcp_abort(c);
        return;
    }
    if (c->snd_nxt != c->snd_una && nu_age(now, c->t_sent) > 300000000ULL) {
        c->snd_nxt = c->snd_una;
        c->fin_sent = 0;
        c->t_sent = now;
        if (!c->gwnd) nu_tcp_send(c, TH_ACK, c->snd_nxt, 0, 0);
    }
    /* Persist (RFC 1122 4.2.2.17): data waits, the guest's window is 0 and
     * nothing is in flight. Its window update is one segment that nobody
     * repeats; lost, or never sent, the connection waited for good (a
     * Windows guest's download, 2026-12-17). So every 0.5 s one byte goes
     * past the window: the guest drops it and answers with its window, or
     * takes it once there is room again. tests/test_nat_persist.sh */
    if (!c->gwnd && c->snd_nxt == c->snd_una && !c->fin_sent && c->tx.n &&
        nu_age(now, c->t_sent) > 500000000ULL) {
        if (nu_tcp_send(c, TH_ACK, c->snd_nxt, 0, 1)) {
            c->snd_nxt++;
            if (seq_lt(c->snd_max, c->snd_nxt)) c->snd_max = c->snd_nxt;
        }
        c->t_sent = now;
    }
    /* both sides closed, or the guest went quiet with one side closed */
    if ((c->guest_fin || c->host_eof) && nu_age(now, c->t_active) > 60000000000ULL) nu_tcp_abort(c);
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
        if ((dst & 0xFFFFFF00u) != NU_NET && !nu_nohost_blocks(dst) && !nu.ping_off && host_ping_send(dst, p, (int)n) < 0 && !nu.ping_off++)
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
static int net_backend_whole_tso(void) { return 1; }

/* A frame the guest sent. */
static void net_backend_tx(const uint8_t *f, uint32_t len)
{
    if (!nu.ready || len < 14) return;
    if (!(f[6] & 1)) { memcpy(nu.gmac, f + 6, 6); nu.gmac_known = 1; }
    uint16_t type = nu_get16(f + 12);
    if (type == 0x0806) { nu_arp(f + 14, len - 14); return; }
    if (type != 0x0800 || len < 34) return;   /* IPv4 only */
    const uint8_t *ip = f + 14;
    uint32_t ihl = (uint32_t)(ip[0] & 15) * 4, tl = nu_get16(ip + 2);
    if ((ip[0] >> 4) != 4 || ihl < 20 || tl < ihl || tl > len - 14) return;
    if (nu_get16(ip + 6) & 0x3FFF) return;    /* a fragment */
    uint32_t src = nu_get32(ip + 12), dst = nu_get32(ip + 16);
    const uint8_t *p = ip + ihl;
    uint32_t n = tl - ihl;
    switch (ip[9]) {
    case 1: nu_icmp(dst, p, n); break;
    case 6: if (src == NU_GUEST) nu_tcp_in(src, dst, p, n); break;
    case 17: if (n >= 8) nu_udp_in(dst, p, n); break;
    }
}

/* Socket work, from machine_poll(): at most every NU_POLL_GAP ns. */
#define NU_POLL_GAP 500000ULL
/* When net_poll() last looked at the host sockets (host_ns()), for a
 * platform that wakes the vCPU when a socket has something (vslop.c's
 * net_watch_thread()): it waits until the gap has passed before it kicks,
 * so a kick is not spent on a pass that returns at once. Written with the
 * device lock held, read without it (aligned 64-bit; a stale value only
 * moves one kick by up to one gap). */
static volatile uint64_t net_polled_at;
static void net_poll(void)
{
    if (!nu.ready) return;
    if (g_net_virtio) vnet_poll();   /* a long transmit batch's rest */
    net_backend_flush();   /* frames that came in without a flush after them */
    for (NuTcp *c; (c = nu.aq.head); ) { nu_aq_del(c); nu_tcp_attn(c); }   /* what the sender left */
    uint64_t now = host_ns();
    nu_stat_line(now);
    if (nu_age(now, nu.t_poll) < NU_POLL_GAP) return;
    nu.t_poll = now;
    net_polled_at = now;
    if (net_card_rx_room(2)) {   /* echo replies from the outside */
        uint32_t from;
        int k;
        while ((k = host_ping_recv(&from, nu.fb + 34, 1472)) >= 8) {
            uint8_t *r = nu.fb + 34;
            r[0] = 0; r[1] = 0; r[2] = r[3] = 0;
            nu_put16(r + 2, csum_fold(csum_add(0, r, (uint32_t)k)));
            nu_ip_out(from, 1, (uint32_t)k);
            if (!net_card_rx_room(2)) break;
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
    if (net_card_rx_room(2))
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
                    nu_tcp_rst(c->rip, c->rport, c->gport, 0, c->rcv_nxt, 1);
                    nu_tcp_free(c);
                    continue;
                }
                c->state = NU_OPEN;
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
            int idle = nu_age(now, c->t_data) > 1000000000ULL;
            if (c->tx.p && !c->tx.n && (idle || c->host_eof)) nu_ring_free(&c->tx);
            if (c->rx.p && !c->rx.n && !c->sbusy && (idle || c->guest_fin)) nu_ring_free(&c->rx);
        }
    }
    if (!nu.sthread) nu_send_sync();
    NU_FOR_UDP(u)
        if (u->used && nu_age(now, u->t_active) > 60000000000ULL) nu_udp_close(u);
}

/* Something to do soon? The platform polls more often while connections are open. */
static int net_active(void)
{
    if (!nu.ready) return 0;
    if (nu.tcp.live || nu.udp.live) return 1;
    return host_ping_busy();
}

static void net_backend_reset(void)
{
    nu.pend_n = 0;
    NU_FOR_TCP(c) if (c->used) nu_tcp_free(c);
    NU_FOR_UDP(u) if (u->used) nu_udp_close(u);
    nu.gmac_known = 0;
    if (nu.ready) return;
    if (!host_net_init()) { fprintf(stderr, "vslop: cannot start host networking; the network card has no connection\n"); return; }
    nu.dns = host_dns_server();
    if (!nu.dns) fprintf(stderr, "vslop: no DNS server found on the host; DNS through 10.0.2.3 will not answer\n");
    nu.iss_seed = (uint32_t)host_ns();
    nu.ready = 1;
    /* the sender: its event first (it reads nu.sev without the lock), then the thread */
    if ((nu.sev = host_event_new()) != NULL && host_thread(nu_sender_main, NULL)) nu.sthread = 1;
    else fprintf(stderr, "vslop: no thread for network sends; they run on the virtual CPU's thread\n");
}

/* -net VALUE: "none", or "user" followed by any of ",nohost",
 * ",model=e1000e", ",model=virtio". 0 = not understood. */
static int net_option(const char *m)
{
    if (!strcmp(m, "none")) { g_net = g_net_nohost = 0; return 1; }
    if (strncmp(m, "user", 4) || (m[4] && m[4] != ',')) return 0;
    int nohost = 0, virt = VNET_DEFAULT;
    for (const char *p = m + 4; *p; ) {
        p++;   /* the comma */
        size_t n = strcspn(p, ",");
        if (n == 6 && !strncmp(p, "nohost", 6)) nohost = 1;
        else if (n == 12 && !strncmp(p, "model=virtio", 12)) virt = 1;
        else if (n == 12 && !strncmp(p, "model=e1000e", 12)) virt = 0;
        else return 0;
        p += n;
    }
    g_net = 1; g_net_nohost = nohost; g_net_virtio = virt;
    return 1;
}
