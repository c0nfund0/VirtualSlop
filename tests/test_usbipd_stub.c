/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stand-in for usbipd-win's usbipd.exe in vslop-manager.exe --selftest
 * (tests/test_manager.sh; src/usbipd_win.h). USBIPD_STUB picks what
 * "usbipd state" does:
 *   normal (default)  a stick 0781:5581 on 1-4 (shared), a serial adapter
 *                     10c4:ea60 on 1-7 (not shared), a keyboard on 2-1 in
 *                     use, a shared stick that is not plugged in
 *   hang              prints nothing and waits 60 s
 *   huge              prints 300 KB
 *   garbage           prints text that is not JSON, with control characters
 *   fail              prints a usage message and exits with 1 (an old usbipd)
 *   bindfail          as normal, but "bind" exits with 1
 * "usbipd bind --busid ID" appends "bind ID" to usbipd-stub.log next to
 * this program and exits 0. Built as winget.exe it stands in for winget:
 * "winget install ARGS..." appends "winget install ARGS..." to the same
 * log and exits 0.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

/* one line into usbipd-stub.log next to the stand-in; CreateFileW, not
 * fopen: the log keeps the folder's (the user's) access list */
static void stub_log(const char *line, int n)
{
    wchar_t lp[MAX_PATH], *sl;
    GetModuleFileNameW(NULL, lp, MAX_PATH);
    if ((sl = wcsrchr(lp, L'\\'))) wcscpy(sl + 1, L"usbipd-stub.log");
    HANDLE h = CreateFileW(lp, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD put;
    if (n > 0) WriteFile(h, line, (DWORD)n, &put, NULL);
    CloseHandle(h);
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t mode[32] = L"normal";
    GetEnvironmentVariableW(L"USBIPD_STUB", mode, 32);
    if (argc >= 2 && !wcscmp(argv[1], L"install")) {   /* as winget */
        char line[400];
        int n = snprintf(line, sizeof line, "winget");
        for (int i = 1; i < argc && n > 0 && n < (int)sizeof line; i++) n += snprintf(line + n, sizeof line - (size_t)n, " %ls", argv[i]);
        if (n > 0 && n < (int)sizeof line - 2) { memcpy(line + n, "\r\n", 2); stub_log(line, n + 2); }
        return 0;
    }
    if (argc >= 4 && !wcscmp(argv[1], L"bind") && !wcscmp(argv[2], L"--busid")) {
        char line[200];
        int n = snprintf(line, sizeof line, "bind %ls\r\n", argv[3]);
        if (n > 0 && n < (int)sizeof line) stub_log(line, n);
        if (!wcscmp(mode, L"bindfail")) return 1;
        return 0;
    }
    if (argc < 2 || wcscmp(argv[1], L"state")) { printf("usbipd stand-in: unknown command\n"); return 2; }
    if (!wcscmp(mode, L"hang")) { Sleep(60000); return 0; }
    if (!wcscmp(mode, L"fail")) { printf("Required command was not provided.\n"); return 1; }
    if (!wcscmp(mode, L"garbage")) { printf("\x1b[2J\x1b]0;owned\x07 not json\n"); return 0; }
    if (!wcscmp(mode, L"huge")) {   /* one write: 4800 printf()s took over the manager's 1.5 s under a loaded Wine,
                                     * so the time limit answered before the size limit this mode is for */
        static char big[300 * 1024];
        memset(big, '0', sizeof big);
        for (size_t i = 63; i < sizeof big; i += 64) big[i] = '\n';
        fwrite(big, 1, sizeof big, stdout);
        return 0;
    }
    printf("{\r\n  \"Devices\": [\r\n"
           "    {\"BusId\": \"1-4\", \"ClientIPAddress\": null, \"Description\": \"USB Mass Storage Device\",\r\n"
           "     \"InstanceId\": \"USB\\\\VID_0781&PID_5581\\\\4C530001234\", \"IsForced\": false, \"PersistedGuid\": \"6f1c2a90-4be3-4a5e-9d0c-1b2c3d4e5f60\", \"StubInstanceId\": null},\r\n"
           "    {\"BusId\": \"1-7\", \"ClientIPAddress\": null, \"Description\": \"Silicon Labs CP210x USB to UART Bridge (COM3)\\u001b[2J\",\r\n"
           "     \"InstanceId\": \"USB\\\\VID_10C4&PID_EA60\\\\0001\", \"IsForced\": false, \"PersistedGuid\": null, \"StubInstanceId\": null},\r\n"
           "    {\"BusId\": \"2-1\", \"ClientIPAddress\": \"172.20.0.5\", \"Description\": \"USB Input Device\",\r\n"
           "     \"InstanceId\": \"USB\\\\VID_046D&PID_C52B\\\\5&2B6F1C4&0&4\", \"IsForced\": false, \"PersistedGuid\": \"x\", \"StubInstanceId\": null},\r\n"
           "    {\"BusId\": null, \"ClientIPAddress\": null, \"Description\": \"Old stick\",\r\n"
           "     \"InstanceId\": \"USB\\\\VID_090C&PID_1000\\\\AA00\", \"IsForced\": false, \"PersistedGuid\": \"y\", \"StubInstanceId\": null}\r\n"
           "  ]\r\n}\r\n");
    return 0;
}
