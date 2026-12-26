# Snapshots with the 3D GPU on (`-gpu3d on`)

Owner's finding on 0.4.3 (docs/ROADMAP_1.0.md "0.5.0", item 1): a live
snapshot of a guest that uses 3D (GNOME on Ubuntu 22.04 through Mesa's
virgl driver) is refused, because the host GPU's state is not saved. This
is the design for saving and loading that state, the options weighed
against it, and what is built (the last section: record and replay, 0.6.0).

## What has to survive

With `-gpu3d on` the guest's OpenGL runs in virglrenderer (vrend) on the
host's GPU (src/host/host_gpu3d.c). Guest RAM, the virtqueues and the
device's own tables (dev_virtio_gpu.c: resources, backing lists, contexts,
scanout, cursor) are already in a snapshot. What lives only on the host:

1. **Resources' contents.** Every 3D resource (textures, render targets,
   vertex/index/constant buffers) is a GL object; its pixels and bytes are
   in GPU memory, not in the guest's backing. The backing is a staging
   area the guest copies through (TRANSFER_TO/FROM_HOST_3D,
   COPY_TRANSFER3D); what is drawn on the GPU is never in it.
2. **Contexts and their objects.** Each guest context (VIRGL CTX_CREATE)
   holds sub-contexts (one per guest GL context), and in each, objects the
   guest made with `CREATE_OBJECT` - shaders, blend / rasterizer /
   depth-stencil-alpha states, vertex elements, sampler states, sampler
   views, surfaces, queries, stream-out targets - under handles the guest
   chose, which it keeps using.
3. **Bound state.** What each sub-context has bound or set: the objects
   bound (`BIND_OBJECT`, `BIND_SHADER`, sampler states and views), the
   framebuffer, viewports, scissors, vertex and index buffers, constant and
   uniform buffers, shader buffers and images, stencil ref, blend colour,
   clip planes, sample mask, render condition, stream-out targets, tweaks.
   Mesa's virgl driver keeps its own copy of this and sends only changes,
   so after a load the host must hold exactly what the guest believes it
   set.

Neither the guest's kernel driver (virtio_gpu) nor Mesa's virgl driver
knows any of this can be lost.

## Options weighed

**A. Tell the guest the GPU was reset or its contexts lost.** The virtio
GPU specification has no event for a lost context or a device reset the
driver survives: Linux's virtio_gpu driver handles neither (a device reset
under a running driver leaves it waiting for answers that never come), and
Mesa's virgl driver reports no GL robustness resets, so GNOME's compositor
(mutter) would keep drawing into contexts the host no longer has: every
submit refused, a black or frozen desktop, until a reboot. Not workable
without changing the guest.

**B. Allow a snapshot only when no 3D context is live.** This is what 0.4.3
does (a 2D-only guest - a console, a Windows guest - can be saved with 3D
on). A desktop always holds a context, so it does not answer the finding.
It stays as the behaviour for a guest that never used 3D.

**C. Restart the guest's desktop after a load** (through the guest agent).
Loses the user's session: not a snapshot.

**D. Record and replay (chosen; the roadmap's design).** The device sees
every command the guest sends, after the renderer has accepted it. It
keeps, per context, the commands whose effect lasts - object creations and
the latest value of each piece of bound state - and drops what is spent
(draws, clears, copies, transfers, query reads). At save, every 3D
resource's contents are read back through virglrenderer. At load, the
contexts and resources are made again with the guest's own ids, the
contents uploaded, and each context's kept commands replayed, so the host
holds what the guest believes. Whatever the device cannot replay exactly
is refused at save, with what to do.

D is chosen because it is the only option that keeps a running desktop
running, and because it needs nothing from the guest. Its costs: a
parser of the virgl stream in the device (guest data: bounded, fail
closed), memory for the kept commands (bounded), and the time to read the
resources back at save (seconds for a desktop's few hundred MB).

## Design

### Recording (src/dev/vgpu_replay.c)

A module with no host calls, called by dev_virtio_gpu.c for every
`SUBMIT_3D` the renderer accepted (the renderer answers 0 only when every
command in the buffer ran without a context error: vrend_decode.c stops
and fails at the first). With a backend that queues the streams
(`submit_async`, the default), a stream is recorded when it is queued and
the renderer's answer comes later: a refusal then breaks that context's
record (`vgpu_async_check()`), so a snapshot of it is refused, as it is
for a refusal seen at once. `vgpu_settle()` waits for every queued stream
before a snapshot is saved. It walks the same command headers vrend walks
(`len << 16 | obj_type << 8 | cmd`; a command running past the buffer is
where vrend stops too) and per command:

| Commands | Kept as |
|---|---|
| `CREATE_SUB_CTX`, `DESTROY_SUB_CTX`, `SET_SUB_CTX` | the set of live sub-contexts and the current one |
| `CREATE_OBJECT` | the object, keyed by its handle in its sub-context; a shader's continuation packets (`VIRGL_OBJ_SHADER_OFFSET_CONT`) appended to it |
| `DESTROY_OBJECT` | the object dropped; kept state naming its handle gets 0 there (unbound) |
| `BIND_OBJECT`, `BIND_SHADER`, `SET_*` state | the latest command per key, the key being the command and what selects the slots it sets (shader stage, start slot, count, index, tweak id) |
| `BEGIN_QUERY` / `END_QUERY` | the set of queries running |
| draws, clears, blits, copies, transfers, inline writes, query results, barriers, compute, markers, memory info, `LINK_SHADER` (a hint) | nothing |
| video, `PIPE_RESOURCE_CREATE/SET_TYPE`, anything unknown | the context marked not replayable, with the command named |

Replaying the kept state commands in the order they were last sent gives
the same bound state as the full history: each one sets exactly the slots
its key names, so a later command with the same key overwrote all of an
earlier one's effect, and commands with different keys are replayed in
their original relative order.

Resources: when the guest unreferences a resource or detaches it from a
context, kept state naming it gets 0 there. An object whose creation names
a resource that is gone (the guest freed the resource before the object;
Mesa frees in that order only for a moment) cannot be made again: a save
then is refused ("a moment later").

Bounds (guest-driven, docs/CODING.md 2.3-2.5): at most `VGPU_RP_BYTES`
(64 MB) of kept commands over all contexts, `VGPU_RP_ENTRIES` entries and
`VGPU_RP_SUBS` live sub-contexts per context. Passing a bound marks the
context not replayable (and frees its record); it never stops the guest.
The walk itself is bounded by the submit (at most `VGPU_SUBMIT_MAX`, every
command at least one word). Cost per submit: a hash lookup per state
command and a copy of its words, in place when the size is unchanged.

### Saving (section `VGP1`)

`snap_dev_check()` refuses while any context is marked not replayable
(naming the command or bound), or an object names a gone resource, or a
resource has a format the device cannot size (planar video formats).
Otherwise the virtio-gpu section is written under the new tag `VGP1`
(only when a 3D context or 3D resource exists; a 2D-only machine writes
`VGP0` exactly as before, which every vslop since 0.2 loads). An older
vslop does not know `VGP1`: its required `VGP0` is missing and it refuses
the file ("incomplete"), which is the refusal VM_FORMAT.md's "Stable since
0.4" asks for.

`VGP1` = u32 layout version (1), then `VGP0`'s body (the transport, the
display, the cursor, and the resources made as 2D), then:
- every 3D resource: slot, id, target, format, bind, width, height,
  depth, array size, last level, samples, flags, its backing list, and its
  contents - each level, each layer or slice, read back through
  virglrenderer (`virgl_renderer_transfer_read_iov` into a host buffer,
  tightly packed rows, the size computed from the format's block size;
  multisampled resources cannot be read back and are saved without
  contents, a marker says so);
- every context: id, debug name, the resources attached to it, and its
  replay stream: the virgl commands that make its sub-contexts, objects,
  bound state and running queries again, already in replay order.

### Loading

The check pass (no changes) parses every length and count against the
same bounds as the guest's commands (`VGPU_MAX_RES`, `VGPU_MAX_DIM`,
`VGPU_MEM3D_BUDGET`, the content sizes recomputed from the format, the
replay stream's size and every command header in it), and refuses a
`VGP1` when this machine has no 3D renderer ("start with -gpu3d on").
The apply pass drops what the renderer holds now, makes every resource
again, attaches its backing (re-checked against guest RAM), uploads the
contents, makes every context, attaches its resources and submits its
replay stream. The replay stream is untrusted file data like the guest's
own stream: it goes through the same renderer entry point, which bounds
and checks every command; at worst a bad stream fails that context. A
renderer refusal at this stage (the host's GPU is not the one the
snapshot was taken on and lacks a format) is logged (`virtio-gpu: snapshot
load: ...`, naming the resource or context id); that context's 3D is then
broken in the guest, the rest of the machine is loaded.

### What a load does not restore

- query results in flight (the guest asks again; running queries are
  started again, so their counts restart);
- stream-out buffer offsets (rare outside GL tests);
- multisampled resources' contents (render targets redrawn every frame);
- the order of GPU work against the host's clock (fences: every command
  finished before the device answered).

## Tests

- `tests/test_virtio_gpu.c` ("-- replay", "-- 3d"): the recorder on
  hostile streams (lengths past the end, unknown and video commands, a
  shader continuation never started, too many objects or sub-contexts, the
  byte bound), the keys (replay order, re-recording a replay changes
  nothing), handle and resource patching, orphans, the save refusals, and
  a `VGP1` round trip through the recording backend (re-saved byte for
  byte), truncated and bit-flipped sections refused.
- Fuzz target `virtio_gpu` (tests/fuzz/fuzz_virtio_gpu.c): ops 12 (save a
  small `VGP1`, check a flipped copy, load the original) and 13 (raw bytes
  as a stream to record, as a replay stream, as a `VGP1` body); seed
  `tests/fuzz/corpus/virtio_gpu/vgp1-roundtrip`.
- `tests/test_gpu3d_snap.sh` (the Linux virglrenderer build, OpenGL 3.3
  through EGL; llvmpipe will do): a real virglrenderer, Mesa's way of
  drawing (tests/virgl_scene.h: TGSI shaders, a texture and sampler, a
  constant, vertex elements and buffer, blend/depth/rasterizer states, a
  framebuffer in a sub-context), a whole-machine snapshot, the state
  changed, loaded: the render target holds the saved picture, and the same
  clear and draw alone draw it again pixel for pixel.
- `tests/test_gpu3d_snap_linux.sh` (KVM, the Alpine ISO): Linux's
  virtio_gpu driver and tests/gpu3d_guest.c, a 3D client through its DRM
  ioctls showing a 1280x800 render target redrawn every 100 ms; snapshot,
  another picture, load: the screen is the saved picture, the guest draws
  on, and with only its per-frame clear changed it draws the same pictures
  as before the snapshot (without the replay the load fails this check).
- By hand (2026-12-23, this design's first runs, Alpine 3.20's Mesa 24.0
  virgl driver in the guest, llvmpipe on the host): kmscube, and Weston 12
  (DRM backend, GL renderer, desktop shell) with weston-simple-egl - each
  snapshotted live, loaded in the same process and in a fresh vslop: the
  desktop and the GL client kept animating.
- On the owner's Windows machine: GNOME with 3D on, snapshot save and
  load, the desktop keeps running (docs/BENCH_REPORTS.md).

## What is built (0.6.0)

Record and replay as designed above:

- src/dev/vgpu_replay.c records every 3D context's stream;
  dev_virtio_gpu.c saves `VGP1` while any 3D context or resource exists
  (else `VGP0` as before) and loads it; the backend reads and writes
  resource contents through an explicit iov (`res_io` in
  host/host_gpu3d.h; virglrenderer's transfer read/write).
- `snapshot check` (control port) and vslop-manager's Snapshots window say
  what stands in the way, from `vgpu_snap_ok()`:
  - "this vslop's renderer cannot save its state": a backend with no
    `res_io`;
  - "the guest's 3D context N cannot be saved: WHY. Try again in a
    moment": WHY names a video codec command, a command the renderer
    refused, `PIPE_RESOURCE_CREATE`, a bound passed (64 MB, 65536 entries,
    64 GL contexts), a shader continued that was never started, or an
    object made on a resource the guest has freed (lasts until the object
    is destroyed);
  - "the guest's 3D context N uses a resource it does not hold": its kept
    state names a resource not attached to it (a moment, as above);
  - "the guest's 3D resource N cannot be saved (WHY)": a 1D array texture,
    a format with no block size here (YUV, ASTC), or more than 768 MB;
  - more than 768 MB of 3D resources in all.
  Each ends with what to do now: shut the guest down and snapshot it
  powered off, or turn 3D off and start the VM again.
- A `VGP1` snapshot loaded where there is no 3D renderer (`-gpu3d off`, no
  OpenGL 3.3) is refused with nothing changed: "start this VM with -gpu3d
  on, on a host that can render it". An older vslop refuses it
  ("incomplete": no `VGP0`). Snapshots without `VGP1` load as before.
- Not restored (see above): queries' counts, stream-out offsets,
  multisampled contents, fences in flight.
