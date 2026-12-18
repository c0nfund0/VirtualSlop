// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * test_gdb.c - the GDB stub (src/ctl/gdbstub.c) without a hypervisor: packets
 * through a control connection on the stub platform (tests/control_stub.h),
 * whose CPUs "run" by moving RIP through guest RAM. Checks framing and
 * checksums, malformed and oversized packets, the register layout against
 * the target description, memory through page tables of every kind,
 * breakpoint bookkeeping (memory restored, shadowed reads, the guest's own
 * INT3), stop/continue/step/^C with two CPUs, detach and reset.
 *
 *   test_gdb XMLFILE    writes the target description there for
 *                       tests/test_gdb.sh to parse
 */
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static CtlConn conn;
static int conn_open;

static const char *feed(const void *p, size_t n)
{
    stub_out_n = 0;
    if (stub_out) stub_out[0] = 0;
    conn_open = ctl_feed(&conn, (const uint8_t *)p, n);
    return stub_out ? (const char *)stub_out : "";
}
/* Send one packet with a good checksum. */
static const char *pkt(const char *body)
{
    static char b[GDB_PKT_MAX * 2 + 16];
    unsigned sum = 0;
    for (const char *q = body; *q; q++) sum += (uint8_t)*q;
    snprintf(b, sizeof b, "$%s#%02x", body, sum & 255);
    return feed(b, strlen(b));
}
/* The body of the (last) packet in a reply, checksum checked; NULL if none. */
static char *body(const char *r)
{
    static char b[GDB_PKT_MAX * 2 + 16];
    const char *d = strrchr(r, '$');
    if (!d) return NULL;
    const char *h = strchr(d, '#');
    if (!h || strlen(h) < 3) return NULL;
    unsigned sum = 0, want;
    for (const char *q = d + 1; q < h; q++) sum += (uint8_t)*q;
    if (sscanf(h + 1, "%2x", &want) != 1 || want != (sum & 255)) return NULL;
    size_t n = (size_t)(h - d - 1);
    memcpy(b, d + 1, n);
    b[n] = 0;
    return b;
}
static const char *q(const char *s) { const char *r = pkt(s); char *b = body(r); return b ? b : "(no packet)"; }
static int eq(const char *a, const char *b) { return !strcmp(a, b); }
static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static void w64(uint64_t a, uint64_t v) { gpa_write(a, &v, 8); }
static void w32(uint64_t a, uint32_t v) { gpa_write(a, &v, 4); }
static uint8_t r8(uint64_t a) { uint8_t v = 0; gpa_read(a, &v, 1); return v; }

/* Page tables for each paging mode, all in the 2 MB of stub RAM. */
static void test_paging(void)
{
    GdbRegs r;
    uint64_t pa, left;
    memset(&r, 0, sizeof r);
    CHECK(gdb_v2p(&r, 0x1234, &pa, &left) && pa == 0x1234 && left == 0x1000 - 0x234, "no paging");
    CHECK(!gdb_v2p(&r, 0x100000000ull, &pa, &left), "no paging: above 4 GB");

    /* 32-bit: PD at 0x20000, PT at 0x21000; 4 KB page va 0x00403000 -> 0x150000;
     * a 4 MB PSE page at va 0x00800000 (PDE 2) -> 0x00C00000 + PSE-36 bits 0x3 << 32 */
    memset(gpa_ptr(0x20000, 0x2000), 0, 0x2000);
    w32(0x20000 + 1 * 4, 0x21000 | 1);
    w32(0x21000 + 3 * 4, 0x150000 | 1);
    w32(0x20000 + 2 * 4, 0x00C00000u | (3u << 13) | 0x80 | 1);
    r.cr0 = 0x80000001; r.cr3 = 0x20000;
    CHECK(gdb_v2p(&r, 0x00403456, &pa, &left) && pa == 0x150456 && left == 0x1000 - 0x456, "32-bit 4K: %llx", (unsigned long long)pa);
    CHECK(!gdb_v2p(&r, 0x00404000, &pa, &left), "32-bit: PTE not present");
    CHECK(!gdb_v2p(&r, 0x00800000, &pa, &left), "32-bit: PS without CR4.PSE is a table (outside RAM)");
    r.cr4 = 0x10;
    CHECK(gdb_v2p(&r, 0x00812345, &pa, &left) && pa == 0x300C12345ull && left == 0x400000 - 0x12345, "PSE-36: %llx", (unsigned long long)pa);
    CHECK(!gdb_v2p(&r, 0xC0000000u, &pa, &left), "32-bit: PDE not present");

    /* PAE: PDPT at 0x22000, PD 0x23000, PT 0x24000 */
    memset(gpa_ptr(0x22000, 0x3000), 0, 0x3000);
    w64(0x22000 + 3 * 8, 0x23000 | 1);                       /* va 0xC0000000.. */
    w64(0x23000 + 1 * 8, 0x24000 | 1);                       /* va 0xC0200000 */
    w64(0x24000 + 5 * 8, 0x8000000000160000ull | 1);         /* NX bit set: still the address */
    w64(0x23000 + 2 * 8, 0x00400000 | 0x80 | 1);             /* va 0xC0400000: 2 MB page */
    r.cr3 = 0x22000; r.cr4 = 0x20;
    CHECK(gdb_v2p(&r, 0xC0205010, &pa, &left) && pa == 0x160010, "PAE 4K: %llx", (unsigned long long)pa);
    CHECK(gdb_v2p(&r, 0xC0412345, &pa, &left) && pa == 0x412345 && left == 0x200000 - 0x12345, "PAE 2M");
    CHECK(!gdb_v2p(&r, 0x40000000, &pa, &left), "PAE: PDPTE not present");

    /* 4-level: PML4 0x30000, PDPT 0x31000, PD 0x32000, PT 0x33000.
     * 0xffffffff81000000 -> 0x170000 (4K), 0xffffffff81200000 -> 2M page at
     * 0x600000, 0x0000008000000000 (PML4 1) PDPT entry 0 -> 1 GB page at 0x40000000 */
    memset(gpa_ptr(0x30000, 0x5000), 0, 0x5000);
    w64(0x30000 + 511 * 8, 0x31000 | 3);
    w64(0x31000 + 510 * 8, 0x32000 | 3);
    w64(0x32000 + 8 * 8, 0x33000 | 3);
    w64(0x33000 + 0 * 8, 0x170000 | 3);
    w64(0x32000 + 9 * 8, 0x600000 | 0x80 | 0x1000 | 3);      /* PAT bit 12 is not address */
    w64(0x30000 + 1 * 8, 0x34000 | 3);
    w64(0x34000, 0x40000000 | 0x80 | 3);
    r.cr3 = 0x30000; r.cr4 = 0x20; r.efer = 0x500;
    CHECK(gdb_v2p(&r, 0xffffffff81000abcull, &pa, &left) && pa == 0x170abc, "4-level 4K: %llx", (unsigned long long)pa);
    CHECK(gdb_v2p(&r, 0xffffffff81212345ull, &pa, &left) && pa == 0x612345, "4-level 2M: %llx", (unsigned long long)pa);
    CHECK(gdb_v2p(&r, 0x0000008012345678ull, &pa, &left) && pa == 0x52345678 && left == 0x40000000 - 0x12345678, "4-level 1G");
    CHECK(!gdb_v2p(&r, 0x0000800000000000ull, &pa, &left), "not canonical");
    CHECK(!gdb_v2p(&r, 0xffffffff81001000ull, &pa, &left), "4-level: PTE not present");
    /* 5-level: PML5 0x35000 entry 511 -> the PML4 above */
    memset(gpa_ptr(0x35000, 0x1000), 0, 0x1000);
    w64(0x35000 + 511 * 8, 0x30000 | 3);
    r.cr3 = 0x35000; r.cr4 = 0x1020;
    CHECK(gdb_v2p(&r, 0xffffffff81000abcull, &pa, &left) && pa == 0x170abc, "5-level");
    CHECK(!gdb_v2p(&r, 0xffffffff81000abcull & 0x00ffffffffffffffull, &pa, &left), "5-level not canonical");
    /* page tables pointing outside RAM */
    r.cr3 = 0x7FFFFFFFF000ull; r.cr4 = 0x20;
    CHECK(!gdb_v2p(&r, 0xffffffff81000000ull, &pa, &left), "tables outside RAM");
    w64(0x30000 + 2 * 8, 0x000FFFFFFFFFF000ull | 1);
    r.cr3 = 0x30000;
    CHECK(!gdb_v2p(&r, 0x0000010000000000ull, &pa, &left), "PML4E to the top of the address space");
}

/* CPU 0 in 64-bit mode with the 4-level tables above; CPU 1 in real mode. */
static void setup_cpus(void)
{
    memset(stub_gr, 0, sizeof stub_gr);
    GdbRegs *r = &stub_gr[0];
    for (int i = 0; i < 16; i++) r->gpr[i] = 0x1000 + (uint64_t)i;
    r->rip = 0xffffffff81000000ull; r->rflags = 0x246;
    r->cr0 = 0x80050033; r->cr3 = 0x30000; r->cr4 = 0x20; r->efer = 0xD01; r->cr2 = 0xdead; r->cr8 = 2;
    r->sel[0] = 0x10; r->sel[1] = 0x18; r->base[4] = 0x7000; r->base[5] = 0xffff888000000000ull; r->k_gs_base = 0x55;
    r->bits = 64;
    memset(gpa_ptr(0x170000, 0x1000), 0x90, 0x1000);         /* nops */
    memcpy(gpa_ptr(0x170100, 16), "vslop-gdb-test", 15);
    GdbRegs *a = &stub_gr[1];
    a->rip = 0x7c00; a->rflags = 2; a->bits = 16; a->sel[0] = 0; a->cr0 = 0x10;
    memset(gpa_ptr(0x7c00, 0x200), 0x90, 0x200);
}

static void attach(void)
{
    ctl_conn_init(&conn, stub_send, 0);
    char t[160];
    snprintf(t, sizeof t, "%s\ngdb\n", ctl_cfg.token);
    const char *r = feed(t, strlen(t));
    CHECK(strstr(r, "OK gdb: 2 CPUs stopped") && conn.gdb && gdb_hold && ctl_parked[0] && ctl_parked[1], "attach: %s", r);
}

static void test_framing(void)
{
    attach();
    const char *r = pkt("?");
    CHECK(starts(r, "+$") && body(r) && eq(body(r), "T05thread:1;"), "?: %s", r);
    r = feed("$?#00", 5);
    CHECK(eq(r, "-"), "bad checksum: %s", r);
    r = feed("$?#zz", 5);
    CHECK(starts(r, "-"), "checksum not hex: %s", r);
    r = feed("+", 1);
    CHECK(stub_out_n == 0, "ack: no reply");
    r = feed("-", 1);
    CHECK(eq(body(r), "T05thread:1;"), "nak: the last packet again: %s", r);
    r = feed("$junk$?#3f", 10);
    CHECK(eq(body(r), "T05thread:1;"), "$ starts over: %s", r);
    r = feed("\x03", 1);
    CHECK(stub_out_n == 0, "^C while stopped: nothing");
    /* split anywhere */
    const char *t = "$qC#b4";
    for (const char *p = t; *p; p++) r = feed(p, 1);
    CHECK(eq(body(r), "QC1"), "byte at a time: %s", r);
    /* over-long packet: acked, refused, the session goes on */
    static char big[GDB_PKT_MAX + 100];
    memset(big, 'm', sizeof big);
    big[0] = '$';
    unsigned sum = 0;
    for (size_t i = 1; i < sizeof big; i++) sum += (uint8_t)big[i];
    char tail[4];
    snprintf(tail, sizeof tail, "#%02x", sum & 255);
    feed(big, sizeof big);
    r = feed(tail, 3);
    CHECK(eq(body(r), "E16") && conn_open, "too long: %s", r);
    CHECK(eq(q(""), ""), "empty packet: empty reply");
    CHECK(eq(q("vMustReplyEmpty"), ""), "unknown v packet");
    CHECK(eq(q("X100,1:a"), ""), "X: not supported (gdb uses M)");
    CHECK(eq(q("!"), ""), "unknown packet");
    r = pkt("qSupported:multiprocess+;swbreak+");
    CHECK(strstr(body(r), "PacketSize=4000") && strstr(body(r), "qXfer:features:read+"), "qSupported: %s", r);
    CHECK(eq(q("qAttached"), "1"), "qAttached");
    CHECK(eq(q("qfThreadInfo"), "m1,2") && eq(q("qsThreadInfo"), "l"), "threads");
    CHECK(eq(q("T2"), "OK") && eq(q("T3"), "E01") && eq(q("T0"), "OK") && eq(q("Tx"), "E01"), "thread alive");
    CHECK(eq(q("Hg2"), "OK") && eq(q("qC"), "QC2") && eq(q("Hg0"), "OK") && eq(q("qC"), "QC2"), "Hg");
    CHECK(eq(q("Hg3"), "E16") && eq(q("Hx1"), "E16") && eq(q("Hg"), "E16") && eq(q("Hg1z"), "E16"), "bad H");
    CHECK(eq(q("Hc-1"), "OK") && eq(q("Hg1"), "OK"), "Hc");
    CHECK(eq(q("qThreadExtraInfo,2"), "43505520312c2031362d626974"), "extra info: CPU 1, 16-bit");
    CHECK(eq(q("qThreadExtraInfo,3"), "E16") && eq(q("qThreadExtraInfo,-1"), "E16"), "extra info bad");
    /* no ack mode */
    r = pkt("QStartNoAckMode");
    CHECK(starts(r, "+$OK#"), "noack: acked once: %s", r);
    r = pkt("qC");
    CHECK(starts(r, "$QC1#"), "noack: no +: %s", r);
    r = feed("$qC#00", 6);
    CHECK(stub_out_n == 0, "noack: bad checksum dropped quietly");
    r = feed("-", 1);
    CHECK(stub_out_n == 0, "noack: - ignored");
    gdbc.noack = 0;
}

static void test_xml(const char *path)
{
    /* in pieces, as gdb asks for it */
    char got[sizeof GDB_XML + 64];
    size_t n = 0;
    for (unsigned off = 0; ; off += 300) {
        char b[64];
        snprintf(b, sizeof b, "qXfer:features:read:target.xml:%x,12c", off);
        const char *r = body(pkt(b));
        CHECK(r && (r[0] == 'm' || r[0] == 'l'), "xfer: %s", r ? r : "-");
        if (!r) break;
        memcpy(got + n, r + 1, strlen(r + 1));
        n += strlen(r + 1);
        if (r[0] == 'l' || n > sizeof GDB_XML) break;
    }
    got[n] = 0;
    CHECK(n == sizeof GDB_XML - 1 && eq(got, GDB_XML), "xml reassembled (%u of %u)", (unsigned)n, (unsigned)sizeof GDB_XML - 1);
    CHECK(eq(q("qXfer:features:read:target.xml:ffff,10"), "l"), "xfer past the end");
    CHECK(eq(q("qXfer:features:read:other.xml:0,10"), "E00"), "xfer other annex");
    CHECK(eq(q("qXfer:features:read:target.xml:0"), "E16") && eq(q("qXfer:features:read:target.xml:0,1x"), "E16"), "xfer bad");
    CHECK(eq(q("qXfer:features:read:target.xml:fffffffffffffffff,1"), "E16"), "xfer offset too long");
    if (path) { FILE *f = fopen(path, "w"); if (f) { fputs(GDB_XML, f); fclose(f); } }
    /* the layout: as many registers, of the sizes the XML says */
    int regs = 0, bytes = 0;
    for (const char *p = GDB_XML; (p = strstr(p, "<reg ")); p++) {
        const char *bs = strstr(p, "bitsize=\"");
        regs++;
        bytes += atoi(bs + 9) / 8;
        CHECK(gdb_reg_size(regs - 1) == atoi(bs + 9) / 8, "register %d size", regs - 1);
    }
    CHECK(regs == GDB_NREGS && bytes == 608, "%d registers, %d bytes", regs, bytes);
}

static void test_regs(void)
{
    CHECK(eq(q("Hg1"), "OK"), "Hg1");
    const char *g = q("g");
    CHECK(strlen(g) == 1216, "g length %u", (unsigned)strlen(g));
    /* rax rbx rcx rdx ... in gdb's order from CtlRegs' order */
    CHECK(starts(g, "0010000000000000" "0310000000000000" "0110000000000000" "0210000000000000"
                    "0610000000000000" "0710000000000000" "0510000000000000" "0410000000000000"
                    "0810000000000000"), "g: gprs %.64s", g);
    CHECK(!strncmp(g + 256, "00000081ffffffff" "46020000" "10000000" "18000000", 40), "g: rip eflags cs ss: %.40s", g + 256);
    CHECK(eq(q("p10"), "00000081ffffffff") && eq(q("p11"), "46020000") && eq(q("p12"), "10000000"), "p rip eflags cs");
    CHECK(eq(q("p39"), "0070000000000000") && eq(q("p3a"), "000000008088ffff") && eq(q("p3b"), "5500000000000000"), "p fs_base gs_base k_gs_base");
    CHECK(eq(q("p3c"), "3300058000000000") && eq(q("p3d"), "adde000000000000") && eq(q("p3e"), "0000030000000000"), "p cr0 cr2 cr3");
    CHECK(eq(q("p40"), "0200000000000000") && eq(q("p41"), "010d000000000000"), "p cr8 efer");
    CHECK(eq(q("p18"), "00000000000000000000") && eq(q("p28"), "00000000000000000000000000000000"), "p st0 xmm0: zero");
    CHECK(eq(q("p42"), "E16") && eq(q("p"), "E16") && eq(q("p1x"), "E16") && eq(q("p11111111111111111"), "E16"), "p bad");
    /* P */
    CHECK(eq(q("P0=efbeadde00000000"), "OK") && eq(q("p0"), "efbeadde00000000"), "P rax");
    CHECK(eq(q("P11=00010000"), "OK") && gdb.cpu[0].r.rflags == 0x102 && eq(q("p11"), "02010000"), "P eflags keeps bit 1");
    CHECK(eq(q("P12=08000000"), "E01") && eq(q("P0=1234"), "E16") && eq(q("P0"), "E16") && eq(q("P0=zz00000000000000"), "E16"),
          "P read-only, bad");
    /* G round trip: back what g gave, with rbx changed */
    static char G[1300];
    g = q("g");
    snprintf(G, sizeof G, "G%s", g);
    memcpy(G + 1 + 16, "7766554433221100", 16);
    CHECK(eq(q(G), "OK"), "G");
    CHECK(eq(q("p1"), "7766554433221100") && eq(q("p0"), "efbeadde00000000"), "G took rbx");
    G[1215] = 0;
    CHECK(eq(q(G), "E16"), "G short");
    CHECK(eq(q("G00"), "E16"), "G tiny");
    /* written into the CPU when it runs again */
    CHECK(gdb.cpu[0].dirty && stub_gr[0].gpr[3] != 0x0011223344556677ull, "not yet in the CPU");
    CHECK(eq(q("Hg2"), "OK") && eq(q("p10"), "007c000000000000"), "CPU 2's rip");
    CHECK(eq(q("Hg1"), "OK"), "back to 1");
}

static void test_memory(void)
{
    CHECK(eq(q("mffffffff81000100,e"), "76736c6f702d6764622d74657374"), "m through 4-level tables");
    CHECK(eq(q("mffffffff81000ffe,4"), "9090"), "m stops at an unmapped page: partial");
    CHECK(eq(q("mffffffff81001000,4"), "E0e"), "m unmapped");
    CHECK(eq(q("m0,0"), ""), "m zero bytes");
    char b[64];
    snprintf(b, sizeof b, "mffffffff81000000,%x", GDB_MEM_MAX + 1);
    CHECK(eq(q(b), "E16"), "m too long");
    snprintf(b, sizeof b, "mffffffff81000000,%x", GDB_MEM_MAX);
    CHECK(strlen(q(b)) == 2 * 0x1000, "m max: partial at the page end");
    CHECK(eq(q("m1,"), "E16") && eq(q("m,1"), "E16") && eq(q("m1;1"), "E16") && eq(q("m1,1x"), "E16") && eq(q("m11111111111111111,1"), "E16"), "m bad");
    CHECK(eq(q("Mffffffff81000100,2:4142"), "OK") && r8(0x170100) == 0x41 && r8(0x170101) == 0x42, "M");
    CHECK(eq(q("Mffffffff81000100,2:41"), "E16") && eq(q("Mffffffff81000100,2"), "E16") && eq(q("Mffffffff81000100,1:4g"), "E16"), "M bad");
    CHECK(eq(q("Mffffffff81000fff,2:0102"), "E0e") && r8(0x170fff) == 0x01, "M partial: E, first byte written");
    memset(gpa_ptr(0x170ff0, 16), 0x90, 16);
    /* physical */
    const char *r = pkt("qRcmd,70687973");                    /* "phys" */
    CHECK(strstr(r, "$O") && eq(body(r), "OK") && gdbc.phys, "monitor phys: %s", r);
    CHECK(eq(q("m170100,2"), "4142"), "m physical");
    snprintf(b, sizeof b, "m%x,4", (2u << 20) - 2);
    CHECK(eq(q(b), "0000"), "m physical: partial at the end of RAM");
    CHECK(eq(q("mfffffffffffffffe,4"), "E0e"), "m physical: top of the address space");
    CHECK(eq(q("Mfffffffffffffff0,10:00000000000000000000000000000000"), "E0e"), "M physical: not RAM");
    r = pkt("qRcmd,76697274");                                 /* "virt" */
    CHECK(eq(body(r), "OK") && !gdbc.phys, "monitor virt");
    r = pkt("qRcmd,7632702066666666666666663831303030313030");   /* "v2p ffffffff81000100" */
    CHECK(strstr(r, "$O") && eq(body(r), "OK"), "monitor v2p: %s", r);
    {
        const char *o = strstr(r, "$O") + 2;
        char txt[200];
        size_t k = 0;
        while (o[0] != '#' && o[1] && k < sizeof txt - 1) { unsigned v; sscanf(o, "%2x", &v); txt[k++] = (char)v; o += 2; }
        txt[k] = 0;
        CHECK(strstr(txt, "-> physical 170100"), "v2p text: %s", txt);
    }
    r = pkt("qRcmd,7a");
    CHECK(eq(body(r), "OK") && strstr(r, "$O"), "unknown monitor command still OK");
    CHECK(eq(q("qRcmd,7"), "E16") && eq(q("qRcmd,7g"), "E16") && eq(q("qRcmd,0070"), "E16"), "qRcmd bad hex, NUL");
    static char longcmd[400];
    strcpy(longcmd, "qRcmd,");
    for (int i = 0; i < 150; i++) strcat(longcmd, "61");
    CHECK(eq(q(longcmd), "E16"), "qRcmd too long");
}

static void test_breakpoints(void)
{
    CHECK(eq(q("Z0,ffffffff81000040,1"), "OK") && r8(0x170040) == 0xCC && gdb.nsw == 1, "Z0");
    CHECK(eq(q("Z0,ffffffff81000040,1"), "OK") && gdb.nsw == 1, "Z0 twice: one");
    CHECK(eq(q("mffffffff8100003f,3"), "909090"), "m shows the original byte");
    CHECK(eq(q("Mffffffff81000040,1:c3"), "OK") && r8(0x170040) == 0xCC && gdb.sw[0].orig == 0xC3, "M under a breakpoint");
    CHECK(eq(q("mffffffff81000040,1"), "c3"), "... reads back");
    CHECK(eq(q("z0,ffffffff81000040,1"), "OK") && r8(0x170040) == 0xC3 && gdb.nsw == 0, "z0 restores");
    CHECK(eq(q("z0,ffffffff81000040,1"), "OK"), "z0 again: fine");
    gpa_ptr(0x170040, 1)[0] = 0x90;
    /* the guest wrote over it meanwhile: its byte stays */
    CHECK(eq(q("Z0,ffffffff81000041,1"), "OK"), "Z0");
    gpa_ptr(0x170041, 1)[0] = 0x55;
    CHECK(eq(q("z0,ffffffff81000041,1"), "OK") && r8(0x170041) == 0x55, "z0 after the guest's own write");
    gpa_ptr(0x170041, 1)[0] = 0x90;
    CHECK(eq(q("Z0,ffffffff81001000,1"), "E0e"), "Z0 unmapped");
    CHECK(eq(q("Z0,ffffffff81000040"), "E16") && eq(q("Z0,ffffffff81000040,11"), "E16") && eq(q("Z0ffffffff81000040,1"), "E16") &&
          eq(q("Z0,1,1;X1,0f"), "E0e") && eq(q("Z0,1,1x"), "E16"), "Z bad");
    CHECK(eq(q("Z3,1000,4"), "") && eq(q("Z5,1000,1"), "") && eq(q("Zf,1000,1"), ""), "Z3/Z5: not supported");
    /* table full */
    int ok = 1;
    for (int i = 0; i < GDB_SWBP_MAX; i++) {
        char b[64];
        snprintf(b, sizeof b, "Z0,ffffffff81000%03x,1", 0x200 + i);
        ok &= eq(q(b), "OK");
    }
    CHECK(ok && eq(q("Z0,ffffffff81000500,1"), "E1c"), "sw table full");
    for (int i = 0; i < GDB_SWBP_MAX; i++) {
        char b[64];
        snprintf(b, sizeof b, "z0,ffffffff81000%03x,1", 0x200 + i);
        q(b);
    }
    ok = gdb.nsw == 0;
    for (int i = 0x200; i < 0x300; i++) ok &= r8(0x170000 + (uint64_t)i) == 0x90;
    CHECK(ok, "all restored");
    /* hardware */
    CHECK(eq(q("Z1,ffffffff81000010,1"), "OK") && eq(q("Z2,ffffffff81000100,8"), "OK") && eq(q("Z4,1003,1"), "OK") &&
          eq(q("Z2,2000,4"), "OK"), "Z1 Z2 Z4");
    CHECK(gdb_dr7() == (0x100 | 1 | 4 | 16 | 64 | (0x0ull << 16) | (0x9ull << 20) | (0x3ull << 24) | (0xDull << 28)),
          "dr7 %llx", (unsigned long long)gdb_dr7());
    CHECK(eq(q("Z1,3000,1"), "E1c"), "5th debug register");
    CHECK(eq(q("Z2,1001,2"), "E16") && eq(q("Z2,1000,3"), "E16") && eq(q("Z2,1000,0"), "E16"), "misaligned / bad length");
    CHECK(eq(q("z2,2000,4"), "OK") && eq(q("z4,1003,1"), "OK") && eq(q("z2,ffffffff81000100,8"), "OK"), "z");
    CHECK(gdb_dr7() == (0x100 | 1), "dr7 after: %llx", (unsigned long long)gdb_dr7());
    CHECK(eq(q("z1,ffffffff81000010,1"), "OK") && gdb_dr7() == 0, "dr7 empty");
    /* capabilities */
    stub_caps = 0;
    CHECK(eq(q("Z0,ffffffff81000040,1"), "E01") && eq(q("Z1,ffffffff81000040,1"), "E01") && eq(q("s"), "E01"), "no caps");
    stub_caps = 7;
}

/* Let the stub CPUs run until gdb gets a stop reply. */
static const char *run_until_stop(void)
{
    for (int i = 0; i < 50; i++) {
        stub_out_n = 0;
        if (stub_out) stub_out[0] = 0;
        stub_cpus_pass();
        gdb_poll(&conn);
        if (stub_out_n) return body((const char *)stub_out);
    }
    return "(still running)";
}

static void test_run(void)
{
    CHECK(eq(q("Hg1"), "OK"), "Hg1");
    CHECK(eq(q("Z0,ffffffff81000080,1"), "OK"), "Z0");
    const char *r = pkt("c");
    CHECK(eq(r, "+") && gdbc.running && !gdb_hold, "c: no reply yet: %s", r);
    CHECK(eq(q("g"), "E05") && eq(q("m0,1"), "E05"), "packets while running");
    r = run_until_stop();
    CHECK(eq(r, "T05swbreak:;thread:1;"), "breakpoint: %s", r);
    CHECK(stub_gr[0].gpr[3] == 0x0011223344556677ull && stub_gr[0].gpr[0] == 0xdeadbeef, "G went in before it ran");
    CHECK(eq(q("p10"), "80000081ffffffff"), "rip on the breakpoint: %s", q("p10"));
    CHECK(stub_gr[1].rip > 0x7c00, "CPU 2 ran too");
    uint64_t rip1 = stub_gr[1].rip;
    /* the breakpoint stays in: continue hits it again, rip unchanged */
    r = pkt("c");
    r = run_until_stop();
    CHECK(eq(r, "T05swbreak:;thread:1;") && eq(q("p10"), "80000081ffffffff"), "again: %s", r);
    /* step CPU 1 off it: z0, vCont;s:1 - CPU 2 stays */
    rip1 = stub_gr[1].rip;
    CHECK(eq(q("z0,ffffffff81000080,1"), "OK"), "z0");
    r = pkt("vCont;s:1;c");
    r = run_until_stop();
    CHECK(eq(r, "T05thread:1;") && eq(q("p10"), "81000081ffffffff") && stub_gr[1].rip == rip1, "step: %s", r);
    CHECK(!gdb.cpu[0].step, "step done");
    /* WHP-style: RIP past the INT3 -> wound back */
    stub_bp_after = 1;
    CHECK(eq(q("Z0,ffffffff810000a0,1"), "OK"), "Z0");
    pkt("c");
    r = run_until_stop();
    CHECK(eq(r, "T05swbreak:;thread:1;") && eq(q("p10"), "a0000081ffffffff"), "rewound: %s / %s", r, q("p10"));
    stub_bp_after = 0;
    CHECK(eq(q("z0,ffffffff810000a0,1"), "OK"), "z0");
    /* the guest's own INT3 while a breakpoint of ours exists: given back */
    gpa_ptr(0x1700b0, 1)[0] = 0xCC;
    CHECK(eq(q("Z0,ffffffff810000c0,1"), "OK"), "Z0");
    int inj = stub_injected;
    pkt("c");
    r = run_until_stop();
    CHECK(eq(r, "T05swbreak:;thread:1;") && stub_injected == inj + 1 && eq(q("p10"), "c0000081ffffffff"), "guest INT3: %s", r);
    gpa_ptr(0x1700b0, 1)[0] = 0x90;
    CHECK(eq(q("z0,ffffffff810000c0,1"), "OK"), "z0");
    /* hardware execute breakpoint, on CPU 2 (real mode, linear 0x7e00) */
    CHECK(eq(q("Z1,7e00,1"), "OK"), "Z1");
    pkt("c");
    r = run_until_stop();
    CHECK(eq(r, "T05hwbreak:;thread:2;"), "hw breakpoint: %s", r);
    CHECK(eq(q("p10"), "007e000000000000"), "the stopped CPU's registers without an Hg (gdb sends none): %s", q("p10"));
    CHECK(eq(q("Hg2"), "OK") && eq(q("p10"), "007e000000000000"), "CPU 2 at 7e00");
    CHECK(eq(q("z1,7e00,1"), "OK") && eq(q("Hg1"), "OK"), "z1");
    /* ^C */
    pkt("c");
    stub_cpus_pass();
    r = feed("\x03", 1);
    r = stub_out_n ? body(r) : run_until_stop();
    CHECK(r && eq(r, "T02thread:1;"), "^C: %s", r ? r : "-");
    /* Hc + s, and s ADDR */
    CHECK(eq(q("Hc2"), "OK"), "Hc2");
    uint64_t a = stub_gr[1].rip;
    pkt("s");
    r = run_until_stop();
    CHECK(eq(r, "T05thread:2;") && stub_gr[1].rip == a + 1, "Hc2 s: %s", r);
    pkt("s7c00");
    r = run_until_stop();
    CHECK(eq(r, "T05thread:2;") && stub_gr[1].rip == 0x7c01, "s ADDR: %s", r);
    CHECK(eq(q("Hc-1"), "OK"), "Hc-1");
    CHECK(eq(q("sxyz"), "E16") && eq(q("vCont;x"), "E16") && eq(q("vCont;s:9"), "E16") && eq(q("vCont"), "") &&
          eq(q("vCont?"), "vCont;c;C;s;S") && eq(q("vCont;"), "E16") && eq(q("C"), "E16"), "bad resume packets");
    pkt("C05");
    r = run_until_stop();
    CHECK(eq(r, "(still running)"), "C05 runs");
    r = feed("\x03", 1);
    r = stub_out_n ? body(r) : run_until_stop();
    CHECK(r && starts(r, "T02"), "^C again: %s", r ? r : "-");
}

/* qRcmd with a text command; the reply after the "O..." output packet. */
static const char *mon(const char *cmd)
{
    char b[300];
    int n = snprintf(b, sizeof b, "qRcmd,");
    for (const char *p = cmd; *p; p++) n += snprintf(b + n, sizeof b - (size_t)n, "%02x", (unsigned char)*p);
    const char *r = pkt(b);
    return strstr(r, "$OK#") ? "OK" : r;
}

/* WHP (GDB_CAN_SW_DR): Z0 in free debug registers, no #BP intercept, the
 * guest's own INT3 never exits; INT3 only once the registers are used up */
static void test_sw_dr(void)
{
    CHECK(eq(q("Hg1"), "OK"), "Hg1");
    stub_caps = 15;
    CHECK(eq(q("Z0,ffffffff81000080,1"), "OK") && r8(0x170080) == 0x90 && gdb.nsw == 0 && gdb.hw[0].used && gdb.hw[0].z0 &&
          !stub_intercepts_bp, "Z0 in DR0, #BP not intercepted");
    CHECK(eq(q("Z0,ffffffff81000080,1"), "OK") && !gdb.hw[1].used, "Z0 twice: one register");
    gpa_ptr(0x170060, 1)[0] = 0xCC;                           /* the guest's own INT3 on the way */
    int inj = stub_injected;
    stub_gr[0].rip = 0xffffffff81000000ull;
    CHECK(eq(q("P10=00000081ffffffff"), "OK"), "P rip");
    pkt("c");
    const char *r = run_until_stop();
    CHECK(eq(r, "T05swbreak:;thread:1;") && eq(q("p10"), "80000081ffffffff") && stub_injected == inj,
          "DR breakpoint reported as swbreak, guest INT3 never seen: %s", r);
    CHECK(eq(q("Z0,ffffffff81000081,1"), "OK") && eq(q("Z0,ffffffff81000082,1"), "OK") && eq(q("Z0,ffffffff81000083,1"), "OK") &&
          gdb.nsw == 0, "four in registers");
    CHECK(eq(q("Z0,ffffffff81000084,1"), "OK") && gdb.nsw == 1 && r8(0x170084) == 0xCC && stub_intercepts_bp, "fifth: INT3, #BP on");
    CHECK(eq(q("Z2,7000,4"), "OK") && gdb.nsw == 2 && r8(0x170080) == 0xCC && !gdb.hw[0].z0 && gdb.hw[0].type == 1,
          "a watchpoint takes a register: that Z0 moves to INT3");
    CHECK(eq(q("z2,7000,4"), "OK") && gdb.nsw == 1 && r8(0x170084) == 0x90 && gdb.hw[0].z0 && gdb.hw[0].addr == 0xffffffff81000084ull &&
          stub_intercepts_bp, "the register came free: an INT3 moved into it");
    CHECK(eq(q("z0,ffffffff81000080,1"), "OK") && gdb.nsw == 0 && r8(0x170080) == 0x90 && !stub_intercepts_bp,
          "and the last INT3 out: #BP off");
    CHECK(eq(q("z0,ffffffff81000084,1"), "OK") && !gdb.hw[0].used, "z0 of a moved one");
    CHECK(eq(q("z0,ffffffff81000081,1"), "OK") && eq(q("z0,ffffffff81000082,1"), "OK") && eq(q("z0,ffffffff81000083,1"), "OK") &&
          !gdb.hw[0].used && !gdb.hw[1].used && !gdb.hw[2].used && !gdb.hw[3].used, "registers free");
    CHECK(eq(mon("swbp int3"), "OK") && eq(q("Z0,ffffffff81000080,1"), "OK") && gdb.nsw == 1 && !gdb.hw[0].used, "monitor swbp int3");
    CHECK(eq(q("z0,ffffffff81000080,1"), "OK") && eq(mon("swbp dr"), "OK"), "monitor swbp dr");
    gpa_ptr(0x170060, 1)[0] = 0x90;
    stub_caps = 7;
    /* the platform could not hand the guest its own exception back: gdb hears of it */
    pkt("c");
    stub_cpus_pass();
    LOCK(); int took = gdb_guest_exc(0); UNLOCK();
    r = run_until_stop();
    CHECK(took && eq(r, "T05thread:1;"), "guest exception reported: %s", r);
}

/* Real mode: pc = CS base + IP; HLT steps at once */
static void test_realmode_hlt(void)
{
    GdbRegs *a = &gdb.cpu[1].r;
    uint64_t ip = a->rip, base = a->base[0];
    a->base[0] = 0x10000; a->rip = 0x100;
    CHECK(eq(q("Hg2"), "OK") && eq(q("p10"), "0001010000000000"), "real mode pc linear: %s", q("p10"));
    CHECK(eq(q("P10=0002010000000000"), "OK") && a->rip == 0x200, "P pc in real mode: %llx", (unsigned long long)a->rip);
    CHECK(eq(mon("realmode off"), "OK") && eq(q("p10"), "0002000000000000"), "realmode off: %s", q("p10"));
    CHECK(eq(mon("realmode on"), "OK"), "realmode on");
    a->base[0] = base; a->rip = ip; gdb.cpu[1].dirty = 1;
    CHECK(eq(q("Hg1"), "OK"), "Hg1");
    /* CPU 1 on a HLT with interrupts on: the step ends at once, past it */
    gpa_ptr(0x1700d0, 1)[0] = 0xF4;
    CHECK(eq(q("P10=d0000081ffffffff"), "OK"), "P rip to the HLT");
    uint64_t other = stub_gr[1].rip;
    const char *r = pkt("vCont;s:1");
    r = run_until_stop();
    CHECK(eq(r, "T05thread:1;") && eq(q("p10"), "d1000081ffffffff") && !gdb.cpu[0].step && stub_gr[1].rip == other,
          "step over HLT: %s / %s", r, q("p10"));
    /* interrupts off: it really steps (onto the HLT, the stub's CPU moves one byte) */
    gdb.cpu[0].r.rflags &= ~0x200ull;
    CHECK(eq(q("P10=d0000081ffffffff"), "OK"), "P rip to the HLT");
    pkt("vCont;s:1");
    r = run_until_stop();
    CHECK(eq(r, "T05thread:1;") && stub_gr[0].rip == 0xffffffff810000d1ull, "HLT with IF=0 steps for real: %s", r);
    gdb.cpu[0].r.rflags |= 0x200; gdb.cpu[0].dirty = 1;
    gpa_ptr(0x1700d0, 1)[0] = 0x90;
}

static void test_detach_reset(void)
{
    CHECK(eq(q("Z0,ffffffff81000080,1"), "OK") && eq(q("Z1,7e00,1"), "OK") && r8(0x170080) == 0xCC, "Z0 Z1");
    /* reset: RAM cleared under it, the software breakpoints are forgotten */
    gdb_vm_created();
    CHECK(gdb.nsw == 0 && gdb.hw[0].used, "reset drops software breakpoints, keeps debug registers");
    gpa_ptr(0x170080, 1)[0] = 0x90;
    CHECK(eq(q("Z0,ffffffff81000080,1"), "OK"), "Z0");
    const char *r = pkt("D");
    CHECK(eq(body(r), "OK") && !conn_open && !gdb.on && !gdb_hold && r8(0x170080) == 0x90 && !gdb.hw[0].used, "D: %s", r);
    stub_cpus_pass();
    CHECK(!ctl_parked[0] && !ctl_parked[1] && !stub_dbg[0].sw && !stub_dbg[0].dr7, "runs, no debug set-up");
    /* connection lost while running */
    attach();
    CHECK(eq(q("Z0,ffffffff81000080,1"), "OK"), "Z0");
    pkt("c");
    gdb_detach();
    conn.gdb = 0;
    CHECK(!gdb.on && !gdb_hold && r8(0x170080) == 0x90, "lost connection");
    stub_cpus_pass();
    /* k: same as detach */
    attach();
    r = pkt("k");
    CHECK(!conn_open && !gdb.on && !gdb_hold, "k: %s", r);
    stub_cpus_pass();
    /* attach while paused by "pause" */
    ctl_conn_init(&conn, stub_send, 0);
    char t[160];
    snprintf(t, sizeof t, "%s\npause\n", ctl_cfg.token);
    r = feed(t, strlen(t));
    CHECK(strstr(r, "OK paused"), "pause: %s", r);
    r = feed("gdb\n", 4);
    CHECK(strstr(r, "OK gdb") && gdb.cpu[0].valid && gdb.cpu[1].valid, "attach while paused: %s", r);
    pkt("D");
    stub_cpus_pass();
    /* CPUs that do not stop: attach fails cleanly */
    stub_cpu0_answers = 0;
    ctl_parked[0] = ctl_parked[1] = 0;
    ctl_conn_init(&conn, stub_send, 0);
    snprintf(t, sizeof t, "%s\ngdb\n", ctl_cfg.token);
    r = feed(t, strlen(t));
    CHECK(strstr(r, "ERR gdb: not every CPU stopped") && !conn.gdb && !gdb.on && !gdb_hold, "attach timeout: %s", r);
    stub_cpu0_answers = 1;
}

int main(int argc, char **argv)
{
    stub_machine(0);
    g_ncpu = 2;
    strcpy(ctl_cfg.token, "gdb-test-token");
    test_paging();
    setup_cpus();
    test_framing();
    test_xml(argc > 1 ? argv[1] : NULL);
    test_regs();
    test_memory();
    test_breakpoints();
    test_run();
    test_sw_dr();
    test_realmode_hlt();
    test_detach_reset();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
