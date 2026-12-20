// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_dns.c - libFuzzer harness for the NAT's own DNS answers
 * (src/net/net_dns.c, -net user,restrict=isolated): every byte of the
 * query is the guest's. The first input byte picks the room given for the
 * answer (NDNS_ANSWER_MIN or more) and whether the hook knows names. The
 * answer must fit that room, be 0 or at least a header, echo the query's
 * ID, and a name handed to the hook must be plain (letters, digits, '-',
 * '_', dots). The same bytes as a reply from the resolver
 * (net_dns_reply(), what DNS control logs) and the parsed name escaped
 * for a log (net_dns_escape(): printable, within NDNS_ESC_MAX).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "net/net_dns.h"   /* -Isrc; linked with src/net/net_dns.c */

static int hook(const char *name, uint16_t qtype, NdnsAddr *ad)
{
    size_t n = strlen(name);
    if (!n || n > 253) abort();
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) abort();
    }
    ad->ip4 = 0x0A000263u; ad->has4 = (int)(n & 1);
    memset(ad->ip6, 0xFD, 16); ad->has6 = (int)(n >> 1 & 1);
    return (int)((n + qtype) % 3);
}

static uint8_t q[NDNS_QUERY_MAX + 64];
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 1) return 0;
    uint32_t room = NDNS_ANSWER_MIN + (uint32_t)(d[0] >> 1) * 8u;
    NdnsQuery pq0;
    net_dns_entry = d[0] & 1 ? hook : NULL;
    d++; n--;
    if (n > sizeof q) n = sizeof q;
    memcpy(q, d, n);
    uint8_t *a = (uint8_t *)malloc(room);   /* exactly the room: ASan sees any write past it */
    if (!a) return 0;
    uint32_t k = net_dns_answer(q, (uint32_t)n, a, room);
    if (k > room || (k && k < 12)) abort();
    if (k && memcmp(a, q, 2)) abort();
    free(a);
    uint16_t id; unsigned rc; NdnsAddr ad;
    if (net_dns_reply(q, (uint32_t)n, &id, &rc, &ad) && (rc > 15 || (ad.has4 != 0 && ad.has4 != 1) || (ad.has6 != 0 && ad.has6 != 1))) abort();
    char t[48], t6[46];
    if (ad.has6) { net_dns_ip6_text(ad.ip6, t6); if (strlen(t6) > 39) abort(); }
    if (net_dns_parse(q, (uint32_t)n, &pq0)) { net_dns_answer_text(&pq0, d[-1] >> 1 & 3, &ad, t); if (strlen(t) > 39) abort(); }
    NdnsQuery pq;
    if (net_dns_parse(q, (uint32_t)n, &pq) && pq.ok) {
        if (pq.len > 253 || pq.end > n) abort();
        char *e = (char *)malloc(NDNS_ESC_MAX);
        if (!e) return 0;
        net_dns_escape(pq.name, pq.len, e);
        size_t el = strlen(e);
        if (el >= NDNS_ESC_MAX) abort();
        for (size_t i = 0; i < el; i++) if (e[i] < 0x21 || e[i] > 0x7e) abort();
        free(e);
    }
    return 0;
}
