/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_inet_proto.h - the internal network's formats and switch table
 * (net_inet.h is the network itself): the member file, the sealed
 * datagram, the network's name, and the table of which peer has which
 * MAC address. No host calls, no state of its own, no locks: the caller
 * owns everything passed in. The fuzz target `inet` drives the parsers.
 *
 * Member file: NAME's folder holds one per member, `<32 hex digits>.member`
 * (the member's random id), exactly
 *
 *   vslop-internal-network 1\n
 *   port N\n            (1024-65535: its UDP port on 127.0.0.1)
 *   key <64 hex>\n      (its 256-bit key, lower case)
 *
 * and nothing else (at most INET_FILE_MAX bytes). Who attacks it: anything
 * that can write in the folder, which is this user's alone (net_inet.h);
 * still parsed strictly: one wrong byte refuses the file.
 *
 * Datagram (UDP payload, 127.0.0.1 to 127.0.0.1):
 *
 *   0   4  "VSI1"
 *   4   1  type: 1 hello, 2 frame
 *   5   3  zero
 *   8   8  sequence (big-endian): a frame's counter, a hello's random nonce
 *   16  n  ciphertext (ChaCha20)
 *   16+n 8 tag: SipHash-2-4 of bytes 0 .. 16+n (little-endian)
 *
 * Keys. Each member has a random 256-bit key K (in its file); its MAC key
 * is the first 16 bytes of ChaCha20(K, nonce ff*12, block 0). A frame is
 * sealed under the sender's own K, nonce 00000000 || sequence, the
 * sequence counting up from 1 for every frame the member sends (K is new
 * every start, so a nonce is never used twice under one key). A hello is
 * sealed under the RECEIVER's K, nonce ffffffff || random sequence, and
 * holds the sender's id and K: proof that the sender can read the folder
 * (it knows the receiver's key), and how the receiver learns the sender.
 * The two nonce spaces of one key never meet (first word 0 or ~0).
 * Opening checks the tag (constant time) before anything is decrypted.
 *
 * MAC table: at most INET_MACS entries (source MAC -> peer), each
 * forgotten INET_MAC_AGE_NS after it was last seen, the oldest replaced
 * when full. Only unicast source addresses are learnt.
 */
#ifndef VSLOP_NET_NET_INET_PROTO_H
#define VSLOP_NET_NET_INET_PROTO_H
#include <stddef.h>
#include <stdint.h>

#define INET_NAME_MAX    32u      /* a network's name, characters */
#define INET_FILE_MAX    256u     /* a member file's bytes */
#define INET_ID          16u      /* a member's id, bytes (32 hex digits in its file's name) */
#define INET_HDR         16u
#define INET_TAG         8u
#define INET_FRAME_MIN   14u      /* an Ethernet header */
#define INET_FRAME_MAX   9018u    /* a jumbo frame with a VLAN tag */
#define INET_HELLO       (INET_ID + 32u)
#define INET_DGRAM_MAX   (INET_HDR + INET_FRAME_MAX + INET_TAG)
#define INET_MACS        64u
#define INET_MAC_AGE_NS  300000000000ull   /* 5 minutes, as a switch's default */
enum { INET_T_HELLO = 1, INET_T_FRAME = 2 };

typedef struct { uint8_t key[32], mac[16]; } InetKey;
/* key's MAC key into k (k->key = key) */
void inet_key_set(InetKey *k, const uint8_t key[32]);

/* A network's name: 1-INET_NAME_MAX of A-Z a-z 0-9 - _ . (not starting with
 * '.'): it becomes a folder's name. n = its length. 1 = ok. */
int inet_name_ok(const char *s, size_t n);
/* A member file's name: 32 lower-case hex digits + ".member"; 1 = ok and
 * id = those 16 bytes. */
int inet_file_name(const char *s, uint8_t id[INET_ID]);
/* The member file's bytes for port and key; returns its length (< outn) or 0. */
size_t inet_member_format(char *out, size_t outn, uint16_t port, const uint8_t key[32]);
/* Parse a member file (n bytes): 1 = ok. */
int inet_member_parse(const char *buf, size_t n, uint16_t *port, uint8_t key[32]);

/* Seal pt[0..n) into out (INET_HDR + n + INET_TAG bytes, outn at least
 * that): a frame (n INET_FRAME_MIN..INET_FRAME_MAX) under the sender's own
 * key and sequence, or a hello (n = INET_HELLO) under the receiver's key
 * and a random sequence. Returns the datagram's length, 0 = refused. */
size_t inet_seal(uint8_t *out, size_t outn, int type, uint64_t seq, const InetKey *k, const uint8_t *pt, size_t n);
/* The datagram's type (INET_T_*), 0 = not one of ours (magic, zeros,
 * length). Nothing authenticated yet. */
int inet_peek(const uint8_t *d, size_t n);
/* Open d[0..n) under k: the plaintext into pt (ptn at least n - INET_HDR
 * - INET_TAG), *seq its sequence; returns the plaintext's length, -1 =
 * refused (not ours, wrong length for its type, or the tag is wrong:
 * then pt is untouched). */
int inet_open(const uint8_t *d, size_t n, const InetKey *k, uint8_t *pt, size_t ptn, uint64_t *seq);

/* ------------------------------------------------- the MAC table */
typedef struct { uint8_t mac[6]; uint8_t used; uint8_t peer; uint64_t t; } InetMacEnt;
typedef struct { InetMacEnt e[INET_MACS]; } InetMacTab;
void inet_mac_learn(InetMacTab *t, const uint8_t mac[6], unsigned peer, uint64_t now);
/* The peer that has mac, -1 = unknown (or too old, or multicast) */
int  inet_mac_find(InetMacTab *t, const uint8_t mac[6], uint64_t now);
/* Forget every address of peer (it left); peer -1: all. */
void inet_mac_forget(InetMacTab *t, int peer);
unsigned inet_mac_count(const InetMacTab *t, uint64_t now);

#endif /* VSLOP_NET_NET_INET_PROTO_H */
