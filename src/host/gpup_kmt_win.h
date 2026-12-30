/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * gpup_kmt_win.h - GPU-P's host side on Windows: dev_gpupv.h's GpupHost
 * callbacks as D3DKMT calls on the backing adapter (gpup_kmt_win.c).
 * Used by src/vslop.c and by tools/gpup-relay-control (a host-only test
 * program that links dev_gpupv.c and this file, no partition).
 *
 * Not here: the IoSpace mappings (iospace_map, iospace_map_rw,
 * iospace_unmap). They need a partition; the caller sets them.
 */
#ifndef VSLOP_HOST_GPUP_KMT_WIN_H
#define VSLOP_HOST_GPUP_KMT_WIN_H
#include "core/base.h"
#include "dev/dev_gpupv.h"

/* Enumerate the host's adapters (logged), pick the backing one
 * (VSLOP_GPUP_ADAPTER=HI:LO, else the render adapter with the most
 * dedicated video memory) and fill *out: its description, the GETINTERNAL-
 * ADAPTERINFO values and every D3DKMT callback but the IoSpace ones, plus
 * a vGPU LUID of its own. *by_luid: 1 when VSLOP_GPUP_ADAPTER chose it.
 * Returns 1 picked, 0 no adapter (*out made up), -1 no D3DKMT in gdi32 or
 * the enumeration failed (*out untouched). Call once per process. */
int gpup_kmt_host(GpupHost *out, int *by_luid);
#endif /* VSLOP_HOST_GPUP_KMT_WIN_H */
