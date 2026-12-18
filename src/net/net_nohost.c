/* SPDX-License-Identifier: GPL-2.0-or-later */
/* net_nohost.c - see net_nohost.h. */
#include "net/net_nohost.h"
int g_net_nohost;   /* -net user,nohost */

#define NH_GW      0x0A000202u   /* 10.0.2.2, as NU_GW */

struct nh_cache_state nh_cache[NH_CACHE];
static unsigned nh_next;

/* 1 = with nohost, the guest may not reach dst (an address as the guest
 * sends it, host byte order, before net_user.h maps 10.0.2.x to the host's). */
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
