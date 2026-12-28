/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_pci.h - PCI configuration space (mechanism #1, ports CF8h/CFCh-CFFh).
 *
 * Included by vslop_core.h. Just enough PCI for an operating system to find
 * the devices that need it, with no memory-mapped I/O: a host bridge, an ISA
 * bridge, and the IDE controller (dev_ata.h), modelled on the Intel 440FX /
 * PIIX3 chipset that QEMU's "pc" machine also uses, so stock drivers bind:
 *
 *   00.0  8086:1237  host bridge (i440FX)
 *   01.0  8086:7000  ISA bridge (PIIX3)
 *   01.1  8086:7010  IDE controller (PIIX3), legacy ports, bus-master DMA
 *   01.3  8086:7113  power management (PIIX4), ACPI registers (dev_pm.h)
 *
 * The device modules' numbers, each taken by one device in any
 * configuration (pci_fn_new() dies on a second function at one address):
 * 02 display (VGA or virtio-gpu), 03 AHCI, 04 network card 0 (virtio-net
 * or e1000e), 05 xHCI, 06 virtio-serial, 07 virtio-blk (-hda),
 * 08-0F virtiofs shares (VFS_MAX_SHARES), 10 NVMe or else the virtio
 * keyboard, 11 virtio tablet, 12-14 -drive's virtio-blk disks
 * (DRIVE_VBLK_SLOT0, DRIVE_VIRTIO_MAX), 15-17 network cards 1-3
 * (NET_SLOT0 + card, NET_CARDS), 18 virtio-rng, 19 the virtio keyboard
 * when NVMe has 10, 1B HD Audio. Free: 1A, 1C-1F.
 *
 * Each function has a 256-byte configuration space and a per-byte mask of
 * which bits the guest may change; base address registers report their size
 * the standard way (write all ones, read back the mask). Port CF9h is the
 * chipset's reset control register.
 *
 * For device modules (a display, disk or network controller...):
 *  - pci_add_device(fn) in the module's register function: fn() is called at
 *    every reset to create the module's function(s) with pci_fn_new().
 *  - pci_bar_mem()/pci_bar_io() declare a BAR; pci_bar_addr() reads where
 *    the guest put it (0 = unplaced or decoding off). The cfg_written hook
 *    runs after every configuration write: move bus_add_mmio()/bus_add_port()
 *    ranges there. The built-in BIOS places unplaced BARs (pci_bios_place());
 *    a UEFI firmware or the OS places them otherwise.
 *  - pci_irq(f, level): the device's interrupt condition. Goes out as an MSI
 *    on each rising edge if the guest enabled the MSI capability
 *    (pci_add_msi()), else on the INTx line: pin p of slot s is PIIX PIRQ
 *    (s + p - 1) & 3, which reaches I/O APIC input 16 + that (the DSDT's _PRT
 *    says the same) and, if the guest routed it (ISA bridge 60h-63h), a PIC
 *    IRQ. Lines are shared: the level is the OR of every function on it.
 *    Without the APIC (-noapic) the built-in BIOS routes PIRQ A-D to IRQ
 *    10, 10, 11, 11 itself (pci_bios_route()), as a PC BIOS does.
 *  - MSI-X (pci_add_msix()): the table and pending bits live in one of the
 *    device's memory BARs; the device passes accesses there to
 *    pci_msix_mmio() and raises vectors with pci_msix_send(). While MSI-X is
 *    enabled the INTx line stays low.
 */
#ifndef VSLOP_DEV_DEV_PCI_H
#define VSLOP_DEV_DEV_PCI_H
#include "core/base.h"
#include "core/snap_fmt.h"
typedef struct PciFn {
    uint8_t dev, fn;
    uint8_t cfg[256];
    uint8_t wmask[256];
    void (*cfg_written)(struct PciFn *f);   /* device hook: after any write */
    void *ctx;                               /* the device module's own state */
    uint8_t msi_cap;                         /* offset of the MSI capability, 0 = none */
    uint8_t msix_cap;                        /* offset of the MSI-X capability, 0 = none */
    uint8_t irq_level;                       /* pci_irq() state */
    uint8_t snap_optional;                   /* a snapshot from an older vslop may lack it (virtio-rng) */
} PciFn;
extern PciFn pci_fns[32];
extern PciFn *pci_ide;
extern int g_ide;          /* the IDE function and its ports exist (0: -profile secure) */
extern int pci_nfns;
void pci_put16(PciFn *f, int off, uint16_t v);
/* the last snapshot load: was the function in slot dev missing from it
 * (an optional function: snap_optional)? */
int snap_pci_absent(uint8_t dev);
PciFn *pci_fn_new(uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device, uint32_t class_rev, uint8_t header_type);
uint16_t pci_io_bar(const PciFn *f, int off);
void pci_bar_mem(PciFn *f, int i, uint32_t size, int is64, int prefetch);
void pci_bar_mem64(PciFn *f, int i, uint64_t size, int prefetch);   /* any size, 4 GB and more too */
void pci_bar_io(PciFn *f, int i, uint32_t size);
uint64_t pci_bar_addr(const PciFn *f, int i);
void pci_bios_place(void);
/* The 64-bit window (dev_pci.c): a device that needs room above 4 GB asks
 * for size bytes at register time, before pci_register(); the window is a
 * power of two (at least 1 GB) above RAM. pci_mmio64_window() returns its
 * base (0 = no window) and length; the built-in BIOS puts 64-bit
 * prefetchable BARs of PCI_MMIO64_MIN or more there, and the ACPI tables
 * declare it. */
#define PCI_MMIO64_MIN (64ull << 20)
void pci_mmio64_need(uint64_t size);
uint64_t pci_mmio64_window(uint64_t *len);
void pci_bios_route(void);   /* -noapic: PIRQ -> IRQ 10/11, lines, ELCR, $PIR (from pci_bios_place()) */
void pci_intx_update(int line);
void pci_add_msi(PciFn *f, uint8_t at);
int pci_msi_on(const PciFn *f);
void pci_msi_send(PciFn *f);

/* ---- MSI-X capability: up to PCI_MSIX_MAX vectors, table and pending bit
 * array (PBA) in the device's memory BAR `bar` at tab_off / pba_off. The
 * device owns the PciMsix (it must outlive the PciFn: keep it in the
 * module's state), sends with pci_msix_send() and calls pci_msix_poll()
 * from its cfg_written hook so unmasking delivers what is pending. */
#define PCI_MSIX_MAX 8
typedef struct {
    PciFn *f;
    int nvec;
    uint32_t tab_off, pba_off;
    uint8_t tab[PCI_MSIX_MAX * 16];   /* address (8), data (4), vector control (4) per vector */
    uint8_t pending[PCI_MSIX_MAX];
} PciMsix;
void pci_add_msix(PciFn *f, PciMsix *m, uint8_t at, int nvec, int bar, uint32_t tab_off, uint32_t pba_off);
int pci_msix_on(const PciFn *f);
void pci_msix_send(PciMsix *m, int vec);
void pci_msix_poll(PciMsix *m);
int pci_msix_mmio(PciMsix *m, uint64_t off, int sz, uint64_t *v, int write);
void pci_irq(PciFn *f, int level);
void pci_add_device(void (*add)(void));
void pci_reset(void);
void pci_register(void);
void snap_save_pci(SnapBuf *out);
int snap_load_pci(SnapRd *r, int apply);
void snap_pci_finish(void);

#endif /* VSLOP_DEV_DEV_PCI_H */
