/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vgpu_replay.h - what a live snapshot needs of a 3D context's virgl
 * command stream (docs/GPU3D_SNAPSHOTS.md "Recording"): per context, the
 * commands whose effect lasts - its sub-contexts, the objects it made
 * (CREATE_OBJECT) and the latest value of each piece of bound state - so a
 * snapshot load can make the same host state again by submitting them
 * (record and replay). No host calls: dev_virtio_gpu.c feeds it every
 * SUBMIT_3D the renderer accepted and asks it for the replay stream.
 *
 * The stream is guest data (or, on load, file data): every command header
 * is bounded by the buffer it is in, as virglrenderer's vrend_decode.c
 * bounds it (a command running past the end ends the walk there, as it
 * ends vrend's), and what is kept is bounded - VGPU_RP_BYTES over all
 * contexts, VGPU_RP_ENTRIES kept commands and VGPU_RP_SUBS sub-contexts
 * per context. Passing a bound, or a command that cannot be replayed
 * (video, blob resources, an unknown one), marks that context not
 * replayable and frees its record: the snapshot is refused (with why),
 * never the guest.
 *
 * Replay order: the kept commands in the order they were last sent. A
 * state command replaces only an earlier one with the same key - the
 * command and what selects the slots it sets (shader stage, start slot,
 * count, index, tweak id) - so the slots the dropped one set are all set
 * again later, and replaying the rest in order gives the full history's
 * state. A destroyed object goes, and kept state naming it gets 0 there;
 * so does kept state naming a resource the guest freed or detached from
 * the context. An object made on such a resource cannot be made again:
 * vrp_ok() refuses until the guest destroys it.
 */
#ifndef VSLOP_DEV_VGPU_REPLAY_H
#define VSLOP_DEV_VGPU_REPLAY_H
#include "core/base.h"

#define VGPU_RP_BYTES   (64u << 20)   /* kept command bytes, all contexts together */
#define VGPU_RP_ENTRIES 65536u        /* kept commands (objects, state) per context */
#define VGPU_RP_SUBS    64u           /* live sub-contexts (the guest's GL contexts) per context */

typedef struct VgpuRp VgpuRp;

VgpuRp *vrp_new(void);                 /* NULL: out of memory */
void vrp_free(VgpuRp *r);
/* n words the renderer accepted (SUBMIT_3D answered 0), in the guest's order */
void vrp_record(VgpuRp *r, const uint32_t *w, uint32_t n);
/* not replayable from now on (why: what happened, for the refusal) */
void vrp_broken(VgpuRp *r, const char *why);
/* resource res left this context (freed by the guest or detached) */
void vrp_res_gone(VgpuRp *r, uint32_t res);
/* 1 = replayable; 0 = why says why */
int vrp_ok(const VgpuRp *r, char *why, size_t n);
/* each resource id the kept commands name, to fn (0 from fn stops: returns 0) */
int vrp_res_refs(const VgpuRp *r, int (*fn)(void *arg, uint32_t res), void *arg);
/* the replay stream, malloc'd (*bytes its length, a multiple of 4); NULL: out of memory */
uint32_t *vrp_stream(const VgpuRp *r, uint32_t *bytes);
/* a replay stream from a file: 1 = whole commands, each one a replay may
 * hold (sub-contexts, objects, bound state, running queries) */
int vrp_stream_check(const uint8_t *p, uint64_t bytes);
uint64_t vrp_total(void);              /* kept bytes, all contexts */

#endif /* VSLOP_DEV_VGPU_REPLAY_H */
