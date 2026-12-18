// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * test_pipe_client.c - a Windows client of vslop's named pipes (-control
 * pipe:NAME, -serial pipe:NAME), for tests/test_control_net.sh under Wine:
 * the Python client's Windows pipe code cannot run there.
 *
 *   test_pipe_client ctl NAME TOKEN|none COMMAND...
 *       log in (TOKEN, or "none": take vslop's greeting), send each
 *       COMMAND, print each reply's first line ("DATA n ..." replies: the
 *       line, the n bytes skipped). Exit 0 all OK/DATA, 1 an ERR, 2 no
 *       pipe or refused at login (the line printed).
 *   test_pipe_client serial NAME COUNT
 *       read COUNT bytes of test_control_net.c's pattern from COM1 (slowly,
 *       so the guest must wait), check every byte, send "bye\n". Exit 0 ok.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HANDLE open_pipe(const char *name)
{
    char path[200];
    snprintf(path, sizeof path, "\\\\.\\pipe\\vslop-%s", name);
    for (int i = 0; i < 100; i++) {
        HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
        if (GetLastError() != ERROR_PIPE_BUSY && GetLastError() != ERROR_FILE_NOT_FOUND) break;
        Sleep(100);
    }
    fprintf(stderr, "cannot open %s (%lu)\n", path, GetLastError());
    return INVALID_HANDLE_VALUE;
}
static int rd(HANDLE h, void *p, DWORD n)
{
    DWORD got;
    return ReadFile(h, p, n, &got, NULL) ? (int)got : 0;
}
static int wr(HANDLE h, const void *p, DWORD n)
{
    DWORD k;
    return WriteFile(h, p, n, &k, NULL) && k == n;
}
static int line(HANDLE h, char *b, int n)
{
    int o = 0;
    while (o + 1 < n) {
        char c;
        if (rd(h, &c, 1) != 1) { b[o] = 0; return 0; }
        if (c == '\n') break;
        if (c != '\r') b[o++] = c;
    }
    b[o] = 0;
    return 1;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "ctl")) {
        HANDLE h = open_pipe(argv[2]);
        if (h == INVALID_HANDLE_VALUE) return 2;
        char b[4200];
        if (strcmp(argv[3], "none")) {
            snprintf(b, sizeof b, "%s\n", argv[3]);
            wr(h, b, (DWORD)strlen(b));
        }
        if (!line(h, b, sizeof b) || strncmp(b, "OK", 2)) { printf("login: %s\n", b); return 2; }
        printf("%s\n", b);
        int rc = 0;
        for (int i = 4; i < argc; i++) {
            snprintf(b, sizeof b, "%s\n", argv[i]);
            if (!wr(h, b, (DWORD)strlen(b)) || !line(h, b, sizeof b)) { printf("closed\n"); return 2; }
            printf("%s\n", b);
            if (!strncmp(b, "DATA ", 5)) {
                long n = atol(b + 5);
                char skip[4096];
                while (n > 0) {
                    int k = rd(h, skip, (DWORD)(n < (long)sizeof skip ? n : (long)sizeof skip));
                    if (k <= 0) { printf("closed in DATA\n"); return 2; }
                    n -= k;
                }
            } else if (strncmp(b, "OK", 2)) rc = 1;
        }
        CloseHandle(h);
        return rc;
    }
    if (argc == 4 && !strcmp(argv[1], "serial")) {
        HANDLE h = open_pipe(argv[2]);
        if (h == INVALID_HANDLE_VALUE) return 2;
        unsigned long want = strtoul(argv[3], NULL, 10), got = 0;
        unsigned char b[4096];
        while (got < want) {
            int k = rd(h, b, sizeof b);
            if (k <= 0) { printf("closed after %lu bytes\n", got); return 1; }
            for (int i = 0; i < k && got < want; i++, got++)
                if (b[i] != (unsigned char)(((unsigned)got * 2654435761u) >> 24)) { printf("byte %lu differs\n", got); return 1; }
            Sleep(3);   /* a slow client: the guest must wait for it */
        }
        wr(h, "bye\n", 4);
        Sleep(500);
        CloseHandle(h);
        printf("serial: %lu bytes ok\n", got);
        return 0;
    }
    fprintf(stderr, "usage: test_pipe_client ctl NAME TOKEN|none COMMAND... | serial NAME COUNT\n");
    return 2;
}
