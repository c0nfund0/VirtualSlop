/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_nohost.c - see net_nohost.h. */
#include "net/net_nohost.h"
int g_net_nohost = 1;   /* the guest reaches the host only with -net user,host */
int g_net_restrict;     /* -net user,restrict=... (NET_RESTRICT_*) */

#include "net/net_user.h"
#define NH_GW      NU_GW         /* the selected card's gateway: 10.0.2.2 for card 0 */

struct nh_cache_state nh_cache[NH_CACHE];
static unsigned nh_next;

int nu_nohost_blocks(uint32_t dst)
{
    if (!g_net_nohost) return 0;
    if (dst == NH_GW || (dst >> 24) == 127 || !dst) return 1;
    if ((dst & 0xFFFFFF00u) == (NH_GW & 0xFFFFFF00u)) return 0;   /* 10.0.2.x: the NAT's own, never the host's */
    if ((dst >> 28) >= 14) return 0;                              /* multicast, broadcast: net_user.h refuses */
    uint64_t now = host_ns();
    for (int i = 0; i < NH_CACHE; i++)
        if (nh_cache[i].t && nh_cache[i].ip == dst && now - nh_cache[i].t < NH_TTL_NS) return nh_cache[i].local;
    int local = host_addr_is_local(dst) != 0;   /* "cannot tell" counts as local: refuse */
    unsigned k = nh_next++ % NH_CACHE;
    nh_cache[k].ip = dst; nh_cache[k].local = local; nh_cache[k].t = now ? now : 1;
    return local;
}

int nu_private_addr(uint32_t dst)
{
    static const struct { uint32_t net, mask; } r[] = {
        { 0x00000000u, 0xFF000000u },   /* 0/8 "this network" */
        { 0x0A000000u, 0xFF000000u },   /* 10/8 (RFC 1918) */
        { 0x64400000u, 0xFFC00000u },   /* 100.64/10 carrier-grade NAT (RFC 6598) */
        { 0x7F000000u, 0xFF000000u },   /* 127/8 loopback */
        { 0xA9FE0000u, 0xFFFF0000u },   /* 169.254/16 link-local, cloud metadata */
        { 0xAC100000u, 0xFFF00000u },   /* 172.16/12 (RFC 1918) */
        { 0xC0000000u, 0xFFFFFF00u },   /* 192.0.0/24 protocol assignments (RFC 6890) */
        { 0xC0A80000u, 0xFFFF0000u },   /* 192.168/16 (RFC 1918) */
        { 0xC6120000u, 0xFFFE0000u },   /* 198.18/15 benchmarking, used by some LAN gear */
        { 0xE0000000u, 0xE0000000u },   /* 224/3 multicast, reserved, broadcast */
    };
    if ((dst & 0xFFFFFF00u) == (NH_GW & 0xFFFFFF00u)) return 0;   /* the NAT's own: net_user.h decides */
    for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++)
        if ((dst & r[i].mask) == r[i].net) return 1;
    return 0;
}

int nu_net_blocks(uint32_t dst)
{
    if (g_net_restrict == NET_RESTRICT_ISOLATED) return 1;   /* DHCP and DNS are the NAT's own (net_dns.h) */
    if (g_net_restrict == NET_RESTRICT_HOSTONLY && dst != NH_GW && dst != NU_DNS) return 1;
    if (g_net_restrict == NET_RESTRICT_INTERNET && nu_private_addr(dst)) return 1;
    return nu_nohost_blocks(dst);
}

/* ------------------------------------------------ IPv6 */
#include "net/net_ip6.h"
static struct { uint8_t ip[16]; int r; uint64_t t; } nh6_cache[NH6_CACHE];
static unsigned nh6_next;
static int nh6_check(const uint8_t a[16])
{
    uint64_t now = host_ns();
    for (int i = 0; i < NH6_CACHE; i++)
        if (nh6_cache[i].t && !memcmp(nh6_cache[i].ip, a, 16) && now - nh6_cache[i].t < NH_TTL_NS) return nh6_cache[i].r;
    int r = host_addr6_check(a);
    unsigned k = nh6_next++ % NH6_CACHE;
    memcpy(nh6_cache[k].ip, a, 16); nh6_cache[k].r = r; nh6_cache[k].t = now ? now : 1;
    return r;
}
/* the classes never reached (net_nohost.h) */
static int nh6_never(const uint8_t a[16])
{
    static const uint8_t z[10];
    if (a[0] == 0xFF) return 1;                                   /* multicast */
    if (a[0] == 0xFE && (a[1] & 0x80)) return 1;                  /* fe80::/10, fec0::/10 */
    if (!memcmp(a, z, 10) && ((!a[10] && !a[11]) || (a[10] == 0xFF && a[11] == 0xFF))) return 1;   /* ::/96 (:: and ::1 too), ::ffff:0:0/96 */
    if (a[0] == 0x20 && a[1] == 0x02) return 1;                   /* 6to4 */
    if (a[0] == 0x20 && a[1] == 0x01 && !a[2] && !a[3]) return 1;  /* Teredo */
    return 0;
}
static int nh6_lan_prefix(const uint8_t a[16])
{
    static const uint8_t lu64[6] = { 0, 0x64, 0xFF, 0x9B, 0, 1 };   /* 64:ff9b:1::/48 */
    return (a[0] & 0xFE) == 0xFC || !memcmp(a, lu64, 6);
}
int nu_private6(const uint8_t a[16])
{
    uint32_t v4;
    if (nip6_nat64(a, &v4)) return nu_private_addr(v4);
    return nh6_never(a) || nh6_lan_prefix(a);
}
int nu_net_blocks6(const uint8_t a[16])
{
    uint32_t v4;
    if (g_net_restrict == NET_RESTRICT_ISOLATED || g_net_restrict == NET_RESTRICT_HOSTONLY) return 1;
    if (nh6_never(a)) return 1;
    if (nip6_nat64(a, &v4))   /* IPv4's rules for the address inside; never loopback, 0/8 or multicast through it */
        return (v4 >> 24) == 127 || (v4 >> 24) == 0 || (v4 >> 28) >= 14 || nu_net_blocks(v4);
    int internet = g_net_restrict == NET_RESTRICT_INTERNET;
    if (internet && nh6_lan_prefix(a)) return 1;
    if (!internet && !g_net_nohost) return 0;   /* the host and the LAN both allowed: nothing to ask */
    int r = nh6_check(a);
    if (r < 0) return 1;   /* cannot tell: refuse */
    return (g_net_nohost && (r & NH6_LOCAL)) || (internet && (r & (NH6_LAN | NH6_LOCAL)));
}
