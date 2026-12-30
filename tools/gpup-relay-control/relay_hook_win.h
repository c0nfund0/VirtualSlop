/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * relay_hook_win.h - test1-relay-control's interception (Windows): the
 * D3DKMT calls this process's other modules import (d3d11, dxgi, the
 * user-mode driver) patched in their import tables, and those of the
 * selected groups routed through vslop's relay (relay_seam.h); the rest
 * passed straight to gdi32.
 *
 * Groups, in order; selecting one selects every group before it too
 * (cumulative: a device made outside the relay cannot be named to it):
 *   1 adapter   QueryAdapterInfo (the types the vGPU channel answers),
 *               adapter-level escapes
 *   2 device    CreateDevice, DestroyDevice, CreateContextVirtual,
 *               DestroyContext, SetContextSchedulingPriority, escapes on
 *               a device or context
 *   3 alloc     paging queues, CreateAllocation(2) (v1 sent as v2), DestroyAllocation(2),
 *               GPU VA map/reserve/free, MakeResident, Evict, Lock2, Unlock2
 *   4 sync      CreateSynchronizationObject(2) (v1 as v2), DestroySynchronizationObject,
 *               CPU and GPU waits and signals
 *   5 submit    SubmitCommand
 * Calls with no command in the relay (adapter enumeration and opening,
 * legacy contexts, hardware queues...) always pass straight through; the
 * ones that touch a relayed object are logged as COVERAGE.
 */
#ifndef GPUP_RELAY_HOOK_WIN_H
#define GPUP_RELAY_HOOK_WIN_H
#include <stdio.h>
#include <stdint.h>

enum { RG_NONE = 0, RG_ADAPTER, RG_DEVICE, RG_ALLOC, RG_SYNC, RG_SUBMIT, RG_COUNT };
extern const char *const rh_group_names[RG_COUNT];

/* Start: the relay on the adapter with this LUID (its own D3DKMT calls
 * from src/host/gpup_kmt_win.c), then the import tables patched. level:
 * the last group relayed (RG_NONE: the relay not started, every call
 * passes through, logged: the hooks alone).
 * 0: started; -1: err says why (nothing patched). */
/* Before rh_start. escpid: 1 keeps ESCPID's process-id rewrite on (run 1;
 * relay_seam.h rs_set_escpid). qai_pass: QueryAdapterInfo types, comma
 * separated, passed to the host directly even when adapter is relayed. */
void rh_options(int escpid, const char *qai_pass);
int rh_start(uint32_t luid_hi, uint32_t luid_lo, int level, FILE *log, char *err, size_t errn);
void rh_rescan(void);   /* patch modules loaded since (also done after each LoadLibrary*) */
void rh_stop(void);     /* the poll thread ends; the patches stay (the process is ending) */
/* The end of the run: per group, the calls relayed and passed, the first
 * relayed call refused; the submissions and their statuses. Returns the
 * first group with a refused relayed call (RG_NONE: none). */
int rh_summary(FILE *out);
unsigned rh_submissions(void);   /* SubmitCommand calls seen (relayed or not) */
#endif /* GPUP_RELAY_HOOK_WIN_H */
