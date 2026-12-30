/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * agent_hvsock_win.c - the guest agent's channel with -engine hcs
 * (hcs_win.h, docs/GUEST_AGENT.md "Transports"): vslop listens on the
 * Hyper-V socket service port HCS_PORT_AGENT (the create document's
 * ServiceTable, core/hcs_doc.c), bound to the one VM's id, so only that
 * VM can connect - no other VM and no network. vslop-agent in the guest
 * connects to it when it has no virtio-serial port (Windows: AF_HYPERV to
 * the parent partition; Linux: AF_VSOCK to CID 2).
 *
 * The connection runs ctl/agent.c through ctl/agent_stream.c, with every
 * bound and parser the port has. One connection at a time: the next is
 * accepted only when the one before ended, and at most one every
 * AH_RECONNECT_MS, so a guest connecting in a loop costs little.
 *
 * Threads: the accept thread here serves the connection (agent_stream.c);
 * start and stop on hcs_run()'s thread.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include "host/hcs_win.h"
#include "core/base.h"
#include "core/hcs_doc.h"
#include "ctl/agent_proto.h"
#include "ctl/agent_stream.h"
#include "ctl/control.h"

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")
#endif

/* Hyper-V sockets (hvsocket.h, not in every SDK): as hcs_fast_win.c */
#define AH_AF_HYPERV 34
#define AH_HV_PROTOCOL_RAW 1
typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} AhSockaddrHv;
#define AH_RECONNECT_MS 250u
/* one port number for host and guest (a negative array size stops the build: MSVC has no _Static_assert) */
typedef char ah_port_is_the_guests[HCS_PORT_AGENT == AGP_HVSOCK_PORT ? 1 : -1];

static struct {
    SOCKET ls;
    HANDLE thread;
    volatile atom_t stop;
} ah = { INVALID_SOCKET, NULL, 0 };

static int ah_recv(void *ctx, uint8_t *p, uint32_t n)
{
    SOCKET s = *(SOCKET *)ctx;
    int k = recv(s, (char *)p, n > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)n, 0);
    if (k >= 0) return k;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -1 : -2;
}
static int ah_send(void *ctx, const uint8_t *p, uint32_t n)
{
    SOCKET s = *(SOCKET *)ctx;
    int k = send(s, (const char *)p, n > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)n, 0);
    if (k >= 0) return k;
    return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
}
static int ah_wait(void *ctx, int want, uint32_t ms)
{
    SOCKET s = *(SOCKET *)ctx;
    fd_set r, w, e;
    FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&e);
    if (want & AGS_READ) FD_SET(s, &r);
    if (want & AGS_WRITE) FD_SET(s, &w);
    FD_SET(s, &e);
    struct timeval tv = { (long)(ms / 1000), (long)(ms % 1000) * 1000 };
    int k = select(0, &r, &w, &e, &tv);
    if (k < 0) return -1;
    int got = 0;
    if (FD_ISSET(s, &r) || FD_ISSET(s, &e)) got |= AGS_READ;   /* an error shows in the read that follows */
    if (FD_ISSET(s, &w)) got |= AGS_WRITE;
    return got;
}

static DWORD WINAPI ah_thread(void *arg)
{
    (void)arg;
    while (!ATOM_LOAD(&ah.stop)) {
        SOCKET c = accept(ah.ls, NULL, NULL);
        if (c == INVALID_SOCKET) {
            if (ATOM_LOAD(&ah.stop)) break;    /* agent_hvsock_stop() closed the listener */
            Sleep(AH_RECONNECT_MS);
            continue;
        }
        u_long nb = 1;
        if (ioctlsocket(c, FIONBIO, &nb) == 0) {
            AgentStream st = { &c, ah_recv, ah_send, ah_wait };
            /* in console.log (the HELLO line is the agent's own, "vslop: agent: guest agent connected"); a
             * guest that keeps reconnecting is said 20 times, then only in the debug log */
            static int said;
            int say = said++ < 20;
            if (say) vlog(LOG_NOTE, "-engine hcs: guest agent: the guest connected on its Hyper-V socket");
            else log_debug("agent", "agent: the guest connected on its Hyper-V socket");
            int why = agent_stream_serve(&st, &ah.stop);
            int err = WSAGetLastError();
            char how[80];
            if (why == 0) snprintf(how, sizeof how, "the guest closed it");
            else if (why > 0) snprintf(how, sizeof how, "vslop stops");
            else snprintf(how, sizeof how, "error %d%s", err, err == WSAECONNRESET ? ", reset by the guest" : "");
            if (say) vlog(LOG_NOTE, "-engine hcs: guest agent: the Hyper-V socket connection ended (%s)", how);
            else log_debug("agent", "agent: the Hyper-V socket connection ended (%s)", how);
        } else vlog(LOG_WARN, "-engine hcs: guest agent: a connection could not be set up (error %d)", WSAGetLastError());
        closesocket(c);
        Sleep(AH_RECONNECT_MS);
    }
    return 0;
}

int agent_hvsock_start(const wchar_t *vm_id)
{
    wchar_t braced[48];
    GUID vm;
    _snwprintf(braced, 47, L"{%ls}", vm_id);
    braced[47] = 0;
    if (FAILED(CLSIDFromString(braced, &vm))) return 0;
    if (!agent_setup_on(&agent_stream_transport)) return 0;   /* -agent off */
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) return 0;
    SOCKET s = socket(AH_AF_HYPERV, SOCK_STREAM, AH_HV_PROTOCOL_RAW);
    AhSockaddrHv a;
    memset(&a, 0, sizeof a);
    a.Family = AH_AF_HYPERV;
    a.VmId = vm;   /* only this VM can connect */
    a.ServiceId.Data1 = HCS_PORT_AGENT;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const uint8_t d4[8] = { 0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3 };
    memcpy(a.ServiceId.Data4, d4, 8);
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1)) {
        vlog(LOG_WARN, "-engine hcs: the guest agent cannot listen on its Hyper-V socket (error %d): no clipboard, "
                       "files, guest IP or clock setting through it", WSAGetLastError());
        if (s != INVALID_SOCKET) closesocket(s);
        return 0;
    }
    ah.ls = s;
    vlog(LOG_NOTE, "-engine hcs: guest agent: listening on its Hyper-V socket (service %08x-facb-11e6-bd58-64006a7986d3, this VM only); "
         "waiting for the guest tools", (unsigned)HCS_PORT_AGENT);
    ATOM_XCHG(&ah.stop, 0);
    ah.thread = CreateThread(NULL, 0, ah_thread, NULL, 0, NULL);
    if (!ah.thread) {
        closesocket(s);
        ah.ls = INVALID_SOCKET;
        return 0;
    }
    ctl_engine_agent = 1;   /* the control port's agent, clipboard and drop */
    return 1;
}

void agent_hvsock_stop(void)
{
    if (!ah.thread) return;
    ctl_engine_agent = 0;
    ATOM_XCHG(&ah.stop, 1);
    closesocket(ah.ls);     /* accept() returns; a connection being served sees stop within AGS_POLL_MS */
    ah.ls = INVALID_SOCKET;
    WaitForSingleObject(ah.thread, 3000);
    CloseHandle(ah.thread);
    ah.thread = NULL;
}
