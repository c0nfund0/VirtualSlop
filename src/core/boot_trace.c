/* SPDX-License-Identifier: GPL-3.0-or-later */
/* boot_trace.c - see boot_trace.h. */
#include "core/boot_trace.h"
#include "core/base.h"
#include "core/term_filter.h"
#include <stdio.h>
#include <string.h>

/* Atomic helpers for the counters (any thread, no lock). */
#if defined(_MSC_VER)
#include <intrin.h>
typedef volatile __int64 bt_u64;
#define AT_ADD(p, v)  _InterlockedExchangeAdd64(&(p), (__int64)(v))
#define AT_GET(p)     ((uint64_t)_InterlockedOr64(&(p), 0))
#define AT_SET(p, v)  _InterlockedExchange64(&(p), (__int64)(v))
#define BT_SET(v)     _InterlockedExchange((volatile long *)&bt_active_, (long)(v))
#else
typedef uint64_t bt_u64;
#define AT_ADD(p, v)  __atomic_fetch_add(&(p), (uint64_t)(v), __ATOMIC_RELAXED)
#define AT_GET(p)     __atomic_load_n(&(p), __ATOMIC_RELAXED)
#define AT_SET(p, v)  __atomic_store_n(&(p), (uint64_t)(v), __ATOMIC_RELAXED)
#define BT_SET(v)     __atomic_store_n(&bt_active_, (v), __ATOMIC_SEQ_CST)
#endif

int bt_active_;

/* Atomic (any thread). */
static struct { bt_u64 exits, rd, rd_b, wr, wr_b, disk_ns, t0, deadline; } bt_c;
static int bt_seen_;   /* BT_M_* bits: written under bt_mtx, read relaxed outside it */

/* Under bt_mtx. */
static atom_t bt_mtx;
static struct { uint64_t t, exits, rd, rd_b, wr, wr_b, disk_ns; } bt_last;
static struct { uint64_t t; char what[48]; } bt_sum[BT_M_N];
static int bt_nsum, bt_lines;
static TermFilter bt_tf;

/* The device lock (machine_reset(), the console's port handlers). */
static int bt_traces;
static BtLine bt_ln;

static const char *const bt_names[BT_M_N] = {
    "start", "first exit", "console", "boot option", "loader starts", "EFI stub",
    "ExitBootServices", "OS virtio driver", "OS disk driver",
};
typedef char bt_names_complete[sizeof bt_names / sizeof bt_names[0] == BT_M_N ? 1 : -1];

static void bt_lock(void)
{
    for (unsigned i = 0; ATOM_XCHG(&bt_mtx, 1); i++)
        if (i >= 1000) host_sleep_ms(1);   /* the holder is blocked writing stderr: do not burn a CPU */
}
static void bt_unlock(void) { ATOM_XCHG(&bt_mtx, 0); }
static int bt_seen(void)
{
#if defined(_MSC_VER)
    return *(volatile int *)&bt_seen_;
#else
    return __atomic_load_n(&bt_seen_, __ATOMIC_RELAXED);
#endif
}
static void bt_seen_add(int m)
{
#if defined(_MSC_VER)
    *(volatile int *)&bt_seen_ |= 1 << m;
#else
    __atomic_store_n(&bt_seen_, bt_seen_ | 1 << m, __ATOMIC_RELAXED);
#endif
}

/* ------------------------------------------------------------ pure parts */
int bt_line_feed(BtLine *l, uint8_t c, char *out, size_t outn)
{
    int done = 0, carry = 0;
    switch (l->esc) {
    case 1:   /* after ESC */
        l->esc = c == '[' ? 2 : strchr("]P_^X", c) && c ? 3 : strchr("()*+#%", c) && c ? 4 : 0;
        l->esc_n = 0;
        return 0;
    case 2:   /* CSI: parameters up to a final byte; a cursor move or an erase ends the line */
        if (c >= 0x40 && c <= 0x7E) {
            l->esc = 0;
            if (c == 'H' || c == 'f' || c == 'J') done = 1;
            break;
        }
        if (++l->esc_n > 64 || c < 0x20) l->esc = 0;   /* not a sequence after all */
        return 0;
    case 3:   /* OSC, DCS ...: dropped up to BEL or ESC */
        if (c == 7 || ++l->esc_n > 256) l->esc = 0;
        else if (c == 0x1B) l->esc = 1;
        return 0;
    case 4: l->esc = 0; return 0;
    default:
        if (c == 0x1B) { l->esc = 1; return 0; }
        if (c == '\r' || c == '\n') { done = 1; break; }
        if (c == '\t') c = ' ';
        if (c < 0x20 || c > 0x7E) return 0;   /* other controls, UTF-8 (box drawing): left out */
        if (l->n < BT_LINE_MAX) { l->buf[l->n++] = (char)c; return 0; }
        done = carry = 1;   /* full: this part now, the byte starts the next */
    }
    /* the line so far, trimmed */
    int a = 0, b = l->n;
    while (a < b && l->buf[a] == ' ') a++;
    while (b > a && l->buf[b - 1] == ' ') b--;
    int got = done && b > a && outn > 1;
    if (got) {
        size_t k = (size_t)(b - a) < outn - 1 ? (size_t)(b - a) : outn - 1;
        memcpy(out, l->buf + a, k);
        out[k] = 0;
    }
    l->n = 0;
    if (carry) l->buf[l->n++] = (char)c;
    return got;
}

int bt_line_milestone(const char *s)
{
    if (strstr(s, "BdsDxe: loading")) return BT_M_LOADING;
    if (strstr(s, "BdsDxe: starting")) return BT_M_STARTING;
    if (strstr(s, "EFI stub: ")) return BT_M_STUB;
    return -1;
}

size_t bt_fmt_phase(char *out, size_t n, uint64_t dt_ns, uint64_t rd, uint64_t rd_b,
                    uint64_t wr, uint64_t disk_ns, uint64_t exits)
{
    int k = snprintf(out, n, "+%.1f ms: %llu disk reads, %.1f MB in %.1f ms, %llu writes; %llu exits",
                     (double)dt_ns / 1e6, (unsigned long long)rd, (double)rd_b / 1048576.0,
                     (double)disk_ns / 1e6, (unsigned long long)wr, (unsigned long long)exits);
    return k < 0 ? 0 : (size_t)k < n ? (size_t)k : n ? n - 1 : 0;
}

/* ------------------------------------------------------------ output */
/* One line to stderr, through term_filter() (the text is printable ASCII
 * already; the filter is the rule for anything the guest wrote). bt_mtx held. */
static void bt_put(const char *s)
{
    char o[512];
    size_t k = 0;
    for (; *s && k + TF_SEQ_MAX + 2 < sizeof o; s++) {
        uint8_t ob[TF_SEQ_MAX + 2];
        size_t m = term_filter(&bt_tf, (uint8_t)*s, ob);
        memcpy(o + k, ob, m);
        k += m;
    }
    o[k++] = '\n';
    fwrite(o, 1, k, stderr);
}
static double bt_ms(uint64_t now)
{
    uint64_t t0 = AT_GET(bt_c.t0);
    return now > t0 ? (double)(now - t0) / 1e6 : 0.0;
}

/* The summary, and the trace off. bt_mtx held. */
static void bt_end_locked(const char *why)
{
    char s[1024];
    size_t k = (size_t)snprintf(s, sizeof s, "boot: summary%s%s%s:", why ? " (" : "", why ? why : "", why ? ")" : "");
    for (int i = 0; i < bt_nsum && k < sizeof s; i++)
        k += (size_t)snprintf(s + k, sizeof s - k, "%s %.0f ms %s", i ? "," : "", (double)bt_sum[i].t / 1e6, bt_sum[i].what);
    if (k < sizeof s)
        snprintf(s + k, sizeof s - k, "; in all %.1f MB read in %llu disk reads taking %.0f ms, %.1f MB written, %llu exits",
                 (double)AT_GET(bt_c.rd_b) / 1048576.0, (unsigned long long)AT_GET(bt_c.rd), (double)AT_GET(bt_c.disk_ns) / 1e6,
                 (double)AT_GET(bt_c.wr_b) / 1048576.0, (unsigned long long)AT_GET(bt_c.exits));
    bt_put(s);
    BT_SET(0);
}

/* Milestone m, once a trace: its line with the phase since the last one. */
static void bt_mile(int m, const char *what)
{
    if (bt_seen() >> m & 1) return;
    bt_lock();
    if (!BT_ON() || (bt_seen_ >> m & 1)) { bt_unlock(); return; }
    bt_seen_add(m);
    uint64_t now = host_ns();
    uint64_t ex = AT_GET(bt_c.exits), rd = AT_GET(bt_c.rd), rb = AT_GET(bt_c.rd_b), wr = AT_GET(bt_c.wr),
             wb = AT_GET(bt_c.wr_b), dn = AT_GET(bt_c.disk_ns);
    char ph[200], s[400];
    bt_fmt_phase(ph, sizeof ph, now - bt_last.t, rd - bt_last.rd, rb - bt_last.rd_b, wr - bt_last.wr,
                 dn - bt_last.disk_ns, ex - bt_last.exits);
    snprintf(s, sizeof s, "boot: %8.1f ms  %s  (%s)", bt_ms(now), what, ph);
    bt_put(s);
    bt_last.t = now; bt_last.exits = ex; bt_last.rd = rd; bt_last.rd_b = rb;
    bt_last.wr = wr; bt_last.wr_b = wb; bt_last.disk_ns = dn;
    if (bt_nsum < BT_M_N) {
        uint64_t t0 = AT_GET(bt_c.t0);
        bt_sum[bt_nsum].t = now > t0 ? now - t0 : 0;
        snprintf(bt_sum[bt_nsum].what, sizeof bt_sum[bt_nsum].what, "%s", bt_names[m]);
        bt_nsum++;
    }
    if (m == BT_M_OSDISK) bt_end_locked(NULL);
    bt_unlock();
}

/* An informational line (a controller reset that is no milestone), within
 * the console lines' budget. */
static void bt_note(const char *what)
{
    bt_lock();
    if (BT_ON() && bt_lines < BT_LINES_MAX) {
        char s[300];
        bt_lines++;
        snprintf(s, sizeof s, "boot: %8.1f ms  %s", bt_ms(host_ns()), what);
        bt_put(s);
    }
    bt_unlock();
}

/* ------------------------------------------------------------ hooks */
void bt_reset(int ncpu)
{
    static int seen, on;
    if (BT_ON()) bt_stop("the guest reset before the OS took over");
    if (!debug_on("boot", &seen, &on) || bt_traces >= BT_TRACES_MAX) return;
    bt_traces++;
    bt_lock();
    uint64_t now = host_ns();
    AT_SET(bt_c.exits, 0); AT_SET(bt_c.rd, 0); AT_SET(bt_c.rd_b, 0); AT_SET(bt_c.wr, 0);
    AT_SET(bt_c.wr_b, 0); AT_SET(bt_c.disk_ns, 0);
    AT_SET(bt_c.t0, now);
    AT_SET(bt_c.deadline, now + (uint64_t)BT_DEADLINE_S * 1000000000ull);
    memset(&bt_last, 0, sizeof bt_last);
    bt_last.t = now;
    bt_nsum = bt_lines = 0;
#if defined(_MSC_VER)
    *(volatile int *)&bt_seen_ = 0;
#else
    __atomic_store_n(&bt_seen_, 0, __ATOMIC_RELAXED);
#endif
    memset(&bt_ln, 0, sizeof bt_ln);
    BT_SET(1);
    bt_unlock();
    char s[80];
    snprintf(s, sizeof s, "start: %d CPU%s made (trace %d of at most %d)", ncpu, ncpu == 1 ? "" : "s", bt_traces, BT_TRACES_MAX);
    bt_mile(BT_M_START, s);
}

void bt_stop(const char *why)
{
    bt_lock();
    if (BT_ON()) {
        char s[200];
        snprintf(s, sizeof s, "boot: %8.1f ms  trace ends: %s", bt_ms(host_ns()), why);
        bt_put(s);
        bt_end_locked(why);
    }
    bt_unlock();
}

void bt_exit(void)
{
    AT_ADD(bt_c.exits, 1);
    if (!(bt_seen() >> BT_M_EXIT1 & 1)) bt_mile(BT_M_EXIT1, "first exit: the CPU runs the firmware");
    if (host_ns() > AT_GET(bt_c.deadline)) {
        char s[80];
        snprintf(s, sizeof s, "no OS driver seen in %d s", BT_DEADLINE_S);
        bt_stop(s);
    }
}

void bt_disk(int wr, uint64_t bytes, uint64_t ns)
{
    if (wr) { AT_ADD(bt_c.wr, 1); AT_ADD(bt_c.wr_b, bytes); }
    else { AT_ADD(bt_c.rd, 1); AT_ADD(bt_c.rd_b, bytes); }
    AT_ADD(bt_c.disk_ns, ns);
}

static const char *const bt_mlabel[BT_M_N] = {
    [BT_M_LOADING] = "boot option: the firmware loads it (BdsDxe: loading)",
    [BT_M_STARTING] = "loader starts: the boot option's image runs (BdsDxe: starting)",
    [BT_M_STUB] = "EFI stub: the Linux kernel's EFI stub runs (the loader is done)",
};

void bt_console(uint8_t c)
{
    char line[BT_LINE_MAX + 1];
    if (!bt_line_feed(&bt_ln, c, line, sizeof line)) return;
    bt_lock();
    if (BT_ON() && bt_lines < BT_LINES_MAX) {
        char s[BT_LINE_MAX + 64];
        snprintf(s, sizeof s, "boot: %8.1f ms  console: %s", bt_ms(host_ns()), line);
        bt_put(s);
        if (++bt_lines == BT_LINES_MAX) bt_put("boot: (no more console or controller lines in this trace)");
    }
    bt_unlock();
    bt_mile(BT_M_CONSOLE, "console: the first line of console text");
    int m = bt_line_milestone(line);
    if (m >= 0) bt_mile(m, bt_mlabel[m]);
}

static int bt_after_loader(void) { return (bt_seen() & (1 << BT_M_STARTING | 1 << BT_M_STUB | 1 << BT_M_EBS)) != 0; }

void bt_ctrl_reset(int ctrl)
{
    if (ctrl == BT_CTRL_NVME) bt_mile(BT_M_OSDISK, "OS disk driver: the NVMe controller is disabled (CC.EN 1 -> 0)");
    else if (bt_after_loader()) bt_mile(BT_M_OSDISK, "OS disk driver: the AHCI controller is reset (GHC.HR)");
    else bt_note("AHCI controller reset (GHC.HR) by the firmware");
}

static const char *bt_virtio_name(uint16_t id)
{
    switch (id) {
    case 1: return "virtio-net";
    case 2: return "virtio-blk";
    case 3: return "virtio-serial";
    case 4: return "virtio-rng";
    case 16: return "virtio-gpu";
    case 18: return "virtio-input";
    case 26: return "virtio-fs";
    default: return "virtio";
    }
}

void bt_virtio_status(uint16_t virtio_id, uint8_t old, uint8_t s)
{
    char w[120];
    const char *name = bt_virtio_name(virtio_id);
    if (!s && (old & 4)) {   /* DRIVER_OK -> reset */
        snprintf(w, sizeof w, "ExitBootServices: the firmware resets %s", name);
        if (bt_seen() >> BT_M_EBS & 1) {
            snprintf(w, sizeof w, "%s reset from a running state", name);
            bt_note(w);
        } else bt_mile(BT_M_EBS, w);
        return;
    }
    if (old || !s) return;   /* only the start of a set-up: 0 -> ACKNOWLEDGE */
    if (virtio_id == 2 && bt_after_loader()) {
        bt_mile(BT_M_OSDISK, "OS disk driver: the virtio-blk device is set up again");
        return;
    }
    if (bt_seen() >> BT_M_EBS & 1) {
        snprintf(w, sizeof w, "OS virtio driver: %s is set up again", name);
        bt_mile(BT_M_OSVIRTIO, w);
    }
}
