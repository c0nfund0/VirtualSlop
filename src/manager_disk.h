/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_disk.h - the manager's side of disk hot-plug (0.6), the part
 * with no Windows calls (tests/test_manager.c tests it): the control
 * port's `disk` answer, "ahci N NAME[ (hd)| (CD)]; N NAME; ...", as the
 * disks that can be detached. The answer is the VM's (a sandboxed
 * process): every field is checked, names are cut to MGD_NAME bytes and
 * shown only, never used as paths.
 */
#ifndef VSLOP_MANAGER_DISK_H
#define VSLOP_MANAGER_DISK_H
#include <stddef.h>
#include <string.h>

#define MGD_MAX  6
#define MGD_NAME 80
typedef struct { int port; char name[MGD_NAME]; } MgdDisk;

/* The extra disks in s (the answer after "OK "): count (0..max). */
static inline int mgd_parse(const char *s, MgdDisk *out, int max)
{
    int n = 0;
    if (strncmp(s, "ahci ", 5)) return 0;
    s += 5;
    while (*s && n < max) {
        const char *e = strstr(s, "; ");
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l >= 3 && s[0] >= '0' && s[0] <= '5' && s[1] == ' ') {
            size_t nl = l - 2;
            int fixed = (nl >= 5 && !strncmp(s + 2 + nl - 5, " (hd)", 5)) || (nl >= 5 && !strncmp(s + 2 + nl - 5, " (CD)", 5));
            if (!fixed) {
                if (nl >= MGD_NAME) nl = MGD_NAME - 1;
                out[n].port = s[0] - '0';
                memcpy(out[n].name, s + 2, nl);
                out[n].name[nl] = 0;
                for (size_t i = 0; i < nl; i++)
                    if ((unsigned char)out[n].name[i] < 0x20 || out[n].name[i] == 0x7F) out[n].name[i] = '?';
                n++;
            }
        }
        if (!e) break;
        s = e + 2;
    }
    return n;
}

#endif /* VSLOP_MANAGER_DISK_H */
