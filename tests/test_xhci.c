/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_xhci.c - the xHCI controller's event ring registers (src/dev/dev_xhci.c)
 * on the stub machine, no hypervisor. The case that broke the owner's
 * Ubuntu 22.04 on WHP (2026-12-17): an event ring above 4 GB and its
 * dequeue pointer (ERDP) written as two 32-bit halves, low half first, as
 * Linux writes it. Between the two writes the pointer is half old; that must
 * not count as unread events (Event Handler Busy set for nothing, after
 * which no event ever interrupts).
 */
#include "control_stub.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void wr(uint32_t off, uint32_t v) { xhci_wr32(off, v); }

/* the interrupter's registers, as a driver sets them: ERST at erst with one
 * segment at seg (16 TRBs), ERDP = seg, high halves after low ones */
static void setup_ring(uint64_t erst, uint64_t seg)
{
    uint8_t e[16] = { 0 };
    uint32_t lo = (uint32_t)seg, hi = (uint32_t)(seg >> 32), sz = 16;
    memcpy(e, &lo, 4); memcpy(e + 4, &hi, 4); memcpy(e + 8, &sz, 4);
    CHECK(gpa_write(erst, e, 16), "ERST in guest RAM at %llx", (unsigned long long)erst);
    wr(XHCI_RT + 0x20 + 0x08, 1);                              /* ERSTSZ */
    wr(XHCI_RT + 0x20 + 0x10, (uint32_t)erst);                 /* ERSTBA low, high */
    wr(XHCI_RT + 0x20 + 0x14, (uint32_t)(erst >> 32));
    wr(XHCI_RT + 0x20 + 0x18, (uint32_t)seg);                  /* ERDP low, then high */
    CHECK(!(xhci.erdp & 8), "ERDP low half written (ring at %llx): no Event Handler Busy", (unsigned long long)seg);
    wr(XHCI_RT + 0x20 + 0x1C, (uint32_t)(seg >> 32));
    CHECK(!(xhci.erdp & 8) && !(xhci.iman & 1), "ERDP whole (ring at %llx): no EHB, no IP", (unsigned long long)seg);
}

static void run_case(uint64_t base)
{
    machine_reset();
    xhci.pci->cfg[0x04] |= 6;                                  /* memory decoding, bus mastering: what firmware sets */
    wr(XHCI_OP + 0x00, 2);                                     /* HCRST */
    setup_ring(base, base + 0x1000);
    wr(XHCI_RT + 0x20 + 0x00, 2);                              /* IMAN: IE */
    wr(XHCI_OP + 0x00, 5);                                     /* USBCMD: run, interrupts on */
    CHECK(!(xhci.iman & 1), "enabling with an empty ring raises nothing (%llx)", (unsigned long long)base);
    xhci_cmd_done(base + 0x2000, 1, 1);                        /* a command completes */
    CHECK((xhci.erdp & 8) && (xhci.iman & 1), "an event sets EHB and IP (%llx)", (unsigned long long)base);
    /* the driver reads it: IP cleared, ERDP past it with EHB written 1 */
    wr(XHCI_RT + 0x20 + 0x00, 3);
    uint64_t d = base + 0x1000 + 16;
    wr(XHCI_RT + 0x20 + 0x18, (uint32_t)d | 8);
    wr(XHCI_RT + 0x20 + 0x1C, (uint32_t)(d >> 32));
    CHECK(!(xhci.erdp & 8) && !(xhci.iman & 1), "all read: EHB and IP clear (%llx)", (unsigned long long)base);
    xhci_cmd_done(base + 0x2010, 1, 1);                        /* the next event interrupts again */
    CHECK((xhci.erdp & 8) && (xhci.iman & 1), "the next event interrupts again (%llx)", (unsigned long long)base);
    /* the driver writes ERDP short of the newest event: unread, interrupt again */
    wr(XHCI_RT + 0x20 + 0x00, 3);
    wr(XHCI_RT + 0x20 + 0x18, (uint32_t)d | 8);
    wr(XHCI_RT + 0x20 + 0x1C, (uint32_t)(d >> 32));
    CHECK((xhci.erdp & 8) && (xhci.iman & 1), "ERDP behind the newest event: interrupts again (%llx)", (unsigned long long)base);
}

int main(void)
{
    ram_size = 2u << 20; ram_high = 1u << 20;
    ram = (uint8_t *)calloc(1, (size_t)ram_size + ram_high);   /* guest-ram-setup */
    if (!ram) return 1;
    g_ahci = 0;
    g_usb = 1;
    legacy_devices_register();
    run_case(0x100000);              /* below 4 GB */
    run_case(RAM_HIGH_BASE);         /* above: the owner's case */
    printf("%s: xHCI event ring: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
