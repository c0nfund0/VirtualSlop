/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_cpu_win.h - Settings > System on a running VM (0.7): the CPU
 * limit and the CPU count applied at once through its control pipe
 * (`cpu limit`, `cpu count`), and the line that says what can change now.
 * vm.cfg is saved by the dialog first; vslop then writes the same values.
 */
#ifndef VSLOP_MANAGER_CPU_WIN_H
#define VSLOP_MANAGER_CPU_WIN_H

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
        else if (c.change) snprintf(t, sizeof t, "Running: the limit changes at once; CPUs too (1 to %d, now %d) with a Linux guest, not with Windows.", c.max, c.count);
        else snprintf(t, sizeof t, "Running: the limit changes at once. CPUs at the next start: %.90s", strstr(c.why, "is fixed")
                      ? "fixed without \"up to\"; Windows takes none while it runs." : c.why);
    }
    mgr_usb_clean(t);
    set_text8(d, 3112, t);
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
