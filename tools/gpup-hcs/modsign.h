/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * modsign.h - the Linux kernel's module signature, built by the host
 * (docs/GPUP_PLAN.md 6.9, "option B-host-signs"). Portable C, no crypto
 * library: the caller signs, this file only lays out the bytes.
 *
 * What the kernel accepts (facts from reading Linux's
 * crypto/asymmetric_keys/pkcs7_verify.c, pkcs7.asn1 and
 * kernel/module/signing.c, GPL-2.0; and scripts/sign-file.c's choices):
 * - a PKCS#7 ContentInfo of type signedData, the content detached, the
 *   inner content type id-data;
 * - for a module signature NO authenticated attributes
 *   (VERIFYING_MODULE_SIGNATURE refuses "has authattrs"): the RSA
 *   signature is PKCS#1 v1.5 over the module's digest itself, exactly
 *   what sign-file makes by default (CMS_NOATTR);
 * - the signer named by issuer and serial number (SignerInfo version 1)
 *   or by subject key identifier (version 3); no certificates needed in
 *   the message, the key is found in the kernel's keyrings;
 * - the digest algorithm need not be CONFIG_MODULE_SIG_HASH: any hash the
 *   kernel has (sha256 is always there) verifies.
 * The module file then gets (the guest's tool appends it, vslop-hv.py
 * sign-file): the DER message, struct module_signature
 * (algo 0, hash 0, id_type 2 = PKEY_ID_PKCS7, signer_len 0, key_id_len 0,
 * 3 pad bytes, sig_len as big-endian u32 = the DER's length) and the
 * marker "~Module signature appended~\n".
 *
 * The certificate (ours, made by vmgs-mok) is still parsed with bounds
 * checks; nothing here trusts a length it has not checked.
 */
#ifndef VSLOP_MODSIGN_H
#define VSLOP_MODSIGN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MODSIGN_SHA256_LEN 32u
#define MODSIGN_MAX_SIG 512u /* RSA-4096 */
#define MODSIGN_MAX_OUT 8192u

/* one DER element at P (N bytes available): its content's offset and
 * length; 0 when it does not fit or is not definite DER */
static int modsign_der_elem(const uint8_t *p, size_t n, uint8_t *tag, size_t *hdr, size_t *len)
{
    size_t l, h = 2;
    if (n < 2)
        return 0;
    *tag = p[0];
    if ((p[0] & 0x1f) == 0x1f) /* high tag numbers: not in a certificate's top levels */
        return 0;
    l = p[1];
    if (l & 0x80) {
        unsigned k = l & 0x7f;
        if (k == 0 || k > 3 || n < 2 + k)
            return 0;
        l = 0;
        for (unsigned i = 0; i < k; i++)
            l = l << 8 | p[2 + i];
        h += k;
    }
    if (l > n - h)
        return 0;
    *hdr = h;
    *len = l;
    return 1;
}

/* the issuer Name and the serial INTEGER of an X.509 certificate, as the
 * whole DER elements (tag and length included), pointing into CERT */
static int modsign_cert_ids(const uint8_t *cert, size_t n, const uint8_t **issuer, size_t *issuer_n,
                            const uint8_t **serial, size_t *serial_n)
{
    uint8_t t;
    size_t h0, h1, h, l, at, tn;
    const uint8_t *tbs;
    if (!modsign_der_elem(cert, n, &t, &h0, &l) || t != 0x30)
        return 0;
    if (!modsign_der_elem(cert + h0, l, &t, &h1, &tn) || t != 0x30) /* tbsCertificate */
        return 0;
    tbs = cert + h0 + h1;
    at = 0;
    /* [0] EXPLICIT version, optional */
    if (!modsign_der_elem(tbs, tn, &t, &h, &l))
        return 0;
    if (t == 0xa0) {
        at = h + l;
        if (!modsign_der_elem(tbs + at, tn - at, &t, &h, &l))
            return 0;
    }
    if (t != 0x02 || l == 0) /* serialNumber */
        return 0;
    *serial = tbs + at;
    *serial_n = h + l;
    at += h + l;
    if (!modsign_der_elem(tbs + at, tn - at, &t, &h, &l) || t != 0x30) /* signature AlgorithmIdentifier */
        return 0;
    at += h + l;
    if (!modsign_der_elem(tbs + at, tn - at, &t, &h, &l) || t != 0x30) /* issuer Name */
        return 0;
    *issuer = tbs + at;
    *issuer_n = h + l;
    return 1;
}

/* DER header for a content of N bytes; O may be NULL (size only) */
static size_t modsign_hdr(uint8_t *o, uint8_t tag, size_t n)
{
    uint8_t t[5];
    size_t k = 0;
    t[k++] = tag;
    if (n < 0x80) {
        t[k++] = (uint8_t)n;
    } else if (n < 0x100) {
        t[k++] = 0x81;
        t[k++] = (uint8_t)n;
    } else if (n < 0x10000) {
        t[k++] = 0x82;
        t[k++] = (uint8_t)(n >> 8);
        t[k++] = (uint8_t)n;
    } else {
        t[k++] = 0x83;
        t[k++] = (uint8_t)(n >> 16);
        t[k++] = (uint8_t)(n >> 8);
        t[k++] = (uint8_t)n;
    }
    if (o)
        memcpy(o, t, k);
    return k;
}

/* the detached PKCS#7 SignedData the kernel wants for a module, from the
 * signer's certificate and an RSA PKCS#1 v1.5 signature (SIG, big-endian,
 * as NCryptSignHash returns it) over the module's SHA-256 digest. Writes
 * at most CAP bytes to OUT; returns the length, or 0. */
static size_t modsign_pkcs7(const uint8_t *cert, size_t cert_n, const uint8_t *sig, size_t sig_n,
                            uint8_t *out, size_t cap)
{
    static const uint8_t oid_signed_data[] = {0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                              0x0d, 0x01, 0x07, 0x02};
    static const uint8_t oid_data[] = {0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x01};
    /* AlgorithmIdentifier sha256 (no parameters, as OpenSSL's CMS writes it) */
    static const uint8_t alg_sha256[] = {0x30, 0x0b, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65,
                                         0x03, 0x04, 0x02, 0x01};
    /* AlgorithmIdentifier rsaEncryption, NULL */
    static const uint8_t alg_rsa[] = {0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                      0x0d, 0x01, 0x01, 0x01, 0x05, 0x00};
    static const uint8_t int1[] = {0x02, 0x01, 0x01};
    const uint8_t *iss, *ser;
    size_t iss_n, ser_n;
    if (!sig_n || sig_n > MODSIGN_MAX_SIG || !modsign_cert_ids(cert, cert_n, &iss, &iss_n, &ser, &ser_n))
        return 0;
    size_t ias = iss_n + ser_n;                                     /* IssuerAndSerialNumber content */
    size_t si = sizeof int1 + modsign_hdr(NULL, 0x30, ias) + ias + sizeof alg_sha256 + sizeof alg_rsa +
                modsign_hdr(NULL, 0x04, sig_n) + sig_n;             /* SignerInfo content */
    size_t sis = modsign_hdr(NULL, 0x30, si) + si;                  /* SET OF SignerInfo content */
    size_t eci = sizeof oid_data;                                   /* EncapsulatedContentInfo content */
    size_t sd = sizeof int1 + modsign_hdr(NULL, 0x31, sizeof alg_sha256) + sizeof alg_sha256 +
                modsign_hdr(NULL, 0x30, eci) + eci + modsign_hdr(NULL, 0x31, sis) + sis;
    size_t sdo = modsign_hdr(NULL, 0x30, sd) + sd;                  /* [0] EXPLICIT content */
    size_t ci = sizeof oid_signed_data + modsign_hdr(NULL, 0xa0, sdo) + sdo;
    size_t total = modsign_hdr(NULL, 0x30, ci) + ci;
    if (total > cap || total > MODSIGN_MAX_OUT)
        return 0;
    uint8_t *q = out;
#define PUT(p, n) (memcpy(q, (p), (n)), q += (n))
    q += modsign_hdr(q, 0x30, ci);
    PUT(oid_signed_data, sizeof oid_signed_data);
    q += modsign_hdr(q, 0xa0, sdo);
    q += modsign_hdr(q, 0x30, sd);
    PUT(int1, sizeof int1);
    q += modsign_hdr(q, 0x31, sizeof alg_sha256);
    PUT(alg_sha256, sizeof alg_sha256);
    q += modsign_hdr(q, 0x30, eci);
    PUT(oid_data, sizeof oid_data);
    q += modsign_hdr(q, 0x31, sis);
    q += modsign_hdr(q, 0x30, si);
    PUT(int1, sizeof int1);
    q += modsign_hdr(q, 0x30, ias);
    PUT(iss, iss_n);
    PUT(ser, ser_n);
    PUT(alg_sha256, sizeof alg_sha256);
    PUT(alg_rsa, sizeof alg_rsa);
    q += modsign_hdr(q, 0x04, sig_n);
    PUT(sig, sig_n);
#undef PUT
    return (size_t)(q - out) == total ? total : 0;
}

#endif
