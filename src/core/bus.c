/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bus.c - see bus.h. */
#include "core/bus.h"
#include "core/term_filter.h"
#include "core/boot_trace.h"
/* ------------------------------------------------------- device registry */
/* Optional modules register I/O port ranges here, and memory-mapped ranges
 * with bus_add_mmio() below. */
typedef struct {
    uint16_t lo, hi;
    uint32_t (*in)(void *ctx, uint16_t port, int size);
    void (*out)(void *ctx, uint16_t port, int size, uint32_t val);
    void *ctx;
} PortDev;
static PortDev devs[64];
static int ndevs;
/* quick ports (bus.h): what each slot asked for, and `port` when it holds */
enum { BUS_QUICK_MAX = 4 };
static struct { int h, write; uint16_t want; volatile atom_t port; } bq[BUS_QUICK_MAX];
static int nbq;
static int bus_owner(uint16_t p, int write)   /* the device bus_in()/bus_out() would call, -1 none */
{
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && (write ? devs[i].out != NULL : devs[i].in != NULL)) return i;
    return -1;
}
static void bus_quick_check(void)
{
    for (int i = 0; i < nbq; i++)
        ATOM_XCHG(&bq[i].port, bq[i].want && bus_owner(bq[i].want, bq[i].write) == bq[i].h ? bq[i].want : 0);
}
int bus_quick_add(int h, int write)
{
    if (nbq >= BUS_QUICK_MAX) return -1;
    bq[nbq].h = h; bq[nbq].write = write; bq[nbq].want = 0;
    ATOM_XCHG(&bq[nbq].port, 0);
    return nbq++;
}
void bus_quick_set(int slot, uint16_t port)
{
    if (slot < 0 || slot >= nbq) return;
    bq[slot].want = port;
    bus_quick_check();
}
uint16_t bus_quick_port(int slot)
{
    return slot >= 0 && slot < BUS_QUICK_MAX ? (uint16_t)ATOM_LOAD(&bq[slot].port) : 0;
}

/* Returns a handle for bus_move_port(). */
int bus_add_port(uint16_t lo, uint16_t hi,
                        uint32_t (*in)(void *, uint16_t, int),
                        void (*out)(void *, uint16_t, int, uint32_t), void *ctx)
{
    if (ndevs >= 64) die("too many devices");
    devs[ndevs].lo = lo; devs[ndevs].hi = hi;
    devs[ndevs].in = in; devs[ndevs].out = out; devs[ndevs].ctx = ctx;
    ndevs++;
    bus_quick_check();
    return ndevs - 1;
}
/* A PCI device whose base address register the guest reprogrammed: claim the
 * new range instead (lo > hi claims nothing). */
void bus_move_port(int h, uint16_t lo, uint16_t hi) { devs[h].lo = lo; devs[h].hi = hi; bus_quick_check(); }
int g_iotrace;   /* -iotrace: log every port access to stderr */
uint32_t bus_in(uint16_t p, int sz)
{
    uint32_t v = sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && devs[i].in) {
            v = devs[i].in(devs[i].ctx, p, sz);
            break;
        }
    if (g_iotrace) fprintf(stderr, "in%d  %04X = %X\n", sz, p, v);
    return v;
}
void bus_out(uint16_t p, int sz, uint32_t v)
{
    if (g_iotrace) fprintf(stderr, "out%d %04X , %X\n", sz, p, v);
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && devs[i].out) {
            devs[i].out(devs[i].ctx, p, sz, v);
            return;
        }
}
static MmioDev mmio_devs[32];
static int nmmio, mmio_unclaimed;

/* Returns a handle for bus_move_mmio(). */
int bus_add_mmio(uint64_t lo, uint64_t hi,
                        uint64_t (*rd)(void *, uint64_t, int),
                        void (*wr)(void *, uint64_t, int, uint64_t), void *ctx)
{
    if (nmmio >= 32) die("too many memory-mapped devices");
    MmioDev m = { lo, hi, rd, wr, ctx };
    mmio_devs[nmmio] = m;
    return nmmio++;
}
/* Move a range, e.g. when the guest reprograms a PCI BAR; lo > hi = off. */
void bus_move_mmio(int h, uint64_t lo, uint64_t hi) { mmio_devs[h].lo = lo; mmio_devs[h].hi = hi; }
MmioDev *mmio_find(uint64_t a)
{
    for (int i = 0; i < nmmio; i++)
        if (a >= mmio_devs[i].lo && a <= mmio_devs[i].hi) return &mmio_devs[i];
    return NULL;
}
static void mmio_note(const char *what, uint64_t a, int sz, uint64_t v)
{
    if (mmio_unclaimed++ < 8)
        fprintf(stderr, "vslop: unclaimed memory %s at 0x%llX, %d bytes, value 0x%llX\n",
                what, (unsigned long long)a, sz, (unsigned long long)v);
}
uint64_t mmio_read(uint64_t a, int sz)
{
    MmioDev *m = mmio_find(a);
    if (m && m->rd) return m->rd(m->ctx, a, sz);
    uint64_t v = sz >= 8 ? ~0ull : (1ull << (8 * sz)) - 1;
    mmio_note("read", a, sz, v);
    return v;
}
void mmio_write(uint64_t a, int sz, uint64_t v)
{
    MmioDev *m = mmio_find(a);
    if (m && m->wr) { m->wr(m->ctx, a, sz, v); return; }
    mmio_note("write", a, sz, v);
}

/* example module: debug console, port 0xE9 (bochs style). To stderr, which
 * is often a terminal or a log file (the manager's console.log): filtered
 * like COM1 (term_filter.h, SEC-010) and stopped after DEBUGCON_MAX bytes,
 * so a guest cannot fill the host's disk through it. */
#define DEBUGCON_MAX (16u << 20)
static void debugcon_out(void *c, uint16_t p, int sz, uint32_t v)
{
    static TermFilter tf;
    static uint32_t sent;
    (void)c; (void)p; (void)sz;
    if (BT_ON()) bt_console((uint8_t)v);   /* VSLOP_DEBUG=boot */
    if (sent >= DEBUGCON_MAX) return;
    uint8_t ob[TF_SEQ_MAX + 2];
    size_t n = term_filter(&tf, (uint8_t)v, ob);
    if (!n) return;
    sent += (uint32_t)n;
    fwrite(ob, 1, n, stderr);
    if (sent >= DEBUGCON_MAX) fprintf(stderr, "\nvslop: port E9h debug output stopped after %u MB\n", DEBUGCON_MAX >> 20);
}
void debugcon_register(void) { bus_add_port(0xE9, 0xE9, NULL, debugcon_out, NULL); }
