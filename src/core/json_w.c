/* SPDX-License-Identifier: GPL-3.0-or-later */
/* json_w.c - see json_w.h. */
#include "core/json_w.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/vslop_config.h"   /* cfg_utf8_len(): the one UTF-8 check */

void jw_init(JsonW *w)
{
    memset(w, 0, sizeof *w);
}

void jw_free(JsonW *w)
{
    free(w->p);
    memset(w, 0, sizeof *w);
}

static void jw_put(JsonW *w, const char *s, size_t n)
{
    if (w->bad) return;
    if (n > JW_MAX || w->n > JW_MAX - n) { w->bad = 1; return; }
    if (w->n + n + 1 > w->cap) {
        size_t cap = w->cap ? w->cap : 256;
        while (cap < w->n + n + 1) cap *= 2;     /* at most about 2 * JW_MAX */
        char *p = (char *)realloc(w->p, cap);
        if (!p) { w->bad = 1; return; }
        w->p = p;
        w->cap = cap;
    }
    memcpy(w->p + w->n, s, n);
    w->n += n;
    w->p[w->n] = 0;
}

/* Before a value (a string, a number, a container): the comma between
 * items, and the check that a value may come here. */
static void jw_value_start(JsonW *w)
{
    if (w->bad) return;
    if (w->after_key) { w->after_key = 0; return; }
    if (w->depth == 0) {
        if (w->n) w->bad = 1;                   /* one top-level value only */
        return;
    }
    if (w->is_obj[w->depth - 1]) { w->bad = 1; return; }   /* objects take keys */
    if (!w->first[w->depth - 1]) jw_put(w, ",", 1);
    w->first[w->depth - 1] = 0;
}

static void jw_open(JsonW *w, int obj)
{
    jw_value_start(w);
    if (w->bad) return;
    if (w->depth >= JW_DEPTH) { w->bad = 1; return; }
    jw_put(w, obj ? "{" : "[", 1);
    w->is_obj[w->depth] = (uint8_t)obj;
    w->first[w->depth] = 1;
    w->depth++;
}

void jw_obj(JsonW *w) { jw_open(w, 1); }
void jw_arr(JsonW *w) { jw_open(w, 0); }

void jw_end(JsonW *w)
{
    if (w->bad) return;
    if (!w->depth || w->after_key) { w->bad = 1; return; }
    w->depth--;
    jw_put(w, w->is_obj[w->depth] ? "}" : "]", 1);
}

/* The quoted, escaped string itself (no comma logic). */
static void jw_quoted(JsonW *w, const char *s)
{
    if (!s) { w->bad = 1; return; }
    jw_put(w, "\"", 1);
    size_t len = strlen(s);
    for (size_t i = 0; i < len && !w->bad; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            char e[2] = { '\\', (char)c };
            jw_put(w, e, 2);
            i++;
        } else if (c < 0x20 || c == 0x7f) {
            char e[8];
            snprintf(e, sizeof e, "\\u%04x", c);
            jw_put(w, e, 6);
            i++;
        } else {
            size_t l = cfg_utf8_len((const unsigned char *)s + i, len - i);
            if (!l) { w->bad = 1; return; }
            jw_put(w, s + i, l);
            i += l;
        }
    }
    jw_put(w, "\"", 1);
}

void jw_key(JsonW *w, const char *k)
{
    if (w->bad) return;
    if (!w->depth || !w->is_obj[w->depth - 1] || w->after_key) { w->bad = 1; return; }
    if (!w->first[w->depth - 1]) jw_put(w, ",", 1);
    w->first[w->depth - 1] = 0;
    jw_quoted(w, k);
    jw_put(w, ":", 1);
    w->after_key = 1;
}

void jw_str(JsonW *w, const char *s)
{
    jw_value_start(w);
    if (!w->bad) jw_quoted(w, s);
}

void jw_int(JsonW *w, int64_t v)
{
    char b[24];
    jw_value_start(w);
    int n = snprintf(b, sizeof b, "%lld", (long long)v);
    if (n > 0 && (size_t)n < sizeof b) jw_put(w, b, (size_t)n);
    else w->bad = 1;
}

void jw_bool(JsonW *w, int v)
{
    jw_value_start(w);
    if (v) jw_put(w, "true", 4); else jw_put(w, "false", 5);
}

const char *jw_text(const JsonW *w)
{
    if (w->bad || w->depth || w->after_key || !w->n) return NULL;
    return w->p;
}
