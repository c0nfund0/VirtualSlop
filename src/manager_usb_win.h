/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_usb_win.h - the Settings window's "USB devices" page
 * (docs/USB_PASSTHROUGH.md "Manager"), included once by manager_win.c:
 *   - the VM's list: vm.cfg's usb-device lines (VID:PID, found at each
 *     start) and usbdev lines (a fixed bus ID), with what each is now;
 *     Remove; Attach now / Detach now while the VM runs (its control
 *     pipe: "usb attach ID [SERVER]", "usb detach ID");
 *   - this computer's USB devices from "usbipd state" (usbipd_win.h, read
 *     when the page is first shown and on Refresh): Add to this VM, and
 *     Share, which runs exactly "usbipd bind --busid ID" elevated
 *     (ShellExecuteEx "runas") after asking - the one step usbipd-win
 *     needs administrator rights for. Without usbipd-win the page says
 *     so and offers "Install usbipd-win" (winget, in a console of its own;
 *     without winget the releases page), "Manual install..." (the
 *     releases page and the steps) and "Check again" (usbipd_win.h).
 * Every string shown from usbipd's output was cleaned by its parser
 * (manager_usb.h); bus IDs, VIDs, PIDs and serials were checked there, so
 * the commands built from them hold nothing else.
 */
#ifndef MANAGER_USB_WIN_H
#define MANAGER_USB_WIN_H

static MgrUsb g_usbv[MGR_USB];            /* the page's copy of the VM's list */
static int g_nusbv;
static MgrUsbHost g_usbh[MGR_USBIPD_DEVS];  /* usbipd state, as last read */
static int g_nusbh, g_usbh_read;          /* read: 0 not yet, 1 ok, -1 failed (g_usbh_err) */
static int g_usbh_missing;
static char g_usbh_err[300];
static const VmItem *g_usb_it;            /* the VM the Settings window is for */

/* the host device an entry means now, or NULL */
static const MgrUsbHost *ui_usb_host_of(const MgrUsb *u)
{
    const MgrUsbHost *hit = NULL;
    for (int k = 0; k < g_nusbh; k++) {
        const MgrUsbHost *h = &g_usbh[k];
        if (u->vid[0] ? (strcmp(h->vid, u->vid) || strcmp(h->pid, u->pid) || (u->serial[0] && mgr_ascii_ncmp(h->serial, u->serial, (size_t)-1)))
                      : (!mgr_usb_loopback(u) || strcmp(h->busid, u->busid))) continue;
        if (!hit || (h->busid[0] && !hit->busid[0])) hit = h;   /* a plugged-in one first */
    }
    return hit;
}
static const char *ui_usb_state(const MgrUsbHost *h)
{
    if (!h->busid[0]) return "not plugged in";
    if (h->attached) return "in use by a USB/IP client";
    return h->shared ? "shared" : "not shared";
}

static void ui_usb_info(HWND d)
{
    char t[600];
    int s = ui_lv_sel(d, IDC_USBHOST);
    if (g_usbh_read < 0 && g_usbh_missing)
        snprintf(t, sizeof t, "usbipd-win is not installed: it lends this computer's USB devices to VMs (and to WSL). "
                              "\"Install usbipd-win\" runs  " MGR_USBIPD_WINGET "  in a window of its own; then press Check again.");
    else if (g_usbh_read < 0) snprintf(t, sizeof t, "Cannot list the USB devices: %s.", g_usbh_err);
    else if (s >= 0 && s < g_nusbh && g_usbh[s].busid[0] && !g_usbh[s].shared)
        snprintf(t, sizeof t, "Device %s is not shared yet. Sharing is a one-time step that needs administrator rights: "
                              "\"Share (administrator)...\" runs  usbipd bind --busid %s  for you, after Windows asks. "
                              "Windows keeps the device until a VM attaches it.", g_usbh[s].busid, g_usbh[s].busid);
    else snprintf(t, sizeof t, "A device is passed to the guest while the VM runs; Windows gets it back when the VM stops. "
                               "Isochronous devices (webcams, USB audio) do not work. Up to %d devices.", MGR_USB);
    set_text8(d, IDC_USB_INFO, t);
}
static void ui_usb_buttons(HWND d)
{
    int s = ui_lv_sel(d, IDC_USBLIST), h = ui_lv_sel(d, IDC_USBHOST);
    int running = g_usb_it && run_find(g_usb_it->dir) >= 0;
    EnableWindow(GetDlgItem(d, IDC_USB_REMOVE), s >= 0);
    EnableWindow(GetDlgItem(d, IDC_USB_ATTACH), s >= 0 && running);
    EnableWindow(GetDlgItem(d, IDC_USB_DETACH), s >= 0 && running);
    EnableWindow(GetDlgItem(d, IDC_USB_ADD), h >= 0 && g_nusbv < MGR_USB);
    EnableWindow(GetDlgItem(d, IDC_USB_BIND), h >= 0 && h < g_nusbh && g_usbh[h].busid[0] && !g_usbh[h].shared);
    EnableWindow(GetDlgItem(d, IDC_USB_INSTALL), g_usbh_read < 0 && g_usbh_missing);
    ui_usb_info(d);
}
static void ui_usb_show(HWND d)
{
    HWND lv = GetDlgItem(d, IDC_USBLIST);
    int keep = ui_lv_sel(d, IDC_USBLIST);
    ListView_DeleteAllItems(lv);
    for (int i = 0; i < g_nusbv; i++) {
        const MgrUsb *u = &g_usbv[i];
        const MgrUsbHost *h = ui_usb_host_of(u);
        char dev[128], now[96];
        if (u->vid[0]) snprintf(dev, sizeof dev, "%s:%s%s%s", u->vid, u->pid, u->serial[0] ? " serial " : "", u->serial);
        else if (mgr_usb_loopback(u)) snprintf(dev, sizeof dev, "bus ID %s", u->busid);
        else snprintf(dev, sizeof dev, "bus ID %s on %s:%d", u->busid, u->host, u->port ? u->port : 3240);
        if (!mgr_usb_loopback(u)) snprintf(now, sizeof now, "on another computer");
        else if (g_usbh_read <= 0) snprintf(now, sizeof now, "%s", g_usbh_read ? "unknown (no usbipd)" : "");
        else if (h) snprintf(now, sizeof now, "%s%s%s", h->busid[0] ? h->busid : "", h->busid[0] ? ", " : "", ui_usb_state(h));
        else snprintf(now, sizeof now, "not plugged in");
        const char *cells[3] = { dev, h ? h->desc : "", now };
        ui_lv_row(lv, i, cells, 3);
    }
    if (keep >= g_nusbv) keep = g_nusbv - 1;
    if (keep >= 0) ListView_SetItemState(lv, keep, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    lv = GetDlgItem(d, IDC_USBHOST);
    keep = ui_lv_sel(d, IDC_USBHOST);
    ListView_DeleteAllItems(lv);
    for (int i = 0; i < g_nusbh; i++) {
        char id[96];
        snprintf(id, sizeof id, "%s:%s", g_usbh[i].vid, g_usbh[i].pid);
        const char *cells[4] = { g_usbh[i].busid[0] ? g_usbh[i].busid : "-", id, g_usbh[i].desc, ui_usb_state(&g_usbh[i]) };
        ui_lv_row(lv, i, cells, 4);
    }
    if (keep >= g_nusbh) keep = g_nusbh - 1;
    if (keep >= 0) ListView_SetItemState(lv, keep, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    ui_usb_buttons(d);
}
static void ui_usb_refresh(HWND d)
{
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    g_nusbh = usbipd_state(g_usbh, MGR_USBIPD_DEVS, &g_usbh_missing, g_usbh_err, sizeof g_usbh_err);
    g_usbh_read = g_nusbh < 0 ? -1 : 1;
    if (g_nusbh < 0) g_nusbh = 0;
    SetCursor(old);
    ui_usb_show(d);
}
static void ui_usb_init(HWND d, const VmItem *it)
{
    static const wchar_t *const vn[] = { L"Device", L"Name", L"Now" };
    static const int vw[] = { 110, 120, 80 };
    static const wchar_t *const hn[] = { L"Bus ID", L"VID:PID", L"Name", L"State" };
    static const int hw[] = { 36, 44, 150, 80 };
    ui_lv_columns(d, IDC_USBLIST, vn, vw, 3);
    ui_lv_columns(d, IDC_USBHOST, hn, hw, 4);
    g_usb_it = it;
    g_nusbv = it->vm.nusb < MGR_USB ? it->vm.nusb : MGR_USB;
    memcpy(g_usbv, it->vm.usbd, sizeof g_usbv);
    g_nusbh = 0; g_usbh_read = 0; g_usbh_missing = 0;
    ui_usb_show(d);
}
static void ui_usb_store(MgrVm *v)
{
    memcpy(v->usbd, g_usbv, sizeof v->usbd);
    v->nusb = g_nusbv;
}

/* "usbipd bind --busid ID" as administrator, after asking. 1 = it ran and ended with 0. */
static int ui_usb_bind(HWND d, const char *busid)
{
    char err[300];
    if (!mgr_usb_busid_ok(busid)) return 0;
    if (ask(d, MB_YESNO | MB_ICONQUESTION, "Share the USB device %s for VMs?\n\nThis runs, as administrator:\n\n    usbipd bind --busid %s\n\n"
            "Windows asks for permission first. It is needed once per device; the device stays shared until you unshare it "
            "(usbipd unbind --busid %s).", busid, busid, busid) != IDYES) return 0;
    int r = usbipd_bind_admin(d, busid, err, sizeof err);
    if (r == 0) ask(d, MB_OK | MB_ICONWARNING, "%s.", err);
    return r == 1;
}

/* Install usbipd-win: winget in a console of its own after asking; no
 * winget: the releases page (the manual way) */
static void ui_usb_install(HWND d)
{
    char err[300];
    int no_winget;
    if (ask(d, MB_YESNO | MB_ICONQUESTION, "Install usbipd-win?\n\nThis opens a console window that runs\n\n    " MGR_USBIPD_WINGET "\n\n"
            "winget shows what it installs and Windows asks for administrator rights. When the window has closed, "
            "press Check again.") != IDYES) return;
    if (usbipd_install(&no_winget, err, sizeof err)) return;
    if (no_winget) {
        ask(d, MB_OK | MB_ICONINFORMATION, "%s: the download page opens instead.\n\n" MGR_USBIPD_STEPS, err);
        if (!usbipd_open_url(d)) ask(d, MB_OK | MB_ICONWARNING, "Cannot open the web browser. The page is " MGR_USBIPD_URL);
        return;
    }
    ask(d, MB_OK | MB_ICONWARNING, "%s.", err);
}
/* Manual install: the releases page, and the steps */
static void ui_usb_manual(HWND d)
{
    int ok = usbipd_open_url(d);
    ask(d, MB_OK | MB_ICONINFORMATION, "%s" MGR_USBIPD_STEPS, ok ? "" : "Cannot open the web browser: go to " MGR_USBIPD_URL "\n\n");
}

/* Attach now / Detach now on the running VM's control pipe */
static void ui_usb_now(HWND d, int attach)
{
    int s = ui_lv_sel(d, IDC_USBLIST);
    if (s < 0 || s >= g_nusbv || !g_usb_it) return;
    const MgrUsb *u = &g_usbv[s];
    char busid[MGR_USB_BUSID], cmd[160], msg[600];
    if (u->vid[0] && !attach) {   /* the plugged-in device it means: the VM has it, so usbipd lists it as in use */
        if (g_usbh_read <= 0) ui_usb_refresh(d);
        const MgrUsbHost *h = ui_usb_host_of(u);
        if (!h || !h->busid[0]) { ask(d, MB_OK | MB_ICONWARNING, "USB device %s:%s is not plugged in.", u->vid, u->pid); return; }
        mgr_copy(busid, sizeof busid, h->busid);
    } else if (u->vid[0]) {   /* its bus ID now, by the same rules as at a start */
        static MgrVm one;
        char notes[600] = "";
        memset(&one, 0, sizeof one);
        one.usbd[0] = *u;
        one.nusb = 1;
        if (g_usbh_read <= 0) ui_usb_refresh(d);
        if (!mgr_usb_resolve(&one, g_usbh, g_nusbh, -1, notes, sizeof notes)) {
            ask(d, MB_OK | MB_ICONWARNING, "%s", notes[0] ? notes : "usbipd-win does not list the device.");
            return;
        }
        mgr_copy(busid, sizeof busid, one.usbd[0].at);
    } else mgr_copy(busid, sizeof busid, u->busid);
    if (!attach) snprintf(cmd, sizeof cmd, "usb detach %s", busid);
    else if (u->host[0] || u->port) snprintf(cmd, sizeof cmd, "usb attach %s %s:%d", busid, u->host[0] ? u->host : "127.0.0.1", u->port ? u->port : 3240);
    else snprintf(cmd, sizeof cmd, "usb attach %s", busid);
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(g_usb_it), fname, sizeof fname);
    mgr_attach_id(g_usb_it->vm.name[0] ? g_usb_it->vm.name : fname, id, sizeof id);
    g_pipe_wait = 15000;   /* an import waits for the server */
    int r = ctl_pipe_ask(id, cmd, msg, sizeof msg, msg, sizeof msg);
    g_pipe_wait = 5000;
    mgr_usb_clean(msg);    /* the VM's answer: text from another process */
    if (r < 0) ask(d, MB_OK | MB_ICONWARNING, "The VM has no control pipe (started by an older vslop-manager?): restart it.");
    else ask(d, MB_OK | (r ? MB_ICONINFORMATION : MB_ICONWARNING), "%s", msg);
    if (g_usbh_read > 0) ui_usb_refresh(d);
}

/* a WM_COMMAND of the page: 1 = handled */
static int ui_usb_command(HWND d, int id)
{
    int h = ui_lv_sel(d, IDC_USBHOST), s = ui_lv_sel(d, IDC_USBLIST);
    switch (id) {
    case IDC_USB_REFRESH: ui_usb_refresh(d); return 1;
    case IDC_USB_REMOVE:
        if (s < 0 || s >= g_nusbv) return 1;
        memmove(&g_usbv[s], &g_usbv[s + 1], (size_t)(g_nusbv - s - 1) * sizeof g_usbv[0]);
        g_nusbv--;
        memset(&g_usbv[g_nusbv], 0, sizeof g_usbv[0]);
        ui_usb_show(d);
        return 1;
    case IDC_USB_ADD: {
        if (h < 0 || h >= g_nusbh || g_nusbv >= MGR_USB) return 1;
        const MgrUsbHost *x = &g_usbh[h];
        MgrUsb u;
        memset(&u, 0, sizeof u);
        memcpy(u.vid, x->vid, sizeof u.vid);
        memcpy(u.pid, x->pid, sizeof u.pid);
        memcpy(u.serial, x->serial, sizeof u.serial);   /* a serial tells identical devices apart */
        for (int i = 0; i < g_nusbv; i++)
            if (!strcmp(g_usbv[i].vid, u.vid) && !strcmp(g_usbv[i].pid, u.pid) && !mgr_ascii_ncmp(g_usbv[i].serial, u.serial, (size_t)-1)) {
                ask(d, MB_OK | MB_ICONINFORMATION, "This VM has the device %s:%s already.", u.vid, u.pid);
                return 1;
            }
        g_usbv[g_nusbv++] = u;
        if (x->busid[0] && !x->shared && ui_usb_bind(d, x->busid)) ui_usb_refresh(d);
        ui_usb_show(d);
        return 1;
    }
    case IDC_USB_BIND:
        if (h >= 0 && h < g_nusbh && g_usbh[h].busid[0] && !g_usbh[h].shared) {
            char b[MGR_USB_BUSID];
            mgr_copy(b, sizeof b, g_usbh[h].busid);
            if (ui_usb_bind(d, b)) ui_usb_refresh(d);
        }
        return 1;
    case IDC_USB_ATTACH: case IDC_USB_DETACH: ui_usb_now(d, id == IDC_USB_ATTACH); return 1;
    case IDC_USB_INSTALL: ui_usb_install(d); return 1;
    case IDC_USB_MANUAL: ui_usb_manual(d); return 1;
    }
    return 0;
}

#endif /* MANAGER_USB_WIN_H */
