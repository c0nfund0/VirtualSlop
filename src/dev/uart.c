/* SPDX-License-Identifier: GPL-3.0-or-later */
/* uart.c - see uart.h. */
#include "dev/uart.h"
#include "core/bus.h"
#include "dev/pic_pit.h"
#include "core/boot_trace.h"

Uart com1;
void com1_tx_stderr(uint8_t c) { fputc(c, stderr); }
void (*com1_tx)(uint8_t) = com1_tx_stderr;
int (*com1_tx_room)(void);  /* NULL: the sink always has room */
static int com1_thre(void) { return !com1_tx_room || com1_tx_room(); }
/* The transmitter is empty: interrupt now if the sink has room, else later. */
static void com1_thr_empty(void)
{
    if (com1_thre()) com1.thr_ipending = 1;
    else com1.tx_held = 1;
}

/* Host -> guest. May be called from any thread; the interrupt follows at the
 * vCPU loop's next machine_poll(). Returns 0 if the buffer is full. */
int com1_push(uint8_t c)
{
    LOCK();
    int ok = com1.rx_w - com1.rx_r < sizeof com1.rx;
    if (ok) com1.rx[com1.rx_w++ % sizeof com1.rx] = c;
    UNLOCK();
    if (ok) kick();
    return ok;
}
int com1_rx_ready(void) { LOCK(); int n = com1.rx_w != com1.rx_r; UNLOCK(); return n; }
/* The sink has room again (any thread). */
void com1_tx_resume(void)
{
    LOCK();
    int was = com1.tx_held;
    if (was) { com1.tx_held = 0; com1.thr_ipending = 1; }
    UNLOCK();
    if (was) kick();
}
static uint8_t com_iir(void)
{
    if ((com1.ier & 1) && com1_rx_ready()) return 0x04;
    if ((com1.ier & 2) && com1.thr_ipending) return 0x02;
    return 0x01;  /* nothing pending */
}
void com_irq(void)
{
    pic_set_irq(4, (com1.mcr & 0x08) && com_iir() != 0x01);
}
static uint32_t com_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    switch (port - 0x3F8) {
    case 0: {
        if (com1.lcr & 0x80) return com1.dll;
        uint8_t c = 0;
        LOCK();
        if (com1.rx_w != com1.rx_r) c = com1.rx[com1.rx_r++ % sizeof com1.rx];
        UNLOCK();
        com_irq();
        return c; }
    case 1: return (com1.lcr & 0x80) ? com1.dlm : com1.ier;
    case 2: {
        uint8_t v = com_iir();
        if (v == 0x02) { com1.thr_ipending = 0; com_irq(); }  /* reading it acknowledges it */
        return (uint8_t)(v | ((com1.fcr & 1) ? 0xC0 : 0)); }
    case 3: return com1.lcr;
    case 4: return com1.mcr;
    case 5: return (uint8_t)((com1_thre() ? 0x60 : 0) | (com1_rx_ready() ? 1 : 0));   /* THRE+TEMT, DR when data waits */
    case 6:
        if (com1.mcr & 0x10)   /* loopback: DTR->DSR, RTS->CTS, OUT1->RI, OUT2->DCD */
            return (uint8_t)(((com1.mcr & 0x0C) << 4) | ((com1.mcr & 0x02) << 3) | ((com1.mcr & 0x01) << 5));
        return 0xB0;           /* DCD, DSR, CTS */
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
        if (!(com1.mcr & 0x10)) com1_tx(val);
        if (BT_ON()) bt_console(val);   /* VSLOP_DEBUG=boot: the firmware's console lines */
        com1_thr_empty();         /* sent at once, so the transmitter is empty again */
        com_irq();
        return;
    case 1:
        if (com1.lcr & 0x80) { com1.dlm = val; return; }
        if ((val & 2) && !(com1.ier & 2)) com1_thr_empty();  /* enabling it while empty raises it */
        com1.ier = val & 0x0F;
        com_irq();
        return;
    case 2:
        com1.fcr = val & 0xC9;
        if (val & 0x02) { LOCK(); com1.rx_r = com1.rx_w; UNLOCK(); }  /* clear receive FIFO */
        com_irq();
        return;
    case 3: com1.lcr = val; return;
    case 4: com1.mcr = val & 0x1F; com_irq(); return;
    case 5: case 6: return;   /* LSR/MSR are read-only on real hardware */
    case 7: com1.scr = val; return;
    default: return;
    }
}
void com1_register(void)
{
    memset(&com1, 0, sizeof com1);
    bus_add_port(0x3F8, 0x3FF, com_in, com_out, NULL);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
void snap_save_uart(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, com1.ier); snap_pu8(&b, com1.lcr); snap_pu8(&b, com1.mcr); snap_pu8(&b, com1.scr);
    snap_pu8(&b, com1.dll); snap_pu8(&b, com1.dlm); snap_pu8(&b, com1.fcr);
    snap_pu8(&b, (uint8_t)com1.thr_ipending); snap_pu8(&b, (uint8_t)com1.tx_held);
    LOCK();
    unsigned n = com1.rx_w - com1.rx_r; if (n > sizeof com1.rx) n = sizeof com1.rx;
    snap_pu16(&b, (uint16_t)n);
    for (unsigned i = 0; i < n; i++) snap_pu8(&b, com1.rx[(com1.rx_r + i) % sizeof com1.rx]);
    UNLOCK();
    snap_section(out, SNAP_T_UART, &b);
}
int snap_load_uart(SnapRd *r, int apply)
{
    uint8_t ier, lcr, mcr, scr, dll, dlm, fcr, thr_ip, tx_held;
    uint16_t n;
    if (!snap_gu8(r, &ier) || !snap_gu8(r, &lcr) || !snap_gu8(r, &mcr) || !snap_gu8(r, &scr) ||
        !snap_gu8(r, &dll) || !snap_gu8(r, &dlm) || !snap_gu8(r, &fcr) ||
        !snap_gu8(r, &thr_ip) || !snap_gu8(r, &tx_held) || !snap_gu16(r, &n)) return 0;
    if (n > sizeof com1.rx) return 0;
    uint8_t rx[sizeof com1.rx];
    for (unsigned i = 0; i < n; i++) if (!snap_gu8(r, &rx[i])) return 0;
    if (!apply) return 1;
    com1.ier = ier; com1.lcr = lcr; com1.mcr = mcr; com1.scr = scr;
    com1.dll = dll; com1.dlm = dlm; com1.fcr = fcr;
    com1.thr_ipending = thr_ip; com1.tx_held = tx_held;
    LOCK();
    com1.rx_r = 0; com1.rx_w = n;
    for (unsigned i = 0; i < n; i++) com1.rx[i] = rx[i];
    UNLOCK();
    return 1;
}
