/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stand-in for vslop.exe in vslop-manager.exe --selftest (tests/test_manager.sh):
 * prints what it was started with - each argument as Windows parsed it, the
 * working directory, VSLOP_DEBUG - in UTF-8 on stdout (console.log), and acts:
 *   -create FILE MB   make FILE (a few bytes), like vslop -create; with
 *                     VSLOP_TEST_SLOW_CREATE set, then wait 30 s (Cancel)
 *   --window          open a window and wait (120 s at most) for WM_CLOSE
 *   -control pipe:ID  (with --window) answer on \\.\pipe\vslop-ID as vslop's
 *                     control port does with no token: a greeting, then
 *                     "OK ..." to reset/shutdown N/screenshot/record start|stop/
 *                     pause/resume ("DATA" to stat: its paused line)/
 *                     snapshot take|restore .../disk list|grow/cpu .../memory [set N]/quit (logged as
 *                     "control: LINE"); "poweroff" ends it (exit 0), as vslop's does
 *   --off-on-shutdown (with --window) "shutdown N" ends it too, as a guest that
 *                     shuts down when its power button is pressed (vslop stop;
 *                     tests/test_vmlib.sh)
 */
#include <windows.h>
#include <stdio.h>

static void put(const char *what, const wchar_t *w)
{
    char b[8192];
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, NULL, NULL)) b[0] = 0;
    printf("%s%s\n", what, b);
}
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_CLOSE) { printf("closed by WM_CLOSE\n"); fflush(stdout); DestroyWindow(h); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (m == WM_TIMER) { printf("no WM_CLOSE within 120 s\n"); PostQuitMessage(3); return 0; }
    return DefWindowProcW(h, m, w, l);
}
static int off_on_shutdown;
static int paused;   /* pause / resume / stat (0.5) */
static DWORD WINAPI ctl_thread(LPVOID p)
{
    HANDLE h = (HANDLE)p;
    for (;;) {
        if (!ConnectNamedPipe(h, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 0;
        DWORD k;
        const char *hi = "OK vslop control 1 (stand-in)\n";
        WriteFile(h, hi, (DWORD)strlen(hi), &k, NULL);
        char line[256];
        int n = 0, open = 1;
        while (open) {
            char c;
            if (!ReadFile(h, &c, 1, &k, NULL) || k != 1) break;
            if (c != '\n') { if (n < 255) line[n++] = c; continue; }
            line[n] = 0;
            n = 0;
            printf("control: %s\n", line);
            fflush(stdout);
            const char *r = !strcmp(line, "quit") ? "OK bye\n" : !strcmp(line, "reset") ? "OK reset\n" :
                            !strncmp(line, "shutdown ", 9) ? "OK power button pressed\n" :
                            !strcmp(line, "screenshot") ? "OK saved C:\\vm\\screenshots\\vslop-20261219-120000.png (720x400)\n" :
                            !strcmp(line, "record start") ? "OK recording to C:\\vm\\screenshots\\vslop-20261219-120001.mp4\n" :
                            !strcmp(line, "record stop") ? "OK stopped C:\\vm\\screenshots\\vslop-20261219-120001.mp4: 1.0 s\n" :
                            !strncmp(line, "snapshot take ", 14) ? "OK took snapshot (stand-in)\n" :
                            !strncmp(line, "snapshot restore ", 17) ? "OK restored snapshot (stand-in)\n" :
                            !strncmp(line, "usb attach ", 11) ? "OK attached 1-4 as USB port 5 \x1b[31m\n" :
                            !strncmp(line, "usb detach ", 11) ? "OK detached 1-4\n" :
                            !strcmp(line, "agent ip") ? "OK ip Ethernet 52:54:00:12:34:56 10.0.2.15/24 fe80::1/64\n" :
                            !strcmp(line, "disk list") ? "DATA 131 text\nhd nvme 2048 grow disk.img\nahci1 ahci 64 fixed sata.img\n"
                                                         "why ahci1 a SATA or IDE disk cannot tell the guest a new size while in use\n" :
                            !strcmp(line, "disk grow hd 4G") ? "OK disk: hd disk.img is 4096 MB (was 2048 MB); the guest is told: then extend the partition in the guest\n" :
                            !strcmp(line, "disk grow hd 5G") ? "ERR disk grow: disk.img: no room\n" :
                            !strcmp(line, "cpu") ? "DATA 104 text\ncount 2\nasked 2\nmax 4\nadding 0\nremoving 0\nrefused 0\nchange yes\nlimit off\nslows 0\nhost-cpus 8\nused-cpus 0.10\n" :
                            !strcmp(line, "cpu limit 30") ? "OK cpu: at most 30% of this computer's CPU time \x1b; kept in vm.cfg\n" :
                            !strcmp(line, "cpu limit off") ? "OK cpu: no limit; kept in vm.cfg\n" :
                            !strcmp(line, "cpu count 3") ? "OK cpu: 3 CPUs (was 2); kept in vm.cfg\n" :
                            !strcmp(line, "cpu count 9") ? "ERR cpu count: N is 1 to 4 (max-cpus)\n" :
                            !strcmp(line, "memory") ? "OK memory start=1024 now=1536 asked=2048 max=4096 step=2 driver=running\n" :
                            !strcmp(line, "memory set 3072") ? "OK memory: 3072 MB asked for (was 2048 MB), 1536 MB now; the guest changes it as it can; kept in vm.cfg\n" :
                            !strncmp(line, "memory set ", 11) ? "ERR memory set: the host has 900 MB of memory free\n" :
                            !strcmp(line, "pause") ? (paused = 1, "OK paused\n") :
                            !strcmp(line, "resume") ? (paused = 0, "OK resumed\n") :
                            !strcmp(line, "stat") ? (paused ? "DATA 23 text\npaused 1, 1 CPU, apic 1\n" : "DATA 23 text\npaused 0, 1 CPU, apic 1\n") :
                            "ERR unknown command\n";
            if (!strcmp(line, "poweroff")) r = "OK poweroff\n";
            WriteFile(h, r, (DWORD)strlen(r), &k, NULL);
            if (!strcmp(line, "poweroff") || (off_on_shutdown && !strncmp(line, "shutdown ", 9))) {
                FlushFileBuffers(h);
                printf("off (%s)\n", line);
                fflush(stdout);
                ExitProcess(0);
            }
            if (!strcmp(line, "quit")) open = 0;
        }
        FlushFileBuffers(h);
        DisconnectNamedPipe(h);
    }
}

int wmain(int argc, wchar_t **argv)
{
    put("cmdline=", GetCommandLineW());
    for (int i = 1; i < argc; i++) { char n[32]; snprintf(n, sizeof n, "arg%d=", i); put(n, argv[i]); }
    wchar_t d[4096];
    GetCurrentDirectoryW(4096, d);
    size_t l = wcslen(d);
    if (l > 3 && d[l - 1] == L'\\') d[l - 1] = 0;
    put("cwd=", d);
    DWORD n = GetEnvironmentVariableW(L"VSLOP_DEBUG", d, 4096);
    put("VSLOP_DEBUG=", n ? d : L"");
    fflush(stdout);
    if (argc >= 4 && !wcscmp(argv[1], L"-create")) {
        HANDLE f = CreateFileW(argv[2], GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) { printf("cannot create\n"); return 1; }
        DWORD w;
        WriteFile(f, "disk", 4, &w, NULL);
        CloseHandle(f);
        printf("created (%ls MB)\n", argv[3]);
        fflush(stdout);
        if (GetEnvironmentVariableW(L"VSLOP_TEST_SLOW_CREATE", NULL, 0)) Sleep(30000);   /* a slow drive: the manager's Cancel stops it */
        return 0;
    }
    for (int i = 1; i < argc; i++) if (!wcscmp(argv[i], L"--off-on-shutdown")) off_on_shutdown = 1;
    for (int i = 1; i + 1 < argc; i++) {
        if (wcscmp(argv[i], L"-control") || wcsncmp(argv[i + 1], L"pipe:", 5)) continue;
        wchar_t pn[200];
        _snwprintf(pn, 199, L"\\\\.\\pipe\\vslop-%ls", argv[i + 1] + 5);
        pn[199] = 0;
        HANDLE h = CreateNamedPipeW(pn, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) CreateThread(NULL, 0, ctl_thread, h, 0, NULL);
        else printf("cannot make the control pipe (%lu)\n", GetLastError());
    }
    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"--window")) continue;
        WNDCLASSW wc;
        memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = wp;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"vslop";
        RegisterClassW(&wc);
        /* not shown: the test must not put windows on a desktop */
        HWND h = CreateWindowW(L"vslop", L"vslop", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, NULL, NULL, wc.hInstance, NULL);
        SetTimer(h, 1, 120000, NULL);   /* left behind: ends by itself; the self-test needs it for 20 s and more on a slow PC */
        MSG m;
        int r = 0;
        while ((r = GetMessageW(&m, NULL, 0, 0)) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
        fflush(stdout);
        return (int)m.wParam;
    }
    return 0;
}
