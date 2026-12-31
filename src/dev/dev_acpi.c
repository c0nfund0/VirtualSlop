/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_acpi.c - see dev_acpi.h. */
#include "dev/dev_acpi.h"
#include "core/guest_mem.h"
#include "dev/dev_pm.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_tpm.h"
#include "dev/fseg_layout.h"
#define ACPI_RSDP FSEG_ACPI_RSDP
#define ACPI_AREA 0xE0000u   /* built-in BIOS: tables from here ... */
#define SCI_IRQ 9

uint8_t acpi_buf[ACPI_MAX];   /* "etc/acpi/tables" */
uint32_t acpi_next;
static uint8_t acpi_rsdp[36];   /* points into acpi_buf */
typedef struct { uint32_t start, len; } AcpiSum;                            /* a table in acpi_buf */
AcpiPtr acpi_ptrs[64];
static AcpiSum acpi_sums[16];
int acpi_nptrs, acpi_nsums;

static uint8_t acpi_sum(const uint8_t *p, uint32_t n)
{
    uint8_t s = 0;
    while (n--) s = (uint8_t)(s + *p++);
    return s;
}

static void acpi_need(uint32_t n) { if (acpi_next + n > ACPI_MAX) die("ACPI tables do not fit"); }
static void acpi_align(uint32_t a)
{
    uint32_t t = (acpi_next + a - 1) & ~(a - 1);
    acpi_need(t - acpi_next);
    memset(acpi_buf + acpi_next, 0, t - acpi_next);
    acpi_next = t;
}
static void acpi_put(const void *p, uint32_t n) { acpi_need(n); memcpy(acpi_buf + acpi_next, p, n); acpi_next += n; }
static void acpi_put8(uint8_t v) { acpi_put(&v, 1); }
static void acpi_put16(uint16_t v) { acpi_put(&v, 2); }
static void acpi_put32(uint32_t v) { acpi_put(&v, 4); }
static void acpi_put64(uint64_t v) { acpi_put(&v, 8); }
static void acpi_zero(uint32_t n) { acpi_need(n); memset(acpi_buf + acpi_next, 0, n); acpi_next += n; }
/* A pointer to offset `target` of the buffer, `size` bytes wide, at the current spot. */
static void acpi_ptr(uint32_t target, uint8_t size)
{
    acpi_ptrs[acpi_nptrs++] = (AcpiPtr){ 0, acpi_next, size };
    uint64_t v = target;
    acpi_put(&v, size);
}

/* Start a table at the next free spot: header fields except length/checksum. */
static uint32_t acpi_begin(const char *sig, uint8_t rev)
{
    acpi_align(16);
    uint32_t a = acpi_next;
    acpi_zero(36);
    uint8_t *h = acpi_buf + a;
    memcpy(h, sig, 4);
    h[8] = rev;
    memcpy(h + 10, "VSLOP ", 6);
    memcpy(h + 16, "VSLOPPC ", 8);
    h[24] = 1;                            /* OEM revision */
    memcpy(h + 28, "VSLP", 4);            /* creator */
    h[32] = 1;
    return a;
}
/* Finish the table that starts at `a`: its length; the checksum comes last. */
static void acpi_end(uint32_t a)
{
    uint32_t len = acpi_next - a;
    memcpy(acpi_buf + a + 4, &len, 4);
    acpi_sums[acpi_nsums++] = (AcpiSum){ a, len };
}

/* ------------------------------------------------------------------ AML
 * Just the AML (ACPI Machine Language) needed for a static DSDT. Objects
 * with a length prefix (scopes, devices, packages, buffers) are opened with
 * aml_open() and closed with aml_close(), which writes the PkgLength in the
 * fewest bytes and moves the contents up to it. */
static uint32_t aml_stack[16];
static int aml_depth;

static void aml_open(const uint8_t *op, int n)
{
    acpi_put(op, (uint32_t)n);
    aml_stack[aml_depth++] = acpi_next;
    acpi_zero(4);                         /* room for the longest PkgLength */
}
static void aml_close(void)
{
    uint32_t at = aml_stack[--aml_depth];
    uint32_t body = acpi_next - (at + 4);
    int n = body + 1 <= 0x3F ? 1 : body + 2 <= 0xFFF ? 2 : body + 3 <= 0xFFFFF ? 3 : 4;
    uint32_t len = body + (uint32_t)n;    /* PkgLength counts itself */
    uint8_t *p = acpi_buf + at;
    memmove(p + n, p + 4, body);
    if (n == 1) p[0] = (uint8_t)len;
    else {
        p[0] = (uint8_t)(((n - 1) << 6) | (len & 0x0F));
        for (int i = 1; i < n; i++) p[i] = (uint8_t)(len >> (4 + 8 * (i - 1)));
    }
    acpi_next -= (uint32_t)(4 - n);
}
/* A name: "\\_SB_", "PCI0", ... (segments of exactly 4 characters). */
static void aml_name(const char *s)
{
    if (*s == '\\') acpi_put8((uint8_t)*s++);
    acpi_put(s, 4);
}
static void aml_int(uint64_t v)
{
    if (v == 0) acpi_put8(0x00);
    else if (v == 1) acpi_put8(0x01);
    else if (v <= 0xFF) { acpi_put8(0x0A); acpi_put8((uint8_t)v); }
    else if (v <= 0xFFFF) { acpi_put8(0x0B); acpi_put16((uint16_t)v); }
    else if (v <= 0xFFFFFFFFu) { acpi_put8(0x0C); acpi_put32((uint32_t)v); }
    else { acpi_put8(0x0E); acpi_put64(v); }
}
static void aml_string(const char *s) { acpi_put8(0x0D); acpi_put(s, (uint32_t)strlen(s) + 1); }
/* Compressed EISA id, e.g. "PNP0A03". */
static void aml_eisaid(const char *s)
{
    uint16_t id = (uint16_t)(((s[0] - '@') & 0x1F) << 10 | ((s[1] - '@') & 0x1F) << 5 | ((s[2] - '@') & 0x1F));
    uint16_t prod = (uint16_t)strtol(s + 3, NULL, 16);
    acpi_put8(0x0C);
    acpi_put8(H8(id)); acpi_put8(L8(id)); acpi_put8(H8(prod)); acpi_put8(L8(prod));
}
static void aml_name_int(const char *n, uint64_t v) { acpi_put8(0x08); aml_name(n); aml_int(v); }
static void aml_name_eisa(const char *n, const char *id) { acpi_put8(0x08); aml_name(n); aml_eisaid(id); }
static void aml_device(const char *n) { static const uint8_t op[2] = { 0x5B, 0x82 }; aml_open(op, 2); aml_name(n); }
/* Name(n, Buffer() { resource template }) : open; close with aml_res_end(). */
static uint32_t aml_res_size_at;
static void aml_res_begin(const char *n)
{
    static const uint8_t buf = 0x11;
    acpi_put8(0x08); aml_name(n);
    aml_open(&buf, 1);
    acpi_put8(0x0B);                      /* buffer size: a word, filled in at the end */
    aml_res_size_at = acpi_next;
    acpi_put16(0);
}
static void aml_res_end(void)
{
    acpi_put8(0x79); acpi_put8(0x00);     /* end tag */
    uint16_t sz = (uint16_t)(acpi_next - (aml_res_size_at + 2));
    memcpy(acpi_buf + aml_res_size_at, &sz, 2);
    aml_close();
}
static void res_io(uint16_t base, uint8_t len)   /* fixed decode-16 I/O range */
{
    const uint8_t d[8] = { 0x47, 0x01, L8(base), H8(base), L8(base), H8(base), 0x01, len };
    acpi_put(d, 8);
}
static void res_irq(int irq) { acpi_put8(0x22); acpi_put16((uint16_t)(1u << irq)); }
/* Word address space descriptor: type 1 = I/O, 2 = bus numbers. */
static void res_word(uint8_t type, uint8_t tflags, uint16_t min, uint16_t max)
{
    const uint8_t d[3] = { 0x88, 0x0D, 0x00 };
    acpi_put(d, 3);
    acpi_put8(type); acpi_put8(0x0C); acpi_put8(tflags);   /* min/max fixed, producer */
    acpi_put16(0); acpi_put16(min); acpi_put16(max); acpi_put16(0);
    acpi_put16((uint16_t)(max - min + 1));
}
static void res_mem32(uint8_t tflags, uint32_t min, uint32_t max)
{
    const uint8_t d[3] = { 0x87, 0x17, 0x00 };
    acpi_put(d, 3);
    acpi_put8(0); acpi_put8(0x0C); acpi_put8(tflags);
    acpi_put32(0); acpi_put32(min); acpi_put32(max); acpi_put32(0); acpi_put32(max - min + 1);
}
/* Memory32Fixed: rw 1 = read/write */
static void res_mem32_fixed(uint8_t rw, uint32_t base, uint32_t len)
{
    acpi_put8(0x86); acpi_put16(9); acpi_put8(rw);
    acpi_put32(base); acpi_put32(len);
}
/* One ISA device: _HID, optional _UID, resources. */
static void aml_isa_dev(const char *n, const char *hid, int uid, const uint16_t *io, const uint8_t *iolen, int nio, int irq)
{
    aml_device(n);
    aml_name_eisa("_HID", hid);
    if (uid >= 0) aml_name_int("_UID", (uint64_t)uid);
    aml_res_begin("_CRS");
    for (int i = 0; i < nio; i++) res_io(io[i], iolen[i]);
    if (irq >= 0) res_irq(irq);
    aml_res_end();
    aml_close();
}

#include "dev/acpi_cpuhp_aml.h"   /* -max-cpus: CPU hot-plug's part of the DSDT */

static uint32_t acpi_dsdt(void)
{
    uint32_t a = acpi_begin("DSDT", 2);       /* revision 2: 64-bit integers */
    static const uint8_t scope = 0x10, pkg = 0x12;

    aml_open(&scope, 1); aml_name("\\_SB_");

    if (cpuhp_on()) acpi_cpuhp_region();
    for (int c = 0; c < g_ncpu; c++) {          /* processors, matched to the MADT by _UID */
        char n[5];
        snprintf(n, sizeof n, "C%03X", c & 0xFFF);
        aml_device(n);
        acpi_put8(0x08); aml_name("_HID"); aml_string("ACPI0007");
        aml_name_int("_UID", (uint64_t)c);
        if (cpuhp_on()) acpi_cpuhp_cpu(c);
        aml_close();
    }

    aml_device("PCI0");
    aml_name_eisa("_HID", "PNP0A03");
    aml_name_int("_ADR", 0);
    aml_name_int("_UID", 0);
    aml_res_begin("_CRS");
    res_word(2, 0, 0x00, 0xFF);                 /* bus numbers 0-FFh */
    res_io(0xCF8, 8);                           /* configuration ports */
    res_word(1, 3, 0x0000, 0x0CF7);             /* I/O below and above them */
    res_word(1, 3, 0x0D00, 0xFFFF);
    res_mem32(3, 0xA0000, 0xBFFFF);             /* VGA window */
    {   /* the hole between RAM and the I/O APIC, for device memory */
        /* from 2 GB, or 3 GB with more RAM: where OVMF places BARs on this
         * chipset, so the OS keeps them (and the GOP framebuffer) there */
        uint32_t lo = ram_size <= 0x80000000u ? 0x80000000u : 0xC0000000u;
        res_mem32(1, lo, 0xFEBFFFFFu);
    }
    aml_res_end();

    /* PCI interrupt routing: slot s, pin p -> I/O APIC input 16 + (s + p) % 4,
     * the PIIX PIRQ lines A-D. (No device uses INTx yet.) */
    acpi_put8(0x08); aml_name("_PRT");
    aml_open(&pkg, 1); acpi_put8(31 * 4);
    for (int s = 1; s < 32; s++)
        for (int p = 0; p < 4; p++) {
            aml_open(&pkg, 1); acpi_put8(4);
            aml_int(((uint64_t)s << 16) | 0xFFFF);
            aml_int((uint64_t)p);
            aml_int(0);
            aml_int((uint64_t)(16 + ((s + p) & 3)));
            aml_close();
        }
    aml_close();

    aml_device("ISA_");
    aml_name_int("_ADR", 0x00010000);
    { static const uint16_t io[2] = { 0x60, 0x64 }; static const uint8_t l[2] = { 1, 1 };
      aml_isa_dev("KBD_", "PNP0303", -1, io, l, 2, 1); }
    aml_isa_dev("MOU_", "PNP0F13", -1, NULL, NULL, 0, 12);
    { static const uint16_t io[1] = { 0x3F8 }; static const uint8_t l[1] = { 8 };
      aml_isa_dev("COM1", "PNP0501", 1, io, l, 1, 4); }
    { static const uint16_t io[1] = { 0x70 }; static const uint8_t l[1] = { 2 };
      aml_isa_dev("RTC_", "PNP0B00", -1, io, l, 1, 8); }
    { static const uint16_t io[1] = { 0x40 }; static const uint8_t l[1] = { 4 };
      aml_isa_dev("TMR_", "PNP0100", -1, io, l, 1, 0); }
    aml_close();   /* ISA_ */
    aml_close();   /* PCI0 */

    if (g_tpm) {   /* TPM 2.0, CRB interface (dev_tpm.h): what Windows and Linux bind their driver to */
        aml_device("TPM_");
        acpi_put8(0x08); aml_name("_HID"); aml_string("MSFT0101");
        aml_name_int("_STA", 0x0F);
        aml_res_begin("_CRS");
        res_mem32_fixed(1, TPM_MMIO_BASE, TPM_MMIO_SIZE);
        aml_res_end();
        aml_close();
    }
    aml_close();   /* \_SB_ */
    if (cpuhp_on()) acpi_cpuhp_gpe();

    /* Sleep type for S5 (soft off): PIIX4 SLP_TYP 0 */
    acpi_put8(0x08); aml_name("\\_S5_");
    aml_open(&pkg, 1); acpi_put8(4);
    aml_int(0); aml_int(0); aml_int(0); aml_int(0);
    aml_close();

    acpi_end(a);
    return a;
}

/* Generic address structure: I/O port block. */
static void acpi_gas_io(uint8_t bits, uint8_t access, uint32_t port)
{
    acpi_put8(1); acpi_put8(bits); acpi_put8(0); acpi_put8(access);
    acpi_put64(port);
}

static uint32_t acpi_fadt(uint32_t facs, uint32_t dsdt)
{
    uint32_t pm = PM_IO_DEFAULT;   /* the firmware or BIOS programs PMBA to match */
    /* -max-cpus: ACPI 6.3, the first with the MADT's "online capable" flag:
     * current Linux (7.0, and the 6.12 stable branch) takes a CPU that is not
     * enabled for one to be added later only by it, unless it knows the
     * hypervisor. Without -max-cpus: ACPI 2.0's, as before. */
    uint32_t a = acpi_begin("FACP", cpuhp_on() ? 6 : 3);
    acpi_ptr(facs, 4);                    /* FIRMWARE_CTRL */
    acpi_ptr(dsdt, 4);                    /* DSDT */
    acpi_put8(0);                         /* reserved */
    acpi_put8(0);                         /* preferred PM profile: unspecified */
    acpi_put16(SCI_IRQ);
    acpi_put32(0);                        /* SMI_CMD: none, always in ACPI mode */
    acpi_put8(0); acpi_put8(0); acpi_put8(0); acpi_put8(0);   /* ACPI_ENABLE/DISABLE, S4BIOS, PSTATE */
    acpi_put32(pm);                       /* PM1a event */
    acpi_put32(0);
    acpi_put32(pm + 4);                   /* PM1a control */
    acpi_put32(0);
    acpi_put32(0);                        /* PM2 control */
    acpi_put32(pm + 8);                   /* PM timer */
    acpi_put32(pm + 0x0C);                /* GPE0 */
    acpi_put32(0);
    acpi_put8(4); acpi_put8(2); acpi_put8(0); acpi_put8(4);   /* lengths: PM1 event, PM1 control, PM2, timer */
    acpi_put8(4); acpi_put8(0); acpi_put8(0);                 /* GPE0, GPE1, GPE1 base */
    acpi_put8(0);                         /* CST_CNT */
    acpi_put16(0x0FFF); acpi_put16(0x0FFF);   /* no C2, no C3 */
    acpi_put16(0); acpi_put16(0);         /* flush size/stride */
    acpi_put8(0); acpi_put8(0);           /* duty cycle */
    acpi_put8(0); acpi_put8(0); acpi_put8(0x32);   /* RTC alarm day/month, century register */
    acpi_put16(3);                        /* IA-PC boot flags: legacy devices, 8042 */
    acpi_put8(0);
    /* flags: WBINVD, C1 on all CPUs, the power button a fixed feature
     * (PWR_BUTTON, bit 4, clear: PM1 status/enable bit 8, dev_pm.h), no
     * sleep button (bit 5), reset register supported */
    acpi_put32((1u << 0) | (1u << 2) | (1u << 5) | (1u << 10));
    acpi_gas_io(8, 1, 0xCF9);             /* reset register ... */
    acpi_put8(0x06);                      /* ... and value: full reset */
    acpi_zero(2);                         /* (ARM boot flags) */
    acpi_put8(cpuhp_on() ? 3 : 0);        /* the revision's minor number */
    acpi_put64(0);                        /* X_FIRMWARE_CTRL: FIRMWARE_CTRL is used */
    acpi_ptr(dsdt, 8);                    /* X_DSDT */
    acpi_gas_io(32, 2, pm);               /* X_PM1a event */
    acpi_zero(12);
    acpi_gas_io(16, 2, pm + 4);           /* X_PM1a control */
    acpi_zero(12);
    acpi_zero(12);                        /* X_PM2 control */
    acpi_gas_io(32, 3, pm + 8);           /* X_PM timer */
    acpi_gas_io(32, 1, pm + 0x0C);        /* X_GPE0 */
    acpi_zero(12);
    if (cpuhp_on()) acpi_zero(12 + 12 + 8);   /* sleep control and status registers, hypervisor vendor: none */
    acpi_end(a);
    return a;
}

static uint32_t acpi_facs(void)
{
    acpi_align(64);
    uint32_t a = acpi_next;
    acpi_zero(64);
    memcpy(acpi_buf + a, "FACS", 4);
    acpi_buf[a + 4] = 64;
    acpi_buf[a + 32] = 2;                 /* version */
    return a;                             /* no checksum */
}

/* TPM2: where the TPM 2.0's control area is and how to start a command
 * (TCG ACPI Specification, table revision 4). No event-log area: UEFI
 * firmware hands its event log to the OS itself (EFI_TCG2_PROTOCOL). */
static uint32_t acpi_tpm2(void)
{
    uint32_t a = acpi_begin("TPM2", 4);
    acpi_put16(0);                        /* platform class: client */
    acpi_put16(0);
    acpi_put64(TPM_CTRL_AREA);            /* address of the CRB control area */
    acpi_put32(7);                        /* start method: Command Response Buffer */
    acpi_zero(12);                        /* start method parameters: none for CRB */
    acpi_put32(0);                        /* LAML, LASA: no log area */
    acpi_put64(0);
    acpi_end(a);
    return a;
}

/* SSDT with the TPM's _DSM: physical presence (PPI 1.3) and memory clear,
 * over dev_tpm.h's PPI area. AML compiled from src/dev/tpm_ppi.asl. */
#include "tpm_ppi_aml.h"
static uint32_t acpi_ssdt_tpm_ppi(void)
{
    uint32_t a = acpi_begin("SSDT", 2);
    memcpy(acpi_buf + a + 16, "TPMPPI  ", 8);   /* OEM table id */
    acpi_put(TPM_PPI_AML, sizeof TPM_PPI_AML);
    acpi_end(a);
    return a;
}

/* SPCR, Microsoft's Serial Port Console Redirection table, revision 2
 * (80 bytes): which UART the OS should use as its console. */
static uint32_t acpi_spcr(void)
{
    uint32_t a = acpi_begin("SPCR", 2);
    acpi_put8(0);                         /* interface type: full 16550 */
    acpi_zero(3);
    acpi_put8(1); acpi_put8(8); acpi_put8(0); acpi_put8(1);   /* GAS: system I/O, 8 bits, offset 0, byte access */
    acpi_put64(0x3F8);                    /* COM1 */
    acpi_put8(g_apic ? 0x03 : 0x01);      /* interrupt type: 8259 IRQ, and I/O APIC GSI with the APIC */
    acpi_put8(4);                         /* IRQ */
    acpi_put32(4);                        /* GSI (ISA IRQ 4 is GSI 4: no override) */
    acpi_put8(7);                         /* 115200 baud */
    acpi_put8(0);                         /* no parity */
    acpi_put8(1);                         /* 1 stop bit */
    acpi_put8(0);                         /* no flow control */
    acpi_put8(0);                         /* terminal: VT100 */
    acpi_put8(0);                         /* language: reserved */
    acpi_put16(0xFFFF); acpi_put16(0xFFFF);   /* not a PCI device */
    acpi_put8(0); acpi_put8(0); acpi_put8(0);  /* PCI bus, device, function */
    acpi_put32(0);                        /* PCI flags */
    acpi_put8(0);                         /* PCI segment */
    acpi_zero(4);
    acpi_end(a);
    return a;
}

static uint32_t acpi_madt(void)
{
    uint32_t a = acpi_begin("APIC", cpuhp_on() ? 5 : 3);
    acpi_put32(0xFEE00000u);              /* local APIC address */
    acpi_put32(1);                        /* PCAT_COMPAT: there are 8259s too */
    for (int c = 0; c < g_ncpu; c++) {                                       /* processor c, APIC id c, enabled (-max-cpus: or online capable) */
        const uint8_t cpu[] = { 0, 8, (uint8_t)c, (uint8_t)c, (uint8_t)(cpu_on(c) ? 1 : 2), 0, 0, 0 };
        acpi_put(cpu, sizeof cpu);
    }
    const uint8_t ioapic[] = { 1, 12, ioapic_id(g_ncpu), 0, 0x00, 0x00, 0xC0, 0xFE, 0, 0, 0, 0 };  /* I/O APIC at FEC00000, GSI 0 */
    const uint8_t irq0[]   = { 2, 10, 0, 0, 2, 0, 0, 0, 0, 0 };             /* ISA IRQ0 -> GSI 2 */
    const uint8_t sci[]    = { 2, 10, 0, SCI_IRQ, SCI_IRQ, 0, 0, 0, 0x0D, 0 }; /* SCI: level, active high */
    const uint8_t nmi[]    = { 4, 6, 0xFF, 0, 0, 1 };                       /* NMI on every CPU's LINT1 */
    acpi_put(ioapic, sizeof ioapic);
    acpi_put(irq0, sizeof irq0);
    acpi_put(sci, sizeof sci);
    acpi_put(nmi, sizeof nmi);
    acpi_end(a);
    return a;
}

/* Build everything into acpi_buf / acpi_rsdp, with offsets for pointers. */
/* SRAT, only with -mem-max: every CPU (the ones -max-cpus
 * can add too: g_ncpu is all of them) and all memory in one node, and the
 * addresses memory may be added at later. An OS sizes its tables for them
 * (Linux: max_possible_pfn, which its DMA code asks for; Windows: how far
 * memory can be added), and learns that nothing is there yet. */
static void srat_mem(uint64_t base, uint64_t n, uint32_t flags)
{
    acpi_put8(1); acpi_put8(40);          /* memory affinity */
    acpi_put32(0); acpi_put16(0);         /* node 0 */
    acpi_put64(base); acpi_put64(n);
    acpi_put32(0);
    acpi_put32(flags);                    /* 1 enabled, 2 hot-pluggable */
    acpi_put64(0);
}
static uint32_t acpi_srat(void)
{
    uint32_t a = acpi_begin("SRAT", 3);
    acpi_put32(1); acpi_put64(0);
    for (int c = 0; c < g_ncpu; c++) {    /* APIC id c, as in the MADT */
        const uint8_t cpu[16] = { 0, 16, 0, (uint8_t)c, 1 };
        acpi_put(cpu, sizeof cpu);
    }
    srat_mem(0, ram_size, 1);
    if (ram_high) srat_mem(RAM_HIGH_BASE, ram_high, 1);
    srat_mem(gpa_hot.base, gpa_hot.size, 3);
    acpi_end(a);
    return a;
}

void acpi_build(void)
{
    memset(acpi_buf, 0, sizeof acpi_buf);
    memset(acpi_rsdp, 0, sizeof acpi_rsdp);
    acpi_next = 0; acpi_nptrs = acpi_nsums = 0; aml_depth = 0;
    uint32_t facs = acpi_facs();
    uint32_t dsdt = acpi_dsdt();
    uint32_t tables[8];
    int n = 0;
    tables[n++] = acpi_fadt(facs, dsdt);
    tables[n++] = acpi_madt();
    if (g_tpm) tables[n++] = acpi_tpm2();
    if (g_tpm) tables[n++] = acpi_ssdt_tpm_ppi();
    tables[n++] = acpi_spcr();
    if (gpa_hot.size) tables[n++] = acpi_srat();

    uint32_t rsdt = acpi_begin("RSDT", 1);
    for (int i = 0; i < n; i++) acpi_ptr(tables[i], 4);
    acpi_end(rsdt);
    uint32_t xsdt = acpi_begin("XSDT", 1);
    for (int i = 0; i < n; i++) acpi_ptr(tables[i], 8);
    acpi_end(xsdt);

    uint8_t *p = acpi_rsdp;
    memcpy(p, "RSD PTR ", 8);
    memcpy(p + 9, "VSLOP ", 6);
    p[15] = 2;                            /* ACPI 2.0+: has the XSDT fields */
    memcpy(p + 16, &rsdt, 4);
    acpi_ptrs[acpi_nptrs++] = (AcpiPtr){ 1, 16, 4 };
    p[20] = 36;
    memcpy(p + 24, &xsdt, 4);
    acpi_ptrs[acpi_nptrs++] = (AcpiPtr){ 1, 24, 8 };
}

/* Add `base` to every pointer, then fill in the checksums. */
static void acpi_relocate(uint8_t *tables, uint8_t *rsdp, uint64_t base)
{
    for (int i = 0; i < acpi_nptrs; i++) {
        uint8_t *at = (acpi_ptrs[i].in_rsdp ? rsdp : tables) + acpi_ptrs[i].off;
        uint64_t v = 0;
        memcpy(&v, at, acpi_ptrs[i].size);
        v += base;
        memcpy(at, &v, acpi_ptrs[i].size);
    }
    for (int i = 0; i < acpi_nsums; i++) {
        uint8_t *t = tables + acpi_sums[i].start;
        t[9] = 0;
        t[9] = (uint8_t)-acpi_sum(t, acpi_sums[i].len);
    }
    rsdp[8] = 0; rsdp[8] = (uint8_t)-acpi_sum(rsdp, 20);     /* ACPI 1.0 part */
    rsdp[32] = 0; rsdp[32] = (uint8_t)-acpi_sum(rsdp, 36);   /* all of it */
}

/* For a UEFI firmware: the tables as fw_cfg files, and etc/table-loader,
 * the commands to allocate both files, link and checksum them. */
void acpi_fwcfg_files(void (*add)(const char *, const void *, uint32_t))
{
    static uint8_t ld[(2 + 64 + 16 + 2) * 128];
    int n = 0;
    if (!g_apic) return;
    acpi_build();
    memset(ld, 0, sizeof ld);
#define LD (ld + n * 128)
    /* ALLOCATE: file, alignment, zone (1 = anywhere, 2 = F segment) */
    LD[0] = 1; strcpy((char *)LD + 4, "etc/acpi/rsdp");   LD[60] = 16; LD[64] = 2; n++;
    LD[0] = 1; strcpy((char *)LD + 4, "etc/acpi/tables"); LD[60] = 64; LD[64] = 1; n++;
    /* ADD_POINTER: destination file, source file, offset, size */
    for (int i = 0; i < acpi_nptrs; i++) {
        LD[0] = 2;
        strcpy((char *)LD + 4, acpi_ptrs[i].in_rsdp ? "etc/acpi/rsdp" : "etc/acpi/tables");
        strcpy((char *)LD + 60, "etc/acpi/tables");
        memcpy(LD + 116, &acpi_ptrs[i].off, 4);
        LD[120] = acpi_ptrs[i].size;
        n++;
    }
    /* ADD_CHECKSUM: file, checksum offset, start, length */
    for (int i = 0; i < acpi_nsums; i++) {
        uint32_t c = acpi_sums[i].start + 9;
        LD[0] = 3; strcpy((char *)LD + 4, "etc/acpi/tables");
        memcpy(LD + 60, &c, 4); memcpy(LD + 64, &acpi_sums[i].start, 4); memcpy(LD + 68, &acpi_sums[i].len, 4);
        n++;
    }
    { uint32_t c = 8, s = 0, l = 20;
      LD[0] = 3; strcpy((char *)LD + 4, "etc/acpi/rsdp");
      memcpy(LD + 60, &c, 4); memcpy(LD + 64, &s, 4); memcpy(LD + 68, &l, 4); n++; }
    { uint32_t c = 32, s = 0, l = 36;
      LD[0] = 3; strcpy((char *)LD + 4, "etc/acpi/rsdp");
      memcpy(LD + 60, &c, 4); memcpy(LD + 64, &s, 4); memcpy(LD + 68, &l, 4); n++; }
#undef LD
    add("etc/acpi/rsdp", acpi_rsdp, sizeof acpi_rsdp);
    add("etc/acpi/tables", acpi_buf, acpi_next);
    add("etc/table-loader", ld, (uint32_t)n * 128);
}

/* Built-in BIOS and Linux direct boot: the tables in guest memory. */
void acpi_tables_write(void)
{
    if (!g_apic) return;
    acpi_build();
    uint8_t *area = gpa_fixed(ACPI_AREA, acpi_next), *rsdp = gpa_fixed(ACPI_RSDP, sizeof acpi_rsdp);
    memcpy(area, acpi_buf, acpi_next);
    memcpy(rsdp, acpi_rsdp, sizeof acpi_rsdp);
    acpi_relocate(area, rsdp, ACPI_AREA);
}
