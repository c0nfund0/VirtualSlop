/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * xml_lite.h - a small, strict XML reader for files the user opens (an
 * OVF appliance's descriptor, disk/ovf.h): elements, attributes and text
 * handed to callbacks in document order, nothing kept.
 *
 * Untrusted input. Refused: a DOCTYPE or any other "<!" declaration (so
 * no entity definitions, no expansion, no external files - no XXE), an
 * encoding other than UTF-8 (and bytes that are not UTF-8), NUL bytes,
 * entities other than the five predefined ones and character references,
 * names longer than XML_NAME - 1, more than XML_ATTRS attributes or a
 * repeated one, a value longer than XML_ATTR_VAL, nesting deeper than
 * XML_DEPTH, mismatched or unclosed tags, a second root element, and text
 * outside the root. An element's own text (its children's not included)
 * is cut at XML_TEXT bytes (long licence texts are not refused; the cut
 * is reported to the end callback). The caller bounds the file's size.
 *
 * Not implemented: namespaces (a name is given as written, "ovf:href";
 * xml_local() gives the part after the colon), DTD validation, encodings
 * other than UTF-8.
 */
#ifndef VSLOP_DISK_XML_LITE_H
#define VSLOP_DISK_XML_LITE_H
#include <stddef.h>

#define XML_NAME      64
#define XML_ATTRS     48
#define XML_ATTR_VAL  4096
#define XML_TEXT      4096
#define XML_DEPTH     64

typedef struct { char name[XML_NAME]; char val[XML_ATTR_VAL + 1]; } XmlAttr;
typedef struct {
    /* an element starts (depth: 0 for the root) */
    int (*start)(void *ctx, const char *name, const XmlAttr *a, int na, int depth, char *err, size_t errn);
    /* it ends: text is its own text, without leading and trailing white
     * space (cut: longer than XML_TEXT) */
    int (*end)(void *ctx, const char *name, const char *text, int cut, int depth, char *err, size_t errn);
    void *ctx;
} XmlCb;

/* buf[0..n): 1 = read to the end; 0 = err says why (a callback's error,
 * or "line N: ...") */
int xml_parse(const char *buf, size_t n, const XmlCb *cb, char *err, size_t errn);
/* the part of a name after its last ':' */
const char *xml_local(const char *name);
/* the value of the attribute whose local name is local, or NULL */
const char *xml_attr(const XmlAttr *a, int na, const char *local);

#endif /* VSLOP_DISK_XML_LITE_H */
