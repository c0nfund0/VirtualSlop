/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_dns.c - see net_dns.h. */
#include "net/net_dns.h"

int (*net_dns_entry)(const char *name, uint16_t qtype, uint32_t *ipv4);

static uint16_t ndns_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void ndns_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* The question's name at q[12...] into name (lower case, dots); *end: the
 * offset after QTYPE and QCLASS. 0 = malformed; *plain = 0 when a byte is
 * not a letter, digit, '-' or '_'. */
static int ndns_name(const uint8_t *q, uint32_t n, char name[256], uint32_t *end, int *plain)
{
    uint32_t i = 12, nl = 0;
    *plain = 1;
    for (;;) {
        if (i >= n) return 0;
        uint32_t l = q[i++];
        if (!l) break;
        if (l > 63 || l > n - i || nl + l + 1 > 253) return 0;   /* 64..255: a compression pointer or reserved */
        if (nl) name[nl++] = '.';
        for (uint32_t k = 0; k < l; k++) {
            uint8_t c = q[i + k];
            if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) { *plain = 0; c = '?'; }
            name[nl++] = (char)c;
        }
        i += l;
    }
    name[nl] = 0;
    if (!nl || n - i < 4) return 0;
    *end = i + 4;
    return 1;
}

uint32_t net_dns_answer(const uint8_t *q, uint32_t n, uint8_t *a, uint32_t amax)
{
    if (n < 12 || n > NDNS_QUERY_MAX || amax < NDNS_ANSWER_MIN || (q[2] & 0x80)) return 0;   /* not a query */
    unsigned opcode = (q[2] >> 3) & 15u;
    char name[256];
    uint32_t end = 12;
    int plain = 0;
    int ok = opcode == 0 && ndns_get16(q + 4) == 1 && ndns_name(q, n, name, &end, &plain);
    memcpy(a, q, 2);                                    /* the ID */
    a[2] = (uint8_t)(0x80 | (q[2] & 0x79));             /* a response; opcode and RD as asked */
    memset(a + 4, 0, 8);
    if (!ok) {
        a[3] = (uint8_t)(0x80 | (opcode ? 4 : 1));      /* NOTIMP or FORMERR, no question */
        return 12;
    }
    memcpy(a + 12, q + 12, end - 12);                   /* the question, as asked (< 260 bytes) */
    ndns_put16(a + 4, 1);
    uint16_t qtype = ndns_get16(q + end - 4), qclass = ndns_get16(q + end - 2);
    uint32_t ip = 0;
    int r = plain && qclass == 1 && net_dns_entry ? net_dns_entry(name, qtype, &ip) : 0;
    a[3] = (uint8_t)(0x80 | (r ? 0 : 3));               /* NOERROR or NXDOMAIN */
    if (r == 1 && qtype == 1) {                         /* one A record, its name a pointer to the question's */
        uint8_t *r_ = a + end;
        ndns_put16(r_, 0xC00C); ndns_put16(r_ + 2, 1); ndns_put16(r_ + 4, 1);
        ndns_put16(r_ + 6, 0); ndns_put16(r_ + 8, 60);  /* TTL: a minute */
        ndns_put16(r_ + 10, 4);
        r_[12] = (uint8_t)(ip >> 24); r_[13] = (uint8_t)(ip >> 16); r_[14] = (uint8_t)(ip >> 8); r_[15] = (uint8_t)ip;
        ndns_put16(a + 6, 1);
        return end + 16;
    }
    return end;
}
