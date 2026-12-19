/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_xhci.c - the xHCI controller's event ring registers (src/dev/dev_xhci.c)
 * on the stub machine, no hypervisor. The case that broke the owner's
 * Ubuntu 22.04 on WHP (2026-12-17): an event ring above 4 GB and its
 * dequeue pointer (ERDP) written as two 32-bit halves, low half first, as
 * Linux writes it. Between the two writes the pointer is half old; that must
 * not count as unread events (Event Handler Busy set for nothing, after
 * which no event ever interrupts).
 * Also (review D13): every command on a slot whose DCBAA entry is 0 answers
 * Context State Error and writes nothing at guest-physical 0.
 */
#include "control_stub.h"

#define XHCI_DB 0x2000   /* doorbells (dev_xhci.c) */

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

/* A command TRB at slot i of the command ring at cr, cycle bit 1. */
static void cmd_trb(uint64_t cr, int i, uint64_t param, int type, int slot, int dci)
{
    uint8_t t[16] = { 0 };
    uint32_t ctrl = (uint32_t)type << 10 | (uint32_t)slot << 24 | (uint32_t)dci << 16 | 1u;
    memcpy(t, &param, 8); memcpy(t + 12, &ctrl, 4);
    gpa_write(cr + 16ull * (unsigned)i, t, 16);
}

static void no_context(void)
{
    const uint64_t base = 0x100000, ring = base + 0x1000, dcbaa = base + 0x3000, cr = base + 0x4000, in = base + 0x5000;
    machine_reset();
    xhci.pci->cfg[0x04] |= 6;
    wr(XHCI_OP + 0x00, 2);
    setup_ring(base, ring);
    uint8_t pat[0x1000], back[0x1000];
    memset(pat, 0xAA, sizeof pat);      /* bytes at GPA 0: an endpoint "Halted"/"Running", a slot "Configured" */
    gpa_write(0, pat, sizeof pat);
    memset(pat, 0xFF, 64);              /* input context: add and drop everything */
    gpa_write(in, pat, 64);
    memset(pat, 0xAA, sizeof pat);
    wr(XHCI_OP + 0x30, (uint32_t)dcbaa); wr(XHCI_OP + 0x34, 0);   /* DCBAA all zeros */
    wr(XHCI_OP + 0x18, (uint32_t)cr | 1); wr(XHCI_OP + 0x1C, 0);   /* CRCR, RCS 1 */
    wr(XHCI_OP + 0x00, 1);
    int types[] = { 12, 13, 14, 15, 16, 17 };   /* Configure EP, Evaluate, Reset EP, Stop EP, Set TR Dequeue, Reset Device */
    cmd_trb(cr, 0, 0, 9, 0, 0);                  /* Enable Slot -> slot 1 */
    for (int i = 0; i < 6; i++) cmd_trb(cr, 1 + i, types[i] == 16 ? 0x200001 : in, types[i], 1, 1);
    wr(XHCI_DB, 0);
    uint32_t st[7] = { 0 };
    for (int i = 0; i < 7; i++) gpa_read(ring + 16ull * (unsigned)i + 8, &st[i], 4);
    CHECK(st[0] >> 24 == 1, "Enable Slot: success (%u)", st[0] >> 24);
    for (int i = 0; i < 6; i++)
        CHECK(st[1 + i] >> 24 == 19, "command type %d with no device context: Context State Error (%u)", types[i], st[1 + i] >> 24);
    for (int d = 1; d < 4; d++) wr(XHCI_DB + 4, (uint32_t)d);   /* doorbells for the slot's endpoints */
    gpa_read(0, back, sizeof back);
    CHECK(!memcmp(back, pat, sizeof back), "nothing written at guest-physical 0");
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
    no_context();
    printf("%s: xHCI event ring, commands: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
