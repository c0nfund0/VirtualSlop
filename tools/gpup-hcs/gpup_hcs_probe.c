/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * gpup_hcs_probe - option (c) of docs/GPUP_PLAN.md: does a VM created
 * through the Host Compute Service (HCS, computecore.dll) get Hyper-V's own
 * GPU partition (the kernel GPU-P VSP in dxgkrnl), the way WSL2's utility VM
 * does, and can a user-mode process add its own PCI device to such a VM
 * through the HDV API (vmdevicehost.dll)? Research tool, not part of vslop.
 *
 * Modes:
 *   service            print the HCS service properties (schema versions);
 *                      creates nothing. Tells whether HCS is there and
 *                      whether this account may use it.
 *   gpu                create a VM (512 MB, 1 vCPU, Hyper-V UEFI, no boot
 *                      device), start it, assign the host GPUs to it
 *                      ("Mirror", as WSL2 does), print every HCS answer,
 *                      wait, terminate.
 *   linux BZIMAGE INITRD
 *                      the same with a Linux kernel booted directly
 *                      (LinuxKernelDirect) and COM1 on a named pipe that
 *                      this tool prints (filtered). With the Linux bench's
 *                      kernel and initramfs (tests/gpup_linux_bench.sh:
 *                      WSL2 kernel with dxgkrnl, an init that lists the
 *                      VMBus/PCI devices and runs gpup_dxgprobe), the guest
 *                      log shows whether the real host VSP offers the vGPU.
 * Options:
 *   --seconds N        how long the VM runs (default 60, 5..3600)
 *   --no-gpu           do not assign the GPU (control run)
 *   --gpu-at-create    put the GPU in the create document instead of
 *                      adding it after start
 *   --hdv              add one external PCI device emulated by this
 *                      process through HDV (FlexibleIov, HostingModel
 *                      "External"): ID 1b36:0005 class ff, BAR0 4 KB MMIO.
 *                      Config space, BAR reads and writes are logged.
 *   --no-grant         do not call HcsGrantVmAccess on BZIMAGE/INITRD
 *   --append TEXT      kernel command line (linux mode)
 *   --schema MINOR     schema 2.MINOR (default: highest the host offers,
 *                      at most 2.7, WSL's choice on Windows 11)
 *
 * Safety: the only host changes are the compute system itself (created
 * with ShouldTerminateOnLastHandleClosed, so it ends when this process
 * ends, also on Ctrl+C or a crash), and in linux mode an ACE for the VM on
 * BZIMAGE and INITRD (HcsGrantVmAccess), removed at the end
 * (HcsRevokeVmAccess; --no-grant skips both). No network, no disk, no
 * settings. HCS needs an elevated prompt (or the Hyper-V Administrators
 * group); without it every call answers HCS_E_ACCESS_DENIED (0x8037011B).
 *
 * Facts used: Microsoft's public HCS/HDV documentation
 * (learn.microsoft.com/virtualization/api/hcs, MicrosoftDocs/
 * Virtualization-Documentation) and the JSON WSL sends (microsoft/WSL,
 * src/windows/common/hcs.cpp AddMirroredGpu, DeviceHostProxy.cpp
 * AddFlexibleIoDevice; MIT). Written fresh; no code copied.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -o build/gpup_hcs_probe.exe \
 *            tools/gpup-hcs/gpup_hcs_probe.c -lole32 -ladvapi32
 * computecore.dll and vmdevicehost.dll are loaded at run time, so the
 * build needs no Windows SDK.
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ---- HCS / HDV declarations (from the public documentation) ---- */
typedef void *HCS_SYSTEM;
typedef void *HCS_OPERATION;
typedef void *HDV_HOST;
typedef void *HDV_DEVICE;

typedef HCS_OPERATION (WINAPI *pfnHcsCreateOperation)(void *, void *);
typedef void (WINAPI *pfnHcsCloseOperation)(HCS_OPERATION);
typedef HRESULT (WINAPI *pfnHcsWaitForOperationResult)(HCS_OPERATION, DWORD, PWSTR *);
typedef HRESULT (WINAPI *pfnHcsCreateComputeSystem)(PCWSTR, PCWSTR, HCS_OPERATION,
                                                     const SECURITY_DESCRIPTOR *, HCS_SYSTEM *);
typedef HRESULT (WINAPI *pfnHcsStartComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
typedef HRESULT (WINAPI *pfnHcsModifyComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR, HANDLE);
typedef HRESULT (WINAPI *pfnHcsGetComputeSystemProperties)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
typedef HRESULT (WINAPI *pfnHcsTerminateComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
typedef void (WINAPI *pfnHcsCloseComputeSystem)(HCS_SYSTEM);
typedef HRESULT (WINAPI *pfnHcsGetServiceProperties)(PCWSTR, PWSTR *);
typedef HRESULT (WINAPI *pfnHcsVmAccess)(PCWSTR, PCWSTR);

typedef enum { HdvDeviceTypeUndefined = 0, HdvDeviceTypePCI } HDV_DEVICE_TYPE;
typedef enum { HdvPciDeviceInterfaceVersionInvalid = 0, HdvPciDeviceInterfaceVersion1 = 1 }
    HDV_PCI_INTERFACE_VERSION;
#define HDV_PCI_BAR_COUNT 6
typedef struct {
    UINT16 VendorID, DeviceID;
    UINT8 RevisionID, ProgIf, SubClass, BaseClass;
    UINT16 SubVendorID, SubSystemID;
} HDV_PCI_PNP_ID;
typedef struct {
    HDV_PCI_INTERFACE_VERSION Version;
    HRESULT (CALLBACK *Initialize)(void *);
    void (CALLBACK *Teardown)(void *);
    HRESULT (CALLBACK *SetConfiguration)(void *, UINT32, const PCWSTR *);
    HRESULT (CALLBACK *GetDetails)(void *, HDV_PCI_PNP_ID *, UINT32 *);
    HRESULT (CALLBACK *Start)(void *);
    void (CALLBACK *Stop)(void *);
    HRESULT (CALLBACK *ReadConfigSpace)(void *, UINT32, UINT32 *);
    HRESULT (CALLBACK *WriteConfigSpace)(void *, UINT32, UINT32);
    HRESULT (CALLBACK *ReadInterceptedMemory)(void *, int, UINT64, UINT64, BYTE *);
    HRESULT (CALLBACK *WriteInterceptedMemory)(void *, int, UINT64, UINT64, const BYTE *);
} HDV_PCI_DEVICE_INTERFACE;
typedef HRESULT (WINAPI *pfnHdvInitializeDeviceHost)(HCS_SYSTEM, HDV_HOST *);
typedef HRESULT (WINAPI *pfnHdvTeardownDeviceHost)(HDV_HOST);
typedef HRESULT (WINAPI *pfnHdvCreateDeviceInstance)(HDV_HOST, HDV_DEVICE_TYPE, const GUID *,
                                                      const GUID *, const void *, void *,
                                                      HDV_DEVICE *);

static struct {
    pfnHcsCreateOperation CreateOperation;
    pfnHcsCloseOperation CloseOperation;
    pfnHcsWaitForOperationResult Wait;
    pfnHcsCreateComputeSystem Create;
    pfnHcsStartComputeSystem Start;
    pfnHcsModifyComputeSystem Modify;
    pfnHcsGetComputeSystemProperties Props;
    pfnHcsTerminateComputeSystem Terminate;
    pfnHcsCloseComputeSystem Close;
    pfnHcsGetServiceProperties ServiceProps;
    pfnHcsVmAccess Grant, Revoke;
    pfnHdvInitializeDeviceHost HdvInit;
    pfnHdvTeardownDeviceHost HdvTeardown;
    pfnHdvCreateDeviceInstance HdvCreate;
} hcs;

#define OP_TIMEOUT_MS 120000u

static CRITICAL_SECTION out_lock;

/* Guest and HCS text goes to the terminal only as printable ASCII. */
static void put_filtered(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7f))
            fputc(c, stdout);
        else if (c != '\r')
            fputc('.', stdout);
    }
}

static void put_wide(const wchar_t *w)
{
    for (; w && *w; w++) {
        wchar_t c = *w;
        if (c == L'\n' || c == L'\t' || (c >= 0x20 && c < 0x7f))
            fputc((char)c, stdout);
        else if (c != L'\r')
            fputc('.', stdout);
    }
}

static void say(const char *fmt, ...)
{
    va_list ap;
    EnterCriticalSection(&out_lock);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    LeaveCriticalSection(&out_lock);
}

static void report(const char *what, HRESULT hr, PWSTR doc)
{
    EnterCriticalSection(&out_lock);
    printf("%-28s hr=0x%08lX", what, (unsigned long)hr);
    if ((unsigned long)hr == 0x8037011Bul)
        printf(" (HCS_E_ACCESS_DENIED: needs an elevated prompt or Hyper-V Administrators)");
    printf("\n");
    if (doc && *doc) {
        printf("  result: ");
        put_wide(doc);
        printf("\n");
    }
    fflush(stdout);
    LeaveCriticalSection(&out_lock);
    if (doc)
        LocalFree(doc);
}

/* Waits for one HCS call's operation; returns its final HRESULT. */
static HRESULT hcs_finish(const char *what, HCS_OPERATION op, HRESULT hr)
{
    PWSTR doc = NULL;
    if (SUCCEEDED(hr))
        hr = hcs.Wait(op, OP_TIMEOUT_MS, &doc);
    report(what, hr, doc);
    hcs.CloseOperation(op);
    return hr;
}

static void *must_proc(HMODULE m, const char *name)
{
    void *p = m ? (void *)GetProcAddress(m, name) : NULL;
    if (!p) {
        fprintf(stderr, "missing %s: is the Virtual Machine Platform feature on?\n", name);
        exit(2);
    }
    return p;
}

static void load_hcs(int want_hdv)
{
    HMODULE cc = LoadLibraryExW(L"computecore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!cc) {
        fprintf(stderr, "computecore.dll not found: HCS needs the Virtual Machine "
                        "Platform (or Hyper-V) optional feature.\n");
        exit(2);
    }
    hcs.CreateOperation = (pfnHcsCreateOperation)must_proc(cc, "HcsCreateOperation");
    hcs.CloseOperation = (pfnHcsCloseOperation)must_proc(cc, "HcsCloseOperation");
    hcs.Wait = (pfnHcsWaitForOperationResult)must_proc(cc, "HcsWaitForOperationResult");
    hcs.Create = (pfnHcsCreateComputeSystem)must_proc(cc, "HcsCreateComputeSystem");
    hcs.Start = (pfnHcsStartComputeSystem)must_proc(cc, "HcsStartComputeSystem");
    hcs.Modify = (pfnHcsModifyComputeSystem)must_proc(cc, "HcsModifyComputeSystem");
    hcs.Props = (pfnHcsGetComputeSystemProperties)must_proc(cc, "HcsGetComputeSystemProperties");
    hcs.Terminate = (pfnHcsTerminateComputeSystem)must_proc(cc, "HcsTerminateComputeSystem");
    hcs.Close = (pfnHcsCloseComputeSystem)must_proc(cc, "HcsCloseComputeSystem");
    hcs.ServiceProps = (pfnHcsGetServiceProperties)must_proc(cc, "HcsGetServiceProperties");
    hcs.Grant = (pfnHcsVmAccess)must_proc(cc, "HcsGrantVmAccess");
    hcs.Revoke = (pfnHcsVmAccess)must_proc(cc, "HcsRevokeVmAccess");
    if (want_hdv) {
        /* The SDK's import library for HDV is vmdevicehost.lib; the docs
         * also name computecore.dll. Try both. */
        HMODULE dh = LoadLibraryExW(L"vmdevicehost.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dh || !GetProcAddress(dh, "HdvInitializeDeviceHost"))
            dh = cc;
        hcs.HdvInit = (pfnHdvInitializeDeviceHost)must_proc(dh, "HdvInitializeDeviceHost");
        hcs.HdvTeardown = (pfnHdvTeardownDeviceHost)must_proc(dh, "HdvTeardownDeviceHost");
        hcs.HdvCreate = (pfnHdvCreateDeviceInstance)must_proc(dh, "HdvCreateDeviceInstance");
    }
}

static int is_elevated(void)
{
    HANDLE tok;
    TOKEN_ELEVATION e = {0};
    DWORD n = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return 0;
    GetTokenInformation(tok, TokenElevation, &e, sizeof e, &n);
    CloseHandle(tok);
    return e.TokenIsElevated != 0;
}

/* Highest 2.x minor in the service properties' SupportedSchemaVersions. */
static int highest_minor(const wchar_t *doc)
{
    int best = -1;
    const wchar_t *p = doc;
    while (p && (p = wcsstr(p, L"\"Minor\"")) != NULL) {
        p += 7;
        while (*p == L' ' || *p == L':')
            p++;
        int v = 0, digits = 0;
        while (*p >= L'0' && *p <= L'9' && digits < 3) {
            v = v * 10 + (*p++ - L'0');
            digits++;
        }
        if (digits && v > best)
            best = v;
    }
    return best;
}

/* ---- a growable wide JSON buffer ---- */
typedef struct { wchar_t *s; size_t len, cap; } wbuf;

static void wb_add(wbuf *b, const wchar_t *t)
{
    size_t n = wcslen(t);
    if (b->len + n + 1 > b->cap) {
        size_t cap = (b->cap ? b->cap * 2 : 1024);
        while (cap < b->len + n + 1)
            cap *= 2;
        wchar_t *s = realloc(b->s, cap * sizeof *s);
        if (!s) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        b->s = s;
        b->cap = cap;
    }
    memcpy(b->s + b->len, t, (n + 1) * sizeof *t);
    b->len += n;
}

static void wb_fmt(wbuf *b, const wchar_t *fmt, ...)
{
    wchar_t tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnwprintf(tmp, 1023, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= 1023) {
        fprintf(stderr, "JSON piece too long\n");
        exit(2);
    }
    tmp[n] = 0;
    wb_add(b, tmp);
}

/* A JSON string, quotes included. */
static void wb_str(wbuf *b, const wchar_t *v)
{
    wb_add(b, L"\"");
    for (; *v; v++) {
        wchar_t c[8];
        if (*v == L'"' || *v == L'\\') {
            c[0] = L'\\';
            c[1] = *v;
            c[2] = 0;
        } else if (*v < 0x20) {
            _snwprintf(c, 8, L"\\u%04x", (unsigned)*v);
            c[6] = 0;
        } else {
            c[0] = *v;
            c[1] = 0;
        }
        wb_add(b, c);
    }
    wb_add(b, L"\"");
}

static void guid_str(const GUID *g, wchar_t out[40])
{
    _snwprintf(out, 40, L"%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
               (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1],
               g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    out[39] = 0;
}

static const wchar_t GPU_MIRROR[] =
    L"{\"AssignmentMode\":\"Mirror\",\"AllowVendorExtension\":true}";

/* ---- the HDV test device ---- */
static LONG hdv_events;
#define HDV_LOG_MAX 200 /* log at most this many accesses */

static void hdv_log(const char *fmt, ...)
{
    if (InterlockedIncrement(&hdv_events) > HDV_LOG_MAX)
        return;
    va_list ap;
    EnterCriticalSection(&out_lock);
    printf("[hdv] ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    LeaveCriticalSection(&out_lock);
}

static HRESULT CALLBACK d_init(void *c) { (void)c; hdv_log("Initialize"); return S_OK; }
static void CALLBACK d_teardown(void *c) { (void)c; hdv_log("Teardown"); }
static HRESULT CALLBACK d_setcfg(void *c, UINT32 n, const PCWSTR *v)
{
    (void)c; (void)v;
    hdv_log("SetConfiguration: %u values", n);
    return S_OK;
}
static HRESULT CALLBACK d_details(void *c, HDV_PCI_PNP_ID *id, UINT32 *bars)
{
    (void)c;
    memset(id, 0, sizeof *id);
    id->VendorID = 0x1b36; /* test-only ID; no guest driver binds it */
    id->DeviceID = 0x0005;
    id->BaseClass = 0xff;
    id->SubVendorID = 0x1b36;
    id->SubSystemID = 0x0005;
    for (int i = 0; i < HDV_PCI_BAR_COUNT; i++)
        bars[i] = 0;
    bars[0] = 0xFFFFF000u; /* 4 KB, 32-bit, non-prefetchable memory */
    hdv_log("GetDetails");
    return S_OK;
}
static HRESULT CALLBACK d_start(void *c) { (void)c; hdv_log("Start"); return S_OK; }
static void CALLBACK d_stop(void *c) { (void)c; hdv_log("Stop"); }
static HRESULT CALLBACK d_cfg_rd(void *c, UINT32 off, UINT32 *v)
{
    (void)c;
    *v = 0;
    hdv_log("ReadConfigSpace 0x%03x", off);
    return S_OK;
}
static HRESULT CALLBACK d_cfg_wr(void *c, UINT32 off, UINT32 v)
{
    (void)c;
    hdv_log("WriteConfigSpace 0x%03x = 0x%08x", off, v);
    return S_OK;
}
static HRESULT CALLBACK d_mmio_rd(void *c, int bar, UINT64 off, UINT64 len, BYTE *v)
{
    static const char pat[8] = {'v', 's', 'l', 'o', 'p', 'H', 'D', 'V'};
    (void)c;
    for (UINT64 i = 0; i < len && i < 4096; i++)
        v[i] = (BYTE)pat[(off + i) & 7];
    hdv_log("read  BAR%d +0x%llx len %llu", bar, (unsigned long long)off,
            (unsigned long long)len);
    return S_OK;
}
static HRESULT CALLBACK d_mmio_wr(void *c, int bar, UINT64 off, UINT64 len, const BYTE *v)
{
    (void)c;
    hdv_log("write BAR%d +0x%llx len %llu first 0x%02x", bar, (unsigned long long)off,
            (unsigned long long)len, len ? v[0] : 0);
    return S_OK;
}

static const HDV_PCI_DEVICE_INTERFACE hdv_iface = {
    HdvPciDeviceInterfaceVersion1, d_init, d_teardown, d_setcfg, d_details, d_start,
    d_stop, d_cfg_rd, d_cfg_wr, d_mmio_rd, d_mmio_wr,
};

/* ---- COM1 pipe reader ---- */
static HANDLE com_pipe = INVALID_HANDLE_VALUE;

static DWORD WINAPI com_reader(void *arg)
{
    (void)arg;
    char buf[4096];
    DWORD n;
    if (!ConnectNamedPipe(com_pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
        say("[com1] ConnectNamedPipe failed: %lu\n", GetLastError());
        return 0;
    }
    say("[com1] connected\n");
    while (ReadFile(com_pipe, buf, sizeof buf, &n, NULL) && n) {
        EnterCriticalSection(&out_lock);
        put_filtered(buf, n);
        fflush(stdout);
        LeaveCriticalSection(&out_lock);
    }
    say("[com1] closed\n");
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: gpup_hcs_probe service\n"
            "       gpup_hcs_probe gpu [options]\n"
            "       gpup_hcs_probe linux BZIMAGE INITRD [options]\n"
            "options: --seconds N, --no-gpu, --gpu-at-create, --hdv, --no-grant,\n"
            "         --append TEXT, --schema MINOR (see the comment at the top)\n");
    exit(1);
}

static wchar_t *widen(const char *s)
{
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? calloc((size_t)n, sizeof *w) : NULL;
    if (!w || !MultiByteToWideChar(CP_ACP, 0, s, -1, w, n)) {
        fprintf(stderr, "bad argument\n");
        exit(1);
    }
    return w;
}

static wchar_t *full_path(const char *s)
{
    wchar_t *w = widen(s), buf[MAX_PATH];
    DWORD n = GetFullPathNameW(w, MAX_PATH, buf, NULL);
    if (!n || n >= MAX_PATH || GetFileAttributesW(buf) == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "not found: %s\n", s);
        exit(1);
    }
    free(w);
    return _wcsdup(buf);
}

int main(int argc, char **argv)
{
    int seconds = 60, gpu = 1, gpu_at_create = 0, use_hdv = 0, grant = 1, schema = -1;
    const char *mode, *append = "console=ttyS0 earlyprintk=serial loglevel=8 panic=-1 "
                                "dxgkrnl.trace=1";
    wchar_t *kernel = NULL, *initrd = NULL;

    InitializeCriticalSection(&out_lock);
    if (argc < 2)
        usage();
    mode = argv[1];
    int i = 2;
    if (!strcmp(mode, "linux")) {
        if (argc < 4)
            usage();
        kernel = full_path(argv[2]);
        initrd = full_path(argv[3]);
        i = 4;
    } else if (strcmp(mode, "gpu") && strcmp(mode, "service")) {
        usage();
    }
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
            seconds = atoi(argv[++i]);
            if (seconds < 5 || seconds > 3600)
                usage();
        } else if (!strcmp(argv[i], "--no-gpu")) {
            gpu = 0;
        } else if (!strcmp(argv[i], "--gpu-at-create")) {
            gpu_at_create = 1;
        } else if (!strcmp(argv[i], "--hdv")) {
            use_hdv = 1;
        } else if (!strcmp(argv[i], "--no-grant")) {
            grant = 0;
        } else if (!strcmp(argv[i], "--append") && i + 1 < argc) {
            append = argv[++i];
        } else if (!strcmp(argv[i], "--schema") && i + 1 < argc) {
            schema = atoi(argv[++i]);
            if (schema < 0 || schema > 20)
                usage();
        } else {
            usage();
        }
    }

    load_hcs(use_hdv);
    say("elevated: %s\n", is_elevated() ? "yes" : "no (HCS may refuse)");

    PWSTR sp = NULL;
    HRESULT hr = hcs.ServiceProps(NULL, &sp);
    int best = highest_minor(sp);
    report("HcsGetServiceProperties", hr, sp);
    if (FAILED(hr))
        return 3;
    if (!strcmp(mode, "service"))
        return 0;
    if (schema < 0)
        schema = best < 0 ? 1 : (best > 7 ? 7 : best);
    say("schema: 2.%d\n", schema);

    GUID vm_guid, dev_class, dev_inst;
    wchar_t id[40], cls[40], inst[40], pipe_name[80] = L"";
    if (FAILED(CoCreateGuid(&vm_guid)) || FAILED(CoCreateGuid(&dev_class)) ||
        FAILED(CoCreateGuid(&dev_inst)))
        return 3;
    guid_str(&vm_guid, id);
    guid_str(&dev_class, cls);
    guid_str(&dev_inst, inst);

    if (kernel) {
        /* WSL makes the console pipe itself and the VM worker connects to
         * it. Only SYSTEM, Administrators and the VM worker group
         * (NT VIRTUAL MACHINE\Virtual Machines, S-1-5-83-0) may open it. */
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, FALSE};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;S-1-5-83-0)", SDDL_REVISION_1,
                &sa.lpSecurityDescriptor, NULL))
            return 3;
        _snwprintf(pipe_name, 79, L"\\\\.\\pipe\\vslop-hcs-%ls", id);
        com_pipe = CreateNamedPipeW(pipe_name, PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                        PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 4096, 4096, 0, &sa);
        LocalFree(sa.lpSecurityDescriptor);
        if (com_pipe == INVALID_HANDLE_VALUE) {
            say("CreateNamedPipe failed: %lu\n", GetLastError());
            return 3;
        }
        if (grant) {
            report("HcsGrantVmAccess(kernel)", hcs.Grant(id, kernel), NULL);
            report("HcsGrantVmAccess(initrd)", hcs.Grant(id, initrd), NULL);
        }
    }

    /* The create document. */
    wbuf cfg = {0};
    wchar_t *wappend = widen(append);
    wb_fmt(&cfg, L"{\"Owner\":\"vslop-gpup-hcs-probe\",\"SchemaVersion\":{\"Major\":2,"
                 L"\"Minor\":%d},\"ShouldTerminateOnLastHandleClosed\":true,"
                 L"\"VirtualMachine\":{\"StopOnReset\":true,\"Chipset\":{",
           schema);
    if (kernel) {
        wb_add(&cfg, L"\"LinuxKernelDirect\":{\"KernelFilePath\":");
        wb_str(&cfg, kernel);
        wb_add(&cfg, L",\"InitRdPath\":");
        wb_str(&cfg, initrd);
        wb_add(&cfg, L",\"KernelCmdLine\":");
        wb_str(&cfg, wappend);
        wb_add(&cfg, L"}");
    } else {
        wb_add(&cfg, L"\"Uefi\":{}");
    }
    wb_fmt(&cfg, L"},\"ComputeTopology\":{\"Memory\":{\"SizeInMB\":%d,\"AllowOvercommit\":true},"
                 L"\"Processor\":{\"Count\":1}",
           kernel ? 1024 : 512);
    if (gpu && gpu_at_create) {
        wb_add(&cfg, L",\"Gpu\":");
        wb_add(&cfg, GPU_MIRROR);
    }
    wb_add(&cfg, L"},\"Devices\":{");
    int first = 1;
    if (kernel) {
        wb_add(&cfg, L"\"ComPorts\":{\"0\":{\"NamedPipe\":");
        wb_str(&cfg, pipe_name);
        wb_add(&cfg, L"}}");
        first = 0;
    }
    if (use_hdv) {
        wb_fmt(&cfg, L"%ls\"FlexibleIov\":{\"%ls\":{\"EmulatorId\":\"%ls\",\"HostingModel\":"
                     L"\"External\"}}",
               first ? L"" : L",", inst, cls);
    }
    wb_add(&cfg, L"}}}");
    free(wappend);

    say("compute system %ls\ncreate document: ", id);
    EnterCriticalSection(&out_lock);
    put_wide(cfg.s);
    printf("\n");
    LeaveCriticalSection(&out_lock);

    HCS_SYSTEM sys = NULL;
    HCS_OPERATION op = hcs.CreateOperation(NULL, NULL);
    hr = hcs_finish("HcsCreateComputeSystem", op, hcs.Create(id, cfg.s, op, NULL, &sys));
    free(cfg.s);
    if (FAILED(hr) || !sys)
        goto out;

    HDV_HOST host = NULL;
    if (use_hdv) {
        HDV_DEVICE dev = NULL;
        hr = hcs.HdvInit(sys, &host);
        report("HdvInitializeDeviceHost", hr, NULL);
        if (SUCCEEDED(hr)) {
            hr = hcs.HdvCreate(host, HdvDeviceTypePCI, &dev_class, &dev_inst, &hdv_iface, NULL,
                               &dev);
            report("HdvCreateDeviceInstance", hr, NULL);
        }
    }

    HANDLE reader = NULL;
    if (kernel)
        reader = CreateThread(NULL, 0, com_reader, NULL, 0, NULL);

    op = hcs.CreateOperation(NULL, NULL);
    hr = hcs_finish("HcsStartComputeSystem", op, hcs.Start(sys, op, NULL));
    if (FAILED(hr))
        goto stop;

    if (gpu && !gpu_at_create) {
        /* WSL's AddMirroredGpu: an Update on VirtualMachine/ComputeTopology/Gpu
         * after the VM started. */
        wbuf m = {0};
        wb_add(&m, L"{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\","
                   L"\"RequestType\":\"Update\",\"Settings\":");
        wb_add(&m, GPU_MIRROR);
        wb_add(&m, L"}");
        op = hcs.CreateOperation(NULL, NULL);
        hcs_finish("HcsModifyComputeSystem(Gpu)", op, hcs.Modify(sys, op, m.s, NULL));
        free(m.s);
    }

    op = hcs.CreateOperation(NULL, NULL);
    hcs_finish("HcsGetComputeSystemProperties", op, hcs.Props(sys, op, NULL));

    say("running for %d s ...\n", seconds);
    Sleep((DWORD)seconds * 1000u);

    op = hcs.CreateOperation(NULL, NULL);
    hcs_finish("HcsGetComputeSystemProperties", op, hcs.Props(sys, op, NULL));

stop:
    op = hcs.CreateOperation(NULL, NULL);
    hcs_finish("HcsTerminateComputeSystem", op, hcs.Terminate(sys, op, NULL));
    if (host)
        report("HdvTeardownDeviceHost", hcs.HdvTeardown(host), NULL);
    hcs.Close(sys);
    if (reader) {
        if (WaitForSingleObject(reader, 5000) != WAIT_OBJECT_0) {
            CancelSynchronousIo(reader);
            WaitForSingleObject(reader, 2000);
        }
        CloseHandle(reader);
    }
out:
    if (kernel && grant) {
        report("HcsRevokeVmAccess(kernel)", hcs.Revoke(id, kernel), NULL);
        report("HcsRevokeVmAccess(initrd)", hcs.Revoke(id, initrd), NULL);
    }
    if (com_pipe != INVALID_HANDLE_VALUE)
        CloseHandle(com_pipe);
    say("hdv events: %ld\n", hdv_events);
    return FAILED(hr) ? 4 : 0;
}
