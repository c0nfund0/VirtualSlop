/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_dnshosts.c - see net_dnshosts.h. */
#include "net/net_dnshosts.h"

typedef struct { uint32_t off, ip; uint8_t ip6[16]; uint8_t len, wild, block, has4, has6; } NdcEnt;
struct NdcHosts {
    char *names;                     /* every entry's name, back to back (no NULs) */
    NdcEnt *e; uint32_t ne;
    uint32_t *slot; uint32_t hn;     /* open addressing: entry index + 1, 0 = empty; hn a power of two >= 2 ne */
};

static uint32_t ndc_hash(const char *s, uint32_t n, int wild)
{
    uint32_t h = wild ? 0x9E3779B9u : 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h ^ h >> 16;
}
/* the entry for exactly this name and kind, or NULL */
static const NdcEnt *ndc_probe(const NdcHosts *h, const char *s, uint32_t n, int wild)
{
    if (!h || !h->hn || n > 253) return NULL;
    for (uint32_t i = ndc_hash(s, n, wild) & (h->hn - 1), k = 0; k < h->hn; i = (i + 1) & (h->hn - 1), k++) {
        uint32_t x = h->slot[i];
        if (!x) return NULL;
        const NdcEnt *e = &h->e[x - 1];
        if (e->len == n && e->wild == wild && !memcmp(h->names + e->off, s, n)) return e;
    }
    return NULL;
}

int ndc_hosts_find(const NdcHosts *h, const char *name, uint32_t len, NdnsAddr *ad)
{
    const NdcEnt *e = ndc_probe(h, name, len, 0);
    for (uint32_t i = 0; !e && i < len; i++)   /* wildcards: the longest suffix first */
        if (name[i] == '.') e = ndc_probe(h, name + i + 1, len - i - 1, 1);
    if (!e) return 0;
    memset(ad, 0, sizeof *ad);
    ad->ip4 = e->ip; ad->has4 = e->has4;
    memcpy(ad->ip6, e->ip6, 16); ad->has6 = e->has6;
    return e->block ? 2 : 1;
}
uint32_t ndc_hosts_count(const NdcHosts *h) { return h ? h->ne : 0; }
void ndc_hosts_free(NdcHosts *h)
{
    if (!h) return;
    free(h->names); free(h->e); free(h->slot); free(h);
}

int ndc_ip4(const char *s, size_t n, uint32_t *ip)
{
    uint32_t v = 0;
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (part) { if (i >= n || s[i] != '.') return 0; i++; }
        uint32_t x = 0, d = 0;
        while (i < n && ndc_digit(s[i]) && d < 4) { x = x * 10 + (uint32_t)(s[i] - '0'); i++; d++; }
        if (!d || d > 3 || x > 255) return 0;
        v = v << 8 | x;
    }
    if (i != n) return 0;
    *ip = v;
    return 1;
}
static int ndc_hex(char c) { return ndc_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
/* An IPv6 address as hosts files write it (groups of 1-4 hex digits, at
 * most one "::", an IPv4 tail, a %zone) into a (network order); *zone:
 * it had one (a link-local address, of no use to a guest: left out). */
int ndc_ip6(const char *s, size_t n, uint8_t a[16], int *zone)
{
    uint16_t g[8] = { 0 };
    int at_dbl = -1;
    *zone = 0;
    const char *pct = memchr(s, '%', n);
    if (pct) {
        size_t z = n - (size_t)(pct - s) - 1;
        if (!z || z > 32) return 0;
        for (size_t i = 1; i <= z; i++)
            if (!(ndc_hex(pct[i]) || ndc_digit(pct[i]) || (pct[i] >= 'a' && pct[i] <= 'z') || (pct[i] >= 'A' && pct[i] <= 'Z') || pct[i] == '_' || pct[i] == '-' || pct[i] == '.')) return 0;
        n = (size_t)(pct - s);
        *zone = 1;
    }
    if (n < 2 || n > 45) return 0;
    int groups = 0, dbl = 0;
    size_t i = 0;
    if (s[0] == ':') { if (s[1] != ':') return 0; dbl = 1; at_dbl = 0; i = 2; }
    while (i < n) {
        size_t j = i;
        while (j < n && ndc_hex(s[j]) && j - i < 5) j++;
        if (j < n && s[j] == '.') {   /* an IPv4 tail: the last two groups */
            uint32_t ip;
            if (!ndc_ip4(s + i, n - i, &ip) || groups > 6) return 0;
            g[groups++] = (uint16_t)(ip >> 16); g[groups++] = (uint16_t)ip;
            i = n;
            break;
        }
        if (j == i || j - i > 4 || groups >= 8) return 0;
        uint16_t v = 0;
        for (size_t k = i; k < j; k++) v = (uint16_t)(v << 4 | (uint16_t)(ndc_digit(s[k]) ? s[k] - '0' : (s[k] | 0x20) - 'a' + 10));
        g[groups++] = v;
        i = j;
        if (i == n) break;
        if (s[i] != ':') return 0;
        i++;
        if (i < n && s[i] == ':') { if (dbl++) return 0; at_dbl = groups; i++; }
        else if (i == n) return 0;
    }
    if (dbl ? groups > 7 : groups != 8) return 0;
    memset(a, 0, 16);
    int tail = dbl ? groups - at_dbl : 0;   /* the groups after "::" go to the end */
    for (int k = 0; k < groups; k++) {
        int pos = dbl && k >= at_dbl ? 8 - tail + (k - at_dbl) : k;
        a[2 * pos] = (uint8_t)(g[k] >> 8); a[2 * pos + 1] = (uint8_t)g[k];
    }
    return 1;
}
/* A hosts-file name t (tn bytes) into out (lower case, no trailing dot,
 * "*." taken off: *wild); its length, 0 = not a name. */
static uint32_t ndc_name(const char *t, size_t tn, char *out, int *wild)
{
    *wild = 0;
    if (tn && t[tn - 1] == '.') tn--;
    if (tn >= 2 && t[0] == '*' && t[1] == '.') { *wild = 1; t += 2; tn -= 2; }
    if (!tn || tn > 253) return 0;
    uint32_t lab = 0;
    for (size_t i = 0; i < tn; i++) {
        char c = t[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c == '.') { if (!lab) return 0; lab = 0; out[i] = c; continue; }
        if (!((c >= 'a' && c <= 'z') || ndc_digit(c) || c == '-' || c == '_')) return 0;
        if (++lab > 63) return 0;
        out[i] = c;
    }
    return lab ? (uint32_t)tn : 0;
}

/* One table being built: entries in order, then the hash. */
/* fam 4 (ip), 6 (ip6) or 0 (block). A name already there takes the
 * other family's address; anything else for it is a duplicate. */
static int ndc_add(NdcHosts *h, uint32_t *arena, const char *nm, uint32_t len, int wild, int fam, uint32_t ip, const uint8_t *ip6, uint32_t *dups)
{
    NdcEnt *old = (NdcEnt *)ndc_probe(h, nm, len, wild);
    if (old) {   /* the first one wins, per family */
        if (fam == 4 && !old->block && !old->has4) { old->ip = ip; old->has4 = 1; }
        else if (fam == 6 && !old->block && !old->has6) { memcpy(old->ip6, ip6, 16); old->has6 = 1; }
        else (*dups)++;
        return 1;
    }
    if (h->ne >= NDC_HOSTS_MAX) return 0;
    NdcEnt *e = &h->e[h->ne];
    memset(e, 0, sizeof *e);
    e->off = *arena; e->len = (uint8_t)len; e->wild = (uint8_t)wild; e->block = (uint8_t)!fam;
    if (fam == 4) { e->ip = ip; e->has4 = 1; }
    if (fam == 6) { memcpy(e->ip6, ip6, 16); e->has6 = 1; }
    memcpy(h->names + *arena, nm, len);
    *arena += len;
    h->ne++;
    uint32_t i = ndc_hash(nm, len, wild) & (h->hn - 1);
    while (h->slot[i]) i = (i + 1) & (h->hn - 1);
    h->slot[i] = h->ne;
    return 1;
}

NdcHosts *ndc_hosts_parse(const char *buf, size_t n, uint32_t *v6, uint32_t *dups, char *err, size_t errn)
{
    *v6 = *dups = 0;
    err[0] = 0;
    if (n > NDC_FILE_MAX) { snprintf(err, errn, "more than %u bytes", NDC_FILE_MAX); return NULL; }
    NdcHosts *h = (NdcHosts *)calloc(1, sizeof *h);
    if (!h) { snprintf(err, errn, "out of memory"); return NULL; }
    h->hn = 32768;   /* a power of two >= 2 * NDC_HOSTS_MAX: probes stay short */
    h->e = (NdcEnt *)malloc(NDC_HOSTS_MAX * sizeof *h->e);
    h->slot = (uint32_t *)calloc(h->hn, sizeof *h->slot);
    h->names = (char *)malloc(n ? n : 1);   /* names are never longer than the file */
    if (!h->e || !h->slot || !h->names) { ndc_hosts_free(h); snprintf(err, errn, "out of memory"); return NULL; }
    uint32_t arena = 0, line = 0;
    for (size_t i = 0; i < n; ) {
        size_t le = i;
        while (le < n && buf[le] != '\n') le++;
        line++;
        size_t end = le;
        for (size_t k = i; k < le; k++) if (buf[k] == '#') { end = k; break; }
        if (memchr(buf + i, 0, le - i)) { snprintf(err, errn, "line %u: a NUL byte (not a text file?)", line); goto bad; }
        /* the fields: the address (or "block"), then the names */
        int field = 0, fam = 4, skip = 0, zone = 0;
        uint32_t ip = 0;
        uint8_t ip6[16] = { 0 };
        for (size_t k = i; k < end; ) {
            while (k < end && (buf[k] == ' ' || buf[k] == '\t' || buf[k] == '\r')) k++;
            if (k >= end) break;
            size_t f = k;
            while (k < end && buf[k] != ' ' && buf[k] != '\t' && buf[k] != '\r') k++;
            const char *t = buf + f;
            size_t tn = k - f;
            if (!field++) {
                if (tn == 5 && !memcmp(t, "block", 5)) fam = 0;
                else if (memchr(t, ':', tn)) {
                    if (!ndc_ip6(t, tn, ip6, &zone)) { snprintf(err, errn, "line %u: not an IPv6 address", line); goto bad; }
                    fam = 6; skip = zone;
                } else if (!ndc_ip4(t, tn, &ip)) { snprintf(err, errn, "line %u: not an IPv4 address (a.b.c.d), an IPv6 one or \"block\"", line); goto bad; }
                continue;
            }
            char nm[254];
            int wild;
            uint32_t len = ndc_name(t, tn, nm, &wild);
            if (!len) { snprintf(err, errn, "line %u: name %d: not a host name (letters, digits, '-', '_'; labels of 1-63, at most 253 characters; \"*.\" only in front)", line, field - 1); goto bad; }
            if (skip) { (*v6)++; continue; }
            if (!ndc_add(h, &arena, nm, len, wild, fam, ip, ip6, dups)) { snprintf(err, errn, "line %u: more than %u names", line, NDC_HOSTS_MAX); goto bad; }
        }
        if (field == 1) { snprintf(err, errn, "line %u: an address with no name", line); goto bad; }
        i = le + 1;
    }
    return h;
bad:
    ndc_hosts_free(h);
    return NULL;
}

