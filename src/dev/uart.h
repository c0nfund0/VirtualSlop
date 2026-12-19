/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * uart.h - 16550 UART, COM1.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_DEV_UART_H
#define VSLOP_DEV_UART_H
#include "core/base.h"
#include "core/snap_fmt.h"
/* ---------------------------------------------- 16550 UART, COM1 (3F8h-3FFh)
 * Stage 2 module. Transmit is instant: a byte written to THR goes straight
 * to com1_tx (stderr unless the platform points it elsewhere), so the
 * transmitter always reads as empty. Receive: the platform hands bytes to
 * com1_push(), the guest reads them from RBR. With the PIC live (a directly
 * booted kernel), receive-data and transmitter-empty interrupts are raised on
 * IRQ4, gated by MCR's OUT2 bit as on a PC; a BIOS guest gets no serial
 * interrupts and can only poll. The FIFO is reported present (IIR bits 6-7)
 * so drivers identify a 16550A, loopback mode reflects MCR into MSR because
 * drivers probe with it, and outside loopback MSR reports carrier, DSR and
 * CTS so the far end always looks connected. Baud rate divisor and line
 * format are stored and read back but mean nothing.
 * A transmit sink that can fill up (serial_tcp.h, -serial tcp:) sets
 * com1_tx_room: while it returns 0 the transmitter reads as busy (LSR THRE
 * and TEMT clear), so a driver waits as on a slow line, and the sink calls
 * com1_tx_resume() once it has room, which raises the transmitter-empty
 * interrupt the guest was owed. */
typedef struct {
    uint8_t ier, lcr, mcr, scr, dll, dlm, fcr;
    int thr_ipending;          /* "transmitter empty" interrupt condition not yet seen by the guest */
    int tx_held;               /* ... owed, but the sink is full: raised by com1_tx_resume() */
    uint8_t rx[1024];          /* bytes from the host waiting to be read */
    unsigned rx_r, rx_w;       /* free-running; index is % sizeof rx */
} Uart;
extern Uart com1;
void com1_tx_stderr(uint8_t c);
extern void (*com1_tx)(uint8_t);
extern int (*com1_tx_room)(void);
int com1_push(uint8_t c);
int com1_rx_ready(void);
void com1_tx_resume(void);
void com_irq(void);
void com1_register(void);
/* snapshot section (src/core/vslop_snap.c) */
void snap_save_uart(SnapBuf *out);
int snap_load_uart(SnapRd *r, int apply);

#endif /* VSLOP_DEV_UART_H */
