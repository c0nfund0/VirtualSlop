/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sign_svc.h - the HCS engine's module signing service: a Linux guest with
 * Secure Boot asks the host to sign a kernel module it built (DKMS: dxgkrnl
 * for the GPU partition) with this VM's module signing key, which stays on
 * the host (core/sign_key.h: in the host's TPM, or the "file" key), and
 * fetches that key's certificate (the one in its MokList). Portable: the
 * Windows listener is src/host/sign_hvsock_win.c (a Hyper-V socket bound
 * to the VM, port SGN_PORT), tests serve it over TCP.
 *
 * Wire format: the guest agent protocol's framing (ctl/agent_proto.h:
 * 8-byte header, magic AGP_MAGIC, u16 type, u32 body length,
 * little-endian), its own message types, one connection per request or a
 * few (at most SGN_REQS_PER_CONN):
 *   SGN_SIGN_REQ  guest: u32 id, u32 SGN_ALG_SHA256, 32 bytes digest
 *   SGN_CERT_REQ  guest: u32 id
 *   SGN_ANSWER    host:  u32 id, u16 the request's type, u16 AGP_R_*, then
 *                        the module signature's PKCS#7 (SIGN) or the
 *                        certificate's DER (CERT) when AGP_R_OK
 * The guest is untrusted: a body longer than SGN_REQ_MAX, a bad magic or
 * an unknown type ends the connection (nothing is read past the header);
 * a request of the wrong length is answered AGP_R_BAD. What is signed is
 * whatever digest the guest sends: any process in that guest can obtain a
 * signature, which only that VM's MokList trusts and only its root can
 * use (loading a module); SECURITY.md "The HCS engine".
 *
 * Threads: none of its own; sgn_serve() runs on the caller's (the
 * listener's) thread, never under the device lock.
 */
#ifndef VSLOP_CTL_SIGN_SVC_H
#define VSLOP_CTL_SIGN_SVC_H
#include <stddef.h>
#include <stdint.h>
#include "core/modsign.h"

#define SGN_PORT          50127u     /* core/hcs_doc.h HCS_PORT_SIGN */
#define SGN_SIGN_REQ      32u
#define SGN_CERT_REQ      33u
#define SGN_ANSWER        34u
#define SGN_ALG_SHA256    1u
#define SGN_REQ_MAX       64u        /* a request's body, bytes */
#define SGN_REQS_PER_CONN 16u
#define SGN_CERT_MAX      MODSIGN_MAX_OUT
#define SGN_ANSWER_MAX    (8u + 8u + MODSIGN_MAX_OUT)   /* header, fixed part, data */

/* The key, behind two calls (the product wraps a SignKey, tests a stand-in). */
typedef struct {
    /* the certificate (DER); 1 = ok */
    int (*cert)(void *ctx, const uint8_t **der, size_t *n);
    /* RSASSA-PKCS1-v1_5 over a SHA-256 digest, big-endian; 1 = *n bytes */
    int (*sign)(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t cap, size_t *n);
    void *ctx;
} SgnSigner;

/* One request (type, body) into its whole answer message in out (cap >=
 * SGN_ANSWER_MAX): returns the answer's length, 0 = the request ends the
 * connection (an unknown type). */
size_t sgn_answer(const SgnSigner *s, uint16_t type, const uint8_t *b, uint32_t n, uint8_t *out, size_t cap);

/* The transport: read exactly n bytes / write all n bytes, 1 = ok (a
 * timeout is the transport's: it fails the read). */
typedef struct {
    int (*read)(void *io, void *p, size_t n);
    int (*write)(void *io, const void *p, size_t n);
    void *io;
} SgnIo;

/* Serves one connection until it closes, breaks the format or has made
 * SGN_REQS_PER_CONN requests. Returns the requests answered. */
int sgn_serve(const SgnIo *io, const SgnSigner *s);

#endif /* VSLOP_CTL_SIGN_SVC_H */
