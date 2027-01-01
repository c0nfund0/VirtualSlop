/* SPDX-License-Identifier: GPL-3.0-or-later */
/* agent.c - see agent.h. */
#include "ctl/agent.h"
#include "core/base.h"
#include "ctl/agent_proto.h"
#include "dev/dev_pm.h"
#include "dev/dev_virtio_serial.h"
#include "dev/dev_virtiofs.h"
#include <time.h>

#define AGENT_OQ        ((2u << 20) + AGP_CHUNK + 64u)   /* bytes waiting for the guest's buffers */
#define AGENT_PUMP_MAX  (1u << 20)                       /* file bytes read per poll */
#define AGENT_LOG       8
#define AGENT_DEF_DIR   "vslop-transfer"
#define AG_NS           1000000000ull
#define AG_STILL_NS     (30 * AG_NS)     /* no poll for this long: the VM stood still (host sleep, a pause) */
#define AG_JUMP_NS      (5 * AG_NS)      /* the host's wall clock moved this far against its monotonic one */

/* A file to send. Files dropped together (or one `drop`) are a batch:
 * batch_n files, the last one marked; a protocol 3 guest is told when a
 * batch begins and ends (it shows its folder then). */
typedef struct { char path[AGENT_PATH_MAX]; int in_dir; uint32_t batch, batch_n; int last; } AgentJob;

/* All of it under the device lock. */
static struct {
    int on;
    int clip, files;
    char dir[AGENT_PATH_MAX];
    int dir_default;
    HfsH root;                          /* the folder, opened on first use; HFS_NONE until then */
    /* the session: from the guest opening the port to closing it */
    int open, hello, broken;
    uint16_t gver;
    uint32_t gcaps;
    char gname[AGP_AGENT_NAME_MAX + 1];
    AgpDec dec;
    uint8_t *body;
    uint8_t *oq;                        /* output queue: bytes [oq_head, oq_head + oq_len) */
    uint32_t oq_head, oq_len;
    /* clipboard */
    char *clip_in;                      /* the guest's latest text */
    size_t clip_in_n;
    uint32_t clip_in_gen;
    uint64_t clip_has;                      /* the text the guest's clipboard holds, as far as known (0: not known):
                                             * its own last one or ours, whichever came later; never sent back */
    int clip_ask;                           /* the agent is new (a guest restart): clip_has may be gone there */
    /* a file coming from the guest */
    struct { int active; uint32_t id; uint64_t size, got; HfsH f; char name[AGP_NAME_OUT + 2]; char part[48]; } in;
    uint32_t refused_id; int refused;   /* FILE_DATA of a refused file: dropped quietly */
    uint64_t run_bytes;
    uint32_t run_files;                 /* files from the guest this run, at most AGENT_RUN_FILES */
    uint32_t received;
    /* files going to the guest */
    AgentJob q[AGENT_QUEUE];
    int qn;
    struct { int active, ended; uint32_t id; HfsH f; uint64_t size, sent; char name[AGP_NAME_OUT + 1]; uint32_t batch; int last; } out;
    uint32_t next_id;
    /* the batch being sent (agent_drop_state()): files done well or not;
     * begun: its DROP_BEGIN went to this session's guest */
    struct { uint32_t id, files, ok, failed, gen; int active, begun; } bt;
    uint32_t next_batch;
    /* seamless mode: watching = the window wants the guest's windows; the
     * latest list only (no queue), win_gen counts the lists taken */
    struct { int watching, have; uint32_t gen; AgpWinList l; } win;
    char log[AGENT_LOG][320];
    int logn;
    /* protocol 2 requests: at most one of each kind waiting (id 0: none) */
    struct { uint32_t id; uint64_t at; int state; } rq[AGENT_REQ_N];
    uint32_t next_rq;
    AgpIfList ifs;                      /* the guest's interfaces, as last reported */
    int ifs_ok;
    uint64_t ifs_at;
    int chain;                          /* agent_clean_shutdown() went through the agent */
    /* the guest's clock */
    int tsync_want, tsync_told;
    uint32_t tsync_auto;                /* id of an automatic TIME_SET waiting */
    uint64_t tsync_last, last_poll, wm_check;
    int64_t wm_off;                     /* wall clock - ag_awake(), at wm_check (an ag_awake() instant) */
    uint32_t dropped;                   /* answers nobody asked for */
    uint64_t hello_ans;                 /* host_ns() of the last answer to a repeated hello */
} ag = { .root = HFS_NONE };

/* The transport (agent.h): the virtio-serial port unless agent_init_on() named another. */
static const AgentTransport ag_vser_tr = { "port", vser_to_guest };
static const AgentTransport *ag_tr = &ag_vser_tr;

static uint64_t ag_clock_default(void) { return (uint64_t)time(NULL) * AG_NS; }
static uint64_t (*ag_clock)(void) = ag_clock_default;
void agent_set_clock(uint64_t (*utc_ns)(void)) { ag_clock = utc_ns ? utc_ns : ag_clock_default; }
/* The clock the wall clock is measured against for a jump: one that stops
 * while the host sleeps (host_ns() may not: QueryPerformanceCounter). */
static uint64_t (*ag_awake)(void) = host_ns;
void agent_set_awake_clock(uint64_t (*ns)(void)) { ag_awake = ns ? ns : host_ns; }

static uint64_t ag_hash(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull ^ n;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

#if defined(__MINGW32__)
#define AG_PRINTF(a, b) __attribute__((format(__MINGW_PRINTF_FORMAT, a, b)))
#elif defined(__GNUC__)
#define AG_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define AG_PRINTF(a, b)
#endif
static int ag_dbg(void) { static int seen = -1, on; return debug_on("agent", &seen, &on); }   /* VSLOP_DEBUG=agent */
static void ag_note(const char *fmt, ...) AG_PRINTF(1, 2);
static void ag_note(const char *fmt, ...)
{
    char *l = ag.log[ag.logn % AGENT_LOG];
    va_list a;
    va_start(a, fmt);
    vsnprintf(l, sizeof ag.log[0], fmt, a);
    va_end(a);
    ag.logn++;
    time_t now = time(NULL);   /* when: console.log has no times of its own */
    struct tm t;
    memset(&t, 0, sizeof t);
#ifdef _WIN32
    (void)localtime_s(&t, &now);
#else
    (void)localtime_r(&now, &t);
#endif
    fprintf(stderr, "vslop: agent: %s (%02d:%02d:%02d)\n", l, t.tm_hour, t.tm_min, t.tm_sec);
}

int agent_mode_parse(const char *s, int *mode)
{
    if (!strcmp(s, "both") || !strcmp(s, "on")) *mode = AGENT_BOTH;
    else if (!strcmp(s, "to-guest")) *mode = AGENT_TO_GUEST;
    else if (!strcmp(s, "from-guest")) *mode = AGENT_FROM_GUEST;
    else if (!strcmp(s, "off")) *mode = AGENT_OFF;
    else return 0;
    return 1;
}

/* ------------------------------------------------------------ output */
static uint32_t ag_oq_room(void) { return ag.oq ? AGENT_OQ - ag.oq_len : 0; }
/* One message, header and up to two body parts. 0 = no room (nothing queued). */
static int ag_send(uint16_t type, const void *a, uint32_t an, const void *b, uint32_t bn)
{
    uint32_t len = an + bn;
    if (!ag.open || ag.broken || (uint64_t)AGP_HDR + len > ag_oq_room()) return 0;
    if (ag.oq_head + ag.oq_len + AGP_HDR + len > AGENT_OQ) {   /* compact: the queue is linear */
        memmove(ag.oq, ag.oq + ag.oq_head, ag.oq_len);
        ag.oq_head = 0;
    }
    uint8_t *p = ag.oq + ag.oq_head + ag.oq_len;
    agp_put_hdr(p, type, len);
    if (an) memcpy(p + AGP_HDR, a, an);
    if (bn) memcpy(p + AGP_HDR + an, b, bn);
    ag.oq_len += AGP_HDR + len;
    return 1;
}
static void ag_flush(void)
{
    while (ag.oq_len) {
        uint32_t k = ag_tr->write(ag.oq + ag.oq_head, ag.oq_len);
        if (!k || k > ag.oq_len) break;   /* a transport taking more than it was given: nothing taken */
        ag.oq_head += k; ag.oq_len -= k;
    }
    if (!ag.oq_len) ag.oq_head = 0;
}
static void ag_send_done(uint32_t id, uint32_t status)
{
    uint8_t b[8];
    agp_p32(b, id); agp_p32(b + 4, status);
    ag_send(AGP_FILE_DONE, b, 8, NULL, 0);
}
static void ag_send_win_watch(int on)
{
    uint8_t b[4];
    agp_p32(b, on ? 1u : 0u);
    ag_send(AGP_WIN_WATCH, b, 4, NULL, 0);
}
static void ag_send_hello(uint32_t flags)
{
    uint8_t b[8];
    uint32_t caps = 0;
    if (ag.clip & AGENT_TO_GUEST) caps |= AGP_CAP_CLIP_TO_GUEST;
    if (ag.clip & AGENT_FROM_GUEST) caps |= AGP_CAP_CLIP_FROM_GUEST;
    if (ag.files & AGENT_TO_GUEST) caps |= AGP_CAP_FILES_TO_GUEST;
    if (ag.files & AGENT_FROM_GUEST) caps |= AGP_CAP_FILES_FROM_GUEST;
    agp_p16(b, AGP_VERSION); agp_p16(b + 2, flags); agp_p32(b + 4, caps);
    ag_send(AGP_HELLO, b, 8, "vslop", 5);
}

/* ------------------------------------------------------------ the folder */
static int ag_root(void)
{
    if (ag.root != HFS_NONE) return 1;
    HfsH r;
    if (ag.dir_default) {
        HfsH cwd;
        int ok = 0;
        if (hfs_root_open(".", &cwd) == 0) {
            int e = hfs_mkdir(cwd, AGENT_DEF_DIR, 0755);
            ok = (e == 0 || e == -VFS_EEXIST) && hfs_dir_open(cwd, AGENT_DEF_DIR, &r) == 0;
            hfs_close(cwd);
        }
        /* the sandbox (Landlock) gives no access to the working folder
         * itself, only to the folder agent_sandbox_dir() made in it */
        if (!ok && hfs_root_open(AGENT_DEF_DIR, &r)) return 0;
    } else if (hfs_root_open(ag.dir, &r)) return 0;
    ag.root = r;
    return 1;
}

/* ------------------------------------------------------------ files from the guest */
static void ag_in_drop(void)
{
    if (!ag.in.active) return;
    hfs_close(ag.in.f);
    hfs_unlink(ag.root, ag.in.part, 0);
    ag.in.active = 0;
}
static void ag_in_fail(uint32_t id, uint32_t status, const char *name)
{
    ag_note("file from the guest %s%s%srefused: %s", name ? "\"" : "", name ? name : "", name ? "\" " : "", agp_err_text(status));
    ag_send_done(id, status);
    ag.refused = 1; ag.refused_id = id;
}
static void ag_in_start(const uint8_t *b, uint32_t n)
{
    uint32_t id, nl;
    uint64_t size;
    const uint8_t *nm;
    char name[AGP_NAME_OUT + 2];
    if (!agp_parse_file_start(b, n, &id, &size, &nm, &nl)) { ag.broken = 1; return; }
    if (ag.in.active) {   /* a new file before the old one ended: the old one is dropped */
        ag_send_done(ag.in.id, AGP_E_PROTO);
        ag_in_drop();
    }
    ag.refused = 0;
    if (!(ag.files & AGENT_FROM_GUEST)) { ag_in_fail(id, AGP_E_REFUSED, NULL); return; }
    if (!agp_name_clean(nm, nl, name) || !agp_name_defuse(name, sizeof name)) { ag_in_fail(id, AGP_E_NAME, NULL); return; }
    if (ag.run_files >= AGENT_RUN_FILES) { ag_in_fail(id, AGP_E_LIMIT, name); return; }
    if (size > AGENT_FILE_MAX || size > AGENT_RUN_MAX - ag.run_bytes) { ag_in_fail(id, AGP_E_TOO_BIG, name); return; }
    if (!ag_root()) {
        ag_note("cannot open the folder %s for files from the guest", ag.dir);
        ag_in_fail(id, AGP_E_IO, name);
        return;
    }
    HfsStatfs st;
    if (hfs_statfs(ag.root, &st) == 0) {
        uint64_t freeb = st.bavail * (uint64_t)st.bsize;
        if (st.bsize && (freeb < AGENT_FREE_MIN || freeb - AGENT_FREE_MIN < size)) { ag_in_fail(id, AGP_E_NOSPACE, name); return; }
    }
    snprintf(ag.in.part, sizeof ag.in.part, ".vslop-partial-%u", (unsigned)id);
    HfsH f;
    int e = hfs_open(ag.root, ag.in.part, HFS_O_WRITE | HFS_O_CREATE | HFS_O_EXCL, 0644, &f);
    if (e == -VFS_EEXIST) {   /* left by an earlier run that ended mid-file: ours to replace */
        hfs_unlink(ag.root, ag.in.part, 0);
        e = hfs_open(ag.root, ag.in.part, HFS_O_WRITE | HFS_O_CREATE | HFS_O_EXCL, 0644, &f);
    }
    if (e) { ag_in_fail(id, AGP_E_IO, name); return; }
    ag.in.active = 1; ag.in.id = id; ag.in.size = size; ag.in.got = 0; ag.in.f = f;
    ag.run_files++;                     /* counted when started: refused ones too would let a guest spin */
    memcpy(ag.in.name, name, sizeof name);
}
static void ag_in_data(const uint8_t *b, uint32_t n)
{
    uint32_t id;
    if (n < 4) { ag.broken = 1; return; }
    id = agp_g32(b);
    if (!ag.in.active || id != ag.in.id) {
        if (!(ag.refused && id == ag.refused_id)) ag_send_done(id, AGP_E_PROTO);
        return;
    }
    uint32_t k = n - 4;
    if (k > ag.in.size - ag.in.got) { ag_send_done(id, AGP_E_PROTO); ag_in_drop(); return; }
    uint32_t put = 0;
    if (k && (hfs_pwrite(ag.in.f, ag.in.got, b + 4, k, &put) || put != k)) {
        ag_note("writing \"%s\" failed", ag.in.name);
        ag_send_done(id, AGP_E_IO);
        ag_in_drop();
        return;
    }
    ag.in.got += k;
    ag.run_bytes += k;
}
static void ag_in_end(uint32_t id)
{
    if (!ag.in.active || id != ag.in.id) { if (!(ag.refused && id == ag.refused_id)) ag_send_done(id, AGP_E_PROTO); return; }
    if (ag.in.got != ag.in.size) { ag_send_done(id, AGP_E_PROTO); ag_in_drop(); return; }
    hfs_close(ag.in.f);
    ag.in.active = 0;
    char final[AGP_NAME_OUT + 8];
    int e = -VFS_EEXIST;
    for (int k = 0; k < 100 && e == -VFS_EEXIST; k++) {
        if (k == 0) snprintf(final, sizeof final, "%s", ag.in.name);
        else if (!agp_name_variant(ag.in.name, k, final, sizeof final)) break;
        if (hfs_name_ok_host(final, strlen(final)) != 1) { e = -VFS_EINVAL; break; }
        e = hfs_rename(ag.root, ag.in.part, ag.root, final, HFS_RENAME_NOREPLACE);
    }
    if (e) {
        hfs_unlink(ag.root, ag.in.part, 0);
        ag_note("file from the guest \"%s\" could not be named (%s)", ag.in.name,
                e == -VFS_EEXIST ? "100 files of that name" : "not a valid name here");
        ag_send_done(id, e == -VFS_EEXIST ? AGP_E_IO : AGP_E_NAME);
        return;
    }
    ag.received++;
    ag_note("received \"%s\" (%llu bytes) into %s", final, (unsigned long long)ag.in.size, ag.dir);
    ag_send_done(id, AGP_E_OK);
}

/* ------------------------------------------------------------ files to the guest */
/* A job of the batch being sent is over (sent well, or not); after its
 * last one the guest hears the batch's end. */
static void ag_job_done(uint32_t batch, int last, int ok)
{
    if (!ag.bt.active || batch != ag.bt.id) return;
    if (ok) ag.bt.ok++; else ag.bt.failed++;
    if (!last) return;
    if (ag.bt.begun) {
        uint8_t b[8];
        agp_p32(b, ag.bt.id); agp_p32(b + 4, ag.bt.ok);
        ag_send(AGP_DROP_END, b, 8, NULL, 0);
    }
    if (ag.bt.files > 1 || !ag.bt.ok) ag_note("%u of %u file(s) sent to the guest", (unsigned)ag.bt.ok, (unsigned)ag.bt.files);
    ag.bt.active = 0; ag.bt.begun = 0;
    ag.bt.gen++;
}
/* The file being sent is over: ok = the guest took it. */
static void ag_out_close_ok(int ok)
{
    if (!ag.out.active) return;
    hfs_close(ag.out.f);
    ag.out.active = 0;
    ag_job_done(ag.out.batch, ag.out.last, ok);
}
static void ag_out_close(void) { ag_out_close_ok(0); }
/* The last path component (either separator: a Windows path may use both). */
static const char *ag_base(const char *p)
{
    const char *b = p;
    for (const char *s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}
/* Open the file a job names: its folder, then the name in it. 0 = ok, else
 * a reason. */
static const char *ag_open_job(const AgentJob *j, HfsH *f, const char **base)
{
    HfsH dir = HFS_NONE;
    const char *b = ag_base(j->path);
    *base = b;
    if (!*b) return "no file name";
    if (j->in_dir) {
        if (!ag_root()) return "the -agent-dir folder cannot be opened";
        dir = ag.root;
    } else {
        char d[AGENT_PATH_MAX];
        size_t dl = (size_t)(b - j->path);
        if (dl == 0) snprintf(d, sizeof d, ".");
        else { memcpy(d, j->path, dl); d[dl] = 0; if (dl > 1 && d[dl - 2] != ':') d[dl - 1] = 0; }   /* "C:\" keeps its separator */
        if (hfs_root_open(d, &dir)) return "its folder cannot be opened";
    }
    int e = hfs_open(dir, b, HFS_O_READ, 0, f);
    if (!j->in_dir) hfs_close(dir);
    if (e == -VFS_EISDIR) return "a folder (only files can be sent)";
    if (e == -VFS_EACCES || e == -VFS_ELOOP) return "a link or special file, or no permission (send the file itself)";
    if (e) return "cannot be opened";
    return NULL;
}
/* The first job of a batch: it becomes the batch being sent, and a
 * protocol 3 guest is told (again after a reconnect). */
static void ag_batch_start(const AgentJob *j)
{
    if (!ag.bt.active || ag.bt.id != j->batch) {
        if (ag.bt.active) ag.bt.gen++;     /* an unfinished one (its last file lost): over */
        ag.bt.id = j->batch; ag.bt.files = j->batch_n; ag.bt.ok = ag.bt.failed = 0;
        ag.bt.active = 1; ag.bt.begun = 0;
    }
    if (!ag.bt.begun && (ag.gcaps & AGP_CAP_DROP)) {
        uint8_t b[8];
        agp_p32(b, ag.bt.id); agp_p32(b + 4, ag.bt.files);
        if (ag_send(AGP_DROP_BEGIN, b, 8, NULL, 0)) ag.bt.begun = 1;
    }
}
static void ag_out_next(void)
{
    while (!ag.out.active && ag.qn) {
        AgentJob j = ag.q[0];
        memmove(ag.q, ag.q + 1, (size_t)(ag.qn - 1) * sizeof ag.q[0]);
        ag.qn--;
        ag_batch_start(&j);
        HfsH f;
        const char *base;
        const char *why = ag_open_job(&j, &f, &base);
        HfsAttr a;
        char name[AGP_NAME_OUT + 1];
        if (!why && (hfs_fstat(f, &a) || (a.mode & 0170000u) != VFS_S_IFREG)) { hfs_close(f); why = "not a regular file"; }
        if (!why && !agp_name_clean((const uint8_t *)base, strlen(base), name)) { hfs_close(f); why = "its name cannot be used"; }
        if (why) { ag_note("cannot send %s: %s", j.path, why); ag_job_done(j.batch, j.last, 0); continue; }
        ag.out.active = 1; ag.out.ended = 0;
        ag.out.batch = j.batch; ag.out.last = j.last;
        ag.out.id = ++ag.next_id;
        ag.out.f = f; ag.out.size = a.size; ag.out.sent = 0;
        memcpy(ag.out.name, name, sizeof name);
        uint8_t h[16];
        agp_p32(h, ag.out.id); agp_p32(h + 4, 0); agp_p64(h + 8, a.size);
        if (!ag_send(AGP_FILE_START, h, 16, name, (uint32_t)strlen(name))) { ag_out_close(); ag_note("cannot send %s: busy", j.path); }
    }
}
/* Queue file data while there is room; at most AGENT_PUMP_MAX per poll. */
static void ag_out_fill(void)
{
    static uint8_t chunk[AGP_CHUNK + 4];
    uint32_t budget = AGENT_PUMP_MAX;
    while (ag.out.active && !ag.out.ended && budget && ag_oq_room() >= AGP_HDR + sizeof chunk) {
        uint64_t left = ag.out.size - ag.out.sent;
        uint32_t k = left < AGP_CHUNK ? (uint32_t)left : AGP_CHUNK, got = 0;
        if (k) {
            agp_p32(chunk, ag.out.id);
            if (hfs_pread(ag.out.f, ag.out.sent, chunk + 4, k, &got) || got != k) {
                uint8_t b[4];
                agp_p32(b, ag.out.id);
                ag_send(AGP_FILE_CANCEL, b, 4, NULL, 0);
                ag_note("sending \"%s\" stopped: the host file could not be read (did it change?)", ag.out.name);
                ag_out_close();
                break;
            }
            ag_send(AGP_FILE_DATA, chunk, 4 + k, NULL, 0);
            ag.out.sent += k;
            budget = budget > k ? budget - k : 0;
        }
        if (ag.out.sent == ag.out.size) {
            uint8_t b[4];
            agp_p32(b, ag.out.id);
            ag_send(AGP_FILE_END, b, 4, NULL, 0);
            ag.out.ended = 1;      /* FILE_DONE from the guest closes it */
        }
    }
}
static void ag_pump(void)
{
    if (!ag.on || !ag.open || ag.broken) return;
    if (!ag.hello) { ag_flush(); return; }      /* only our HELLO can be waiting */
    for (int i = 0; i < 4; i++) {
        ag_flush();
        ag_out_next();
        ag_out_fill();
        if (ag.oq_len == 0 || ag_oq_room() < AGP_HDR + AGP_CHUNK + 4) { ag_flush(); break; }
    }
}

/* ------------------------------------------------------------ protocol 2 requests (lock held) */
static const uint32_t ag_req_cap[AGENT_REQ_N] = { AGP_CAP_INFO, AGP_CAP_POWER, AGP_CAP_TIME };
static const uint16_t ag_req_type[AGENT_REQ_N] = { AGP_INFO_REQ, AGP_POWER, AGP_TIME_SET };
static int ag_up(void) { return ag.on && ag.open && ag.hello && !ag.broken; }
static int ag_req_send(int kind, uint32_t arg, uint32_t *id)
{
    uint64_t now = host_ns();
    if (!ag.on) return AGENT_R_OFF;
    if (!ag_up()) return AGENT_R_NOAGENT;
    if (!(ag.gcaps & ag_req_cap[kind])) return AGENT_R_OLD;
    if (ag.rq[kind].id && ag.rq[kind].state == AGENT_R_SENT && now - ag.rq[kind].at < AGENT_REPLY_MS * 1000000ull) {
        if (kind != AGENT_REQ_INFO) return AGENT_R_BUSY;
        *id = ag.rq[kind].id;                       /* the list asked for already */
        return AGENT_R_SENT;
    }
    uint8_t b[16];
    uint32_t n = 4, rid = ++ag.next_rq ? ag.next_rq : ++ag.next_rq;
    agp_p32(b, rid);
    if (kind == AGENT_REQ_POWER) { agp_p32(b + 4, arg); n = 8; }
    else if (kind == AGENT_REQ_TIME) {
        uint64_t t = ag_clock();
        agp_p32(b + 4, (uint32_t)(t % AG_NS)); agp_p64(b + 8, t / AG_NS); n = 16;
    }
    if (!ag_send(ag_req_type[kind], b, n, NULL, 0)) return AGENT_R_BUSY;
    ag_flush();
    ag.rq[kind].id = rid; ag.rq[kind].at = now; ag.rq[kind].state = AGENT_R_SENT;
    *id = rid;
    return AGENT_R_SENT;
}
static int ag_req_result(int kind, uint32_t id)
{
    if (!ag.on) return AGENT_R_OFF;
    if (ag.rq[kind].id != id) return AGENT_R_NOAGENT;   /* the session ended meanwhile */
    if (ag.rq[kind].state == AGENT_R_SENT && host_ns() - ag.rq[kind].at >= AGENT_REPLY_MS * 1000000ull) return AGENT_R_TIMEOUT;
    return ag.rq[kind].state;
}
static int ag_reply_result(uint16_t st)
{
    return st == AGP_R_OK ? AGENT_R_OK : st == AGP_R_UNKNOWN ? AGENT_R_OLD : st == AGP_R_DENIED ? AGENT_R_DENIED : AGENT_R_FAILED;
}
/* AGP_REPLY: the answer to the request of its kind waiting, by id. */
static void ag_on_reply(uint32_t id, uint16_t type, uint16_t st)
{
    int kind = -1;
    for (int k = 0; k < AGENT_REQ_N; k++) if (ag_req_type[k] == type) kind = k;
    if (kind < 0 || !id || ag.rq[kind].id != id) { ag.dropped++; return; }
    int r = ag_reply_result(st);
    if (ag.rq[kind].state != AGENT_R_SENT) {
        /* only a shutdown says more than once: "started", then "it failed" */
        if (kind == AGENT_REQ_POWER && ag.rq[kind].state == AGENT_R_OK && r != AGENT_R_OK) {
            ag.rq[kind].state = r;
            ag_note("the guest agent's shutdown failed in the guest%s", ag.chain ? ": pressing the power button" : "");
            if (ag.chain) { ag.chain = 0; pm_press_now(); }
        } else ag.dropped++;
        return;
    }
    ag.rq[kind].state = r;
    if (kind == AGENT_REQ_TIME && id == ag.tsync_auto) {   /* automatic: said once per session if it cannot */
        ag.tsync_auto = 0;
        if (r == AGENT_R_OK) { if (ag_dbg()) fprintf(stderr, "vslop: agent: guest clock set\n"); }
        else if (!ag.tsync_told) { ag.tsync_told = 1; ag_note("setting the guest's clock: %s", agent_result_text(r)); }
    }
}
static void ag_on_info(const uint8_t *b, uint32_t n)
{
    uint32_t id;
    static AgpIfList l;                 /* under the lock, like the rest */
    if (!agp_parse_info(b, n, &id, &l)) { ag.broken = 1; return; }
    if (!id || ag.rq[AGENT_REQ_INFO].id != id || ag.rq[AGENT_REQ_INFO].state != AGENT_R_SENT) { ag.dropped++; return; }
    ag.ifs = l;
    ag.ifs_ok = 1;
    ag.ifs_at = host_ns();
    ag.rq[AGENT_REQ_INFO].state = AGENT_R_OK;
}
/* From the poll: send the time when it is wanted, at most every
 * AGENT_TSYNC_MIN_S. Wanted when an agent says hello, after a snapshot load
 * or resume, when the polls stopped for AG_STILL_NS (host sleep, a long
 * pause) or the wall clock moved AG_JUMP_NS against the monotonic one (host
 * sleep where the monotonic clock stops, the host's clock set). */
static void ag_clock_watch(void)
{
    uint64_t now = host_ns();
    if (ag.last_poll && now - ag.last_poll >= AG_STILL_NS) ag.tsync_want = 1;
    ag.last_poll = now;
    uint64_t aw = ag_awake();
    if (!ag.wm_check || aw - ag.wm_check >= AG_NS) {
        int64_t off = (int64_t)(ag_clock() - aw);
        if (ag.wm_check && (off - ag.wm_off > (int64_t)AG_JUMP_NS || ag.wm_off - off > (int64_t)AG_JUMP_NS)) ag.tsync_want = 1;
        ag.wm_off = off; ag.wm_check = aw;
    }
    if (!ag.tsync_want || !ag_up() || !(ag.gcaps & AGP_CAP_TIME)) return;
    if (ag.tsync_last && now - ag.tsync_last < AGENT_TSYNC_MIN_S * AG_NS) return;
    uint32_t id;
    if (ag_req_send(AGENT_REQ_TIME, 0, &id) != AGENT_R_SENT) return;   /* busy: the next poll */
    ag.tsync_want = 0; ag.tsync_last = now; ag.tsync_auto = id;
}

/* ------------------------------------------------------------ messages */
static void ag_msg(uint16_t type, const uint8_t *b, uint32_t n)
{
    uint32_t id, st;
    if (!ag.hello && type != AGP_HELLO) return;   /* nothing before hello */
    switch (type) {
    case AGP_HELLO: {
        char nm[AGP_AGENT_NAME_MAX + 1];
        uint16_t ver;
        uint32_t caps;
        if (!agp_parse_hello(b, n, &ver, &caps, nm)) { ag.broken = 1; return; }
        int again = ag.hello;
        ag.hello = 1; ag.gver = ver; ag.gcaps = caps;
        ag.clip_ask = 1;
        memcpy(ag.gname, nm, sizeof nm);
        if (!again) ag_note("guest agent connected: \"%s\", protocol %u, can%s%s%s%s%s%s%s", nm, ver,
                            caps & AGP_CAP_CLIP_TO_GUEST ? " clipboard-in" : "", caps & AGP_CAP_CLIP_FROM_GUEST ? " clipboard-out" : "",
                            caps & AGP_CAP_FILES_TO_GUEST ? " files-in" : "", caps & AGP_CAP_FILES_FROM_GUEST ? " files-out" : "",
                            caps & AGP_CAP_INFO ? " ip" : "", caps & AGP_CAP_POWER ? " shutdown" : "", caps & AGP_CAP_TIME ? " time" : "");
        /* A repeated hello (the agent restarted) is answered at most once a
         * second: the 0.5.1 Linux agent answers every hello, so answering
         * every one of its hellos was a loop of thousands a second. */
        if (!again || host_ns() - ag.hello_ans >= 1000000000ull) { ag.hello_ans = host_ns(); ag_send_hello(0); }
        if (!again && (caps & AGP_CAP_INFO)) { uint32_t rid; ag_req_send(AGENT_REQ_INFO, 0, &rid); }   /* for the manager and `vslop show` */
        /* a new session: the guest's clock may be behind since long ago (the
         * agent restarted, or given the right to set it only now); sent by
         * the next poll, still at most every AGENT_TSYNC_MIN_S */
        if (!again && (caps & AGP_CAP_TIME)) ag.tsync_want = 1;
        if (!again && ag.win.watching && (caps & AGP_CAP_WINDOWS)) ag_send_win_watch(1);   /* seamless on: a new session watches too */
        break; }
    case AGP_CLIP_TEXT: {
        if (!(ag.clip & AGENT_FROM_GUEST)) return;
        if (n > AGP_CLIP_MAX || !agp_utf8_ok(b, n)) return;   /* not text: ignored */
        uint64_t h = ag_hash(b, n);
        if (h == ag.clip_has) return;                           /* our own text coming back */
        char *t = (char *)malloc((size_t)n + 1);
        if (!t) return;
        memcpy(t, b, n); t[n] = 0;
        free(ag.clip_in);
        ag.clip_in = t; ag.clip_in_n = n;
        ag.clip_has = h;
        ag.clip_ask = 0;
        ag.clip_in_gen++;
        if (ag_dbg()) fprintf(stderr, "vslop: agent: guest clipboard, %u bytes\n", (unsigned)n);
        break; }
    case AGP_FILE_START: ag_in_start(b, n); break;
    case AGP_FILE_DATA: ag_in_data(b, n); break;
    case AGP_FILE_END: if (!agp_parse_id(b, n, &id)) { ag.broken = 1; return; } ag_in_end(id); break;
    case AGP_FILE_CANCEL:
        if (!agp_parse_id(b, n, &id)) { ag.broken = 1; return; }
        if (ag.in.active && id == ag.in.id) { ag_note("file from the guest \"%s\" cancelled by the guest", ag.in.name); ag_in_drop(); }
        break;
    case AGP_FILE_DONE:
        if (!agp_parse_done(b, n, &id, &st)) { ag.broken = 1; return; }
        if (ag.out.active && id == ag.out.id) {
            int ok = st == AGP_E_OK && ag.out.ended;
            if (ok) ag_note("sent \"%s\" (%llu bytes) to the guest", ag.out.name, (unsigned long long)ag.out.size);
            else ag_note("sending \"%s\" to the guest failed: %s", ag.out.name, agp_err_text(st));
            ag_out_close_ok(ok);
        }
        break;
    case AGP_INFO: ag_on_info(b, n); break;
    case AGP_REPLY: {
        uint16_t rt, rs;
        if (!agp_parse_reply(b, n, &id, &rt, &rs)) { ag.broken = 1; return; }
        ag_on_reply(id, rt, rs);
        break; }
    case AGP_DROP_BEGIN: case AGP_DROP_END: case AGP_WIN_WATCH: break;   /* the host's to send: a guest's is ignored */
    case AGP_WIN_LIST: {
        static AgpWinList l;            /* under the lock, like the rest */
        if (!agp_parse_winlist(b, n, &l)) { ag.broken = 1; return; }
        if (!ag.win.watching) { ag.dropped++; return; }   /* not asked for */
        ag.win.l = l; ag.win.have = 1; ag.win.gen++;
        break; }
    default: break;   /* a later protocol's message: skipped */
    }
}

/* ------------------------------------------------------------ the device's callbacks (lock held) */
static void ag_session_end(void)
{
    ag_in_drop();
    if (ag.out.active) { ag_note("sending \"%s\" to the guest stopped: the guest agent went away", ag.out.name); ag_out_close(); }
    ag.oq_head = ag.oq_len = 0;
    agp_dec_init(&ag.dec, ag.body);
    if (ag.hello) ag_note("guest agent disconnected");
    ag.hello = 0; ag.broken = 0; ag.gcaps = 0; ag.gname[0] = 0;
    ag.refused = 0;
    ag.bt.begun = 0;                    /* a batch going on is announced again to the next session */
    memset(ag.rq, 0, sizeof ag.rq);     /* waiting requests: AGENT_R_NOAGENT */
    ag.ifs_ok = 0; ag.tsync_auto = 0; ag.tsync_told = 0;
    if (ag.win.have) { ag.win.have = 0; ag.win.gen++; }   /* the window sees the list gone */
}
static void ag_from_guest(const uint8_t *p, uint32_t n)
{
    if (!p) {
        if (!ag.broken) ag_note("bytes from the guest were lost; waiting for the agent to reconnect");
        ag.broken = 1;
        return;
    }
    while (n && !ag.broken) {
        size_t k = agp_dec_feed(&ag.dec, p, n);
        p += k; n -= (uint32_t)k;
        if (ag.dec.bad) { ag_note("the guest agent broke the protocol; waiting for it to reconnect"); ag.broken = 1; break; }
        if (ag.dec.ready) {
            ag_msg(ag.dec.type, ag.dec.body, ag.dec.len);
            agp_dec_next(&ag.dec);
            if (ag.broken) ag_note("the guest agent sent a malformed message; waiting for it to reconnect");
        }
    }
    ag_pump();
}
/* A new session on our side: the guest program opened the port, or a
 * snapshot was loaded (the guest agent's session went on). Our HELLO asks
 * the guest agent for its own, which starts the session. */
static void ag_open(int open)
{
    ag_session_end();
    ag.open = open;
    if (open) { ag_send_hello(AGP_HELLO_REQUEST); ag_flush(); }
}
static void ag_room(void) { ag_pump(); }
static void ag_poll(void) { ag_clock_watch(); ag_pump(); }
/* A snapshot was loaded: the guest's clock is what it was when it was saved. */
static void ag_restored(void) { ag.tsync_want = 1; ag.tsync_last = 0; ag.last_poll = 0; }
static const VserBackend ag_backend = { ag_from_guest, ag_open, ag_room, ag_poll, ag_restored };
/* the same events for another transport (agent.h) */
void agent_tr_open(int open) { if (ag.on) ag_open(open); }
void agent_tr_bytes(const uint8_t *p, uint32_t n) { if (ag.on && ag.open) ag_from_guest(p, n); }
void agent_tr_room(void) { if (ag.on) ag_room(); }
void agent_tr_poll(void) { if (ag.on) ag_poll(); }

void agent_init_on(const AgentCfg *cfg, const AgentTransport *t)
{
    ag_tr = t;
    ag.on = 1;
    ag.clip = cfg->clip;
    ag.files = cfg->files;
    ag.dir_default = !cfg->dir;
    snprintf(ag.dir, sizeof ag.dir, "%s", cfg->dir ? cfg->dir : AGENT_DEF_DIR);
    ag.body = (uint8_t *)malloc(AGP_BODY_MAX);
    ag.oq = (uint8_t *)malloc(AGENT_OQ);
    if (!ag.body || !ag.oq) die("out of memory (guest agent buffers)");
    agp_dec_init(&ag.dec, ag.body);
}
void agent_init(const AgentCfg *cfg)
{
    agent_init_on(cfg, &ag_vser_tr);
    vser_set_backend(&ag_backend);
}

/* on: -agent [on] was given (explicitly), off: -agent off / -noagent; the
 * last one on the command line wins (a -config file's, then the command
 * line's). Neither: on, except under -profile secure. */
/* File transfer (drops on the window, `drop`, the guest's "send to host")
 * is off until the owner turns it on for the VM (since 0.7.0): a guest then
 * cannot put files on the host unasked. */
static struct { int on, off, clip, files, files_given; const char *dir; } ag_opts = { 0, 0, AGENT_BOTH, AGENT_OFF, 0, NULL };
int agent_opt(int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (!strcmp(a, "-agent")) {   /* -agent, -agent on, -agent off */
        const char *v = *i + 1 < argc ? argv[*i + 1] : "";
        int off = !strcmp(v, "off");
        if (off || !strcmp(v, "on")) ++*i;
        ag_opts.on = !off; ag_opts.off = off;
        return 1;
    }
    if (!strcmp(a, "-noagent")) { ag_opts.on = 0; ag_opts.off = 1; return 1; }
    if (*i + 1 >= argc) return 0;
    if (!strcmp(a, "-agent-dir")) { ag_opts.dir = argv[++*i]; if (!*ag_opts.dir) die("-agent-dir: a folder"); return 1; }
    if (!strcmp(a, "-agent-clip") || !strcmp(a, "-agent-files")) {
        int *m = a[7] == 'c' ? &ag_opts.clip : &ag_opts.files;
        if (!agent_mode_parse(argv[++*i], m)) die("%s: both, to-guest, from-guest or off", a);
        if (m == &ag_opts.files) ag_opts.files_given = 1;
        return 1;
    }
    return 0;
}
/* -profile secure (src/core/profile.c): the agent only when asked for with
 * -agent, and file transfer only with an explicit -agent-files. 1 = file
 * transfer was turned off by this. */
int agent_profile_secure(void)
{
    if (!ag_opts.on) ag_opts.off = 1;
    if (ag_opts.files_given || ag_opts.files == AGENT_OFF) return 0;
    ag_opts.files = AGENT_OFF;
    return ag_opts.on;
}
void agent_setup(int guest_tools)
{
    (void)guest_tools;   /* on by default since 2026-12-19, -guest-tools or not */
    g_vser = !ag_opts.off;
    if (!g_vser) {
        if (ag_opts.dir) fprintf(stderr, "vslop: -agent-dir has no effect with -agent off\n");
        return;
    }
    AgentCfg c = { ag_opts.dir, ag_opts.clip, ag_opts.files };
    agent_init(&c);
}
int agent_setup_on(const AgentTransport *t)
{
    if (ag_opts.off) {
        if (ag_opts.dir) fprintf(stderr, "vslop: -agent-dir has no effect with -agent off\n");
        return 0;
    }
    AgentCfg c = { ag_opts.dir, ag_opts.clip, ag_opts.files };
    agent_init_on(&c, t);
    return 1;
}

/* ------------------------------------------------------------ for the window and the control port */
int agent_connected(void)
{
    LOCK();
    int r = ag.on && ag.open && ag.hello && !ag.broken;
    UNLOCK();
    return r;
}

int agent_clip_to_guest(const char *utf8, size_t n)
{
    int r = 0;
    LOCK();
    if (n > AGP_CLIP_MAX || !agp_utf8_ok((const uint8_t *)utf8, n)) r = -1;
    else if (ag.on && ag.open && ag.hello && !ag.broken && (ag.clip & AGENT_TO_GUEST) && (ag.gcaps & AGP_CAP_CLIP_TO_GUEST)) {
        uint64_t h = ag_hash(utf8, n);
        if (h == ag.clip_has && !ag.clip_ask) r = ag.clip_in && ag.clip_in_n == n && !memcmp(ag.clip_in, utf8, n) ? 0 : 1;   /* there already:
                                                                 * the guest's own text (0) or ours */
        else if (ag_send(AGP_CLIP_TEXT, utf8, (uint32_t)n, NULL, 0)) { ag.clip_has = h; ag.clip_ask = 0; ag_pump(); ag_flush(); r = 1; }
        else r = -2;
    }
    UNLOCK();
    return r;
}

char *agent_clip_from_guest(uint32_t *gen, size_t *n)
{
    char *t = NULL;
    LOCK();
    if (ag.clip_in && *gen != ag.clip_in_gen) {
        t = (char *)malloc(ag.clip_in_n + 1);
        if (t) { memcpy(t, ag.clip_in, ag.clip_in_n + 1); *n = ag.clip_in_n; *gen = ag.clip_in_gen; }
    }
    UNLOCK();
    return t;
}
uint32_t agent_clip_gen(void) { LOCK(); uint32_t g = ag.clip_in_gen; UNLOCK(); return g; }

/* Queue n files as one batch (lock held): how many were queued; a path
 * refused says why in err. */
static int ag_queue_locked(const char *const *paths, int n, int in_dir, char *err, size_t errn)
{
    const char *why = NULL;
    if (!ag.on) why = "the guest agent is off (start with -agent)";
    else if (!(ag.files & AGENT_TO_GUEST)) why = "file transfer to the guest is off for this VM (-agent-files both, or the manager's Shared folders page)";
    else if (!ag.open || !ag.hello) why = "the guest agent is not running in the guest";
    else if (!(ag.gcaps & AGP_CAP_FILES_TO_GUEST)) why = "the guest agent does not take files";
    if (why) { snprintf(err, errn, "%s", why); return 0; }
    int ok = 0;
    for (int i = 0; i < n; i++) if (strlen(paths[i]) < AGENT_PATH_MAX) ok++;
    if (ok < n) snprintf(err, errn, "path too long");
    if (ok > AGENT_QUEUE - ag.qn) { ok = AGENT_QUEUE - ag.qn; snprintf(err, errn, "at most %d files can wait to be sent", AGENT_QUEUE); }
    if (!ok) return 0;
    uint32_t batch = ++ag.next_batch ? ag.next_batch : ++ag.next_batch;
    int put = 0;
    for (int i = 0; i < n && put < ok; i++) {
        if (strlen(paths[i]) >= AGENT_PATH_MAX) continue;
        AgentJob *j = &ag.q[ag.qn++];
        snprintf(j->path, AGENT_PATH_MAX, "%s", paths[i]);
        j->in_dir = in_dir; j->batch = batch; j->batch_n = (uint32_t)ok; j->last = ++put == ok;
    }
    ag_pump();
    return put;
}
static int ag_queue(const char *path, int in_dir, char *err, size_t errn)
{
    LOCK();
    int r = ag_queue_locked(&path, 1, in_dir, err, errn);
    UNLOCK();
    return r;
}
int agent_send_path(const char *path, char *err, size_t errn) { return ag_queue(path, 0, err, errn); }
int agent_send_paths(const char *const *paths, int n, char *err, size_t errn)
{
    if (n <= 0) return 0;
    LOCK();
    int r = ag_queue_locked(paths, n, 0, err, errn);
    UNLOCK();
    return r;
}
int agent_win_watch(int on)
{
    int r = AGENT_R_OK;
    LOCK();
    if (!on) {
        if (ag.win.watching && ag_up() && (ag.gcaps & AGP_CAP_WINDOWS)) { ag_send_win_watch(0); ag_flush(); }
        ag.win.watching = 0;
        if (ag.win.have) { ag.win.have = 0; ag.win.gen++; }
    } else if (!ag.on) r = AGENT_R_OFF;
    else if (!ag_up()) r = AGENT_R_NOAGENT;
    else if (!(ag.gcaps & AGP_CAP_WINDOWS)) r = AGENT_R_OLD;
    else if (!ag_send(AGP_WIN_WATCH, "\1\0\0\0", 4, NULL, 0)) r = AGENT_R_BUSY;
    else { ag.win.watching = 1; ag_flush(); }
    UNLOCK();
    return r;
}
int agent_win_able(void) { LOCK(); int r = ag_up() && (ag.gcaps & AGP_CAP_WINDOWS); UNLOCK(); return r; }
int agent_win_list(AgpWinList *out, uint32_t *gen)
{
    int r = 0;
    LOCK();
    if (*gen != ag.win.gen) {
        *gen = ag.win.gen;
        r = ag.win.have ? 1 : -1;
        if (ag.win.have) *out = ag.win.l;
    }
    UNLOCK();
    return r;
}
int agent_files_to_guest(void) { return ag.on && (ag.files & AGENT_TO_GUEST); }
int agent_drop_state(AgentDropState *s)
{
    memset(s, 0, sizeof *s);
    LOCK();
    s->active = ag.bt.active;
    s->files = ag.bt.files; s->ok = ag.bt.ok; s->failed = ag.bt.failed; s->gen = ag.bt.gen;
    s->waiting = (uint32_t)ag.qn;
    if (ag.out.active) {
        snprintf(s->name, sizeof s->name, "%s", ag.out.name);
        s->sent = ag.out.sent; s->size = ag.out.size;
    }
    UNLOCK();
    return s->active;
}
int agent_send_name(const char *name, char *err, size_t errn)
{
    size_t n = strlen(name);
    if (!ag.on) { snprintf(err, errn, "the guest agent is off (start with -agent)"); return 0; }
    if (!n || n > 255 || strchr(name, '/') || strchr(name, '\\') || !strcmp(name, ".") || !strcmp(name, "..") ||
        hfs_name_ok_host(name, n) != 1) {
        snprintf(err, errn, "a bare file name in the -agent-dir folder (%s)", ag.dir);
        return 0;
    }
    LOCK();
    int ok = ag_root();
    HfsAttr a;
    int st = ok ? hfs_stat(ag.root, name, &a) : -1;
    UNLOCK();
    if (!ok) { snprintf(err, errn, "the folder %s cannot be opened", ag.dir); return 0; }
    if (st || (a.mode & 0170000u) != VFS_S_IFREG) { snprintf(err, errn, "no file %s in %s", name, ag.dir); return 0; }
    return ag_queue(name, 1, err, errn);
}

const char *agent_dir(void) { return ag.dir; }
const char *agent_sandbox_dir(int *rw)
{
    if (!ag.on || ag.files == AGENT_OFF) return NULL;
    *rw = (ag.files & AGENT_FROM_GUEST) != 0;
    if (ag.dir_default && *rw) {   /* made now, so that a rule can name it */
        HfsH cwd;
        if (hfs_root_open(".", &cwd) == 0) { hfs_mkdir(cwd, AGENT_DEF_DIR, 0755); hfs_close(cwd); }
    }
    return ag.dir;
}
uint32_t agent_received(void) { LOCK(); uint32_t r = ag.received; UNLOCK(); return r; }

void agent_status(char *out, size_t cap)
{
    size_t o = 0;
#define AP(...) do { if (o < cap) { int k_ = snprintf(out + o, cap - o, __VA_ARGS__); if (k_ > 0) o += (size_t)k_; } } while (0)
    LOCK();
    if (!ag.on) AP("agent off\n");
    else {
        if (ag.open && ag.hello && !ag.broken) {
            AP("guest agent connected: \"%s\" protocol %u caps %u\n", ag.gname, ag.gver, (unsigned)ag.gcaps);
            if ((ag.gcaps & AGP_CAP_V2) != AGP_CAP_V2)
                AP("this guest agent cannot%s%s%s: update the guest tools in the guest\n", ag.gcaps & AGP_CAP_INFO ? "" : " report addresses",
                   ag.gcaps & AGP_CAP_POWER ? "" : " shut down", ag.gcaps & AGP_CAP_TIME ? "" : " set the clock");
            /* the last time sent this session (automatic or asked for); the manager shows it (mgr_agent_clock()) */
            int tr = ag.rq[AGENT_REQ_TIME].id ? ag_req_result(AGENT_REQ_TIME, ag.rq[AGENT_REQ_TIME].id) : AGENT_R_OK;
            if (tr < 0) AP("guest clock: not set: %s\n", agent_result_text(tr));
            if (ag.ifs_ok) {
                char t[1024];
                agp_fmt_ifs(&ag.ifs, t, sizeof t);
                AP("guest interfaces: %s\n", t);
            }
        }
        else if (ag_tr == &ag_vser_tr) AP("guest agent not connected (port %s%s)\n", ag.open ? "open" : "closed", ag.broken ? ", stream broken" : "");
        else AP("guest agent not connected (%s: %s%s)\n", ag_tr->name, ag.open ? "connected" : "waiting for the guest",
                ag.broken ? ", stream broken" : "");
        AP("clipboard %s, files %s, folder %s\n",
           ag.clip == AGENT_BOTH ? "both" : ag.clip == AGENT_TO_GUEST ? "to-guest" : ag.clip == AGENT_FROM_GUEST ? "from-guest" : "off",
           ag.files == AGENT_BOTH ? "both" : ag.files == AGENT_TO_GUEST ? "to-guest" : ag.files == AGENT_FROM_GUEST ? "from-guest" : "off",
           ag.dir);
        if (ag.out.active) AP("sending \"%s\": %llu of %llu bytes\n", ag.out.name, (unsigned long long)ag.out.sent, (unsigned long long)ag.out.size);
        if (ag.bt.active) AP("batch: file %u of %u (%u failed)\n", (unsigned)(ag.bt.ok + ag.bt.failed + 1), (unsigned)ag.bt.files, (unsigned)ag.bt.failed);
        if (ag.qn) AP("%d file(s) waiting to be sent\n", ag.qn);
        if (ag.in.active) AP("receiving \"%s\": %llu of %llu bytes\n", ag.in.name, (unsigned long long)ag.in.got, (unsigned long long)ag.in.size);
        AP("guest clipboard: %s%llu bytes (change %u); files received: %u\n", ag.clip_in ? "" : "none, ",
           (unsigned long long)ag.clip_in_n, (unsigned)ag.clip_in_gen, (unsigned)ag.received);
        int first = ag.logn > AGENT_LOG ? ag.logn - AGENT_LOG : 0;
        for (int i = first; i < ag.logn; i++) AP("  %s\n", ag.log[i % AGENT_LOG]);
    }
    UNLOCK();
#undef AP
    if (cap) out[o < cap ? o : cap - 1] = 0;
}

int agent_busy(const char **why)
{
    int b = 0;
    LOCK();
    if (ag.on) {
        if (ag.in.active || ag.out.active || ag.qn) { b = 1; *why = "a file transfer with the guest agent is running"; }
        else if (ag.oq_len || agp_dec_busy(&ag.dec)) { b = 1; *why = "the guest agent is in the middle of a message"; }
    }
    UNLOCK();
    return b;
}

int agent_mid_message(void)
{
    LOCK();
    int b = ag.on && !ag.in.active && !ag.out.active && !ag.qn && (ag.oq_len || agp_dec_busy(&ag.dec));
    UNLOCK();
    return b;
}

/* ------------------------------------------------------------ protocol 2, for the control port and the platforms */
const char *agent_result_text(int r)
{
    switch (r) {
    case AGENT_R_SENT: return "asked; no answer yet";
    case AGENT_R_OK: return "done";
    case AGENT_R_OFF: return "the guest agent is off (-agent off)";
    case AGENT_R_NOAGENT: return "no guest agent connected (is vslop-agent running in the guest?)";
    case AGENT_R_OLD: return "the guest agent is too old for this: update the guest tools in the guest";
    case AGENT_R_BUSY: return "the guest agent is busy with the same request; try again";
    case AGENT_R_DENIED: return "the guest agent is not allowed to do this (it runs without the right in the guest)";
    case AGENT_R_FAILED: return "it failed in the guest";
    case AGENT_R_TIMEOUT: return "no answer from the guest agent";
    default: return "unknown result";
    }
}
int agent_request(int kind, uint32_t arg, uint32_t *id)
{
    if (kind < 0 || kind >= AGENT_REQ_N) return AGENT_R_FAILED;
    LOCK();
    int r = ag_req_send(kind, arg, id);
    UNLOCK();
    return r;
}
int agent_result(int kind, uint32_t id)
{
    if (kind < 0 || kind >= AGENT_REQ_N) return AGENT_R_FAILED;
    LOCK();
    int r = ag_req_result(kind, id);
    UNLOCK();
    return r;
}
int agent_wait(int kind, uint32_t arg, uint32_t ms)
{
    uint32_t id = 0;
    int r = agent_request(kind, arg, &id);
    for (uint32_t t = 0; r == AGENT_R_SENT; t += 20) {
        if (t >= ms) return AGENT_R_TIMEOUT;
        host_sleep_ms(20);
        r = agent_result(kind, id);
    }
    return r;
}
int agent_ip(char *out, size_t cap, uint32_t wait_ms)
{
    uint32_t id;
    LOCK();
    int have = ag.ifs_ok && ag_up();
    if (have && host_ns() - ag.ifs_at >= AGENT_IP_FRESH_MS * 1000000ull) ag_req_send(AGENT_REQ_INFO, 0, &id);   /* for next time */
    UNLOCK();
    int r = have ? AGENT_R_OK : agent_wait(AGENT_REQ_INFO, 0, wait_ms);
    LOCK();
    if (ag.ifs_ok && ag_up()) { agp_fmt_ifs(&ag.ifs, out, cap); r = AGENT_R_OK; }
    else if (r == AGENT_R_OK) r = AGENT_R_NOAGENT;
    UNLOCK();
    return r;
}
void agent_time_sync_soon(void) { LOCK(); ag.tsync_want = 1; UNLOCK(); }
void agent_host_woke(void) { LOCK(); ag.tsync_want = 1; ag.tsync_last = 0; UNLOCK(); }
int agent_clean_shutdown(unsigned seconds, int *timer_ok)
{
    LOCK();
    int can = ag_up() && (ag.gcaps & AGP_CAP_POWER);
    UNLOCK();
    int r = can ? agent_wait(AGENT_REQ_POWER, AGP_POWER_OFF, AGENT_REPLY_MS) : AGENT_R_NOAGENT;
    int ok;
    if (r == AGENT_R_OK) {
        LOCK(); ag.chain = 1; UNLOCK();
        ok = pm_shutdown_later(seconds, AGENT_BUTTON_AFTER_S);
    } else {
        if (can) { LOCK(); ag_note("clean shutdown through the guest agent: %s; pressing the power button", agent_result_text(r)); UNLOCK(); }
        ok = pm_shutdown(seconds);
    }
    if (timer_ok) *timer_ok = ok;
    return r == AGENT_R_OK;
}
