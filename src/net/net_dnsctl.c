/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_dnsctl.c - see net_dnsctl.h. */
#include "net/net_dnsctl.h"
#include "net/net_dns.h"
#include "net/net_dnshosts.h"
#include "net/net_dnslog.h"
#include "net/net_user.h"
#include "core/sandbox.h"
#include "core/vslop_config.h"   /* cfg_confined() */

int (*ndc_confined_read)(const char *path, HostFile *f, char *err, size_t errn);

/* ------------------------------------------------ the cards */
typedef struct {
    NdcCfg cfg;
    NdcHosts *hosts;                 /* under the device lock; NULL = none */
    uint32_t v6, dups;               /* of the table in use */
    uint64_t q_hosts, q_sink, q_nat, q_fwd, q_iso;   /* queries answered from each, forwarded */
} NdcCard;
static NdcCard ndc[NET_CARDS];

void ndc_set(int card, const NdcCfg *c)
{
    if (card < 0 || card >= NET_CARDS) return;
    if (c) ndc[card].cfg = *c; else memset(&ndc[card].cfg, 0, sizeof ndc[card].cfg);
    ndl_set(card, ndc[card].cfg.log, ndc[card].cfg.log_path, ndc[card].cfg.log_mb);
}

int ndc_cfg_check(const NdcCfg *c, char *err, size_t errn)
{
    if (c->log_mb && !c->log) { snprintf(err, errn, "dns-log-max= without dns-log"); return 0; }
    return 1;
}

int ndc_parse_opt(NdcCfg *c, int card, const char *p, size_t n, char *err, size_t errn)
{
    if (n > 10 && !strncmp(p, "dns-hosts=", 10)) {
        char *path = (char *)malloc(n - 10 + 1);   /* the option's, kept for good */
        if (!path) { snprintf(err, errn, "out of memory"); return -1; }
        memcpy(path, p + 10, n - 10); path[n - 10] = 0;
        c->hosts = path;
        return 1;
    }
    if (n == 7 && !strncmp(p, "dns-log", 7)) { c->log = 1; return 1; }
    if (n > 8 && !strncmp(p, "dns-log=", 8)) {
        char *path = (char *)malloc(n - 8 + 1);   /* the option's, kept for good */
        if (!path) { snprintf(err, errn, "out of memory"); return -1; }
        memcpy(path, p + 8, n - 8); path[n - 8] = 0;
        c->log = 1; c->log_path = path;
        return 1;
    }
    if (n >= 12 && !strncmp(p, "dns-log-max=", 12)) {
        uint32_t v = 0;
        size_t i = 12;
        for (; i < n && i < 20 && ndc_digit(p[i]); i++) v = v * 10 + (uint32_t)(p[i] - '0');
        if (i != n || !v || v > NDL_MB_MAX) { snprintf(err, errn, "dns-log-max=: 1 to %u (MB)", NDL_MB_MAX); return -1; }
        c->log_mb = v;
        return 1;
    }
    if (n >= 4 && !strncmp(p, "dns=", 4)) {
        uint32_t ip4;
        uint8_t ip6[16];
        int zone = 0;
        if (n > 13 && !strncmp(p + 4, "sinkhole:", 9) && ndc_ip4(p + 13, n - 13, &ip4) && !c->sink.has4) {
            c->sink.ip4 = ip4; c->sink.has4 = 1; c->sinkhole = 1;
            return 1;
        }
        if (n > 13 && !strncmp(p + 4, "sinkhole:", 9) && ndc_ip6(p + 13, n - 13, ip6, &zone) && !zone && !c->sink.has6) {
            memcpy(c->sink.ip6, ip6, 16); c->sink.has6 = 1; c->sinkhole = 1;
            return 1;
        }
        snprintf(err, errn, "dns=: sinkhole:IP (an IPv4 address a.b.c.d or an IPv6 one, at most one of each)");
        return -1;
    }
    if (n >= 9 && !strncmp(p, "redirect=", 9)) {
        const char *s = p + 9, *colon = memchr(s, ':', n - 9), *dash = colon ? memchr(colon, '-', (size_t)(p + n - colon)) : NULL;
        uint32_t ip = 0, port = 0, hport = 0;
        int ok = colon && dash && ndc_ip4(s, (size_t)(colon - s), &ip);
        for (const char *q = colon ? colon + 1 : p; ok && q < dash; q++) ok = ndc_digit(*q) && (port = port * 10 + (uint32_t)(*q - '0')) <= 65535;
        for (const char *q = dash ? dash + 1 : p; ok && q < p + n; q++) ok = ndc_digit(*q) && (hport = hport * 10 + (uint32_t)(*q - '0')) <= 65535;
        if (!ok || !port || !hport || dash == colon + 1 || dash + 1 == p + n) {
            snprintf(err, errn, "redirect=IP:PORT-HOSTPORT (an IPv4 address, ports 1-65535)");
            return -1;
        }
        uint32_t net = 0x0A000200u + ((uint32_t)card << 8);
        if ((ip >> 24) == 0 || (ip >> 24) == 127 || (ip >> 28) >= 14 || (ip & 0xFFFFFF00u) == net) {
            snprintf(err, errn, "redirect=: the address must be one the guest would reach through the NAT (not 0/8, 127/8, multicast or the card's own %u.%u.%u.0/24)",
                     net >> 24, (net >> 16) & 255, (net >> 8) & 255);
            return -1;
        }
        if (c->nredir >= NDC_REDIR_MAX) { snprintf(err, errn, "redirect=: at most %u per card", NDC_REDIR_MAX); return -1; }
        for (uint32_t i = 0; i < c->nredir; i++)
            if ((c->redir[i].ip == ip && c->redir[i].port == port) || c->redir[i].hport == hport) {
                snprintf(err, errn, "redirect=: %s twice", c->redir[i].hport == hport ? "one host port" : "one address and port");
                return -1;
            }
        c->redir[c->nredir].ip = ip; c->redir[c->nredir].port = (uint16_t)port; c->redir[c->nredir].hport = (uint16_t)hport;
        c->nredir++;
        return 1;
    }
    return 0;
}

void ndc_sandbox(void)
{
    for (int c = 0; c < NET_CARDS; c++)
        if (ndc[c].cfg.hosts) sandbox_add(ndc[c].cfg.hosts, SBX_READ);
}

/* Read and parse a hosts file (no lock held). NULL: err says why. */
static NdcHosts *ndc_load(const char *path, uint32_t *v6, uint32_t *dups, char *err, size_t errn)
{
    HostFile f = 0;   /* (MSVC C4703: set by host_open) */
    int ro = 0;
    if (cfg_confined(path, NULL)) {   /* named in vm.cfg: inside the VM's folder (SEC-015) */
        if (!ndc_confined_read) { snprintf(err, errn, "%s: not in this build", path); return NULL; }
        if (!ndc_confined_read(path, &f, err, errn)) return NULL;
    } else if (!host_open(&f, path, 0, &ro)) { snprintf(err, errn, "%s: cannot open it%s", path, host_open_why(ro)); return NULL; }
    uint64_t sz = host_size(f);
    if (sz > NDC_FILE_MAX) { host_close(f); snprintf(err, errn, "%s: more than %u bytes (dns-hosts= takes 1 MB at most)", path, NDC_FILE_MAX); return NULL; }
    uint32_t n = (uint32_t)sz;
    char *b = (char *)malloc(n ? n : 1);
    if (!b) { host_close(f); snprintf(err, errn, "%s: out of memory", path); return NULL; }
    int ok = !n || host_pread(f, 0, b, n);
    host_close(f);
    if (!ok) { free(b); snprintf(err, errn, "%s: cannot read it", path); return NULL; }
    char why[300];
    NdcHosts *h = ndc_hosts_parse(b, n, v6, dups, why, sizeof why);
    free(b);
    if (!h) snprintf(err, errn, "%s: %s", path, why);
    return h;
}

/* Load card c's file and put it in use. 1 = ok; msg says what. */
static int ndc_load_card(int c, char *msg, size_t n)
{
    uint32_t v6 = 0, dups = 0;
    NdcHosts *h = ndc_load(ndc[c].cfg.hosts, &v6, &dups, msg, n);
    if (!h) return 0;
    LOCK();
    NdcHosts *old = ndc[c].hosts;
    ndc[c].hosts = h; ndc[c].v6 = v6; ndc[c].dups = dups;
    UNLOCK();
    ndc_hosts_free(old);
    int w = snprintf(msg, n, "card %d: %u names from %s", c, (unsigned)ndc_hosts_count(h), ndc[c].cfg.hosts);
    if (w > 0 && (size_t)w < n && v6) w += snprintf(msg + w, n - (size_t)w, "; %u IPv6 entries with a %%zone left out (link-local)", (unsigned)v6);
    if (w > 0 && (size_t)w < n && dups) snprintf(msg + w, n - (size_t)w, "; %u names given again (the first entry counts)", (unsigned)dups);
    return 1;
}

int ndc_start(char *err, size_t errn)
{
    for (int c = 0; c < net_ncards() && c < NET_CARDS; c++) {
        if (!ndc[c].cfg.hosts) continue;
        char msg[1400];
        if (!ndc_load_card(c, msg, sizeof msg)) { snprintf(err, errn, "dns-hosts=%s", msg); return 0; }
        vlog(LOG_NOTE, "dns-hosts: %s", msg);
    }
    return ndl_start(err, errn);
}

int ndc_reload(int card, char *msg, size_t n)
{
    int cards = net_ncards() < NET_CARDS ? net_ncards() : NET_CARDS;
    if (card >= cards) { snprintf(msg, n, "dns: no network card %d", card); return 0; }
    int lo = card < 0 ? 0 : card, hi = card < 0 ? cards : card + 1, any = 0;
    size_t o = 0;
    msg[0] = 0;
    for (int c = lo; c < hi; c++) {
        if (!ndc[c].cfg.hosts) continue;
        any = 1;
        char m[1400];
        int ok = ndc_load_card(c, m, sizeof m);
        int w = snprintf(msg + o, n - o, "%s%s%s", o ? "; " : "", ok ? "" : "kept the old entries: ", m);
        if (w > 0 && (size_t)w < n - o) o += (size_t)w;
        if (!ok) return 0;
    }
    if (!any) { snprintf(msg, n, "dns reload: %s no dns-hosts= file", card < 0 ? "no card has" : "the card has"); return 0; }
    return 1;
}

void ndc_stat(char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    LOCK();
    for (int c = 0; c < NET_CARDS && c < net_ncards() && o < n; c++) {
        const NdcCard *k = &ndc[c];
        if (!k->cfg.hosts && !k->cfg.sinkhole && !k->cfg.nredir) continue;
        char sink[120] = "", s4[20] = "", s6[46] = "";
        if (k->cfg.sink.has4)
            snprintf(s4, sizeof s4, "%u.%u.%u.%u", k->cfg.sink.ip4 >> 24, (k->cfg.sink.ip4 >> 16) & 255, (k->cfg.sink.ip4 >> 8) & 255, k->cfg.sink.ip4 & 255);
        if (k->cfg.sink.has6) net_dns_ip6_text(k->cfg.sink.ip6, s6);
        if (k->cfg.sinkhole) snprintf(sink, sizeof sink, ", sinkhole %s%s%s", s4, s4[0] && s6[0] ? " " : "", s6);
        int w = snprintf(out + o, n - o, "dns card %d: %u hosts entries%s, %u redirects; answered from hosts %llu, sinkhole %llu, "
                         "refused %llu, isolated %llu; forwarded %llu\n", c, (unsigned)ndc_hosts_count(k->hosts), sink, (unsigned)k->cfg.nredir,
                         (unsigned long long)k->q_hosts, (unsigned long long)k->q_sink, (unsigned long long)k->q_nat,
                         (unsigned long long)k->q_iso, (unsigned long long)k->q_fwd);
        if (w < 0 || (size_t)w >= n - o) break;
        o += (size_t)w;
    }
    UNLOCK();
}

/* ------------------------------------------------ the NAT's side */

int ndc_udp_query(uint16_t gport, const uint8_t *m, uint32_t n, uint8_t *a, uint32_t amax, uint32_t *alen, int isolated)
{
    NdcCard *k = &ndc[net_cur];
    int control = k->hosts || k->cfg.sinkhole || isolated, logs = ndl_on();
    *alen = 0;
    if (!control && !logs) return 0;   /* nothing to change or see: the resolver answers */
    NdnsQuery q;
    if (!net_dns_parse(m, n, &q)) return control;   /* not a query: dropped (only logging: sent on untouched) */
    int how = NDNS_NXDOMAIN, r = 0, src;
    NdnsAddr ad;
    memset(&ad, 0, sizeof ad);
    if (!q.ok || !q.plain || q.qclass != 1) {   /* FORMERR/NOTIMP, or no such name */
        if (!control) {   /* only logging: the resolver answers it, as without the log */
            k->q_fwd++;
            if (q.ok) ndl_forwarded(gport, &q);
            else ndl_answered(&q, "sent-on", NDL_RESOLVER);
            return 0;
        }
        src = NDL_NAT; k->q_nat++;
    }
    else if ((r = ndc_hosts_find(k->hosts, q.name, q.len, &ad)) != 0) { how = r == 1 ? NDNS_ADDR : NDNS_NXDOMAIN; src = NDL_HOSTS; k->q_hosts++; }
    else if (k->cfg.sinkhole) { how = NDNS_ADDR; ad = k->cfg.sink; src = NDL_SINKHOLE; k->q_sink++; }
    else if (isolated) { src = NDL_ISOLATED; k->q_iso++; }
    else { k->q_fwd++; ndl_forwarded(gport, &q); return 0; }
    *alen = net_dns_build(m, &q, how, &ad, a, amax);
    if (logs) {
        char t[48];
        net_dns_answer_text(&q, how, &ad, t);
        ndl_answered(&q, t, src);
    }
    return 1;
}

int ndc_redirect(uint32_t dst, uint16_t *port)
{
    const NdcCfg *c = &ndc[net_cur].cfg;
    for (uint32_t i = 0; i < c->nredir; i++)
        if (c->redir[i].ip == dst && c->redir[i].port == *port) { *port = c->redir[i].hport; return 1; }
    return 0;
}

int ndc_redirect_from(uint32_t *ip, uint16_t *port)
{
    const NdcCfg *c = &ndc[net_cur].cfg;
    if (*ip != 0x7F000001u) return 0;
    for (uint32_t i = 0; i < c->nredir; i++)
        if (c->redir[i].hport == *port) { *ip = c->redir[i].ip; *port = c->redir[i].port; return 1; }
    return 0;
}
