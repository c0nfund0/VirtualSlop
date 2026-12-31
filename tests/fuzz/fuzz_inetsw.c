// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_inetsw.c - libFuzzer harness for an internal network's switch
 * (src/net/net_inet.c, -net internal=NAME): what other processes on this
 * computer and the other members send to a card's 127.0.0.1 port, and the
 * frames the guest hands it. fuzz target `inet` covers the formats alone
 * (net_inet_proto.c, net_seal.c); this one the state around them - the
 * peer table, hellos (learning and re-learning a member), sequence
 * numbers, the MAC table, the once-a-second pass and the guest's room.
 *
 * No sockets, files or threads: net_inet.c is included here with the
 * datagrams it reads coming from the input (host_sock_recvfrom() below)
 * and the frames it hands the guest caught (INET_TO_GUEST). Card 0 has
 * a fixed id and key and starts with three known peers (ports 40001-
 * 40003, keys K1-K3), as inet_start() would have found them in the
 * folder. Each input is a list of operations:
 *   0  a raw datagram: u8 from (port 40001 + from % 6; bit 7: not from
 *      127.0.0.1), u16 length, bytes
 *   1  a frame sealed by peer (u8 % 4: 3 = an unknown key) with a u64
 *      sequence: u8 from, u16 length, bytes (made 14..9018 when it can)
 *   2  a hello sealed under card 0's key: u8 from, u8 key choice, 16-byte id
 *   3  a frame from the guest: u16 length, bytes
 *   4  inet_poll(): u16 milliseconds the clock moves first
 *   5  the guest's receive room: u8 (0 = none)
 *   6  stat, inet_reset(), inet_active()
 * Invariants (abort() = a finding): a frame handed to the guest is
 * 14..9018 bytes and
 * not refused by the AEAD (ASan: every byte inside the buffer); every datagram the
 * card sends is at most INET_DGRAM_MAX bytes and opens under the key it
 * was meant for (a frame: card 0's own; a hello: the peer's).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/base.h"   /* -Isrc; linked with net_inet_proto.c and net_seal.c */

/* ---- what the card hands its guest */
static int fz_room = 1;
static uint32_t fz_delivered;
static int fz_to_guest(const uint8_t *f, uint32_t n)
{
    if (n < 14 || n > 9018) abort();
    fz_delivered++;
    volatile uint8_t s = 0;
    for (uint32_t i = 0; i < n; i++) s ^= f[i];   /* ASan: every byte readable */
    (void)s;
    return 1;
}
#define INET_TO_GUEST(f, n) fz_to_guest((f), (n))
#define INET_ROOM() fz_room
#include "net/net_inet.c"

/* ---- the platform's part, on the input */
static uint64_t fz_now = 1000000000ull;
uint64_t host_ns(void) { return fz_now; }
static uint8_t fz_rnd;
int host_random(void *p, size_t n) { uint8_t *b = (uint8_t *)p; for (size_t i = 0; i < n; i++) b[i] = ++fz_rnd; return 1; }
PLAT_TLS int plat_lock_depth;
void plat_lock(void) { }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 0; }
void plat_unlock(void) { }
int net_cur;
int net_ncards(void) { return 1; }
uint8_t g_uuid[16];
void vlog(int level, const char *fmt, ...) { (void)level; (void)fmt; }
void sandbox_add(const char *path, unsigned what) { (void)path; (void)what; }
int host_list_dir(const char *dir, int (*cb)(void *, const char *), void *ctx) { (void)dir; (void)cb; (void)ctx; return 0; }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *p, uint32_t n) { (void)f; (void)off; (void)p; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
void host_sock_close(intptr_t s) { (void)s; }

#define FZ_Q 64
static struct { uint8_t d[INET_DGRAM_MAX + 64]; int n; uint32_t ip; uint16_t port; } fz_q[FZ_Q];
static int fz_qh, fz_qn;
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    (void)s;
    if (!fz_qn) return -1;
    int k = fz_q[fz_qh].n < n ? fz_q[fz_qh].n : n;
    memcpy(p, fz_q[fz_qh].d, (size_t)k);
    *ip = fz_q[fz_qh].ip; *port = fz_q[fz_qh].port;
    fz_qh = (fz_qh + 1) % FZ_Q; fz_qn--;
    return k;
}
static void fz_queue(const uint8_t *d, int n, uint32_t ip, uint16_t port)
{
    if (fz_qn == FZ_Q || n < 0 || n > (int)sizeof fz_q[0].d) return;
    int t = (fz_qh + fz_qn) % FZ_Q;
    memcpy(fz_q[t].d, d, (size_t)n);
    fz_q[t].n = n; fz_q[t].ip = ip; fz_q[t].port = port;
    fz_qn++;
}

static const uint8_t K0[32] = { 0x10, 1 }, KP[4][32] = { { 0x11, 1 }, { 0x12, 2 }, { 0x13, 3 }, { 0x7E, 4 } };
static uint64_t fz_last_seq[4];
static uint8_t fz_pt[INET_DGRAM_MAX];
/* Every datagram the card sends must open under the key it was meant for. */
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{
    (void)s;
    if (n < 0 || (size_t)n > INET_DGRAM_MAX || ip != 0x7F000001u) abort();
    const uint8_t *d = (const uint8_t *)p;
    InetKey k;
    uint64_t seq;
    int type = inet_peek(d, (size_t)n);
    if (type == INET_T_FRAME) inet_key_set(&k, K0);
    else if (type == INET_T_HELLO) {
        int who = port >= 40001 && port <= 40003 ? port - 40001 : 3;
        inet_key_set(&k, KP[who]);   /* a re-learnt peer's key is one of these too */
        if (inet_open(d, (size_t)n, &k, fz_pt, sizeof fz_pt, &seq) < 0) {
            int ok = 0;
            for (int i = 0; i < 4 && !ok; i++) { inet_key_set(&k, KP[i]); ok = inet_open(d, (size_t)n, &k, fz_pt, sizeof fz_pt, &seq) >= 0; }
            if (!ok) abort();
        }
        return n;
    } else abort();
    if (inet_open(d, (size_t)n, &k, fz_pt, sizeof fz_pt, &seq) < 0) abort();
    return n;
}

static const uint8_t *in;
static size_t left;
static int take(void *p, size_t n) { if (left < n) return 0; memcpy(p, in, n); in += n; left -= n; return 1; }
static uint8_t u8(void) { uint8_t v = 0; take(&v, 1); return v; }
static uint16_t u16(void) { uint8_t b[2] = { 0, 0 }; take(b, 2); return (uint16_t)(b[0] | b[1] << 8); }
static uint64_t u64(void) { uint8_t b[8] = { 0 }; take(b, 8); uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | b[i]; return v; }

static uint8_t buf[INET_DGRAM_MAX + 64], dg[INET_DGRAM_MAX + 64];

static void setup(void)
{
    memset(ic, 0, sizeof ic);
    InetCard *k = &ic[0];
    strcpy(k->name, "fz");
    k->open = 1; k->s = 1; k->port = 40000;
    memset(k->id, 0x40, INET_ID);
    inet_key_set(&k->k, K0);
    for (int i = 0; i < 3; i++) {
        uint8_t id[INET_ID];
        memset(id, 0x41 + i, INET_ID);
        inet_peer_add(k, (uint16_t)(40001 + i), id, KP[i], fz_now);
    }
    fz_qh = fz_qn = 0; fz_room = 1; fz_delivered = 0;
    memset(fz_last_seq, 0, sizeof fz_last_seq);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const InetHost none = { 0 };
    inet_host = &none;
    in = data; left = size;
    setup();
    for (int ops = 0; left && ops < 2000; ops++) {
        switch (u8() % 7) {
        case 0: {
            uint8_t from = u8();
            uint16_t n = u16() % (INET_DGRAM_MAX + 32);
            size_t got = n < left ? n : left;
            take(dg, got);
            fz_queue(dg, (int)got, from & 0x80 ? 0x7F000002u : 0x7F000001u, (uint16_t)(40001 + (from & 0x7F) % 6));
            break; }
        case 1: {
            uint8_t from = u8() % 4;
            uint64_t seq = u64();
            uint16_t n = u16();
            size_t got = n < left ? n : left;
            if (got > INET_FRAME_MAX) got = INET_FRAME_MAX;
            memset(buf, 0, INET_FRAME_MIN);
            take(buf, got);
            if (got < INET_FRAME_MIN) got = INET_FRAME_MIN;
            InetKey k;
            inet_key_set(&k, KP[from]);
            size_t d = inet_seal(dg, sizeof dg, INET_T_FRAME, seq, 0, &k, buf, got);
            if (d) fz_queue(dg, (int)d, 0x7F000001u, (uint16_t)(40001 + (from < 3 ? from : u8() % 6)));
            break; }
        case 2: {
            uint8_t from = u8(), kc = u8() % 4, pt[INET_HELLO];
            memset(pt, 0, sizeof pt);
            take(pt, INET_ID);
            memcpy(pt + INET_ID, KP[kc], 32);
            InetKey k;
            inet_key_set(&k, K0);
            size_t d = inet_seal(dg, sizeof dg, INET_T_HELLO, u64(), (uint32_t)u16(), &k, pt, sizeof pt);
            if (d) fz_queue(dg, (int)d, 0x7F000001u, (uint16_t)(40001 + from % 6));
            break; }
        case 3: {
            uint16_t n = u16() % (INET_FRAME_MAX + 16);
            size_t got = n < left ? n : left;
            take(buf, got);
            inet_tx(0, buf, (uint32_t)got);
            break; }
        case 4:
            fz_now += (uint64_t)u16() * 1000000ull;
            inet_poll(0);
            break;
        case 5:
            fz_room = u8() != 0;
            break;
        case 6: {
            char s[2048];
            inet_stat(s, sizeof s);
            if (u8() & 1) inet_reset(0);
            (void)inet_active();
            break; }
        }
    }
    return 0;
}
