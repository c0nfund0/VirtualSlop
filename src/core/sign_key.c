/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sign_key.c - see sign_key.h: the providers' table. */
#include "core/sign_key.h"
#include <stdio.h>
#include <string.h>

/* written by sign_key_register() at start only (sign_key.h "Threads") */
static const SignKeyProvider *sk_providers[SIGN_KEY_PROVIDERS_MAX];

int sign_key_register(const SignKeyProvider *p)
{
    if (!p || !p->name || !p->open || sign_key_provider(p->name)) return 0;
    for (int i = 0; i < SIGN_KEY_PROVIDERS_MAX; i++)
        if (!sk_providers[i]) { sk_providers[i] = p; return 1; }
    return 0;
}

const SignKeyProvider *sign_key_provider(const char *name)
{
    for (int i = 0; name && i < SIGN_KEY_PROVIDERS_MAX; i++)
        if (sk_providers[i] && !strcmp(sk_providers[i]->name, name)) return sk_providers[i];
    return NULL;
}

int sign_key_open(const char *provider, const char *vm_dir, const char *vm_name, int create, SignKey **out,
                  char *err, size_t errn)
{
    const SignKeyProvider *p = sign_key_provider(provider);
    *out = NULL;
    if (!p) {
        snprintf(err, errn, "no module signing key provider \"%.32s\" in this build", provider ? provider : "");
        return 0;
    }
    return p->open(vm_dir, vm_name, create, out, err, errn);
}
