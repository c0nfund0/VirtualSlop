/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sign_key.h - the module signing key of a VM, behind one interface so the
 * key can live where it is safest: a file now, the host's TPM later
 * (docs/HCS_ENGINE.md "Guest state and the module signing key";
 * docs/GPUP_PLAN.md 6.9 "Target product model").
 *
 * The certificate goes into the VM's MokList (core/uefi_vars.h), so the
 * guest's kernel trusts modules signed with the key (dxgkrnl for the GPU
 * partition, built by DKMS in the guest). One key per VM: a key only that
 * VM's MokList trusts can sign nothing another VM loads.
 *
 * Providers, chosen by name:
 *  - "file" (src/host/sign_key_file_win.c, vslop.exe): the key made with
 *    CryptoAPI, its certificate and the private key in the VM's folder,
 *    the private key encrypted with DPAPI for the Windows user. Its
 *    limitation: anything running as that user can decrypt it;
 *    export_private hands it out as PEM (tests, a guest set up by hand);
 *  - "tpm" (src/host/sign_key_tpm_win.c): the key made inside the host's
 *    TPM (NCrypt, Microsoft Platform Crypto Provider), never exported;
 *    export_private is NULL there.
 * With either, the guest sends a module's digest and vslop signs it
 * (sign_sha256; ctl/sign_svc.h, the HCS engine's signing service): the
 * HCS engine no longer hands the "file" key to the guest. It takes the
 * "file" key a VM already has, else "tpm" when the host has a TPM, else
 * a new "file" key.
 *
 * Threads: providers are registered at start, before any thread uses
 * sign_key_provider() (the table is then only read). A SignKey is used by
 * one thread at a time.
 */
#ifndef VSLOP_CORE_SIGN_KEY_H
#define VSLOP_CORE_SIGN_KEY_H
#include <stddef.h>
#include <stdint.h>

#define SIGN_KEY_SIG_MAX      512u   /* a signature, bytes (RSA up to 4096 bits) */
#define SIGN_KEY_PROVIDERS_MAX 4

typedef struct SignKey SignKey;

typedef struct {
    /* the certificate (DER X.509, self-signed, codeSigning + the module
     * signing OID); valid until close. 1 = ok */
    int (*cert)(SignKey *k, const uint8_t **der, size_t *n, char *err, size_t errn);
    /* an RSASSA-PKCS1-v1_5 signature (big-endian, as CMS and the kernel
     * take it) over a SHA-256 digest. 1 = *sign bytes in sig */
    int (*sign_sha256)(SignKey *k, const uint8_t digest[32], uint8_t *sig, size_t cap, size_t *sign,
                       char *err, size_t errn);
    /* one line for logs and dialogs: provider, where, the certificate */
    void (*describe)(SignKey *k, char *out, size_t n);
    /* the private key as a PKCS#8 PEM ("-----BEGIN PRIVATE KEY-----") in
     * memory the caller wipes and frees; NULL for providers whose key
     * never leaves (the TPM) */
    int (*export_private)(SignKey *k, char **pem, size_t *n, char *err, size_t errn);
    void (*close)(SignKey *k);
} SignKeyOps;

struct SignKey {
    const SignKeyOps *ops;
};

typedef struct {
    const char *name;                /* "file", "tpm" */
    /* the VM's key: vm_dir its folder, vm_name for the certificate's
     * name; create: make one when the VM has none (else that is an
     * error). 1 = *out */
    int (*open)(const char *vm_dir, const char *vm_name, int create, SignKey **out, char *err, size_t errn);
} SignKeyProvider;

/* 1 = registered; 0 = the table is full or the name is taken */
int sign_key_register(const SignKeyProvider *p);
const SignKeyProvider *sign_key_provider(const char *name);   /* NULL = none by that name */
/* sign_key_provider(provider)->open(...), with a message for an unknown
 * provider */
int sign_key_open(const char *provider, const char *vm_dir, const char *vm_name, int create, SignKey **out,
                  char *err, size_t errn);
#ifdef _WIN32
extern const SignKeyProvider sign_key_file_provider;   /* src/host/sign_key_file_win.c */
extern const SignKeyProvider sign_key_tpm_provider;    /* src/host/sign_key_tpm_win.c */
int sign_key_tpm_available(void);                      /* 1 = the TPM's key provider opens */
#endif
static inline void sign_key_close(SignKey *k) { if (k) k->ops->close(k); }

#endif /* VSLOP_CORE_SIGN_KEY_H */
