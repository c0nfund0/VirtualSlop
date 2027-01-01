/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * live_mem_win.h - live_dlg_win.h's row for a running VM's memory, in the
 * control port's words as live_cpu_win.h: `memory`, `memory set N`
 * (docs/CONTROL_API.md). From what the VM started with to its maximum, in
 * the steps of the guest's driver.
 */
#ifndef VSLOP_LIVE_MEM_WIN_H
#define VSLOP_LIVE_MEM_WIN_H
#include "live_cpu_win.h"
#include "manager_mem.h"

static int live_mem_read(void *ctx, LdRow *r, char *err, size_t n)
{
    LiveCpu *l = (LiveCpu *)ctx;
    char t[1400] = "";
    MgrMem m;
    if (!l->cmd(l->ctx, "memory", t, sizeof t)) return snprintf(err, n, "%s", t), 0;
    if (!mgr_mem_parse(t, &m)) return snprintf(err, n, "The VM's answer about its memory makes no sense."), 0;
    r->min = (int)m.start; r->max = (int)m.max; r->step = m.step && m.step <= MGR_MEM_MAX ? (int)m.step : 1;
    r->tick = (r->max - r->min) / r->step / 16;
    if (r->tick < 1) r->tick = 1;
    r->now = (int)m.now; r->asked = (int)m.asked;
    r->can = !m.why[0];
    if (strstr(m.why, "without a maximum"))
        snprintf(r->why, sizeof r->why, "Fixed while this VM runs. To change that: shut it down and set how far its memory \"can grow to\" in "
                                        "vslop-manager, Settings > System.");
    else snprintf(r->why, sizeof r->why, "Not now: %.220s.", m.why);
    if (strstr(t, " note: the host had no memory")) snprintf(r->note, sizeof r->note, "This PC had too little memory free for all of the last growth. Free some on the PC, then set the size again.");
    else if (m.now > m.asked) snprintf(r->note, sizeof r->note, "the guest gives back what it can empty");
    return 1;
}
static int live_mem_apply(void *ctx, int row, int val, char *msg, size_t n)
{
    LiveCpu *l = (LiveCpu *)ctx;
    char c[40], t[1600] = "";
    (void)row;
    snprintf(c, sizeof c, "memory set %d", val);
    int ok = l->cmd(l->ctx, c, t, sizeof t);
    if (!ok) snprintf(msg, n, "%s", t[0] ? t : "The VM did not answer.");
    else if (strstr(t, "could not be changed")) snprintf(msg, n, "Asked for, but vm.cfg could not be written: the next start has the old value.");
    return ok;
}
static void live_mem_text(const LdRow *r, int row, int val, int below, char *out, size_t n)
{
    (void)row;
    if (!below) snprintf(out, n, "%d MB", val);
    else snprintf(out, n, "%d to %d MB. The guest's driver makes the change in its own time and gives back only memory it can empty.", r->min, r->max);
}
static const LdOps live_mem_ops = { L"Memory of the running VM", 1, { L"&Memory:" }, live_mem_read, live_mem_apply, live_mem_text, live_cpu_done };

#endif /* VSLOP_LIVE_MEM_WIN_H */
