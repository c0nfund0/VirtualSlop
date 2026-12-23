/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_rate.h - bandwidth limits per network card (0.6):
 *
 *   -net user,rate=10M          10 megabits a second each way
 *   -nic ...,rate-in=2M         to the guest only
 *   -nic ...,rate-out=500k      from the guest only
 *
 * (vm.cfg's net lines take the same; every backend: the NAT, internal=,
 * bridge=.) A rate is bits a second, a number with k, M or G (powers of
 * 1000), NR_RATE_MIN to NR_RATE_MAX; rate= sets both directions, a
 * rate-in=/rate-out= after or before it sets its own.
 *
 * Where: between the card and its backend, in net_user.c's three entry
 * points: net_backend_tx() (out: a frame from the card), net_card_receive()
 * and net_card_room() (in: frames for the card). Each limited direction
 * has a token bucket in bytes: credit grows at the rate, up to a burst of
 * NR_BURST_NS worth (at least NR_BURST_MIN bytes); a frame may go while
 * the credit is not negative, and takes its length off - a 64 KB TSO frame
 * leaves the bucket in debt, and the next one waits until the debt is
 * paid. So the average is the rate exactly, whatever the frame sizes.
 *
 * A frame that may not go yet waits in the direction's queue, in order,
 * and goes from net_poll() once the credit allows (and, to the guest, the
 * card has room): frames are delayed, not dropped. The queue holds at
 * most NR_QUEUE_FRAMES frames and nr_queue_bytes() bytes (a fifth of a
 * second at the rate, between NR_QUEUE_MIN and NR_QUEUE_MAX); a frame that
 * does not fit is dropped and counted (the guest's TCP sends it again).
 * To the guest the NAT also stops reading host sockets while the bucket is
 * in debt or frames wait (net_card_room() says no), and a TCP segment the
 * queue refuses counts as not sent: the NAT's TCP slows down instead of
 * losing data. Two cards are limited independently: each has its own
 * buckets and queues. Queued frames are not part of a snapshot (they are
 * dropped on a reset or a load, as a cable would drop them).
 *
 * Memory: a queue's buffer is allocated the first time a frame has to
 * wait (nothing for a card without a limit) and kept; at most
 * 2 * NET_CARDS * NR_QUEUE_MAX bytes in all.
 *
 * Who attacks it: the guest (frames out at any pace and size: each is
 * 14..NR_FRAME_MAX bytes or dropped, the queue is bounded) and the
 * backend's peers (frames in: the same bounds). The option is the
 * owner's. Everything runs with the device lock held, the card selected
 * (net_select()); nr_active() is read by the platform's timer thread
 * without it (one int per direction; a stale value moves one poll).
 */
#ifndef VSLOP_NET_NET_RATE_H
#define VSLOP_NET_NET_RATE_H
#include <stddef.h>
#include <stdint.h>

#define NR_RATE_MIN   64000ull            /* bits a second: 64k */
#define NR_RATE_MAX   100000000000ull     /* 100G */
#define NR_FRAME_MAX  (65536u + 256u)     /* the cards' longest (a TSO frame) */
#define NR_BURST_NS   20000000ull         /* the bucket holds 20 ms of credit... */
#define NR_BURST_MIN  16384u              /* ...but at least this many bytes */
#define NR_QUEUE_FRAMES 2048u
#define NR_QUEUE_MIN  (2u * (NR_FRAME_MAX + 8u))   /* two longest frames */
#define NR_QUEUE_MAX  (4u << 20)

enum { NR_IN, NR_OUT };

/* A token bucket in bytes (the pure part, for tests). */
typedef struct {
    uint64_t bps;        /* bytes a second; 0 = no limit */
    uint64_t burst;      /* most credit kept */
    int64_t credit;      /* below 0: in debt */
    uint64_t t;          /* time of the last refill (ns) */
    uint64_t rem;        /* refill remainder, in byte-nanoseconds (< 1e9) */
} NrBucket;
void nr_bucket_init(NrBucket *b, uint64_t bits_per_s, uint64_t now);
void nr_bucket_refill(NrBucket *b, uint64_t now);
int  nr_bucket_ready(NrBucket *b, uint64_t now);   /* refill; 1 = credit >= 0 */
void nr_bucket_spend(NrBucket *b, uint32_t n);
uint64_t nr_bucket_wait_ns(const NrBucket *b);    /* until credit >= 0 (0: now) */

/* A bounded queue of frames (the pure part, for tests). gso: virtio-net's
 * MSS for a frame to the guest (vnet_rx_gso), kept with it. */
typedef struct {
    uint8_t *p; uint32_t cap;        /* byte ring; allocated at the first push */
    uint32_t limit;                  /* most bytes (records included) */
    uint32_t head, used, frames;
} NrQueue;
int  nr_queue_push(NrQueue *q, const uint8_t *f, uint32_t n, uint16_t gso);   /* 1 = kept */
uint32_t nr_queue_peek(const NrQueue *q, uint8_t *out, uint16_t *gso);       /* the oldest's length (0: empty) */
void nr_queue_pop(NrQueue *q);
void nr_queue_clear(NrQueue *q);
uint32_t nr_queue_bytes(uint64_t bits_per_s);

/* The options. rate=, rate-in=, rate-out= of a -net/-nic value (p, n bytes,
 * one option): 1 = one of them, into *in or *out; 0 = not one; -1 = wrong (err). */
int  nr_parse_opt(const char *p, size_t n, uint64_t *in, uint64_t *out, char *err, size_t errn);
/* "10M"-style text of a rate, for messages and the manager */
void nr_format(uint64_t bits_per_s, char *out, size_t n);
void nr_set(int card, uint64_t in_bps, uint64_t out_bps);   /* 0 = no limit (bits a second) */
uint64_t nr_get(int card, int dir);

/* The card's side, lock held, the card selected. */
int  nr_limited(int card, int dir);
/* A frame in direction dir: NR_PASS (send it now, its credit spent),
 * NR_QUEUED (kept, sent later) or NR_DROPPED (the queue is full or the
 * frame too long; counted). */
enum { NR_PASS, NR_QUEUED, NR_DROPPED };
int  nr_admit(int card, int dir, const uint8_t *f, uint32_t n, uint16_t gso);
/* Nothing queued and the credit not negative: a frame now would pass. */
int  nr_clear(int card, int dir);
/* The oldest queued frame, if its credit is there: its length into out
 * (NR_FRAME_MAX bytes) and gso; 0 = none may go. nr_take() sends it
 * (spends the credit and drops it from the queue). */
uint32_t nr_next(int card, int dir, uint8_t *out, uint16_t *gso);
void nr_take(int card, int dir, uint32_t n);
void nr_refund(int card, int dir, uint32_t n);   /* a passed frame the card did not take */
void nr_reset(int card);                         /* queues emptied, buckets full */
int  nr_active(void);                            /* frames wait somewhere */
/* One line for `stat` ("" = no card has a limit). */
void nr_stat(char *out, size_t n);

#endif /* VSLOP_NET_NET_RATE_H */
