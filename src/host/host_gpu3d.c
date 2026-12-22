/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * host_gpu3d.c - gpu3d_host_init(): with -gpu3d on, registers the host 3D
 * backend (host/host_gpu3d.h) for virtio-gpu's 3D commands: the guest's
 * virgl (OpenGL) command stream run by virglrenderer (MIT; pinned in
 * tools/third_party.lock) on the host's OpenGL. Built when the Makefile
 * finds the library (GPU3D_VIRGL): the MinGW vslop.exe from
 * tools/build_mingw_virgl.sh, a Linux build from tools/build_virgl_linux.sh.
 *
 * The OpenGL contexts are vslop's own, handed to virglrenderer through its
 * callbacks (it is built with no window system of its own):
 *   Windows  WGL on a hidden window's DC: the host's own GPU driver
 *            (opengl32.dll loads the vendor's ICD);
 *   Linux    EGL with no surface (EGL_MESA_platform_surfaceless): Mesa,
 *            the GPU's driver or llvmpipe on the CPU.
 * virglrenderer and the contexts belong to one thread: every backend call
 * is handed to that thread and waited for (the device calls under the
 * machine lock, so one at a time). The thread also polls the renderer
 * every few milliseconds, which completes the guest's queries (their
 * results land in guest memory, where Mesa waits for them).
 *
 * Fences: every command has finished on the renderer's thread when the
 * device answers, and anything the guest reads back (transfers from the
 * host) goes through the same GL context, so the device's immediate fence
 * answer is honest.
 *
 * The host GPU driver needs what the sandbox takes away (executable memory
 * for its shader compilers, its own ioctls/files): with -gpu3d on the
 * sandbox runs lite (core/sandbox.h g_sandbox_lite; SECURITY.md "3D GPU").
 *
 * Without the library, with -gpu3d off, or when no OpenGL 3.3 context can
 * be made, gpu3d_backend stays NULL: the device offers no 3D capset and
 * refuses every 3D command - fail closed (AGENTS.md rule 8).
 */
#include "host/host_gpu3d.h"
#include "core/log.h"
#include "core/sandbox.h"

extern int g_gpu3d;                    /* dev/dev_virtio_gpu.c: -gpu3d on */

#if defined(GPU3D_VIRGL)
#include <string.h>
#include "plat.h"
#if defined(_WIN32)
#include <windows.h>
#include <epoxy/wgl.h>
/* Windows (MSVC and MinGW) has no sys/uio.h. virglrenderer.h only
 * forward-declares struct iovec; its layout is the POSIX one everywhere. */
struct iovec { void *iov_base; size_t iov_len; };
#else
#include <epoxy/egl.h>
#include <sys/uio.h>
#endif
#include "virglrenderer.h"
/* virglrenderer.h forward-declares this; its layout is fixed in its
 * virgl_hw.h (same project, pinned in tools/third_party.lock). */
struct virgl_box { uint32_t x, y, z, w, h, d; };

#define CAPSET_VIRGL  1u
#define CAPSET_VIRGL2 2u

/* ---------------------------------------------------- the GL contexts */
static void *ws_first;                 /* the first context: the others share with it */

#if defined(_WIN32)
static HWND ws_wnd;
static HDC ws_dc;
static HGLRC ws_dummy;

/* libepoxy's DllMain, renamed by tools/build_mingw_virgl.sh: statically
 * linked it never runs, and it is what allocates the per-thread dispatch
 * tables epoxy switches to at the second wglMakeCurrent */
BOOL WINAPI epoxy_static_attach(HINSTANCE dll, DWORD reason, LPVOID reserved);

static int ws_init(void)
{
    /* this thread (the renderer's, the only one calling OpenGL) gets its tables */
    if (!epoxy_static_attach(NULL, DLL_PROCESS_ATTACH, NULL)) return -1;
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "vslop-gpu3d";
    RegisterClassA(&wc);
    ws_wnd = CreateWindowExA(0, wc.lpszClassName, "vslop-gpu3d", WS_POPUP, 0, 0, 16, 16,
                             NULL, NULL, wc.hInstance, NULL);   /* never shown */
    if (!ws_wnd || !(ws_dc = GetDC(ws_wnd))) return -1;
    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(ws_dc, &pfd);
    if (!pf || !SetPixelFormat(ws_dc, pf, &pfd)) return -1;
    /* a legacy context, current, so that wglCreateContextAttribsARB resolves */
    if (!(ws_dummy = wglCreateContext(ws_dc)) || !wglMakeCurrent(ws_dc, ws_dummy)) return -1;
    if (!epoxy_has_wgl_extension(ws_dc, "WGL_ARB_create_context_profile")) {
        vlog(LOG_WARN, "gpu3d: the OpenGL driver has no WGL_ARB_create_context_profile\n");
        return -1;
    }
    return 0;
}

static void *ws_create(void *share, int major, int minor, int compat)
{
    const int a[] = {
        WGL_CONTEXT_MAJOR_VERSION_ARB, major, WGL_CONTEXT_MINOR_VERSION_ARB, minor,
        WGL_CONTEXT_PROFILE_MASK_ARB,
        compat ? WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB : WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
        0
    };
    return wglCreateContextAttribsARB(ws_dc, (HGLRC)share, a);
}
static void ws_destroy(void *c) { wglDeleteContext((HGLRC)c); }
static int ws_current(void *c) { return wglMakeCurrent(ws_dc, (HGLRC)c) ? 0 : -1; }
/* A window's thread answers its messages (a broadcast waits for them). */
static void ws_pump(void)
{
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
}
#else
static EGLDisplay ws_dpy = EGL_NO_DISPLAY;

static int ws_init(void)
{
    /* the EXT entry point: EGL 1.5's eglGetPlatformDisplay is missing from
     * some libEGLs, and epoxy aborts on a function it cannot find */
    if (epoxy_has_egl_extension(EGL_NO_DISPLAY, "EGL_EXT_platform_base") &&
        epoxy_has_egl_extension(EGL_NO_DISPLAY, "EGL_MESA_platform_surfaceless"))
        ws_dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (ws_dpy == EGL_NO_DISPLAY) ws_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (ws_dpy == EGL_NO_DISPLAY || !eglInitialize(ws_dpy, &maj, &min)) return -1;
    if (!epoxy_has_egl_extension(ws_dpy, "EGL_KHR_surfaceless_context") ||
        !epoxy_has_egl_extension(ws_dpy, "EGL_KHR_no_config_context")) {
        vlog(LOG_WARN, "gpu3d: EGL has no surfaceless/no-config contexts\n");
        return -1;
    }
    return eglBindAPI(EGL_OPENGL_API) ? 0 : -1;
}

static void *ws_create(void *share, int major, int minor, int compat)
{
    const EGLint a[] = {
        EGL_CONTEXT_MAJOR_VERSION, major, EGL_CONTEXT_MINOR_VERSION, minor,
        EGL_CONTEXT_OPENGL_PROFILE_MASK,
        compat ? EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT : EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };
    EGLContext c = eglCreateContext(ws_dpy, EGL_NO_CONFIG_KHR, share ? (EGLContext)share : EGL_NO_CONTEXT, a);
    return c == EGL_NO_CONTEXT ? NULL : (void *)c;
}
static void ws_destroy(void *c) { eglDestroyContext(ws_dpy, (EGLContext)c); }
static int ws_current(void *c)
{
    return eglMakeCurrent(ws_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c ? (EGLContext)c : EGL_NO_CONTEXT) ? 0 : -1;
}
static void ws_pump(void) { }
#endif

/* virglrenderer's callbacks (version 1: the caller's contexts) */
static void cb_fence(void *cookie, uint32_t fence) { (void)cookie; (void)fence; }
static virgl_renderer_gl_context cb_create(void *cookie, int scanout, struct virgl_renderer_gl_ctx_param *p)
{
    (void)cookie; (void)scanout;
    void *c = ws_create(p->shared ? ws_first : NULL, p->major_ver, p->minor_ver, p->compat_ctx);
    if (c && !ws_first) ws_first = c;
    return c;
}
static void cb_destroy(void *cookie, virgl_renderer_gl_context c)
{
    (void)cookie;
    if (c == ws_first) return;          /* kept: the others share with it (vslop exits with it) */
    ws_destroy(c);
}
static int cb_current(void *cookie, int scanout, virgl_renderer_gl_context c)
{
    (void)cookie; (void)scanout;
    return ws_current(c);
}
static struct virgl_renderer_callbacks gl_cbs = {
    .version = 1, .write_fence = cb_fence,
    .create_gl_context = cb_create, .destroy_gl_context = cb_destroy, .make_current = cb_current,
};
static int gl_cookie;                  /* virglrenderer wants a non-NULL cookie */

/* ------------------------------------------------- the renderer's thread */
static void *gl_go, *gl_done;          /* host events: a call posted / finished */
static void (*volatile gl_fn)(void *);
static void *volatile gl_arg;
static atom_t gl_state;                /* 0 idle, 1 posted, 2 finished */

static void gl_main(void *unused)
{
    (void)unused;
    for (;;) {
        host_event_wait(gl_go, 5);
        ws_pump();
        if (ATOM_LOAD(&gl_state) == 1) {
            gl_fn(gl_arg);
            ATOM_XCHG(&gl_state, 2);
            host_event_set(gl_done);
        } else if (gpu3d_backend) {
            virgl_renderer_poll();      /* queries, fences: their results into guest memory */
        }
    }
}

/* Run fn(arg) on the renderer's thread and wait for it. */
static void gl_run(void (*fn)(void *), void *arg)
{
    gl_fn = fn;
    gl_arg = arg;
    ATOM_XCHG(&gl_state, 1);
    host_event_set(gl_go);
    while (ATOM_LOAD(&gl_state) != 2) host_event_wait(gl_done, 100);
    ATOM_XCHG(&gl_state, 0);
}

/* ---------------------------------------------------------- the backend */
typedef struct {
    int rc;
    uint32_t a, b, c, x, y, z, w, h, d, level, stride, lstride, n, e, f, g;
    uint64_t off;
    const void *p;
    void *q;
} Call;

static uint32_t cap_ver[3], cap_size[3];   /* by capset id: VIRGL, VIRGL2 */
static uint32_t be_capset_count(void) { return cap_size[CAPSET_VIRGL2] ? 2 : 1; }
static uint32_t be_capset_id(uint32_t index)
{
    return index == 0 ? CAPSET_VIRGL : index == 1 && cap_size[CAPSET_VIRGL2] ? CAPSET_VIRGL2 : 0;
}
static void be_capset_info(uint32_t index, uint32_t *id, uint32_t *max_version, uint32_t *max_size)
{
    *id = be_capset_id(index);
    *max_version = *id ? cap_ver[*id] : 0;
    *max_size = *id ? cap_size[*id] : 0;
}
static void do_capset(void *p)
{
    Call *c = p;
    virgl_renderer_fill_caps(c->a, c->b, c->q);
}
static uint32_t be_capset(uint32_t id, uint32_t version, uint8_t *buf, uint32_t cap)
{
    if ((id != CAPSET_VIRGL && id != CAPSET_VIRGL2) || !cap_size[id]) return 0;
    /* Mesa's virgl winsys asks with version 0 (the kernel passes it on);
     * virglrenderer fills the same caps whatever the version, as QEMU
     * answers: any version up to the advertised one */
    if (version > cap_ver[id] || cap_size[id] > cap) return 0;
    Call c = { 0 };
    c.a = id; c.b = version; c.q = buf;
    memset(buf, 0, cap_size[id]);
    gl_run(do_capset, &c);
    return cap_size[id];
}

static void do_ctx_create(void *p)
{
    Call *c = p;
    c->rc = virgl_renderer_context_create(c->a, (uint32_t)strlen((const char *)c->p), (const char *)c->p);
}
static int be_ctx_create(uint32_t ctx_id, const char *debug_name, uint32_t context_init)
{
    if (context_init) return -1;          /* VIRTIO_GPU_F_CONTEXT_INIT is not offered */
    Call c = { 0 };
    c.a = ctx_id; c.p = debug_name;
    gl_run(do_ctx_create, &c);
    return c.rc;
}
static void do_ctx_destroy(void *p) { virgl_renderer_context_destroy(((Call *)p)->a); }
static void be_ctx_destroy(uint32_t ctx_id) { Call c = { 0 }; c.a = ctx_id; gl_run(do_ctx_destroy, &c); }

static void do_res_create(void *p)
{
    Call *c = p;
    struct virgl_renderer_resource_create_args a = {
        c->a, c->b, c->c, c->n, c->w, c->h, c->d, c->e, c->level, c->f, c->g
    };
    c->rc = virgl_renderer_resource_create(&a, NULL, 0);
}
static int be_res_create(uint32_t res_id, uint32_t target, uint32_t format, uint32_t bind,
                         uint32_t w, uint32_t h, uint32_t depth, uint32_t array_size,
                         uint32_t last_level, uint32_t nr_samples, uint32_t flags)
{
    Call c = { 0 };
    c.a = res_id; c.b = target; c.c = format; c.n = bind; c.w = w; c.h = h; c.d = depth;
    c.e = array_size; c.level = last_level; c.f = nr_samples; c.g = flags;
    gl_run(do_res_create, &c);
    return c.rc;
}
static void do_res_unref(void *p) { virgl_renderer_resource_unref(((Call *)p)->a); }
static void be_res_unref(uint32_t res_id) { Call c = { 0 }; c.a = res_id; gl_run(do_res_unref, &c); }

static void do_res_attach(void *p)
{
    Call *c = p;
    c->rc = virgl_renderer_resource_attach_iov((int)c->a, (struct iovec *)c->q, (int)c->n);
    if (c->rc) free(c->q);
}
static int be_res_attach(uint32_t res_id, const Gpu3dIov *iov, uint32_t n)
{
    /* virglrenderer keeps the array until detach (it frees nothing of it:
     * detach hands it back, freed there) */
    struct iovec *v = (struct iovec *)malloc((size_t)n * sizeof *v);
    if (!v) return -1;
    for (uint32_t i = 0; i < n; i++) { v[i].iov_base = iov[i].base; v[i].iov_len = iov[i].len; }
    Call c = { 0 };
    c.a = res_id; c.q = v; c.n = n;
    gl_run(do_res_attach, &c);
    return c.rc;
}
static void do_res_detach(void *p)
{
    struct iovec *v = NULL;
    int n = 0;
    virgl_renderer_resource_detach_iov((int)((Call *)p)->a, &v, &n);
    free(v);
}
static void be_res_detach(uint32_t res_id) { Call c = { 0 }; c.a = res_id; gl_run(do_res_detach, &c); }

static void do_ctx_res(void *p)
{
    Call *c = p;
    if (c->n) virgl_renderer_ctx_attach_resource((int)c->a, (int)c->b);
    else virgl_renderer_ctx_detach_resource((int)c->a, (int)c->b);
}
static int be_ctx_attach_res(uint32_t ctx_id, uint32_t res_id)
{
    Call c = { 0 }; c.a = ctx_id; c.b = res_id; c.n = 1;
    gl_run(do_ctx_res, &c);
    return 0;
}
static int be_ctx_detach_res(uint32_t ctx_id, uint32_t res_id)
{
    Call c = { 0 }; c.a = ctx_id; c.b = res_id; c.n = 0;
    gl_run(do_ctx_res, &c);
    return 0;
}

static void do_transfer(void *p)
{
    Call *c = p;
    struct virgl_box box = { c->x, c->y, c->z, c->w, c->h, c->d };
    if (c->n)   /* to the host: from the attached backing */
        c->rc = virgl_renderer_transfer_write_iov(c->b, c->a, (int)c->level, c->stride, c->lstride,
                                                  &box, c->off, NULL, 0);
    else
        c->rc = virgl_renderer_transfer_read_iov(c->b, c->a, c->level, c->stride, c->lstride,
                                                 &box, c->off, NULL, 0);
}
static int be_transfer(uint32_t ctx_id, uint32_t res_id, int to_host,
                       uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                       uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride)
{
    Call c = { 0 };
    c.a = ctx_id; c.b = res_id; c.n = to_host ? 1u : 0u;
    c.x = x; c.y = y; c.z = z; c.w = w; c.h = h; c.d = d;
    c.level = level; c.off = offset; c.stride = stride; c.lstride = layer_stride;
    gl_run(do_transfer, &c);
    return c.rc;
}

static void do_submit(void *p)
{
    Call *c = p;
    c->rc = virgl_renderer_submit_cmd(c->q, (int)c->a, (int)(c->n / 4));
    virgl_renderer_poll();
}
static int be_submit(uint32_t ctx_id, const void *cmds, uint32_t bytes)
{
    if (bytes & 3u) return -1;            /* the stream is whole 32-bit words */
    Call c = { 0 };
    c.a = ctx_id; c.n = bytes;
    c.q = (void *)cmds;                   /* the device's copy, 4-byte aligned (malloc) */
    gl_run(do_submit, &c);
    return c.rc;
}

static void do_read_rect(void *p)
{
    Call *c = p;
    struct virgl_box box = { c->x, c->y, 0, c->w, c->h, 1 };
    struct iovec iov = { c->q, (size_t)c->w * c->h * 4 };
    c->rc = virgl_renderer_transfer_read_iov(c->b, 0, 0, c->w * 4, 0, &box, 0, &iov, 1);
}
static int be_read_rect(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{
    Call c = { 0 };
    c.b = res_id; c.x = x; c.y = y; c.w = w; c.h = h; c.q = dst;
    gl_run(do_read_rect, &c);
    return c.rc;
}

static const Gpu3dBackend gpu3d_virgl = {
    be_capset_count, be_capset_info, be_capset,
    be_ctx_create, be_ctx_destroy,
    be_res_create, be_res_unref,
    be_res_attach, be_res_detach,
    be_ctx_attach_res, be_ctx_detach_res,
    be_transfer, be_submit, be_read_rect,
};

static void do_init(void *p)
{
    Call *c = p;
    c->rc = -1;
    if (ws_init()) { vlog(LOG_WARN, "gpu3d: no OpenGL on this host\n"); return; }
    if (virgl_renderer_init(&gl_cookie, 0, &gl_cbs)) {
        vlog(LOG_WARN, "gpu3d: virglrenderer did not start (it needs OpenGL 3.3 or later)\n");
        return;
    }
    for (uint32_t id = CAPSET_VIRGL; id <= CAPSET_VIRGL2; id++)
        virgl_renderer_get_cap_set(id, &cap_ver[id], &cap_size[id]);
    c->rc = cap_size[CAPSET_VIRGL] ? 0 : -1;
}
#endif /* GPU3D_VIRGL */

void gpu3d_host_init(void)
{
    if (!g_gpu3d || gpu3d_backend) return;
#if defined(GPU3D_VIRGL)
    gl_go = host_event_new();
    gl_done = host_event_new();
    if (!gl_go || !gl_done || !host_thread(gl_main, NULL)) {
        vlog(LOG_WARN, "gpu3d: cannot start the renderer's thread; -gpu3d on has no effect\n");
        return;
    }
    Call c = { 0 };
    gl_run(do_init, &c);
    if (c.rc) {
        vlog(LOG_WARN, "gpu3d: -gpu3d on has no effect, the guest sees no 3D (see the line above)\n");
        return;
    }
    gpu3d_backend = (Gpu3dBackend *)&gpu3d_virgl;
    g_sandbox_lite = "-gpu3d (the host GPU driver)";
    vlog(LOG_NOTE, "gpu3d: OpenGL 3D on (virglrenderer; capsets VIRGL %u bytes, VIRGL2 %u bytes)\n",
         cap_size[CAPSET_VIRGL], cap_size[CAPSET_VIRGL2]);
#else
    vlog(LOG_WARN, "gpu3d: this build has no 3D renderer (virglrenderer); -gpu3d on has no effect\n");
#endif
}
