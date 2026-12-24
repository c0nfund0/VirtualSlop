/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * bench64.c - vslbench64's shared part: the timing loop, the results block,
 * a small printf, and the CPU, memory and multi-CPU tests that both the
 * benchmark OS and vslbench-host run (bench64.h). Freestanding C: no libc
 * calls, so the same file builds into the kernel.
 *
 * Method (as vslbench v1): each test repeats a fixed unit of work, doubling
 * the batch until one batch takes about 1/40 of the test's time, then runs
 * batches for about b_seconds and reports units per second, or nanoseconds
 * per unit for latencies. The workloads are hand-written in work.S.
 */
#include "bench64.h"

double b_seconds = 2.0;
char b_note[64];

/* ------------------------------------------------------------ printf */

static size_t b_strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

typedef struct { char *buf; size_t n, len; } Out;

static void out_c(Out *o, char c)
{
    if (o->len + 1 < o->n) o->buf[o->len] = c;
    o->len++;
}

static void out_pad(Out *o, const char *s, size_t len, int width, int left, char padc)
{
    int pad = width > (int)len ? width - (int)len : 0;
    if (!left && padc == '0' && len && (*s == '-')) { out_c(o, '-'); s++; len--; }
    if (!left) while (pad-- > 0) out_c(o, padc);
    for (size_t i = 0; i < len; i++) out_c(o, s[i]);
    if (left) while (pad-- > 0) out_c(o, ' ');
}

static int fmt_u(char *t, unsigned long long v, int base, int upper)
{
    char r[24]; int n = 0;
    const char *dg = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do { r[n++] = dg[v % (unsigned)base]; v /= (unsigned)base; } while (v);
    for (int i = 0; i < n; i++) t[i] = r[n - 1 - i];
    return n;
}

/* %f for the values a benchmark prints: up to 1e18, precision 0..9 */
static int fmt_f(char *t, double v, int prec)
{
    int n = 0;
    if (v != v) { t[0] = 'n'; t[1] = 'a'; t[2] = 'n'; return 3; }
    if (v < 0) { t[n++] = '-'; v = -v; }
    if (v >= 1e18) { const char *s = "huge"; while (*s) t[n++] = *s++; return n; }
    if (prec > 9) prec = 9;
    double scale = 1;
    for (int i = 0; i < prec; i++) scale *= 10;
    unsigned long long whole = (unsigned long long)v;
    double frac = (v - (double)whole) * scale + 0.5;
    unsigned long long f = (unsigned long long)frac;
    if ((double)f >= scale) { whole++; f -= (unsigned long long)scale; }
    n += fmt_u(t + n, whole, 10, 0);
    if (prec) {
        char d[12]; int k = fmt_u(d, f, 10, 0);
        t[n++] = '.';
        for (int i = k; i < prec; i++) t[n++] = '0';
        for (int i = 0; i < k; i++) t[n++] = d[i];
    }
    return n;
}

int b_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    Out o = { buf, n, 0 };
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { out_c(&o, *p); continue; }
        p++;
        int left = 0, width = 0, prec = -1, lng = 0;
        char padc = ' ';
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') padc = '0';
            else break;
        }
        if (*p == '*') { width = va_arg(ap, int); p++; }
        else while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        if (*p == '.') {
            p++; prec = 0;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
        }
        while (*p == 'l' || *p == 'z') { lng++; p++; }
        char t[48]; int k = 0;
        switch (*p) {
        case 'd': case 'i': {
            long long v = lng ? va_arg(ap, long long) : va_arg(ap, int);
            unsigned long long u = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
            if (v < 0) t[k++] = '-';
            k += fmt_u(t + k, u, 10, 0);
            out_pad(&o, t, (size_t)k, width, left, padc);
            break; }
        case 'u': case 'x': case 'X': {
            unsigned long long v = lng ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned);
            k = fmt_u(t, v, *p == 'u' ? 10 : 16, *p == 'X');
            out_pad(&o, t, (size_t)k, width, left, padc);
            break; }
        case 'p':
            t[0] = '0'; t[1] = 'x';
            k = 2 + fmt_u(t + 2, (unsigned long long)(uintptr_t)va_arg(ap, void *), 16, 0);
            out_pad(&o, t, (size_t)k, width, left, padc);
            break;
        case 'f':
            k = fmt_f(t, va_arg(ap, double), prec < 0 ? 6 : prec);
            out_pad(&o, t, (size_t)k, width, left, padc);
            break;
        case 'c':
            t[0] = (char)va_arg(ap, int);
            out_pad(&o, t, 1, width, left, ' ');
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            size_t len = b_strlen(s);
            if (prec >= 0 && (size_t)prec < len) len = (size_t)prec;
            out_pad(&o, s, len, width, left, ' ');
            break; }
        case '%': out_c(&o, '%'); break;
        case 0: p--; break;
        default: out_c(&o, '%'); out_c(&o, *p); break;
        }
    }
    if (n) buf[o.len < n ? o.len : n - 1] = 0;
    return (int)o.len;
}

int b_snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = b_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

void b_printf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    b_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    bp_out(buf);
}

static void b_copy(char *d, const char *s, size_t n)
{
    size_t i = 0;
    for (; i + 1 < n && s[i]; i++) d[i] = s[i];
    if (n) d[i] = 0;
}

/* ------------------------------------------------------------ timing */

double b_rate(b_fn fn, void *ctx, double seconds)
{
    uint64_t want = (uint64_t)(seconds * 1e9);
    uint64_t batch_ns = want / 40, n = 1, dt = 0;
    if (batch_ns < 1000000) batch_ns = 1000000;
    for (;;) {                                      /* find a batch size */
        uint64_t t0 = bp_ns();
        fn(ctx, n);
        dt = bp_ns() - t0;
        if (dt >= batch_ns || n >= (1ULL << 40)) break;
        if (dt < batch_ns / 16) n *= 8; else n *= 2;
    }
    uint64_t units = n, total = dt;                 /* the last probe counts too */
    while (total < want) {
        uint64_t t0 = bp_ns();
        fn(ctx, n);
        total += bp_ns() - t0;
        units += n;
    }
    return total ? (double)units * 1e9 / (double)total : 0;
}

/* ------------------------------------------------------------ results */

#define B_MAXRES 192
#define B_MAXENV 40
typedef struct { char name[28], unit[12], note[64]; int status; double v; } Res;
static Res res[B_MAXRES];
static int nres;
static char envk[B_MAXENV][24], envv[B_MAXENV][128];
static int nenv;

void b_env(const char *key, const char *fmt, ...)
{
    if (nenv >= B_MAXENV) return;
    va_list ap;
    va_start(ap, fmt);
    b_copy(envk[nenv], key, sizeof envk[0]);
    b_vsnprintf(envv[nenv], sizeof envv[0], fmt, ap);
    va_end(ap);
    nenv++;
}

void b_result(const char *name, const char *unit, int status, double value, const char *note)
{
    if (nres >= B_MAXRES) return;
    Res *r = &res[nres++];
    b_copy(r->name, name, sizeof r->name);
    b_copy(r->unit, unit, sizeof r->unit);
    b_copy(r->note, note ? note : "", sizeof r->note);
    for (char *c = r->note; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
    r->status = status;
    r->v = value;
}

static const char *st_word[] = { "", "n/a", "fault", "timeout" };

static void val_text(const Res *r, char *t, size_t n)
{
    if (r->status != B_OK) { b_snprintf(t, n, "%s %s", st_word[r->status], r->note); return; }
    double v = r->v;
    int prec = v >= 1000 ? 0 : v >= 100 ? 1 : v >= 10 ? 2 : 3;
    b_snprintf(t, n, "%.*f", prec, v);
}

void b_block(void)
{
    char t[96];
    b_printf("VSLBENCH64 v%s begin\n", B64_VERSION);
    for (int i = 0; i < nenv; i++) b_printf("VSLBENCH64 v%s env %s %s\n", B64_VERSION, envk[i], envv[i]);
    for (int i = 0; i < nres; i++) {
        val_text(&res[i], t, sizeof t);
        b_printf("VSLBENCH64 v%s result %s %s %s\n", B64_VERSION, res[i].name, res[i].unit, t);
    }
    b_printf("VSLBENCH64 v%s end\n", B64_VERSION);
}

int b_nresults(void) { return nres; }
int b_result_text(int i, char *t, size_t n)
{
    if (i < 0 || i >= nres) return -1;
    char v[80];
    val_text(&res[i], v, sizeof v);
    b_snprintf(t, n, "%-14s %12.*s %s", res[i].name, 12, v, res[i].status == B_OK ? res[i].unit : "");
    return 0;
}

typedef struct { const btest *t; double v; } RunCtx;
static void run_one(void *arg)
{
    RunCtx *c = arg;
    c->v = c->t->run(c->t);
}

void b_run(const btest *t)
{
    char why[64];
    RunCtx c = { t, 0 };
    b_note[0] = 0;
    b_printf("  %-14s ", t->name);
    double lim = t->max_s > 0 ? t->max_s : b_seconds * 8 + 30;   /* setup (256 MB) takes time too */
    int r = bp_try(run_one, &c, lim, why, sizeof why);
    bp_mem_reset();
    Res tmp;
    if (r) {
        int st = why[0] == 't' ? B_TIMEOUT : B_FAULT;   /* "timeout ..." */
        b_result(t->name, t->unit, st, 0, why);
    } else if (c.v == B_NAV) {
        b_result(t->name, t->unit, B_NA, 0, b_note[0] ? b_note : "-");
    } else {
        b_result(t->name, t->unit, B_OK, c.v, "");
    }
    tmp = res[nres - 1];
    char v[96];
    val_text(&tmp, v, sizeof v);
    b_printf("%s %s\n", v, tmp.status == B_OK ? tmp.unit : "");
}

/* ------------------------------------------------------------ CPUID */

void b_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

int b_has_sse42(void)
{
    uint32_t r[4];
    b_cpuid(1, 0, r);
    return (r[2] >> 20) & 1;
}

int b_has_avx2fma(void)
{
    uint32_t r[4], m[4];
    b_cpuid(0, 0, m);
    b_cpuid(1, 0, r);
    if (!((r[2] >> 27) & 1) || !((r[2] >> 28) & 1) || !((r[2] >> 12) & 1)) return 0; /* OSXSAVE, AVX, FMA */
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 6) != 6) return 0;
    if (m[0] < 7) return 0;
    b_cpuid(7, 0, r);
    return (r[1] >> 5) & 1;
}

void b_cpu_name(char *out, size_t n)
{
    uint32_t r[4], s[12];
    b_cpuid(0x80000000u, 0, r);
    if (r[0] < 0x80000004u) { b_copy(out, "unknown", n); return; }
    for (uint32_t i = 0; i < 3; i++) b_cpuid(0x80000002u + i, 0, s + 4 * i);
    char *c = (char *)s, t[49];
    int k = 0, sp = 1;
    for (int i = 0; i < 48 && c[i]; i++) {
        char ch = c[i] >= 32 && c[i] < 127 ? c[i] : ' ';
        if (ch == ' ' && sp) continue;              /* trim and squeeze spaces */
        sp = ch == ' ';
        t[k++] = ch;
    }
    while (k && t[k - 1] == ' ') k--;
    t[k] = 0;
    b_copy(out, k ? t : "unknown", n);
}

void b_cpuid_max(uint32_t *basic, uint32_t *ext)
{
    uint32_t r[4];
    b_cpuid(0, 0, r);
    *basic = r[0];
    b_cpuid(0x80000000u, 0, r);
    *ext = r[0];
}

int b_hv_bit(void)
{
    uint32_t r[4];
    b_cpuid(1, 0, r);
    return (r[2] >> 31) & 1;
}

void b_hv_vendor(char *out, size_t n)
{
    uint32_t r[4];
    char t[13];
    int k = 0;
    b_cpuid(0x40000000u, 0, r);
    const uint32_t w[3] = { r[1], r[2], r[3] };
    for (int i = 0; i < 12; i++) {
        char c = (char)(w[i / 4] >> (8 * (i % 4)));
        if (c > 32 && c < 127) t[k++] = c;
        else if (c == ' ') t[k++] = '_';
    }
    t[k] = 0;
    b_copy(out, k ? t : "none", n);
}

/* ------------------------------------------------------------ CPU tests */

static volatile uint64_t sink;

static uint64_t f_alu(void *c, uint64_t n)    { (void)c; return sink += w_alu(n); }
static uint64_t f_muldiv(void *c, uint64_t n) { (void)c; return sink += w_muldiv(n); }
static uint64_t f_branch(void *c, uint64_t n) { (void)c; return sink += w_branch(n); }
static uint64_t f_sse2(void *c, uint64_t n)   { (void)c; return sink += w_sse2(n); }
static uint64_t f_avx2(void *c, uint64_t n)   { (void)c; return sink += w_avx2(n); }
static uint64_t f_cpuid(void *c, uint64_t n)  { (void)c; return sink += w_cpuid(n); }
static uint64_t f_rdtsc(void *c, uint64_t n)  { (void)c; return sink += w_rdtsc(n); }

static double t_alu(const btest *t)    { (void)t; return b_rate(f_alu, 0, b_seconds) * 24 / 1e6; }
static double t_muldiv(const btest *t) { (void)t; return 1e9 / b_rate(f_muldiv, 0, b_seconds); }
static double t_branch(const btest *t) { (void)t; return b_rate(f_branch, 0, b_seconds) * 3 / 1e6; }
static double t_sse2(const btest *t)   { (void)t; return b_rate(f_sse2, 0, b_seconds) * 32 / 1e6; }
static double t_avx2(const btest *t)
{
    (void)t;
    if (!b_has_avx2fma()) { b_copy(b_note, "no AVX2+FMA", sizeof b_note); return B_NAV; }
    return b_rate(f_avx2, 0, b_seconds) * 80 / 1e6;
}
static double t_cpuid(const btest *t)  { (void)t; return 1e9 / b_rate(f_cpuid, 0, b_seconds); }
static double t_rdtsc(const btest *t)  { (void)t; return 1e9 / b_rate(f_rdtsc, 0, b_seconds); }

#define CRC_BYTES 16384
static uint64_t f_crc(void *c, uint64_t n) { return sink += w_crc32(c, CRC_BYTES, n); }
static double t_crc(const btest *t)
{
    (void)t;
    if (!b_has_sse42()) { b_copy(b_note, "no SSE4.2", sizeof b_note); return B_NAV; }
    uint8_t *b = bp_mem(CRC_BYTES, 0);
    if (!b) { b_copy(b_note, "no memory", sizeof b_note); return B_NAV; }
    for (int i = 0; i < CRC_BYTES; i++) b[i] = (uint8_t)(i * 131 + 7);
    return b_rate(f_crc, b, b_seconds) * CRC_BYTES / 1e6;
}

/* ------------------------------------------------------------ memory tests */

#define BW_BYTES (64ULL << 20)
typedef struct { uint8_t *a, *b; uint64_t bytes; } Bw;
static uint64_t f_read(void *c, uint64_t n)
{
    Bw *w = c;
    for (uint64_t i = 0; i < n; i++) sink += w_read(w->a, w->bytes);
    return 0;
}
static uint64_t f_write(void *c, uint64_t n)
{
    Bw *w = c;
    for (uint64_t i = 0; i < n; i++) sink += w_write(w->a, w->bytes);
    return 0;
}
static uint64_t f_copy(void *c, uint64_t n)
{
    Bw *w = c;
    for (uint64_t i = 0; i < n; i++) sink += w_copy(w->b, w->a, w->bytes);
    return 0;
}

static int bw_setup(Bw *w, uint64_t bytes, int two)
{
    w->bytes = bytes;
    w->a = bp_mem(bytes, 0);
    w->b = two ? bp_mem(bytes, 0) : 0;
    if (!w->a || (two && !w->b)) { b_copy(b_note, "not enough memory", sizeof b_note); return -1; }
    w_write(w->a, bytes);                 /* touch it all before timing */
    if (two) w_write(w->b, bytes);
    return 0;
}

static double t_read(const btest *t)
{
    Bw w; (void)t;
    if (bw_setup(&w, BW_BYTES, 0)) return B_NAV;
    return b_rate(f_read, &w, b_seconds) * (double)w.bytes / 1e6;
}
static double t_write(const btest *t)
{
    Bw w; (void)t;
    if (bw_setup(&w, BW_BYTES, 0)) return B_NAV;
    return b_rate(f_write, &w, b_seconds) * (double)w.bytes / 1e6;
}
static double t_copy(const btest *t)
{
    Bw w; (void)t;
    if (bw_setup(&w, BW_BYTES / 2, 1)) return B_NAV;
    return b_rate(f_copy, &w, b_seconds) * (double)w.bytes / 1e6;
}

/* xorshift64*, for the random cycles */
static uint64_t rng_s = 0x2545F4914F6CDD1DULL;
static uint64_t rnd(void)
{
    rng_s ^= rng_s >> 12; rng_s ^= rng_s << 25; rng_s ^= rng_s >> 27;
    return rng_s * 0x2545F4914F6CDD1DULL;
}

/* A random single cycle (Sattolo) through n slots: slot i at
 * base + i*stride + off(i), each holding the address of the next. */
static void *chase_build(uint8_t *base, uint64_t n, uint64_t stride, int rand_line, uint32_t *perm)
{
    for (uint64_t i = 0; i < n; i++) perm[i] = (uint32_t)i;
    for (uint64_t i = n - 1; i > 0; i--) {
        uint64_t j = rnd() % i;
        uint32_t x = perm[i]; perm[i] = perm[j]; perm[j] = x;
    }
    /* perm as a cycle: slot k -> slot perm-order successor */
#define SLOT(i) ((void **)(base + (uint64_t)(i) * stride + (rand_line ? ((i) * 2654435761u % (stride / 64)) * 64 : 0)))
    for (uint64_t i = 0; i < n; i++) {
        uint32_t a = perm[i], b = perm[(i + 1) % n];
        *SLOT(a) = (void *)SLOT(b);
    }
    return (void *)SLOT(perm[0]);
#undef SLOT
}

typedef struct { void *p; } Chase;
static uint64_t f_chase(void *c, uint64_t n)
{
    Chase *ch = c;
    n = (n + 7) & ~7ULL;
    ch->p = w_chase(ch->p, n);
    return 0;
}

static double chase_ns(uint64_t bytes, uint64_t stride, int pages4k, int rand_line, double secs)
{
    uint64_t n = bytes / stride;
    if (n < 2) n = 2;
    uint32_t *perm = bp_mem(n * 4 + 4096, 0);
    uint8_t *buf = bp_mem(bytes < 4096 ? 4096 : bytes, pages4k);
    if (!perm || !buf) { b_copy(b_note, "not enough memory", sizeof b_note); return B_NAV; }
    Chase c = { chase_build(buf, n, stride, rand_line, perm) };
    f_chase(&c, n < 1024 ? 1024 : n);            /* warm up: one lap */
    double r = b_rate(f_chase, &c, secs);
    sink += (uintptr_t)c.p;
    return r > 0 ? 1e9 / r : B_NAV;
}

static double t_lat(const btest *t)  { return chase_ns(t->arg, 64, 0, 0, b_seconds / 2); }
/* one load per 4 KB page, at a varying line, pages in random order: almost
 * every load misses the TLB once the range is past its reach */
static double t_tlb4k(const btest *t) { return chase_ns(t->arg, 4096, 1, 1, b_seconds); }
static double t_tlb2m(const btest *t)
{
    if (!bp_mem_bigpages()) { b_copy(b_note, "no 2 MB pages here", sizeof b_note); return B_NAV; }
    return chase_ns(t->arg, 4096, 0, 1, b_seconds);
}

/* ------------------------------------------------------------ several CPUs */

typedef struct { double rate[B64_MAXCPU]; uint8_t *buf[B64_MAXCPU]; int read; } Par;
#define PAR_BYTES (16ULL << 20)

static uint64_t f_rd1(void *c, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) sink += w_read(c, PAR_BYTES);
    return 0;
}

static void par_job(int idx, void *arg)
{
    Par *p = arg;
    if (p->read) p->rate[idx] = b_rate(f_rd1, p->buf[idx], b_seconds / 2) * (double)PAR_BYTES / 1e6;
    else p->rate[idx] = b_rate(f_alu, 0, b_seconds / 2) * 24 / 1e6;
}

static double t_par(const btest *t)
{
    static Par p;
    int n = (int)(t->arg & 0xFFFF);
    p.read = (int)(t->arg >> 16);
    if (n > bp_ncpu()) { b_copy(b_note, "fewer CPUs", sizeof b_note); return B_NAV; }
    for (int i = 0; i < n; i++) {
        p.rate[i] = 0;
        if (p.read) {
            p.buf[i] = bp_mem(PAR_BYTES, 0);
            if (!p.buf[i]) { b_copy(b_note, "not enough memory", sizeof b_note); return B_NAV; }
            w_write(p.buf[i], PAR_BYTES);
        }
    }
    if (bp_parallel(n, par_job, &p)) { b_copy(b_note, "a CPU did not finish", sizeof b_note); return B_NAV; }
    double sum = 0;
    for (int i = 0; i < n; i++) sum += p.rate[i];
    return sum;
}

/* ------------------------------------------------------------ the list */

void b_run_common(void)
{
    static const btest cpu[] = {
        { "int_alu",    "Mop/s",   t_alu, 0, 0 },
        { "int_muldiv", "ns",      t_muldiv, 0, 0 },
        { "branch",     "Mbr/s",   t_branch, 0, 0 },
        { "fp_sse2",    "MFLOP/s", t_sse2, 0, 0 },
        { "fp_avx2",    "MFLOP/s", t_avx2, 0, 0 },
        { "crc32c",     "MB/s",    t_crc, 0, 0 },
        { "mem_read",   "MB/s",    t_read, 0, 0 },
        { "mem_write",  "MB/s",    t_write, 0, 0 },
        { "mem_copy",   "MB/s",    t_copy, 0, 0 },
        { "lat_4k",     "ns",      t_lat, 4ULL << 10, 0 },
        { "lat_32k",    "ns",      t_lat, 32ULL << 10, 0 },
        { "lat_256k",   "ns",      t_lat, 256ULL << 10, 0 },
        { "lat_2m",     "ns",      t_lat, 2ULL << 20, 0 },
        { "lat_16m",    "ns",      t_lat, 16ULL << 20, 0 },
        { "lat_64m",    "ns",      t_lat, 64ULL << 20, 0 },
        { "lat_256m",   "ns",      t_lat, 256ULL << 20, 0 },
        { "tlb_4k",     "ns",      t_tlb4k, 64ULL << 20, 0 },
        { "tlb_2m",     "ns",      t_tlb2m, 64ULL << 20, 0 },
        { "cpuid",      "ns",      t_cpuid, 0, 0 },
        { "rdtsc",      "ns",      t_rdtsc, 0, 0 },
    };
    /* half a second of work first, so a CPU that clocks up under load has */
    uint64_t t0 = bp_ns();
    while (bp_ns() - t0 < 500000000ULL) sink += w_alu(100000);
    for (size_t i = 0; i < sizeof cpu / sizeof cpu[0]; i++) b_run(&cpu[i]);
}

/* 1, 2, 4, ... and the total: alu and memory read on that many CPUs at once */
void b_run_smp(void)
{
    static char names[2][16][20];
    int n = bp_ncpu(), k = 0, counts[16];
    for (int c = 1; c < n && k < 15; c *= 2) counts[k++] = c;
    counts[k++] = n;
    for (int w = 0; w < 2; w++)
        for (int i = 0; i < k; i++) {
            b_snprintf(names[w][i], sizeof names[w][i], "smp_%s_%d", w ? "read" : "alu", counts[i]);
            btest t = { names[w][i], w ? "MB/s" : "Mop/s", t_par, (uint64_t)counts[i] | ((uint64_t)w << 16), 0 };
            b_run(&t);
        }
}
