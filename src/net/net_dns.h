/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_dns.h - DNS messages for the NAT's own answers: a query to
 * 10.0.2.3:53 that the NAT answers itself (-net user,restrict=isolated,
 * net_nohost.h; DNS control, net_dnsctl.h) is parsed and answered here.
 *
 * What it answers: one question (QDCOUNT 1, opcode QUERY), with an A or
 * an AAAA record (0.4), an empty answer (the name exists, not with that type) or
 * NXDOMAIN ("no such name"), as the caller decides. Anything else that
 * parses as a query header gets FORMERR (malformed) or NOTIMP (another
 * opcode); a datagram that is not a query gets no answer. It also reads
 * the resolver's replies far enough to log them (net_dns_reply()).
 *
 * Who attacks it: the guest (every byte of a query); the host's resolver
 * and whatever answers in its name (every byte of a reply). Bounds: a
 * message is at most NDNS_QUERY_MAX bytes, a question's name at most 253
 * characters in labels of 1-63 (no compression pointers in a question:
 * refused), and an answer at most 12 + the question + 28 bytes. A reply's
 * answer records are walked at most NDNS_RR_MAX, each name at most
 * NDNS_NAME_STEPS labels or pointers. Names are kept as their bytes
 * (lower case, dots between labels, NUL bytes included: `len` counts);
 * `plain` says whether every byte is a letter, digit, '-' or '_', and only
 * plain names reach a lookup. net_dns_escape() makes any name printable.
 * No state; no host calls.
 */
#ifndef VSLOP_NET_NET_DNS_H
#define VSLOP_NET_NET_DNS_H
#include "core/base.h"

#define NDNS_QUERY_MAX 1472u
#define NDNS_ANSWER_MIN 512u   /* room the caller gives for an answer */
#define NDNS_RR_MAX     32u    /* a reply's records looked at */
#define NDNS_NAME_STEPS 128u   /* labels and pointers in one name of a reply */
#define NDNS_ESC_MAX    (253u * 4u + 1u)   /* net_dns_escape()'s longest result, with its NUL */

/* A parsed question. */
typedef struct {
    uint16_t id, qtype, qclass;
    unsigned opcode;
    char name[254];              /* the name's bytes, NUL-terminated (len counts, NULs may be inside) */
    uint32_t len;
    uint32_t end;                /* offset after QTYPE and QCLASS */
    int ok;                      /* one well-formed question, opcode QUERY */
    int plain;                   /* every byte of the name: letter, digit, '-', '_' (and the dots) */
} NdnsQuery;
/* 0 = not a query (no answer is due); 1 = a query, q->ok says whether it
 * is one the NAT can answer (else FORMERR/NOTIMP). */
int net_dns_parse(const uint8_t *m, uint32_t n, NdnsQuery *q);

/* How to answer: */
enum { NDNS_NXDOMAIN, NDNS_ADDR, NDNS_NODATA };
/* A name's addresses: IPv4, IPv6 (network order), either or both. */
typedef struct { uint32_t ip4; uint8_t ip6[16]; int has4, has6; } NdnsAddr;
/* The answer to query m (n bytes, parsed as q) into a (amax >= NDNS_ANSWER_MIN):
 * q not ok: FORMERR or NOTIMP; else `how` (NDNS_ADDR: an A record for
 * qtype A when ad has IPv4, an AAAA record for qtype AAAA when it has
 * IPv6, else an empty answer). Its length, 0 = no answer. */
uint32_t net_dns_build(const uint8_t *m, const NdnsQuery *q, int how, const NdnsAddr *ad, uint8_t *a, uint32_t amax);
/* What net_dns_build() answers, as a log shows it (out: 48 bytes): the
 * address, NXDOMAIN, NODATA, FORMERR or NOTIMP. */
void net_dns_answer_text(const NdnsQuery *q, int how, const NdnsAddr *ad, char out[48]);
/* an IPv6 address as text (RFC 5952: lower case, the longest run of zero
 * groups as "::"); out: 46 bytes */
void net_dns_ip6_text(const uint8_t a[16], char out[46]);

/* The hook of net_dns_answer(): name in lower case, plain, dot-separated,
 * no trailing dot; qtype as asked (1 = A). 0 = no such name (NXDOMAIN),
 * 1 = *ad holds its addresses, 2 = the name exists but has no address.
 * NULL: no entries. */
extern int (*net_dns_entry)(const char *name, uint16_t qtype, NdnsAddr *ad);
/* parse + the hook (class IN, plain names only; else NXDOMAIN) + build. */
uint32_t net_dns_answer(const uint8_t *q, uint32_t n, uint8_t *a, uint32_t amax);

/* A reply from the resolver, read far enough for a log: its ID, RCODE, and
 * the first A and the first AAAA record's addresses among the answers
 * (ad->has4, has6). 0 = not a reply the NAT can read (too short, not a
 * response, a broken record: whatever was found before stays in ad). */
int net_dns_reply(const uint8_t *m, uint32_t n, uint16_t *id, unsigned *rcode, NdnsAddr *ad);

/* name (len bytes) as printable ASCII: letters, digits, '-', '_', '.'
 * kept, every other byte \xHH. out must hold NDNS_ESC_MAX. */
void net_dns_escape(const char *name, uint32_t len, char *out);
/* "A", "AAAA", ..., else "TYPE<n>". */
const char *net_dns_type_name(uint16_t qtype, char buf[16]);

#endif /* VSLOP_NET_NET_DNS_H */
