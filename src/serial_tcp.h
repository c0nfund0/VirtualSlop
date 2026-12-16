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
#define STCP_BUF  65536u
#define STCP_ROOM 256u      /* free bytes needed to report the transmitter empty: a 16550's FIFO and more */

static struct {
    int on;
    uint32_t ip;
    uint16_t port;
    intptr_t ls;
    int client;                      /* a client is connected (under LOCK) */
    uint8_t tx[STCP_BUF];            /* guest -> client, under LOCK */
    uint32_t tx_r, tx_w;             /* free-running */
    uint32_t dropped;                /* bytes the guest wrote with no room (it ignored THRE) */
} stcp;

/* The -serial argument. 1 = ok. */
static int stcp_parse_opt(const char *arg)
{
    if (strncmp(arg, "tcp:", 4)) return 0;
    if (!ctl_parse_addr(arg + 4, strlen(arg + 4), &stcp.ip, &stcp.port)) return 0;
    stcp.on = 1;
    return 1;
}

/* UART side (vCPU threads, device lock held) */
static int stcp_room(void) { return !stcp.client || STCP_BUF - (stcp.tx_w - stcp.tx_r) >= STCP_ROOM; }
static void stcp_tx(uint8_t c)
{
    if (stcp.tx_w - stcp.tx_r == STCP_BUF) {
        if (stcp.client) { stcp.dropped++; return; }   /* the guest wrote while told to wait */
        stcp.tx_r++;                                    /* nobody listening: keep the newest */
    }
    stcp.tx[stcp.tx_w++ % STCP_BUF] = c;
}

/* Server side: take up to max bytes for the client. Afterwards, if there is
 * room again, the guest may go on. */
static int stcp_take(uint8_t *b, int max)
{
    LOCK();
    int n = 0;
    while (n < max && stcp.tx_r != stcp.tx_w) b[n++] = stcp.tx[stcp.tx_r++ % STCP_BUF];
    int room = stcp_room();
    UNLOCK();
    if (n && room) com1_tx_resume();
    return n;
}
static void stcp_set_client(int on)
{
    LOCK();
    stcp.client = on;
    UNLOCK();
    com1_tx_resume();   /* nobody left to wait for, or a new start */
}

static void stcp_server(void *arg)
{
    (void)arg;
    for (;;) {
        intptr_t s = host_accept(stcp.ls);
        if (s < 0) { host_sleep_ms(100); continue; }
        stcp_set_client(1);
        uint8_t in[1024], out[4096];
        int in_n = 0, in_at = 0, open = 1;
        while (open) {
            /* guest -> client */
            int k, busy = 0;
            while (open && (k = stcp_take(out, (int)sizeof out)) > 0) { busy = 1; open = host_send_all(s, out, (size_t)k); }
            /* client -> guest, as fast as the UART's buffer takes it */
            while (in_at < in_n && com1_push(in[in_at])) { in_at++; busy = 1; }
            if (!open) break;
            if (in_at < in_n) { host_sleep_ms(1); continue; }   /* the guest has not read its buffer yet */
            k = host_recv_wait(s, in, (int)sizeof in, busy ? 0 : 2);
            if (k == 0) break;
            if (k > 0) { in_n = k; in_at = 0; }
        }
        host_sock_close(s);
        stcp_set_client(0);
    }
}

/* At start, after the option was parsed; dies on failure. The platform
 * keeps its console off COM1 while stcp.on. */
static void stcp_start(void)
{
    if (!stcp.on) return;
    stcp.ls = host_listen(stcp.ip, stcp.port);
    uint32_t ip = stcp.ip;
    if (stcp.ls < 0) die("-serial: cannot listen on %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, stcp.port);
    com1_tx = stcp_tx;
    com1_tx_room = stcp_room;
    fprintf(stderr, "serial: COM1 on tcp %u.%u.%u.%u:%u\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, stcp.port);
    if (ip >> 24 != 127)
        fprintf(stderr, "serial: WARNING: not a loopback address; anyone who reaches it is on this machine's serial line\n");
    if (!host_thread(stcp_server, NULL)) die("-serial: cannot start its thread");
}
