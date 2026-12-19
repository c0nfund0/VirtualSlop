/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_update.h - vslop-manager's update check (Windows side), included
 * once by manager_win.c. The logic (JSON, versions, channels, settings
 * file) is manager_update_core.h.
 *
 * What it does: asks api.github.com over HTTPS (WinHTTP, the system's
 * certificate checks, TLS 1.2 or later) which releases exist, at most once
 * a day when the user said yes at the first start, or when they press
 * "Check now" in Preferences > Updates. The request carries the
 * User-Agent "vslop-manager/VERSION" and GitHub's Accept header, nothing
 * else: no cookies, no Windows log-on credentials, no identifiers. The
 * answer is read on a worker thread (at most UPD_MAX_REPLY bytes) and
 * posted to the main window. A newer release opens a dialog with its
 * version, date and notes and three buttons: Open release page (the
 * browser; only a link into this repository's releases), Later, Skip this
 * version. Nothing is downloaded or installed. A failed automatic check
 * only leaves a note in the status line.
 *
 * The settings are manager-update.cfg next to the manager's settings file
 * (a file of its own, so an older manager, which refuses keys it does not
 * know in manager.cfg, still reads its own).
 *
 * --selftest runs upd_selftest(): WinHTTP against a fake server on
 * 127.0.0.1 inside the manager (plain HTTP; only the self-test can point
 * the check anywhere but api.github.com), the first-start question, the
 * channel warnings, and pictures of Preferences and the update dialog.
 */
#include <winhttp.h>
#include <time.h>
#include "manager_update_core.h"
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif

#define WM_APP_UPDATE     (WM_APP + 40)   /* lParam: UpdJob *, the finished check */
#define WM_APP_UPD_ASK    (WM_APP + 41)   /* the first-start question */
#define UPD_TIMER         90              /* hourly look at whether a check is due */

#ifdef VSLOP_GIT
#define UPD_RUNNING VSLOP_GIT
#else
#define UPD_RUNNING "v" VSLOP_VERSION_NUM
#endif

typedef struct {
    int channel, manual;
    HWND owner;               /* where a manual check's dialogs go */
    char running[96], skip[96];
    const char *path;         /* the self-test's own path, else NULL */
    int ok, found;
    char err[256];
    UpdRelease rel;           /* the release offered (found) */
} UpdJob;

static UpdSettings g_upd;
static wchar_t g_upd_path[WPATH];
static volatile LONG g_upd_busy;
static HWND g_upd_prefs;               /* Preferences, while open */
static int g_upd_prefs_chan;           /* its channel before the last change */
static unsigned short g_upd_test_port; /* --selftest: the fake server, plain HTTP on 127.0.0.1 */
static const char *g_upd_running = UPD_RUNNING;
static UpdJob g_upd_st_job;            /* --selftest: the last result instead of a dialog */

static int save_bmp(HWND h, const wchar_t *path);   /* manager_win.c */
static void pump(int ms, int (*done)(void));
static INT_PTR CALLBACK prefs_proc(HWND d, UINT m, WPARAM w, LPARAM l);

static const wchar_t *const upd_chan_labels[UPD_NCHAN] = {
    L"Stable releases", L"Release candidates", L"Development builds",
};

static void upd_load(void)
{
    wcscpy(g_upd_path, g_set_path);
    wchar_t *s = wcsrchr(g_upd_path, L'\\');
    wcscpy(s ? s + 1 : g_upd_path, L"manager-update.cfg");
    memset(&g_upd, 0, sizeof g_upd);
    size_t n;
    char *b = read_file_w(g_upd_path, 4096, &n);
    if (b) { upd_settings_parse(b, n, &g_upd); free(b); }
}
static int upd_save(void)
{
    char b[512];
    if (!g_upd_path[0] || !upd_settings_write(&g_upd, b, sizeof b)) return 0;
    wchar_t dir[WPATH];
    wcscpy(dir, g_upd_path);
    wchar_t *s = wcsrchr(dir, L'\\');
    if (s) { *s = 0; mkdirs_w(dir); }
    return write_file_w(g_upd_path, b, strlen(b));
}
static long long upd_now(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)(u.QuadPart / 10000000ULL) - 11644473600LL;
}

/* ------------------------------------------------------------ HTTPS */
/* GET host:port path; the body into *out (malloc'd, NUL-terminated). */
static int upd_http_get(const wchar_t *host, INTERNET_PORT port, int secure, const wchar_t *path,
                        char **out, size_t *outn, DWORD *status, char *err, size_t errn)
{
    wchar_t ua[64];
    u2w("vslop-manager/" VSLOP_VERSION_NUM, ua, 64);
    HINTERNET s = NULL, c = NULL, r = NULL;
    char *buf = NULL;
    size_t n = 0;
    int ok = 0;
    *out = NULL;
    *status = 0;
    s = WinHttpOpen(ua, secure ? WINHTTP_ACCESS_TYPE_DEFAULT_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) { snprintf(err, errn, "WinHTTP is not available (error %lu)", GetLastError()); goto done; }
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 15000);
    DWORD prot = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &prot, sizeof prot)) {   /* before Windows 11: no TLS 1.3 flag */
        prot = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &prot, sizeof prot);
    }
    c = WinHttpConnect(s, host, port, 0);
    if (!c) { snprintf(err, errn, "cannot reach the server (error %lu)", GetLastError()); goto done; }
    r = WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
    if (!r) { snprintf(err, errn, "cannot make the request (error %lu)", GetLastError()); goto done; }
    DWORD v = WINHTTP_DISABLE_COOKIES;
    WinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &v, sizeof v);
    v = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;   /* never the user's Windows credentials */
    WinHttpSetOption(r, WINHTTP_OPTION_AUTOLOGON_POLICY, &v, sizeof v);
    /* No SECURITY_FLAG_IGNORE_*: a certificate WinHTTP does not trust fails the check. */
    static const wchar_t hdr[] = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(r, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(r, NULL)) {
        DWORD e = GetLastError();
        snprintf(err, errn, e == ERROR_WINHTTP_SECURE_FAILURE ? "the server's certificate was not accepted (error %lu)"
                            : e == ERROR_WINHTTP_TIMEOUT ? "no answer in time (error %lu)" : "no connection (error %lu)", e);
        goto done;
    }
    DWORD sz = sizeof *status;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, status, &sz, WINHTTP_NO_HEADER_INDEX);
    buf = malloc(UPD_MAX_REPLY + 1);
    if (!buf) { snprintf(err, errn, "out of memory"); goto done; }
    for (;;) {
        DWORD got = 0;
        if (n == UPD_MAX_REPLY) {   /* full: one more byte means too long */
            char x;
            if (WinHttpReadData(r, &x, 1, &got) && got) { snprintf(err, errn, "the answer is too long"); goto done; }
            break;
        }
        if (!WinHttpReadData(r, buf + n, (DWORD)(UPD_MAX_REPLY - n), &got)) { snprintf(err, errn, "the answer broke off (error %lu)", GetLastError()); goto done; }
        if (!got) break;
        n += got;
    }
    buf[n] = 0;
    *out = buf;
    *outn = n;
    buf = NULL;
    ok = 1;
done:
    free(buf);
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return ok;
}

/* ------------------------------------------------------------ the check */
static DWORD WINAPI upd_thread(LPVOID p)
{
    UpdJob *j = (UpdJob *)p;
    wchar_t path[256];
    u2w(j->path ? j->path : j->channel == UPD_STABLE ? UPD_PATH_LATEST : UPD_PATH_LIST, path, 256);
    char *body = NULL;
    size_t n = 0;
    DWORD status = 0;
    int ok = g_upd_test_port ? upd_http_get(L"127.0.0.1", g_upd_test_port, 0, path, &body, &n, &status, j->err, sizeof j->err)
                             : upd_http_get(L"" UPD_HOST, INTERNET_DEFAULT_HTTPS_PORT, 1, path, &body, &n, &status, j->err, sizeof j->err);
    if (ok && status == 404 && j->channel == UPD_STABLE && !j->path) j->ok = 1;   /* no release published yet */
    else if (ok && status != 200) snprintf(j->err, sizeof j->err, "the server answered %lu", (unsigned long)status);
    else if (ok) {
        UpdRelease *rel = malloc(sizeof *rel * UPD_MAX_REL);
        int count = 0;
        if (!rel) snprintf(j->err, sizeof j->err, "out of memory");
        else if (upd_parse_releases(body, n, rel, UPD_MAX_REL, &count, j->err, sizeof j->err)) {
            j->ok = 1;
            int i = upd_pick(rel, count, j->channel, j->running, j->skip);
            if (i >= 0) { j->found = 1; j->rel = rel[i]; }
        }
        free(rel);
    }
    free(body);
    if (!PostMessageW(g_main, WM_APP_UPDATE, 0, (LPARAM)j)) { InterlockedExchange(&g_upd_busy, 0); free(j); }
    return 0;
}
/* Starts a check on the worker thread; 0 when one is running already. */
static int upd_check(int channel, int manual, HWND owner, const char *path)
{
    if (g_selftest && !g_upd_test_port) return 0;   /* the self-test never reaches the real server */
    if (InterlockedCompareExchange(&g_upd_busy, 1, 0)) return 0;
    UpdJob *j = calloc(1, sizeof *j);
    if (!j) { InterlockedExchange(&g_upd_busy, 0); return 0; }
    j->channel = channel;
    j->manual = manual;
    j->owner = owner;
    j->path = path;
    snprintf(j->running, sizeof j->running, "%s", g_upd_running);
    snprintf(j->skip, sizeof j->skip, "%s", manual ? "" : g_upd.skip);   /* "Check now" shows a skipped version again */
    HANDLE t = CreateThread(NULL, 0, upd_thread, j, 0, NULL);
    if (!t) { free(j); InterlockedExchange(&g_upd_busy, 0); return 0; }
    CloseHandle(t);
    if (g_upd_prefs) SetDlgItemTextW(g_upd_prefs, IDC_UPD_STATUS, L"Checking...");
    return 1;
}
static void upd_maybe_auto(void)
{
    if (!g_upd.asked || !upd_due(&g_upd, upd_now()) || g_upd_busy) return;
    g_upd.last = upd_now();   /* a failed check, too, waits a day */
    upd_save();
    upd_check(g_upd.channel, 0, g_main, NULL);
}

/* ------------------------------------------------------------ the dialog */
static void upd_skip(const UpdJob *j)
{
    snprintf(g_upd.skip, sizeof g_upd.skip, "%s", upd_release_id(&j->rel));
    upd_save();
}
static void upd_dialog_fill(HWND d, const UpdJob *j)
{
    const UpdRelease *r = &j->rel;
    char head[700], when[40] = "";
    int dev = !strcmp(r->tag, "dev");
    if (strlen(r->date) >= 10) snprintf(when, sizeof when, " (%s %.10s)", dev ? "built" : "published", r->date);
    if (!dev) snprintf(head, sizeof head, "VirtualSlop %s is available%s. You have %s.\n%sNothing is downloaded or installed: the release page has the files.",
                       r->tag, when, g_upd_running,
                       r->prerelease || strstr(r->tag, "-rc") ? "This is a release candidate: a test version of the next release.\n" : "");
    else snprintf(head, sizeof head, "A new development build is available: %s%s. You have %s.\n"
                  "Development builds are untested on the Windows hypervisor; keep backups of your VMs.\n"
                  "Nothing is downloaded or installed: the release page has the files.", r->build, when, g_upd_running);
    set_text8(d, IDC_UPD_HEAD, head);
    /* the notes: LF -> CR LF for the edit control */
    static char notes[UPD_NOTES * 2];
    size_t o = 0;
    for (const char *s = r->notes; *s && o + 3 < sizeof notes; s++) {
        if (*s == '\n') notes[o++] = '\r';
        notes[o++] = *s;
    }
    notes[o] = 0;
    set_text8(d, IDC_UPD_NOTES, o ? notes : "(no release notes)");
}
static INT_PTR CALLBACK upd_dialog_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG:
        SetWindowLongPtrW(d, DWLP_USER, l);
        upd_dialog_fill(d, (const UpdJob *)l);
        SetFocus(GetDlgItem(d, IDC_UPD_OPEN));   /* not the notes: they would show all selected */
        return FALSE;
    case WM_COMMAND: {
        const UpdJob *j = (const UpdJob *)GetWindowLongPtrW(d, DWLP_USER);
        switch (LOWORD(w)) {
        case IDC_UPD_OPEN: {
            wchar_t url[300];
            u2w(j->rel.url, url, 300);   /* checked: this repository's release pages only */
            ShellExecuteW(d, L"open", url, NULL, NULL, SW_SHOWNORMAL);
            EndDialog(d, IDC_UPD_OPEN);
            return TRUE;
        }
        case IDC_UPD_SKIP: upd_skip(j); EndDialog(d, IDC_UPD_SKIP); return TRUE;
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;   /* Later */
        }
        break;
    }
    }
    return FALSE;
}
static void upd_on_result(UpdJob *j)
{
    InterlockedExchange(&g_upd_busy, 0);
    char note[400];
    if (!j->ok) snprintf(note, sizeof note, "Update check failed: %s.", j->err);
    else if (j->found) snprintf(note, sizeof note, "%s is available (Preferences > Updates).", upd_release_id(&j->rel));
    else snprintf(note, sizeof note, "No newer version on the %s channel (you have %s).", upd_chan_ids[j->channel], g_upd_running);
    if (g_upd_prefs) set_text8(g_upd_prefs, IDC_UPD_STATUS, note);
    if (!j->ok || j->found) set_text8(g_main, IDC_STATUS, note);   /* until the selection changes */
    if (g_selftest) { g_upd_st_job = *j; free(j); return; }
    HWND owner = j->owner && IsWindow(j->owner) ? j->owner : g_main;
    if (j->found) DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_UPDATE), owner, upd_dialog_proc, (LPARAM)j);
    else if (j->ok && j->manual) ask(owner, MB_OK | MB_ICONINFORMATION, "%s", note);
    free(j);
}
static void upd_first_ask(void)
{
    int r = ask(g_main, MB_YESNO | MB_ICONQUESTION,
                "Should vslop-manager check for new versions of VirtualSlop once a day?\n\n"
                "It asks api.github.com which releases exist. The request says only "
                "\"vslop-manager/%s\"; like any connection it shows your IP address to GitHub. "
                "Nothing is downloaded or installed: a new version is shown with a link to its page.\n\n"
                "You can change this, and choose release candidates or development builds, "
                "in Preferences > Updates.", VSLOP_VERSION_NUM);
    g_upd.asked = 1;
    g_upd.enabled = r == IDYES;
    upd_save();
    upd_maybe_auto();
}
/* main_proc's messages for the update check; 1 = handled */
static int upd_main_msg(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)d;
    if (m == WM_APP_UPDATE) { upd_on_result((UpdJob *)l); return 1; }
    if (m == WM_APP_UPD_ASK) { upd_first_ask(); return 1; }
    if (m == WM_TIMER && w == UPD_TIMER) { upd_maybe_auto(); return 1; }
    return 0;
}
/* After the main window is shown. */
static void upd_start(HWND mw)
{
    upd_load();
    SetTimer(mw, UPD_TIMER, 3600 * 1000, NULL);
    if (!g_upd.asked) PostMessageW(mw, WM_APP_UPD_ASK, 0, 0);
    else upd_maybe_auto();
}

/* ------------------------------------------------------------ Preferences > Updates */
static void upd_prefs_init(HWND d)
{
    g_upd_prefs = d;
    HWND cb = GetDlgItem(d, IDC_UPD_CHANNEL);
    for (int i = 0; i < UPD_NCHAN; i++) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)upd_chan_labels[i]);
    g_upd_prefs_chan = g_upd.channel;
    SendMessageW(cb, CB_SETCURSEL, (WPARAM)g_upd.channel, 0);
    CheckDlgButton(d, IDC_UPD_ON, g_upd.enabled ? BST_CHECKED : BST_UNCHECKED);
    char st[200];
    if (g_upd.last) {
        time_t t = (time_t)g_upd.last;
        struct tm *tm = localtime(&t);
        char when[40] = "?";
        if (tm) strftime(when, sizeof when, "%Y-%m-%d %H:%M", tm);
        snprintf(st, sizeof st, "Last automatic check: %s. This is %s.", when, g_upd_running);
    } else snprintf(st, sizeof st, "This is %s.", g_upd_running);
    set_text8(d, IDC_UPD_STATUS, st);
}
/* A channel chosen in the list: warn, and go back on Cancel. */
static void upd_prefs_channel(HWND d)
{
    HWND cb = GetDlgItem(d, IDC_UPD_CHANNEL);
    int c = (int)SendMessageW(cb, CB_GETCURSEL, 0, 0), r = IDOK;
    if (c == g_upd_prefs_chan || c < 0) return;
    if (c == UPD_DEV)
        r = ask(d, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2,
                "Development builds are built from every change that passes the automatic tests. "
                "They are untested on the Windows hypervisor and may break your VMs or their files "
                "(disks, snapshots, TPM and UEFI variable state).\n\n"
                "Use them only with VMs you have backups of. Choose development builds?");
    else if (c == UPD_RC)
        r = ask(d, MB_OKCANCEL | MB_ICONINFORMATION,
                "Release candidates are test versions of the next release, tested less than stable "
                "releases. You also get the stable releases. Choose release candidates?");
    if (r == IDOK) g_upd_prefs_chan = c;
    else SendMessageW(cb, CB_SETCURSEL, (WPARAM)g_upd_prefs_chan, 0);
}
/* WM_COMMAND in Preferences; 1 = handled */
static int upd_prefs_command(HWND d, WPARAM w)
{
    if (LOWORD(w) == IDC_UPD_CHANNEL && HIWORD(w) == CBN_SELCHANGE) { upd_prefs_channel(d); return 1; }
    if (LOWORD(w) == IDC_UPD_NOW) {
        if (!upd_check(g_upd_prefs_chan, 1, d, NULL)) set_text8(d, IDC_UPD_STATUS, "A check is running already.");
        return 1;
    }
    return 0;
}
/* Preferences closing: ok = OK pressed */
static void upd_prefs_done(HWND d, int ok)
{
    if (ok) {
        int was = g_upd.enabled;
        g_upd.enabled = IsDlgButtonChecked(d, IDC_UPD_ON) == BST_CHECKED;
        if (g_upd.channel != g_upd_prefs_chan) g_upd.skip[0] = 0;
        g_upd.channel = g_upd_prefs_chan;
        g_upd.asked = 1;
        upd_save();
        if (g_upd.enabled && !was) upd_maybe_auto();
    }
    g_upd_prefs = NULL;
}

/* ------------------------------------------------------------ --selftest */
#define UST(c, ...) do { g_st_checks++; if (!(c)) { g_st_fail++; printf("FAIL update line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static SOCKET g_ust_listen = INVALID_SOCKET;
static char g_ust_req[2048];   /* the last request's head */
static const char ust_latest[] =
    "{\"url\":\"x\",\"html_url\":\"https://github.com/c0nfund0/VirtualSlop/releases/tag/v9.9.9\",\"tag_name\":\"v9.9.9\","
    "\"name\":\"VirtualSlop 9.9.9\",\"draft\":false,\"prerelease\":false,\"published_at\":\"2026-12-20T10:00:00Z\","
    "\"assets\":[{\"name\":\"vslop-9.9.9-windows-x64.zip\",\"size\":123}],"
    "\"body\":\"## Added\\r\\n- A new thing \\u00e4\\u202e\\n- Another line\\n\\n## Fixed\\n- Something\"}";
static const char ust_list[] =
    "[{\"tag_name\":\"v99.0.0\",\"draft\":true,\"prerelease\":false},"
    "{\"tag_name\":\"dev\",\"name\":\"Development build\",\"draft\":false,\"prerelease\":true,\"published_at\":\"2026-12-21T08:00:00Z\","
    "\"html_url\":\"https://github.com/c0nfund0/VirtualSlop/releases/tag/dev\","
    "\"body\":\"Development build from bootstrap. Untested on WHP.\\nvslop-build: v10.0.0-rc1-3-gabcdef1234\"},"
    "{\"tag_name\":\"v10.0.0-rc1\",\"draft\":false,\"prerelease\":true,\"published_at\":\"2026-12-21T07:00:00Z\",\"body\":\"Candidate.\"},"
    "{\"tag_name\":\"v9.9.9\",\"draft\":false,\"prerelease\":false,\"body\":\"Stable.\"}]";

static DWORD WINAPI ust_server(LPVOID p)
{
    (void)p;
    for (;;) {
        SOCKET c = accept(g_ust_listen, NULL, NULL);
        if (c == INVALID_SOCKET) return 0;
        char req[2048];
        int n = 0, k;
        while (n < (int)sizeof req - 1 && (k = recv(c, req + n, (int)sizeof req - 1 - n, 0)) > 0) {
            n += k;
            req[n] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[n] = 0;
        memcpy(g_ust_req, req, sizeof g_ust_req);
        const char *body = NULL, *code = "200 OK";
        size_t blen = 0;
        static char big[UPD_MAX_REPLY + 64];
        if (!strncmp(req, "GET " UPD_PATH_LATEST " ", strlen("GET " UPD_PATH_LATEST " "))) body = ust_latest;
        else if (!strncmp(req, "GET " UPD_PATH_LIST " ", strlen("GET " UPD_PATH_LIST " "))) body = ust_list;
        else if (!strncmp(req, "GET /bad ", 9)) body = "[{\"tag_name\":\"v9.9.9\"},]";
        else if (!strncmp(req, "GET /big ", 9)) { memset(big, ' ', sizeof big); big[0] = '['; big[sizeof big - 1] = ']'; body = big; blen = sizeof big; }
        else { code = "404 Not Found"; body = "{\"message\":\"Not Found\"}"; }
        if (!blen) blen = strlen(body);
        char head[200];
        int hl = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n",
                          code, (unsigned long)blen);
        send(c, head, hl, 0);
        for (size_t o = 0; o < blen; ) {
            int s = send(c, body + o, (int)(blen - o > 65536 ? 65536 : blen - o), 0);
            if (s <= 0) break;
            o += (size_t)s;
        }
        shutdown(c, SD_SEND);
        closesocket(c);
    }
}
static int ust_idle(void) { return !g_upd_busy; }
/* one check through the worker thread and the main window's message */
static int ust_run(int channel, int manual, const char *path)
{
    memset(&g_upd_st_job, 0, sizeof g_upd_st_job);
    g_upd_st_job.channel = -1;
    if (!upd_check(channel, manual, g_main, path)) return 0;
    pump(30000, ust_idle);
    return g_upd_st_job.channel == channel;
}
static void upd_selftest(HWND mw, const wchar_t *lib)
{
    wchar_t p[WPATH];
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    upd_load();   /* manager-update.cfg in the self-test's library */
    UST(!g_upd.asked && !g_upd.enabled, "no update settings yet: not asked, off");
    /* the fake server */
    g_ust_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int al = sizeof a;
    UST(g_ust_listen != INVALID_SOCKET && !bind(g_ust_listen, (struct sockaddr *)&a, sizeof a) && !listen(g_ust_listen, 4) &&
        !getsockname(g_ust_listen, (struct sockaddr *)&a, &al), "fake server");
    g_upd_test_port = ntohs(a.sin_port);
    HANDLE th = CreateThread(NULL, 0, ust_server, NULL, 0, NULL);

    /* the first start: the question (the self-test answers its default, Yes) */
    SendMessageW(mw, WM_APP_UPD_ASK, 0, 0);
    UST(strstr(g_st_last_ask, "api.github.com") && strstr(g_st_last_ask, "once a day"), "the first-start question: %s", g_st_last_ask);
    pump(15000, ust_idle);   /* Yes starts the first check: against the fake server */
    UpdSettings keep = g_upd;
    upd_load();
    UST(g_upd.asked && g_upd.enabled && g_upd.channel == UPD_STABLE && g_upd.last == keep.last && keep.last > 0, "answer saved");
    g_upd_running = "v0.2.0";

    UST(ust_run(UPD_STABLE, 0, NULL) && g_upd_st_job.ok && g_upd_st_job.found && !strcmp(g_upd_st_job.rel.tag, "v9.9.9"),
        "stable: v9.9.9 offered (%s)", g_upd_st_job.err);
    UST(strstr(g_ust_req, "GET " UPD_PATH_LATEST " HTTP/1.1") && strstr(g_ust_req, "User-Agent: vslop-manager/" VSLOP_VERSION_NUM "\r\n") &&
        strstr(g_ust_req, "Accept: application/vnd.github+json") && !strstr(g_ust_req, "Cookie") && !strstr(g_ust_req, "Authorization"),
        "the request: %s", g_ust_req);
    UST(!strcmp(g_upd_st_job.rel.notes, "## Added\n- A new thing \xc3\xa4\n- Another line\n\n## Fixed\n- Something"), "notes: %s", g_upd_st_job.rel.notes);
    char st[400];
    GetDlgItemTextA(mw, IDC_STATUS, st, sizeof st);
    UST(strstr(st, "v9.9.9 is available"), "status line: %s", st);
    UpdJob shown = g_upd_st_job;
    UST(ust_run(UPD_RC, 0, NULL) && g_upd_st_job.found && !strcmp(g_upd_st_job.rel.tag, "v10.0.0-rc1"), "release candidates: v10.0.0-rc1");
    UST(strstr(g_ust_req, "GET " UPD_PATH_LIST " "), "the list for rc");
    UST(ust_run(UPD_DEV, 0, NULL) && g_upd_st_job.found && !strcmp(g_upd_st_job.rel.build, "v10.0.0-rc1-3-gabcdef1234"), "development: the dev build");
    UpdJob devjob = g_upd_st_job;
    upd_skip(&shown);
    UST(!strcmp(g_upd.skip, "v9.9.9"), "skip saved");
    UST(ust_run(UPD_STABLE, 0, NULL) && g_upd_st_job.ok && !g_upd_st_job.found, "a skipped version is not offered again");
    UST(ust_run(UPD_STABLE, 1, NULL) && g_upd_st_job.found, "Check now shows it anyway");
    g_upd_running = "v9.9.9";
    UST(ust_run(UPD_STABLE, 1, NULL) && g_upd_st_job.ok && !g_upd_st_job.found, "up to date");
    UST(ust_run(UPD_STABLE, 0, "/nothing") && !g_upd_st_job.ok && strstr(g_upd_st_job.err, "404"), "404 elsewhere: %s", g_upd_st_job.err);
    UST(ust_run(UPD_RC, 0, "/bad") && !g_upd_st_job.ok && strstr(g_upd_st_job.err, "not a valid answer"), "bad JSON: %s", g_upd_st_job.err);
    UST(ust_run(UPD_RC, 0, "/big") && !g_upd_st_job.ok && strstr(g_upd_st_job.err, "too long"), "size limit: %s", g_upd_st_job.err);
    GetDlgItemTextA(mw, IDC_STATUS, st, sizeof st);
    UST(strstr(st, "Update check failed: the answer is too long"), "a failure in the status line: %s", st);
    g_upd_running = "v0.2.0";

    /* once a day */
    g_upd.enabled = 1;
    g_upd.last = upd_now() - 2 * UPD_DAY;
    long long before = g_upd.last;
    SendMessageW(mw, WM_TIMER, UPD_TIMER, 0);
    UST(g_upd_busy || g_upd.last > before, "due: a check started");
    pump(30000, ust_idle);
    before = g_upd.last;
    SendMessageW(mw, WM_TIMER, UPD_TIMER, 0);
    UST(!g_upd_busy && g_upd.last == before, "not again the same day");

    /* Preferences > Updates: the channel warnings */
    g_upd.channel = UPD_STABLE;
    HWND pd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_PREFS), mw, prefs_proc, 0);
    UST(pd != NULL, "Preferences");
    if (pd) {
        HWND cb = GetDlgItem(pd, IDC_UPD_CHANNEL);
        UST(SendMessageW(cb, CB_GETCOUNT, 0, 0) == UPD_NCHAN && SendMessageW(cb, CB_GETCURSEL, 0, 0) == UPD_STABLE &&
            IsDlgButtonChecked(pd, IDC_UPD_ON) == BST_CHECKED, "channel list and checkbox");
        SendMessageW(cb, CB_SETCURSEL, UPD_DEV, 0);
        SendMessageW(pd, WM_COMMAND, MAKEWPARAM(IDC_UPD_CHANNEL, CBN_SELCHANGE), (LPARAM)cb);
        UST(strstr(g_st_last_ask, "untested") && strstr(g_st_last_ask, "backups") && SendMessageW(cb, CB_GETCURSEL, 0, 0) == UPD_STABLE,
            "development: warning, Cancel is the default and goes back");
        SendMessageW(cb, CB_SETCURSEL, UPD_RC, 0);
        SendMessageW(pd, WM_COMMAND, MAKEWPARAM(IDC_UPD_CHANNEL, CBN_SELCHANGE), (LPARAM)cb);
        UST(strstr(g_st_last_ask, "Release candidates are test versions") && SendMessageW(cb, CB_GETCURSEL, 0, 0) == UPD_RC, "rc: a lighter note, kept");
        SendMessageW(pd, WM_COMMAND, IDC_UPD_NOW, 0);
        pump(30000, ust_idle);
        char ps[300];
        GetDlgItemTextA(pd, IDC_UPD_STATUS, ps, sizeof ps);
        UST(g_upd_st_job.manual && g_upd_st_job.channel == UPD_RC && strstr(ps, "v10.0.0-rc1 is available"), "Check now with the chosen channel: %s", ps);
        join_w(p, lib, L"prefs.bmp");
        UST(save_bmp(pd, p), "Preferences picture");
        upd_prefs_done(pd, 1);
        UST(g_upd.channel == UPD_RC && !g_upd.skip[0], "the channel saved, the skipped version forgotten");
        DestroyWindow(pd);
    }

    /* the update dialog, for a stable release and for a development build */
    /* real release notes run to several thousand characters (0.2.1's: 6690);
     * the dialog must show them all, not an empty box */
    {
        size_t o = 0;
        for (int k = 0; k < 200 && o + 40 < sizeof devjob.rel.notes; k++)
            o += (size_t)snprintf(devjob.rel.notes + o, sizeof devjob.rel.notes - o, "- line %03d of a long note\n", k);
        snprintf(devjob.rel.notes + o, sizeof devjob.rel.notes - o, "THE END");
    }
    const UpdJob *jobs[2] = { &shown, &devjob };
    const wchar_t *names[2] = { L"dialog-update.bmp", L"dialog-update-dev.bmp" };
    for (int i = 0; i < 2; i++) {
        HWND ud = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_UPDATE), mw, upd_dialog_proc, (LPARAM)jobs[i]);
        UST(ud != NULL, "update dialog");
        if (!ud) continue;
        char head[700], notes[400];
        GetDlgItemTextA(ud, IDC_UPD_HEAD, head, sizeof head);
        GetDlgItemTextA(ud, IDC_UPD_NOTES, notes, sizeof notes);
        UST(i ? strstr(head, "development build") && strstr(head, "untested") : strstr(head, "VirtualSlop v9.9.9 is available (published 2026-12-20). You have v0.2.0.") != NULL,
            "update dialog head: %s", head);
        UST(i || !strncmp(notes, "## Added\r\n- A new thing", 22), "notes with CR LF: %s", notes);
        if (i) {
            int len = GetWindowTextLengthW(GetDlgItem(ud, IDC_UPD_NOTES));
            wchar_t tail[16] = L"";
            wchar_t *all = malloc(((size_t)len + 1) * sizeof *all);
            if (all && GetDlgItemTextW(ud, IDC_UPD_NOTES, all, len + 1) >= 7) wcsncpy(tail, all + len - 7, 15);
            free(all);
            UST(len > 5000 && !wcscmp(tail, L"THE END"), "long notes shown in full: %d characters, ends \"%ls\"", len, tail);
        }
        join_w(p, lib, names[i]);
        UST(save_bmp(ud, p), "update dialog picture");
        DestroyWindow(ud);
    }
    closesocket(g_ust_listen);
    g_ust_listen = INVALID_SOCKET;
    if (th) { WaitForSingleObject(th, 5000); CloseHandle(th); }
    g_upd_test_port = 0;
    g_upd_running = UPD_RUNNING;
}
