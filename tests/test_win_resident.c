/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_win_resident.exe - src/host/win_resident.h under Wine
 * (tests/test_win_resident.sh):
 *   test_win_resident.exe lock    the image is locked: prints "locked N"
 *   test_win_resident.exe crash   a crash with the note set up: the
 *                                 script then reads crash.log */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "../src/host/win_resident.h"
static LONG WINAPI test_filter(EXCEPTION_POINTERS *e)
{
    win_crash_filter(e);
    ExitProcess(3);
    return EXCEPTION_EXECUTE_HANDLER;
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "lock")) {
        int r = win_keep_resident();
        printf("locked %d\n", r);
        return r ? 0 : 1;
    }
    if (argc > 1 && !strcmp(argv[1], "crash")) {
        win_crash_note_init("test-resident");
        /* the filter win_crash_note_init() put in, called from one that then
         * ends the process (no debugger: Wine would start winedbg) */
        LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(test_filter);
        if (prev != win_crash_filter) { printf("FAIL: the crash filter was not put in\n"); return 1; }
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
        volatile uintptr_t at = 16;   /* not a constant the compiler can see through */
        *(volatile int *)at = 1;      /* an access violation */
        return 0;
    }
    return 2;
}
