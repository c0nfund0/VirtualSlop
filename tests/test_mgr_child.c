/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Stand-in for vslop.exe in vslop-manager.exe --selftest (tests/test_manager.sh):
 * prints what it was started with - each argument as Windows parsed it, the
 * working directory, VSLOP_DEBUG - in UTF-8 on stdout (console.log), and acts:
 *   -create FILE MB   make FILE (a few bytes), like vslop -create
 *   --window          open a window and wait (20 s at most) for WM_CLOSE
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
    if (m == WM_TIMER) { printf("no WM_CLOSE within 20 s\n"); PostQuitMessage(3); return 0; }
    return DefWindowProcW(h, m, w, l);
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
        return 0;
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
        SetTimer(h, 1, 20000, NULL);
        MSG m;
        int r = 0;
        while ((r = GetMessageW(&m, NULL, 0, 0)) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
        fflush(stdout);
        return (int)m.wParam;
    }
    return 0;
}
