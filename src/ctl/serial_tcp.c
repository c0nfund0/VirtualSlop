/* SPDX-License-Identifier: GPL-3.0-or-later */
/* serial_tcp.c - see serial_tcp.h. */
#include "ctl/serial_tcp.h"
#include "dev/uart.h"
#include "ctl/control.h"

#define STCP_ROOM 256u      /* free bytes needed to report the transmitter empty: a 16550's FIFO and more */

struct stcp_state stcp;

/* The -serial argument. 1 = ok. */
int stcp_parse_opt(const char *arg)
{
    int local = !strncmp(arg, "pipe:", 5);
    if (!local && strncmp(arg, "tcp:", 4)) return 0;
    const char *a = arg + (local ? 5 : 4), *comma = strchr(a, ',');
    size_t alen = comma ? (size_t)(comma - a) : strlen(a);
    char tok[CTL_TOKEN_MAX + 1], err[200];
    tok[0] = 0;
    if (comma && (strncmp(comma + 1, "token=", 6) || !ctl_parse_token("-serial", comma + 7, tok, err, sizeof err))) return 0;
    if (local) {
        if (alen > CTL_PIPE_MAX) return 0;
        char name[CTL_PIPE_MAX + 1];
        memcpy(name, a, alen);
        name[alen] = 0;
        if (!ctl_pipe_name_ok(name)) return 0;
        strcpy(stcp.name, name);
    } else if (!ctl_parse_addr(a, alen, &stcp.ip, &stcp.port)) return 0;
    if (!local && stcp.ip >> 24 != 127 && !tok[0]) return 0;   /* as -vnc: a serial line other machines reach needs a token (AUD-09) */
    strcpy(stcp.token, tok);
    stcp.local = local;
    stcp.on = 1;
    return 1;
}

int stcp_auth_feed(StcpAuth *a, const char *want, const uint8_t *p, size_t n, size_t *used)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != '\n') {
            if (a->n >= CTL_TOKEN_MAX + 1) { *used = i + 1; return -1; }   /* no token is this long */
            a->line[a->n++] = (char)p[i];
            continue;
        }
        *used = i + 1;
        size_t len = a->n;
        if (len && a->line[len - 1] == '\r') len--;
        return ctl_token_eq(want, a->line, len) ? 1 : -1;
    }
    *used = n;
    return 0;
}

/* UART side (vCPU threads, device lock held) */
int stcp_room(void) { return !stcp.client || STCP_BUF - (stcp.tx_w - stcp.tx_r) >= STCP_ROOM; }
void stcp_tx(uint8_t c)
{
    if (stcp.tx_w - stcp.tx_r == STCP_BUF) {
        if (stcp.client) { stcp.dropped++; return; }   /* the guest wrote while told to wait */
        stcp.tx_r++;                                    /* nobody listening: keep the newest */
    }
    stcp.tx[stcp.tx_w++ % STCP_BUF] = c;
}

/* Server side: take up to max bytes for the client. Afterwards, if there is
 * room again, the guest may go on. */
int stcp_take(uint8_t *b, int max)
{
    LOCK();
    int n = 0;
    while (n < max && stcp.tx_r != stcp.tx_w) b[n++] = stcp.tx[stcp.tx_r++ % STCP_BUF];
    int room = stcp_room();
    UNLOCK();
    if (n && room) com1_tx_resume();
    return n;
}
void stcp_set_client(int on)
{
    LOCK();
    stcp.client = on;
    UNLOCK();
    com1_tx_resume();   /* nobody left to wait for, or a new start */
}

static intptr_t stcp_accept(void) { return stcp.local ? host_local_accept(stcp.ls) : host_accept(stcp.ls); }
static int stcp_recv(intptr_t s, void *p, int n, int ms)
{
    return stcp.local ? host_local_recv_wait(s, p, n, ms) : host_recv_wait(s, p, n, ms);
}
static int stcp_send(intptr_t s, const void *p, size_t n) { return stcp.local ? host_local_send_all(s, p, n) : host_send_all(s, p, n); }
static void stcp_close(intptr_t s) { if (stcp.local) host_local_close(s); else host_sock_close(s); }

/* -serial ...,token=: the client's first line. 1 = right; in[*in_n] then
 * holds what came after it in the same read. */
static int stcp_login(intptr_t s, uint8_t *in, int *in_n)
{
    StcpAuth a;
    memset(&a, 0, sizeof a);
    uint64_t t0 = host_ns();
    while (host_ns() - t0 < 10000000000ULL) {   /* as the control port: 10 s */
        int k = stcp_recv(s, in, 1024, 500);
        if (k == 0) return 0;
        if (k < 0) continue;
        size_t used;
        int r = stcp_auth_feed(&a, stcp.token, in, (size_t)k, &used);
        if (r < 0) { host_sleep_ms(200); return 0; }
        if (r > 0) {
            memmove(in, in + used, (size_t)k - used);
            *in_n = k - (int)used;
            return 1;
        }
    }
    return 0;
}

static void stcp_server(void *arg)
{
    (void)arg;
    for (;;) {
        intptr_t s = stcp_accept();
        if (s < 0) { host_sleep_ms(100); continue; }
        uint8_t in[1024], out[4096];
        int in_n = 0, in_at = 0, open = 1;
        if (stcp.token[0] && !stcp_login(s, in, &in_n)) { stcp_close(s); continue; }
        stcp_set_client(1);
        while (open) {
            /* guest -> client */
            int k, busy = 0;
            while (open && (k = stcp_take(out, (int)sizeof out)) > 0) { busy = 1; open = stcp_send(s, out, (size_t)k); }
            /* client -> guest, as fast as the UART's buffer takes it */
            while (in_at < in_n && com1_push(in[in_at])) { in_at++; busy = 1; }
            if (!open) break;
            if (in_at < in_n) { host_sleep_ms(1); continue; }   /* the guest has not read its buffer yet */
            k = stcp_recv(s, in, (int)sizeof in, busy ? 0 : 2);
            if (k == 0) break;
            if (k > 0) { in_n = k; in_at = 0; }
        }
        stcp_close(s);
        stcp_set_client(0);
    }
}

/* At start, after the option was parsed; dies on failure. The platform
 * keeps its console off COM1 while stcp.on. */
void stcp_start(void)
{
    if (!stcp.on) return;
    char where[300];
    if (stcp.local) {
        char err[300];
        stcp.ls = host_local_listen(stcp.name, where, sizeof where, err, sizeof err);
        if (stcp.ls < 0) die("-serial pipe:%s: %s", stcp.name, err);
    } else {
        uint32_t ip = stcp.ip;
        stcp.ls = host_listen(stcp.ip, stcp.port);
        if (stcp.ls < 0) die("-serial: cannot listen on %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, stcp.port);
        snprintf(where, sizeof where, "tcp %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, stcp.port);
    }
    com1_tx = stcp_tx;
    com1_tx_room = stcp_room;
    fprintf(stderr, "serial: COM1 on %s%s%s\n", where, stcp.local ? " (this user only)" : "", stcp.token[0] ? ", with the token given" : "");
    if (!stcp.local && stcp.ip >> 24 != 127)
        fprintf(stderr, "serial: WARNING: not a loopback address; anyone who reaches it%s is on this machine's serial line\n",
                stcp.token[0] ? " and has the token" : "");
    if (!host_thread(stcp_server, NULL)) die("-serial: cannot start its thread");
}
