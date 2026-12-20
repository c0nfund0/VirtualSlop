/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_inet_proto.c - see net_inet_proto.h. */
#include "net/net_inet_proto.h"
#include "net/net_seal.h"
#include <stdio.h>
#include <string.h>

static const char inet_magic[4] = { 'V', 'S', 'I', '1' };
static const char inet_file_head[] = "vslop-internal-network 1\nport ";

void inet_key_set(InetKey *k, const uint8_t key[32])
{
    static const uint8_t zero[16] = { 0 };
    uint8_t n[12];
    memset(n, 0xff, sizeof n);
    memcpy(k->key, key, 32);
    seal_chacha20(key, n, 0, zero, k->mac, sizeof k->mac);   /* block 0 of nonce ff*12: never used to encrypt */
}

static int inet_lower(char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }
int inet_name_ok(const char *s, size_t n)
{
    if (!n || n > INET_NAME_MAX || s[0] == '.' || s[n - 1] == '.') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    /* names Windows keeps for devices, also with an extension ("nul.x") */
    static const char *const dev[] = { "con", "prn", "aux", "nul", "com", "lpt" };
    size_t base = 0;
    while (base < n && s[base] != '.') base++;
    for (unsigned d = 0; d < sizeof dev / sizeof dev[0]; d++) {
        int m = 1;
        for (size_t i = 0; i < 3 && m; i++) m = i < base && inet_lower(s[i]) == dev[d][i];
        if (!m) continue;
        if (base == 3 && d < 4) return 0;
        if (base == 4 && d >= 4 && s[3] >= '0' && s[3] <= '9') return 0;
    }
    return 1;
}

static int inet_hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static int inet_unhex(const char *s, uint8_t *out, size_t bytes)
{
    for (size_t i = 0; i < bytes; i++) {
        int h = inet_hex(s[2 * i]), l = inet_hex(s[2 * i + 1]);
        if (h < 0 || l < 0) return 0;
        out[i] = (uint8_t)(h << 4 | l);
    }
    return 1;
}
static void inet_tohex(char *out, const uint8_t *p, size_t bytes)
{
    static const char x[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes; i++) { out[2 * i] = x[p[i] >> 4]; out[2 * i + 1] = x[p[i] & 15]; }
}

int inet_file_name(const char *s, uint8_t id[INET_ID])
{
    size_t n = strlen(s);
    if (n != 2 * INET_ID + 7 || strcmp(s + 2 * INET_ID, ".member")) return 0;
    return inet_unhex(s, id, INET_ID);
}

size_t inet_member_format(char *out, size_t outn, uint16_t port, const uint8_t key[32])
{
    char k[65];
    inet_tohex(k, key, 32);
    k[64] = 0;
    int r = snprintf(out, outn, "%s%u\nkey %s\n", inet_file_head, (unsigned)port, k);
    return r > 0 && (size_t)r < outn ? (size_t)r : 0;
}

int inet_member_parse(const char *buf, size_t n, uint16_t *port, uint8_t key[32])
{
    size_t h = sizeof inet_file_head - 1, i;
    if (n > INET_FILE_MAX || n < h || memcmp(buf, inet_file_head, h)) return 0;
    uint32_t v = 0;
    for (i = h; i < n && i < h + 5 && buf[i] >= '0' && buf[i] <= '9'; i++) v = v * 10 + (uint32_t)(buf[i] - '0');
    if (i == h || buf[h] == '0' || v < 1024 || v > 65535) return 0;
    if (n - i != 5 + 64 + 1 || memcmp(buf + i, "\nkey ", 5) || buf[n - 1] != '\n') return 0;
    if (!inet_unhex(buf + i + 5, key, 32)) return 0;
    *port = (uint16_t)v;
    return 1;
}

static void inet_nonce(uint8_t n[12], int type, uint64_t seq)
{
    memset(n, type == INET_T_HELLO ? 0xff : 0, 4);
    for (int i = 0; i < 8; i++) n[4 + i] = (uint8_t)(seq >> (56 - 8 * i));
}
static int inet_len_ok(int type, size_t pt)
{
    if (type == INET_T_HELLO) return pt == INET_HELLO;
    return type == INET_T_FRAME && pt >= INET_FRAME_MIN && pt <= INET_FRAME_MAX;
}

size_t inet_seal(uint8_t *out, size_t outn, int type, uint64_t seq, const InetKey *k, const uint8_t *pt, size_t n)
{
    if (!inet_len_ok(type, n) || outn < INET_HDR + n + INET_TAG) return 0;
    uint8_t nonce[12];
    memcpy(out, inet_magic, 4);
    out[4] = (uint8_t)type; out[5] = out[6] = out[7] = 0;
    for (int i = 0; i < 8; i++) out[8 + i] = (uint8_t)(seq >> (56 - 8 * i));
    inet_nonce(nonce, type, seq);
    seal_chacha20(k->key, nonce, 1, pt, out + INET_HDR, n);
    uint64_t t = seal_siphash(k->mac, out, INET_HDR + n);
    for (int i = 0; i < 8; i++) out[INET_HDR + n + (size_t)i] = (uint8_t)(t >> (8 * i));
    return INET_HDR + n + INET_TAG;
}

int inet_peek(const uint8_t *d, size_t n)
{
    if (n < INET_HDR + INET_TAG || memcmp(d, inet_magic, 4) || d[5] || d[6] || d[7]) return 0;
    return inet_len_ok(d[4], n - INET_HDR - INET_TAG) ? d[4] : 0;
}

int inet_open(const uint8_t *d, size_t n, const InetKey *k, uint8_t *pt, size_t ptn, uint64_t *seq)
{
    int type = inet_peek(d, n);
    if (!type) return -1;
    size_t m = n - INET_HDR - INET_TAG;
    if (ptn < m) return -1;
    uint64_t t = seal_siphash(k->mac, d, INET_HDR + m);
    uint8_t want[8];
    for (int i = 0; i < 8; i++) want[i] = (uint8_t)(t >> (8 * i));
    if (!seal_equal(want, d + INET_HDR + m, 8)) return -1;
    uint64_t s = 0;
    for (int i = 0; i < 8; i++) s = s << 8 | d[8 + i];
    uint8_t nonce[12];
    inet_nonce(nonce, type, s);
    seal_chacha20(k->key, nonce, 1, d + INET_HDR, pt, m);
    *seq = s;
    return (int)m;
}

/* ------------------------------------------------- the MAC table */
static int inet_mac_unicast(const uint8_t mac[6])
{
    return !(mac[0] & 1) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
}
static int inet_mac_live(const InetMacEnt *e, uint64_t now) { return e->used && (now < e->t || now - e->t < INET_MAC_AGE_NS); }
void inet_mac_learn(InetMacTab *t, const uint8_t mac[6], unsigned peer, uint64_t now)
{
    if (!inet_mac_unicast(mac) || peer > 255) return;
    InetMacEnt *slot = NULL;
    for (unsigned i = 0; i < INET_MACS; i++) {
        InetMacEnt *e = &t->e[i];
        if (e->used && !memcmp(e->mac, mac, 6)) { slot = e; break; }
        if (!slot || (slot->used && (!e->used || e->t < slot->t))) slot = e;   /* else: free, or the oldest */
    }
    memcpy(slot->mac, mac, 6);
    slot->used = 1; slot->peer = (uint8_t)peer; slot->t = now;
}
int inet_mac_find(InetMacTab *t, const uint8_t mac[6], uint64_t now)
{
    if (!inet_mac_unicast(mac)) return -1;
    for (unsigned i = 0; i < INET_MACS; i++)
        if (t->e[i].used && !memcmp(t->e[i].mac, mac, 6)) return inet_mac_live(&t->e[i], now) ? t->e[i].peer : -1;
    return -1;
}
void inet_mac_forget(InetMacTab *t, int peer)
{
    for (unsigned i = 0; i < INET_MACS; i++)
        if (peer < 0 || t->e[i].peer == (unsigned)peer) t->e[i].used = 0;
}
unsigned inet_mac_count(const InetMacTab *t, uint64_t now)
{
    unsigned c = 0;
    for (unsigned i = 0; i < INET_MACS; i++) c += (unsigned)inet_mac_live(&t->e[i], now);
    return c;
}
