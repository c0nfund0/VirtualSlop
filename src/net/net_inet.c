/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_inet.c - see net_inet.h. */
#include "net/net_inet.h"
#include "net/net_seal.h"
#include "net/net_user.h"
#include "core/sandbox.h"
#include "dev/dev_smbios.h"

#ifndef INET_TO_GUEST                 /* a test catches the frames instead */
#define INET_TO_GUEST(f, n) net_card_receive((f), (n))
#define INET_ROOM()         net_card_room(2)
#endif

const InetHost *inet_host;

typedef struct {
    int used;
    uint16_t port;                    /* its socket on 127.0.0.1 */
    uint8_t id[INET_ID];
    InetKey k;
    uint64_t seq;                     /* the highest frame sequence taken from it */
    uint64_t t_known, t_heard;        /* found (file or hello); last datagram that opened (0 = none yet) */
} InetPeer;

typedef struct {
    char name[INET_NAME_MAX + 1];     /* "" = not internal */
    int open;                         /* joined (inet_start()) */
    intptr_t s;
    uint16_t port;
    uint8_t id[INET_ID];
    InetKey k;
    uint64_t seq;                     /* our last frame's sequence */
    char dir[1024], file[1100];       /* the network's folder, our member file ("" once removed) */
    InetPeer peer[INET_PEERS_MAX];
    InetMacTab macs;
    uint64_t t_hello;
    /* live peers at the end of the last inet_poll(): written with the lock
     * held (ATOM_XCHG), read without it by inet_active() (ATOM_LOAD; a stale
     * value only changes how often the platform polls, for one poll) */
    atom_t nlive;
    int mac_made; uint8_t mac[6];
    uint64_t out, in, out_b, in_b;    /* frames to peers (each send), from peers */
    uint64_t full, toolong, bad, notready, nopeer;   /* dropped: socket full, length, refused, guest not ready, table full */
    uint8_t tx[INET_DGRAM_MAX], rx[INET_DGRAM_MAX + 1], pt[INET_DGRAM_MAX];
} InetCard;
static InetCard ic[NET_CARDS];

static int inet_live(const InetPeer *p, uint64_t now)
{
    return p->used && p->t_heard && (now < p->t_heard || now - p->t_heard < INET_LIVE_NS);
}
static uint64_t inet_age(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }

int inet_set(int card, const char *name, size_t n, char *err, size_t errn)
{
    if (card < 0 || card >= NET_CARDS) { snprintf(err, errn, "no network card %d", card); return 0; }
    if (!name) { ic[card].name[0] = 0; return 1; }
    if (!inet_name_ok(name, n)) {
        snprintf(err, errn, "internal=NAME: 1 to %u letters, digits, '-', '_' or '.' (not first or last; not a Windows device name)", INET_NAME_MAX);
        return 0;
    }
    memcpy(ic[card].name, name, n);
    ic[card].name[n] = 0;
    return 1;
}
int inet_on(int card) { return card >= 0 && card < NET_CARDS && ic[card].name[0]; }

void inet_card_mac(int card, uint8_t mac[6])
{
    if (card < 0 || card >= NET_CARDS) card = 0;
    InetCard *k = &ic[card];
    if (!k->mac_made) {
        static const uint8_t zero[16];
        uint8_t r[3];
        if (memcmp(g_uuid, zero, 16)) {   /* -uuid: the same MAC every start, another for each VM and card */
            uint8_t key[32] = { 0 }, nonce[12] = { 'v', 's', 'l', 'o', 'p', '-', 'm', 'a', 'c', 0, 0, 0 };
            memcpy(key, g_uuid, 16);   /* not a secret: a stable derivation, ChaCha20's key stream as the hash */
            nonce[11] = (uint8_t)card;
            seal_chacha20(key, nonce, 0, zero, r, sizeof r);
        } else if (!host_random(r, sizeof r)) {   /* not a secret: the clock will do */
            uint64_t t = host_ns() ^ (uint64_t)card << 40;
            r[0] = (uint8_t)t; r[1] = (uint8_t)(t >> 8); r[2] = (uint8_t)(t >> 16);
        }
        k->mac[0] = 0x52; k->mac[1] = 0x54; k->mac[2] = 0x00;
        memcpy(k->mac + 3, r, 3);
        k->mac_made = 1;
    }
    memcpy(mac, k->mac, 6);
}

/* ------------------------------------------------------------ peers */
static InetPeer *inet_peer_add(InetCard *k, uint16_t port, const uint8_t id[INET_ID], const uint8_t key[32], uint64_t now)
{
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) {
        InetPeer *p = &k->peer[i];
        if (p->used) continue;
        memset(p, 0, sizeof *p);
        p->used = 1; p->port = port; p->t_known = now;
        memcpy(p->id, id, INET_ID);
        inet_key_set(&p->k, key);
        return p;
    }
    return NULL;
}
static void inet_peer_drop(InetCard *k, InetPeer *p)
{
    inet_mac_forget(&k->macs, (int)(p - k->peer));
    memset(p, 0, sizeof *p);
}

/* One file of the folder, at start (host_list_dir()'s callback). */
typedef struct { InetCard *k; uint64_t now; int full; } InetScan;
static int inet_scan_one(void *ctx, const char *name)
{
    InetScan *sc = (InetScan *)ctx;
    InetCard *k = sc->k;
    uint8_t id[INET_ID], key[32];
    if (!inet_file_name(name, id) || !memcmp(id, k->id, INET_ID)) return 1;
    char path[1100], buf[INET_FILE_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", k->dir, name);
    if (n < 0 || (size_t)n >= sizeof path) return 1;
    HostFile f;
    int ro = 0;
    if (!host_open(&f, path, 0, &ro)) return 1;
    uint64_t sz = host_size(f);
    int ok = sz <= INET_FILE_MAX && host_pread(f, 0, buf, (uint32_t)sz);
    host_close(f);
    uint16_t port = 0;
    if (!ok || !inet_member_parse(buf, (size_t)sz, &port, key)) {
        vlog(LOG_WARN, "internal network %s: %s is not a member file; left alone", k->name, name);
        return 1;
    }
    uint16_t got;
    intptr_t t = inet_host->bind_lo(port, &got);
    if (t != -1) {   /* nobody holds its port: that vslop is gone */
        host_sock_close(t);
        inet_host->remove(path);
        return 1;
    }
    if (!inet_peer_add(k, port, id, key, sc->now)) sc->full = 1;
    return 1;
}

static void inet_exit_atexit(void) { inet_exit(); }
void inet_exit(void)
{
    for (int c = 0; c < NET_CARDS; c++)
        if (ic[c].file[0]) { inet_host->remove(ic[c].file); ic[c].file[0] = 0; }
}

static void inet_hex(char *out, const uint8_t *p, size_t n)
{
    static const char x[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = x[p[i] >> 4]; out[2 * i + 1] = x[p[i] & 15]; }
    out[2 * n] = 0;
}

static int inet_join_rest(InetCard *k, uint8_t key[32], char *err, size_t errn);
/* Join card c's network (see the top of net_inet.h). */
static int inet_join(int c, char *err, size_t errn)
{
    InetCard *k = &ic[c];
    char e[300];
    e[0] = 0;
    if (!inet_host->dir(k->name, k->dir, sizeof k->dir, e, sizeof e)) {
        snprintf(err, errn, "internal=%s: %s", k->name, e);
        return 0;
    }
    uint8_t key[32];
    if (!host_random(k->id, INET_ID) || !host_random(key, sizeof key)) {   /* fail closed: no guessable keys */
        snprintf(err, errn, "internal=%s: no random numbers from the system", k->name);
        return 0;
    }
    inet_key_set(&k->k, key);
    k->s = inet_host->bind_lo(0, &k->port);
    if (k->s == -1) {
        memset(key, 0, sizeof key);
        snprintf(err, errn, "internal=%s: cannot open a UDP socket on 127.0.0.1", k->name);
        return 0;
    }
    if (!inet_join_rest(k, key, err, errn)) {   /* wipes key */
        host_sock_close(k->s);
        k->s = -1;
        return 0;
    }
    k->open = 1;
    return 1;
}
/* inet_join()'s part once the socket is open: the files. */
static int inet_join_rest(InetCard *k, uint8_t key[32], char *err, size_t errn)
{
    /* our file first, then the others' */
    char idh[2 * INET_ID + 1], body[INET_FILE_MAX], path[sizeof k->file];
    inet_hex(idh, k->id, INET_ID);
    /* into a local first: k->file and k->dir are both members of the one
     * global ic[], and snprintf must not read and write it at once
     * (-Wrestrict, an error in CI's newer gcc) */
    int n = snprintf(path, sizeof path, "%s/%s.member", k->dir, idh);
    size_t bn = inet_member_format(body, sizeof body, k->port, key);
    memset(key, 0, 32);
    if (n < 0 || (size_t)n >= sizeof k->file || !bn) { k->file[0] = 0; snprintf(err, errn, "internal=%s: the folder's path is too long", k->name); return 0; }
    memcpy(k->file, path, (size_t)n + 1);   /* fits: n < sizeof k->file */
    if (!host_save_file(k->file, body, bn) || !inet_host->private_file(k->file)) {
        inet_host->remove(k->file);
        k->file[0] = 0;
        snprintf(err, errn, "internal=%s: cannot write %s/%s.member", k->name, k->dir, idh);
        return 0;
    }
    InetScan sc = { k, host_ns(), 0 };
    if (!host_list_dir(k->dir, inet_scan_one, &sc)) {
        snprintf(err, errn, "internal=%s: cannot read the folder %s", k->name, k->dir);
        return 0;
    }
    if (sc.full) {
        snprintf(err, errn, "internal=%s: the network has %u members already (at most %u)", k->name, INET_PEERS_MAX + 1, INET_PEERS_MAX + 1);
        return 0;
    }
    return 1;
}

int inet_start(char *err, size_t errn)
{
    int any = 0;
    for (int c = 0; c < net_ncards() && c < NET_CARDS; c++) {
        if (!inet_on(c)) continue;
        if (!inet_host) { snprintf(err, errn, "internal=%s: internal networks are not in this build", ic[c].name); return 0; }
        if (!any++) atexit(inet_exit_atexit);
        if (!inet_join(c, err, errn)) { inet_exit(); return 0; }
        sandbox_add(ic[c].dir, SBX_SOCKDIR);   /* our file is removed at exit */
        int peers = 0;
        for (unsigned i = 0; i < INET_PEERS_MAX; i++) peers += ic[c].peer[i].used;
        vlog(LOG_NOTE, "network card %d: internal network %s (127.0.0.1:%u), %d other member(s) found", c, ic[c].name,
             (unsigned)ic[c].port, peers);
    }
    return 1;
}

/* ------------------------------------------------------------ traffic */
static void inet_send(InetCard *k, const InetPeer *p, const uint8_t *d, size_t n)
{
    if (host_sock_sendto(k->s, d, (int)n, 0x7F000001u, p->port) > 0) { k->out++; k->out_b += n; }
    else k->full++;   /* socket full (or the peer's port is gone): as a busy wire, dropped */
}

void inet_tx(int card, const uint8_t *f, uint32_t n)
{
    if (!inet_on(card)) return;
    InetCard *k = &ic[card];
    if (!k->open) return;
    if (n < INET_FRAME_MIN || n > INET_FRAME_MAX) { k->toolong++; return; }
    uint64_t now = host_ns();
    int to = inet_mac_find(&k->macs, f, now);
    if (to >= 0 && !inet_live(&k->peer[to], now)) to = -1;
    size_t d = inet_seal(k->tx, sizeof k->tx, INET_T_FRAME, ++k->seq, 0, &k->k, f, n);
    if (!d) return;
    if (to >= 0) { inet_send(k, &k->peer[to], k->tx, d); return; }
    for (unsigned i = 0; i < INET_PEERS_MAX; i++)
        if (inet_live(&k->peer[i], now)) inet_send(k, &k->peer[i], k->tx, d);
}

/* A hello to p: our id and key, sealed under p's key. */
static void inet_hello(InetCard *k, const InetPeer *p)
{
    uint8_t pt[INET_HELLO];
    uint64_t nonce;
    uint32_t salt = 0;
    if (!host_random(&nonce, sizeof nonce) || !host_random(&salt, sizeof salt)) return;   /* fail closed: no hello this round */
    salt &= 0xffffffu;
    memcpy(pt, k->id, INET_ID);
    memcpy(pt + INET_ID, k->k.key, 32);
    size_t d = inet_seal(k->tx, sizeof k->tx, INET_T_HELLO, nonce, salt, &p->k, pt, sizeof pt);
    memset(pt, 0, sizeof pt);
    if (d && host_sock_sendto(k->s, k->tx, (int)d, 0x7F000001u, p->port) <= 0) k->full++;
}

/* A hello from port: it knows our key, so it may read the folder. Learn
 * (or re-learn) it; entries with the same port and another key are old. */
static void inet_hello_in(InetCard *k, uint16_t port, const uint8_t *pt, uint64_t now)
{
    const uint8_t *id = pt, *key = pt + INET_ID;
    InetPeer *keep = NULL;
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) {
        InetPeer *p = &k->peer[i];
        if (!p->used || p->port != port) continue;
        if (!keep && !memcmp(p->k.key, key, 32) && !memcmp(p->id, id, INET_ID)) keep = p;
        else inet_peer_drop(k, p);
    }
    int was_live = keep && inet_live(keep, now);
    if (!keep && !(keep = inet_peer_add(k, port, id, key, now))) { k->nopeer++; return; }
    keep->t_heard = now;
    if (!was_live) inet_hello(k, keep);   /* it hears from us now, not in a second */
}

static void inet_frame_in(InetCard *k, uint16_t port, int len, uint64_t now, int deliver)
{
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) {
        InetPeer *p = &k->peer[i];
        uint64_t seq;
        if (!p->used || p->port != port) continue;
        int m = inet_open(k->rx, (size_t)len, &p->k, k->pt, sizeof k->pt, &seq);
        if (m < 0) continue;
        if (seq <= p->seq) break;   /* not newer than the last one taken: a replay */
        p->seq = seq;
        p->t_heard = now;
        if (!deliver) { k->notready++; return; }
        inet_mac_learn(&k->macs, k->pt + 6, i, now);
        k->in++; k->in_b += (uint64_t)m;
        INET_TO_GUEST(k->pt, (uint32_t)m);
        return;
    }
    k->bad++;
}

void inet_poll(int card)
{
    if (!inet_on(card)) return;
    InetCard *k = &ic[card];
    if (!k->open) return;
    uint64_t now = host_ns();
    int tick = !k->t_hello || inet_age(now, k->t_hello) >= INET_HELLO_NS;
    if (tick) {
        k->t_hello = now;
        for (unsigned i = 0; i < INET_PEERS_MAX; i++) {
            InetPeer *p = &k->peer[i];
            if (!p->used) continue;
            if (inet_age(now, p->t_heard ? p->t_heard : p->t_known) >= INET_FORGET_NS) { inet_peer_drop(k, p); continue; }
            inet_hello(k, p);
        }
    }
    for (unsigned b = 0; b < INET_RX_BUDGET; b++) {
        /* the guest cannot take a frame: they wait in the socket, except
         * once a second, when they are read and dropped so that the hellos
         * among them keep the membership */
        int room = INET_ROOM();
        if (!room && !tick) break;
        uint32_t ip = 0;
        uint16_t port = 0;
        int r = host_sock_recvfrom(k->s, k->rx, (int)sizeof k->rx, &ip, &port);
        if (r < 0) break;
        if (ip != 0x7F000001u || (size_t)r > INET_DGRAM_MAX) { k->bad++; continue; }
        int type = inet_peek(k->rx, (size_t)r);
        if (type == INET_T_HELLO) {
            uint8_t pt[INET_HELLO];
            uint64_t seq;
            if (inet_open(k->rx, (size_t)r, &k->k, pt, sizeof pt, &seq) == (int)INET_HELLO) inet_hello_in(k, port, pt, now);
            else k->bad++;
            memset(pt, 0, sizeof pt);
        } else if (type == INET_T_FRAME) inet_frame_in(k, port, r, now, room);
        else k->bad++;
    }
    int live = 0;
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) live += inet_live(&k->peer[i], now);
    ATOM_XCHG(&k->nlive, live);
}

void inet_reset(int card)
{
    if (card >= 0 && card < NET_CARDS) inet_mac_forget(&ic[card].macs, -1);
}

/* Called without the lock (the platform's timer): reads only nlive. */
int inet_active(void)
{
    for (int c = 0; c < NET_CARDS; c++) if (ATOM_LOAD(&ic[c].nlive)) return 1;
    return 0;
}

void inet_stat(char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    LOCK();
    uint64_t now = host_ns();
    for (int c = 0; c < NET_CARDS && o < n; c++) {
        const InetCard *k = &ic[c];
        if (!k->open) continue;
        unsigned known = 0, live = 0;
        for (unsigned i = 0; i < INET_PEERS_MAX; i++) { known += (unsigned)k->peer[i].used; live += (unsigned)inet_live(&k->peer[i], now); }
        int w = snprintf(out + o, n - o,
                         "internal card %d: network %s, 127.0.0.1:%u; peers %u live of %u known; frames to peers %llu (%llu bytes), "
                         "from peers %llu (%llu bytes); dropped: socket full %llu, wrong length %llu, refused %llu, guest not ready %llu, "
                         "no room for a peer %llu; %u MAC addresses learnt\n",
                         c, k->name, (unsigned)k->port, live, known, (unsigned long long)k->out, (unsigned long long)k->out_b,
                         (unsigned long long)k->in, (unsigned long long)k->in_b, (unsigned long long)k->full,
                         (unsigned long long)k->toolong, (unsigned long long)k->bad, (unsigned long long)k->notready,
                         (unsigned long long)k->nopeer, inet_mac_count(&k->macs, now));
        if (w < 0) break;
        o += (size_t)w;
    }
    UNLOCK();
    if (o >= n) out[n - 1] = 0;
}
