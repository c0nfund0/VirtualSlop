/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sign_svc.c - see sign_svc.h: the module signing service's requests. */
#include "ctl/sign_svc.h"
#include <string.h>
#include "ctl/agent_proto.h"

static size_t sgn_put(uint8_t *out, uint32_t id, uint16_t req, uint16_t st, const uint8_t *data, size_t dn)
{
    agp_put_hdr(out, SGN_ANSWER, (uint32_t)(8u + dn));
    agp_p32(out + 8, id);
    agp_p16(out + 12, req);
    agp_p16(out + 14, st);
    if (dn && data != out + 16) memcpy(out + 16, data, dn);   /* the PKCS#7 is laid out in place */
    return 16u + dn;
}

size_t sgn_answer(const SgnSigner *s, uint16_t type, const uint8_t *b, uint32_t n, uint8_t *out, size_t cap)
{
    if (cap < SGN_ANSWER_MAX) return 0;
    if (type != SGN_SIGN_REQ && type != SGN_CERT_REQ) return 0;
    if (n < 4) return sgn_put(out, 0, type, AGP_R_BAD, NULL, 0);
    uint32_t id = agp_g32(b);
    const uint8_t *der = NULL;
    size_t dern = 0;
    if (type == SGN_CERT_REQ) {
        if (n != 4) return sgn_put(out, id, type, AGP_R_BAD, NULL, 0);
        if (!s || !s->cert || !s->cert(s->ctx, &der, &dern) || !der || !dern || dern > SGN_CERT_MAX)
            return sgn_put(out, id, type, AGP_R_FAILED, NULL, 0);
        return sgn_put(out, id, type, AGP_R_OK, der, dern);
    }
    if (n != 8u + MODSIGN_SHA256_LEN) return sgn_put(out, id, type, AGP_R_BAD, NULL, 0);
    if (agp_g32(b + 4) != SGN_ALG_SHA256) return sgn_put(out, id, type, AGP_R_UNKNOWN, NULL, 0);
    uint8_t sig[MODSIGN_MAX_SIG];
    size_t sn = 0, pn;
    if (!s || !s->cert || !s->sign || !s->cert(s->ctx, &der, &dern) || !s->sign(s->ctx, b + 8, sig, sizeof sig, &sn) ||
        !sn || sn > sizeof sig || !(pn = modsign_pkcs7(der, dern, sig, sn, out + 16, MODSIGN_MAX_OUT)))
        return sgn_put(out, id, type, AGP_R_FAILED, NULL, 0);
    return sgn_put(out, id, type, AGP_R_OK, out + 16, pn);
}

int sgn_serve(const SgnIo *io, const SgnSigner *s)
{
    static uint8_t ans[SGN_ANSWER_MAX];   /* one connection at a time (the listener's thread) */
    int done = 0;
    while (done < (int)SGN_REQS_PER_CONN) {
        uint8_t h[AGP_HDR], body[SGN_REQ_MAX];
        if (!io->read(io->io, h, sizeof h)) break;
        uint16_t type = agp_g16(h + 2);
        uint32_t len = agp_g32(h + 4);
        if (agp_g16(h) != AGP_MAGIC || len > SGN_REQ_MAX || (type != SGN_SIGN_REQ && type != SGN_CERT_REQ)) break;
        if (len && !io->read(io->io, body, len)) break;
        size_t an = sgn_answer(s, type, body, len, ans, sizeof ans);
        if (!an || !io->write(io->io, ans, an)) break;
        done++;
    }
    return done;
}
