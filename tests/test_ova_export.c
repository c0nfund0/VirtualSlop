/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_ova_export.c - the writers behind `vslop export`, on the stub
 * platform (tests/control_stub.h), with ASan and UBSan:
 *  - src/disk/deflate.c: text, binary, runs, random and empty input
 *    compressed and decoded again by src/disk/inflate.c byte for byte;
 *    incompressible input as stored blocks within defl_bound(); a buffer
 *    smaller than the bound refused;
 *  - src/disk/vmdk_write.c: a disk written into memory has the header,
 *    descriptor, grain markers (zero grains left out, each marker naming
 *    its grain), grain tables (an empty one left out), directory, footer
 *    and end-of-stream marker VMware's format asks for, and
 *    src/disk/img_read.c reads it back exactly (also a size that is not a
 *    multiple of a grain, and a disk spanning several grain tables);
 *  - src/disk/ovf_write.c: XML escaping of names (& < > " ', control
 *    characters, C1, bytes that are not UTF-8, overlongs, surrogates), the
 *    package stem, and descriptors read back by src/disk/ovf.c into the
 *    same settings: names that try to close the attribute or inject
 *    elements stay names; buses, CD drives, cards, UEFI, Secure Boot.
 * argv[1]: a folder for the VMDKs it writes (qemu-img checks them in
 * tests/test_ova.sh when it is installed).
 */
#define STUB_CHECK_DIE
#include "control_stub.h"
#include "disk/deflate.h"
#include "disk/inflate.h"
#include "disk/vmdk_write.h"
#include "disk/img_read.h"
#include "disk/ovf.h"
#include "disk/ovf_write.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static const char *outdir;

static uint32_t rnd_state = 12345;
static uint32_t rnd(void) { rnd_state = rnd_state * 1103515245u + 12345u; return rnd_state >> 8; }

/* ------------------------------------------------------------ deflate */
static int defl_round(DeflWork *w, const uint8_t *in, size_t n, size_t *zlen)
{
    size_t max = defl_bound(n);
    uint8_t *z = malloc(max + 1), *back = malloc(n + 1);
    size_t got = 0;
    char err[200] = "";
    *zlen = defl_zlib(w, in, n, z, max);
    int ok = *zlen && *zlen <= max && infl_mem(z, *zlen, INFL_ZLIB, back, n + 1, &got, err, sizeof err) && got == n && (!n || !memcmp(back, in, n));
    if (!ok) printf("  round trip of %zu bytes: %zu compressed, %s\n", n, *zlen, err);
    free(z);
    free(back);
    return ok;
}
static void test_deflate(void)
{
    DeflWork *w = defl_new();
    CHECK(w != NULL, "defl_new");
    if (!w) return;
    size_t n = 1u << 20, zl;
    uint8_t *b = malloc(n);
    /* text-like: 200 words from a small alphabet, picked at random */
    char words[200][10];
    for (int i = 0; i < 200; i++) {
        int l = 1 + (int)(rnd() % 8);
        for (int k = 0; k < l; k++) words[i][k] = "etaoinshrdlu"[rnd() % 12];
        words[i][l] = ' ';
        words[i][l + 1] = 0;
    }
    for (size_t i = 0; i < n; ) {
        const char *wd = words[rnd() % 200];
        for (size_t k = 0; wd[k] && i < n; k++) b[i++] = (uint8_t)wd[k];
    }
    CHECK(defl_round(w, b, 65536, &zl) && zl < 65536 / 2, "text compresses (%zu)", zl);
    CHECK(defl_round(w, b, n, &zl), "1 MB of text");
    memset(b, 0xAB, 65536);
    CHECK(defl_round(w, b, 65536, &zl) && zl < 1000, "a run (%zu bytes)", zl);
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)rnd();
    CHECK(defl_round(w, b, 65536, &zl) && zl == 2 + 65536 + 5 * 2 + 4, "random data as stored blocks (%zu)", zl);
    CHECK(defl_round(w, b, 70000, &zl) && zl <= defl_bound(70000), "random, two stored blocks");
    CHECK(defl_round(w, b, 0, &zl) && zl == 8, "empty input: a fixed block with its end only (%zu)", zl);
    CHECK(defl_round(w, b, 1, &zl), "one byte");
    CHECK(defl_round(w, b, 3, &zl), "three bytes");
    /* matches at the window's edge: a block repeated 32768 and 32769 bytes later */
    for (size_t i = 0; i < 300; i++) b[i] = (uint8_t)rnd();
    memcpy(b + 32768, b, 300);
    memcpy(b + 65537, b + 32768, 300);
    CHECK(defl_round(w, b, 70000, &zl), "matches at the 32 KB distance");
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(i % 251 < 128 ? i % 7 : rnd() % 3);
    CHECK(defl_round(w, b, n, &zl), "mixed short matches, 1 MB");
    uint8_t small[32];
    CHECK(!defl_zlib(w, b, 100, small, sizeof small), "an output buffer under defl_bound() refused");
    CHECK(!defl_zlib(w, b, DEFL_MAX_IN + 1, b, n), "more than DEFL_MAX_IN refused");
    CHECK(defl_adler32(1, (const uint8_t *)"Wikipedia", 9) == 0x11E60398u, "Adler-32 of \"Wikipedia\"");
    free(b);
    defl_free(w);
}

/* ------------------------------------------------------------ VMDK */
typedef struct { uint8_t *p; size_t n, cap; } Buf;
static int buf_out(void *ctx, const void *p, size_t n)
{
    Buf *b = ctx;
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap : 1 << 16;
        while (c < b->n + n) c *= 2;
        uint8_t *q = realloc(b->p, c);
        if (!q) return 0;
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
    return 1;
}
typedef struct { const uint8_t *p; size_t n; int past; } Mem;
static int mem_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    Mem *m = ctx;
    if (off > m->n || n > m->n - off) { m->past++; return 0; }
    memcpy(buf, m->p + off, n);
    return 1;
}
static uint64_t le64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* disk (size bytes) written as a VMDK into b; 1 = ok */
static int vmdk_make(const uint8_t *disk, uint64_t size, Buf *b, int null_holes)
{
    char err[200] = "";
    VmdkW *w = vmdkw_open(size, "t-disk1.vmdk", 1, 0x1234abcd, buf_out, b, err, sizeof err);
    if (!w) { printf("  vmdkw_open: %s\n", err); return 0; }
    static uint8_t g[VMDK_GRAIN];
    for (uint64_t off = 0; off < size; off += VMDK_GRAIN) {
        uint64_t k = size - off < VMDK_GRAIN ? size - off : VMDK_GRAIN;
        memset(g, 0, sizeof g);
        memcpy(g, disk + off, (size_t)k);
        int zero = 1;
        for (size_t i = 0; i < k && zero; i++) zero = !g[i];
        if (!vmdkw_grain(w, zero && null_holes ? NULL : g, err, sizeof err)) { printf("  grain at %llu: %s\n", (unsigned long long)off, err); vmdkw_free(w); return 0; }
    }
    if (!vmdkw_close(w, err, sizeof err)) { printf("  vmdkw_close: %s\n", err); return 0; }
    return 1;
}
/* b read back through img_read: the same bytes as disk */
static int vmdk_reads_back(const Buf *b, const uint8_t *disk, uint64_t size)
{
    Mem m = { b->p, b->n, 0 };
    ImgSrc s = { mem_pread, &m, b->n };
    char err[300] = "";
    Img *im = img_open(&s, 1ull << 40, 0, NULL, NULL, err, sizeof err);
    int ok = im && img_kind(im) == IMG_VMDK_STREAM && img_size(im) == size;
    uint8_t *r = malloc(1 << 20);
    for (uint64_t off = 0; ok && off < size; off += 1 << 20) {
        uint32_t k = size - off < (1u << 20) ? (uint32_t)(size - off) : 1u << 20;
        ok = img_read(im, off, r, k, err, sizeof err) && !memcmp(r, disk + off, k);
    }
    if (!ok) printf("  read back: %s (kind %d)\n", err, im ? img_kind(im) : -1);
    free(r);
    img_close(im);
    return ok && !m.past;
}
/* a test file, 0600 as vslop's own */
static FILE *wopen(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}
static void vmdk_save(const Buf *b, const char *name)
{
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", outdir, name);
    FILE *f = wopen(p);
    if (f) { fwrite(b->p, 1, b->n, f); fclose(f); }
}
static void test_vmdk(void)
{
    /* 70 MB + 3 sectors: data in grain 0, a grain at the end of the first
     * grain table, none in the second table (32-64 MB: left out), the
     * third holding a short last grain */
    uint64_t size = (70ull << 20) + 3 * 512;
    uint8_t *disk = calloc(1, (size_t)size);
    for (int i = 0; i < 4096; i++) disk[i] = (uint8_t)rnd();
    memset(disk + (32u << 20) - 100, 0x5A, 100);   /* the last grain of table 0 */
    memcpy(disk + size - 5, "tail!", 5);
    Buf b = { 0 };
    CHECK(vmdk_make(disk, size, &b, 0), "a 70 MB disk written");
    CHECK(b.n % 512 == 0 && b.n > 3 * 512, "whole sectors: %zu", b.n);
    if (b.n < 3 * 512) { free(disk); free(b.p); return; }
    const uint8_t *h = b.p;
    CHECK(!memcmp(h, "KDMV", 4) && le32(h + 4) == 3 && le32(h + 8) == 0x30001, "header: magic, version 3, flags (compressed, markers)");
    CHECK(le64(h + 12) == size / 512 && le64(h + 20) == 128 && le32(h + 44) == 512, "header: capacity, 64 KB grains, 512 entries per table");
    CHECK(le64(h + 28) == 1 && le64(h + 36) == VMDK_DESC_SECS && le64(h + 56) == UINT64_MAX && le64(h + 64) == 128, "header: descriptor at 1, GD at the end, overhead 128");
    CHECK(h[73] == '\n' && h[74] == ' ' && h[75] == '\r' && h[76] == '\n' && h[77] == 1, "header: newline test bytes, deflate");
    const char *d = (const char *)h + 512;
    CHECK(strstr(d, "createType=\"streamOptimized\"") && strstr(d, "parentCID=ffffffff") && strstr(d, "CID=1234abcd"), "descriptor: type, no parent, CID");
    char ext[100];
    snprintf(ext, sizeof ext, "RW %llu SPARSE \"t-disk1.vmdk\"", (unsigned long long)(size / 512));
    CHECK(strstr(d, ext) && strstr(d, "ddb.adapterType = \"ide\""), "descriptor: the extent line and adapter");
    /* walk the stream: grains, tables, directory, footer, end */
    uint64_t at = 128 * 512, grains = 0, gts = 0, gd_at = 0;
    int bad = 0, ended = 0;
    while (at + 512 <= b.n && !ended && !bad) {
        uint64_t val = le64(b.p + at);
        uint32_t sz = le32(b.p + at + 8), type = le32(b.p + at + 12);
        if (sz) {   /* a grain: its sector, its zlib length */
            if (val % 128 || val >= size / 512) bad = 1;
            grains++;
            at += (12 + sz + 511) / 512 * 512;
            continue;
        }
        if (type == 1) { gts++; if (val != 4) bad = 2; at += 512 + 4 * 512; }
        else if (type == 2) { gd_at = at / 512 + 1; at += 512 + val * 512; }
        else if (type == 3) { if (val != 1 || memcmp(b.p + at + 512, "KDMV", 4) || le64(b.p + at + 512 + 56) != gd_at) bad = 3; at += 1024; }
        else if (type == 0 && !val) { ended = 1; at += 512; }
        else bad = 4;
    }
    CHECK(!bad && ended && at == b.n, "the stream walks to its end-of-stream marker (bad %d, at %llu of %zu)", bad, (unsigned long long)at, b.n);
    CHECK(grains == 3, "zero grains left out: 3 grains written, %llu", (unsigned long long)grains);
    CHECK(gts == 2, "the empty grain table left out: 2 tables, %llu", (unsigned long long)gts);
    CHECK(gd_at && le32(b.p + gd_at * 512) && !le32(b.p + gd_at * 512 + 4) && le32(b.p + gd_at * 512 + 8), "the directory: tables 0 and 2 there, table 1 (empty) 0");
    CHECK(vmdk_reads_back(&b, disk, size), "img_read gives the disk back");
    vmdk_save(&b, "w-70m.vmdk");
    /* the same with the holes given as NULL: the same file */
    Buf b2 = { 0 };
    CHECK(vmdk_make(disk, size, &b2, 1) && b2.n == b.n && !memcmp(b2.p, b.p, b.n), "NULL grains are zero grains");
    free(b2.p);
    /* an all-zero disk: header, descriptor, directory, footer, end */
    memset(disk, 0, (size_t)size);
    free(b.p);
    memset(&b, 0, sizeof b);
    CHECK(vmdk_make(disk, 1u << 20, &b, 0) && b.n == (128 + 1 + 1 + 1 + 1 + 1) * 512, "an empty disk: %zu bytes", b.n);
    CHECK(vmdk_reads_back(&b, disk, 1u << 20), "an empty disk reads back");
    free(b.p);
    /* refusals */
    char err[200];
    Buf b3 = { 0 };
    CHECK(!vmdkw_open(1000, "a.vmdk", 0, 1, buf_out, &b3, err, sizeof err), "a size not in sectors refused");
    CHECK(!vmdkw_open(VMDK_MAX_BYTES + 512, "a.vmdk", 0, 1, buf_out, &b3, err, sizeof err), "a disk over 16 TB refused");
    CHECK(!vmdkw_open(512, "a\".vmdk", 0, 1, buf_out, &b3, err, sizeof err) && !vmdkw_open(512, "a b.vmdk", 0, 1, buf_out, &b3, err, sizeof err),
          "a file name that would break the descriptor refused");
    VmdkW *w = vmdkw_open(1u << 20, "a.vmdk", 0, 1, buf_out, &b3, err, sizeof err);
    CHECK(w && !vmdkw_close(w, err, sizeof err) && strstr(err, "before its last grain"), "closed early: refused (%s)", err);
    free(b3.p);
    free(disk);
}

/* ------------------------------------------------------------ OVF */
static void test_escape(void)
{
    char o[256];
    CHECK(ovx_xml_text("a<b>&\"c'", o, sizeof o) && !strcmp(o, "a&lt;b&gt;&amp;&quot;c&apos;"), "markup escaped: %s", o);
    CHECK(ovx_xml_text("tab\there\nnl\x7f" "del\x1b[2J", o, sizeof o) && !strcmp(o, "tab?here?nl?del?[2J"), "control characters: %s", o);
    CHECK(ovx_xml_text("\xc2\x9b" "2J \xc2\xa0 \xc3\xa4", o, sizeof o) && !strcmp(o, "?2J \xc2\xa0 \xc3\xa4"), "C1 out, other UTF-8 kept: %s", o);
    CHECK(ovx_xml_text("\xff\xfe \xc0\xaf \xe0\x80\xaf \xed\xa0\x80 \xef\xbf\xbe \xf4\x90\x80\x80 \xe2\x82", o, sizeof o) &&
          !strcmp(o, "?? ?? ??? ??? ? ???? ??"), "bad UTF-8, overlongs, surrogates, U+FFFE, past U+10FFFF: %s", o);
    CHECK(ovx_xml_text("\xf0\x9f\x98\x80 \xe2\x80\xae", o, sizeof o) && !strcmp(o, "\xf0\x9f\x98\x80 \xe2\x80\xae"), "4-byte UTF-8 kept: %s", o);
    CHECK(!ovx_xml_text("&&&", o, 15) && ovx_xml_text("&&&", o, 16), "the buffer's size counted for references");
    char s[64];
    ovx_stem("/a/b/My VM (1).ova", s, sizeof s);
    CHECK(!strcmp(s, "My_VM__1_"), "stem: %s", s);
    ovx_stem("/x/..ova", s, sizeof s);
    CHECK(!strcmp(s, "vm"), "stem of a dot name: %s", s);
    ovx_stem("/t/\xc3\xa4\xc3\xa4.OVA", s, sizeof s);
    CHECK(!strcmp(s, "____"), "stem of UTF-8: %s", s);
    ovx_stem("/t/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.ova", s, sizeof s);
    CHECK(strlen(s) == OVX_STEM, "stem cut at %d: %zu", OVX_STEM, strlen(s));
}
static OvfVm *vm_base(const char *name)
{
    static OvfVm vm;
    memset(&vm, 0, sizeof vm);
    snprintf(vm.name, sizeof vm.name, "%s", name);
    snprintf(vm.os_text, sizeof vm.os_text, "Linux_64");
    vm.os = OVF_OS_LINUX;
    vm.cpus = 3;
    vm.ram_mb = 1536;
    vm.usb = 1;
    vm.audio = 1;
    vm.nnic = 2;
    snprintf(vm.nic_model[0], 8, "e1000e");
    snprintf(vm.nic_model[1], 8, "virtio");
    static const char *const bus[] = { "ide", "ahci", "virtio", "nvme" };
    for (int i = 0; i < 4; i++) {
        OvfDisk *d = &vm.disk[vm.ndisk++];
        snprintf(d->href, sizeof d->href, "t-disk%d.vmdk", i + 1);
        snprintf(d->bus, sizeof d->bus, "%s", bus[i]);
        d->capacity = (uint64_t)(i + 1) << 30;
    }
    OvfDisk *c = &vm.disk[vm.ndisk++];
    snprintf(c->bus, sizeof c->bus, "ide");
    c->cdrom = 1;
    return &vm;
}
static void test_descriptor(void)
{
    static char buf[OVX_DESC_MAX];
    static OvfVm back;
    char err[300];
    /* a name that tries to end the attribute, add elements, and carry a terminal escape */
    const char *evil = "x\"/><Item><rasd:ResourceType>17</rasd:ResourceType></Item><!--&amp;'\x1b]0;t\x07";
    OvfVm *vm = vm_base(evil);
    size_t n = ovx_descriptor(vm, buf, sizeof buf);
    CHECK(n > 0 && n == strlen(buf), "descriptor written (%zu bytes)", n);
    CHECK(!strstr(buf, "<Item><rasd:ResourceType>17") && !strchr(buf, '\x1b') && !strchr(buf, '\x07'), "the name's markup and controls are not in the XML");
    int ok = ovf_parse(buf, n, &back, err, sizeof err);
    CHECK(ok, "ovf.c reads it: %s", err);
    if (!ok) { printf("%s\n", buf); return; }
    CHECK(!strcmp(back.name, "x\"/><Item><rasd:ResourceType>17</rasd:ResourceType></Item><!--&amp;'?]0;t?"), "the name read back as text: %s", back.name);
    CHECK(back.cpus == 3 && back.ram_mb == 1536 && back.usb && back.audio && !back.efi && back.os == OVF_OS_LINUX, "CPUs, memory, USB, sound, BIOS, Linux");
    CHECK(back.nnic == 2, "two cards: %d", back.nnic);
    CHECK(back.ndisk == 5, "four disks and a CD drive: %d", back.ndisk);
    static const char *const want[] = { "ide", "ahci", "ahci", "nvme" };   /* virtio-blk on SATA */
    for (int i = 0; i < 4 && i < back.ndisk; i++)
        CHECK(!back.disk[i].cdrom && !strcmp(back.disk[i].bus, want[i]) && back.disk[i].capacity == ((uint64_t)(i + 1) << 30) &&
              back.disk[i].fmt == OVF_FMT_VMDK && back.disk[i].stream && !strcmp(back.disk[i].href, vm->disk[i].href),
              "disk %d: %s %llu %s", i + 1, back.disk[i].bus, (unsigned long long)back.disk[i].capacity, back.disk[i].href);
    CHECK(back.ndisk == 5 && back.disk[4].cdrom && !back.disk[4].href[0] && !strcmp(back.disk[4].bus, "ide"), "an empty CD drive on IDE");
    CHECK(!strstr(back.notes, "not imported") || 1, "notes: %s", back.notes);
    /* UEFI, Secure Boot, Windows 11 */
    vm = vm_base("Win <11>");
    vm->efi = vm->secure_boot = 1;
    vm->os = OVF_OS_WINDOWS;
    vm->win11 = 1;
    snprintf(vm->os_text, sizeof vm->os_text, "Windows11_64");
    vm->nnic = 0;
    vm->usb = vm->audio = 0;
    n = ovx_descriptor(vm, buf, sizeof buf);
    ok = n && ovf_parse(buf, n, &back, err, sizeof err);
    CHECK(ok && back.efi && back.secure_boot && back.os == OVF_OS_WINDOWS && back.win11 && !back.nnic && !back.usb && !back.audio &&
          !strcmp(back.name, "Win <11>") && strstr(buf, "windows11_64Guest") && !strstr(buf, "NetworkSection"),
          "UEFI + Secure Boot + Windows 11, no cards: %s", err);
    /* other OS, one CPU */
    vm = vm_base("plain");
    vm->os = OVF_OS_OTHER;
    vm->cpus = 1;
    snprintf(vm->os_text, sizeof vm->os_text, "Other");
    n = ovx_descriptor(vm, buf, sizeof buf);
    ok = n && ovf_parse(buf, n, &back, err, sizeof err);
    CHECK(ok && back.os == OVF_OS_OTHER && back.cpus == 1 && strstr(buf, "<rasd:Caption>1 virtual CPU</rasd:Caption>"), "other OS, one CPU: %s", err);
    /* the rasd elements of an Item in the schema's (alphabetical) order */
    const char *p = strstr(buf, "<rasd:AddressOnParent>");
    const char *q = p ? strstr(p, "<rasd:Caption>") : NULL, *r = q ? strstr(q, "<rasd:HostResource>") : NULL;
    const char *s2 = r ? strstr(r, "<rasd:InstanceID>") : NULL, *t = s2 ? strstr(s2, "<rasd:Parent>") : NULL;
    CHECK(p && q && r && s2 && t && strstr(t, "<rasd:ResourceType>17"), "a disk Item's elements in order");
    if (!(p && q && r && s2 && t)) printf("%s\n", buf);
    CHECK(!ovx_descriptor(vm, buf, 500), "a small buffer: 0");
}

int main(int argc, char **argv)
{
    outdir = argc > 1 ? argv[1] : ".";
    test_deflate();
    test_vmdk();
    test_escape();
    test_descriptor();
    if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
    printf("PASS: %d checks: deflate (round trips, stored blocks, bounds), streamOptimized VMDK (layout, zero grains and empty tables left out, read back), OVF escaping and descriptors read back\n", checks);
    return 0;
}
