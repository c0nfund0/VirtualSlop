/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_bridge.c - bridged networking: see net_bridge.h. */
#include "net/net_bridge.h"
#include "net/net_user.h"    /* NET_CARDS, net_card_receive(), net_card_room() */
#include "net/net_pcap.h"    /* ncap_frame() */

#ifndef BRIDGE_TO_GUEST                  /* a test may catch the frames instead */
#define BRIDGE_TO_GUEST(f, n) net_card_receive((f), (n))
#define BRIDGE_ROOM()         net_card_room(2)
#endif

const BridgeHost *bridge_host;

typedef struct {
    char name[BRIDGE_NAME_MAX + 1];   /* "" = not bridged */
    intptr_t h;
    int open;                         /* h is attached (read without the lock by bridge_active()) */
    int failed;                       /* the adapter failed: the link is down */
    uint64_t rx, rx_b, tx, tx_b, rx_bad, tx_bad, tx_full;
} BridgeCard;
static BridgeCard bc[NET_CARDS];
static uint8_t bridge_buf[BRIDGE_FRAME_MAX + 1];   /* one byte more: a longer frame shows */

int bridge_name_ok(const char *s, size_t n)
{
    if (!s || !n || n > BRIDGE_NAME_MAX || s[0] == ' ' || s[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == ' ' || c == '-' || c == '_' || c == '.' || c == ':' || c == '{' || c == '}')) return 0;
    }
    return 1;
}
int bridge_set(int card, const char *name, size_t n, char *err, size_t errn)
{
    if (card < 0 || card >= NET_CARDS) return 0;
    if (!name) { bc[card].name[0] = 0; return 1; }
    if (!bridge_name_ok(name, n)) {
        snprintf(err, errn, "ifname=NAME: 1 to %u letters, digits, spaces, '-', '_', '.', ':', '{' or '}'", BRIDGE_NAME_MAX);
        return 0;
    }
    memcpy(bc[card].name, name, n);
    bc[card].name[n] = 0;
    return 1;
}
int bridge_on(int card) { return card >= 0 && card < NET_CARDS && bc[card].name[0]; }
const char *bridge_name(int card) { return bridge_on(card) ? bc[card].name : ""; }

static void bridge_exit_atexit(void) { bridge_exit(); }
int bridge_start(char *err, size_t errn)
{
    int any = 0;
    for (int c = 0; c < NET_CARDS; c++) {
        BridgeCard *k = &bc[c];
        if (!k->name[0] || k->open) continue;
        if (!bridge_host || !bridge_host->open) {
            snprintf(err, errn, "bridge,ifname=%s: this build has no bridged networking", k->name);
            bridge_exit();
            return 0;
        }
        char why[600];
        why[0] = 0;
        intptr_t h = bridge_host->open(k->name, why, sizeof why);
        if (h == -1) {
            snprintf(err, errn, "bridge,ifname=%s: %s", k->name, why[0] ? why : "cannot open it");
            bridge_exit();
            return 0;
        }
        k->h = h;
        k->failed = 0;
        (void)ATOM_XCHG(&k->open, 1);
        if (!any++) atexit(bridge_exit_atexit);
    }
    return 1;
}
void bridge_exit(void)
{
    for (int c = 0; c < NET_CARDS; c++) {
        BridgeCard *k = &bc[c];
        if (!ATOM_LOAD(&k->open)) continue;
        (void)ATOM_XCHG(&k->open, 0);
        if (bridge_host && bridge_host->close) bridge_host->close(k->h);
    }
}
static void bridge_fail(BridgeCard *k, const char *what)
{
    if (k->failed) return;
    k->failed = 1;
    vlog(LOG_WARN, "bridge,ifname=%s: the adapter failed on %s; the card has no link from now on", k->name, what);
}

void bridge_tx(int card, const uint8_t *f, uint32_t n)
{
    if (!bridge_on(card)) return;
    BridgeCard *k = &bc[card];
    if (!k->open || k->failed) return;
    if (n < 14 || n > BRIDGE_FRAME_MAX) { k->tx_bad++; return; }
    ncap_frame(f, n);   /* capture= (net_pcap.h): every frame the guest sent */
    int r = bridge_host->write(k->h, f, n);
    if (r < 0) { bridge_fail(k, "a write"); return; }
    if (!r) { k->tx_full++; return; }
    k->tx++; k->tx_b += n;
}
void bridge_poll(int card)
{
    if (!bridge_on(card)) return;
    BridgeCard *k = &bc[card];
    if (!k->open || k->failed) return;
    for (unsigned i = 0; i < BRIDGE_RX_BUDGET; i++) {
        if (!BRIDGE_ROOM()) return;   /* they wait in the host's queue */
        int r = bridge_host->read(k->h, bridge_buf, sizeof bridge_buf);
        if (r < 0) { bridge_fail(k, "a read"); return; }
        if (!r) return;
        if (r < 14 || (uint32_t)r > BRIDGE_FRAME_MAX) { k->rx_bad++; continue; }
        if (BRIDGE_TO_GUEST(bridge_buf, (uint32_t)r)) { k->rx++; k->rx_b += (uint32_t)r; }
    }
}
int bridge_active(void)
{
    for (int c = 0; c < NET_CARDS; c++) if (ATOM_LOAD(&bc[c].open)) return 1;
    return 0;
}
void bridge_stat(char *out, size_t n)
{
    size_t k = 0;
    out[0] = 0;
    LOCK();
    for (int c = 0; c < NET_CARDS; c++) {
        const BridgeCard *b = &bc[c];
        if (!b->name[0]) continue;
        int r = snprintf(out + k, n - k, "bridge card %d: %s, %s; in %llu frames %llu bytes (%llu bad), out %llu frames %llu bytes (%llu bad, %llu dropped: queue full)\n",
                         c, b->name, !b->open ? "not open" : b->failed ? "failed" : "up",
                         (unsigned long long)b->rx, (unsigned long long)b->rx_b, (unsigned long long)b->rx_bad,
                         (unsigned long long)b->tx, (unsigned long long)b->tx_b, (unsigned long long)b->tx_bad, (unsigned long long)b->tx_full);
        if (r < 0 || (size_t)r >= n - k) break;
        k += (size_t)r;
    }
    UNLOCK();
}
