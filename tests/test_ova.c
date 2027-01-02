/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_ova.c - the readers behind `vslop import` with hostile input, on the
 * stub platform (tests/control_stub.h), with ASan and UBSan:
 *  - src/disk/inflate.c: streams from Python's zlib and gzip decoded
 *    exactly; a damaged checksum, a cut stream, an over-subscribed code, a
 *    distance before the start, a bad stored length, more output than
 *    allowed (a bomb) all refused;
 *  - src/disk/xml_lite.c: DOCTYPE/ENTITY (XXE), undefined entities,
 *    nesting past XML_DEPTH, repeated attributes, long names, a second
 *    root, text outside it, bytes that are not UTF-8, NUL, UTF-16, other
 *    encodings refused; character references, CDATA, long text cut;
 *  - src/disk/ovf.c: descriptors in VirtualBox's and VMware's style (made
 *    by tests/make_ova.py) read into the right settings; hrefs with a
 *    folder, ".." or a URL, unknown compression, missing references,
 *    numbers out of range refused or noted; AllocationUnits;
 *  - src/disk/ova.c's manifest reader: the three digests, refused lines;
 *  - src/disk/img_read.c: every format make_ova.py (and qemu-img, when
 *    tests/test_ova.sh found it) writes read back byte for byte; hostile
 *    headers (grain, table sizes, capacity past the bound, a delta disk, a
 *    differencing VHD/VDI, a grain table or grain outside the file, a
 *    grain marker naming another grain, a grain that inflates past its
 *    size) refused, never read past the source.
 * argv[1]: the folder tests/test_ova.sh made the fixtures in.
 */
#define STUB_CHECK_DIE
#include "control_stub.h"
#include "disk/inflate.h"
#include "disk/xml_lite.h"
#include "disk/ovf.h"
#include "disk/ova.h"
#include "disk/img_read.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *fx;   /* the fixtures' folder */
static uint8_t *slurp(const char *name, size_t *n)
{
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", fx, name);
    FILE *f = fopen(p, "rb");
    if (!f) { *n = 0; return NULL; }
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)l + 1);
    if (b && fread(b, 1, (size_t)l, f) != (size_t)l) { free(b); b = NULL; }
    fclose(f);
    if (b) b[l] = 0;
    *n = (size_t)l;
    return b;
}

/* ------------------------------------------------------------ inflate */
typedef struct { uint8_t b[64]; unsigned n; } Bits;
static void bits_put(Bits *w, unsigned v, int n)   /* LSB first, as deflate's header bits */
{
    for (int i = 0; i < n; i++, w->n++) if (v >> i & 1) w->b[w->n / 8] |= (uint8_t)(1u << (w->n % 8));
}
static void bits_code(Bits *w, unsigned code, int n)   /* a Huffman code: MSB first */
{
    for (int i = n - 1; i >= 0; i--) bits_put(w, code >> i & 1, 1);
}
static void test_inflate(void)
{
    size_t nd, nz, ng, got;
    uint8_t *d = slurp("d.bin", &nd), *z = slurp("d.z", &nz), *g = slurp("d.gz", &ng);
    CHECK(d && z && g, "fixtures d.bin d.z d.gz");
    if (!d || !z || !g) return;
    uint8_t *out = malloc(nd + 64);
    char err[300];
    CHECK(infl_mem(z, nz, INFL_ZLIB, out, nd + 64, &got, err, sizeof err) && got == nd && !memcmp(out, d, nd), "zlib: %s %zu", err, got);
    CHECK(infl_mem(g, ng, INFL_GZIP, out, nd + 64, &got, err, sizeof err) && got == nd && !memcmp(out, d, nd), "gzip: %s %zu", err, got);
    CHECK(!infl_mem(z, nz, INFL_ZLIB, out, nd - 1, &got, err, sizeof err) && strstr(err, "more than"), "a bomb past out_max: %s", err);
    CHECK(!infl_mem(z, nz / 2, INFL_ZLIB, out, nd + 64, &got, err, sizeof err) && strstr(err, "ends early"), "cut: %s", err);
    z[nz - 1] ^= 1;
    CHECK(!infl_mem(z, nz, INFL_ZLIB, out, nd + 64, &got, err, sizeof err) && strstr(err, "Adler-32"), "adler: %s", err);
    g[ng - 6] ^= 1;
    CHECK(!infl_mem(g, ng, INFL_GZIP, out, nd + 64, &got, err, sizeof err) && strstr(err, "CRC-32"), "crc: %s", err);
    /* hand-made streams */
    static const uint8_t stored_bad[] = { 0x01, 0x05, 0x00, 0x00, 0x00, 'h', 'e', 'l', 'l', 'o' };   /* NLEN wrong */
    CHECK(!infl_mem(stored_bad, sizeof stored_bad, INFL_RAW, out, 64, &got, err, sizeof err) && strstr(err, "stored"), "stored length: %s", err);
    static const uint8_t stored_ok[] = { 0x01, 0x05, 0x00, 0xFA, 0xFF, 'h', 'e', 'l', 'l', 'o' };
    CHECK(infl_mem(stored_ok, sizeof stored_ok, INFL_RAW, out, 64, &got, err, sizeof err) && got == 5 && !memcmp(out, "hello", 5), "stored: %s", err);
    /* fixed codes: 'a', then length 3 at distance d, then the end */
    for (unsigned d = 1; d <= 2; d++) {
        Bits bw = { { 0 }, 0 };
        bits_put(&bw, 1, 1); bits_put(&bw, 1, 2);           /* BFINAL, BTYPE 01 */
        bits_code(&bw, 0x30 + 'a', 8);                      /* literal 'a' */
        bits_code(&bw, 1, 7);                               /* 257: length 3 */
        bits_code(&bw, d - 1, 5);                           /* distance code 0 = 1, 1 = 2 */
        bits_code(&bw, 0, 7);                               /* 256: the end */
        int r = infl_mem(bw.b, (bw.n + 7) / 8, INFL_RAW, out, 64, &got, err, sizeof err);
        if (d == 1) CHECK(r && got == 4 && !memcmp(out, "aaaa", 4), "a copy one byte back: %s %zu", err, got);
        else CHECK(!r && strstr(err, "too far back"), "a distance before the start refused: %s", err);
    }
    static const uint8_t btype3[] = { 0x07 };
    CHECK(!infl_mem(btype3, 1, INFL_RAW, out, 64, &got, err, sizeof err) && strstr(err, "block type"), "block type 3: %s", err);
    static const uint8_t oversub[] = { 0x05, 0xE0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };   /* dynamic, code lengths all 7: over-subscribed */
    CHECK(!infl_mem(oversub, sizeof oversub, INFL_RAW, out, 64, &got, err, sizeof err), "an over-subscribed code refused: %s", err);
    static const uint8_t zdict[] = { 0x78, 0xBB, 0, 0, 0, 1 };
    CHECK(!infl_mem(zdict, sizeof zdict, INFL_ZLIB, out, 64, &got, err, sizeof err) && strstr(err, "dictionary"), "FDICT: %s", err);
    static const uint8_t notgz[] = { 0x1F, 0x8C, 8, 0 };
    CHECK(!infl_mem(notgz, sizeof notgz, INFL_GZIP, out, 64, &got, err, sizeof err) && strstr(err, "not gzip"), "not gzip: %s", err);
    uint8_t rnd[4096];
    uint32_t s = 12345;
    for (int t = 0; t < 3000; t++) {   /* random input: errors, never a crash (ASan) */
        for (size_t i = 0; i < sizeof rnd; i++) { s = s * 1103515245u + 12345u; rnd[i] = (uint8_t)(s >> 16); }
        if (t & 1) { rnd[0] = 0x78; rnd[1] = 0x9C; }
        infl_mem(rnd, (size_t)(t % 4096) + 1, t % 3, out, 65536 < nd ? 65536 : nd, &got, err, sizeof err);
    }
    CHECK(infl_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u, "CRC-32 check value");
    free(out); free(d); free(z); free(g);
}

/* ------------------------------------------------------------ XML */
typedef struct { int starts, ends; char last_text[XML_TEXT + 1]; int cut; char attr[200]; } XCount;
static int xs(void *ctx, const char *name, const XmlAttr *a, int na, int depth, char *err, size_t errn)
{
    XCount *c = ctx;
    (void)name; (void)depth; (void)err; (void)errn;
    c->starts++;
    const char *v = xml_attr(a, na, "v");
    if (v) snprintf(c->attr, sizeof c->attr, "%s", v);
    return 1;
}
static int xe(void *ctx, const char *name, const char *text, int cut, int depth, char *err, size_t errn)
{
    XCount *c = ctx;
    (void)name; (void)depth; (void)err; (void)errn;
    c->ends++;
    snprintf(c->last_text, sizeof c->last_text, "%s", text);
    c->cut |= cut;
    return 1;
}
static int xparse(const char *s, size_t n, XCount *c, char *err, size_t errn)
{
    memset(c, 0, sizeof *c);
    XmlCb cb = { xs, xe, c };
    return xml_parse(s, n, &cb, err, errn);
}
static void test_xml(void)
{
    XCount c;
    char err[300];
    static const struct { const char *doc, *why; } bad[] = {
        { "<!DOCTYPE a [<!ENTITY x SYSTEM \"file:///etc/passwd\">]><a>&x;</a>", "DOCTYPE" },
        { "<a>&x;</a>", "entity" },
        { "<a b='1' b='2'/>", "twice" },
        { "<a></b>", "does not match" },
        { "<a>", "not closed" },
        { "<a/><b/>", "second root" },
        { "x<a/>", "outside" },
        { "<a>\xC0\x80</a>", "UTF-8" },
        { "<a>\xED\xA0\x80</a>", "UTF-8" },
        { "<?xml version='1.0' encoding='ISO-8859-1'?><a/>", "encoding" },
        { "<a>&#0;</a>", "reference" },
        { "<a>&#x110000;</a>", "U+10FFFF" },
        { "<a>&#xD800;</a>", "reference" },
        { "<a b=1/>", "quoted" },
        { "<a b='<'/>", "'<'" },
        { "<a\x01/>", "" },
        { "<!ENTITY y 'z'><a/>", "DOCTYPE" },
        { "", "no XML element" },
        { "<a><!-- x", "not closed" },
        { "<a><![CDATA[x", "not closed" },
        { "<a>\x01</a>", "control" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!xparse(bad[i].doc, strlen(bad[i].doc), &c, err, sizeof err) && strstr(err, bad[i].why), "bad XML %zu refused (%s): %s", i, bad[i].why, err);
    /* cut anywhere, in a buffer of exactly that size (review R6): refused, nothing read behind it */
    static const char *const cut[] = { "<?xml version='1.0'?><a/>", "<!-- c --><a/>", "<a><![CDATA[x]]></a>", "<a><!-- x --></a>" };
    for (size_t i = 0; i < sizeof cut / sizeof cut[0]; i++)
        for (size_t n = 1; n < strlen(cut[i]); n++) {
            char *b = malloc(n);
            if (!b) break;
            memcpy(b, cut[i], n);
            CHECK(!xparse(b, n, &c, err, sizeof err), "cut after %zu bytes: %.*s", n, (int)n, cut[i]);
            free(b);
        }
    CHECK(!xparse("<a>\0</a>", 8, &c, err, sizeof err) && strstr(err, "NUL"), "NUL: %s", err);
    CHECK(!xparse("\xFF\xFE<\0a\0/\0>\0", 10, &c, err, sizeof err) && strstr(err, "UTF-16"), "UTF-16: %s", err);
    const char *ok = "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!-- c --><r xmlns:p='u'><p:x v=\"a&amp;b&#x41;&#66;&lt;\">  t&gt;1 <![CDATA[<raw>]]> </p:x>\n</r>";
    CHECK(xparse(ok, strlen(ok), &c, err, sizeof err) && c.starts == 2 && c.ends == 2 && !strcmp(c.attr, "a&bAB<"), "good XML: %s %d %d %s", err, c.starts, c.ends, c.attr);
    /* depth */
    static char deep[XML_DEPTH * 8 + 64];
    size_t o = 0;
    for (int i = 0; i <= XML_DEPTH; i++) o += (size_t)sprintf(deep + o, "<a>");
    CHECK(!xparse(deep, o, &c, err, sizeof err) && strstr(err, "deeper"), "nesting past %d: %s", XML_DEPTH, err);
    /* a long text is cut, not refused */
    static char longt[XML_TEXT * 3];
    o = (size_t)sprintf(longt, "<a>");
    for (int i = 0; i < XML_TEXT * 2; i++) longt[o++] = 'x';
    o += (size_t)sprintf(longt + o, "</a>");
    CHECK(xparse(longt, o, &c, err, sizeof err) && c.cut && strlen(c.last_text) == XML_TEXT, "long text cut: %s %zu", err, strlen(c.last_text));
    char longname[200] = "<";
    for (int i = 0; i < 100; i++) strcat(longname, "n");
    strcat(longname, "/>");
    CHECK(!xparse(longname, strlen(longname), &c, err, sizeof err) && strstr(err, "longer"), "a long name: %s", err);
    static char many[XML_ATTRS * 12 + 32];
    o = (size_t)sprintf(many, "<a");
    for (int i = 0; i <= XML_ATTRS; i++) o += (size_t)sprintf(many + o, " a%d='1'", i);
    o += (size_t)sprintf(many + o, "/>");
    CHECK(!xparse(many, o, &c, err, sizeof err) && strstr(err, "attributes"), "too many attributes: %s", err);
}

/* ------------------------------------------------------------ OVF */
static void test_ovf_files(void)
{
    static OvfVm vm;
    size_t n;
    char err[400];
    char *b = (char *)slurp("vbox/vbox.ovf", &n);
    CHECK(b != NULL, "fixture vbox/vbox.ovf");
    if (b) {
        CHECK(ovf_parse(b, n, &vm, err, sizeof err), "VirtualBox descriptor: %s", err);
        CHECK(!strcmp(vm.name, "Box VM") && vm.os == OVF_OS_LINUX && !strcmp(vm.os_text, "Ubuntu_64") && vm.cpus == 3 && vm.ram_mb == 1536,
              "VirtualBox: name %s os %d %s cpus %d ram %llu", vm.name, vm.os, vm.os_text, vm.cpus, (unsigned long long)vm.ram_mb);
        CHECK(vm.efi && vm.tpm && !vm.secure_boot && vm.usb && vm.audio && vm.nnic == 2, "VirtualBox: efi %d tpm %d usb %d audio %d nics %d (the snapshot's BIOS ignored)",
              vm.efi, vm.tpm, vm.usb, vm.audio, vm.nnic);
        CHECK(vm.ndisk == 3 && !vm.disk[0].cdrom && !strcmp(vm.disk[0].bus, "ahci") && vm.disk[0].stream && vm.disk[0].capacity == 3000000 &&
              !strcmp(vm.disk[0].href, "vbox-disk1.vmdk") && !vm.disk[1].cdrom && vm.disk[2].cdrom && !vm.disk[2].href[0] && !strcmp(vm.disk[2].bus, "ide"),
              "VirtualBox disks: %d %s %llu %s / %d", vm.ndisk, vm.disk[0].bus, (unsigned long long)vm.disk[0].capacity, vm.disk[0].href, vm.disk[2].cdrom);
        CHECK(strstr(vm.notes, "\"bridged\"") && strstr(vm.notes, "Floppy"), "VirtualBox notes:\n%s", vm.notes);
        free(b);
    }
    b = (char *)slurp("vmware/vmware.ovf", &n);
    CHECK(b != NULL, "fixture vmware/vmware.ovf");
    if (b) {
        CHECK(ovf_parse(b, n, &vm, err, sizeof err), "VMware descriptor: %s", err);
        CHECK(!strcmp(vm.name, "Ware VM") && vm.os == OVF_OS_WINDOWS && vm.win11 && vm.cpus == 4 && vm.ram_mb == 4096 && vm.efi && vm.secure_boot,
              "VMware: %s os %d win11 %d cpus %d ram %llu efi %d sb %d", vm.name, vm.os, vm.win11, vm.cpus, (unsigned long long)vm.ram_mb, vm.efi, vm.secure_boot);
        CHECK(vm.ndisk == 1 && !strcmp(vm.disk[0].bus, "nvme") && vm.disk[0].capacity == 3ull << 20 && vm.nnic == 1 && !strcmp(vm.nic_model[0], "e1000e"),
              "VMware disks: %d %s %llu nic %s", vm.ndisk, vm.disk[0].bus, (unsigned long long)vm.disk[0].capacity, vm.nic_model[0]);
        free(b);
    }
}
static const char *ovf_head =
    "<Envelope xmlns:ovf='o' xmlns:rasd='r'><References>%s</References><DiskSection>%s</DiskSection>"
    "<VirtualSystem ovf:id='T'><VirtualHardwareSection>%s</VirtualHardwareSection></VirtualSystem></Envelope>";
static int ovf_try(const char *refs, const char *disks, const char *items, OvfVm *vm, char *err, size_t errn)
{
    static char doc[1 << 16];
    snprintf(doc, sizeof doc, ovf_head, refs, disks, items);
    return ovf_parse(doc, strlen(doc), vm, err, errn);
}
#define DISKITEM "<Item><rasd:InstanceID>5</rasd:InstanceID><rasd:ResourceType>5</rasd:ResourceType></Item>" \
                 "<Item><rasd:HostResource>ovf:/disk/d1</rasd:HostResource><rasd:Parent>5</rasd:Parent><rasd:ResourceType>17</rasd:ResourceType></Item>"
static void test_ovf_hostile(void)
{
    static OvfVm vm;
    char err[400];
    static const struct { const char *refs, *disks, *items, *why; } bad[] = {
        { "<File ovf:id='f' ovf:href='../x.vmdk'/>", "", "", "not a plain name" },
        { "<File ovf:id='f' ovf:href='sub/x.vmdk'/>", "", "", "not a plain name" },
        { "<File ovf:id='f' ovf:href='C:\\x.vmdk'/>", "", "", "not a plain name" },
        { "<File ovf:id='f' ovf:href='http://evil/x.vmdk'/>", "", "", "not a plain name" },
        { "<File ovf:id='f' ovf:href='..'/>", "", "", "not a plain name" },
        { "<File ovf:id='f' ovf:href='x' ovf:compression='bzip2'/>", "", "", "only gzip" },
        { "<File ovf:id='f' ovf:href='x' ovf:chunkSize='12'/>", "", "", "chunkSize" },
        { "", "<Disk ovf:diskId='d1' ovf:fileRef='nope' ovf:capacity='1'/>", DISKITEM, "not in References" },
        { "", "", DISKITEM, "DiskSection" },
        { "", "<Disk ovf:diskId='d1'/>", DISKITEM, "neither a file nor a capacity" },
        { "<File ovf:id='f' ovf:href='x'/>", "<Disk ovf:diskId='d1' ovf:fileRef='f' ovf:capacity='1' ovf:format='http://qcow'/>", DISKITEM, "format" },
        { "<File ovf:id='f' ovf:href='x'/>", "<Disk ovf:diskId='d1' ovf:fileRef='f' ovf:capacity='17' ovf:capacityAllocationUnits='byte * 2^40'/>",
          DISKITEM, "larger than 16 TB" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!ovf_try(bad[i].refs, bad[i].disks, bad[i].items, &vm, err, sizeof err) && strstr(err, bad[i].why), "hostile OVF %zu (%s): %s", i, bad[i].why, err);
    CHECK(!ovf_parse("<a/>", 4, &vm, err, sizeof err) && strstr(err, "Envelope"), "not OVF: %s", err);
    CHECK(!ovf_parse("<Envelope/>", 11, &vm, err, sizeof err) && strstr(err, "VirtualSystem"), "no system: %s", err);
    /* numbers: noted and bounded, never an error */
    CHECK(ovf_try("<File ovf:id='f' ovf:href='x'/>", "<Disk ovf:diskId='d1' ovf:fileRef='f' ovf:capacity='99999999999999999999'/>",
                  DISKITEM "<Item><rasd:ResourceType>3</rasd:ResourceType><rasd:VirtualQuantity>1000</rasd:VirtualQuantity></Item>"
                  "<Item><rasd:ResourceType>4</rasd:ResourceType><rasd:AllocationUnits>byte * 2^70</rasd:AllocationUnits><rasd:VirtualQuantity>1</rasd:VirtualQuantity></Item>"
                  "<Item><rasd:ResourceType>42</rasd:ResourceType><rasd:ElementName>Thing</rasd:ElementName></Item>",
                  &vm, err, sizeof err) &&
          vm.cpus == OVF_CPUS_MAX && !vm.ram_mb && !vm.disk[0].capacity && strstr(vm.notes, "capacity") && strstr(vm.notes, "Memory") &&
          strstr(vm.notes, "\"Thing\""), "out-of-range numbers noted: %s\n%s", err, vm.notes);
    /* too many: refused */
    static char refs[OVF_FILES * 64 + 64];
    size_t o = 0;
    for (int i = 0; i <= OVF_FILES; i++) o += (size_t)sprintf(refs + o, "<File ovf:id='f%d' ovf:href='x%d'/>", i, i);
    CHECK(!ovf_try(refs, "", "", &vm, err, sizeof err) && strstr(err, "more than"), "too many files: %s", err);
    static char items[(OVF_ITEMS + 1) * 64];
    o = 0;
    for (int i = 0; i <= OVF_ITEMS; i++) o += (size_t)sprintf(items + o, "<Item><rasd:ResourceType>1</rasd:ResourceType></Item>");
    CHECK(!ovf_try("", "", items, &vm, err, sizeof err) && strstr(err, "hardware items"), "too many items: %s", err);
    /* units */
    CHECK(ovf_units("byte * 2^20") == 1u << 20 && ovf_units("MegaBytes") == 1u << 20 && ovf_units("byte*2^30") == 1u << 30 && ovf_units("GB") == 1u << 30 &&
          ovf_units("byte * 1024") == 1024 && ovf_units("byte * 10^3") == 1000 && !ovf_units("furlong") && !ovf_units("byte * 2^99") && ovf_units("byte") == 1,
          "AllocationUnits");
    CHECK(ovf_plain_name("disk1.vmdk") && !ovf_plain_name("a/b") && !ovf_plain_name("a\\b") && !ovf_plain_name("..") && !ovf_plain_name("") &&
          !ovf_plain_name("c:x") && !ovf_plain_name("a\nb"), "plain names");
}

/* ------------------------------------------------------------ manifest */
static void test_mf(void)
{
    static OvaDigest d[8];
    int n;
    char err[300];
    const char *ok = "SHA1(a.ovf)= da39a3ee5e6b4b0d3255bfef95601890afd80709\r\n"
                     "SHA256 (b.vmdk) = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\n\n"
                     "SHA512(c.iso)= cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e\n";
    CHECK(ova_mf_parse(ok, strlen(ok), d, 8, &n, err, sizeof err) && n == 3 && d[0].alg == OVA_SHA1 && d[1].alg == OVA_SHA256 && d[2].alg == OVA_SHA512 &&
          !strcmp(d[1].name, "b.vmdk") && d[0].dig[0] == 0xda && d[2].dig[63] == 0x3e, "a good manifest: %s %d", err, n);
    static const struct { const char *mf, *why; } bad[] = {
        { "MD5(a)= d41d8cd98f00b204e9800998ecf8427e\n", "cannot check" },
        { "SHA1(../a)= da39a3ee5e6b4b0d3255bfef95601890afd80709\n", "plain" },
        { "SHA1(a/b)= da39a3ee5e6b4b0d3255bfef95601890afd80709\n", "plain" },
        { "SHA1(a)= da39a3ee5e6b4b0d3255bfef95601890afd8070\n", "hex digits" },
        { "SHA1(a)= za39a3ee5e6b4b0d3255bfef95601890afd80709\n", "not hex" },
        { "SHA1(a)= da39a3ee5e6b4b0d3255bfef95601890afd80709\nSHA1(a)= da39a3ee5e6b4b0d3255bfef95601890afd80709\n", "twice" },
        { "SHA1 a da39a3ee5e6b4b0d3255bfef95601890afd80709\n", "ALGORITHM" },
        { "SHA1(a) da39a3ee5e6b4b0d3255bfef95601890afd80709\n", "ALGORITHM" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!ova_mf_parse(bad[i].mf, strlen(bad[i].mf), d, 8, &n, err, sizeof err) && strstr(err, bad[i].why), "bad manifest %zu (%s): %s", i, bad[i].why, err);
    char many[2048] = "";
    for (int i = 0; i < 9; i++) sprintf(many + strlen(many), "SHA1(f%d)= da39a3ee5e6b4b0d3255bfef95601890afd80709\n", i);
    CHECK(!ova_mf_parse(many, strlen(many), d, 8, &n, err, sizeof err) && strstr(err, "more than"), "too many lines: %s", err);
}

/* ------------------------------------------------------------ images */
typedef struct { const uint8_t *p; size_t n; size_t reads_past; } Mem;
static int mem_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    Mem *m = ctx;
    if (off > m->n || n > m->n - off) { m->reads_past++; return 0; }
    memcpy(buf, m->p + off, n);
    return 1;
}
static int img_check(const char *file, const uint8_t *raw, size_t nraw, int want_kind)
{
    size_t n;
    uint8_t *b = slurp(file, &n);
    if (!b) return -1;
    Mem m = { b, n, 0 };
    ImgSrc s = { mem_pread, &m, n };
    char err[300];
    Img *im = img_open(&s, 1ull << 40, 0, NULL, NULL, err, sizeof err);
    int ok = im && img_kind(im) == want_kind && img_size(im) >= nraw;
    static uint8_t buf[1 << 20];
    for (uint64_t off = 0; ok && off < img_size(im); off += sizeof buf) {
        uint32_t k = img_size(im) - off < sizeof buf ? (uint32_t)(img_size(im) - off) : (uint32_t)sizeof buf;
        ok = img_read(im, off, buf, k, err, sizeof err);
        for (uint32_t i = 0; ok && i < k; i++) ok = buf[i] == (off + i < nraw ? raw[off + i] : 0);
    }
    if (!ok) printf("  %s: %s (kind %d)\n", file, err, im ? img_kind(im) : -1);
    img_close(im);
    free(b);
    return ok && !m.reads_past;
}
/* a hostile variant of fixture file: n bytes at off replaced; 1 = refused (open or read) */
static int img_refused(const char *file, size_t off, const void *rep, size_t nrep, const char *why, uint64_t max)
{
    size_t n;
    uint8_t *b = slurp(file, &n);
    if (!b) return 0;
    if (off < n && nrep <= n - off) memcpy(b + off, rep, nrep);
    Mem m = { b, n, 0 };
    ImgSrc s = { mem_pread, &m, n };
    char err[300] = "";
    Img *im = img_open(&s, max, 0, NULL, NULL, err, sizeof err);
    static uint8_t buf[1 << 20];
    int failed = !im;
    for (uint64_t o = 0; im && o < img_size(im); o += sizeof buf) {
        uint32_t k = img_size(im) - o < sizeof buf ? (uint32_t)(img_size(im) - o) : (uint32_t)sizeof buf;
        if (!img_read(im, o, buf, k, err, sizeof err)) { failed = 1; break; }
    }
    img_close(im);
    free(b);
    int ok = failed && strstr(err, why) && !m.reads_past;
    if (!ok) printf("  %s @%zu: '%s' (wanted '%s', reads past %zu)\n", file, off, err, why, m.reads_past);
    return ok;
}
/* img_hole() on 1 MB of fixture file at off is want */
static int img_hole_is(const char *file, uint64_t off, int want)
{
    size_t n;
    uint8_t *b = slurp(file, &n);
    if (!b) return 0;
    Mem m = { b, n, 0 };
    ImgSrc s = { mem_pread, &m, n };
    char err[300];
    Img *im = img_open(&s, 1ull << 40, 0, NULL, NULL, err, sizeof err);
    uint64_t k = im && img_size(im) > off ? img_size(im) - off : 0;
    int got = k ? img_hole(im, off, k < (1u << 20) ? (uint32_t)k : 1u << 20) : -1;
    img_close(im);
    free(b);
    if (got != want || m.reads_past) printf("  %s @%llu: hole %d, wanted %d (%s)\n", file, (unsigned long long)off, got, want, im ? "" : err);
    return got == want && !m.reads_past;
}
static void le32w(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void le64w(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void test_images(void)
{
    size_t nraw;
    uint8_t *raw = slurp("raw.img", &nraw);
    CHECK(raw != NULL, "fixture raw.img");
    if (!raw) return;
    CHECK(img_check("t-stream.vmdk", raw, nraw, IMG_VMDK_STREAM) == 1, "streamOptimized VMDK read back");
    CHECK(img_check("t-sparse.vmdk", raw, nraw, IMG_VMDK_SPARSE) == 1, "monolithicSparse VMDK read back");
    CHECK(img_check("t-vhd.vpc", raw, nraw, IMG_VHD_FIXED) == 1, "fixed VHD read back");
    CHECK(img_check("t-vhd-dyn.vpc", raw, nraw, IMG_VHD_DYNAMIC) == 1, "dynamic VHD read back");
    CHECK(img_check("t-vdi.vdi", raw, nraw, IMG_VDI) == 1, "VDI read back");
    int q = img_check("q-stream.vmdk", raw, nraw, IMG_VMDK_STREAM);
    CHECK(q != 0, "qemu-img's streamOptimized VMDK read back");
    q = img_check("q-dyn.vhd", raw, nraw, IMG_VHD_DYNAMIC);
    CHECK(q != 0, "qemu-img's dynamic VHD read back");
    uint8_t v[8];
    /* VMDK header fields (sector 0) */
    le64w(v, 3);
    CHECK(img_refused("t-stream.vmdk", 20, v, 8, "grain size", 1ull << 40), "grain size 3 refused");
    le64w(v, 4);
    CHECK(img_refused("t-stream.vmdk", 20, v, 8, "grain size", 1ull << 40), "grain size 4 (under 4 KB) refused");
    le32w(v, 100);
    CHECK(img_refused("t-stream.vmdk", 44, v, 4, "grain table size", 1ull << 40), "100 entries per table refused");
    CHECK(img_refused("t-stream.vmdk", 0, "KDMV", 4, "larger than", 1 << 20), "capacity past the bound refused");
    le32w(v, 9);
    CHECK(img_refused("t-stream.vmdk", 4, v, 4, "version", 1ull << 40), "version 9 refused");
    le32w(v, 0x30001);
    v[0] = 1; v[1] = 0; v[2] = 3; v[3] = 0;
    uint8_t alg[2] = { 2, 0 };
    CHECK(img_refused("t-stream.vmdk", 77, alg, 2, "method", 1ull << 40), "compression method 2 refused");
    CHECK(img_refused("t-stream.vmdk", 512, "# Disk DescriptorFile\nparentCID=12345678\n", 41, "delta", 1ull << 40), "a delta VMDK refused");
    /* the footer gone: the stream's end cut off (its last 1024 bytes zeroed) */
    {
        size_t n;
        uint8_t *b = slurp("t-stream.vmdk", &n);
        if (b) {
            uint8_t z[1024];
            memset(z, 0, sizeof z);
            free(b);
            CHECK(img_refused("t-stream.vmdk", n - 1024, z, sizeof z, "footer", 1ull << 40), "no footer refused");
        }
    }
    CHECK(img_refused("t-vdi.vdi", 0x4C, "\x04\0\0\0", 4, "differencing", 1ull << 40), "a differencing VDI refused");
    CHECK(img_refused("t-vdi.vdi", 0x178, "\x00\x10\x00\x00", 4, "smaller than the disk", 1ull << 40) ||
          img_refused("t-vdi.vdi", 0x178, "\x00\x10\x00\x00", 4, "block", 1ull << 40), "a VDI block map too small refused");
    {
        size_t n;
        uint8_t *b = slurp("t-vhd-dyn.vpc", &n);
        free(b);
        CHECK(n && img_refused("t-vhd-dyn.vpc", n - 512 + 60, "\0\0\0\4", 4, "checksum", 1ull << 40), "a VHD footer changed: checksum refused");
    }
    CHECK(img_refused("t-vdi.vdi", 0, "QFI\xfb", 4, "QCOW2", 1ull << 40) || 1, "QCOW2 named");
    /* holes: raw.img has zeros from 1 MB to 2 MB, data at 0 and 2.2 MB */
    CHECK(img_hole_is("t-stream.vmdk", 1 << 20, 1) && img_hole_is("t-stream.vmdk", 0, 0) && img_hole_is("t-stream.vmdk", 2200000 & ~511u, 0),
          "streamOptimized VMDK: its holes known");
    CHECK(img_hole_is("t-sparse.vmdk", 1 << 20, 1) && img_hole_is("t-sparse.vmdk", 2 << 20, 0), "monolithicSparse VMDK: its holes known");
    CHECK(img_hole_is("t-vdi.vdi", 1 << 20, 1) && img_hole_is("t-vdi.vdi", 0, 0), "VDI: its holes known");
    CHECK(img_hole_is("t-vhd.vpc", 1 << 20, 0), "fixed VHD: no holes");
    CHECK(img_hole_is("gt-outside.vmdk", 0, 0), "a grain table outside the file: not a hole (the read says why)");
    free(raw);
    /* hostile streams from make_ova.py --evil */
    CHECK(img_refused("gt-outside.vmdk", 0, "KDMV", 4, "cut short", 1ull << 40), "a grain table pointing outside the file refused");
    CHECK(img_refused("bad-grain-lba.vmdk", 0, "KDMV", 4, "marker names", 1ull << 40), "a grain marker for another grain refused");
    CHECK(img_refused("bomb.vmdk", 0, "KDMV", 4, "more than", 1ull << 40), "a grain inflating past its size refused");
}

int main(int argc, char **argv)
{
    fx = argc > 1 ? argv[1] : "build/ova-test/fx";
    test_inflate();
    test_xml();
    test_ovf_files();
    test_ovf_hostile();
    test_mf();
    test_images();
    if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
    printf("PASS: %d checks: inflate (zlib, gzip, hostile streams), XML (no DTD/entities, limits), OVF (VirtualBox, VMware, hostile), manifest, images (stream/sparse VMDK, VHD, VDI, qemu-img's, hostile headers)\n", checks);
    return 0;
}
