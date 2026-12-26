/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net.c - vslbench64's network tests: a minimal IPv4 stack (Ethernet, ARP,
 * DHCP client, IPv4, ICMP echo, UDP) on the card nic.c found, talking to
 * `vslbench-host -net-server` (hostnet.c, protocol in netproto.h) through
 * the VM program's NAT.
 *
 *   net_ping_gw      us      ICMP echo to the gateway, round trip
 *   net_udp_rtt      us      64-byte UDP echo with the server, round trip
 *   net_udp_tx_pps   pkt/s   64-byte datagrams to the server, as counted there
 *   net_udp_tx_mbps  Mbit/s  1400-byte datagrams, payload bytes counted there
 *   net_udp_rx_mbps  Mbit/s  the server sends 1400-byte datagrams for the test's time
 *   net_doorbell     ns      one doorbell write on the idle transmit ring
 *
 * Finding the server: after DHCP, a HELLO to the gateway, the DHCP server,
 * .1 and .2 of the subnet (VMware: the host's VMnet8 adapter is .1) and
 * 192.0.2.1 (for vslop's `redirect=192.0.2.1:5201-PORT`); the first that
 * answers is the server. Without DHCP: 10.0.2.15/24, gateway 10.0.2.2.
 *
 * Everything that arrives is untrusted: each header's lengths are checked
 * against what arrived before anything is read, fragments and anything
 * not addressed to us are dropped, and only answers to what we asked are
 * taken (the DHCP transaction id, the ping id, the server's address, port
 * and the test's session).
 */
#include "kernel.h"
#include "nic.h"
#include "netproto.h"

#define PING_ID 0xB640
#define TEST_NET 0xC0000201u        /* 192.0.2.1 */

static struct nic_info ni;
static int net_ok;                  /* card up, address known */
static char net_why[48] = "not started";
static uint32_t my_ip, my_mask, gw_ip, dhcp_srv, srv_ip;
static uint16_t srv_port = NP_PORT;
static uint64_t cookie;
static int by_dhcp;

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static int same(const void *a, const void *b, unsigned n)
{
    const uint8_t *x = a, *y = b;
    while (n--) if (*x++ != *y++) return 0;
    return 1;
}
static uint64_t ms_tsc(uint32_t ms) { return (uint64_t)(tsc_hz * ms / 1000.0); }
static double na(const char *why) { b_snprintf(b_note, sizeof b_note, "%s", why); return B_NAV; }
static void ipstr(char *o, unsigned n, uint32_t a)
{
    b_snprintf(o, n, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
}

static uint16_t csum(const uint8_t *p, uint32_t n)
{
    uint32_t s = 0;
    for (uint32_t i = 0; i + 1 < n; i += 2) s += g16(p + i);
    if (n & 1) s += (uint32_t)p[n - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}

/* ------------------------------------------------------------ receive state */

static struct { uint32_t ip; uint8_t mac[6]; } arpc[8];
static unsigned arp_next;
static volatile int ping_seq_got = -1;
static volatile uint32_t dh_xid, dh_state, dh_yi, dh_sid, dh_mask, dh_router;
static volatile uint32_t sess, echo_seq_got;
static volatile int disc_on, rep_got, bl_end;
static uint32_t disc_c[5];          /* the addresses HELLO went to (0: skipped) */
static volatile uint64_t rep_pkts, rep_bytes, bl_pkts, bl_bytes, bl_first, bl_last, bl_firstlen;

static void arp_learn(uint32_t ip, const uint8_t *mac)
{
    if (!ip || (mac[0] & 1)) return;
    for (unsigned i = 0; i < 8; i++)
        if (arpc[i].ip == ip) { memcpy(arpc[i].mac, mac, 6); return; }
    arpc[arp_next].ip = ip;
    memcpy(arpc[arp_next].mac, mac, 6);
    arp_next = (arp_next + 1) % 8;
}
static int arp_find(uint32_t ip, uint8_t *mac)
{
    for (unsigned i = 0; i < 8; i++)
        if (ip && arpc[i].ip == ip) { memcpy(mac, arpc[i].mac, 6); return 1; }
    return 0;
}

/* ------------------------------------------------------------ send */

static uint8_t txf[NIC_FRAME_MAX];
static void on_frame(const uint8_t *f, uint32_t len);

static int send_frame(const uint8_t *f, uint32_t len)
{
    uint64_t lim = rdtsc() + ms_tsc(200);
    while (nic_send(f, len) < 0) {
        nic_poll(on_frame, 64);
        if (rdtsc() > lim) return -1;
    }
    return 0;
}

/* Ethernet + IPv4 headers for `plen` bytes of protocol data; the frame's length */
static uint32_t ip_hdr(uint8_t *f, const uint8_t *dmac, uint32_t src, uint32_t dst, uint8_t proto, uint32_t plen)
{
    memcpy(f, dmac, 6);
    memcpy(f + 6, ni.mac, 6);
    p16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    ip[0] = 0x45; ip[1] = 0;
    p16(ip + 2, (uint16_t)(20 + plen));
    p16(ip + 4, 0); p16(ip + 6, 0x4000);                         /* id 0, don't fragment */
    ip[8] = 64; ip[9] = proto;
    p16(ip + 10, 0);
    np_put32(ip + 12, src); np_put32(ip + 16, dst);
    p16(ip + 10, csum(ip, 20));
    return 34 + plen;
}
/* a UDP datagram whose payload the caller wrote at f + 42 (checksum 0: none, valid over IPv4) */
static uint32_t udp_hdr(uint8_t *f, const uint8_t *dmac, uint32_t src, uint32_t dst, uint16_t sp, uint16_t dp, uint32_t plen)
{
    uint8_t *u = f + 34;
    p16(u, sp); p16(u + 2, dp); p16(u + 4, (uint16_t)(8 + plen)); p16(u + 6, 0);
    return ip_hdr(f, dmac, src, dst, 17, 8 + plen);
}

static void arp_send(int op, const uint8_t *tmac, uint32_t tip)
{
    static const uint8_t bc[6] = { 255, 255, 255, 255, 255, 255 };
    uint8_t f[42];
    memcpy(f, op == 1 ? bc : tmac, 6);
    memcpy(f + 6, ni.mac, 6);
    p16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    p16(a, 1); p16(a + 2, 0x0800); a[4] = 6; a[5] = 4; p16(a + 6, (uint16_t)op);
    memcpy(a + 8, ni.mac, 6); np_put32(a + 14, my_ip);
    if (op == 1) kmemset(a + 18, 0, 6); else memcpy(a + 18, tmac, 6);
    np_put32(a + 24, tip);
    nic_send(f, sizeof f);          /* not send_frame(): this runs inside nic_poll() too; a full ring drops it */
}

#define WAIT(cond, ms) ({ uint64_t lim_ = rdtsc() + ms_tsc(ms); int ok_ = 0;          \
        for (;;) { nic_poll(on_frame, 64); if (cond) { ok_ = 1; break; }             \
                   if (rdtsc() > lim_) break; } ok_; })

/* the MAC for the next hop to ip: 0 when known within `ms` */
static int resolve(uint32_t ip, uint8_t *mac, uint32_t ms)
{
    if (ip == 0xFFFFFFFFu) { kmemset(mac, 0xFF, 6); return 0; }
    uint32_t hop = (ip ^ my_ip) & my_mask ? gw_ip : ip;
    for (uint32_t t = 0; t < ms; t += 100) {
        if (arp_find(hop, mac)) return 0;
        arp_send(1, 0, hop);
        if (WAIT(arp_find(hop, mac), 100)) return 0;
    }
    return -1;
}

/* ------------------------------------------------------------ receive */

static void dhcp_in(const uint8_t *p, uint32_t len)
{
    if (len < 240 || p[0] != 2 || np_get32(p + 4) != dh_xid || !same(p + 28, ni.mac, 6) ||
        np_get32(p + 236) != 0x63825363u) return;
    uint32_t type = 0, sid = 0, mask = 0, router = 0;
    for (uint32_t i = 240; i < len; ) {
        uint8_t c = p[i];
        if (c == 0) { i++; continue; }
        if (c == 255 || i + 1 >= len) break;
        uint32_t l = p[i + 1];
        if (i + 2 + l > len) break;
        const uint8_t *v = p + i + 2;
        if (c == 53 && l >= 1) type = v[0];
        else if (c == 54 && l == 4) sid = np_get32(v);
        else if (c == 1 && l == 4) mask = np_get32(v);
        else if (c == 3 && l >= 4) router = np_get32(v);
        i += 2 + l;
    }
    uint32_t yi = np_get32(p + 16);
    if (!yi || yi == 0xFFFFFFFFu) return;
    if (type == 2 && dh_state == 0) {
        dh_yi = yi; dh_sid = sid; dh_mask = mask; dh_router = router; dh_state = 1;
    } else if (type == 5 && dh_state == 1 && yi == dh_yi) {
        if (mask) dh_mask = mask;
        if (router) dh_router = router;
        dh_state = 2;
    } else if (type == 6 && dh_state == 1) {
        dh_state = 3;
    }
}

static void np_in(uint32_t src, uint16_t sp, const uint8_t *p, uint32_t len)
{
    int op = np_op(p, len);
    if (!op || np_get32(p + 8) != sess) return;
    (void)src;
    if (op == NP_HELLO_OK) {                                     /* seq: which address we asked */
        uint32_t k = np_get32(p + 12);
        if (disc_on && !srv_ip && k >= 1 && k <= 5 && disc_c[k - 1]) {
            srv_ip = disc_c[k - 1]; srv_port = sp; cookie = np_get64(p + 16);
        }
        return;
    }
    /* the server by its port and cookie, not its address: QEMU's NAT answers
     * for 10.0.2.2 from 10.0.2.2 or from 127.0.0.1 */
    if (sp != srv_port || np_get64(p + 16) != cookie) return;
    switch (op) {
    case NP_ECHO_R: echo_seq_got = np_get32(p + 12); break;
    case NP_SINK_REPORT: rep_pkts = np_get64(p + 32); rep_bytes = np_get64(p + 40); rep_got = 1; break;
    case NP_BLAST_DATA:
        if (!bl_pkts) { bl_first = rdtsc(); bl_firstlen = len; }
        bl_last = rdtsc();
        bl_pkts++; bl_bytes += len;
        break;
    case NP_BLAST_END: bl_end = 1; break;
    }
}

static void on_frame(const uint8_t *f, uint32_t len)
{
    if (len < 14 || (!same(f, ni.mac, 6) && !(f[0] == 0xFF && f[1] == 0xFF && f[2] == 0xFF &&
                                                f[3] == 0xFF && f[4] == 0xFF && f[5] == 0xFF))) return;
    uint16_t type = g16(f + 12);
    const uint8_t *p = f + 14;
    len -= 14;
    if (type == 0x0806) {
        if (len < 28 || g16(p) != 1 || g16(p + 2) != 0x0800 || p[4] != 6 || p[5] != 4) return;
        uint32_t spa = np_get32(p + 14), tpa = np_get32(p + 24);
        if (spa && spa != my_ip) arp_learn(spa, p + 8);
        if (g16(p + 6) == 1 && my_ip && tpa == my_ip && spa) arp_send(2, p + 8, spa);
        return;
    }
    if (type != 0x0800 || len < 20 || (p[0] >> 4) != 4) return;
    uint32_t ihl = (p[0] & 15) * 4u, tot = g16(p + 2);
    if (ihl < 20 || tot < ihl || tot > len || (g16(p + 6) & 0x3FFF) || csum(p, ihl)) return;
    uint32_t src = np_get32(p + 12), dst = np_get32(p + 16);
    if (my_ip && dst != my_ip && dst != 0xFFFFFFFFu && dst != (my_ip | ~my_mask)) return;
    const uint8_t *q = p + ihl;
    uint32_t ql = tot - ihl;
    if (p[9] == 1) {                                             /* ICMP echo reply to our ping */
        if (ql >= 8 && q[0] == 0 && q[1] == 0 && g16(q + 4) == PING_ID) ping_seq_got = g16(q + 6);
    } else if (p[9] == 17 && ql >= 8) {
        uint32_t ul = g16(q + 4);
        if (ul < 8 || ul > ql) return;
        uint16_t sp = g16(q), dp = g16(q + 2);
        if (sp == 67 && dp == 68) dhcp_in(q + 8, ul - 8);
        else if (dp == NP_CLIENT_PORT && my_ip) np_in(src, sp, q + 8, ul - 8);
    }
}

/* ------------------------------------------------------------ DHCP, server */

static void dhcp_send(int type)
{
    static const uint8_t bc[6] = { 255, 255, 255, 255, 255, 255 };
    uint8_t *d = txf + 42;
    kmemset(d, 0, 300);
    d[0] = 1; d[1] = 1; d[2] = 6;
    np_put32(d + 4, dh_xid);
    p16(d + 10, 0x8000);                                         /* answer by broadcast */
    memcpy(d + 28, ni.mac, 6);
    np_put32(d + 236, 0x63825363u);
    uint8_t *o = d + 240;
    *o++ = 53; *o++ = 1; *o++ = (uint8_t)type;
    if (type == 3) {
        *o++ = 50; *o++ = 4; np_put32(o, dh_yi); o += 4;
        *o++ = 54; *o++ = 4; np_put32(o, dh_sid); o += 4;
    }
    *o++ = 55; *o++ = 2; *o++ = 1; *o++ = 3;                     /* want: netmask, router */
    *o = 255;
    send_frame(txf, udp_hdr(txf, bc, 0, 0xFFFFFFFFu, 68, 67, 300));
}

static int dhcp(void)
{
    for (int a = 0; a < 4; a++) {
        dh_xid = (uint32_t)rdtsc() ^ 0x5B64D0C0u;
        dh_state = 0;
        dhcp_send(1);                                            /* DISCOVER */
        if (!WAIT(dh_state == 1, 1500)) continue;
        for (int r = 0; r < 3 && dh_state == 1; r++) {
            dhcp_send(3);                                        /* REQUEST */
            WAIT(dh_state != 1, 1000);
        }
        if (dh_state != 2) continue;
        my_ip = dh_yi;
        my_mask = dh_mask ? dh_mask : 0xFFFFFF00u;
        gw_ip = dh_router ? dh_router : dh_sid;
        dhcp_srv = dh_sid;
        return 0;
    }
    return -1;
}

static void hello(uint32_t to, uint32_t k)
{
    uint8_t mac[6];
    if (resolve(to, mac, 200)) return;
    uint8_t *p = txf + 42;
    kmemset(p, 0, NP_MIN);
    np_hdr(p, NP_HELLO, sess, k, 0);
    send_frame(txf, udp_hdr(txf, mac, my_ip, to, NP_CLIENT_PORT, NP_PORT, NP_MIN));
}

static void find_server(void)
{
    uint32_t net = my_ip & my_mask, c[5] = { gw_ip, dhcp_srv, net | 1, net | 2, TEST_NET };
    for (int i = 0; i < 5; i++) {
        int dup = !c[i] || c[i] == my_ip;
        for (int j = 0; j < i; j++) dup |= c[j] == c[i];
        disc_c[i] = dup ? 0 : c[i];
    }
    sess = (uint32_t)rdtsc();
    disc_on = 1;
    for (int round = 0; round < 3 && !srv_ip; round++)
        for (int i = 0; i < 5 && !srv_ip; i++) {
            if (!disc_c[i]) continue;
            hello(disc_c[i], (uint32_t)i + 1);
            WAIT(srv_ip, 300);
        }
    disc_on = 0;
}

static void net_up(void *arg)
{
    (void)arg;
    char why[48];
    if (nic_init(&ni, why, sizeof why)) { b_snprintf(net_why, sizeof net_why, "%s", why); return; }
    kprintf("network: %s %04x:%04x at %02x:%02x.%x (%s), MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
            ni.model, ni.ven, ni.dev, ni.bus, ni.slot, ni.fn, ni.driver,
            ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
    by_dhcp = !dhcp();
    if (!by_dhcp) { my_ip = 0x0A00020Fu; my_mask = 0xFFFFFF00u; gw_ip = 0x0A000202u; }
    net_ok = 1;
    find_server();
    char a[16], g[16], s[16];
    ipstr(a, sizeof a, my_ip); ipstr(g, sizeof g, gw_ip); ipstr(s, sizeof s, srv_ip);
    kprintf("network: %s (%s), gateway %s, server %s\n", a, by_dhcp ? "DHCP" : "no DHCP answer: fixed",
            g, srv_ip ? s : "none (vslbench-host -net-server)");
}

/* ------------------------------------------------------------ tests */

static double t_ping(const btest *t)
{
    (void)t;
    if (!net_ok) return na(net_why);
    uint8_t mac[6];
    if (resolve(gw_ip, mac, 500)) return na("gateway: no ARP answer");
    double sum = 0;
    uint64_t ok = 0, sent = 0, end = rdtsc() + ms_tsc((uint32_t)(b_seconds * 1000));
    while (rdtsc() < end && !(sent >= 3 && !ok)) {
        uint16_t seq = (uint16_t)sent++;
        uint8_t *q = txf + 34;
        kmemset(q, 0, 64);
        q[0] = 8; p16(q + 4, PING_ID); p16(q + 6, seq);
        p16(q + 2, csum(q, 64));
        uint32_t len = ip_hdr(txf, mac, my_ip, gw_ip, 1, 64);
        uint64_t t0 = rdtsc();
        if (send_frame(txf, len)) continue;
        if (WAIT(ping_seq_got == seq, 200)) { sum += (double)(rdtsc() - t0); ok++; }
    }
    return ok ? sum / (double)ok / tsc_hz * 1e6 : na("no reply");
}

static double t_rtt(const btest *t)
{
    (void)t;
    if (!net_ok) return na(net_why);
    if (!srv_ip) return na("no server");
    uint8_t mac[6];
    if (resolve(srv_ip, mac, 500)) return na("no ARP answer");
    sess = (uint32_t)rdtsc();
    double sum = 0;
    uint64_t ok = 0, sent = 0, end = rdtsc() + ms_tsc((uint32_t)(b_seconds * 1000));
    uint8_t *p = txf + 42;
    while (rdtsc() < end && !(sent >= 3 && !ok)) {
        uint32_t seq = (uint32_t)++sent;
        kmemset(p, 0, NP_MIN);
        np_hdr(p, NP_ECHO, sess, seq, cookie);
        uint32_t len = udp_hdr(txf, mac, my_ip, srv_ip, NP_CLIENT_PORT, srv_port, NP_MIN);
        uint64_t t0 = rdtsc();
        if (send_frame(txf, len)) continue;
        if (WAIT(echo_seq_got == seq, 200)) { sum += (double)(rdtsc() - t0); ok++; }
    }
    return ok ? sum / (double)ok / tsc_hz * 1e6 : na("no reply");
}

/* datagrams of `size` payload bytes to the server's sink for the test's time */
static double tx(uint32_t size, int mbps)
{
    if (!net_ok) return na(net_why);
    if (!srv_ip) return na("no server");
    uint8_t mac[6];
    if (resolve(srv_ip, mac, 500)) return na("no ARP answer");
    sess = (uint32_t)rdtsc();
    rep_got = 0;
    uint8_t *p = txf + 42;
    kmemset(p, 0, size);
    np_hdr(p, NP_SINK, sess, 0, cookie);
    uint32_t len = udp_hdr(txf, mac, my_ip, srv_ip, NP_CLIENT_PORT, srv_port, size), seq = 0;
    uint64_t t0 = rdtsc(), end = t0 + ms_tsc((uint32_t)(b_seconds * 1000));
    while (rdtsc() < end) {
        np_put32(p + 12, seq + 1);
        if (nic_send(txf, len) < 0) { nic_poll(on_frame, 64); continue; }   /* ring full */
        if (!(++seq & 31)) nic_poll(on_frame, 64);
    }
    uint64_t t1 = rdtsc();
    WAIT(0, 100);                                                /* let the last ones arrive */
    for (int i = 0; i < 5 && !rep_got; i++) {
        kmemset(p, 0, NP_MIN);
        np_hdr(p, NP_SINK_END, sess, seq, cookie);
        send_frame(txf, udp_hdr(txf, mac, my_ip, srv_ip, NP_CLIENT_PORT, srv_port, NP_MIN));
        WAIT(rep_got, 300);
    }
    if (!rep_got) return na("no report from the server");
    double s = (double)(t1 - t0) / tsc_hz;
    return mbps ? (double)rep_bytes * 8 / s / 1e6 : (double)rep_pkts / s;
}
static double t_tx_pps(const btest *t) { (void)t; return tx(NP_MIN, 0); }
static double t_tx_mbps(const btest *t) { (void)t; return tx(1400, 1); }

static double t_rx(const btest *t)
{
    (void)t;
    if (!net_ok) return na(net_why);
    if (!srv_ip) return na("no server");
    uint8_t mac[6];
    if (resolve(srv_ip, mac, 500)) return na("no ARP answer");
    sess = (uint32_t)rdtsc();
    bl_pkts = bl_bytes = 0; bl_end = 0;
    uint32_t ms = (uint32_t)(b_seconds * 1000);
    if (ms > NP_BLAST_MS_MAX) ms = NP_BLAST_MS_MAX;
    uint8_t *p = txf + 42;
    for (int i = 0; i < 3 && !bl_pkts; i++) {                    /* the same seq: the server blasts once */
        kmemset(p, 0, NP_MIN);
        np_hdr(p, NP_BLAST, sess, 1, cookie);
        np_put32(p + 24, 1400); np_put32(p + 28, ms);
        send_frame(txf, udp_hdr(txf, mac, my_ip, srv_ip, NP_CLIENT_PORT, srv_port, NP_MIN));
        WAIT(bl_pkts, 500);
    }
    if (!bl_pkts) return na("no data from the server");
    WAIT(bl_end, ms + 1000);
    double s = (double)(bl_last - bl_first) / tsc_hz;
    if (bl_pkts < 2 || s <= 0) return na("too few packets");
    return (double)(bl_bytes - bl_firstlen) * 8 / s / 1e6;
}

static uint64_t f_door(void *c, uint64_t n) { (void)c; nic_doorbell(n); return 0; }
static double t_door(const btest *t)
{
    (void)t;
    if (!net_ok) return na(net_why);
    WAIT(0, 50);                                                 /* the ring idle */
    double r = b_rate(f_door, 0, b_seconds);
    return r > 0 ? 1e9 / r : B_NAV;
}

void run_net_tests(void)
{
    static const btest list[] = {
        { "net_ping_gw",     "us",     t_ping, 0, 0 },
        { "net_udp_rtt",     "us",     t_rtt, 0, 0 },
        { "net_udp_tx_pps",  "pkt/s",  t_tx_pps, 0, 0 },
        { "net_udp_tx_mbps", "Mbit/s", t_tx_mbps, 0, 0 },
        { "net_udp_rx_mbps", "Mbit/s", t_rx, 0, 0 },
        { "net_doorbell",    "ns",     t_door, 0, 0 },
    };
    char why[64];
    if (bp_try(net_up, 0, 60, why, sizeof why)) {
        b_snprintf(net_why, sizeof net_why, "NIC setup: %s", why);
        net_ok = 0;
    }
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_run(&list[i]);
    if (ni.ven)
        b_env("net_nic", "%s %04x:%04x at %02x:%02x.%x driver %s", ni.model, ni.ven, ni.dev,
              ni.bus, ni.slot, ni.fn, ni.driver[0] ? ni.driver : "none");
    else
        b_env("net_nic", "none (%s)", net_why);
    if (net_ok) {
        char a[16], g[16], s[16];
        ipstr(a, sizeof a, my_ip); ipstr(g, sizeof g, gw_ip); ipstr(s, sizeof s, srv_ip);
        b_env("net_ip", "%s gw %s %s", a, g, by_dhcp ? "dhcp" : "fixed");
        b_env("net_server", "%s", srv_ip ? s : "none");
        if (srv_ip) b_env("net_server_port", "%u", srv_port);
    }
}
