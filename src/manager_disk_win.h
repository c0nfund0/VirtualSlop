/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_disk_win.h - the VM list's right-click Attach disk... and
 * Detach disk... for a running VM (0.6), included by manager_vmops_win.h.
 * Both go through the VM's control pipe (`disk attach NAME`, `disk`,
 * `disk detach N`, src/ctl/control.c); vslop itself keeps vm.cfg's disk
 * lines current, so the list is read again afterwards. A disk is attached
 * only from the VM's own folder, as vslop takes only a bare name there.
 */
#ifndef VSLOP_MANAGER_DISK_WIN_H
#define VSLOP_MANAGER_DISK_WIN_H
#include "manager_disk.h"

#define IDM_DISK_PICK0 1590   /* Detach disk's pop-up: one per disk */

/* cmd on the selected VM's control pipe; 1 = OK (reply), 0 = refused (msg) */
static int mgd_ctl(int i, const char *cmd, char *reply, size_t rn, char *msg, size_t mn)
{
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(&g_vms[i]), fname, sizeof fname);
    mgr_attach_id(g_vms[i].vm.name[0] ? g_vms[i].vm.name : fname, id, sizeof id);
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    int k = ctl_pipe_ask(id, cmd, reply, rn, msg, mn);
    SetCursor(old);
    if (k < 0) snprintf(msg, mn, "The VM has no control pipe (started by an older vslop-manager?): restart it.");
    return k > 0;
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
