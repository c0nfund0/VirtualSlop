/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * live_cpu_win.h - live_dlg_win.h's rows for a running VM's CPUs: how many
 * it has and its CPU limit. Both programs speak the control port's words
 * (`cpu`, `cpu count N`, `cpu limit P|off`: docs/CONTROL_API.md): the VM
 * window to its own ctl/ctl_cpu.h, vslop-manager through the control pipe.
 */
#ifndef VSLOP_LIVE_CPU_WIN_H
#define VSLOP_LIVE_CPU_WIN_H
#include "live_dlg_win.h"
#include "manager_cpu.h"

/* a command's answer (UTF-8, any text of the VM's) in out; 1 = taken.
 * Called on the dialog's thread. */
typedef int (*LiveCmd)(void *ctx, const char *cmd, char *out, size_t n);
typedef struct { LiveCmd cmd; void *ctx; void (*done)(void *); } LiveCpu;

static int live_cpu_read(void *ctx, LdRow *r, char *err, size_t n)
{
    LiveCpu *l = (LiveCpu *)ctx;
    char t[2048] = "";
    MgdCpu c;
    if (!l->cmd(l->ctx, "cpu", t, sizeof t)) return snprintf(err, n, "%s", t), 0;
    if (!mgd_cpu_parse(t, &c)) return snprintf(err, n, "The VM's answer about its CPUs makes no sense."), 0;
    r[0].min = 1; r[0].max = c.max; r[0].step = r[0].tick = 1;
    r[0].now = c.count; r[0].asked = c.asked; r[0].can = c.change;
    if (strstr(c.why, "is fixed"))
        snprintf(r[0].why, sizeof r[0].why, "Fixed while this VM runs. For a Linux guest: shut it down and tick \"CPUs can be changed while running\" in "
                                            "vslop-manager, Settings > System.");
    else snprintf(r[0].why, sizeof r[0].why, "Not now: %.200s.", c.why);
    if (c.refused) snprintf(r[0].note, sizeof r[0].note, "the guest refused to give one up. The next reset or start has the new number.");
    r[1].min = 1; r[1].max = 100; r[1].step = 1; r[1].tick = 10;
    r[1].now = r[1].asked = c.limit ? c.limit : 100;
    r[1].can = 1;
    r[1].aux = c.host;
    return 1;
}
static int live_cpu_apply(void *ctx, int row, int val, char *msg, size_t n)
{
    LiveCpu *l = (LiveCpu *)ctx;
    char c[40], t[1400] = "";
    if (!row) snprintf(c, sizeof c, "cpu count %d", val);
    else if (val < 100) snprintf(c, sizeof c, "cpu limit %d", val);
    else snprintf(c, sizeof c, "cpu limit off");
    int ok = l->cmd(l->ctx, c, t, sizeof t);
    if (!ok) snprintf(msg, n, "%s", t[0] ? t : "The VM did not answer.");
    else if (strstr(t, "could not be changed")) snprintf(msg, n, "Changed, but vm.cfg could not be written: the next start has the old value.");
    return ok;
}
static void live_cpu_text(const LdRow *r, int row, int val, int below, char *out, size_t n)
{
    if (!row) {
        if (!below) snprintf(out, n, "%d CPU%s", val, val == 1 ? "" : "s");
        else snprintf(out, n, "For Linux guests: Windows takes no change while it runs. An added CPU has to be switched on in the guest; the guest tools do that.");
        return;
    }
    if (!below) { if (val >= 100) snprintf(out, n, "No limit"); else snprintf(out, n, "%d%%", val); return; }
    int m = val * r->aux * 10;   /* thousandths of a processor; at least a tenth, as core/cpu_throttle.h */
    if (m < 100) m = 100;
    if (!r->aux) snprintf(out, n, "Percent of all of this PC's processors together. Works with every guest.");
    else if (val >= 100) snprintf(out, n, "No limit: up to all of this PC's %d processors. Works with every guest.", r->aux);
    else snprintf(out, n, "%d%% = %d.%d of this PC's %d processors. Works with every guest.", val, m / 1000, m % 1000 / 100, r->aux);
}
static void live_cpu_done(void *ctx)
{
    LiveCpu *l = (LiveCpu *)ctx;
    if (l->done) l->done(l->ctx);
    free(l);
}
static const LdOps live_cpu_ops = { L"CPUs of the running VM", 2, { L"&CPUs:", L"CPU &limit:" }, live_cpu_read, live_cpu_apply, live_cpu_text, live_cpu_done };

/* Shows ops' dialog (live_cpu_ops, live_mem_ops) over owner. ctx goes to
 * cmd() and in the end to done(). */
static HWND live_dialog(HWND owner, const LdOps *ops, LiveCmd cmd, void *ctx, void (*done)(void *), int modeless)
{
    LiveCpu *l = (LiveCpu *)malloc(sizeof *l);
    if (!l) { if (done) done(ctx); return NULL; }
    l->cmd = cmd; l->ctx = ctx; l->done = done;
    return ld_run(owner, ops, l, modeless);
}

#endif /* VSLOP_LIVE_CPU_WIN_H */
