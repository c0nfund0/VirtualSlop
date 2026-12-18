/* SPDX-License-Identifier: GPL-2.0-or-later */
/* fd_budget.c - see fd_budget.h. */
#include "core/fd_budget.h"

#define FDB_MAX_USERS 4

uint32_t g_fd_budget;
static uint32_t (*fdb_users[FDB_MAX_USERS])(void);
static int fdb_n;

void fd_budget_add(uint32_t (*count)(void))
{
    for (int i = 0; i < fdb_n; i++) if (fdb_users[i] == count) return;
    if (fdb_n < FDB_MAX_USERS) fdb_users[fdb_n++] = count;
}

uint32_t fd_budget_limit(void)
{
    if (!g_fd_budget) {
        uint32_t lim = host_fd_limit(), keep = lim / 4 > 256 ? lim / 4 : 256;
        g_fd_budget = lim > keep + 64 ? lim - keep : 64;
    }
    return g_fd_budget;
}

uint32_t fd_budget_used(void)
{
    uint32_t n = 0;
    for (int i = 0; i < fdb_n; i++) n += fdb_users[i]();
    return n;
}

int fd_budget_room(uint32_t n)
{
    uint32_t lim = fd_budget_limit(), used = fd_budget_used();
    return used <= lim && n <= lim - used;
}
