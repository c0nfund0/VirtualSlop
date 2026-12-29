/* SPDX-License-Identifier: GPL-3.0-or-later */
/* uefi_vars.c - see uefi_vars.h. */
#include "core/uefi_vars.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const UefiGuid UEFI_GUID_SHIM_LOCK = { { 0x50, 0xab, 0x5d, 0x60, 0x46, 0xe0, 0x00, 0x43, 0xab, 0xb6, 0x3d, 0xd8, 0x10, 0xdd, 0x8b, 0x23 } };
const UefiGuid UEFI_GUID_GLOBAL = { { 0x61, 0xdf, 0xe4, 0x8b, 0xca, 0x93, 0xd2, 0x11, 0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c } };
const UefiGuid UEFI_GUID_IMAGE_SECURITY = { { 0xcb, 0xb2, 0x19, 0xd7, 0x3a, 0x3d, 0x96, 0x45, 0xa3, 0xbc, 0xda, 0xd0, 0x0e, 0x67, 0x65, 0x6f } };
const UefiGuid UEFI_GUID_CERT_X509 = { { 0xa1, 0x59, 0xc0, 0xa5, 0xe4, 0x94, 0xa7, 0x4a, 0x87, 0xb5, 0xab, 0x15, 0x5c, 0x2b, 0xf0, 0x72 } };

#define SIGLIST_HDR 28u    /* EFI_SIGNATURE_LIST: type, list size, header size, signature size */
#define SIG_OWNER   16u    /* EFI_SIGNATURE_DATA: the owner's GUID, then the signature */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

/* an ASCII/UTF-8 name to UTF-16LE with its NUL; 0 when empty, too long or not UTF-8 */
static size_t name16(const char *name, uint8_t *out, size_t cap)
{
    size_t n = name ? strlen(name) : 0, k = 0;
    if (!n || n > UEFI_NAME_MAX) return 0;
    for (size_t i = 0; i < n;) {
        uint8_t a = (uint8_t)name[i];
        uint32_t c;
        size_t m = a < 0x80 ? 1 : (a & 0xE0) == 0xC0 ? 2 : (a & 0xF0) == 0xE0 ? 3 : 0;   /* the BMP is enough here */
        if (!m || i + m > n) return 0;
        c = m == 1 ? a : m == 2 ? (a & 31u) : (a & 15u);
        for (size_t j = 1; j < m; j++) {
            uint8_t b = (uint8_t)name[i + j];
            if ((b & 0xC0) != 0x80) return 0;
            c = c << 6 | (b & 63u);
        }
        if ((m == 2 && c < 0x80) || (m == 3 && c < 0x800) || (c >= 0xD800 && c <= 0xDFFF)) return 0;
        i += m;
        if (k + 4 > cap) return 0;
        out[k++] = (uint8_t)c;
        out[k++] = (uint8_t)(c >> 8);
    }
    out[k++] = 0;
    out[k++] = 0;
    return k;
}

/* ------------------------------------------------------- the vmgs backend */
static int vg_get(void *impl, const UefiGuid *g, const char *name, uint32_t *attr, const uint8_t **data, uint32_t *len)
{
    uint8_t n16[UEFI_NAME_MAX * 2 + 2];
    size_t nb = name16(name, n16, sizeof n16);
    long i = nb ? vmgs_find(impl, g->b, n16, nb) : -1;
    if (i < 0) return 0;
    const VmgsVar *x = vmgs_at(impl, (size_t)i);
    if (attr) *attr = x->attr;
    if (data) *data = x->data;
    if (len) *len = x->len;
    return 1;
}

static int vg_set(void *impl, const UefiGuid *g, const char *name, uint32_t attr, const uint8_t *data, uint32_t len,
                  char *err, size_t errn)
{
    uint8_t n16[UEFI_NAME_MAX * 2 + 2];
    size_t nb = name16(name, n16, sizeof n16);
    if (!nb) { snprintf(err, errn, "a UEFI variable name must be 1 to %u bytes of UTF-8", UEFI_NAME_MAX); return 0; }
    return vmgs_set(impl, g->b, n16, nb, attr, data, len, err, errn);
}

static int vg_at(void *impl, size_t i, UefiGuid *g, char *name, size_t namen, uint32_t *attr, uint32_t *len)
{
    const VmgsVar *x = vmgs_at(impl, i);
    if (!x) return 0;
    if (g) memcpy(g->b, x->vendor, 16);
    if (attr) *attr = x->attr;
    if (len) *len = x->len;
    if (name && namen) {
        size_t k = 0;
        for (size_t j = 0; j + 1 < x->name_bytes && k + 1 < namen; j += 2) {
            unsigned c = (unsigned)(x->name[j] | x->name[j + 1] << 8);
            if (!c) break;
            name[k++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
        name[k] = 0;
    }
    return 1;
}

static int vg_commit(void *impl, int *changed, char *err, size_t errn) { return vmgs_commit(impl, changed, err, errn); }
static void vg_close(void *impl) { vmgs_close(impl); }

static const UefiVarsOps vg_ops = { "vmgs", vg_get, vg_set, vg_at, vg_commit, vg_close };

int uefi_vars_open_vmgs(UefiVars *uv, const VmgsIo *io, char *err, size_t errn)
{
    Vmgs *v;
    uv->ops = NULL;
    uv->impl = NULL;
    if (!vmgs_open(&v, io, err, errn)) return 0;
    uv->ops = &vg_ops;
    uv->impl = v;
    return 1;
}

/* -------------------------------------------------------------- MokList */
int uefi_der_cert_ok(const uint8_t *der, size_t n)
{
    if (!der || n < 4 || n > UEFI_CERT_MAX || der[0] != 0x30) return 0;
    size_t len, hdr;
    if (der[1] < 0x80) { len = der[1]; hdr = 2; }
    else if (der[1] == 0x81) { len = der[2]; hdr = 3; if (len < 0x80) return 0; }
    else if (der[1] == 0x82) { len = (size_t)der[2] << 8 | der[3]; hdr = 4; if (len < 0x100) return 0; }
    else return 0;   /* longer than UEFI_CERT_MAX allows */
    return hdr + len == n;
}

int uefi_siglist_has_x509(const uint8_t *d, size_t n, const uint8_t *der, size_t dern)
{
    size_t at = 0;
    int found = 0;
    while (at < n) {
        if (n - at < SIGLIST_HDR) return -1;
        const uint8_t *l = d + at;
        uint32_t size = rd32(l + 16), hs = rd32(l + 20), ss = rd32(l + 24);
        if (size > n - at || size < SIGLIST_HDR || hs > size - SIGLIST_HDR || ss < SIG_OWNER ||
            (size - SIGLIST_HDR - hs) % ss) return -1;
        if (!memcmp(l, UEFI_GUID_CERT_X509.b, 16) && ss == SIG_OWNER + dern)
            for (size_t k = SIGLIST_HDR + hs; k + ss <= size; k += ss)
                if (!memcmp(l + k + SIG_OWNER, der, dern)) found = 1;
        at += size;
    }
    return found;
}

int uefi_mok_add(UefiVars *uv, const uint8_t *der, size_t n, char *err, size_t errn)
{
    if (!uefi_der_cert_ok(der, n)) { snprintf(err, errn, "the module signing certificate is not one DER X.509 certificate"); return 0; }
    const uint8_t *old = NULL;
    uint32_t attr = 0, oldn = 0;
    int have = uefi_vars_get(uv, &UEFI_GUID_SHIM_LOCK, "MokList", &attr, &old, &oldn);
    int has = 0;
    if (have) {
        if (attr != (UEFI_VAR_NV | UEFI_VAR_BS)) {
            snprintf(err, errn, "MokList has attributes 0x%x, not NV|BS (0x3): not written", attr);
            return 0;
        }
        has = uefi_siglist_has_x509(old, oldn, der, n);
        if (has < 0) { snprintf(err, errn, "MokList is not a list of signature lists: not written"); return 0; }
    }
    int pending = uefi_vars_get(uv, &UEFI_GUID_SHIM_LOCK, "MokNew", NULL, NULL, NULL) ||
                  uefi_vars_get(uv, &UEFI_GUID_SHIM_LOCK, "MokAuth", NULL, NULL, NULL);
    if (has && !pending) return 2;
    if (!has) {
        uint32_t add = SIGLIST_HDR + SIG_OWNER + (uint32_t)n, total = oldn + add;
        if (total > VMGS_DATA_MAX) { snprintf(err, errn, "MokList would be larger than %u bytes: not written", VMGS_DATA_MAX); return 0; }
        uint8_t *m = malloc(total);
        if (!m) { snprintf(err, errn, "out of memory"); return 0; }
        if (oldn) memcpy(m, old, oldn);
        uint8_t *l = m + oldn;
        memcpy(l, UEFI_GUID_CERT_X509.b, 16);
        wr32(l + 16, add);
        wr32(l + 20, 0);
        wr32(l + 24, SIG_OWNER + (uint32_t)n);
        memcpy(l + SIGLIST_HDR, UEFI_GUID_SHIM_LOCK.b, 16);   /* the owner, as mokutil sets it */
        memcpy(l + SIGLIST_HDR + SIG_OWNER, der, n);
        int ok = uefi_vars_set(uv, &UEFI_GUID_SHIM_LOCK, "MokList", UEFI_VAR_NV | UEFI_VAR_BS, m, total, err, errn);
        free(m);
        if (!ok) return 0;
    }
    if (!uefi_vars_set(uv, &UEFI_GUID_SHIM_LOCK, "MokNew", 0, NULL, 0, err, errn) ||
        !uefi_vars_set(uv, &UEFI_GUID_SHIM_LOCK, "MokAuth", 0, NULL, 0, err, errn)) return 0;
    return 1;
}
