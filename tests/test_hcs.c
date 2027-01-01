/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Unit test of -engine hcs's portable half: the JSON writer
 * (src/core/json_w.c), the documents and option policy
 * (src/core/hcs_doc.c), the VHD writer (src/disk/vhd_write.c) and the
 * control port's commands in that mode (src/ctl/hcs_ctl.c). Built with
 * ASan + UBSan by tests/test_hcs.sh, which also checks that every
 * document this writes parses as JSON (Python's json) and that the VHD
 * reads back as the raw image under qemu-img when it is installed.
 *
 * usage: test_hcs OUTDIR   (writes OUTDIR/doc-*.json, OUTDIR/disk.raw, OUTDIR/disk.vhd)
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/json_w.h"
#include "core/hcs_doc.h"
#include "core/engine.h"
#include "disk/vhd_write.h"
#include "ctl/hcs_ctl.h"
#include "ctl/control.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static const char *outdir = ".";

static void save(const char *name, const void *p, size_t n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", outdir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);   /* test files 0600, as vslop's own */
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    CHECK(f && fwrite(p, 1, n, f) == n, "cannot write %s", path);
    if (f) fclose(f);
}

/* ------------------------------------------------------------- json_w */
static void str_is(const char *in, const char *want)
{
    JsonW w;
    jw_init(&w);
    jw_str(&w, in);
    const char *t = jw_text(&w);
    if (want) CHECK(t && !strcmp(t, want), "jw_str: got %s, want %s", t ? t : "(bad)", want);
    else CHECK(!t, "jw_str: %s accepted (should be refused)", t);
    jw_free(&w);
}

static void test_json(void)
{
    str_is("plain", "\"plain\"");
    str_is("a\"b\\c", "\"a\\\"b\\\\c\"");
    str_is("C:\\VMs\\\"x\"\\disk.vhd", "\"C:\\\\VMs\\\\\\\"x\\\"\\\\disk.vhd\"");
    str_is("tab\tnl\ncr\rbell\x07" "del\x7f" "esc\x1b", "\"tab\\u0009nl\\u000acr\\u000dbell\\u0007del\\u007fesc\\u001b\"");
    str_is("J\xC3\xB6rg \xE2\x82\xAC \xF0\x9F\x92\xBE", "\"J\xC3\xB6rg \xE2\x82\xAC \xF0\x9F\x92\xBE\"");
    str_is("}],\"Owner\":\"x", "\"}],\\\"Owner\\\":\\\"x\"");   /* an injection attempt stays one string */
    str_is("", "\"\"");
    str_is("bad \xC3", NULL);                  /* cut UTF-8 */
    str_is("bad \xC0\xAF", NULL);              /* overlong '/' */
    str_is("bad \xED\xA0\x80", NULL);          /* a surrogate */
    str_is("bad \xF4\x90\x80\x80", NULL);      /* above U+10FFFF */
    str_is("bad \xFF", NULL);
    str_is(NULL, NULL);

    JsonW w;
    jw_init(&w);
    jw_obj(&w); jw_key(&w, "a"); jw_int(&w, -5); jw_key(&w, "b"); jw_arr(&w); jw_bool(&w, 1); jw_bool(&w, 0);
    jw_int(&w, 9223372036854775807LL); jw_obj(&w); jw_end(&w); jw_end(&w); jw_key(&w, "k\"ey"); jw_str(&w, "v"); jw_end(&w);
    const char *t = jw_text(&w);
    CHECK(t && !strcmp(t, "{\"a\":-5,\"b\":[true,false,9223372036854775807,{}],\"k\\\"ey\":\"v\"}"), "nested: %s", t ? t : "(bad)");
    jw_free(&w);

    /* structure errors: each makes the writer bad, and stays bad */
    jw_init(&w); jw_obj(&w); jw_str(&w, "value without a key"); jw_end(&w);
    CHECK(!jw_text(&w), "a value where a key belongs was accepted"); jw_free(&w);
    jw_init(&w); jw_arr(&w); jw_key(&w, "key in an array"); jw_end(&w);
    CHECK(!jw_text(&w), "a key in an array was accepted"); jw_free(&w);
    jw_init(&w); jw_obj(&w); jw_key(&w, "a"); jw_key(&w, "b"); jw_int(&w, 1); jw_end(&w);
    CHECK(!jw_text(&w), "two keys in a row were accepted"); jw_free(&w);
    jw_init(&w); jw_obj(&w); jw_key(&w, "a"); jw_end(&w);
    CHECK(!jw_text(&w), "a key without a value was accepted"); jw_free(&w);
    jw_init(&w); jw_obj(&w);
    CHECK(!jw_text(&w), "an open object was accepted"); jw_free(&w);
    jw_init(&w); jw_end(&w);
    CHECK(!jw_text(&w), "an end with nothing open was accepted"); jw_free(&w);
    jw_init(&w); jw_int(&w, 1); jw_int(&w, 2);
    CHECK(!jw_text(&w), "two top-level values were accepted"); jw_free(&w);
    jw_init(&w);
    for (int i = 0; i < JW_DEPTH + 1; i++) jw_arr(&w);
    for (int i = 0; i < JW_DEPTH + 1; i++) jw_end(&w);
    CHECK(!jw_text(&w), "nesting deeper than JW_DEPTH was accepted"); jw_free(&w);
    jw_init(&w);
    for (int i = 0; i < JW_DEPTH; i++) jw_arr(&w);
    for (int i = 0; i < JW_DEPTH; i++) jw_end(&w);
    CHECK(jw_text(&w) != NULL, "nesting of exactly JW_DEPTH was refused"); jw_free(&w);
    jw_init(&w);
    CHECK(!jw_text(&w), "an empty writer gave text"); jw_free(&w);
    /* the size cap */
    {
        char *big = (char *)malloc(JW_MAX / 4 + 1);
        memset(big, 'x', JW_MAX / 4);
        big[JW_MAX / 4] = 0;
        jw_init(&w); jw_arr(&w);
        for (int i = 0; i < 5; i++) jw_str(&w, big);
        jw_end(&w);
        CHECK(!jw_text(&w), "more than JW_MAX bytes were accepted");
        jw_free(&w);
        free(big);
    }
}

/* ------------------------------------------------------------ documents */
static void test_docs(void)
{
    char err[300];
    HcsVmDoc d;
    memset(&d, 0, sizeof d);
    d.vhd = "C:\\VMs\\W\xC3\xB6rk \"1\"\\disk.vhd";
    d.memory_mb = 8192;
    d.cpus = 4;
    d.width = HCS_RES_W;
    d.height = HCS_RES_H;
    d.view_pipe = "\\\\.\\pipe\\vslop-hcs-0123ABCD-0000-4000-8000-00000000CAFE.BasicSession";
    d.user_sid = "S-1-5-21-1111-2222-3333-1001";
    JsonW w;
    jw_init(&w);
    int ok = hcs_doc_create(&d, &w, err, sizeof err);
    const char *t = jw_text(&w);
    static const char want[] =
        "{\"Owner\":\"VirtualSlop\",\"SchemaVersion\":{\"Major\":2,\"Minor\":7},"
        "\"ShouldTerminateOnLastHandleClosed\":true,\"VirtualMachine\":{\"StopOnReset\":false,"
        "\"Chipset\":{\"Uefi\":{\"Console\":\"Default\",\"ApplySecureBootTemplate\":\"Skip\"}},"
        "\"ComputeTopology\":{\"Memory\":{\"SizeInMB\":8192,\"AllowOvercommit\":true},\"Processor\":{\"Count\":4}},"
        "\"Services\":{\"Shutdown\":{},\"Heartbeat\":{}},"
        "\"Devices\":{\"Scsi\":{\"Primary\":{\"Attachments\":{\"0\":{\"Type\":\"VirtualDisk\","
        "\"Path\":\"C:\\\\VMs\\\\W\xC3\xB6rk \\\"1\\\"\\\\disk.vhd\"}}}},"
        "\"VideoMonitor\":{\"HorizontalResolution\":1600,\"VerticalResolution\":900,"
        "\"ConnectionOptions\":{\"NamedPipe\":\"\\\\\\\\.\\\\pipe\\\\vslop-hcs-0123ABCD-0000-4000-8000-00000000CAFE.BasicSession\","
        "\"AccessSids\":[\"S-1-5-21-1111-2222-3333-1001\"]}},"
        "\"Keyboard\":{},\"Mouse\":{},\"HvSocket\":{\"HvSocketConfig\":{"
        "\"DefaultBindSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
        "\"DefaultConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\"}}}}}";
    CHECK(ok && t && !strcmp(t, want), "create document:\n got  %s\n want %s\n (%s)", t ? t : "(bad)", want, ok ? "" : err);
    if (t) save("doc-create.json", t, strlen(t));
    jw_free(&w);

    /* without the pipe: no ConnectionOptions */
    d.view_pipe = NULL;
    jw_init(&w);
    ok = hcs_doc_create(&d, &w, err, sizeof err);
    t = jw_text(&w);
    CHECK(ok && t && !strstr(t, "ConnectionOptions") && strstr(t, "\"VideoMonitor\":{\"HorizontalResolution\":1600,\"VerticalResolution\":900}"),
          "no pipe: %s", t ? t : err);
    if (t) save("doc-create-nopipe.json", t, strlen(t));
    jw_free(&w);
    d.view_pipe = "\\\\.\\pipe\\vslop-hcs-x.BasicSession";

    /* the guest tools disc and -cdrom: read-only ISOs on LUN 1 and 2 */
    {
        HcsVmDoc l = d;
        l.tools_iso = "C:\\vslop\\vslop-tools.iso";
        jw_init(&w);
        ok = hcs_doc_create(&l, &w, err, sizeof err);
        t = jw_text(&w);
        CHECK(ok && t && strstr(t, "\"Attachments\":{\"0\":{\"Type\":\"VirtualDisk\",") &&
              strstr(t, "\"1\":{\"Type\":\"Iso\",\"Path\":\"C:\\\\vslop\\\\vslop-tools.iso\",\"ReadOnly\":true}}}}") &&
              !strstr(t, "\"2\":"), "the tools disc on LUN 1, read-only: %s", t ? t : err);
        if (t) save("doc-create-tools.json", t, strlen(t));
        jw_free(&w);
        l.cdrom = "D:\\iso\\x.iso";
        jw_init(&w);
        ok = hcs_doc_create(&l, &w, err, sizeof err);
        t = jw_text(&w);
        CHECK(ok && t && strstr(t, "\"1\":{\"Type\":\"Iso\"") && strstr(t, "\"2\":{\"Type\":\"Iso\",\"Path\":\"D:\\\\iso\\\\x.iso\",\"ReadOnly\":true}"),
              "and -cdrom on LUN 2: %s", t ? t : err);
        jw_free(&w);
        l.tools_iso = "";
        jw_init(&w);
        ok = hcs_doc_create(&l, &w, err, sizeof err);
        t = jw_text(&w);
        CHECK(ok && t && !strstr(t, "\"1\":") && strstr(t, "\"2\":{\"Type\":\"Iso\""), "-cdrom alone: LUN 2: %s", t ? t : err);
        jw_free(&w);
    }

    /* Secure Boot (each guest's template), the guest state file, the guest
     * tools' Hyper-V socket services */
    {
        HcsVmDoc l = d;
        l.guest_os = GUEST_OS_LINUX;
        l.secure_boot = 1;
        l.guest_state = "C:\\VMs\\u\\disk.vmgs";
        l.guest_ports = 1;
        jw_init(&w);
        ok = hcs_doc_create(&l, &w, err, sizeof err);
        t = jw_text(&w);
        CHECK(ok && t && strstr(t, "\"Uefi\":{\"Console\":\"Default\",\"ApplySecureBootTemplate\":\"Apply\","
                                     "\"SecureBootTemplateId\":\"272e7447-90a4-4563-a4b9-8e4ab00526ce\"}"),
              "linux secure boot: the UEFI CA template: %s", t ? t : err);
        CHECK(t && strstr(t, "}}},\"GuestState\":{\"GuestStateFilePath\":\"C:\\\\VMs\\\\u\\\\disk.vmgs\"}}}"),
              "the guest state file, inside VirtualMachine after Devices: %s", t ? t : "");
        CHECK(t && strstr(t, "\"ServiceTable\":{\"0000c3ce-facb-11e6-bd58-64006a7986d3\":{\"BindSecurityDescriptor\":"
                             "\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\",\"ConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                             "\"AllowWildcardBinds\":true},\"0000c3cd-facb-11e6-bd58-64006a7986d3\":{"),
              "the agent (50126) and fast view (50125) ports: %s", t ? t : "");
        CHECK(t && strstr(t, ",\"0000c3cf-facb-11e6-bd58-64006a7986d3\":{\"BindSecurityDescriptor\":"), "and the signing service's (50127)");
        if (t) save("doc-create-linux.json", t, strlen(t));
        jw_free(&w);
        l.guest_os = GUEST_OS_WINDOWS;
        l.guest_state = NULL;
        l.guest_ports = 0;
        jw_init(&w);
        ok = hcs_doc_create(&l, &w, err, sizeof err);
        t = jw_text(&w);
        CHECK(ok && t && strstr(t, "\"SecureBootTemplateId\":\"1734c6e8-3154-4dda-ba5f-a874cc483422\"") &&
              !strstr(t, "GuestState") && !strstr(t, "ServiceTable"), "windows secure boot: the Windows template: %s", t ? t : err);
        jw_free(&w);
        l.guest_os = 7;
        jw_init(&w);
        CHECK(!hcs_doc_create(&l, &w, err, sizeof err) && strstr(err, "guest OS"), "an unknown guest OS is refused");
        jw_free(&w);
        l.guest_os = GUEST_OS_LINUX;
        l.guest_state = "";
        jw_init(&w);
        CHECK(!hcs_doc_create(&l, &w, err, sizeof err), "an empty guest state path is refused");
        jw_free(&w);
        /* the vTPM: its state in the guest state file, a runtime state file */
        l.guest_os = GUEST_OS_WINDOWS;
        l.guest_state = "C:\\VMs\\w\\disk.vmgs";
        l.runtime_state = "C:\\VMs\\w\\disk.vmrs";
        l.tpm = 1;
        jw_init(&w);
        ok = hcs_doc_create(&l, &w, err, sizeof err);
        t = jw_text(&w);
        CHECK(ok && t && strstr(t, "\"GuestState\":{\"GuestStateFilePath\":\"C:\\\\VMs\\\\w\\\\disk.vmgs\",\"RuntimeStateFilePath\":"
                                     "\"C:\\\\VMs\\\\w\\\\disk.vmrs\"},\"SecuritySettings\":{\"EnableTpm\":true,\"Isolation\":"
                                     "{\"IsolationType\":\"GuestStateOnly\"}}}}"),
              "the vTPM: SecuritySettings after GuestState, in VirtualMachine: %s", t ? t : err);
        if (t) save("doc-create-tpm.json", t, strlen(t));
        jw_free(&w);
        l.runtime_state = NULL;
        jw_init(&w);
        CHECK(!hcs_doc_create(&l, &w, err, sizeof err) && strstr(err, "TPM"), "a vTPM without a runtime state file is refused");
        jw_free(&w);
        l.tpm = 0;
    }
    {
        char rs[64];
        CHECK(hcs_runtime_state_path("G:\\V\\w\\disk.vhd", rs, sizeof rs) && !strcmp(rs, "G:\\V\\w\\disk.vmrs"), "vmrs path: %s", rs);
        CHECK(hcs_tpm_wanted(0, 0, GUEST_OS_WINDOWS) && !hcs_tpm_wanted(0, 0, GUEST_OS_LINUX), "vTPM defaults: Windows on, Linux off");
        CHECK(hcs_tpm_wanted(1, 0, GUEST_OS_LINUX) && !hcs_tpm_wanted(0, 1, GUEST_OS_WINDOWS), "vTPM: asked for, or none");
    }
    {
        char gs[64];
        CHECK(hcs_guest_state_path("G:\\V\\u\\ubuntu-gpup.vhd", gs, sizeof gs) && !strcmp(gs, "G:\\V\\u\\ubuntu-gpup.vmgs"), "vmgs path: %s", gs);
        CHECK(hcs_guest_state_path("C:\\a.b\\disk", gs, sizeof gs) && !strcmp(gs, "C:\\a.b\\disk.vmgs"), "vmgs path, no extension: %s", gs);
        CHECK(hcs_guest_state_path("/x/y.vhdx", gs, sizeof gs) && !strcmp(gs, "/x/y.vmgs"), "vmgs path, slashes: %s", gs);
        CHECK(!hcs_guest_state_path("C:\\a-very-long-folder-name\\disk.vhd", gs, 16), "vmgs path too long accepted");
        CHECK(!hcs_guest_state_path("", gs, sizeof gs), "empty vmgs path accepted");
        CHECK(hcs_guest_os_parse("windows11") == GUEST_OS_WINDOWS && hcs_guest_os_parse("linux-secure") == GUEST_OS_LINUX &&
              hcs_guest_os_parse("linux") == GUEST_OS_LINUX && hcs_guest_os_parse("other") == -1 && hcs_guest_os_parse(NULL) == -1,
              "guest OS names");
    }

    /* bounds and malformed values: refused with a reason, nothing written */
    struct { const char *what; HcsVmDoc d; } bad[] = {
        { "no disk", d }, { "memory below", d }, { "memory above", d }, { "0 cpus", d }, { "65 cpus", d },
        { "tiny screen", d }, { "huge screen", d }, { "pipe outside \\\\.\\pipe", d }, { "pipe with a quote", d },
        { "pipe with a backslash", d }, { "SID", d }, { "SID with letters", d }, { "path not UTF-8", d },
    };
    bad[0].d.vhd = "";
    bad[1].d.memory_mb = HCS_MEM_MIN_MB - 1;
    bad[2].d.memory_mb = HCS_MEM_MAX_MB + 1;
    bad[3].d.cpus = 0;
    bad[4].d.cpus = HCS_CPUS_MAX + 1;
    bad[5].d.width = 320;
    bad[6].d.height = 5000;
    bad[7].d.view_pipe = "C:\\x.BasicSession";
    bad[8].d.view_pipe = "\\\\.\\pipe\\a\"b";
    bad[9].d.view_pipe = "\\\\.\\pipe\\a\\b";
    bad[10].d.user_sid = "S-1-5-";
    bad[11].d.user_sid = "S-1-5-21-ABC";
    bad[12].d.vhd = "C:\\VMs\\\xFF.vhd";
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        jw_init(&w);
        err[0] = 0;
        ok = hcs_doc_create(&bad[i].d, &w, err, sizeof err);
        CHECK(!ok && err[0], "%s: accepted", bad[i].what);
        jw_free(&w);
    }

    jw_init(&w);
    CHECK(hcs_doc_gpu(&w) && !strcmp(jw_text(&w),
          "{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\",\"RequestType\":\"Update\","
          "\"Settings\":{\"AssignmentMode\":\"Mirror\",\"AllowVendorExtension\":true}}"), "gpu: %s", jw_text(&w));
    if (jw_text(&w)) save("doc-gpu.json", jw_text(&w), strlen(jw_text(&w)));
    jw_free(&w);
    jw_init(&w);
    static const struct { int milli, cpus, limit; } lim[] = { { 1000, 2, 50000 }, { 0, 4, 100000 }, { 9000, 4, 100000 }, { 100, 64, 156 }, { 1, 64, 1 } };
    for (size_t i = 0; i < sizeof lim / sizeof lim[0]; i++) {
        char want[200];
        snprintf(want, sizeof want, "{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Processor/Limits\",\"RequestType\":\"Update\","
                 "\"Settings\":{\"Limit\":%d}}", lim[i].limit);
        CHECK(hcs_doc_cpu_limit(&w, lim[i].milli, lim[i].cpus) && !strcmp(jw_text(&w), want), "CPU limit document %d", (int)i);
        jw_free(&w); jw_init(&w);
    }
    CHECK(!hcs_doc_cpu_limit(&w, -1, 2) && !hcs_doc_cpu_limit(&w, 100, 0) && !hcs_doc_cpu_limit(&w, 100, 65), "CPU limit: bad numbers");
    CHECK(hcs_doc_memory(&w, 6144) && !strcmp(jw_text(&w),
          "{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Memory/SizeInMB\",\"RequestType\":\"Update\",\"Settings\":6144}"),
          "memory: %s", jw_text(&w));
    jw_free(&w);
    jw_init(&w);
    CHECK(!hcs_doc_memory(&w, 0) && !hcs_doc_memory(&w, 4097) && !hcs_doc_memory(&w, HCS_MEM_MB_MAX + 2) && !hcs_doc_memory(&w, UINT64_MAX), "memory: bounds");
    jw_free(&w);
    jw_init(&w);
    CHECK(hcs_doc_shutdown(&w) && !strcmp(jw_text(&w), "{\"Mechanism\":\"IntegrationService\",\"Type\":\"Shutdown\"}"),
          "shutdown: %s", jw_text(&w));
    if (jw_text(&w)) save("doc-shutdown.json", jw_text(&w), strlen(jw_text(&w)));
    jw_free(&w);

    char pipe[200];
    CHECK(hcs_view_pipe_name("0123ABCD-0000-4000-8000-00000000CAFE", pipe, sizeof pipe) &&
          !strcmp(pipe, "\\\\.\\pipe\\vslop-hcs-0123ABCD-0000-4000-8000-00000000CAFE.BasicSession"), "pipe name: %s", pipe);
    CHECK(!hcs_view_pipe_name("", pipe, sizeof pipe), "empty id accepted");
    CHECK(!hcs_view_pipe_name("a\\b", pipe, sizeof pipe), "id with a backslash accepted");
    CHECK(!hcs_view_pipe_name("0123ABCD-0000-4000-8000-00000000CAFE", pipe, 20), "a pipe name that does not fit was accepted");
}

/* -------------------------------------------------------------- options */
static int args(const char *line, char *err, size_t errn, char *notes, size_t notesn)
{
    static char buf[1024];
    char *v[64];
    int n = 0;
    snprintf(buf, sizeof buf, "vslop %s", line);
    for (char *p = strtok(buf, " "); p && n < 63; p = strtok(NULL, " ")) v[n++] = p;
    v[n] = NULL;
    err[0] = 0;
    return hcs_args_check(n, v, err, errn, notes, notesn);
}

/* hand: the command line by hand after "-config vm.cfg"; cfg: what -config adds (vm.cfg's) */
static int args_src(const char *hand, const char *cfg, char *err, size_t errn, char *notes, size_t notesn, char *ign, size_t ignn)
{
    static char hb[512], all[1024];
    char *hv[32], *v[64];
    int hn = 0, n = 0;
    snprintf(hb, sizeof hb, "vslop -config vm.cfg %s", hand);
    snprintf(all, sizeof all, "vslop %s %s", cfg, hand);   /* -config replaced by vm.cfg's options */
    for (char *p = strtok(hb, " "); p && hn < 31; p = strtok(NULL, " ")) hv[hn++] = p;
    hv[hn] = NULL;
    for (char *p = strtok(all, " "); p && n < 63; p = strtok(NULL, " ")) v[n++] = p;
    v[n] = NULL;
    err[0] = 0;
    return hcs_args_check_src(n, v, hn, hv, err, errn, notes, notesn, ign, ignn);
}

static void test_args(void)
{
    char err[300], notes[300], ign[300];
    /* one VM for both engines: vm.cfg's native-engine settings are ignored with a note, by hand still refused */
    CHECK(args_src("-attach w11 -control pipe:w11", "-engine hcs -hda d.vdi -gpu3d on -audio host -share C:\\s -serial tcp:1 "
                   "-virtio-input on -some-new-option x", err, sizeof err, notes, sizeof notes, ign, sizeof ign) &&
              !strcmp(ign, "-gpu3d -share -serial -virtio-input -some-new-option"), "vm.cfg's native settings: %s / %s", err, ign);
    CHECK(args_src("-audio host -mic on", "-engine hcs -hda d.vdi", err, sizeof err, notes, sizeof notes, ign, sizeof ign) && !ign[0],
          "-audio and -mic by hand (a Windows guest's sound): %s / %s", err, ign);
    CHECK(!args_src("--share x", "-engine hcs -hda d.vdi -share y", err, sizeof err, notes, sizeof notes, ign, sizeof ign) &&
              strstr(err, "share cannot be used"), "--share by hand accepted: %s", err);
    CHECK(!args_src("-usbdev 1-2", "-engine hcs -hda d.vdi", err, sizeof err, notes, sizeof notes, ign, sizeof ign),
          "-usbdev by hand accepted");
    CHECK(!args_src("", "-engine hcs -hda d.vdi -drive e.vdi -gpu3d on", err, sizeof err, notes, sizeof notes, ign, sizeof ign) &&
              strstr(err, "exactly one"), "two disks from vm.cfg accepted: %s", err);
    CHECK(args("-engine hcs -hda disk.vdi", err, sizeof err, notes, sizeof notes) && !notes[0], "minimal: %s", err);
    CHECK(args("-engine hcs -drive disk.vdi -m 8192 -smp 4 -gpu partition -control pipe:w11 -display none -guest-os linux -secure-boot on",
               err, sizeof err, notes, sizeof notes) && !notes[0], "every used option: %s / %s", err, notes);
    CHECK(args("-engine hcs -hda d.vdi -agent on -agent-dir x -agent-clip both -agent-files to-guest -noagent", err, sizeof err, notes,
               sizeof notes) && !notes[0], "the guest agent's options are used (its Hyper-V socket): %s / %s", err, notes);
    CHECK(args("-engine hcs -hda d.vdi -net user -nic user -tpm d.tpm -usb -bios bundled:ovmf -cdrom x.iso -agent off -rtc local -net user",
               err, sizeof err, notes, sizeof notes), "ignored ones refused: %s", err);
    CHECK(!strcmp(notes, "-usb -bios -rtc"), "notes: [%s]", notes);   /* -cdrom: a read-only ISO on SCSI */   /* -net, -nic: hcs_net_plan() */   /* -tpm: the vTPM; -agent: its Hyper-V socket */
    CHECK(args("-engine hcs -hda d.vdi -drive x.iso,media=cdrom", err, sizeof err, notes, sizeof notes) &&
          strstr(notes, "-drive(CD)"), "a CD drive: %s / %s", err, notes);
    CHECK(args("-engine hcs -hda d.vdi -gpu3d off -gpu3d", err, sizeof err, notes, sizeof notes) == 0 &&
          strstr(err, "-gpu3d"), "-gpu3d on accepted: %s", err);
    CHECK(args("-engine hcs -hda d.vdi -gpu3d off", err, sizeof err, notes, sizeof notes), "-gpu3d off refused: %s", err);
    static const char *const refused[] = {
        "-share sh=C:\\x", "--share sh=C:\\x", "-usbdev 1-2", "-monitors 2", "-kernel bz", "-initrd i", "-append x", "-fda f.img",
        "-serial tcp:5555", "-vnc 5900", "-record x.avi", "-virtio-input", "-vbox-snapshot s", "-service x",
        "-bogus-option", "-snapshot", "-create",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        char line[200];
        snprintf(line, sizeof line, "-engine hcs -hda d.vdi %s", refused[i]);
        int ok = args(line, err, sizeof err, notes, sizeof notes);
        CHECK(!ok && strstr(err, "remove it"), "%s: accepted (%s)", refused[i], err);
    }
    CHECK(!args("-engine hcs -hda a.vdi -drive b.vdi", err, sizeof err, notes, sizeof notes) && strstr(err, "exactly one"),
          "two disks accepted: %s", err);
    CHECK(!args("-engine hcs -cdrom x.iso", err, sizeof err, notes, sizeof notes) && strstr(err, "not 0"), "no disk accepted: %s", err);
    /* a tiny notes buffer: truncated, never overrun (ASan) */
    CHECK(args("-engine hcs -hda d.vdi -net user -tpm x -usb", err, sizeof err, notes, 6), "tiny notes: %s", err);
    CHECK(strlen(notes) < 6, "notes overran: %s", notes);
}

/* ----------------------------------------------------------------- disk */
static void test_disk(void)
{
    char out[300], err[300];
    CHECK(hcs_disk_plan("C:\\VMs\\w11\\disk.vhd", "C:\\VMs\\w11", out, sizeof out, err, sizeof err) == HCS_DISK_USE &&
          !strcmp(out, "C:\\VMs\\w11\\disk.vhd"), "vhd: %s", out);
    CHECK(hcs_disk_plan("D:\\x\\Big.VHDX", NULL, out, sizeof out, err, sizeof err) == HCS_DISK_USE, "vhdx: %s", err);
    CHECK(hcs_disk_plan("C:\\VMs\\w11\\disk.vdi", "C:\\VMs\\w11", out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "C:\\VMs\\w11\\disk.vhd"), "vdi in the folder: %s", out);
    CHECK(hcs_disk_plan("D:\\images\\win.img", "C:\\VMs\\w11\\", out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "C:\\VMs\\w11\\win.vhd"), "image outside: %s", out);
    CHECK(hcs_disk_plan("/vms/w11/disk.vdi", "/vms/w11", out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "/vms/w11/disk.vhd"), "posix: %s", out);
    CHECK(hcs_disk_plan("/img/raw", NULL, out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "/img/raw.vhd"), "no extension: %s", out);
    CHECK(hcs_disk_plan("disk.vdi", NULL, out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "disk.vhd"), "bare name: %s", out);
    CHECK(hcs_disk_plan("my.disk.vdi", "C:", out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "C:\\my.disk.vhd"), "two dots: %s", out);
    CHECK(!hcs_disk_plan("C:\\VMs\\DEV\\DEV.vbox", NULL, out, sizeof out, err, sizeof err) && strstr(err, "VirtualBox"),
          ".vbox accepted: %s", out);
    CHECK(hcs_disk_plan("C:\\VMs\\x\\.vdi", NULL, out, sizeof out, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(out, "C:\\VMs\\x\\.vdi.vhd"), "a name that is all extension: %s", out);
    CHECK(!hcs_disk_plan("C:\\VMs\\x\\", NULL, out, sizeof out, err, sizeof err), "a folder accepted: %s", out);
    CHECK(!hcs_disk_plan("", NULL, out, sizeof out, err, sizeof err), "empty path accepted");
    CHECK(!hcs_disk_plan("C:\\VMs\\w11\\disk.vdi", "C:\\VMs\\w11", out, 12, err, sizeof err) && strstr(err, "too long"),
          "too long accepted: %s", out);

    uint8_t h[512];
    memset(h, 0, sizeof h);
    h[0x40] = 0x7F; h[0x41] = 0x10; h[0x42] = 0xDA; h[0x43] = 0xBE;
    h[0x4C] = 1;
    CHECK(hcs_disk_header_ok(h, sizeof h, err, sizeof err), "dynamic VDI refused: %s", err);
    h[0x4C] = 2;
    CHECK(hcs_disk_header_ok(h, sizeof h, err, sizeof err), "fixed VDI refused: %s", err);
    h[0x4C] = 4;
    CHECK(!hcs_disk_header_ok(h, sizeof h, err, sizeof err) && strstr(err, "differencing"), "differencing VDI accepted");
    CHECK(hcs_disk_header_ok(h, 0x40, err, sizeof err), "a short header refused");
    memset(h, 0, sizeof h);
    CHECK(hcs_disk_header_ok(h, sizeof h, err, sizeof err), "a raw image refused: %s", err);
}

/* ------------------------------------------------------------------ VHD */
typedef struct { const uint8_t *p; uint64_t n; int fail_at; int calls; } Src;
typedef struct { uint8_t *p; uint64_t cap, n; int fail; } Sink;

static int src_rd(void *c, uint64_t off, void *buf, uint32_t n)
{
    Src *s = (Src *)c;
    if (s->fail_at && ++s->calls >= s->fail_at) return 0;
    if (off > s->n || n > s->n - off) return 0;
    memcpy(buf, s->p + off, n);
    return 1;
}
static int sink_wr(void *c, uint64_t off, const void *buf, uint32_t n)
{
    Sink *k = (Sink *)c;
    if (k->fail || off > k->cap || n > k->cap - off) return 0;
    memcpy(k->p + off, buf, n);
    if (off + n > k->n) k->n = off + n;
    return 1;
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static uint32_t sum_without(const uint8_t *p, size_t n, size_t at)   /* the checksum, its own field as zero */
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) if (i < at || i >= at + 4) s += p[i];
    return ~s;
}
static uint64_t progressed;
static void progress(void *c, uint64_t done, uint64_t total) { (void)c; CHECK(done <= total && done >= progressed, "progress %llu", (unsigned long long)done); progressed = done; }

static void test_vhd(void)
{
    /* 5 MB + 512 bytes: blocks 0 (data), 1 (zeros: not stored), 2 (a short
     * last block, data in its last sector only) */
    const uint64_t size = (5u << 20) + 512;
    uint8_t *raw = (uint8_t *)calloc(1, size);
    for (uint64_t i = 0; i < (2u << 20); i++) raw[i] = (uint8_t)(i * 7 + 3);
    raw[size - 1] = 0xA5;
    Src src = { raw, size, 0, 0 };
    Sink sink = { (uint8_t *)calloc(1, 16u << 20), 16u << 20, 0, 0 };
    VhdWriteJob j;
    memset(&j, 0, sizeof j);
    j.size = size;
    for (int i = 0; i < 16; i++) j.id[i] = (uint8_t)(0x10 + i);
    j.timestamp = 0x31000000;
    j.rd = src_rd; j.rd_ctx = &src;
    j.wr = sink_wr; j.wr_ctx = &sink;
    j.progress = progress;
    char err[300] = "";
    uint64_t stored = 0;
    CHECK(vhd_write_dynamic(&j, &stored, err, sizeof err), "vhd: %s", err);
    CHECK(stored == 2, "%llu blocks stored, want 2", (unsigned long long)stored);
    CHECK(progressed == size, "progress ended at %llu", (unsigned long long)progressed);
    /* read it back with this test's own reader of the specification */
    const uint8_t *v = sink.p;
    const uint8_t *foot = v + sink.n - 512;
    CHECK(!memcmp(v, "conectix", 8) && !memcmp(v, foot, 512), "the footer copy at 0 differs from the footer");
    CHECK(be32(foot + 64) == sum_without(foot, 512, 64), "footer checksum");
    CHECK(be64(foot + 48) == size && be64(foot + 40) == size && be32(foot + 60) == 3 && !memcmp(foot + 28, "win ", 4),
          "footer size/type/creator");
    CHECK(!memcmp(foot + 68, j.id, 16) && be32(foot + 24) == j.timestamp, "footer id/time");
    const uint8_t *dyn = v + be64(foot + 16);
    CHECK(!memcmp(dyn, "cxsparse", 8) && be32(dyn + 36) == sum_without(dyn, 1024, 36), "dynamic header");
    uint32_t entries = be32(dyn + 28);
    CHECK(entries == 3 && be32(dyn + 32) == VHD_BLOCK, "%u BAT entries", entries);
    const uint8_t *bat = v + be64(dyn + 16);
    CHECK(be32(bat + 4) == 0xFFFFFFFFu, "the zero block was stored");
    for (uint32_t b = 0; b < entries; b++) {
        uint32_t e = be32(bat + 4 * b);
        uint64_t start = (uint64_t)b * VHD_BLOCK, want = size - start < VHD_BLOCK ? size - start : VHD_BLOCK;
        if (e == 0xFFFFFFFFu) {
            int zero = 1;
            for (uint64_t i = 0; i < want; i++) zero &= raw[start + i] == 0;
            CHECK(zero, "block %u unallocated but not zeros", b);
            continue;
        }
        const uint8_t *blk = v + (uint64_t)e * 512;
        CHECK((uint64_t)e * 512 + 512 + VHD_BLOCK <= sink.n - 512, "block %u past the footer", b);
        CHECK(blk[0] == 0xFF && blk[511] == 0xFF, "block %u bitmap", b);
        CHECK(!memcmp(blk + 512, raw + start, want), "block %u contents", b);
    }
    save("disk.raw", raw, size);
    save("disk.vhd", sink.p, sink.n);

    /* refusals: sizes the format cannot hold; read and write failures */
    uint64_t bad_sizes[] = { 0, (1u << 20), (4u << 20) + 1, VHD_MAX_BYTES + 512 };
    for (size_t i = 0; i < sizeof bad_sizes / sizeof bad_sizes[0]; i++) {
        j.size = bad_sizes[i];
        err[0] = 0;
        CHECK(!vhd_write_dynamic(&j, NULL, err, sizeof err) && err[0], "size %llu accepted", (unsigned long long)bad_sizes[i]);
    }
    j.size = size;
    progressed = 0;
    src.fail_at = 2;
    CHECK(!vhd_write_dynamic(&j, NULL, err, sizeof err) && strstr(err, "read"), "a read failure: %s", err);
    src.fail_at = 0;
    progressed = 0;
    sink.fail = 1;
    CHECK(!vhd_write_dynamic(&j, NULL, err, sizeof err) && strstr(err, "write"), "a write failure: %s", err);
    free(raw);
    free(sink.p);
}

/* ------------------------------------------------------- control port */
static int shut_calls, off_calls, running = 1;
static unsigned shut_sec;
static int op_shutdown(void *c, unsigned s) { (void)c; shut_calls++; shut_sec = s; return running; }
static void op_poweroff(void *c) { (void)c; off_calls++; }
static void op_stat(void *c, char *out, size_t n) { (void)c; snprintf(out, n, "engine: hcs\nstate: running\n"); }
static int op_paused, op_pause_calls, op_pause_fail;
static int op_pause(void *c, int on, int *was, char *msg, size_t n)
{
    (void)c;
    op_pause_calls++;
    *was = op_paused;
    if (op_pause_fail) { snprintf(msg, n, "pausing failed (0x80004005)"); return 0; }
    op_paused = on;
    return 1;
}

static int op_window_calls, op_window_none;
static int op_window(void *c, char *msg, size_t n)
{
    (void)c;
    op_window_calls++;
    if (op_window_none) { snprintf(msg, n, "the VM has no window (started with -display none)"); return 0; }
    return 1;
}

typedef struct { const uint8_t *p; uint64_t n; } MemIso;
static int mem_rd(void *c, uint64_t off, void *buf, size_t n)
{
    MemIso *m = (MemIso *)c;
    if (off > m->n || n > m->n - off) return 0;
    memcpy(buf, m->p + off, n);
    return 1;
}
static void test_tools_disc(void)
{
    static uint8_t a[40 * 2048], b[40 * 2048];
    memset(a, 0, sizeof a);
    a[16 * 2048] = 1;
    memcpy(a + 16 * 2048 + 1, "CD001", 5);
    a[16 * 2048 + 6] = 1;
    memset(a + 16 * 2048 + 40, ' ', 32);
    memcpy(a + 16 * 2048 + 40, "VSLOP_TOOLS", 11);
    for (size_t i = 18 * 2048; i < sizeof a; i++) a[i] = (uint8_t)(i * 7);
    memcpy(b, a, sizeof b);
    MemIso ma = { a, sizeof a }, mb = { b, sizeof b };
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b) == HCS_TOOLS_SAME, "tools disc: the same");
    b[sizeof b - 1] ^= 1;
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b) == HCS_TOOLS_OTHER, "tools disc: another build");
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b - 2048) == HCS_TOOLS_OTHER, "tools disc: another size");
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, NULL, NULL, 0) == HCS_TOOLS_OTHER, "tools disc: no bundled one");
    ma.n = sizeof a - 100;   /* a short read near the end: not shown to be the same */
    memcpy(b, a, sizeof b);
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b) == HCS_TOOLS_OTHER, "tools disc: unreadable end");
    ma.n = sizeof a;
    memcpy(a + 16 * 2048 + 40, "VSLOP_TOOLSX", 12);
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b) == HCS_TOOLS_NOT, "tools disc: another label");
    memcpy(a + 16 * 2048 + 40, "CCCOMA_X64FRE   ", 16);
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b) == HCS_TOOLS_NOT, "tools disc: a Windows ISO");
    CHECK(hcs_tools_disc(mem_rd, &ma, 2048, mem_rd, &mb, sizeof b) == HCS_TOOLS_NOT, "tools disc: too small");
    a[16 * 2048 + 1] = 'X';
    CHECK(hcs_tools_disc(mem_rd, &ma, sizeof a, mem_rd, &mb, sizeof b) == HCS_TOOLS_NOT, "tools disc: not ISO 9660");
}

static void cmd_is(const char *line, int kind, const char *want)
{
    char out[CTL_ENG_OUT];
    int k = hcs_ctl_command(line, out, sizeof out);
    CHECK(k == kind && strstr(out, want), "%s: %d [%s], want %d [%s]", line, k, out, kind, want);
}

static int mic_now = -1;
static int op_mic(void *ctx, int on)
{
    (void)ctx;
    if (on >= 0 && mic_now >= 0) mic_now = on;
    return mic_now;
}
static void test_ctl(void)
{
    cmd_is("mic", CTL_ENG_ERR, "has no sound");
    hcs_ctl_ops.mic = op_mic;
    cmd_is("mic on", CTL_ENG_ERR, "has no sound");
    mic_now = 0;
    cmd_is("mic", CTL_ENG_OK, "mic off");
    cmd_is("mic on", CTL_ENG_OK, "mic on");
    cmd_is("mic", CTL_ENG_OK, "mic on");
    cmd_is("mic off", CTL_ENG_OK, "mic off");
    cmd_is("mic tone", CTL_ENG_ERR, "mic [on|off]");
    cmd_is("mic on off", CTL_ENG_ERR, "mic [on|off]");
    hcs_ctl_ops.shutdown = op_shutdown;
    hcs_ctl_ops.poweroff = op_poweroff;
    hcs_ctl_ops.stat = op_stat;
    cmd_is("help", CTL_ENG_DATA, "shutdown [SECONDS]");
    cmd_is("version", CTL_ENG_OK, "api ");
    cmd_is("stat", CTL_ENG_DATA, "state: running");
    cmd_is("shutdown", CTL_ENG_OK, "guest asked to shut down");
    CHECK(shut_calls == 1 && shut_sec == 0, "shutdown: %d calls, %u s", shut_calls, shut_sec);
    cmd_is("  shutdown   30 ", CTL_ENG_OK, "switching off in 30 s");
    CHECK(shut_calls == 2 && shut_sec == 30, "shutdown 30: %d calls, %u s", shut_calls, shut_sec);
    cmd_is("shutdown 3600", CTL_ENG_OK, "3600 s");
    static const char *const bad[] = { "shutdown 0", "shutdown 3601", "shutdown 012", "shutdown 99999", "shutdown -5",
                                       "shutdown 5x", "shutdown 1 2", "shutdown button" };
    int before = shut_calls;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char out[CTL_ENG_OUT];
        CHECK(hcs_ctl_command(bad[i], out, sizeof out) == CTL_ENG_ERR, "%s accepted: %s", bad[i], out);
    }
    CHECK(shut_calls == before, "a refused shutdown reached the engine");
    running = 0;
    cmd_is("shutdown", CTL_ENG_ERR, "not running");
    cmd_is("poweroff", CTL_ENG_OK, "poweroff");
    CHECK(off_calls == 1, "poweroff: %d calls", off_calls);
    cmd_is("poweroff now", CTL_ENG_ERR, "takes no arguments");
    CHECK(off_calls == 1, "poweroff with an argument reached the engine");
    cmd_is("quit", CTL_ENG_BYE, "bye");
    /* pause and resume: idempotent, through the engine's one call */
    cmd_is("pause", CTL_ENG_ERR, "pause: not available");
    hcs_ctl_ops.pause = op_pause;
    cmd_is("pause", CTL_ENG_OK, "paused");
    CHECK(op_paused == 1 && op_pause_calls == 1, "pause: %d, %d calls", op_paused, op_pause_calls);
    cmd_is("pause", CTL_ENG_OK, "paused");
    CHECK(op_paused == 1, "a second pause did not keep it paused");
    cmd_is("resume", CTL_ENG_OK, "resumed");
    cmd_is("resume", CTL_ENG_OK, "was not paused");
    CHECK(op_paused == 0, "resume");
    cmd_is("pause now", CTL_ENG_ERR, "takes no arguments");
    CHECK(op_paused == 0 && op_pause_calls == 4, "pause with an argument reached the engine (%d calls)", op_pause_calls);
    op_pause_fail = 1;
    cmd_is("pause", CTL_ENG_ERR, "pause: pausing failed");
    op_pause_fail = 0;
    cmd_is("help", CTL_ENG_DATA, "pause, resume");
    /* window: the manager's View; no window says why */
    cmd_is("window", CTL_ENG_ERR, "window: the VM has no window");
    hcs_ctl_ops.window = op_window;
    cmd_is("window", CTL_ENG_OK, "window shown");
    cmd_is("window now", CTL_ENG_ERR, "takes no arguments");
    op_window_none = 1;
    cmd_is("window", CTL_ENG_ERR, "window: the VM has no window (started with -display none)");
    op_window_none = 0;
    CHECK(op_window_calls == 2, "window: %d calls", op_window_calls);
    cmd_is("help", CTL_ENG_DATA, "window ");
    cmd_is("screen png", CTL_ENG_ERR, "screen is not available with -engine hcs");
    cmd_is("snapshot save x", CTL_ENG_ERR, "snapshot is not available");
    cmd_is("gdb", CTL_ENG_ERR, "gdb is not available");
    cmd_is("\x1b]0;evil\x07", CTL_ENG_ERR, "unknown command");
    {
        char out[CTL_ENG_OUT];
        hcs_ctl_command("\x1b]0;evil\x07 more", out, sizeof out);
        CHECK(!strchr(out, 0x1b), "the line was echoed back: %s", out);
    }
    /* a short reply buffer: cut, NUL-terminated */
    {
        char out[8];
        hcs_ctl_command("help", out, sizeof out);
        CHECK(strlen(out) < sizeof out, "help overran a short buffer");
    }
}

/* -------------------------------------------------------------- network */
static int net(const char *line, const char *hcs_mac, HcsNet *n, char *notes, size_t notesn, char *err, size_t errn)
{
    static char buf[1024];
    char *v[64];
    int k = 0;
    snprintf(buf, sizeof buf, "vslop %s", line);
    for (char *p = strtok(buf, " "); p && k < 63; p = strtok(NULL, " ")) v[k++] = p;
    v[k] = NULL;
    err[0] = 0;
    return hcs_net_plan(k, v, hcs_mac, "C:\\VMs\\w11\\disk.vhd", 0, n, notes, notesn, err, errn);
}
static void test_net(void)
{
    HcsNet n;
    char notes[300], err[300], m[18], m2[18];
    CHECK(net("-hda d.vhd", NULL, &n, notes, sizeof notes, err, sizeof err) && !n.on && !notes[0], "no card: no adapter");
    CHECK(net("-hda d.vhd -net none", NULL, &n, notes, sizeof notes, err, sizeof err) && !n.on, "-net none: no adapter");
    CHECK(net("-net user", NULL, &n, notes, sizeof notes, err, sizeof err) && n.on && n.mac_from == HCS_MAC_DERIVED &&
          !strncmp(n.mac, "00-15-5D-", 9) && strlen(n.mac) == 17 && !notes[0], "user: derived MAC %s [%s]", n.mac, notes);
    hcs_mac_derive("c:/vms/W11/DISK.vhd", m);
    CHECK(!strcmp(m, n.mac), "the derived MAC folds case and slashes: %s %s", m, n.mac);
    hcs_mac_derive("C:\\VMs\\w12\\disk.vhd", m2);
    CHECK(strcmp(m, m2), "another VM, another MAC");
    CHECK(net("--net user,mac=52:54:00:ab:cd:ef,model=virtio", "00:15:5d:01:02:03", &n, notes, sizeof notes, err, sizeof err) &&
          n.mac_from == HCS_MAC_NET && !strcmp(n.mac, "52-54-00-AB-CD-EF") && !notes[0], ",mac= first: %s [%s]", n.mac, notes);
    CHECK(net("-net user", "00:15:5d:01:02:03", &n, notes, sizeof notes, err, sizeof err) && n.mac_from == HCS_MAC_OPT &&
          !strcmp(n.mac, "00-15-5D-01-02-03"), "-hcs-mac: %s", n.mac);
    CHECK(net("-net user,host,redirect=10.1.2.3:80-8080,ipv6=off,capture=c.pcap -nic user,restrict=isolated", NULL, &n, notes, sizeof notes,
              err, sizeof err) && n.on && !n.blocked[0] && strstr(notes, "port forwards") && strstr(notes, "IPv6") && strstr(notes, "further"),
          "the rest noted: %s", notes);
    /* fail closed: a card that keeps the guest in gets no adapter */
    static const char *const contained[] = {
        "-net user,restrict=internet", "-net user,restrict=hostonly", "-net user,restrict=isolated", "-net user,nohost",
        "-net internal=lab", "-net user,link=off", "-net bridge,ifname=Ethernet", "-net user,dns=sinkhole:10.0.0.1", "-net user,mac=52:54:00:00:00:01,dns-hosts=/x/h.txt",
        "-profile secure -net user", "--net user,restrict=internet -nic user",
    };
    for (size_t i = 0; i < sizeof contained / sizeof contained[0]; i++)
        CHECK(net(contained[i], NULL, &n, notes, sizeof notes, err, sizeof err) && !n.on && n.blocked[0] && strstr(n.blocked, "Default Switch cannot"),
              "%s: no adapter (%s)", contained[i], n.blocked);
    CHECK(net("-profile secure -profile default -net user", NULL, &n, notes, sizeof notes, err, sizeof err) && n.on, "-profile: the last wins");
    {
        char *v[] = { "vslop", "-net", "user", NULL };
        CHECK(hcs_net_plan(3, v, NULL, "d", 1, &n, notes, sizeof notes, err, sizeof err) && !n.on && strstr(n.blocked, "-profile secure"),
              "the build's default -profile secure: no adapter");
    }
    CHECK(!net("-net user,mac=01:00:00:00:00:01", NULL, &n, notes, sizeof notes, err, sizeof err) && strstr(err, "unicast"), "multicast: %s", err);
    CHECK(!net("-net user", "00:00:00:00:00:00", &n, notes, sizeof notes, err, sizeof err) && strstr(err, "-hcs-mac"), "zero: %s", err);
    CHECK(net("-net user", NULL, &n, notes, 4, err, sizeof err), "tiny notes");
    CHECK(net("-net user,redirect=10.1.2.3:80-8080", NULL, &n, notes, 4, err, sizeof err) && strlen(notes) < 4, "tiny notes overran");
    CHECK(hcs_mac_parse("00-15-5d-0a-0b-0c", 17, m) && !strcmp(m, "00-15-5D-0A-0B-0C"), "dashes: %s", m);
    CHECK(!hcs_mac_parse("00-15-5d-0a-0b-0", 16, m) && !hcs_mac_parse("00-15-5d-0a-0b-0g", 17, m) && !hcs_mac_parse("00.15.5d.0a.0b.0c", 17, m),
          "bad MACs");
    char name[64], name2[64];
    hcs_endpoint_name("C:\\VMs\\w11\\disk.vhd", name, sizeof name);
    hcs_endpoint_name("c:/vms/w11/disk.VHD", name2, sizeof name2);
    CHECK(!strncmp(name, HCS_EP_PREFIX, strlen(HCS_EP_PREFIX)) && strlen(name) == strlen(HCS_EP_PREFIX) + 16 && !strcmp(name, name2),
          "endpoint name: %s", name);
    /* the endpoint's settings and the create document's adapter */
    JsonW w;
    jw_init(&w);
    CHECK(hcs_doc_endpoint(&w, "c08cb7b8-9b3c-408e-8e30-5e16a3aeb444", name, "00-15-5D-01-02-03") && jw_text(&w), "endpoint doc");
    if (jw_text(&w)) save("doc-endpoint.json", jw_text(&w), strlen(jw_text(&w)));
    jw_free(&w);
    HcsVmDoc d;
    memset(&d, 0, sizeof d);
    d.vhd = "C:\\VMs\\w11\\disk.vhd";
    d.memory_mb = 2048;
    d.cpus = 2;
    d.width = HCS_RES_W;
    d.height = HCS_RES_H;
    d.nic_endpoint = "0b1e8a3c-1111-4222-8333-444455556666";
    d.nic_mac = "00-15-5D-01-02-03";
    jw_init(&w);
    CHECK(hcs_doc_create(&d, &w, err, sizeof err) && jw_text(&w) &&
          strstr(jw_text(&w), "\"NetworkAdapters\":{\"nic0\":{\"EndpointId\":\"0b1e8a3c-1111-4222-8333-444455556666\","
                              "\"MacAddress\":\"00-15-5D-01-02-03\"}}"), "the adapter in the document: %s", jw_text(&w) ? jw_text(&w) : err);
    if (jw_text(&w)) save("doc-create-net.json", jw_text(&w), strlen(jw_text(&w)));
    jw_free(&w);
    /* HCN's answers */
    char s[64], ids[4][40];
    const char *props = "{\"Policies\":[{\"Name\":\"inner\"}],\"ID\":\"x\",\"Name\" : \"Default Switch\",\"Type\":\"ICS\"}";
    CHECK(hcs_json_str(props, "Name", s, sizeof s) && !strcmp(s, "Default Switch"), "the top-level Name, not a policy's: %s", s);
    CHECK(!hcs_json_str(props, "Name", s, 5), "too long: refused");
    CHECK(!hcs_json_str("{\"Name\":\"a\\\"b\"}", "Name", s, sizeof s), "escapes: refused");
    CHECK(!hcs_json_str("{\"Name\":\"abc", "Name", s, sizeof s) && !hcs_json_str("{\"Name\":3}", "Name", s, sizeof s), "broken: refused");
    CHECK(hcs_json_ids("[\"c08cb7b8-9b3c-408e-8e30-5e16a3aeb444\", 3, \"no\", [\"11111111-2222-3333-4444-555555555555\"],"
                       "\"11111111-2222-3333-4444-555555555555\"]", ids, 4) == 2 && !strcmp(ids[1], "11111111-2222-3333-4444-555555555555"),
          "ids: top level GUIDs only");
    CHECK(hcs_json_ids("[\"c08cb7b8-9b3c-408e-8e30-5e16a3aeb444\",\"c08cb7b8-9b3c-408e-8e30-5e16a3aeb444\"]", ids, 1) == 1, "ids: max");
    CHECK(hcs_json_ids("[\"c08cb7b8", ids, 4) == 0 && hcs_json_ids("", ids, 4) == 0, "ids: broken");
    /* vslop's own network: its settings, and the subnet read back (untrusted) */
    jw_init(&w);
    CHECK(hcs_doc_own_network(&w, 0) && !strcmp(jw_text(&w), "{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Owner\":\"VirtualSlop\","
          "\"Name\":\"VirtualSlop\",\"Type\":\"ICS\",\"Flags\":11}"), "own network v2: %s", jw_text(&w));
    jw_free(&w);
    jw_init(&w);
    CHECK(hcs_doc_own_network(&w, 1) && !strcmp(jw_text(&w), "{\"Name\":\"VirtualSlop\",\"Type\":\"ICS\",\"IsolateSwitch\":true,\"Flags\":11}"),
          "own network v1: %s", jw_text(&w));
    jw_free(&w);
    uint32_t a;
    int len;
    CHECK(hcs_prefix4_parse("172.20.0.0/20", 13, &a, &len) && a == 0xAC140000u && len == 20, "prefix");
    CHECK(!hcs_prefix4_parse("172.20.0.0", 10, &a, &len) && !hcs_prefix4_parse("256.0.0.0/8", 11, &a, &len) &&
          !hcs_prefix4_parse("1.2.3.4/33", 10, &a, &len) && !hcs_prefix4_parse("1.2.3/8", 7, &a, &len) &&
          !hcs_prefix4_parse("1..2.3/8", 8, &a, &len) && !hcs_prefix4_parse("1.2.3.4/", 8, &a, &len) &&
          !hcs_prefix4_parse("1.2.3.4/8x", 10, &a, &len), "prefix: bad ones");
    CHECK(hcs_json_prefix4("{\"Ipams\":[{\"Subnets\":[{\"IpAddressPrefix\" : \"192.168.80.0/20\"}]}]}", &a, &len) &&
          a == 0xC0A85000u && len == 20, "prefix in v2");
    CHECK(hcs_json_prefix4("{\"Subnets\":[{\"AddressPrefix\":\"x\"},{\"AddressPrefix\":\"10.1.0.0/16\"}]}", &a, &len) &&
          a == 0x0A010000u && len == 16, "prefix in v1, a bad one skipped");
    CHECK(!hcs_json_prefix4("{\"IpAddressPrefix\":\"172.20.0.0/20", &a, &len) && !hcs_json_prefix4("{}", &a, &len) &&
          !hcs_json_prefix4("{\"IpAddressPrefix\":\"fd00::/64\"}", &a, &len), "prefix: none");
    {   /* the shape of an HCN answer, for the debug log: key names only */
        char k[200];
        hcs_json_keys("{\"Name\":\"VirtualSlop-user S-1-5-21-1\",\"Flags\":11,\"Ipams\":[{\"Type\":\"Static\",\"Subnets\":"
                      "[{\"IpAddressPrefix\":\"172.29.16.0/20\"}]}],\"S-1-5-21-9\":{\"C:\\\\Users\\\\x\":1}}", k, sizeof k);
        CHECK(!strcmp(k, "{Name Flags Ipams[{Type Subnets[{IpAddressPrefix}]}] ?{?}}"), "keys: [%s]", k);
        CHECK(!strstr(k, "S-1") && !strstr(k, "Users") && !strstr(k, "172"), "keys: a value leaked: [%s]", k);
        char small[12];
        hcs_json_keys("{\"Alpha\":1,\"Beta\":2,\"Gamma\":3}", small, sizeof small);
        CHECK(strlen(small) < sizeof small && strstr(small, "..."), "keys: truncated [%s]", small);
        hcs_json_keys("{\"a\":\"unterminated", k, sizeof k);
        CHECK(strlen(k) < sizeof k, "keys: a broken answer");
    }
    CHECK(hcs_prefix4_overlap(0xAC140000u, 20, 0xAC140F01u, 24) && !hcs_prefix4_overlap(0xAC140000u, 20, 0xAC141000u, 20) &&
          hcs_prefix4_overlap(0x0A000000u, 8, 0x0A0A0A0Au, 32) && hcs_prefix4_overlap(1, 0, 0xFFFFFFFFu, 32), "overlap");
}

int main(int argc, char **argv)
{
    if (argc > 1) outdir = argv[1];
    test_json();
    test_docs();
    test_args();
    test_net();
    test_disk();
    test_vhd();
    test_tools_disc();
    test_ctl();
    printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
