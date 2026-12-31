// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_agent_stream.c - the guest agent's second transport (agent.h
 * AgentTransport, src/ctl/agent_stream.c; the Hyper-V socket of -engine
 * hcs, docs/GUEST_AGENT.md "Transports"), without Hyper-V:
 *  - memory: agent.c on an in-memory transport - the session follows the
 *    connection, hello, clipboard both ways, a file each way through a
 *    transport that is full and takes bytes again (room), requests, and
 *    the guest's hostile input refused exactly as from the port (a bad
 *    magic, a body over AGP_BODY_MAX, a file over AGENT_FILE_MAX, a
 *    half-sent file deleted when the connection goes); a transport that
 *    claims more than it was given takes nothing;
 *  - socket pair: agent_stream_serve() on its own thread over a real
 *    AF_UNIX stream with the device lock, a 3 MB file to a guest that reads
 *    slowly (the host's writes cut short, then room), 1 MB back, the
 *    guest's close and the stop flag ending the session, garbage breaking
 *    the stream;
 *  - "vsock AGENT": the Linux guest agent (tools/guest-agent/vslop-agent.c)
 *    over AF_VSOCK on this machine (CID 1, vsock_loopback) - its Hyper-V
 *    socket path: hello, a file to it, the clipboard both ways, and its
 *    reconnect after the host's side closed. Skipped (exit 0, "SKIP") when
 *    this kernel has no vsock loopback.
 * tests/test_agent.sh builds and runs it under ASan and UBSan.
 */
#define STUB_OWN_LOCK
#define STUB_REAL_TIME
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "control_stub.h"
#include "ctl/agent_stream.h"
#if defined(__has_include)
#if __has_include(<linux/vm_sockets.h>)
#include <linux/vm_sockets.h>
#define T_HAVE_VSOCK 1
#endif
#endif

/* the device lock: a real one, recursive as the platforms' */
static pthread_mutex_t t_mtx;
void plat_lock(void) { pthread_mutex_lock(&t_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&t_mtx); }

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static char DIRP[256];
static char *path_in(const char *name) { static char p[512]; snprintf(p, sizeof p, "%s/%s", DIRP, name); return p; }
static long file_size(const char *path) { struct stat st; return stat(path, &st) ? -1 : (long)st.st_size; }
/* a test file, 0600 as vslop's own */
static FILE *wopen(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}
static void make_file(const char *path, size_t n)
{
    FILE *f = wopen(path);
    for (size_t i = 0; f && i < n; i++) fputc((int)((i * 7 + 3) & 0xFF), f);
    if (f) fclose(f);
}
static uint64_t now_ms(void) { return host_ns() / 1000000ull; }

/* ------------------------------------------------------------ the guest's end: messages from bytes */
typedef struct { uint16_t type; uint32_t len; uint8_t *b; } GMsg;
static GMsg gm[256];
static int ngm;
static AgpDec gdec;
static uint8_t gbody[AGP_BODY_MAX];
static void gm_clear(void) { for (int i = 0; i < ngm; i++) free(gm[i].b); ngm = 0; }
static void g_take(const uint8_t *p, size_t n)
{
    while (n && !gdec.bad) {
        size_t k = agp_dec_feed(&gdec, p, n);
        p += k; n -= k;
        if (gdec.ready) {
            if (ngm < 256) {
                gm[ngm].type = gdec.type; gm[ngm].len = gdec.len;
                gm[ngm].b = gdec.len <= AGP_BODY_MAX ? (uint8_t *)malloc((size_t)gdec.len + 1) : NULL;   /* the decoder's bound, again for CodeQL */
                if (gm[ngm].b) memcpy(gm[ngm].b, gdec.body, gdec.len);
                ngm++;
            }
            agp_dec_next(&gdec);
        }
    }
}
static GMsg *gm_find(uint16_t type) { for (int i = ngm - 1; i >= 0; i--) if (gm[i].type == type) return &gm[i]; return NULL; }
static int gm_count(uint16_t type) { int k = 0; for (int i = 0; i < ngm; i++) k += gm[i].type == type; return k; }
static size_t g_msg(uint8_t *out, uint16_t type, const void *a, uint32_t an, const void *b, uint32_t bn)
{
    agp_put_hdr(out, type, an + bn);
    if (an) memcpy(out + AGP_HDR, a, an);
    if (bn) memcpy(out + AGP_HDR + an, b, bn);
    return AGP_HDR + an + bn;
}
static size_t g_hello(uint8_t *out, uint16_t flags)
{
    uint8_t b[8];
    agp_p16(b, AGP_VERSION); agp_p16(b + 2, flags); agp_p32(b + 4, AGP_CAP_ALL | AGP_CAP_V2);
    return g_msg(out, AGP_HELLO, b, 8, "test guest", 10);
}

/* ------------------------------------------------------------ memory: an in-memory transport */
static uint8_t *h2g;                  /* what the host wrote, not yet taken by the guest */
static uint32_t h2g_n, h2g_cap = UINT32_MAX;   /* room: how much it takes now */
static int mem_lies;                  /* a broken transport: says it took more */
static uint32_t mem_write(const uint8_t *p, uint32_t n)
{
    uint32_t room = (8u << 20) - h2g_n;
    if (room > h2g_cap) room = h2g_cap;
    uint32_t k = n < room ? n : room;
    memcpy(h2g + h2g_n, p, k);
    h2g_n += k;
    if (h2g_cap != UINT32_MAX) h2g_cap -= k;
    return mem_lies ? n + 1 : k;
}
static const AgentTransport mem_tr = { "memory", mem_write };
static void mem_drain(void) { g_take(h2g, h2g_n); h2g_n = 0; }
static void mem_to_host(const uint8_t *p, size_t n) { LOCK(); agent_tr_bytes(p, (uint32_t)n); UNLOCK(); mem_drain(); }

static void test_memory(void)
{
    uint8_t m[AGP_CHUNK + 64];
    AgentCfg cfg = { DIRP, AGENT_BOTH, AGENT_BOTH };
    h2g = (uint8_t *)malloc(8u << 20);
    agent_init_on(&cfg, &mem_tr);
    agp_dec_init(&gdec, gbody);

    CHECK(!agent_connected(), "nothing connected yet");
    LOCK(); agent_tr_open(1); UNLOCK();
    mem_drain();
    GMsg *q = gm_find(AGP_HELLO);
    CHECK(q && q->len >= 8 && (agp_g16(q->b + 2) & AGP_HELLO_REQUEST), "a connection: the host's HELLO asks for the guest's");
    CHECK(!agent_connected(), "not connected before the guest's hello");
    gm_clear();
    mem_to_host(m, g_hello(m, 0));
    CHECK(agent_connected(), "the guest's hello: connected");
    CHECK(gm_count(AGP_HELLO) == 1 && gm_count(AGP_INFO_REQ) == 1, "the host answered hello and asked for the addresses");
    static char st[8192];
    agent_status(st, sizeof st);
    char want[80];
    snprintf(want, sizeof want, "guest agent connected: \"test guest\" protocol %u", (unsigned)AGP_VERSION);
    CHECK(strstr(st, want) != NULL, "status: %s", st);

    /* clipboard both ways */
    gm_clear();
    CHECK(agent_clip_to_guest("over the socket", 15) == 1, "clipboard to the guest queued");
    mem_drain();
    q = gm_find(AGP_CLIP_TEXT);
    CHECK(q && q->len == 15 && !memcmp(q->b, "over the socket", 15), "the guest got the host's text");
    mem_to_host(m, g_msg(m, AGP_CLIP_TEXT, "from the guest", 14, NULL, 0));
    uint32_t gen = 0;
    size_t n = 0;
    char *t = agent_clip_from_guest(&gen, &n);
    CHECK(t && n == 14 && !strcmp(t, "from the guest"), "the guest's text reached the host");
    free(t);

    /* a file from the guest, the port's rules */
    uint8_t fs[64];
    agp_p32(fs, 5); agp_p32(fs + 4, 0); agp_p64(fs + 8, 6);
    gm_clear();
    mem_to_host(m, g_msg(m, AGP_FILE_START, fs, 16, "../hello.txt", 12));
    agp_p32(fs, 5);
    mem_to_host(m, g_msg(m, AGP_FILE_DATA, fs, 4, "hello\n", 6));
    mem_to_host(m, g_msg(m, AGP_FILE_END, fs, 4, NULL, 0));
    q = gm_find(AGP_FILE_DONE);
    CHECK(q && agp_g32(q->b) == 5 && agp_g32(q->b + 4) == AGP_E_OK, "file from the guest: done");
    CHECK(file_size(path_in(".._hello.txt")) == 6, "... under its cleaned name in the folder");
    /* too big: refused as from the port */
    agp_p32(fs, 6); agp_p32(fs + 4, 0); agp_p64(fs + 8, AGENT_FILE_MAX + 1);
    gm_clear();
    mem_to_host(m, g_msg(m, AGP_FILE_START, fs, 16, "big", 3));
    q = gm_find(AGP_FILE_DONE);
    CHECK(q && agp_g32(q->b) == 6 && agp_g32(q->b + 4) == AGP_E_TOO_BIG, "over AGENT_FILE_MAX: refused");

    /* a file to the guest through a transport that is full, then takes bytes again */
    make_file(path_in("out.bin"), 200000);
    h2g_cap = 0;
    char err[200];
    gm_clear();
    CHECK(agent_send_name("out.bin", err, sizeof err), "queued: %s", err);
    mem_drain();
    CHECK(ngm == 0, "a full transport: nothing written (%d)", ngm);
    uint64_t got = 0;
    uint32_t id = 0, tsync = 0;
    int ended = 0, rounds = 0;
    for (; rounds < 1000 && !ended; rounds++) {
        h2g_cap = 7000;   /* a little each time: messages split across writes */
        LOCK(); agent_tr_room(); agent_tr_poll(); UNLOCK();
        mem_drain();
        for (int i = 0; i < ngm; i++) {
            if (gm[i].type == AGP_FILE_START) id = agp_g32(gm[i].b);
            if (gm[i].type == AGP_FILE_DATA && agp_g32(gm[i].b) == id) {
                for (uint32_t k = 4; k < gm[i].len; k++)
                    if (gm[i].b[k] != (uint8_t)(((got + k - 4) * 7 + 3) & 0xFF)) { CHECK(0, "byte %llu differs", (unsigned long long)(got + k - 4)); k = gm[i].len; }
                got += gm[i].len - 4;
            }
            if (gm[i].type == AGP_FILE_END) ended = 1;
            if (gm[i].type == AGP_TIME_SET) tsync = agp_g32(gm[i].b);   /* the automatic one after hello */
        }
        gm_clear();
    }
    CHECK(ended && got == 200000, "200000 bytes to the guest through a transport taking 7000 at a time (%llu, %d rounds)",
          (unsigned long long)got, rounds);
    h2g_cap = UINT32_MAX;
    agp_p32(fs, id); agp_p32(fs + 4, AGP_E_OK);
    mem_to_host(m, g_msg(m, AGP_FILE_DONE, fs, 8, NULL, 0));
    const char *why = NULL;
    CHECK(!agent_busy(&why), "the transfer finished: not busy (%s)", why ? why : "");

    /* requests over this transport */
    uint8_t rp[8];
    CHECK(tsync != 0, "the clock was sent by itself after hello (the poll)");
    agp_p32(rp, tsync); agp_p16(rp + 4, AGP_TIME_SET); agp_p16(rp + 6, AGP_R_OK);
    {
        uint8_t mm[16];
        size_t k = g_msg(mm, AGP_REPLY, rp, 8, NULL, 0);
        mem_to_host(mm, k);
    }
    gm_clear();
    CHECK(agent_request(AGENT_REQ_TIME, 0, &id) == AGENT_R_SENT, "time-sync asked");
    mem_drain();
    q = gm_find(AGP_TIME_SET);
    CHECK(q && q->len == 16 && agp_g32(q->b) == id, "TIME_SET sent with its id");
    agp_p32(rp, id); agp_p16(rp + 4, AGP_TIME_SET); agp_p16(rp + 6, AGP_R_OK);
    mem_to_host(m, g_msg(m, AGP_REPLY, rp, 8, NULL, 0));
    CHECK(agent_result(AGENT_REQ_TIME, id) == AGENT_R_OK, "answered: done");

    /* a broken transport (takes "more" than it was given): nothing taken, no overrun */
    mem_lies = 1;
    agent_clip_to_guest("lie", 3);
    mem_lies = 0;
    agent_status(st, sizeof st);
    CHECK(agent_busy(&why), "the message stays queued (%s)", st);

    /* the connection goes with a file half received: deleted */
    agp_p32(fs, 9); agp_p32(fs + 4, 0); agp_p64(fs + 8, 100);
    mem_to_host(m, g_msg(m, AGP_FILE_START, fs, 16, "half.txt", 8));
    agp_p32(fs, 9);
    mem_to_host(m, g_msg(m, AGP_FILE_DATA, fs, 4, "0123456789", 10));
    CHECK(file_size(path_in(".vslop-partial-9")) == 10, "partial file there while it comes");
    LOCK(); agent_tr_open(0); UNLOCK();
    CHECK(file_size(path_in(".vslop-partial-9")) < 0 && file_size(path_in("half.txt")) < 0, "the connection went: partial file deleted");
    CHECK(!agent_connected(), "and the agent with it");
    agent_status(st, sizeof st);
    CHECK(strstr(st, "not connected (memory: waiting for the guest)"), "status names the transport: %s", st);
    CHECK(agent_request(AGENT_REQ_INFO, 0, &id) == AGENT_R_NOAGENT, "no agent to ask");

    /* hostile streams: as from the port */
    static const struct { const char *what; int magic; uint32_t len; } bad[] = {
        { "a bad magic", 1, 4 }, { "a body over AGP_BODY_MAX", 0, AGP_BODY_MAX + 1 },
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        agp_dec_init(&gdec, gbody);
        LOCK(); agent_tr_open(1); UNLOCK();
        mem_to_host(m, g_hello(m, 0));
        CHECK(agent_connected(), "%s: connected first", bad[i].what);
        agp_put_hdr(m, AGP_CLIP_TEXT, bad[i].len);
        if (bad[i].magic) m[0] ^= 0x55;
        memset(m + 8, 'x', 4);
        mem_to_host(m, 12);
        CHECK(!agent_connected(), "%s: the stream is broken", bad[i].what);
        mem_to_host(m, g_hello(m, 0));
        CHECK(!agent_connected(), "%s: nothing more taken until a new connection", bad[i].what);
        LOCK(); agent_tr_open(0); UNLOCK();
    }
    gm_clear();
    free(h2g);
}

/* ------------------------------------------------------------ socket pair: agent_stream_serve() on a thread */
static int sp_recv(void *ctx, uint8_t *p, uint32_t n)
{
    ssize_t k = recv(*(int *)ctx, p, n, MSG_DONTWAIT);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : -2;
}
static int sp_send(void *ctx, const uint8_t *p, uint32_t n)
{
    ssize_t k = send(*(int *)ctx, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
}
static int sp_wait(void *ctx, int want, uint32_t ms)
{
    struct pollfd pf = { *(int *)ctx, (short)((want & AGS_READ ? POLLIN : 0) | (want & AGS_WRITE ? POLLOUT : 0)), 0 };
    int r = poll(&pf, 1, (int)ms);
    if (r < 0) return errno == EINTR ? 0 : -1;
    return (pf.revents & (POLLIN | POLLHUP | POLLERR) ? AGS_READ : 0) | (pf.revents & POLLOUT ? AGS_WRITE : 0);
}
static int sends;                     /* sp_send calls that were cut short */
static int sp_send_count(void *ctx, const uint8_t *p, uint32_t n)
{
    int k = sp_send(ctx, p, n);
    if (k >= 0 && (uint32_t)k < n) __atomic_add_fetch(&sends, 1, __ATOMIC_SEQ_CST);
    return k;
}
typedef struct { int fd; volatile atom_t stop; int why; int done; AgentStream st; } Serve;
static void *serve_thread(void *arg)
{
    Serve *s = (Serve *)arg;
    s->why = agent_stream_serve(&s->st, &s->stop);
    __atomic_store_n(&s->done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}
static void serve_start(Serve *s, int fd, pthread_t *th)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    AgentStream st = { &s->fd, sp_recv, sp_send_count, sp_wait };
    s->st = st;
    pthread_create(th, NULL, serve_thread, s);
}
/* the guest reads what is there (waiting up to ms for the first bytes) */
static int g_read(int fd, int ms)
{
    static uint8_t b[65536];
    struct pollfd pf = { fd, POLLIN, 0 };
    if (poll(&pf, 1, ms) <= 0) return 0;
    ssize_t k = recv(fd, b, sizeof b, MSG_DONTWAIT);
    if (k > 0) g_take(b, (size_t)k);
    return k > 0 ? (int)k : -1;
}
static int g_send_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k <= 0) return 0;
        p += k; n -= (size_t)k;
    }
    return 1;
}
static int wait_until(int (*cond)(void), int ms)
{
    for (uint64_t t0 = now_ms(); now_ms() - t0 < (uint64_t)ms; ) { if (cond()) return 1; usleep(5000); }
    return cond();
}
static int is_connected(void) { return agent_connected(); }
static int is_gone(void) { return !agent_connected(); }

static void test_socketpair(void)
{
    AgentCfg cfg = { DIRP, AGENT_BOTH, AGENT_BOTH };
    agent_init_on(&cfg, &agent_stream_transport);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    int small = 16384;   /* small buffers: the host's writes are cut short */
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    Serve s;
    pthread_t th;
    serve_start(&s, sv[0], &th);
    agp_dec_init(&gdec, gbody);
    gm_clear();
    for (int i = 0; i < 100 && !gm_find(AGP_HELLO); i++) g_read(sv[1], 20);
    CHECK(gm_find(AGP_HELLO) != NULL, "the serving thread sent HELLO");
    uint8_t m[AGP_CHUNK + 64];
    CHECK(g_send_all(sv[1], m, g_hello(m, 0)), "guest hello sent");
    CHECK(wait_until(is_connected, 3000), "connected over the socket pair");

    /* 3 MB to a guest that reads slowly */
    make_file(path_in("big.bin"), 3u << 20);
    char err[200];
    CHECK(agent_send_name("big.bin", err, sizeof err), "queued: %s", err);
    uint64_t got = 0, t0 = now_ms();
    uint32_t id = 0;
    int ended = 0, bad = 0;
    gm_clear();
    while (!ended && now_ms() - t0 < 20000) {
        usleep(2000);   /* slow */
        g_read(sv[1], 50);
        for (int i = 0; i < ngm; i++) {
            if (gm[i].type == AGP_FILE_START) id = agp_g32(gm[i].b);
            if (gm[i].type == AGP_FILE_DATA && agp_g32(gm[i].b) == id) {
                for (uint32_t k = 4; k < gm[i].len && !bad; k++) bad = gm[i].b[k] != (uint8_t)(((got + k - 4) * 7 + 3) & 0xFF);
                got += gm[i].len - 4;
            }
            if (gm[i].type == AGP_FILE_END) ended = 1;
        }
        gm_clear();
    }
    CHECK(ended && got == (3u << 20) && !bad, "3 MB to a slow guest, intact (%llu bytes, %s)", (unsigned long long)got, bad ? "differs" : "same");
    CHECK(__atomic_load_n(&sends, __ATOMIC_SEQ_CST) > 0, "the host's writes were cut short and went on after room (%d)", sends);
    uint8_t b[16];
    agp_p32(b, id); agp_p32(b + 4, AGP_E_OK);
    g_send_all(sv[1], m, g_msg(m, AGP_FILE_DONE, b, 8, NULL, 0));

    /* 1 MB from the guest */
    agp_p32(b, 77); agp_p32(b + 4, 0); agp_p64(b + 8, 1u << 20);
    g_send_all(sv[1], m, g_msg(m, AGP_FILE_START, b, 16, "up.bin", 6));
    static uint8_t chunk[AGP_CHUNK + 4];
    for (uint32_t off = 0; off < (1u << 20); off += AGP_CHUNK) {
        agp_p32(chunk, 77);
        for (uint32_t k = 0; k < AGP_CHUNK; k++) chunk[4 + k] = (uint8_t)(off + k);
        g_send_all(sv[1], m, g_msg(m, AGP_FILE_DATA, chunk, 4 + AGP_CHUNK, NULL, 0));
        g_read(sv[1], 0);   /* the host's answers do not pile up */
    }
    agp_p32(b, 77);
    g_send_all(sv[1], m, g_msg(m, AGP_FILE_END, b, 4, NULL, 0));
    GMsg *q = NULL;
    for (int i = 0; i < 200 && !(q = gm_find(AGP_FILE_DONE)); i++) g_read(sv[1], 20);
    CHECK(q && agp_g32(q->b) == 77 && agp_g32(q->b + 4) == AGP_E_OK, "1 MB from the guest: done");
    CHECK(file_size(path_in("up.bin")) == (1 << 20), "... in the folder (%ld)", file_size(path_in("up.bin")));

    /* garbage: the stream is broken, the connection stays until the guest closes it */
    memset(m, 0xEE, 32);
    g_send_all(sv[1], m, 32);
    CHECK(wait_until(is_gone, 3000), "garbage: not connected");
    close(sv[1]);
    pthread_join(th, NULL);
    CHECK(s.why == 0, "the guest closed it: serve returned 0 (%d)", s.why);
    close(sv[0]);

    /* the stop flag ends a connection the guest keeps open */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    serve_start(&s, sv[0], &th);
    agp_dec_init(&gdec, gbody);
    g_send_all(sv[1], m, g_hello(m, 0));
    CHECK(wait_until(is_connected, 3000), "connected again (a new session)");
    ATOM_XCHG(&s.stop, 1);
    uint64_t ts = now_ms();
    pthread_join(th, NULL);
    CHECK(s.why == 1 && now_ms() - ts < 1000, "stop: served no longer (%d, %llu ms)", s.why, (unsigned long long)(now_ms() - ts));
    CHECK(!agent_connected(), "stop: the session ended");
    char e2[100];
    CHECK(!agent_clip_to_guest("x", 1) && !agent_send_name("big.bin", e2, sizeof e2), "nothing goes to a closed connection");
    close(sv[0]); close(sv[1]);
    gm_clear();
}

/* ------------------------------------------------------------ vsock: the Linux guest agent's Hyper-V socket path */
#ifdef T_HAVE_VSOCK
static int vs_listen(unsigned port)
{
    int s = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_vm a;
    memset(&a, 0, sizeof a);
    a.svm_family = AF_VSOCK; a.svm_cid = VMADDR_CID_ANY; a.svm_port = port;
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1)) { close(s); return -1; }
    return s;
}
static int vs_accept(int ls, int ms)
{
    struct pollfd pf = { ls, POLLIN, 0 };
    if (poll(&pf, 1, ms) <= 0) return -1;
    return accept4(ls, NULL, NULL, SOCK_CLOEXEC);
}
static int vs_loopback(unsigned port, int ls)   /* can this machine reach itself (CID 1)? */
{
    int c = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (c < 0) return 0;
    struct sockaddr_vm a;
    memset(&a, 0, sizeof a);
    a.svm_family = AF_VSOCK; a.svm_cid = 1; a.svm_port = port;
    int ok = connect(c, (struct sockaddr *)&a, sizeof a) == 0;
    close(c);
    if (ok) { int s = vs_accept(ls, 1000); if (s >= 0) close(s); }
    return ok;
}
static char g_clip_path[600], g_dir_path[600];
static int guest_has_file(void) { char p[700]; snprintf(p, sizeof p, "%s/tohost.txt", g_dir_path); return file_size(p) == 9; }
static uint32_t clip_gen0;
static int host_has_clip(void) { return agent_clip_gen() != clip_gen0; }
static int guest_has_clip(void)
{
    char b[64] = "";
    FILE *f = fopen(g_clip_path, "rb");
    size_t n = f ? fread(b, 1, sizeof b - 1, f) : 0;
    if (f) fclose(f);
    b[n] = 0;
    return !strcmp(b, "from the host");
}
static int test_vsock(const char *agent)
{
    unsigned port = 40000u + (unsigned)getpid() % 20000u;
    int ls = vs_listen(port);
    if (ls < 0 || !vs_loopback(port, ls)) {
        printf("SKIP: no vsock loopback on this kernel (AF_VSOCK to CID 1); the guest agent's Hyper-V socket path not run\n");
        if (ls >= 0) close(ls);
        return 0;
    }
    AgentCfg cfg = { DIRP, AGENT_BOTH, AGENT_BOTH };
    agent_init_on(&cfg, &agent_stream_transport);
    snprintf(g_clip_path, sizeof g_clip_path, "%s/guest-clip.txt", DIRP);
    snprintf(g_dir_path, sizeof g_dir_path, "%s/guest-received", DIRP);
    mkdir(g_dir_path, 0755);
    unlink(g_clip_path);
    char vs[64], clip[700];
    snprintf(vs, sizeof vs, "1:%u", port);
    snprintf(clip, sizeof clip, "file:%s", g_clip_path);
    char log[600];
    snprintf(log, sizeof log, "%s/guest-agent.log", DIRP);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 2); dup2(fd, 1); }
        execl(agent, agent, "--vsock", vs, "--clip", clip, "--dir", g_dir_path, "--no-power", "--no-time", (char *)NULL);
        _exit(127);
    }
    int c = vs_accept(ls, 5000);
    CHECK(c >= 0, "the guest agent connected over vsock");
    if (c < 0) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); close(ls); return 1; }
    Serve s;
    pthread_t th;
    serve_start(&s, c, &th);
    CHECK(wait_until(is_connected, 5000), "the guest agent said hello over vsock");
    static char st[8192];
    agent_status(st, sizeof st);
    char ver[32];
    snprintf(ver, sizeof ver, "\"vslop-agent %u\"", (unsigned)AGP_VERSION);
    CHECK(strstr(st, ver) != NULL, "it is vslop-agent: %s", st);
    /* a file to it */
    FILE *f = wopen(path_in("tohost.txt"));
    if (f) { fputs("to guest\n", f); fclose(f); }
    char err[200];
    CHECK(agent_send_name("tohost.txt", err, sizeof err), "file queued: %s", err);
    CHECK(wait_until(guest_has_file, 5000), "the file arrived in the guest's folder");
    /* the clipboard both ways (the agent polls its file once a second) */
    clip_gen0 = agent_clip_gen();
    f = wopen(g_clip_path);
    if (f) { fputs("from the guest", f); fclose(f); }
    CHECK(wait_until(host_has_clip, 5000), "the guest's clipboard reached the host");
    uint32_t gen = clip_gen0;
    size_t n = 0;
    char *t = agent_clip_from_guest(&gen, &n);
    CHECK(t && !strcmp(t, "from the guest"), "... as written: %s", t ? t : "(none)");
    free(t);
    CHECK(agent_clip_to_guest("from the host", 13) == 1, "clipboard to the guest queued");
    CHECK(wait_until(guest_has_clip, 5000), "the host's text reached the guest's clipboard");
    /* the host's side closes: the agent reconnects by itself */
    ATOM_XCHG(&s.stop, 1);
    pthread_join(th, NULL);
    close(c);
    c = vs_accept(ls, 5000);
    CHECK(c >= 0, "the guest agent connected again after the host closed");
    if (c >= 0) {
        serve_start(&s, c, &th);
        CHECK(wait_until(is_connected, 5000), "... and said hello");
        kill(pid, SIGTERM);
        pthread_join(th, NULL);
        CHECK(s.why == 0, "the agent ended: the guest closed it (%d)", s.why);
        close(c);
    } else kill(pid, SIGTERM);
    int ws = 0;
    waitpid(pid, &ws, 0);
    if (fails) { FILE *l = fopen(log, "rb"); char line[400]; while (l && fgets(line, sizeof line, l)) fprintf(stderr, "  guest: %s", line); if (l) fclose(l); }
    close(ls);
    printf("vsock: the guest agent over AF_VSOCK (CID 1 port %u)\n", port);
    return 1;
}
#endif

int main(int argc, char **argv)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&t_mtx, &ma);
    signal(SIGPIPE, SIG_IGN);
    snprintf(DIRP, sizeof DIRP, "build/agent-test/xfer-stream");
    mkdir("build/agent-test", 0755);
    mkdir(DIRP, 0755);
    if (argc >= 3 && !strcmp(argv[1], "vsock")) {
#ifdef T_HAVE_VSOCK
        test_vsock(argv[2]);
#else
        printf("SKIP: built without <linux/vm_sockets.h>\n");
#endif
    } else {
        fprintf(stderr, "-- memory\n"); test_memory();
        fprintf(stderr, "-- socket pair\n"); test_socketpair();
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
