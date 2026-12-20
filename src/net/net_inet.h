/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_inet.h - internal networks between VMs (0.4):
 *
 *   -net internal=NAME[,model=virtio|e1000e][,capture=FILE[,capture-max=MB]]
 *   -nic internal=NAME...        vm.cfg: net = internal=NAME
 *
 * The card's cable goes to a virtual switch NAME that every vslop of THIS
 * USER on this computer with a card on NAME shares: the guests reach each
 * other, and nothing else - no NAT, no DHCP, no DNS, no host, no internet.
 * Guests use static addresses (docs/USAGE.md suggests 192.168.200.0/24) or
 * run their own DHCP server on the network. Each card's MAC is its own:
 * 52:54:00 and three bytes from the VM's -uuid (so it stays the same over
 * starts), or random for each start when there is no -uuid.
 *
 * Transport (no administrator rights, no driver, the same on Windows and
 * Linux): every member - one card of one vslop - has a UDP socket on
 * 127.0.0.1 (a port the system picks) and a member file in the network's
 * folder, which is this user's alone:
 *   Linux   $XDG_RUNTIME_DIR/vslop-net/NAME (else /tmp/vslop-UID/...),
 *           each folder 0700 and this user's, checked (no link);
 *   Windows %LOCALAPPDATA%\vslop\net\NAME, its access list SYSTEM,
 *           Administrators and this user (win_acl.h), no reparse point.
 * The file holds the member's port and a random 256-bit key (format:
 * net_inet_proto.h). Frames travel sealed (ChaCha20-Poly1305, RFC 8439,
 * under the sender's key, net_seal.h): whoever cannot read the folder - another
 * user, another computer - can neither read the frames nor make one that
 * is accepted.
 *
 * Membership. At start (before the sandbox): bind the socket, write our
 * file, then read the others' (so of two members starting together the
 * later one sees the earlier). A file whose port can be bound again
 * belongs to a vslop that is gone: removed. Then once a second each
 * member sends every peer it knows a hello sealed under that peer's key,
 * holding its own id and key: the peer learns (or re-learns) it from
 * that alone, with no file read at run time. A peer is live while hellos
 * or frames come from it, at most INET_LIVE_NS apart; frames go only to
 * live peers; a peer silent for INET_FORGET_NS is forgotten (a paused VM
 * comes back with its next hello). At exit the member's file is removed
 * (a crash leaves it: the next start removes it, see above).
 *
 * Switch: learning, as a hardware one - a frame to a MAC address learnt
 * from a live peer goes to that peer only, anything else (broadcast,
 * multicast, unknown) to every live peer. A frame is sealed once and sent
 * to each target.
 *
 * Who attacks it, and the limits (CODING.md 2.3-2.5; SECURITY.md
 * "Internal networks"):
 *  - the guest: every frame it sends, at its pace. 14-INET_FRAME_MAX bytes
 *    (else dropped, counted), at most INET_PEERS_MAX sends per frame; the
 *    card's transmit budgets bound the frames per doorbell.
 *  - another guest on the network: frames it sends reach this guest as on
 *    a LAN; vslop reads only the two MAC addresses.
 *  - other local processes and users, and the network: a datagram not from
 *    127.0.0.1, not from a known member's port, or whose tag is wrong is
 *    dropped and counted before anything else is read; a frame whose
 *    sequence is not above the last one taken from that peer too. At most
 *    INET_RX_BUDGET datagrams per poll; when the guest's receive ring is
 *    full they wait in the socket (one pass a second still reads and drops
 *    frames, so hellos keep the membership). A full socket on sending:
 *    dropped and counted, never waited for. At most INET_PEERS_MAX other
 *    members: a 17th is refused at its start, and hellos beyond the table
 *    are dropped.
 *  - the member files: this user's folder only; parsed strictly
 *    (net_inet_proto.h), at most INET_FILE_MAX bytes read each.
 * The members trust each other: each is a vslop of this user.
 *
 * Threads: everything runs on a vCPU thread with the device lock held,
 * the card selected (net_select()): inet_tx() from the card's transmit,
 * inet_poll() from net_poll(), inet_reset() from the card's reset and a
 * snapshot's load. inet_stat() takes the lock itself (control thread);
 * inet_active() (the platform's timer thread) reads one int per card.
 * inet_start() runs at start-up, before any vCPU; the exit hook at exit.
 */
#ifndef VSLOP_NET_NET_INET_H
#define VSLOP_NET_NET_INET_H
#include "core/base.h"
#include "net/net_inet_proto.h"

#define INET_PEERS_MAX  15u              /* other members: 16 in all */
#define INET_RX_BUDGET  256u             /* datagrams read per card per poll */
#ifndef INET_HELLO_NS                    /* tests make these shorter */
#define INET_HELLO_NS   1000000000ull    /* hellos once a second */
#endif
#ifndef INET_LIVE_NS
#define INET_LIVE_NS    5000000000ull
#endif
#ifndef INET_FORGET_NS
#define INET_FORGET_NS  60000000000ull
#endif

/* The platform's part (src/host/host_posix.c, host_win.c), set before
 * inet_start(); NULL: internal networks are not in this build. */
typedef struct {
    /* NAME's folder (inet_name_ok() names only), made if missing and
     * checked to be this user's alone; into out. 1 = ok, else err. */
    int (*dir)(const char *name, char *out, size_t outn, char *err, size_t errn);
    /* A UDP socket on 127.0.0.1:port (0: any free port), non-blocking,
     * not shareable with another socket; *got its port. -1 = cannot. */
    intptr_t (*bind_lo)(uint16_t port, uint16_t *got);
    int (*remove)(const char *path);     /* 1 = gone */
    int (*private_file)(const char *path);   /* host_file_private(): this user only; 1 = done */
} InetHost;
extern const InetHost *inet_host;
extern const InetHost host_inet;         /* the platform's */

/* -net/-nic (net_user.c): card's network name (n bytes, checked here), or
 * NULL: the card is not on an internal network. 1 = ok, else err. */
int  inet_set(int card, const char *name, size_t n, char *err, size_t errn);
int  inet_on(int card);
/* The card's MAC address (see the top); net_card_mac() asks for it. */
void inet_card_mac(int card, uint8_t mac[6]);
/* Platform, at start before the sandbox: join every internal card's
 * network. 1 = ok (or none); 0 = vslop must not start (err says why). */
int  inet_start(char *err, size_t errn);
/* Platform, at exit (Linux: also an atexit handler): the member files. */
void inet_exit(void);
/* Lock held, the card selected (net_select()): */
void inet_tx(int card, const uint8_t *f, uint32_t n);   /* a frame from the guest */
void inet_poll(int card);                               /* datagrams in, hellos out */
void inet_reset(int card);                              /* forget the learnt MACs */
int  inet_active(void);   /* a card with a live peer: the platform polls often (no lock needed) */
/* One line per internal card for `stat` ("" = none). Takes the lock. */
void inet_stat(char *out, size_t n);

#endif /* VSLOP_NET_NET_INET_H */
