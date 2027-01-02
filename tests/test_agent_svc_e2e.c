/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_agent_svc_e2e.c - the Windows guest agent as it runs in a guest: the
 * real service, the real agent of the user's session, and this program as
 * the host at the other end of the port (a pipe here; the agent is built
 * with -DAGENT_PORT_PATH). Run by tests/test_agent_svc.sh under Wine:
 *   host.exe AGENT.EXE WORKDIR
 * The order is the one of a real logon: the user's agent is there first and
 * talks to the host itself, then the service starts (delayed) and takes the
 * port over; clipboard and files must go on working through it.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "ctl/agent_proto.h"

static HANDLE port = INVALID_HANDLE_VALUE;
static uint8_t body[AGP_BODY_MAX], rest[65536];
static AgpDec dec;
static size_t rest_n, rest_at;
static int checks;

#define DIE(...) do { printf("FAIL: agent service end to end: " __VA_ARGS__); printf("\n"); fflush(stdout); ExitProcess(1); } while (0)
#define OK(c, ...) do { if (!(c)) DIE(__VA_ARGS__); checks++; } while (0)

static const char *volatile step = "start";
static DWORD WINAPI watchdog(void *a)
{
    (void)a;
    for (int i = 0; i < 800; i++) Sleep(100);
    printf("FAIL: agent service end to end: nothing came for too long at: %s\n", step);
    fflush(stdout);
    ExitProcess(1);
}
static void host_send(uint16_t type, const void *b, uint32_t n)
{
    uint8_t h[AGP_HDR];
    DWORD w;
    agp_put_hdr(h, type, n);
    if (!WriteFile(port, h, AGP_HDR, &w, NULL) || (n && !WriteFile(port, b, n, &w, NULL))) DIE("writing at: %s (%lu)", step, GetLastError());
}
static void host_hello(void)
{
    uint8_t b[12];
    agp_p16(b, AGP_VERSION); agp_p16(b + 2, AGP_HELLO_REQUEST); agp_p32(b + 4, AGP_CAP_ALL | AGP_CAP_V2 | AGP_CAP_DROP);
    memcpy(b + 8, "test", 4);
    host_send(AGP_HELLO, b, 12);
}
static void host_listen(void)
{
    if (port != INVALID_HANDLE_VALUE) { DisconnectNamedPipe(port); CloseHandle(port); }
    port = CreateNamedPipeW(L"\\\\.\\pipe\\vslop-test-port", PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 1 << 20, 1 << 20, 0, NULL);
    OK(port != INVALID_HANDLE_VALUE, "the port's pipe (%lu)", GetLastError());
    if (!ConnectNamedPipe(port, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) DIE("connect (%lu)", GetLastError());
    agp_dec_init(&dec, body);
    rest_n = rest_at = 0;
    host_hello();
}
/* The next message, 0: the agent closed the port */
static int host_msg(void)
{
    if (dec.ready) agp_dec_next(&dec);
    for (;;) {
        if (rest_at == rest_n) {
            DWORD got = 0;
            if (!ReadFile(port, rest, sizeof rest, &got, NULL) || !got) return 0;
            rest_n = got; rest_at = 0;
        }
        rest_at += agp_dec_feed(&dec, rest + rest_at, rest_n - rest_at);
        OK(!dec.bad, "a broken stream at: %s", step);
        if (dec.ready) return 1;
    }
}
static void host_want(uint16_t type, const char *what)
{
    step = what;
    while (host_msg()) if (dec.type == type) return;
    DIE("the port was closed while waiting for: %s", what);
}
static void run(WCHAR *cmd)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    OK(CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "starting a program (%lu)", GetLastError());
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
}
static void clip_put(const WCHAR *t)
{
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (wcslen(t) + 1) * sizeof(WCHAR));
    wcscpy((WCHAR *)GlobalLock(g), t);
    GlobalUnlock(g);
    for (int i = 0; i < 50 && !OpenClipboard(NULL); i++) Sleep(20);
    EmptyClipboard(); SetClipboardData(CF_UNICODETEXT, g); CloseClipboard();
}
static int clip_is(const WCHAR *t)
{
    int ok = 0;
    if (!OpenClipboard(NULL)) return 0;
    HANDLE d = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *w = d ? (const WCHAR *)GlobalLock(d) : NULL;
    if (w) { ok = !wcscmp(w, t); GlobalUnlock(d); }
    CloseClipboard();
    return ok;
}
static uint8_t big[300000];
/* "send" in the guest: the file must arrive whole */
static void file_out(const WCHAR *agent, const WCHAR *paths, const char *what)
{
    WCHAR cmd[2048];
    uint8_t b[8];
    uint32_t n = 0;
    _snwprintf(cmd, 2047, L"\"%ls\" send %ls", agent, paths);
    cmd[2047] = 0;
    run(cmd);
    host_want(AGP_FILE_START, what);
    OK(dec.len == 16 + 7 && !memcmp(dec.body + 16, "big.bin", 7) && agp_g32(dec.body + 8) == sizeof big, "%s: its start", what);
    uint32_t id = agp_g32(dec.body);
    for (;;) {
        OK(host_msg(), "%s: the port was closed", what);
        if (dec.type == AGP_FILE_END) break;
        if (dec.type != AGP_FILE_DATA) continue;
        OK(n + dec.len - 4 <= sizeof big && !memcmp(dec.body + 4, big + n, dec.len - 4), "%s: its data at %u", what, (unsigned)n);
        n += dec.len - 4;
    }
    OK(n == sizeof big, "%s: %u bytes", what, (unsigned)n);
    agp_p32(b, id); agp_p32(b + 4, AGP_E_OK);
    host_send(AGP_FILE_DONE, b, 8);
}
static void file_in(const WCHAR *dir, uint32_t id, const char *name, const char *saved)
{
    static uint8_t m[AGP_CHUNK + 4];
    WCHAR p[MAX_PATH];
    agp_p32(m, id); agp_p32(m + 4, 0); agp_p64(m + 8, sizeof big);
    memcpy(m + 16, name, strlen(name));
    host_send(AGP_FILE_START, m, 16 + (uint32_t)strlen(name));
    for (uint32_t n = 0, k; n < sizeof big; n += k) {
        k = sizeof big - n < AGP_CHUNK ? (uint32_t)sizeof big - n : AGP_CHUNK;
        agp_p32(m, id); memcpy(m + 4, big + n, k);
        host_send(AGP_FILE_DATA, m, 4 + k);
    }
    host_send(AGP_FILE_END, m, 4);
    host_want(AGP_FILE_DONE, "a file to the guest");
    OK(agp_g32(dec.body) == id && agp_g32(dec.body + 4) == AGP_E_OK, "a file to the guest: status %u", (unsigned)agp_g32(dec.body + 4));
    _snwprintf(p, MAX_PATH - 1, L"%ls\\in\\%hs", dir, saved);
    p[MAX_PATH - 1] = 0;
    OK(GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES, "the file is in the guest's folder as %s", saved);
}
/* more than the guest's disk holds: refused before anything is written */
static void file_in_huge(uint32_t id)
{
    uint8_t m[16 + 4];
    agp_p32(m, id); agp_p32(m + 4, 0); agp_p64(m + 8, 1ull << 60);
    memcpy(m + 16, "huge", 4);
    host_send(AGP_FILE_START, m, sizeof m);
    host_want(AGP_FILE_DONE, "a file larger than the guest's disk");
    OK(agp_g32(dec.body) == id && agp_g32(dec.body + 4) == AGP_E_NOSPACE, "no room: status %u", (unsigned)agp_g32(dec.body + 4));
}
static void clipboard_both(const WCHAR *to, const char *to8, const WCHAR *from, const char *from8)
{
    int i = 0;
    step = "the host's text on the guest's clipboard";
    host_send(AGP_CLIP_TEXT, to8, (uint32_t)strlen(to8));
    while (!clip_is(to) && i++ < 100) Sleep(50);
    OK(i < 100, "%s", step);
    clip_put(from);
    host_want(AGP_CLIP_TEXT, "the guest's text at the host");
    OK(dec.len == strlen(from8) && !memcmp(dec.body, from8, dec.len), "the guest's text: %.*s", (int)dec.len, dec.body);
}

int wmain(int argc, WCHAR **argv)
{
    WCHAR cmd[2048], p[MAX_PATH], paths[2048];
    uint8_t b[4];
    DWORD w;
    SERVICE_STATUS st;
    if (argc != 3) return 2;
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 7 + (i >> 8));
    _snwprintf(p, MAX_PATH - 1, L"%ls\\a folder", argv[2]); CreateDirectoryW(p, NULL);
    _snwprintf(p, MAX_PATH - 1, L"%ls\\big.bin", argv[2]);
    HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    OK(f != INVALID_HANDLE_VALUE && WriteFile(f, big, sizeof big, &w, NULL), "the file to send");
    CloseHandle(f);
    _snwprintf(paths, 2047, L"\"%ls\\a folder\" \"%ls\\big.bin\"", argv[2], argv[2]);

    /* 1. the user's agent alone */
    _snwprintf(cmd, 2047, L"\"%ls\" --interactive --no-open --dir \"%ls\\in\"", argv[1], argv[2]);
    run(cmd);
    step = "the user's agent";
    host_listen();
    host_want(AGP_HELLO, "the user's agent's hello");
    Sleep(300);
    file_out(argv[1], paths, "a file, without the service");

    /* 2. the service comes later and takes the port over */
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s = OpenServiceW(m, L"vslop-agent-svc", SERVICE_ALL_ACCESS);
    OK(s != NULL, "the service is installed (%lu)", GetLastError());
    /* a fresh Wine prefix is still starting its own services: locked */
    for (int i = 0; !StartServiceW(s, 0, NULL); i++) {
        DWORD e = GetLastError();
        OK(e == ERROR_SERVICE_DATABASE_LOCKED && i < 100, "starting the service (%lu)", e);
        Sleep(200);
    }
    step = "the user's agent leaves the port to the service";
    while (host_msg()) {}
    step = "the service opens the port";
    host_listen();
    host_want(AGP_HELLO, "the service's hello");
    agp_p32(b, 77);
    host_send(AGP_INFO_REQ, b, 4);
    host_want(AGP_INFO, "the service's answer to INFO");
    Sleep(3000);   /* the user's agent finds the pipe within a second or two */
    file_out(argv[1], paths, "a file, through the service, after a refused folder");
    file_out(argv[1], paths, "and again");
    file_in(argv[2], 5, "from host.bin", "from host.bin");
    file_in(argv[2], 6, "link.URL", "link.URL_");
    file_in_huge(7);
    clipboard_both(L"to the guest", "to the guest", L"from the guest", "from the guest");

    /* 3. the host goes away (vslop's restart, a snapshot) and comes back */
    step = "the host comes back";
    host_listen();
    host_want(AGP_HELLO, "the service's hello to the new host");
    Sleep(3000);
    file_out(argv[1], paths, "a file after the host came back");
    clipboard_both(L"second", "second", L"third", "third");

    OK(QueryServiceStatus(s, &st) && st.dwCurrentState == SERVICE_RUNNING, "the service still runs");
    ControlService(s, SERVICE_CONTROL_STOP, &st);

    /* 4. the service stops: the user's agent takes over again */
    step = "the service leaves the port";
    while (host_msg()) {}
    step = "the user's agent opens the port again";
    host_listen();
    host_want(AGP_HELLO, "the user's agent's hello, again");
    Sleep(300);
    file_out(argv[1], paths, "a file after the service stopped");
    printf("PASS: agent service end to end: %d checks (the user's agent alone, the service taking over, files and clipboard both ways "
           "through it, a refused folder, the host gone and back, the service stopped)\n", checks);
    return 0;
}
