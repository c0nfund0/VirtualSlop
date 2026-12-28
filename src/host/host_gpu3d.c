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
 * is handed to that thread in order (the device calls under the machine
 * lock, so one at a time). Command streams (SUBMIT_3D, nearly all the
 * work) are queued and not waited for: the vCPU that sent them goes back to
 * the guest while the host GPU works. Every other call waits for its own
 * answer, and so for every stream queued before it. Waiting under the lock
 * for each stream cost the owner's DEV VM 0.6-1.8 ms an exit, 20-340 a
 * second, with the other CPUs waiting for the lock meanwhile (2026-12-26).
 * The thread also polls the renderer every few milliseconds, which
 * completes the guest's queries (their results land in guest memory, where
 * Mesa waits for them).
 *
 * Fences: the device answers a fenced command only when every job queued
 * before it has run (vgpu_poll(), told through gpu3d_notify), and anything
 * the guest reads back (transfers from the host) waits for the queue, so a
 * fence still means the work is done.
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
#include "core/base.h"
#include "core/sandbox.h"
#include <stdio.h>
#include <stdlib.h>

extern int g_gpu3d;                    /* dev/dev_virtio_gpu.c: -gpu3d on */

#if defined(GPU3D_VIRGL)
#include <string.h>
#include "plat.h"
#if defined(_WIN32)
#include <windows.h>
#include <epoxy/gl.h>
#include <epoxy/wgl.h>
/* Windows (MSVC and MinGW) has no sys/uio.h. virglrenderer.h only
 * forward-declares struct iovec; its layout is the POSIX one everywhere. */
struct iovec { void *iov_base; size_t iov_len; };
#else
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <sys/uio.h>
#endif
#include "virglrenderer.h"
/* virglrenderer.h forward-declares this; its layout is fixed in its
 * virgl_hw.h (same project, pinned in tools/third_party.lock). */
struct virgl_box { uint32_t x, y, z, w, h, d; };

#define CAPSET_VIRGL  1u
#define CAPSET_VIRGL2 2u
#define CAPSET_VENUS  4u
#define CAPSET_IDS    5u               /* cap_ver[] / cap_size[] are indexed by id */

/* ---------------------------------------------------- the GL contexts */
static void *ws_first;                 /* the first context: the others share with it */
/* VSLOP_GPU3D_DEBUG=1 (a diagnostic, read at start): debug contexts, and the
 * driver's own messages about GL errors on stderr - which call failed and
 * why, where virglrenderer only says "error 1281" */
static int ws_debug;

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
        WGL_CONTEXT_FLAGS_ARB, ws_debug ? WGL_CONTEXT_DEBUG_BIT_ARB : 0,
        0
    };
    HGLRC c = wglCreateContextAttribsARB(ws_dc, (HGLRC)share, a);
    if (!c && ws_debug) {                  /* no debug contexts: an ordinary one */
        ws_debug = 0;
        return ws_create(share, major, minor, compat);
    }
    return c;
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
    EGLint a[] = {
        EGL_CONTEXT_MAJOR_VERSION, major, EGL_CONTEXT_MINOR_VERSION, minor,
        EGL_CONTEXT_OPENGL_PROFILE_MASK,
        compat ? EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT : EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE, EGL_NONE, EGL_NONE       /* the debug attribute, only when asked: EGL 1.4 refuses it */
    };
    if (ws_debug) { a[6] = EGL_CONTEXT_OPENGL_DEBUG; a[7] = EGL_TRUE; }
    EGLContext c = eglCreateContext(ws_dpy, EGL_NO_CONFIG_KHR, share ? (EGLContext)share : EGL_NO_CONTEXT, a);
    if (c == EGL_NO_CONTEXT && ws_debug) {  /* no debug contexts: an ordinary one */
        ws_debug = 0;
        return ws_create(share, major, minor, compat);
    }
    return c == EGL_NO_CONTEXT ? NULL : (void *)c;
}
static void ws_destroy(void *c) { eglDestroyContext(ws_dpy, (EGLContext)c); }
static int ws_current(void *c)
{
    return eglMakeCurrent(ws_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c ? (EGLContext)c : EGL_NO_CONTEXT) ? 0 : -1;
}
static void ws_pump(void) { }
#endif

static void ws_vao_forget(void *c);

/* virglrenderer's callbacks (version 1: the caller's contexts) */
/* The renderer's queries (renderer thread only). virglrenderer writes a
 * query's result into the guest's query buffer when it checks its waiting
 * queries, and it checks them only when one of its own fences retires
 * (1.3: vrend_renderer_check_fences()). vslop answers the guest's fences
 * itself and made none, so a query that was not ready at GET_QUERY_RESULT
 * never got its result: Mesa's virgl driver, waiting for it, transfers the
 * query buffer back again and again for ever (2026-12-27, WHP: GNOME froze
 * before the login screen, ~3000 transfers a second; its compositor waits
 * so for its frame timings). So after the guest's work has run, a fence of
 * context 0 now and then (gl_check()); its retiring checks the queries. */
static uint32_t gq_id, gq_out;         /* the last fence made; the one not retired yet (0: none) */
static int gq_need;                    /* jobs ran since the last fence was made */
static uint64_t gq_at;                 /* the last check (host_ns) */
#define GQ_GAP_NS 2000000ull           /* while jobs keep coming, a check at most every 2 ms */
static void cb_fence(void *cookie, uint32_t fence) { (void)cookie; if (fence == gq_out) gq_out = 0; }

/* Context fences (-gpu3d venus): the last fence retired per context and
 * ring, for the device's held answers (be_ctx_fence_done()). Written by
 * the renderer's thread (cb_ctx_fence, from virgl_renderer_poll()), read
 * under the machine lock; low 32 bits, compared with wrap-around (Linux
 * numbers fences from 1 up). A slot's ctx is set by be_ctx_create() before
 * its context exists and cleared by be_ctx_destroy() after it is gone. */
#define CF_CTX   64
#define CF_RINGS 64
static struct { volatile atom_t ctx; volatile atom_t last[CF_RINGS]; } cf_tab[CF_CTX];
static volatile atom_t cf_news;        /* a fence retired since the renderer's thread last told the device */
static void cb_ctx_fence(void *cookie, uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
    (void)cookie;
    if (ring_idx >= CF_RINGS) return;
    for (int i = 0; i < CF_CTX; i++)
        if ((uint32_t)ATOM_LOAD(&cf_tab[i].ctx) == ctx_id && ctx_id) {
            ATOM_XCHG(&cf_tab[i].last[ring_idx], (long)(uint32_t)fence_id);
            ATOM_XCHG(&cf_news, 1);
            return;
        }
}

#if defined(GPU3D_VENUS)
/* Venus runs in virglrenderer's render server (1.3.0 has no other way);
 * vslop runs that server as a thread of its own process, not as the
 * separate virgl_render_server program virglrenderer would fork and exec:
 * tools/build_virgl_linux.sh builds the server's code into
 * libvirgl_render_server.a with render-server-worker=thread, so each Venus
 * context is a thread here too. virglrenderer asks for the connection
 * (get_server_fd): one end of a socket pair, the server thread has the
 * other. Memory still crosses it as file descriptors (memfd, dma-buf),
 * which on Linux is free within a process. */
#include <sys/socket.h>
#include <unistd.h>
struct render_context_args { bool valid; uint32_t init_flags; uint32_t ctx_id; char ctx_name[32]; int ctx_fd; };
bool render_server_main(int argc, char **argv, struct render_context_args *ctx_args);   /* server/render_server.h */
static int rs_fd = -1;
static void rs_main(void *unused)
{
    (void)unused;
    char fd[16];
    snprintf(fd, sizeof fd, "%d", rs_fd);
    char a0[] = "vslop-render-server", a1[] = "--socket-fd";
    char *argv[] = { a0, a1, fd, NULL };
    struct render_context_args args;
    memset(&args, 0, sizeof args);
    /* not render_log_init(): it would send the server's messages to
     * stderr as well as syslog (openlog LOG_PERROR), unfiltered
     * (docs/CODING.md 2.10); they go to syslog only */
    if (!render_server_main(3, argv, &args)) vlog(LOG_WARN, "gpu3d: Venus: the render server stopped");
}
static int cb_server_fd(void *cookie, uint32_t version)
{
    (void)cookie;
    int sv[2];
    if (version != 0 || rs_fd >= 0 || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) return -1;
    rs_fd = sv[1];
    if (!host_thread(rs_main, NULL)) { close(sv[0]); close(sv[1]); rs_fd = -1; return -1; }
    return sv[0];
}
#endif
static virgl_renderer_gl_context cb_create(void *cookie, int scanout, struct virgl_renderer_gl_ctx_param *p)
{
    (void)cookie; (void)scanout;
    /* Every context in one share group, whatever p->shared says (QEMU's
     * contexts likewise all share). virglrenderer destroys the context it
     * probed the driver with, then makes its context 0 unshared; guest
     * contexts shared with the probe context could not see context 0's
     * buffers and textures (on WHP: glBindBuffer GL_INVALID_OPERATION on a
     * name unknown there, then MapBufferRange and BufferSubData - a black
     * login screen). ws_first, the probe context, stays the group's anchor. */
    (void)p->shared;
    void *c = ws_create(ws_first, p->major_ver, p->minor_ver, p->compat_ctx);
    if (c && !ws_first) ws_first = c;
    return c;
}
static void cb_destroy(void *cookie, virgl_renderer_gl_context c)
{
    (void)cookie;
    if (c == ws_first) return;          /* kept: the others share with it (vslop exits with it) */
    ws_vao_forget(c);
    ws_destroy(c);
}
/* A placeholder vertex array object per context. With
 * ARB_vertex_attrib_binding virglrenderer binds its own only at the first
 * draw, so an index-buffer upload before that (Xorg's first, on WHP) binds
 * GL_ELEMENT_ARRAY_BUFFER with no VAO: GL_INVALID_OPERATION in a strict core
 * profile (Windows' drivers; Mesa lets it pass), and a context's first GL
 * error fails it for good - a black login screen. Whenever a context
 * becomes current with none bound, it gets its placeholder; virglrenderer
 * binds its own before drawing, as before. */
#define WS_MAX_VAO 256
static struct { void *ctx; GLuint vao; } ws_vao[WS_MAX_VAO];
/* Only after start-up: virglrenderer probes every format with
 * glTexImage2D/glTexStorage* then, and the driver's refusals are expected.
 * Each distinct message once (by a hash of its text), at most 100. */
static int ws_debug_live;
static uint32_t ws_debug_seen[100];
static int ws_debug_n;
static void GLAPIENTRY ws_debug_cb(GLenum src, GLenum type, GLuint id, GLenum sev, GLsizei len,
                                   const GLchar *msg, const void *user)
{
    (void)src; (void)len; (void)user;
    if (!ws_debug_live || (type != GL_DEBUG_TYPE_ERROR && sev != GL_DEBUG_SEVERITY_HIGH)) return;
    uint32_t h = 2166136261u;
    for (const GLchar *m = msg; *m; m++) h = (h ^ (uint8_t)*m) * 16777619u;
    for (int i = 0; i < ws_debug_n; i++) if (ws_debug_seen[i] == h) return;
    if (ws_debug_n == 100) return;
    ws_debug_seen[ws_debug_n++] = h;
    fprintf(stderr, "vslop: gpu3d: GL %s (id %u): %s\n",
            type == GL_DEBUG_TYPE_ERROR ? "error" : "high-severity message", id, msg);
}
/* VSLOP_GPU3D_SHADERS=<file> (a diagnostic, read at start): every distinct
 * GLSL shader virglrenderer hands the driver, appended to that file - to see
 * what a driver gets wrong. Each once (by a hash of its text), 64 MB at most. */
static void (GLAPIENTRY *ws_ss_next)(GLuint, GLsizei, const GLchar *const *, const GLint *);
static FILE *ws_ss_fp;
static uint32_t ws_ss_seen[8192];
static unsigned ws_ss_n, ws_ss_count;
static uint64_t ws_ss_bytes;
static void GLAPIENTRY ws_ss_dump(GLuint sh, GLsizei n, const GLchar *const *str, const GLint *len)
{
    uint32_t h = 2166136261u;
    size_t total = 0;
    for (GLsizei i = 0; i < n; i++) {
        size_t l = len && len[i] >= 0 ? (size_t)len[i] : strlen(str[i]);
        for (size_t k = 0; k < l; k++) h = (h ^ (uint8_t)str[i][k]) * 16777619u;
        total += l;
    }
    unsigned i;
    for (i = 0; i < ws_ss_n && ws_ss_seen[i] != h; i++) {}
    if (i == ws_ss_n && ws_ss_n < 8192 && ws_ss_bytes + total < (64u << 20)) {
        ws_ss_seen[ws_ss_n++] = h;
        ws_ss_bytes += total;
        fprintf(ws_ss_fp, "\n/* ===== vslop: shader %u (hash %08x) ===== */\n", ++ws_ss_count, h);
        for (GLsizei j = 0; j < n; j++)
            fwrite(str[j], 1, len && len[j] >= 0 ? (size_t)len[j] : strlen(str[j]), ws_ss_fp);
        fflush(ws_ss_fp);
    }
    ws_ss_next(sh, n, str, len);
}
static void ws_ss_hook(void)
{
    const char *path = getenv("VSLOP_GPU3D_SHADERS");
    if (!path || !*path) return;
    ws_ss_fp = fopen(path, "ab");
    if (!ws_ss_fp) { vlog(LOG_WARN, "gpu3d: VSLOP_GPU3D_SHADERS: cannot open %s\n", path); return; }
    glShaderSource(0, 0, NULL, NULL);      /* resolves epoxy's pointer (GL_INVALID_VALUE, drained) */
    while (glGetError() != GL_NO_ERROR) {}
    ws_ss_next = epoxy_glShaderSource;
    epoxy_glShaderSource = ws_ss_dump;
    vlog(LOG_NOTE, "gpu3d: VSLOP_GPU3D_SHADERS: the guest's shaders into %s\n", path);
}
static void ws_vao_bind(void *c)
{
    int i, free_i = -1;
    for (i = 0; i < WS_MAX_VAO && ws_vao[i].ctx != c; i++)
        if (!ws_vao[i].ctx && free_i < 0) free_i = i;
    if (i == WS_MAX_VAO) {                  /* the first time this context is current */
        if (free_i < 0) return;            /* table full: as virglrenderer has it */
        i = free_i;
        ws_vao[i].ctx = c;
        glGenVertexArrays(1, &ws_vao[i].vao);
        if (ws_debug && epoxy_has_gl_extension("GL_KHR_debug")) {
            glEnable(GL_DEBUG_OUTPUT);
            glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);   /* the message before virglrenderer's check */
            glDebugMessageCallback(ws_debug_cb, NULL);
        }
    }
    GLint cur = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &cur);
    if (!cur) glBindVertexArray(ws_vao[i].vao);
}
static void ws_vao_forget(void *c)       /* the context is going: its VAO with it */
{
    for (int i = 0; i < WS_MAX_VAO; i++) if (ws_vao[i].ctx == c) ws_vao[i].ctx = NULL;
}
static int cb_current(void *cookie, int scanout, virgl_renderer_gl_context c)
{
    (void)cookie; (void)scanout;
    int rc = ws_current(c);
    if (!rc && c) ws_vao_bind(c);
    return rc;
}
static struct virgl_renderer_callbacks gl_cbs = {
    .version = 3, .write_fence = cb_fence,
    .create_gl_context = cb_create, .destroy_gl_context = cb_destroy, .make_current = cb_current,
    .write_context_fence = cb_ctx_fence,
#if defined(GPU3D_VENUS)
    .get_server_fd = cb_server_fd,
#endif
};
static int gl_cookie;                  /* virglrenderer wants a non-NULL cookie */

/* ------------------------------------------------- the renderer's thread */
/* The jobs, in order: numbered 1, 2, ...; job n in gl_q[n % GL_JOBS].
 * Posted one at a time (the device calls under the machine lock; start-up
 * before the machine runs); run by gl_main(). A call that needs an answer
 * waits for its own job, and so for everything queued before it. */
#define GL_JOBS 64
#define GL_ASYNC_BYTES (16u << 20)     /* queued command streams: at most this much waiting */
typedef struct Call Call;
typedef struct { void (*fn)(void *); Call *c; int async; uint32_t bytes; uint64_t t_post; } GlJob;
static GlJob gl_q[GL_JOBS];
static void *gl_go, *gl_done;          /* host events: a job posted / run */
static atom_t gl_posted, gl_ran;       /* the last job posted / run */
static atom_t gl_failed;               /* a context whose queued stream the renderer refused */

/* VSLOP_DEBUG=gpuflush: the queued jobs' time waiting for the renderer's
 * thread and running there (ns), every 5 s; this thread's own counts */
static struct { uint64_t n, wait, wait_max, run, run_max, next; } gl_tm;
static void gl_time(const GlJob *j, uint64_t t0, uint64_t t1)
{
    static int seen, on;
    if (!j->async || !debug_on("gpuflush", &seen, &on)) return;
    uint64_t w = t0 > j->t_post ? t0 - j->t_post : 0, r = t1 - t0;
    gl_tm.n++; gl_tm.wait += w; gl_tm.run += r;
    if (w > gl_tm.wait_max) gl_tm.wait_max = w;
    if (r > gl_tm.run_max) gl_tm.run_max = r;
    if (t1 < gl_tm.next) return;
    if (gl_tm.next)
        fprintf(stderr, "gpu3d: %llu queued jobs: waited for the renderer %.1f us on average, %.1f at most; "
                "ran %.1f us on average, %.1f at most\n", (unsigned long long)gl_tm.n,
                (double)gl_tm.wait / (double)gl_tm.n / 1e3, (double)gl_tm.wait_max / 1e3,
                (double)gl_tm.run / (double)gl_tm.n / 1e3, (double)gl_tm.run_max / 1e3);
    uint64_t nx = t1 + 5000000000ULL;
    memset(&gl_tm, 0, sizeof gl_tm);
    gl_tm.next = nx;
}
static void do_submit(void *p);
static void do_submit_async(void *p);
/* The queries checked (see gq_id): a fence of context 0 after the work that
 * ran, if none is out, and the retired ones handled. */
static void gl_check(void)
{
    if (gq_need && !gq_out) {
        gq_id = gq_id >= 0x7FFFFFFFu ? 1 : gq_id + 1;   /* virglrenderer takes an int */
        virgl_renderer_force_ctx_0();
        if (!virgl_renderer_create_fence((int)gq_id, 0)) gq_out = gq_id;
        gq_need = 0;
    }
    virgl_renderer_poll();
    gq_at = host_ns();
    if (ATOM_XCHG(&cf_news, 0) && gpu3d_notify) gpu3d_notify();   /* held answers of retired context fences */
}
static void gl_main(void *unused)
{
    (void)unused;
    for (;;) {
        host_event_wait(gl_go, 5);
        ws_pump();
        uint32_t ran = (uint32_t)ATOM_LOAD(&gl_ran);
        if (ran == (uint32_t)ATOM_LOAD(&gl_posted)) {
            /* Idle: the queries checked (gl_check()), where a context
             * switch costs nothing. Not after every stream (each was one
             * wglMakeCurrent more on the job's way, 2026-12-26): while jobs
             * keep coming, at most every GQ_GAP_NS (below). */
            if (gpu3d_backend) gl_check();
            continue;
        }
        int any_async = 0;
        while (ran != (uint32_t)ATOM_LOAD(&gl_posted)) {
            GlJob *j = &gl_q[(ran + 1) % GL_JOBS];
            /* Every command starts in virglrenderer's own context 0, as QEMU
             * runs it: otherwise resources are created in whichever guest
             * context was current last, with its state (on WHP: an index
             * buffer bound in a context that refused it - GL_INVALID_OPERATION
             * in glBindBuffer, the guest's context failed, a black login
             * screen). A command stream switches to its guest context
             * itself: context 0 first only cost one wglMakeCurrent more (each
             * job made two or three; an empty fenced stream took 235-290 us
             * on an RTX 3080, 2026-12-26). */
            if (gpu3d_backend && j->fn != do_submit_async && j->fn != do_submit) virgl_renderer_force_ctx_0();
            uint64_t t0 = host_ns();
            GlJob jt = *j;            /* fn frees an async job's c; the slot is free after gl_ran */
            j->fn(j->c);
            uint64_t t1 = host_ns();
            gl_time(&jt, t0, t1);
            if (jt.async) gpu3d_ran_at = t1;
            any_async |= jt.async;
            ran++;
            ATOM_XCHG(&gl_ran, (long)ran);
            host_event_set(gl_done);
        }
        if (any_async && gpu3d_notify) gpu3d_notify();   /* fenced answers can go back */
        gq_need = 1;   /* after the answers: a guest waiting for a query keeps this thread busy */
        if (gpu3d_backend && host_ns() - gq_at >= GQ_GAP_NS) gl_check();
    }
}

static void gl_wait(uint32_t n)
{
    while ((int32_t)((uint32_t)ATOM_LOAD(&gl_ran) - n) < 0) host_event_wait(gl_done, 100);
}
/* Queue fn(c); its number. An async job's c is its own (malloc'd, freed by fn). */
static uint32_t gl_post(void (*fn)(void *), Call *c, int async, uint32_t bytes)
{
    uint32_t n = (uint32_t)ATOM_LOAD(&gl_posted) + 1;
    for (;;) {   /* room: a free slot, and not too many stream bytes waiting */
        uint32_t ran = (uint32_t)ATOM_LOAD(&gl_ran), waiting = 0;
        for (uint32_t k = ran + 1; k != n; k++) waiting += gl_q[k % GL_JOBS].bytes;
        if (n - ran <= GL_JOBS && (waiting == 0 || waiting + bytes <= GL_ASYNC_BYTES)) break;
        host_event_wait(gl_done, 100);
    }
    GlJob *j = &gl_q[n % GL_JOBS];
    j->fn = fn; j->c = c; j->async = async; j->bytes = bytes; j->t_post = host_ns();
    ATOM_XCHG(&gl_posted, (long)n);
    host_event_set(gl_go);
    return n;
}
/* Run fn(arg) on the renderer's thread and wait for it. */
static void gl_run(void (*fn)(void *), void *arg)
{
    gl_wait(gl_post(fn, (Call *)arg, 0, 0));
}

/* ---------------------------------------------------------- the backend */
struct Call {
    int rc;
    uint32_t a, b, c, x, y, z, w, h, d, level, stride, lstride, n, e, f, g;
    uint64_t off;
    const void *p;
    void *q;
};

static uint32_t cap_ver[CAPSET_IDS], cap_size[CAPSET_IDS];   /* by capset id: VIRGL, VIRGL2, VENUS */
static const uint32_t cap_ids[] = { CAPSET_VIRGL, CAPSET_VIRGL2, CAPSET_VENUS };
static uint32_t be_capset_count(void)
{
    uint32_t n = 0;
    for (size_t i = 0; i < sizeof cap_ids / sizeof cap_ids[0]; i++) n += cap_size[cap_ids[i]] != 0;
    return n;
}
static uint32_t be_capset_id(uint32_t index)   /* the index-th capset with a size, in cap_ids' order */
{
    for (size_t i = 0; i < sizeof cap_ids / sizeof cap_ids[0]; i++)
        if (cap_size[cap_ids[i]] && index-- == 0) return cap_ids[i];
    return 0;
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
    /* the caps queries include ones a core profile refuses
     * (GL_ALIASED_POINT_SIZE_RANGE: GL_INVALID_ENUM on Intel's driver); the
     * error would wait in context 0 and be counted against a later command */
    while (glGetError() != GL_NO_ERROR) {}
}
static uint32_t be_capset(uint32_t id, uint32_t version, uint8_t *buf, uint32_t cap)
{
    if ((id != CAPSET_VIRGL && id != CAPSET_VIRGL2 && id != CAPSET_VENUS) || !cap_size[id]) return 0;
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
    uint32_t n = (uint32_t)strlen((const char *)c->p);
    c->rc = c->b ? virgl_renderer_context_create_with_flags(c->a, c->b & VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK, n,
                                                            (const char *)c->p)
                 : virgl_renderer_context_create(c->a, n, (const char *)c->p);
}
static int be_ctx_create(uint32_t ctx_id, const char *debug_name, uint32_t context_init)
{
    /* a context type (CONTEXT_INIT, -gpu3d venus): one of this renderer's capsets */
    if (context_init && (context_init >= CAPSET_IDS || !cap_size[context_init])) return -1;
    int slot = -1;
    if (context_init) {   /* its fences are counted (cb_ctx_fence) */
        for (int i = 0; i < CF_CTX && slot < 0; i++) if (!ATOM_LOAD(&cf_tab[i].ctx)) slot = i;
        if (slot < 0) return -1;
        for (int r = 0; r < CF_RINGS; r++) ATOM_XCHG(&cf_tab[slot].last[r], 0);
        ATOM_XCHG(&cf_tab[slot].ctx, (long)ctx_id);
    }
    Call c = { 0 };
    c.a = ctx_id; c.b = context_init; c.p = debug_name;
    gl_run(do_ctx_create, &c);
    if (c.rc && slot >= 0) ATOM_XCHG(&cf_tab[slot].ctx, 0);
    return c.rc;
}
static void do_ctx_destroy(void *p) { virgl_renderer_context_destroy(((Call *)p)->a); }
static void be_ctx_destroy(uint32_t ctx_id)
{
    Call c = { 0 };
    c.a = ctx_id;
    gl_run(do_ctx_destroy, &c);
    for (int i = 0; i < CF_CTX; i++) if ((uint32_t)ATOM_LOAD(&cf_tab[i].ctx) == ctx_id) ATOM_XCHG(&cf_tab[i].ctx, 0);
}

/* ---- blobs and context fences (-gpu3d venus) */
static void do_blob_create(void *p)
{
    Call *c = p;
    struct virgl_renderer_resource_create_blob_args a;
    memset(&a, 0, sizeof a);
    a.res_handle = c->a; a.ctx_id = c->b; a.blob_mem = c->c; a.blob_flags = c->e;
    a.blob_id = c->off; a.size = *(const uint64_t *)c->p;
    a.iovecs = (const struct iovec *)c->q; a.num_iovs = c->n;
    c->rc = virgl_renderer_resource_create_blob(&a);
}
static int be_blob_create(uint32_t res_id, uint32_t ctx_id, uint32_t blob_mem, uint32_t blob_flags,
                          uint64_t blob_id, uint64_t size, const Gpu3dIov *iov, uint32_t n)
{
    /* virglrenderer keeps a guest blob's iovec array as its backing, as
     * attach_iov's: handed back (and freed) by res_detach, which the device
     * calls before the unref */
    struct iovec *v = NULL;
    if (n) {
        if (!(v = (struct iovec *)malloc((size_t)n * sizeof *v))) return -1;
        for (uint32_t i = 0; i < n; i++) { v[i].iov_base = iov[i].base; v[i].iov_len = iov[i].len; }
    }
    Call c = { 0 };
    c.a = res_id; c.b = ctx_id; c.c = blob_mem; c.e = blob_flags; c.off = blob_id; c.p = &size; c.q = v; c.n = n;
    gl_run(do_blob_create, &c);
    if (c.rc) free(v);
    return c.rc;
}
static void do_blob_map(void *p)
{
    Call *c = p;
    void *m = NULL;
    uint64_t len = 0;
    uint32_t info = 0;
    c->rc = virgl_renderer_resource_map(c->a, &m, &len);
    if (!c->rc && virgl_renderer_resource_get_map_info(c->a, &info)) info = 0;
    c->q = m; c->off = len; c->b = info;
}
static int be_blob_map(uint32_t res_id, void **host, uint64_t *len, uint32_t *map_info)
{
    Call c = { 0 };
    c.a = res_id;
    gl_run(do_blob_map, &c);
    if (c.rc) return -1;
    *host = c.q; *len = c.off;
    /* none: virglrenderer could not say; the memory is ordinary (memfd, cached) */
    *map_info = (c.b & VIRGL_RENDERER_MAP_CACHE_MASK) ? (c.b & VIRGL_RENDERER_MAP_CACHE_MASK) : VIRGL_RENDERER_MAP_CACHE_CACHED;
    return 0;
}
static void do_blob_unmap(void *p) { Call *c = p; c->rc = virgl_renderer_resource_unmap(c->a); }
static int be_blob_unmap(uint32_t res_id) { Call c = { 0 }; c.a = res_id; gl_run(do_blob_unmap, &c); return c.rc; }
/* A context fence, queued (the guest's answer waits for it: the device
 * looks at be_ctx_fence_done()). Not mergeable: every one retires with a
 * callback. */
static void do_ctx_fence(void *p)
{
    Call *c = p;
    if (virgl_renderer_context_create_fence(c->a, 0, c->b, c->off)) {
        cb_ctx_fence(NULL, c->a, c->b, c->off);   /* refused: retired at once, so the answer is not held for ever */
        static unsigned said;
        if (said < 8) fprintf(stderr, "vslop: gpu3d: the renderer refused a fence of context %u%s\n", c->a,
                              ++said == 8 ? "; no more of these" : "");
    }
    free(c);
}
static int be_ctx_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
    if (ring_idx >= CF_RINGS) return -1;
    Call *c = (Call *)calloc(1, sizeof *c);
    if (!c) return -1;
    c->a = ctx_id; c->b = ring_idx; c->off = fence_id;
    return gl_post(do_ctx_fence, c, 1, 0) ? 0 : -1;
}
static int be_ctx_fence_done(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
    if (ring_idx >= CF_RINGS) return 1;
    for (int i = 0; i < CF_CTX; i++)
        if ((uint32_t)ATOM_LOAD(&cf_tab[i].ctx) == ctx_id)
            return (int32_t)((uint32_t)ATOM_LOAD(&cf_tab[i].last[ring_idx]) - (uint32_t)fence_id) >= 0;
    return 1;   /* the context is gone: nothing will retire it */
}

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

/* A queued transfer (a fenced TRANSFER_TO/FROM_HOST_3D): the vCPU does not
 * wait for the copy. A refusal cannot be answered any more; the first ones
 * are said here (before, the guest got INVALID_PARAMETER, which Linux only
 * logs). */
static void do_transfer_async(void *p)
{
    Call *c = p;
    do_transfer(c);
    static unsigned said;
    if (c->rc && said < 8)
        fprintf(stderr, "vslop: gpu3d: the renderer refused a queued transfer %s resource %u (%d)%s\n",
                c->n ? "to" : "from", c->b, c->rc, ++said == 8 ? "; no more of these" : "");
    free(c);
}
static uint32_t be_transfer_async(uint32_t ctx_id, uint32_t res_id, int to_host,
                                  uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                                  uint32_t level, uint64_t offset, uint32_t stride, uint32_t layer_stride)
{
    Call *c = (Call *)calloc(1, sizeof *c);
    if (!c) return 0;
    c->a = ctx_id; c->b = res_id; c->n = to_host ? 1u : 0u;
    c->x = x; c->y = y; c->z = z; c->w = w; c->h = h; c->d = d;
    c->level = level; c->off = offset; c->stride = stride; c->lstride = layer_stride;
    return gl_post(do_transfer_async, c, 1, 0);
}

static void do_submit(void *p)
{
    Call *c = p;
    c->rc = virgl_renderer_submit_cmd(c->q, (int)c->a, (int)(c->n / 4));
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

/* A queued stream: its Call and its bytes are the job's own. A refusal
 * is told to the device (be_done()); the guest's context goes on as
 * virglrenderer leaves it, as with a refused submit before. */
static void do_submit_async(void *p)
{
    Call *c = p;
    if (virgl_renderer_submit_cmd(c->q, (int)c->a, (int)(c->n / 4))) ATOM_XCHG(&gl_failed, (long)c->a);
    free(c->q);
    free(c);
}
static uint32_t be_submit_async(uint32_t ctx_id, void *cmds, uint32_t bytes)
{
    Call *c = (Call *)calloc(1, sizeof *c);
    if (!c || (bytes & 3u)) { free(c); free(cmds); return 0; }
    c->a = ctx_id; c->n = bytes; c->q = cmds;   /* the device's copy, 4-byte aligned (malloc) */
    return gl_post(do_submit_async, c, 1, bytes);
}
static uint32_t be_done(uint32_t *failed_ctx)
{
    *failed_ctx = (uint32_t)ATOM_XCHG(&gl_failed, 0);
    return (uint32_t)ATOM_LOAD(&gl_ran);
}
static void be_wait(uint32_t job) { gl_wait(job); }

static void do_read_rect(void *p)
{
    Call *c = p;
    struct virgl_box box = { c->x, c->y, 0, c->w, c->h, 1 };
    struct iovec iov = { c->q, (size_t)c->w * c->h * 4 };
    c->rc = virgl_renderer_transfer_read_iov(c->b, 0, 0, c->w * 4, 0, &box, 0, &iov, 1);
}
/* The screen's read-back queued (RESOURCE_FLUSH): the vCPU does not wait
 * for the host GPU to finish the frame and copy it back. */
static void do_read_rect_async(void *p)
{
    do_read_rect(p);
    free(p);
}
static uint32_t be_read_rect_async(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{
    Call *c = (Call *)calloc(1, sizeof *c);
    if (!c) return 0;
    c->b = res_id; c->x = x; c->y = y; c->w = w; c->h = h; c->q = dst;
    return gl_post(do_read_rect_async, c, 1, 0);
}
static int be_read_rect(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *dst)
{
    Call c = { 0 };
    c.b = res_id; c.x = x; c.y = y; c.w = w; c.h = h; c.q = dst;
    gl_run(do_read_rect, &c);
    return c.rc;
}

/* A snapshot's read-back and upload: the explicit iov makes virglrenderer
 * copy between the resource and buf, not the attached backing (as
 * do_read_rect does). Context 0: the renderer's own. */
static void do_res_io(void *p)
{
    Call *c = p;
    struct virgl_box box = { c->x, c->y, c->z, c->w, c->h, c->d };
    struct iovec iov = { c->q, (size_t)c->off };
    if (c->n)
        c->rc = virgl_renderer_transfer_write_iov(c->b, 0, (int)c->level, c->stride, c->lstride, &box, 0, &iov, 1);
    else
        c->rc = virgl_renderer_transfer_read_iov(c->b, 0, c->level, c->stride, c->lstride, &box, 0, &iov, 1);
    /* a format the driver cannot read back may leave an error in context 0 */
    while (glGetError() != GL_NO_ERROR) {}
}
static int be_res_io(uint32_t res_id, int write, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
                     uint32_t w, uint32_t h, uint32_t d, uint32_t stride, uint32_t layer_stride,
                     void *buf, size_t len)
{
    Call c = { 0 };
    c.b = res_id; c.n = write ? 1u : 0u; c.level = level;
    c.x = x; c.y = y; c.z = z; c.w = w; c.h = h; c.d = d;
    c.stride = stride; c.lstride = layer_stride; c.q = buf; c.off = len;
    gl_run(do_res_io, &c);
    return c.rc;
}

static Gpu3dBackend gpu3d_virgl = {
    be_capset_count, be_capset_info, be_capset,
    be_ctx_create, be_ctx_destroy,
    be_res_create, be_res_unref,
    be_res_attach, be_res_detach,
    be_ctx_attach_res, be_ctx_detach_res,
    be_transfer, be_submit, be_read_rect, be_res_io,
    be_submit_async, be_done, be_wait, be_read_rect_async, be_transfer_async,
    NULL, NULL, NULL, NULL, NULL,          /* blobs: set by gpu3d_host_init() when Venus started */
};

static void do_init(void *p)
{
    Call *c = p;
    c->rc = -1;
    const char *dbg = getenv("VSLOP_GPU3D_DEBUG");
    ws_debug = dbg && *dbg && strcmp(dbg, "0");
    if (ws_debug) vlog(LOG_NOTE, "gpu3d: VSLOP_GPU3D_DEBUG: debug GL contexts, GL errors explained on stderr\n");
    if (ws_init()) { vlog(LOG_WARN, "gpu3d: no OpenGL on this host\n"); return; }
    /* core-profile contexts, as QEMU runs it (the compatibility profile
     * takes old paths - glDrawPixels uploads - that Intel's Windows driver
     * refused with GL_INVALID_VALUE); the vertex array object that a strict
     * core profile wants is cb_current()'s */
    int flags = 0;
#if defined(GPU3D_VENUS)
    if (g_gpu3d == 2) flags |= VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER;   /* the server: cb_server_fd */
#endif
    if (virgl_renderer_init(&gl_cookie, flags, &gl_cbs)) {
        vlog(LOG_WARN, "gpu3d: virglrenderer did not start (it needs OpenGL 3.3 or later%s)\n",
             flags ? ", and for Venus its render server" : "");
        return;
    }
    for (size_t i = 0; i < sizeof cap_ids / sizeof cap_ids[0]; i++)
        virgl_renderer_get_cap_set(cap_ids[i], &cap_ver[cap_ids[i]], &cap_size[cap_ids[i]]);
    if (g_gpu3d != 2) cap_size[CAPSET_VENUS] = 0;
    ws_debug_live = 1;                     /* the format probes are over */
    c->rc = cap_size[CAPSET_VIRGL] ? 0 : -1;
    if (c->rc == 0) ws_ss_hook();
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
    if (cap_size[CAPSET_VENUS]) {   /* -gpu3d venus with Venus running: blobs and context types */
        gpu3d_virgl.blob_create = be_blob_create;
        gpu3d_virgl.blob_map = be_blob_map;
        gpu3d_virgl.blob_unmap = be_blob_unmap;
        gpu3d_virgl.ctx_fence = be_ctx_fence;
        gpu3d_virgl.ctx_fence_done = be_ctx_fence_done;
    } else if (g_gpu3d == 2)
        vlog(LOG_WARN, "gpu3d: -gpu3d venus: %s; the guest gets OpenGL only (no Vulkan)",
#if defined(GPU3D_VENUS)
             "Venus did not start in virglrenderer (no Vulkan driver on the host?)"
#else
             "this build's virglrenderer has no Venus (Linux: tools/build_virgl_linux.sh builds it with Venus)"
#endif
        );
    gpu3d_backend = &gpu3d_virgl;
    g_sandbox_lite = "-gpu3d (the host GPU driver)";
    vlog(LOG_NOTE, "gpu3d: OpenGL 3D on (virglrenderer; capsets VIRGL %u bytes, VIRGL2 %u bytes%s)\n",
         cap_size[CAPSET_VIRGL], cap_size[CAPSET_VIRGL2], cap_size[CAPSET_VENUS] ? ", VENUS: Vulkan too" : "");
#else
    vlog(LOG_WARN, "gpu3d: this build has no 3D renderer (virglrenderer); -gpu3d on has no effect\n");
#endif
}
