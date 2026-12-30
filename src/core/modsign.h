/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * modsign.h - the Linux kernel's module signature, laid out by the host:
 * the detached PKCS#7 SignedData a module's signature trailer carries, from
 * the signer's certificate and an RSA signature the host made (core/
 * sign_key.h: a key in the host's TPM, or the "file" key). Portable C, no
 * crypto library: the caller signs, this only lays out the bytes. Used by
 * the HCS engine's signing service (ctl/sign_svc.h) for the guest's DKMS.
 *
 * What the kernel accepts (facts from reading Linux's
 * crypto/asymmetric_keys/pkcs7_verify.c, pkcs7.asn1 and
 * kernel/module/signing.c, GPL-2.0; and scripts/sign-file.c's choices):
 * - a PKCS#7 ContentInfo of type signedData, the content detached, the
 *   inner content type id-data;
 * - for a module signature NO authenticated attributes: the RSA signature
 *   is PKCS#1 v1.5 over the module's digest itself (sign-file's default,
 *   CMS_NOATTR), byte for byte `openssl cms -sign -noattr -nocerts`;
 * - the signer named by issuer and serial number (SignerInfo version 1);
 *   no certificates in the message, the key is found in the kernel's
 *   keyrings (MokList);
 * - SHA-256 verifies whatever CONFIG_MODULE_SIG_HASH is.
 * The guest appends the DER, struct module_signature (id_type 2 =
 * PKEY_ID_PKCS7, sig_len big-endian) and "~Module signature appended~\n"
 * (tools/guest-tools/linux/gpup/vslop-sign-file).
 *
 * The certificate is ours, but it is parsed with bounds checks all the
 * same. Moved from tools/gpup-hcs/modsign.h (research/hcs-tpm, run hcs-u6:
 * the guest's kernel loaded dxgkrnl signed this way).
 */
#ifndef VSLOP_CORE_MODSIGN_H
#define VSLOP_CORE_MODSIGN_H
#include <stddef.h>
#include <stdint.h>

#define MODSIGN_SHA256_LEN 32u
#define MODSIGN_MAX_SIG    512u      /* RSA-4096 */
#define MODSIGN_MAX_OUT    8192u     /* the PKCS#7, bytes */

/* The issuer Name and the serial INTEGER of an X.509 certificate (whole
 * DER elements, pointing into cert). 1 = found. */
int modsign_cert_ids(const uint8_t *cert, size_t n, const uint8_t **issuer, size_t *issuer_n, const uint8_t **serial,
                     size_t *serial_n);
/* The detached PKCS#7 for a module from the signer's certificate and an
 * RSA PKCS#1 v1.5 signature (big-endian) over the module's SHA-256 digest.
 * At most cap bytes into out; returns the length, 0 = refused. */
size_t modsign_pkcs7(const uint8_t *cert, size_t cert_n, const uint8_t *sig, size_t sig_n, uint8_t *out, size_t cap);

#endif /* VSLOP_CORE_MODSIGN_H */
