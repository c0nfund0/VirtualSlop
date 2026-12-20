/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_dnslog.h - the query log of DNS control (net_dnsctl.h): every name
 * the guest asks the card's DNS (10.0.2.3) for, with the time, the type,
 * the answer given and where it came from. Per card:
 *
 *   -net user,dns-log[=FILE][,dns-log-max=MB]     (-nic, vm.cfg too)
 *
 * One line a query, written once its answer is known:
 *   2026-12-20T12:34:56Z A example.com 93.184.216.34 resolver
 * time (host_time(): the guest clock's zone, local or UTC with "Z"),
 * type (A, AAAA, ... or TYPEn), the name, the answer (the A or AAAA record's
 * address, NXDOMAIN, NODATA = the name exists but not with that type,
 * FORMERR, NOTIMP, SERVFAIL, REFUSED, RCODEn, no-reply when the
 * resolver did not answer within NDL_WAIT_NS, sent-on for a query only
 * logging passed on unread), and the source: hosts,
 * sinkhole, resolver, isolated (NXDOMAIN of restrict=isolated) or nat (a
 * query the NAT refused: malformed, another class, an odd name). Lines
 * starting with '#' are notes (the header, "N queries not logged").
 * Control port: `dns log [CARD] [N]` the last N (at most NDL_LAST);
 * `stat` a line per card.
 *
 * The file: FILE (the command line; vm.cfg's inside the VM's folder) is
 * made as capture= makes its file (net_pcap.h's net_cap_create: new and
 * this user's only, or this user's own plain file emptied); without FILE
 * a new vslop-DATE-TIME-dns.log (card N > 0: -cardN-dns.log) in the
 * capture folder (core/capture.h). Made at start, before the sandbox.
 *
 * Who attacks it: the guest - the names (any bytes: only letters, digits,
 * '-', '_' and '.' are written as they are, every other byte as \xHH, so
 * a line is printable ASCII and a name cannot start a line or a note) and
 * the pace (a guest can ask thousands of names a second); the resolver
 * and whatever answers in its name (its replies are read by
 * net_dns_reply(), matched to a waiting query by the guest's port and
 * the ID). Bounds: at most NDL_RATE lines a second in bursts of
 * NDL_BURST, the rest counted and written as one note; a queue of
 * NDL_QUEUE bytes per card, a line that does not fit dropped and counted;
 * the file stops at dns-log-max MB (1-NDL_MB_MAX, default
 * NDL_MB_DEFAULT) with one log line; NDL_PENDING queries waiting for the
 * resolver per card (the oldest logged as no-reply to make room). The
 * vCPU never waits for the disk: one writer thread writes the queues.
 *
 * Threads: everything runs on a vCPU thread with the device lock held,
 * except the writer, which takes a piece of a queue under the lock and
 * writes it with none (the file is the writer's alone once started), and
 * the control port's readers, which take the lock.
 */
#ifndef VSLOP_NET_NET_DNSLOG_H
#define VSLOP_NET_NET_DNSLOG_H
#include "core/base.h"
#include "net/net_dns.h"

#define NDL_LAST        32u                  /* queries kept for `dns log` and stat */
#define NDL_PENDING     64u                  /* forwarded queries waiting for the resolver, per card */
#define NDL_WAIT_NS     5000000000ull        /* ... at most this long */
#define NDL_QUEUE       (256u << 10)         /* bytes queued per card */
#define NDL_CHUNK       (64u << 10)          /* the writer's piece */
#define NDL_RATE        100u                 /* lines a second... */
#define NDL_BURST       500u                 /* ...in bursts of up to this many */
#define NDL_MB_DEFAULT  64u
#define NDL_MB_MAX      4096u

/* Where an answer came from */
enum { NDL_HOSTS, NDL_SINKHOLE, NDL_RESOLVER, NDL_ISOLATED, NDL_NAT };

/* The options (-net/-nic, through net_dnsctl.c): on, FILE (NULL = the
 * capture folder's), max MB (0 = the default). */
void ndl_set(int card, int on, const char *path, uint32_t max_mb);
/* Platform, at start before the sandbox (after net_cap_create is set):
 * the log files. 1 = ok; 0 = one could not be made (err; vslop stops). */
int  ndl_start(char *err, size_t errn);

/* Lock held, the selected card (net_select()): */
int  ndl_on(void);
/* A query answered by the NAT itself: `answer` as in the line. */
void ndl_answered(const NdnsQuery *q, const char *answer, int src);
/* A query sent on to the resolver from the guest's port gport. */
void ndl_forwarded(uint16_t gport, const NdnsQuery *q);
/* A datagram from the resolver to the guest's port gport. */
void ndl_reply(uint16_t gport, const uint8_t *m, uint32_t n);
/* From net_poll(): queries the resolver left unanswered, the flood note. */
void ndl_poll(uint64_t now);

/* The control port (no lock held): the last n queries of card (n 1..
 * NDL_LAST), one line each as in the file, into out ("" = none); 0 = the
 * card logs nothing (msg says so). */
int  ndl_text(int card, unsigned n, char *out, size_t outn);
/* One line per logging card, for `stat`, with its last 3 queries. */
void ndl_stat(char *out, size_t n);

#endif /* VSLOP_NET_NET_DNSLOG_H */
