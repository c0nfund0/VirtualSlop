/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * serial_tcp.h - COM1 on a TCP port: -serial tcp:[ADDR:]PORT
 *
 * Listens (127.0.0.1 unless ADDR says otherwise) for one client at a time,
 * and connects COM1's transmit and receive to it instead of the console: for
 * a Linux serial console, or Windows' kernel debugger over serial (kd/WinDbg
 * through a TCP-to-pipe bridge). Bytes pass unchanged, no telnet or other
 * framing. No token: whoever connects is the other end of the serial line,
 * so keep it on a loopback address (and remember that every vslop guest with
 * -net user reaches the host's 127.0.0.1 as 10.0.2.2).
 *
 * No byte is lost while a client is connected:
 *  - guest -> client: transmitted bytes wait in a 64 KB buffer for the
 *    server thread to send. When less than STCP_ROOM bytes are free, the
 *    UART's transmitter reads as busy (com1_tx_room(), vslop_core.h), so a
 *    driver waits as on a slow line; once the client has taken enough, the
 *    owed transmitter-empty interrupt follows (com1_tx_resume()).
 *  - client -> guest: bytes go into the UART's receive buffer (1 KB); when it
 *    is full the server stops reading the socket, and TCP holds the client.
 * With no client connected the line is "open": output keeps only the newest
 * 64 KB (the next client gets them first) and the transmitter never stalls.
 *
 * Uses control.h's socket contract (host_listen ...); included after it.
 */
#ifndef VSLOP_CTL_SERIAL_TCP_H
#define VSLOP_CTL_SERIAL_TCP_H
#include "core/base.h"
#define STCP_BUF  65536u
struct stcp_state {
    int on;
    uint32_t ip;
    uint16_t port;
    intptr_t ls;
    int client;                       
    uint8_t tx[STCP_BUF];             
    uint32_t tx_r, tx_w;              
    uint32_t dropped;                 
};
extern struct stcp_state stcp;
int stcp_parse_opt(const char *arg);
int stcp_room(void);
void stcp_tx(uint8_t c);
int stcp_take(uint8_t *b, int max);
void stcp_set_client(int on);
void stcp_start(void);

#endif /* VSLOP_CTL_SERIAL_TCP_H */
