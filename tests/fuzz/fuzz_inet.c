// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_inet.c - libFuzzer harness for the internal network's formats
 * (src/net/net_inet_proto.c, src/net/net_seal.c: ChaCha20-Poly1305): the input is
 *  - a member file: whatever parses is exactly what inet_member_format()
 *    writes for its port and key (no second spelling is taken);
 *  - a network name and a member file's name: their rules hold for
 *    whatever is taken;
 *  - a datagram, opened under a fixed key: anything refused leaves the
 *    output untouched, anything opened has its length right; the input
 *    sealed as a frame or hello opens again to itself, and any one byte
 *    of it changed (chosen by the input) is refused;
 *  - MAC table operations (learn, find, forget) driven by the bytes: the
 *    table never holds more than INET_MACS entries, never a multicast one.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "net/net_inet_proto.h"   /* -Isrc; linked with src/net/net_inet_proto.c and net_seal.c */

static uint8_t pt[INET_DGRAM_MAX], d[INET_DGRAM_MAX];

static void member_file(const uint8_t *in, size_t n)
{
    uint16_t port = 0;
    uint8_t key[32];
    char back[INET_FILE_MAX + 1];
    if (!inet_member_parse((const char *)in, n, &port, key)) return;
    size_t bn = inet_member_format(back, sizeof back, port, key);
    if (port < 1024 || bn != n || memcmp(back, in, n)) abort();
}

static void names(const uint8_t *in, size_t n)
{
    char s[80];
    size_t k = n < sizeof s - 1 ? n : sizeof s - 1;
    memcpy(s, in, k);
    s[k] = 0;
    size_t l = strlen(s);
    if (inet_name_ok(s, l)) {
        if (!l || l > INET_NAME_MAX || s[0] == '.' || s[l - 1] == '.') abort();
        for (size_t i = 0; i < l; i++)
            if (s[i] == '/' || s[i] == '\\' || s[i] == ':' || (unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7e) abort();
    }
    uint8_t id[INET_ID];
    if (inet_file_name(s, id) && (l != 2 * INET_ID + 7 || strcmp(s + 2 * INET_ID, ".member"))) abort();
}

static void datagram(const uint8_t *in, size_t n)
{
    InetKey k;
    uint8_t key[32];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(i * 3 + 1);
    inet_key_set(&k, key);
    uint64_t seq = 0;
    memset(pt, 0xA5, 64);
    int r = inet_open(in, n, &k, pt, sizeof pt, &seq);
    if (r >= 0 && (size_t)r + INET_HDR + INET_TAG != n) abort();   /* (only a datagram sealed under this key opens) */
    if (r < 0) for (int i = 0; i < 64; i++) if (pt[i] != 0xA5) abort();
    int peek = inet_peek(in, n);
    if (peek != 0 && peek != INET_T_HELLO && peek != INET_T_FRAME) abort();
    /* the input as a frame (or a hello): seals, opens, any change refused */
    size_t m = n > INET_FRAME_MAX ? INET_FRAME_MAX : n;
    int type = m == INET_HELLO && n && (in[0] & 1) ? INET_T_HELLO : INET_T_FRAME;
    size_t dn = inet_seal(d, sizeof d, type, n ? in[0] * 0x0101010101ull : 7, (type == INET_T_HELLO ? 0x123456u : 0), &k, in, m);
    if (m < INET_FRAME_MIN && type == INET_T_FRAME) { if (dn) abort(); return; }
    if (dn != m + INET_HDR + INET_TAG || inet_peek(d, dn) != type) abort();
    r = inet_open(d, dn, &k, pt, sizeof pt, &seq);
    if (r != (int)m || memcmp(pt, in, m)) abort();
    size_t at = (n ? in[n - 1] * 37u + n : 0) % dn;
    d[at] ^= (uint8_t)(n ? in[n / 2] | 1 : 1);
    if (inet_open(d, dn, &k, pt, sizeof pt, &seq) >= 0) abort();
}

static void mactab(const uint8_t *in, size_t n)
{
    static InetMacTab t;
    memset(&t, 0, sizeof t);
    uint64_t now = 1;
    for (size_t i = 0; i + 8 <= n; i += 8) {
        const uint8_t *mac = in + i + 1;
        now += in[i + 7] * 1000000000ull;
        switch (in[i] & 3) {
        case 0: inet_mac_learn(&t, mac, in[i] >> 2, now); break;
        case 1: { int p = inet_mac_find(&t, mac, now); if (p > 63) abort(); break; }
        case 2: inet_mac_forget(&t, in[i] >> 2); break;
        default: inet_mac_forget(&t, -1); break;
        }
        if (inet_mac_count(&t, now) > INET_MACS) abort();
    }
    for (unsigned i = 0; i < INET_MACS; i++) if (t.e[i].used && (t.e[i].mac[0] & 1)) abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *in, size_t n)
{
    member_file(in, n);
    names(in, n);
    datagram(in, n);
    mactab(in, n);
    return 0;
}
