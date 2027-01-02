// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_agent_xfer.c - the guest agent protocol's trees of files and list of
 * VMs (XFER_*, TARGETS: src/ctl/agent_proto.c), pure code:
 *  - every body cut short, too long, with fields past their limits;
 *  - paths: "..", empty parts, too deep, separators, bidirectional
 *    controls, shell files; cleaning twice changes nothing;
 *  - VM names: one line, 64 bytes, cut at a character;
 *  - the receiver's account: credit ignored, entries and bytes that do not
 *    add up, a file cut off by the next one.
 * tests/test_agent.sh runs it under ASan and UBSan.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ctl/agent_proto.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void test_bodies(void)
{
    uint8_t b[AGP_PATH_MAX + 64];
    AgpXferBegin g = { 7, 3, 2, 100, "VM A" }, h;
    uint32_t n = agp_put_xfer_begin(b, sizeof b, &g);
    CHECK(n == 28 && agp_parse_xfer_begin(b, n, &h) && h.id == 7 && h.target == 3 && h.entries == 2 && h.bytes == 100 && !strcmp(h.name, "VM A"),
          "BEGIN round trip");
    for (uint32_t k = 0; k < 24; k++) CHECK(!agp_parse_xfer_begin(b, k, &h), "BEGIN cut to %u", k);
    CHECK(agp_parse_xfer_begin(b, 24, &h) && !h.name[0], "BEGIN without a name");
    memset(b + 24, 'n', 65);
    CHECK(agp_parse_xfer_begin(b, 24 + 64, &h) && strlen(h.name) == 64 && !agp_parse_xfer_begin(b, 24 + 65, &h), "a name of 64 bytes, not 65");
    static const struct { uint32_t off, v; const char *what; } bad[] = {
        { 0, 0, "id 0" }, { 8, 0, "no entries" }, { 8, AGP_XFER_ENTRIES_MAX + 1, "too many entries" }, { 12, 1, "flags" }, { 20, 0x80000000u, "too many bytes" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        n = agp_put_xfer_begin(b, sizeof b, &g);
        agp_p32(b + bad[i].off, bad[i].v);
        CHECK(!agp_parse_xfer_begin(b, n, &h), "BEGIN with %s refused", bad[i].what);
    }
    CHECK(!agp_put_xfer_begin(b, 27, &g), "BEGIN: no room");

    AgpXferEntry e;
    n = agp_put_xfer_entry(b, sizeof b, 7, AGP_KIND_FILE, 5, "d/a");
    CHECK(n == 19 && agp_parse_xfer_entry(b, n, &e) && e.id == 7 && e.kind == AGP_KIND_FILE && e.size == 5 && e.path_len == 3 && !memcmp(e.path, "d/a", 3),
          "ENTRY round trip");
    for (uint32_t k = 0; k <= 16; k++) CHECK(!agp_parse_xfer_entry(b, k, &e), "ENTRY cut to %u", k);
    memset(b + 16, 'p', AGP_PATH_MAX + 1);
    CHECK(agp_parse_xfer_entry(b, 16 + AGP_PATH_MAX, &e) && !agp_parse_xfer_entry(b, 17 + AGP_PATH_MAX, &e), "the longest path, and one more");
    b[5] = 1; CHECK(!agp_parse_xfer_entry(b, 20, &e), "ENTRY's zero bytes"); b[5] = 0;
    b[4] = 3; CHECK(!agp_parse_xfer_entry(b, 20, &e), "kind 3"); b[4] = 0; CHECK(!agp_parse_xfer_entry(b, 20, &e), "kind 0");
    b[4] = 2; CHECK(!agp_parse_xfer_entry(b, 20, &e), "a folder with a size");
    b[4] = 1; agp_p64(b + 8, ~0ull); CHECK(!agp_parse_xfer_entry(b, 20, &e), "a huge size");
    CHECK(AGP_XFER_ENTRY_COST >= AGP_HDR + 16 + AGP_PATH_MAX, "an entry's price covers the longest one");

    uint32_t id, v, f, len;
    const uint8_t *d;
    static uint8_t big[AGP_CHUNK + 8];
    agp_p32(big, 9);
    CHECK(!agp_parse_xfer_data(big, 4, &id, &d, &len) && agp_parse_xfer_data(big, 5, &id, &d, &len) && id == 9 && len == 1 &&
          agp_parse_xfer_data(big, 4 + AGP_CHUNK, &id, &d, &len) && !agp_parse_xfer_data(big, 5 + AGP_CHUNK, &id, &d, &len), "DATA's sizes");
    agp_p32(b, 9); agp_p32(b + 4, 1); agp_p32(b + 8, 4);
    CHECK(agp_parse_xfer_end(b, 8, &id, &v) && v == 1 && !agp_parse_xfer_end(b, 7, &id, &v) && !agp_parse_xfer_end(b, 9, &id, &v), "END");
    CHECK(agp_parse_xfer_credit(b, 8, &id, &v) && v == 1, "CREDIT");
    CHECK(agp_parse_xfer_status(b, 12, &id, &v, &f) && f == 4 && !agp_parse_xfer_status(b, 8, &id, &v, &f), "STATUS");
    agp_p32(b + 4, 2); CHECK(!agp_parse_xfer_end(b, 8, &id, &v), "END 2 refused");
    agp_p32(b + 4, 0); CHECK(!agp_parse_xfer_credit(b, 8, &id, &v), "no credit refused");
    agp_p32(b + 4, AGP_XFER_WINDOW + 1); CHECK(!agp_parse_xfer_credit(b, 8, &id, &v), "credit over the window refused");
    agp_p32(b + 8, AGP_XFER_ENTRIES_MAX + 1); CHECK(!agp_parse_xfer_status(b, 12, &id, &v, &f), "STATUS with too many files");
    for (uint32_t s = 0; s <= AGP_E_RATE; s++) CHECK(strcmp(agp_err_text(s), "unknown error"), "status %u has a text", s);
}

static const char *clean(const char *in)
{
    static char o[AGP_PATH_MAX + 1];
    return agp_path_clean((const uint8_t *)in, strlen(in), o) ? o : NULL;
}
static void test_paths(void)
{
    static const struct { const char *in, *out; } t[] = {
        { "a", "a" }, { "a/b/c.txt", "a/b/c.txt" }, { "", NULL }, { "/a", NULL }, { "a/", NULL }, { "a//b", NULL },
        { "..", NULL }, { "a/../b", NULL }, { "a/./b", NULL }, { "a/...", NULL }, { "a\\..\\b", "a_.._b" }, { "C:/x", "C_/x" },
        { "con/nul.txt", "_con/_nul.txt" }, { "d/desktop.ini", "d/desktop.ini_" }, { "x.URL/y.lnk", "x.URL_/y.lnk_" },
        { "d/a\xe2\x80\xae" "gpj.exe", "d/a_gpj.exe" }, { "d/\xff", NULL }, { "d /x. ", "d/x" }, { "a/b:stream", "a/b_stream" },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        const char *o = clean(t[i].in);
        CHECK(t[i].out ? o && !strcmp(o, t[i].out) : !o, "path \"%s\": got %s", t[i].in, o ? o : "(refused)");
    }
    char o[AGP_PATH_MAX + 1], p[AGP_PATH_MAX + 2];
    CHECK(!agp_path_clean((const uint8_t *)"a\0b", 3, o), "a NUL in a path");
    for (int i = 0; i < 33; i++) { p[2 * i] = 'd'; p[2 * i + 1] = '/'; }
    CHECK(agp_path_clean((const uint8_t *)p, 63, o) && !agp_path_clean((const uint8_t *)p, 65, o), "32 parts, not 33");
    /* growing past the limit: 1024 bytes of names that each get a '_' */
    size_t n = 0;
    for (int i = 0; i < 5; i++) { memset(p + n, 'x', 200); memcpy(p + n + 196, ".lnk", 4); n += 200; p[n++] = '/'; }
    memset(p + n, 'y', AGP_PATH_MAX - n);
    CHECK(agp_path_clean((const uint8_t *)p, AGP_PATH_MAX, o) <= AGP_PATH_MAX, "a path that grows stays inside");
    size_t k = agp_path_clean((const uint8_t *)p, 200, o);
    CHECK(k == AGP_NAME_OUT && !strcmp(o + k - 5, ".lnk_"), "a longest name defused keeps its harmless ending: %s", o + k - 5);
    char o2[AGP_PATH_MAX + 1];
    CHECK(agp_path_clean((const uint8_t *)o, k, o2) == k && !strcmp(o, o2), "and again the same");
    /* every ending that is defused, at and around the longest name: the '_'
     * is never what gets cut off (a long ending once lost it at 200 bytes) */
    static const char *const ext[] = { ".lnk", ".url", ".scf", ".library-ms", ".searchConnector-ms", ".website",
                                       ".appref-ms", ".theme", ".themepack", ".pif", ".desklink", ".mapimail" };
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++)
        for (size_t len = AGP_NAME_OUT - 3; len <= AGP_NAME_OUT; len++)
            for (int wide = 0; wide < 2; wide++) {
                size_t el = strlen(ext[i]);
                memset(p, 'x', len);
                memcpy(p + len - el, ext[i], el);
                if (wide) memcpy(p + len - el - 2, "\xc3\xa4", 2);   /* a character of two bytes before the ending */
                k = agp_path_clean((const uint8_t *)p, len, o);
                CHECK(k && k <= AGP_NAME_OUT && k > el && o[k - 1] == '_' && !memcmp(o + k - 1 - el, ext[i], el) && agp_utf8_ok((const uint8_t *)o, k),
                      "%s, %zu bytes: still defused", ext[i], len);
            }
}

static void test_labels(void)
{
    static const struct { const char *in, *out; } t[] = {
        { "Work PC", "Work PC" }, { "", "" }, { "  a  ", "a" }, { "a\nb\x1b[2J", "a_b_[2J" }, { "a\xe2\x80\xae" "b", "a_b" },
        { "\xff\xfe", "__" }, { "M\xc3\xbcller: 1*", "M\xc3\xbcller: 1*" }, { "a\xe2\x80\xa8" "b", "a_b" }, { "\xc3", "_" },
    };
    char o[AGP_LABEL_MAX + 1];
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        size_t n = agp_label_clean((const uint8_t *)t[i].in, strlen(t[i].in), o);
        CHECK(n == strlen(o) && !strcmp(o, t[i].out), "label %zu: \"%s\"", i, o);
    }
    char b[90];
    for (int i = 0; i < 44; i++) memcpy(b + 2 * i, "\xc3\xa4", 2);
    CHECK(agp_label_clean((const uint8_t *)b, 88, o) == 64 && agp_label_clean((const uint8_t *)b + 1, 87, o) == 63, "cut at a character");
    CHECK(agp_label_clean((const uint8_t *)"a\0b", 3, o) == 3 && !strcmp(o, "a_b"), "a NUL in a name");
}

static uint32_t entry(AgpXferIn *x, uint32_t kind, uint64_t size)
{
    AgpXferEntry e = { x->id, kind, size, (const uint8_t *)"p", 1 };
    return agp_xfer_take_entry(x, 17, &e);
}
static void test_account(void)
{
    AgpXferBegin b = { 1, 0, 3, 10, "" };
    AgpXferIn x;
    agp_xfer_start(&x, &b);
    CHECK(entry(&x, AGP_KIND_DIR, 0) == AGP_E_PROTO, "nothing before the first credit");
    agp_xfer_start(&x, &b);
    CHECK(agp_xfer_grant(&x, AGP_XFER_WINDOW) == AGP_XFER_WINDOW && agp_xfer_grant(&x, 5) == 0 && x.credit == AGP_XFER_WINDOW, "no more than the window");
    CHECK(!entry(&x, AGP_KIND_DIR, 0) && !entry(&x, AGP_KIND_FILE, 10) && agp_xfer_take_end(&x) == AGP_E_PROTO, "not at its end");
    AgpXferIn y = x;
    CHECK(entry(&y, AGP_KIND_FILE, 0) == AGP_E_PROTO, "the next entry before the file is whole");
    y = x; CHECK(agp_xfer_take_data(&y, 4 + 11, 11) == AGP_E_PROTO, "more data than the file's size");
    y = x; CHECK(agp_xfer_take_data(&y, 4, 0) == AGP_E_PROTO, "no data");
    CHECK(!agp_xfer_take_data(&x, 4 + 4, 4) && x.files == 0 && !agp_xfer_take_data(&x, 4 + 6, 6) && x.files == 1, "a file in two pieces");
    y = x; CHECK(agp_xfer_take_data(&y, 5, 1) == AGP_E_PROTO, "data after the file");
    y = x; CHECK(entry(&y, AGP_KIND_FILE, 1) == AGP_E_PROTO, "more bytes than announced");
    CHECK(agp_xfer_take_end(&x) == AGP_E_PROTO, "an entry is missing");
    CHECK(!entry(&x, AGP_KIND_FILE, 0) && x.files == 2 && agp_xfer_take_end(&x) == AGP_E_OK, "an empty file, and the end");
    CHECK(entry(&x, AGP_KIND_DIR, 0) == AGP_E_PROTO, "one entry too many");
    CHECK(x.credit == AGP_XFER_WINDOW - 4 * AGP_XFER_ENTRY_COST - 2 * (AGP_HDR + 4) - 10, "what it cost (the refused entry too): %u", AGP_XFER_WINDOW - x.credit);
    b.bytes = 1000; b.entries = 1;
    agp_xfer_start(&x, &b);
    agp_xfer_grant(&x, AGP_XFER_ENTRY_COST + 111);
    CHECK(!entry(&x, AGP_KIND_FILE, 1000) && agp_xfer_take_data(&x, 104, 100) == AGP_E_PROTO, "one byte over the credit");
    /* fewer bytes than announced */
    b.bytes = 5;
    agp_xfer_start(&x, &b); agp_xfer_grant(&x, AGP_XFER_WINDOW);
    CHECK(!entry(&x, AGP_KIND_FILE, 0) && agp_xfer_take_end(&x) == AGP_E_PROTO, "bytes missing at the end");
}

static void test_targets(void)
{
    static AgpTargets l, o;
    static uint8_t b[AGP_TARGETS_BODY_MAX + 8];
    uint32_t id, st;
    l.n = 2;
    l.t[0] = (AgpTarget){ 1, AGP_E_OK, "B" };
    l.t[1] = (AgpTarget){ 2, AGP_E_PAUSED, "Lab\n2" };
    uint32_t n = agp_put_targets(b, sizeof b, 5, AGP_E_OK, &l);
    CHECK(n == 8 + 7 + 11 && agp_parse_targets(b, n, &id, &st, &o) && id == 5 && !st && o.n == 2 && o.t[1].target == 2 && o.t[1].state == AGP_E_PAUSED &&
          !strcmp(o.t[1].name, "Lab_2"), "TARGETS round trip, the name cleaned");
    for (uint32_t k = 0; k < n; k++) CHECK(!agp_parse_targets(b, k, &id, &st, &o), "TARGETS cut to %u", k);
    CHECK(!agp_parse_targets(b, n + 1, &id, &st, &o), "a byte after TARGETS");
    agp_p32(b + 8, 0); CHECK(!agp_parse_targets(b, n, &id, &st, &o), "target 0 in the list");
    agp_p32(b + 8, 1); b[13] = 0; CHECK(!agp_parse_targets(b, n, &id, &st, &o), "no name");
    b[13] = 65; CHECK(!agp_parse_targets(b, n, &id, &st, &o), "a name of 65 bytes");
    l.n = AGP_TARGETS_MAX;
    for (uint32_t i = 0; i < l.n; i++) { l.t[i].target = i + 1; l.t[i].state = 0; memset(l.t[i].name, 'n', AGP_LABEL_MAX); l.t[i].name[AGP_LABEL_MAX] = 0; }
    n = agp_put_targets(b, sizeof b, 5, 0, &l);
    CHECK(n == AGP_TARGETS_BODY_MAX && agp_parse_targets(b, n, &id, &st, &o) && o.n == AGP_TARGETS_MAX, "the longest list");
    CHECK(!agp_put_targets(b, AGP_TARGETS_BODY_MAX - 1, 5, 0, &l), "no room for it");
    agp_p16(b + 6, AGP_TARGETS_MAX + 1); CHECK(!agp_parse_targets(b, n, &id, &st, &o), "33 targets");
}

int main(void)
{
    test_bodies(); test_paths(); test_labels(); test_account(); test_targets();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
