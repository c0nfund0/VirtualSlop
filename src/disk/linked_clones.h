/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linked_clones.h - the parser of a VM folder's linked-clones.cfg (0.4,
 * disk_snap.h "Linked clones"), header-only so vslop (disk_snap.c) and
 * vslop-manager (its Delete...) read the file with the same code.
 *
 * The file is untrusted (a VM folder may come from anywhere): at most
 * DSNAP_LINKS_FILE bytes, no NUL, at most DSNAP_LINKS_MAX records, each
 * "clone = ID,NAME" with ID 1..1000000 and NAME a bare folder name (no
 * separator, ':', leading dot or control character). Blank lines and
 * lines starting with '#' are skipped. "format = 1" (written since the
 * format was frozen in 0.4) may come before the records; a higher number
 * is refused (a newer vslop wrote the file), as is any other line.
 */
#ifndef VSLOP_LINKED_CLONES_H
#define VSLOP_LINKED_CLONES_H
#include <stdio.h>
#include <string.h>

#define DSNAP_LINKS      "linked-clones.cfg"
#define DSNAP_LINKS_MAX  64
#define DSNAP_LINKS_FILE (64u << 10)
#define DSNAP_LINKS_FORMAT 1     /* the "format = N" this vslop writes and reads */
typedef struct { int snap; char name[204]; } DsLink;

static inline int dsnap_link_name_ok(const char *n, size_t l)
{
    if (!l || l >= sizeof ((DsLink *)0)->name || n[0] == '.') return 0;
    for (size_t i = 0; i < l; i++) {
        unsigned char c = (unsigned char)n[i];
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':') return 0;
    }
    return 1;
}

/* buf (n bytes) into out[] (all its records, at most DSNAP_LINKS_MAX);
 * the count, or -1 with err */
static inline int dsnap_links_parse(const char *buf, size_t n, DsLink out[DSNAP_LINKS_MAX], char *err, size_t errn)
{
    if (n > DSNAP_LINKS_FILE) { snprintf(err, errn, "%s is larger than %u KB", DSNAP_LINKS, DSNAP_LINKS_FILE >> 10); return -1; }
    if (n && memchr(buf, 0, n)) { snprintf(err, errn, "%s is not a text file", DSNAP_LINKS); return -1; }
    int recs = 0, line = 0;
    for (size_t at = 0; at < n; ) {
        const char *q = buf + at, *e = (const char *)memchr(q, '\n', n - at);
        size_t l = e ? (size_t)(e - q) : n - at;
        at += l + (e != NULL);
        line++;
        if (l && q[l - 1] == '\r') l--;
        const char *v = q;
        while (l && (*v == ' ' || *v == '\t')) v++, l--;
        if (!l || *v == '#') continue;
        if (l > 9 && !strncmp(v, "format = ", 9)) {
            if (recs || l != 10 || v[9] < '1' || v[9] > '9') { snprintf(err, errn, "%s line %d: not \"format = 1\" before the records", DSNAP_LINKS, line); return -1; }
            if (v[9] - '0' > DSNAP_LINKS_FORMAT) { snprintf(err, errn, "%s is format %c, written by a newer vslop: this one reads format %d", DSNAP_LINKS, v[9], DSNAP_LINKS_FORMAT); return -1; }
            continue;
        }
        if (l < 8 || strncmp(v, "clone = ", 8)) { snprintf(err, errn, "%s line %d: not \"clone = ID,NAME\"", DSNAP_LINKS, line); return -1; }
        v += 8; l -= 8;
        long id = 0;
        size_t k = 0;
        while (k < l && v[k] >= '0' && v[k] <= '9' && id <= 1000000) id = id * 10 + (v[k++] - '0');
        if (!k || id < 1 || id > 1000000 || k >= l || v[k] != ',' || !dsnap_link_name_ok(v + k + 1, l - k - 1)) {
            snprintf(err, errn, "%s line %d: not \"clone = ID,NAME\" (NAME a folder name next to this VM's)", DSNAP_LINKS, line);
            return -1;
        }
        if (recs >= DSNAP_LINKS_MAX) { snprintf(err, errn, "%s: more than %d linked clones", DSNAP_LINKS, DSNAP_LINKS_MAX); return -1; }
        out[recs].snap = (int)id;
        memcpy(out[recs].name, v + k + 1, l - k - 1);
        out[recs].name[l - k - 1] = 0;
        recs++;
    }
    return recs;
}
#endif /* VSLOP_LINKED_CLONES_H */
