// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_dnsctl.c - libFuzzer harness for the NAT's DNS control and query
 * log as the guest drives them (0.4): src/net/net_dnsctl.c's
 * ndc_udp_query() (hosts table, sinkhole, restrict=isolated, answers
 * built into the NAT's 1472-byte payload) and src/net/net_dnslog.c (the
 * pending table, the resolver's replies, lines, the rate, the queue and
 * its ring). Target `dns` fuzzes the query and reply parsers alone and
 * `dnshosts` the hosts file; this one the state between them.
 *
 * net_dnsctl.c and net_dnslog.c are included here; the log "file" is the
 * queue alone (no writer thread: the harness takes pieces off it as the
 * writer would, ndl_take()). Input:
 *   u8 flags: bit 0 sinkhole 10.0.2.99, bit 1 isolated, bit 2 dns-log on,
 *             bit 3 a small file cap (64 KB)
 *   u16 length + a hosts file (ndc_hosts_parse(); not used if it fails)
 * then operations:
 *   0  a query from the guest: u16 port, u16 length, bytes
 *   1  a reply from the resolver for the log: u16 port, u16 length, bytes
 *   2  the clock moves: u16 milliseconds; ndl_poll()
 *   3  the writer takes a piece of the queue
 *   4  `dns log N`, `stat`
 * Invariants (abort() = a finding): an answer is at most the room given
 * and at least a header, starting with the query's ID; nothing answered
 * for a query that is not ours to answer with no control on; the log's
 * lines (queue and `dns log`) are printable ASCII and newlines only.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/base.h"   /* -Isrc; linked with net_dns.c and net_dnshosts.c */

#include "net/net_dnsctl.c"
#include "net/net_dnslog.c"

/* ---- the platform's part */
static uint64_t fz_now = 1000000000ull;
uint64_t host_ns(void) { return fz_now; }
void host_time(HostTime *t) { memset(t, 0, sizeof *t); t->year = 2026; t->month = 12; t->day = 20; t->sec = (int)(fz_now / 1000000000ull % 60); }
PLAT_TLS int plat_lock_depth;
void plat_lock(void) { }
void plat_unlock(void) { }
int net_cur;
int net_ncards(void) { return 1; }
int g_rtc_utc = 1;
void vlog(int level, const char *fmt, ...) { (void)level; (void)fmt; }
void sandbox_add(const char *path, unsigned what) { (void)path; (void)what; }
int (*net_cap_create)(const char *path, int reuse, HostFile *f, uint64_t *epoch_us, char *err, size_t errn);
int cfg_confined(const char *path, size_t *dirlen) { (void)path; (void)dirlen; return 0; }
int capture_new_path(const HostTime *t, const char *ext, char *out, size_t n) { (void)t; (void)ext; (void)out; (void)n; return 0; }
const char *capture_dir(void) { return ""; }
void host_event_set(void *e) { (void)e; }
void host_event_wait(void *e, uint32_t ms) { (void)e; (void)ms; }
void *host_event_new(void) { return NULL; }
int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *p, uint32_t n) { (void)f; (void)off; (void)p; (void)n; return 1; }
void host_sleep_ms(unsigned ms) { (void)ms; }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *p, uint32_t n) { (void)f; (void)off; (void)p; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }

static const uint8_t *in;
static size_t left;
static int take(void *p, size_t n) { if (left < n) return 0; memcpy(p, in, n); in += n; left -= n; return 1; }
static uint8_t u8(void) { uint8_t v = 0; take(&v, 1); return v; }
static uint16_t u16(void) { uint8_t b[2] = { 0, 0 }; take(b, 2); return (uint16_t)(b[0] | b[1] << 8); }

static void text_ok(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c != '\n' && (c < 0x20 || c > 0x7e)) abort();
    }
}

static uint8_t qb[65536], ans[1472 + 64];
static uint8_t *logq;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    in = data; left = size;
    uint8_t flags = u8();
    /* the card: as -net user,... with these options would leave it */
    for (int c = 0; c < NET_CARDS; c++) { ndc_hosts_free(ndc[c].hosts); }
    memset(ndc, 0, sizeof ndc);
    memset(ndl, 0, sizeof ndl);
    NdcCard *k = &ndc[0];
    if (flags & 1) { k->cfg.sinkhole = 1; k->cfg.sink.has4 = 1; k->cfg.sink.ip4 = 0x0A000263u; }
    uint16_t hl = u16();
    size_t got = hl < left ? hl : left;
    if (got) {
        uint32_t v6, dups;
        char err[300];
        k->hosts = ndc_hosts_parse((const char *)in, got, &v6, &dups, err, sizeof err);
        k->cfg.hosts = "fuzz";
    }
    in += got; left -= got;
    int isolated = (flags & 2) != 0;
    NdlCard *L = &ndl[0];
    if (flags & 4) {
        if (!logq && !(logq = (uint8_t *)malloc(NDL_QUEUE))) return 0;
        L->on = 1; L->open = 1; L->q = logq;
        L->max = flags & 8 ? 64u << 10 : (uint64_t)NDL_MB_DEFAULT << 20;
        L->tokens = (uint64_t)NDL_BURST * 1000000000ull; L->t_tok = fz_now;
        snprintf(L->path, sizeof L->path, "fuzz.log");
    }
    static uint8_t piece[NDL_CHUNK];
    for (int ops = 0; left && ops < 4000; ops++) {
        switch (u8() % 5) {
        case 0: case 1: {
            int reply = in[-1] % 5 == 1;
            uint16_t port = u16(), n = u16();
            size_t m = n < left ? n : left;
            take(qb, m);
            if (reply) { if (L->on) ndl_reply(port, qb, (uint32_t)m); break; }
            uint32_t alen = 0;
            int control = k->hosts || k->cfg.sinkhole || isolated;
            int r = ndc_udp_query(port, qb, (uint32_t)m, ans, 1472, &alen, isolated);
            if (alen > 1472 || (alen && alen < 12) || (alen && memcmp(ans, qb, 2))) abort();
            if (r && !control) abort();   /* with no control, the resolver answers */
            break; }
        case 2:
            fz_now += (uint64_t)u16() * 1000000ull;
            if (L->on) ndl_poll(fz_now);
            break;
        case 3:
            if (L->on) {
                uint64_t off;
                uint32_t n = ndl_take(L, piece, &off);
                text_ok((const char *)piece, n);
            }
            break;
        case 4: {
            static char out[NDL_LAST * 1100 + 1], st[16384];
            if (ndl_text(0, u8(), out, sizeof out)) text_ok(out, strlen(out));
            ndl_stat(st, sizeof st);
            ndc_stat(st, sizeof st);
            break; }
        }
    }
    if (L->on) {   /* whatever is still queued */
        uint64_t off;
        uint32_t n;
        while ((n = ndl_take(L, piece, &off)) != 0) text_ok((const char *)piece, n);
    }
    return 0;
}
