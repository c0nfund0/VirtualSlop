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
