/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_dns.c - see net_dns.h. */
#include "net/net_dns.h"

int (*net_dns_entry)(const char *name, uint16_t qtype, NdnsAddr *ad);

static uint16_t ndns_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void ndns_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static int ndns_plain_byte(uint8_t c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; }

/* The question's name at m[12...] into q (lower case, dots); q->end: the
 * offset after QTYPE and QCLASS. 0 = malformed. */
static int ndns_name(const uint8_t *m, uint32_t n, NdnsQuery *q)
{
    uint32_t i = 12, nl = 0;
    q->plain = 1;
    for (;;) {
        if (i >= n) return 0;
        uint32_t l = m[i++];
        if (!l) break;
        if (l > 63 || l > n - i || nl + l + 1 > 253) return 0;   /* 64..255: a compression pointer or reserved */
        if (nl) q->name[nl++] = '.';
        for (uint32_t k = 0; k < l; k++) {
            uint8_t c = m[i + k];
            if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);
            if (!ndns_plain_byte(c)) q->plain = 0;
            q->name[nl++] = (char)c;
        }
        i += l;
    }
    q->name[nl] = 0;
    q->len = nl;
    if (!nl || n - i < 4) return 0;
    q->end = i + 4;
    q->qtype = ndns_get16(m + i);
    q->qclass = ndns_get16(m + i + 2);
    return 1;
}

int net_dns_parse(const uint8_t *m, uint32_t n, NdnsQuery *q)
{
    memset(q, 0, sizeof *q);
    if (n < 12 || n > NDNS_QUERY_MAX || (m[2] & 0x80)) return 0;   /* not a query */
    q->id = ndns_get16(m);
    q->opcode = (m[2] >> 3) & 15u;
    q->end = 12;
    q->ok = q->opcode == 0 && ndns_get16(m + 4) == 1 && ndns_name(m, n, q);
    if (!q->ok) q->plain = 0;
    return 1;
}

uint32_t net_dns_build(const uint8_t *m, const NdnsQuery *q, int how, const NdnsAddr *ad, uint8_t *a, uint32_t amax)
{
    if (amax < NDNS_ANSWER_MIN || q->end < 12 || q->end > 12 + 260) return 0;
    memcpy(a, m, 2);                                    /* the ID */
    a[2] = (uint8_t)(0x80 | (m[2] & 0x79));             /* a response; opcode and RD as asked */
    memset(a + 4, 0, 8);
    if (!q->ok) {
        a[3] = (uint8_t)(0x80 | (q->opcode ? 4 : 1));   /* NOTIMP or FORMERR, no question */
        return 12;
    }
    uint32_t end = q->end;
    memcpy(a + 12, m + 12, end - 12);                   /* the question, as asked (< 260 bytes) */
    ndns_put16(a + 4, 1);
    a[3] = (uint8_t)(0x80 | (how == NDNS_NXDOMAIN ? 3 : 0));   /* NXDOMAIN or NOERROR */
    int v4 = how == NDNS_ADDR && q->qtype == 1 && ad->has4, v6 = how == NDNS_ADDR && q->qtype == 28 && ad->has6;
    if (v4 || v6) {                                     /* one A or AAAA record, its name a pointer to the question's */
        uint8_t *r = a + end;
        ndns_put16(r, 0xC00C); ndns_put16(r + 2, q->qtype); ndns_put16(r + 4, 1);
        ndns_put16(r + 6, 0); ndns_put16(r + 8, 60);    /* TTL: a minute */
        ndns_put16(r + 10, v4 ? 4 : 16);
        if (v4) { r[12] = (uint8_t)(ad->ip4 >> 24); r[13] = (uint8_t)(ad->ip4 >> 16); r[14] = (uint8_t)(ad->ip4 >> 8); r[15] = (uint8_t)ad->ip4; }
        else memcpy(r + 12, ad->ip6, 16);
        ndns_put16(a + 6, 1);
        return end + (v4 ? 16 : 28);
    }
    return end;
}

uint32_t net_dns_answer(const uint8_t *m, uint32_t n, uint8_t *a, uint32_t amax)
{
    NdnsQuery q;
    if (!net_dns_parse(m, n, &q)) return 0;
    NdnsAddr ad;
    memset(&ad, 0, sizeof ad);
    int r = q.ok && q.plain && q.qclass == 1 && net_dns_entry ? net_dns_entry(q.name, q.qtype, &ad) : 0;
    return net_dns_build(m, &q, r == 1 ? NDNS_ADDR : r == 2 ? NDNS_NODATA : NDNS_NXDOMAIN, &ad, a, amax);
}

/* Past one name of a reply at m[*i]: labels, ended by a zero byte or a
 * pointer. 0 = malformed. */
static int ndns_skip_name(const uint8_t *m, uint32_t n, uint32_t *i)
{
    for (uint32_t steps = 0; steps < NDNS_NAME_STEPS; steps++) {
        if (*i >= n) return 0;
        uint32_t l = m[*i];
        if (!l) { *i += 1; return 1; }
        if ((l & 0xC0) == 0xC0) { if (n - *i < 2) return 0; *i += 2; return 1; }
        if (l & 0xC0) return 0;
        if (l + 1 > n - *i) return 0;
        *i += l + 1;
    }
    return 0;
}

int net_dns_reply(const uint8_t *m, uint32_t n, uint16_t *id, unsigned *rcode, NdnsAddr *ad)
{
    memset(ad, 0, sizeof *ad);
    *rcode = 0; *id = 0;
    if (n < 12 || n > 65535 || !(m[2] & 0x80)) return 0;
    *id = ndns_get16(m);
    *rcode = m[3] & 15u;
    uint32_t qd = ndns_get16(m + 4), an = ndns_get16(m + 6), i = 12;
    if (qd > 1) return 0;
    if (qd && (!ndns_skip_name(m, n, &i) || n - i < 4)) return 0;
    if (qd) i += 4;
    for (uint32_t k = 0; k < an && k < NDNS_RR_MAX; k++) {
        if (!ndns_skip_name(m, n, &i) || n - i < 10) return 0;
        uint16_t type = ndns_get16(m + i), cls = ndns_get16(m + i + 2);
        uint32_t rdl = ndns_get16(m + i + 8);
        if (rdl > n - i - 10) return 0;
        const uint8_t *d = m + i + 10;
        if (type == 1 && cls == 1 && rdl == 4 && !ad->has4) {
            ad->ip4 = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
            ad->has4 = 1;
        }
        if (type == 28 && cls == 1 && rdl == 16 && !ad->has6) { memcpy(ad->ip6, d, 16); ad->has6 = 1; }
        i += 10 + rdl;
    }
    return 1;
}

void net_dns_escape(const char *name, uint32_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t o = 0;
    if (len > 253) len = 253;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)name[i];
        if (ndns_plain_byte(c) || c == '.') out[o++] = (char)c;
        else { out[o++] = '\\'; out[o++] = 'x'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15]; }
    }
    out[o] = 0;
}

const char *net_dns_type_name(uint16_t t, char buf[16])
{
    switch (t) {
    case 1: return "A";
    case 2: return "NS";
    case 5: return "CNAME";
    case 6: return "SOA";
    case 12: return "PTR";
    case 15: return "MX";
    case 16: return "TXT";
    case 28: return "AAAA";
    case 33: return "SRV";
    case 64: return "SVCB";
    case 65: return "HTTPS";
    case 255: return "ANY";
    }
    snprintf(buf, 16, "TYPE%u", (unsigned)t);
    return buf;
}

void net_dns_ip6_text(const uint8_t a[16], char out[46])
{
    int best = -1, bl = 0;   /* the longest run of zero groups, at least two */
    for (int i = 0; i < 8; ) {
        int j = i;
        while (j < 8 && !a[2 * j] && !a[2 * j + 1]) j++;
        if (j - i > bl && j - i >= 2) { best = i; bl = j - i; }
        i = j > i ? j : i + 1;
    }
    size_t o = 0;
    for (int i = 0; i < 8; i++) {
        if (i == best) { out[o++] = ':'; out[o++] = ':'; i += bl - 1; continue; }
        if (o && out[o - 1] != ':') out[o++] = ':';
        o += (size_t)snprintf(out + o, 46 - o, "%x", (unsigned)(a[2 * i] << 8 | a[2 * i + 1]));
    }
    out[o] = 0;
}
void net_dns_answer_text(const NdnsQuery *q, int how, const NdnsAddr *ad, char out[48])
{
    if (!q->ok) snprintf(out, 48, "%s", q->opcode ? "NOTIMP" : "FORMERR");
    else if (how == NDNS_NXDOMAIN) snprintf(out, 48, "NXDOMAIN");
    else if (how == NDNS_ADDR && q->qtype == 1 && ad->has4)
        snprintf(out, 48, "%u.%u.%u.%u", ad->ip4 >> 24, (ad->ip4 >> 16) & 255, (ad->ip4 >> 8) & 255, ad->ip4 & 255);
    else if (how == NDNS_ADDR && q->qtype == 28 && ad->has6) net_dns_ip6_text(ad->ip6, out);
    else snprintf(out, 48, "NODATA");
}
