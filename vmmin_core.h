/*
 * vmmin_core.h - the portable machine: device bus, legacy device modules,
 * built-in BIOS (INT 10h/13h/15h/16h/1Ah...), boot logic, interrupt queue.
 *
 * Included exactly once by a platform file, which supplies the hypervisor and
 * the host side:
 *   vmmin.c      Windows: WHP + a Win32 window          (the real target)
 *   vmmin_kvm.c  Linux:   KVM + a terminal / batch mode (headless testing)
 * Nothing in here may call a host or hypervisor API directly. Because both
 * platforms compile this same file, anything exercised under KVM on Linux is
 * the code that runs on Windows too - only the thin platform layer differs.
 *
 * The platform must define, BEFORE including this file:
 *   LOCK() / UNLOCK()      guards state shared between host threads
 *   atom_t, ATOM_XCHG(p,v) integer type + atomic exchange for cross-thread flags
 *   SegReg                 segment register type with .Selector and .Base
 *   HostFile               host file handle type
 * and, AFTER it, the functions declared under "platform contract" below.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>

/* ------------------------------------------------------------------ util */
#define L8(x)    ((uint8_t)(x))
#define H8(x)    ((uint8_t)((x) >> 8))
#define W16(x)   ((uint16_t)(x))
#define SETL(x, v) ((x) = ((x) & ~0xFFULL) | (uint8_t)(v))
#define SETH(x, v) ((x) = ((x) & ~0xFF00ULL) | ((uint64_t)(uint8_t)(v) << 8))
#define SETW(x, v) ((x) = ((x) & ~0xFFFFULL) | (uint16_t)(v))
static uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static volatile atom_t g_quit, g_reset;
static uint8_t *ram;
static uint32_t ram_size = 32u << 20;

/* ------------------------------------------------------ platform contract */
typedef struct { int year, month, day, dow, hour, min, sec; } HostTime;  /* dow: 0 = Sunday */
struct Regs;
static void     die(const char *fmt, ...);
static void     kick(void);                      /* wake the vCPU loop from another thread */
static uint64_t host_ns(void);                   /* monotonic nanoseconds */
static void     host_time(HostTime *t);          /* local wall-clock time */
static void     host_sleep_ms(uint32_t ms);
static int      host_open(HostFile *f, const char *path, int rw, int *ro);  /* 1 = ok */
static uint64_t host_size(HostFile f);
static int      host_pread(HostFile f, uint64_t off, void *buf, uint32_t n);        /* 1 = all read */
static int      host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n); /* 1 = all written */
static void     vm_create(void);                 /* fresh VM + vCPU in reset state, `ram` mapped at 0 */
static void     vm_destroy(void);
static void     regs_get(struct Regs *r);
static void     regs_set(const struct Regs *r);
static int      hv_intr_ready(void);             /* IF=1, no interrupt shadow, nothing pending */
static void     hv_intr_inject(uint8_t vec);     /* deliver an external interrupt on next entry */
static void     hv_intr_window(void);            /* ask for an exit once hv_intr_ready() would hold */

/* guest memory */
static uint8_t  rd8(uint32_t a)  { return ram[a]; }
static void     wr8(uint32_t a, uint8_t v) { ram[a] = v; }
static uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, ram + a, 2); return v; }
static void     wr16(uint32_t a, uint16_t v) { memcpy(ram + a, &v, 2); }
static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, ram + a, 4); return v; }
static void     wr32(uint32_t a, uint32_t v) { memcpy(ram + a, &v, 4); }
static int      chk(uint64_t a, uint64_t n) { return a + n <= ram_size; }

/* ------------------------------------------------------- device registry */
/* Optional modules register I/O port ranges here. MMIO needs WinHvEmulation
 * (instruction decoding) and is a later step; unhandled MMIO stops the VM. */
typedef struct {
    uint16_t lo, hi;
    uint32_t (*in)(void *ctx, uint16_t port, int size);
    void (*out)(void *ctx, uint16_t port, int size, uint32_t val);
    void *ctx;
} PortDev;
static PortDev devs[64];
static int ndevs;

static void bus_add_port(uint16_t lo, uint16_t hi,
                         uint32_t (*in)(void *, uint16_t, int),
                         void (*out)(void *, uint16_t, int, uint32_t), void *ctx)
{
    if (ndevs >= 64) die("too many devices");
    devs[ndevs].lo = lo; devs[ndevs].hi = hi;
    devs[ndevs].in = in; devs[ndevs].out = out; devs[ndevs].ctx = ctx;
    ndevs++;
}
static uint32_t bus_in(uint16_t p, int sz)
{
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && devs[i].in)
            return devs[i].in(devs[i].ctx, p, sz);
    return sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
}
static void bus_out(uint16_t p, int sz, uint32_t v)
{
    for (int i = 0; i < ndevs; i++)
        if (p >= devs[i].lo && p <= devs[i].hi && devs[i].out) {
            devs[i].out(devs[i].ctx, p, sz, v);
            return;
        }
}

/* example module: debug console, port 0xE9 (bochs style) */
static void debugcon_out(void *c, uint16_t p, int sz, uint32_t v)
{ (void)c; (void)p; (void)sz; fputc((int)(v & 0xFF), stderr); }
static void debugcon_register(void) { bus_add_port(0xE9, 0xE9, NULL, debugcon_out, NULL); }

/* ---------------------------------------- PIC (8259), ports 20h/21h, A0h/A1h
 * Stage 2 module (ROADMAP.md): register-level emulation only. Deliberately
 * NOT wired into the interrupt-injection path yet - irq_vec()/inject() below
 * are untouched, so the existing BIOS-driven timer/keyboard/mouse delivery
 * (which bootdemo.img and the BIOS's own INT 08h/16h/74h rely on) behaves
 * exactly as before. Guest code can now initialize and query a real 8259
 * instead of talking to an unclaimed port, but the PIC doesn't yet gate or
 * generate any actual interrupt: that wiring is follow-up work for once
 * there's a real guest to validate it against (untestable from a Linux
 * sandbox, and risky to bolt onto the one path that currently has any test
 * coverage without a real machine to check it on). */
typedef struct {
    uint8_t irr, isr, imr;
    int init, icw_idx, icw_n;
    uint8_t vector_base;
    int read_isr;  /* OCW3 read-select: 0 = next command-port read gives IRR, 1 = ISR */
} Pic;
static Pic pic_m, pic_s;  /* master (20h/21h), slave (A0h/A1h) */

static void pic_reset(Pic *p)
{
    memset(p, 0, sizeof *p);
    p->imr = 0xFF;  /* real 8259 powers up with every line masked */
}
static uint32_t pic_in(void *ctx, uint16_t port, int sz)
{
    (void)sz;
    Pic *p = (Pic *)ctx;
    if (port & 1) return p->imr;
    return p->read_isr ? p->isr : p->irr;
}
static void pic_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)sz;
    Pic *p = (Pic *)ctx;
    uint8_t val = (uint8_t)v;
    if (port & 1) {
        if (p->init) {
            if (p->icw_idx == 0) p->vector_base = val & 0xF8;  /* ICW2 */
            p->icw_idx++;
            if (p->icw_idx >= p->icw_n) p->init = 0;
            return;
        }
        p->imr = val;  /* OCW1 */
        return;
    }
    if (val & 0x10) {  /* ICW1: starts the init sequence */
        p->init = 1; p->icw_idx = 0;
        /* ICW2 always follows; ICW3 always follows too (both PC PICs are
         * wired cascaded); ICW4 follows only if IC4 (bit 0) is set. */
        p->icw_n = 1 + 1 + (val & 1);
        p->irr = p->isr = 0;
        return;
    }
    if (val & 0x08) {  /* OCW3 */
        if (val & 2) p->read_isr = val & 1;
        return;
    }
    if ((val & 0xE0) == 0x60) p->isr &= (uint8_t)~(1u << (val & 7));        /* specific EOI */
    else if (val & 0x20) for (int i = 0; i < 8; i++)                        /* non-specific EOI */
        if (p->isr & (1u << i)) { p->isr &= (uint8_t)~(1u << i); break; }
}
static void pic_register(Pic *p, uint16_t base)
{
    pic_reset(p);
    bus_add_port(base, (uint16_t)(base + 1), pic_in, pic_out, p);
}

/* ---------------------------------------------- PIT (8254), ports 40h-43h
 * Stage 2 module. Counts down in real time (host_ns()-based)
 * so "programs that read the timer directly" (polling counter 0/2 instead of
 * waiting for an IRQ0 that nothing generates yet) get a correct answer, with
 * no interrupt wiring needed for that to work. Modeled as a free-running
 * periodic countdown for every mode; exact for modes 2/3 (system tick, PC
 * speaker - overwhelmingly the common case) and an approximation for the
 * one-shot modes (0,1,4,5), which don't auto-restart on real hardware the
 * way this always does. BCD mode (command register bit 0) is accepted but
 * ignored; counting is always binary. */
typedef struct {
    uint16_t reload;      /* 0 means 65536, per real 8254 semantics */
    uint8_t rl;           /* 1 = LSB only, 2 = MSB only, 3 = LSB then MSB */
    uint8_t mode;
    uint8_t write_phase;  /* rl==3 writes: 0 = next byte is LSB, 1 = next is MSB */
    uint8_t write_lo;
    uint8_t read_phase;   /* rl==3 reads: 0 = next byte is LSB, 1 = next is MSB */
    int latched;
    uint16_t latch_val;
    uint64_t t0;          /* host_ns() when the count was last (re)loaded */
} Counter;
static Counter pit_ctr[3];

static uint16_t pit_count(const Counter *c)
{
    uint32_t reload = c->reload ? c->reload : 65536u;
    double secs = (double)(host_ns() - c->t0) / 1e9;
    uint64_t ticks = (uint64_t)(secs * 1193182.0);
    return (uint16_t)(reload - (ticks % reload));
}
static uint32_t pit_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x43) return 0xFF;  /* command register is write-only */
    Counter *c = &pit_ctr[port - 0x40];
    uint16_t v = c->latched ? c->latch_val : pit_count(c);
    uint8_t byte;
    if (c->rl == 2) byte = H8(v);
    else if (c->rl == 1) byte = L8(v);
    else { byte = c->read_phase ? H8(v) : L8(v); c->read_phase ^= 1; }
    if (c->rl != 3 || c->read_phase == 0) c->latched = 0;  /* fully consumed */
    return byte;
}
static void pit_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    if (port == 0x43) {
        int sel = val >> 6;
        if (sel == 3) return;  /* 8254-only read-back command: not implemented */
        Counter *c = &pit_ctr[sel];
        int rl = (val >> 4) & 3;
        if (rl == 0) {  /* latch current count; does not touch rl/mode */
            if (!c->latched) { c->latch_val = pit_count(c); c->latched = 1; c->read_phase = 0; }
            return;
        }
        c->rl = (uint8_t)rl;
        c->mode = (val >> 1) & 7;
        c->write_phase = c->read_phase = 0;
        c->latched = 0;
        return;
    }
    Counter *c = &pit_ctr[port - 0x40];
    if (c->rl == 2) c->reload = (uint16_t)(val << 8);
    else if (c->rl == 1) c->reload = val;
    else if (!c->write_phase) { c->write_lo = val; c->write_phase = 1; return; }
    else { c->reload = (uint16_t)((val << 8) | c->write_lo); c->write_phase = 0; }
    c->t0 = host_ns();
}
static void pit_init(void)
{
    uint64_t now = host_ns();
    for (int i = 0; i < 3; i++) {
        memset(&pit_ctr[i], 0, sizeof pit_ctr[i]);
        pit_ctr[i].rl = 3;
        pit_ctr[i].t0 = now;
    }
    bus_add_port(0x40, 0x43, pit_in, pit_out, NULL);
}

/* ------------------------------------------------------- port 61h (PC/XT)
 * Stage 2 module. Bit 0 = PIT channel 2 gate, bit 1 = speaker data enable
 * (both just stored, no audio output exists to drive). Bit 4 = DRAM refresh
 * toggle, which flips roughly every 15us on real hardware; some old DOS
 * programs busy-loop on it as a crude timing source instead of the PIT.
 * Speaker-output-state readback bits vary across chipset generations and
 * aren't confidently implemented here - unwritten bits just echo back
 * whatever was last written. */
static uint8_t port61;
static uint64_t port61_t0;

static uint32_t port61_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)port; (void)sz;
    double secs = (double)(host_ns() - port61_t0) / 1e9;
    uint64_t toggles = (uint64_t)(secs / 15e-6);
    uint8_t refresh = (toggles & 1) ? 0x10 : 0;
    return (uint8_t)((port61 & ~0x10u) | refresh);
}
static void port61_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)port; (void)sz;
    port61 = (uint8_t)v;
}
static void port61_init(void)
{
    port61_t0 = host_ns();
    bus_add_port(0x61, 0x61, port61_in, port61_out, NULL);
}

/* ------------------------------------------------------- CMOS/RTC, ports 70h/71h
 * Stage 2 module. 128-byte NVRAM (MC146818-compatible baseline), index/data
 * port pair. The RTC date/time fields (00h,02h,04h,06h-09h) are computed
 * fresh from the host clock on every read rather than stored - same policy
 * as int1a()'s existing time handling elsewhere in this file: the host
 * clock is authoritative and not actually settable from the guest, so
 * writes to those offsets are accepted (so guest code doesn't choke on a
 * failing I/O write) but silently don't stick. Status B's BCD/binary (bit
 * 2) and 24h/12h (bit 1) mode bits are honored since guest RTC drivers
 * commonly check them. Update-in-progress (status A bit 7) always reads
 * as clear: every read is computed atomically from host_time(), so
 * there's no tearing for a guest to need to avoid. The 0x2E/0x2F checksum
 * is computed correctly over 0x10-0x2D but nothing on the host side
 * validates it; it exists so guest code that *does* check it sees something
 * consistent rather than garbage. */
static uint8_t cmos[128];
static uint8_t cmos_idx;

static uint32_t cmos_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x70) return 0xFF;  /* index register is conventionally write-only */
    uint8_t idx = cmos_idx & 0x7F;
    switch (idx) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x07: case 0x08: case 0x09: {
        HostTime t;
        host_time(&t);
        int bcd_mode = !(cmos[0x0B] & 4);  /* status B bit 2: 0 = BCD, 1 = binary */
        int h24 = cmos[0x0B] & 2;          /* status B bit 1: 24-hour mode */
        int val;
        switch (idx) {
        case 0x00: val = t.sec; break;
        case 0x02: val = t.min; break;
        case 0x04: val = h24 ? t.hour : (t.hour % 12 ? t.hour % 12 : 12); break;
        case 0x06: val = t.dow + 1; break;
        case 0x07: val = t.day; break;
        case 0x08: val = t.month; break;
        default:   val = t.year % 100; break;  /* 0x09 */
        }
        return bcd_mode ? bcd(val) : (uint8_t)val;
    }
    case 0x0A: return (uint8_t)(cmos[idx] & 0x7F);  /* UIP (bit 7) always reports clear */
    default: return cmos[idx];
    }
}
static void cmos_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    if (port == 0x70) { cmos_idx = (uint8_t)v; return; }
    cmos[cmos_idx & 0x7F] = (uint8_t)v;  /* writes to the RTC fields don't stick, see above */
}
static void cmos_register(void)
{
    memset(cmos, 0, sizeof cmos);
    cmos[0x0A] = 0x26;  /* status A: conventional default divider/rate */
    cmos[0x0B] = 0x02;  /* status B: 24-hour mode, BCD data mode */
    cmos[0x0D] = 0x80;  /* status D: battery/CMOS data valid */
    cmos_idx = 0;
    bus_add_port(0x70, 0x71, cmos_in, cmos_out, NULL);
}

/* ------------------------------------------------------- i8042, ports 60h/64h
 * Stage 2 module. Implements the *controller* protocol (self-test, command
 * byte read/write, output port read/write, keyboard/mouse port enable
 * disable via the command byte) faithfully enough that guest init code
 * probing/configuring the controller gets sane, standards-correct answers
 * instead of talking to an unclaimed port.
 *
 * Does NOT implement the simulated keyboard/mouse *devices'* real command
 * sets (0xFF reset, 0xF2 identify, 0xED set LEDs, etc.) - every plain data
 * write to 0x60 (not a pending command-byte/output-port write) just gets a
 * generic 0xFA ACK, tagged as keyboard or mouse depending on whether 0xD4
 * primed it. That satisfies most init-sequence probing without modeling the
 * full PS/2 protocol.
 *
 * Also does NOT deliver real keystrokes through this path: the existing
 * host-to-BDA keyboard pipeline (kbd_push/kbd_get, driven directly from
 * Win32 key messages) is untouched and remains the only way keys actually
 * reach the guest. A protected-mode guest that reads raw scan codes from
 * port 0x60 instead of calling the BIOS would get ACKs and self-test
 * results, never real key data - this is the single biggest gap in this
 * module, parallel to the PIC's "not wired into real interrupt delivery"
 * caveat. Closing it would mean teaching the window's keyboard handler to
 * also feed a separate raw-scan-code queue, which hasn't been done.
 *
 * One exception where this module does something real rather than inert:
 * the output port's reset bit (0xD1 then a data write with bit 0 clear) is
 * wired to the same g_reset flag F11 already uses, since that's a genuine,
 * zero-risk reuse of plumbing that already exists - a cheap, real win
 * instead of another stub, for the classic "pulse the keyboard controller's
 * reset line" trick some real-mode/protected-mode switch code uses. */
static uint8_t i8042_outbuf;
static int i8042_obf, i8042_obf_is_aux, i8042_last_cmd, i8042_pending, i8042_next_is_aux;
static uint8_t i8042_cmdbyte, i8042_outport;

static void i8042_queue(uint8_t v, int aux)
{
    i8042_outbuf = v; i8042_obf = 1; i8042_obf_is_aux = aux;
}
static uint32_t i8042_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x60) { i8042_obf = 0; return i8042_outbuf; }
    /* status register: bit4 is a fixed conventional default (its exact
     * meaning varies across chipset generations and isn't confidently
     * modeled here); bit2 = system flag (POST passed, always true for us). */
    uint8_t s = 0x14;
    if (i8042_obf) s |= 0x01;
    if (i8042_obf && i8042_obf_is_aux) s |= 0x20;
    if (i8042_last_cmd) s |= 0x08;
    return s;
}
static void i8042_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    if (port == 0x60) {
        i8042_last_cmd = 0;
        if (i8042_pending == 1) { i8042_cmdbyte = val; i8042_pending = 0; return; }
        if (i8042_pending == 2) {
            i8042_outport = val;
            if (!(val & 1)) ATOM_XCHG(&g_reset, 1);  /* reset line asserted (active low) */
            i8042_pending = 0;
            return;
        }
        { int aux = i8042_next_is_aux; i8042_next_is_aux = 0; i8042_queue(0xFA, aux); }
        return;
    }
    i8042_last_cmd = 1;
    i8042_next_is_aux = 0;
    switch (val) {
    case 0x20: i8042_queue(i8042_cmdbyte, 0); break;               /* read command byte */
    case 0x60: i8042_pending = 1; break;                            /* write command byte next */
    case 0xA7: i8042_cmdbyte |= 0x20; break;                        /* disable mouse port */
    case 0xA8: i8042_cmdbyte &= (uint8_t)~0x20; break;              /* enable mouse port */
    case 0xA9: i8042_queue(0x00, 0); break;                         /* test mouse port: no error */
    case 0xAA: i8042_queue(0x55, 0); break;                         /* controller self-test: passed */
    case 0xAB: i8042_queue(0x00, 0); break;                         /* test keyboard interface: no error */
    case 0xAD: i8042_cmdbyte |= 0x10; break;                        /* disable keyboard */
    case 0xAE: i8042_cmdbyte &= (uint8_t)~0x10; break;              /* enable keyboard */
    case 0xD0: i8042_queue(i8042_outport, 0); break;                /* read output port */
    case 0xD1: i8042_pending = 2; break;                            /* write output port next */
    case 0xD4: i8042_next_is_aux = 1; break;                        /* next plain data write targets the mouse */
    default: break;  /* unrecognized command: no response queued, harmless */
    }
}
static void i8042_register(void)
{
    i8042_outbuf = 0; i8042_obf = i8042_obf_is_aux = i8042_last_cmd = 0;
    i8042_pending = 0; i8042_next_is_aux = 0;
    i8042_cmdbyte = 0x45;
    i8042_outport = 0x03;  /* bit0 = 1 (reset line not asserted), bit1 = 1 (A20 reported enabled) */
    bus_add_port(0x60, 0x60, i8042_in, i8042_out, NULL);
    bus_add_port(0x64, 0x64, i8042_in, i8042_out, NULL);
}

/* ---------------------------------------------- 16550 UART, COM1 (3F8h-3FFh)
 * Stage 2 module. Transmit "just works": a byte written to THR is written
 * straight to stderr, same idea as the debugcon example at 0xE9, so
 * anything that logs to a serial console (Linux's console=ttyS0 being the
 * obvious future case) is visible immediately. Line Status Register always
 * reports the transmitter ready and empty (THRE/TEMT set) and never reports
 * received data (DR clear) - there is no real serial cable behind this, so
 * receive is a permanent no-op rather than a believable fake. No interrupt
 * is ever raised (IIR always reads "no interrupt pending"), consistent with
 * every other Stage 2 module so far not touching real interrupt delivery;
 * IER is stored and readable but nothing acts on it. Baud rate divisor
 * (DLL/DLM, selected via LCR's DLAB bit) is stored and readable but not
 * applied to anything - there's no timing to throttle. */
typedef struct { uint8_t ier, lcr, mcr, scr, dll, dlm; } Uart;
static Uart com1;

static uint32_t com_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    switch (port - 0x3F8) {
    case 0: return (com1.lcr & 0x80) ? com1.dll : 0;   /* RBR (DLAB=0): never has data */
    case 1: return (com1.lcr & 0x80) ? com1.dlm : com1.ier;
    case 2: return 0x01;       /* IIR: no interrupt pending, ever */
    case 3: return com1.lcr;
    case 4: return com1.mcr;
    case 5: return 0x60;       /* LSR: THRE+TEMT always set, DR always clear */
    case 6: return 0x00;       /* MSR: no real modem lines */
    case 7: return com1.scr;
    default: return 0xFF;
    }
}
static void com_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    switch (port - 0x3F8) {
    case 0:
        if (com1.lcr & 0x80) { com1.dll = val; return; }
        fputc((int)val, stderr);   /* THR: "transmit" by echoing to stderr */
        return;
    case 1: if (com1.lcr & 0x80) com1.dlm = val; else com1.ier = val; return;
    case 2: return;   /* FCR: FIFO control, accepted and ignored */
    case 3: com1.lcr = val; return;
    case 4: com1.mcr = val; return;
    case 5: case 6: return;   /* LSR/MSR are read-only on real hardware */
    case 7: com1.scr = val; return;
    default: return;
    }
}
static void com1_register(void)
{
    memset(&com1, 0, sizeof com1);
    bus_add_port(0x3F8, 0x3FF, com_in, com_out, NULL);
}

static void legacy_devices_register(void)
{
    pic_register(&pic_m, 0x20);
    pic_register(&pic_s, 0xA0);
    pit_init();
    port61_init();
    cmos_register();
    i8042_register();
    com1_register();
}

/* ------------------------------------------------------------- registers */
typedef struct Regs {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, rip, rfl;
    SegReg es, cs, ss, ds;
} Regs;

static void set_seg(SegReg *s, uint16_t sel)
{ s->Selector = sel; s->Base = (uint64_t)sel << 4; }

static void push16(Regs *r, uint16_t v)
{
    uint16_t sp = (uint16_t)r->rsp - 2;
    SETW(r->rsp, sp);
    wr16(((uint32_t)r->ss.Selector << 4) + sp, v);
}
/* edit the FLAGS image that IRET will restore */
static void stk_flags(Regs *r, uint16_t set, uint16_t clr)
{
    uint32_t a = ((uint32_t)r->ss.Selector << 4) + (uint16_t)(r->rsp + 4);
    wr16(a, (uint16_t)((rd16(a) & ~clr) | set));
}
#define CF_SET(r) stk_flags(r, 1, 0)
#define CF_CLR(r) stk_flags(r, 0, 1)
#define ZF(r, on) do { if (on) stk_flags(r, 0x40, 0); else stk_flags(r, 0, 0x40); } while (0)

/* ------------------------------------------------ interrupt injection */
#define VEC_TIMER 0x08
#define VEC_WAKE  0x7F  /* harmless vector used to wake the guest from HLT */
#define VEC_MOUSE 0x74
static uint8_t pv[16];
static int pv_n;

static void irq_vec(uint8_t v, int once)
{
    LOCK();
    int dup = 0;
    if (once) for (int i = 0; i < pv_n; i++) if (pv[i] == v) dup = 1;
    if (!dup && pv_n < 16) pv[pv_n++] = v;
    UNLOCK();
    kick();
}

static void inject(void)
{
    LOCK(); int n = pv_n; UNLOCK();
    if (!n) return;
    if (hv_intr_ready()) {
        LOCK();
        uint8_t vec = pv[0];
        memmove(pv, pv + 1, (size_t)(pv_n - 1));
        pv_n--;
        UNLOCK();
        hv_intr_inject(vec);
    } else {
        hv_intr_window();
    }
}

/* push an INT frame and enter guest vector `vec`, returning to F000:retoff */
static void guest_int(Regs *r, int vec, uint16_t retoff)
{
    push16(r, (uint16_t)r->rfl);
    push16(r, 0xF000);
    push16(r, retoff);
    uint32_t t = rd32((uint32_t)vec * 4);
    r->rip = t & 0xFFFF;
    set_seg(&r->cs, (uint16_t)(t >> 16));
    r->rfl &= ~0x300ULL;
}

/* ------------------------------------------------------------------ video */
static int vga_mode = 3;
static uint8_t dac[256][3];  /* 6-bit */
static uint8_t blink_on = 1;
static const uint8_t EGA[16][3] = {
    {0,0,0},{0,0,170},{0,170,0},{0,170,170},{170,0,0},{170,0,170},{170,85,0},{170,170,170},
    {85,85,85},{85,85,255},{85,255,85},{85,255,255},{255,85,85},{255,85,255},{255,255,85},{255,255,255} };

static uint16_t *vram(void) { return (uint16_t *)(ram + 0xB8000); }
static void get_cur(int *row, int *col) { *col = rd8(0x450); *row = rd8(0x451); }
static void set_cur(int row, int col) { wr8(0x450, (uint8_t)col); wr8(0x451, (uint8_t)row); }

static void dac_init(void)
{
    for (int i = 0; i < 256; i++)
        for (int c = 0; c < 3; c++)
            dac[i][c] = (uint8_t)(i < 16 ? EGA[i][c] >> 2 : (i * 63 / 255));
}

static void scroll(int up, int n, uint8_t attr, int t, int l, int b, int rt)
{
    uint16_t *v = vram(), blank = (uint16_t)(0x20 | (attr << 8));
    if (b > 24) b = 24;
    if (rt > 79) rt = 79;
    if (t > b || l > rt) return;
    int h = b - t + 1;
    if (n == 0 || n >= h) {
        for (int r = t; r <= b; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
        return;
    }
    if (up) {
        for (int r = t; r <= b - n; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = v[(r + n) * 80 + c];
        for (int r = b - n + 1; r <= b; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
    } else {
        for (int r = b; r >= t + n; r--) for (int c = l; c <= rt; c++) v[r * 80 + c] = v[(r - n) * 80 + c];
        for (int r = t; r < t + n; r++) for (int c = l; c <= rt; c++) v[r * 80 + c] = blank;
    }
}

static void tty_at(uint8_t ch, uint8_t attr)
{
    int row, col;
    get_cur(&row, &col);
    uint16_t *v = vram();
    switch (ch) {
    case 7: break;
    case 8: if (col) col--; break;
    case 10: row++; break;
    case 13: col = 0; break;
    default: {
        uint8_t at = attr ? attr : (uint8_t)(v[row * 80 + col] >> 8);
        if (!at) at = 7;
        v[row * 80 + col] = (uint16_t)(ch | (at << 8));
        if (++col >= 80) { col = 0; row++; }
    }
    }
    if (row >= 25) { scroll(1, 1, 7, 0, 0, 24, 79); row = 24; }
    set_cur(row, col);
}
static void tty(uint8_t ch) { tty_at(ch, 0); }
static void tty_str(const char *s) { while (*s) tty((uint8_t)*s++); }

static void set_mode(int m)
{
    if (m == 0x13) {
        vga_mode = 0x13;
        memset(ram + 0xA0000, 0, 64000);
        dac_init();
    } else if (m <= 3 || m == 7) {
        vga_mode = 3;
        uint16_t *v = vram();
        for (int i = 0; i < 2000; i++) v[i] = 0x0720;
        set_cur(0, 0);
        wr16(0x460, 0x0E0F);
    } else return;  /* other graphics modes unsupported */
    wr8(0x449, (uint8_t)m);
}

static void int10(Regs *r)
{
    uint8_t ah = H8(r->rax), al = L8(r->rax);
    int row, col;
    uint16_t *v = vram();
    switch (ah) {
    case 0x00: set_mode(al & 0x7F); break;
    case 0x01: wr16(0x460, W16(r->rcx)); break;
    case 0x02: set_cur(H8(r->rdx) < 25 ? H8(r->rdx) : 24, L8(r->rdx) < 80 ? L8(r->rdx) : 79); break;
    case 0x03: get_cur(&row, &col);
        SETW(r->rax, 0); SETW(r->rcx, rd16(0x460)); SETW(r->rdx, (row << 8) | col); break;
    case 0x05: break;
    case 0x06: scroll(1, al, H8(r->rbx), H8(r->rcx), L8(r->rcx), H8(r->rdx), L8(r->rdx)); break;
    case 0x07: scroll(0, al, H8(r->rbx), H8(r->rcx), L8(r->rcx), H8(r->rdx), L8(r->rdx)); break;
    case 0x08: get_cur(&row, &col); SETW(r->rax, v[row * 80 + col]); break;
    case 0x09: case 0x0A: {
        get_cur(&row, &col);
        int pos = row * 80 + col;
        for (int i = 0; i < W16(r->rcx) && pos + i < 2000; i++) {
            uint8_t at = (ah == 0x09) ? L8(r->rbx) : (uint8_t)(v[pos + i] >> 8);
            v[pos + i] = (uint16_t)(al | (at << 8));
        }
        break; }
    case 0x0C: if (vga_mode == 0x13 && W16(r->rcx) < 320 && W16(r->rdx) < 200)
                   ram[0xA0000 + W16(r->rdx) * 320 + W16(r->rcx)] = al;
        break;
    case 0x0D: if (vga_mode == 0x13 && W16(r->rcx) < 320 && W16(r->rdx) < 200)
                   SETL(r->rax, ram[0xA0000 + W16(r->rdx) * 320 + W16(r->rcx)]);
        break;
    case 0x0E: tty(al); break;
    case 0x0F: SETL(r->rax, rd8(0x449)); SETH(r->rax, 80); SETH(r->rbx, 0); break;
    case 0x10:
        switch (al) {
        case 0x03: blink_on = (L8(r->rbx) & 1) ? 1 : 0; break;
        case 0x10: { int i = W16(r->rbx) & 255;
            dac[i][0] = H8(r->rdx) & 63; dac[i][1] = H8(r->rcx) & 63; dac[i][2] = L8(r->rcx) & 63; break; }
        case 0x12: { uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdx);
            int s = W16(r->rbx) & 255, n = W16(r->rcx);
            for (int i = 0; i < n && s + i < 256 && chk(a + i * 3, 3); i++)
                for (int c = 0; c < 3; c++) dac[s + i][c] = rd8(a + i * 3 + c) & 63;
            break; }
        case 0x15: { int i = W16(r->rbx) & 255;
            SETH(r->rdx, dac[i][0]); SETH(r->rcx, dac[i][1]); SETL(r->rcx, dac[i][2]); break; }
        case 0x17: { uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdx);
            int s = W16(r->rbx) & 255, n = W16(r->rcx);
            for (int i = 0; i < n && s + i < 256 && chk(a + i * 3, 3); i++)
                for (int c = 0; c < 3; c++) wr8(a + i * 3 + c, dac[s + i][c]);
            break; }
        }
        break;
    case 0x11: if (al == 0x30) { SETW(r->rcx, 16); SETL(r->rdx, 24); } break;
    case 0x12: if (L8(r->rbx) == 0x10) { SETH(r->rbx, 0); SETL(r->rbx, 3); SETW(r->rcx, 0); } break;
    case 0x13: {
        uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rbp);
        int n = W16(r->rcx), r0, c0;
        get_cur(&r0, &c0);
        set_cur(H8(r->rdx) < 25 ? H8(r->rdx) : 24, L8(r->rdx) < 80 ? L8(r->rdx) : 79);
        for (int i = 0; i < n && chk(a, 2); i++) {
            uint8_t ch = rd8(a++), at = L8(r->rbx);
            if (al & 2) at = rd8(a++);
            tty_at(ch, at ? at : 7);
        }
        if (!(al & 1)) set_cur(r0, c0);
        break; }
    case 0x1A: if (al == 0) { SETL(r->rax, 0x1A); SETL(r->rbx, 8); SETH(r->rbx, 0); } break;
    default: break;
    }
}

/* --------------------------------------------------------------- keyboard */
static void kbd_push(uint16_t key)
{
    LOCK();
    uint16_t head = rd16(0x41A), tail = rd16(0x41C), next = (uint16_t)(tail + 2);
    if (next >= 0x3E) next = 0x1E;
    if (next != head) { wr16(0x400 + tail, key); wr16(0x41C, next); }
    UNLOCK();
    irq_vec(VEC_WAKE, 1);
}
/* returns 1 and the key if available; pops if `pop` */
static int kbd_get(uint16_t *key, int pop)
{
    LOCK();
    uint16_t head = rd16(0x41A), tail = rd16(0x41C);
    int have = head != tail;
    if (have) {
        *key = rd16(0x400 + head);
        if (pop) { head += 2; if (head >= 0x3E) head = 0x1E; wr16(0x41A, head); }
    }
    UNLOCK();
    return have;
}

static int int16(Regs *r)
{
    uint8_t ah = H8(r->rax);
    uint16_t key;
    switch (ah) {
    case 0x00: case 0x10:
        if (kbd_get(&key, 1)) { SETW(r->rax, key); return 0; }
        return 1;  /* block: wait in guest with sti;hlt */
    case 0x01: case 0x11:
        if (kbd_get(&key, 0)) { SETW(r->rax, key); ZF(r, 0); } else ZF(r, 1);
        return 0;
    case 0x02: SETL(r->rax, rd8(0x417)); return 0;
    case 0x12: SETL(r->rax, rd8(0x417)); SETH(r->rax, rd8(0x418)); return 0;
    case 0x05: kbd_push(W16(r->rcx)); SETL(r->rax, 0); return 0;
    default: return 0;
    }
}

/* ------------------------------------------------------------------ mouse */
typedef struct { uint8_t st; int16_t x, y; } MPkt;
static MPkt mq[16];
static int mq_n;
static uint16_t mh_seg, mh_off;
static volatile atom_t m_en;
static volatile atom_t acc_dx, acc_dy, m_btn;
static atom_t m_last_btn;

static void mouse_flush(void)
{
    atom_t dx = ATOM_XCHG(&acc_dx, 0), dy = ATOM_XCHG(&acc_dy, 0);
    atom_t b = m_btn;
    if (!m_en || (!dx && !dy && b == m_last_btn)) { if (!m_en) m_last_btn = b; return; }
    m_last_btn = b;
    int first = 1;
    while (first || dx || dy) {
        first = 0;
        int sx = (int)(dx > 255 ? 255 : dx < -255 ? -255 : dx);
        int sy = (int)(dy > 255 ? 255 : dy < -255 ? -255 : dy);
        dx -= sx; dy -= sy;
        MPkt p;
        p.st = (uint8_t)(8 | (b & 7) | (sx < 0 ? 0x10 : 0) | (-sy < 0 ? 0x20 : 0));
        p.x = (int16_t)sx;
        p.y = (int16_t)(-sy);  /* PS/2: Y up is positive */
        LOCK();
        if (mq_n < 16) mq[mq_n++] = p;
        UNLOCK();
        irq_vec(VEC_MOUSE, 0);
    }
}

static void int74(Regs *r)
{
    MPkt p;
    int have = 0;
    LOCK();
    if (mq_n) { p = mq[0]; memmove(mq, mq + 1, (size_t)(mq_n - 1) * sizeof(MPkt)); mq_n--; have = 1; }
    UNLOCK();
    if (!have || !m_en || (!mh_seg && !mh_off)) return;
    push16(r, p.st);
    push16(r, (uint16_t)p.x);
    push16(r, (uint16_t)p.y);
    push16(r, 0);
    push16(r, 0xF000);
    push16(r, 0x0A00);  /* stub: add sp,8 ; iret */
    r->rip = mh_off;
    set_seg(&r->cs, mh_seg);
}

/* ------------------------------------------------------------------ disks */
typedef struct {
    HostFile h; uint64_t off, nsec; uint32_t ssz, cyl, heads, spt; int present, ro, type;
} Disk;
static Disk hd, fd_user, fd, cd;
static const char *boot_order = "cda";
static int et_valid, et_media, et_seg, et_cnt;
static uint32_t et_rba;

static int disk_open(Disk *d, const char *path, int rw, uint32_t ssz)
{
    memset(d, 0, sizeof *d);
    if (!host_open(&d->h, path, rw, &d->ro)) return 0;
    d->ssz = ssz;
    d->nsec = host_size(d->h) / ssz;
    d->present = 1;
    return 1;
}
static void hd_geom(Disk *d)
{
    d->heads = 16; d->spt = 63;
    uint64_t c = d->nsec / (16 * 63);
    d->cyl = (uint32_t)(c < 1 ? 1 : c > 1024 ? 1024 : c);
}
static void fd_geom(Disk *d)
{
    static const struct { uint64_t sz; int c, h, s, t; } t[] = {
        {163840,40,1,8,1},{184320,40,1,9,1},{327680,40,2,8,1},{368640,40,2,9,1},
        {737280,80,2,9,3},{1228800,80,2,15,2},{1474560,80,2,18,4},{2949120,80,2,36,5} };
    uint64_t bytes = d->nsec * 512;
    int k = 6;
    for (int i = 0; i < 8; i++) if (t[i].sz == bytes) k = i;
    d->cyl = t[k].c; d->heads = t[k].h; d->spt = t[k].s; d->type = t[k].t;
}
static int disk_rw(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr)
{
    if (!d->present || lba + cnt > d->nsec || (wr && d->ro)) return 0;
    uint64_t off = d->off + lba * d->ssz;
    uint32_t n = cnt * d->ssz;
    return wr ? host_pwrite(d->h, off, buf, n) : host_pread(d->h, off, buf, n);
}

static int last13;
static void fail(Regs *r, int code) { SETH(r->rax, code); last13 = code; CF_SET(r); }
static void okr(Regs *r) { SETH(r->rax, 0); last13 = 0; CF_CLR(r); }

static void int13(Regs *r)
{
    uint8_t ah = H8(r->rax), dl = L8(r->rdx);
    Disk *d = NULL;
    if (dl == 0x80 && hd.present) d = &hd;
    else if (dl == 0x00 && fd.present) d = &fd;
    else if (dl == 0xE0 && cd.present) d = &cd;
    switch (ah) {
    case 0x00: if (!d) fail(r, 1); else okr(r); break;
    case 0x01: SETH(r->rax, last13); CF_CLR(r); break;
    case 0x02: case 0x03: case 0x04: {
        if (!d || d == &cd) { fail(r, 1); break; }
        uint32_t cnt = L8(r->rax), cyl = H8(r->rcx) | ((L8(r->rcx) & 0xC0u) << 2);
        uint32_t sec = L8(r->rcx) & 0x3F, head = H8(r->rdx);
        if (!cnt || !sec || sec > d->spt || head >= d->heads || cyl >= d->cyl) { fail(r, 4); break; }
        uint64_t lba = ((uint64_t)cyl * d->heads + head) * d->spt + sec - 1;
        if (ah == 4) { if (lba + cnt <= d->nsec) okr(r); else fail(r, 4); break; }
        uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rbx);
        if (!chk(a, (uint64_t)cnt * 512)) { fail(r, 9); break; }
        if (disk_rw(d, lba, cnt, ram + a, ah == 3)) { okr(r); SETL(r->rax, cnt); }
        else fail(r, ah == 3 && d->ro ? 3 : 4);
        break; }
    case 0x08:
        if (!d || d == &cd) { fail(r, 1); break; }
        SETW(r->rax, 0);
        SETH(r->rcx, (d->cyl - 1) & 0xFF);
        SETL(r->rcx, d->spt | (((d->cyl - 1) >> 2) & 0xC0));
        SETH(r->rdx, d->heads - 1);
        SETL(r->rdx, 1);
        if (d == &fd) { SETL(r->rbx, fd.type); set_seg(&r->es, 0xF000); SETW(r->rdi, 0x0B00); }
        else { SETL(r->rbx, 0); set_seg(&r->es, 0); SETW(r->rdi, 0); }
        CF_CLR(r);
        break;
    case 0x15:
        if (!d || d == &cd) { fail(r, 1); break; }
        if (d == &hd) { SETH(r->rax, 3); SETW(r->rcx, (uint32_t)d->nsec >> 16); SETW(r->rdx, (uint32_t)d->nsec); }
        else SETH(r->rax, 1);
        CF_CLR(r);
        break;
    case 0x16: SETH(r->rax, 0); CF_CLR(r); break;
    case 0x41:
        if (!d || dl < 0x80) { fail(r, 1); break; }
        SETW(r->rbx, 0xAA55); SETH(r->rax, 0x30); SETW(r->rcx, 5); CF_CLR(r);
        break;
    case 0x42: case 0x43: case 0x44: case 0x47: {
        if (!d || dl < 0x80) { fail(r, 1); break; }
        if (ah >= 0x44) { okr(r); break; }
        uint32_t pk = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
        if (!chk(pk, 16)) { fail(r, 1); break; }
        uint32_t cnt = rd16(pk + 2);
        uint64_t lba = rd32(pk + 8) | ((uint64_t)rd32(pk + 12) << 32);
        uint64_t a = (rd16(pk + 4) == 0xFFFF && rd16(pk + 6) == 0xFFFF && rd8(pk) >= 0x18)
                     ? (rd32(pk + 0x10) | ((uint64_t)rd32(pk + 0x14) << 32))
                     : (((uint32_t)rd16(pk + 6) << 4) + rd16(pk + 4));
        if (!chk(a, (uint64_t)cnt * d->ssz)) { fail(r, 9); break; }
        if (!cnt || disk_rw(d, lba, cnt, ram + a, ah == 0x43)) okr(r); else fail(r, 4);
        break; }
    case 0x48: {
        if (!d || dl < 0x80) { fail(r, 1); break; }
        uint32_t b = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
        if (!chk(b, 0x1A) || rd16(b) < 0x1A) { fail(r, 1); break; }
        wr16(b, 0x1A);
        wr16(b + 2, d == &hd ? 2 : 0);
        wr32(b + 4, d == &hd ? d->cyl : 0xFFFFFFFFu);
        wr32(b + 8, d == &hd ? d->heads : 0xFFFFFFFFu);
        wr32(b + 12, d == &hd ? d->spt : 0xFFFFFFFFu);
        wr32(b + 16, (uint32_t)d->nsec); wr32(b + 20, (uint32_t)(d->nsec >> 32));
        wr16(b + 24, (uint16_t)d->ssz);
        okr(r);
        break; }
    case 0x4B:
        if (!et_valid || dl < 0x80) { fail(r, 1); break; }
        if (L8(r->rax) == 1) {
            uint32_t b = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
            if (chk(b, 0x13)) {
                memset(ram + b, 0, 0x13);
                wr8(b, 0x13); wr8(b + 1, (uint8_t)et_media); wr8(b + 2, 0xE0);
                wr32(b + 4, et_rba); wr16(b + 0xC, (uint16_t)et_seg); wr16(b + 0xE, (uint16_t)et_cnt);
            }
        }
        okr(r);
        break;
    default: fail(r, 1); break;
    }
}

/* ------------------------------------------------------------------ boot */
/* Equipment word (BDA 40:10, also what INT 11h returns) and the CMOS bytes
 * that describe the same hardware. Called again when El Torito floppy
 * emulation makes a floppy drive appear. */
static uint16_t equip_word(void) { return (uint16_t)((fd.present ? 1 : 0) | 2 | 0x20); }
static void equip_update(void)
{
    wr16(0x410, equip_word());
    cmos[0x10] = fd.present ? (uint8_t)(fd.type << 4) : 0;  /* drive A type, none for B */
    cmos[0x14] = (uint8_t)equip_word();
    uint16_t sum = 0;
    for (int i = 0x10; i <= 0x2D; i++) sum = (uint16_t)(sum + cmos[i]);
    cmos[0x2E] = H8(sum); cmos[0x2F] = L8(sum);
}

static void guest_start(Regs *r, uint16_t cs, uint16_t ip, uint8_t dl)
{
    r->rax = r->rbx = r->rcx = r->rbp = r->rsi = r->rdi = 0;
    r->rdx = dl; r->rsp = 0x7C00; r->rip = ip; r->rfl = 0x202;
    set_seg(&r->cs, cs); set_seg(&r->es, 0); set_seg(&r->ss, 0); set_seg(&r->ds, 0);
}
static void guest_halt(Regs *r)
{
    set_seg(&r->cs, 0xF000); r->rip = 0x0A10; r->rfl = 0x2;  /* cli; hlt; jmp */
}
static int boot_sector(Disk *d, int drive, Regs *r, int check)
{
    uint8_t *b = ram + 0x7C00;
    if (!disk_rw(d, 0, 1, b, 0)) return 0;
    if (check && (b[510] != 0x55 || b[511] != 0xAA)) return 0;
    guest_start(r, 0, 0x7C00, (uint8_t)drive);
    return 1;
}
static int boot_cd(Regs *r)
{
    static uint8_t s[2048];
    if (!cd.present || !disk_rw(&cd, 17, 1, s, 0)) return 0;
    if (s[0] != 0 || memcmp(s + 1, "CD001", 5) || memcmp(s + 7, "EL TORITO SPECIFICATION", 23)) return 0;
    uint32_t cat; memcpy(&cat, s + 0x47, 4);
    if (!disk_rw(&cd, cat, 1, s, 0)) return 0;
    if (s[0] != 1 || s[0x1E] != 0x55 || s[0x1F] != 0xAA || s[0x20] != 0x88) return 0;
    int media = s[0x21] & 0xF;
    uint16_t seg, cnt; uint32_t rba;
    memcpy(&seg, s + 0x22, 2); memcpy(&cnt, s + 0x26, 2); memcpy(&rba, s + 0x28, 4);
    if (!seg) seg = 0x7C0;
    et_valid = 1; et_media = media; et_seg = seg; et_cnt = cnt; et_rba = rba;
    if (media == 0) {
        if (!cnt) cnt = 1;
        uint32_t bytes = (uint32_t)cnt * 512, secs = (bytes + 2047) / 2048;
        uint8_t *tmp = (uint8_t *)malloc((size_t)secs * 2048);
        if (!tmp || !chk(((uint32_t)seg << 4), bytes) || !disk_rw(&cd, rba, secs, tmp, 0)) { free(tmp); return 0; }
        memcpy(ram + ((uint32_t)seg << 4), tmp, bytes);
        free(tmp);
        guest_start(r, seg, 0, 0xE0);
        return 1;
    }
    if (media >= 1 && media <= 3) {
        fd = cd; fd.off = cd.off + (uint64_t)rba * 2048; fd.ssz = 512;
        fd.nsec = media == 1 ? 2400 : media == 2 ? 2880 : 5760;
        fd_geom(&fd);
        equip_update();
        return boot_sector(&fd, 0, r, 0);
    }
    return 0;
}
static void do_boot(Regs *r)
{
    for (const char *o = boot_order; *o; o++) {
        if (*o == 'c' && hd.present && boot_sector(&hd, 0x80, r, 1)) return;
        if (*o == 'a' && fd.present && boot_sector(&fd, 0x00, r, 1)) return;
        if (*o == 'd' && boot_cd(r)) return;
    }
    tty_str("No bootable device.\r\n");
    guest_halt(r);
}

/* -------------------------------------------------------------- system */
static void int15(Regs *r)
{
    uint8_t ah = H8(r->rax), al = L8(r->rax);
    switch (ah) {
    case 0x24:
        if (al == 3) { SETW(r->rbx, 3); SETH(r->rax, 0); CF_CLR(r); }
        else if (al <= 2) { SETH(r->rax, 0); if (al == 2) SETL(r->rax, 1); CF_CLR(r); }
        else { SETH(r->rax, 1); CF_SET(r); }
        return;
    case 0x86: { uint32_t us = ((uint32_t)W16(r->rcx) << 16) | W16(r->rdx);
        host_sleep_ms(us / 1000); CF_CLR(r); return; }
    case 0x87: {
        uint32_t g = ((uint32_t)r->es.Selector << 4) + W16(r->rsi);
        if (!chk(g, 0x20)) { SETH(r->rax, 2); CF_SET(r); return; }
        uint32_t src = rd16(g + 0x12) | ((uint32_t)rd8(g + 0x14) << 16) | ((uint32_t)rd8(g + 0x17) << 24);
        uint32_t dst = rd16(g + 0x1A) | ((uint32_t)rd8(g + 0x1C) << 16) | ((uint32_t)rd8(g + 0x1F) << 24);
        uint32_t n = (uint32_t)W16(r->rcx) * 2;
        if (!chk(src, n) || !chk(dst, n)) { SETH(r->rax, 2); CF_SET(r); return; }
        memmove(ram + dst, ram + src, n);
        SETH(r->rax, 0); CF_CLR(r); return; }
    case 0x88: { uint32_t kb = ram_size / 1024 - 1024; SETW(r->rax, kb > 0x3C00 ? 0x3C00 : kb);
        CF_CLR(r); return; }
    case 0xC2:
        switch (al) {
        case 0: m_en = (H8(r->rbx) == 1); okr(r); return;
        case 1: m_en = 0; SETH(r->rbx, 0); SETL(r->rbx, 0xAA); okr(r); return;
        case 2: case 3: case 5: okr(r); return;
        case 4: SETH(r->rbx, 0); okr(r); return;
        case 6: if (H8(r->rbx) == 0) { SETL(r->rbx, m_en ? 0x20 : 0); SETL(r->rcx, 2); SETL(r->rdx, 100); }
            okr(r); return;
        case 7: mh_seg = r->es.Selector; mh_off = W16(r->rbx); okr(r); return;
        default: fail(r, 1); return;
        }
    case 0xE8:
        if (W16(r->rax) == 0xE820) {
            if ((uint32_t)r->rdx != 0x534D4150 || W16(r->rcx) < 20) { SETH(r->rax, 0x86); CF_SET(r); return; }
            static const uint64_t tab[3][3] = {
                {0, 0x9FC00, 1}, {0x9FC00, 0x60400, 2}, {0x100000, 0, 1} };
            uint32_t i = (uint32_t)r->rbx;
            if (i >= 3) { SETH(r->rax, 0x86); CF_SET(r); return; }
            uint64_t e[3] = { tab[i][0], tab[i][1], tab[i][2] };
            if (i == 2) e[1] = ram_size - 0x100000;
            uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdi);
            if (!chk(a, 20)) { SETH(r->rax, 0x86); CF_SET(r); return; }
            memcpy(ram + a, &e[0], 8); memcpy(ram + a + 8, &e[1], 8);
            uint32_t ty = (uint32_t)e[2]; memcpy(ram + a + 16, &ty, 4);
            r->rax = 0x534D4150; r->rcx = 20; r->rbx = (i == 2) ? 0 : i + 1;
            CF_CLR(r);
            return;
        }
        if (W16(r->rax) == 0xE801) {
            uint32_t lo = ram_size > (16u << 20) ? 0x3C00 : (ram_size / 1024 - 1024);
            uint32_t hi = ram_size > (16u << 20) ? (ram_size - (16u << 20)) / 65536 : 0;
            SETW(r->rax, lo); SETW(r->rcx, lo); SETW(r->rbx, hi); SETW(r->rdx, hi);
            CF_CLR(r);
            return;
        }
        /* fallthrough */
    default: SETH(r->rax, 0x86); CF_SET(r); return;
    }
}

static void int1a(Regs *r)
{
    HostTime t;
    switch (H8(r->rax)) {
    case 0x00: { uint32_t k = rd32(0x46C);
        SETW(r->rcx, k >> 16); SETW(r->rdx, k); SETL(r->rax, rd8(0x470)); wr8(0x470, 0); break; }
    case 0x01: wr32(0x46C, ((uint32_t)W16(r->rcx) << 16) | W16(r->rdx)); SETH(r->rax, 0); break;
    case 0x02: host_time(&t);
        SETH(r->rcx, bcd(t.hour)); SETL(r->rcx, bcd(t.min));
        SETH(r->rdx, bcd(t.sec)); SETL(r->rdx, 0); CF_CLR(r); break;
    case 0x04: host_time(&t);
        SETH(r->rcx, bcd(t.year / 100)); SETL(r->rcx, bcd(t.year % 100));
        SETH(r->rdx, bcd(t.month)); SETL(r->rdx, bcd(t.day)); CF_CLR(r); break;
    default: break;
    }
}

static void int08(Regs *r)
{
    uint32_t t = rd32(0x46C) + 1;
    if (t >= 0x1800B0) { t = 0; wr8(0x470, 1); }
    wr32(0x46C, t);
    if (rd32(0x1C * 4) != (((uint32_t)0xF000 << 16) | (0x100 + 0x1C * 8)))
        guest_int(r, 0x1C, 0x100 + 8 * 8 + 2);
}

static int bios_call(Regs *r, int vec)
{
    switch (vec) {
    case 0x08: int08(r); break;
    case 0x10: int10(r); break;
    case 0x11: SETW(r->rax, equip_word()); break;
    case 0x12: SETW(r->rax, 639); break;
    case 0x13: int13(r); break;
    case 0x15: int15(r); break;
    case 0x16: return int16(r);
    case 0x18: tty_str("No bootable device.\r\n"); guest_halt(r); break;
    case 0x19: ATOM_XCHG(&g_reset, 1); break;
    case 0x1A: int1a(r); break;
    case 0x74: int74(r); break;
    case 0x00: case 0x06: case 0x0D: {
        /* Nothing here raises these as IRQs, so the guest hit a CPU exception
         * (#DE, #UD, #GP) that it hasn't hooked. The stub's IRET returns to
         * the faulting instruction, so the guest would spin forever with no
         * sign of why - say so instead of failing silently. */
        static int warned[256];
        if (warned[vec]++ < 3) {
            uint32_t sp = ((uint32_t)r->ss.Selector << 4) + (uint16_t)r->rsp;
            fprintf(stderr, "vmmin: guest took unhandled CPU exception %02Xh at %04X:%04X\n",
                    vec, rd16(sp + 2), rd16(sp));
        }
        break; }
    default: break;
    }
    return 0;
}

/* BIOS calls answered inside the guest with no VM exit: INT 16h AH=01h/11h
 * (key waiting?) and AH=02h (shift flags), INT 1Ah AH=00h (tick count). An
 * exit costs about 3 microseconds and DOS polls the keyboard constantly, so
 * these are worth a few bytes of real-mode code; every other function jumps
 * on to the vector's ordinary trap stub. Assembled from bios_fast.S, which
 * has the source and commentary; tests/test_bios_fast.sh checks that these
 * bytes match it and runs them under QEMU. Loaded at F000:0C00, with the
 * INT 16h entry at +00h and the INT 1Ah entry at +50h. */
static const uint8_t BIOS_FAST[] = {
    0x80,0xFC,0x01,0x74,0x0D,0x80,0xFC,0x11,0x74,0x08,0x80,0xFC,0x02,0x74,0x2D,0xE9,
    0x9E,0xF5,0x1E,0x53,0x31,0xDB,0x8E,0xDB,0x8B,0x1E,0x1A,0x04,0x3B,0x1E,0x1C,0x04,
    0x74,0x0F,0x8B,0x87,0x00,0x04,0x5B,0x1F,0x55,0x89,0xE5,0x80,0x66,0x06,0xBF,0x5D,
    0xCF,0x5B,0x1F,0x55,0x89,0xE5,0x80,0x4E,0x06,0x40,0x5D,0xCF,0x1E,0x53,0x31,0xDB,
    0x8E,0xDB,0xA0,0x17,0x04,0x5B,0x1F,0xCF,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x08,0xE4,0x74,0x03,0xE9,0x79,0xF5,0x1E,0x31,0xD2,0x8E,0xDA,0x8B,0x16,0x6C,0x04,
    0x8B,0x0E,0x6E,0x04,0xA0,0x70,0x04,0xC6,0x06,0x70,0x04,0x00,0x1F,0xCF
};
static int g_bios_fast = 1;  /* 0: every BIOS call traps, as before (for comparison and for -trace) */

static void bios_init(void)
{
    /* The floppy the guest sees starts as the user's image; booting a CD in
     * floppy-emulation mode replaces it. Set before anything below reports
     * whether a floppy drive exists (this used to happen later, in do_boot(),
     * so the BDA equipment word always claimed "no floppy drive"). */
    fd = fd_user;
    et_valid = 0;
    static const uint8_t stub[8] = { 0xE6, 0xE0, 0xCF, 0xFB, 0xF4, 0xEB, 0xF9, 0x90 };
    for (int n = 0; n < 256; n++) {
        memcpy(ram + 0xF0000 + 0x100 + n * 8, stub, 8);
        wr16((uint32_t)n * 4, (uint16_t)(0x100 + n * 8));
        wr16((uint32_t)n * 4 + 2, 0xF000);
    }
    static const uint8_t ms[] = { 0x83, 0xC4, 0x08, 0xCF };   /* add sp,8 ; iret */
    static const uint8_t hs[] = { 0xFA, 0xF4, 0xEB, 0xFD };   /* cli ; hlt ; jmp  */
    static const uint8_t fdt[] = { 0xDF, 0x02, 0x25, 0x02, 18, 0x1B, 0xFF, 0x54, 0xF6, 0x0F, 0x08 };
    memcpy(ram + 0xF0A00, ms, sizeof ms);
    memcpy(ram + 0xF0A10, hs, sizeof hs);
    memcpy(ram + 0xF0B00, fdt, sizeof fdt);
    wr16(0x1E * 4, 0x0B00); wr16(0x1E * 4 + 2, 0xF000);
    if (g_bios_fast) {
        memcpy(ram + 0xF0C00, BIOS_FAST, sizeof BIOS_FAST);
        wr16(0x16 * 4, 0x0C00);  /* segment stays F000, set by the loop above */
        wr16(0x1A * 4, 0x0C50);
    }
    wr16(0x413, 639);
    wr16(0x40E, 0x9FC0); wr8(0x9FC00, 1);  /* EBDA: segment in the BDA, size (KB) in its first byte */
    wr16(0x41A, 0x1E); wr16(0x41C, 0x1E);
    wr16(0x480, 0x1E); wr16(0x482, 0x3E);
    wr8(0x449, 3); wr16(0x44A, 80); wr16(0x44C, 0x1000);
    wr16(0x460, 0x0E0F); wr16(0x463, 0x3D4);
    wr8(0x475, hd.present ? 1 : 0);
    wr8(0x484, 24); wr16(0x485, 16);
    /* CMOS memory-size bytes mirror the BDA/INT 15h-88h values rather than
     * being computed independently, so the two can't disagree. */
    cmos[0x15] = L8(639); cmos[0x16] = H8(639);  /* base memory KB, matches 0x413 above */
    { uint32_t ext_kb = ram_size / 1024 - 1024;
      if (ext_kb > 0x3C00) ext_kb = 0x3C00;       /* same cap as INT 15h/88h */
      cmos[0x17] = L8(ext_kb); cmos[0x18] = H8(ext_kb); }
    equip_update();
    dac_init();
    vga_mode = 3;
    uint16_t *v = vram();
    for (int i = 0; i < 2000; i++) v[i] = 0x0720;
}

/* Entry point for the platform's I/O-exit handler when the guest executes a
 * BIOS stub's `out 0E0h,al`. r->rip must already point just past that OUT
 * (at the stub's IRET); a handler that needs to block redirects it to the
 * stub's `sti ; hlt ; jmp retry` tail instead. */
static int g_trace;  /* log every BIOS call to stderr (a debugging aid; the platform decides how to switch it on) */
static void bios_trap(Regs *r, int vec)
{
    Regs in = *r;
    int blocked = bios_call(r, vec);
    if (blocked) r->rip = 0x100 + (uint64_t)vec * 8 + 3;
    if (g_trace && vec != VEC_TIMER && vec != VEC_WAKE && !blocked) {
        uint32_t sp = ((uint32_t)in.ss.Selector << 4) + (uint16_t)in.rsp;
        fprintf(stderr, "int %02X ax=%04X bx=%04X cx=%04X dx=%04X es=%04X from %04X:%04X -> ax=%04X bx=%04X cx=%04X dx=%04X cf=%d\n",
                vec, W16(in.rax), W16(in.rbx), W16(in.rcx), W16(in.rdx), in.es.Selector,
                rd16(sp + 2), rd16(sp), W16(r->rax), W16(r->rbx), W16(r->rcx), W16(r->rdx), rd16(sp + 4) & 1);
    }
}

static void machine_reset(void)
{
    LOCK();
    vm_destroy();
    memset(ram, 0, ram_size);
    pv_n = 0; mq_n = 0; mh_seg = mh_off = 0; m_en = 0;
    vm_create();
    bios_init();
    Regs r;
    regs_get(&r);
    do_boot(&r);
    regs_set(&r);
    UNLOCK();
}
