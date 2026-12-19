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
 * "usbipd bind --busid ID" appends "bind ID" to usbipd-stub.log next to
 * this program and exits 0.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

int wmain(int argc, wchar_t **argv)
{
    wchar_t mode[32] = L"normal";
    GetEnvironmentVariableW(L"USBIPD_STUB", mode, 32);
    if (argc >= 4 && !wcscmp(argv[1], L"bind") && !wcscmp(argv[2], L"--busid")) {
        /* next to the stand-in; CreateFileW, not fopen: the log keeps the folder's (the user's) access list */
        wchar_t lp[MAX_PATH], *sl;
        GetModuleFileNameW(NULL, lp, MAX_PATH);
        if ((sl = wcsrchr(lp, L'\\'))) wcscpy(sl + 1, L"usbipd-stub.log");
        HANDLE h = CreateFileW(lp, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            char line[200];
            int n = snprintf(line, sizeof line, "bind %ls\r\n", argv[3]);
            DWORD put;
            if (n > 0 && n < (int)sizeof line) WriteFile(h, line, (DWORD)n, &put, NULL);
            CloseHandle(h);
        }
        return 0;
    }
    if (argc < 2 || wcscmp(argv[1], L"state")) { printf("usbipd stand-in: unknown command\n"); return 2; }
    if (!wcscmp(mode, L"hang")) { Sleep(60000); return 0; }
    if (!wcscmp(mode, L"fail")) { printf("Required command was not provided.\n"); return 1; }
    if (!wcscmp(mode, L"garbage")) { printf("\x1b[2J\x1b]0;owned\x07 not json\n"); return 0; }
    if (!wcscmp(mode, L"huge")) { for (int i = 0; i < 300 * 1024 / 64; i++) printf("%063d\n", i); return 0; }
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
