/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_disk.h - the manager's side of disk hot-plug (0.6), the part
 * with no Windows calls (tests/test_manager.c tests it): the control
 * port's `disk` answer, "ahci N NAME[ (hd)| (CD)]; N NAME; ...", as the
 * disks that can be detached. The answer is the VM's (a sandboxed
 * process): every field is checked, names are cut to MGD_NAME bytes and
 * shown only, never used as paths. Also `disk list`'s answer, for Size...
 * on a running VM (0.7).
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

/* `disk list`'s answer (docs/CONTROL_API.md): "ID BUS SIZE_MB grow|fixed
 * NAME" per hard disk, after a fixed one "why ID REASON"; lines that are
 * neither are skipped. id is only ever sent back in "disk grow ID ...",
 * so nothing but [a-z0-9] is taken. */
#define MGD_GROW_MAX 9
typedef struct {
    char id[12], name[256], why[240];
    unsigned long long mb;
    int grow;
} MgdGrow;
static inline size_t mgd_id(const char *s, char *out, size_t n)   /* the word's length, 0 = no such id */
{
    size_t l = 0;
    while ((s[l] >= 'a' && s[l] <= 'z') || (s[l] >= '0' && s[l] <= '9')) l++;
    if (!l || l >= n || s[l] != ' ') return 0;
    memcpy(out, s, l);
    out[l] = 0;
    return l;
}
static inline void mgd_text(const char *s, size_t l, char *out, size_t n)
{
    if (l >= n) l = n - 1;
    for (size_t i = 0; i < l; i++) out[i] = (unsigned char)s[i] < 0x20 || s[i] == 0x7F ? '?' : s[i];
    out[l] = 0;
}
static inline int mgd_grow_parse(const char *s, MgdGrow *out, int max)
{
    int n = 0;
    while (*s) {
        const char *e = strchr(s, '\n'), *p = s;
        size_t len = e ? (size_t)(e - s) : strlen(s), l;
        char id[12], bus[12];
        if (len > 4 && !strncmp(s, "why ", 4)) {
            p += 4;
            if ((l = mgd_id(p, id, sizeof id)) != 0)
                for (int i = 0; i < n; i++)
                    if (!strcmp(out[i].id, id) && !out[i].grow) mgd_text(p + l + 1, len - 4 - l - 1, out[i].why, sizeof out[i].why);
        } else if (n < max && (l = mgd_id(p, id, sizeof id)) != 0) {
            MgdGrow g;
            memset(&g, 0, sizeof g);
            memcpy(g.id, id, sizeof id);
            p += l + 1;
            l = mgd_id(p, bus, sizeof bus);
            p += l ? l + 1 : 0;
            int nd = 0;
            for (; l && *p >= '0' && *p <= '9' && nd < 9; nd++) g.mb = g.mb * 10 + (unsigned)(*p++ - '0');
            int fixed = !strncmp(p, " fixed ", 7);
            if (nd && (fixed || !strncmp(p, " grow ", 6))) {
                p += fixed ? 7 : 6;
                g.grow = !fixed;
                mgd_text(p, len - (size_t)(p - s), g.name, sizeof g.name);
                if (g.name[0]) out[n++] = g;
            }
        }
        if (!e) break;
        s = e + 1;
    }
    return n;
}
/* The disk whose image is FILE (as vm.cfg names it: any path), by its file
 * name, ASCII case ignored: its index, -1 none, -2 more than one */
static inline int mgd_grow_find(const MgdGrow *g, int n, const char *file)
{
    const char *b = file;
    int at = -1;
    for (const char *p = file; *p; p++) if (*p == '/' || *p == '\\' || *p == ':') b = p + 1;
    for (int i = 0; i < n; i++) {
        const char *x = g[i].name, *y = b;
        while (*x && (*x == *y || ((*x | 0x20) == (*y | 0x20) && (*x | 0x20) >= 'a' && (*x | 0x20) <= 'z'))) x++, y++;
        if (*x || *y) continue;
        if (at >= 0) return -2;
        at = i;
    }
    return at;
}

#endif /* VSLOP_MANAGER_DISK_H */
