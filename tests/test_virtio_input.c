// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtio_input.c - virtio-input (src/dev/dev_virtio_input.c,
 * -virtio-input) and the input routing (src/core/input.c) driven like
 * Linux's virtio_input driver, with no hypervisor: PCI identity, every
 * configuration select/subsel the driver asks (and every other one), queue
 * set-up, keys (scan codes and BIOS key words) and tablet events as evdev
 * events, the status queue, the routing before and after the driver runs,
 * a snapshot round trip and a reset. Then hostile use: short and read-only
 * event buffers, a looping chain, writes all over the configuration, a
 * driver that stops taking events (presses dropped, releases kept), queue
 * sizes that are not powers of two. Last, -profile secure's option checks
 * and the devices it leaves on the bus. tests/test_virtio_input.sh runs it
 * under ASan and UBSan.
 */
#include <stdint.h>
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }

/* One device as the driver sees it. Queue 0 events, 1 status. */
#define QN 8u
typedef struct {
    int slot;
    uint64_t bar;
    uint64_t desc[2], avail[2], used[2], buf;
    uint16_t aidx[2], useen[2];
} Drv;
static Drv kb = { 0x10, 0, { 0x100000, 0x120000 }, { 0x108000, 0x128000 }, { 0x10C000, 0x12C000 }, 0x140000, { 0, 0 }, { 0, 0 } };
static Drv tb = { 0x11, 0, { 0x200000, 0x220000 }, { 0x208000, 0x228000 }, { 0x20C000, 0x22C000 }, 0x240000, { 0, 0 }, { 0, 0 } };
static uint64_t mr(Drv *d, uint32_t off, int sz) { return mmio_read(d->bar + off, sz); }
static void mw(Drv *d, uint32_t off, int sz, uint64_t v) { mmio_write(d->bar + off, sz, v); }
static uint8_t status(Drv *d) { return (uint8_t)mr(d, 0x14, 1); }

static void desc(Drv *d, int q, uint16_t i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    uint8_t e[16];
    memcpy(e, &addr, 8); memcpy(e + 8, &len, 4); memcpy(e + 12, &flags, 2); memcpy(e + 14, &next, 2);
    g_put(d->desc[q] + 16u * i, e, 16);
}
static void avail_add(Drv *d, int q, uint16_t head)
{
    g16(d->avail[q] + 4 + 2u * (d->aidx[q] % QN), head);
    d->aidx[q]++;
    g16(d->avail[q] + 2, d->aidx[q]);
}
static void qkick(Drv *d, int q) { mw(d, 0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q); }
static uint16_t used_idx(Drv *d, int q) { return r16(d->used[q] + 2); }
static void used_el(Drv *d, int q, uint16_t i, uint32_t *id, uint32_t *len)
{
    uint8_t e[8];
    g_get(d->used[q] + 4 + 8u * (i % QN), e, 8);
    memcpy(id, e, 4); memcpy(len, e + 4, 4);
}

/* The driver's set-up: features (none but VERSION_1), queues, DRIVER_OK. */
static int drv_setup(Drv *d, uint16_t qsize)
{
    mw(d, 0x14, 1, 0);
    mw(d, 0x14, 1, 1); mw(d, 0x14, 1, 3);
    mw(d, 0x08, 4, 1); mw(d, 0x0C, 4, 1);   /* VERSION_1 */
    mw(d, 0x08, 4, 0); mw(d, 0x0C, 4, 0);
    mw(d, 0x14, 1, 0x0B);
    if (!(status(d) & 8)) return 0;
    for (int q = 0; q < 2; q++) {
        mw(d, 0x16, 2, (uint64_t)q);
        mw(d, 0x18, 2, qsize);
        mw(d, 0x1A, 2, (uint64_t)q);
        mw(d, 0x20, 8, d->desc[q]); mw(d, 0x28, 8, d->avail[q]); mw(d, 0x30, 8, d->used[q]);
        uint8_t z[0x1000]; memset(z, 0, sizeof z);
        g_put(d->avail[q], z, 4 + 2 * QN + 2); g_put(d->used[q], z, 4 + 8 * QN + 2);
        mw(d, 0x1C, 2, 1);
        d->aidx[q] = d->useen[q] = 0;
    }
    mw(d, 0x14, 1, 0x0F);
    return status(d) == 0x0F;
}
/* Event buffers: one 8-byte buffer per descriptor, as Linux posts them. */
static void post_events(Drv *d, int n, uint32_t len, uint16_t flags)
{
    for (int k = 0; k < n; k++) {
        uint16_t i = (uint16_t)(d->aidx[0] % QN);
        desc(d, 0, i, d->buf + 16u * i, len, flags, 0);
        avail_add(d, 0, i);
    }
    qkick(d, 0);
}
typedef struct { uint16_t type, code; int32_t value; } Ev;
/* Events the device handed back since the last call (each buffer re-posted). */
static int take_events(Drv *d, Ev *out, int max, int repost)
{
    int n = 0;
    vin_poll();
    while (d->useen[0] != used_idx(d, 0)) {
        uint32_t id, len;
        used_el(d, 0, d->useen[0], &id, &len);
        d->useen[0]++;
        if (len == 8 && n < max) {
            uint8_t m[8];
            g_get(d->buf + 16u * (id % QN), m, 8);
            memcpy(&out[n].type, m, 2); memcpy(&out[n].code, m + 2, 2); memcpy(&out[n].value, m + 4, 4);
            n++;
        }
        if (repost) { desc(d, 0, (uint16_t)id, d->buf + 16u * (id % QN), 8, 2, 0); avail_add(d, 0, (uint16_t)id); }
    }
    if (repost) { qkick(d, 0); vin_poll(); }
    return n;
}
/* All events until none come, re-posting buffers. */
static int drain(Drv *d, Ev *out, int max)
{
    int n = 0;
    for (int k = 0; k < 64; k++) {
        int got = take_events(d, out + n, max - n, 1);
        n += got;
        if (!got && d->useen[0] == used_idx(d, 0)) break;
    }
    return n;
}

static uint8_t cfg_sel(Drv *d, uint8_t sel, uint8_t sub, uint8_t *u)
{
    mw(d, 0x1000, 1, sel);
    mw(d, 0x1001, 1, sub);
    uint8_t size = (uint8_t)mr(d, 0x1002, 1);
    for (int i = 0; i < 128; i++) u[i] = (uint8_t)mr(d, 0x1008 + (uint32_t)i, 1);
    return size;
}
static int bit(const uint8_t *u, unsigned b) { return u[b / 8] >> (b % 8) & 1; }

static void test_pci(void)
{
    for (int s = 0x10; s <= 0x11; s++) {
        CHECK(cfg_rd(s, 0, 2) == 0x1AF4 && cfg_rd(s, 2, 2) == 0x1052, "1AF4:1052 at 00:%02X.0 (got %04X:%04X)", s, cfg_rd(s, 0, 2), cfg_rd(s, 2, 2));
        CHECK((cfg_rd(s, 8, 4) >> 8) == 0x098000, "class: input, other");
        CHECK(cfg_rd(s, 8, 1) == 1, "revision 1 (modern)");
        CHECK(cfg_rd(s, 0x2C, 2) == 0x1AF4 && cfg_rd(s, 0x2E, 2) == 0x1100, "subsystem 1AF4:1100");
        cfg_wr(s, 4, 2, 6);
    }
    kb.bar = (uint64_t)(cfg_rd(0x10, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x10, 0x14, 4) << 32;
    tb.bar = (uint64_t)(cfg_rd(0x11, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x11, 0x14, 4) << 32;
    CHECK(kb.bar && tb.bar && kb.bar != tb.bar, "BAR0s placed");
    mw(&kb, 0x00, 4, 0);
    CHECK(mr(&kb, 0x04, 4) == 0, "no device features (low)");
    mw(&kb, 0x00, 4, 1);
    CHECK(mr(&kb, 0x04, 4) == 1, "VERSION_1 only");
    mw(&kb, 0x16, 2, 0);
    CHECK(mr(&kb, 0x18, 2) == 64, "event queue size 64");
    mw(&kb, 0x16, 2, 2);
    CHECK(mr(&kb, 0x18, 2) == 0, "no queue 2");
}

static void test_config(void)
{
    uint8_t u[128];
    uint8_t n = cfg_sel(&kb, 1, 0, u);
    CHECK(n == strlen("vslop virtio keyboard") && !memcmp(u, "vslop virtio keyboard", n), "keyboard ID_NAME");
    n = cfg_sel(&tb, 1, 0, u);
    CHECK(n == strlen("vslop virtio tablet") && !memcmp(u, "vslop virtio tablet", n), "tablet ID_NAME");
    CHECK(cfg_sel(&kb, 2, 0, u) > 0, "ID_SERIAL");
    n = cfg_sel(&tb, 3, 0, u);
    CHECK(n == 8 && u[0] == 6 && u[2] == 0xF4 && u[3] == 0x1A && u[4] == 3, "tablet ID_DEVIDS: BUS_VIRTUAL, 1AF4, product 3");
    CHECK(cfg_sel(&kb, 0x10, 0, u) == 0, "PROP_BITS: none");
    n = cfg_sel(&kb, 0x11, 1, u);
    CHECK(n > 0 && bit(u, 1) && bit(u, 30) && bit(u, 88) && bit(u, 96) && bit(u, 103) && bit(u, 125) && !bit(u, 0) &&
          !bit(u, 0x110), "keyboard EV_KEY: Esc, A, F12, KP Enter, Up, LWin; no BTN_LEFT (size %u)", n);
    CHECK(cfg_sel(&kb, 0x11, 3, u) == 0 && cfg_sel(&kb, 0x11, 2, u) == 0, "keyboard: no EV_ABS, EV_REL");
    CHECK(cfg_sel(&kb, 0x11, 0x11, u) == 1 && u[0] == 7, "keyboard EV_LED: Num, Caps, Scroll");
    CHECK(cfg_sel(&kb, 0x11, 0x14, u) >= 1, "keyboard EV_REP");
    CHECK(cfg_sel(&kb, 0x11, 0, u) == 1 && u[0] == 1, "EV_SYN: SYN_REPORT");
    n = cfg_sel(&tb, 0x11, 1, u);
    CHECK(n == 35 && bit(u, 0x110) && bit(u, 0x111) && bit(u, 0x112) && !bit(u, 30), "tablet EV_KEY: three buttons (size %u)", n);
    n = cfg_sel(&tb, 0x11, 3, u);
    CHECK(n == 1 && u[0] == 3, "tablet EV_ABS: X, Y");
    n = cfg_sel(&tb, 0x11, 2, u);
    CHECK(n == 2 && bit(u, 8), "tablet EV_REL: wheel");
    CHECK(cfg_sel(&tb, 0x11, 0x11, u) == 0, "tablet: no LEDs");
    for (int a = 0; a < 2; a++) {
        n = cfg_sel(&tb, 0x12, (uint8_t)a, u);
        uint32_t mn, mx;
        memcpy(&mn, u, 4); memcpy(&mx, u + 4, 4);
        CHECK(n == 20 && mn == 0 && mx == 32767, "ABS_INFO %d: 0-32767", a);
    }
    CHECK(cfg_sel(&tb, 0x12, 2, u) == 0 && cfg_sel(&kb, 0x12, 0, u) == 0, "ABS_INFO: none for other axes or the keyboard");
    /* every select/subsel: a size within the union, bytes past it zero */
    int bad = 0;
    for (int s = 0; s < 256; s++)
        for (int b = 0; b < 256; b++) {
            Drv *d = (s + b) & 1 ? &kb : &tb;
            n = cfg_sel(d, (uint8_t)s, (uint8_t)b, u);
            if (n > 128) bad++;
            for (int i = n; i < 128; i++) if (u[i]) { bad++; break; }
        }
    CHECK(!bad, "65536 selects: sizes within 128, nothing past them (%d bad)", bad);
    /* the driver may write only select and subsel */
    cfg_sel(&kb, 1, 0, u);
    for (uint32_t o = 2; o < 136; o += 3) mw(&kb, 0x1000 + o, 1, 0xA5);
    mw(&kb, 0x1000 + 130, 8, ~0ull);
    mw(&kb, 0x1000 + 200, 4, ~0u);   /* past the configuration */
    n = (uint8_t)mr(&kb, 0x1002, 1);
    CHECK(n == strlen("vslop virtio keyboard") && mr(&kb, 0x1008, 1) == 'v', "writes past subsel ignored");
    mw(&kb, 0x1000, 2, 0x0111);      /* select and subsel in one write */
    CHECK(mr(&kb, 0x1002, 1) > 0 && (mr(&kb, 0x1008 + 3, 1) & 0x40), "a 2-byte write sets both (EV_BITS / EV_KEY: A)");
}

static void test_events(void)
{
    Ev e[256];
    CHECK(!input_kbd_active() && !input_tablet_active(), "nothing active before the driver");
    stub_guest_reads = 1; stub_kbd_n = 0;
    input_kbd_scan(0x1E, 0, 1);       /* no virtio driver, no USB: nothing taken */
    CHECK(!vin_kbd_pending(), "no virtio events while the driver is not there");
    kbd_push(0x1E61);                 /* goes to PS/2 */
    host_sleep_ms(1);
    CHECK(stub_kbd_n > 0, "kbd_push() goes to PS/2 before the driver (%u bytes)", stub_kbd_n);

    CHECK(drv_setup(&kb, QN) && drv_setup(&tb, QN), "driver set-up (DRIVER_OK)");
    CHECK(!input_kbd_active(), "not active before event buffers are posted");
    post_events(&kb, QN, 8, 2);
    post_events(&tb, QN, 8, 2);
    CHECK(input_kbd_active() && input_tablet_active(), "active once buffers are posted");
    CHECK(!strcmp(input_kbd_where(), "virtio keyboard"), "keys go to the virtio keyboard");

    input_kbd_scan(0x1E, 0, 1);
    input_kbd_scan(0x1E, 0, 1);       /* host auto-repeat: dropped, the guest repeats */
    input_kbd_scan(0x1E, 0, 0);
    input_kbd_scan(0x48, 1, 1);       /* Up */
    input_kbd_release(0x48, 1);
    input_kbd_release(0x48, 1);       /* a stray release: nothing */
    int n = drain(&kb, e, 256);
    CHECK(n == 8, "4 key events + 4 SYN (got %d)", n);
    CHECK(n >= 8 && e[0].type == 1 && e[0].code == 30 && e[0].value == 1 && e[1].type == 0 && e[2].code == 30 && e[2].value == 0 &&
          e[4].code == 103 && e[4].value == 1 && e[6].code == 103 && e[6].value == 0, "A down/up, Up down/up");
    stub_kbd_n = 0;
    kbd_push(0x1E41);                 /* 'A' as a BIOS key word: Shift + a */
    host_sleep_ms(1);
    CHECK(stub_kbd_n == 0, "kbd_push() goes to virtio once its driver runs");
    n = drain(&kb, e, 256);
    CHECK(n == 8 && e[0].code == 42 && e[0].value == 1 && e[2].code == 30 && e[4].code == 30 && e[4].value == 0 &&
          e[6].code == 42 && e[6].value == 0, "Shift down, a down, a up, Shift up (got %d)", n);
    input_kbd_keyword(0x4800);        /* gray Up from the BIOS key word: E0 48 */
    n = drain(&kb, e, 256);
    CHECK(n == 4 && e[0].code == 103, "key word 4800h: KEY_UP (code %u)", n ? e[0].code : 0);

    input_tablet_event(16384, 100, 1, 0);
    input_tablet_event(16384, 100, 1, 0);   /* nothing changed: no events */
    input_tablet_event(20000, 200, 0, -2);
    input_tablet_event(-5, 99999, 6, 200);  /* clamped */
    n = drain(&tb, e, 256);
    CHECK(n == 4 + 5 + 6, "tablet events (got %d)", n);
    CHECK(n >= 4 && e[0].type == 3 && e[0].code == 0 && e[0].value == 16384 && e[1].type == 3 && e[1].code == 1 && e[1].value == 100 &&
          e[2].type == 1 && e[2].code == 0x110 && e[2].value == 1 && e[3].type == 0, "abs X, abs Y, BTN_LEFT down, SYN");
    CHECK(n >= 9 && e[6].code == 0x110 && e[6].value == 0 && e[7].type == 2 && e[7].code == 8 && e[7].value == -2, "left up, wheel -2");
    CHECK(n >= 15 && e[9].value == 0 && e[10].value == 32767 && e[11].code == 0x111 && e[12].code == 0x112 && e[13].type == 2 &&
          e[13].value == 127 && e[14].type == 0, "clamped to 0/32767, right + middle, wheel clamped to 127");

    /* movement held back (a desktop is starting): buttons, the wheel and keys are not */
    input_tablet_event(100, 100, 0, 0);
    (void)drain(&tb, e, 256);
    input_pointer_hold(60000, 0);
    input_tablet_event(1000, 1000, 0, 0);
    input_tablet_event(2000, 2100, 0, 0);
    input_pointer_poll();
    CHECK(input_pointer_held() && drain(&tb, e, 256) == 0, "held: movement does not reach the guest");
    input_tablet_event(3000, 3100, 1, 0);
    n = drain(&tb, e, 256);
    CHECK(n == 4 && e[0].value == 3000 && e[1].value == 3100 && e[2].code == 0x110, "held: a button goes through, with its place (%d)", n);
    input_tablet_event(4000, 4100, 1, 0);
    CHECK(drain(&tb, e, 256) == 0, "held: dragging is movement");
    input_tablet_event(4000, 4100, 1, 1);
    CHECK(drain(&tb, e, 256) == 4, "held: the wheel goes through");
    input_tablet_event(5000, 5100, 1, 0);
    input_tablet_event(6000, 6100, 1, 0);
    input_pointer_hold(0, 0);
    n = drain(&tb, e, 256);
    CHECK(n == 3 && e[0].value == 6000 && e[1].value == 6100, "released: the last position, once (%d)", n);
    input_tablet_event(7000, 7100, 0, 0);
    CHECK(!input_pointer_held() && drain(&tb, e, 256) == 4, "released: as before");
    input_pointer_hold(1, 0);
    input_tablet_event(8000, 8100, 0, 0);
    uint64_t t0 = host_ns();
    while (host_ns() - t0 < 3000000) { }
    input_pointer_poll();
    (void)drain(&tb, e, 256);
    CHECK(!input_pointer_held() && e[0].value == 8000, "the hold ends by itself, its position sent");
    input_pointer_hold(60000, 1);
    input_tablet_event(9000, 9100, 0, 0);
    CHECK(input_pointer_held() && drain(&tb, e, 256) == 0, "a soft hold: movement held");
    input_tablet_event(9000, 9100, 1, 0);
    input_tablet_event(9500, 9600, 0, 0);
    CHECK(!input_pointer_held() && drain(&tb, e, 256) == 8, "a button ends it");

    /* status queue: an LED event from the driver, taken back unread */
    uint8_t led[8] = { 0x11, 0, 1, 0, 1, 0, 0, 0 };
    g_put(kb.buf + 0x1000, led, 8);
    desc(&kb, 1, 0, kb.buf + 0x1000, 8, 0, 0);
    avail_add(&kb, 1, 0);
    qkick(&kb, 1);
    CHECK(used_idx(&kb, 1) == 1, "status buffer given back");
    CHECK(status(&kb) == 0x0F, "device still fine");
}

static void test_hostile(void)
{
    Ev e[256];
    char st[512];
    /* the driver stops taking events: presses dropped, releases kept */
    int downs = 0;
    for (int k = 0; k < 200; k++) {
        uint8_t sc = (uint8_t)(2 + k % 80);
        input_kbd_scan(sc, 0, 1);
        downs++;
    }
    for (int k = 0; k < 200; k++) input_kbd_scan((uint8_t)(2 + k % 80), 0, 0);
    vin_stat(st, sizeof st);
    CHECK(strstr(st, "dropped") != NULL, "stat: %s", st);
    CHECK(vin_kbd_pending() <= (int)VIN_PENDING, "queue bounded (%d)", vin_kbd_pending());
    int n = drain(&kb, e, 256);
    int held[0x300] = { 0 };
    int ok = 1;
    for (int i = 0; i < n; i++)
        if (e[i].type == 1) {
            if (e[i].value) { if (held[e[i].code]) ok = 0; held[e[i].code] = 1; }
            else { if (!held[e[i].code]) ok = 0; held[e[i].code] = 0; }
        }
    for (int c = 0; c < 0x300; c++) if (held[c]) ok = 0;
    CHECK(ok && n > 0, "every press delivered has its release; none left held (%d events)", n);
    (void)downs;

    /* a buffer too short, a read-only buffer: given back empty, the event stays */
    CHECK(drv_setup(&kb, QN), "set-up again");
    uint16_t i0 = (uint16_t)(kb.aidx[0] % QN);
    desc(&kb, 0, i0, kb.buf, 4, 2, 0);
    avail_add(&kb, 0, i0);
    uint16_t i1 = (uint16_t)(kb.aidx[0] % QN);
    desc(&kb, 0, i1, kb.buf + 16, 8, 0, 0);   /* device-readable only */
    avail_add(&kb, 0, i1);
    qkick(&kb, 0);
    CHECK(input_kbd_active(), "active: buffers posted");
    input_kbd_scan(0x10, 0, 1);
    n = take_events(&kb, e, 256, 0);
    CHECK(n == 0 && used_idx(&kb, 0) == 2 && status(&kb) == 0x0F, "both given back empty, device fine (%d events, used %u)", n, used_idx(&kb, 0));
    CHECK(vin_kbd_pending() == 2, "the event waits (%d)", vin_kbd_pending());
    post_events(&kb, 2, 8, 2);
    n = take_events(&kb, e, 256, 0);
    CHECK(n == 2 && e[0].code == 16 && e[0].value == 1, "the event waited for a proper buffer (got %d)", n);
    input_kbd_scan(0x10, 0, 0);
    post_events(&kb, 2, 8, 2);
    take_events(&kb, e, 256, 0);

    /* a looping chain: the device needs a reset, nothing hangs */
    uint16_t a = (uint16_t)(kb.aidx[0] % QN), b = (uint16_t)((a + 1) % QN);
    desc(&kb, 0, a, kb.buf, 8, 1 | 2, b);
    desc(&kb, 0, b, kb.buf, 8, 1 | 2, a);
    avail_add(&kb, 0, a);
    input_kbd_scan(0x11, 0, 1);
    qkick(&kb, 0);
    vin_poll();
    CHECK(status(&kb) & 0x40, "a looping chain: DEVICE_NEEDS_RESET");
    CHECK(!input_kbd_active(), "a broken device takes no keys");
    input_kbd_release(0x11, 0);

    /* queue sizes the driver may not choose */
    mw(&tb, 0x14, 1, 0);
    mw(&tb, 0x16, 2, 0);
    mw(&tb, 0x14, 1, 1); mw(&tb, 0x14, 1, 3);
    mw(&tb, 0x08, 4, 1); mw(&tb, 0x0C, 4, 1); mw(&tb, 0x14, 1, 0x0B);
    mw(&tb, 0x18, 2, 7);
    mw(&tb, 0x1C, 2, 1);
    CHECK(!(mr(&tb, 0x1C, 2) & 1) || (status(&tb) & 0x40), "queue size 7 refused");
    mw(&tb, 0x14, 1, 0); mw(&tb, 0x14, 1, 1); mw(&tb, 0x14, 1, 3);
    mw(&tb, 0x08, 4, 1); mw(&tb, 0x0C, 4, 1); mw(&tb, 0x14, 1, 0x0B);
    mw(&tb, 0x16, 2, 0);
    mw(&tb, 0x18, 2, 128);
    mw(&tb, 0x1C, 2, 1);
    CHECK(!(mr(&tb, 0x1C, 2) & 1) || (status(&tb) & 0x40), "queue size 128 (over the maximum) refused");
    mw(&tb, 0x14, 1, 0);
    /* reset: everything back */
    CHECK(!input_tablet_active(), "tablet idle after a reset");
    CHECK(drv_setup(&kb, QN) && drv_setup(&tb, QN), "set-up again after reset");
    CHECK(vin_kbd_pending() == 0, "reset empties the queue");
    post_events(&kb, QN, 8, 2);
    post_events(&tb, QN, 8, 2);
    CHECK(input_kbd_active() && input_tablet_active(), "active again");
    /* bus mastering off: no DMA, not active */
    cfg_wr(0x10, 4, 2, 2);
    CHECK(!input_kbd_active(), "bus mastering off: not active");
    cfg_wr(0x10, 4, 2, 6);
}

static void test_snapshot(void)
{
    Ev e[64];
    input_kbd_scan(0x2A, 0, 1);       /* Shift held across the snapshot */
    drain(&kb, e, 64);
    input_tablet_event(100, 200, 0, 0);
    drain(&tb, e, 64);
    input_kbd_scan(0x1F, 0, 1);       /* waits in the queue: CPU 0 has not polled yet */
    SnapBuf b = { 0 };
    snap_save_vin(&b);
    CHECK(b.n > 16, "section written (%zu bytes)", b.n);
    /* the section is TAG + length + body */
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_vin(&r, 0) && !r.bad, "parses");
    /* change everything, then load */
    mw(&kb, 0x14, 1, 0);
    mw(&tb, 0x14, 1, 0);
    CHECK(!input_kbd_active(), "reset before the load");
    SnapRd r2 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_vin(&r2, 1), "loads");
    CHECK(input_kbd_active() && input_tablet_active() && status(&kb) == 0x0F, "the driver's state is back");
    CHECK(vin_kbd_pending() > 0, "the waiting event is back");
    int n = drain(&kb, e, 64);
    CHECK(n >= 2 && e[0].code == 31 && e[0].value == 1, "and is delivered (S down; got %d)", n);
    input_kbd_scan(0x2A, 0, 0);
    input_kbd_scan(0x1F, 0, 0);
    n = drain(&kb, e, 64);
    CHECK(n == 4, "Shift and S come up after the load: their press was remembered (got %d)", n);
    input_tablet_event(100, 200, 0, 0);
    CHECK(drain(&tb, e, 64) == 0, "tablet state kept: no repeat of the same position");
    /* damaged sections: refused, nothing changed */
    for (size_t cut = 0; cut + 12 < b.n; cut += 37) {
        SnapRd t = { b.p + 12, cut, 0, 0 };
        CHECK(!snap_load_vin(&t, 0), "cut at %zu refused", cut);
    }
    g_vinput = 0;
    SnapRd r3 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_vin(&r3, 0), "refused by a machine without -virtio-input");
    g_vinput = 1;
    free(b.p);
}

static int prof_ok(const char *line)
{
    char buf[512], *argv[64], err[300];
    int argc = 0;
    snprintf(buf, sizeof buf, "vslop %s", line);
    for (char *p = strtok(buf, " "); p && argc < 63; p = strtok(NULL, " ")) argv[argc++] = p;
    argv[argc] = NULL;
    int saved = g_profile_secure;
    g_profile_secure = 0;
    for (int i = 1; i < argc; i++) {
        int j = i;
        if (profile_option(argc, argv, &j)) i = j;
    }
    int ok = profile_check(argc, argv, err, sizeof err);
    if (!ok) fprintf(stderr, "  (%s -> %s)\n", line, err);
    g_profile_secure = saved;
    return ok;
}
static void test_profile(void)
{
    CHECK(prof_ok("-bios OVMF.fd -cdrom x.iso"), "plain: no profile, anything goes");
    CHECK(prof_ok("-usb -hda d.img"), "no profile: -usb, -hda fine");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -cdrom x.iso -net user -m 4096 -smp 2"), "secure: OVMF + CD + net");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -kernel k -initrd i -append -usb"), "secure: -append's value is not an option");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -cdrom x.iso -net user,nohost,model=virtio,restrict=internet"), "secure: virtio net spelled out");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -control 5555 -serial tcp:127.0.0.1:5556"), "secure: loopback listeners");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -share a=/tmp,ro -guest-tools -tpm t"), "secure: read-only share, tools, TPM");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -guest-tools t.iso -vga virtio -agent"), "secure: -agent explicit");
    CHECK(!prof_ok("-profile secure -cdrom x.iso"), "secure needs -bios");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -usb"), "secure refuses -usb");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -ide"), "secure refuses -ide");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -hda d.img"), "secure takes -hda (on virtio-blk)");
    CHECK(prof_ok("-profile secure -bios OVMF.fd -hda d.img -hd-bus virtio"), "secure takes -hd-bus virtio");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -hda d.img -hd-bus ahci"), "secure refuses -hd-bus ahci");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -hda d.img -hd-bus ide"), "secure refuses -hd-bus ide");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -fda f.img"), "secure refuses -fda");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -vga std"), "secure refuses -vga std");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -net user,host"), "secure refuses ,host");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -net user,model=e1000e"), "secure refuses the e1000e");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -nested"), "secure refuses -nested");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -noapic"), "secure refuses -noapic");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -control 0.0.0.0:5555"), "secure refuses -control on all addresses");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -serial tcp:10.0.0.1:5"), "secure refuses -serial on a LAN address");
    CHECK(!prof_ok("-profile secure -bios OVMF.fd -share a=/tmp"), "secure refuses a writable share");
    CHECK(!prof_ok("--profile secure --bios OVMF.fd --usb"), "--options too");
}

/* The machine -profile secure builds: only what it should have on the bus. */
static void test_profile_machine(void)
{
    char *argv[] = { "vslop", "-profile", "secure", "-bios", "OVMF.fd", "-cdrom", "x.iso", "-net", "user", NULL };
    int argc = 9;
    g_profile_secure = 1;
    g_usb = 1;                         /* would be refused as an option; the profile turns it off */
    g_net = 1; g_net_virtio = 0; g_net_nohost = 0; g_net_restrict = 0;
    profile_finish(argc, argv);
    CHECK(g_vinput && g_vga_virtio && !g_usb && !g_ide && g_ahci == 1, "devices: virtio-input, virtio-gpu, no USB, no IDE, AHCI for the CD");
    CHECK(g_net_virtio && g_net_nohost && g_net_restrict, "network: virtio-net, no host, internet only");
    char *argv2[] = { "vslop", "-profile", "secure", "-bios", "OVMF.fd", "-kernel", "k", NULL };
    profile_finish(7, argv2);
    CHECK(g_ahci == 0, "no CD: no AHCI");
    pci_reset();
    int ide = 0, xhci = 0, e1k = 0, net = 0, vin = 0, vga = 0, rng = 0;
    for (int s = 0; s < 32; s++)
        for (int f = 0; f < 8; f++) {
            bus_out(0xCF8, 4, 0x80000000u | (uint32_t)s << 11 | (uint32_t)f << 8);
            uint32_t id = bus_in(0xCFC, 4);
            if (id == 0xFFFFFFFFu) continue;
            if (id == 0x70108086u) ide++;
            if (id == 0x000D1B36u) xhci++;
            if (id == 0x10D38086u) e1k++;
            if (id == 0x10411AF4u) net++;
            if (id == 0x10521AF4u) vin++;
            if (id == 0x10501AF4u) vga++;
            if (id == 0x10441AF4u) rng++;
        }
    CHECK(!ide && !xhci && !e1k, "no IDE, xHCI or e1000e function on the bus");
    CHECK(vin == 2, "two virtio-input functions (%d)", vin);
    CHECK(rng == 1, "virtio-rng kept under the profile (%d)", rng);
    (void)net; (void)vga;
    g_profile_secure = 0;
}

int main(void)
{
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_vinput = 1;
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- pci\n");      test_pci();
    fprintf(stderr, "-- config\n");   test_config();
    fprintf(stderr, "-- events\n");   test_events();
    fprintf(stderr, "-- hostile\n");  test_hostile();
    fprintf(stderr, "-- snapshot\n"); test_snapshot();
    fprintf(stderr, "-- profile\n");  test_profile();
    fprintf(stderr, "-- machine\n");  test_profile_machine();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
