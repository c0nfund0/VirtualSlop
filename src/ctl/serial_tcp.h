/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * serial_tcp.h - COM1 on a TCP port or a local pipe:
 *
 *   -serial tcp:[ADDR:]PORT[,token=SECRET]
 *   -serial pipe:NAME[,token=SECRET]    Windows: \\.\pipe\vslop-NAME, as
 *                                       WinDbg/kd open it (-k com:pipe,
 *                                       port=\\.\pipe\vslop-NAME); Linux:
 *                                       AF_UNIX $XDG_RUNTIME_DIR/vslop-NAME
 *                                       (or the path, if NAME holds '/')
 *
 * Listens (TCP: 127.0.0.1 unless ADDR says otherwise) for one client at a
 * time, and connects COM1's transmit and receive to it instead of the
 * console: for a Linux serial console, or Windows' kernel debugger. Bytes
 * pass unchanged, no telnet or other framing. The pipe is for this user
 * only (control.h: access list / mode 0600). On TCP without a token,
 * whoever connects is the other end of the serial line: keep it on a
 * loopback address, and remember that a vslop guest with -net user,host
 * reaches the host's 127.0.0.1 as 10.0.2.2. With token=, the first line a
 * client sends ("SECRET\n" or "SECRET\r\n") must be the token (compared in
 * constant time), within 10 s, or the connection is closed; nothing is sent
 * back, and the line's bytes after it go to the guest. Until then the
 * client is not connected: the guest's output is kept as with nobody there.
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
#include "ctl/control.h"
#define STCP_BUF  65536u
struct stcp_state {
    int on;
    int local;                        /* pipe:NAME, else TCP */
    uint32_t ip;
    uint16_t port;
    char name[CTL_PIPE_MAX + 1];
    char token[CTL_TOKEN_MAX + 1];    /* empty: none asked for */
    intptr_t ls;
    int client;                       
    uint8_t tx[STCP_BUF];             
    uint32_t tx_r, tx_w;              
    uint32_t dropped;                 
};
extern struct stcp_state stcp;
/* The token line, as it arrives (any pieces): -1 wrong (or too long), 0
 * more needed, 1 right; *used: how many of the n bytes it took (the rest
 * are the guest's). */
typedef struct { char line[CTL_TOKEN_MAX + 3]; size_t n; } StcpAuth;
int stcp_auth_feed(StcpAuth *a, const char *want, const uint8_t *p, size_t n, size_t *used);
int stcp_parse_opt(const char *arg);
int stcp_room(void);
void stcp_tx(uint8_t c);
int stcp_take(uint8_t *b, int max);
void stcp_set_client(int on);
void stcp_start(void);

#endif /* VSLOP_CTL_SERIAL_TCP_H */
