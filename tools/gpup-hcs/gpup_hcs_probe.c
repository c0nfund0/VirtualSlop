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
 *   vdi2vhd OUT.vhd TOP.vdi [PARENT.vdi ...]
 *                      a VDI (with its snapshot parents) to a new dynamic
 *                      VHD (vdi2vhd.c); the sources are only read. No VM,
 *                      no elevation needed.
 *   vmms-cert check|create|remove
 *                      the TLS certificate the VM worker's basic-session
 *                      RDP server needs (vmms_cert.c); create is a
 *                      persistent host change, only on request
 *   windows VHD        (step 5) boot a Windows disk: Hyper-V UEFI (no
 *                      BootThis: it falls back to \EFI\BOOT\BOOTX64.EFI),
 *                      VHD on synthetic SCSI, synthetic video, keyboard and
 *                      mouse, COM1 ("com1|" lines), the GPU added after
 *                      start, and an HvSocket service (port 50124) that
 *                      takes screenshots and text files from hvshot.exe in
 *                      the guest and writes them to --out. Runs until the
 *                      guest shuts down, --seconds pass, or "!stop" comes
 *                      through --com-in; then asks the guest to shut down
 *                      (60 s), then terminates.
 *   linux-vhd VHD      (option C, Linux guests) the same machine as windows
 *                      mode for an installed Linux disk (Ubuntu): UEFI with
 *                      Secure Boot off (shim falls back to \EFI\BOOT\
 *                      BOOTX64.EFI and its fbx64.efi; the reset that makes
 *                      is allowed), the VHD on synthetic SCSI (hv_storvsc),
 *                      synthetic video (hyperv_drm), keyboard and mouse,
 *                      COM1, the GPU added after start, and the "hv|" log
 *                      listener of linux mode (port 50123) besides hvshot's
 *                      port. Takes the windows mode options below except
 *                      --fast-view and --one-window; --secure-boot here
 *                      uses the Microsoft UEFI CA template (Ubuntu's shim
 *                      is signed by it).
 * Windows mode options:
 *   --gpu mirror|list  mirror (default): every GPU, as WSL does. list: only
 *                      the GPU partition adapter whose interface path
 *                      contains --gpu-match (default VEN_10DE, NVIDIA),
 *                      AssignmentMode "List" (step 5 run 1: accepted, but
 *                      the guest got no vGPU); Mirror if it is refused.
 *                      `service` lists the paths.
 *   --gpu-match TEXT   see --gpu
 *   --secure-boot      Secure Boot with the Microsoft Windows template
 *                      (linux-vhd: the Microsoft UEFI CA template)
 *   --uefi-console com1|default
 *                      the firmware's text console on COM1 (shim's
 *                      MokManager then talks on COM1) or on the screen
 *   --auto-mok         linux-vhd, with --uefi-console com1: answer shim's
 *                      MokManager on COM1 when the guest asks for it in
 *                      this run with its one-time password (6.8)
 *   --guest-state FILE the VM's guest state file (.vmgs: UEFI variables -
 *                      boot entries, Secure Boot keys, MokList - and the
 *                      vTPM), kept between runs; made empty
 *                      (HcsCreateEmptyGuestStateFile) when missing. Without
 *                      it every run starts with fresh, in-memory state.
 *   --runtime-state FILE
 *                      the VM's runtime state file (.vmrs), made empty
 *                      (HcsCreateEmptyRuntimeStateFile) when missing; NanaBox
 *                      and appsandbox pass one with a vTPM
 *   --tpm              a virtual TPM 2.0: SecuritySettings EnableTpm with
 *                      Isolation "GuestStateOnly", as NanaBox and appsandbox
 *                      send it (needs --guest-state; docs/GPUP_PLAN.md 6.11).
 *                      The state files are made owner-only before each
 *                      start (you, SYSTEM, the VM; 6.12); with --tpm a file
 *                      that cannot be is refused
 *   --sign-key NAME --sign-cert FILE.der
 *                      linux-vhd: sign the guest's kernel modules with the
 *                      host TPM key VirtualSlop-MOK-NAME (vmgs-mok
 *                      tpm-keygen; FILE its certificate): a type 3 "sign"
 *                      item with a SHA-256 digest gets the detached PKCS#7
 *                      the kernel expects (modsign.h). At most 512 per run.
 *                      Whoever is root in the guest can have any digest
 *                      signed; only this VM's MokList trusts the key
 *                      (docs/GPUP_PLAN.md 6.10)
 *   --cpus N           virtual processors (default 2)
 *   --res WxH          synthetic video resolution (default 1600x900)
 *   --out DIR          where screenshots/texts go (default .\hcs-w-out)
 *   --com-in FILE      lines appended to FILE (polled every 0.5 s) are sent
 *                      to COM1 (Windows' SAC, if EMS is on), CR-terminated;
 *                      a line "!stop" ends the run instead. Opt-in remote
 *                      driving: whoever can write FILE can type into SAC.
 *   --view             open the live window (gpup_hcs_view.exe next to this
 *                      program) once the VM runs; it measures what it shows
 *                      into --out\view-measure.txt. The environment variable
 *                      VSLOP_VIEW_FLAGS adds viewer options ("--events off")
 *   --fast-view        open gpup_hcs_fastview.exe once the VM runs: the window
 *                      for vslop-screen.exe's stream in the guest (HvSocket
 *                      port 50125, raw changed rectangles; step 5c), with
 *                      --out\fastview-measure.txt; VSLOP_FAST_FLAGS adds
 *                      its options ("--present gdi", "--automark 500")
 *   --one-window       with --view: one window (run 13): the fast view
 *                      starts the RDP viewer inside itself and shows it
 *                      until the fast stream is up (gpup_hcs_fastview
 *                      --rdp-pipe); implies --fast-view
 *   --in DIR           files at the top of DIR (plain names, at most 32
 *                      files, 32 MB each, 128 MB in all) are served to
 *                      the guest's "hvshot fetch" (gpup-logon.ps1 updates
 *                      C:\vslop-gpup from them at each boot)
 * The VM's synthetic video, keyboard and mouse are also served as an RDP
 * basic session on \\.\pipe\vslop-hcs-<VM id>.BasicSession, open only to
 * the user running this (VideoMonitor ConnectionOptions, AccessSids);
 * gpup_hcs_view.exe shows it (step 5b). If HCS refuses that, the VM is
 * created again without it.
 * The VM has the Shutdown and Heartbeat integration services; when the
 * guest's shutdown service does not answer, "hvshot shots" in the guest
 * asks the host every 3 s and shuts Windows down when told to.
 *
 * Safety: the only host changes are the compute system itself (created
 * with ShouldTerminateOnLastHandleClosed, so it ends when this process
 * ends, also on Ctrl+C or a crash), and in linux mode an ACE for the VM on
 * BZIMAGE and INITRD (HcsGrantVmAccess), removed at the end
 * (HcsRevokeVmAccess; --no-grant skips both), plus the temporary initrd
 * above; in windows mode the same ACE on the VHD, and files in --out. No
 * network, no settings. HCS needs an elevated prompt (or the Hyper-V Administrators
 * group); without it every call answers HCS_E_ACCESS_DENIED (0x8037011B).
 *
 * Facts used: Microsoft's public HCS/HDV documentation
 * (learn.microsoft.com/virtualization/api/hcs, MicrosoftDocs/
 * Virtualization-Documentation) and the JSON WSL sends (microsoft/WSL,
 * src/windows/common/hcs.cpp AddMirroredGpu, DeviceHostProxy.cpp
 * AddFlexibleIoDevice; MIT). Written fresh; no code copied.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -o build/gpup_hcs_probe.exe \
 *            tools/gpup-hcs/gpup_hcs_probe.c tools/gpup-hcs/vdi2vhd.c \
 *            tools/gpup-hcs/vmms_cert.c \
 *            -lole32 -ladvapi32 -lws2_32 -lsetupapi -lcrypt32 -lncrypt -lbcrypt -lshell32 -lgdi32 -luser32
 * computecore.dll and vmdevicehost.dll are loaded at run time, so the
 * build needs no Windows SDK.
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <setupapi.h>
int vmms_cert_check(void); /* vmms_cert.c */
int vmms_cert_create(void);
int vmms_cert_remove(void);
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "modsign.h"
#include "tpmkey.h"
#define VMGSPROT_ACL_ONLY /* the probe only makes the files owner-only */
#include "vmgsprot.h"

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
typedef HRESULT (WINAPI *pfnHcsShutDownComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
typedef HRESULT (WINAPI *pfnHcsPauseComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
typedef HRESULT (WINAPI *pfnHcsResumeComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
int vdi2vhd(const char *out, int nsrc, char **src); /* vdi2vhd.c */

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
    pfnHcsShutDownComputeSystem ShutDown;    /* optional */
    pfnHcsPauseComputeSystem Pause;          /* optional (run 18: the window's Machine menu) */
    pfnHcsResumeComputeSystem Resume;        /* optional */
    HRESULT (WINAPI *CreateGuestState)(PCWSTR); /* optional */
    HRESULT (WINAPI *CreateRuntimeState)(PCWSTR); /* optional */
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
    hcs.ShutDown = (pfnHcsShutDownComputeSystem)(void *)GetProcAddress(
        cc, "HcsShutDownComputeSystem");
    hcs.Pause = (pfnHcsPauseComputeSystem)(void *)GetProcAddress(cc, "HcsPauseComputeSystem");
    hcs.Resume = (pfnHcsResumeComputeSystem)(void *)GetProcAddress(cc, "HcsResumeComputeSystem");
    hcs.CreateGuestState = (HRESULT (WINAPI *)(PCWSTR))(void *)GetProcAddress(
        cc, "HcsCreateEmptyGuestStateFile");
    hcs.CreateRuntimeState = (HRESULT (WINAPI *)(PCWSTR))(void *)GetProcAddress(
        cc, "HcsCreateEmptyRuntimeStateFile");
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
static volatile LONG com_stop, stop_requested;
static HANDLE com_h = INVALID_HANDLE_VALUE; /* overlapped: read and written at once */

/* ---- automatic MokManager answers (docs/GPUP_PLAN.md 6.8) ----
 * With --auto-mok, after the guest's boot service asked for it in this run
 * (a "mok-request" item with its one-time password, shot_thread),
 * mok_thread answers shim's MokManager: it watches the live window's
 * picture for shim's MokManager (by its states) and sends the keys to COM1 (with
 * --uefi-console com1 the firmware's console is a serial terminal too).
 * Keys go to this VM's own COM1 only. */
static int auto_mok;
static volatile LONG mok_armed;
static char mok_pw[17];



static DWORD WINAPI com_reader(void *arg)
{
    (void)arg;
    liner l = {"com1", {0}, 0};
    char buf[4096];
    DWORD n, last = 0;
    HANDLE h = INVALID_HANDLE_VALUE;
    while (!com_stop) {
        h = CreateFileW(com_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, NULL);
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
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    com_h = h;
    say("[com1] connected\n");
    while (!com_stop && ev) {
        OVERLAPPED o = {0};
        o.hEvent = ev;
        if (!ReadFile(h, buf, sizeof buf, NULL, &o) && GetLastError() != ERROR_IO_PENDING)
            break;
        if (!GetOverlappedResult(h, &o, &n, TRUE) || !n)
            break;
        liner_add(&l, buf, n);
    }
    if (l.len)
        liner_flush(&l);
    com_h = INVALID_HANDLE_VALUE;
    CloseHandle(h);
    if (ev)
        CloseHandle(ev);
    say("[com1] closed\n");
    return 0;
}

static void com_send(const char *p, DWORD n)
{
    HANDLE h = com_h, ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    OVERLAPPED o = {0};
    DWORD put = 0;
    if (h == INVALID_HANDLE_VALUE || !ev) {
        say("[com-in] COM1 not connected, %lu bytes dropped\n", n);
    } else {
        o.hEvent = ev;
        if ((WriteFile(h, p, n, NULL, &o) || GetLastError() == ERROR_IO_PENDING) &&
            GetOverlappedResult(h, &o, &put, TRUE))
            say("[com-in] sent %lu bytes\n", put);
        else
            say("[com-in] write failed: %lu\n", GetLastError());
    }
    if (ev)
        CloseHandle(ev);
}

/* The live window's picture, for MokManager's screens (run u4: Hyper-V's
 * UEFI draws shim's MokManager on the video only, COM1 gets just the
 * terminal reset). The view window's client area is grabbed (PrintWindow,
 * else a copy from the screen) and boiled down to a 160x90 map of each
 * block's brightest channel (thin text survives it) and, inside the
 * remote picture (the window's background colour around it left out),
 * the share of black and of bright pixels in 1/10000. The last grab is
 * kept for mok_keep. 0 when there is no window. */
#define MOK_BW 160
#define MOK_BH 90
typedef struct {
    int black, bright, uniform;
    unsigned char blk[MOK_BW * MOK_BH];
} mok_pic;
enum { MOK_OTHER, MOK_BLANK, MOK_TEXT };
static const char *const mok_cls_name[] = {"picture", "blank", "text-on-black"};
static unsigned char *mok_last;
static int mok_lw, mok_lh, mok_kept;
static HANDLE viewer_proc;
static BOOL CALLBACK mok_find_win(HWND w, LPARAM lp)
{
    HWND *best = (HWND *)lp;
    DWORD pid = 0;
    RECT r;
    GetWindowThreadProcessId(w, &pid);
    if (pid == (DWORD)(ULONG_PTR)best[1] && IsWindowVisible(w) && GetClientRect(w, &r) &&
        r.right > 200 && r.bottom > 150)
        best[0] = w;
    return TRUE;
}

static int write_out(const wchar_t *name, const void *p, DWORD n);

static int mok_max3(const unsigned char *q)
{
    int m = q[0] > q[1] ? q[0] : q[1];
    return q[2] > m ? q[2] : m;
}

static int mok_frame(mok_pic *p)
{
    HWND found[2] = {NULL, (HWND)(ULONG_PTR)(viewer_proc ? GetProcessId(viewer_proc) : 0)};
    RECT r;
    int ok = 0;
    if (!found[1])
        return 0;
    EnumWindows(mok_find_win, (LPARAM)found);
    if (!found[0] || !GetClientRect(found[0], &r))
        return 0;
    int w = r.right, h = r.bottom;
    if ((size_t)w * h > 8192u * 8192u)
        return 0;
    HDC wdc = GetDC(found[0]), mdc = CreateCompatibleDC(wdc);
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0}};
    unsigned char *px = NULL;
    HBITMAP bm = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    if (bm && mdc && px) {
        HGDIOBJ old = SelectObject(mdc, bm);
        if (!PrintWindow(found[0], mdc, 1 | 2)) /* client only, full content */
            BitBlt(mdc, 0, 0, w, h, wdc, 0, 0, SRCCOPY);
        GdiFlush();
        /* the window's own background around a smaller remote picture
         * (the firmware's 1024x768 in run u4 v3) has the corner's colour */
        const unsigned char *c = px;
        int bx0 = w, by0 = h, bx1 = -1, by1 = -1;
        memset(p->blk, 0, sizeof p->blk);
        for (int y = 0; y < h; y++) {
            const unsigned char *row = px + (size_t)y * w * 4;
            unsigned char *br = p->blk + (y * MOK_BH / h) * MOK_BW;
            for (int x = 0; x < w; x++) {
                const unsigned char *q = row + x * 4;
                unsigned char *b = br + x * MOK_BW / w;
                int m = mok_max3(q);
                if (m > *b)
                    *b = (unsigned char)m;
                if (abs(q[0] - c[0]) > 6 || abs(q[1] - c[1]) > 6 || abs(q[2] - c[2]) > 6) {
                    if (x < bx0) bx0 = x;
                    if (x > bx1) bx1 = x;
                    if (y < by0) by0 = y;
                    if (y > by1) by1 = y;
                }
            }
        }
        p->uniform = bx1 < 0;
        if (mok_max3(c) <= 12 || bx1 < 0) { /* black corner, or one colour: all of it */
            bx0 = by0 = 0;
            bx1 = w - 1;
            by1 = h - 1;
        }
        long long nm = 0, nk = 0, nb = 0;
        for (int y = by0; y <= by1; y++)
            for (int x = bx0; x <= bx1; x++) {
                int m = mok_max3(px + ((size_t)y * w + x) * 4);
                nm++;
                if (m <= 12)
                    nk++;
                else if (m >= 140)
                    nb++;
            }
        p->black = (int)(nk * 10000 / nm);
        p->bright = (int)(nb * 10000 / nm);
        SelectObject(mdc, old);
        if (mok_lw != w || mok_lh != h) {
            free(mok_last);
            mok_last = malloc((size_t)w * h * 4);
            mok_lw = mok_last ? w : 0;
            mok_lh = mok_last ? h : 0;
        }
        if (mok_last)
            memcpy(mok_last, px, (size_t)w * h * 4);
        ok = 1;
    }
    if (bm)
        DeleteObject(bm);
    if (mdc)
        DeleteDC(mdc);
    ReleaseDC(found[0], wdc);
    return ok;
}

/* the last grab to --out as mok-NNN-TAG.bmp (24 bit; HALF: half size),
 * at most 150 pictures in a run */
static void mok_keep(const char *tag, int half)
{
    if (!mok_last || mok_kept >= 150)
        return;
    int s = half ? 2 : 1, w = mok_lw / s, h = mok_lh / s, stride = (w * 3 + 3) & ~3;
    DWORD img = (DWORD)stride * (DWORD)h;
    BITMAPFILEHEADER fh = {0x4d42, 0, 0, 0, sizeof fh + sizeof(BITMAPINFOHEADER)};
    BITMAPINFOHEADER ih = {sizeof ih, w, -h, 1, 24, BI_RGB, 0, 0, 0, 0, 0};
    unsigned char *f = calloc(1, fh.bfOffBits + img);
    wchar_t name[48];
    if (!f)
        return;
    fh.bfSize = fh.bfOffBits + img;
    memcpy(f, &fh, sizeof fh);
    memcpy(f + sizeof fh, &ih, sizeof ih);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            memcpy(f + fh.bfOffBits + (size_t)y * stride + (size_t)x * 3,
                   mok_last + ((size_t)y * s * mok_lw + (size_t)x * s) * 4, 3);
    _snwprintf(name, 47, L"mok-%03d-%hs.bmp", ++mok_kept, tag);
    name[47] = 0;
    write_out(name, f, fh.bfSize);
    free(f);
}

static int mok_class(const mok_pic *p)
{
    if (p->black >= 9900 && p->bright < 20)
        return MOK_BLANK;
    if (p->black >= 3000 && p->bright >= 20) /* light pixels on black: text, or a box on black */
        return MOK_TEXT;
    return MOK_OTHER;
}

/* blocks whose brightest channel moved by more than 60 (a countdown
 * digit changing moves a couple) */
static int mok_changed(const mok_pic *a, const mok_pic *b)
{
    int n = 0;
    for (int i = 0; i < MOK_BW * MOK_BH; i++)
        if (abs(a->blk[i] - b->blk[i]) > 60)
            n++;
    return n;
}

static void mok_say(ULONGLONG t, const char *what, const mok_pic *p, int d)
{
    say("[mok] %3llu.%01llu s %-13s black %d.%02d%% bright %d.%02d%% changed %d %s\n",
        (unsigned long long)(t / 1000), (unsigned long long)(t % 1000 / 100),
        mok_cls_name[mok_class(p)], p->black / 100, p->black % 100, p->bright / 100,
        p->bright % 100, d, what);
}

/* The answers, after the guest's request. MokManager is found by the
 * picture's states, not by a colour (run u4 v3: on Hyper-V's video it is
 * light text on black): the desktop goes (the guest restarts: blank, or a
 * text-on-black firmware logo), then text on black that changes by
 * itself (shim's 10 s countdown ticking), or stays 5 s, is shim's "Press
 * any key". A space then; the menu is the text changing and then holding
 * still 2 s (the countdown would move every second); again every 5 s, 4
 * times. Then Enroll MOK, Continue, Yes, the password, Reboot, each only
 * once the picture changed after the previous keys. A BMP at every state
 * change and every second from the restart on (half size). The keys go
 * to COM1 (VT100: ESC [ B Down, CR Enter): whether Hyper-V's UEFI reads
 * its console input from there is what these runs show. */
static DWORD WINAPI mok_thread(void *arg)
{
    (void)arg;
    static const char *keys[] = {"\x1b[B\r", "\x1b[B\r", "\x1b[B\r", "pw", "\r"};
    static const char *what[] = {"Enroll MOK", "Continue", "Yes", "the password", "Reboot"};
    static mok_pic cur, prev, last_text, at_key;
    say("[mok] watching the live window for shim's MokManager (up to 3 minutes)\n");
    ULONGLONG t0 = GetTickCount64(), t = 0, t_save = 0, t_first_text = 0, t_key = 0, t_change = 0;
    int phase = 0, pcls = -1, frames = 0, tries = 0, moved = 0, have_prev = 0, menu = 0;
    while (!com_stop && !menu && (t = GetTickCount64() - t0) < 180000) {
        Sleep(250);
        if (!mok_frame(&cur))
            continue;
        frames++;
        int cls = mok_class(&cur), d = have_prev ? mok_changed(&prev, &cur) : 0;
        if (cls != pcls) {
            char tag[24];
            snprintf(tag, sizeof tag, "%s", cur.uniform ? "one-colour" : mok_cls_name[cls]);
            mok_say(t, "(new state)", &cur, d);
            mok_keep(tag, 0);
            pcls = cls;
            t_save = t;
        } else if (t - t_save >= (phase ? 1000u : 10000u)) {
            mok_say(t, "", &cur, d);
            mok_keep(phase ? "t" : "watch", 1);
            t_save = t;
        }
        if (d >= 2)
            t_change = t;
        if (phase == 0 && (cls != MOK_OTHER || cur.uniform)) {
            say("[mok] the desktop went: the guest restarts\n");
            phase = 1;
        }
        if (phase == 1) {
            int go = 0;
            if (cls != MOK_TEXT) {
                if (t_first_text)
                    say("[mok] the text on black went without a key\n");
                t_first_text = 0;
            } else if (!t_first_text) {
                t_first_text = t;
                last_text = cur;
            } else if (mok_changed(&last_text, &cur) >= 2) {
                go = 1; /* changed by itself: the countdown */
            } else if (t - t_first_text >= 5000) {
                go = 2;
            }
            if (go) {
                mok_keep("countdown", 0);
                com_send(" ", 1);
                say("[mok] %s: key sent\n", go == 1 ? "text on black changing by itself (countdown)"
                                                    : "text on black for 5 s");
                phase = 2;
                t_key = t;
                at_key = cur;
                moved = 0;
            }
        } else if (phase == 2) {
            if (mok_changed(&at_key, &cur) >= 2)
                moved = 1;
            if (moved && cls == MOK_TEXT && t - t_change >= 2000 && t - t_key >= 2000) {
                menu = 1;
            } else if (t - t_key >= 5000) {
                if (tries == 4 || cls != MOK_TEXT) {
                    if (cls != MOK_TEXT)
                        say("[mok] the text on black went after the key: booted on?\n");
                    break;
                }
                com_send(" ", 1);
                say("[mok] no menu (still changing, or unchanged): key sent again\n");
                t_key = t;
                at_key = cur;
                moved = 0;
                tries++;
            }
        }
        prev = cur;
        have_prev = 1;
    }
    mok_keep(menu ? "menu" : "end", 0);
    if (!menu) {
        say("[mok] MokManager's menu was not seen (%d frames, %s, %d retries): stopped; "
            "mok-*.bmp in --out\n", frames, phase == 2 ? "key sent" : phase ? "no countdown seen" : "no restart seen",
            tries);
        SecureZeroMemory(mok_pw, sizeof mok_pw);
        return 0;
    }
    say("[mok] MokManager's menu holds still after the key: typing the answers\n");
    Sleep(1000);
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        char shot[24];
        if (!mok_frame(&prev))
            break;
        if (!strcmp(keys[i], "pw")) {
            char tx[20];
            int n = snprintf(tx, sizeof tx, "%s\r", mok_pw);
            for (int k = 0; k < n; k++) {
                com_send(tx + k, 1);
                Sleep(80);
            }
            SecureZeroMemory(tx, sizeof tx);
        } else {
            com_send(keys[i], (DWORD)strlen(keys[i]));
        }
        int changed = 0;
        for (int k = 0; k < 30 && !changed; k++) {
            Sleep(200);
            changed = mok_frame(&cur) && mok_changed(&prev, &cur) >= 2;
        }
        Sleep(800);
        mok_frame(&cur);
        snprintf(shot, sizeof shot, "step-%u", i + 1);
        mok_keep(shot, 0);
        say("[mok] step %u (%s): keys sent, the screen %s\n", i + 1, what[i],
            changed ? "changed" : "did NOT change");
        if (!changed && i + 1 < sizeof keys / sizeof keys[0]) {
            say("[mok] stopped\n");
            break;
        }
    }
    SecureZeroMemory(mok_pw, sizeof mok_pw);
    return 0;
}

/* --com-in FILE: what is appended to FILE goes to COM1, line by line, each
 * ended with CR (SAC's Enter). "!stop" ends the run. At most 1 MB in all. */
static wchar_t *com_in_path;
static DWORD WINAPI com_in_thread(void *arg)
{
    (void)arg;
    LONGLONG done = -1, total = 0;
    char line[1024];
    size_t len = 0;
    while (!com_stop && total < (1 << 20)) {
        Sleep(500);
        HANDLE f = CreateFileW(com_in_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE)
            continue;
        LARGE_INTEGER sz;
        if (GetFileSizeEx(f, &sz)) {
            if (done < 0 || sz.QuadPart < done)
                done = sz.QuadPart; /* start at the end; a truncated file starts over */
            LARGE_INTEGER at;
            at.QuadPart = done;
            char buf[4096];
            DWORD n = 0;
            if (sz.QuadPart > done && SetFilePointerEx(f, at, NULL, FILE_BEGIN) &&
                ReadFile(f, buf, sizeof buf, &n, NULL) && n) {
                done += n;
                total += n;
                for (DWORD i = 0; i < n; i++) {
                    if (buf[i] == '\n' || len == sizeof line - 1) {
                        line[len] = 0;
                        if (!strcmp(line, "!stop")) {
                            say("[com-in] !stop\n");
                            InterlockedExchange(&stop_requested, 1);
                        } else {
                            line[len++] = '\r';
                            com_send(line, (DWORD)len);
                        }
                        len = 0;
                    } else if (buf[i] != '\r') {
                        line[len++] = buf[i];
                    }
                }
            }
        }
        CloseHandle(f);
    }
    return 0;
}

/* The guest's init also sends everything to the host over an HvSocket
 * (AF_VSOCK in Linux, port HVSOCK_PORT on CID 2). Hyper-V maps a vsock port
 * to the service id <port>-facb-11e6-bd58-64006a7986d3. The listener binds
 * to this VM's id; the VM's document allows SYSTEM and Administrators to
 * bind (Devices.HvSocket, as WSL's DefaultBindSecurityDescriptor). */
#define HVSOCK_PORT 50123u
#define SHOT_PORT 50124u
#define FAST_PORT 50125u /* fastview_proto.h FV_PORT */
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

/* 00000000-facb-11e6-bd58-64006a7986d3 with Data1 = the port */
static GUID port_guid(unsigned port)
{
    GUID g;
    static const unsigned char d4[8] = {0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3};
    g.Data1 = port;
    g.Data2 = 0xfacb;
    g.Data3 = 0x11e6;
    memcpy(g.Data4, d4, 8);
    return g;
}

static SOCKET hv_listen_on(const GUID *vm, unsigned port)
{
    WSADATA wd;
    SOCKADDR_HV_ a;
    if (WSAStartup(MAKEWORD(2, 2), &wd))
        return INVALID_SOCKET;
    /* VSLOP_HV_TCP=PORT (tests under Wine, which has no AF_HYPERV): a TCP
     * listener on 127.0.0.1:PORT instead; hvshot.exe honours the same. */
    const char *tcp = getenv("VSLOP_HV_TCP");
    if (tcp && port == SHOT_PORT) {
        struct sockaddr_in in;
        SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        memset(&in, 0, sizeof in);
        in.sin_family = AF_INET;
        in.sin_port = htons((u_short)atoi(tcp));
        in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (t == INVALID_SOCKET || bind(t, (struct sockaddr *)&in, sizeof in) || listen(t, 4)) {
            say("[hvsock] test TCP listener failed: %d\n", WSAGetLastError());
            return INVALID_SOCKET;
        }
        say("[hvsock] TEST: TCP 127.0.0.1:%s instead of port %u\n", tcp, port);
        return t;
    }
    SOCKET s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) {
        say("[hvsock] socket failed: %d\n", WSAGetLastError());
        return s;
    }
    memset(&a, 0, sizeof a);
    a.Family = AF_HYPERV;
    a.VmId = *vm;
    a.ServiceId = port_guid(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 4)) {
        say("[hvsock] bind/listen on port %u failed: %d\n", port, WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    say("[hvsock] listening on port %u\n", port);
    return s;
}

static int hv_start(const GUID *vm)
{
    hv_listen = hv_listen_on(vm, HVSOCK_PORT);
    return hv_listen != INVALID_SOCKET;
}

/* ---- windows mode: screenshots and texts from hvshot.exe in the guest ----
 * One item per connection: "VSH1", u32 type (1 text, 2 PNG), u32 name
 * length (<= 64), u32 data length (<= 32 MB), the name, the data (all
 * little-endian). The host picks the file names; the guest's name is only
 * a label (letters, digits, '.', '-', '_' kept). Bounded: 5000 items,
 * 2 GB in all, 30 s without data ends a connection. */
static volatile LONG guest_shutdown; /* tell hvshot to shut the guest down */
static wchar_t *in_dir;
#define SHOT_MAX_ITEM (32u << 20)
static SOCKET shot_listen = INVALID_SOCKET;
static wchar_t out_dir[MAX_PATH];

static int recv_all(SOCKET s, void *p, int n)
{
    char *c = p;
    while (n > 0) {
        int r = recv(s, c, n, 0);
        if (r <= 0)
            return 0;
        c += r;
        n -= r;
    }
    return 1;
}

static int write_out(const wchar_t *name, const void *p, DWORD n)
{
    wchar_t path[MAX_PATH * 2];
    DWORD put = 0;
    _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\%ls", out_dir, name);
    path[MAX_PATH * 2 - 1] = 0;
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    int ok = WriteFile(f, p, n, &put, NULL) && put == n;
    CloseHandle(f);
    return ok;
}

static int send_all(SOCKET s, const void *p, int n)
{
    const char *c = p;
    while (n > 0) {
        int r = send(s, c, n, 0);
        if (r <= 0)
            return 0;
        c += r;
        n -= r;
    }
    return 1;
}

static void put32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static int send_entry(SOCKET c, const char *name, const void *data, unsigned n)
{
    unsigned char h[8];
    unsigned nl = (unsigned)strlen(name);
    put32(h, nl);
    put32(h + 4, n);
    return send_all(c, h, 8) && send_all(c, name, (int)nl) && (!n || send_all(c, data, (int)n));
}

static int plain_name(const char *n)
{
    size_t l = strlen(n);
    if (!l || l > 64 || n[0] == '.')
        return 0;
    for (size_t i = 0; i < l; i++)
        if (!((n[i] >= 'a' && n[i] <= 'z') || (n[i] >= 'A' && n[i] <= 'Z') ||
              (n[i] >= '0' && n[i] <= '9') || n[i] == '.' || n[i] == '-' || n[i] == '_'))
            return 0;
    return 1;
}

/* A type 3 item asks for something: "cmd" (answer: "shutdown" or empty)
 * or "files" (the files of --in). Answer: "VSR1", u32 count, then per
 * entry u32 name length, u32 data length, name, data. */
static void answer(SOCKET c, const char *what, char *buf)
{
    unsigned char h[8];
    memcpy(h, "VSR1", 4);
    if (!strcmp(what, "cmd")) {
        const char *t = guest_shutdown ? "shutdown" : "";
        put32(h + 4, 1);
        if (send_all(c, h, 8))
            send_entry(c, "cmd", t, (unsigned)strlen(t));
        if (guest_shutdown)
            say("[in] told the guest to shut down\n");
        return;
    }
    char names[32][65];
    unsigned sizes[32], n = 0;
    unsigned long long total = 0;
    if (!strcmp(what, "files") && in_dir) {
        wchar_t pat[MAX_PATH + 4];
        WIN32_FIND_DATAW fd;
        _snwprintf(pat, MAX_PATH + 3, L"%ls\\*", in_dir);
        pat[MAX_PATH + 3] = 0;
        HANDLE fh = FindFirstFileW(pat, &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                char n8[MAX_PATH * 3];
                if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
                    continue;
                if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, n8, sizeof n8, NULL, NULL) ||
                    !plain_name(n8) || fd.nFileSizeHigh || fd.nFileSizeLow > SHOT_MAX_ITEM ||
                    total + fd.nFileSizeLow > (128u << 20))
                    continue;
                strcpy(names[n], n8);
                sizes[n++] = fd.nFileSizeLow;
                total += fd.nFileSizeLow;
            } while (n < 32 && FindNextFileW(fh, &fd));
            FindClose(fh);
        }
    }
    unsigned sent = 0;
    put32(h + 4, n);
    if (!send_all(c, h, 8))
        return;
    for (unsigned i = 0; i < n; i++) {
        wchar_t w[80], path[MAX_PATH * 2];
        DWORD got = 0;
        MultiByteToWideChar(CP_UTF8, 0, names[i], -1, w, 80);
        _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\%ls", in_dir, w);
        path[MAX_PATH * 2 - 1] = 0;
        HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        int ok = f != INVALID_HANDLE_VALUE && ReadFile(f, buf, sizes[i], &got, NULL) && got == sizes[i];
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        if (!ok)
            got = 0; /* sent as an empty file; the guest skips empty files */
        if (!send_entry(c, names[i], buf, got))
            break;
        sent += got ? 1 : 0;
    }
    say("[in] served %u file(s) to the guest\n", sent);
}

/* ---- module signing for the guest (docs/GPUP_PLAN.md 6.10) ----
 * A type 3 item "sign" whose data is a SHA-256 digest (32 bytes) gets
 * "VSR1", 1, and either "pkcs7" (the detached PKCS#7 for the module
 * signature, modsign.h) or "error" (a short reason). The key never leaves
 * the TPM; the guest only ever sees signatures and the public cert. */
#define SIGN_MAX 512
static wchar_t *widen(const char *s);
static wchar_t *full_path(const char *s);
static NCRYPT_PROV_HANDLE sign_prov;
static NCRYPT_KEY_HANDLE sign_key;
static unsigned char *sign_cert;
static DWORD sign_cert_n;
static unsigned sign_count;

/* the state files owner-only before each start (vmgsprot.h, 6.12): with a
 * vTPM the .vmgs holds its secrets in the clear, so a file that cannot be
 * made owner-only stops the run; without one it is only reported */
static int protect_state(const wchar_t *path, int tpm)
{
    int r = prot_acl(path, 1, 0);
    if (r == 1)
        say_path("[protect] made owner-only: ", path, "\n");
    if (r >= 0)
        return 1;
    say_path("[protect] cannot make owner-only: ", path, tpm ? " (refused: --tpm)\n" : "\n");
    return !tpm;
}

static int sign_setup(const char *name, const char *cert_path)
{
    wchar_t *wn = widen(name), *wc = full_path(cert_path);
    SECURITY_STATUS st;
    HANDLE f = CreateFileW(wc, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &sz) || sz.QuadPart < 64 ||
        sz.QuadPart > 65536 || !(sign_cert = malloc((size_t)sz.QuadPart)) ||
        !ReadFile(f, sign_cert, (DWORD)sz.QuadPart, &sign_cert_n, NULL) ||
        sign_cert_n != (DWORD)sz.QuadPart) {
        say("[sign] cannot read the certificate %s\n", cert_path);
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        return 0;
    }
    CloseHandle(f);
    if (!tpmkey_open(wn, &sign_prov, &sign_key, &st)) {
        say("[sign] cannot open the TPM key for %s: 0x%08lx\n", name, (unsigned long)st);
        return 0;
    }
    if (!tpmkey_matches_cert(sign_key, sign_cert, sign_cert_n)) {
        say("[sign] %s is not the certificate of that key\n", cert_path);
        return 0;
    }
    const unsigned char *iss, *ser;
    size_t iss_n, ser_n;
    if (!modsign_cert_ids(sign_cert, sign_cert_n, &iss, &iss_n, &ser, &ser_n)) {
        say("[sign] cannot read issuer and serial from %s\n", cert_path);
        return 0;
    }
    say("[sign] guest modules are signed with the TPM key VirtualSlop-MOK-%s\n", name);
    return 1;
}

static void sign_answer(SOCKET c, const unsigned char *d, unsigned dl)
{
    static BYTE p7[MODSIGN_MAX_OUT];
    BYTE sig[MODSIGN_MAX_SIG];
    DWORD sn = 0;
    size_t pn = 0;
    unsigned char h[8];
    const char *why = NULL;
    SECURITY_STATUS st = 0;
    if (!sign_key)
        why = "no signing key in this run";
    else if (dl != MODSIGN_SHA256_LEN)
        why = "not a SHA-256 digest";
    else if (sign_count >= SIGN_MAX)
        why = "too many signatures in this run";
    else if ((st = tpmkey_sign_sha256(sign_key, d, sig, sizeof sig, &sn)) != ERROR_SUCCESS)
        why = "the TPM did not sign";
    else if (!(pn = modsign_pkcs7(sign_cert, sign_cert_n, sig, sn, p7, sizeof p7)))
        why = "cannot lay out the PKCS#7";
    memcpy(h, "VSR1", 4);
    put32(h + 4, 1);
    if (send_all(c, h, 8)) {
        if (why)
            send_entry(c, "error", why, (unsigned)strlen(why));
        else
            send_entry(c, "pkcs7", p7, (unsigned)pn);
    }
    if (why) {
        say("[sign] refused: %s (0x%08lx)\n", why, (unsigned long)st);
    } else {
        sign_count++;
        say("[sign] #%u: digest %02x%02x%02x%02x... signed (%u-byte PKCS#7)\n", sign_count, d[0],
            d[1], d[2], d[3], (unsigned)pn);
    }
}

static DWORD WINAPI shot_thread(void *arg)
{
    (void)arg;
    unsigned items = 0, shots = 0;
    unsigned long long bytes = 0;
    char *data = malloc(SHOT_MAX_ITEM);
    if (!data)
        return 0;
    while (items < 5000 && bytes < (2ull << 30)) {
        SOCKET c = accept(shot_listen, NULL, NULL);
        if (c == INVALID_SOCKET)
            break;
        DWORD tmo = 30000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
        unsigned char h[16];
        char name[65] = "";
        if (!recv_all(c, h, 16) || memcmp(h, "VSH1", 4)) {
            say("[shot] bad header\n");
            closesocket(c);
            continue;
        }
        unsigned type = h[4] | h[5] << 8 | h[6] << 16 | (unsigned)h[7] << 24;
        unsigned nl = h[8] | h[9] << 8 | h[10] << 16 | (unsigned)h[11] << 24;
        unsigned dl = h[12] | h[13] << 8 | h[14] << 16 | (unsigned)h[15] << 24;
        if ((type < 1 || type > 3) || nl > 64 || dl > SHOT_MAX_ITEM ||
            !recv_all(c, name, (int)nl) || (dl && !recv_all(c, data, (int)dl))) {
            say("[shot] bad item (type %u, name %u, data %u)\n", type, nl, dl);
            closesocket(c);
            continue;
        }
        name[nl] = 0;
        if (type == 1 && !strcmp(name, "mok-request")) {
            /* the guest's one-time MokManager password: 8..16 of [a-z0-9] */
            int ok = auto_mok && dl >= 8 && dl <= 16 && !mok_armed;
            for (unsigned k = 0; ok && k < dl; k++)
                ok = (data[k] >= 'a' && data[k] <= 'z') || (data[k] >= '0' && data[k] <= '9');
            closesocket(c);
            if (!ok) {
                say("[mok] request refused (%s)\n",
                    !auto_mok ? "no --auto-mok" : mok_armed ? "one per run" : "bad password");
                continue;
            }
            memcpy(mok_pw, data, dl);
            mok_pw[dl] = 0;
            SecureZeroMemory(data, dl);
            InterlockedExchange(&mok_armed, 1);
            HANDLE t = CreateThread(NULL, 0, mok_thread, NULL, 0, NULL);
            if (t)
                CloseHandle(t);
            say("[mok] request from the guest: MokManager will be answered on COM1\n");
            continue;
        }
        if (type == 3 && !strcmp(name, "sign")) {
            sign_answer(c, (const unsigned char *)data, dl);
            shutdown(c, SD_SEND);
            closesocket(c);
            continue;
        }
        if (type == 3) {
            answer(c, name, data);
            shutdown(c, SD_SEND);
            closesocket(c);
            continue;
        }
        closesocket(c);
        for (unsigned i = 0; i < nl; i++)
            if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= 'A' && name[i] <= 'Z') ||
                  (name[i] >= '0' && name[i] <= '9') || name[i] == '.' || name[i] == '-' ||
                  name[i] == '_'))
                name[i] = '_';
        items++;
        bytes += dl;
        wchar_t fn[128];
        if (type == 2) {
            shots++;
            _snwprintf(fn, 127, L"shot-%04u.png", shots);
            fn[127] = 0;
            int ok = write_out(fn, data, dl) && write_out(L"latest.png", data, dl);
            say("[shot] %ls (%u bytes)%s\n", fn, dl, ok ? "" : " NOT WRITTEN");
        } else {
            _snwprintf(fn, 127, L"text-%04u-%hs.txt", items, name);
            fn[127] = 0;
            int ok = write_out(fn, data, dl);
            say("[shot] %ls (%u bytes)%s\n", fn, dl, ok ? "" : " NOT WRITTEN");
            liner l = {"g", {0}, 0};
            unsigned lines = 0;
            for (unsigned i = 0; i < dl && lines < 300; i++) {
                if (data[i] == '\n')
                    lines++;
                liner_add(&l, data + i, 1);
            }
            if (l.len)
                liner_flush(&l);
        }
    }
    free(data);
    return 0;
}

/* ---- GPU partition adapters (the interface HCS's "List" mode names) ---- */
static const GUID GPU_PARTITION_IFACE = {0x064092b3, 0x625e, 0x43bf,
                                         {0x9e, 0xb5, 0xdc, 0x84, 0x58, 0x97, 0xdd, 0x59}};

/* Prints them; returns the first whose path contains match (or NULL). */
static wchar_t *gpu_partition_paths(const wchar_t *match)
{
    wchar_t *found = NULL;
    HDEVINFO set = SetupDiGetClassDevsW(&GPU_PARTITION_IFACE, NULL, NULL,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) {
        say("GPU partition adapters: cannot list (%lu)\n", GetLastError());
        return NULL;
    }
    SP_DEVICE_INTERFACE_DATA ifd;
    memset(&ifd, 0, sizeof ifd);
    ifd.cbSize = sizeof ifd;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &GPU_PARTITION_IFACE, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, NULL, 0, &need, NULL);
        if (!need || need > 65536)
            continue;
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *d = calloc(1, need);
        SP_DEVINFO_DATA dev;
        memset(&dev, 0, sizeof dev);
        dev.cbSize = sizeof dev;
        if (!d)
            break;
        d->cbSize = sizeof *d;
        if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, d, need, NULL, &dev)) {
            wchar_t desc[256] = L"?";
            SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, NULL, (BYTE *)desc,
                                              sizeof desc - sizeof(wchar_t), NULL);
            say("GPU partition adapter %lu: %ls\n  %ls\n", i, desc, d->DevicePath);
            wchar_t up[1024];
            wcsncpy(up, d->DevicePath, 1023);
            up[1023] = 0;
            _wcsupr(up);
            if (!found && match && wcsstr(up, match))
                found = _wcsdup(d->DevicePath);
        }
        free(d);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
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

/* This user's SID as text (LocalFree it), for AccessSids. An elevated
 * prompt has the same user SID as the desktop session. */
static wchar_t *current_user_sid(void)
{
    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return NULL;
    BYTE buf[256];
    DWORD n = 0;
    wchar_t *s = NULL;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof buf, &n))
        ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, &s);
    CloseHandle(tok);
    return s;
}

/* extra options from an environment variable (e.g. VSLOP_VIEW_FLAGS=
 * "--events off"): letters, digits, spaces and dashes only */
static void add_env_flags(wchar_t *cmd, size_t cap, const wchar_t *var, const char *what)
{
    wchar_t extra[128];
    DWORD en = GetEnvironmentVariableW(var, extra, 128);
    if (en == 0 || en >= 128)
        return;
    int ok = 1;
    for (DWORD k = 0; k < en; k++)
        if (!iswalnum(extra[k]) && extra[k] != L' ' && extra[k] != L'-')
            ok = 0;
    size_t used = wcslen(cmd);
    if (ok && used + en + 2 < cap) {
        cmd[used] = L' ';
        wcscpy(cmd + used + 1, extra);
        say("%s options: %ls\n", what, extra);
    } else if (!ok) {
        say("%ls ignored (only letters, digits, spaces, dashes)\n", var);
    }
}

/* gpup_hcs_fastview.exe from this program's folder: the window for
 * vslop-screen.exe's stream (HvSocket port 50125, step 5c) */
/* run 18: the window's Machine menu. The window (gpup_hcs_fastview
 * --machine-pipe) sends one line per connection on
 * \\.\pipe\vslop-hcs-<id>.machine: pause, resume, shutdown (the power
 * button) or poweroff; the answer is "ok" or "error 0x...". Local clients
 * only; the pipe's default security (this elevated process, SYSTEM and
 * administrators). Reset has no HCS call: the window greys it.
 * Run 19: "keys ...", "type ..." and "shot PATH" go on to the live
 * window (gpup_hcs_view's \\.\pipe\vslop-hcs-<id>.view, see there):
 * key presses through the RDP control (also the firmware's screens) and
 * the view's picture as a BMP. Up to 1 KB a line. */
static wchar_t machine_pipe[96];
static void machine_forward(const char *line, char *ans, size_t n)
{
    wchar_t vp[96];
    wcsncpy(vp, machine_pipe, 95);
    vp[95] = 0;
    wchar_t *dot = wcsstr(vp, L".machine");
    if (dot)
        wcscpy(dot, L".view");
    HANDLE p = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 3 && p == INVALID_HANDLE_VALUE; i++) {
        p = CreateFileW(vp, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (p == INVALID_HANDLE_VALUE && !WaitNamedPipeW(vp, 2000))
            break;
    }
    if (p == INVALID_HANDLE_VALUE) {
        snprintf(ans, n, "error no live window (%lu)", (unsigned long)GetLastError());
        return;
    }
    DWORD mode = PIPE_READMODE_MESSAGE, w = 0;
    SetNamedPipeHandleState(p, &mode, NULL, NULL);
    if (WriteFile(p, line, (DWORD)strlen(line), &w, NULL) && ReadFile(p, ans, (DWORD)n - 1, &w, NULL))
        ans[w] = 0;
    else
        snprintf(ans, n, "error the live window did not answer");
    CloseHandle(p);
}
static HCS_SYSTEM machine_sys;
static volatile LONG machine_poweroff;
static wchar_t machine_pipe[96];
static DWORD WINAPI machine_thread(void *arg)
{
    (void)arg;
    for (;;) {
        HANDLE p = CreateNamedPipeW(machine_pipe, PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 256, 1024, 0, NULL);
        if (p == INVALID_HANDLE_VALUE)
            return 1;
        if (!ConnectNamedPipe(p, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(p);
            continue;
        }
        char line[1024] = "";
        DWORD n = 0;
        if (ReadFile(p, line, sizeof line - 1, &n, NULL)) {
            line[n] = 0;
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
                line[--n] = 0;
            if (!strncmp(line, "keys ", 5) || !strncmp(line, "type ", 5) || !strncmp(line, "shot ", 5)) {
                char fa[160];
                machine_forward(line, fa, sizeof fa);
                say("[pipe] %.5s...: %s\n", line, fa);
                DWORD w;
                WriteFile(p, fa, (DWORD)strlen(fa), &w, NULL);
                FlushFileBuffers(p);
                DisconnectNamedPipe(p);
                CloseHandle(p);
                continue;
            }
            HRESULT hr = E_NOTIMPL;
            HCS_OPERATION op;
            if (!strcmp(line, "pause") && hcs.Pause) {
                op = hcs.CreateOperation(NULL, NULL);
                hr = hcs_finish("HcsPauseComputeSystem", op, hcs.Pause(machine_sys, op, NULL));
            } else if (!strcmp(line, "resume") && hcs.Resume) {
                op = hcs.CreateOperation(NULL, NULL);
                hr = hcs_finish("HcsResumeComputeSystem", op, hcs.Resume(machine_sys, op, NULL));
            } else if (!strcmp(line, "shutdown") && hcs.ShutDown) {
                op = hcs.CreateOperation(NULL, NULL);
                hr = hcs.ShutDown(machine_sys, op, NULL);
                if (SUCCEEDED(hr))
                    hr = hcs.Wait(op, 3000, NULL); /* the guest takes its time: answer soon */
                if (hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT) || hr == (HRESULT)0x80070102)
                    hr = S_OK;
                hcs.CloseOperation(op);
                InterlockedExchange(&guest_shutdown, 1); /* hvshot in the guest too */
            } else if (!strcmp(line, "poweroff")) {
                InterlockedExchange(&machine_poweroff, 1);
                InterlockedExchange(&stop_requested, 1);
                hr = S_OK;
            }
            say("[window] %s: 0x%08lx\n", line, (unsigned long)hr);
            char ans[32];
            int k = snprintf(ans, sizeof ans, SUCCEEDED(hr) ? "ok" : "error 0x%08lx", (unsigned long)hr);
            DWORD w;
            WriteFile(p, ans, (DWORD)k, &w, NULL);
            FlushFileBuffers(p);
        }
        DisconnectNamedPipe(p);
        CloseHandle(p);
    }
}

static void start_fastview(const wchar_t *vmid, const wchar_t *vhd, const wchar_t *rdp_pipe, int rw, int rh)
{
    wchar_t exe[MAX_PATH], cmd[MAX_PATH * 4 + 512], name[64];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t *slash = n && n < MAX_PATH ? wcsrchr(exe, L'\\') : NULL;
    if (!slash || (size_t)(slash - exe) + 24 >= MAX_PATH)
        return;
    wcscpy(slash + 1, L"gpup_hcs_fastview.exe");
    const wchar_t *b = wcsrchr(vhd, L'\\');
    wcsncpy(name, b ? b + 1 : vhd, 63);
    name[63] = 0;
    wchar_t *dot = wcsrchr(name, L'.');
    if (dot)
        *dot = 0;
    _snwprintf(cmd, sizeof cmd / sizeof cmd[0] - 1,
               L"\"%ls\" --vmid %ls --name \"%ls\" --parent %lu --measure \"%ls\\fastview-measure.txt\"",
               exe, vmid, name, (unsigned long)GetCurrentProcessId(), out_dir);
    cmd[sizeof cmd / sizeof cmd[0] - 1] = 0;
    if (machine_pipe[0]) { /* run 18: the Machine menu; screenshots next to the disk */
        size_t used = wcslen(cmd);
        wchar_t dir[MAX_PATH];
        wcsncpy(dir, vhd, MAX_PATH - 1);
        dir[MAX_PATH - 1] = 0;
        wchar_t *bs = wcsrchr(dir, L'\\');
        if (bs)
            *bs = 0;
        _snwprintf(cmd + used, sizeof cmd / sizeof cmd[0] - 1 - used, L" --machine-pipe \"%ls\" --vm-dir \"%ls\"",
                   machine_pipe, dir);
    }
    if (rdp_pipe) { /* the one window: RDP inside the fast view */
        size_t used = wcslen(cmd);
        _snwprintf(cmd + used, sizeof cmd / sizeof cmd[0] - 1 - used, L" --rdp-pipe \"%ls\" --rdp-res %dx%d",
                   rdp_pipe, rw, rh);
        say("one window: RDP inside the fast view (gpup_hcs_view --embed)\n");
    }
    add_env_flags(cmd, sizeof cmd / sizeof cmd[0], L"VSLOP_FAST_FLAGS", "fast view");
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        say("fast view started (gpup_hcs_fastview.exe, pid %lu); it measures into "
            "fastview-measure.txt in the output folder\n", (unsigned long)pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        say("could not start gpup_hcs_fastview.exe next to this program: error %lu\n",
            (unsigned long)GetLastError());
    }
}

/* viewer_proc: the live window's process, while it runs (declared above) */
static int viewer_restarts;
static wchar_t viewer_args[3][MAX_PATH + 128]; /* pipe, vhd for a restart */
static int viewer_w, viewer_h;

/* gpup_hcs_view.exe from this program's folder, on the basic-session pipe;
 * it closes itself when this process ends. */
static void start_viewer(const wchar_t *pipe, const wchar_t *vhd, int w, int h)
{
    wchar_t exe[MAX_PATH], cmd[MAX_PATH * 3 + 512], name[64];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return;
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (!slash || (size_t)(slash - exe) + 20 >= MAX_PATH)
        return;
    wcscpy(slash + 1, L"gpup_hcs_view.exe");
    const wchar_t *b = wcsrchr(vhd, L'\\');
    b = b ? b + 1 : vhd;
    wcsncpy(name, b, 63);
    name[63] = 0;
    wchar_t *dot = wcsrchr(name, L'.');
    if (dot)
        *dot = 0;
    _snwprintf(cmd, sizeof cmd / sizeof cmd[0] - 1,
               L"\"%ls\" --pipe \"%ls\" --name \"%ls\" --res %dx%d --parent %lu "
               L"--measure \"%ls\\view-measure%ls.txt\"",
               exe, pipe, name, w, h, (unsigned long)GetCurrentProcessId(), out_dir,
               viewer_restarts ? L"-2" : L"");
    cmd[sizeof cmd / sizeof cmd[0] - 1] = 0;
    add_env_flags(cmd, sizeof cmd / sizeof cmd[0], L"VSLOP_VIEW_FLAGS", "live window");
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (pipe != viewer_args[0]) { /* a restart passes the saved copies */
        wcsncpy(viewer_args[0], pipe, MAX_PATH + 127);
        wcsncpy(viewer_args[1], vhd, MAX_PATH + 127);
    }
    viewer_w = w;
    viewer_h = h;
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        say("live window started (gpup_hcs_view.exe, pid %lu); it measures into "
            "view-measure%ls.txt in the output folder\n", (unsigned long)pi.dwProcessId,
            viewer_restarts ? L"-2" : L"");
        CloseHandle(pi.hThread);
        viewer_proc = pi.hProcess;
    } else {
        say("could not start gpup_hcs_view.exe next to this program: error %lu\n",
            (unsigned long)GetLastError());
    }
}

/* Called while the VM runs: logs the live window's exit with its code and
 * starts it once more (run 4: it vanished without a line). */
static void watch_viewer(void)
{
    if (!viewer_proc || WaitForSingleObject(viewer_proc, 0) != WAIT_OBJECT_0)
        return;
    DWORD code = 0;
    GetExitCodeProcess(viewer_proc, &code);
    CloseHandle(viewer_proc);
    viewer_proc = NULL;
    say("live window ended, exit code 0x%08lX%s\n", (unsigned long)code,
        code == 0 ? " (closed)" : code >= 0xC0000000u ? " (crashed)" : "");
    if (viewer_restarts++ == 0) {
        say("starting the live window once more\n");
        start_viewer(viewer_args[0], viewer_args[1], viewer_w, viewer_h);
    }
}

static void usage(void)
{
    fprintf(stderr,
            "usage: gpup_hcs_probe service\n"
            "       gpup_hcs_probe gpu [options]\n"
            "       gpup_hcs_probe linux BZIMAGE INITRD [options]\n"
            "       gpup_hcs_probe mkinitrd BASE OUT [--wsl-libs DIR] [--nv-store DIR]\n"
            "       gpup_hcs_probe vdi2vhd OUT.vhd TOP.vdi [PARENT.vdi ...]\n"
            "       gpup_hcs_probe vmms-cert check|create|remove\n"
            "       gpup_hcs_probe windows VHD [--seconds N] [--gpu list|mirror] [--gpu-match T]\n"
            "                [--secure-boot] [--cpus N] [--res WxH] [--out DIR] [--com-in FILE]\n"
            "                [--in DIR] [--view] [--fast-view] [--one-window] [--guest-state F.vmgs]\n"
            "                [--uefi-console com1|default] [--auto-mok]\n"
            "                [--runtime-state F.vmrs] [--tpm]\n"
            "       gpup_hcs_probe linux-vhd VHD [the windows options but --fast-view,\n"
            "                --one-window] [--sign-key NAME --sign-cert FILE.der]\n"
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
    wchar_t *kernel = NULL, *initrd = NULL, *vhd = NULL, *gpu_match = L"VEN_10DE";
    int win = 0, gpu_list = 0, secure_boot = 0, cpus = 0, res_w = 1600, res_h = 900, view = 0;
    int fast_view = 0, one_window = 0, os_linux = 0, console_com1 = 0;
    wchar_t *guest_state = NULL, *runtime_state = NULL;
    int tpm = 0;
    const char *sign_name = NULL, *sign_cert_arg = NULL;
    const char *out_arg = "hcs-w-out";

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
    } else if (!strcmp(mode, "vdi2vhd")) {
        if (argc < 4 || argc - 3 > 64)
            usage();
        char *u8[64];
        for (int k = 2; k < argc; k++) {
            wchar_t *w = full_path_any(argv[k], k > 2);
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
            u8[k - 2] = n > 0 ? malloc((size_t)n) : NULL;
            if (!u8[k - 2] || !WideCharToMultiByte(CP_UTF8, 0, w, -1, u8[k - 2], n, NULL, NULL))
                return 1;
            free(w);
        }
        return vdi2vhd(u8[0], argc - 3, u8 + 1) ? 4 : 0;
    } else if (!strcmp(mode, "vmms-cert")) {
        /* vmms_cert.c: the basic session's TLS certificate */
        if (argc != 3)
            usage();
        if (!strcmp(argv[2], "check"))
            return vmms_cert_check() > 0 ? 0 : 2;
        if (!strcmp(argv[2], "create"))
            return vmms_cert_create() ? 0 : 4;
        if (!strcmp(argv[2], "remove"))
            return vmms_cert_remove() >= 0 ? 0 : 4;
        usage();
    } else if (!strcmp(mode, "windows") || !strcmp(mode, "linux-vhd")) {
        if (argc < 3)
            usage();
        vhd = full_path(argv[2]);
        win = 1;
        os_linux = mode[0] == 'l';
        seconds = 900;
        i = 3;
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
        } else if (win && !strcmp(argv[i], "--gpu") && i + 1 < argc) {
            i++;
            if (!strcmp(argv[i], "list"))
                gpu_list = 1;
            else if (!strcmp(argv[i], "mirror"))
                gpu_list = 0;
            else
                usage();
        } else if (win && !strcmp(argv[i], "--gpu-match") && i + 1 < argc) {
            gpu_match = widen(argv[++i]);
            _wcsupr(gpu_match);
        } else if (win && !strcmp(argv[i], "--secure-boot")) {
            secure_boot = 1;
        } else if (win && !strcmp(argv[i], "--uefi-console") && i + 1 < argc) {
            i++;
            if (!strcmp(argv[i], "com1"))
                console_com1 = 1;
            else if (strcmp(argv[i], "default"))
                usage();
        } else if (os_linux && !strcmp(argv[i], "--auto-mok")) {
            auto_mok = 1;
        } else if (win && !strcmp(argv[i], "--guest-state") && i + 1 < argc) {
            guest_state = full_path_any(argv[++i], 0);
        } else if (win && !strcmp(argv[i], "--runtime-state") && i + 1 < argc) {
            runtime_state = full_path_any(argv[++i], 0);
        } else if (win && !strcmp(argv[i], "--tpm")) {
            tpm = 1;
        } else if (os_linux && !strcmp(argv[i], "--sign-key") && i + 1 < argc) {
            sign_name = argv[++i];
        } else if (os_linux && !strcmp(argv[i], "--sign-cert") && i + 1 < argc) {
            sign_cert_arg = argv[++i];
        } else if (win && !strcmp(argv[i], "--cpus") && i + 1 < argc) {
            cpus = atoi(argv[++i]);
            if (cpus < 1 || cpus > 64)
                usage();
        } else if (win && !strcmp(argv[i], "--res") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &res_w, &res_h) != 2 || res_w < 640 || res_w > 7680 ||
                res_h < 480 || res_h > 4320)
                usage();
        } else if (win && !strcmp(argv[i], "--out") && i + 1 < argc) {
            out_arg = argv[++i];
        } else if (win && !strcmp(argv[i], "--view")) {
            view = 1;
        } else if (win && !strcmp(argv[i], "--fast-view")) {
            fast_view = 1;
        } else if (win && !strcmp(argv[i], "--one-window")) {
            fast_view = one_window = 1;
        } else if (win && !strcmp(argv[i], "--in") && i + 1 < argc) {
            in_dir = full_path(argv[++i]);
        } else if (win && !strcmp(argv[i], "--com-in") && i + 1 < argc) {
            com_in_path = full_path_any(argv[++i], 0);
        } else if (!strcmp(argv[i], "--schema") && i + 1 < argc) {
            schema = atoi(argv[++i]);
            if (schema < 0 || schema > 20)
                usage();
        } else {
            usage();
        }
    }

    if (tpm && !guest_state) {
        fprintf(stderr, "--tpm needs --guest-state (the vTPM's state lives there)\n");
        return 2;
    }
    if (!sign_name != !sign_cert_arg) {
        fprintf(stderr, "--sign-key and --sign-cert go together\n");
        return 2;
    }
    if (sign_name && !sign_setup(sign_name, sign_cert_arg))
        return 2; /* fail closed: no run that would leave modules unsigned */
    if (auto_mok && !console_com1) {
        fprintf(stderr, "--auto-mok needs --uefi-console com1\n");
        return 2;
    }
    if (os_linux && fast_view) {
        fprintf(stderr, "linux-vhd: no --fast-view or --one-window\n");
        return 2;
    }
    if (mk_out)
        return build_initrd(initrd, mk_out, wsl_libs, n_wsl, nv_store, nv_all) ? 0 : 4;
    if ((n_wsl || nv_store) && !kernel)
        usage();

    if (win && view)
        vmms_cert_check(); /* read only: says why a live window would fail */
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
    if (!strcmp(mode, "service") || win) {
        wchar_t *m = gpu_partition_paths(gpu_match);
        if (win && gpu_list && !m)
            say("no GPU partition adapter matches \"%ls\": Mirror instead\n", gpu_match);
        if (win && gpu_list && m)
            say("assigning only adapter path %ls\n", m);
        if (!win)
            return 0;
        if (!m)
            gpu_list = 0;
        gpu_match = m;
    }
    if (schema < 0)
        schema = best < 0 ? 3 : (best > 7 ? 7 : best);
    say("schema: 2.%d%s\n", schema, best < 0 ? " (versions not found, assumed)" : "");
    if (!memory)
        memory = win ? 8192 : kernel ? ((n_wsl || nv_store) ? 4096 : 1024) : 512;
    if (!cpus)
        cpus = win ? 2 : 1;

    GUID vm_guid, dev_class, dev_inst;
    wchar_t id[40], cls[40], inst[40], pipe_name[80] = L"";
    if (FAILED(CoCreateGuid(&vm_guid)) || FAILED(CoCreateGuid(&dev_class)) ||
        FAILED(CoCreateGuid(&dev_inst)))
        return 3;
    guid_str(&vm_guid, id);
    guid_str(&dev_class, cls);
    guid_str(&dev_inst, inst);

    if (kernel || win) {
        _snwprintf(pipe_name, 79, L"\\\\.\\pipe\\vslop-hcs-%ls", id);
        pipe_name[79] = 0;
        wcscpy(com_name, pipe_name);
    }
    if (win) {
        wchar_t *od = full_path_any(out_arg, 0);
        wcsncpy(out_dir, od, MAX_PATH - 1);
        free(od);
        if (!CreateDirectoryW(out_dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
            say_path("cannot create ", out_dir, "\n");
            return 3;
        }
        say_path("screenshots and texts go to ", out_dir, "\n");
        if (grant)
            report("HcsGrantVmAccess(vhd)", hcs.Grant(id, vhd), NULL);
        if (guest_state) {
            if (GetFileAttributesW(guest_state) == INVALID_FILE_ATTRIBUTES) {
                if (!hcs.CreateGuestState) {
                    say("no HcsCreateEmptyGuestStateFile on this host\n");
                    return 3;
                }
                hr = hcs.CreateGuestState(guest_state);
                report("HcsCreateEmptyGuestStateFile", hr, NULL);
                if (FAILED(hr))
                    return 3;
            }
            say_path("guest state: ", guest_state, "\n");
            if (!protect_state(guest_state, tpm))
                return 3;
            if (grant)
                report("HcsGrantVmAccess(guest state)", hcs.Grant(id, guest_state), NULL);
        }
        if (runtime_state) {
            if (GetFileAttributesW(runtime_state) == INVALID_FILE_ATTRIBUTES) {
                if (!hcs.CreateRuntimeState) {
                    say("no HcsCreateEmptyRuntimeStateFile on this host\n");
                    return 3;
                }
                hr = hcs.CreateRuntimeState(runtime_state);
                report("HcsCreateEmptyRuntimeStateFile", hr, NULL);
                if (FAILED(hr))
                    return 3;
            }
            say_path("runtime state: ", runtime_state, "\n");
            if (!protect_state(runtime_state, tpm))
                return 3;
            if (grant)
                report("HcsGrantVmAccess(runtime state)", hcs.Grant(id, runtime_state), NULL);
        }
    }
    if (kernel) {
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

    /* The basic-session pipe for the live window (step 5b), open to this
     * user only. */
    wchar_t view_pipe[120] = L"", *user_sid = NULL;
    if (win) {
        _snwprintf(view_pipe, 119, L"%ls.BasicSession", pipe_name);
        view_pipe[119] = 0;
        user_sid = current_user_sid();
        if (!user_sid)
            say("could not read this user's SID: no live window pipe\n");
    }
    int with_view_pipe = user_sid != NULL;

create_again:;
    /* The create document. */
    wbuf cfg = {0};
    wchar_t *wappend = widen(append);
    wb_fmt(&cfg, L"{\"Owner\":\"vslop-gpup-hcs-probe\",\"SchemaVersion\":{\"Major\":2,"
                 L"\"Minor\":%d},\"ShouldTerminateOnLastHandleClosed\":true,"
                 L"\"VirtualMachine\":{\"StopOnReset\":%ls,\"Chipset\":{",
           schema, win ? L"false" : L"true"); /* Windows may restart once on new hardware */
    if (kernel) {
        wb_add(&cfg, L"\"LinuxKernelDirect\":{\"KernelFilePath\":");
        wb_str(&cfg, kernel);
        wb_add(&cfg, L",\"InitRdPath\":");
        wb_str(&cfg, initrd);
        wb_add(&cfg, L",\"KernelCmdLine\":");
        wb_str(&cfg, wappend);
        wb_add(&cfg, L"}");
    } else if (win) {
        /* No BootThis: with fresh variables Hyper-V's UEFI falls back to
         * \\EFI\\BOOT\\BOOTX64.EFI on the disk's ESP. */
        /* templates: Microsoft Windows 1734c6e8-..., Microsoft UEFI CA
         * 272e7447-... (third-party loaders such as Ubuntu's shim) */
        if (!secure_boot)
            wb_fmt(&cfg, L"\"Uefi\":{\"Console\":\"%ls\",\"ApplySecureBootTemplate\":\"Skip\"}",
                   console_com1 ? L"ComPort1" : L"Default");
        else
            wb_fmt(&cfg, L"\"Uefi\":{\"Console\":\"%ls\",\"ApplySecureBootTemplate\":\"Apply\","
                         L"\"SecureBootTemplateId\":\"%ls\"}",
                   console_com1 ? L"ComPort1" : L"Default", os_linux ? L"272e7447-90a4-4563-a4b9-8e4ab00526ce"
                            : L"1734c6e8-3154-4dda-ba5f-a874cc483422");
    } else {
        wb_add(&cfg, L"\"Uefi\":{}");
    }
    wb_fmt(&cfg, L"},\"ComputeTopology\":{\"Memory\":{\"SizeInMB\":%d,\"AllowOvercommit\":true},"
                 L"\"Processor\":{\"Count\":%d}",
           memory, cpus);
    if (gpu && gpu_at_create) {
        wb_add(&cfg, L",\"Gpu\":");
        wb_add(&cfg, GPU_MIRROR);
    }
    /* Windows: the integration services HcsShutDownComputeSystem needs
     * (step 5 run 1 without them: 0x80070032, ERROR_NOT_SUPPORTED). */
    wb_add(&cfg, win ? L"},\"Services\":{\"Shutdown\":{},\"Heartbeat\":{}},\"Devices\":{"
                     : L"},\"Devices\":{");
    int first = 1;
    if (kernel) {
        wb_add(&cfg, L"\"ComPorts\":{\"0\":{\"NamedPipe\":");
        wb_str(&cfg, pipe_name);
        wb_add(&cfg, L"}},\"HvSocket\":{\"HvSocketConfig\":{"
                     L"\"DefaultBindSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"DefaultConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\"}}");
        first = 0;
    } else if (win) {
        wchar_t sg[40], fg[40];
        GUID g = port_guid(SHOT_PORT), gf = port_guid(FAST_PORT);
        guid_str(&g, sg);
        guid_str(&gf, fg);
        wb_add(&cfg, L"\"Scsi\":{\"Primary\":{\"Attachments\":{\"0\":{\"Type\":\"VirtualDisk\",\"Path\":");
        wb_str(&cfg, vhd);
        wb_fmt(&cfg, L"}}}},\"VideoMonitor\":{\"HorizontalResolution\":%d,\"VerticalResolution\":%d",
               res_w, res_h);
        if (with_view_pipe) {
            wb_add(&cfg, L",\"ConnectionOptions\":{\"NamedPipe\":");
            wb_str(&cfg, view_pipe);
            wb_add(&cfg, L",\"AccessSids\":[");
            wb_str(&cfg, user_sid);
            wb_add(&cfg, L"]}");
        }
        wb_add(&cfg, L"},\"Keyboard\":{},\"Mouse\":{},\"ComPorts\":{\"0\":{\"NamedPipe\":");
        wb_str(&cfg, pipe_name);
        wb_fmt(&cfg, L"}},\"HvSocket\":{\"HvSocketConfig\":{"
                     L"\"DefaultBindSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"DefaultConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"ServiceTable\":{\"%ls\":{\"BindSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"ConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"AllowWildcardBinds\":true},"
                     /* the fast display stream (gpup_hcs_fastview, step 5c) */
                     L"\"%ls\":{\"BindSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"ConnectSecurityDescriptor\":\"D:P(A;;FA;;;SY)(A;;FA;;;BA)\","
                     L"\"AllowWildcardBinds\":true}}}}",
               sg, fg);
        first = 0;
    }
    if (use_hdv) {
        wb_fmt(&cfg, L"%ls\"FlexibleIov\":{\"%ls\":{\"EmulatorId\":\"%ls\",\"HostingModel\":"
                     L"\"External\"}}",
               first ? L"" : L",", inst, cls);
    }
    wb_add(&cfg, L"}");
    if (guest_state) {
        wb_add(&cfg, L",\"GuestState\":{\"GuestStateFilePath\":");
        wb_str(&cfg, guest_state);
        if (runtime_state) {
            wb_add(&cfg, L",\"RuntimeStateFilePath\":");
            wb_str(&cfg, runtime_state);
        }
        wb_add(&cfg, L"}");
    }
    if (tpm) /* what NanaBox and appsandbox send (docs/GPUP_PLAN.md 6.11) */
        wb_add(&cfg, L",\"SecuritySettings\":{\"EnableTpm\":true,"
                     L"\"Isolation\":{\"IsolationType\":\"GuestStateOnly\"}}");
    wb_add(&cfg, L"}}");

    say("compute system %ls\n", id);
    say_path("create document: ", cfg.s, "\n");

    HCS_SYSTEM sys = NULL;
    HCS_OPERATION op = hcs.CreateOperation(NULL, NULL);
    hr = hcs_finish("HcsCreateComputeSystem", op, hcs.Create(id, cfg.s, op, NULL, &sys));
    free(cfg.s);
    if ((FAILED(hr) || !sys) && with_view_pipe) {
        say("created again without the live window pipe\n");
        if (sys)
            hcs.Close(sys);
        sys = NULL;
        with_view_pipe = 0;
        goto create_again;
    }
    free(wappend);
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

    HANDLE reader = NULL, hreader = NULL, sreader = NULL, cin = NULL;
    if (kernel || win)
        reader = CreateThread(NULL, 0, com_reader, NULL, 0, NULL);
    if (kernel && hv_start(&vm_guid))
        hreader = CreateThread(NULL, 0, hv_reader, NULL, 0, NULL);
    if (win) {
        shot_listen = hv_listen_on(&vm_guid, SHOT_PORT);
        if (shot_listen != INVALID_SOCKET)
            sreader = CreateThread(NULL, 0, shot_thread, NULL, 0, NULL);
        /* a Linux guest's log over AF_VSOCK, as in linux mode */
        if (os_linux && hv_start(&vm_guid))
            hreader = CreateThread(NULL, 0, hv_reader, NULL, 0, NULL);
        if (com_in_path) {
            say_path("COM1 input from ", com_in_path, " (lines appended from now on)\n");
            cin = CreateThread(NULL, 0, com_in_thread, NULL, 0, NULL);
        }
    }

    op = hcs.CreateOperation(NULL, NULL);
    hr = hcs_finish("HcsStartComputeSystem", op, hcs.Start(sys, op, NULL));
    if (FAILED(hr))
        goto stop;

    if (gpu && !gpu_at_create) {
        /* WSL's AddMirroredGpu: an Update on VirtualMachine/ComputeTopology/Gpu
         * after the VM started. Windows mode prefers "List" with only the
         * matching adapter (AssignmentRequest: its interface path, 65535 as
         * AppSandbox sends; MIT, read for facts). */
        HRESULT ghr = E_FAIL;
        if (win && gpu_list) {
            wbuf m = {0};
            wb_add(&m, L"{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\","
                       L"\"RequestType\":\"Update\",\"Settings\":{\"AssignmentMode\":\"List\","
                       L"\"AssignmentRequest\":{");
            wb_str(&m, gpu_match);
            wb_add(&m, L":65535},\"AllowVendorExtension\":true}}");
            for (int t = 0; t < 2 && FAILED(ghr); t++) {
                if (t)
                    Sleep(500);
                op = hcs.CreateOperation(NULL, NULL);
                ghr = hcs_finish("HcsModifyComputeSystem(Gpu List)", op,
                                 hcs.Modify(sys, op, m.s, NULL));
            }
            free(m.s);
        }
        if (FAILED(ghr)) {
            wbuf m = {0};
            wb_add(&m, L"{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\","
                       L"\"RequestType\":\"Update\",\"Settings\":");
            wb_add(&m, GPU_MIRROR);
            wb_add(&m, L"}");
            op = hcs.CreateOperation(NULL, NULL);
            hcs_finish("HcsModifyComputeSystem(Gpu)", op, hcs.Modify(sys, op, m.s, NULL));
            free(m.s);
        }
    }

    op = hcs.CreateOperation(NULL, NULL);
    hcs_finish("HcsGetComputeSystemProperties", op, hcs.Props(sys, op, NULL));

    int one = one_window && view && with_view_pipe;
    if (win) { /* run 18/19: the machine pipe, in every UEFI mode */
        machine_sys = sys;
        _snwprintf(machine_pipe, 95, L"\\\\.\\pipe\\vslop-hcs-%ls.machine", id);
        machine_pipe[95] = 0;
        HANDLE mt = CreateThread(NULL, 0, machine_thread, NULL, 0, NULL);
        if (mt) {
            CloseHandle(mt);
            say("machine pipe: %ls (pause, resume, shutdown, poweroff, keys, type, shot)\n", machine_pipe);
        } else {
            machine_pipe[0] = 0;
        }
    }
    if (win && fast_view)
        start_fastview(id, vhd, one ? view_pipe : NULL, res_w, res_h);
    if (win && with_view_pipe) {
        say("live window pipe: %ls\n", view_pipe);
        if (view && !one)
            start_viewer(view_pipe, vhd, res_w, res_h);
    } else if (view) {
        say("no live window: the pipe is not there\n");
    }

    if (hcs.WaitExit) {
        /* Until the guest powers off (the linux init does), the time is up,
         * or "!stop" came through --com-in. */
        say("waiting up to %d s for the VM to exit ...\n", seconds);
        ULONGLONG end = GetTickCount64() + (ULONGLONG)seconds * 1000u;
        int exited = 0;
        while (!exited && !stop_requested && GetTickCount64() < end) {
            PWSTR doc = NULL;
            watch_viewer();
            ULONGLONG t0 = GetTickCount64();
            hr = hcs.WaitExit(sys, 2000, &doc);
            if (hr == S_OK) {
                report("HcsWaitForComputeSystemExit", hr, doc);
                exited = 1;
            } else if (GetTickCount64() - t0 < 1000) {
                Sleep(1000);
            }
            if (doc)
                LocalFree(doc);
        }
        if (!exited && win && machine_poweroff) {
            say("power off from the window: terminating\n");
        } else if (!exited && win) {
            HRESULT shr = E_NOTIMPL;
            if (hcs.ShutDown) {
                say("asking the guest to shut down ...\n");
                op = hcs.CreateOperation(NULL, NULL);
                shr = hcs_finish("HcsShutDownComputeSystem", op, hcs.ShutDown(sys, op, NULL));
                if (FAILED(shr)) {
                    op = hcs.CreateOperation(NULL, NULL);
                    shr = hcs_finish("HcsShutDownComputeSystem(IntegrationService)", op,
                                     hcs.ShutDown(sys, op, L"{\"Mechanism\":\"IntegrationService\","
                                                           L"\"Type\":\"Shutdown\"}"));
                }
            }
            /* hvshot in the guest asks every 3 s; it shuts Windows down too */
            InterlockedExchange(&guest_shutdown, 1);
            say("waiting up to 90 s for the guest to shut down%s ...\n",
                FAILED(shr) ? " (through hvshot)" : "");
            PWSTR doc = NULL;
            hr = hcs.WaitExit(sys, 90000, &doc);
            report("HcsWaitForComputeSystemExit", hr, doc);
        }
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
            HANDLE h = com_h;
            if (h != INVALID_HANDLE_VALUE)
                CancelIoEx(h, NULL);
            CancelSynchronousIo(reader);
            WaitForSingleObject(reader, 2000);
        }
        CloseHandle(reader);
    }
    if (cin) {
        WaitForSingleObject(cin, 2000);
        CloseHandle(cin);
    }
    if (sreader) {
        closesocket(shot_listen); /* ends a pending accept */
        shot_listen = INVALID_SOCKET;
        if (WaitForSingleObject(sreader, 35000) == WAIT_OBJECT_0)
            CloseHandle(sreader);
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
    if (win && grant)
        report("HcsRevokeVmAccess(vhd)", hcs.Revoke(id, vhd), NULL);
    if (win && grant && guest_state)
        report("HcsRevokeVmAccess(guest state)", hcs.Revoke(id, guest_state), NULL);
    if (win && grant && runtime_state)
        report("HcsRevokeVmAccess(runtime state)", hcs.Revoke(id, runtime_state), NULL);
    tpmkey_close(sign_prov, sign_key);
    if (kernel && grant) {
        report("HcsRevokeVmAccess(kernel)", hcs.Revoke(id, kernel), NULL);
        report("HcsRevokeVmAccess(initrd)", hcs.Revoke(id, initrd), NULL);
    }
    if (tmp_initrd && !DeleteFileW(tmp_initrd))
        say_path("could not delete ", tmp_initrd, "\n");
    say("hdv events: %ld\n", hdv_events);
    return FAILED(hr) ? 4 : 0;
}
