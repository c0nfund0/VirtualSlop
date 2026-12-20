/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_pcap.h - packet capture of a network card: every Ethernet frame the
 * guest sends to the NAT and every frame the NAT hands to the guest, into
 * a pcap file (the classic format: link type Ethernet, microsecond time
 * stamps) that Wireshark and tcpdump read. Asked for with
 *
 *   -net user,capture=FILE[,capture-max=MB]     (-nic too; vm.cfg's net lines)
 *
 * and while the VM runs with the control port's `capture start [CARD]
 * [NAME] | stop [CARD]`. Frames as the card and the NAT exchange them: a
 * virtio-net card's 64 KB TCP segments (TSO) appear whole, with their TCP
 * checksum not filled in (Wireshark: "checksum offloaded").
 *
 * The file. FILE (the command line, vm.cfg) is the owner's: made new
 * (O_CREAT|O_EXCL, 0600; Windows: CREATE_NEW, this user only), or, when
 * it exists, a regular file of this user's with one link is emptied and
 * reused; a link, a folder, a device or another user's file is refused
 * (net_cap_create, the platform's). The control port's NAME is a bare
 * file name in the capture folder (core/capture.h, the screenshots' rule:
 * a client never names another place), and never overwrites a file.
 *
 * Bounds (CODING.md 2.5). The file stops growing at capture-max MB
 * (1-1048576, default 1024): the frame that would pass it ends the
 * capture, with one log line. The vCPU never waits for the disk: frames go
 * into a queue of NCAP_QUEUE bytes per card, a writer thread (one per
 * capture) writes them out; when the queue is full a frame is dropped and
 * counted. `stat` shows frames and bytes captured and dropped. A failed
 * write ends the capture (one log line). At exit what is queued is still
 * written (an atexit handler, the device lock held).
 *
 * Threads: ncap_frame() runs on a vCPU thread with the device lock held;
 * the writer takes its next piece of the queue with the lock held and
 * writes it with no lock; start and stop (control thread) take the lock.
 * Every field of a card's NetCap is read and written with the lock held,
 * except the file, which only its writer uses once started, and `writing`
 * (atomic: the writer is in a write now).
 */
#ifndef VSLOP_NET_NET_PCAP_H
#define VSLOP_NET_NET_PCAP_H
#include "core/base.h"

#define NCAP_QUEUE      (4u << 20)   /* bytes queued per card at most */
#define NCAP_CHUNK      (64u << 10)  /* the writer's piece */
#define NCAP_SNAP       262144u      /* longest frame kept whole (a 64 KB TSO frame fits) */
#define NCAP_MB_DEFAULT 1024u
#define NCAP_MB_MAX     1048576u

/* The platform's safe create (src/host/host_posix.c, host_win.c), set
 * before net_cap_start(): FILE as above; *epoch_us: the time now since
 * 1970 in microseconds. 1 = ok; else err says why. NULL: captures cannot
 * start ("not in this build"). */
extern int (*net_cap_create)(const char *path, int reuse, HostFile *f, uint64_t *epoch_us, char *err, size_t errn);
/* ... which is this, in src/host/host_posix.c and host_win.c */
int host_capture_create(const char *path, int reuse, HostFile *f, uint64_t *epoch_us, char *err, size_t errn);

/* The options (-net/-nic: net_user.c): the card's capture file, NULL for
 * none; max_mb 1..NCAP_MB_MAX. */
void ncap_set(int card, const char *path, uint32_t max_mb);
/* Platform, at start before the sandbox: the files of the options. 1 =
 * ok; 0 = one could not be made (err; vslop stops: the owner asked). */
int  net_cap_start(char *err, size_t errn);
/* The selected card's frame (net_select()), lock held. */
void ncap_frame(const uint8_t *f, uint32_t n);
/* The control port (no lock held): card -1 = card 0; name "" = a new
 * timestamped name. 1 = ok; msg says what was done or why not. */
int  ncap_start(int card, const char *name, char *msg, size_t n);
int  ncap_stop(int card, char *msg, size_t n);
/* One line per card capturing or captured, for `stat` ("" = none). */
void ncap_stat(char *out, size_t n);

#endif /* VSLOP_NET_NET_PCAP_H */
