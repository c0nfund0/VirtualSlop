/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_gpu.h - the virtio GPU, 2D only (-vga virtio). Written from the
 * OASIS virtio 1.2 specification, section 5.7 (GPU device); no code from
 * other emulators. Included by vslop_core.h after dev_virtio.h.
 *
 * What the guest sees: QEMU's "virtio-vga". The std-VGA at 00:02.0
 * (dev_vga.h) keeps everything it has - BAR0 framebuffer, BAR2 registers,
 * the VGA and DISPI ports, so the built-in BIOS, text mode and the firmware
 * (OVMF's QemuVideoDxe lists 1AF4:1050 as "QEMU VirtIO VGA") work as
 * before - but its IDs become 1AF4:1050 revision 1, subsystem 1AF4:1100,
 * and the virtio registers (dev_virtio.h's layout) and MSI-X sit in BAR4.
 * One device, so a guest has one display: Linux's virtio_gpu driver binds
 * it as a VGA-class device and takes the firmware framebuffer's place;
 * Windows' virtio-win viogpudo matches PCI\VEN_1AF4&DEV_1050. Until a
 * driver runs (DRIVER_OK), the screen is the VGA's; from then on (until
 * the driver resets the device, or the machine resets) it is the
 * scanout's, and black while the driver has none (QEMU's virtio-vga does
 * the same): never the VGA's old picture, which looked like a frozen
 * guest (2026-12-19: Ubuntu on WHP "stuck" on the GRUB picture after its
 * screen blanked).
 *
 * Why a guest gets something from it (ROADMAP Stage D): the driver tells
 * the device which rectangle changed (RESOURCE_FLUSH), so the window can
 * repaint exactly then (display_frame()/display_take_dirty()), and the
 * mouse pointer is a separate image (the cursor queue), drawn on top by
 * vslop, so moving it needs no redraw by the guest.
 *
 * Implemented: GET_DISPLAY_INFO (one scanout, 1280x800 until the window
 * or the control port asks for another size), RESOURCE_CREATE_2D
 * (the eight 32-bit formats), RESOURCE_UNREF, RESOURCE_ATTACH_BACKING /
 * DETACH_BACKING, SET_SCANOUT, TRANSFER_TO_HOST_2D, RESOURCE_FLUSH,
 * UPDATE_CURSOR, MOVE_CURSOR, GET_EDID (feature EDID, 2026-12-18).
 * 3D (-gpu3d on; OpenGL since 0.4.3): GET_CAPSET_INFO / GET_CAPSET (VIRGL,
 * VIRGL2), CTX_CREATE / DESTROY, CTX_ATTACH/DETACH_RESOURCE,
 * RESOURCE_CREATE_3D (textures and buffers), ATTACH/DETACH_BACKING of a 3D
 * resource (handed to the renderer), TRANSFER_TO_HOST_3D / FROM_HOST_3D
 * (and TRANSFER_TO_HOST_2D on a 3D resource), SUBMIT_3D, and SET_SCANOUT /
 * RESOURCE_FLUSH on a 3D 2D-texture (read back to the screen through the
 * backend's read_rect). The rendering itself is the platform's backend
 * (src/host/host_gpu3d.h): virglrenderer on the host's OpenGL, what Mesa's
 * virgl driver in a Linux guest speaks; with no backend registered the
 * feature bit stays off and every 3D command is refused.
 * Blobs and context types (-gpu3d venus, experimental, 0.7.0; the
 * groundwork for Vulkan through Venus): features RESOURCE_BLOB and
 * CONTEXT_INIT, RESOURCE_CREATE_BLOB (guest, host3d and host3d-guest
 * memory), RESOURCE_MAP_BLOB / UNMAP_BLOB, SET_SCANOUT_BLOB (plane 0 of a
 * 32-bit format), CTX_CREATE with a capset id (the backend's: Venus where
 * virglrenderer has it), fences per context and ring (an answer held until
 * the renderer retires that context fence), and the host-visible memory
 * region: shared memory region VIRTIO_GPU_SHM_ID_HOST_VISIBLE, a 64-bit
 * prefetchable BAR4 (the virtio registers move to a 32-bit BAR3 then).
 * MAP_BLOB puts the renderer's host mapping of the blob into it through
 * hv_map_ram() (KVM: a memslot over the pointer; WHP: WHvMapGpaRange),
 * UNMAP_BLOB, UNREF, a device reset and a moved BAR take it out before the
 * renderer may free it. Not offered: RESOURCE_UUID (Venus does not use
 * it), cross-domain, the other capsets (gfxstream, DRM native contexts).
 * Without -gpu3d venus nothing here exists: the PCI layout, features and
 * snapshots are as before.
 *
 * The EDID (vgpu_edid()) has one mode, the display size, as its preferred
 * detailed timing, and nothing else. Without an EDID Linux offers its own
 * list of standard modes besides the preferred one, and on WHP (Ubuntu
 * 24.04 live, Xorg's modesetting under GNOME) asking for a size that is
 * also in that list (1280x720, 1280x800) left GNOME at 1920x1080 instead;
 * with a single mode there is nothing else to pick.
 *
 * The display follows the window (ROADMAP Stage D, 2026-12-18):
 * vgpu_request_size() changes what GET_DISPLAY_INFO reports and, if a
 * driver runs, sets VIRTIO_GPU_EVENT_DISPLAY in events_read and raises the
 * configuration interrupt; the driver then asks again and offers the new
 * size as its preferred mode (Linux's virtio_gpu; GNOME switches to it).
 * Whether a guest switches is up to the guest; if it does not, the window
 * shows the picture scaled. The size asked for is kept across device and
 * machine resets, so a driver that starts later finds it.
 * vgpu_host_pointer(): while the window feeds the USB tablet, the cursor
 * image is drawn where the host's pointer is now, not where the guest last
 * put it (MOVE_CURSOR comes a frame or more later).
 *
 * Security (every field comes from the guest):
 *  - requests are read with vio_read() into a fixed local buffer; a request
 *    shorter than its command is refused (ERR_UNSPEC);
 *  - resource ids are looked up, never used as indexes; at most
 *    VGPU_MAX_RES resources, each at most VGPU_MAX_DIM a side; their host
 *    memory (pixels and backing lists) counts against VGPU_MEM_BUDGET, and
 *    a create that would pass it gets ERR_OUT_OF_MEMORY;
 *  - rectangles are checked against the resource in 64-bit arithmetic
 *    (x + width <= resource width ...), so no sum can wrap;
 *  - a backing list has at most VGPU_MAX_ENTRIES entries, each checked to
 *    lie in guest RAM when attached and again (gpa_ptr()) at every copy;
 *    a transfer's source range must lie within the backing's total length;
 *  - 2D: the guest's pages are only read, never kept as host pointers (the
 *    guest can re-point its backing between commands); 3D is the one
 *    exception, below;
 *  - per doorbell at most VGPU_KICK_BYTES of work (bytes copied, the
 *    request's length and VGPU_CMD_COST per command) and one queue's
 *    worth of commands (AUD-05): a batch that passes it stops after the
 *    command that did, and vgpu_poll() (machine_poll(), CPU 0 kicked to
 *    it) carries on. One TRANSFER_TO_HOST_2D is not split: it copies at
 *    most one resource, at most VGPU_MEM_BUDGET;
 *  - 3D (-gpu3d): every 3D command is refused unless a host backend is
 *    registered; context/resource ids are looked up, never used as
 *    indexes; dims are clamped to VGPU_MAX_DIM and boxes checked in 64-bit
 *    against the resource (and the mip level against last_level); one
 *    SUBMIT_3D copies at most VGPU_SUBMIT_MAX bytes (whole 32-bit words)
 *    once into a host buffer before the backend sees it, one 3D
 *    RESOURCE_FLUSH reads at most VGPU_FLUSH3D_MAX bytes, the capset blob
 *    at most VGPU_CAPSET_MAX; the context's debug name is copied into a
 *    fixed NUL-terminated buffer; 3D resources reserve at most
 *    VGPU_MEM3D_BUDGET (a buffer at most VGPU_BUF3D_MAX bytes);
 *  - 3D backing (the exception): a 3D resource's backing is handed to the
 *    renderer as host pointers into guest RAM - each range checked with
 *    gpa_ptr() at attach, RAM being one allocation that never moves for
 *    the life of the process - because Mesa's uploads (COPY_TRANSFER3D in
 *    the command stream) read it in place. The renderer bounds every
 *    access by those ranges and treats the bytes as pixels/vertices only;
 *    the pointers are dropped (backend res_detach) on DETACH_BACKING,
 *    UNREF, a device reset and a snapshot load, before the guest can reuse
 *    them.
 *  - blobs (-gpu3d venus): a blob counts as a resource (VGPU_MAX_RES); a
 *    host3d blob's size against VGPU_MEM3D_BUDGET; a guest blob's entries
 *    are checked as ATTACH_BACKING's and handed to the renderer the same
 *    way (the 3D backing exception); MAP_BLOB's offset is page-aligned and
 *    offset + size (64-bit, checked) inside the region, never overlapping
 *    another mapping; at most HV_MAP_BLOBS mappings at once; a resource is
 *    mapped once; the host pointer is the renderer's (never a guest
 *    address) and lives until the resource is gone. If the hypervisor will
 *    not let go of a mapping, the resource's host memory is kept (leaked,
 *    counted in stat) rather than freed under the guest. Snapshots are
 *    refused while a blob or a context with a context type exists.
 *  - live snapshots with 3D state (VGP1, docs/GPU3D_SNAPSHOTS.md): each
 *    context's command stream is recorded (dev/vgpu_replay.c: bounded per
 *    context and in all, VGPU_RP_BYTES), resources are read back through
 *    the backend's res_io (at most VGPU_SNAP3D_MAX); a load checks the
 *    whole section first (the same bounds as the guest's own commands,
 *    vrp_stream_check() on every stream), then makes it all again. What
 *    cannot be replayed refuses the snapshot (vgpu_snap_ok() says which).
 * VSLOP_DEBUG=vgpu (or `debug vgpu` on the control port while it runs):
 * one line on stderr for every control-queue command - its type, the
 * resource, scanout and context ids, rectangle, fence id - and its answer,
 * every held fenced answer when it goes back, UPDATE_CURSOR (MOVE_CURSOR
 * only counted), display-change events, events_clear, resets and batches
 * cut short by the budget. Numbers only, never the guest's strings; at
 * most VGPU_TRACE_MAX lines a run. The control port's `stat` also says
 * what waits in each queue (popped or not), the fenced answers held, and
 * whether an interrupt waits behind a masked MSI-X vector.
 * Threads: commands run on a vCPU thread under LOCK(); the windows and
 * screenshots draw through vgpu_render(), which takes LOCK() itself (both
 * platforms' locks are recursive), so a resource cannot be freed under it.
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_GPU_H
#define VSLOP_DEV_DEV_VIRTIO_GPU_H
#include "core/base.h"
#include "dev/dev_virtio.h"
#include "core/snap_fmt.h"
#include "host/host_gpu3d.h"
#define VGPU_MAX_RES      1024u
#define VGPU_MAX_DIM      16384u
#define VGPU_MEM_BUDGET   (256ull << 20)
#define VGPU_CURSOR       64
#define VGPU_QSIZE        256            /* the control queue's size (and the most answers held) */
#define VGPU_KICK_BYTES   (32u << 20)   /* work per doorbell (AUD-05); the rest from vgpu_poll() */
#define VGPU_MAX_CTX      64u         /* 3D contexts (-gpu3d) */
#define VGPU_SUBMIT_MAX   (4u << 20)     /* most 3D command-stream bytes in one SUBMIT_3D */
#define VGPU_MEM3D_BUDGET (1ull << 30)   /* host GPU memory the guest's 3D resources may reserve */
#define VGPU_BUF3D_MAX    (256u << 20)   /* the largest 3D buffer resource */
#define VGPU_TARGET_BUFFER 0u            /* gallium's PIPE_BUFFER */
#define VGPU_TARGET_2D     2u            /* PIPE_TEXTURE_2D: the only 3D resource shown on screen */
#define VGPU_BIND_RENDER_TARGET 2u   /* PIPE_BIND_RENDER_TARGET */
#define VGPU_FLAG_Y_0_TOP 1u         /* VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP: rows top-down */
#define VGPU_TARGET_MAX    8u            /* PIPE_TEXTURE_CUBE_ARRAY */
#define VGPU_FLUSH3D_MAX  VGPU_KICK_BYTES /* most pixels flushed to the screen in one RESOURCE_FLUSH */
#define VGPU_CAPSET_MAX   4096u           /* most capset blob bytes answered/reported (VIRGL2: 1408) */
#define VGPU_F_VIRGL      1u              /* VIRTIO_GPU_F_VIRGL: 3D offered */
#define VGPU_F_RESOURCE_BLOB (1ull << 3)  /* VIRTIO_GPU_F_RESOURCE_BLOB (-gpu3d venus) */
#define VGPU_F_CONTEXT_INIT  (1ull << 4)  /* VIRTIO_GPU_F_CONTEXT_INIT (-gpu3d venus) */
#define VGPU_SHM_HOST_VISIBLE 1u          /* VIRTIO_GPU_SHM_ID_HOST_VISIBLE */
#define VGPU_HOSTMEM_DEF  (256ull << 20)  /* the host-visible region's size (-gpu3d venus,hostmem=MB) */
#define VGPU_HOSTMEM_MIN  (64ull << 20)
#define VGPU_HOSTMEM_MAX  (8ull << 30)
#define VGPU_MAP_PAGE     4096u           /* MAP_BLOB offsets and sizes: whole pages */
#define VGPU_RINGS        64u             /* fence rings per context (VIRTGPU_CONTEXT_PARAM_NUM_RINGS' most) */

typedef struct { uint64_t addr, start; uint32_t len; } VgpuSeg;   /* start: offset in the backing */
typedef struct {
    uint32_t id;                   /* 0 = free slot */
    uint32_t fmt, w, h;
    uint8_t ri, gi, bi, ai;        /* byte of R, G, B and alpha in a pixel (ai 4 = none) */
    uint8_t *px;                   /* w * h * 4 bytes, the guest's format (2D), or the scanout staging (3D: R8G8B8A8) */
    VgpuSeg *back;
    uint32_t nback;
    uint64_t back_len;
    uint8_t is3d;                  /* RESOURCE_CREATE_3D: rendered by the host backend, px is the staging buffer */
    uint8_t from2d;                /* is3d, but made by RESOURCE_CREATE_2D (-gpu3d on): a snapshot keeps its pixels */
    uint32_t target;               /* 3D: gallium's pipe_texture_target */
    uint32_t depth, array_size, last_level;   /* 3D dims kept for box/level checks */
    uint64_t est;                  /* 3D: host memory reserved at create (charged to VGPU_MEM_BUDGET) */
    uint32_t fmt3d, bind, flags, samples;   /* 3D: as created (a snapshot makes it again from them) */
    /* RESOURCE_CREATE_BLOB (is3d too, with no dims: the 3D box checks refuse it) */
    uint8_t blob;
    uint8_t stuck;                 /* the hypervisor kept its mapping: the host memory is never freed */
    uint32_t blob_mem, blob_flags;
    uint64_t blob_size;
    void *host;                    /* the renderer's mapping (blob_map), NULL = not mapped on the host */
    uint64_t host_len;
    uint32_t map_info;             /* VIRTIO_GPU_MAP_CACHE_* as the renderer said */
    int map_slot;                  /* its place in vgpu.map[] + 1 (0: not mapped into the region) */
    uint32_t so_stride, so_off;    /* SET_SCANOUT_BLOB: plane 0's stride and offset in the blob */
} VgpuRes;
#ifndef VGPU_DEFAULT
#define VGPU_DEFAULT 1             /* virtio-vga unless -vga std (default since 2026-12-17) */
#endif
extern int g_vga_virtio;
extern int g_gpu3d;                  /* -gpu3d: 1 on (virgl), 2 venus (also blobs and context types); 0 off */
extern uint64_t g_gpu3d_hostmem;     /* -gpu3d venus,hostmem=MB: the host-visible region's bytes */
struct vgpu_state {
    VirtioDev v;
    VgpuRes res[VGPU_MAX_RES];
    uint32_t ctx[VGPU_MAX_CTX];      /* 3D context ids (0 = free slot) */
    struct VgpuRp *rp[VGPU_MAX_CTX]; /* each context's record for a snapshot (dev/vgpu_replay.h); NULL: none */
    char ctx_name[VGPU_MAX_CTX][65]; /* each context's debug name, as created */
    uint8_t ctx_att[VGPU_MAX_CTX][VGPU_MAX_RES / 8];   /* bit = resource slot attached to the context */
    uint8_t ctx_capset[VGPU_MAX_CTX];  /* CTX_CREATE's capset id (CONTEXT_INIT); 0: the default (virgl) */
    /* The host-visible region's mappings (-gpu3d venus): slot i is
     * hv_map_ram() id HV_MAP_BLOB0 + i; res_id 0 = free. Offsets are in
     * the region; the guest-physical place is vgpu.v.shm_at + off. */
    struct { uint32_t res_id; uint64_t off, len; } map[HV_MAP_BLOBS];
    uint32_t map_n;
    uint64_t blobs, maps, unmaps, blob_stuck;   /* stat */
    uint64_t mem_used;
    uint64_t mem3d_used;             /* the 3D resources' reservations (VGPU_MEM3D_BUDGET) */
    VioChain chain;
    uint32_t disp_w, disp_h;        
    uint32_t so_res, so_x, so_y, so_w, so_h;    
    int cur_on;
    uint32_t cur_px[VGPU_CURSOR * VGPU_CURSOR];    
    int32_t cur_x, cur_y, cur_hx, cur_hy;
    int hp_on;                      
    int32_t hp_x, hp_y;
    uint64_t size_events;           
    uint64_t cmds, flushes, transfers;
    uint64_t submits;                /* SUBMIT_3D commands */
    uint64_t errors;                /* answers other than OK_* */
    uint32_t last_err_cmd, last_err;
    uint64_t work;                  /* bytes of work in this vgpu_run() */
    uint32_t more;                  /* bit q: queue q has commands left for vgpu_poll() */
    uint64_t pauses;                /* batches cut short by the budget */
    /* Queued 3D streams (Gpu3dBackend.submit_async): the last one's job
     * number, and the fenced answers held until the renderer has run what
     * came before them (a ring, in the order they came; vgpu_poll() hands
     * them back). 0 / none without a queueing backend. */
    uint32_t async_last;
    uint32_t held_at, held_n;
    /* kind: VGPU_HELD_JOB waits for job; VGPU_HELD_CFENCE for the
     * renderer to retire context fence (ctx, ring, fence); VGPU_HELD_DONE
     * goes back at once (its context is gone) */
    struct { uint16_t head; uint8_t kind, ring; uint32_t len, job, ctx; uint64_t fence; } held[VGPU_QSIZE];
    uint64_t held_total;            /* fenced answers that were held */
    /* Screen read-backs queued by RESOURCE_FLUSH (read_rect_async), in
     * order: the pixels go to the resource's staging buffer and the screen
     * when the job has run (vgpu_poll()). res_id 0: the resource is gone. */
    struct { uint32_t job, res_id, x, y, w, h; uint8_t *buf; uint64_t t; } pf[8];
    uint32_t pf_n;
    /* A SET_SCANOUT to a 3D resource while read-backs are queued: the
     * window goes on showing the old one until the new one's first
     * read-back has arrived (else it shows that buffer's pixels from frames
     * before: the old text, then the new - ghosting). so_* change then. */
    struct { uint32_t res, x, y, w, h; uint64_t t; } so_next;
    /* VSLOP_DEBUG=gpuflush: queued read-backs, their delay to the window
     * (ns), switches held, switches by the fallback */
    uint64_t fl_n, fl_ns, fl_max, so_held, so_late;
    uint64_t xfer_async;             /* gpuflush: transfers queued (fenced ones) */
    uint64_t bk_n, bk_ns, bk_max;    /* gpuflush: held answers' way back from their job's end (ns) */
    uint64_t moves;                  /* MOVE_CURSOR commands (VSLOP_DEBUG=vgpu logs the others) */
    uint64_t last_fence;             /* the last fence answered (stat) */
};
extern struct vgpu_state vgpu;
int vgpu_format(uint32_t fmt, VgpuRes *r);
void vgpu_free(VgpuRes *r);
void vgpu_refresh_3d(void);          /* feature bit + num_capsets from g_gpu3d and gpu3d_backend */
int  vgpu_3d_active(void);            /* a 3D context or resource exists */
/* 1 = the device's state can go into a snapshot; 0 = why says why and what to do */
int  vgpu_snap_ok(char *why, size_t n);

enum { VGPU_REQ_NONE, VGPU_REQ_SAME, VGPU_REQ_SENT, VGPU_REQ_KEPT };
void vgpu_poll(void);
/* Every queued 3D stream run and every held answer handed back: before a
 * snapshot is checked (its RAM must have them). Takes LOCK(). */
void vgpu_settle(void);
int vgpu_request_size(int64_t w, int64_t h, uint32_t *ow, uint32_t *oh);
void vgpu_host_pointer(int on, int x, int y);
void vgpu_stat(char *s, size_t n);
void virtio_gpu_register(void);
void snap_save_vgpu(SnapBuf *out);
int snap_load_vgpu(SnapRd *r, int apply);
int snap_load_vgpu1(SnapRd *r, int apply);   /* SNAP_T_VGP1: with 3D state (docs/GPU3D_SNAPSHOTS.md) */
void snap_save_none(SnapBuf *out);           /* VGP1's table entry: snap_save_vgpu() writes whichever applies */
#define VGPU_SNAP3D_MAX   (768ull << 20)  /* most 3D resource contents one snapshot holds (SNAP_DEV_BYTES_MAX is 1 GB) */

#endif /* VSLOP_DEV_DEV_VIRTIO_GPU_H */
