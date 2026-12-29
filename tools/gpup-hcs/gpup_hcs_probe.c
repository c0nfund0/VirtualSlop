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
 *                      The guest's output comes twice: "com1|" lines from
 *                      COM1 (the VM worker's pipe, which this tool opens as
 *                      a client) and "hv|" lines from an HvSocket the guest
 *                      connects to (port 50123).
 * Options:
 *   --seconds N        how long the VM runs (default 60, 5..3600)
 *   --no-gpu           do not assign the GPU (control run)
 *   --gpu-at-create    put the GPU in the create document instead of
 *                      adding it after start (hcs-3: refused as invalid
 *                      JSON at 2.7 too; NanaBox also adds it at run time)
 *   --hdv              add one external PCI device emulated by this
 *                      process through HDV (FlexibleIov, HostingModel
 *                      "External"): ID 1b36:0005 class ff, BAR0 4 KB MMIO.
 *                      Config space, BAR reads and writes are logged.
 *   --no-grant         do not call HcsGrantVmAccess on BZIMAGE/INITRD
 *   --append TEXT      kernel command line (linux mode)
 *   --schema MINOR     schema 2.MINOR (default: highest the host offers,
 *                      at most 2.7, WSL's choice on Windows 11)
 *   --memory MB        guest RAM (default 512, linux mode 1024; 4096 with
 *                      the NVIDIA libraries)
 *   --wsl-libs DIR     linux mode: add every file of DIR to the initrd as
 *                      /usr/lib/wsl/lib, like WSL's mount. Up to 4 times,
 *                      later folders win: C:\Windows\System32\lxss\lib
 *                      (NVIDIA's libraries, the inbox D3D ones) and then
 *                      WSL's packaged lib folder (C:\Program Files\WSL\lib:
 *                      libdxcore.so, libd3d12.so, libd3d12core.so)
 *   --nv-store DIR     linux mode: add DIR (the NVIDIA driver store folder,
 *                      ...\DriverStore\FileRepository\nv_dispi.inf_amd64_*)
 *                      as /usr/lib/wsl/drivers/<its name>: its *.so* and
 *                      *.bin files (libcuda loads nvcubins.bin from there)
 *                      and files without an extension (nvidia-smi)
 *   --nv-all           with --nv-store: every file of DIR
 * With --wsl-libs/--nv-store the tool writes %TEMP%\vslop-hcs-<id>.img:
 * INITRD followed by an uncompressed cpio archive of those files (the
 * kernel unpacks concatenated archives), boots that, and deletes it at
 * the end. The files stay on this machine.
 *   mkinitrd BASE OUT [--wsl-libs DIR] [--nv-store DIR] [--nv-all]
 *                      only writes that combined initrd to OUT (new file),
 *                      no VM.
 *
 * Safety: the only host changes are the compute system itself (created
 * with ShouldTerminateOnLastHandleClosed, so it ends when this process
 * ends, also on Ctrl+C or a crash), and in linux mode an ACE for the VM on
 * BZIMAGE and INITRD (HcsGrantVmAccess), removed at the end
 * (HcsRevokeVmAccess; --no-grant skips both), plus the temporary initrd
 * above. No network, no disk, no settings. HCS needs an elevated prompt (or the Hyper-V Administrators
 * group); without it every call answers HCS_E_ACCESS_DENIED (0x8037011B).
 *
 * Facts used: Microsoft's public HCS/HDV documentation
 * (learn.microsoft.com/virtualization/api/hcs, MicrosoftDocs/
 * Virtualization-Documentation) and the JSON WSL sends (microsoft/WSL,
 * src/windows/common/hcs.cpp AddMirroredGpu, DeviceHostProxy.cpp
 * AddFlexibleIoDevice; MIT). Written fresh; no code copied.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -o build/gpup_hcs_probe.exe \
 *            tools/gpup-hcs/gpup_hcs_probe.c -lole32 -ladvapi32 -lws2_32
 * computecore.dll and vmdevicehost.dll are loaded at run time, so the
 * build needs no Windows SDK.
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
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
typedef HRESULT (WINAPI *pfnHcsWaitForComputeSystemExit)(HCS_SYSTEM, DWORD, PWSTR *);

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
    pfnHcsWaitForComputeSystemExit WaitExit; /* optional */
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

/* The user profile folder (it holds the user's name) is printed as
 * %USERPROFILE%, plain and JSON-escaped, so logs can be shared. */
static wchar_t profile[MAX_PATH], profile_json[MAX_PATH * 2];

static void init_profile(void)
{
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        profile[0] = 0;
        return;
    }
    size_t j = 0;
    for (size_t i = 0; profile[i] && j + 2 < MAX_PATH * 2; i++) {
        if (profile[i] == L'\\')
            profile_json[j++] = L'\\';
        profile_json[j++] = profile[i];
    }
    profile_json[j] = 0;
}

static void put_wide(const wchar_t *w)
{
    size_t pl = wcslen(profile), jl = wcslen(profile_json);
    for (; w && *w; w++) {
        if (jl > 3 && !_wcsnicmp(w, profile_json, jl)) {
            fputs("%USERPROFILE%", stdout);
            w += jl - 1;
            continue;
        }
        if (pl > 3 && !_wcsnicmp(w, profile, pl)) {
            fputs("%USERPROFILE%", stdout);
            w += pl - 1;
            continue;
        }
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

static void say_path(const char *before, const wchar_t *path, const char *after)
{
    EnterCriticalSection(&out_lock);
    fputs(before, stdout);
    put_wide(path);
    fputs(after, stdout);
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
    hcs.WaitExit = (pfnHcsWaitForComputeSystemExit)(void *)GetProcAddress(
        cc, "HcsWaitForComputeSystemExit");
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

/* ---- guest output: COM1 and an HvSocket, each printed line by line ---- */
typedef struct {
    const char *tag;
    char line[1024];
    size_t len;
} liner;

static void liner_flush(liner *l)
{
    EnterCriticalSection(&out_lock);
    printf("%s| ", l->tag);
    put_filtered(l->line, l->len);
    printf("\n");
    fflush(stdout);
    LeaveCriticalSection(&out_lock);
    l->len = 0;
}

static void liner_add(liner *l, const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\n' || l->len == sizeof l->line)
            liner_flush(l);
        if (p[i] != '\n' && p[i] != '\r')
            l->line[l->len++] = p[i];
    }
}

/* Hyper-V's VM worker is the server of a COM port's pipe (as for a
 * Hyper-V VM's COM port and PuTTY): connect to it as a client, retrying
 * until it exists. (test hcs-3: when this tool made the pipe itself, the
 * worker never connected.) */
static wchar_t com_name[80];
static volatile LONG com_stop;

static DWORD WINAPI com_reader(void *arg)
{
    (void)arg;
    liner l = {"com1", {0}, 0};
    char buf[4096];
    DWORD n, last = 0;
    HANDLE h = INVALID_HANDLE_VALUE;
    while (!com_stop) {
        h = CreateFileW(com_name, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, NULL);
        if (h != INVALID_HANDLE_VALUE)
            break;
        last = GetLastError();
        if (last == ERROR_PIPE_BUSY)
            WaitNamedPipeW(com_name, 200);
        else
            Sleep(20);
    }
    if (h == INVALID_HANDLE_VALUE) {
        say("[com1] never connected (last error %lu)\n", last);
        return 0;
    }
    say("[com1] connected\n");
    while (ReadFile(h, buf, sizeof buf, &n, NULL) && n)
        liner_add(&l, buf, n);
    if (l.len)
        liner_flush(&l);
    CloseHandle(h);
    say("[com1] closed\n");
    return 0;
}

/* The guest's init also sends everything to the host over an HvSocket
 * (AF_VSOCK in Linux, port HVSOCK_PORT on CID 2). Hyper-V maps a vsock port
 * to the service id <port>-facb-11e6-bd58-64006a7986d3. The listener binds
 * to this VM's id; the VM's document allows SYSTEM and Administrators to
 * bind (Devices.HvSocket, as WSL's DefaultBindSecurityDescriptor). */
#define HVSOCK_PORT 50123u
#ifndef AF_HYPERV
#define AF_HYPERV 34
#endif
#define HV_PROTOCOL_RAW 1
typedef struct {
    USHORT Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV_;
static SOCKET hv_listen = INVALID_SOCKET, hv_conn = INVALID_SOCKET;

static int hv_start(const GUID *vm)
{
    WSADATA wd;
    SOCKADDR_HV_ a;
    if (WSAStartup(MAKEWORD(2, 2), &wd))
        return 0;
    hv_listen = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (hv_listen == INVALID_SOCKET) {
        say("[hvsock] socket failed: %d\n", WSAGetLastError());
        return 0;
    }
    memset(&a, 0, sizeof a);
    a.Family = AF_HYPERV;
    a.VmId = *vm;
    /* 00000000-facb-11e6-bd58-64006a7986d3 with Data1 = the port */
    a.ServiceId.Data1 = HVSOCK_PORT;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const unsigned char d4[8] = {0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3};
    memcpy(a.ServiceId.Data4, d4, 8);
    if (bind(hv_listen, (struct sockaddr *)&a, sizeof a) || listen(hv_listen, 1)) {
        say("[hvsock] bind/listen failed: %d\n", WSAGetLastError());
        closesocket(hv_listen);
        hv_listen = INVALID_SOCKET;
        return 0;
    }
    say("[hvsock] listening on port %u\n", HVSOCK_PORT);
    return 1;
}

static DWORD WINAPI hv_reader(void *arg)
{
    (void)arg;
    liner l = {"hv", {0}, 0};
    char buf[4096];
    int n;
    hv_conn = accept(hv_listen, NULL, NULL);
    if (hv_conn == INVALID_SOCKET) {
        say("[hvsock] no connection (%d)\n", WSAGetLastError());
        return 0;
    }
    say("[hvsock] guest connected\n");
    while ((n = recv(hv_conn, buf, sizeof buf, 0)) > 0)
        liner_add(&l, buf, (size_t)n);
    if (l.len)
        liner_flush(&l);
    say("[hvsock] closed\n");
    return 0;
}

/* ---- the combined initrd: BASE + an uncompressed cpio (newc) archive ---- */
typedef struct {
    HANDLE h;
    unsigned long long off;
    unsigned ino, files;
    unsigned long long bytes;
    int err;
} cpio_t;

static void cw(cpio_t *c, const void *p, DWORD n)
{
    DWORD w = 0;
    if (c->err || !n)
        return;
    if (!WriteFile(c->h, p, n, &w, NULL) || w != n)
        c->err = 1;
    c->off += n;
}

static void cpad(cpio_t *c)
{
    static const char z[4] = {0};
    cw(c, z, (DWORD)((4 - (c->off & 3)) & 3));
}

static void chdr(cpio_t *c, const char *name, unsigned mode, unsigned size)
{
    char h[112];
    unsigned nl = (unsigned)strlen(name) + 1;
    snprintf(h, sizeof h, "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X",
             ++c->ino, mode, 0u, 0u, 1u, 0u, size, 0u, 0u, 0u, 0u, nl, 0u);
    cw(c, h, 110);
    cw(c, name, nl);
    cpad(c);
}

/* Copies one host file into the archive as NAME. */
static int cfile(cpio_t *c, const wchar_t *path, const char *name)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &sz) || sz.QuadPart >= 0xFFFFFFFFll) {
        say("  skipped (cannot open or too large): %s\n", name);
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        return 0;
    }
    chdr(c, name, 0100755, (unsigned)sz.QuadPart);
    static char buf[1 << 20];
    unsigned long long left = (unsigned long long)sz.QuadPart;
    while (left && !c->err) {
        DWORD want = left > sizeof buf ? (DWORD)sizeof buf : (DWORD)left, got = 0;
        if (!ReadFile(f, buf, want, &got, NULL) || got != want) {
            c->err = 1; /* the size in the header is already written */
            break;
        }
        cw(c, buf, got);
        left -= got;
    }
    CloseHandle(f);
    cpad(c);
    c->files++;
    c->bytes += (unsigned long long)sz.QuadPart;
    return 1;
}

static void to_utf8(const wchar_t *w, char *out, int n)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL))
        out[0] = 0;
}

static int ends_with(const char *s, const char *tail)
{
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && !_stricmp(s + a - b, tail);
}

/* The files at the top of DIR (no subfolders) as PREFIX/<name>. */
static void cdir(cpio_t *c, const wchar_t *dir, const char *prefix, int only_so)
{
    wchar_t pat[MAX_PATH + 4], path[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    _snwprintf(pat, MAX_PATH + 3, L"%ls\\*", dir);
    pat[MAX_PATH + 3] = 0;
    HANDLE fh = FindFirstFileW(pat, &fd);
    if (fh == INVALID_HANDLE_VALUE) {
        say_path("cannot list ", dir, "\n");
        c->err = 1;
        return;
    }
    do {
        char n8[MAX_PATH * 3], name[MAX_PATH * 4];
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        to_utf8(fd.cFileName, n8, sizeof n8);
        if (!n8[0] || strchr(n8, '/'))
            continue;
        if (only_so && !strstr(n8, ".so") && strchr(n8, '.') && !ends_with(n8, ".bin"))
            continue;
        snprintf(name, sizeof name, "%s/%s", prefix, n8);
        _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\%ls", dir, fd.cFileName);
        path[MAX_PATH * 2 - 1] = 0;
        cfile(c, path, name);
    } while (FindNextFileW(fh, &fd) && !c->err);
    FindClose(fh);
}

#define MAX_WSL_LIBS 4
static int build_initrd(const wchar_t *base, const wchar_t *out, wchar_t *const *wsl_libs, int n_wsl,
                        const wchar_t *nv_store, int nv_all)
{
    cpio_t c = {0};
    c.h = CreateFileW(out, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (c.h == INVALID_HANDLE_VALUE) {
        say_path("cannot create ", out, "\n");
        return 0;
    }
    HANDLE b = CreateFileW(base, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    static char buf[1 << 20];
    DWORD got;
    if (b == INVALID_HANDLE_VALUE)
        c.err = 1;
    while (!c.err && ReadFile(b, buf, sizeof buf, &got, NULL) && got)
        cw(&c, buf, got);
    if (b != INVALID_HANDLE_VALUE)
        CloseHandle(b);
    cpad(&c); /* the next archive starts 4-aligned; zeros between are skipped */
    static const char *dirs[] = {"usr", "usr/lib", "usr/lib/wsl", "usr/lib/wsl/lib",
                                 "usr/lib/wsl/drivers"};
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++)
        chdr(&c, dirs[i], 040755, 0);
    /* In order: a file of a later folder replaces one of an earlier
     * (WSL lays its packaged libraries over the inbox ones). */
    for (int i = 0; i < n_wsl; i++)
        cdir(&c, wsl_libs[i], "usr/lib/wsl/lib", 0);
    if (nv_store) {
        const wchar_t *bn = wcsrchr(nv_store, L'\\');
        char b8[MAX_PATH * 3], prefix[MAX_PATH * 4];
        to_utf8(bn ? bn + 1 : nv_store, b8, sizeof b8);
        if (!b8[0] || strchr(b8, '/')) {
            c.err = 1;
        } else {
            snprintf(prefix, sizeof prefix, "usr/lib/wsl/drivers/%s", b8);
            chdr(&c, prefix, 040755, 0);
            cdir(&c, nv_store, prefix, !nv_all);
        }
    }
    chdr(&c, "TRAILER!!!", 0, 0);
    CloseHandle(c.h);
    say_path("initrd ", out, ": ");
    say("%u files, %llu MB added%s\n", c.files, c.bytes >> 20, c.err ? ", FAILED" : "");
    if (c.err)
        DeleteFileW(out);
    return !c.err;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: gpup_hcs_probe service\n"
            "       gpup_hcs_probe gpu [options]\n"
            "       gpup_hcs_probe linux BZIMAGE INITRD [options]\n"
            "       gpup_hcs_probe mkinitrd BASE OUT [--wsl-libs DIR] [--nv-store DIR]\n"
            "options: --seconds N, --no-gpu, --gpu-at-create, --hdv, --no-grant,\n"
            "         --append TEXT, --schema MINOR, --memory MB, --wsl-libs DIR,\n"
            "         --nv-store DIR, --nv-all (see the comment at the top)\n");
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

static wchar_t *full_path_any(const char *s, int must_exist)
{
    wchar_t *w = widen(s), buf[MAX_PATH];
    DWORD n = GetFullPathNameW(w, MAX_PATH, buf, NULL);
    if (!n || n >= MAX_PATH ||
        (must_exist && GetFileAttributesW(buf) == INVALID_FILE_ATTRIBUTES)) {
        fprintf(stderr, "not found: %s\n", s);
        exit(1);
    }
    free(w);
    size_t l = wcslen(buf);
    while (l > 3 && buf[l - 1] == L'\\')
        buf[--l] = 0;
    return _wcsdup(buf);
}

static wchar_t *full_path(const char *s) { return full_path_any(s, 1); }

int main(int argc, char **argv)
{
    int seconds = 60, gpu = 1, gpu_at_create = 0, use_hdv = 0, grant = 1, schema = -1;
    int memory = 0, nv_all = 0;
    wchar_t *wsl_libs[MAX_WSL_LIBS] = {0}, *nv_store = NULL, *tmp_initrd = NULL, *mk_out = NULL;
    int n_wsl = 0;
    /* dxgkrnl.dump: the dxgdump kernel (tools/gpup-wsl-kernel) logs the
     * first messages to and from the host in hex. */
    const char *mode, *append = "console=ttyS0 earlycon=uart8250,io,0x3f8,115200 loglevel=7 "
                                "panic=-1 log_buf_len=16M dxgkrnl.dump=200";
    wchar_t *kernel = NULL, *initrd = NULL;

    InitializeCriticalSection(&out_lock);
    init_profile();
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
    } else if (!strcmp(mode, "mkinitrd")) {
        if (argc < 4)
            usage();
        initrd = full_path(argv[2]);
        mk_out = full_path_any(argv[3], 0);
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
        } else if (!strcmp(argv[i], "--memory") && i + 1 < argc) {
            memory = atoi(argv[++i]);
            if (memory < 256 || memory > 65536)
                usage();
        } else if (!strcmp(argv[i], "--wsl-libs") && i + 1 < argc) {
            if (n_wsl == MAX_WSL_LIBS)
                usage();
            wsl_libs[n_wsl++] = full_path(argv[++i]);
        } else if (!strcmp(argv[i], "--nv-store") && i + 1 < argc) {
            nv_store = full_path(argv[++i]);
        } else if (!strcmp(argv[i], "--nv-all")) {
            nv_all = 1;
        } else if (!strcmp(argv[i], "--schema") && i + 1 < argc) {
            schema = atoi(argv[++i]);
            if (schema < 0 || schema > 20)
                usage();
        } else {
            usage();
        }
    }

    if (mk_out)
        return build_initrd(initrd, mk_out, wsl_libs, n_wsl, nv_store, nv_all) ? 0 : 4;
    if ((n_wsl || nv_store) && !kernel)
        usage();

    load_hcs(use_hdv);
    say("elevated: %s\n", is_elevated() ? "yes" : "no (HCS may refuse)");

    /* WSL asks for the "Basic" properties; their SupportedSchemaVersions
     * list the versions. A null query answers "{}". */
    PWSTR sp = NULL;
    HRESULT hr = hcs.ServiceProps(L"{\"PropertyTypes\":[\"Basic\"]}", &sp);
    int best = highest_minor(sp);
    report("HcsGetServiceProperties", hr, sp);
    if (FAILED(hr))
        return 3;
    if (!strcmp(mode, "service"))
        return 0;
    if (schema < 0)
        schema = best < 0 ? 3 : (best > 7 ? 7 : best);
    say("schema: 2.%d%s\n", schema, best < 0 ? " (versions not found, assumed)" : "");
    if (!memory)
        memory = kernel ? ((n_wsl || nv_store) ? 4096 : 1024) : 512;

    GUID vm_guid, dev_class, dev_inst;
    wchar_t id[40], cls[40], inst[40], pipe_name[80] = L"";
    if (FAILED(CoCreateGuid(&vm_guid)) || FAILED(CoCreateGuid(&dev_class)) ||
        FAILED(CoCreateGuid(&dev_inst)))
        return 3;
    guid_str(&vm_guid, id);
    guid_str(&dev_class, cls);
    guid_str(&dev_inst, inst);

    if (kernel) {
        _snwprintf(pipe_name, 79, L"\\\\.\\pipe\\vslop-hcs-%ls", id);
        pipe_name[79] = 0;
        wcscpy(com_name, pipe_name);
        if (n_wsl || nv_store) {
            wchar_t tdir[MAX_PATH], tpath[MAX_PATH + 64];
            DWORD n = GetTempPathW(MAX_PATH, tdir);
            if (!n || n >= MAX_PATH)
                return 3;
            _snwprintf(tpath, MAX_PATH + 63, L"%lsvslop-hcs-%ls.img", tdir, id);
            tpath[MAX_PATH + 63] = 0;
            if (!build_initrd(initrd, tpath, wsl_libs, n_wsl, nv_store, nv_all))
                return 3;
            tmp_initrd = _wcsdup(tpath);
            initrd = tmp_initrd;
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
           memory);
    if (gpu && gpu_at_create) {
        wb_add(&cfg, L",\"Gpu\":");
        wb_add(&cfg, GPU_MIRROR);
    }
    wb_add(&cfg, L"},\"Devices\":{");
    int first = 1;
    if (kernel) {
        wb_add(&cfg, L"\"ComPorts\":{\"0\":{\"NamedPipe\":");
        wb_str(&cfg, pipe_name);
        wb_add(&cfg, L"}},\"HvSocket\":{\"HvSocketConfig\":{"
                     L"\"DefaultBindSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"DefaultConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\"}}");
        first = 0;
    }
    if (use_hdv) {
        wb_fmt(&cfg, L"%ls\"FlexibleIov\":{\"%ls\":{\"EmulatorId\":\"%ls\",\"HostingModel\":"
                     L"\"External\"}}",
               first ? L"" : L",", inst, cls);
    }
    wb_add(&cfg, L"}}}");
    free(wappend);

    say("compute system %ls\n", id);
    say_path("create document: ", cfg.s, "\n");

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

    HANDLE reader = NULL, hreader = NULL;
    if (kernel) {
        reader = CreateThread(NULL, 0, com_reader, NULL, 0, NULL);
        if (hv_start(&vm_guid))
            hreader = CreateThread(NULL, 0, hv_reader, NULL, 0, NULL);
    }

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

    if (hcs.WaitExit) {
        /* Until the guest powers off (the linux init does) or the time is up. */
        PWSTR doc = NULL;
        say("waiting up to %d s for the VM to exit ...\n", seconds);
        hr = hcs.WaitExit(sys, (DWORD)seconds * 1000u, &doc);
        report("HcsWaitForComputeSystemExit", hr, doc);
        hr = S_OK;
    } else {
        say("running for %d s ...\n", seconds);
        Sleep((DWORD)seconds * 1000u);
    }

    op = hcs.CreateOperation(NULL, NULL);
    hcs_finish("HcsGetComputeSystemProperties", op, hcs.Props(sys, op, NULL));

stop:
    op = hcs.CreateOperation(NULL, NULL);
    hcs_finish("HcsTerminateComputeSystem", op, hcs.Terminate(sys, op, NULL));
    if (host)
        report("HdvTeardownDeviceHost", hcs.HdvTeardown(host), NULL);
    hcs.Close(sys);
    com_stop = 1;
    if (reader) {
        if (WaitForSingleObject(reader, 5000) != WAIT_OBJECT_0) {
            CancelSynchronousIo(reader);
            WaitForSingleObject(reader, 2000);
        }
        CloseHandle(reader);
    }
    if (hreader) {
        if (WaitForSingleObject(hreader, 3000) != WAIT_OBJECT_0) {
            closesocket(hv_listen); /* ends a pending accept */
            hv_listen = INVALID_SOCKET;
            WaitForSingleObject(hreader, 3000);
        }
        CloseHandle(hreader);
    }
    if (hv_conn != INVALID_SOCKET)
        closesocket(hv_conn);
    if (hv_listen != INVALID_SOCKET)
        closesocket(hv_listen);
out:
    if (kernel && grant) {
        report("HcsRevokeVmAccess(kernel)", hcs.Revoke(id, kernel), NULL);
        report("HcsRevokeVmAccess(initrd)", hcs.Revoke(id, initrd), NULL);
    }
    if (tmp_initrd && !DeleteFileW(tmp_initrd))
        say_path("could not delete ", tmp_initrd, "\n");
    say("hdv events: %ld\n", hdv_events);
    return FAILED(hr) ? 4 : 0;
}
