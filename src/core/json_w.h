/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * json_w.h - a small JSON writer: objects, arrays, strings, integers and
 * booleans, written into a growing buffer as UTF-8 text.
 *
 * For documents vslop sends to another program (the Host Compute Service's
 * create document, core/hcs_doc.h). Every string, key or value, goes
 * through jw_str()'s escaping: '"' and '\' get a backslash, control
 * characters (below 20h, and 7Fh) become \u00XX, everything else is copied
 * as it is and must be valid UTF-8 (cfg_utf8_len(): no overlong forms, no
 * surrogates). Nobody pastes user text into the document's syntax.
 *
 * Fail closed: a string that is not valid UTF-8, nesting deeper than
 * JW_DEPTH, a value where a key belongs (or the reverse), an unbalanced end,
 * more than JW_MAX bytes or no memory mark the writer bad; jw_text() then
 * returns NULL and the caller sends nothing. Errors are sticky: the calls
 * after one do nothing.
 *
 * Not here: parsing JSON, floating-point numbers, pretty printing.
 */
#ifndef VSLOP_CORE_JSON_W_H
#define VSLOP_CORE_JSON_W_H
#include <stddef.h>
#include <stdint.h>

#define JW_DEPTH 16                 /* nesting levels */
#define JW_MAX   (1u << 20)         /* bytes of text */

typedef struct {
    char *p;                        /* the text, NUL-terminated while not bad */
    size_t n, cap;
    int bad;                        /* sticky: see above */
    int depth;                      /* open containers */
    uint8_t is_obj[JW_DEPTH];       /* 1 object, 0 array, per level */
    uint8_t first[JW_DEPTH];        /* 1 = nothing written in it yet */
    int after_key;                  /* a key was written, its value comes next */
} JsonW;

void jw_init(JsonW *w);
void jw_free(JsonW *w);
void jw_obj(JsonW *w);              /* { */
void jw_arr(JsonW *w);              /* [ */
void jw_end(JsonW *w);              /* } or ], whichever is open */
void jw_key(JsonW *w, const char *k);   /* "k": inside an object */
void jw_str(JsonW *w, const char *s);   /* "s", escaped */
void jw_int(JsonW *w, int64_t v);
void jw_bool(JsonW *w, int v);
/* The finished document: every container closed, nothing bad. NULL
 * otherwise. The writer keeps the text (jw_free() frees it). */
const char *jw_text(const JsonW *w);

#endif /* VSLOP_CORE_JSON_W_H */
