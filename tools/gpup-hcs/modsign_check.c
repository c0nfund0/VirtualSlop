/* SPDX-License-Identifier: GPL-3.0-or-later */
/* modsign_check CERT.der SIG.bin > OUT.p7: modsign.h's PKCS#7 from a
 * certificate and a raw RSA signature, for modsign-check.sh (Linux). */
#include <stdio.h>
#include <stdlib.h>
#include "modsign.h"

static unsigned char *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    unsigned char *b = malloc(65536);
    *n = 0;
    if (f && b)
        *n = fread(b, 1, 65536, f);
    if (f)
        fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    size_t cn, sn, n;
    static unsigned char out[MODSIGN_MAX_OUT];
    if (argc != 3)
        return 2;
    unsigned char *cert = slurp(argv[1], &cn), *sig = slurp(argv[2], &sn);
    if (!cert || !sig || !(n = modsign_pkcs7(cert, cn, sig, sn, out, sizeof out)))
        return 1;
    fwrite(out, 1, n, stdout);
    return 0;
}
