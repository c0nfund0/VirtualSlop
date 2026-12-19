// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_update.c - vslop-manager's update check logic (src/manager_update_core.h):
 * the strict JSON reader on valid and invalid documents, the fields it
 * keeps, version order, which release each channel offers, skipping a
 * version, once a day, and the settings file. tests/test_update.sh builds
 * it with ASan and UBSan.
 */
#include "manager_update_core.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static UpdRelease rel[UPD_MAX_REL];

static int parse(const char *s, int *count)
{
    char err[200];
    return upd_parse_releases(s, strlen(s), rel, UPD_MAX_REL, count, err, sizeof err);
}
static int valid(const char *s) { int n; return parse(s, &n); }

static void test_json(void)
{
    static const char *const good[] = {
        "[]", " [ ] ", "{}", "[1, -0.5e+3, true, false, null, \"x\", [], {}]",
        "[{\"a\":{\"b\":[{\"c\":null}]}}]", "{\"tag_name\":\"v1.0.0\",\"body\":\"\\u00e4\\ud83d\\udcbe\\n\"}",
        "[0, 10, 1.25, 1E5, -1e-2]", "{\"k\":\"\\\"\\\\\\/\\b\\f\\n\\r\\t\"}", "{\"\xc3\xa4\":\"\xf0\x9f\x92\xbe\"}",
    };
    static const char *const bad[] = {
        "", "[", "]", "[1,]", "[,1]", "{\"a\":1,}", "{\"a\" 1}", "{a:1}", "[01]", "[1.]", "[.5]", "[1e]", "[+1]",
        "[tru]", "[nul]", "[\"\\x\"]", "[\"\\u12\"]", "[\"\\ud800\"]", "[\"\\udc00\"]", "[\"\\ud800\\u0041\"]",
        "[\"a\nb\"]", "[\"\xc0\xaf\"]", "[\"\xed\xa0\x80\"]", "[\"\xf4\x90\x80\x80\"]", "[\"\xe2\x82\"]", "[\"\x80\"]",
        "[] x", "[][]", "\"str\"", "1", "null", "[\"unterminated]", "{\"a\":1 \"b\":2}", "[1 2]",
        "// c\n[]", "[NaN]", "[Infinity]", "['a']",
    };
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) CHECK(valid(good[i]), "valid JSON refused: %s", good[i]);
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!valid(bad[i]), "invalid JSON taken: %s", bad[i]);
    /* nesting: UPD_MAX_DEPTH levels pass, one more fails */
    char deep[200];
    for (int d = UPD_MAX_DEPTH - 1; d <= UPD_MAX_DEPTH + 1; d++) {
        size_t o = 0;
        deep[o++] = '[';
        for (int i = 0; i < d; i++) deep[o++] = '[';
        for (int i = 0; i < d; i++) deep[o++] = ']';
        deep[o++] = ']';
        deep[o] = 0;
        CHECK(valid(deep) == (d + 1 <= UPD_MAX_DEPTH), "depth %d", d + 1);
    }
    /* a NUL byte inside the text is not JSON */
    int n;
    char err[200];
    CHECK(!upd_parse_releases("[\"a\0b\"]", 7, rel, UPD_MAX_REL, &n, err, sizeof err), "NUL in a string");
    CHECK(!upd_parse_releases("[]", UPD_MAX_REPLY + 1, rel, UPD_MAX_REL, &n, err, sizeof err) && strstr(err, "too long"), "size limit");
}

static void test_fields(void)
{
    int n = 0;
    const char *one =
        "{\"url\":\"https://api.github.com/x\",\"html_url\":\"https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.2.0\","
        "\"tag_name\":\"v0.2.0\",\"name\":\"VirtualSlop 0.2.0\",\"draft\":false,\"prerelease\":false,"
        "\"published_at\":\"2026-12-20T10:00:00Z\",\"author\":{\"login\":\"x\",\"id\":1},\"assets\":[{\"name\":\"a.zip\"}],"
        "\"body\":\"## Added\\r\\n- one\\u202e evil\\u0007\\n- two\\tok\"}";
    CHECK(parse(one, &n) && n == 1, "one release");
    CHECK(!strcmp(rel[0].tag, "v0.2.0") && !strcmp(rel[0].name, "VirtualSlop 0.2.0") && !rel[0].draft && !rel[0].prerelease && !rel[0].bad, "fields");
    CHECK(!strcmp(rel[0].url, "https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.2.0"), "url kept: %s", rel[0].url);
    CHECK(!strcmp(rel[0].date, "2026-12-20T10:00:00Z"), "date");
    CHECK(!strcmp(rel[0].notes, "## Added\n- one evil\n- two\tok"), "notes as plain text: [%s]", rel[0].notes);
    /* a link elsewhere is replaced by the releases page */
    CHECK(parse("{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://evil.example/c0nfund0/VirtualSlop/releases/x\"}", &n) &&
          !strcmp(rel[0].url, UPD_PAGE), "foreign url");
    CHECK(parse("{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://github.com/c0nfund0/VirtualSlop/releases/../../evil\\\"x\"}", &n) &&
          !strcmp(rel[0].url, UPD_PAGE), "url with a quote");
    CHECK(parse("{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://github.com/c0nfund0/VirtualSlopX/releases/x\"}", &n) &&
          !strcmp(rel[0].url, UPD_PAGE), "url of another repository");
    /* wrong types and long values make a release bad, null names do not */
    CHECK(parse("{\"tag_name\":1}", &n) && rel[0].bad, "tag of the wrong type");
    CHECK(parse("{\"tag_name\":\"v1.0.0\",\"draft\":\"no\"}", &n) && rel[0].bad, "draft of the wrong type");
    CHECK(parse("{\"tag_name\":\"v1.0.0\",\"name\":null,\"body\":null}", &n) && !rel[0].bad, "null name and body");
    CHECK(parse("{\"tag_name\":\"v1.0.0 x\"}", &n) && rel[0].bad, "tag with a space");
    char big[300];
    snprintf(big, sizeof big, "{\"tag_name\":\"v%0100d\"}", 1);
    CHECK(parse(big, &n) && rel[0].bad, "tag too long");
    /* long notes are cut on a character boundary */
    static char longn[UPD_NOTES * 3];
    size_t o = (size_t)snprintf(longn, sizeof longn, "{\"tag_name\":\"v1.0.0\",\"body\":\"");
    for (int i = 0; i < UPD_NOTES; i++) { memcpy(longn + o, "\xc3\xa4", 2); o += 2; }
    memcpy(longn + o, "\"}", 3);
    CHECK(parse(longn, &n) && !rel[0].bad && strlen(rel[0].notes) == UPD_NOTES - 2, "notes cut: %zu", strlen(rel[0].notes));
    /* more releases than kept: the rest is still checked */
    char many[4000];
    o = 0;
    many[o++] = '[';
    for (int i = 0; i < UPD_MAX_REL + 5; i++) o += (size_t)snprintf(many + o, sizeof many - o, "%s{\"tag_name\":\"v1.0.%d\"}", i ? "," : "", i);
    snprintf(many + o, sizeof many - o, "]");
    CHECK(parse(many, &n) && n == UPD_MAX_REL, "kept %d of more", n);
    many[o - 2] = '!';
    CHECK(!parse(many, &n) && n == 0, "a bad one past the kept ones");
    /* the dev build's line */
    CHECK(parse("{\"tag_name\":\"dev\",\"body\":\"Development build.\\nvslop-build: v0.2.0-5-gabcdef1234\\nmore\"}", &n) &&
          !strcmp(rel[0].build, "v0.2.0-5-gabcdef1234"), "build line: %s", rel[0].build);
    CHECK(parse("{\"tag_name\":\"dev\",\"body\":\"vslop-build: v0.2.0;rm\"}", &n) && !rel[0].build[0], "build line with odd characters");
}

static int cmp(const char *a, const char *b)
{
    UpdVer x, y;
    if (!upd_ver_parse(a, &x) || !upd_ver_parse(b, &y)) return 99;
    return upd_ver_cmp(&x, &y);
}

static void test_versions(void)
{
    static const char *const good[] = { "0.1.0", "v0.1.0", "v0.2.0-rc1", "v10.20.30", "v0.1.0-113-g2373ce10c0",
                                        "v0.1.0-113-g2373ce10c0-dirty", "v0.2.0-rc2-3-gabcd", "v0.2.0-dirty" };
    static const char *const bad[] = { "", "v", "0.1", "0.1.0.0", "v01.0.0", "v0.1.0-rc0", "v0.1.0-rc", "v0.1.0-beta",
                                       "v0.1.0-3", "v0.1.0-3-g", "v0.1.0-3-gxyz", "v0.1.0-3-gabc", "v0.1.0 ", "v1234567.0.0",
                                       "dev", "v0.1.0-dirty-dirty", "v0.1.0-3-gABCD" };
    UpdVer v;
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) CHECK(upd_ver_parse(good[i], &v), "version refused: %s", good[i]);
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!upd_ver_parse(bad[i], &v), "version taken: %s", bad[i]);
    /* each is older than the next */
    static const char *const order[] = { "v0.1.0", "v0.1.0-5-gabcd", "v0.1.0-113-g2373ce10c0", "v0.1.1", "v0.2.0-rc1",
                                         "v0.2.0-rc1-4-gabcd", "v0.2.0-rc2", "v0.2.0-rc10", "v0.2.0", "v0.2.0-1-g1234",
                                         "v0.10.0", "v1.0.0" };
    for (size_t i = 0; i + 1 < sizeof order / sizeof *order; i++)
        CHECK(cmp(order[i], order[i + 1]) < 0 && cmp(order[i + 1], order[i]) > 0, "%s < %s", order[i], order[i + 1]);
    CHECK(cmp("0.2.0", "v0.2.0") == 0 && cmp("v0.2.0-5-gabcd-dirty", "v0.2.0-5-g1234") == 0, "equal");
}

static void test_pick(void)
{
    int n;
    const char *list =
        "[{\"tag_name\":\"v0.4.0\",\"draft\":true,\"prerelease\":false},"
        " {\"tag_name\":\"dev\",\"prerelease\":true,\"body\":\"vslop-build: v0.3.0-rc1-7-gabcdef1234\"},"
        " {\"tag_name\":\"v0.3.0-rc1\",\"prerelease\":true},"
        " {\"tag_name\":\"v0.2.1\",\"prerelease\":false},"
        " {\"tag_name\":\"v0.2.0\",\"prerelease\":false},"
        " {\"tag_name\":\"v0.2.2\",\"prerelease\":true},"
        " {\"tag_name\":\"v9.9.9\",\"prerelease\":false,\"name\":1},"
        " {\"tag_name\":\"nightly\",\"prerelease\":true}]";
    CHECK(parse(list, &n) && n == 8, "list");
    int s = upd_pick(rel, n, UPD_STABLE, "v0.2.0", NULL);
    CHECK(s >= 0 && !strcmp(rel[s].tag, "v0.2.1"), "stable: v0.2.1, not the draft, pre-release or bad one");
    int r = upd_pick(rel, n, UPD_RC, "v0.2.0", NULL);
    CHECK(r >= 0 && !strcmp(rel[r].tag, "v0.3.0-rc1"), "rc channel: v0.3.0-rc1");
    int d = upd_pick(rel, n, UPD_DEV, "v0.2.0", NULL);
    CHECK(d >= 0 && !strcmp(rel[d].tag, "dev"), "dev channel: the dev build");
    CHECK(upd_pick(rel, n, UPD_DEV, "v0.3.0-rc1-7-gabcdef1234", NULL) < 0, "the same dev build: nothing");
    CHECK(upd_pick(rel, n, UPD_DEV, "v0.3.0-rc1-9-g1111", NULL) < 0, "a newer dev build than offered: nothing");
    CHECK(upd_pick(rel, n, UPD_STABLE, "v0.2.1", NULL) < 0, "up to date");
    CHECK(upd_pick(rel, n, UPD_STABLE, "v0.2.1-3-gabcd", NULL) < 0, "a build after the newest release");
    s = upd_pick(rel, n, UPD_STABLE, "v0.2.0-3-gabcd-dirty", NULL);
    CHECK(s >= 0 && !strcmp(rel[s].tag, "v0.2.1"), "a dirty build before it");
    CHECK(upd_pick(rel, n, UPD_STABLE, "v0.2.0", "v0.2.1") < 0, "skipped");
    CHECK(upd_pick(rel, n, UPD_DEV, "v0.2.0", "v0.3.0-rc1-7-gabcdef1234") < 0, "dev build skipped");
    CHECK(upd_pick(rel, n, UPD_STABLE, "nonsense", NULL) < 0, "unknown running version");
    /* releases/latest: one object */
    CHECK(parse("{\"tag_name\":\"v0.3.0\",\"prerelease\":false}", &n) && upd_pick(rel, n, UPD_STABLE, "v0.2.0", "v0.2.1") == 0, "latest, newer than the skipped one");
}

static void test_settings(void)
{
    UpdSettings s, t;
    char b[512];
    memset(&s, 0, sizeof s);
    CHECK(!upd_due(&s, 1000000), "off: never due");
    s.enabled = 1;
    s.last = 1000000;
    CHECK(!upd_due(&s, 1000000 + UPD_DAY - 1) && upd_due(&s, 1000000 + UPD_DAY) && upd_due(&s, 5), "once a day, and after the clock went back");
    s.asked = 1; s.channel = UPD_RC; snprintf(s.skip, sizeof s.skip, "v0.3.0-rc1");
    CHECK(upd_settings_write(&s, b, sizeof b), "write");
    memset(&t, 0, sizeof t);
    upd_settings_parse(b, strlen(b), &t);
    CHECK(t.asked == 1 && t.enabled == 1 && t.channel == UPD_RC && t.last == 1000000 && !strcmp(t.skip, "v0.3.0-rc1"), "round trip");
    const char *odd = "check = maybe\nchannel = nightly\nlast = -5\nskip = a b\nunknown = 1\r\n  asked=1  \nlast=12x\n";
    memset(&t, 0, sizeof t);
    t.channel = UPD_DEV;
    upd_settings_parse(odd, strlen(odd), &t);
    CHECK(t.asked == 1 && !t.enabled && t.channel == UPD_DEV && t.last == 0 && !t.skip[0], "bad values ignored");
}

int main(void)
{
    test_json();
    test_fields();
    test_versions();
    test_pick();
    test_settings();
    if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
    printf("%d checks\n", checks);
    return 0;
}
