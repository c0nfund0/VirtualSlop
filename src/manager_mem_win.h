/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_mem_win.h - Settings > System > Memory now...: the memory of a
 * running VM, over its control pipe (`memory`, `memory set N`,
 * src/ctl/ctl_memory.c). The VM keeps the new size in its vm.cfg itself:
 * mem_now_fresh() takes it from there before Settings saves the file.
 */
#ifndef VSLOP_MANAGER_MEM_WIN_H
#define VSLOP_MANAGER_MEM_WIN_H
#include "manager_mem.h"

/* 1 = the running VM's answer in *m; 0 = why */
static int mem_ask(const VmItem *it, MgrMem *m, char *why, size_t n, DWORD wait)
{
    char reply[1400] = "", msg[1400] = "";
    g_pipe_wait = wait;
    int ok = mgd_ctl_vm(it, "memory", reply, sizeof reply, msg, sizeof msg, 0);
    g_pipe_wait = 5000;
    if (ok && mgr_mem_parse(reply, m)) return 1;
    mgr_usb_clean(msg);
    snprintf(why, n, "%s", ok || strstr(msg, "unknown command") ? "this VM was started by an older vslop: restart it" : msg[0] ? msg : "the VM did not answer: try again");
    return 0;
}
/* Why the button is off for a running VM, "" = on */
static void mem_why(const VmItem *it, char *why, size_t n)
{
    MgrMem m;
    MgrEngineUi u;
    EngineCfg c = { ENGINE_NATIVE, GPU_NONE, GUEST_OS_WINDOWS };
    why[0] = 0;
    mgr_vm_engine_cfg(&it->vm, &c);
    mgr_engine_ui(&c, &u);
    if (!u.on[MUI_MEMORY]) { snprintf(why, n, "%s", u.why[MUI_MEMORY]); return; }
    if (mem_ask(it, &m, why, n, 800)) snprintf(why, n, "%s", m.why);
}
static void mem_button_state(HWND d, const VmItem *it)
{
    char why[1400] = "", t[1500] = "";
    int run = sn_running(it);
    if (run) mem_why(it, why, sizeof why);
    EnableWindow(GetDlgItem(d, IDC_MEM_NOW), run && !why[0]);
    if (why[0]) snprintf(t, sizeof t, "Memory while the VM runs: %s.", why);
    set_text8(d, IDC_MEM_WHY, t);
}

typedef struct { MgrMem m; unsigned mb; } MemDlg;
static INT_PTR CALLBACK mem_proc(HWND d, UINT msg, WPARAM w, LPARAM l)
{
    static MemDlg *s;
    if (msg == WM_INITDIALOG) {
        char t[300];
        s = (MemDlg *)l;
        snprintf(t, sizeof t, "The guest has %lu MB now%s. It can have %lu to %lu MB.", s->m.now, s->m.now != s->m.asked ? " and is still changing it" : "",
                 s->m.start, s->m.max);
        set_text8(d, IDC_MS_NOW, t);
        SetDlgItemInt(d, IDC_MS_MB, (UINT)s->m.asked, FALSE);
        return TRUE;
    }
    if (msg != WM_COMMAND) return FALSE;
    if (LOWORD(w) == IDCANCEL) { EndDialog(d, IDCANCEL); return TRUE; }
    if (LOWORD(w) != IDOK) return FALSE;
    BOOL ok = FALSE;
    UINT mb = GetDlgItemInt(d, IDC_MS_MB, &ok, FALSE);
    if (!ok || mb < s->m.start || mb > s->m.max) { ask(d, MB_OK | MB_ICONWARNING, "Memory: %lu to %lu MB.", s->m.start, s->m.max); return TRUE; }
    s->mb = mb;
    EndDialog(d, IDOK);
    return TRUE;
}
static void mem_run(HWND d, const VmItem *it, unsigned mb)
{
    char cmd[40], reply[1400] = "", msg[1400] = "";
    snprintf(cmd, sizeof cmd, "memory set %u", mb);
    int ok = mgd_ctl_vm(it, cmd, reply, sizeof reply, msg, sizeof msg, 0);
    char *t = ok ? reply : msg;
    mgr_usb_clean(t);      /* the VM's answer: text from another process */
    if (g_selftest) say("memory set: %d: %s", ok, t);
    ask(d, MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING), "%s", t[0] ? t : "The VM did not answer in time: Memory now... shows its size.");
}
static void mem_dialog(HWND d, const VmItem *it)
{
    MemDlg s;
    char why[1400] = "";
    memset(&s, 0, sizeof s);
    if (!mem_ask(it, &s.m, why, sizeof why, 5000) || s.m.why[0]) { ask(d, MB_OK | MB_ICONINFORMATION, "Memory while the VM runs: %s.", why[0] ? why : s.m.why); return; }
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_MEMSIZE), d, mem_proc, (LPARAM)&s) == IDOK) mem_run(d, it, s.mb);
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
