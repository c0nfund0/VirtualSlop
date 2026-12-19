// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_control_net.c - the control port and COM1 over TCP with real sockets
 * and threads (src/host/host_posix.c as vslop_kvm.c uses them, or, built with
 * MinGW, src/host/host_win.c as vslop.c uses them) but no hypervisor, for
 * tests/test_control_net.sh to drive with tools/vslop_ctl.py and a socket
 * client.
 *
 *   test_control_net CTL SERIAL TOKEN SECONDS [CTL2]
 *
 * Listens on 127.0.0.1:CTL (control, TOKEN) and 127.0.0.1:SERIAL (COM1).
 * CTL, SERIAL and CTL2 may instead be whole option values (anything not
 * all digits): -control's ("pipe:NAME", "pipe:NAME,token=T", ...) and
 * -serial's ("tcp:PORT,token=T", "pipe:NAME"); CTL2 a second -control.
 * The main thread plays the guest: "NET TEST" on the text screen, a guest
 * that reads keys, and a serial driver that, once a client is connected,
 * sends a 200 KB pattern as fast as the line takes it (polling THRE, a FIFO's worth at a time) and reads
 * what comes in. After a "reset" it shows a 64x48 framebuffer, orange. It exits 0 once it has received the line "bye\n" on COM1
 * after sending everything, 1 if SECONDS pass first.
 */
#define _GNU_SOURCE
#ifdef _WIN32        /* the Windows build (MinGW), for Wine: src/host/host_win.c */
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
static CRITICAL_SECTION g_cs;
#define STUB_OWN_LOCK
void plat_lock(void) { EnterCriticalSection(&g_cs); }
void plat_unlock(void) { LeaveCriticalSection(&g_cs); }
static void lock_init(void) { InitializeCriticalSection(&g_cs); }
static void sleep_1ms(void) { Sleep(1); }
#else
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
static void lock_init(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
}
static void sleep_1ms(void) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
#endif
#define STUB_REAL_SOCKETS
#include "control_stub.h"

#define PATTERN_N 200000u
static uint8_t pattern_byte(uint32_t i) { return (uint8_t)((i * 2654435761u) >> 24); }

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 6) { fprintf(stderr, "usage: test_control_net CTL SERIAL TOKEN SECONDS [CTL2]\n"); return 2; }
    lock_init();
    stub_machine(0);
    stub_guest_reads = 1;
    const char *msg = "NET TEST";
    for (int i = 0; msg[i]; i++) wr16(0xB8000 + 2 * (uint32_t)i, (uint16_t)(0x0700 | (uint8_t)msg[i]));

    char opt[300], err[200];
    int digits = strspn(argv[1], "0123456789") == strlen(argv[1]);
    if (digits) snprintf(opt, sizeof opt, "127.0.0.1:%s,token=%s", argv[1], argv[3]);
    else snprintf(opt, sizeof opt, "%s", argv[1]);
    if (!ctl_parse_opt(opt, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 2; }
    if (argc == 6 && !ctl_parse_opt(argv[5], err, sizeof err)) { fprintf(stderr, "%s\n", err); return 2; }
    digits = strspn(argv[2], "0123456789") == strlen(argv[2]);
    if (digits) snprintf(opt, sizeof opt, "tcp:%s", argv[2]);
    else snprintf(opt, sizeof opt, "%s", argv[2]);
    if (!stcp_parse_opt(opt)) { fprintf(stderr, "bad serial option %s\n", opt); return 2; }
    ctl_start();
    stcp_start();
    printf("ready\n");
    fflush(stdout);

    uint64_t end = (uint64_t)atoi(argv[4]) * 1000;
    uint32_t sent = 0;
    unsigned long busy = 0;
    char rx[64];
    size_t rx_n = 0;
    for (uint64_t ms = 0; ms < end; ) {
        int did = 0;
        LOCK();
        if (ATOM_XCHG(&g_reset, 0)) {                            /* "reset": come back in a 64x48 framebuffer mode */
            bus_out(0x1CE, 2, 1); bus_out(0x1CF, 2, 64);
            bus_out(0x1CE, 2, 2); bus_out(0x1CF, 2, 48);
            bus_out(0x1CE, 2, 3); bus_out(0x1CF, 2, 32);
            bus_out(0x1CE, 2, 4); bus_out(0x1CF, 2, DISPI_ENABLED | DISPI_LFB);
            for (uint32_t i = 0; i < 64 * 48; i++) { uint32_t c = 0x00FF8000u; memcpy(vga.fb + 4 * i, &c, 4); }
        }
        /* once the client is there (without one, only the newest 64 KB are kept) */
        if (sent < PATTERN_N && stcp.client) {
            if (bus_in(0x3FD, 1) & 0x20)                         /* THRE: a FIFO's worth */
                for (int f = 0; f < 16 && sent < PATTERN_N; f++, did = 1) bus_out(0x3F8, 1, pattern_byte(sent++));
            else busy++;                                         /* the line holds the guest back */
        }
        while (bus_in(0x3FD, 1) & 1) {                          /* DR */
            uint8_t c = (uint8_t)bus_in(0x3F8, 1);
            did = 1;
            if (rx_n < sizeof rx - 1) rx[rx_n++] = (char)c;
            rx[rx_n] = 0;
        }
        UNLOCK();
        if (sent == PATTERN_N && strstr(rx, "bye\n")) {
            printf("serial: sent %u bytes, %u dropped, transmitter busy %lu times; bye received\n", sent, stcp.dropped, busy);
            /* nothing dropped is the point; a fast reader (Wine 9's pipes) may
             * never have held the transmitter back, so busy is only reported */
            return stcp.dropped ? 1 : 0;
        }
        if (!did) { sleep_1ms(); ms++; }
    }
    printf("timeout: sent %u of %u bytes, received \"%s\"\n", sent, PATTERN_N, rx);
    return 1;
}
