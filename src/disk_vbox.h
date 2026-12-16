/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * disk_vbox.h - what disk_vdi.h needs from a VirtualBox machine file (.vbox):
 * the VM's disk images and how they nest, its snapshots, and which disk
 * image each snapshot and the current state use. Included by disk_vdi.h.
 *
 * A .vbox file is XML. The parts read here (VirtualBox 4.0 and later):
 *
 *   <VirtualBox ...>
 *     <Machine uuid=... name=... currentSnapshot=...>
 *       <MediaRegistry><HardDisks>
 *         <HardDisk uuid="{..}" location="MyVM.vdi" format="VDI">
 *           <HardDisk uuid="{..}" location="Snapshots/{..}.vdi" format="VDI"/>
 *         </HardDisk>                      (a child image nests in its parent)
 *       </HardDisks></MediaRegistry>
 *       <Snapshot uuid="{..}" name="Snapshot 1"> ... <StorageControllers>
 *           <AttachedDevice type="HardDisk" ...><Image uuid="{..}"/></AttachedDevice>
 *         ... <Snapshots><Snapshot ...>...</Snapshot></Snapshots>
 *       </Snapshot>
 *       <StorageControllers> ... <AttachedDevice type="HardDisk"><Image uuid=../>
 *     </Machine>
 *
 * An <AttachedDevice type="HardDisk"> belongs to the innermost <Snapshot>
 * around it, or to the current state when there is none. Locations are
 * relative to the .vbox file's folder unless absolute.
 *
 * The file is untrusted input (a VM folder may come from anywhere): its size,
 * nesting depth, number of items and attribute lengths are bounded, every
 * index is checked against the text's length, and anything malformed is
 * refused rather than guessed at. Only plain XML is understood: elements,
 * attributes, the five named entities and numeric character references,
 * comments, processing instructions, CDATA; no DTDs.
 */

#define VB_MAX_FILE  (16u << 20)
#define VB_MAX_ITEMS 4096
#define VB_MAX_DEPTH 256
#define VB_MAX_VALUE 4096

typedef struct { uint8_t uuid[16]; char *loc, *fmt; int parent; } VbDisk;   /* parent: index, -1 = a base */
typedef struct { uint8_t uuid[16]; char *name; int parent; } VbSnap;
typedef struct { uint8_t uuid[16]; int snap; } VbAtt;                       /* snap -1 = the current state */
typedef struct { VbDisk *disk; VbSnap *snap; VbAtt *att; int ndisk, nsnap, natt, machine; } VbMachine;

static void vb_free(VbMachine *m)
{
    for (int i = 0; i < m->ndisk; i++) { free(m->disk[i].loc); free(m->disk[i].fmt); }
    for (int i = 0; i < m->nsnap; i++) free(m->snap[i].name);
    free(m->disk); free(m->snap); free(m->att);
    memset(m, 0, sizeof *m);
}

static int vb_hex(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" (braces optional), n bytes of it,
 * into the 16 bytes VirtualBox stores in a VDI header: its RTUUID in memory
 * on x86, where the first three fields are little-endian. 1 = ok. */
static int vb_uuid_n(const char *s, size_t n, uint8_t u[16])
{
    uint8_t be[16];
    size_t i = 0;
    int k = 0;
    if (n && s[0] == '{') {
        if (n < 2 || s[n - 1] != '}') return 0;
        s++; n -= 2;
    }
    if (n != 36) return 0;
    for (; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; continue; }
        int hi = vb_hex(s[i]), lo = i + 1 < 36 ? vb_hex(s[i + 1]) : -1;
        if (hi < 0 || lo < 0) return 0;
        be[k++] = (uint8_t)(hi << 4 | lo);
        i++;
    }
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    for (k = 0; k < 16; k++) u[k] = be[order[k]];
    return 1;
}
static int vb_uuid(const char *s, uint8_t u[16]) { return vb_uuid_n(s, strlen(s), u); }

/* An attribute value with its entities decoded, NUL-terminated, malloc'd;
 * NULL when it is malformed or too long (a NUL inside is malformed too). */
static char *vb_value(const char *p, size_t n)
{
    if (n > VB_MAX_VALUE) return NULL;
    char *o = (char *)malloc(n + 1);
    size_t k = 0;
    if (!o) return NULL;
    for (size_t i = 0; i < n; i++) {
        unsigned c = (uint8_t)p[i];
        if (!c) goto bad;
        if (c != '&') { o[k++] = (char)c; continue; }
        const char *e = (const char *)memchr(p + i, ';', n - i);
        if (!e) goto bad;
        size_t len = (size_t)(e - (p + i)) + 1;   /* "&...;" */
        static const struct { const char *s; char c; } ent[] = {
            { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
        int done = 0;
        for (unsigned j = 0; j < sizeof ent / sizeof ent[0]; j++)
            if (len == strlen(ent[j].s) && !memcmp(p + i, ent[j].s, len)) { o[k++] = ent[j].c; done = 1; }
        if (!done) {   /* &#NNN; or &#xHHH; */
            if (len < 4 || len > 12 || p[i + 1] != '#') goto bad;
            int hex = p[i + 2] == 'x';
            uint32_t v = 0;
            for (size_t j = i + 2 + hex; j < i + len - 1; j++) {
                int d = hex ? vb_hex(p[j]) : (p[j] >= '0' && p[j] <= '9' ? p[j] - '0' : -1);
                if (d < 0) goto bad;
                v = v * (hex ? 16 : 10) + (uint32_t)d;
                if (v > 0x10FFFF) goto bad;
            }
            if (!v || (v >= 0xD800 && v <= 0xDFFF) || i + 2 + hex == i + len - 1) goto bad;
            /* the UTF-8 form is never longer than the reference ("&#x10FFFF;" is 10 bytes, its UTF-8 4) */
            if (v < 0x80) o[k++] = (char)v;
            else if (v < 0x800) { o[k++] = (char)(0xC0 | v >> 6); o[k++] = (char)(0x80 | (v & 63)); }
            else if (v < 0x10000) { o[k++] = (char)(0xE0 | v >> 12); o[k++] = (char)(0x80 | (v >> 6 & 63)); o[k++] = (char)(0x80 | (v & 63)); }
            else { o[k++] = (char)(0xF0 | v >> 18); o[k++] = (char)(0x80 | (v >> 12 & 63)); o[k++] = (char)(0x80 | (v >> 6 & 63)); o[k++] = (char)(0x80 | (v & 63)); }
        }
        i += len - 1;
    }
    o[k] = 0;
    return o;
bad:
    free(o);
    return NULL;
}

static int vb_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* first index >= from where needle starts, or n */
static size_t vb_find(const char *s, size_t n, size_t from, const char *needle)
{
    size_t m = strlen(needle);
    for (size_t i = from; i < n && n - i >= m; i++)
        if (s[i] == needle[0] && !memcmp(s + i, needle, m)) return i;
    return n;
}

enum { VB_OTHER, VB_MACHINE, VB_HARDDISK, VB_SNAPSHOT, VB_ATT_HD, VB_IMAGE };

/* name without a namespace prefix, compared with lit */
static int vb_is(const char *p, size_t n, const char *lit)
{
    const char *c = (const char *)memchr(p, ':', n);
    if (c) { n -= (size_t)(c + 1 - p); p = c + 1; }
    return n == strlen(lit) && !memcmp(p, lit, n);
}

/* Parse the text s[0..n) into m. NULL = ok, else what is wrong. */
/* global: VirtualBox's own VirtualBox.xml (no <Machine>; its media registry
 * holds the disks of VMs with linked clones and of older VMs). */
static const char *vb_parse(VbMachine *m, const char *s, size_t n, int global)
{
    struct { const char *name; size_t nlen; int kind, idx; } *st;
    int depth = 0;
    const char *err = NULL;
    memset(m, 0, sizeof *m);
    m->disk = (VbDisk *)calloc(VB_MAX_ITEMS, sizeof *m->disk);
    m->snap = (VbSnap *)calloc(VB_MAX_ITEMS, sizeof *m->snap);
    m->att = (VbAtt *)calloc(VB_MAX_ITEMS, sizeof *m->att);
    st = calloc(VB_MAX_DEPTH, sizeof *st);
    if (!m->disk || !m->snap || !m->att || !st) { free(st); return "out of memory"; }
#define VB_FAIL(msg) do { err = (msg); goto out; } while (0)
    size_t i = 0;
    while (i < n) {
        const char *lt = (const char *)memchr(s + i, '<', n - i);
        if (!lt) break;
        i = (size_t)(lt - s);
        size_t rest = n - i;
        if (rest >= 4 && !memcmp(s + i, "<!--", 4)) {
            size_t e = vb_find(s, n, i + 4, "-->");
            if (e == n) VB_FAIL("unterminated comment");
            i = e + 3; continue;
        }
        if (rest >= 9 && !memcmp(s + i, "<![CDATA[", 9)) {
            size_t e = vb_find(s, n, i + 9, "]]>");
            if (e == n) VB_FAIL("unterminated CDATA section");
            i = e + 3; continue;
        }
        if (rest >= 2 && s[i + 1] == '?') {
            size_t e = vb_find(s, n, i + 2, "?>");
            if (e == n) VB_FAIL("unterminated processing instruction");
            i = e + 2; continue;
        }
        if (rest >= 2 && s[i + 1] == '!') {
            size_t e = vb_find(s, n, i + 2, ">");
            if (e == n) VB_FAIL("unterminated declaration");
            i = e + 1; continue;
        }
        size_t j = i + 1;
        int end = j < n && s[j] == '/';
        if (end) j++;
        size_t nb = j;
        while (j < n && !vb_space(s[j]) && s[j] != '>' && s[j] != '/' && s[j] != '<' && s[j] != '=') j++;
        const char *name = s + nb;
        size_t nlen = j - nb;
        if (!nlen) VB_FAIL("malformed tag");
        if (end) {
            while (j < n && vb_space(s[j])) j++;
            if (j >= n || s[j] != '>') VB_FAIL("malformed end tag");
            if (!depth || st[depth - 1].nlen != nlen || memcmp(st[depth - 1].name, name, nlen))
                VB_FAIL("end tag does not match its start tag");
            depth--;
            i = j + 1;
            continue;
        }
        /* attributes */
        const char *a_uuid = NULL, *a_loc = NULL, *a_fmt = NULL, *a_name = NULL, *a_type = NULL;
        size_t l_uuid = 0, l_loc = 0, l_fmt = 0, l_name = 0, l_type = 0;
        int self = 0;
        for (;;) {
            while (j < n && vb_space(s[j])) j++;
            if (j >= n) VB_FAIL("unterminated tag");
            if (s[j] == '>') { j++; break; }
            if (s[j] == '/') {
                if (j + 1 < n && s[j + 1] == '>') { j += 2; self = 1; break; }
                VB_FAIL("malformed tag");
            }
            size_t ab = j;
            while (j < n && !vb_space(s[j]) && s[j] != '=' && s[j] != '>' && s[j] != '/' && s[j] != '<') j++;
            const char *an = s + ab;
            size_t alen = j - ab;
            if (!alen) VB_FAIL("malformed attribute");
            while (j < n && vb_space(s[j])) j++;
            if (j >= n || s[j] != '=') VB_FAIL("attribute without a value");
            j++;
            while (j < n && vb_space(s[j])) j++;
            if (j >= n || (s[j] != '"' && s[j] != '\'')) VB_FAIL("attribute value without quotes");
            char q = s[j++];
            const char *ve = (const char *)memchr(s + j, q, n - j);
            if (!ve) VB_FAIL("unterminated attribute value");
            const char *v = s + j;
            size_t vlen = (size_t)(ve - v);
            if (memchr(v, '<', vlen)) VB_FAIL("'<' inside an attribute value");
            j = (size_t)(ve - s) + 1;
            if (alen == 4 && !memcmp(an, "uuid", 4)) { a_uuid = v; l_uuid = vlen; }
            else if (alen == 8 && !memcmp(an, "location", 8)) { a_loc = v; l_loc = vlen; }
            else if (alen == 6 && !memcmp(an, "format", 6)) { a_fmt = v; l_fmt = vlen; }
            else if (alen == 4 && !memcmp(an, "name", 4)) { a_name = v; l_name = vlen; }
            else if (alen == 4 && !memcmp(an, "type", 4)) { a_type = v; l_type = vlen; }
        }
        int up = depth ? st[depth - 1].kind : -1, kind = VB_OTHER, idx = -1;
        int snap = -1;   /* innermost enclosing <Snapshot> */
        for (int k = depth - 1; k >= 0; k--) if (st[k].kind == VB_SNAPSHOT) { snap = st[k].idx; break; }
        if (vb_is(name, nlen, "Machine")) {
            kind = VB_MACHINE;
            m->machine++;
        } else if (vb_is(name, nlen, "HardDisk")) {
            kind = VB_HARDDISK;
            if (m->ndisk >= VB_MAX_ITEMS) VB_FAIL("too many disk images");
            VbDisk *d = &m->disk[m->ndisk];
            if (!a_uuid || !vb_uuid_n(a_uuid, l_uuid, d->uuid)) VB_FAIL("a HardDisk without a valid uuid");
            if (a_loc && !(d->loc = vb_value(a_loc, l_loc))) VB_FAIL("a HardDisk location that cannot be read");
            if (a_fmt && !(d->fmt = vb_value(a_fmt, l_fmt))) { free(d->loc); d->loc = NULL; VB_FAIL("a HardDisk format that cannot be read"); }
            d->parent = up == VB_HARDDISK ? st[depth - 1].idx : -1;
            idx = m->ndisk++;
        } else if (vb_is(name, nlen, "Snapshot")) {
            kind = VB_SNAPSHOT;
            if (m->nsnap >= VB_MAX_ITEMS) VB_FAIL("too many snapshots");
            VbSnap *p = &m->snap[m->nsnap];
            if (!a_uuid || !vb_uuid_n(a_uuid, l_uuid, p->uuid)) VB_FAIL("a Snapshot without a valid uuid");
            if (!(p->name = a_name ? vb_value(a_name, l_name) : vb_value("", 0))) VB_FAIL("a Snapshot name that cannot be read");
            p->parent = snap;
            idx = m->nsnap++;
        } else if (vb_is(name, nlen, "AttachedDevice")) {
            kind = a_type && l_type == 8 && !memcmp(a_type, "HardDisk", 8) ? VB_ATT_HD : VB_OTHER;
        } else if (vb_is(name, nlen, "Image")) {
            kind = VB_IMAGE;
            if (up == VB_ATT_HD) {
                if (m->natt >= VB_MAX_ITEMS) VB_FAIL("too many attached disks");
                if (!a_uuid || !vb_uuid_n(a_uuid, l_uuid, m->att[m->natt].uuid)) VB_FAIL("an attached disk without a valid uuid");
                m->att[m->natt++].snap = snap;
            }
        }
        if (!self) {
            if (depth >= VB_MAX_DEPTH) VB_FAIL("elements nested too deeply");
            st[depth].name = name; st[depth].nlen = nlen; st[depth].kind = kind; st[depth].idx = idx;
            depth++;
        }
        i = j;
    }
    if (depth) VB_FAIL("unterminated element");
    if (!global && m->machine != 1) VB_FAIL("not a VirtualBox machine file (no single <Machine> element)");
    if (global && m->machine) VB_FAIL("not VirtualBox's global settings file");
out:
#undef VB_FAIL
    free(st);
    if (err) vb_free(m);
    return err;
}

/* Read and parse a .vbox file. NULL = ok, else what is wrong. */
static const char *vb_load_any(const char *path, VbMachine *m, int global)
{
    HostFile f;
    int ro;
    memset(m, 0, sizeof *m);
    if (!host_open(&f, path, 0, &ro)) return "cannot open it";
    uint64_t n = host_size(f);
    if (n > VB_MAX_FILE) { host_close(f); return "too big for a VirtualBox machine file"; }
    char *s = (char *)malloc((size_t)n + 1);
    if (!s) { host_close(f); return "out of memory"; }
    int ok = !n || host_pread(f, 0, s, (uint32_t)n);
    host_close(f);
    if (!ok) { free(s); return "cannot read it"; }
    s[n] = 0;
    const char *err = vb_parse(m, s, (size_t)n, global);
    free(s);
    return err;
}
static const char *vb_load(const char *path, VbMachine *m) { return vb_load_any(path, m, 0); }
