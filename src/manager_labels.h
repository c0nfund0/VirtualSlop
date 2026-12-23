/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_labels.h - a VM's group and tags in vslop-manager (0.6):
 * labels.cfg in the VM's folder (docs/VM_FORMAT.md "labels.cfg").
 *
 *     # vslop-manager's group and tags for this VM
 *     format = 1
 *     group = Work
 *     tag = windows
 *     tag = test
 *
 * A file of its own, not vm.cfg or manager.cfg: vslop and every manager
 * before 0.6 refuse a key they do not know in those two (vm.cfg: "stops at
 * the first one it does not know"; an older manager drops manager.cfg's
 * debug and extra options when it does not read), so a VM with a group must
 * still start and load in them unchanged. They never open labels.cfg.
 *
 * The file is untrusted input (anyone can edit it, and a copied VM folder
 * brings its own): at most MGR_LABELS_MAX_FILE bytes, read with vslop's
 * config lexer (valid UTF-8, no control characters), one group of at most
 * MGR_GROUP_MAX bytes, at most MGR_TAGS tags of at most MGR_TAG_MAX bytes.
 * The names are shown in the manager's list and written back to files, so
 * mgr_label_clean() keeps only printable text: no control or Unicode format
 * characters (bidirectional overrides, zero-width spaces: a name must look
 * like what it is), spaces trimmed and runs of them made one. Keys it does
 * not know are ignored (a later manager may add some); "format" above
 * MGR_LABELS_FORMAT, or a value that breaks the rules, makes the labels
 * read-only (lb->ro): shown as far as they read, never written over.
 *
 * Plain C on UTF-8 strings, no Windows calls: tests/test_manager.c tests it.
 */
#ifndef MANAGER_LABELS_H
#define MANAGER_LABELS_H
#include "core/vslop_config.h"
#include <ctype.h>

#define MGR_LABELS_FILE     "labels.cfg"
#define MGR_LABELS_FORMAT   1
#define MGR_LABELS_MAX_FILE 8192
#define MGR_GROUP_MAX       48      /* bytes of UTF-8 */
#define MGR_TAG_MAX         32
#define MGR_TAGS            16

typedef struct {
    char group[MGR_GROUP_MAX + 1];         /* "": no group */
    char tag[MGR_TAGS][MGR_TAG_MAX + 1];
    int ntag;
    int ro;                                /* written by a newer manager, or damaged: not written over */
    char why[200];                         /* why ro */
} MgrLabels;

/* The code point of the valid UTF-8 sequence at s (len bytes) */
static unsigned mgr_lbl_cp(const unsigned char *s, size_t len)
{
    if (len == 1) return s[0];
    unsigned v = s[0] & (len == 2 ? 0x1F : len == 3 ? 0x0F : 0x07);
    for (size_t i = 1; i < len; i++) v = v << 6 | (s[i] & 0x3F);
    return v;
}
/* characters that are not shown as themselves: controls, and the format
 * characters that reorder or hide text */
static int mgr_lbl_hidden_cp(unsigned c)
{
    return c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0xAD || c == 0x061C || (c >= 0x200B && c <= 0x200F) ||
           (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF || (c >= 0xFFF9 && c <= 0xFFFB);
}

/* A group or tag name cleaned: spaces and tabs trimmed, each run of them
 * one space; refused (0, why) for invalid UTF-8, a hidden character, a
 * comma in a tag (Settings separates tags with commas) or more than max
 * bytes. An empty result is 1 with out = "". */
static int mgr_label_clean(const char *in, size_t max, int tag, char *out, size_t outn, char *why, size_t whyn)
{
    const unsigned char *s = (const unsigned char *)in;
    size_t n = strlen(in), o = 0;
    int sp = 0;
    if (outn < max + 1) { snprintf(why, whyn, "internal: no room"); return 0; }
    for (size_t i = 0; i < n; ) {
        size_t l = cfg_utf8_len(s + i, n - i);
        if (!l) { snprintf(why, whyn, "not valid UTF-8"); return 0; }
        unsigned c = mgr_lbl_cp(s + i, l);
        if (c == ' ' || c == '\t' || c == 0xA0 || c == 0x3000) { sp = o > 0; i += l; continue; }
        if (mgr_lbl_hidden_cp(c)) { snprintf(why, whyn, "a control or invisible character (U+%04X)", c); return 0; }
        if (tag && c == ',') { snprintf(why, whyn, "a tag cannot contain a comma"); return 0; }
        if (o + sp + l > max) { snprintf(why, whyn, "longer than %u bytes", (unsigned)max); return 0; }
        if (sp) out[o++] = ' ';
        sp = 0;
        memcpy(out + o, s + i, l);
        o += l;
        i += l;
    }
    out[o] = 0;
    return 1;
}
/* Names compare without ASCII case (the list's filter, duplicate tags) */
static int mgr_label_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}
static int mgr_label_cmp(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b);
        if (x != y) return x - y;
    }
    return (unsigned char)*a - (unsigned char)*b;
}
static int mgr_labels_has_tag(const MgrLabels *lb, const char *t)
{
    for (int i = 0; i < lb->ntag; i++) if (mgr_label_eq(lb->tag[i], t)) return 1;
    return 0;
}
/* Add one tag (cleaned; empty or a duplicate is no change). 1 = ok. */
static int mgr_labels_add_tag(MgrLabels *lb, const char *t, char *why, size_t whyn)
{
    char c[MGR_TAG_MAX + 1];
    if (!mgr_label_clean(t, MGR_TAG_MAX, 1, c, sizeof c, why, whyn)) return 0;
    if (!c[0] || mgr_labels_has_tag(lb, c)) return 1;
    if (lb->ntag >= MGR_TAGS) { snprintf(why, whyn, "more than %d tags", MGR_TAGS); return 0; }
    memcpy(lb->tag[lb->ntag++], c, strlen(c) + 1);
    return 1;
}
static int mgr_labels_set_group(MgrLabels *lb, const char *g, char *why, size_t whyn)
{
    char c[MGR_GROUP_MAX + 1];
    if (!mgr_label_clean(g, MGR_GROUP_MAX, 0, c, sizeof c, why, whyn)) return 0;
    memcpy(lb->group, c, strlen(c) + 1);
    return 1;
}
/* Settings' Tags box: "a, b, c" into lb's tags (replacing them). 1 = ok,
 * else why (and lb's tags unchanged). */
static int mgr_tags_parse(const char *text, MgrLabels *lb, char *why, size_t whyn)
{
    MgrLabels t;
    memset(&t, 0, sizeof t);
    char piece[4 * MGR_TAG_MAX + 1];
    for (const char *p = text; ; ) {
        size_t k = strcspn(p, ",");
        if (k >= sizeof piece) { snprintf(why, whyn, "a tag is longer than %d bytes", MGR_TAG_MAX); return 0; }
        memcpy(piece, p, k);
        piece[k] = 0;
        char w[100];
        if (!mgr_labels_add_tag(&t, piece, w, sizeof w)) { snprintf(why, whyn, "Tags: %s.", w); return 0; }
        if (!p[k]) break;
        p += k + 1;
    }
    memcpy(lb->tag, t.tag, sizeof t.tag);
    lb->ntag = t.ntag;
    return 1;
}
/* the tags as Settings shows them: "a, b, c" */
static void mgr_tags_text(const MgrLabels *lb, char *out, size_t outn)
{
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < lb->ntag; i++) {
        int w = snprintf(out + o, outn - o, "%s%s", i ? ", " : "", lb->tag[i]);
        if (w < 0 || (size_t)w >= outn - o) { out[o] = 0; return; }
        o += (size_t)w;
    }
}

typedef struct { MgrLabels *lb; } MgrLblCtx;
static int mgr_lbl_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrLabels *lb = ((MgrLblCtx *)ctx)->lb;
    char why[100];
    if (!strcmp(key, "format")) {
        char *e = NULL;
        long f = val ? strtol(val, &e, 10) : 0;
        if (!val || *e || f < 1) { snprintf(err, errn, "line %d: format: a number from 1", line); return 0; }
        if (f > MGR_LABELS_FORMAT && !lb->ro) { lb->ro = 1; snprintf(lb->why, sizeof lb->why, "written by a newer vslop-manager"); }
        return 1;
    }
    if (!strcmp(key, "group")) {
        if (!val || !mgr_labels_set_group(lb, val, why, sizeof why)) { snprintf(err, errn, "line %d: group: %s", line, val ? why : "needs a value"); return 0; }
        return 1;
    }
    if (!strcmp(key, "tag")) {
        if (!val || !mgr_labels_add_tag(lb, val, why, sizeof why)) { snprintf(err, errn, "line %d: tag: %s", line, val ? why : "needs a value"); return 0; }
        return 1;
    }
    return 1;   /* a key of a later manager: ignored */
}
/* labels.cfg's n bytes (buf[n] writable) into lb. Always fills lb: 1 =
 * read; 0 = refused, lb->ro set and lb->why says why (what read before the
 * bad line is kept, for the list). */
static int mgr_labels_parse(char *buf, size_t n, MgrLabels *lb)
{
    memset(lb, 0, sizeof *lb);
    MgrLblCtx c = { lb };
    char err[sizeof lb->why];
    if (cfg_lex_lim(buf, n, MGR_LABELS_MAX_FILE, 2 + MGR_TAGS + 16, mgr_lbl_item, &c, err, sizeof err)) return 1;
    lb->ro = 1;
    snprintf(lb->why, sizeof lb->why, "%s", err);
    return 0;
}
static int mgr_labels_empty(const MgrLabels *lb) { return !lb->group[0] && !lb->ntag; }
/* one "key = value" line; quoted when the lexer would otherwise change it */
static int mgr_lbl_put(char *out, size_t outn, size_t *o, const char *key, const char *val)
{
    int w = snprintf(out + *o, outn - *o, val[0] == '"' ? "%s = \"%s\"\n" : "%s = %s\n", key, val);
    if (w < 0 || (size_t)w >= outn - *o) return 0;
    *o += (size_t)w;
    return 1;
}
/* lb as labels.cfg text. 1 = ok. Every name is checked again (a struct
 * filled by hand must not write what the reader would refuse). */
static int mgr_labels_write(const MgrLabels *lb, char *out, size_t outn)
{
    size_t o = 0;
    char c[MGR_GROUP_MAX + 1], why[100];
    int w = snprintf(out, outn, "# vslop-manager's group and tags for this VM (not vslop options)\nformat = %d\n", MGR_LABELS_FORMAT);
    if (w < 0 || (size_t)w >= outn) return 0;
    o = (size_t)w;
    if (lb->group[0]) {
        if (!mgr_label_clean(lb->group, MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why) || strcmp(c, lb->group)) return 0;
        if (!mgr_lbl_put(out, outn, &o, "group", lb->group)) return 0;
    }
    if (lb->ntag < 0 || lb->ntag > MGR_TAGS) return 0;
    for (int i = 0; i < lb->ntag; i++) {
        if (!mgr_label_clean(lb->tag[i], MGR_TAG_MAX, 1, c, sizeof c, why, sizeof why) || strcmp(c, lb->tag[i]) || !c[0]) return 0;
        if (!mgr_lbl_put(out, outn, &o, "tag", lb->tag[i])) return 0;
    }
    return 1;
}

#endif /* MANAGER_LABELS_H */
