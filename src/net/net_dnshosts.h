/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_dnshosts.h - the table of a dns-hosts= file (net_dnsctl.h has the
 * format and what uses it): parsed once, then looked up per query.
 *
 * Who attacks it: the file is the owner's, still bounded and checked as
 * any input (CODING.md 2.3): at most NDC_FILE_MAX bytes and NDC_HOSTS_MAX
 * names; a line that does not parse refuses the file. The names looked
 * up are the guest's (plain names, net_dns.h). Lookups: an open-addressing
 * hash table of at least twice the entries, one probe sequence for the
 * name and one for each suffix after a dot (wildcards), so a name of up
 * to 127 labels costs at most 128 probes, whatever the table holds. No
 * state, no host calls, no locks (the caller owns a table).
 */
#ifndef VSLOP_NET_NET_DNSHOSTS_H
#define VSLOP_NET_NET_DNSHOSTS_H
#include "core/base.h"
#include "net/net_dns.h"   /* NdnsAddr */

#define NDC_FILE_MAX   (1u << 20)   /* a hosts file's bytes */
#define NDC_HOSTS_MAX  10000u       /* names in it */

typedef struct NdcHosts NdcHosts;
/* Parse a hosts file's bytes (n <= NDC_FILE_MAX). NULL = refused: err
 * says why and on which line. *v6, *dups: the IPv6 entries left out (a
 * %zone: link-local, of no use to the guest) and the names given again.
 * A name may have one IPv4 and one IPv6 address (two lines); a "block"
 * line for it, or a second address of one family, is a duplicate. */
NdcHosts *ndc_hosts_parse(const char *buf, size_t n, uint32_t *v6, uint32_t *dups, char *err, size_t errn);
void ndc_hosts_free(NdcHosts *h);
uint32_t ndc_hosts_count(const NdcHosts *h);
/* name (len bytes, lower case, plain): 0 = no entry, 1 = *ad holds its
 * addresses (IPv4, IPv6 or both), 2 = blocked (NXDOMAIN). h may be NULL
 * (no entries). */
int  ndc_hosts_find(const NdcHosts *h, const char *name, uint32_t len, NdnsAddr *ad);
/* An IPv6 address's text (n bytes; "::", an IPv4 tail, a %zone: *zone)
 * into a: 1 = ok */
int  ndc_ip6(const char *s, size_t n, uint8_t a[16], int *zone);
/* "a.b.c.d" (n bytes, each 0-255 in 1-3 digits, nothing else): 1 = ok */
int  ndc_ip4(const char *s, size_t n, uint32_t *ip);
static inline int ndc_digit(char c) { return c >= '0' && c <= '9'; }

#endif /* VSLOP_NET_NET_DNSHOSTS_H */
