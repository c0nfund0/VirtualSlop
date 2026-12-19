/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_capt.h - the logic of vslop-manager's Captures window
 * (manager_capt_win.h) without any Windows call, so tests/test_manager.c
 * runs it on Linux under ASan and UBSan:
 *  - which folder holds a VM's screenshots and recordings (capt_dir());
 *  - which names from that folder's listing are shown (capt_name_ok());
 *  - the check of a new name for Rename (capt_rename_check());
 *  - sorting the list, and the size as text.
 *
 * Untrusted input: the names in the capture folder. Whoever can write into
 * it (the VM's process, which saves captures there; anything else running
 * as the user) chooses them. A name is shown and used only when it is a
 * plain file name the manager could have written itself: valid UTF-8, at
 * most CAPT_NAME_MAX bytes, no control characters (C0, DEL, C1), no
 * bidirectional overrides (which could make "x<RLO>gnp.exe" read as an
 * image), no path separators or "..", not a Windows device name, and one of
 * the four capture extensions. The window builds every path itself from
 * the folder and such a name.
 */
#ifndef MANAGER_CAPT_H
#define MANAGER_CAPT_H

#include "manager_core.h"
#include <stdlib.h>

#define CAPT_NAME_MAX  200      /* bytes of UTF-8 in a listed name */
#define CAPT_MAX_FILES 10000    /* files listed; more are counted, not shown */
#define CAPT_MAX_SEEN  100000   /* directory entries looked at, listed or not */

enum { CAPT_PNG, CAPT_JPG, CAPT_MP4, CAPT_AVI };
static const char *const capt_kind_names[] = { "PNG picture", "JPEG picture", "MP4 video", "AVI video" };

typedef struct {
    char name[CAPT_NAME_MAX + 1];
    uint64_t mtime;               /* last write, Windows FILETIME units (100 ns since 1601) */
    uint64_t size;
    int kind;                     /* CAPT_PNG... */
    int thumb;                    /* the window's image index; -1 none yet, -2 cannot be made */
} CaptFile;

static int capt_lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int capt_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (capt_lower((unsigned char)*a) != capt_lower((unsigned char)*b)) return 0;
    return !*a && !*b;
}

/* the extension, dot included ("" for none) */
static const char *capt_ext(const char *name)
{
    const char *d = strrchr(name, '.');
    return d && d != name ? d : "";
}
/* CAPT_* for a name's extension, or -1 */
static int capt_kind(const char *name)
{
    const char *e = capt_ext(name);
    if (capt_ieq(e, ".png")) return CAPT_PNG;
    if (capt_ieq(e, ".jpg") || capt_ieq(e, ".jpeg")) return CAPT_JPG;
    if (capt_ieq(e, ".mp4")) return CAPT_MP4;
    if (capt_ieq(e, ".avi")) return CAPT_AVI;
    return -1;
}
static int capt_is_picture(int kind) { return kind == CAPT_PNG || kind == CAPT_JPG; }

/* CON, PRN, AUX, NUL, COM0-9, LPT0-9 (also with the superscript digits),
 * CONIN$, CONOUT$: Windows opens a device for these whatever follows the
 * first dot */
static int capt_reserved(const char *name)
{
    size_t n = strcspn(name, ".");
    while (n && name[n - 1] == ' ') n--;
    char b[16];
    if (n >= sizeof b) return 0;
    for (size_t i = 0; i < n; i++) b[i] = (char)capt_lower((unsigned char)name[i]);
    b[n] = 0;
    static const char *const dev[] = { "con", "prn", "aux", "nul", "conin$", "conout$" };
    for (size_t i = 0; i < sizeof dev / sizeof dev[0]; i++) if (!strcmp(b, dev[i])) return 1;
    if ((!strncmp(b, "com", 3) || !strncmp(b, "lpt", 3)) &&
        ((n == 4 && b[3] >= '0' && b[3] <= '9') ||
         (n == 5 && (unsigned char)b[3] == 0xC2 && ((unsigned char)b[4] == 0xB9 || (unsigned char)b[4] == 0xB2 || (unsigned char)b[4] == 0xB3))))
        return 1;
    return 0;
}

/* A name from the folder's listing that the window may show and act on
 * (the rules in the header comment). 1 = yes. */
static int capt_name_ok(const char *name)
{
    size_t n = strlen(name);
    if (!n || n > CAPT_NAME_MAX) return 0;
    for (size_t i = 0; i < n; ) {
        const unsigned char *c = (const unsigned char *)name + i;
        if (*c < 0x20 || *c == 0x7F) return 0;
        if (strchr("/\\:<>\"|?*", *c)) return 0;
        size_t l = cfg_utf8_len(c, n - i);
        if (!l) return 0;
        uint32_t u = l == 1 ? c[0] : l == 2 ? (uint32_t)(c[0] & 0x1F) << 6 | (c[1] & 0x3F)
                   : l == 3 ? (uint32_t)(c[0] & 0x0F) << 12 | (uint32_t)(c[1] & 0x3F) << 6 | (c[2] & 0x3F)
                   : (uint32_t)(c[0] & 0x07) << 18 | (uint32_t)(c[1] & 0x3F) << 12 | (uint32_t)(c[2] & 0x3F) << 6 | (c[3] & 0x3F);
        if (u >= 0x80 && u <= 0x9F) return 0;                     /* C1 controls */
        if ((u >= 0x202A && u <= 0x202E) || (u >= 0x2066 && u <= 0x2069) || u == 0x200E || u == 0x200F || u == 0x061C)
            return 0;                                              /* bidirectional marks and overrides */
        if (u == 0xFEFF || (u >= 0xFFF9 && u <= 0xFFFB)) return 0;
        i += l;
    }
    if (strstr(name, "..")) return 0;
    if (name[0] == ' ' || name[n - 1] == ' ' || name[n - 1] == '.') return 0;   /* Windows drops these */
    if (capt_reserved(name)) return 0;
    return capt_kind(name) >= 0;   /* ".png" alone has no extension (capt_ext) */
}

/* Rename: the new name as typed (want) for the file old. Spaces around it
 * are dropped; without an extension the old one is added; another
 * extension is refused (a picture stays a picture). 1 = the name in out;
 * 0 = why not in why. Whether the target exists is the caller's check (it
 * renames without replacing). */
static int capt_rename_check(const char *old, const char *want, char *out, size_t outn, char *why, size_t whyn)
{
    while (*want == ' ' || *want == '\t') want++;
    size_t n = strlen(want);
    while (n && (want[n - 1] == ' ' || want[n - 1] == '\t')) n--;
    char t[CAPT_NAME_MAX + 16];
    if (!n) { snprintf(why, whyn, "Type a name."); return 0; }
    if (n > CAPT_NAME_MAX) { snprintf(why, whyn, "The name is too long (at most %d bytes).", CAPT_NAME_MAX); return 0; }
    memcpy(t, want, n);
    t[n] = 0;
    for (size_t i = 0; i < n; i++)
        if (strchr("/\\:<>\"|?*", t[i]) || (unsigned char)t[i] < 0x20 || t[i] == 0x7F) {
            snprintf(why, whyn, "A name cannot contain / \\ : < > \" | ? * or control characters.");
            return 0;
        }
    const char *oe = capt_ext(old);
    int kt = capt_kind(t);
    if (kt < 0) {                                  /* no capture extension typed: the old one is added */
        if (n + strlen(oe) > CAPT_NAME_MAX) { snprintf(why, whyn, "The name is too long (at most %d bytes).", CAPT_NAME_MAX); return 0; }
        snprintf(t + n, sizeof t - n, "%s", oe);
    } else if (kt != capt_kind(old)) {
        snprintf(why, whyn, "The name must keep the extension %s.", oe);
        return 0;
    }
    if (strstr(t, "..")) { snprintf(why, whyn, "A name cannot contain \"..\"."); return 0; }
    if (capt_reserved(t)) { snprintf(why, whyn, "\"%.40s\" is a name Windows keeps for a device.", t); return 0; }
    if (!capt_name_ok(t)) { snprintf(why, whyn, "Not a usable file name (control or direction characters, or a dot or space at the end)."); return 0; }
    if (!mgr_copy(out, outn, t)) { snprintf(why, whyn, "The name is too long."); return 0; }
    return 1;
}

/* The VM's capture folder (what vslop uses with -config, capture_dir() in
 * src/core/capture.c): "-capture-dir DIR" among the extra options (they
 * come after -config, so they win), else vm.cfg's "capture-dir", relative
 * to the VM's folder; else VMDIR/screenshots. 1 = in out. */
static int capt_dir(const MgrVm *vm, const char *vmdir, char *out, size_t outn)
{
    static char a[64][MGR_PATH];
    const char *d = NULL;
    int n = mgr_split_args(vm->extra, a, 64);
    for (int i = 0; i + 1 < n; i++) if (!strcmp(a[i], "-capture-dir") || !strcmp(a[i], "--capture-dir")) d = a[i + 1];
    if (!d) d = mgr_other_get(vm, "capture-dir");
    if (!d || !*d) d = "screenshots";
    return mgr_join(vmdir, d, out, outn);
}

/* sorting: CAPT_BY_DATE newest first by default */
enum { CAPT_BY_NAME, CAPT_BY_KIND, CAPT_BY_DATE, CAPT_BY_SIZE };
static int capt_sort_key, capt_sort_desc;
static int capt_cmp(const void *pa, const void *pb)
{
    const CaptFile *a = (const CaptFile *)pa, *b = (const CaptFile *)pb;
    int r = 0;
    switch (capt_sort_key) {
    case CAPT_BY_KIND: r = (a->kind > b->kind) - (a->kind < b->kind); break;
    case CAPT_BY_DATE: r = (a->mtime > b->mtime) - (a->mtime < b->mtime); break;
    case CAPT_BY_SIZE: r = (a->size > b->size) - (a->size < b->size); break;
    default: break;
    }
    if (!r) {
        const char *x = a->name, *y = b->name;
        while (*x && capt_lower((unsigned char)*x) == capt_lower((unsigned char)*y)) x++, y++;
        r = capt_lower((unsigned char)*x) - capt_lower((unsigned char)*y);
        if (!r) r = strcmp(a->name, b->name);
        if (capt_sort_key != CAPT_BY_NAME) return r;   /* ties by name, always A-Z */
    }
    return capt_sort_desc ? -r : r;
}
static void capt_sort(CaptFile *f, int n, int key, int desc)
{
    capt_sort_key = key;
    capt_sort_desc = desc;
    if (n > 1) qsort(f, (size_t)n, sizeof *f, capt_cmp);
}

/* "512 bytes", "12.3 KB", "4.0 MB", "1.25 GB" */
static void capt_size_text(uint64_t b, char *out, size_t outn)
{
    if (b < 1024) snprintf(out, outn, "%u bytes", (unsigned)b);
    else if (b < 1024 * 1024) snprintf(out, outn, "%.1f KB", (double)b / 1024);
    else if (b < 1024ull * 1024 * 1024) snprintf(out, outn, "%.1f MB", (double)b / (1024.0 * 1024));
    else snprintf(out, outn, "%.2f GB", (double)b / (1024.0 * 1024 * 1024));
}

#endif
