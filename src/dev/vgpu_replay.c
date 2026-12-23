/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vgpu_replay.c - see vgpu_replay.h. The command numbers and layouts are
 * virglrenderer's virgl_protocol.h (MIT; 1.3.0, pinned in
 * tools/third_party.lock), written out here as numbers. */
#include "dev/vgpu_replay.h"

/* virgl_context_cmd */
enum {
    C_NOP, C_CREATE_OBJECT, C_BIND_OBJECT, C_DESTROY_OBJECT, C_SET_VIEWPORT, C_SET_FRAMEBUFFER,
    C_SET_VERTEX_BUFFERS, C_CLEAR, C_DRAW_VBO, C_INLINE_WRITE, C_SET_SAMPLER_VIEWS, C_SET_INDEX_BUFFER,
    C_SET_CONSTANT_BUFFER, C_SET_STENCIL_REF, C_SET_BLEND_COLOR, C_SET_SCISSOR, C_BLIT, C_COPY_REGION,
    C_BIND_SAMPLER_STATES, C_BEGIN_QUERY, C_END_QUERY, C_GET_QUERY_RESULT, C_SET_POLYGON_STIPPLE,
    C_SET_CLIP_STATE, C_SET_SAMPLE_MASK, C_SET_STREAMOUT_TARGETS, C_SET_RENDER_CONDITION,
    C_SET_UNIFORM_BUFFER, C_SET_SUB_CTX, C_CREATE_SUB_CTX, C_DESTROY_SUB_CTX, C_BIND_SHADER,
    C_SET_TESS_STATE, C_SET_MIN_SAMPLES, C_SET_SHADER_BUFFERS, C_SET_SHADER_IMAGES, C_MEMORY_BARRIER,
    C_LAUNCH_GRID, C_SET_FRAMEBUFFER_NO_ATTACH, C_TEXTURE_BARRIER, C_SET_ATOMIC_BUFFERS, C_SET_DEBUG_FLAGS,
    C_GET_QUERY_RESULT_QBO, C_TRANSFER3D, C_END_TRANSFERS, C_COPY_TRANSFER3D, C_SET_TWEAKS,
    C_CLEAR_TEXTURE, C_PIPE_RESOURCE_CREATE, C_PIPE_RESOURCE_SET_TYPE, C_GET_MEMORY_INFO,
    C_SEND_STRING_MARKER, C_LINK_SHADER,
    C_CREATE_VIDEO_CODEC, C_DESTROY_VIDEO_CODEC, C_CREATE_VIDEO_BUFFER, C_DESTROY_VIDEO_BUFFER,
    C_BEGIN_FRAME, C_DECODE_MACROBLOCK, C_DECODE_BITSTREAM, C_ENCODE_BITSTREAM, C_END_FRAME,
    C_CLEAR_SURFACE, C_GET_PIPE_RESOURCE_LAYOUT,
    C_MAX
};
/* virgl_object_type */
enum { O_SHADER = 4, O_SAMPLER_VIEW = 6, O_SURFACE = 8, O_QUERY = 9, O_STREAMOUT = 10, O_MSAA_SURFACE = 11 };
#define SHADER_CONT (1u << 31)          /* VIRGL_OBJ_SHADER_OFFSET_CONT: a shader's next packet */

enum { K_OBJ = 1, K_STATE = 2, K_QRUN = 3 };   /* entry kinds */
typedef struct {
    uint32_t k[4];          /* the key: kind << 24 | sub slot << 16 | command << 8 | object type; then selectors */
    uint32_t *w, n;         /* the command(s) as sent: n words (an object: its shader packets after the first) */
    uint8_t live, orphan, sub;
} Ent;
struct VgpuRp {
    Ent *e;
    uint32_t ne, cap, nlive;
    uint32_t *ht, hcap, hused;   /* key -> entry index + 1; 0 = empty */
    uint32_t sub[VGPU_RP_SUBS];
    uint8_t sub_on[VGPU_RP_SUBS];
    uint32_t cur;                /* the current sub-context's slot */
    uint64_t bytes;
    char why[160];               /* not empty: not replayable */
};
static uint64_t rp_total;        /* every record's bytes */
uint64_t vrp_total(void) { return rp_total; }

VgpuRp *vrp_new(void)
{
    VgpuRp *r = (VgpuRp *)calloc(1, sizeof *r);
    if (r) r->sub_on[0] = 1;     /* sub-context 0: made with the context, never destroyed */
    return r;
}
static void rp_clear(VgpuRp *r)
{
    for (uint32_t i = 0; i < r->ne; i++) free(r->e[i].w);
    free(r->e); free(r->ht);
    r->e = NULL; r->ht = NULL;
    r->ne = r->cap = r->nlive = r->hcap = r->hused = 0;
    rp_total -= r->bytes;
    r->bytes = 0;
}
void vrp_free(VgpuRp *r)
{
    if (!r) return;
    rp_clear(r);
    free(r);
}
void vrp_broken(VgpuRp *r, const char *why)
{
    if (!r || r->why[0]) return;
    snprintf(r->why, sizeof r->why, "%s", why);
    rp_clear(r);                 /* nothing of it will be replayed */
}

static uint32_t rp_hash(const uint32_t k[4])
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 4; i++) h = (h ^ k[i]) * 16777619u, h ^= h >> 15;
    return h;
}
static int rp_eq(const Ent *e, const uint32_t k[4])
{
    return e->live && !memcmp(e->k, k, sizeof e->k);
}
/* the live entry with key k: its index, or -1 */
static int64_t rp_find(const VgpuRp *r, const uint32_t k[4])
{
    if (!r->hcap) return -1;
    for (uint32_t i = rp_hash(k) & (r->hcap - 1), m = 0; m < r->hcap; i = (i + 1) & (r->hcap - 1), m++) {
        uint32_t v = r->ht[i];
        if (!v) return -1;
        if (rp_eq(&r->e[v - 1], k)) return v - 1;
    }
    return -1;
}
static void rp_kill(VgpuRp *r, uint32_t i)
{
    Ent *e = &r->e[i];
    if (!e->live) return;
    r->bytes -= (uint64_t)e->n * 4; rp_total -= (uint64_t)e->n * 4;
    free(e->w);
    e->w = NULL; e->n = 0; e->live = 0;
    r->nlive--;
}
/* Drop the dead entries and make the table again: 0 = out of memory. */
static int rp_rebuild(VgpuRp *r)
{
    uint32_t j = 0;
    for (uint32_t i = 0; i < r->ne; i++) if (r->e[i].live) r->e[j++] = r->e[i];
    r->ne = j;
    uint32_t hc = 1024;
    while (hc < 2 * (r->nlive + 1)) hc *= 2;
    uint32_t *t = (uint32_t *)calloc(hc, sizeof *t);
    if (!t) return 0;
    free(r->ht);
    r->ht = t; r->hcap = hc; r->hused = 0;
    for (uint32_t i = 0; i < r->ne; i++) {
        uint32_t h = rp_hash(r->e[i].k) & (hc - 1);
        while (t[h]) h = (h + 1) & (hc - 1);
        t[h] = i + 1;
        r->hused++;
    }
    return 1;
}
/* Keep c (n words) under key k, after every entry kept so far; a live
 * entry with the same key goes. */
static void rp_put(VgpuRp *r, const uint32_t k[4], const uint32_t *c, uint32_t n)
{
    int64_t old = rp_find(r, k);
    if (old >= 0) rp_kill(r, (uint32_t)old);
    if ((uint64_t)n * 4 > VGPU_RP_BYTES - rp_total) {
        vrp_broken(r, "it keeps more than 64 MB of 3D state (the most a snapshot saves)");
        return;
    }
    if (r->nlive >= VGPU_RP_ENTRIES) {
        vrp_broken(r, "it holds more than 65536 objects and state settings (the most a snapshot saves)");
        return;
    }
    /* dead entries past the live ones, or the table filling up: compact */
    if ((r->ne - r->nlive > r->nlive + 1024 || (r->hused + 1) * 4 > r->hcap * 3) && !rp_rebuild(r)) {
        vrp_broken(r, "out of memory while recording it");
        return;
    }
    if (r->ne == r->cap) {
        uint32_t nc = r->cap ? r->cap * 2 : 256;
        Ent *ne = (Ent *)realloc(r->e, (size_t)nc * sizeof *ne);
        if (!ne) { vrp_broken(r, "out of memory while recording it"); return; }
        r->e = ne; r->cap = nc;
    }
    uint32_t *w = (uint32_t *)malloc((size_t)n * 4);
    if (!w) { vrp_broken(r, "out of memory while recording it"); return; }
    memcpy(w, c, (size_t)n * 4);
    Ent *e = &r->e[r->ne];
    memset(e, 0, sizeof *e);
    memcpy(e->k, k, sizeof e->k);
    e->w = w; e->n = n; e->live = 1; e->sub = (uint8_t)(k[0] >> 16);
    uint32_t h = rp_hash(k) & (r->hcap - 1);
    while (r->ht[h] && r->e[r->ht[h] - 1].live && !rp_eq(&r->e[r->ht[h] - 1], k)) h = (h + 1) & (r->hcap - 1);
    if (!r->ht[h]) r->hused++;
    r->ht[h] = r->ne + 1;        /* an empty slot, or one whose entry is dead or has this key */
    r->ne++; r->nlive++;
    r->bytes += (uint64_t)n * 4; rp_total += (uint64_t)n * 4;
}

/* The words of command w (n words with its header) that name an object
 * (is_res 0) or a resource (is_res 1), each to fn. */
typedef void (*RefFn)(uint32_t *word, int is_res, void *arg);
static void rp_refs(uint32_t *w, uint32_t n, RefFn fn, void *arg)
{
    uint32_t cmd = w[0] & 0xFFu, obj = (w[0] >> 8) & 0xFFu, len = n - 1, i;
    switch (cmd) {
    case C_CREATE_OBJECT:
        if ((obj == O_SURFACE || obj == O_MSAA_SURFACE || obj == O_SAMPLER_VIEW || obj == O_STREAMOUT) && len >= 2) fn(&w[2], 1, arg);
        else if (obj == O_QUERY && len >= 4) fn(&w[4], 1, arg);
        break;
    case C_BIND_OBJECT: case C_SET_RENDER_CONDITION: case C_BIND_SHADER: case C_BEGIN_QUERY:
        if (len >= 1) fn(&w[1], 0, arg);
        break;
    case C_SET_FRAMEBUFFER: case C_SET_STREAMOUT_TARGETS: for (i = 2; i <= len; i++) fn(&w[i], 0, arg); break;
    case C_SET_SAMPLER_VIEWS: case C_BIND_SAMPLER_STATES: for (i = 3; i <= len; i++) fn(&w[i], 0, arg); break;
    case C_SET_VERTEX_BUFFERS: for (i = 3; i <= len; i += 3) fn(&w[i], 1, arg); break;
    case C_SET_INDEX_BUFFER: if (len >= 1) fn(&w[1], 1, arg); break;
    case C_SET_UNIFORM_BUFFER: if (len >= 5) fn(&w[5], 1, arg); break;
    case C_SET_SHADER_BUFFERS: for (i = 5; i <= len; i += 3) fn(&w[i], 1, arg); break;
    case C_SET_SHADER_IMAGES: for (i = 7; i <= len; i += 5) fn(&w[i], 1, arg); break;
    case C_SET_ATOMIC_BUFFERS: for (i = 4; i <= len; i += 3) fn(&w[i], 1, arg); break;
    default: break;
    }
}
typedef struct { uint32_t id; int is_res, hit; } Patch;
static void rp_patch_fn(uint32_t *word, int is_res, void *arg)
{
    Patch *p = (Patch *)arg;
    if (is_res == p->is_res && *word == p->id) { *word = 0; p->hit = 1; }
}
static void rp_orphan_fn(uint32_t *word, int is_res, void *arg)
{
    Patch *p = (Patch *)arg;
    if (is_res && *word == p->id) p->hit = 1;
}
/* Object handle h of sub slot s is gone: kept state naming it gets 0. */
static void rp_obj_gone(VgpuRp *r, uint32_t s, uint32_t h)
{
    if (!h) return;
    for (uint32_t i = 0; i < r->ne; i++) {
        Ent *e = &r->e[i];
        if (!e->live || e->sub != s || (e->k[0] >> 24) == K_OBJ) continue;
        Patch p = { h, 0, 0 };
        rp_refs(e->w, e->n, rp_patch_fn, &p);
    }
}
void vrp_res_gone(VgpuRp *r, uint32_t res)
{
    if (!r || !res) return;
    for (uint32_t i = 0; i < r->ne; i++) {
        Ent *e = &r->e[i];
        if (!e->live) continue;
        Patch p = { res, 1, 0 };
        if ((e->k[0] >> 24) == K_OBJ) {          /* made on it: cannot be made again */
            rp_refs(e->w, e->n, rp_orphan_fn, &p);
            if (p.hit) e->orphan = 1;
        } else rp_refs(e->w, e->n, rp_patch_fn, &p);
    }
}

static int rp_sub_find(const VgpuRp *r, uint32_t id)
{
    for (uint32_t s = 0; s < VGPU_RP_SUBS; s++) if (r->sub_on[s] && r->sub[s] == id) return (int)s;
    return -1;
}
static void rp_key(uint32_t k[4], VgpuRp *r, uint32_t kind, uint32_t cmd, uint32_t obj, uint32_t a, uint32_t b, uint32_t c)
{
    k[0] = kind << 24 | r->cur << 16 | cmd << 8 | (obj & 0xFFu);
    k[1] = a; k[2] = b; k[3] = c;
}

static const char *rp_name(uint32_t cmd)
{
    if (cmd == C_PIPE_RESOURCE_CREATE || cmd == C_PIPE_RESOURCE_SET_TYPE) return "a blob resource command";
    if (cmd >= C_CREATE_VIDEO_CODEC && cmd <= C_END_FRAME) return "a video codec command";
    return "a command this vslop does not know";
}

/* One command c of n words (header included, n >= 1). */
static void rp_cmd(VgpuRp *r, const uint32_t *c, uint32_t n)
{
    uint32_t cmd = c[0] & 0xFFu, obj = (c[0] >> 8) & 0xFFu, len = n - 1;
    uint32_t w1 = len >= 1 ? c[1] : 0, w2 = len >= 2 ? c[2] : 0, k[4];
    int64_t at;
    switch (cmd) {
    case C_CREATE_SUB_CTX: {
        if (len != 1 || rp_sub_find(r, w1) >= 0) return;   /* vrend: a second one is ignored */
        uint32_t s;
        for (s = 1; s < VGPU_RP_SUBS && r->sub_on[s]; s++) {}
        if (s == VGPU_RP_SUBS) { vrp_broken(r, "it has more than 64 GL contexts (the most a snapshot saves)"); return; }
        r->sub_on[s] = 1; r->sub[s] = w1;
        return; }
    case C_SET_SUB_CTX: {
        int s = len == 1 ? rp_sub_find(r, w1) : -1;
        if (s >= 0) r->cur = (uint32_t)s;          /* vrend: an unknown one changes nothing */
        return; }
    case C_DESTROY_SUB_CTX: {
        int s = len == 1 && w1 ? rp_sub_find(r, w1) : -1;   /* vrend never destroys sub-context 0 */
        if (s <= 0) return;
        for (uint32_t i = 0; i < r->ne; i++) if (r->e[i].live && r->e[i].sub == (uint32_t)s) rp_kill(r, i);
        r->sub_on[s] = 0; r->sub[s] = 0;
        if (r->cur == (uint32_t)s) r->cur = 0;
        return; }
    case C_CREATE_OBJECT:
        if (len < 1) return;
        rp_key(k, r, K_OBJ, 0, 0, w1, 0, 0);
        if (obj == O_SHADER && len >= 3 && (c[3] & SHADER_CONT)) {   /* the rest of a long shader's text */
            at = rp_find(r, k);
            if (at < 0) { vrp_broken(r, "a shader was continued that was never started"); return; }
            Ent *e = &r->e[at];
            if ((uint64_t)n * 4 > VGPU_RP_BYTES - rp_total) { vrp_broken(r, "it keeps more than 64 MB of 3D state (the most a snapshot saves)"); return; }
            uint32_t *nw = (uint32_t *)realloc(e->w, ((size_t)e->n + n) * 4);
            if (!nw) { vrp_broken(r, "out of memory while recording it"); return; }
            memcpy(nw + e->n, c, (size_t)n * 4);
            e->w = nw; e->n += n;
            r->bytes += (uint64_t)n * 4; rp_total += (uint64_t)n * 4;
            return;
        }
        rp_put(r, k, c, n);
        return;
    case C_DESTROY_OBJECT:
        if (len < 1) return;
        rp_key(k, r, K_OBJ, 0, 0, w1, 0, 0);
        if ((at = rp_find(r, k)) >= 0) rp_kill(r, (uint32_t)at);
        rp_key(k, r, K_QRUN, 0, 0, w1, 0, 0);
        if ((at = rp_find(r, k)) >= 0) rp_kill(r, (uint32_t)at);
        rp_obj_gone(r, r->cur, w1);
        return;
    case C_BEGIN_QUERY: rp_key(k, r, K_QRUN, 0, 0, w1, 0, 0); rp_put(r, k, c, n); return;
    case C_END_QUERY:
        rp_key(k, r, K_QRUN, 0, 0, w1, 0, 0);
        if ((at = rp_find(r, k)) >= 0) rp_kill(r, (uint32_t)at);
        return;
    /* bound state: the key is what selects the slots the command sets */
    case C_BIND_OBJECT: rp_key(k, r, K_STATE, cmd, obj, 0, 0, 0); break;
    case C_BIND_SHADER: rp_key(k, r, K_STATE, cmd, 0, w2, 0, 0); break;
    case C_SET_VIEWPORT: case C_SET_SCISSOR: case C_SET_ATOMIC_BUFFERS: rp_key(k, r, K_STATE, cmd, 0, w1, len, 0); break;
    case C_SET_SAMPLER_VIEWS: case C_BIND_SAMPLER_STATES: case C_SET_SHADER_BUFFERS: case C_SET_SHADER_IMAGES:
        rp_key(k, r, K_STATE, cmd, 0, w1, w2, len); break;
    case C_SET_CONSTANT_BUFFER: case C_SET_UNIFORM_BUFFER: rp_key(k, r, K_STATE, cmd, 0, w1, w2, 0); break;
    case C_SET_TWEAKS: rp_key(k, r, K_STATE, cmd, 0, w1, 0, 0); break;
    case C_SET_FRAMEBUFFER: case C_SET_VERTEX_BUFFERS: case C_SET_INDEX_BUFFER: case C_SET_STENCIL_REF:
    case C_SET_BLEND_COLOR: case C_SET_POLYGON_STIPPLE: case C_SET_CLIP_STATE: case C_SET_SAMPLE_MASK:
    case C_SET_STREAMOUT_TARGETS: case C_SET_RENDER_CONDITION: case C_SET_TESS_STATE: case C_SET_MIN_SAMPLES:
    case C_SET_FRAMEBUFFER_NO_ATTACH:
        rp_key(k, r, K_STATE, cmd, 0, 0, 0, 0); break;
    /* spent: what they did is in the resources' contents (read back at save) or gone */
    case C_NOP: case C_CLEAR: case C_DRAW_VBO: case C_INLINE_WRITE: case C_BLIT: case C_COPY_REGION:
    case C_GET_QUERY_RESULT: case C_MEMORY_BARRIER: case C_LAUNCH_GRID: case C_TEXTURE_BARRIER:
    case C_SET_DEBUG_FLAGS: case C_GET_QUERY_RESULT_QBO: case C_TRANSFER3D: case C_END_TRANSFERS:
    case C_COPY_TRANSFER3D: case C_CLEAR_TEXTURE: case C_GET_MEMORY_INFO: case C_SEND_STRING_MARKER:
    case C_LINK_SHADER: case C_CLEAR_SURFACE: case C_GET_PIPE_RESOURCE_LAYOUT:
        return;
    default: {
        char why[120];
        snprintf(why, sizeof why, "the guest sent %s (%u), which a snapshot cannot replay", rp_name(cmd), cmd);
        vrp_broken(r, why);
        return; }
    }
    rp_put(r, k, c, n);
}

void vrp_record(VgpuRp *r, const uint32_t *w, uint32_t n)
{
    if (!r || r->why[0]) return;
    uint32_t i = 0;
    while (i < n && !r->why[0]) {
        uint32_t len = w[i] >> 16;
        if ((uint64_t)i + len + 1 > n) break;    /* past the end: where vrend stops too */
        rp_cmd(r, w + i, len + 1);
        i += len + 1;
    }
}

int vrp_ok(const VgpuRp *r, char *why, size_t n)
{
    if (!r) { snprintf(why, n, "out of memory while recording it"); return 0; }
    if (r->why[0]) { snprintf(why, n, "%s", r->why); return 0; }
    for (uint32_t i = 0; i < r->ne; i++)
        if (r->e[i].live && r->e[i].orphan) {
            snprintf(why, n, "object %u was made on a resource the guest has freed since (it is being torn down)",
                     r->e[i].k[1]);
            return 0;
        }
    return 1;
}

typedef struct { int (*fn)(void *, uint32_t); void *arg; int ok; } RefWalk;
static void rp_ref_fn(uint32_t *word, int is_res, void *arg)
{
    RefWalk *rw = (RefWalk *)arg;
    if (is_res && *word && rw->ok && !rw->fn(rw->arg, *word)) rw->ok = 0;
}
int vrp_res_refs(const VgpuRp *r, int (*fn)(void *arg, uint32_t res), void *arg)
{
    RefWalk rw = { fn, arg, 1 };
    for (uint32_t i = 0; r && i < r->ne && rw.ok; i++)
        if (r->e[i].live) rp_refs(r->e[i].w, r->e[i].n, rp_ref_fn, &rw);
    return rw.ok;
}

/* The sub-contexts made, then each one's kept commands in the order they
 * were last sent, then the current sub-context set again. */
uint32_t *vrp_stream(const VgpuRp *r, uint32_t *bytes)
{
    uint64_t nw = 2;
    for (uint32_t s = 0; s < VGPU_RP_SUBS; s++) if (r->sub_on[s]) nw += s ? 4 : 2;
    for (uint32_t i = 0; i < r->ne; i++) if (r->e[i].live) nw += r->e[i].n;
    if (nw * 4 > VGPU_RP_BYTES + 4096) return NULL;   /* cannot be: the record is bounded */
    uint32_t *o = (uint32_t *)malloc((size_t)nw * 4), at = 0;
    if (!o) return NULL;
    for (uint32_t s = 1; s < VGPU_RP_SUBS; s++)
        if (r->sub_on[s]) { o[at++] = 1u << 16 | C_CREATE_SUB_CTX; o[at++] = r->sub[s]; }
    for (uint32_t s = 0; s < VGPU_RP_SUBS; s++) {
        if (!r->sub_on[s]) continue;
        o[at++] = 1u << 16 | C_SET_SUB_CTX; o[at++] = r->sub[s];
        for (uint32_t i = 0; i < r->ne; i++)
            if (r->e[i].live && r->e[i].sub == s) { memcpy(o + at, r->e[i].w, (size_t)r->e[i].n * 4); at += r->e[i].n; }
    }
    o[at++] = 1u << 16 | C_SET_SUB_CTX; o[at++] = r->sub[r->cur];
    *bytes = at * 4;
    return o;
}

int vrp_stream_check(const uint8_t *p, uint64_t bytes)
{
    if ((bytes & 3u) || bytes > VGPU_RP_BYTES + 4096) return 0;
    uint64_t n = bytes / 4, i = 0;
    while (i < n) {
        uint32_t h;
        memcpy(&h, p + i * 4, 4);
        uint32_t cmd = h & 0xFFu, len = h >> 16;
        if (len > n - i - 1) return 0;            /* runs past the end */
        switch (cmd) {
        case C_CREATE_SUB_CTX: case C_SET_SUB_CTX: case C_CREATE_OBJECT: case C_BEGIN_QUERY:
        case C_BIND_OBJECT: case C_BIND_SHADER: case C_SET_VIEWPORT: case C_SET_SCISSOR: case C_SET_ATOMIC_BUFFERS:
        case C_SET_SAMPLER_VIEWS: case C_BIND_SAMPLER_STATES: case C_SET_SHADER_BUFFERS: case C_SET_SHADER_IMAGES:
        case C_SET_CONSTANT_BUFFER: case C_SET_UNIFORM_BUFFER: case C_SET_TWEAKS: case C_SET_FRAMEBUFFER:
        case C_SET_VERTEX_BUFFERS: case C_SET_INDEX_BUFFER: case C_SET_STENCIL_REF: case C_SET_BLEND_COLOR:
        case C_SET_POLYGON_STIPPLE: case C_SET_CLIP_STATE: case C_SET_SAMPLE_MASK: case C_SET_STREAMOUT_TARGETS:
        case C_SET_RENDER_CONDITION: case C_SET_TESS_STATE: case C_SET_MIN_SAMPLES: case C_SET_FRAMEBUFFER_NO_ATTACH:
            break;
        default: return 0;                         /* nothing a replay holds: no draws, copies, transfers */
        }
        i += (uint64_t)len + 1;
    }
    return 1;
}
