/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_cpu_win.h - a VM's CPUs in the manager (0.7). Settings > System:
 * the box that lets the count change while the VM runs (max-cpus); on a
 * running VM the limit and the count applied at once through its control
 * pipe (`cpu limit`, `cpu count`), and the line that says what can change
 * now. vm.cfg is saved by the dialog first; vslop then writes the same
 * values. Right-click > CPUs...: the sliders (live_cpu_win.h).
 */
#ifndef VSLOP_MANAGER_CPU_WIN_H
#define VSLOP_MANAGER_CPU_WIN_H

#include "live_cpu_win.h"

#define MGD_CPU_OLD "this VM was started by an older vslop: the change waits for its next start"

/* Why cap (MUI_CPU_*) is off with this VM's engine, or NULL */
static const char *mgd_cpu_engine_why(const VmItem *it, int cap)
{
    static MgrEngineUi u;
    EngineCfg c = { ENGINE_NATIVE, GPU_NONE, GUEST_OS_WINDOWS };
    mgr_vm_engine_cfg(&it->vm, &c);
    mgr_engine_ui(&c, &u);
    return u.on[cap] ? NULL : u.why[cap];
}
static int mgd_cpu_ask(const VmItem *it, MgdCpu *c, char *msg, size_t n, DWORD wait)
{
    char reply[2048] = "";
    g_pipe_wait = wait;
    int ok = mgd_ctl_vm(it, "cpu", reply, sizeof reply, msg, n, 1);
    g_pipe_wait = 5000;
    if (ok && mgd_cpu_parse(reply, c)) return 1;
    if (ok || strstr(msg, "unknown command")) snprintf(msg, n, "%s", MGD_CPU_OLD);
    return 0;
}
/* The System page's last line, empty while the VM is off */
static void mgd_cpu_note(HWND d, const VmItem *it)
{
    char t[700] = "", msg[1400] = "";
    MgdCpu c;
    const char *lw = mgd_cpu_engine_why(it, MUI_CPU_LIMIT), *cw = mgd_cpu_engine_why(it, MUI_CPU_COUNT);
    if (sn_running(it)) {
        if (lw && cw) snprintf(t, sizeof t, "Running: CPUs and limit from the next start (%s).", lw);
        else if (!mgd_cpu_ask(it, &c, msg, sizeof msg, 800)) snprintf(t, sizeof t, "Running: %.300s", msg);
        else if (cw) snprintf(t, sizeof t, "Running: the limit changes at once. CPUs at the next start: %.90s", cw);
        else if (c.change) snprintf(t, sizeof t, "Running: the limit changes at once; CPUs too (1 to %d, now %d) with a Linux guest, not with Windows. "
                                                 "Sliders for both: right-click the VM, CPUs.", c.max, c.count);
        else snprintf(t, sizeof t, "Running: the limit changes at once (slider: right-click the VM, CPUs). CPUs at the next start: %.90s", strstr(c.why, "is fixed")
                      ? "their number is fixed while it runs." : c.why);
    }
    mgr_usb_clean(t);
    set_text8(d, 3112, t);
}
/* ---- the box "CPUs can be changed while running": max-cpus. One already
 * in vm.cfg stays while the box is ticked; a new tick takes this PC's
 * processor count. At least the VM's CPUs, or the VM would not start. */
static int mgd_pc_cpus(void)   /* this PC's logical processors, in all groups */
{
    typedef DWORD (WINAPI *count_fn)(WORD);
    count_fn f;
    FARPROC p = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetActiveProcessorCount");
    memcpy(&f, &p, sizeof f);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    DWORD n = f ? f(0xFFFF) : 0;
    return (int)(n ? n : si.dwNumberOfProcessors);
}
static int mgd_cpu_box_value(HWND d)
{
    if (IsDlgButtonChecked(d, IDC_CPUMAX) != BST_CHECKED) return 0;
    const char *o = g_set_vm ? mgr_other_get(g_set_vm, "max-cpus") : NULL;
    int n = o ? mgd_cpu_num(o, MGR_CPUS_MAX) : 0, cpus = (int)GetDlgItemInt(d, IDC_CPUS, NULL, FALSE);
    if (!n) n = mgd_pc_cpus();
    if (n < cpus) n = cpus;
    return n > MGR_CPUS_MAX ? MGR_CPUS_MAX : n < 1 ? 1 : n;
}
/* its text and state; note: it was clicked, the page's last line says when it counts */
static void mgd_cpu_box(HWND d, int note)
{
    EngineCfg c;
    char t[200];
    settings_engine_cfg(d, &c);
    int os = (int)SendDlgItemMessageW(d, IDC_GEN_OS, CB_GETCURSEL, 0, 0);
    int known = hcs_guest_os_parse(g_set_vm ? mgr_other_get(g_set_vm, "guest-os") : NULL) >= 0 ||
                hcs_guest_os_parse(os >= 0 && os < MGR_OS_N ? mgr_os_ids[os] : NULL) >= 0;
    const char *why = c.engine == ENGINE_HCS ? "not with the Hyper-V engine" : known && c.guest_os == GUEST_OS_WINDOWS ? "not with Windows guests" : NULL;
    int n = mgd_cpu_box_value(d);
    snprintf(t, sizeof t, "CPUs can be changed while r&unning%s%s", why ? ": " : known ? " (Linux guests)" : " (only if the guest is Linux)", why ? why : "");
    if (n) { size_t l = strlen(t); snprintf(t + l, sizeof t - l, why ? " (set: up to %d)" : ", up to %d", n); }
    set_text8(d, IDC_CPUMAX, t);
    EnableWindow(GetDlgItem(d, IDC_CPUMAX), !why || n);   /* a ticked one can always be taken out */
    if (!note || !g_set_it || !sn_running(g_set_it)) return;
    const char *o = g_set_vm ? mgr_other_get(g_set_vm, "max-cpus") : NULL;
    if ((o != NULL) == (n != 0)) mgd_cpu_note(d, g_set_it);
    else set_text8(d, 3112, "Running: whether the CPUs can be changed while it runs changes at the VM's next start.");
}
/* max-cpus becomes max (0: none): snapshots taken running load only with
 * the old one. 1 = save. */
static int mgd_cpu_snaps_ok(HWND d, const VmItem *it, int max)
{
    const char *o = mgr_other_get(&it->vm, "max-cpus");
    int was = o ? mgd_cpu_num(o, MGR_CPUS_MAX) : 0, k = 0;
    if (was == max) return 1;
    SnList *l = (SnList *)malloc(sizeof *l);
    if (!l) return 1;
    sn_load(it, l);
    for (int i = 0; i < l->n; i++) k += l->s[i].state;
    free(l);
    return !k || ask(d, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
                     "This VM has %d snapshot%s taken while it ran. %s load%s only with \"CPUs can be changed while running\" as it is now: "
                     "to go back to one, set the box back first.\n\nChange it anyway?", k, k == 1 ? "" : "s", k == 1 ? "It" : "They", k == 1 ? "s" : "") == IDYES;
}

/* ---- right-click > CPUs...: ctx is a copy of the item, the dialog's thread asks */
static int mgd_cpu_live_cmd(void *ctx, const char *cmd, char *out, size_t n)
{
    char msg[1400] = "";
    g_pipe_wait = 10000;   /* this thread's own; a guest gets 3 s to give a CPU back */
    int ok = mgd_ctl_vm((const VmItem *)ctx, cmd, out, n, msg, sizeof msg, !strcmp(cmd, "cpu"));
    if (!ok) {
        snprintf(out, n, "%s", strstr(msg, "unknown command") ? "This VM was started by an older vslop: start it again to change its CPUs." : msg);
        mgr_usb_clean(out);   /* text from another process */
    }
    return ok;
}
static HWND mgd_cpu_dialog(HWND owner, const VmItem *it, int modeless)
{
    VmItem *c = (VmItem *)malloc(sizeof *c);
    if (!c) return NULL;
    *c = *it;
    g_cpu_dlg = 1;
    HWND d = live_cpu_dialog(owner, mgd_cpu_live_cmd, c, free, modeless);
    g_cpu_dlg = 0;
    return d;
}
static void do_cpus(void)
{
    int i = selected();
    if (i < 0 || !sn_running(&g_vms[i])) return;
    mgd_cpu_dialog(g_main, &g_vms[i], 0);
    list_refresh(NULL);   /* vslop wrote the new values to vm.cfg */
}

/* one command; its answer as a line of out */
static void mgd_cpu_send(const VmItem *it, const char *cmd, const char *what, char *out, size_t n)
{
    char reply[1400] = "", msg[1400] = "";
    g_pipe_wait = 10000;   /* a guest gets 3 s to give a CPU back */
    int ok = mgd_ctl_vm(it, cmd, reply, sizeof reply, msg, sizeof msg, 0);
    g_pipe_wait = 5000;
    if (!ok && strstr(msg, "unknown command")) snprintf(msg, sizeof msg, "%s", MGD_CPU_OLD);
    char *t = ok ? reply : msg;
    mgr_usb_clean(t);      /* the VM's answer: text from another process */
    if (g_selftest) say("%s: %d: %s", cmd, ok, t);
    size_t o = strlen(out);
    snprintf(out + o, n - o, "%s%s: %.1200s\n", what, ok ? "" : " (from the next start)", t[0] ? t : "the VM did not answer in time");
}
/* After Settings saved a running VM whose settings were `was`: what
 * differs in CPUs and limit sent to it. 1 = out says what came of it. */
static int mgd_cpu_apply(const VmItem *it, const MgrVm *was, char *out, size_t n)
{
    char cmd[40];
    const char *a = mgr_other_get(was, "cpu-limit"), *b = mgr_other_get(&it->vm, "cpu-limit");
    out[0] = 0;
    if (strcmp(a ? a : "", b ? b : "") && !mgd_cpu_engine_why(it, MUI_CPU_LIMIT)) {
        int v = b ? mgd_cpu_num(b, 100) : 0;
        if (v) snprintf(cmd, sizeof cmd, "cpu limit %d", v);
        else snprintf(cmd, sizeof cmd, "cpu limit off");
        mgd_cpu_send(it, cmd, "CPU limit", out, n);
    }
    int c0 = was->cpus ? was->cpus : 1, c1 = it->vm.cpus ? it->vm.cpus : 1;
    if (c0 != c1 && !mgd_cpu_engine_why(it, MUI_CPU_COUNT)) {
        snprintf(cmd, sizeof cmd, "cpu count %d", c1);
        mgd_cpu_send(it, cmd, "CPUs", out, n);
    }
    return out[0] != 0;
}

#endif /* VSLOP_MANAGER_CPU_WIN_H */
