/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_service_win.h - vslop-manager.exe's background VMs: a VM as a
 * Windows service (install, remove, start, stop), its screen in a viewer
 * window ("Open screen", src/attach_view_win.h), and a clean shutdown
 * (the guest's ACPI power button). Included by manager_win.c.
 *
 * Installing and removing a service needs an administrator: the manager
 * starts a second copy of itself elevated ("runas": the UAC prompt) for just
 * that, "--service-install DIR SID" or "--service-remove DIR", and waits for
 * it. That copy:
 *   - reads the VM's vm.cfg itself (it trusts nothing from the unelevated
 *     side but the folder and the user's SID, which it checks),
 *   - shows what it is about to do (the command line, every path the
 *     service's account gets) and asks before doing it,
 *   - creates "vslop-ID" (delayed automatic start; preshutdown time 180 s)
 *     running as its own virtual account, NT SERVICE\vslop-ID, with only
 *     the privileges vslop needs (SeChangeNotify, SeCreateGlobal - not
 *     SeImpersonate, which every service otherwise gets),
 *   - lets the VM's owner start, stop and query it (the service's own
 *     access list), and
 *   - grants that account the VM's folder (modify) and each file or folder
 *     vm.cfg names elsewhere (read, or modify for disks, TPM state and
 *     writable shares), refusing write access to Windows' own folders and
 *     whole drives; the list is kept in the VM's folder (service.grants),
 *     so that removing the service takes exactly those back.
 * "--dry-run FILE" writes the plan to FILE and changes nothing (the
 * self-test under Wine).
 */
#include "attach_view_win.h"
#include <sddl.h>
#include <aclapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#endif
#ifndef SERVICE_CONFIG_DELAYED_AUTO_START_INFO
#define SERVICE_CONFIG_DELAYED_AUTO_START_INFO 3
typedef struct { BOOL fDelayedAutostart; } SERVICE_DELAYED_AUTO_START_INFO;
#endif
#ifndef SERVICE_CONFIG_PRESHUTDOWN_INFO
#define SERVICE_CONFIG_PRESHUTDOWN_INFO 7
typedef struct { DWORD dwPreshutdownTimeout; } SERVICE_PRESHUTDOWN_INFO;
#endif
#ifndef SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO
#define SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO 6
typedef struct { LPWSTR pmszRequiredPrivileges; } SERVICE_REQUIRED_PRIVILEGES_INFOW;
#endif

#define SVC_TIMEOUT 120          /* seconds the guest gets to shut down, before vslop switches it off */
#define SHUTDOWN_WAIT_MS ((SVC_TIMEOUT + 15) * 1000)

static void vm_ids(const VmItem *it, char *id, size_t idn, wchar_t *svc, size_t svcn)
{
    char n8[MGR_NAME * 3], s8[64];
    if (it->vm.name[0]) snprintf(n8, sizeof n8, "%s", it->vm.name);
    else w2u(vm_folder_name(it), n8, sizeof n8);
    if (id) mgr_attach_id(n8, id, idn);
    mgr_service_name(n8, s8, sizeof s8);
    if (svc) u2w(s8, svc, (int)svcn);
}

/* this process's user, as a SID string */
static int user_sid(char *out, size_t n)
{
    HANDLE tok;
    union { TOKEN_USER tu; BYTE b[256]; } u;
    DWORD got = 0;
    wchar_t *s = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return 0;
    int ok = GetTokenInformation(tok, TokenUser, &u, sizeof u, &got) && ConvertSidToStringSidW(u.tu.User.Sid, &s);
    CloseHandle(tok);
    if (!ok) return 0;
    ok = w2u(s, out, (int)n) && mgr_sid_ok(out);
    LocalFree(s);
    return ok;
}

/* The VM's service: -1 none (or the SCM cannot be asked), else its state */
static int svc_query(const VmItem *it)
{
    wchar_t sn[64];
    vm_ids(it, NULL, 0, sn, 64);
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!m) return -1;
    SC_HANDLE s = OpenServiceW(m, sn, SERVICE_QUERY_STATUS);
    int r = -1;
    SERVICE_STATUS st;
    if (s && QueryServiceStatus(s, &st)) r = (int)st.dwCurrentState;
    else if (!s && GetLastError() == ERROR_ACCESS_DENIED) r = SERVICE_STOPPED;   /* there, but not ours to ask */
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(m);
    return r;
}
static const wchar_t *svc_state_text(int st)
{
    switch (st) {
    case SERVICE_RUNNING: return L"running (service)";
    case SERVICE_START_PENDING: return L"starting (service)";
    case SERVICE_STOP_PENDING: return L"shutting down (service)";
    case SERVICE_STOPPED: return L"stopped (service)";
    default: return L"service";
    }
}
/* start (1) or stop (0) the VM's service */
static int svc_control(const VmItem *it, int start, char *err, size_t errn)
{
    wchar_t sn[64];
    vm_ids(it, NULL, 0, sn, 64);
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!m) { snprintf(err, errn, "Cannot reach the Service Control Manager (error %lu).", GetLastError()); return 0; }
    SC_HANDLE s = OpenServiceW(m, sn, start ? SERVICE_START : SERVICE_STOP);
    int ok = 0;
    SERVICE_STATUS st;
    if (!s) snprintf(err, errn, "Cannot open the service (error %lu).", GetLastError());
    else if (start) { ok = StartServiceW(s, 0, NULL) != 0; if (!ok) snprintf(err, errn, "The service did not start (error %lu). See service.log in the VM's folder.", GetLastError()); }
    else { ok = ControlService(s, SERVICE_CONTROL_STOP, &st) != 0; if (!ok) snprintf(err, errn, "The service did not take the stop request (error %lu).", GetLastError()); }
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(m);
    return ok;
}

/* ---- the elevated helper */
static int grant_write_refused(const char *path, char *why, size_t whyn)
{
    wchar_t w[WPATH], f[WPATH], sysd[MAX_PATH], pf[MAX_PATH], pf86[MAX_PATH];
    if (!u2w(path, w, WPATH) || !GetFullPathNameW(w, WPATH, f, NULL)) { snprintf(why, whyn, "%s: not a usable path", path); return 1; }
    size_t l = wcslen(f);
    if (l <= 3) { snprintf(why, whyn, "%s: write access to a whole drive", path); return 1; }
    const wchar_t *bad[3] = { sysd, pf, pf86 };
    GetWindowsDirectoryW(sysd, MAX_PATH);
    if (!GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) pf[0] = 0;
    if (!GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH)) pf86[0] = 0;
    for (int i = 0; i < 3; i++) {
        size_t bl = wcslen(bad[i]);
        if (bl && !_wcsnicmp(f, bad[i], bl) && (f[bl] == 0 || f[bl] == L'\\')) { snprintf(why, whyn, "%s: write access inside a Windows system folder", path); return 1; }
    }
    return 0;
}
static DWORD acl_change(const char *path8, const wchar_t *account, int write, int dir, int revoke)
{
    wchar_t path[WPATH];
    if (!u2w(path8, path, WPATH)) return ERROR_INVALID_NAME;
    PACL old = NULL, nw = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD e = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL, &sd);
    if (e) return e;
    EXPLICIT_ACCESSW ea;
    memset(&ea, 0, sizeof ea);
    ea.grfAccessPermissions = write ? (FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE) : (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE);
    ea.grfAccessMode = revoke ? REVOKE_ACCESS : GRANT_ACCESS;
    ea.grfInheritance = dir ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_NAME;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = (LPWSTR)account;
    e = SetEntriesInAclW(1, &ea, old, &nw);
    if (!e) e = SetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, nw, NULL);
    if (nw) LocalFree(nw);
    LocalFree(sd);
    return e;
}

/* The plan, as text (shown before, and written by --dry-run) */
static int svc_plan(const VmItem *it, const char *sid, wchar_t *cmd, int cmdn, MgrGrant *g, int *ng, char *text, size_t textn,
                    char *err, size_t errn)
{
    char exe8[WPATH], cfg8[WPATH], tools8[WPATH], id[64], sn8[64];
    wchar_t cfg[WPATH], tools[WPATH];
    join_w(cfg, it->dir, L"vm.cfg");
    join_w(tools, g_exe_dir, L"vslop-tools.iso");
    w2u(g_vslop, exe8, sizeof exe8);
    w2u(cfg, cfg8, sizeof cfg8);
    w2u(tools, tools8, sizeof tools8);
    vm_ids(it, id, sizeof id, NULL, 0);
    snprintf(sn8, sizeof sn8, "vslop-%s", id);
    static char store[MGR_SVC_ARGS][MGR_PATH];
    const char *args[MGR_SVC_ARGS + 1];
    args[0] = exe8;
    int na = mgr_service_args(&it->vm, cfg8, sid, SVC_TIMEOUT, args + 1, store, MGR_SVC_ARGS);
    if (na < 0) { snprintf(err, errn, "The extra options do not split into arguments."); return 0; }
    if (!build_cmdline(args, na + 1, cmd, cmdn)) { snprintf(err, errn, "The command line is too long."); return 0; }
    *ng = mgr_service_grants(&it->vm, it->dir8, exe8, tools8, g, 32);
    size_t o = 0;
    char line[WPATH * 3];
    w2u(cmd, line, sizeof line);
    o += (size_t)snprintf(text + o, textn - o, "service: %s\naccount: NT SERVICE\\%s\nstart: automatic (delayed)\ncommand: %s\n", sn8, sn8, line);
    for (int i = 0; i < *ng && o < textn; i++) {
        char why[600];
        if (g[i].write && grant_write_refused(g[i].path, why, sizeof why)) { snprintf(err, errn, "Refused: %s.", why); return 0; }
        o += (size_t)snprintf(text + o, textn - o, "grant: %s %s %s\n", g[i].write ? "modify" : "read", g[i].dir ? "folder" : "file", g[i].path);
    }
    return o < textn;
}

static int write_grants_file(const VmItem *it, const MgrGrant *g, int n)
{
    static char b[32 * (MGR_PATH + 8)];
    size_t o = 0;
    for (int i = 0; i < n && o < sizeof b; i++) o += (size_t)snprintf(b + o, sizeof b - o, "%c%c %s\n", g[i].write ? 'W' : 'R', g[i].dir ? 'D' : 'F', g[i].path);
    wchar_t p[WPATH];
    join_w(p, it->dir, L"service.grants");
    return o < sizeof b && write_file_w(p, b, o);
}

static int svc_helper_install(const wchar_t *dir, const char *sid, const wchar_t *dry)
{
    VmItem it;
    memset(&it, 0, sizeof it);
    char err[1200];
    if (!GetFullPathNameW(dir, WPATH, it.dir, NULL)) return 2;
    w2u(it.dir, it.dir8, sizeof it.dir8);
    if (!mgr_sid_ok(sid)) { ask(NULL, MB_OK | MB_ICONERROR, "Not a user SID: %s", sid); return 2; }
    if (!vm_load(&it)) { ask(NULL, MB_OK | MB_ICONERROR, "%s", it.err); return 2; }
    static wchar_t cmd[32768];
    static char text[32 * (MGR_PATH + 32) + 40000];
    MgrGrant g[32];
    int ng = 0;
    if (!svc_plan(&it, sid, cmd, 32768, g, &ng, text, sizeof text, err, sizeof err)) { ask(NULL, MB_OK | MB_ICONERROR, "%s", err); return 3; }
    if (dry) return write_file_w(dry, text, strlen(text)) ? 0 : 4;
    if (ask(NULL, MB_OKCANCEL | MB_ICONQUESTION, "Install this VM as a Windows service?\n\n%s\nIt starts with Windows, without a window; "
            "vslop-manager's Open screen shows it.", text) != IDOK) return 1;
    wchar_t sn[64], acct[96], disp[MGR_NAME + 32], name[MGR_NAME];
    vm_ids(&it, NULL, 0, sn, 64);
    _snwprintf(acct, 96, L"NT SERVICE\\%ls", sn); acct[95] = 0;
    u2w(it.vm.name[0] ? it.vm.name : it.dir8, name, MGR_NAME);
    _snwprintf(disp, MGR_NAME + 32, L"vslop VM: %ls", name); disp[MGR_NAME + 31] = 0;
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!m) { ask(NULL, MB_OK | MB_ICONERROR, "Cannot open the Service Control Manager (error %lu).", GetLastError()); return 5; }
    SC_HANDLE s = CreateServiceW(m, sn, disp, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                                 SERVICE_ERROR_NORMAL, cmd, NULL, NULL, NULL, acct, NULL);
    if (!s) {
        DWORD e = GetLastError();
        CloseServiceHandle(m);
        ask(NULL, MB_OK | MB_ICONERROR, e == ERROR_SERVICE_EXISTS ? "The service exists already." : "Cannot create the service (error %lu).", e);
        return 6;
    }
    SERVICE_DESCRIPTIONW de = { (LPWSTR)L"A vslop virtual machine, started by vslop-manager. Stopping it shuts the guest down." };
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &de);
    SERVICE_DELAYED_AUTO_START_INFO da = { TRUE };
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &da);
    SERVICE_PRESHUTDOWN_INFO pi = { 180000 };
    ChangeServiceConfig2W(s, SERVICE_CONFIG_PRESHUTDOWN_INFO, &pi);
    static wchar_t privs[] = L"SeChangeNotifyPrivilege\0SeCreateGlobalPrivilege\0";
    SERVICE_REQUIRED_PRIVILEGES_INFOW rp = { privs };
    int fail = !ChangeServiceConfig2W(s, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &rp);
    /* the owner may start, stop and query it */
    wchar_t sddl[400], wsid[200];
    u2w(sid, wsid, 200);
    _snwprintf(sddl, 399, L"D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWLOCRRC;;;IU)(A;;CCLCSWRPWPDTLOCRRC;;;%ls)", wsid);
    sddl[399] = 0;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL) ||
        !SetServiceObjectSecurity(s, DACL_SECURITY_INFORMATION, sd)) fail = 1;
    if (sd) LocalFree(sd);
    char bad[2000] = "";
    size_t bo = 0;
    /* the record first: what is granted can always be taken back */
    if (!write_grants_file(&it, g, ng)) { fail = 1; bo += (size_t)snprintf(bad, sizeof bad, "service.grants cannot be written in the VM's folder\n"); }
    for (int i = 0; i < ng && !fail; i++) {
        DWORD e = acl_change(g[i].path, acct, g[i].write, g[i].dir, 0);
        if (e && bo < sizeof bad) bo += (size_t)snprintf(bad + bo, sizeof bad - bo, "%s (error %lu)\n", g[i].path, (unsigned long)e);
    }
    if (fail || bad[0]) {
        /* half a service is worse than none; nothing left behind (AUD-20) */
        for (int i = 0; i < ng; i++) acl_change(g[i].path, acct, g[i].write, g[i].dir, 1);
        wchar_t gp[WPATH];
        join_w(gp, it.dir, L"service.grants");
        DeleteFileW(gp);
        DeleteService(s);
        CloseServiceHandle(s);
        CloseServiceHandle(m);
        ask(NULL, MB_OK | MB_ICONERROR, "The service could not be set up, and was removed again.\n%s%s", fail ? "Its settings were refused.\n" : "", bad);
        return 7;
    }
    CloseServiceHandle(s);
    CloseServiceHandle(m);
    return 0;
}

/* What removing the service takes back: service.grants, read strictly
 * (mgr_grants_parse()); a file that is not what installing wrote (changed
 * by hand, cut short) is not trusted line by line: what the VM's settings
 * grant now is taken back instead, and the plan says so. No file: nothing
 * (a service from before service.grants). The count; *note why not the file. */
static int svc_remove_grants(const VmItem *it, MgrGrant *g, int max, char *note, size_t noten)
{
    wchar_t p[WPATH];
    size_t n = 0;
    char why[200];
    note[0] = 0;
    join_w(p, it->dir, L"service.grants");
    char *b = read_file_w(p, 64 * 1024, &n);
    if (!b) return 0;
    int k = mgr_grants_parse(b, n, g, max, why, sizeof why);
    free(b);
    if (k >= 0) return k;
    char exe8[WPATH], tools8[WPATH];
    wchar_t tools[WPATH];
    join_w(tools, g_exe_dir, L"vslop-tools.iso");
    w2u(g_vslop, exe8, sizeof exe8);
    w2u(tools, tools8, sizeof tools8);
    snprintf(note, noten, "service.grants is damaged (%s): taking back what the VM's settings grant instead", why);
    return mgr_service_grants(&it->vm, it->dir8, exe8, tools8, g, max);
}

static int svc_helper_remove(const wchar_t *dir, const wchar_t *dry)
{
    VmItem it;
    memset(&it, 0, sizeof it);
    if (!GetFullPathNameW(dir, WPATH, it.dir, NULL)) return 2;
    w2u(it.dir, it.dir8, sizeof it.dir8);
    vm_load(&it);   /* the name, for the service's; a broken vm.cfg still leaves the folder's */
    wchar_t sn[64], acct[96], p[WPATH];
    vm_ids(&it, NULL, 0, sn, 64);
    _snwprintf(acct, 96, L"NT SERVICE\\%ls", sn); acct[95] = 0;
    join_w(p, it.dir, L"service.grants");
    MgrGrant g[32];
    char note[300];
    int ng = svc_remove_grants(&it, g, 32, note, sizeof note);
    if (!dry) {
        SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
        SC_HANDLE s = m ? OpenServiceW(m, sn, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE) : NULL;
        if (!s) {
            DWORD e = GetLastError();
            if (m) CloseServiceHandle(m);
            ask(NULL, MB_OK | MB_ICONERROR, "Cannot open the service (error %lu).", e);
            return 5;
        }
        SERVICE_STATUS st;
        if (QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED) {
            CloseServiceHandle(s);
            CloseServiceHandle(m);
            ask(NULL, MB_OK | MB_ICONWARNING, "The VM is running: shut it down first.");
            return 8;
        }
        /* the account must still exist for its entries to be found: before DeleteService */
        for (int i = 0; i < ng; i++) acl_change(g[i].path, acct, g[i].write, g[i].dir, 1);
        int ok = DeleteService(s) != 0;
        DWORD e = GetLastError();
        CloseServiceHandle(s);
        CloseServiceHandle(m);
        if (!ok) { ask(NULL, MB_OK | MB_ICONERROR, "Cannot remove the service (error %lu).", e); return 6; }
        DeleteFileW(p);
        if (note[0]) ask(NULL, MB_OK | MB_ICONWARNING, "The service was removed; %s.", note);
        return 0;
    }
    static char text[70000];
    size_t o = (size_t)snprintf(text, sizeof text, "remove service: %ls\n", sn);
    if (note[0]) o += (size_t)snprintf(text + o, sizeof text - o, "note: %s\n", note);
    for (int i = 0; i < ng && o < sizeof text; i++)
        o += (size_t)snprintf(text + o, sizeof text - o, "revoke: %c%c %s\n", g[i].write ? 'W' : 'R', g[i].dir ? 'D' : 'F', g[i].path);
    return write_file_w(dry, text, strlen(text)) ? 0 : 4;
}

/* run this program elevated with args; its exit code, or -1 (and err) */
static int run_elevated(const wchar_t *args, char *err, size_t errn)
{
    wchar_t me[WPATH];
    GetModuleFileNameW(NULL, me, WPATH);
    SHELLEXECUTEINFOW se;
    memset(&se, 0, sizeof se);
    se.cbSize = sizeof se;
    se.fMask = SEE_MASK_NOCLOSEPROCESS;
    se.hwnd = g_main;
    se.lpVerb = L"runas";
    se.lpFile = me;
    se.lpParameters = args;
    se.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&se) || !se.hProcess) {
        DWORD e = GetLastError();
        snprintf(err, errn, e == ERROR_CANCELLED ? "Cancelled." : "Cannot start the administrator step (error %lu).", e);
        return -1;
    }
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    while (MsgWaitForMultipleObjects(1, &se.hProcess, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    SetCursor(old);
    DWORD code = 1;
    GetExitCodeProcess(se.hProcess, &code);
    CloseHandle(se.hProcess);
    return (int)code;
}

static void do_service(void)
{
    int i = selected();
    if (i < 0 || !g_vms[i].ok) return;
    VmItem *it = &g_vms[i];
    char err[300];
    wchar_t args[WPATH + 300];
    int st = svc_query(it);
    if (st < 0) {
        if (run_find(it->dir) >= 0) { ask(g_main, MB_OK | MB_ICONWARNING, "Stop the VM first: the service starts it itself."); return; }
        char sid[200];
        if (!user_sid(sid, sizeof sid)) { ask(g_main, MB_OK | MB_ICONERROR, "Cannot tell who you are (your SID)."); return; }
        _snwprintf(args, WPATH + 300, L"--service-install \"%ls\" %hs", it->dir, sid);
    } else {
        if (st != SERVICE_STOPPED) { ask(g_main, MB_OK | MB_ICONWARNING, "The VM is running as a service: shut it down first."); return; }
        if (ask(g_main, MB_YESNO | MB_ICONQUESTION, "Remove the VM's service? The VM itself (its folder, disk) stays.") != IDYES) return;
        _snwprintf(args, WPATH + 300, L"--service-remove \"%ls\"", it->dir);
    }
    args[WPATH + 299] = 0;
    int r = run_elevated(args, err, sizeof err);
    if (r < 0) ask(g_main, MB_OK | MB_ICONERROR, "%s", err);
    else if (!r) ask(g_main, MB_OK | MB_ICONINFORMATION, st < 0 ? "Installed. It starts with Windows; Start starts it now." : "The service is removed.");
    list_refresh(NULL);
}

/* View of an HCS VM: its own window to the front through the control
 * pipe's "window" (the manager is in front, so it may hand that on to the
 * VM's vslop: AllowSetForegroundWindow); without a window, vslop says why */
static void hcs_view(const VmItem *it, const char *id)
{
    char err[300] = "";
    DWORD pid = vm_run_pid(it);
    if (pid) AllowSetForegroundWindow(pid);
    int r = ctl_pipe_cmd(id, "window", err, sizeof err);
    if (r > 0) return;
    if (r < 0) snprintf(err, sizeof err, "the VM has no control pipe (a vslop older than this manager, or it is ending)");
    else if (strstr(err, "unknown command")) snprintf(err, sizeof err, "this VM's vslop is older than this manager: use its own window");
    else if (!strncmp(err, "window: ", 8)) memmove(err, err + 8, strlen(err + 8) + 1);
    ask(g_main, MB_OK | MB_ICONINFORMATION, "The VM's window: %s.", err);
}

static void do_view(void)
{
    int i = selected();
    if (i < 0) return;
    char id[64], err[300];
    vm_ids(&g_vms[i], id, sizeof id, NULL, 0);
    if (mgr_vm_engine(&g_vms[i].vm) == ENGINE_HCS) { hcs_view(&g_vms[i], id); return; }
    wchar_t title[MGR_NAME + 40], name[MGR_NAME];
    u2w(g_vms[i].vm.name[0] ? g_vms[i].vm.name : g_vms[i].dir8, name, MGR_NAME);
    _snwprintf(title, MGR_NAME + 40, L"%ls - vslop %hs", name, VSLOP_VERSION); title[MGR_NAME + 39] = 0;
    if (!attv_open(g_inst, id, title, err, sizeof err)) ask(g_main, MB_OK | MB_ICONWARNING, "Cannot show the screen: %s.", err);
}

/* the ACPI power button through the VM's attach pipe (when no viewer holds it) */
static int press_power(const VmItem *it, char *err, size_t errn)
{
    char id[64];
    vm_ids(it, id, sizeof id, NULL, 0);
    AttClient c;
    if (!attc_open(&c, id, err, errn)) return 0;
    AttMsg p = { ATT_POWER, 0, 0, 0, 0, 0 };
    int ok = attc_send(&c, &p);
    attc_close(&c);
    if (!ok) snprintf(err, errn, "the VM did not take the message");
    return ok;
}
/* the control port's "shutdown SECONDS": through the VM's control pipe,
 * else (a VM an older manager started) its TCP control port, if any */
static int ctl_shutdown(const VmItem *it, char *err, size_t errn)
{
    const MgrVm *vm = &it->vm;
    char id[64], c[40];
    vm_ids(it, id, sizeof id, NULL, 0);
    snprintf(c, sizeof c, "shutdown %d", SVC_TIMEOUT);
    int r = ctl_pipe_cmd(id, c, err, errn);
    if (r >= 0) return r;
    if (!vm->control_port) { snprintf(err, errn, "no control pipe or port"); return 0; }
    return ctl_tcp_cmd(vm->control_port, vm->control_token, vm_run_pid(it), c, err, errn);
}

/* Shut down: as a service, stop the service (vslop presses the power
 * button and waits); else the power button through the control pipe (vslop
 * switches off after SVC_TIMEOUT) or the attach pipe (the manager offers to
 * terminate after SHUTDOWN_WAIT_MS). */
static void do_shutdown(void)
{
    int i = selected();
    if (i < 0) return;
    VmItem *it = &g_vms[i];
    char err[300] = "", err2[300] = "";
    int st = svc_query(it);
    if (st == SERVICE_RUNNING) {
        if (!svc_control(it, 0, err, sizeof err)) ask(g_main, MB_OK | MB_ICONERROR, "%s", err);
        list_refresh(NULL);
        return;
    }
    int r = run_find(it->dir);
    if (r < 0) return;
    if (ctl_shutdown(it, err, sizeof err) || press_power(it, err2, sizeof err2)) {
        g_run[r].stopping = 1;
        g_run[r].wait_s = SHUTDOWN_WAIT_MS / 1000;
        set_state_text(it->dir, L"shutting down");
        SetTimer(g_main, 100 + r, SHUTDOWN_WAIT_MS, NULL);
        return;
    }
    ask(g_main, MB_OK | MB_ICONWARNING, "Cannot press the VM's power button: %s%s%s.\n\nWith its screen open, use the screen window's menu "
        "(\"Press the power button\"), or Stop.", err, err[0] && err2[0] ? "; " : "", err2);
}
