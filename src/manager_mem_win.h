/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_mem_win.h - right-click > Memory...: the memory of a running VM,
 * a slider (live_mem_win.h) over its control pipe (`memory`, `memory set N`,
 * src/ctl/ctl_memory.c). The VM keeps the new size in its vm.cfg itself:
 * mem_now_fresh() takes it from there before Settings saves the file.
 */
#ifndef VSLOP_MANAGER_MEM_WIN_H
#define VSLOP_MANAGER_MEM_WIN_H
#include "live_mem_win.h"

static void do_memory(void)
{
    int i = selected();
    if (i < 0 || !sn_running(&g_vms[i])) return;
    mgd_live_dialog(g_main, &g_vms[i], &live_mem_ops, 0);
    list_refresh(NULL);   /* vslop wrote mem-now to vm.cfg */
}
/* v, about to be saved, gets the mem-now the running VM has written since
 * the dialog read the file */
static void mem_now_fresh(const VmItem *it, MgrVm *v)
{
    if (!sn_running(it)) return;
    VmItem *f = (VmItem *)malloc(sizeof *f);
    if (!f) return;
    *f = *it;
    if (vm_load(f)) {
        const char *now = mgr_other_get(&f->vm, "mem-now");
        mgr_other_set(v, "mem-now", now);
    }
    free(f);
}

#endif /* VSLOP_MANAGER_MEM_WIN_H */
