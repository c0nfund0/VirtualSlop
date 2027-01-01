/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_disk_win.h - the VM list's right-click Attach disk... and
 * Detach disk... for a running VM (0.6), included by manager_vmops_win.h.
 * Both go through the VM's control pipe (`disk attach NAME`, `disk`,
 * `disk detach N`, src/ctl/control.c); vslop itself keeps vm.cfg's disk
 * lines current, so the list is read again afterwards. A disk is attached
 * only from the VM's own folder, as vslop takes only a bare name there.
 * Also Settings > Storage > Size... while the VM runs (0.7): `disk list`,
 * `disk grow`.
 */
#ifndef VSLOP_MANAGER_DISK_WIN_H
#define VSLOP_MANAGER_DISK_WIN_H
#include "manager_disk.h"

#define IDM_DISK_PICK0 1590   /* Detach disk's pop-up: one per disk */

/* cmd on the selected VM's control pipe; 1 = OK (reply), 0 = refused (msg) */
static int mgd_ctl_vm(const VmItem *it, const char *cmd, char *reply, size_t rn, char *msg, size_t mn, int whole)
{
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(it), fname, sizeof fname);
    mgr_attach_id(it->vm.name[0] ? it->vm.name : fname, id, sizeof id);
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    int k = ctl_pipe_talk(id, cmd, reply, rn, msg, mn, whole);
    SetCursor(old);
    if (k < 0) snprintf(msg, mn, "The VM has no control pipe (started by an older vslop-manager?): restart it.");
    return k > 0;
}
static int mgd_ctl(int i, const char *cmd, char *reply, size_t rn, char *msg, size_t mn)
{
    return mgd_ctl_vm(&g_vms[i], cmd, reply, rn, msg, mn, 0);
}

/* FILE, a disk of the running VM, as `disk list` shows it. 1 = in *g;
 * 0 = why says what is wrong (whether it can grow is g's own). */
static int mgd_grow_ask(const VmItem *it, const char *file, MgdGrow *g, char *why, size_t n, DWORD wait)
{
    static char reply[8192];
    static MgdGrow l[MGD_GROW_MAX];
    char msg[1400] = "";
    reply[0] = 0;
    g_pipe_wait = wait;
    int ok = mgd_ctl_vm(it, "disk list", reply, sizeof reply, msg, sizeof msg, 1);
    g_pipe_wait = 5000;
    if (!ok) {   /* a vslop before 0.7 answers with disk's usage */
        snprintf(why, n, "%s", strstr(msg, "disk [attach") ? "This VM was started by an older vslop: shut it down to change a disk's size." : msg);
        return 0;
    }
    int k = mgd_grow_find(l, mgd_grow_parse(reply, l, MGD_GROW_MAX), file);
    if (k == -2) return snprintf(why, n, "The running VM has more than one disk with this file name: shut it down to change the size."), 0;
    if (k < 0) return snprintf(why, n, "The running VM does not use this file (Settings changed since it started, or it runs on a snapshot's file): "
                                       "shut it down to change the size."), 0;
    *g = l[k];
    return 1;
}
/* Why Size... is off for FILE while the VM runs, or "" (also when the VM
 * cannot be asked now: the click asks again and says so) */
static void mgd_grow_why(const VmItem *it, const char *file, char *why, size_t n)
{
    MgdGrow g;
    char msg[1400];
    MgrEngineUi u;
    EngineCfg c = { ENGINE_NATIVE, GPU_NONE, GUEST_OS_WINDOWS };
    why[0] = 0;
    if (!sn_running(it)) return;
    mgr_vm_engine_cfg(&it->vm, &c);
    mgr_engine_ui(&c, &u);
    if (!u.on[MUI_DISK_GROW]) { snprintf(why, n, "Size while the VM runs: %s.", u.why[MUI_DISK_GROW]); return; }
    if (mgd_grow_ask(it, file, &g, msg, sizeof msg, 800) && !g.grow) snprintf(why, n, "Size while the VM runs: %s.", g.why[0] ? g.why : "not for this disk");
}
/* Settings > Storage: the Size... button for drive s of the list (-1:
 * none). Off for a disk the running VM cannot make larger: the page's
 * text then says why. */
static void ui_disk_size_state(HWND d, int s)
{
    static wchar_t text[400];   /* the page's own */
    static int noted;
    char why[400] = "";
    int on = s >= 0 && s < g_ndrv && !g_drv[s].d.cdrom;
    if (on && g_set_it) mgd_grow_why(g_set_it, g_drv[s].d.file, why, sizeof why);
    EnableWindow(GetDlgItem(d, IDC_DISK_SIZE), on && !why[0]);
    if (!text[0]) GetDlgItemTextW(d, 3301, text, 400);
    if (why[0]) { mgr_usb_clean(why); set_text8(d, 3301, why); }
    else if (noted) SetDlgItemTextW(d, 3301, text);
    noted = why[0] != 0;
}
/* The running VM's disk g made gb GB, through its control pipe */
static void mgd_grow_run(HWND d, const VmItem *it, const MgdGrow *g, unsigned gb)
{
    char cmd[64], reply[1400] = "", msg[1400] = "";
    snprintf(cmd, sizeof cmd, "disk grow %s %uG", g->id, gb);
    g_pipe_wait = 60000;   /* the image is flushed first */
    int ok = mgd_ctl_vm(it, cmd, reply, sizeof reply, msg, sizeof msg, 0);
    g_pipe_wait = 5000;
    char *t = ok ? reply : msg;
    mgr_usb_clean(t);      /* the VM's answer: text from another process */
    if (g_selftest) say("disk grow: %d: %s", ok, t);
    ask(d, MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING), "%s",
        t[0] ? t : "The VM did not answer in time. It may still be making the disk larger: Size... shows its size.");
}
static void mgd_done(int i, const char *what, int ok, const char *msg)
{
    list_refresh(g_vms[i].dir);   /* vm.cfg's disk lines changed */
    update_buttons();
    if (!ok) { ask(g_main, MB_OK | MB_ICONERROR, "%s failed: %s", what, msg); return; }
    wchar_t w[1400];
    u2w(msg, w, 1400);
    SetDlgItemTextW(g_main, IDC_STATUS, w);
}
static void do_disk_attach(void)
{
    int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
    if (r < 0 || g_run[r].stopping) return;
    wchar_t file[WPATH] = L"", dir[WPATH];
    wcsncpy(dir, g_vms[i].dir, WPATH - 1);
    dir[WPATH - 1] = 0;
    OPENFILENAMEW o;
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.hwndOwner = g_main;
    o.lpstrFilter = L"Raw, VHD and VHDX disk images (*.img, *.raw, *.vhd, *.vhdx)\0*.img;*.raw;*.vhd;*.vhdx\0";
    o.lpstrFile = file;
    o.nMaxFile = WPATH;
    o.lpstrInitialDir = dir;
    o.lpstrTitle = L"Attach a disk to the running VM (a raw or VHD image in its folder)";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&o)) return;
    wchar_t *base = file + o.nFileOffset;
    size_t dl = (size_t)(base - file), sl = wcslen(dir);
    while (dl && (file[dl - 1] == L'\\' || file[dl - 1] == L'/')) dl--;
    while (sl && (dir[sl - 1] == L'\\' || dir[sl - 1] == L'/')) sl--;
    if (dl != sl || _wcsnicmp(file, dir, sl)) {
        char d8[WPATH * 3];
        w2u(dir, d8, sizeof d8);
        ask(g_main, MB_OK | MB_ICONWARNING, "Disks are attached only from the VM's folder:\n%s\n(copy or move the image there first)", d8);
        return;
    }
    char name[WPATH * 3], cmd[WPATH * 3 + 20], msg[1400] = "", reply[1400] = "";
    w2u(base, name, sizeof name);
    snprintf(cmd, sizeof cmd, "disk attach %s", name);
    if (strchr(name, ' ')) { ask(g_main, MB_OK | MB_ICONWARNING, "The image's name may not contain a space: rename it first."); return; }
    int ok = mgd_ctl(i, cmd, reply, sizeof reply, msg, sizeof msg);
    mgd_done(i, "Attach disk", ok, ok ? reply : msg);
}
static void do_disk_detach(void)
{
    int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
    if (r < 0 || g_run[r].stopping) return;
    char reply[1400] = "", msg[1400] = "";
    if (!mgd_ctl(i, "disk", reply, sizeof reply, msg, sizeof msg)) { ask(g_main, MB_OK | MB_ICONERROR, "Detach disk: %s", msg); return; }
    MgdDisk d[MGD_MAX];
    int n = mgd_parse(reply, d, MGD_MAX), pick = -1;
    if (!n) { ask(g_main, MB_OK | MB_ICONINFORMATION, "This VM has no disk that can be detached (only extra disks: not its first disk, not a CD)."); return; }
    if (n == 1) pick = 0;
    else {
        HMENU m = CreatePopupMenu();
        for (int k = 0; k < n; k++) {
            wchar_t w[MGD_NAME + 32], nm[MGD_NAME];
            u2w(d[k].name, nm, MGD_NAME);
            _snwprintf(w, MGD_NAME + 31, L"AHCI port %d: %ls", d[k].port, nm);
            w[MGD_NAME + 31] = 0;
            AppendMenuW(m, MF_STRING, (UINT_PTR)(IDM_DISK_PICK0 + k), w);
        }
        POINT pt;
        GetCursorPos(&pt);
        int c = g_selftest ? IDM_DISK_PICK0 : (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_main, NULL);
        DestroyMenu(m);
        if (c >= IDM_DISK_PICK0 && c < IDM_DISK_PICK0 + n) pick = c - IDM_DISK_PICK0;
    }
    if (pick < 0) return;
    if (ask(g_main, MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2,
            "Detach %s (AHCI port %d) from the running VM?\n\nThe guest loses the disk at once, as if it were unplugged. "
            "Stop using it in the guest first (unmount it, or Safely Remove it in Windows). vm.cfg no longer names it "
            "either; the image file stays.", d[pick].name, d[pick].port) != IDOK)
        return;
    char cmd[40];
    snprintf(cmd, sizeof cmd, "disk detach %d", d[pick].port);
    int ok = mgd_ctl(i, cmd, reply, sizeof reply, msg, sizeof msg);
    mgd_done(i, "Detach disk", ok, ok ? reply : msg);
}

#endif /* VSLOP_MANAGER_DISK_WIN_H */
