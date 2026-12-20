/* SPDX-License-Identifier: GPL-3.0-or-later */
/* stub_host_net6.h - the IPv6 part of the host socket contract (core/base.h)
 * for test stubs that carry no IPv6: every call says "no IPv6 here".
 * host_addr6_check() is in src/host/host_posix.c for tests linking it;
 * define STUB_ADDR6_CHECK to get a stub of it too. */
#ifndef VSLOP_TESTS_STUB_HOST_NET6_H
#define VSLOP_TESTS_STUB_HOST_NET6_H
intptr_t host_tcp_connect6(const uint8_t ip[16], uint16_t port) { (void)ip; (void)port; return -1; }
intptr_t host_udp_open6(void) { return -1; }
int host_sock_sendto6(intptr_t s, const void *p, int n, const uint8_t ip[16], uint16_t port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
int host_sock_recvfrom6(intptr_t s, void *p, int n, uint8_t ip[16], uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
#ifdef STUB_ADDR6_CHECK
int host_addr6_check(const uint8_t ip[16]) { (void)ip; return NH6_NOROUTE; }
#endif
#endif
