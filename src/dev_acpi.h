/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_acpi.h - ACPI tables, built by vslop at every reset.
 *
 * Included by vslop_core.h. The tables live in the BIOS segment, where an OS
 * looks for the root pointer ("RSD PTR " on a 16-byte boundary between
 * E0000h and FFFFFh); a UEFI firmware will later be handed the same tables.
 *
 * So far: RSDP (ACPI 2.0 form), RSDT and XSDT, and the MADT, which tells the
 * OS about the local APIC, the I/O APIC and that ISA IRQ0 arrives on I/O APIC
 * input 2. FADT and DSDT (power management, devices) come with the UEFI step.
 * Written only when the guest has APICs (g_apic).
 */

#define ACPI_RSDP 0xF0F00u
#define ACPI_AREA 0xF1000u   /* tables follow one another from here */
#define ACPI_END  0xF2000u

static uint32_t acpi_next;

static uint8_t acpi_sum(const uint8_t *p, uint32_t n)
{
    uint8_t s = 0;
    while (n--) s = (uint8_t)(s + *p++);
    return s;
}

/* Start a table at the next free spot: header fields except length/checksum. */
static uint32_t acpi_begin(const char *sig, uint8_t rev)
{
    uint32_t a = (acpi_next + 15) & ~15u;
    uint8_t *h = ram + a;
    memset(h, 0, 36);
    memcpy(h, sig, 4);
    h[8] = rev;
    memcpy(h + 10, "VSLOP ", 6);
    memcpy(h + 16, "VSLOPPC ", 8);
    wr32(a + 24, 1);                      /* OEM revision */
    memcpy(h + 28, "VSLP", 4);            /* creator */
    wr32(a + 32, 1);
    acpi_next = a + 36;
    return a;
}
static void acpi_put(const void *p, uint32_t n)
{
    if (acpi_next + n > ACPI_END) die("ACPI tables do not fit");
    memcpy(ram + acpi_next, p, n);
    acpi_next += n;
}
static void acpi_put32(uint32_t v) { acpi_put(&v, 4); }
static void acpi_put64(uint64_t v) { acpi_put(&v, 8); }
/* Finish the table that starts at `a`: length and checksum. */
static void acpi_end(uint32_t a)
{
    wr32(a + 4, acpi_next - a);
    ram[a + 9] = 0;
    ram[a + 9] = (uint8_t)-acpi_sum(ram + a, acpi_next - a);
}

static uint32_t acpi_madt(void)
{
    uint32_t a = acpi_begin("APIC", 3);
    acpi_put32(0xFEE00000u);              /* local APIC address */
    acpi_put32(1);                        /* PCAT_COMPAT: there are 8259s too */
    for (int c = 0; c < g_ncpu; c++) {                                       /* processor c, APIC id c, enabled */
        const uint8_t cpu[] = { 0, 8, (uint8_t)c, (uint8_t)c, 1, 0, 0, 0 };
        acpi_put(cpu, sizeof cpu);
    }
    const uint8_t ioapic[] = { 1, 12, (uint8_t)g_ncpu, 0, 0x00, 0x00, 0xC0, 0xFE, 0, 0, 0, 0 };  /* I/O APIC at FEC00000, GSI 0 */
    const uint8_t irq0[]   = { 2, 10, 0, 0, 2, 0, 0, 0, 0, 0 };             /* ISA IRQ0 -> GSI 2 */
    const uint8_t nmi[]    = { 4, 6, 0xFF, 0, 0, 1 };                       /* NMI on every CPU's LINT1 */
    acpi_put(ioapic, sizeof ioapic);
    acpi_put(irq0, sizeof irq0);
    acpi_put(nmi, sizeof nmi);
    acpi_end(a);
    return a;
}

static void acpi_tables_write(void)
{
    if (!g_apic) return;
    memset(ram + ACPI_RSDP, 0, ACPI_END - ACPI_RSDP);
    acpi_next = ACPI_AREA;
    uint32_t tables[8];
    int n = 0;
    tables[n++] = acpi_madt();

    uint32_t rsdt = acpi_begin("RSDT", 1);
    for (int i = 0; i < n; i++) acpi_put32(tables[i]);
    acpi_end(rsdt);
    uint32_t xsdt = acpi_begin("XSDT", 1);
    for (int i = 0; i < n; i++) acpi_put64(tables[i]);
    acpi_end(xsdt);

    uint8_t *p = ram + ACPI_RSDP;
    memcpy(p, "RSD PTR ", 8);
    memcpy(p + 9, "VSLOP ", 6);
    p[15] = 2;                            /* ACPI 2.0+: has the XSDT fields */
    wr32(ACPI_RSDP + 16, rsdt);
    wr32(ACPI_RSDP + 20, 36);
    wr32(ACPI_RSDP + 24, xsdt);
    p[8] = (uint8_t)-acpi_sum(p, 20);     /* first 20 bytes (ACPI 1.0 part) */
    p[32] = (uint8_t)-acpi_sum(p, 36);    /* all 36 */
}
