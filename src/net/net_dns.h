/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_dns.h - DNS answered by the NAT itself, for a guest that may not
 * reach the host's resolver (-net user,restrict=isolated, net_nohost.h):
 * a query to 10.0.2.3:53 is answered here, never sent on.
 *
 * What it answers: one question (QDCOUNT 1, opcode QUERY, class IN), with
 * NXDOMAIN ("no such name"), unless net_dns_entry (the hook for 0.4's DNS
 * control: own entries, a sinkhole) knows the name: then an A record, or
 * an empty answer (the name exists, not with that type). Anything else
 * that parses as a query header gets FORMERR (malformed) or NOTIMP
 * (another opcode); a datagram that is not a query gets no answer.
 *
 * Who attacks it: the guest (every byte of the query). Bounds: the query
 * is at most NDNS_QUERY_MAX bytes, the name at most 253 characters in
 * labels of 1-63 (no compression pointers in a question: refused), and
 * the answer at most 12 + the question + 16 bytes. Names with bytes other
 * than letters, digits, '-' and '_' are answered NXDOMAIN without asking
 * the hook, so a hook may print the name it gets (still through
 * term_filter(), CODING.md 2.10). Runs on the vCPU thread with the device
 * lock held; no state.
 */
#ifndef VSLOP_NET_NET_DNS_H
#define VSLOP_NET_NET_DNS_H
#include "core/base.h"

#define NDNS_QUERY_MAX 1472u
#define NDNS_ANSWER_MIN 512u   /* room the caller gives for an answer */

/* The hook: name in lower case, dot-separated, no trailing dot; qtype as
 * asked (1 = A). 0 = no such name (NXDOMAIN), 1 = *ipv4 is its address
 * (answered for qtype A; for other types an empty answer), 2 = the name
 * exists but has no address (an empty answer). NULL: no entries. */
extern int (*net_dns_entry)(const char *name, uint16_t qtype, uint32_t *ipv4);

/* The answer to the query q (n bytes) into a (amax >= NDNS_ANSWER_MIN);
 * its length, 0 = no answer. */
uint32_t net_dns_answer(const uint8_t *q, uint32_t n, uint8_t *a, uint32_t amax);

#endif /* VSLOP_NET_NET_DNS_H */
