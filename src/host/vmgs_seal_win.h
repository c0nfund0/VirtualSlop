/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmgs_seal_win.h - an HCS VM's guest state file sealed at rest
 * (vmgs_seal_win.c; docs/HCS_ENGINE.md "The virtual TPM"). Windows only.
 */
#ifndef VSLOP_HOST_VMGS_SEAL_WIN_H
#define VSLOP_HOST_VMGS_SEAL_WIN_H
#include <stddef.h>
#include <wchar.h>

/* plain -> sealed (replaced), the data key wrapped by the TPM key
 * "VirtualSlop-VMGS-<name>" (made when missing; name: 1-48 of A-Z a-z 0-9
 * . - _), or by DPAPI without a TPM; read back and decrypted before it
 * returns. 1 = done, how it was wrapped in err; 0 = failed, why in err (the
 * plain file is never touched). */
int vmgs_seal(const wchar_t *plain, const wchar_t *sealed, const wchar_t *name, char *err, size_t errn);
/* sealed -> plain (written to a new name, renamed over it). 1 = done. */
int vmgs_unseal(const wchar_t *sealed, const wchar_t *plain, char *err, size_t errn);

#endif
