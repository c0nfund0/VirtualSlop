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
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "lock")) {
        int r = win_keep_resident();
        printf("locked %d\n", r);
        return r ? 0 : 1;
    }
    if (argc > 1 && !strcmp(argv[1], "crash")) {
        win_crash_note_init("test-resident");
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
        volatile int *p = (volatile int *)(uintptr_t)16;
        *p = 1;   /* an access violation */
        return 0;
    }
    return 2;
}
