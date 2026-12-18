/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_fw_tables.c - the firmware tables the built-in BIOS leaves in guest
 * memory (MP table, ACPI, SMBIOS; src/dev/fseg_layout.h), read back the way
 * an operating system finds them, after machine_reset() on the stub machine
 * (tests/control_stub.h) for -smp 1..64:
 *  - "_MP_" and "RSD PTR " found by scanning the F segment, exactly once;
 *  - every checksum and length (MP floating pointer and configuration
 *    table, RSDP 1.0 and 2.0 parts, RSDT/XSDT and every table they list,
 *    both SMBIOS entry points);
 *  - the MP table's entries walk to its length and list every CPU;
 *  - the I/O APIC id fits the register's 4 bits and is the same in the
 *    register, the MP table (I/O APIC and every interrupt entry) and the
 *    MADT;
 *  - no two tables overlap, and none reaches the BIOS code areas.
 * Then PCI capabilities (D18): the id, next pointer and descriptive fields
 * of MSI and MSI-X capabilities stay put when a guest writes all ones over
 * them, on a fresh function with 40h-FFh writable and on every function
 * the machine has (xHCI, e1000e, virtio-vga).
 */
#include "control_stub.h"
#include "dev/fseg_layout.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d (smp %d): ", __LINE__, g_ncpu); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint8_t sum(uint32_t a, uint32_t n) { uint8_t s = 0; while (n--) s = (uint8_t)(s + rd8(a++)); return s; }

typedef struct { const char *what; uint32_t lo, n; } Range;
static Range rg[64];
static int nrg;
static void add_range(const char *what, uint32_t lo, uint32_t n)
{
    if (nrg < 64) rg[nrg++] = (Range){ what, lo, n };
    CHECK(lo >= 0xE0000 && lo + n <= 0x100000, "%s at %05x+%x outside E0000h-FFFFFh", what, lo, n);
}

/* Every 16-byte-aligned spot in the F segment that starts with sig. */
static int scan(const char *sig, uint32_t *at)
{
    int k = 0;
    for (uint32_t a = 0xF0000; a < 0x100000; a += 16)
        if (!memcmp(gpa_fixed(a, 8), sig, strlen(sig))) { *at = a; k++; }
    return k;
}

static void check_mp(void)
{
    uint32_t fp = 0;
    CHECK(scan("_MP_", &fp) == 1, "one MP floating pointer");
    if (!fp) return;
    CHECK(sum(fp, 16) == 0 && rd8(fp + 8) == 1 && rd8(fp + 9) == 4, "MP floating pointer checksum/length/revision");
    add_range("MP floating pointer", fp, 16);
    uint32_t ct = rd32(fp + 4);
    CHECK(ct >= 0xE0000 && ct < 0x100000 - 44, "MP table address %x", ct);
    if (ct < 0xE0000 || ct >= 0x100000 - 44) return;
    CHECK(!memcmp(gpa_fixed(ct, 4), "PCMP", 4), "PCMP signature");
    uint32_t len = rd16(ct + 4), cnt = rd16(ct + 34);
    CHECK(len == MP_TABLE_SIZE(g_ncpu), "MP table length %u", len);
    if (ct + len > 0x100000) return;
    add_range("MP table", ct, len);
    CHECK(sum(ct, len) == 0, "MP table checksum");
    CHECK(rd32(ct + 36) == 0xFEE00000u, "local APIC address");
    uint32_t o = 44, n = 0, cpus = 0, bsp = 0, ioapics = 0, bad_dst = 0;
    uint8_t id = 0xFF;
    while (o < len) {
        uint8_t ty = rd8(ct + o);
        uint32_t el = ty == 0 ? 20 : 8;
        if (ty > 4 || o + el > len) break;
        if (ty == 0) {
            CHECK(rd8(ct + o + 1) == cpus && (rd8(ct + o + 3) & 1), "CPU entry %u: id and enabled", cpus);
            if (rd8(ct + o + 3) & 2) bsp++;
            cpus++;
        }
        if (ty == 2) { ioapics++; id = rd8(ct + o + 1); CHECK(rd32(ct + o + 4) == 0xFEC00000u, "I/O APIC address"); }
        if (ty == 3 && rd8(ct + o + 6) != id) bad_dst++;
        o += el; n++;
    }
    CHECK(o == len && n == cnt, "entries walk to the length (%u/%u) and count (%u/%u)", o, len, n, cnt);
    CHECK(cpus == (uint32_t)g_ncpu && bsp == 1, "%u CPUs, %u boot processors", cpus, bsp);
    CHECK(ioapics == 1 && bad_dst == 0, "one I/O APIC, every interrupt entry to it");
    CHECK(id <= 14 && id == ioapic_id(g_ncpu), "MP I/O APIC id %u", id);
    /* the register says the same */
    mmio_write(IOAPIC_BASE, 4, 0);
    CHECK((mmio_read(IOAPIC_BASE + 0x10, 4) >> 24) == id, "I/O APIC ID register");
    CHECK(ioapic_id(g_ncpu) <= 0x0F && (g_ncpu > 14 || ioapic_id(g_ncpu) >= g_ncpu), "I/O APIC id clear of the CPUs' when it can be");
}

static void check_acpi_table(uint32_t a, const char *what)
{
    CHECK(a >= 0xE0000 && a < 0xF0000, "%s at %x", what, a);
    if (a < 0xE0000 || a >= 0xF0000) return;
    uint32_t len = rd32(a + 4);
    CHECK(len >= 36 && a + len <= 0xF0000, "%s length %u", what, len);
    if (len < 36 || a + len > 0xF0000) return;
    CHECK(sum(a, len) == 0, "%.4s checksum", (const char *)gpa_fixed(a, 4));
    add_range(what, a, len);
    if (!memcmp(gpa_fixed(a, 4), "FACP", 4)) {
        uint32_t d = rd32(a + 40), fc = rd32(a + 36);
        if (d) check_acpi_table(d, "DSDT");
        if (fc) {   /* FACS: no checksum */
            CHECK(!memcmp(gpa_fixed(fc, 4), "FACS", 4), "FACS");
            add_range("FACS", fc, rd32(fc + 4));
        }
    }
    if (!memcmp(gpa_fixed(a, 4), "APIC", 4)) {
        uint32_t o = 44, cpus = 0, ioapics = 0;
        while (o + 2 <= len) {
            uint8_t ty = rd8(a + o), el = rd8(a + o + 1);
            if (el < 2 || o + el > len) break;
            if (ty == 0) { CHECK(rd8(a + o + 3) == cpus, "MADT CPU %u", cpus); cpus++; }
            if (ty == 1) { ioapics++; CHECK(rd8(a + o + 2) == ioapic_id(g_ncpu), "MADT I/O APIC id %u", rd8(a + o + 2)); }
            o += el;
        }
        CHECK(o == len && cpus == (uint32_t)g_ncpu && ioapics == 1, "MADT walks: %u CPUs, %u I/O APICs", cpus, ioapics);
    }
}

static void check_acpi(void)
{
    uint32_t r = 0;
    CHECK(scan("RSD PTR ", &r) == 1, "one RSDP");
    if (!r) return;
    CHECK(sum(r, 20) == 0 && rd8(r + 15) == 2 && rd32(r + 20) == 36 && sum(r, 36) == 0, "RSDP checksums, revision, length");
    add_range("RSDP", r, 36);
    uint32_t rsdt = rd32(r + 16);
    uint32_t xsdt = (uint32_t)(rd32(r + 24) | (uint64_t)rd32(r + 28) << 32);
    check_acpi_table(rsdt, "RSDT");
    uint32_t n = (rd32(rsdt + 4) - 36) / 4;
    for (uint32_t i = 0; i < n && i < 32; i++) check_acpi_table(rd32(rsdt + 36 + 4 * i), "RSDT entry");
    if (xsdt && xsdt != rsdt) {   /* the same tables again: only the XSDT itself is new */
        uint32_t a = xsdt, len = rd32(a + 4);
        CHECK(len >= 36 && sum(a, len) == 0, "XSDT checksum");
        add_range("XSDT", a, len);
    }
}

static void check_smbios(void)
{
    uint32_t e3 = 0, e2 = 0;
    CHECK(scan("_SM3_", &e3) == 1 && scan("_SM_", &e2) == 1, "one entry point of each kind");
    if (!e3 || !e2) return;
    CHECK(sum(e3, rd8(e3 + 6)) == 0 && rd8(e3 + 6) == 24, "SMBIOS 3.0 entry point checksum");
    CHECK(sum(e2, rd8(e2 + 5)) == 0 && rd8(e2 + 5) == 31 && sum(e2 + 16, 15) == 0, "SMBIOS 2.1 entry point checksums");
    add_range("SMBIOS 3.0 entry point", e3, 24);
    add_range("SMBIOS 2.1 entry point", e2, 31);
    uint32_t t = (uint32_t)rd32(e3 + 16), n = rd32(e3 + 12);
    CHECK(t == rd32(e2 + 24) && n == rd16(e2 + 22) && n <= FSEG_SMB_TABLE_MAX, "SMBIOS table %x+%x", t, n);
    add_range("SMBIOS structures", t, n);
}

static void check_layout(void)
{
    nrg = 0;
    add_range("BIOS interrupt stubs and data", 0xF0100, FSEG_BIOS_FAST + FSEG_BIOS_FAST_MAX - 0xF0100);
    check_mp();
    check_acpi();
    check_smbios();
    for (int i = 0; i < nrg; i++)
        for (int j = i + 1; j < nrg; j++)
            CHECK(rg[i].lo + rg[i].n <= rg[j].lo || rg[j].lo + rg[j].n <= rg[i].lo,
                  "%s (%05x+%x) overlaps %s (%05x+%x)", rg[i].what, rg[i].lo, rg[i].n, rg[j].what, rg[j].lo, rg[j].n);
}

/* ---- PCI capabilities */
static uint32_t cfg_rd(const PciFn *f, int off)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)f->dev << 11 | (uint32_t)f->fn << 8 | (uint32_t)(off & 0xFC));
    return bus_in(0xCFC, 4);
}
static void cfg_wr(const PciFn *f, int off, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)f->dev << 11 | (uint32_t)f->fn << 8 | (uint32_t)(off & 0xFC));
    bus_out(0xCFC, 4, v);
}
/* Write all ones over the capability's read-only dwords, then check them
 * and the rest of the list unchanged; put back what was writable. */
static int check_caps(const PciFn *f, const char *what)
{
    int ncap = 0;
    if (!(f->cfg[0x06] & 0x10)) return 0;
    uint8_t at = f->cfg[0x34];
    for (int guard = 0; at && guard < 48; guard++, ncap++) {
        uint8_t id = f->cfg[at];
        uint32_t d0 = cfg_rd(f, at), d1 = cfg_rd(f, at + 4), d2 = cfg_rd(f, at + 8);
        cfg_wr(f, at, 0xFFFFFFFFu);
        uint32_t n0 = cfg_rd(f, at);
        CHECK((n0 & 0xFFFF) == (d0 & 0xFFFF), "%s cap %02x at %02x: id/next %04x -> %04x", what, id, at, d0 & 0xFFFF, n0 & 0xFFFF);
        if (id == 0x11) {   /* MSI-X: table size and the table/PBA BIR+offset */
            CHECK(((n0 >> 16) & 0x7FF) == ((d0 >> 16) & 0x7FF), "%s MSI-X table size", what);
            cfg_wr(f, at + 4, 0xFFFFFFFFu); cfg_wr(f, at + 8, 0xFFFFFFFFu);
            CHECK(cfg_rd(f, at + 4) == d1 && cfg_rd(f, at + 8) == d2, "%s MSI-X table/PBA location", what);
        }
        if (id == 0x05) CHECK(((n0 >> 16) & 0xFFFE) == ((d0 >> 16) & 0xFFFE), "%s MSI message control (read-only part)", what);
        cfg_wr(f, at, d0);
        at = f->cfg[at + 1];
    }
    CHECK(at == 0, "%s capability list ends", what);
    return ncap;
}

static void check_pci(void)
{
    /* a fresh function: 40h-FFh writable, then the capabilities added */
    PciFn *f = pci_fn_new(0x1E, 0, 0x1234, 0x5678, 0xFF000000u, 0);
    static PciMsix mx;
    pci_add_msi(f, 0x40);
    pci_add_msix(f, &mx, 0x60, 4, 0, 0x1000, 0x1800);
    CHECK(check_caps(f, "fresh function") == 2, "two capabilities");
    /* MSI still works: enable and address/data take writes */
    cfg_wr(f, 0x40, cfg_rd(f, 0x40) | 0x10000u);
    cfg_wr(f, 0x44, 0xFEE01000u);
    CHECK(pci_msi_on(f) && cfg_rd(f, 0x44) == 0xFEE01000u, "MSI enable and address writable");
    cfg_wr(f, 0x60, cfg_rd(f, 0x60) | 0xC0000000u);
    CHECK(pci_msix_on(f), "MSI-X enable writable");
    int total = 0;
    for (int i = 0; i < pci_nfns; i++) {
        char what[32];
        snprintf(what, sizeof what, "%02x.%x %04x:%04x", pci_fns[i].dev, pci_fns[i].fn,
                 pci_fns[i].cfg[0] | pci_fns[i].cfg[1] << 8, pci_fns[i].cfg[2] | pci_fns[i].cfg[3] << 8);
        total += check_caps(&pci_fns[i], what);
    }
    CHECK(total >= 8, "capabilities on the machine's functions: %d", total);
}

int main(void)
{
    /* the stub machine with xHCI (MSI), e1000e (MSI, its own PM and PCIe
     * capabilities) and virtio-vga (virtio's capabilities, MSI-X) */
    g_net = 1; g_net_virtio = 0; g_vga_virtio = 1;
    stub_machine(1);
    for (int n = 1; n <= MP_MAX_CPUS; n++) {
        g_ncpu = n;
        machine_reset();
        check_layout();
    }
    g_ncpu = 1;
    machine_reset();
    check_pci();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
