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
 * One device: Linux's virtio_gpu driver binds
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
 * Implemented: GET_DISPLAY_INFO (-monitors N scanouts, 1 to 4, each
 * enabled, 1280x800 until its window or the control port asks for another
 * size, reported side by side left to right), RESOURCE_CREATE_2D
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
 * feature bit stays off and every 3D command is refused. No blobs, no
 * CONTEXT_INIT, no UUIDs, no RESOURCE_MAP_BLOB, no cross-domain (so no
 * Venus/Vulkan in the guest).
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
 * Monitors (-monitors N, 0.7): num_scanouts is N; scanout k is monitor
 * k + 1, head k of dev_display.h (its own window on Windows, -vnc
 * ...,monitor=, the control port's monitor=). Each has its own size asked
 * of the guest (vgpu_request_size_head(), the DISPLAY event), scanout and
 * held switch and cursor plane: the cursor image is drawn on each scanout
 * whose plane the guest shows (UPDATE/MOVE_CURSOR's scanout id; hiding
 * one plane leaves the others), or under the host's pointer on the window
 * it is over while any plane shows. The tablet spans all monitors: dev_display.h's
 * layout, the guest's own arrangement when every monitor shows one shared
 * framebuffer (X11, the console: SET_SCANOUT's rectangles), else side by
 * side in number order (vgpu_layout()). Monitors 2-4 can be disconnected
 * and connected again while the guest runs (vgpu_monitor_set()). A snapshot keeps monitors 2-4 in VGPM; num_scanouts is in the
 * transport's saved configuration, so a snapshot from before (or of one
 * monitor) loads as one monitor until the driver resets the device.
 *
 * Security (every field comes from the guest):
 *  - scanout ids (SET_SCANOUT, GET_EDID, the cursor queue) are checked
 *    against num_scanouts before they index anything; a cursor on a
 *    scanout past it is ignored;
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
/* A desktop's first picture. GNOME (mutter 46 on Ubuntu 24.04, seen on Xorg
 * and at the login screen) stays black for good if a pointer event arrives
 * before its first frame: the frame its event queue asked for is skipped
 * while the stage is not mapped yet, and with the event still queued no
 * other is ever asked for (clutter-stage.c, update_scheduled). So from the
 * moment the guest makes a screen-sized picture until it shows something
 * on it, pointer movement is held back (input_pointer_hold()): at most
 * VGPU_FIRST_MAKE ms until it is shown, VGPU_FIRST_DRAW ms while it is
 * shown and black. "Something": 1/VGPU_FIRST_PART of it not black, more
 * than a pointer drawn in software.
 * A login screen reads the pointer before it has made its first picture
 * (4 of 10 starts black with the above alone). So movement is held from the
 * driver's first picture on, and again whenever the text console comes
 * back (between a login screen and a session), until the guest shows a
 * pointer of its own on a picture: at most VGPU_FIRST_BOOT ms, and a
 * button or the wheel ends it (a guest that draws its pointer in software
 * has none of its own). VgpuRes.console: 2 the driver's first picture, the
 * text console's, unless the pointer was shown on it; 1 another one made
 * before the pointer was shown (the boot logo, a login screen's buffers),
 * 0 from then on. Only 2 counts as the console coming back. */
#define VGPU_FIRST_BOOT   120000u
#define VGPU_FIRST_MAKE   3000u
#define VGPU_FIRST_DRAW   20000u
#define VGPU_FIRST_PART   50u
#define VGPU_F_VIRGL      1u              /* VIRTIO_GPU_F_VIRGL: 3D offered */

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
    uint8_t pinned;                /* its backing is pinned (gpa_pin()): the renderer holds pointers into it */
    uint8_t from2d;                /* is3d, but made by RESOURCE_CREATE_2D (-gpu3d on): a snapshot keeps its pixels */
    uint32_t target;               /* 3D: gallium's pipe_texture_target */
    uint32_t depth, array_size, last_level;   /* 3D dims kept for box/level checks */
    uint64_t est;                  /* 3D: host memory reserved at create (charged to VGPU_MEM_BUDGET) */
    uint32_t fmt3d, bind, flags, samples;   /* 3D: as created (a snapshot makes it again from them) */
    uint8_t unseen;                /* has shown nothing but black yet: 1 made, 2 put on a screen (vgpu_first_wait()) */
    uint8_t console;               /* 2 the text console's, 1 made before a desktop's pointer (VGPU_FIRST_BOOT) */
} VgpuRes;
/* One scanout (a monitor): the size asked of the guest, what it shows. */
typedef struct {
    uint32_t disp_w, disp_h;       /* GET_DISPLAY_INFO / GET_EDID: the window's size, or the control port's */
    uint32_t res, x, y, w, h;      /* SET_SCANOUT: the resource shown (0: none) and its rectangle in it */
    /* A SET_SCANOUT to a 3D resource while read-backs are queued: the
     * window goes on showing the old one until the new one's first
     * read-back has arrived (else it shows that buffer's pixels from frames
     * before: the old text, then the new - ghosting). res.. change then. */
    struct { uint32_t res, x, y, w, h; uint64_t t; } next;
    uint8_t unplugged;             /* monitors 2-4: disconnected (vgpu_monitor_set()); kept across device resets */
} VgpuScanout;
#ifndef VGPU_DEFAULT
#define VGPU_DEFAULT 1             /* virtio-vga unless -vga std (default since 2026-12-17) */
#endif
extern int g_vga_virtio;
extern int g_gpu3d;                  /* -gpu3d on: offer 3D (needs a host backend too) */
#define VGPU_MAX_SCANOUTS 4          /* -monitors 1-4 */
extern int g_monitors;               /* -monitors N: scanouts offered (1 by default) */
struct vgpu_state {
    VirtioDev v;
    VgpuRes res[VGPU_MAX_RES];
    uint32_t ctx[VGPU_MAX_CTX];      /* 3D context ids (0 = free slot) */
    struct VgpuRp *rp[VGPU_MAX_CTX]; /* each context's record for a snapshot (dev/vgpu_replay.h); NULL: none */
    char ctx_name[VGPU_MAX_CTX][65]; /* each context's debug name, as created */
    uint8_t ctx_att[VGPU_MAX_CTX][VGPU_MAX_RES / 8];   /* bit = resource slot attached to the context */
    uint64_t mem_used;
    uint64_t mem3d_used;             /* the 3D resources' reservations (VGPU_MEM3D_BUDGET) */
    VioChain chain;
    VgpuScanout so[VGPU_MAX_SCANOUTS];   /* scanout k = monitor k + 1 */
    uint32_t nscan;                 /* scanouts the guest sees (num_scanouts): -monitors, or a snapshot's */
    int cur_on;
    uint32_t cur_px[VGPU_CURSOR * VGPU_CURSOR];    
    int32_t cur_x, cur_y, cur_hx, cur_hy;
    uint32_t cur_so;                /* the scanout the guest put the cursor on */
    /* Each scanout has its own cursor plane (Linux: one per CRTC), and the
     * guest shows and hides each on its own: X11 shows the pointer on
     * every monitor it is within 64 pixels of and hides it on the rest
     * (UPDATE_CURSOR with resource 0 on that scanout). Bit k of cur_vis:
     * scanout k's plane shows the image; cur_sx/cur_sy[k]: its position.
     * The image and hot spot are shared (X11 gives every plane the same
     * one). cur_on is cur_vis != 0, and cur_so, cur_x, cur_y name a plane
     * that shows (the last one the guest changed, if it shows): what
     * snapshots keep. */
    uint8_t cur_vis;
    int32_t cur_sx[VGPU_MAX_SCANOUTS], cur_sy[VGPU_MAX_SCANOUTS];
    int hp_on;                      
    int32_t hp_x, hp_y;
    uint32_t hp_so;                 /* the scanout whose window the host's pointer is over */
    uint64_t size_events;           
    uint64_t cmds, flushes, transfers;
    uint64_t submits;                /* SUBMIT_3D commands */
    uint64_t errors;                /* answers other than OK_* */
    uint32_t last_err_cmd, last_err;
    uint64_t work;                  /* bytes of work in this vgpu_run() */
    int first_wait;                 /* pointer movement is held for a first picture */
    int con_made;                   /* the first picture since the reset has been made */
    int desktop;                    /* the guest has shown a pointer of its own, and no console since */
    uint32_t more;                  /* bit q: queue q has commands left for vgpu_poll() */
    uint64_t pauses;                /* batches cut short by the budget */
    /* Queued 3D streams (Gpu3dBackend.submit_async): the last one's job
     * number, and the fenced answers held until the renderer has run what
     * came before them (a ring, in the order they came; vgpu_poll() hands
     * them back). 0 / none without a queueing backend. */
    uint32_t async_last;
    uint32_t held_at, held_n;
    struct { uint16_t head; uint32_t len, job; uint64_t fence; } held[VGPU_QSIZE];
    uint64_t held_total;            /* fenced answers that were held */
    /* Screen read-backs queued by RESOURCE_FLUSH (read_rect_async), in
     * order: the pixels go to the resource's staging buffer and the screen
     * when the job has run (vgpu_poll()). res_id 0: the resource is gone. */
    struct { uint32_t job, res_id, x, y, w, h; uint8_t *buf; uint64_t t; } pf[8];
    uint32_t pf_n;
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
int vgpu_request_size_head(int head, int64_t w, int64_t h, uint32_t *ow, uint32_t *oh);
void vgpu_host_pointer(int on, int x, int y);
void vgpu_host_pointer_head(int head, int on, int x, int y);
/* Monitor head + 1 connected (on 1) or disconnected (on 0), as plugging or
 * pulling its cable: GET_DISPLAY_INFO reports it enabled or not, and a
 * running driver gets the DISPLAY event. Monitor 1 (head 0) stays. Returns
 * VGPU_REQ_NONE (no such monitor, or head 0), VGPU_REQ_SAME, VGPU_REQ_SENT
 * or VGPU_REQ_KEPT (no driver now). Any thread; takes LOCK(). */
int vgpu_monitor_set(int head, int on);
/* 1 = monitor head + 1 is connected, 0 = disconnected, -1 = there is none
 * (past the scanouts the guest has). Any thread; takes LOCK(). */
int vgpu_monitor_on(int head);
void vgpu_stat(char *s, size_t n);
void virtio_gpu_register(void);
void snap_save_vgpu(SnapBuf *out);
int snap_load_vgpu(SnapRd *r, int apply);
int snap_load_vgpu1(SnapRd *r, int apply);   /* SNAP_T_VGP1: with 3D state (docs/GPU3D_SNAPSHOTS.md) */
/* SNAP_T_VGPM (0.7): scanouts 2-4 (-monitors 2-4); written only with more
 * than one, so a one-monitor snapshot is what it was before */
void snap_save_vgpm(SnapBuf *out);
int snap_load_vgpm(SnapRd *r, int apply);
void snap_save_none(SnapBuf *out);           /* VGP1's table entry: snap_save_vgpu() writes whichever applies */
#define VGPU_SNAP3D_MAX   (768ull << 20)  /* most 3D resource contents one snapshot holds (SNAP_DEV_BYTES_MAX is 1 GB) */

#endif /* VSLOP_DEV_DEV_VIRTIO_GPU_H */
