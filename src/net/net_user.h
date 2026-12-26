/* SPDX-License-Identifier: GPL-3.0-or-later */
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
 *    DNS server (host_dns_server()), unless the NAT answers it itself
 *    (restrict=isolated, DNS control: net_dnsctl.h).
 *  - TCP: the guest's connections are terminated here, in a small TCP of our
 *    own (window scaling both ways when the guest offers it; no SACK or
 *    timestamps; go-back-N retransmission), and their data is relayed over
 *    a host socket connected to the same address and port.
 * IPv6 (0.4): net_ip6.h; its TCP and UDP use the same code below.
 * Not done: IP fragments, ICMP other than echo (no "unreachable" or
 * "time exceeded" back to the guest, so traceroute shows nothing),
 * connections from the outside in (port forwarding).
 *
 * Where the guest may go: net_nohost.h (the host only with `,host`; the
 * LAN unless `,restrict=internet`; `,restrict=hostonly|isolated`).
 * A card on an internal network (`internal=NAME`, net_inet.h) has no NAT:
 * the entry points below hand its frames to net_inet.c instead.
 * Packet capture of a card: net_pcap.h.
 *
 * How many connections (review S5, CODING.md 2.5). Each is a host socket,
 * so the guest must not be able to use up the host's descriptors or its
 * ephemeral ports. A Windows desktop with a browser keeps hundreds open (a
 * fixed table of 64 broke web pages), so the limits are wide:
 *  - TCP: at most NU_TCP_MAX connections; at the cap the one quiet for
 *    longest is reset if it has been quiet NU_EVICT_IDLE_NS, else the new
 *    one is refused (reset). New connections: NU_CONN_RATE a second in
 *    bursts of NU_CONN_BURST, and at most NU_CONNECTING_MAX connects in
 *    progress; over those a SYN gets no answer and the guest sends it
 *    again (nu_tcp_admit()).
 *  - UDP: one host socket per guest port, at most NU_UDP_MAX; at the cap
 *    the one quiet for longest is closed. Each also closes after 60 s quiet.
 *  - the host itself: when it will not give a socket, the guest's
 *    connection is reset.
 *  - all of it inside the host descriptor budget shared with virtio-fs
 *    (src/core/fd_budget.h; nu_sockets_open() is the NAT's count): out of
 *    budget counts as the cap above (TCP: the quietest goes if quiet
 *    long enough, else reset; UDP: the quietest goes).
 *  The limits are fields of `nu` (tests set their own before
 *  net_backend_reset()).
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
#ifndef VSLOP_NET_NET_USER_H
#define VSLOP_NET_NET_USER_H
#include "core/base.h"
/* Card 0's network; card i (-nic, below) has 10.0.(2+i).0/24 with the
 * same host numbers. g_net_base is the selected card's (net_select()). */
extern uint32_t g_net_base;
#define NU_NET      (g_net_base)          /* 10.0.2.0/24 */
#define NU_GW       (g_net_base | 2u)
#define NU_DNS      (g_net_base | 3u)
#define NU_GUEST    (g_net_base | 15u)
#ifndef NU_BUF_BUDGET
#define NU_BUF_BUDGET (256u << 20)   /* all connections' buffers together (tests make it smaller) */
#endif
#ifndef NU_SEND_MAX
#define NU_SEND_MAX (64u << 10)   /* most bytes one host send() takes: the window reopens as they go */
#endif
#define NU_TCP_MAX        1024u   /* open TCP connections (host sockets) */
#define NU_CONNECTING_MAX  128u   /* of them, connects still in progress */
#define NU_CONN_RATE       100u   /* new TCP connections a second... */
#define NU_CONN_BURST      400u   /* ...in bursts of up to this many */
#define NU_UDP_MAX         512u   /* UDP sockets (one per guest port) */
#define NU_EVICT_IDLE_NS 10000000000ull   /* at the TCP cap: reset one quiet this long */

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
    /* IPv6 (net_ip6.h): the remote address and the guest's own, as the
     * guest sent them; rip is then only their hash */
    int v6;
    uint8_t rip6[16], gip6[16];
} NuTcp;

/* A pool of records of one kind: grows, never shrinks, never frees one. */
typedef struct {
    void **rec; uint32_t n, cap;  /* rec[0..n): every record made so far */
    void **hash; uint32_t hn;     /* buckets, a power of two (0 = none yet) */
    uint32_t live;                /* records in use */
} NuPool;
struct nu_state {
    NuPool tcp, udp;
    uint64_t buf_bytes;            
    int budget_warned;
    uint8_t gmac[6]; int gmac_known;
    uint16_t ip_id;
    uint32_t dns;                  
    uint64_t t_dns_refresh;
    /* host_ns() when this NAT wants its next pass over the host sockets
     * (0: none): set at the end of each pass from its timers, moved
     * earlier by what happens between passes (nu_wake_by()). Written with
     * the device lock held, read without it by net_next_at(). */
    volatile uint64_t t_wake;
    int guest_sent;                /* frames from the guest since the last net_poll(): a pass now */
    int out_blocked;               /* a segment to the guest did not fit in the card this pass */
    int ready, ping_off;           
    uint8_t fb[65536 + 128];       
    uint32_t iss_seed;             /* initial sequence numbers if host_random() fails */
    /* the host-socket limits (see the top) and their state */
    uint32_t tcp_max, udp_max, connecting_max, conn_rate, conn_burst;
    uint32_t tcp_connecting;       /* TCP records in NU_CONNECTING */
    uint64_t conn_credit, conn_t;  /* the rate's token bucket: credit in 1e9ths of a connection, last refill */
    int conn_warned, tcp_cap_warned, udp_cap_warned;
    uint64_t udp_evicted;
    uint64_t budget_refused;     /* new sockets refused for the shared descriptor budget (fd_budget.h) */
     
    NuTcp **pend; uint32_t pend_n, pend_cap;
     
    NuList sq;                     
    NuList aq;                     
    void *sev;                     
    int sthread;                   
    int sidle;                     
};
extern struct nu_state nu;
static const uint8_t nu_mac[6] = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 };
#define NU_FOR_TCP(c) for (uint32_t nu_i_ = 0; nu_i_ < nu.tcp.n; nu_i_++) \
                          for (NuTcp *c = (NuTcp *)nu.tcp.rec[nu_i_]; c; c = NULL)
uint16_t nu_get16(const uint8_t *p);
uint32_t nu_get32(const uint8_t *p);
void nu_put16(uint8_t *p, uint32_t v);
void nu_put32(uint8_t *p, uint32_t v);
int net_card_receive(const uint8_t *f, uint32_t n);
int net_card_room(uint32_t frames);   /* the selected card can take this many frames now */
#ifndef NU_TO_GUEST                  /* a test may catch the frames instead */
#define NU_TO_GUEST(f, n) net_card_receive((f), (n))
#endif
struct nus_state {
    uint64_t seg, seg_b;                   
    uint64_t snd, snd_b, snd_full, snd_ns;    
    uint64_t rcv, rcv_b;                   
    uint64_t polls;                        /* passes over the host sockets */
    uint64_t busy_close, busy_grow;        
    uint64_t evicted, slowed;              /* TCP: reset at the cap; SYNs left unanswered by nu_tcp_admit() */
};
extern struct nus_state nus;
#define TH_SYN 0x02
#define TH_ACK 0x10
uint32_t nu_wnd(const NuTcp *c);
NuTcp *nu_tcp_find(uint32_t rip, uint16_t gport, uint16_t rport);
/* ------------------------------------------------- the sender
 * Guest bytes to the host. The vCPU side: nu_tcp_queue(). The sender's
 * side: nu_job_take(), the send with no lock held, nu_job_done(). See the
 * top of the file for who may touch what. */
typedef struct { NuTcp *c; intptr_t s; const uint8_t *p; uint32_t k; } NuJob;
int nu_job_take(NuJob *j);
int nu_job_send(const NuJob *j);
int nu_job_done(NuJob *j, int r, uint64_t ns);
void net_backend_flush(void);
int net_backend_whole_tso(void);
/* For net_ip6.c (the selected card): its NAT state, a frame to the guest
 * (NU_TO_GUEST), and the guest's IPv6 TCP and UDP. */
struct Nip6Pkt;
struct nu_state *nu_selected(void);
int nu_to_guest(const uint8_t *f, uint32_t n);
void nu6_tcp_in(const struct Nip6Pkt *k);
void nu6_udp_in(const struct Nip6Pkt *k);
void net_backend_tx(const uint8_t *f, uint32_t len);
void net_poll(void);
/* How often net_poll() may look at the host sockets for what the network
 * sent: a token bucket of NU_POLL_BURST passes, one more every NU_POLL_GAP
 * ns (2000 a second). An isolated reply gets its pass at once; a flood
 * gets no more than the rate. The guest's own frames do not wait for it
 * (it spends its own CPU), and a frame the guest sent pays for the
 * pass that brings its reply (net_watch_news()). */
#define NU_POLL_GAP 500000ULL
#define NU_POLL_BURST 4
/* how often a running NAT asks the host for its DNS server again (0.4.3: a
 * guest started while the host was offline, or after a network change) */
#define NU_DNS_REFRESH_NS 5000000000ULL
/* Something to poll every millisecond: an internal network, a bridged
 * card, a bandwidth limit's queue - and the NAT's connections when the
 * platform does not watch its sockets (no net_watch_set(), or
 * net_watch_lost()). Read without the lock. */
int net_active(void);
/* When the NATs want their next pass (host_ns(); 0 = none): their timers
 * (retransmission, zero-window probe, buffers and records given back),
 * soon after a segment did not fit in the card, or the moment news from
 * a socket gets its turn in the bucket (NU_POLL_GAP). The platform's
 * timer wakes CPU 0 then. Read without the lock. */
uint64_t net_next_at(void);
/* A platform that wakes CPU 0 itself when a NAT socket or ping reply has
 * news (src/vslop.c, src/vslop_kvm.c: net_watch_thread()) says so once,
 * before the first NAT starts, with wake(): CPU 0 to machine_poll() soon,
 * from any thread, the device lock not held (the sender thread calls it).
 * A socket it could not watch: net_watch_lost(), and the NAT is polled
 * every millisecond again while connections are open (fail closed). */
void net_watch_set(void (*wake)(void));
void net_watch_lost(void);
/* That platform's watching thread, when a NAT socket or ping has news:
 * 0 = wake CPU 0 now (net_poll() will make the pass), else the ns to
 * sleep before asking again (the bucket above is empty; it never asks
 * to spin). Only that one thread calls it. */
uint64_t net_watch_news(uint64_t now);
void net_backend_reset(void);
int net_option(const char *m);
uint32_t nu_sockets_open(void);

/* ------------------------------------------------- more cards (-nic)
 * "-nic user[,host|,nohost][,restrict=...][,model=virtio|e1000e][,mac=M][,ipv6=on|off]
 * [,capture=FILE][,dns-hosts=FILE][,dns=sinkhole:IP][,redirect=...]" (net_ip6.h,
 * net_pcap.h, net_dnsctl.h)
 * adds a card beside -net's (card 0), up to NET_CARDS in all. Each card
 * has a NAT of its own (its own connections, DHCP, network 10.0.(2+i).0/24:
 * the guest gets 10.0.(2+i).15, gateway .2, DNS .3) and its own host
 * access settings; card i's virtio-net/e1000e sits at PCI 00:(14h+i).0
 * with MAC 52:54:00:12:34:(56h+i), or ,mac=XX:XX:XX:XX:XX:XX (0.4: a
 * unicast address, not all zero; vslop clone gives each card a new one).
 * At most one card is an e1000e. Pings
 * to the outside go through card 0 only (one host ping socket).
 *
 * How: every per-card state (the NAT's `nu`, virtio-net's `vn`, the
 * g_net_* settings, g_net_base) belongs to the card net_select() chose
 * last; each entry point that comes from one card (its register
 * accesses, queue kicks, reset, the NAT's poll and sender for it) selects
 * that card first, under the device lock. With no -nic nothing is ever
 * switched: one card works exactly as before. Snapshots hold every card
 * (section VNT0, dev_virtio_net.c); the NATs' connections are closed on
 * load. */
#define NET_CARDS 4
#define NET_SLOT0 0x14                /* card i >= 1 at PCI device NET_SLOT0 + i */
typedef struct { int virtio, nohost, restrict_; int has_mac; uint8_t mac[6]; } NetCard;   /* mac: ,mac= (0.4) */
extern NetCard net_cards[NET_CARDS];
extern int net_nextra;                /* cards added with -nic (1..NET_CARDS-1 when present) */
extern int net_cur;                   /* the selected card */
int nic_option(const char *m);        /* -nic VALUE: 0 = not understood */
/* -net/-nic's VALUE for `card` (0: -net) into *c, err saying what is
 * wrong (empty: not understood at all). 1 = ok. For tests: net_option()
 * and nic_option() are this, and then die() with err. */
int net_parse_card(const char *m, int card, NetCard *c, char *err, size_t errn);
void net_select(int card);
int net_ncards(void);                 /* cards in the machine (0 without -net user) */
int net_card_virtio(int card);        /* card's model: 1 virtio-net, 0 e1000e */
void net_card_mac(int card, uint8_t mac[6]);
#define NIC_USAGE \
    "  -nic user[,host][,restrict=...][,model=...][,mac=M][,capture=FILE][,dns-...]  one more network card\n" \
    "            beside -net's (up to 4), with a NAT of its own: card N's guest address\n" \
    "            is 10.0.(2+N).15, gateway 10.0.(2+N).2 (card 0: -net, 10.0.2.15)\n" \
    "  -nic internal=NAME[,model=...][,mac=...][,capture=FILE]  one more card,\n" \
    "            on internal network NAME (as -net internal=NAME)\n" \
    "  -nic bridge,ifname=NAME[,model=...][,mac=...]  one more card, bridged (as -net)\n"

#endif /* VSLOP_NET_NET_USER_H */
