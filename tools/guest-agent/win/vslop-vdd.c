/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vslop-vdd.exe - the guest tools' helper for the Virtual Display Driver
 * (VirtualDrivers/Virtual-Display-Driver, MIT; on the guest tools disc in
 * windows\vdd): a virtual monitor whose desktop renders on the GPU
 * partition's adapter in an HCS VM (docs/HCS_ENGINE.md "The fast view"),
 * so games and the desktop run on the host GPU above Hyper-V Video's
 * 64 Hz. A program, not a driver: it does what devcon / nefcon "install
 * INF Root\MttVDD" do, and sets the display layout. The VSlopScreen
 * service (vslop-screen.exe) owns the virtual monitor and runs this in
 * the console session; install.ps1 runs "install".
 *
 *   vslop-vdd install DIR\MttVDD.inf   root device Root\MttVDD (made once),
 *                                      then the driver from the INF on it
 *   vslop-vdd status                   the Root\MttVDD devices and problems
 *   vslop-vdd primary [W H [HZ]]       extend the desktop, make the virtual
 *                                      monitor primary at (0,0) in W x H
 *                                      (default 1920x1080) at the highest
 *                                      rate <= HZ (default: highest); the
 *                                      other displays go to its right
 *   vslop-vdd modes                    the virtual monitor's modes
 *   vslop-vdd on [W H [HZ]]            enable (unless running) + wait for
 *                                      the monitor + primary + detach the
 *                                      other displays (Hyper-V Video), each
 *                                      step timed
 *   vslop-vdd off                      disable the device and attach
 *                                      Hyper-V Video again as the primary
 *   vslop-vdd rdp                      Hyper-V Video primary, the virtual
 *                                      monitor detached but its device kept
 *                                      running (a later "on" is a mode set
 *                                      only: re-enabling the device costs
 *                                      10-30 s before a stable duplication)
 *   vslop-vdd enable | disable         turn the virtual monitor's device on
 *                                      or off (persistent)
 *   vslop-vdd remove                   remove the Root\MttVDD devices
 *   vslop-vdd sound-install DIR\AppSandboxVAD.inf | sound-status |
 *             sound-enable | sound-disable | sound-remove
 *                                      the same for the virtual sound card
 *                                      (Root\AppSandboxVAD, App Sandbox
 *                                      Virtual Audio, MIT; windows\vad)
 *   W 640..7680, H 480..4320, HZ 0..1000.
 *
 * Exit code 0 on success. Output is plain text for the service's log.
 * Every display-layout call (device enable/disable,
 * ChangeDisplaySettingsEx, SetDisplayConfig) is appended with the time and
 * process id to vslop-display-calls.log next to this program (kept under
 * 2 MB), for support: who changed the layout, and when.
 *
 * Built by the Makefile (`make windows`: build/vslop-vdd.exe).
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <devguid.h>
#include <stdio.h>
#include <wchar.h>
#include <stdarg.h>

/* The root devices this program installs: the virtual monitor (every
 * command without a prefix) and the virtual sound card (sound-...) */
struct vdev {
    GUID class;
    const wchar_t *hwid;  /* ends in two NULs: also the device's hardware ID list */
    DWORD hwid_size;      /* bytes, both NULs included */
    const wchar_t *name;
};
static const struct vdev dev_display = {
    {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}, L"Root\\MttVDD\0", sizeof L"Root\\MttVDD\0", L"Display"};
static const struct vdev dev_sound = {
    {0x4d36e96c, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}, L"Root\\AppSandboxVAD\0", sizeof L"Root\\AppSandboxVAD\0", L"Media"};
static const struct vdev *vdev = &dev_display;

/* the display-calls log */
static void calllog(const wchar_t *fmt, ...)
{
    static wchar_t path[MAX_PATH];
    if (!path[0]) {
        DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH - 32);
        wchar_t *sl = wcsrchr(path, L'\\');
        if (!n || !sl)
            return;
        wcscpy(sl + 1, L"vslop-display-calls.log");
    }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > (2u << 20)))
        DeleteFileW(path);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    int fd = _open_osfhandle((intptr_t)h, _O_APPEND | _O_TEXT);
    if (fd < 0) {
        CloseHandle(h);
        return;
    }
    FILE *f = _fdopen(fd, "a");
    if (!f) {
        _close(fd);
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    fwprintf(f, L"%02u:%02u:%02u.%03u vslop-vdd %lu: ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
             (unsigned long)GetCurrentProcessId());
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fwprintf(f, L"\n");
    fclose(f);
}
static LONG cds(const wchar_t *dev, DEVMODEW *dm, DWORD flags)
{
    LONG r = ChangeDisplaySettingsExW(dev, dm, NULL, flags, NULL);
    if (dm)
        calllog(L"ChangeDisplaySettingsEx(%ls, %lux%lu at (%ld,%ld) %lu Hz, flags 0x%lx) = %ld", dev,
                dm->dmPelsWidth, dm->dmPelsHeight, dm->dmPosition.x, dm->dmPosition.y,
                (dm->dmFields & DM_DISPLAYFREQUENCY) ? dm->dmDisplayFrequency : 0, (unsigned long)flags, r);
    else
        calllog(L"ChangeDisplaySettingsEx(apply) = %ld", r);
    return r;
}
static LONG sdc_extend(void)
{
    LONG r = SetDisplayConfig(0, NULL, 0, NULL, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
    calllog(L"SetDisplayConfig(extend) = %ld", r);
    return r;
}

/* calls fn for each present-or-not device whose hardware IDs include vdev's */
static int for_vdd(int (*fn)(HDEVINFO, SP_DEVINFO_DATA *))
{
    HDEVINFO set = SetupDiGetClassDevsW(&vdev->class, NULL, NULL, 0);
    if (set == INVALID_HANDLE_VALUE)
        return 0;
    int n = 0;
    SP_DEVINFO_DATA dd = {.cbSize = sizeof dd};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dd); i++) {
        wchar_t ids[1024];
        DWORD type;
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dd, SPDRP_HARDWAREID, &type, (BYTE *)ids,
                                               sizeof ids - 4, NULL))
            continue;
        ids[1022] = ids[1023] = 0;
        for (wchar_t *p = ids; *p; p += wcslen(p) + 1) {
            if (!_wcsicmp(p, vdev->hwid)) {
                n++;
                if (fn)
                    fn(set, &dd);
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

static int show(HDEVINFO set, SP_DEVINFO_DATA *dd)
{
    wchar_t id[256] = L"?";
    SetupDiGetDeviceInstanceIdW(set, dd, id, 256, NULL);
    ULONG st = 0, prob = 0;
    CONFIGRET cr = CM_Get_DevNode_Status(&st, &prob, dd->DevInst, 0);
    if (cr != CR_SUCCESS)
        wprintf(L"  %ls: not present (CM 0x%lx)\n", id, (unsigned long)cr);
    else if (st & DN_HAS_PROBLEM)
        wprintf(L"  %ls: problem code %lu%ls\n", id, (unsigned long)prob,
                prob == 52 ? L" (signature not trusted)" : prob == 22 ? L" (disabled)" : prob == 28 ? L" (no driver installed)" : L"");
    else
        wprintf(L"  %ls: %ls\n", id, (st & DN_STARTED) ? L"running" : L"not started");
    return 1;
}

static int del(HDEVINFO set, SP_DEVINFO_DATA *dd)
{
    BOOL ok = SetupDiCallClassInstaller(DIF_REMOVE, set, dd);
    wprintf(L"  remove: %ls (0x%08lx)\n", ok ? L"ok" : L"failed", ok ? 0ul : (unsigned long)GetLastError());
    return 1;
}

static DWORD g_state_change;
static int g_state_fail;

static int set_state(HDEVINFO set, SP_DEVINFO_DATA *dd)
{
    SP_PROPCHANGE_PARAMS pc;
    memset(&pc, 0, sizeof pc);
    pc.ClassInstallHeader.cbSize = sizeof pc.ClassInstallHeader;
    pc.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
    pc.StateChange = g_state_change;
    pc.Scope = DICS_FLAG_GLOBAL;
    BOOL ok = SetupDiSetClassInstallParamsW(set, dd, &pc.ClassInstallHeader, sizeof pc) &&
              SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, dd);
    wprintf(L"  %ls: %ls (0x%08lx)\n", g_state_change == DICS_ENABLE ? L"enable" : L"disable",
            ok ? L"ok" : L"failed", ok ? 0ul : (unsigned long)GetLastError());
    calllog(L"device %ls: %ls", g_state_change == DICS_ENABLE ? L"enable" : L"disable", ok ? L"ok" : L"failed");
    if (!ok)
        g_state_fail = 1;
    return 1;
}

static const wchar_t *explain(DWORD e)
{
    switch (e) {
    case 0x800B0100: return L"no signature";
    case 0x800B0109: return L"untrusted root certificate";
    case 0x800B010A: return L"certificate chain incomplete";
    case 0x800B0111: return L"publisher not trusted (TrustedPublisher)";
    case 0xE0000242: return L"publisher not trusted";
    case 0xE000022F: return L"no catalog for the INF";
    case 0xE0000247: return L"driver store refused the package";
    case 0xE000024B: return L"signature not valid";
    case ERROR_CANCELLED: return L"cancelled (a prompt was declined)";
    case ERROR_NO_SUCH_DEVINST: return L"no such device";
    default: return L"";
    }
}

static int do_install(const wchar_t *inf)
{
    wchar_t full[MAX_PATH];
    if (!GetFullPathNameW(inf, MAX_PATH, full, NULL) || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) {
        wprintf(L"install: no file %ls\n", inf);
        return 1;
    }
    int have = for_vdd(NULL);
    if (!have) {
        HDEVINFO set = SetupDiCreateDeviceInfoList(&vdev->class, NULL);
        SP_DEVINFO_DATA dd = {.cbSize = sizeof dd};
        BOOL ok = set != INVALID_HANDLE_VALUE &&
                  SetupDiCreateDeviceInfoW(set, vdev->name, &vdev->class, NULL, NULL, DICD_GENERATE_ID, &dd) &&
                  SetupDiSetDeviceRegistryPropertyW(set, &dd, SPDRP_HARDWAREID, (const BYTE *)vdev->hwid, vdev->hwid_size) &&
                  SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dd);
        DWORD e = ok ? 0 : GetLastError();
        wprintf(L"install: root device %ls: %ls (0x%08lx)\n", vdev->hwid, ok ? L"made" : L"FAILED", (unsigned long)e);
        if (set != INVALID_HANDLE_VALUE)
            SetupDiDestroyDeviceInfoList(set);
        if (!ok)
            return 1;
    } else {
        wprintf(L"install: root device %ls exists (%d)\n", vdev->hwid, have);
    }
    BOOL reboot = FALSE;
    BOOL ok = UpdateDriverForPlugAndPlayDevicesW(NULL, vdev->hwid, full, INSTALLFLAG_FORCE, &reboot);
    DWORD e = ok ? 0 : GetLastError();
    wprintf(L"install: driver %ls: %ls (0x%08lx%ls%ls)%ls\n", full, ok ? L"installed" : L"FAILED",
            (unsigned long)e, *explain(e) ? L", " : L"", explain(e), reboot ? L", restart needed" : L"");
    for_vdd(show);
    return ok ? 0 : 1;
}

/* the virtual monitor's GDI name: the display device whose adapter string
 * names the Virtual Display Driver */
static int find_vdd_display(wchar_t *name)
{
    DISPLAY_DEVICEW dv;
    for (DWORD i = 0;; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            return 0;
        if (wcsstr(dv.DeviceString, L"Virtual Display")) {
            wcsncpy(name, dv.DeviceName, 31);
            name[31] = 0;
            return 1;
        }
    }
}

static void list_displays(void)
{
    DISPLAY_DEVICEW dv;
    for (DWORD i = 0;; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        DEVMODEW dm = {.dmSize = sizeof dm};
        int cur = EnumDisplaySettingsW(dv.DeviceName, ENUM_CURRENT_SETTINGS, &dm);
        wprintf(L"  %ls  %ls%ls%ls", dv.DeviceName, dv.DeviceString,
                (dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ? L", attached" : L"",
                (dv.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? L", PRIMARY" : L"");
        if (cur && (dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            wprintf(L"  %lux%lu at %lu Hz, at (%ld,%ld)", dm.dmPelsWidth, dm.dmPelsHeight,
                    dm.dmDisplayFrequency, dm.dmPosition.x, dm.dmPosition.y);
        wprintf(L"\n");
    }
}

static int do_modes(void)
{
    wchar_t name[32];
    if (!find_vdd_display(name)) {
        wprintf(L"modes: no virtual monitor\n");
        return 1;
    }
    DEVMODEW dm = {.dmSize = sizeof dm};
    for (DWORD i = 0; EnumDisplaySettingsW(name, i, &dm); i++)
        wprintf(L"  %lux%lu %lu Hz %lu bpp\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency,
                dm.dmBitsPerPel);
    return 0;
}

static ULONGLONG g_t0;
static int g_only; /* "on": detach the other displays */
static unsigned long ms(void) { return (unsigned long)(GetTickCount64() - g_t0); }

static int vdd_attached(const wchar_t *name)
{
    DISPLAY_DEVICEW dv;
    for (DWORD i = 0;; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            return 0;
        if (!wcscmp(dv.DeviceName, name))
            return (dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
    }
}

static int do_primary(DWORD w, DWORD h, DWORD hz)
{
    if (!g_t0)
        g_t0 = GetTickCount64();
    wprintf(L"primary: before (%lu ms)\n", ms());
    list_displays();
    wchar_t name[32];
    /* the monitor may take a moment after the device starts: wait up to 5 s */
    int found = 0;
    for (int i = 0; i < 50 && !(found = find_vdd_display(name)); i++)
        Sleep(100);
    wprintf(L"primary: virtual monitor %ls (%lu ms)\n", found ? name : L"not there", ms());
    LONG r;
    if (!found || !vdd_attached(name)) { /* only then: extending is a mode set */
        r = sdc_extend();
        wprintf(L"primary: extend the desktop: %ld (%lu ms)\n", r, ms());
        if (!found)
            for (int i = 0; i < 20 && !(found = find_vdd_display(name)); i++)
                Sleep(100);
    }
    if (!found) {
        wprintf(L"primary: no virtual monitor (is the driver running? vslop-vdd status)\n");
        return 1;
    }
    /* the highest rate <= hz in w x h; if w x h is missing, the largest mode */
    DEVMODEW best = {.dmSize = sizeof best}, dm = {.dmSize = sizeof dm};
    found = 0;
    for (DWORD i = 0; EnumDisplaySettingsW(name, i, &dm); i++) {
        if (dm.dmBitsPerPel != 32 || dm.dmPelsWidth != w || dm.dmPelsHeight != h)
            continue;
        if (hz && dm.dmDisplayFrequency > hz)
            continue;
        if (!found || dm.dmDisplayFrequency > best.dmDisplayFrequency)
            best = dm, found = 1;
    }
    if (!found) {
        wprintf(L"primary: %s has no %lux%lu mode%ls; using its current mode\n", "the virtual monitor",
                w, h, hz ? L" at that rate" : L"");
        EnumDisplaySettingsW(name, ENUM_CURRENT_SETTINGS, &best);
        if (!best.dmPelsWidth)
            EnumDisplaySettingsW(name, ENUM_REGISTRY_SETTINGS, &best);
    }
    best.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
    best.dmPosition.x = 0;
    best.dmPosition.y = 0;
    r = cds(name, &best, CDS_SET_PRIMARY | CDS_UPDATEREGISTRY | CDS_NORESET);
    wprintf(L"primary: %ls %lux%lu at %lu Hz as primary: %ld\n", name, best.dmPelsWidth, best.dmPelsHeight,
            best.dmDisplayFrequency, r);
    /* the others to its right, in their current modes */
    LONG x = (LONG)best.dmPelsWidth;
    DISPLAY_DEVICEW dv;
    for (DWORD i = 0;; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        if (!wcscmp(dv.DeviceName, name) || !(dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            continue;
        DEVMODEW o = {.dmSize = sizeof o};
        if (!EnumDisplaySettingsW(dv.DeviceName, ENUM_CURRENT_SETTINGS, &o))
            continue;
        if (g_only) { /* detached: width and height 0 */
            o.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            o.dmPosition.x = o.dmPosition.y = 0;
            o.dmPelsWidth = o.dmPelsHeight = 0;
            LONG r2 = cds(dv.DeviceName, &o, CDS_UPDATEREGISTRY | CDS_NORESET);
            wprintf(L"primary: %ls (%ls) detached: %ld\n", dv.DeviceName, dv.DeviceString, r2);
            continue;
        }
        o.dmFields = DM_POSITION;
        o.dmPosition.x = x;
        o.dmPosition.y = 0;
        LONG r2 = cds(dv.DeviceName, &o, CDS_UPDATEREGISTRY | CDS_NORESET);
        wprintf(L"primary: %ls to (%ld,0): %ld\n", dv.DeviceName, x, r2);
        x += (LONG)o.dmPelsWidth;
    }
    r = cds(NULL, NULL, 0);
    wprintf(L"primary: apply: %ld (%lu ms)\n", r, ms());
    wprintf(L"primary: after\n");
    list_displays();
    /* judged by the result: the apply can say -1 while the monitor ends
     * up attached and primary */
    int ok = 0;
    DISPLAY_DEVICEW pv;
    for (DWORD i = 0;; i++) {
        memset(&pv, 0, sizeof pv);
        pv.cb = sizeof pv;
        if (!EnumDisplayDevicesW(NULL, i, &pv, 0))
            break;
        if (!wcscmp(pv.DeviceName, name) && (pv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
            (pv.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE))
            ok = 1;
    }
    if (r != DISP_CHANGE_SUCCESSFUL)
        wprintf(L"primary: apply said %ld; the virtual monitor is %ls\n", r, ok ? L"primary all the same" : L"not primary");
    return ok ? 0 : 1;
}

/* off: the device disabled, then a display other than the virtual
 * monitor attached as the primary (Hyper-V Video); if that does not take,
 * the extend topology */
static int do_off(void)
{
    g_t0 = GetTickCount64();
    g_state_change = DICS_DISABLE;
    int n = for_vdd(set_state);
    wprintf(L"off: disabled %d device(s) (%lu ms)\n", n, ms());
    wchar_t vname[32];
    for (int i = 0; i < 30 && find_vdd_display(vname); i++)
        Sleep(100);
    DISPLAY_DEVICEW dv;
    int attached = 0;
    for (DWORD i = 0;; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        if (wcsstr(dv.DeviceString, L"Virtual Display"))
            continue;
        if (dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) {
            attached = 1;
            continue;
        }
        if (attached)
            continue;
        /* its stored mode, else the largest 32-bit mode up to 1920x1080 */
        DEVMODEW best = {.dmSize = sizeof best}, dm = {.dmSize = sizeof dm};
        if (!EnumDisplaySettingsW(dv.DeviceName, ENUM_REGISTRY_SETTINGS, &best) || !best.dmPelsWidth) {
            memset(&best, 0, sizeof best);
            best.dmSize = sizeof best;
            for (DWORD k = 0; EnumDisplaySettingsW(dv.DeviceName, k, &dm); k++)
                if (dm.dmBitsPerPel == 32 && dm.dmPelsWidth <= 1920 && dm.dmPelsHeight <= 1080 &&
                    (unsigned long long)dm.dmPelsWidth * dm.dmPelsHeight >
                        (unsigned long long)best.dmPelsWidth * best.dmPelsHeight)
                    best = dm;
        }
        if (!best.dmPelsWidth)
            continue;
        best.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        best.dmPosition.x = best.dmPosition.y = 0;
        LONG r = cds(dv.DeviceName, &best, CDS_SET_PRIMARY | CDS_UPDATEREGISTRY | CDS_NORESET);
        LONG r2 = cds(NULL, NULL, 0);
        wprintf(L"off: %ls (%ls) attached %lux%lu as primary: %ld/%ld (%lu ms)\n", dv.DeviceName, dv.DeviceString,
                best.dmPelsWidth, best.dmPelsHeight, r, r2, ms());
        attached = r == DISP_CHANGE_SUCCESSFUL && r2 == DISP_CHANGE_SUCCESSFUL;
    }
    if (!attached) {
        LONG r = sdc_extend();
        wprintf(L"off: no display attached: extend topology: %ld (%lu ms)\n", r, ms());
    }
    list_displays();
    wprintf(L"off: done (%lu ms)\n", ms());
    return 0;
}

/* rdp: Hyper-V Video (the first other display) primary in its
 * stored or largest mode up to 1920x1080, the virtual monitor detached;
 * the device stays enabled. Falls back to "off" when that does not take. */
static int do_rdp(void)
{
    g_t0 = GetTickCount64();
    calllog(L"rdp: begin");
    wchar_t vname[32] = L"";
    int have_v = find_vdd_display(vname);
    DISPLAY_DEVICEW dv;
    int done = 0;
    for (DWORD i = 0; !done; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        if (wcsstr(dv.DeviceString, L"Virtual Display"))
            continue;
        DEVMODEW best = {.dmSize = sizeof best}, dm = {.dmSize = sizeof dm};
        if (!EnumDisplaySettingsW(dv.DeviceName, ENUM_REGISTRY_SETTINGS, &best) || !best.dmPelsWidth) {
            memset(&best, 0, sizeof best);
            best.dmSize = sizeof best;
            for (DWORD k = 0; EnumDisplaySettingsW(dv.DeviceName, k, &dm); k++)
                if (dm.dmBitsPerPel == 32 && dm.dmPelsWidth <= 1920 && dm.dmPelsHeight <= 1080 &&
                    (unsigned long long)dm.dmPelsWidth * dm.dmPelsHeight >
                        (unsigned long long)best.dmPelsWidth * best.dmPelsHeight)
                    best = dm;
        }
        if (!best.dmPelsWidth)
            continue;
        best.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        best.dmPosition.x = best.dmPosition.y = 0;
        LONG r = cds(dv.DeviceName, &best, CDS_SET_PRIMARY | CDS_UPDATEREGISTRY | CDS_NORESET);
        LONG r1 = 0;
        if (have_v) {
            DEVMODEW o = {.dmSize = sizeof o};
            o.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            r1 = cds(vname, &o, CDS_UPDATEREGISTRY | CDS_NORESET);
        }
        LONG r2 = cds(NULL, NULL, 0);
        wprintf(L"rdp: %ls (%ls) %lux%lu primary, %ls detached: %ld/%ld/%ld (%lu ms)\n", dv.DeviceName,
                dv.DeviceString, best.dmPelsWidth, best.dmPelsHeight, have_v ? vname : L"no virtual monitor", r, r1,
                r2, ms());
        done = 1;
    }
    /* judged by the result: the other display attached and primary */
    int ok = 0;
    for (DWORD i = 0;; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        if (!wcsstr(dv.DeviceString, L"Virtual Display") && (dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
            (dv.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE))
            ok = 1;
    }
    list_displays();
    calllog(L"rdp: %ls (%lu ms)", ok ? L"done" : L"did not take: off", ms());
    if (!ok)
        return do_off();
    wprintf(L"rdp: done (%lu ms)\n", ms());
    return 0;
}

/* started and without a problem (then "on" needs no enable) */
static int g_started;
static int is_started(HDEVINFO set, SP_DEVINFO_DATA *dd)
{
    (void)set;
    ULONG st = 0, prob = 0;
    if (CM_Get_DevNode_Status(&st, &prob, dd->DevInst, 0) == CR_SUCCESS && (st & DN_STARTED) &&
        !(st & DN_HAS_PROBLEM))
        g_started = 1;
    return 1;
}

/* W H [HZ] from argv[2..4]: 0 when out of range */
static int mode_args(int argc, wchar_t **argv, DWORD *w, DWORD *h, DWORD *hz)
{
    long a = argc >= 4 ? wcstol(argv[2], NULL, 10) : 1920, b = argc >= 4 ? wcstol(argv[3], NULL, 10) : 1080;
    long c = argc >= 5 ? wcstol(argv[4], NULL, 10) : 0;
    if (a < 640 || a > 7680 || b < 480 || b > 4320 || c < 0 || c > 1000) {
        fwprintf(stderr, L"vslop-vdd: W 640..7680, H 480..4320, HZ 0..1000\n");
        return 0;
    }
    *w = (DWORD)a;
    *h = (DWORD)b;
    *hz = (DWORD)c;
    return 1;
}

/* sound-install INF, sound-status, sound-enable, sound-disable,
 * sound-remove: 2 = no such command. enable does nothing to a running
 * device: programs playing would lose it. */
static int do_sound(int argc, wchar_t **argv)
{
    const wchar_t *what = argv[1] + 6;
    vdev = &dev_sound;
    if (!wcscmp(what, L"install") && argc >= 3)
        return do_install(argv[2]);
    if (!wcscmp(what, L"status")) {
        int n = for_vdd(show);
        wprintf(L"status: %d device(s) %ls\n", n, vdev->hwid);
        return n ? 0 : 1;
    }
    if (!wcscmp(what, L"enable") || !wcscmp(what, L"disable")) {
        int on = !wcscmp(what, L"enable");
        for_vdd(is_started);
        int n = g_started == on ? for_vdd(NULL) : 0;
        if (!n) {
            g_state_change = on ? DICS_ENABLE : DICS_DISABLE;
            n = for_vdd(set_state);
        }
        wprintf(L"sound-%ls: %d device(s)\n", what, n);
        return n && !g_state_fail ? 0 : 1;
    }
    if (!wcscmp(what, L"remove")) {
        wprintf(L"remove: %d device(s)\n", for_vdd(del));
        return 0;
    }
    return 2;
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && !wcsncmp(argv[1], L"sound-", 6)) {
        int r = do_sound(argc, argv);
        if (r != 2)
            return r;
    }
    if (argc >= 3 && !wcscmp(argv[1], L"install"))
        return do_install(argv[2]);
    if (argc >= 2 && !wcscmp(argv[1], L"status")) {
        int n = for_vdd(show);
        wprintf(L"status: %d device(s) %ls\n", n, vdev->hwid);
        list_displays();
        return n ? 0 : 1;
    }
    if (argc >= 2 && !wcscmp(argv[1], L"modes"))
        return do_modes();
    if (argc >= 2 && !wcscmp(argv[1], L"primary")) {
        DWORD w, h, hz;
        if (!mode_args(argc, argv, &w, &h, &hz))
            return 2;
        return do_primary(w, h, hz);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"off")) {
        calllog(L"off: begin");
        return do_off();
    }
    if (argc >= 2 && !wcscmp(argv[1], L"rdp"))
        return do_rdp();
    if (argc >= 2 && !wcscmp(argv[1], L"on")) {
        DWORD w, h, hz;
        if (!mode_args(argc, argv, &w, &h, &hz))
            return 2;
        g_t0 = GetTickCount64();
        g_only = 1;
        calllog(L"on: begin");
        for_vdd(is_started);
        if (g_started) { /* kept running by "rdp": a mode set only */
            wprintf(L"on: the device is running (%lu ms)\n", ms());
        } else {
            g_state_change = DICS_ENABLE;
            int n = for_vdd(set_state);
            wprintf(L"on: enabled %d device(s) (%lu ms)\n", n, ms());
        }
        int rc = do_primary(w, h, hz);
        wprintf(L"on: done, exit %d (%lu ms)\n", rc, ms());
        calllog(L"on: exit %d (%lu ms)", rc, ms());
        return rc;
    }
    if (argc >= 2 && (!wcscmp(argv[1], L"enable") || !wcscmp(argv[1], L"disable"))) {
        g_t0 = GetTickCount64();
        g_state_change = !wcscmp(argv[1], L"enable") ? DICS_ENABLE : DICS_DISABLE;
        int n = for_vdd(set_state);
        wprintf(L"%ls: %d device(s) (%lu ms)\n", argv[1], n, ms());
        return n && !g_state_fail ? 0 : 1;
    }
    if (argc >= 2 && !wcscmp(argv[1], L"remove")) {
        int n = for_vdd(del);
        wprintf(L"remove: %d device(s)\n", n);
        return 0;
    }
    fwprintf(stderr, L"usage: vslop-vdd install DIR\\MttVDD.inf | status | modes | primary [W H [HZ]] | on [W H [HZ]] | off | rdp | enable | disable | remove\n"
                     L"       vslop-vdd sound-install DIR\\AppSandboxVAD.inf | sound-status | sound-enable | sound-disable | sound-remove\n");
    return 2;
}
