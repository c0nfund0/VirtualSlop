/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_dnsctl.h - DNS control in the NAT (0.4): own entries, a sinkhole,
 * and redirects of guest connections to a port on this host. Per card:
 *
 *   -net user,dns-hosts=FILE       own entries, hosts-file form (below)
 *   -net user,dns=sinkhole:IP      every other name answered with IP (an
 *                                  IPv4 or IPv6 address; one of each with
 *                                  two dns=sinkhole: parts, 0.4)
 *   -net user,redirect=IP:PORT-HOSTPORT   the guest's TCP and UDP to
 *                                  IP:PORT go to 127.0.0.1:HOSTPORT (up
 *                                  to NDC_REDIR_MAX per card)
 *
 * (-nic and vm.cfg's net lines take the same; the query log,
 * dns-log[=FILE], is net_dnslog.h.) Control port: `dns reload [CARD]`
 * reads the hosts files again; `dns log [CARD] [N]` the last queries.
 *
 * Which queries: UDP to the card's DNS address port 53: 10.0.2.3, the one
 * DHCP hands out, and the IPv6 one the Router Advertisement names
 * (fd56:736c:6f70:2::3, net_ip6.h). A query is answered by the first that applies:
 *   1. the hosts file: an entry for the name, or for a wildcard covering
 *      it (an exact name before a wildcard, a longer wildcard before a
 *      shorter one);
 *   2. the sinkhole: an A query gets its IPv4 address, an AAAA query its
 *      IPv6 one, either without one and any other type an empty answer;
 *   3. normal modes: the host's resolver (forwarded as before);
 *      restrict=isolated: NXDOMAIN.
 * With entries or a sinkhole, a query the NAT cannot read (not one
 * question, another opcode, another class, a name with bytes other than
 * letters, digits, '-', '_') is answered here (FORMERR, NOTIMP or
 * NXDOMAIN), never forwarded, so it cannot slip past them. Not covered:
 * DNS over TCP and queries to other servers (8.8.8.8) - the guest
 * reaches those directly unless restrict=isolated stops it.
 *
 * The hosts file (`IP name...` per line, `#` to the end of a line is a
 * comment, fields separated by spaces or tabs):
 *   93.184.216.34 example.com www.example.com
 *   10.9.8.7      *.test.example     any name ending in .test.example
 *                                    (not test.example itself)
 *   block         ads.example.com    no such name (NXDOMAIN)
 *   0.0.0.0       tracker.example    answered with 0.0.0.0, as hosts
 *                                    files do
 *   2001:db8::7   example.com        IPv6 (0.4): the AAAA answer; a name
 *                                    may have one of each family
 *   fe80::1%eth0  router.lan         with a %zone: left out (link-local,
 *                                    of no use to the guest; counted in
 *                                    the load message)
 * A name gets its address for A (IPv4) and AAAA (IPv6) queries and an
 * empty answer for every other type, and for the family it has no
 * address of; a block entry is NXDOMAIN for every type. Names: letters, digits, '-', '_', labels of
 * 1-63, at most 253 characters, one trailing dot allowed, any case. The
 * first entry for a name wins (later ones are counted as duplicates).
 *
 * Who attacks it: the hosts FILE is the owner's (the command line; vm.cfg
 * names one inside the VM's folder only, cfg_path_inside()); still
 * bounded: at most NDC_FILE_MAX bytes and NDC_HOSTS_MAX names, a line
 * that does not parse refuses the whole file (start: vslop does not
 * start; `dns reload`: the old entries stay). Lookups cost one hash probe
 * per label of the asked name (at most 127), never a scan. The guest
 * sends the queries (net_dns.h's bounds) and the redirected connections
 * (the NAT's usual limits). A redirect goes to this host's 127.0.0.1
 * only, to a port the owner named; no listener is opened.
 *
 * Threads: the tables are used on the vCPU thread with the device lock
 * held; `dns reload` reads and parses the file with no lock held and
 * swaps the table in under it.
 */
#ifndef VSLOP_NET_NET_DNSCTL_H
#define VSLOP_NET_NET_DNSCTL_H
#include "core/base.h"

#include "net/net_dnshosts.h"   /* the hosts file's table */
#define NDC_REDIR_MAX  16u          /* redirect= per card */

/* A card's settings, from its -net/-nic value. */
typedef struct { uint32_t ip; uint16_t port, hport; } NdcRedirect;
typedef struct {
    const char *hosts;               /* dns-hosts=FILE (kept for good), NULL = none */
    int sinkhole;                    /* dns=sinkhole:IP (one or both of these) */
    NdnsAddr sink;
    NdcRedirect redir[NDC_REDIR_MAX];
    uint32_t nredir;
    int log;                         /* dns-log[=FILE][,dns-log-max=MB] (net_dnslog.h) */
    const char *log_path;            /* NULL = the capture folder's */
    uint32_t log_mb;                 /* 0 = the default */
} NdcCfg;

/* One part of a -net/-nic value (p, n bytes, no comma) for card's c
 * (zeroed first): 1 = taken, 0 = not a DNS-control part, -1 = wrong (err
 * says why). Then ndc_cfg_check() (the parts together: 1 = ok) and
 * ndc_set(), which stores c for the card (NULL: none). */
int  ndc_parse_opt(NdcCfg *c, int card, const char *p, size_t n, char *err, size_t errn);
int  ndc_cfg_check(const NdcCfg *c, char *err, size_t errn);
void ndc_set(int card, const NdcCfg *c);
/* sandbox_collect(): the hosts files, read again by `dns reload`. */
void ndc_sandbox(void);
/* The platform's opener for a hosts file named in vm.cfg (cfg_confined(),
 * core/vslop_config.h), for reading: set before ndc_start(). 1 = ok, else
 * err says why. NULL: such a file is refused. */
extern int (*ndc_confined_read)(const char *path, HostFile *f, char *err, size_t errn);
/* ... which is this, in src/host/host_posix.c and host_win.c */
int host_confined_read(const char *path, HostFile *f, char *err, size_t errn);

/* Platform, at start (before the sandbox, after net_cap_create is set):
 * every card's hosts file and query log (net_dnslog.h). 1 = ok; 0 = one
 * could not be read, parsed or made (err; vslop stops). */
int  ndc_start(char *err, size_t errn);

/* ------------------------------------------------ the NAT's side
 * Lock held, the selected card (net_select()). */
/* A UDP datagram from the guest's port gport to the card's DNS port 53
 * (m, n bytes): 1 = answered here (*alen bytes into a, amax >=
 * NDNS_ANSWER_MIN; 0 = dropped); 0 = for the host's resolver, as before.
 * isolated: restrict=isolated (never forwarded). */
int  ndc_udp_query(uint16_t gport, const uint8_t *m, uint32_t n, uint8_t *a, uint32_t amax, uint32_t *alen, int isolated);
/* A guest connection to dst:*port: 1 = redirected, to 127.0.0.1:*port.
 * (IPv4 only: an IPv6 connection is never redirected.) */
int  ndc_redirect(uint32_t dst, uint16_t *port);
/* A datagram from 127.0.0.1:*port: 1 = from a redirect's host port, so
 * the guest sees it from *ip:*port (the address it wrote to). */
int  ndc_redirect_from(uint32_t *ip, uint16_t *port);

/* ------------------------------------------------ the control port
 * (no lock held) card -1 = every card with a hosts file. 1 = ok; msg
 * says what was done or why not. */
int  ndc_reload(int card, char *msg, size_t n);
/* One line per card with DNS control, for `stat` ("" = none). */
void ndc_stat(char *out, size_t n);

#endif /* VSLOP_NET_NET_DNSCTL_H */
