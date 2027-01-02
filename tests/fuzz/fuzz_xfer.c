// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_xfer.c - libFuzzer harness for the guest agent protocol's trees of
 * files and list of VMs (src/ctl/agent_proto.c). First byte: what the rest is.
 *  0  a path, 1 a VM's name: whatever comes out keeps the rules, and
 *     cleaning it again changes nothing;
 *  2  a stream of messages through the decoder, each body to its parser and
 *     to the receiver's account: what is taken stays inside BEGIN's numbers
 *     and the credit; TARGETS parsed is written back and parsed the same.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ctl/agent_proto.h"   /* -Isrc; linked with src/ctl/agent_proto.c */

#define MUST(c) do { if (!(c)) abort(); } while (0)

static void path(const uint8_t *in, size_t n)
{
    char a[AGP_PATH_MAX + 1], b[AGP_PATH_MAX + 1];
    size_t k = agp_path_clean(in, n, a);
    if (!k) return;
    MUST(k <= AGP_PATH_MAX && strlen(a) == k && agp_utf8_ok((const uint8_t *)a, k));
    MUST(a[0] != '/' && a[k - 1] != '/' && !strstr(a, "//") && !strpbrk(a, "\\:*?\"<>|"));
    unsigned parts = 1;
    for (const char *p = a; *p; p++) parts += *p == '/';
    MUST(parts <= AGP_PATH_DEPTH);
    for (const char *p = a; p; p = strchr(p, '/') ? strchr(p, '/') + 1 : NULL) {
        size_t l = strcspn(p, "/");
        MUST(l && l <= AGP_NAME_OUT && p[l - 1] != '.' && p[l - 1] != ' ');   /* so neither "." nor ".." */
        char part[AGP_NAME_OUT + 2];
        memcpy(part, p, l); part[l] = 0;
        MUST(agp_name_defuse(part, sizeof part) == l);                        /* nothing left that Explorer acts on */
    }
    MUST(agp_path_clean((const uint8_t *)a, k, b) == k && !memcmp(a, b, k));
}

static void label(const uint8_t *in, size_t n)
{
    char a[AGP_LABEL_MAX + 1], b[AGP_LABEL_MAX + 1];
    size_t k = agp_label_clean(in, n, a);
    MUST(k <= AGP_LABEL_MAX && strlen(a) == k && agp_utf8_ok((const uint8_t *)a, k));
    for (size_t i = 0; i < k; i++) MUST((uint8_t)a[i] >= 0x20 && a[i] != 0x7F);
    MUST(agp_label_clean((const uint8_t *)a, k, b) == k && !memcmp(a, b, k));
}

static void stream(const uint8_t *in, size_t n)
{
    static uint8_t body[AGP_BODY_MAX], back[AGP_TARGETS_BODY_MAX];
    static AgpTargets l, m;
    AgpDec d;
    AgpXferIn x;
    uint64_t given = 0, used = 0;
    int on = 0;
    agp_dec_init(&d, body);
    while (n) {
        size_t k = agp_dec_feed(&d, in, n);
        in += k; n -= k;
        if (d.bad) return;
        if (!d.ready) continue;
        AgpXferBegin g;
        AgpXferEntry e;
        uint32_t id, v, f, len;
        const uint8_t *p;
        switch (d.type) {
        case AGP_XFER_BEGIN:
            if (!agp_parse_xfer_begin(d.body, d.len, &g)) break;
            MUST(g.id && g.entries && g.entries <= AGP_XFER_ENTRIES_MAX && strlen(g.name) <= AGP_LABEL_MAX);
            agp_xfer_start(&x, &g);
            given = used = 0; on = 1;
            break;
        case AGP_XFER_ENTRY:
            if (!agp_parse_xfer_entry(d.body, d.len, &e)) break;
            path(e.path, e.path_len);
            if (!on) break;
            if (agp_xfer_take_entry(&x, d.len, &e)) on = 0;
            else used += AGP_XFER_ENTRY_COST;
            break;
        case AGP_XFER_DATA:
            if (!agp_parse_xfer_data(d.body, d.len, &id, &p, &len) || !on) break;
            if (agp_xfer_take_data(&x, d.len, len)) on = 0;
            else used += AGP_HDR + d.len;
            break;
        case AGP_XFER_END:
            if (agp_parse_xfer_end(d.body, d.len, &id, &v) && on && !agp_xfer_take_end(&x))
                MUST(x.entries_got == x.entries && x.bytes_got == x.bytes);
            break;
        case AGP_XFER_CREDIT: if (agp_parse_xfer_credit(d.body, d.len, &id, &v) && on) given += agp_xfer_grant(&x, v); break;
        case AGP_XFER_STATUS: if (agp_parse_xfer_status(d.body, d.len, &id, &v, &f)) MUST(agp_err_text(v)); break;
        case AGP_TARGETS:
            if (!agp_parse_targets(d.body, d.len, &id, &v, &l)) break;
            f = agp_put_targets(back, sizeof back, id, v, &l);
            MUST(f && agp_parse_targets(back, f, &id, &len, &m) && len == v && m.n == l.n);
            for (uint32_t i = 0; i < l.n; i++) MUST(m.t[i].target == l.t[i].target && m.t[i].state == l.t[i].state && !strcmp(m.t[i].name, l.t[i].name));
            break;
        default: break;
        }
        if (on) MUST(used <= given && x.credit == given - used && x.credit <= AGP_XFER_WINDOW && x.bytes_got + x.left <= x.bytes &&
                     x.entries_got <= x.entries && x.files <= x.entries_got);
        agp_dec_next(&d);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size) return 0;
    switch (data[0] % 3) {
    case 0: path(data + 1, size - 1); break;
    case 1: label(data + 1, size - 1); break;
    default: stream(data + 1, size - 1); break;
    }
    return 0;
}
