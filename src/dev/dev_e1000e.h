/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_e1000e.h - network card: Intel 82574L gigabit Ethernet ("e1000e").
 *
 * Included by vslop_core.h when built; present in the machine only with
 * `-net user`. PCI function 00:04.0, 8086:10D3, class 0200h (Ethernet), the
 * card Linux (e1000e) and Windows drive with built-in drivers. Written from
 * the 82574 datasheet's register descriptions and checked against what the
 * Linux driver does with them; no code from other emulators.
 *
 *   BAR0  memory, 128 KB: the registers
 *   BAR2  I/O, 32 ports: IOADDR (+0) selects a register, IODATA (+4) reads
 *         or writes it
 *   interrupt: MSI (capability at D0h), else INTx pin A. No MSI-X: a driver
 *   that asks for it (Linux does) falls back to MSI.
 *
 * What is modelled:
 *  - EEPROM (64 words, read through EERD) holding the MAC address and a valid
 *    checksum; RAL0/RAH0 loaded from it at reset, as the hardware's auto-read.
 *  - PHY (BM, id 0141:0CB1) through MDIC, link up at 1000 Mb/s full
 *    duplex, autonegotiation complete; STATUS says the same. With the cable
 *    out (net_link.h, 0.7.0) STATUS.LU and the PHY's link bits are clear
 *    and LSC is raised at each change; frames are dropped both ways.
 *  - Interrupt causes ICR/ICS/IMS/IMC with auto-mask (CTRL_EXT.IAME + IAM)
 *    and clear-on-read. Throttling and delay registers are stored and
 *    ignored: every interrupt is immediate.
 *  - Receive queue 0: legacy or extended descriptors (RFCTL.EXTEN), buffer
 *    size from RCTL, a frame may span descriptors, CRC appended unless
 *    RCTL.SECRC, RXT0/RXDMT0/RXO causes. Packet-split descriptors are not
 *    implemented (Linux only uses them with jumbo frames).
 *    Receive queue 1 (RSS) is not implemented: every frame arrives on queue
 *    0, which a driver with RSS on accepts.
 *  - Transmit queues 0 and 1 (registers 100h apart, each with its own
 *    context and packet being gathered): Windows' driver with RSS on puts
 *    each flow on one of the two, so ignoring queue 1 silently lost about
 *    a third of its connections and DNS queries. Both:
 *    legacy descriptors (with their checksum insert) and
 *    extended context + data descriptors: IP and TCP/UDP checksum offload
 *    and TCP segmentation (TSO, IPv4 and IPv6); VLAN tag insertion. IPv4
 *    TCP TSO packets go to the NAT whole (net_backend_whole_tso()).
 *  - Statistics registers read as 0. Everything else is plain storage.
 *  - Per TDT/TCTL write at most E1K_TX_DESC_MAX descriptors and
 *    E1K_TX_WORK_MAX bytes of work (SEC-006); the rest of the ring is
 *    walked from e1k_poll() (net_poll()), in order, from TDH.
 *
 * The other end of the cable is a backend (net_user.h): frames the guest
 * sends go to net_backend_tx(), and net_backend_flush() follows each batch
 * (one pass over the transmit ring); the backend delivers frames with
 * e1k_receive(), which refuses them (returns 0) while the guest has no
 * receive buffers free, so the backend can hold them back.
 */
#ifndef VSLOP_DEV_DEV_E1000E_H
#define VSLOP_DEV_DEV_E1000E_H
#include "core/base.h"
#include "dev/dev_pci.h"
#include "core/snap_fmt.h"

#define E1K_MMIO_SIZE 0x20000u

/* register offsets (bytes) */
enum {
    E1K_CTRL = 0x0000, E1K_STATUS = 0x0008, E1K_EECD = 0x0010, E1K_EERD = 0x0014, E1K_CTRL_EXT = 0x0018,
    E1K_MDIC = 0x0020, E1K_ICR = 0x00C0, E1K_ITR = 0x00C4, E1K_ICS = 0x00C8, E1K_IMS = 0x00D0,
    E1K_IMC = 0x00D8, E1K_IAM = 0x00E0, E1K_RCTL = 0x0100, E1K_TCTL = 0x0400, E1K_EXTCNF_CTRL = 0x0F00,
    E1K_PBA = 0x1000, E1K_EEMNGCTL = 0x1010, E1K_RDBAL = 0x2800, E1K_RDBAH = 0x2804, E1K_RDLEN = 0x2808,
    E1K_RDH = 0x2810, E1K_RDT = 0x2818, E1K_TDBAL = 0x3800, E1K_TDBAH = 0x3804, E1K_TDLEN = 0x3808,
    E1K_TDH = 0x3810, E1K_TDT = 0x3818, E1K_STATS = 0x4000, E1K_STATS_END = 0x4100, E1K_RXCSUM = 0x5000,
    E1K_RFCTL = 0x5008, E1K_RAL0 = 0x5400, E1K_RAH0 = 0x5404, E1K_SYSTIML = 0xB600, E1K_SYSTIMH = 0xB604
};
/* interrupt causes */
#define E1K_ICR_TXDW   0x00000001u
#define E1K_ICR_LSC    0x00000004u
#define E1K_ICR_RXDMT0 0x00000010u
#define E1K_ICR_RXO    0x00000040u
#define E1K_ICR_RXT0   0x00000080u
struct e1k_state {
    PciFn *fn;
    int mmio_h, io_h;
    uint32_t r[E1K_MMIO_SIZE / 4];    
    uint16_t eeprom[64];
    uint16_t phy[64][32];             
    uint16_t phy_page;
    uint32_t ioaddr;                  
     
    struct E1kTxq {
        uint8_t txp[65536 + 256];         
        uint32_t txp_n;
        int txp_over;                     
        uint8_t tx_popts;                 
        int tx_tse, tx_vle, tx_legacy_ic;
        uint8_t tx_cso, tx_css;           
        uint16_t tx_vlan;
        struct { uint8_t ipcss, ipcso, tucss, tucso; uint16_t ipcse, tucse; uint32_t paylen;
                 uint8_t tucmd, hdrlen; uint16_t mss; } ctx;
    } txq[2], *tq;
    uint8_t seg[65536 + 256];         
    uint8_t vbuf[65536 + 260];        
    uint8_t rxb[16384 + 64];          
    uint64_t rx_frames, tx_frames;
    uint32_t tx_more;                 /* bit q: queue q has descriptors left for e1k_poll() */
    uint64_t tx_work;                 /* bytes copied in + sent out in this e1k_tx_run() */
    uint64_t tx_pauses;               /* runs cut short by the budget (tests, VSLOP_DEBUG) */
};
extern struct e1k_state e1k;
extern uint8_t e1k_mac[6];
extern int g_net;
#ifndef VNET_DEFAULT
#define VNET_DEFAULT 1     /* -net user means virtio-net (default since 2026-12-18); ,model=e1000e for the Intel card */
#endif
extern int g_net_virtio;
extern uint16_t vnet_rx_gso;
struct nst_state {
    uint64_t rd, wr, irqs;                 
    uint64_t pk, pk_b;                     
    uint64_t tso, tso_whole;               
    uint64_t out, out_b;                   
    uint64_t in, in_b, in_refused;         
    uint64_t batches;                      
};
extern struct nst_state nst;
/* Work per transmit register write (SEC-006): at most this many descriptors
 * and bytes (gathered from the guest plus frames handed to the backend);
 * the rest continues from e1k_poll() on the next machine_poll(). */
#define E1K_TX_DESC_MAX 1024u
#define E1K_TX_WORK_MAX (4u << 20)
void e1k_poll(void);
void e1k_link_changed(void);   /* net_link.c: the cable went in or out */
int e1k_rx_room(uint32_t frames);
int e1k_receive(const uint8_t *frame, uint32_t len);
uint32_t csum_add(uint32_t s, const uint8_t *p, uint32_t n);
uint16_t csum_fold(uint32_t s);
void e1k_register(void);
void snap_save_e1k(SnapBuf *out);
int snap_load_e1k(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_E1000E_H */
