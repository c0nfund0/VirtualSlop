/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vslop - a minimal PC virtual machine monitor for Windows (WHP)
 *
 * This file is the Windows platform layer only: the WHP partition and vCPU
 * loop, the window (80x25 text, VGA mode 13h, or the framebuffer), host keyboard/mouse input,
 * timers and file I/O. The machine itself - device bus, legacy device modules,
 * built-in BIOS, boot logic - is in vslop_core.h, shared unchanged with the
 * Linux/KVM build (vslop_kvm.c) so it can be tested without Windows.
 *
 * Status: runs on Windows + WHP - boots bootdemo.img and FreeDOS (one manual
 * session, 2026-12-15). Not yet reported on: F11 reset, mouse, mode 13h,
 * hard disk and ISO boot. io_emulate()'s string I/O has never been exercised by a guest.
 */
#define _CRT_SECURE_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS   /* inet_addr() */
#define WIN32_LEAN_AND_MEAN
#define FD_SETSIZE 1024 /* sockets per select() call; host_sock_poll() asks in groups this big */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <windows.h>
#include <winioctl.h>
#include <mmsystem.h>   /* timeBeginPeriod; excluded by WIN32_LEAN_AND_MEAN */
#include <bcrypt.h>     /* BCryptGenRandom: the control port's token */
#include <shellapi.h>   /* DragAcceptFiles, ShellExecuteW: the guest agent's files */
#include <WinHvPlatform.h>
#include <WinHvEmulation.h>
#include <intrin.h>     /* __rdtsc: snapshots' TSCs (core/tsc_sync.h) */
#ifdef _MSC_VER
#pragma comment(lib, "WinHvPlatform.lib")
#pragma comment(lib, "WinHvEmulation.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")   /* -attach's access lists, -service */
#pragma comment(lib, "shell32.lib")    /* the notification-area icon (close_win.h) */
#endif

/* ------------------------------------------- what the machine asks for */
/* One lock for all device state (src/plat.h: LOCK()); recursive. */
static CRITICAL_SECTION g_lock;
void plat_lock(void) { EnterCriticalSection(&g_lock); }
void plat_unlock(void) { LeaveCriticalSection(&g_lock); }

#include "core/vslop_core.h"   /* the machine: every module's interface */
#include "core/cpu_hyperv.h"   /* -hyperv */
#include "core/cpu_prio.h"     /* -priority */
#include "core/mmio_insn.h"     /* the device-access fast path */
#include "core/exit_stats.h"    /* VSLOP_DEBUG=exits */
#include "core/tsc_sync.h"      /* snapshots: every CPU's TSC as of one moment */
#include "core/doorbell.h"      /* queue notifies as WHP doorbell events */
#include "disk/disk_snap.h"     /* -snapshot, host_dsnap */
#include "disk/vdi_diff.h"      /* -create NAME.vdi */
#include "host/host_record.h"  /* screenshots, recording */
#include "host/win_resident.h"   /* the program stays in memory; crash.log */
#include "net/net_pcap.h"        /* capture= */
#include "net/net_dnsctl.h"      /* dns-hosts= */
#include "net/net_inet.h"        /* -net internal= */
#include "net/net_bridge.h"      /* -net bridge,ifname= */
#include "dev/tpm_file.h"        /* -tpm-protect user: DPAPI */
#include "version.h"
const int snap_plat_here = SNAP_PLAT_WHP;   /* src/core/vslop_snap.h: whose CPU-state encoding a snapshot holds */
/* src/plat.h's SegReg is laid out as WHV_X64_SEGMENT_REGISTER, so whole
 * registers (limit and attributes too) go in and out unchanged. */
typedef char segreg_layout_check[sizeof(SegReg) == sizeof(WHV_X64_SEGMENT_REGISTER) &&
                                 offsetof(SegReg, Base) == offsetof(WHV_X64_SEGMENT_REGISTER, Base) &&
                                 offsetof(SegReg, Limit) == offsetof(WHV_X64_SEGMENT_REGISTER, Limit) &&
                                 offsetof(SegReg, Selector) == offsetof(WHV_X64_SEGMENT_REGISTER, Selector) &&
                                 offsetof(SegReg, Attributes) == offsetof(WHV_X64_SEGMENT_REGISTER, Attributes) ? 1 : -1];
static SegReg seg_from_whp(WHV_X64_SEGMENT_REGISTER w) { SegReg s; memcpy(&s, &w, sizeof s); return s; }
static WHV_X64_SEGMENT_REGISTER seg_to_whp(SegReg s) { WHV_X64_SEGMENT_REGISTER w; memcpy(&w, &s, sizeof w); return w; }
#include "attach_win.h"     /* -attach NAME: a viewer in another process */
#include "service_win.h"    /* -service NAME */
#include "close_win.h"      /* the window's X: ask, background (notification-area icon), shut down */
#include "ui_pause.h"       /* a paused VM's picture: shaded, a pause mark, how to resume */
#include "vmwin_win.h"      /* the menu bar, the host key (Right Ctrl), Reset's question, About */
#include <commdlg.h>        /* Devices > Send files, Machine > Load snapshot: the file dialog */
/* shlobj.h after close_win.h: it pulls in commctrl.h, which close_win.h needs at comctl32 6.
 * SHOpenFolderAndSelectItems: "Open received files" without a child process. */
#include <shlobj.h>
#include "vmlib_win.h"      /* vslop list|show|start|stop|open|snapshot; a double-click opens the manager (needs shlobj.h) */
#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "comdlg32.lib")
#endif

static int g_close = CLOSE_ASK;   /* -close */
static int g_menu = UI_MENU_AUTO;  /* -menu: the menu bar after a host-key tap (auto) or always */

NORETURN static void vslop_exit(unsigned code)
{
    if (!code && vm_crashed) code = 1;   /* ended while crashed (vm_crash.h): as the old die() */
    host_record_stop();   /* a recording's file finished (ExitProcess runs no atexit handlers) */
    inet_exit();          /* the internal networks' member files */
    att_end();
    closewin_end();
    svc_exit(code);
    if (getenv("VSLOP_DEBUG")) fprintf(stderr, "vslop: exiting, code %u\n", code);   /* a log ends with why, or with a crash line */
    ExitProcess(code);
}

static HANDLE g_evt;
static WHV_PARTITION_HANDLE g_part;
static HWND g_hwnd;

/* -kernel mode: no window; this program's console is the guest's serial port. */
static int g_serial;
static HANDLE con_in, con_out;
static DWORD con_in_mode, con_out_mode;
static int con_in_saved, con_out_saved;

static void console_restore(void)
{
    if (con_in_saved) SetConsoleMode(con_in, con_in_mode);
    if (con_out_saved) SetConsoleMode(con_out, con_out_mode);
    con_in_saved = con_out_saved = 0;
}

static int g_headless;   /* -display none (and -service): no window */
NORETURN static void vslop_exit(unsigned code);   /* every way out: tells a viewer and the service manager first */

void die(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    opts_check_die(b);   /* -check-args: reported, and the check goes on */
    console_restore();
    fprintf(stderr, "%svslop: %s\n", g_serial ? "\n" : "", b);
    if (!g_serial && !g_headless) MessageBoxA(NULL, b, "vslop", MB_ICONERROR);
    vslop_exit(1);
}
/* WP-G (SECURITY.md SEC-009): something during the run vslop cannot get
 * past - a WHP call failed, the instruction emulator gave up, or an exit
 * vslop does not handle. -on-crash exit (and before the options are read):
 * die() as before. stop: the process stays; every CPU parks at its
 * stopping point (control.c's ctl_held()); the control port, the window
 * (title: CRASHED; Right Ctrl+R, the host key, resets) and -attach stay up for the owner to decide
 * (src/core/vm_crash.h). The caller carries on as if the call had worked
 * and the CPU parks before its next guest entry. */
static void crash(const char *fmt, ...)
{
    char b[400];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (g_on_crash != VM_CRASH_STOP) die("%s", b);
    if (vm_crash_set(b))
        fprintf(stderr, "\nvslop: CRASHED: %s\nvslop: every CPU is stopped; the control port (stat, regs, read, screen,\n"
                        "  snapshot save, reset, poweroff), the window (%s+R resets) and -attach stay up\n", b, UI_HOSTKEY_NAME);
    ctl_plat_kick(1);
}
/* CHECK: a WHP call while the machine runs; a failure is a crash().
 * CHECK_SETUP: creating the partition (vm_create()); a failure ends vslop. */
#define CHECK(x) do { HRESULT _h = (x); if (FAILED(_h)) \
    crash("%s failed: 0x%08lX", #x, (unsigned long)_h); } while (0)
#define CHECK_SETUP(x) do { HRESULT _h = (x); if (FAILED(_h)) \
    die("%s failed: 0x%08lX", #x, (unsigned long)_h); } while (0)

void kick(void)
{
    SetEvent(g_evt);
    LOCK();
    if (g_part) WHvCancelRunVirtualProcessor(g_part, 0, 0);
    UNLOCK();
}

/* kick() for a thread that must not wait for the lock: the 3D renderer's
 * (gpu3d_notify), which a CPU thread may be waiting for with the lock
 * held. CPU 0 out of the guest now if the lock is free; else the timer
 * thread kicks within a millisecond (whoever holds it is in vslop, and
 * CPU 0 passes machine_poll() before it runs the guest again or soon). */
static atom_t kick_later;
static void kick_try(void)
{
    SetEvent(g_evt);
    if (TryEnterCriticalSection(&g_lock)) {
        if (g_part) WHvCancelRunVirtualProcessor(g_part, 0, 0);
        LeaveCriticalSection(&g_lock);
    } else {
        ATOM_XCHG(&kick_later, 1);
    }
}

/* ------------------------------------------------------- host services */
uint64_t host_ns(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000000ULL +
           (uint64_t)(c.QuadPart % f.QuadPart) * 1000000000ULL / (uint64_t)f.QuadPart;
}
/* UTC ns since 1970, for the guest agent's time sync (agent_set_clock()) */
static uint64_t host_utc_ns(void)
{
    FILETIME f;
    GetSystemTimePreciseAsFileTime(&f);   /* 100 ns since 1601 */
    uint64_t t = (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime;
    return (t - 116444736000000000ull) * 100u;
}
/* Stops while the host sleeps or hibernates (QueryPerformanceCounter may
 * not): the guest agent's host-sleep check (agent_set_awake_clock()) */
static uint64_t host_awake_ns(void)
{
    /* looked up: MinGW declares it only for _WIN32_WINNT >= 0x0601 (Windows 7) */
    typedef BOOL (WINAPI *Quit)(PULONGLONG);
    static Quit q;
    static int looked;
    if (!looked) {
        HMODULE k = GetModuleHandleA("kernel32.dll");
        q = k ? (Quit)(void (*)(void))GetProcAddress(k, "QueryUnbiasedInterruptTime") : NULL;
        looked = 1;
    }
    ULONGLONG t = 0;
    if (!q || !q(&t)) return host_ns();
    return (uint64_t)t * 100u;   /* 100 ns units */
}
void host_time(HostTime *t)
{
    SYSTEMTIME s;
    if (g_rtc_utc) GetSystemTime(&s); else GetLocalTime(&s);
    t->year = s.wYear; t->month = s.wMonth; t->day = s.wDay; t->dow = s.wDayOfWeek;
    t->hour = s.wHour; t->min = s.wMinute; t->sec = s.wSecond;
}
void host_sleep_ms(uint32_t ms) { Sleep(ms); }

int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    HANDLE h = CreateFileA(path, GENERIC_READ | (rw ? GENERIC_WRITE : 0), FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    /* In use elsewhere: refused, not opened read-only (it was, silently, up
     * to 2026-12-19: the guest then saw every write fail) */
    if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) { *ro = HOST_OPEN_BUSY; return 0; }
    if (h == INVALID_HANDLE_VALUE && rw) {   /* no write permission: read-only, the caller says so */
        h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        *ro = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? HOST_OPEN_BUSY : 1;
    }
    if (h == INVALID_HANDLE_VALUE) return 0;
    *f = h;
    return 1;
}
uint64_t host_size(HostFile f)
{
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz)) return 0;
    return (uint64_t)sz.QuadPart;
}
int host_path_exists(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }
static int host_seek(HostFile f, uint64_t off)
{
    LARGE_INTEGER p;
    p.QuadPart = (LONGLONG)off;
    return SetFilePointerEx(f, p, NULL, FILE_BEGIN) != 0;
}
/* A failed disk read or write reaches the guest only as a disk error, which
 * guests often retry quietly; say so on the console (first 10, then every
 * 1000th), with Windows' reason, e.g. a full host drive. */
static void host_io_failed(const char *what, uint64_t off, uint32_t n, DWORD got)
{
    static unsigned count;
    DWORD e = GetLastError();
    if (++count > 10 && count % 1000) return;
    char msg[256] = "";
    if (FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, msg, sizeof msg, NULL))
        msg[strcspn(msg, "\r\n")] = 0;
    fprintf(stderr, "vslop: disk %s of %u bytes at offset %llu failed (%u done): error %lu %s [%u so far]\n",
            what, (unsigned)n, (unsigned long long)off, (unsigned)got, (unsigned long)e, msg, count);
}
/* host_io_error(): the kind of the last failure on this thread */
#ifdef _MSC_VER
static __declspec(thread) int host_ioerr;
#else
static __thread int host_ioerr;
#endif
#ifndef ERROR_NO_SUCH_DEVICE
#define ERROR_NO_SUCH_DEVICE 433L          /* winerror.h; older MinGW headers lack these two */
#endif
#ifndef ERROR_DEVICE_HARDWARE_ERROR
#define ERROR_DEVICE_HARDWARE_ERROR 483L
#endif
static int host_ioerr_set(DWORD e)
{
    switch (e) {
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: case ERROR_FILE_TOO_LARGE: host_ioerr = HOST_IO_FULL; break;
    /* the drive or share went away (removed, powered off, disconnected) */
    case ERROR_DEVICE_NOT_CONNECTED: case ERROR_NOT_READY: case ERROR_FILE_INVALID: case ERROR_DEV_NOT_EXIST:
    case ERROR_NO_SUCH_DEVICE: case ERROR_DEVICE_REMOVED: case ERROR_NETNAME_DELETED: case ERROR_BAD_NETPATH:
    case ERROR_UNEXP_NET_ERR: case ERROR_NETWORK_UNREACHABLE: case ERROR_VC_DISCONNECTED: case ERROR_DEVICE_HARDWARE_ERROR:
    case ERROR_IO_DEVICE: case ERROR_MEDIA_CHANGED: case ERROR_NO_MEDIA_IN_DRIVE: case ERROR_WRONG_DISK:
        host_ioerr = HOST_IO_GONE; break;
    default: host_ioerr = HOST_IO_OTHER; break;
    }
    return 0;
}
int host_file_id(HostFile f, uint64_t id[2])
{
    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(f, &fi)) return 0;
    id[0] = fi.dwVolumeSerialNumber;
    id[1] = (uint64_t)fi.nFileIndexHigh << 32 | fi.nFileIndexLow;
    return 1;
}
int host_io_error(void) { int e = host_ioerr; host_ioerr = HOST_IO_OK; return e; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    DWORD got = 0;
    if (host_seek(f, off) && ReadFile(f, buf, n, &got, NULL) && got == n) return 1;
    DWORD e = GetLastError();
    host_io_failed("read", off, n, got);
    if (e == ERROR_SUCCESS || e == ERROR_HANDLE_EOF) { host_ioerr = HOST_IO_OTHER; return 0; }   /* past the end */
    return host_ioerr_set(e);
}
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    DWORD got = 0;
    if (host_seek(f, off) && WriteFile(f, buf, n, &got, NULL) && got == n) return 1;
    DWORD e = GetLastError();
    host_io_failed("write", off, n, got);
    if (e == ERROR_SUCCESS) e = ERROR_HANDLE_DISK_FULL;   /* a short write without an error: no room */
    return host_ioerr_set(e);
}
/* A UTF-8 path as UTF-16 (the process code page is UTF-8, src/vslop.manifest,
 * but the W functions are explicit). 0 = too long or invalid. */
static int host_wpath(const char *path, WCHAR *w, int wn)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w, wn) > 0;
}
uint64_t host_free_space(const char *path, char *vol, size_t voln)
{
    WCHAR w[MAX_PATH + 1], root[MAX_PATH + 1];
    ULARGE_INTEGER avail;
    if (vol && voln) snprintf(vol, voln, "the drive holding %s", path);
    if (!host_wpath(path, w, MAX_PATH + 1)) return UINT64_MAX;
    if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) {   /* a file not made yet (a snapshot): its folder */
        WCHAR *sl = wcsrchr(w, L'\\'), *sl2 = wcsrchr(w, L'/');
        if (sl2 && (!sl || sl2 > sl)) sl = sl2;
        if (sl) sl[1] = 0; else wcscpy(w, L".");
    }
    if (!GetVolumePathNameW(w, root, MAX_PATH + 1)) return UINT64_MAX;
    if (vol && voln) WideCharToMultiByte(CP_UTF8, 0, root, -1, vol, (int)voln, NULL, NULL);
    if (!GetDiskFreeSpaceExW(root, &avail, NULL, NULL)) return UINT64_MAX;
    return (uint64_t)avail.QuadPart;
}
int host_punch(HostFile f, uint64_t off, uint64_t n)
{
    DWORD ret;
    if (!n) return 1;
    /* sparse first: on a file that is not, FSCTL_SET_ZERO_DATA writes zeros
     * and frees nothing. Setting it again is harmless. */
    if (!DeviceIoControl(f, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL)) return host_ioerr_set(GetLastError());
    FILE_ZERO_DATA_INFORMATION z;
    z.FileOffset.QuadPart = (LONGLONG)off;
    z.BeyondFinalZero.QuadPart = (LONGLONG)(off + n);
    if (!DeviceIoControl(f, FSCTL_SET_ZERO_DATA, &z, sizeof z, NULL, 0, &ret, NULL)) return host_ioerr_set(GetLastError());
    return 1;
}
/* the allocated ranges added up (a file that is not sparse is one range) */
uint64_t host_alloc_size(HostFile f)
{
    FILE_ALLOCATED_RANGE_BUFFER in, out[64];
    uint64_t size = host_size(f), total = 0;
    in.FileOffset.QuadPart = 0;
    for (int guard = 0; guard < 100000 && (uint64_t)in.FileOffset.QuadPart < size; guard++) {
        in.Length.QuadPart = (LONGLONG)(size - (uint64_t)in.FileOffset.QuadPart);
        DWORD got = 0;
        BOOL ok = DeviceIoControl(f, FSCTL_QUERY_ALLOCATED_RANGES, &in, sizeof in, out, sizeof out, &got, NULL);
        if (!ok && GetLastError() != ERROR_MORE_DATA) return size;
        DWORD n = got / sizeof out[0];
        for (DWORD i = 0; i < n; i++) total += (uint64_t)out[i].Length.QuadPart;
        if (ok || !n) break;
        in.FileOffset.QuadPart = out[n - 1].FileOffset.QuadPart + out[n - 1].Length.QuadPart;
    }
    return total;
}
int host_truncate(HostFile f, uint64_t size)
{
    return host_seek(f, size) && SetEndOfFile(f) ? 1 : host_ioerr_set(GetLastError());
}
int host_flush(HostFile f) { return FlushFileBuffers(f) ? 1 : host_ioerr_set(GetLastError()); }

void host_close(HostFile f) { CloseHandle(f); }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx)
{
    char pat[MAX_PATH + 4];
    WIN32_FIND_DATAA fd;
    if (snprintf(pat, sizeof pat, "%s\\*", dir) >= (int)sizeof pat) return 0;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !fn(ctx, fd.cFileName)) break;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 1;
}
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    /* AUD-13: a random temp name, CREATE_NEW (fails on any existing file or
     * link) and opened without following a reparse point: a pre-planted
     * NAME.new symlink/junction must never be written through. */
    char tmp[MAX_PATH + 16];
    uint8_t rnd[4];
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 16 && h == INVALID_HANDLE_VALUE; i++) {
        if (!host_random(rnd, sizeof rnd)) return 0;
        if (snprintf(tmp, sizeof tmp, "%s.%02x%02x%02x%02x.new", path, rnd[0], rnd[1], rnd[2], rnd[3]) >= (int)sizeof tmp) return 0;
        h = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    }
    if (h == INVALID_HANDLE_VALUE) return host_ioerr_set(GetLastError());
    DWORD got = 0, e = 0;
    BOOL ok = TRUE;
    for (int i = 0; ok && i < nv; i++)
        for (size_t at = 0; ok && at < v[i].n; at += got) {   /* WriteFile() takes a DWORD at a time */
            DWORD step = cb ? HOST_SAVE_STEP : HOST_SAVE_CHUNK;
            DWORD k = v[i].n - at < step ? (DWORD)(v[i].n - at) : step;
            got = 0;
            ok = WriteFile(h, (const uint8_t *)v[i].p + at, k, &got, NULL) && got == k;
            if (ok && cb) cb(ctx, k);
        }
    ok = ok && FlushFileBuffers(h);
    if (!ok) e = GetLastError() ? GetLastError() : ERROR_HANDLE_DISK_FULL;
    if (!CloseHandle(h) && ok) { ok = FALSE; e = GetLastError(); }
    if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
    if (ok) e = GetLastError();
    DeleteFileA(tmp);
    return host_ioerr_set(e);
}

/* ------------------------------------------- host sockets (-net user) */
/* -net user: CPU 0 looks at the NAT's host sockets in net_poll(), which
 * runs when CPU 0 leaves the guest. Before, only the timer thread made that
 * happen, every Sleep(1): 1-2 ms, and 15.6 ms whenever Windows 11 throttles
 * the timer of a process whose window is hidden. Each reply from the
 * internet waited for it (ping to 1.1.1.1 on WHP, 2026-12-18: median
 * 2.9 ms, 90% 9.4 ms, worst 16.6 ms, where the host has about 1.7 ms).
 * Now every NAT socket signals g_net_evt (WSAEventSelect) when data, a
 * connection or room to send arrives, and so does every ping reply
 * (RegisterWaitForSingleObject on its event); net_watch_thread() kicks
 * CPU 0 right then. Winsock signals FD_READ again only after the next
 * recv(), so a socket the NAT is not reading (the guest's side is full)
 * does not keep waking it, and the kicks come at once while the NAT's
 * token bucket allows (net_watch_news(), net_user.h NU_POLL_GAP), then at
 * its rate.
 * With every socket watched, the timer thread no longer kicks CPU 0 every
 * millisecond while connections are open (about 540 cancels a second on
 * an idle DEV VM, 2026-12-26); it kicks when net_next_at() says one of the
 * NAT's timers is due. A socket or ping that cannot be watched brings the
 * 1 ms polling back (net_watch_lost()). */
static HANDLE g_net_evt;      /* auto-reset; NULL: the timer thread's polling only */
static HANDLE net_hrt;        /* high-resolution waitable timer (Windows 10 1803+), or NULL */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static void net_sleep_ns(uint64_t ns)
{
    if (net_hrt) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(ns / 100 + 1);   /* relative, 100 ns units */
        if (SetWaitableTimer(net_hrt, &due, 0, NULL, NULL, FALSE)) { WaitForSingleObject(net_hrt, 50); return; }
    }
    Sleep(1);
}
static DWORD WINAPI net_watch_thread(LPVOID unused)
{
    (void)unused;
    while (!g_quit) {
        if (WaitForSingleObject(g_net_evt, 200) != WAIT_OBJECT_0) continue;
        uint64_t ns;
        while (!g_quit && (ns = net_watch_news(host_ns())) != 0) net_sleep_ns(ns);   /* a flood: the bucket's rate */
        kick();
    }
    return 0;
}
int host_net_init(void)
{
    static int done;   /* once for every card's NAT: one event, one watching thread */
    if (done) return 1;
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return 0;
    done = 1;
    /* looked up: MinGW declares it only for _WIN32_WINNT >= 0x0600 */
    typedef HANDLE (WINAPI *CreateWTEx)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
    HMODULE k = GetModuleHandleA("kernel32.dll");
    CreateWTEx cw = k ? (CreateWTEx)(void (*)(void))GetProcAddress(k, "CreateWaitableTimerExW") : NULL;
    net_hrt = cw ? cw(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS) : NULL;
    g_net_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (g_net_evt && !CreateThread(NULL, 0, net_watch_thread, NULL, 0, NULL)) { CloseHandle(g_net_evt); g_net_evt = NULL; }
    if (g_net_evt) net_watch_set(kick);
    return 1;
}
/* A new NAT socket signals g_net_evt from now on (closesocket() ends it). */
static void net_watch(SOCKET s, long what)
{
    if (g_net_evt && WSAEventSelect(s, g_net_evt, what) != 0) net_watch_lost();   /* the timer thread polls again */
}
static struct sockaddr_in sin_of(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    return a;
}
static intptr_t sock_nb(SOCKET s)
{
    u_long one = 1;
    if (s == INVALID_SOCKET) return -1;
    if (ioctlsocket(s, FIONBIO, &one) != 0) { closesocket(s); return -1; }
    return (intptr_t)s;
}
intptr_t host_tcp_connect(uint32_t ip, uint16_t port)
{
    intptr_t s = sock_nb(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (s == -1) return -1;
    BOOL nd = TRUE;
    setsockopt((SOCKET)s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
    net_watch((SOCKET)s, FD_READ | FD_WRITE | FD_CONNECT | FD_CLOSE);
    struct sockaddr_in a = sin_of(ip, port);
    if (connect((SOCKET)s, (struct sockaddr *)&a, sizeof a) != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket((SOCKET)s); return -1;
    }
    return s;
}
intptr_t host_udp_open(void)
{
    intptr_t s = sock_nb(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (s != -1) net_watch((SOCKET)s, FD_READ);
    return s;
}
int host_sock_send(intptr_t s, const void *p, int n)
{
    int k = send((SOCKET)s, (const char *)p, n, 0);
    if (k >= 0) return k;
    return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
}
int host_sock_recv(intptr_t s, void *p, int n)
{
    int k = recv((SOCKET)s, (char *)p, n, 0);
    if (k >= 0) return k;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -1 : -2;
}
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in a = sin_of(ip, port);
    return sendto((SOCKET)s, (const char *)p, n, 0, (struct sockaddr *)&a, sizeof a);
}
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in a;
    int al = sizeof a;
    int k = recvfrom((SOCKET)s, (char *)p, n, 0, (struct sockaddr *)&a, &al);
    /* WSAECONNRESET: an earlier datagram got "port unreachable"; nothing to read */
    if (k < 0 || a.sin_family != AF_INET) return -1;
    *ip = ntohl(a.sin_addr.s_addr); *port = ntohs(a.sin_port);
    return k;
}
/* IPv6 (net_ip6.h): the same with AF_INET6 sockets carrying IPv6 only. */
static struct sockaddr_in6 sin6_of(const uint8_t ip[16], uint16_t port)
{
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6; memcpy(&a.sin6_addr, ip, 16); a.sin6_port = htons(port);
    return a;
}
static intptr_t sock6_nb(int type, int proto)
{
    SOCKET s = socket(AF_INET6, type, proto);
    DWORD one = 1;
    if (s != INVALID_SOCKET && setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&one, sizeof one) != 0) { closesocket(s); return -1; }
    return sock_nb(s);
}
intptr_t host_tcp_connect6(const uint8_t ip[16], uint16_t port)
{
    intptr_t s = sock6_nb(SOCK_STREAM, IPPROTO_TCP);
    if (s == -1) return -1;
    BOOL nd = TRUE;
    setsockopt((SOCKET)s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
    net_watch((SOCKET)s, FD_READ | FD_WRITE | FD_CONNECT | FD_CLOSE);
    struct sockaddr_in6 a = sin6_of(ip, port);
    if (connect((SOCKET)s, (struct sockaddr *)&a, sizeof a) != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        int e = WSAGetLastError();
        closesocket((SOCKET)s);
        return e == WSAENETUNREACH || e == WSAEHOSTUNREACH ? -2 : -1;
    }
    return s;
}
intptr_t host_udp_open6(void)
{
    intptr_t s = sock6_nb(SOCK_DGRAM, IPPROTO_UDP);
    if (s != -1) net_watch((SOCKET)s, FD_READ);
    return s;
}
int host_sock_sendto6(intptr_t s, const void *p, int n, const uint8_t ip[16], uint16_t port)
{
    struct sockaddr_in6 a = sin6_of(ip, port);
    int k = sendto((SOCKET)s, (const char *)p, n, 0, (struct sockaddr *)&a, sizeof a);
    if (k >= 0) return k;
    int e = WSAGetLastError();
    return e == WSAENETUNREACH || e == WSAEHOSTUNREACH ? -2 : -1;
}
int host_sock_recvfrom6(intptr_t s, void *p, int n, uint8_t ip[16], uint16_t *port)
{
    struct sockaddr_in6 a;
    int al = sizeof a;
    int k = recvfrom((SOCKET)s, (char *)p, n, 0, (struct sockaddr *)&a, &al);
    if (k < 0 || a.sin6_family != AF_INET6) return -1;
    memcpy(ip, &a.sin6_addr, 16); *port = ntohs(a.sin6_port);
    return k;
}
/* Ping with the ICMP helper API (IcmpSendEcho2): no administrator rights.
 * Each request in flight has its own reply buffer and event; the reply's
 * data comes back without the ICMP header, which is rebuilt from the
 * guest's identifier and sequence. */
#define PING_MAX 16
static HANDLE ping_h = INVALID_HANDLE_VALUE;
static int ping_tried;
static struct {
    HANDLE ev, wait; int busy; uint8_t id[2], seq[2];   /* wait: tells net_watch_thread() (g_net_evt) */
    uint64_t reply[(sizeof(ICMP_ECHO_REPLY) + 1480 + 8 + 64) / 8 + 1];   /* aligned: holds pointers */
} ping_q[PING_MAX];
static VOID CALLBACK ping_done(PVOID unused, BOOLEAN timed_out)
{
    (void)unused; (void)timed_out;
    SetEvent(g_net_evt);
}
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n)
{
    if (!ping_tried) {
        ping_tried = 1;
        ping_h = IcmpCreateFile();
        for (int i = 0; i < PING_MAX && ping_h != INVALID_HANDLE_VALUE; i++)
            if (!(ping_q[i].ev = CreateEventA(NULL, TRUE, FALSE, NULL))) { IcmpCloseHandle(ping_h); ping_h = INVALID_HANDLE_VALUE; }
    }
    if (ping_h == INVALID_HANDLE_VALUE) return -1;
    if (n < 8 || n - 8 > 1480) return 0;
    for (int i = 0; i < PING_MAX; i++) {
        if (ping_q[i].busy) continue;
        ResetEvent(ping_q[i].ev);
        memcpy(ping_q[i].id, icmp + 4, 2); memcpy(ping_q[i].seq, icmp + 6, 2);
        DWORD r = IcmpSendEcho2(ping_h, ping_q[i].ev, NULL, NULL, htonl(ip), (LPVOID)(icmp + 8), (WORD)(n - 8),
                                NULL, ping_q[i].reply, (DWORD)sizeof ping_q[i].reply, 4000);
        if (r || GetLastError() == ERROR_IO_PENDING) {
            ping_q[i].busy = 1;
            ping_q[i].wait = NULL;
            if (g_net_evt && !RegisterWaitForSingleObject(&ping_q[i].wait, ping_q[i].ev, ping_done, NULL, INFINITE, WT_EXECUTEONLYONCE))
                net_watch_lost();   /* this reply unheard: the timer thread polls again */
        }
        return 0;
    }
    return 0;   /* all 16 in flight: drop this one, as a busy network would */
}
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max)
{
    for (int i = 0; i < PING_MAX; i++) {
        if (!ping_q[i].busy || WaitForSingleObject(ping_q[i].ev, 0) != WAIT_OBJECT_0) continue;
        ping_q[i].busy = 0;
        if (ping_q[i].wait) { UnregisterWait(ping_q[i].wait); ping_q[i].wait = NULL; }   /* done once; ERROR_IO_PENDING is fine */
        if (!IcmpParseReplies(ping_q[i].reply, (DWORD)sizeof ping_q[i].reply)) continue;   /* timed out */
        ICMP_ECHO_REPLY *r = (ICMP_ECHO_REPLY *)ping_q[i].reply;
        if (r->Status != IP_SUCCESS || 8 + (int)r->DataSize > max) continue;
        icmp[0] = 0; icmp[1] = 0; icmp[2] = icmp[3] = 0;
        memcpy(icmp + 4, ping_q[i].id, 2); memcpy(icmp + 6, ping_q[i].seq, 2);
        memcpy(icmp + 8, r->Data, r->DataSize);
        *ip = ntohl(r->Address);
        return 8 + (int)r->DataSize;
    }
    return -1;
}
int host_ping_busy(void)
{
    for (int i = 0; i < PING_MAX; i++) if (ping_q[i].busy) return 1;
    return 0;
}
void host_sock_shutdown(intptr_t s) { shutdown((SOCKET)s, SD_SEND); }
void host_sock_close(intptr_t s) { closesocket((SOCKET)s); }
/* select(), not WSAPoll(): WSAPoll does not report a failed connect() on
 * older Windows 10 builds; select() reports it in the exception set. */
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    static fd_set r, w, e;   /* 8 KB each: static; the device lock serialises callers */
    int total = 0;
    for (int at = 0; at < n; at += FD_SETSIZE) {   /* any number: FD_SETSIZE at a time, no waiting */
        int m = n - at < FD_SETSIZE ? n - at : FD_SETSIZE;
        const intptr_t *ss = s + at;
        FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&e);
        for (int i = 0; i < m; i++) {
            if (want[at + i] & 1) FD_SET((SOCKET)ss[i], &r);
            if (want[at + i] & 2) { FD_SET((SOCKET)ss[i], &w); FD_SET((SOCKET)ss[i], &e); }
        }
        struct timeval tv = { 0, 0 };
        int k = select(0, &r, &w, &e, &tv);
        for (int i = 0; i < m; i++)
            got[at + i] = (uint8_t)(k > 0 ? ((FD_ISSET((SOCKET)ss[i], &r) ? 1 : 0) | (FD_ISSET((SOCKET)ss[i], &w) ? 2 : 0) |
                                             (FD_ISSET((SOCKET)ss[i], &e) ? 4 : 0)) : 0);
        if (k > 0) total += k;
    }
    return total;
}
uint32_t host_dns_server(void)
{
    ULONG sz = 0;
    uint32_t ip = 0;
    if (GetNetworkParams(NULL, &sz) != ERROR_BUFFER_OVERFLOW) return 0;
    FIXED_INFO *fi = (FIXED_INFO *)malloc(sz);
    if (fi && GetNetworkParams(fi, &sz) == NO_ERROR) {
        unsigned long a = inet_addr(fi->DnsServerList.IpAddress.String);
        if (a != INADDR_NONE) ip = ntohl(a);
    }
    free(fi);
    return ip;
}

/* listening ports (-control, -serial tcp:/pipe:): sockets, named pipes,
 * threads, randomness: src/host/host_win.c (host_pipe_owner: the SID the
 * pipes' access list names, -attach-owner). Shared folders (-share), the host file system one
 * checked name at a time: src/host/host_fs_win.c. */
extern const char *host_pipe_owner;

/* GDB stub (gdbstub.h): what this partition can intercept, per-CPU state */
static WHV_EXTENDED_VM_EXITS whp_ext;     /* the extended exits vm_create got */
static int whp_exc_ok;                    /* #BP/#DB can exit to us (ExceptionExit) */
static volatile UINT64 whp_exc_bitmap;    /* the exceptions intercepted now */
typedef struct {
    int tf_ours, tf_guest, dr_ours; UINT64 guest_dr[5];
    int inj;                 /* the guest's own #BP/#DB handed back by method inj (whp_give_back()), -1 none */
    unsigned inj_vec; UINT64 inj_rip; int inj_at;
} WhpDbg;
static WhpDbg whp_dbg[64];
static void whp_exception(UINT32 vp, const WHV_RUN_VP_EXIT_CONTEXT *ex);
static void whp_give_back(UINT32 vp, int from);
static void whp_bad_vp_state(UINT32 vp);
static int gdb_trace_inj(void) { static int seen, on; return debug_on("gdb", &seen, &on); }   /* VSLOP_DEBUG=gdb */

/* ------------------------------------------------------------- registers */
static const WHV_REGISTER_NAME RN[14] = {
    WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
    WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
    WHvX64RegisterRip, WHvX64RegisterRflags,
    WHvX64RegisterEs, WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs };

void regs_get(struct Regs *r)
{
    WHV_REGISTER_VALUE v[14];
    memset(v, 0, sizeof v);
    CHECK(WHvGetVirtualProcessorRegisters(g_part, 0, RN, 14, v));
    uint64_t *q = &r->rax;
    for (int i = 0; i < 10; i++) q[i] = v[i].Reg64;
    r->es = seg_from_whp(v[10].Segment); r->cs = seg_from_whp(v[11].Segment);
    r->ss = seg_from_whp(v[12].Segment); r->ds = seg_from_whp(v[13].Segment);
}
void regs_set(const struct Regs *r)
{
    WHV_REGISTER_VALUE v[14];
    memset(v, 0, sizeof v);
    const uint64_t *q = &r->rax;
    for (int i = 0; i < 10; i++) v[i].Reg64 = q[i];
    v[10].Segment = seg_to_whp(r->es); v[11].Segment = seg_to_whp(r->cs);
    v[12].Segment = seg_to_whp(r->ss); v[13].Segment = seg_to_whp(r->ds);
    CHECK(WHvSetVirtualProcessorRegisters(g_part, 0, RN, 14, v));
}

/* ------------------------------------------------ interrupt injection */
/* Without APIC emulation a PIC interrupt goes in through the pending-
 * interruption register. With it, as an "ExtInt" pending event: the virtual
 * wire through CPU 0's LINT0 (set up in vm_create()), as QEMU's WHPX does.
 * Through the pending-interruption register the APIC would mark the vector
 * in service and, as DOS acknowledges only the PIC, block every later one
 * (owner's test 2026-12-15: one key, then nothing). */
/* With the APIC, readiness is not read from the pending-event register
 * (with that, FreeDOS got one key and no more): as in QEMU, vslop asks for an
 * interrupt-window exit and injects after it, when the hypervisor - which
 * knows the local APIC's state - has said an external interrupt can go in. */
static int win_ready;
/* set VSLOP_DEBUG=intr to log the first few hundred injection decisions */
static int intr_dbg, intr_seen;
static int intr_left = 400;   /* lines still to log; each keyboard interrupt adds 300 */
static int intr_log(void)
{
    return debug_on("intr", &intr_seen, &intr_dbg) && intr_left > 0 && intr_left--;
}
int hv_intr_ready(void)
{
    WHV_REGISTER_NAME nm[4] = { WHvX64RegisterRflags, WHvRegisterInterruptState,
                                WHvRegisterPendingInterruption, WHvRegisterPendingEvent };
    WHV_REGISTER_VALUE v[4];
    memset(v, 0, sizeof v);
    CHECK(WHvGetVirtualProcessorRegisters(g_part, 0, nm, 4, v));
    int ok = (v[0].Reg64 & 0x200) && !(v[1].Reg64 & 1) && !(v[2].Reg64 & 1);
    if (g_apic) ok = ok && win_ready;
    if (intr_log())
        fprintf(stderr, "intr: ready=%d if=%d shadow=%d pending-int=%llx pending-event=%llx window=%d\n", ok,
                (int)((v[0].Reg64 >> 9) & 1), (int)(v[1].Reg64 & 1), (unsigned long long)v[2].Reg64,
                (unsigned long long)v[3].Reg64, win_ready);
    return ok;
}
void hv_intr_inject(uint8_t vec)
{
    /* WHV_X64_PENDING_INTERRUPTION_REGISTER: InterruptionPending is bit 0,
     * InterruptionType bits 1-3 (0 = external interrupt), InterruptionVector
     * bits 16-31. Checked against winhvplatformdefs.h; see WHP_VERIFY.md. */
    WHV_REGISTER_NAME pn = WHvRegisterPendingInterruption;
    WHV_REGISTER_VALUE pvv;
    memset(&pvv, 0, sizeof pvv);
    if (g_apic) {
        pn = WHvRegisterPendingEvent;
        pvv.ExtIntEvent.EventPending = 1;
        pvv.ExtIntEvent.EventType = WHvX64PendingEventExtInt;
        pvv.ExtIntEvent.Vector = vec;
        win_ready = 0;
    } else {
        pvv.Reg64 = 1ULL | ((uint64_t)vec << 16);
    }
    if (intr_log()) fprintf(stderr, "intr: inject vector %02X\n", vec);
    if (intr_dbg > 0 && vec == 0x09) intr_left = 300;   /* follow what the guest does with a key */
    CHECK(WHvSetVirtualProcessorRegisters(g_part, 0, &pn, 1, &pvv));
    if (g_apic) {
        /* With APIC emulation the hypervisor runs HLT itself and keeps the
         * CPU halted until its local APIC has something; an ExtInt event does
         * not count, so the CPU would sleep on with the interrupt pending
         * (owner's trace 2026-12-15: BIOS keyboard wait, timer never taken).
         * Clear the halt as the interrupt's arrival would; RIP is already
         * past the HLT. */
        WHV_REGISTER_NAME an = WHvRegisterInternalActivityState;
        WHV_REGISTER_VALUE av;
        memset(&av, 0, sizeof av);
        CHECK(WHvGetVirtualProcessorRegisters(g_part, 0, &an, 1, &av));
        if (av.InternalActivity.HaltSuspend) {
            av.InternalActivity.HaltSuspend = 0;
            CHECK(WHvSetVirtualProcessorRegisters(g_part, 0, &an, 1, &av));
            if (intr_log()) fprintf(stderr, "intr: woke CPU 0 from HLT\n");
        }
    }
}
void hv_intr_window(void)
{
    /* X64-prefixed name: the only spelling the MinGW-w64 headers have, and
     * present in the MSVC SDK too. See WHP_VERIFY.md item 1. */
    WHV_REGISTER_NAME dn = WHvX64RegisterDeliverabilityNotifications;
    WHV_REGISTER_VALUE dv;
    memset(&dv, 0, sizeof dv);
    dv.Reg64 = 2;  /* InterruptNotification */
    CHECK(WHvSetVirtualProcessorRegisters(g_part, 0, &dn, 1, &dv));
}

/* Only ever called on a vCPU fresh from vm_create(), so CR3, CR4 and EFER
 * are still at their reset value of zero and are left alone. */
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{
    static const WHV_REGISTER_NAME nm[19] = {
        WHvX64RegisterCs, WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterSs,
        WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterGdtr, WHvX64RegisterIdtr,
        WHvX64RegisterCr0, WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterRsi,
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRdi };
    WHV_REGISTER_VALUE v[19];
    memset(v, 0, sizeof v);
    for (int i = 0; i < 6; i++) {
        v[i].Segment.Base = 0;
        v[i].Segment.Limit = 0xFFFFFFFFu;
        v[i].Segment.Selector = i ? 0x18 : 0x10;
        /* type (code Bh / data 3h), non-system, present, 32-bit, 4K granular */
        v[i].Segment.Attributes = i ? 0xC093 : 0xC09B;
    }
    v[6].Table.Base = gdt_base; v[6].Table.Limit = gdt_limit;
    v[7].Table.Base = 0; v[7].Table.Limit = 0;
    v[8].Reg64 = 0x11;   /* CR0: PE + ET */
    v[9].Reg64 = eip;
    v[10].Reg64 = 2;     /* RFLAGS: interrupts off */
    v[11].Reg64 = esi;
    CHECK(WHvSetVirtualProcessorRegisters(g_part, 0, nm, 19, v));
}

/* ------------------------------------------------------------- VM + loop */
/* Nested virtualization (-nested; off by default): let the guest run its
 * own hypervisor (KVM, Hyper-V). One
 * partition property, set before WHvSetupPartition(); the hypervisor then
 * gives the guest VT-x or AMD-V and implements the VMX/SVM instructions and
 * MSRs itself. Needs the hypervisor's local APIC (WHP refuses the partition
 * otherwise) and a Windows that offers it: Intel on Windows 10 and later,
 * AMD on Windows 11 / Server 2022 and later. docs/WHP_VERIFY.md item 8.
 * Refused: an error (it was asked for by name). */
static void nested_enable(WHV_PARTITION_HANDLE p)
{
    static int told;
    WHV_CAPABILITY cap;
    WHV_PARTITION_PROPERTY pp;
    const char *vendor = "unknown";
    memset(&cap, 0, sizeof cap);
    if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeProcessorVendor, &cap, sizeof cap, NULL)))
        vendor = cap.ProcessorVendor == WHvProcessorVendorIntel ? "Intel"
               : cap.ProcessorVendor == WHvProcessorVendorAmd ? "AMD"
               : cap.ProcessorVendor == WHvProcessorVendorHygon ? "Hygon" : "unknown";
    /* NestedVirtSupport is bit 6 of the second feature bank (newer SDK
     * headers name it; older MinGW-w64 ones do not, hence the number). */
    int bank1 = -1;   /* -1: this Windows cannot say */
    memset(&cap, 0, sizeof cap);
    if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeProcessorFeaturesBanks, &cap, sizeof cap, NULL)) &&
        cap.ProcessorFeaturesBanks.BanksCount >= 2)
        bank1 = (int)((cap.ProcessorFeaturesBanks.AsUINT64[1] >> 6) & 1);
    memset(&pp, 0, sizeof pp);
    pp.NestedVirtualization = TRUE;
    HRESULT hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeNestedVirtualization, &pp, sizeof pp);
    if (FAILED(hr))
        die("-nested: this Windows refused nested virtualization (0x%08lX; CPU %s, NestedVirtSupport %s).\n"
            "Needed: Intel VT-x with EPT on Windows 10 or later, or AMD on Windows 11 / Server 2022 or later",
            (unsigned long)hr, vendor, bank1 < 0 ? "not reported" : bank1 ? "1" : "0");
    if (!told++)
        fprintf(stderr, "vslop: nested virtualization: on (CPU %s, NestedVirtSupport %s)\n",
                vendor, bank1 < 0 ? "not reported" : bank1 ? "1" : "0");
}

/* Hyper-V enlightenments (-hyperv; off by default; core/cpu_hyperv.h):
 * the hypervisor implements them itself once the partition's synthetic
 * processor features name them, set before WHvSetupPartition() (Windows
 * 11 / Server 2022, build 20348, and later: QEMU's WHPX does the same).
 * The MinGW-w64 headers this builds with predate the property, so its
 * codes and layout are written here, as in the Windows SDK's
 * WinHvPlatformDefs.h (docs/HYPERV_ENLIGHTENMENTS.md). What this Windows
 * offers is asked first; a named list it cannot give whole refuses to
 * start, "on" leaves the rest out with a note. Narrows vm_opts.hyperv to
 * what the guest gets. Needs g_apic decided. */
#define VSLOP_WHV_CAP_SYNTH_BANKS  ((WHV_CAPABILITY_CODE)0x00001008)          /* WHvCapabilityCodeSyntheticProcessorFeaturesBanks */
#define VSLOP_WHV_PROP_SYNTH_BANKS ((WHV_PARTITION_PROPERTY_CODE)0x0000100C)  /* WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks */
typedef struct { UINT32 BanksCount, Reserved0; UINT64 Bank0; } VslopSynthBanks;   /* WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS, 1 bank */
static int whp_gpup_ramtest(int pages, int guest, char *out, size_t n);   /* gpup ramtest: with the guest RAM code */
static int whp_vmbus_prepare(uint32_t got, uint64_t have);   /* VSLOP_DEBUG=gpup: below, with the other run-time calls */
static void whp_vmbus_start(void);
static void hypercall_exit(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex);
static int whp_vmbus_want, whp_hc_exit;   /* this partition: set up for the VMBus; the hypercall exit taken */
static const char *whp_vmbus_why;         /* why the VMBus is off, when it was asked for */
static void hyperv_enable(WHV_PARTITION_HANDLE p)
{
    static int told;
    if (!vm_opts.hyperv) return;
    VslopSynthBanks cap;
    UINT32 cap_len = 0;
    memset(&cap, 0, sizeof cap);
    HRESULT hr = WHvGetCapability(VSLOP_WHV_CAP_SYNTH_BANKS, &cap, sizeof cap, &cap_len);
    uint64_t have = SUCCEEDED(hr) && cap.BanksCount >= 1 ? cap.Bank0 : 0;
    uint32_t got = 0, dropped = 0;
    char err[300], n1[160], n2[160];
    if (!hv_settle(vm_opts.hyperv, vm_opts.hyperv_named, hv_from_whp_bank(have), g_apic, &got, &dropped, err, sizeof err))
        die("%s (WHP synthetic features 0x%llX%s)", err, (unsigned long long)have,
            FAILED(hr) ? "; this Windows cannot report them: Windows 11 or Server 2022 and later" : "");
    if (got) {
        VslopSynthBanks b;
        memset(&b, 0, sizeof b);
        b.BanksCount = 1;
        b.Bank0 = hv_whp_bank(got);
        if (whp_vmbus_prepare(got, have)) {   /* VSLOP_DEBUG=gpup: HvSignalEvent too; without it if refused */
            b.Bank0 |= HVW_SIGNAL_EVENTS;
            hr = WHvSetPartitionProperty(p, VSLOP_WHV_PROP_SYNTH_BANKS, &b, sizeof b);
            if (FAILED(hr)) {
                whp_vmbus_want = 0;
                whp_vmbus_why = "WHP refused the SignalEvents synthetic feature";
                b.Bank0 &= ~HVW_SIGNAL_EVENTS;
            }
        }
        if (!whp_vmbus_want) hr = WHvSetPartitionProperty(p, VSLOP_WHV_PROP_SYNTH_BANKS, &b, sizeof b);
        if (FAILED(hr)) {
            if (vm_opts.hyperv_named)
                die("-hyperv %s: WHP refused the synthetic features 0x%llX (0x%08lX)", hv_names(got, n1, sizeof n1),
                    (unsigned long long)b.Bank0, (unsigned long)hr);
            vlog(LOG_WARN, "note: -hyperv: WHP refused the synthetic features 0x%llX (0x%08lX): running without them",
                 (unsigned long long)b.Bank0, (unsigned long)hr);
            dropped |= got;
            got = 0;
        }
    }
    vm_opts.hyperv = got;
    if (!told++) {
        if (got) vlog(LOG_NOTE, "Hyper-V enlightenments: %s (WHP synthetic features 0x%llX of 0x%llX)",
                      hv_names(got, n1, sizeof n1), (unsigned long long)hv_whp_bank(got), (unsigned long long)have);
        if (dropped) vlog(LOG_NOTE, "note: -hyperv: left out %s (%s)", hv_names(dropped, n2, sizeof n2),
                          !g_apic ? "no APIC, or not offered by this Windows" : "not offered by this Windows");
    }
}

static void whp_hv_snap_on(void);   /* -hyperv's snapshots: below, with the CPU state */
static void whp_nest_snap_on(void); /* -nested's snapshots: the same */
static int g_cpuid_exits;
static void ap_start(int i);
static void ap_stop(int i);

/* hv_map_ram(): device memory (the framebuffer) mapped as RAM; kept here
 * so that vm_create() can map it again in a fresh partition. It is mapped
 * with dirty-page tracking, so the window can redraw as soon as the guest
 * writes to the screen and not at all while it does not (fb_dirty_rows());
 * a Windows that refuses that gets the plain mapping and a clock-paced
 * window. hv_map_lock: the timer thread queries the dirty pages, so the
 * mappings and g_part change only under it (exclusive), and the query
 * holds it too. Never held while waiting for anything else. A read-only
 * mapping (HV_MAP_READONLY, dev_fw.h's flash) is mapped with the read flag
 * alone and no tracking: the guest's writes to it come back as memory
 * access exits, to the bus, as for unmapped device memory. */
static struct { void *host; uint64_t gpa, size; int dirty, ro; } hv_maps[4];
static CRITICAL_SECTION hv_map_lock;   /* initialised in main(), with g_lock */
static int hv_dirty_off;   /* tracking refused once: not asked for again */
static int hv_map_apply(WHV_PARTITION_HANDLE p, int id)
{
    const WHV_MAP_GPA_RANGE_FLAGS rwx = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute;
    HRESULT hr;
    hv_maps[id].dirty = 0;
    if (hv_maps[id].ro) {
        hr = WHvMapGpaRange(p, hv_maps[id].host, hv_maps[id].gpa, hv_maps[id].size, WHvMapGpaRangeFlagRead);
        if (SUCCEEDED(hr)) return 1;
        fprintf(stderr, "vslop: cannot map device memory read-only at 0x%llX: 0x%08lX\n",
                (unsigned long long)hv_maps[id].gpa, (unsigned long)hr);
        hv_maps[id].size = 0;
        return 0;
    }
    if (!hv_dirty_off) {
        hr = WHvMapGpaRange(p, hv_maps[id].host, hv_maps[id].gpa, hv_maps[id].size,
                            rwx | WHvMapGpaRangeFlagTrackDirtyPages);
        if (SUCCEEDED(hr)) { hv_maps[id].dirty = 1; return 1; }
        hv_dirty_off = 1;
        fprintf(stderr, "vslop: no dirty-page tracking for the display (0x%08lX): the window repaints by the clock\n",
                (unsigned long)hr);
    }
    hr = WHvMapGpaRange(p, hv_maps[id].host, hv_maps[id].gpa, hv_maps[id].size, rwx);
    if (SUCCEEDED(hr)) return 1;
    fprintf(stderr, "vslop: cannot map device memory at 0x%llX: 0x%08lX\n",
            (unsigned long long)hv_maps[id].gpa, (unsigned long)hr);
    hv_maps[id].size = 0;
    return 0;
}
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size)
{
    int ro = (id & HV_MAP_READONLY) != 0;
    id &= ~HV_MAP_READONLY;
    if (id < 0 || id >= 4) return 0;
    EnterCriticalSection(&hv_map_lock);
    if (g_part && hv_maps[id].size) WHvUnmapGpaRange(g_part, hv_maps[id].gpa, hv_maps[id].size);
    hv_maps[id].host = host; hv_maps[id].gpa = gpa; hv_maps[id].size = size; hv_maps[id].dirty = 0; hv_maps[id].ro = ro;
    int ok = 1;
    if (g_part && size) ok = hv_map_apply(g_part, id);
    LeaveCriticalSection(&hv_map_lock);
    return ok;
}
void *host_ram_alloc(uint64_t size)
{
    void *p = VirtualAlloc(NULL, (SIZE_T)size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) die("cannot allocate %llu MB of device memory", (unsigned long long)(size >> 20));
    return p;
}

void vm_create(void)
{
    WHV_PARTITION_HANDLE p;
    WHV_PARTITION_PROPERTY pp;
    memset(&pp, 0, sizeof pp);
    CHECK_SETUP(WHvCreatePartition(&p));
    if (vm_opts.nested) nested_enable(p);
    {
        /* The hypervisor emulates each CPU's local APIC (xAPIC mode), when
         * this Windows can; vslop provides the I/O APIC and the PIC. */
        WHV_CAPABILITY cap;
        memset(&cap, 0, sizeof cap);
        static int told;
        const char *why = "turned off with -noapic";
        HRESULT hr = 0;
        g_apic = 0;
        if (!vm_opts.noapic) {
            hr = WHvGetCapability(WHvCapabilityCodeFeatures, &cap, sizeof cap, NULL);
            why = FAILED(hr) ? "cannot read the hypervisor's features" : "this Windows does not offer it";
            if (SUCCEEDED(hr) && cap.Features.LocalApicEmulation) {
                /* x2APIC (on by default): the hypervisor's local APIC in
                 * x2APIC mode, which also does xAPIC until the guest
                 * switches it over (APIC_BASE bit 10); in x2APIC mode the
                 * guest reaches it through MSRs, which the hypervisor answers
                 * without decoding an instruction (ICR, EOI). Refused (an
                 * older Windows): xAPIC with a note, or a stop if -x2apic on
                 * was asked for. */
                memset(&pp, 0, sizeof pp);
                pp.LocalApicEmulationMode = vm_opts.x2apic ? WHvX64LocalApicEmulationModeX2Apic : WHvX64LocalApicEmulationModeXApic;
                hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeLocalApicEmulationMode, &pp, sizeof pp);
                if (FAILED(hr) && vm_opts.x2apic) {
                    if (vm_opts.x2apic_opt > 0)
                        die("-x2apic on: this Windows refuses the hypervisor's x2APIC mode (0x%08lX); start with -x2apic off",
                            (unsigned long)hr);
                    fprintf(stderr, "vslop: note: this Windows has no x2APIC mode for the local APIC (0x%08lX); xAPIC only\n",
                            (unsigned long)hr);
                    vm_opts.x2apic = 0;
                    pp.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
                    hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeLocalApicEmulationMode, &pp, sizeof pp);
                }
                why = "WHvSetPartitionProperty refused it";
                if (SUCCEEDED(hr)) g_apic = 1;
            }
        }
        if (vm_opts.x2apic && !g_apic) {   /* no local APIC emulation: no x2APIC either */
            if (vm_opts.x2apic_opt > 0) die("-x2apic on needs the hypervisor's local APIC emulation, which is off (%s)", why);
            vm_opts.x2apic = 0;
        }
        if (!told++) {   /* once per run: says which interrupt path the guest gets */
            if (g_apic) fprintf(stderr, "vslop: APIC: on (WHP local APIC emulation%s, %d CPU%s)\n",
                                vm_opts.x2apic ? ", x2APIC" : "", g_ncpu, g_ncpu > 1 ? "s" : "");
            else fprintf(stderr, "vslop: APIC: off, %s (0x%08lX); interrupts through the PIC only\n", why, (unsigned long)hr);
        }
        if (!g_apic && vm_opts.nested)   /* WHP refuses it at WHvSetupPartition */
            die("-nested needs the hypervisor's local APIC emulation, which is off (%s)", why);
        if (!g_apic && g_ncpu > 1) {
            fprintf(stderr, "vslop: more than one CPU needs the APIC; running with one\n");
            g_ncpu = 1;
        }
    }
    whp_vmbus_want = whp_hc_exit = 0;
    whp_vmbus_why = "it needs -hyperv with synic (for example -hyperv on)";
    hyperv_enable(p);
    if (vm_opts.hyperv) whp_hv_snap_on();
    if (vm_opts.nested) whp_nest_snap_on();
    memset(&pp, 0, sizeof pp);
    pp.ProcessorCount = (UINT32)g_ncpu;
    CHECK_SETUP(WHvSetPartitionProperty(p, WHvPartitionPropertyCodeProcessorCount, &pp, sizeof pp));
    {
        /* An operating system must not be told about hardware this machine
         * lacks. Ask to see CPUID for the three leaves that could do so (see
         * the exit handler). Not fatal if this Windows can't: a Linux guest
         * may then need "nolapic" on its command line. */
        WHV_CAPABILITY cap;
        memset(&cap, 0, sizeof cap);
        g_cpuid_exits = 0;
        if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeExtendedVmExits, &cap, sizeof cap, NULL)) &&
            cap.ExtendedVmExits.X64CpuidExit) {
            /* leaf 1, 80000001h, the performance monitoring leaves 0Ah and
             * 80000022h (cpu_pmu.h), the topology leaves (cpu_topo.h), the
             * whole hypervisor range 40000000h-40000010h, and leaf 6 (ARAT,
             * cpu_timer.h) */
            enum { NTOPO = sizeof CPUID_TOPO_LEAVES / sizeof CPUID_TOPO_LEAVES[0] };
            static UINT32 leaves[4 + NTOPO + 17 + 1];
            leaves[0] = 1; leaves[1] = 0x80000001u; leaves[2] = 0xAu; leaves[3] = 0x80000022u;
            for (int i = 0; i < NTOPO; i++) leaves[4 + i] = CPUID_TOPO_LEAVES[i];
            for (int i = 0; i < 17; i++) leaves[4 + NTOPO + i] = 0x40000000u + (UINT32)i;
            leaves[4 + NTOPO + 17] = 6;
            memset(&pp, 0, sizeof pp);
            pp.ExtendedVmExits.X64CpuidExit = 1;
            pp.ExtendedVmExits.X64MsrExit = cap.ExtendedVmExits.X64MsrExit;
            pp.ExtendedVmExits.HypercallExit = whp_vmbus_want && cap.ExtendedVmExits.HypercallExit;   /* VSLOP_DEBUG=gpup */
            HRESULT hx = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeExtendedVmExits, &pp, sizeof pp);
            if (FAILED(hx) && pp.ExtendedVmExits.HypercallExit) {   /* without the VMBus's exit, then */
                pp.ExtendedVmExits.HypercallExit = 0;
                hx = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeExtendedVmExits, &pp, sizeof pp);
            }
            if (FAILED(hx) && pp.ExtendedVmExits.X64MsrExit) {   /* CPUID exits alone, then */
                pp.ExtendedVmExits.X64MsrExit = 0;
                hx = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeExtendedVmExits, &pp, sizeof pp);
            }
            if (SUCCEEDED(hx)) whp_ext = pp.ExtendedVmExits;
            whp_hc_exit = SUCCEEDED(hx) && pp.ExtendedVmExits.HypercallExit;
            if (SUCCEEDED(hx) &&
                SUCCEEDED(WHvSetPartitionProperty(p, WHvPartitionPropertyCodeCpuidExitList, leaves, sizeof leaves)))
                g_cpuid_exits = 1;
            /* MSRs the hypervisor does not implement come to msr_exit()
             * instead of raising #GP in the guest: Windows' kernel on AMD
             * reads and writes DE_CFG (C0011029h) before it can survive a
             * fault, and died with bug check 1AA (owner's Windows 11 test,
             * 2026-12-16). */
            if (SUCCEEDED(hx) && pp.ExtendedVmExits.X64MsrExit) {
                WHV_PARTITION_PROPERTY mp;
                memset(&mp, 0, sizeof mp);
                mp.X64MsrExitBitmap.UnhandledMsrs = 1;
                if (FAILED(WHvSetPartitionProperty(p, WHvPartitionPropertyCodeX64MsrExitBitmap, &mp, sizeof mp)))
                    fprintf(stderr, "vslop: note: cannot catch unimplemented MSRs on this system\n");
            } else fprintf(stderr, "vslop: note: no MSR exits on this system; Windows guests may fail\n");
        }
        if (!g_cpuid_exits) fprintf(stderr, "vslop: note: cannot filter CPUID on this system\n");
    }
    /* The GDB stub (control port only): let #BP and #DB exit to vslop, with
     * nothing intercepted until a debugger asks (the bitmap is set later,
     * as QEMU's WHPX does). */
    whp_exc_ok = 0;
    whp_exc_bitmap = 0;
    memset(whp_dbg, 0, sizeof whp_dbg);
    for (int i = 0; i < 64; i++) whp_dbg[i].inj = -1;
    if (ctl_cfg.on) {
        WHV_CAPABILITY cap;
        memset(&cap, 0, sizeof cap);
        static int told;
        if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeExtendedVmExits, &cap, sizeof cap, NULL)) &&
            cap.ExtendedVmExits.ExceptionExit) {
            memset(&pp, 0, sizeof pp);
            pp.ExtendedVmExits = whp_ext;
            pp.ExtendedVmExits.ExceptionExit = 1;
            if (SUCCEEDED(WHvSetPartitionProperty(p, WHvPartitionPropertyCodeExtendedVmExits, &pp, sizeof pp))) {
                memset(&pp, 0, sizeof pp);
                pp.ExceptionExitBitmap = 0;
                whp_exc_ok = SUCCEEDED(WHvSetPartitionProperty(p, WHvPartitionPropertyCodeExceptionExitBitmap, &pp, sizeof pp));
            }
        }
        if (!whp_exc_ok && !told++) fprintf(stderr, "vslop: note: no exception exits on this system: gdb gets no breakpoints or stepping\n");
    }
    {
        HRESULT hs = WHvSetupPartition(p);
        if (FAILED(hs) && vm_opts.nested)
            die("WHvSetupPartition failed with -nested: 0x%08lX; try without -nested "
                "(see docs/WHP_VERIFY.md item 8)", (unsigned long)hs);
        CHECK_SETUP(hs);
    }
    {
        HRESULT hm = WHvMapGpaRange(p, ram, 0, ram_size,   /* guest-ram-setup */
                                    WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute);
        if (FAILED(hm) && mem_pages.large)
            die("WHvMapGpaRange refused guest RAM in large pages: 0x%08lX; start without -mem-pages large "
                "(see docs/WHP_VERIFY.md, large pages)", (unsigned long)hm);
        CHECK_SETUP(hm);
    }
    if (ram_high)   /* the rest of RAM, from 4 GB up */
        CHECK_SETUP(WHvMapGpaRange(p, ram + ram_size, RAM_HIGH_BASE, ram_high,   /* guest-ram-setup */
              WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute));
    if (fw_size)    /* firmware just below 4 GB; its flash part (-bios-vars) is a device */
        CHECK_SETUP(WHvMapGpaRange(p, fw_mem + fw_flash_len, FW_BASE + fw_flash_len, fw_size - fw_flash_len,
              WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute));
    for (int i = 0; i < 4; i++) if (hv_maps[i].size) hv_map_apply(p, i);   /* device memory */
    for (int i = 0; i < g_ncpu; i++) CHECK_SETUP(WHvCreateVirtualProcessor(p, (UINT32)i, 0));
    EnterCriticalSection(&hv_map_lock);
    g_part = p;
    LeaveCriticalSection(&hv_map_lock);
    whp_vmbus_start();   /* VSLOP_DEBUG=gpup: the VMBus on this partition, or why not */
    gdb_vm_created();   /* new CPUs: no debug set-up yet */
    win_ready = 0;
    if (g_apic) {
        /* CPU 0's local APIC in "virtual wire" mode, as a PC BIOS leaves it
         * (and KVM and QEMU preset it): enabled, LINT0 = ExtINT so the PIC's
         * interrupts reach the CPU, LINT1 = NMI. At reset LINT0 is masked and
         * the built-in BIOS, DOS and boot loaders would get no timer or keys;
         * an OS reprograms all of it. The state is the 4 KB xAPIC register
         * page, one 32-bit register per 16 bytes. */
        static uint32_t la[1024];
        UINT32 got = 0;
        HRESULT hr = WHvGetVirtualProcessorInterruptControllerState2(p, 0, la, sizeof la, &got);
        if (SUCCEEDED(hr)) {
            la[0xF0 / 4] = 0x1FF;    /* spurious-interrupt vector register: APIC on, vector FFh */
            la[0x350 / 4] = 0x700;   /* LVT LINT0: ExtINT, unmasked */
            la[0x360 / 4] = 0x400;   /* LVT LINT1: NMI */
            hr = WHvSetVirtualProcessorInterruptControllerState2(p, 0, la, sizeof la);
        }
        if (FAILED(hr))
            fprintf(stderr, "vslop: cannot set up CPU 0's local APIC (0x%08lX): the PIC's interrupts may not arrive; try -noapic\n",
                    (unsigned long)hr);
    }
    doorbell_vm_ready();   /* the queue notify registers placed so far */
    for (int i = 1; i < g_ncpu; i++) {
        /* other CPUs wait for the guest's INIT/startup IPIs, as on hardware */
        WHV_REGISTER_NAME an = WHvRegisterInternalActivityState;
        WHV_REGISTER_VALUE av;
        memset(&av, 0, sizeof av);
        av.InternalActivity.StartupSuspend = 1;
        CHECK_SETUP(WHvSetVirtualProcessorRegisters(p, (UINT32)i, &an, 1, &av));
        ap_start(i);
    }
}
void vm_destroy(void)
{
    if (!g_part) return;
    for (int i = 1; i < g_ncpu; i++) ap_stop(i);
    doorbell_vm_gone();
    EnterCriticalSection(&hv_map_lock);   /* after ap_stop(): a CPU thread may still map */
    for (int i = g_ncpu - 1; i >= 0; i--) WHvDeleteVirtualProcessor(g_part, (UINT32)i);
    WHvUnmapGpaRange(g_part, 0, ram_size);
    if (ram_high) WHvUnmapGpaRange(g_part, RAM_HIGH_BASE, ram_high);
    if (fw_size) WHvUnmapGpaRange(g_part, FW_BASE + fw_flash_len, fw_size - fw_flash_len);
    for (int i = 0; i < 4; i++) if (hv_maps[i].size) WHvUnmapGpaRange(g_part, hv_maps[i].gpa, hv_maps[i].size);
    WHvDeletePartition(g_part);
    g_part = NULL;
    LeaveCriticalSection(&hv_map_lock);
}

static WHV_EMULATOR_HANDLE emu(void);

/* VSLOP_DEBUG=nofast: every port and device memory access through
 * Microsoft's emulator, as before the fast paths (for comparing them, and
 * as a way out should one misbehave). */
static int fast_off(void)
{
    static int seen, on;
    return debug_on("nofast", &seen, &on);
}

/* VSLOP_DEBUG=exits (core/exit_stats.h): the kind of the exit being
 * handled (set by the handlers, device lock held), and the hypervisor's
 * register calls of the hot paths, timed. */
static int whp_xkind;
static HRESULT whp_set_regs(UINT32 vp, const WHV_REGISTER_NAME *n, UINT32 c, const WHV_REGISTER_VALUE *v)
{
    uint64_t t = xs_start();
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, vp, n, c, v);
    xs_hv_add(t);
    return hr;
}
static HRESULT whp_get_regs(UINT32 vp, const WHV_REGISTER_NAME *n, UINT32 c, WHV_REGISTER_VALUE *v)
{
    uint64_t t = xs_start();
    HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, vp, n, c, v);
    xs_hv_add(t);
    return hr;
}
/* VSLOP_DEBUG=exits: the first accesses that went to Microsoft's
 * instruction emulator, with their instruction bytes (hex only), to see
 * which instructions the fast paths miss. */
static void whp_emu_note(const char *what, UINT32 vp, const WHV_RUN_VP_EXIT_CONTEXT *ex, const UINT8 *b, unsigned nb, uint64_t addr)
{
    static int told;
    if (!xs_on() || told >= 24) return;
    told++;
    char hex[3 * 16 + 1];
    size_t at = 0;
    if (nb > 16) nb = 16;
    for (unsigned i = 0; i < nb; i++) at += (size_t)snprintf(hex + at, sizeof hex - at, "%02X ", b[i]);
    hex[at] = 0;
    const WHV_VP_EXIT_CONTEXT *vc = &ex->VpContext;
    fprintf(stderr, "exits: %s on CPU %u at 0x%llX (rip 0x%llX, %s, cpl %u): %s\n", what, (unsigned)vp,
            (unsigned long long)addr, (unsigned long long)vc->Rip,
            vc->ExecutionState.EferLma && vc->Cs.Long ? "64-bit" : vc->ExecutionState.Cr0Pe ? (vc->Cs.Default ? "32-bit" : "16-bit pm") : "real mode",
            (unsigned)vc->ExecutionState.Cpl, at ? hex : "(no instruction bytes)");
}

/* INS/OUTS, with or without REP: Microsoft's instruction emulator does the
 * address arithmetic (any CPU mode, address-size prefixes, paging) and calls
 * emu_io() and emu_memory() for each element. Also every port access with
 * VSLOP_DEBUG=nofast. */
static void io_emulate(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    WHV_EMULATOR_STATUS st;
    st.AsUINT32 = 0;
    uint64_t t0 = xt_on() ? host_ns() : 0;
    whp_emu_note(ex->IoPortAccess.AccessInfo.StringOp ? "string port I/O" : "port I/O", vp, ex,
                 ex->IoPortAccess.InstructionBytes, ex->IoPortAccess.InstructionByteCount, ex->IoPortAccess.PortNumber);
    HRESULT hr = WHvEmulatorTryIoEmulation(emu(), (VOID *)(uintptr_t)vp, &ex->VpContext, &ex->IoPortAccess, &st);
    if (t0) { xst.io++; xst.io_ns += host_ns() - t0; }
    whp_xkind = XS_IO_EMU;
    if (FAILED(hr) || !st.EmulationSuccessful)
        crash("Could not emulate %sI/O on port 0x%X on CPU %u (rip=0x%llX, status 0x%X)",
              ex->IoPortAccess.AccessInfo.StringOp ? "string " : "port ", (unsigned)ex->IoPortAccess.PortNumber, vp,
              (unsigned long long)ex->VpContext.Rip, (unsigned)st.AsUINT32);
}

/* Port I/O on any CPU. IN and OUT go straight to the bus: the exit gives
 * the port, the size, RAX and the instruction's length, so one register
 * write (RIP, and RAX for IN) finishes it - no emulator and no calls back
 * for registers. String I/O goes to the emulator. CPU 0 alone runs the
 * built-in BIOS (port E0h from its stubs). */
static void handle_io(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    WHV_X64_IO_PORT_ACCESS_CONTEXT *io = &ex->IoPortAccess;
    if (io->AccessInfo.StringOp) { io_emulate(vp, ex); return; }
    int sz = io->AccessInfo.AccessSize;
    uint16_t port = io->PortNumber;
    uint64_t rip = ex->VpContext.Rip + ex->VpContext.InstructionLength;
    if (sz != 1 && sz != 2 && sz != 4) sz = 4;   /* x86 port I/O has no other size (second review NEW-2) */

    if (vp == 0 && port == 0xE0 && io->AccessInfo.IsWrite &&
        machine_bios_trap_ok(ex->VpContext.ExecutionState.Cr0Pe, ex->VpContext.Cs.Base) &&
        ex->VpContext.Rip >= 0x100 && ex->VpContext.Rip < 0x900) {
        /* built-in BIOS service */
        uint32_t off = (uint32_t)ex->VpContext.Rip - 0x100;
        int vec = (int)(off / 8);
        Regs r;
        regs_get(&r);
        if (vm_crashed) return;   /* WHP would not give the registers */
        r.rip = rip;
        bios_trap(&r, vec);
        regs_set(&r);
        whp_xkind = XS_IO_BIOS;
        return;
    }
    if (fast_off()) { io_emulate(vp, ex); return; }
    WHV_REGISTER_NAME nm[2] = { WHvX64RegisterRip, WHvX64RegisterRax };
    WHV_REGISTER_VALUE v[2];
    memset(v, 0, sizeof v);
    v[0].Reg64 = rip;
    int n = 1;
    if (io->AccessInfo.IsWrite) {
        bus_out(port, sz, (uint32_t)io->Rax);
    } else {
        uint32_t val = bus_in(port, sz);
        uint64_t m = sz == 4 ? 0xFFFFFFFFULL : (1ULL << (8 * sz)) - 1;
        v[1].Reg64 = sz == 4 ? val : ((io->Rax & ~m) | (val & m));
        n = 2;
    }
    CHECK(whp_set_regs(vp, nm, (uint32_t)n, v));
    whp_xkind = XS_IO_FAST;
}

/* HLT: the BIOS's keyboard wait, an OS idle loop, or a guest's last act. */
static void halt_wait(const WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    if (!(ex->VpContext.Rflags & 0x200)) {
        /* Halted with interrupts off: nothing can wake it. A Linux kernel
         * with no power management "powers off" this way; with a window,
         * leave it on screen until a reset (Machine > Reset) or the window is closed. */
        if (g_serial || g_headless) {
            console_restore();
            fprintf(stderr, "\nvslop: guest halted with interrupts disabled\n");
            machine_save_state();
            vslop_exit(0);
        }
        UNLOCK(); WaitForSingleObject(g_evt, 50); LOCK();
        return;
    }
    /* Resume after the HLT, whether or not WHP already stepped past it:
     * look at the instruction RIP points to. With paging on, that takes a
     * page-table walk. */
    WHV_REGISTER_NAME cn = WHvX64RegisterCr0;
    WHV_REGISTER_VALUE cv;
    memset(&cv, 0, sizeof cv);
    CHECK(WHvGetVirtualProcessorRegisters(g_part, 0, &cn, 1, &cv));
    uint64_t lin = ex->VpContext.Cs.Base + ex->VpContext.Rip, gpa = lin;
    int ok = 1;
    if (cv.Reg64 & 0x80000000ULL) {
        WHV_TRANSLATE_GVA_RESULT tr;
        memset(&tr, 0, sizeof tr);
        ok = SUCCEEDED(WHvTranslateGva(g_part, 0, lin, WHvTranslateGvaFlagValidateRead | WHvTranslateGvaFlagPrivilegeExempt,
                                       &tr, &gpa)) && tr.ResultCode == WHvTranslateGvaResultSuccess;
    }
    uint8_t op = 0;
    if (ok && gpa_read(gpa, &op, 1) && op == 0xF4) {
        WHV_REGISTER_NAME rn = WHvX64RegisterRip;
        WHV_REGISTER_VALUE rv;
        memset(&rv, 0, sizeof rv);
        rv.Reg64 = ex->VpContext.Rip + 1;
        CHECK(WHvSetVirtualProcessorRegisters(g_part, 0, &rn, 1, &rv));
    }
    /* Sleep until the next timer interrupt is due or something kicks us. */
    machine_poll();
    if (pic_pending()) return;
    uint64_t at = timer_next_at(), now = host_ns();
    /* With APIC emulation the guest's local APIC timer is the hypervisor's
     * and invisible here: wait at most 1 ms (see WHP_VERIFY.md, item 5). */
    DWORD ms = g_apic ? 1 : 10;
    if (at) {
        if (at <= now) return;
        if (at - now < (uint64_t)ms * 1000000ULL) ms = (DWORD)((at - now) / 1000000ULL);
    }
    if (ms) { UNLOCK(); WaitForSingleObject(g_evt, ms); LOCK(); }
}

/* ---------------------------------------------- WHP instruction emulator
 * Used for memory-mapped device accesses. The emulator reads the instruction
 * from the exit context, asks for registers and address translations through
 * these callbacks, and calls emu_memory() for the access itself (and for any
 * operand in ordinary RAM, as a string instruction may have). */
static HRESULT CALLBACK emu_io(VOID *ctx, WHV_EMULATOR_IO_ACCESS_INFO *io)
{
    (void)ctx;
    int sz = io->AccessSize == 1 || io->AccessSize == 2 ? io->AccessSize : 4;   /* see handle_io */
    if (io->Direction) bus_out(io->Port, sz, io->Data);
    else io->Data = bus_in(io->Port, sz);
    return S_OK;
}
/* One access of n (1-8) bytes at guest-physical g that left the guest: RAM
 * (below 4 GB or above it) unless a device is placed over it, else the
 * device. */
static void gpa_access(uint64_t g, int n, int write, void *data)
{
    uint8_t *h = gpa_ptr(g, (uint64_t)n);
    if (h && g < RAM_HIGH_BASE && mmio_find(g)) h = NULL;   /* a device placed over low RAM */
    if (h) {
        if (write) memcpy(h, data, (size_t)n);
        else memcpy(data, h, (size_t)n);
        return;
    }
    uint64_t v = 0, t0 = xt_on() ? host_ns() : 0;
    if (write) { memcpy(&v, data, (size_t)n); mmio_write(g, n, v); }
    else { v = mmio_read(g, n); memcpy(data, &v, (size_t)n); }
    if (t0) xst.dev_ns += host_ns() - t0;
}
static HRESULT CALLBACK emu_memory(VOID *ctx, WHV_EMULATOR_MEMORY_ACCESS_INFO *m)
{
    (void)ctx;
    int n = m->AccessSize;
    if (n < 1 || n > 8) return E_INVALIDARG;
    gpa_access(m->GpaAddress, n, m->Direction, m->Data);
    return S_OK;
}
/* The emulator's context argument is the virtual processor's index. */
static HRESULT CALLBACK emu_get_regs(VOID *ctx, const WHV_REGISTER_NAME *names, UINT32 n, WHV_REGISTER_VALUE *vals)
{
    xst.cb_reg++;
    return WHvGetVirtualProcessorRegisters(g_part, (UINT32)(uintptr_t)ctx, names, n, vals);
}
static HRESULT CALLBACK emu_set_regs(VOID *ctx, const WHV_REGISTER_NAME *names, UINT32 n, const WHV_REGISTER_VALUE *vals)
{
    xst.cb_reg++;
    return WHvSetVirtualProcessorRegisters(g_part, (UINT32)(uintptr_t)ctx, names, n, vals);
}
static HRESULT CALLBACK emu_translate(VOID *ctx, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags,
                                      WHV_TRANSLATE_GVA_RESULT_CODE *code, WHV_GUEST_PHYSICAL_ADDRESS *gpa)
{
    WHV_TRANSLATE_GVA_RESULT r;
    xst.cb_xlate++;
    HRESULT hr = WHvTranslateGva(g_part, (UINT32)(uintptr_t)ctx, gva, flags, &r, gpa);
    if (SUCCEEDED(hr)) *code = r.ResultCode;
    return hr;
}
static WHV_EMULATOR_HANDLE emu(void)
{
    static WHV_EMULATOR_HANDLE h;
    if (!h) {
        WHV_EMULATOR_CALLBACKS cb;
        memset(&cb, 0, sizeof cb);
        cb.Size = sizeof cb;
        cb.WHvEmulatorIoPortCallback = emu_io;
        cb.WHvEmulatorMemoryCallback = emu_memory;
        cb.WHvEmulatorGetVirtualProcessorRegisters = emu_get_regs;
        cb.WHvEmulatorSetVirtualProcessorRegisters = emu_set_regs;
        cb.WHvEmulatorTranslateGvaPage = emu_translate;
        CHECK(WHvEmulatorCreateEmulator(&cb, &h));
    }
    return h;
}

/* A device memory access without the emulator: the instruction bytes come
 * with the exit, and the common forms (MOV to and from a register, MOV of
 * an immediate, MOVZX/MOVSX; src/core/mmio_insn.h) are decoded here. One
 * register read (a store's source, or an 8/16-bit load's old value) at
 * most, the device access, then one register write (RIP, and a load's
 * destination). Anything else - 16-bit code, other instructions, an access
 * that could cross a page, single-stepping, an interrupt shadow, armed
 * debug registers, a possible alignment check, bytes that do not match the
 * access the hypervisor reports - returns 0 and goes to the emulator.
 * Lock held. */
static int mmio_fast(UINT32 vp, const WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    const WHV_MEMORY_ACCESS_CONTEXT *ma = &ex->MemoryAccess;
    const WHV_VP_EXIT_CONTEXT *vc = &ex->VpContext;
    if (fast_off()) return 0;
    int mode = vc->ExecutionState.EferLma && vc->Cs.Long ? MI_MODE64
             : vc->ExecutionState.Cr0Pe && vc->Cs.Default && !(vc->Rflags & 0x20000) ? MI_MODE32 : 0;   /* not V86 */
    if (!mode) return 0;
    if ((vc->Rflags & 0x100) || vc->ExecutionState.InterruptShadow || vc->ExecutionState.DebugActive) return 0;
    int write = ma->AccessInfo.AccessType == WHvMemoryAccessWrite;
    if (!write && ma->AccessInfo.AccessType != WHvMemoryAccessRead) return 0;   /* executing device memory */
    /* The access starts at Gpa: the linear address agrees within the page,
     * or (no linear address given) Gpa is not a page start, where the tail
     * of an access begun on the page before would be reported. */
    if (ma->AccessInfo.GvaValid ? (ma->Gva & 0xFFF) != (ma->Gpa & 0xFFF) : !(ma->Gpa & 0xFFF)) return 0;
    unsigned nb = ma->InstructionByteCount;
    if (nb > sizeof ma->InstructionBytes) return 0;
    MmioInsn mi;
    if (!mmio_insn_decode(ma->InstructionBytes, nb, mode, &mi)) return 0;
    if (mi.write != write || (ma->Gpa & 0xFFF) + mi.size > 0x1000) return 0;
    if ((ma->Gpa & (mi.size - 1u)) && vc->ExecutionState.Cr0Am && (vc->Rflags & 0x40000) && vc->ExecutionState.Cpl == 3)
        return 0;   /* #AC is the emulator's business */
    WHV_REGISTER_NAME nm[2] = { WHvX64RegisterRip, (WHV_REGISTER_NAME)(WHvX64RegisterRax + mi.reg) };
    WHV_REGISTER_VALUE v[2];
    memset(v, 0, sizeof v);
    if (mi.kind == MI_STORE_REG || (!write && mi.opsize < 4)) {
        HRESULT hr = whp_get_regs(vp, &nm[1], 1, &v[1]);
        if (FAILED(hr)) return 0;   /* nothing done yet: let the emulator try (and report) */
    }
    uint64_t data = 0;
    if (write) {
        data = mmio_insn_store_data(&mi, v[1].Reg64);
        gpa_access(ma->Gpa, mi.size, 1, &data);
    } else {
        gpa_access(ma->Gpa, mi.size, 0, &data);
        v[1].Reg64 = mmio_insn_load_result(&mi, v[1].Reg64, data);
    }
    uint64_t rip = vc->Rip + mi.len;
    v[0].Reg64 = mode == MI_MODE64 ? rip : (uint32_t)rip;
    CHECK(whp_set_regs(vp, nm, write ? 1u : 2u, v));
    return 1;
}
/* A device memory access on any CPU: the fast path, else the emulator. */
static void handle_mmio(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    if (mmio_fast(vp, ex)) { whp_xkind = XS_MMIO_FAST; return; }
    WHV_EMULATOR_STATUS st;
    st.AsUINT32 = 0;
    uint64_t t0 = xt_on() ? host_ns() : 0;
    whp_emu_note("device memory", vp, ex, ex->MemoryAccess.InstructionBytes,
                 ex->MemoryAccess.InstructionByteCount, ex->MemoryAccess.Gpa);
    HRESULT hr = WHvEmulatorTryMmioEmulation(emu(), (VOID *)(uintptr_t)vp, &ex->VpContext, &ex->MemoryAccess, &st);
    if (t0) { xst.mmio++; xst.mmio_ns += host_ns() - t0; }
    whp_xkind = XS_MMIO_EMU;
    if (FAILED(hr) || !st.EmulationSuccessful)
        crash("Could not emulate the access to guest address 0x%llX on CPU %u (rip=0x%llX, status 0x%X)",
              (unsigned long long)ex->MemoryAccess.Gpa, vp, (unsigned long long)ex->VpContext.Rip, (unsigned)st.AsUINT32);
}

/* An I/O APIC interrupt, as the APIC message it stands for, to the
 * hypervisor's local APICs. Level-triggered ones come back as an ApicEoi
 * exit when the guest acknowledges them. */
void hv_msi(uint64_t addr, uint32_t data)
{
    if (!g_apic) return;
    WHV_INTERRUPT_CONTROL ic;
    memset(&ic, 0, sizeof ic);
    uint32_t mode = (data >> 8) & 7;
    ic.Type = mode == 1 ? WHvX64InterruptTypeLowestPriority : mode == 4 ? WHvX64InterruptTypeNmi
            : WHvX64InterruptTypeFixed;
    ic.DestinationMode = (addr >> 2) & 1 ? WHvX64InterruptDestinationModeLogical : WHvX64InterruptDestinationModePhysical;
    ic.TriggerMode = (data >> 15) & 1 ? WHvX64InterruptTriggerModeLevel : WHvX64InterruptTriggerModeEdge;
    ic.Destination = (uint32_t)(addr >> 12) & 0xFF;
    ic.Vector = data & 0xFF;
    /* The guest chooses the address and data. One WHP refuses (a bad
     * vector or destination, or one written while the guest's driver is
     * half way through setting it up) is dropped, as the APIC bus would;
     * it stopped all of vslop through CHECK() before (WHV 0xC0350005 in one
     * of five Ubuntu boots on WHP, display agent, 2026-12-17). The first
     * few are shown. */
    HRESULT hr = WHvRequestInterrupt(g_part, &ic, sizeof ic);
    if (FAILED(hr)) {
        static volatile LONG shown;
        if (InterlockedIncrement(&shown) <= 8)
            fprintf(stderr, "vslop: MSI refused by the hypervisor (0x%08lX): address 0x%llX data 0x%X - dropped\n",
                    (unsigned long)hr, (unsigned long long)addr, (unsigned)data);
    }
}
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; hv_msi(addr, data); }

/* Only the CPUID leaves vm_create() asked for arrive here. Start from what
 * the hypervisor would have answered and remove what this machine lacks:
 * x2APIC (if -x2apic off, or the platform lacks it) and the TSC-deadline timer, without
 * APIC emulation the local APIC itself, the Hyper-V guest interface
 * unless -hyperv set the partition up for it (hyperv_enable()) and
 * performance counters
 * (cpu_pmu.h); say the APIC timer always runs (cpu_timer.h); and describe
 * one package with -smp cores (cpu_topo.h). */
static void cpuid_exit(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    WHV_X64_CPUID_ACCESS_CONTEXT *c = &ex->CpuidAccess;
    WHV_REGISTER_NAME nm[5] = { WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx,
                                WHvX64RegisterRdx, WHvX64RegisterRip };
    WHV_REGISTER_VALUE v[5];
    memset(v, 0, sizeof v);
    v[0].Reg64 = c->DefaultResultRax; v[1].Reg64 = c->DefaultResultRbx;
    v[2].Reg64 = c->DefaultResultRcx; v[3].Reg64 = c->DefaultResultRdx;
    uint32_t leaf = (uint32_t)c->Rax;
    if (leaf == 1) {
        if (!g_apic) v[3].Reg64 &= ~(1ULL << 9);
        /* no x2APIC, no TSC-deadline timer, and no "hypervisor present": the
         * guest must see plain hardware. With the bit set, Windows reads the
         * Hyper-V leaves (as WHP fills them, "Hv#1") and expects hypercalls
         * and synthetic timers this partition does not give it; its kernel
         * then stopped with interrupts off at the firmware logo (owner's
         * Windows 11 test, 2026-12-16). */
        v[2].Reg64 &= ~((1ULL << 21) | (1ULL << 24));
        if (vm_opts.x2apic && g_apic) v[2].Reg64 |= 1ULL << 21;   /* x2APIC on (default): the partition's APIC has the mode */
        if (!vm_opts.hyperv) v[2].Reg64 &= ~(1ULL << 31);
    } else if (leaf == 0x80000001u) {
        if (!g_apic) v[3].Reg64 &= ~(1ULL << 9);
    } else if ((leaf & 0xFFFFFF00u) == 0x40000000u) {
        if (!vm_opts.hyperv) v[0].Reg64 = v[1].Reg64 = v[2].Reg64 = v[3].Reg64 = 0;   /* no hypervisor leaves */
        else {   /* -hyperv: the hypervisor's own answer, which follows the synthetic features */
            if (leaf == 0x40000004u) {   /* relaxed timing is a recommendation only vslop makes */
                if (vm_opts.hyperv & HVF_RELAXED) v[0].Reg64 |= HVC4A_RELAXED;
                else v[0].Reg64 &= ~(UINT64)HVC4A_RELAXED;
            }
            static int seen, on, told_leaf[17];   /* VSLOP_DEBUG=hyperv: each leaf once, for the bench */
            if (leaf - 0x40000000u < 17 && !told_leaf[leaf - 0x40000000u]++ && debug_on("hyperv", &seen, &on))
                vlog(LOG_NOTE, "hyperv: CPUID %08X = %08llX %08llX %08llX %08llX", (unsigned)leaf,
                     (unsigned long long)v[0].Reg64, (unsigned long long)v[1].Reg64,
                     (unsigned long long)v[2].Reg64, (unsigned long long)v[3].Reg64);
        }
    }
    {   /* VT-x / AMD-V only with -nested; says once what the guest got */
        uint32_t r[4] = { (uint32_t)v[0].Reg64, (uint32_t)v[1].Reg64, (uint32_t)v[2].Reg64, (uint32_t)v[3].Reg64 };
        static int told[2];
        cpuid_nested_filter(leaf, r, vm_opts.nested);
        cpuid_pmu_filter(leaf, r);            /* no performance counters here */
        cpuid_timer_filter(leaf, r);          /* ARAT: Windows 11 on Intel needs it for a clock */
        cpuid_topology(leaf, (uint32_t)c->Rcx, vp, g_ncpu, r);   /* one package, -smp cores (APIC id = vp) */
        if (vm_opts.nested && (leaf == 1 || leaf == 0x80000001u) && !told[leaf != 1]++)
            fprintf(stderr, "vslop: nested: CPUID %s %s %s\n", leaf == 1 ? "1" : "80000001h",
                    leaf == 1 ? "VMX" : "SVM", cpuid_has_virt(leaf, r) ? "on" : "off");
        v[0].Reg64 = r[0]; v[1].Reg64 = r[1]; v[2].Reg64 = r[2]; v[3].Reg64 = r[3];
    }
    v[4].Reg64 = ex->VpContext.Rip + ex->VpContext.InstructionLength;
    CHECK(whp_set_regs(vp, nm, 5, v));
}

/* An MSR the hypervisor does not implement: reads give the last value
 * written (0 at first), writes are kept and otherwise ignored - except the
 * performance counters', which read 0 and drop writes (cpu_pmu.h). A real CPU
 * would act on some of these; none matter to a guest here. Each MSR number
 * is reported once; the ones guests are known to probe at boot
 * (msr_is_quiet()) only with VSLOP_DEBUG=msr. */
static struct { uint32_t msr; uint64_t val; } msr_tab[64];
static int msr_n;
static void msr_exit(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    WHV_X64_MSR_ACCESS_CONTEXT *m = &ex->MsrAccess;
    int i;
    for (i = 0; i < msr_n && msr_tab[i].msr != m->MsrNumber; i++) {}
    if (i == msr_n && msr_n < 64) {
        msr_tab[msr_n].msr = m->MsrNumber; msr_tab[msr_n].val = 0; msr_n++;
        static int msr_seen, msr_on;   /* known boot probes: only with VSLOP_DEBUG=msr (cpu_pmu.h) */
        if (!msr_is_quiet(m->MsrNumber) || debug_on("msr", &msr_seen, &msr_on))
            fprintf(stderr, "vslop: MSR %08X (not implemented by the hypervisor) %s on CPU %u: %s\n", (unsigned)m->MsrNumber,
                    m->AccessInfo.IsWrite ? "written" : "read", vp, m->AccessInfo.IsWrite ? "ignored" : "reads 0");
        if (vm_opts.nested && msr_virt_name(m->MsrNumber))
            fprintf(stderr, "vslop: nested: %s is not implemented by the hypervisor: the guest's own hypervisor may not work\n",
                    msr_virt_name(m->MsrNumber));
    }
    WHV_REGISTER_NAME nm[3] = { WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRdx };
    WHV_REGISTER_VALUE v[3];
    memset(v, 0, sizeof v);
    v[0].Reg64 = ex->VpContext.Rip + ex->VpContext.InstructionLength;
    if (m->AccessInfo.IsWrite) {
        if (i < 64 && !msr_is_pmu(m->MsrNumber)) msr_tab[i].val = (m->Rdx << 32) | (uint32_t)m->Rax;
        CHECK(whp_set_regs(vp, nm, 1, v));
    } else {
        uint64_t val = i < 64 ? msr_tab[i].val : 0;
        v[1].Reg64 = (uint32_t)val; v[2].Reg64 = val >> 32;
        CHECK(whp_set_regs(vp, nm, 3, v));
    }
}

/* ------------------------------------------------ the other CPUs (SMP)
 * Virtual processor 0 runs on vcpu_thread (BIOS, PIC, timer). Each other one
 * has a thread that runs it and hands its exits to the devices under the
 * lock, through the same port and memory paths as CPU 0. The
 * hypervisor's local APIC keeps it suspended until the guest's INIT and
 * startup IPIs (StartupSuspend, set in vm_create). */
/* where: what the CPU's thread is doing (AP_*), since host_ns() `since`;
 * the last exit's reason and address; exits counted for the control port's
 * "stat" (it shows every CPU, 0.6.5: a guest that froze with CPU 0 idle
 * left the other CPU unseen). Written by the CPU's own thread only. */
enum { AP_GUEST, AP_LOCK, AP_HANDLER, AP_CONTROL, AP_HALT };
typedef struct {
    HANDLE th; volatile LONG stop; XsCpu xc;
    volatile LONG where, reason, exits; volatile LONG64 since, gpa, rip;
} ApCpu;
static ApCpu aps[64];
static HANDLE vcpu0_th;   /* CPU 0's thread (vpcount: its CPU time) */

/* A single IN/OUT that machine_quick_io() answers without the device lock
 * (port 80h writes, the ACPI PM timer): one register write (RIP, and RAX
 * for IN) and straight back into the guest - no lock, no polls, no
 * injection. At most QUICK_RUNS in a row, then the exit takes the normal
 * way, so CPU 0's control point, polls and injection still run often.
 * Not while a debugger may single-step (TF) or with the built-in BIOS's
 * port. 1 = answered. VSLOP_DEBUG=noquickio or nofast: never. */
#define QUICK_RUNS 16
static int whp_quick_io(UINT32 vp, const WHV_RUN_VP_EXIT_CONTEXT *ex, XsCpu *xc)
{
    const WHV_X64_IO_PORT_ACCESS_CONTEXT *io = &ex->IoPortAccess;
    if (ex->ExitReason != WHvRunVpExitReasonX64IoPortAccess || io->AccessInfo.StringOp || io->AccessInfo.RepPrefix) return 0;
    int sz = io->AccessInfo.AccessSize;
    if ((sz != 1 && sz != 2 && sz != 4) || (ex->VpContext.Rflags & 0x100)) return 0;
    uint64_t h0 = xs_start();
    uint32_t val = (uint32_t)io->Rax;
    if (!machine_quick_io(io->PortNumber, sz, io->AccessInfo.IsWrite, &val)) return 0;
    WHV_REGISTER_NAME nm[2] = { WHvX64RegisterRip, WHvX64RegisterRax };
    WHV_REGISTER_VALUE v[2];
    memset(v, 0, sizeof v);
    v[0].Reg64 = ex->VpContext.Rip + ex->VpContext.InstructionLength;
    if (!io->AccessInfo.IsWrite) {
        uint64_t m = sz == 4 ? 0xFFFFFFFFULL : (1ULL << (8 * sz)) - 1;
        v[1].Reg64 = sz == 4 ? val : ((io->Rax & ~m) | (val & m));
    }
    uint64_t t = xs_start();
    if (FAILED(WHvSetVirtualProcessorRegisters(g_part, vp, nm, io->AccessInfo.IsWrite ? 1u : 2u, v))) return 0;   /* the normal way reports it */
    xs_quick_done(xc, h0, t ? host_ns() - t : 0);
    return 1;
}

/* -priority (core/cpu_prio.h): only the threads that run guest CPUs are
 * raised, each by itself as it starts (CPU 0's and the APs'; an AP's thread
 * is made anew at every guest reset). The window, the 3D renderer and the
 * file and disk helpers stay at normal priority. The timer thread (it
 * kicks the CPUs for the PIT's and the NAT's timers, and sleeps 1 ms at a
 * time) goes to above normal whenever the guest CPUs are raised: below
 * them it would wait for a core while they spin, and the guest's timers
 * with it. avrt.dll is loaded from System32 before the sandbox
 * (cpu_prio_prepare(), from devices_setup()). */
typedef HANDLE (WINAPI *AvSetMmFn)(LPCWSTR, LPDWORD);
typedef BOOL (WINAPI *AvRevertFn)(HANDLE);
static AvSetMmFn av_set;
static AvRevertFn av_revert;
static int prio_got = PRIO_NORMAL;   /* what the guest CPUs' threads get (auto resolved) */
static int prio_lps;                 /* the host's logical processors (all groups) */
static LONG prio_told;

static void cpu_prio_prepare(void)
{
    /* looked up: MinGW declares GetActiveProcessorCount only for _WIN32_WINNT >= 0x0601 */
    typedef DWORD (WINAPI *GapcFn)(WORD);
    GapcFn gapc = (GapcFn)(void (*)(void))GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetActiveProcessorCount");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    prio_lps = gapc ? (int)gapc(0xFFFF /* ALL_PROCESSOR_GROUPS */) : (int)si.dwNumberOfProcessors;
    prio_got = cpu_prio_resolve(g_cpu_prio, g_ncpu, prio_lps);
    if (prio_got == PRIO_MMCSS) {
        HMODULE m = LoadLibraryExW(L"avrt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        av_set = m ? (AvSetMmFn)(void (*)(void))GetProcAddress(m, "AvSetMmThreadCharacteristicsW") : NULL;
        av_revert = m ? (AvRevertFn)(void (*)(void))GetProcAddress(m, "AvRevertMmThreadCharacteristics") : NULL;
        if (!av_set || !av_revert) {
            vlog(LOG_NOTE, "guest CPU threads: avrt.dll not available (error %lu): priority highest instead of mmcss",
                 (unsigned long)GetLastError());
            av_set = NULL; av_revert = NULL;
            prio_got = PRIO_HIGHEST;
        }
    }
    if (prio_got == PRIO_HIGH && !SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS)) {
        vlog(LOG_NOTE, "guest CPU threads: the process's high priority class was refused (error %lu): normal",
             (unsigned long)GetLastError());
        prio_got = PRIO_NORMAL;
    }
}

/* What "auto" meant, for the start-up line ("" when not auto). */
static void prio_why(char *b, size_t n)
{
    b[0] = 0;
    if (g_cpu_prio == PRIO_AUTO)
        snprintf(b, n, " (auto: %d guest CPU%s, %d logical processors here)", g_ncpu, g_ncpu > 1 ? "s" : "", prio_lps);
}

/* In a guest CPU's thread, as it starts: its priority. Returns the MMCSS
 * handle to give back at the end (prio_leave()), or NULL. */
static HANDLE prio_enter(void)
{
    HANDLE av = NULL;
    const char *got = NULL;
    char why[96];
    switch (prio_got) {
    case PRIO_ABOVE:
        got = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) ? "above normal" : NULL;
        break;
    case PRIO_HIGHEST:
        got = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) ? "highest" : NULL;
        break;
    case PRIO_CRITICAL:
        got = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) ? "critical (time critical)" : NULL;
        break;
    case PRIO_MMCSS: {
        DWORD idx = 0;
        av = av_set(L"Games", &idx);
        if (av) { got = "mmcss (Games)"; break; }
        DWORD e = GetLastError();
        if (!InterlockedExchange(&prio_told, 1)) {
            prio_why(why, sizeof why);
            vlog(LOG_NOTE, "guest CPU threads: MMCSS refused the Games task (error %lu): priority highest instead%s",
                 (unsigned long)e, why);
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        return NULL;
    }
    case PRIO_HIGH: got = "high (the whole process)"; break;
    default: got = "normal"; break;
    }
    if (!InterlockedExchange(&prio_told, 1)) {
        prio_why(why, sizeof why);
        if (got) vlog(LOG_NOTE, "guest CPU threads: priority %s%s", got, why);
        else vlog(LOG_NOTE, "guest CPU threads: priority %s refused (error %lu): normal%s",
                  cpu_prio_name(prio_got), (unsigned long)GetLastError(), why);
    }
    return av;
}
static void prio_leave(HANDLE av)
{
    if (av && av_revert) av_revert(av);
}

/* Take the lock unless told to stop meanwhile (vm_destroy holds it then). */
static int ap_lock(ApCpu *a)
{
    for (int n = 0; !TryEnterCriticalSection(&g_lock); n++) {
        if (a->stop) return 0;
        if (n > 50) Sleep(1); else SwitchToThread();
    }
    return 1;
}
static void whp_tsc_first_run(UINT32 vp);   /* after a snapshot load */
static void whp_hv_first_run(UINT32 vp);   /* after a -hyperv load: below, with the snapshots */
static void whp_hv_run_log(UINT32 vp);
static DWORD ap_run(UINT32 vp)
{
    ApCpu *a = &aps[vp];
    WHV_RUN_VP_EXIT_CONTEXT ex;
#define AP_AT(w) (a->where = (w), a->since = (LONG64)host_ns())
    while (!a->stop && !g_quit) {
        AP_AT(AP_CONTROL);
        ctl_ap_point((int)vp, &a->stop);   /* control port: paused */
        if (a->stop || g_quit) break;
        HRESULT hr;
        for (int q = 0; ; q++) {   /* quick port answers go straight back in (whp_quick_io()) */
            xs_run_enter(&a->xc);
            AP_AT(AP_GUEST);
            whp_tsc_first_run(vp);   /* after a load */
            whp_hv_first_run(vp);   /* after a -hyperv load */
            hr = WHvRunVirtualProcessor(g_part, vp, &ex, sizeof ex);
            a->reason = (LONG)ex.ExitReason; a->exits++; a->rip = (LONG64)ex.VpContext.Rip;
            if (ex.ExitReason == WHvRunVpExitReasonMemoryAccess) a->gpa = (LONG64)ex.MemoryAccess.Gpa;
            xs_run_exit(&a->xc);
            whp_hv_run_log(vp);
            if (FAILED(hr) || q >= QUICK_RUNS || a->stop || !whp_quick_io(vp, &ex, &a->xc)) break;
        }
        if (FAILED(hr)) { crash("WHvRunVirtualProcessor (CPU %u) failed: 0x%08lX", vp, (unsigned long)hr); continue; }
        if (ex.ExitReason != WHvRunVpExitReasonInvalidVpRegisterValue) whp_dbg[vp].inj = -1;   /* a give-back took */
        if (ex.ExitReason == WHvRunVpExitReasonCanceled) continue;
        if (ex.ExitReason == WHvRunVpExitReasonX64Halt) { AP_AT(AP_HALT); Sleep(1); continue; }   /* see WHP_VERIFY.md */
        /* SECURITY.md SEC-009: reset, don't exit the process - see the KVM
         * side (src/vslop_kvm.c) for the full reasoning. CPU 0's loop
         * already resets on g_reset; this thread just stops touching its
         * own (about to be destroyed) vCPU, same as it already does for
         * a->stop/g_quit. */
        if (ex.ExitReason == WHvRunVpExitReasonUnrecoverableException) { InterlockedExchange(&g_reset, 1); break; }
        uint64_t xe = xs_start();
        AP_AT(AP_LOCK);
        if (!ap_lock(a)) break;
        AP_AT(AP_HANDLER);
        xs_add(XS_LOCK, xe);
        xe = xs_handler_begin();
        if (vm_crash_test()) {   /* VSLOP_DEBUG=crashtest */
            crash("Unhandled exit reason 0x%X on CPU %u (simulated: VSLOP_DEBUG=crashtest)", (unsigned)ex.ExitReason, vp);
            UNLOCK();
            continue;
        }
        whp_xkind = XS_OTHER;
        switch (ex.ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: handle_io(vp, &ex); break;
        case WHvRunVpExitReasonMemoryAccess: handle_mmio(vp, &ex); break;
        case WHvRunVpExitReasonX64ApicEoi: ioapic_eoi((uint8_t)ex.ApicEoi.InterruptVector); whp_xkind = XS_EOI; break;
        case WHvRunVpExitReasonX64Cpuid: cpuid_exit(vp, &ex); whp_xkind = XS_CPUID; break;
        case WHvRunVpExitReasonX64MsrAccess: msr_exit(vp, &ex); whp_xkind = XS_MSR; break;
        case WHvRunVpExitReasonException: whp_exception(vp, &ex); break;
        case WHvRunVpExitReasonInvalidVpRegisterValue: whp_bad_vp_state(vp); break;
        case WHvRunVpExitReasonHypercall: hypercall_exit(vp, &ex); break;   /* VSLOP_DEBUG=gpup */
        default: crash("Unhandled exit reason 0x%X on CPU %u", (unsigned)ex.ExitReason, vp);
        }
        xs_exit_done(&a->xc, whp_xkind, xe);
        UNLOCK();
    }
    return 0;
}
static DWORD WINAPI ap_thread(LPVOID arg)
{
    HANDLE av = prio_enter();
    DWORD r = ap_run((UINT32)(uintptr_t)arg);
    prio_leave(av);
    return r;
}
static void ap_start(int i)
{
    aps[i].stop = 0;
    xs_cpu_init(&aps[i].xc);
    aps[i].th = CreateThread(NULL, 0, ap_thread, (LPVOID)(uintptr_t)i, 0, NULL);
    if (!aps[i].th) die("cannot start the thread for CPU %d", i);
}
static void ap_stop(int i)
{
    aps[i].stop = 1;
    WHvCancelRunVirtualProcessor(g_part, (UINT32)i, 0);
    ctl_park_wake();   /* or out of its parked wait */
    WaitForSingleObject(aps[i].th, INFINITE);
    CloseHandle(aps[i].th);
}

/* VSLOP_DEBUG=stat: every 2 s, where CPU 0 is and what it has been doing
 * (exits by kind since the last line, the PIC's state, the bytes at RIP) -
 * for finding where a guest hangs. */
static int stat_dbg, stat_seen;
/* exits by kind: since the last stat line (st_n), and since the last time
 * the control port's "stat" asked (st_c) */
typedef struct { unsigned io, mmio, cpuid, halt, win, cancel, eoi, other; unsigned port; uint64_t gpa; } StatCount;
static StatCount st_n, st_c;
/* guest virtual address -> bytes, through CPU 0's page tables; zeros if unmapped */
static void stat_read(uint64_t lin, uint8_t *b, unsigned n)
{
    memset(b, 0, n);
    for (unsigned i = 0; i < n; i++) {
        uint64_t gpa;
        WHV_TRANSLATE_GVA_RESULT tr;
        memset(&tr, 0, sizeof tr);
        if (FAILED(WHvTranslateGva(g_part, 0, lin + i, WHvTranslateGvaFlagValidateRead | WHvTranslateGvaFlagPrivilegeExempt,
                                   &tr, &gpa)) || tr.ResultCode != WHvTranslateGvaResultSuccess) return;
        gpa_read(gpa, b + i, 1);   /* not RAM: b[i] keeps its value */
    }
}
static void stat_exit(const WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    for (StatCount *c = &st_n; c; c = c == &st_n ? &st_c : NULL)
        switch (ex->ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: c->io++; c->port = ex->IoPortAccess.PortNumber; break;
        case WHvRunVpExitReasonMemoryAccess: c->mmio++; c->gpa = ex->MemoryAccess.Gpa; break;
        case WHvRunVpExitReasonX64Cpuid: c->cpuid++; break;
        case WHvRunVpExitReasonX64Halt: c->halt++; break;
        case WHvRunVpExitReasonX64InterruptWindow: c->win++; break;
        case WHvRunVpExitReasonCanceled: c->cancel++; break;
        case WHvRunVpExitReasonX64ApicEoi: c->eoi++; break;
        default: c->other++; break;
        }
    if (!debug_on("stat", &stat_seen, &stat_dbg)) return;
    static uint64_t last;
    uint64_t now = host_ns();
    if (now - last < 2000000000ULL) return;
    last = now;
    uint8_t code[12], stk[48];
    stat_read(ex->VpContext.Cs.Base + ex->VpContext.Rip, code, sizeof code);
    WHV_REGISTER_NAME rn[8] = { WHvX64RegisterRsp, WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx,
                                WHvX64RegisterR8, WHvX64RegisterCr8, WHvRegisterInternalActivityState, WHvX64RegisterCr3 };
    WHV_REGISTER_VALUE rv[8];
    memset(rv, 0, sizeof rv);
    WHvGetVirtualProcessorRegisters(g_part, 0, rn, 8, rv);
    stat_read(rv[0].Reg64, stk, sizeof stk);
    fprintf(stderr, "stat: rip %04X:%llX if=%d | io %u (port %X) mmio %u (%llX) cpuid %u halt %u window %u cancel %u eoi %u other %u"
            " | pic irr %02X isr %02X imr %02X | code",
            (unsigned)ex->VpContext.Cs.Selector, (unsigned long long)ex->VpContext.Rip, (int)((ex->VpContext.Rflags >> 9) & 1),
            st_n.io, st_n.port, st_n.mmio, (unsigned long long)st_n.gpa, st_n.cpuid, st_n.halt, st_n.win, st_n.cancel, st_n.eoi,
            st_n.other, pic_m.irr, pic_m.isr, pic_m.imr);
    for (unsigned i = 0; i < sizeof code; i++) fprintf(stderr, " %02X", code[i]);
    fprintf(stderr, "\n      rax %llX rcx %llX rdx %llX r8 %llX cr8 %llX cr3 %llX halted %d | stack",
            (unsigned long long)rv[1].Reg64, (unsigned long long)rv[2].Reg64, (unsigned long long)rv[3].Reg64,
            (unsigned long long)rv[4].Reg64, (unsigned long long)rv[5].Reg64, (unsigned long long)rv[7].Reg64,
            (int)rv[6].InternalActivity.HaltSuspend);
    for (unsigned i = 0; i < sizeof stk; i += 8) { uint64_t q; memcpy(&q, stk + i, 8); fprintf(stderr, " %llX", (unsigned long long)q); }
    /* disk activity since the last line: reads and writes, MB, failures */
    static uint64_t p_rd, p_wr, p_rdb, p_wrb, p_fail;
    fprintf(stderr, "\n      disk: %llu reads (%.1f MB), %llu writes (%.1f MB), %llu failed",
            (unsigned long long)(disk_st_rd - p_rd), (double)(disk_st_rd_b - p_rdb) / 1048576.0,
            (unsigned long long)(disk_st_wr - p_wr), (double)(disk_st_wr_b - p_wrb) / 1048576.0,
            (unsigned long long)(disk_st_fail - p_fail));
    p_rd = disk_st_rd; p_wr = disk_st_wr; p_rdb = disk_st_rd_b; p_wrb = disk_st_wr_b; p_fail = disk_st_fail;
    fprintf(stderr, "\n");
    /* stuck in one place for three lines: dump, once, the code before and at
     * RIP and before the return address on the stack, for disassembly */
    static int same, dumped;
    uint64_t rip = ex->VpContext.Rip;
    int quiet = !(st_n.io | st_n.mmio | st_n.cpuid | st_n.halt | st_n.win | st_n.eoi | st_n.other) &&
                !((ex->VpContext.Rflags >> 9) & 1);
    same = quiet ? same + 1 : 0;
    if (same == 3 && !dumped) {
        dumped = 1;
        uint64_t ret;
        memcpy(&ret, stk, 8);
        /* also: the code around the address in each bug check's 4th
         * parameter (stack 0x7D8 and 0x2548 = KeBugCheckEx's 5th argument for
         * this kernel's frame sizes; harmless if not) */
        uint8_t sb[8];
        uint64_t p4a = 0, p4b = 0;
        stat_read(rv[0].Reg64 + 0x7D8, sb, 8); memcpy(&p4a, sb, 8);
        stat_read(rv[0].Reg64 + 0x2548, sb, 8); memcpy(&p4b, sb, 8);
        uint64_t at[4] = { rip, ret, p4a, p4b };
        for (int k = 0; k < 4; k++) {
            if (k >= 2 && at[k] >> 48 != 0xFFFF) continue;
            uint8_t b[256];
            stat_read(at[k] - 192, b, sizeof b);
            fprintf(stderr, "dump %s %llX-192:", k == 0 ? "rip" : k == 1 ? "caller" : "p4", (unsigned long long)at[k]);
            for (unsigned i = 0; i < sizeof b; i++) fprintf(stderr, "%s%02X", i % 32 ? "" : "\n  ", b[i]);
            fprintf(stderr, "\n");
        }
        WHV_REGISTER_NAME gn[14] = { WHvX64RegisterRbx, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
                                     WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterR12,
                                     WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15, WHvX64RegisterCr0,
                                     WHvX64RegisterCr4, WHvX64RegisterEfer };
        WHV_REGISTER_VALUE gv[14];
        memset(gv, 0, sizeof gv);
        WHvGetVirtualProcessorRegisters(g_part, 0, gn, 14, gv);
        fprintf(stderr, "dump regs rbx rbp rsi rdi r9-r15 cr0 cr4 efer:");
        for (int i = 0; i < 14; i++) fprintf(stderr, " %llX", (unsigned long long)gv[i].Reg64);
        /* up to 64 KB of stack: (1) every quadword that looks like a return
         * address into the kernel image (within 32 MB of RIP), the call
         * chain; (2) each KeBugCheckEx frame, found by the return address
         * KeBugCheck2 -> KeBugCheckEx seen at stack+0x770 in the first dump:
         * the bug check code and its four parameters follow it at +0x48. */
        static uint8_t deep[65536];
        stat_read(rv[0].Reg64, deep, sizeof deep);
        uint64_t kbce_ret;
        memcpy(&kbce_ret, deep + 0x770, 8);
        fprintf(stderr, "dump chain (offset=value):");
        int k2 = 0;
        for (unsigned i = 0; i < sizeof deep; i += 8) {
            uint64_t q;
            memcpy(&q, deep + i, 8);
            if (q >> 48 == 0xFFFF && q - (rip & ~0x1FFFFFFULL) < 0x4000000ULL)
                fprintf(stderr, "%s%X=%llX", k2++ % 6 ? " " : "\n  ", i, (unsigned long long)q);
        }
        fprintf(stderr, "\n");
        (void)kbce_ret;
        /* a return address whose call (E8 rel32) went to a function that
         * begins as KeBugCheckEx does - storing rcx, rdx, r8, r9 in its home
         * area - marks a KeBugCheckEx frame: code and parameters follow */
        static const uint8_t kbce_pro[15] = { 0x48,0x89,0x4C,0x24,0x08, 0x48,0x89,0x54,0x24,0x10, 0x4C,0x89,0x44,0x24,0x18 };
        for (unsigned i = 0; i + 0x30 <= sizeof deep; i += 8) {
            uint64_t q[6];
            memcpy(q, deep + i, sizeof q);
            if (q[0] >> 48 != 0xFFFF) continue;
            uint8_t cb[5], pro[15];
            stat_read(q[0] - 5, cb, 5);
            if (cb[0] != 0xE8) continue;
            int32_t rel;
            memcpy(&rel, cb + 1, 4);
            uint64_t tgt = q[0] + (int64_t)rel;
            stat_read(tgt, pro, sizeof pro);
            if (memcmp(pro, kbce_pro, sizeof pro)) continue;
            fprintf(stderr, "dump bugcheck at %X: caller %llX code %llX params %llX %llX %llX %llX\n", i,
                    (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
                    (unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5]);
        }
        /* and the last 2 KB of what was read, whatever it is */
        fprintf(stderr, "dump tail (offset=value):");
        k2 = 0;
        unsigned top = 0;
        for (unsigned i = 0; i < sizeof deep; i += 8) { uint64_t q; memcpy(&q, deep + i, 8); if (q) top = i; }
        for (unsigned i = top > 2048 ? top - 2048 : 0; i <= top; i += 8) {
            uint64_t q;
            memcpy(&q, deep + i, 8);
            if (q) fprintf(stderr, "%s%X=%llX", k2++ % 6 ? " " : "\n  ", i, (unsigned long long)q);
        }
        fprintf(stderr, "\n");
    }
    memset(&st_n, 0, sizeof st_n);
}

/* ------------------------------------------- control port (control.h) */
int ctl_plat_regs(CtlRegs *r)
{
    static const WHV_REGISTER_NAME nm[29] = {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
        WHvX64RegisterR8, WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterCr0, WHvX64RegisterCr2,
        WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer,
        WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterEs,
        WHvX64RegisterFs, WHvX64RegisterGs };
    WHV_REGISTER_VALUE v[29];
    memset(v, 0, sizeof v);
    if (!g_part || FAILED(WHvGetVirtualProcessorRegisters(g_part, 0, nm, 29, v))) return 0;
    for (int i = 0; i < 16; i++) r->gpr[i] = v[i].Reg64;
    r->rip = v[16].Reg64; r->rflags = v[17].Reg64; r->cr0 = v[18].Reg64; r->cr2 = v[19].Reg64;
    r->cr3 = v[20].Reg64; r->cr4 = v[21].Reg64; r->efer = v[22].Reg64;
    for (int i = 0; i < 6; i++) { r->sel[i] = v[23 + i].Segment.Selector; r->base[i] = v[23 + i].Segment.Base; }
    return 1;
}
/* What VSLOP_DEBUG=stat prints, on request: CPU 0's place, its exits by
 * kind since the last request, the code at RIP. */
void ctl_plat_stat(CtlOut *o)
{
    CtlRegs r;
    if (!ctl_plat_regs(&r)) { co_printf(o, "cpu 0: cannot read its registers\n"); return; }
    WHV_REGISTER_NAME an = WHvRegisterInternalActivityState;
    WHV_REGISTER_VALUE av;
    memset(&av, 0, sizeof av);
    WHvGetVirtualProcessorRegisters(g_part, 0, &an, 1, &av);
    uint8_t code[12];
    stat_read(r.base[0] + r.rip, code, sizeof code);
    co_printf(o, "cpu 0: rip %04X:%llX if=%d halted %d | code", r.sel[0], (unsigned long long)r.rip,
              (int)((r.rflags >> 9) & 1), (int)av.InternalActivity.HaltSuspend);
    for (unsigned i = 0; i < sizeof code; i++) co_printf(o, " %02X", code[i]);
    co_printf(o, "\n      rax %llX rcx %llX rdx %llX rsp %llX cr0 %llX cr3 %llX\n",
              (unsigned long long)r.gpr[0], (unsigned long long)r.gpr[1], (unsigned long long)r.gpr[2],
              (unsigned long long)r.gpr[4], (unsigned long long)r.cr0, (unsigned long long)r.cr3);
    co_printf(o, "      exits since the last stat: io %u (port %X) mmio %u (%llX) cpuid %u halt %u window %u cancel %u eoi %u other %u\n",
              st_c.io, st_c.port, st_c.mmio, (unsigned long long)st_c.gpa, st_c.cpuid, st_c.halt, st_c.win, st_c.cancel,
              st_c.eoi, st_c.other);
    memset(&st_c, 0, sizeof st_c);
    /* the other CPUs: where each thread is (a CPU stuck in vslop shows
     * here), and the registers if the hypervisor gives them while it runs */
    static const char *const wn[] = { "in the guest", "waiting for the device lock", "in an exit handler",
                                      "at the control point (paused?)", "halted (sleeping 1 ms)" };
    uint64_t now = host_ns();
    for (int i = 1; i < g_ncpu && i < 64 && g_part; i++) {
        ApCpu *a = &aps[i];
        LONG w = a->where, n = InterlockedExchange(&a->exits, 0);
        uint64_t since = (uint64_t)a->since;
        co_printf(o, "cpu %d: %s for %llu ms; %ld exits since the last stat, the last reason 0x%lX rip %llX gpa %llX\n", i,
                  w >= 0 && w < (LONG)(sizeof wn / sizeof wn[0]) ? wn[w] : "?",
                  (unsigned long long)(since && now > since ? (now - since) / 1000000 : 0), (long)n, (long)a->reason,
                  (unsigned long long)a->rip, (unsigned long long)a->gpa);
        WHV_REGISTER_NAME rn[6] = { WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterCr3, WHvX64RegisterCs,
                                    WHvRegisterInternalActivityState, WHvX64RegisterRsp };
        WHV_REGISTER_VALUE rv[6];
        memset(rv, 0, sizeof rv);
        HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, (UINT32)i, rn, 6, rv);
        if (FAILED(hr)) { co_printf(o, "      registers: not while it runs (0x%08lX)\n", (unsigned long)hr); continue; }
        co_printf(o, "      rip %04X:%llX if=%d halted %d rsp %llX cr3 %llX\n", rv[3].Segment.Selector,
                  (unsigned long long)rv[0].Reg64, (int)((rv[1].Reg64 >> 9) & 1), (int)rv[4].InternalActivity.HaltSuspend,
                  (unsigned long long)rv[5].Reg64, (unsigned long long)rv[2].Reg64);
    }
}
void ctl_plat_kick(int all)
{
    kick();
    if (!all) return;
    LOCK();   /* the partition exists as long as this is held */
    for (int i = 1; i < g_ncpu && g_part; i++) WHvCancelRunVirtualProcessor(g_part, (UINT32)i, 0);
    UNLOCK();
}

/* ------------------------------------------------- GDB stub (gdbstub.h)
 * Called on the CPU's own thread. Software breakpoints: #BP exits
 * (exception bitmap bit 3); single step: TF in RFLAGS and #DB exits (bit
 * 1); hardware breakpoints: DR0-DR3/DR7, the guest's own values kept and
 * put back when gdb no longer uses them. */

/* Fixes bench report 2026-12-17 18:51 (crash): a CPU parked by gdb while
 * it was halted (WHP's own HaltSuspend in WHvRegisterInternalActivityState,
 * not this file's idle-wait loop - see halt_wait()) stayed marked halted
 * internally even though gdb_plat_get()/gdb_plat_set()/gdb_plat_debug()
 * read and wrote its ordinary registers successfully; the next
 * WHvRunVirtualProcessor() on that CPU then failed outright with
 * WHV_E_INVALID_VP_STATE, killing vslop (bench trace: the CPU that failed
 * was always the one that had been halted, not the one gdb actually
 * stopped at). hv_intr_inject() already had to clear this exact flag
 * before waking CPU 0 for an interrupt (WHP_VERIFY.md item 5); gdb's own
 * register/debug-register writes need the same clearing before a halted
 * CPU can be resumed through it, which this does at the top of
 * gdb_plat_set() and gdb_plat_debug() below - the two places that write
 * registers back before a continue. Not clearing it when it was not set
 * costs nothing extra (the read-only check), and gdb_plat_get() itself
 * (a pure read) is left alone: the bench's own register dump of the
 * halted CPU came back correct before this fix, so reads were never the
 * problem.
 * Not verified on real WHP yet - reasoned from the existing
 * hv_intr_inject() precedent and the bench's diagnostic dump, which is
 * exactly the kind of recalled-rather-than-checked API behaviour this
 * project's own convention is to flag plainly rather than assert
 * confidently: please re-run the bench's exact repro (hbreak on a 2-CPU
 * guest, continue) after this. */
static int whp_clear_halt(int cpu)
{
    if (!g_part || cpu < 0 || cpu >= g_ncpu) return 0;
    WHV_REGISTER_NAME an = WHvRegisterInternalActivityState;
    WHV_REGISTER_VALUE av;
    memset(&av, 0, sizeof av);
    if (FAILED(WHvGetVirtualProcessorRegisters(g_part, (UINT32)cpu, &an, 1, &av))) return 0;
    if (!av.InternalActivity.HaltSuspend) return 1;
    av.InternalActivity.HaltSuspend = 0;
    return SUCCEEDED(WHvSetVirtualProcessorRegisters(g_part, (UINT32)cpu, &an, 1, &av));
}
int gdb_plat_get(int cpu, GdbRegs *r)
{
    static const WHV_REGISTER_NAME nm[31] = {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
        WHvX64RegisterR8, WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterCr0, WHvX64RegisterCr2,
        WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer,
        WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterEs,
        WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterCr8, WHvX64RegisterKernelGsBase };
    WHV_REGISTER_VALUE v[31];
    memset(v, 0, sizeof v);
    if (!g_part || cpu < 0 || cpu >= g_ncpu || FAILED(WHvGetVirtualProcessorRegisters(g_part, (UINT32)cpu, nm, 31, v))) return 0;
    for (int i = 0; i < 16; i++) r->gpr[i] = v[i].Reg64;
    r->rip = v[16].Reg64; r->rflags = v[17].Reg64; r->cr0 = v[18].Reg64; r->cr2 = v[19].Reg64;
    r->cr3 = v[20].Reg64; r->cr4 = v[21].Reg64; r->efer = v[22].Reg64;
    for (int i = 0; i < 6; i++) { r->sel[i] = v[23 + i].Segment.Selector; r->base[i] = v[23 + i].Segment.Base; }
    r->cr8 = v[29].Reg64; r->k_gs_base = v[30].Reg64;
    r->bits = (r->efer & 0x400) && v[23].Segment.Long ? 64 : v[23].Segment.Default ? 32 : 16;
    return 1;
}
int gdb_plat_set(int cpu, const GdbRegs *r)
{
    whp_clear_halt(cpu);   /* see its comment: a halted CPU must not stay marked so once gdb touches it */
    static const WHV_REGISTER_NAME nm[18] = {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
        WHvX64RegisterR8, WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags };
    WHV_REGISTER_VALUE v[18];
    memset(v, 0, sizeof v);
    for (int i = 0; i < 16; i++) v[i].Reg64 = r->gpr[i];
    v[16].Reg64 = r->rip; v[17].Reg64 = r->rflags | 2;
    return g_part && cpu >= 0 && cpu < g_ncpu && SUCCEEDED(WHvSetVirtualProcessorRegisters(g_part, (UINT32)cpu, nm, 18, v));
}
/* Fixes bench report 2026-12-17 19:29 (crash, re-opened - whp_clear_halt()
 * above was a real fix for a real problem, just not THE problem here):
 * gdb_plat_debug() used to recompute and apply this same partition-wide
 * property from inside itself, on each CPU's own thread, independently,
 * right before that CPU's own next entry - the bench's instrumented trace
 * caught two CPUs doing exactly that concurrently (each deciding it
 * needed to flip the bitmap on, moments before one of them tried to run),
 * and WHP left the one that lost the race unable to run at all
 * (WHV_E_INVALID_VP_STATE), confirmed by the bench's own experiment:
 * setting this bitmap once at partition setup and never touching it again
 * at runtime made the crash disappear across 8 sessions. Only gdbstub.h's
 * gdb_attach(), its Z/z handler and gdb_detach() call this now - all
 * three only when every CPU is already confirmed parked (see
 * gdb_plat_intercepts()'s declaration in gdbstub.h) - so no two CPUs can
 * ever be racing a Run call against this write again. */
void gdb_plat_intercepts(int bp, int db)
{
    if (!g_part || !whp_exc_ok) return;
    UINT64 want = (bp ? 1u << 3 : 0) | (db ? 1u << 1 : 0);
    if (want == whp_exc_bitmap) return;
    WHV_PARTITION_PROPERTY pp;
    memset(&pp, 0, sizeof pp);
    pp.ExceptionExitBitmap = want;
    if (SUCCEEDED(WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeExceptionExitBitmap, &pp, sizeof pp)))
        whp_exc_bitmap = want;
}
void gdb_plat_debug(int cpu, const GdbDebug *d)
{
    if (!g_part || !whp_exc_ok || cpu < 0 || cpu >= g_ncpu) return;
    whp_clear_halt(cpu);   /* see whp_clear_halt()'s comment above gdb_plat_get() */
    UINT32 vp = (UINT32)cpu;
    WhpDbg *w = &whp_dbg[cpu];
    static const WHV_REGISTER_NAME dn[5] = { WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2, WHvX64RegisterDr3, WHvX64RegisterDr7 };
    if (d->dr7 || w->dr_ours) {
        WHV_REGISTER_VALUE v[5];
        memset(v, 0, sizeof v);
        if (!w->dr_ours) {
            if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, dn, 5, v)))
                for (int i = 0; i < 5; i++) w->guest_dr[i] = v[i].Reg64;
            else w->guest_dr[4] = 0x400;
        }
        for (int i = 0; i < 4; i++) v[i].Reg64 = d->dr7 ? d->dr[i] : w->guest_dr[i];
        v[4].Reg64 = d->dr7 ? d->dr7 | 0x400 : w->guest_dr[4];
        if (SUCCEEDED(WHvSetVirtualProcessorRegisters(g_part, vp, dn, 5, v))) w->dr_ours = d->dr7 != 0;
    }
    if (d->step != w->tf_ours) {
        WHV_REGISTER_NAME fn = WHvX64RegisterRflags;
        WHV_REGISTER_VALUE fv;
        memset(&fv, 0, sizeof fv);
        if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &fn, 1, &fv))) {
            if (d->step) { w->tf_guest = (fv.Reg64 & 0x100) != 0; fv.Reg64 |= 0x100; }
            else if (!w->tf_guest) fv.Reg64 &= ~0x100ull;
            if (SUCCEEDED(WHvSetVirtualProcessorRegisters(g_part, vp, &fn, 1, &fv))) w->tf_ours = d->step;
        }
    }
}
/* GDB_CAN_SW_DR: gdb's software breakpoints go into free debug registers
 * first (gdbstub.h's gdb_sw_dr()), so #BP is not intercepted and the
 * guest's own INT3 (Linux's text_poke and kprobes, Windows' debug breaks)
 * never exits: WHP would not take a #BP back (docs/BENCH_REPORTS.md
 * 2026-12-17 21:46; whp_give_back()). Only past four breakpoints and
 * watchpoints together does INT3 come in. ICEBP (0xF1) breakpoints were
 * tried first (2026-12-18): with #DB intercepted, WHP on the bench's AMD
 * host never exits on ICEBP - the guest took its own #DB at the F1 again
 * and again (Linux: soft lockup). */
int gdb_plat_caps(void) { return whp_exc_ok ? GDB_CAN_SW | GDB_CAN_HW | GDB_CAN_STEP | GDB_CAN_SW_DR : 0; }

/* -------------------------------------------- per-vCPU state (src/core/vslop_snap.c, Stage V)
 * Same style as gdb_plat_get()/set() above, extended to every field
 * struct CpuState needs. WHV_X64_SEGMENT_REGISTER's .Limit and
 * .Attributes fields (CS/SS/DS/ES/FS/GS, and LDTR/TR - the WHP API treats
 * both as ordinary segment registers, same shape) sit alongside the
 * already-used .Selector/.Base/.Long/.Default in the same union, and
 * .Attributes is documented as exactly the bits struct CpuState's
 * SegState.attrib wants (src/core/vslop_snap.c's comment); WHV_X64_TABLE_REGISTER's
 * .Base/.Limit (GDTR/IDTR) are recalled the same way - from the public
 * WinHvPlatformDefs.h layout, not checked against the real header in this
 * sandbox (no Windows SDK/MinGW here - same limitation as every other WHP
 * change in this project, docs/WHP_VERIFY.md). */
/* Third increment (src/core/vslop_snap.c): MSRs by register name, XSAVE, the
 * emulated local APIC and the event/activity registers. Each MSR alone, so
 * one this Windows does not know is skipped rather than failing them all. */
static int whp_msr_name(uint32_t idx, WHV_REGISTER_NAME *n)
{
    static const struct { uint32_t i; WHV_REGISTER_NAME n; } t[] = {
        { 0x10, WHvX64RegisterTsc }, { 0x1B, WHvX64RegisterApicBase },
        { 0x174, WHvX64RegisterSysenterCs }, { 0x175, WHvX64RegisterSysenterEsp }, { 0x176, WHvX64RegisterSysenterEip },
        { 0x277, WHvX64RegisterPat }, { 0x2FF, WHvX64RegisterMsrMtrrDefType },
        { 0x250, WHvX64RegisterMsrMtrrFix64k00000 }, { 0x258, WHvX64RegisterMsrMtrrFix16k80000 },
        { 0x259, WHvX64RegisterMsrMtrrFix16kA0000 },
        { 0x268, WHvX64RegisterMsrMtrrFix4kC0000 }, { 0x269, WHvX64RegisterMsrMtrrFix4kC8000 },
        { 0x26A, WHvX64RegisterMsrMtrrFix4kD0000 }, { 0x26B, WHvX64RegisterMsrMtrrFix4kD8000 },
        { 0x26C, WHvX64RegisterMsrMtrrFix4kE0000 }, { 0x26D, WHvX64RegisterMsrMtrrFix4kE8000 },
        { 0x26E, WHvX64RegisterMsrMtrrFix4kF0000 }, { 0x26F, WHvX64RegisterMsrMtrrFix4kF8000 },
        { 0x200, WHvX64RegisterMsrMtrrPhysBase0 }, { 0x201, WHvX64RegisterMsrMtrrPhysMask0 },
        { 0x202, WHvX64RegisterMsrMtrrPhysBase1 }, { 0x203, WHvX64RegisterMsrMtrrPhysMask1 },
        { 0x204, WHvX64RegisterMsrMtrrPhysBase2 }, { 0x205, WHvX64RegisterMsrMtrrPhysMask2 },
        { 0x206, WHvX64RegisterMsrMtrrPhysBase3 }, { 0x207, WHvX64RegisterMsrMtrrPhysMask3 },
        { 0x208, WHvX64RegisterMsrMtrrPhysBase4 }, { 0x209, WHvX64RegisterMsrMtrrPhysMask4 },
        { 0x20A, WHvX64RegisterMsrMtrrPhysBase5 }, { 0x20B, WHvX64RegisterMsrMtrrPhysMask5 },
        { 0x20C, WHvX64RegisterMsrMtrrPhysBase6 }, { 0x20D, WHvX64RegisterMsrMtrrPhysMask6 },
        { 0x20E, WHvX64RegisterMsrMtrrPhysBase7 }, { 0x20F, WHvX64RegisterMsrMtrrPhysMask7 },
        { 0xC0000081u, WHvX64RegisterStar }, { 0xC0000082u, WHvX64RegisterLstar },
        { 0xC0000083u, WHvX64RegisterCstar }, { 0xC0000084u, WHvX64RegisterSfmask },
        { 0xC0000102u, WHvX64RegisterKernelGsBase }, { 0xC0000103u, WHvX64RegisterTscAux },
        /* newer than this MinGW-w64's header: the Windows SDK's numbers (mingw-w64 master agrees) */
        { 0x48, (WHV_REGISTER_NAME)0x00002084 },          /* WHvX64RegisterSpecCtrl */
        { 0xDA0, (WHV_REGISTER_NAME)0x0000208B },         /* WHvX64RegisterXss */
        { 0x6A0, (WHV_REGISTER_NAME)0x0000208C },         /* WHvX64RegisterUCet */
        { 0x6A2, (WHV_REGISTER_NAME)0x0000208D },         /* WHvX64RegisterSCet */
        { SNAP_MSR_SSP, (WHV_REGISTER_NAME)0x0000208E },  /* WHvX64RegisterSsp */
        { 0x6A4, (WHV_REGISTER_NAME)0x0000208F },         /* WHvX64RegisterPl0Ssp .. Pl3Ssp */
        { 0x6A5, (WHV_REGISTER_NAME)0x00002090 }, { 0x6A6, (WHV_REGISTER_NAME)0x00002091 },
        { 0x6A7, (WHV_REGISTER_NAME)0x00002092 },
        { 0x6A8, (WHV_REGISTER_NAME)0x00002093 },         /* WHvX64RegisterInterruptSspTableAddr */
    };
    for (size_t k = 0; k < sizeof t / sizeof t[0]; k++) if (t[k].i == idx) { *n = t[k].n; return 1; }
    return 0;
}
/* Looked up at run time, not imported: the XSAVE and the State2 calls are
 * newer than the rest of WinHvPlatform.dll's API, and vslop.exe should
 * still start on a Windows without them (snapshots then refuse). */
typedef HRESULT (WINAPI *WhpGetBlob)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32, UINT32 *);
typedef HRESULT (WINAPI *WhpSetBlob)(WHV_PARTITION_HANDLE, UINT32, const VOID *, UINT32);
static FARPROC whp_proc(const char *name)
{
    HMODULE m = GetModuleHandleA("WinHvPlatform.dll");
    return m ? GetProcAddress(m, name) : NULL;
}
#define WHP_DYN(type, name) ((type)(void (*)(void))whp_proc(name))

/* VSLOP_DEBUG=gpup (dev/vmbus.h, docs/GPUP_PLAN.md): the VMBus on WHP.
 * The hypervisor runs the guest's SynIC; vslop gets the guest's
 * HvPostMessage and HvSignalEvent as hypercall exits (HypercallExit) and
 * answers through WHvPostVirtualProcessorSynicMessage and
 * WHvSignalVirtualProcessorSynicEvent (the partition needs SignalEvents).
 * Both calls are newer than the MinGW-w64 headers this builds with, so
 * they are looked up at run time; their declarations follow the Windows
 * SDK's WinHvPlatform.h (checked against mingw-w64 master, 2026-12). */
typedef struct { UINT32 VpIndex; UINT8 TargetSint, TargetVtl; UINT16 FlagNumber; } VslopSynicEvent;   /* WHV_SYNIC_EVENT_PARAMETERS */
typedef HRESULT (WINAPI *WhpPostSynic)(WHV_PARTITION_HANDLE, UINT32, UINT32, const VOID *, UINT32);
typedef HRESULT (WINAPI *WhpSignalSynic)(WHV_PARTITION_HANDLE, VslopSynicEvent, BOOL *);
static WhpPostSynic whp_post_synic;
static WhpSignalSynic whp_signal_synic;

/* Called by hyperv_enable() with the features the guest gets and what this
 * Windows offers: 1 = add SignalEvents (the bus can be on). */
static int whp_vmbus_prepare(uint32_t got, uint64_t have)
{
    if (!vmbus_wanted()) return 0;
    whp_post_synic = WHP_DYN(WhpPostSynic, "WHvPostVirtualProcessorSynicMessage");
    whp_signal_synic = WHP_DYN(WhpSignalSynic, "WHvSignalVirtualProcessorSynicEvent");
    if (!(got & HVF_SYNIC)) return 0;   /* whp_vmbus_why says so already */
    if (!(have & HVW_SIGNAL_EVENTS)) whp_vmbus_why = "this Windows does not offer the SignalEvents synthetic feature";
    else if (!whp_post_synic || !whp_signal_synic)
        whp_vmbus_why = "this Windows has no WHvPostVirtualProcessorSynicMessage or WHvSignalVirtualProcessorSynicEvent";
    else whp_vmbus_want = 1;
    return whp_vmbus_want;
}

/* VmbusOps (device lock held, g_part steady under it). A failed post is
 * taken as a busy message slot and retried from the poll: which HRESULT
 * WHP gives for a slot the guest has not freed is not known yet. */
static void whp_synic_dump(uint32_t vp, uint32_t sint);   /* below, with the SynIC register numbers */
static int whp_vmbus_post(uint32_t vp, uint32_t sint, const uint8_t msg[VMB_MSG_SIZE])
{
    static unsigned fails;
    static int dumped;
    HRESULT hr = whp_post_synic(g_part, vp, sint, msg, VMB_MSG_SIZE);
    if (SUCCEEDED(hr)) return 0;
    if (fails < 3) {   /* the core says how each message fares; these say why, the first times */
        fails++;
        vlog(LOG_NOTE, "vmbus: WHvPostVirtualProcessorSynicMessage(CPU %u, SINT %u) failed (0x%08lX%s)",
             (unsigned)vp, (unsigned)sint, (unsigned long)hr,
             (unsigned long)hr == 0xC0350018ul ? ": HV_STATUS_INVALID_SYNIC_STATE, the SINT or the message page not on yet" :
             (unsigned long)hr == 0xC0350019ul ? ": HV_STATUS_OBJECT_IN_USE, the guest's message slot still full; retried" : "");
    }
    if (!dumped) { dumped = 1; whp_synic_dump(vp, sint); }
    return 1;
}
static int whp_vmbus_signal(uint32_t vp, uint32_t sint, uint32_t flag)
{
    VslopSynicEvent ev;
    BOOL fresh = FALSE;
    memset(&ev, 0, sizeof ev);
    ev.VpIndex = vp;
    ev.TargetSint = (UINT8)sint;
    ev.FlagNumber = (UINT16)flag;
    HRESULT hr = whp_signal_synic(g_part, ev, &fresh);
    if (SUCCEEDED(hr)) return 0;
    log_limit(5, LOG_NOTE, "vmbus: WHvSignalVirtualProcessorSynicEvent(CPU %u, SINT %u, flag %u) failed (0x%08lX)",
              (unsigned)vp, (unsigned)sint, (unsigned)flag, (unsigned long)hr);
    return -1;
}
/* The guest's HvSignalEvent for a channel (test33: no hypercall exit came
 * for it): a notification port per connection id, its event polled from
 * vmbus_poll(). The declarations follow the Windows SDK's WinHvPlatform.h
 * (mingw-w64 master, 2026-12); looked up at run time like the calls above. */
typedef struct {
    UINT32 NotificationPortType;   /* WHvNotificationPortTypeEvent = 2 */
    UINT16 Reserved;
    UINT8 Reserved1, ConnectionVtl;
    union { WHV_DOORBELL_MATCH_DATA Doorbell; struct { UINT32 ConnectionId; } Event; } u;
} VslopNotifyPortParams;   /* WHV_NOTIFICATION_PORT_PARAMETERS */
typedef HRESULT (WINAPI *WhpCreatePort)(WHV_PARTITION_HANDLE, const VslopNotifyPortParams *, HANDLE, PVOID *);
typedef HRESULT (WINAPI *WhpDeletePort)(WHV_PARTITION_HANDLE, PVOID);
#define WHP_PORTS 8
static struct { uint32_t conn; PVOID port; HANDLE ev; } whp_port[WHP_PORTS];
static int whp_vmbus_watch(uint32_t conn, int on)
{
    static WhpCreatePort create;
    static WhpDeletePort del;
    static int looked, told;
    if (!looked) {
        looked = 1;
        create = WHP_DYN(WhpCreatePort, "WHvCreateNotificationPort");
        del = WHP_DYN(WhpDeletePort, "WHvDeleteNotificationPort");
    }
    int i = 0;
    while (i < WHP_PORTS && !(whp_port[i].ev && whp_port[i].conn == conn)) i++;
    if (!on) {
        if (i == WHP_PORTS) return 0;
        if (del) del(g_part, whp_port[i].port);
        CloseHandle(whp_port[i].ev);
        memset(&whp_port[i], 0, sizeof whp_port[i]);
        return 0;
    }
    if (i < WHP_PORTS) return 1;
    for (i = 0; i < WHP_PORTS && whp_port[i].ev; i++) { }
    if (i == WHP_PORTS || !create || !del) {
        if (!told++) vlog(LOG_NOTE, "vmbus: no notification port for connection 0x%X (%s): the ring is polled", (unsigned)conn,
                          i == WHP_PORTS ? "all taken" : "this Windows has no WHvCreateNotificationPort");
        return 0;
    }
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    VslopNotifyPortParams pp;
    memset(&pp, 0, sizeof pp);
    pp.NotificationPortType = 2;
    pp.u.Event.ConnectionId = conn;
    PVOID port = NULL;
    HRESULT hr = ev ? create(g_part, &pp, ev, &port) : E_FAIL;
    vlog(LOG_NOTE, "vmbus: notification port for connection 0x%X: %s (0x%08lX)", (unsigned)conn,
         SUCCEEDED(hr) ? "created" : "refused, the ring is polled", (unsigned long)hr);
    if (FAILED(hr)) { if (ev) CloseHandle(ev); return 0; }
    whp_port[i].conn = conn; whp_port[i].port = port; whp_port[i].ev = ev;
    return 1;
}
static int whp_vmbus_fired(uint32_t conn)
{
    for (int i = 0; i < WHP_PORTS; i++)
        if (whp_port[i].ev && whp_port[i].conn == conn) return WaitForSingleObject(whp_port[i].ev, 0) == WAIT_OBJECT_0;
    return 0;
}
static const VmbusOps whp_vmbus_ops = { whp_vmbus_post, whp_vmbus_signal, whp_vmbus_watch, whp_vmbus_fired };

/* GPU-PV phase 2 (docs/GPUP_PLAN.md): the host adapter that the vGPU's
 * GETINTERNALADAPTERINFO describes, from D3DKMT in gdi32 - queries only:
 * the adapters are enumerated, queried and closed, no device is made.
 * Layouts: the Windows SDK's d3dkmthk.h (x64), written out here as the
 * MinGW-w64 this project builds with has no d3dkmthk.h; the calls are
 * looked up at run time. Every result is logged with its NTSTATUS.
 * VSLOP_GPUP_ADAPTER=HI:LO (hex, as logged) picks an adapter; else the
 * render adapter with the most dedicated video memory. The other
 * VSLOP_GPUP_* variables override what goes to the guest (gpupv_env()). */
typedef LONG KmtStatus;
typedef struct { UINT hAdapter; LUID luid; ULONG sources; BOOL precise; } KmtAdapterInfo;        /* D3DKMT_ADAPTERINFO */
typedef struct { ULONG n; KmtAdapterInfo *adapters; } KmtEnum2;                                   /* D3DKMT_ENUMADAPTERS2 */
typedef struct { UINT hAdapter; UINT type; void *data; UINT size; } KmtQuery;                     /* D3DKMT_QUERYADAPTERINFO */
typedef struct { UINT hAdapter; } KmtClose;                                                       /* D3DKMT_CLOSEADAPTER */
typedef struct { ULONGLONG dedicated_video, dedicated_system, shared_system; } KmtSegSize;        /* D3DKMT_SEGMENTSIZEINFO */
typedef struct { UINT phys_index; UINT key_type; WCHAR *dest; UINT *cch; } KmtPnpKey;            /* D3DKMT_QUERY_PHYSICAL_ADAPTER_PNP_KEY */
typedef KmtStatus (APIENTRY *KmtEnumFn)(KmtEnum2 *);
typedef KmtStatus (APIENTRY *KmtQueryFn)(const KmtQuery *);
typedef KmtStatus (APIENTRY *KmtCloseFn)(const KmtClose *);
typedef struct { UINT version; WCHAR name[260]; } KmtUmdName;                                     /* D3DKMT_UMDFILENAMEINFO */
enum { KMTQAI_UMDRIVERNAME = 1, KMTQAI_GETSEGMENTSIZE = 3, KMTQAI_ADAPTERREGISTRYINFO = 8, KMTQAI_DRIVERVERSION = 13, KMTQAI_ADAPTERTYPE = 15,
       KMTQAI_PHYSICALADAPTERPNPKEY = 41, KMTQAI_WDDM_2_7_CAPS = 70 };
#define KMT_MAX 16



/* dxgk_device_types from D3DKMT_ADAPTERTYPE, as a real host maps them
 * (WSL2 dump, docs/GPUP_PLAN.md: RTX 3080 type 0x31B -> 0xC03, Radeon
 * iGPU 0x2323 -> 0xC00): post device (bit 3) -> post device and post
 * device certain (bits 0, 1); display (bit 1) -> the two DWM clone child
 * id bits (10, 11); software (2) -> 2 and indirect display (6) -> 8 by
 * their names (not seen yet). */
static uint32_t kmt_device_types(uint32_t at)
{
    return (((at >> 3) & 1) ? 3u : 0u) | (at & 4) | (((at >> 6) & 1) << 8) | (((at >> 1) & 1) ? 0xC00u : 0u);
}

/* QUERYADAPTERINFO for the guest (dev_gpupv.c lists the read-only types
 * and sizes it forwards): the backing adapter, opened by its LUID once. */
typedef struct { LUID luid; UINT hAdapter; } KmtOpenLuid;                                          /* D3DKMT_OPENADAPTERFROMLUID */
typedef KmtStatus (APIENTRY *KmtOpenLuidFn)(KmtOpenLuid *);
static KmtQueryFn kmt_qa;
static KmtOpenLuidFn kmt_open;
static LUID kmt_luid;
static UINT kmt_h;
/* The host calls that carry the guest driver's private data (the host
 * driver may read parts of it as handles of this process): an invalid
 * handle raised as an exception there (strict handle checks; the
 * sandbox leaves them off under GPU-P, this is the second line) comes
 * back as STATUS_INVALID_HANDLE from the call, not the end of vslop.
 * kmt_guard: on this thread, around the call only. */
static __thread int kmt_guard;
static __thread int kmt_caught;
static LONG CALLBACK kmt_veh(EXCEPTION_POINTERS *e)
{
    if (!kmt_guard || !e || !e->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode == (DWORD)0xC0000008u && !(r->ExceptionFlags & EXCEPTION_NONCONTINUABLE)) {
        kmt_caught = 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void kmt_guard_on(void)
{
    static volatile LONG once;
    if (!InterlockedExchange(&once, 1)) AddVectoredExceptionHandler(1, kmt_veh);
    kmt_caught = 0;
    kmt_guard = 1;
}
static int32_t kmt_guard_off(int32_t st, const char *what)
{
    kmt_guard = 0;
    if (!kmt_caught) return st;
    vlog(LOG_NOTE, "gpup: host: %s raised STATUS_INVALID_HANDLE (the guest driver's data names a handle this process lacks): refused", what);
    return (int32_t)0xC0000008u;
}
static int32_t whp_gpup_qai(uint32_t type, void *data, uint32_t size)
{
    static int tried;
    if (!kmt_h && !tried++ && kmt_open) {
        KmtOpenLuid o;
        memset(&o, 0, sizeof o);
        o.luid = kmt_luid;
        KmtStatus st = kmt_open(&o);
        if (st >= 0) kmt_h = o.hAdapter;
        vlog(LOG_NOTE, "gpup: host: D3DKMTOpenAdapterFromLuid %08lX:%08lX for QUERYADAPTERINFO: NTSTATUS 0x%08lX",
             (unsigned long)kmt_luid.HighPart, (unsigned long)kmt_luid.LowPart, (unsigned long)st);
    }
    if (!kmt_h || !kmt_qa) return (int32_t)0xC00000BBu;   /* STATUS_NOT_SUPPORTED */
    KmtQuery q;
    memset(&q, 0, sizeof q);
    q.hAdapter = kmt_h; q.type = type; q.data = data; q.size = size;
    if (type != 0) return (int32_t)kmt_qa(&q);
    kmt_guard_on();   /* UMDRIVERPRIVATE: the guest UMD's bytes */
    int32_t st = (int32_t)kmt_qa(&q);
    return kmt_guard_off(st, "D3DKMTQueryAdapterInfo UMDRIVERPRIVATE");
}

/* Host objects behind the guest's (dev_gpupv.c's object proxy): one
 * D3DKMT device on the backing adapter, made at the first object,
 * destroyed with everything at objects_reset (the adapter's objects go
 * with their device). Layouts: d3dkmthk.h, x64. */
typedef struct { UINT64 hAdapter; UINT flags; UINT hDevice; void *cmd; UINT cmd_size; void *alloc; UINT alloc_size; void *patch; UINT patch_size; } KmtCreateDevice;   /* D3DKMT_CREATEDEVICE, 64 bytes */
typedef struct { UINT hDevice; } KmtDestroyDevice;
typedef struct { UINT hDevice; UINT pad; UINT type; UINT flags; UINT64 u[8]; UINT shared; UINT pad2; UINT hSync; UINT pad3; } KmtCreateSync2;   /* D3DKMT_CREATESYNCHRONIZATIONOBJECT2, 96 bytes */
typedef struct { UINT hSync; } KmtDestroySync;
_Static_assert(sizeof(KmtCreateDevice) == 64 && sizeof(KmtCreateSync2) == 96, "d3dkmthk.h x64 layouts");
typedef KmtStatus (APIENTRY *KmtCreateDeviceFn)(KmtCreateDevice *);
typedef KmtStatus (APIENTRY *KmtDestroyDeviceFn)(const KmtDestroyDevice *);
typedef KmtStatus (APIENTRY *KmtCreateSync2Fn)(KmtCreateSync2 *);
typedef KmtStatus (APIENTRY *KmtDestroySyncFn)(const KmtDestroySync *);
static KmtCreateDeviceFn kmt_cdev;
static KmtDestroyDeviceFn kmt_ddev;
static KmtCreateSync2Fn kmt_csync;
static KmtDestroySyncFn kmt_dsync;
static UINT kmt_dev;
static int32_t whp_gpup_qai(uint32_t type, void *data, uint32_t size);
static int32_t whp_gpup_device(void)
{
    if (kmt_dev) return 0;
    if (!kmt_cdev) return (int32_t)0xC00000BBu;
    uint8_t probe[4];
    whp_gpup_qai(13, probe, 4);   /* opens the adapter once */
    if (!kmt_h) return (int32_t)0xC00000BBu;
    KmtCreateDevice d;
    memset(&d, 0, sizeof d);
    d.hAdapter = kmt_h;
    KmtStatus st = kmt_cdev(&d);
    if (st >= 0) kmt_dev = d.hDevice;
    vlog(LOG_NOTE, "gpup: host: D3DKMTCreateDevice for the guest's objects: NTSTATUS 0x%08lX", (unsigned long)st);
    return (int32_t)st;
}
static int32_t whp_gpup_sync_create(uint32_t host_device, uint32_t type, uint32_t flags, uint64_t initial, uint32_t affinity,
                                    uint32_t *host, uint64_t *cpu_va, uint64_t *gpu_va)
{
    if (!host_device) {
        int32_t sd = whp_gpup_device();
        if (sd < 0) return sd;
        host_device = kmt_dev;
    }
    if (!kmt_csync || (type != 1 && type != 2 && type != 3 && type != 5)) return (int32_t)0xC00000BBu;
    KmtCreateSync2 c;
    int32_t st;
    memset(&c, 0, sizeof c);
    c.hDevice = host_device; c.type = type; c.flags = flags;
    c.u[0] = initial;   /* a fence's or a monitored fence's initial value; a mutex's state; a semaphore's maximum and count */
    if (type == 5) c.u[3] = affinity;   /* MonitoredFence: +0 initial, +8 CPU VA, +16 GPU VA (out), +24 engine affinity */
    st = (int32_t)kmt_csync(&c);
    if (st >= 0) { *host = c.hSync; *cpu_va = type == 5 ? c.u[1] : 0; *gpu_va = type == 5 ? c.u[2] : 0; }
    return st;
}
static void whp_gpup_sync_destroy(uint32_t host)
{
    if (!kmt_dsync || !host) return;
    KmtDestroySync d = { host };
    kmt_dsync(&d);
}
static int32_t whp_gpup_device_create(uint32_t flags, uint32_t *host)
{
    if (!kmt_cdev) return (int32_t)0xC00000BBu;
    uint8_t probe[4];
    whp_gpup_qai(13, probe, 4);   /* opens the adapter once */
    if (!kmt_h) return (int32_t)0xC00000BBu;
    KmtCreateDevice d;
    memset(&d, 0, sizeof d);
    d.hAdapter = kmt_h; d.flags = flags & 7u;
    KmtStatus st = kmt_cdev(&d);
    if (st >= 0) *host = d.hDevice;
    return (int32_t)st;
}
static void whp_gpup_device_destroy(uint32_t host)
{
    if (!kmt_ddev || !host) return;
    KmtDestroyDevice d = { host };
    kmt_ddev(&d);
}
/* D3DKMT_CREATEALLOCATION (x64, 72 bytes): +0 hDevice, +4 hResource,
 * +8 hGlobalShare, +16 the runtime's private data, +24 its size, +32 the
 * driver private data (or a standard allocation), +40 its size, +44 the
 * count, +48 D3DDDI_ALLOCATIONINFO2[], +56 flags, +64 the runtime's
 * resource handle. D3DDDI_ALLOCATIONINFO2 (96 bytes): +0 hAllocation,
 * +8 pSystemMem, +16 driver private data, +24 its size, +28 VidPN
 * source, +32 flags, +40 GPU VA, +48 priority. D3DKMT_DESTROYALLOCATION2
 * (24 bytes): +0 hDevice, +4 hResource, +8 the list, +16 the count, +20
 * flags. */
typedef struct { UINT hAllocation, pad; const void *sysmem; const void *priv; UINT priv_len, vidpn, flags, pad2; UINT64 gpuva, prio, reserved[5]; } KmtAllocInfo2;
typedef struct { UINT hDevice, hResource, hGlobalShare, pad; const void *runtime; UINT runtime_len, pad2; const void *priv; UINT priv_len, count;
                 KmtAllocInfo2 *info; UINT flags, pad3; UINT64 runtime_handle; } KmtCreateAlloc;
typedef struct { UINT hDevice, hResource; const UINT *list; UINT count, flags; } KmtDestroyAlloc2;
_Static_assert(sizeof(KmtAllocInfo2) == 96 && sizeof(KmtCreateAlloc) == 72 && sizeof(KmtDestroyAlloc2) == 24, "d3dkmthk.h allocation layouts");
typedef KmtStatus (APIENTRY *KmtCreateAllocFn)(KmtCreateAlloc *);
typedef KmtStatus (APIENTRY *KmtDestroyAlloc2Fn)(const KmtDestroyAlloc2 *);
static KmtCreateAllocFn kmt_calloc;
static KmtDestroyAlloc2Fn kmt_dalloc;
static int32_t whp_gpup_alloc_create(GpupAlloc *a)
{
    static KmtAllocInfo2 info[GPUP_ALLOC_MAX];
    if (!kmt_calloc || !a->device || !a->count || a->count > GPUP_ALLOC_MAX) return (int32_t)0xC00000BBu;
    memset(info, 0, sizeof info[0] * a->count);
    for (uint32_t i = 0; i < a->count; i++) {
        info[i].priv = a->alloc[i].priv; info[i].priv_len = a->alloc[i].priv_len;
        info[i].vidpn = a->alloc[i].vidpn; info[i].flags = a->alloc[i].flags;
    }
    KmtCreateAlloc c;
    memset(&c, 0, sizeof c);
    c.hDevice = a->device; c.hResource = a->resource;
    c.runtime = a->runtime; c.runtime_len = a->runtime_len;
    c.priv = a->priv; c.priv_len = a->priv_len;
    c.count = a->count; c.info = info; c.flags = a->flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_calloc(&c), "D3DKMTCreateAllocation2");
    if (st >= 0) {
        a->resource_out = c.hResource;
        for (uint32_t i = 0; i < a->count; i++) a->alloc[i].handle = info[i].hAllocation;
    }
    return st;
}
static void whp_gpup_alloc_destroy(uint32_t device, uint32_t resource, const uint32_t *allocs, uint32_t count)
{
    if (!kmt_dalloc || !device) return;
    KmtDestroyAlloc2 d;
    memset(&d, 0, sizeof d);
    d.hDevice = device; d.hResource = resource; d.list = count ? (const UINT *)allocs : NULL; d.count = count;
    d.flags = 1;   /* AssumeNotInUse: the guest's objects are gone */
    kmt_dalloc(&d);
}
/* GPU VA and residency (x64): D3DDDI_MAPGPUVIRTUALADDRESS (104 bytes:
 * +0 paging queue, +8 base, +16 min, +24 max, +32 allocation, +40
 * offset, +48 size in pages, +56 protection, +64 driver protection, +88
 * VA out, +96 paging fence out), D3DDDI_RESERVEGPUVIRTUALADDRESS (72:
 * +0 adapter, +8 base, +16 min, +24 max, +32 size, +40 type, +48 driver
 * protection, +56 VA, +64 fence), D3DKMT_FREEGPUVIRTUALADDRESS (24),
 * D3DDDI_MAKERESIDENT (48: +0 queue, +4 count, +8 list, +16 priorities,
 * +24 flags, +32 fence, +40 trim), D3DKMT_EVICT (32: +0 device, +4
 * count, +8 list, +16 flags, +24 trim). */
typedef struct { UINT pq, pad; UINT64 base, min, max; UINT alloc, pad2; UINT64 offset, size, prot, dprot; UINT r0, pad3; UINT64 r1, va, fence; } KmtMapVa;
typedef struct { UINT adapter, pad; UINT64 base, min, max, size; UINT type, pad2; UINT64 dprot, va, fence; } KmtReserveVa;
typedef struct { UINT adapter, pad; UINT64 base, size; } KmtFreeVa;
typedef struct { UINT pq, count; const UINT *list; const UINT *prio; UINT flags, pad; UINT64 fence, trim; } KmtMakeResident;
typedef struct { UINT dev, count; const UINT *list; UINT flags, pad; UINT64 trim; } KmtEvict;
_Static_assert(sizeof(KmtMapVa) == 104 && sizeof(KmtReserveVa) == 72 && sizeof(KmtFreeVa) == 24 && sizeof(KmtMakeResident) == 48 &&
               sizeof(KmtEvict) == 32, "d3dkmthk.h GPU VA layouts");
typedef KmtStatus (APIENTRY *KmtPtrFn)(void *);
static KmtPtrFn kmt_mapva, kmt_resva, kmt_freeva, kmt_mkres, kmt_evict;
static int32_t whp_gpup_map_va(GpupMapVa *m)
{
    if (!kmt_mapva) return (int32_t)0xC00000BBu;
    KmtMapVa k;
    memset(&k, 0, sizeof k);
    k.pq = m->pq; k.base = m->base; k.min = m->min; k.max = m->max; k.alloc = m->alloc;
    k.offset = m->offset; k.size = m->size; k.prot = m->protection; k.dprot = m->driver_protection;
    int32_t st = (int32_t)kmt_mapva(&k);
    m->va = k.va; m->fence = k.fence;
    return st;
}
static int32_t whp_gpup_reserve_va(uint64_t base, uint64_t min, uint64_t max, uint64_t size, uint32_t type, uint64_t dprot, uint64_t *va, uint64_t *fence)
{
    uint8_t probe[4];
    if (!kmt_h) whp_gpup_qai(13, probe, 4);
    if (!kmt_resva || !kmt_h) return (int32_t)0xC00000BBu;
    KmtReserveVa k;
    memset(&k, 0, sizeof k);
    k.adapter = kmt_h; k.base = base; k.min = min; k.max = max; k.size = size; k.type = type; k.dprot = dprot;
    int32_t st = (int32_t)kmt_resva(&k);
    *va = k.va; *fence = k.fence;
    return st;
}
static void whp_gpup_free_va(uint64_t base, uint64_t size)
{
    if (!kmt_freeva || !kmt_h) return;
    KmtFreeVa k = { kmt_h, 0, base, size };
    kmt_freeva(&k);
}
static int32_t whp_gpup_make_resident(uint32_t pq, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *fence, uint64_t *trim)
{
    static UINT prio[4096];
    if (!kmt_mkres || count > 4096) return (int32_t)0xC00000BBu;
    for (uint32_t i = 0; i < count; i++) prio[i] = 0x78000000u;   /* D3DDDI_ALLOCATIONPRIORITY_NORMAL */
    KmtMakeResident k;
    memset(&k, 0, sizeof k);
    k.pq = pq; k.count = count; k.list = (const UINT *)allocs; k.prio = prio; k.flags = flags;
    int32_t st = (int32_t)kmt_mkres(&k);
    *fence = k.fence; *trim = k.trim;
    return st;
}
static int32_t whp_gpup_evict(uint32_t device, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *trim)
{
    if (!kmt_evict) return (int32_t)0xC00000BBu;
    KmtEvict k;
    memset(&k, 0, sizeof k);
    k.dev = device; k.count = count; k.list = (const UINT *)allocs; k.flags = flags;
    int32_t st = (int32_t)kmt_evict(&k);
    *trim = k.trim;
    return st;
}
/* CPU waits and signals, locks (x64 layouts):
 * D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU (40): +0 hDevice, +4 count,
 * +8 handles, +16 fence values, +24 hAsyncEvent, +32 flags;
 * D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU (32): +0 hDevice, +4 count,
 * +8 handles, +16 fence values, +24 flags; D3DKMT_LOCK2 (24): +0 hDevice,
 * +4 hAllocation, +8 flags, +16 pData; D3DKMT_UNLOCK2 (8). */
typedef struct { UINT dev, count; const UINT *objs; const UINT64 *values; HANDLE ev; UINT flags, pad; } KmtWaitCpu;
_Static_assert(sizeof(KmtWaitCpu) == 40, "D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU");
typedef struct { UINT dev, count; const UINT *objs; const UINT64 *values; UINT flags, pad; } KmtSignalCpu;
_Static_assert(sizeof(KmtSignalCpu) == 32, "D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU");
typedef struct { UINT dev, alloc, flags, pad; void *data; } KmtLock2;
_Static_assert(sizeof(KmtLock2) == 24, "D3DKMT_LOCK2");
typedef struct { UINT dev, alloc; } KmtUnlock2;
static KmtPtrFn kmt_waitcpu, kmt_sigcpu, kmt_lock2, kmt_unlock2;
static int32_t whp_gpup_wait_start(uint32_t dev, const uint32_t *objs, const uint64_t *values, uint32_t count, uint32_t flags, uint64_t *token)
{
    if (!kmt_waitcpu) return (int32_t)0xC00000BBu;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ev) return (int32_t)0xC000009Au;
    KmtWaitCpu k;
    memset(&k, 0, sizeof k);
    k.dev = dev; k.count = count; k.objs = (const UINT *)objs; k.values = (const UINT64 *)values; k.ev = ev; k.flags = flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_waitcpu(&k), "D3DKMTWaitForSynchronizationObjectFromCpu");
    if (st < 0) { CloseHandle(ev); return st; }
    *token = (uint64_t)(uintptr_t)ev;
    return st;
}
static int whp_gpup_wait_poll(uint64_t token)
{
    return token && WaitForSingleObject((HANDLE)(uintptr_t)token, 0) == WAIT_OBJECT_0;
}
static void whp_gpup_wait_end(uint64_t token)
{
    if (token) CloseHandle((HANDLE)(uintptr_t)token);   /* the host's wait keeps its own reference while it runs */
}
static int32_t whp_gpup_signal_cpu(uint32_t dev, const uint32_t *objs, uint32_t count, uint64_t value, uint32_t flags)
{
    static UINT64 vals[32];
    if (!kmt_sigcpu || count > 32) return (int32_t)0xC00000BBu;
    for (uint32_t i = 0; i < count; i++) vals[i] = value;
    KmtSignalCpu k;
    memset(&k, 0, sizeof k);
    k.dev = dev; k.count = count; k.objs = (const UINT *)objs; k.values = vals; k.flags = flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_sigcpu(&k), "D3DKMTSignalSynchronizationObjectFromCpu");
    return st;
}
static int32_t whp_gpup_lock2(uint32_t dev, uint32_t alloc, uint32_t flags, uint64_t *va, uint64_t *size)
{
    if (!kmt_lock2) return (int32_t)0xC00000BBu;
    KmtLock2 k;
    memset(&k, 0, sizeof k);
    k.dev = dev; k.alloc = alloc; k.flags = flags;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_lock2(&k), "D3DKMTLock2");
    if (st < 0 || !k.data) return st < 0 ? st : (int32_t)0xC0000001u;
    MEMORY_BASIC_INFORMATION mb;
    if (!VirtualQuery(k.data, &mb, sizeof mb) || mb.State != MEM_COMMIT) {
        KmtUnlock2 u = { dev, alloc };
        kmt_unlock2(&u);
        return (int32_t)0xC0000001u;
    }
    *va = (uint64_t)(uintptr_t)k.data;
    *size = (uint64_t)mb.RegionSize - ((uint64_t)(uintptr_t)k.data - (uint64_t)(uintptr_t)mb.BaseAddress);   /* to the region's end */
    vlog(LOG_NOTE, "gpup: host: LOCK2 0x%X: 0x%llX bytes mapped (type 0x%lX, protection 0x%lX)", (unsigned)alloc,
         (unsigned long long)*size, (unsigned long)mb.Type, (unsigned long)mb.Protect);
    return st;
}
static void whp_gpup_unlock2(uint32_t dev, uint32_t alloc)
{
    if (!kmt_unlock2) return;
    KmtUnlock2 u = { dev, alloc };
    kmt_guard_on();
    kmt_guard_off((int32_t)kmt_unlock2(&u), "D3DKMTUnlock2");
}
static uint64_t whp_gpup_alloc_size(uint32_t dev, uint32_t alloc)
{
    uint64_t va = 0, size = 0;
    if (whp_gpup_lock2(dev, alloc, 0, &va, &size) < 0) return 0;
    whp_gpup_unlock2(dev, alloc);
    return (size + 4095u) & ~4095ull;
}
static uint64_t whp_gpup_bounce_alloc(uint64_t size)
{
    return (uint64_t)(uintptr_t)VirtualAlloc(NULL, (SIZE_T)size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}
static void whp_gpup_bounce_free(uint64_t va, uint64_t size)
{
    (void)size;
    if (va) VirtualFree((void *)(uintptr_t)va, 0, MEM_RELEASE);
}
/* D3DKMT_ESCAPE (x64, 32 bytes): +0 hAdapter, +4 hDevice, +8 type, +12
 * flags, +16 the private data, +24 its size, +28 hContext. */
typedef struct { UINT hAdapter, hDevice, type, flags; void *priv; UINT priv_len, hContext; } KmtEscape;
_Static_assert(sizeof(KmtEscape) == 32, "D3DKMT_ESCAPE");
typedef KmtStatus (APIENTRY *KmtEscapeFn)(const KmtEscape *);
static KmtEscapeFn kmt_esc;
static int32_t whp_gpup_escape(uint32_t device, uint32_t context, uint32_t flags, uint8_t *data, uint32_t len)
{
    uint8_t probe[4];
    if (!kmt_h) whp_gpup_qai(13, probe, 4);   /* opens the adapter once */
    if (!kmt_esc || !kmt_h) return (int32_t)0xC00000BBu;
    KmtEscape e;
    memset(&e, 0, sizeof e);
    e.hAdapter = kmt_h; e.hDevice = device; e.type = 0; e.flags = flags; e.priv = len ? data : NULL; e.priv_len = len; e.hContext = context;
    kmt_guard_on();
    return kmt_guard_off((int32_t)kmt_esc(&e), "D3DKMTEscape");
}
/* D3DKMT_CREATEPAGINGQUEUE (x64, 32 bytes): +0 hDevice, +4 priority,
 * +8 hPagingQueue, +12 hSyncObject, +16 the fence's CPU VA (out), +24
 * the physical adapter. D3DDDI_DESTROYPAGINGQUEUE: the queue. */
typedef struct { UINT hDevice; INT priority; UINT hPagingQueue, hSync; void *fence; UINT adapter, pad; } KmtCreatePq;
_Static_assert(sizeof(KmtCreatePq) == 32, "D3DKMT_CREATEPAGINGQUEUE");
typedef KmtStatus (APIENTRY *KmtCreatePqFn)(KmtCreatePq *);
typedef KmtStatus (APIENTRY *KmtDestroyPqFn)(const UINT *);
static KmtCreatePqFn kmt_cpq;
static KmtDestroyPqFn kmt_dpq;
static int32_t whp_gpup_pq_create(uint32_t dev, int32_t priority, uint32_t *pq, uint32_t *sync, uint64_t *cpu_va)
{
    if (!kmt_cpq || !dev) return (int32_t)0xC00000BBu;
    KmtCreatePq c;
    memset(&c, 0, sizeof c);
    c.hDevice = dev; c.priority = priority;
    KmtStatus st = kmt_cpq(&c);
    if (st >= 0) { *pq = c.hPagingQueue; *sync = c.hSync; *cpu_va = (uint64_t)(uintptr_t)c.fence; }
    return (int32_t)st;
}
static void whp_gpup_pq_destroy(uint32_t pq)
{
    if (!kmt_dpq || !pq) return;
    UINT h = pq;
    kmt_dpq(&h);
}
/* dev_gpupv.c's IoSpace pages: a host page mapped read-only into the
 * partition (not kept for a new partition: the guest's objects go with
 * a reset) */
static int whp_gpup_iospace_map(uint64_t gpa, uint64_t host_va, uint32_t size)
{
    EnterCriticalSection(&hv_map_lock);
    HRESULT hr = g_part ? WHvMapGpaRange(g_part, (void *)(uintptr_t)host_va, gpa, size, WHvMapGpaRangeFlagRead) : E_FAIL;
    LeaveCriticalSection(&hv_map_lock);
    vlog(LOG_NOTE, "gpup: host: IoSpace page 0x%llX mapped read-only: HRESULT 0x%08lX", (unsigned long long)gpa, (unsigned long)hr);
    return SUCCEEDED(hr) ? 0 : -1;
}
static int whp_gpup_iospace_map_rw(uint64_t gpa, uint64_t host_va, uint32_t size)
{
    EnterCriticalSection(&hv_map_lock);
    HRESULT hr = g_part ? WHvMapGpaRange(g_part, (void *)(uintptr_t)host_va, gpa, size, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite) : E_FAIL;
    LeaveCriticalSection(&hv_map_lock);
    vlog(LOG_NOTE, "gpup: host: IoSpace 0x%llX+0x%X mapped read-write: HRESULT 0x%08lX", (unsigned long long)gpa, (unsigned)size, (unsigned long)hr);
    return SUCCEEDED(hr) ? 0 : -1;
}
static void whp_gpup_iospace_unmap(uint64_t gpa, uint32_t size)
{
    EnterCriticalSection(&hv_map_lock);
    if (g_part) WHvUnmapGpaRange(g_part, gpa, size);
    LeaveCriticalSection(&hv_map_lock);
}
/* D3DKMT_CREATECONTEXTVIRTUAL (x64, 40 bytes): +0 hDevice, +4 node, +8
 * engine affinity, +12 flags, +16 private data pointer, +24 its size,
 * +28 client hint, +32 hContext (out). D3DKMT_DESTROYCONTEXT: hContext. */
typedef struct { UINT hDevice, node, affinity, flags; void *priv; UINT priv_len, hint, hContext, pad; } KmtCreateCtx;
_Static_assert(sizeof(KmtCreateCtx) == 40, "D3DKMT_CREATECONTEXTVIRTUAL");
typedef KmtStatus (APIENTRY *KmtCreateCtxFn)(KmtCreateCtx *);
typedef KmtStatus (APIENTRY *KmtDestroyCtxFn)(const UINT *);
static KmtCreateCtxFn kmt_cctx;
static KmtDestroyCtxFn kmt_dctx;
static int32_t whp_gpup_context_create(uint32_t dev, uint32_t node, uint32_t affinity, uint32_t flags, uint32_t hint,
                                       uint8_t *priv, uint32_t priv_len, uint32_t *host)
{
    if (!kmt_cctx || !dev) return (int32_t)0xC00000BBu;
    KmtCreateCtx c;
    memset(&c, 0, sizeof c);
    c.hDevice = dev; c.node = node; c.affinity = affinity; c.flags = flags; c.hint = hint;
    c.priv = priv_len ? priv : NULL; c.priv_len = priv_len;
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_cctx(&c), "D3DKMTCreateContextVirtual");
    if (st >= 0) *host = c.hContext;
    return st;
}
static void whp_gpup_context_destroy(uint32_t host)
{
    if (!kmt_dctx || !host) return;
    UINT h = host;
    kmt_dctx(&h);
}
/* D3DKMT_QUERYSTATISTICS (x64, 0x328 bytes): +0 type, +4 adapter LUID,
 * +16 hProcess (NULL: adapter-level types only), +24 the result (0x308),
 * +0x320 the type's input (indices) */
typedef KmtStatus (APIENTRY *KmtQueryStatsFn)(void *);
static KmtQueryStatsFn kmt_qstats;
static int32_t whp_gpup_stats(uint32_t type, const uint8_t in[8], uint8_t *result, uint32_t len)
{
    static uint8_t q[0x328];
    if (!kmt_qstats || len > 0x308) return (int32_t)0xC00000BBu;
    memset(q, 0, sizeof q);
    memcpy(q, &type, 4);
    memcpy(q + 4, &kmt_luid.LowPart, 4); memcpy(q + 8, &kmt_luid.HighPart, 4);
    memcpy(q + 0x320, in, 8);
    KmtStatus st = kmt_qstats(q);
    if (st >= 0) memcpy(result, q + 24, len);
    return (int32_t)st;
}
static void whp_gpup_objects_reset(void)
{
    if (!kmt_dev || !kmt_ddev) return;
    KmtDestroyDevice d = { kmt_dev };
    KmtStatus st = kmt_ddev(&d);
    vlog(LOG_NOTE, "gpup: host: D3DKMTDestroyDevice (the guest's objects with it): NTSTATUS 0x%08lX", (unsigned long)st);
    kmt_dev = 0;
}

static void whp_gpup_host(void)
{
    static int done;
    if (done++) return;
    GpupHost best, cur;
    memset(&best, 0, sizeof best);
    HMODULE g = GetModuleHandleW(L"gdi32.dll");
    if (!g) g = LoadLibraryExW(L"gdi32.dll", NULL, 0x800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    KmtEnumFn en = g ? (KmtEnumFn)(void (*)(void))GetProcAddress(g, "D3DKMTEnumAdapters2") : NULL;
    KmtQueryFn qa = g ? (KmtQueryFn)(void (*)(void))GetProcAddress(g, "D3DKMTQueryAdapterInfo") : NULL;
    KmtCloseFn cl = g ? (KmtCloseFn)(void (*)(void))GetProcAddress(g, "D3DKMTCloseAdapter") : NULL;
    kmt_qa = qa;
    kmt_open = g ? (KmtOpenLuidFn)(void (*)(void))GetProcAddress(g, "D3DKMTOpenAdapterFromLuid") : NULL;
    kmt_cdev = g ? (KmtCreateDeviceFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateDevice") : NULL;
    kmt_ddev = g ? (KmtDestroyDeviceFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyDevice") : NULL;
    kmt_csync = g ? (KmtCreateSync2Fn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateSynchronizationObject2") : NULL;
    kmt_dsync = g ? (KmtDestroySyncFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroySynchronizationObject") : NULL;
    kmt_mapva = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTMapGpuVirtualAddress") : NULL;
    kmt_resva = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTReserveGpuVirtualAddress") : NULL;
    kmt_freeva = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTFreeGpuVirtualAddress") : NULL;
    kmt_mkres = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTMakeResident") : NULL;
    kmt_evict = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTEvict") : NULL;
    kmt_waitcpu = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTWaitForSynchronizationObjectFromCpu") : NULL;
    kmt_sigcpu = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTSignalSynchronizationObjectFromCpu") : NULL;
    kmt_lock2 = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTLock2") : NULL;
    kmt_unlock2 = g ? (KmtPtrFn)(void (*)(void))GetProcAddress(g, "D3DKMTUnlock2") : NULL;
    kmt_esc = g ? (KmtEscapeFn)(void (*)(void))GetProcAddress(g, "D3DKMTEscape") : NULL;
    kmt_calloc = g ? (KmtCreateAllocFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateAllocation2") : NULL;
    kmt_dalloc = g ? (KmtDestroyAlloc2Fn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyAllocation2") : NULL;
    kmt_cpq = g ? (KmtCreatePqFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreatePagingQueue") : NULL;
    kmt_dpq = g ? (KmtDestroyPqFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyPagingQueue") : NULL;
    kmt_cctx = g ? (KmtCreateCtxFn)(void (*)(void))GetProcAddress(g, "D3DKMTCreateContextVirtual") : NULL;
    kmt_dctx = g ? (KmtDestroyCtxFn)(void (*)(void))GetProcAddress(g, "D3DKMTDestroyContext") : NULL;
    kmt_qstats = g ? (KmtQueryStatsFn)(void (*)(void))GetProcAddress(g, "D3DKMTQueryStatistics") : NULL;
    if (!en || !qa || !cl) {
        vlog(LOG_NOTE, "gpup: host: no D3DKMT in gdi32 (EnumAdapters2 %s, QueryAdapterInfo %s, CloseAdapter %s): "
             "GETINTERNALADAPTERINFO made up", en ? "found" : "missing", qa ? "found" : "missing", cl ? "found" : "missing");
        return;
    }
    static KmtAdapterInfo ad[KMT_MAX];
    KmtEnum2 e;
    memset(&e, 0, sizeof e);
    memset(ad, 0, sizeof ad);
    e.n = KMT_MAX;
    e.adapters = ad;
    KmtStatus st = en(&e);
    vlog(LOG_NOTE, "gpup: host: D3DKMTEnumAdapters2: NTSTATUS 0x%08lX, %lu adapter(s)", (unsigned long)st, (unsigned long)e.n);
    if (st < 0) return;
    uint32_t want_hi = 0, want_lo = 0, want = 0;
    {
        const char *w = getenv("VSLOP_GPUP_ADAPTER");
        unsigned long hi, lo;
        if (w && *w && sscanf(w, "%lx:%lx", &hi, &lo) == 2) { want = 1; want_hi = (uint32_t)hi; want_lo = (uint32_t)lo; }
        else if (w && *w) vlog(LOG_WARN, "note: VSLOP_GPUP_ADAPTER: not HI:LO in hex (as the log shows a LUID), ignored");
    }
    ULONGLONG best_mem = 0;
    int picked = 0;
    for (ULONG i = 0; i < e.n && i < KMT_MAX; i++) {
        KmtQuery q;
        memset(&cur, 0, sizeof cur);
        cur.luid_lo = ad[i].luid.LowPart;
        cur.luid_hi = (uint32_t)ad[i].luid.HighPart;
        UINT atype = 0, ver = 0;
        KmtSegSize seg;
        memset(&seg, 0, sizeof seg);
        static WCHAR reg[4 * 260];   /* D3DKMT_ADAPTERREGISTRYINFO: adapter, BIOS, DAC, chip strings */
        memset(reg, 0, sizeof reg);
        q.hAdapter = ad[i].hAdapter; q.type = KMTQAI_ADAPTERTYPE; q.data = &atype; q.size = sizeof atype;
        KmtStatus s1 = qa(&q);
        q.type = KMTQAI_DRIVERVERSION; q.data = &ver; q.size = sizeof ver;
        KmtStatus s2 = qa(&q);
        q.type = KMTQAI_GETSEGMENTSIZE; q.data = &seg; q.size = sizeof seg;
        KmtStatus s3 = qa(&q);
        q.type = KMTQAI_ADAPTERREGISTRYINFO; q.data = reg; q.size = sizeof reg;
        KmtStatus s4 = qa(&q);
        static WCHAR key[512];
        UINT cch = 512;
        memset(key, 0, sizeof key);
        KmtPnpKey pk = { 0, 1 /* D3DKMT_PNP_KEY_HARDWARE */, key, &cch };
        q.type = KMTQAI_PHYSICALADAPTERPNPKEY; q.data = &pk; q.size = sizeof pk;
        KmtStatus s5 = qa(&q);
        UINT caps27 = 0;   /* D3DKMT_WDDM_2_7_CAPS: bit 0 HwSchSupported, 1 HwSchEnabled */
        q.type = KMTQAI_WDDM_2_7_CAPS; q.data = &caps27; q.size = sizeof caps27;
        KmtStatus s7 = qa(&q);
        KmtClose c = { ad[i].hAdapter };
        key[511] = 0;
        reg[259] = 0;
        /* the description: the adapter string, at most 79 characters; the
         * instance id: the hardware key after "\Enum\" (PCI\VEN_...) */
        for (int k = 0; k < 79 && s4 >= 0 && reg[k]; k++) cur.desc[k] = reg[k];
        const WCHAR *ip = NULL;
        for (int k = 0; s5 >= 0 && key[k] && k < 500; k++)
            if (key[k] == L'\\' && (key[k + 1] | 0x20) == L'e' && (key[k + 2] | 0x20) == L'n' && (key[k + 3] | 0x20) == L'u' &&
                (key[k + 4] | 0x20) == L'm' && key[k + 5] == L'\\') { ip = key + k + 6; break; }
        /* the key names the instance's "Device Parameters" subkey: cut it */
        int il = 0;
        while (ip && il < 259 && ip[il]) il++;
        static const WCHAR dp[] = L"\\Device Parameters";
        const int dpl = (int)(sizeof dp / sizeof dp[0]) - 1;
        if (il >= dpl && _wcsnicmp(ip + il - dpl, dp, (size_t)dpl) == 0) il -= dpl;
        for (int k = 0; k < il; k++) cur.inst[k] = ip[k];
        /* the user-mode driver (D3D12, else D3D11): its path names the
         * package's folder in the host's DriverStore\FileRepository */
        KmtUmdName umd;
        KmtStatus s6 = -1;
        for (UINT uv = 4; uv-- > 2 && s6 < 0; ) {   /* KMTUMDVERSION_DX12 = 3, DX11 = 2 */
            memset(&umd, 0, sizeof umd);
            umd.version = uv;
            KmtQuery q2 = { ad[i].hAdapter, KMTQAI_UMDRIVERNAME, &umd, sizeof umd };
            s6 = qa(&q2);
        }
        umd.name[259] = 0;
        if (s6 >= 0) {
            const WCHAR *f = NULL;
            for (int k = 0; umd.name[k] && k < 240; k++)
                if (!_wcsnicmp(umd.name + k, L"\\FileRepository\\", 16)) { f = umd.name + k + 16; break; }
            for (int k = 0; f && k < 259 && f[k] && f[k] != L'\\'; k++) cur.store[k] = f[k];
        }
        cl(&c);
        cur.device_types = s1 >= 0 ? kmt_device_types(atype) : 0;
        cur.kmt_type = s1 >= 0 ? atype : 0;
        /* GIAI as a real host fills it (24H2, both a WDDM 3.2 NVIDIA and AMD
         * adapter): DDI version 0x11007 (the host's, not the driver's
         * 3200), copy mode 1, VA-backed VM and async messages always, the
         * hardware scheduler capable (state 2) when the driver supports
         * it, not enabled. Copy mode here 0, not the dump's 1: with 1 a
         * Windows guest fetches the driver store over VMBus
         * (GETDRIVERSTOREFILE, test52: refused -> LOGEVENT stage 8),
         * whose layouts no public source has; the docs ("GPU
         * paravirtualization", Host DriverStore for full VMs) call that
         * copy disabled in released Windows, mode 0 = no copy: the files
         * are expected in the guest's HostDriverStore already.
         * VSLOP_GPUP_COPY=1 (or gpup set COPY 1) for the dump's value. */
        cur.ddi_version = 0x11007;
        cur.copy_mode = 0;
        cur.flags = 0x60u | (s7 >= 0 && (caps27 & 1) ? 0x10u | 2u << 7 : 0u);
        cur.valid = 1;
        vlog(LOG_NOTE, "gpup: host adapter %lu: WDDM 2.7 caps 0x%X [0x%08lX] (HW scheduler supported %u, enabled %u)", (unsigned long)i,
             (unsigned)caps27, (unsigned long)s7, (unsigned)(caps27 & 1), (unsigned)(caps27 >> 1 & 1));
        char d8[80], i8[96];
        size_t k8 = 0;
        for (int k = 0; k < 79 && cur.desc[k] && k8 + 1 < sizeof d8; k++) d8[k8++] = cur.desc[k] >= 0x20 && cur.desc[k] < 0x7F ? (char)cur.desc[k] : '?';
        d8[k8] = 0;
        k8 = 0;
        for (int k = 0; k < 95 && cur.inst[k] && k8 + 1 < sizeof i8; k++) i8[k8++] = cur.inst[k] >= 0x20 && cur.inst[k] < 0x7F ? (char)cur.inst[k] : '?';
        i8[k8] = 0;
        int render = s1 >= 0 && (atype & 1) && !(atype & 4);
        vlog(LOG_NOTE, "gpup: host adapter %lu: LUID %08X:%08X, type 0x%X (%s%s%s) [0x%08lX], WDDM driver version %u [0x%08lX], "
             "dedicated video %llu MB, dedicated system %llu MB, shared %llu MB [0x%08lX], name \"%s\" [0x%08lX], PnP \"%s\" [0x%08lX]",
             (unsigned long)i, (unsigned)cur.luid_hi, (unsigned)cur.luid_lo, (unsigned)atype, (atype & 1) ? "render" : "no render",
             (atype & 2) ? ", display" : "", (atype & 4) ? ", software" : "", (unsigned long)s1, (unsigned)ver, (unsigned long)s2,
             (unsigned long long)(seg.dedicated_video >> 20), (unsigned long long)(seg.dedicated_system >> 20),
             (unsigned long long)(seg.shared_system >> 20), (unsigned long)s3, d8, (unsigned long)s4, i8, (unsigned long)s5);
        {
            char u8[200], f8[100];
            k8 = 0;
            for (int k = 0; k < 259 && umd.name[k] && k8 + 1 < sizeof u8; k++) u8[k8++] = umd.name[k] >= 0x20 && umd.name[k] < 0x7F ? (char)umd.name[k] : '?';
            u8[k8] = 0;
            k8 = 0;
            for (int k = 0; k < 259 && cur.store[k] && k8 + 1 < sizeof f8; k++) f8[k8++] = cur.store[k] >= 0x20 && cur.store[k] < 0x7F ? (char)cur.store[k] : '?';
            f8[k8] = 0;
            vlog(LOG_NOTE, "gpup: host adapter %lu: user-mode driver \"%s\" [0x%08lX], driver store folder \"%s\"", (unsigned long)i,
                 s6 >= 0 ? u8 : "", (unsigned long)s6, f8);
        }
        int take = want ? cur.luid_hi == want_hi && cur.luid_lo == want_lo : render && (!picked || seg.dedicated_video > best_mem);
        if (take) { best = cur; best_mem = seg.dedicated_video; picked = 1; }
    }
    if (!picked) {
        vlog(LOG_NOTE, "gpup: host: %s: GETINTERNALADAPTERINFO made up", want ? "no adapter has the VSLOP_GPUP_ADAPTER LUID" : "no render adapter");
        memset(&best, 0, sizeof best);
    }
    {   /* a vGPU LUID of its own, as a real host allocates one per vGPU */
        LUID l;
        if (AllocateLocallyUniqueId(&l)) best.vgpu_luid = (uint64_t)(uint32_t)l.HighPart << 32 | l.LowPart;
    }
    if (picked) {   /* QUERYADAPTERINFO answered from this adapter */
        kmt_luid.LowPart = best.luid_lo;
        kmt_luid.HighPart = (LONG)best.luid_hi;
        best.qai = whp_gpup_qai;
        best.sync_create = whp_gpup_sync_create; best.sync_destroy = whp_gpup_sync_destroy; best.objects_reset = whp_gpup_objects_reset;
        best.device_create = whp_gpup_device_create; best.device_destroy = whp_gpup_device_destroy; best.stats = whp_gpup_stats;
        best.context_create = whp_gpup_context_create; best.context_destroy = whp_gpup_context_destroy;
        best.escape = whp_gpup_escape;
        best.map_va = whp_gpup_map_va; best.reserve_va = whp_gpup_reserve_va; best.free_va = whp_gpup_free_va;
        best.make_resident = whp_gpup_make_resident; best.evict = whp_gpup_evict;
        best.alloc_create = whp_gpup_alloc_create; best.alloc_destroy = whp_gpup_alloc_destroy;
        best.pq_create = whp_gpup_pq_create; best.pq_destroy = whp_gpup_pq_destroy;
        best.iospace_map = whp_gpup_iospace_map; best.iospace_unmap = whp_gpup_iospace_unmap;
        best.iospace_map_rw = whp_gpup_iospace_map_rw;
        best.wait_start = whp_gpup_wait_start; best.wait_poll = whp_gpup_wait_poll; best.wait_end = whp_gpup_wait_end;
        best.signal_cpu = whp_gpup_signal_cpu; best.lock2 = whp_gpup_lock2; best.unlock2 = whp_gpup_unlock2;
        best.bounce_alloc = whp_gpup_bounce_alloc; best.bounce_free = whp_gpup_bounce_free;
        best.host_pid = (uint32_t)GetCurrentProcessId();
        best.alloc_size = whp_gpup_alloc_size;
    }
    GpupHost base = best;   /* as found: gpup replug applies the values to it again */
    gpupv_env(&best, 0);   /* the VSLOP_GPUP_* overrides */
    if (picked)
        vlog(LOG_NOTE, "gpup: host: the vGPU is backed by adapter %08X:%08X (%s): device types 0x%X, DDI version 0x%X, copy mode %u, flags 0x%X",
             (unsigned)best.luid_hi, (unsigned)best.luid_lo, want ? "VSLOP_GPUP_ADAPTER" : "the most dedicated video memory",
             (unsigned)best.device_types, (unsigned)best.ddi_version, (unsigned)best.copy_mode, (unsigned)best.flags);
    char vl[40];
    snprintf(vl, sizeof vl, "%08X:%08X", (unsigned)(best.vgpu_luid >> 32), (unsigned)best.vgpu_luid);
    vlog(LOG_NOTE, "gpup: host: interface version %u%s, host caps 0x%X, vGPU LUID %s, %u zero bytes after GETINTERNALADAPTERINFO",
         (unsigned)(best.if_version ? best.if_version : 44), best.if_version ? " (VSLOP_GPUP_IFVER)" : "", (unsigned)best.host_caps,
         vl, (unsigned)best.giai_pad);
    gpupv_host_init(&base, 0);
    ctl_gpup_ramtest = whp_gpup_ramtest;   /* gpup ramtest: route A's probe */
}

/* After each partition is set up: the bus on, or one note why not. */
static void whp_vmbus_start(void)
{
    static int told_on, told_off;
    int on = whp_vmbus_want && whp_hc_exit;
    for (int i = 0; i < WHP_PORTS; i++) {   /* a new partition: the old one's ports went with it */
        if (whp_port[i].ev) CloseHandle(whp_port[i].ev);
        memset(&whp_port[i], 0, sizeof whp_port[i]);
    }
    if (whp_vmbus_want && !whp_hc_exit) whp_vmbus_why = "this Windows refused the hypercall exit (HypercallExit)";
    vmbus_set_ops(on ? &whp_vmbus_ops : NULL);
    if (!vmbus_wanted()) return;
    if (on) whp_gpup_host();   /* once: the host adapter for GETINTERNALADAPTERINFO */
    uint64_t base = 0, size = 0;
    if (on && !told_on++ && vmbus_mmio_window(&base, &size))
        vlog(LOG_NOTE, "vmbus: on (VSLOP_DEBUG=gpup): hypercall exits, IoSpace at 0x%llX (%llu MB)",
             (unsigned long long)base, (unsigned long long)(size >> 20));
    if (!on && !told_off++) vlog(LOG_WARN, "note: VSLOP_DEBUG=gpup: VMBus off: %s", whp_vmbus_why);
}

/* A hypercall the hypervisor left to vslop (only with the VMBus on): the
 * HV status in RAX, RIP past the instruction. RCX: the call code (bits
 * 0-15), fast (bit 16), the rep count (bits 32-43); RDX/R8 the input and
 * output GPA, or a fast call's input (then XMM0-5 too). */
static void hypercall_exit(UINT32 vp, WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    const WHV_HYPERCALL_CONTEXT *h = &ex->Hypercall;
    uint16_t code = (uint16_t)h->Rcx, st;
    int fast = (int)((h->Rcx >> 16) & 1);
    uint32_t reps = (uint32_t)(h->Rcx >> 32) & 0xFFFu;
    if (ex->VpContext.ExecutionState.Cpl != 0) st = HVS_ACCESS_DENIED;   /* the hypervisor's #UD should come first */
    else if (reps) st = HVS_INVALID_INPUT;                                 /* neither call is a rep call */
    else if (code == HVCALL_POST_MESSAGE && !fast) st = vmbus_hc_post_message(vp, h->Rdx);
    else if (code == HVCALL_POST_MESSAGE) {   /* the input in RDX, R8, XMM0-5 */
        uint8_t in[16 + 16 * WHV_HYPERCALL_CONTEXT_MAX_XMM_REGISTERS];
        memcpy(in, &h->Rdx, 8);
        memcpy(in + 8, &h->R8, 8);
        for (int i = 0; i < WHV_HYPERCALL_CONTEXT_MAX_XMM_REGISTERS; i++) memcpy(in + 16 + 16 * i, &h->XmmRegisters[i], 16);
        st = vmbus_post_message(vp, in, sizeof in);
    } else if (code == HVCALL_SIGNAL_EVENT && fast) st = vmbus_hc_signal_event(vp, h->Rdx);
    else if (code == HVCALL_SIGNAL_EVENT) {
        uint64_t v = 0;
        st = (h->Rdx & 7) ? HVS_INVALID_ALIGNMENT : !gpa_read(h->Rdx, &v, 8) ? HVS_INVALID_PARAMETER : vmbus_hc_signal_event(vp, v);
    } else if (code == 0x8001) {   /* HvExtCallQueryCapabilities: extended hypercalls are not offered (40000003h EBX bit 20 clear) */
        static int told;
        st = HVS_INVALID_CODE;
        if (!told++) vlog(LOG_NOTE, "vmbus: extended hypercall 0x8001 (HvExtCallQueryCapabilities) from CPU %u: "
                          "not offered, answered HV_STATUS_INVALID_HYPERCALL_CODE", (unsigned)vp);
    } else {
        st = HVS_INVALID_CODE;
        log_limit(10, LOG_NOTE, "vmbus: Hyper-V hypercall 0x%X from CPU %u: not implemented", (unsigned)code, (unsigned)vp);
    }
    WHV_REGISTER_NAME nm[2] = { WHvX64RegisterRip, WHvX64RegisterRax };
    WHV_REGISTER_VALUE v[2];
    memset(v, 0, sizeof v);
    v[0].Reg64 = ex->VpContext.Rip + (ex->VpContext.InstructionLength ? ex->VpContext.InstructionLength : 3);
    v[1].Reg64 = st;
    CHECK(whp_set_regs(vp, nm, 2, v));
}
/* -hyperv's snapshots (format 6). The hypervisor holds the enlightenments'
 * state; WHP reads and sets it as registers (the synthetic MSRs it names:
 * SynIC, hypercall page, guest OS id, VP runtime, VP assist, reference
 * TSC), per CPU as blocks (WHvGet/SetVirtualProcessorState: the SynIC
 * message and event flag pages, the synthetic timers - WHP names no
 * registers for those), and the partition's reference time as a partition
 * property. Restore order: the reference time first (snap_hv_ops, before
 * any CPU), then per CPU the registers, the SynIC pages, the timers last.
 * The register and state-type numbers are the Windows SDK's
 * WinHvPlatformDefs.h (and mingw-w64's, master 2026-12: x64 values); the
 * MinGW-w64 this project builds with predates them, so they are numbers
 * here, and the calls are looked up at run time. Never run on WHP. */
#define WHP_REG_SINT0       ((WHV_REGISTER_NAME)0x00004000)   /* WHvRegisterSint0 .. Sint15 0x0000400F */
#define WHP_REG_SCONTROL    ((WHV_REGISTER_NAME)0x00004010)   /* WHvRegisterScontrol */
#define WHP_REG_SIEFP       ((WHV_REGISTER_NAME)0x00004012)   /* WHvRegisterSiefp */
#define WHP_REG_SIMP        ((WHV_REGISTER_NAME)0x00004013)   /* WHvRegisterSimp */
#define WHP_REG_VP_RUNTIME  ((WHV_REGISTER_NAME)0x00005000)   /* WHvRegisterVpRuntime */
#define WHP_REG_HYPERCALL   ((WHV_REGISTER_NAME)0x00005001)   /* WHvX64RegisterHypercall */
#define WHP_REG_GUEST_OS_ID ((WHV_REGISTER_NAME)0x00005002)   /* WHvRegisterGuestOsId */
#define WHP_REG_VP_ASSIST   ((WHV_REGISTER_NAME)0x00005013)   /* WHvRegisterVpAssistPage */
#define WHP_REG_REF_TSC     ((WHV_REGISTER_NAME)0x00005017)   /* WHvRegisterReferenceTsc */
/* VSLOP_DEBUG=gpup: once, when a SynIC message could not be posted - the
 * guest's SynIC as the hypervisor holds it for that CPU (device lock held). */
static void whp_synic_dump(uint32_t vp, uint32_t sint)
{
    WHV_REGISTER_NAME n[4] = { WHP_REG_SCONTROL, WHP_REG_SIMP, (WHV_REGISTER_NAME)(WHP_REG_SINT0 + (sint & 15)),
                               (WHV_REGISTER_NAME)(WHP_REG_SINT0 + VMB_SINT) };
    WHV_REGISTER_VALUE v[4];
    memset(v, 0, sizeof v);
    HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, vp, n, 4, v);
    if (FAILED(hr)) { vlog(LOG_NOTE, "vmbus: CPU %u's SynIC registers unreadable (0x%08lX)", (unsigned)vp, (unsigned long)hr); return; }
    /* SCONTROL bit 0 enable; SIMP bit 0 enable, page from bit 12; SINT: vector 0-7, masked bit 16, auto-EOI 17 */
    vlog(LOG_NOTE, "vmbus: CPU %u SynIC: SCONTROL 0x%llX (%s), SIMP 0x%llX (%s), SINT%u 0x%llX (%s), SINT%u 0x%llX (%s)",
         (unsigned)vp, (unsigned long long)v[0].Reg64, (v[0].Reg64 & 1) ? "on" : "off",
         (unsigned long long)v[1].Reg64, (v[1].Reg64 & 1) ? "on" : "off",
         (unsigned)(sint & 15), (unsigned long long)v[2].Reg64, (v[2].Reg64 >> 16 & 1) ? "masked" : "unmasked",
         (unsigned)VMB_SINT, (unsigned long long)v[3].Reg64, (v[3].Reg64 >> 16 & 1) ? "masked" : "unmasked");
}
/* WHV_VIRTUAL_PROCESSOR_STATE_TYPE (x64), in core/cpu_hyperv.h's HV_BLOB_* order */
static const UINT32 whp_hv_state_type[HV_NBLOBS] = {
    0x00000000,   /* WHvVirtualProcessorStateTypeSynicMessagePage */
    0x00000001,   /* WHvVirtualProcessorStateTypeSynicEventFlagPage */
    0x00000002,   /* WHvVirtualProcessorStateTypeSynicTimerState */
};
typedef HRESULT (WINAPI *WhpGetVpState)(WHV_PARTITION_HANDLE, UINT32, UINT32, VOID *, UINT32, UINT32 *);
typedef HRESULT (WINAPI *WhpSetVpState)(WHV_PARTITION_HANDLE, UINT32, UINT32, const VOID *, UINT32);
typedef HRESULT (WINAPI *WhpPartTime)(WHV_PARTITION_HANDLE);
/* The WHP register of a synthetic MSR in HV_SNAP_MSRS; 0 = none (the
 * synthetic timers: their block instead). */
static int whp_hv_reg(uint32_t msr, WHV_REGISTER_NAME *n)
{
    if (msr >= HVM_SINT0 && msr < HVM_SINT0 + 16) { *n = (WHV_REGISTER_NAME)(WHP_REG_SINT0 + (msr - HVM_SINT0)); return 1; }
    switch (msr) {
    case HVM_GUEST_OS_ID:   *n = WHP_REG_GUEST_OS_ID; return 1;
    case HVM_HYPERCALL:     *n = WHP_REG_HYPERCALL; return 1;
    case HVM_VP_RUNTIME:    *n = WHP_REG_VP_RUNTIME; return 1;
    case HVM_REFERENCE_TSC: *n = WHP_REG_REF_TSC; return 1;
    case HVM_VP_ASSIST:     *n = WHP_REG_VP_ASSIST; return 1;
    case HVM_SCONTROL:      *n = WHP_REG_SCONTROL; return 1;
    case HVM_SIEFP:         *n = WHP_REG_SIEFP; return 1;
    case HVM_SIMP:          *n = WHP_REG_SIMP; return 1;
    default: return 0;
    }
}
/* Which of the blocks this partition has: the SynIC's pages with synic,
 * the timers with stimer. */
static int whp_hv_blob_used(int k)
{
    return k == HV_BLOB_TIMERS ? (vm_opts.hyperv & HVF_STIMER) != 0 : (vm_opts.hyperv & HVF_SYNIC) != 0;
}
static int whp_hv_can(char *why, size_t n)
{
    int need = (vm_opts.hyperv & (HVF_SYNIC | HVF_STIMER)) != 0;
    if (!need || (WHP_DYN(WhpGetVpState, "WHvGetVirtualProcessorState") && WHP_DYN(WhpSetVpState, "WHvSetVirtualProcessorState")))
        return 1;
    snprintf(why, n, "this Windows has no WHvGetVirtualProcessorState for the SynIC and timer state");
    return 0;
}
/* VSLOP_DEBUG=hyperv on (the traces below cost a read or two of WHP's). */
static int whp_hv_dbg(void)
{
    static int seen, on;
    return debug_on("hyperv", &seen, &on);
}
/* The partition's reference time (100 ns units). 1 = read. */
static int whp_ref_read(uint64_t *t, HRESULT *hr)
{
    WHV_PARTITION_PROPERTY prop;
    UINT32 got = 0;
    memset(&prop, 0, sizeof prop);
    *hr = WHvGetPartitionProperty(g_part, WHvPartitionPropertyCodeReferenceTime, &prop, sizeof prop, &got);
    *t = SUCCEEDED(*hr) ? prop.ReferenceTime : 0;
    return SUCCEEDED(*hr);
}
static int whp_hv_part_get(SnapHvPart *p)
{
    uint64_t t;
    HRESULT hr;
    if (!whp_ref_read(&t, &hr)) {
        fprintf(stderr, "vslop: snapshot: the partition's reference time cannot be read (0x%08lX)\n", (unsigned long)hr);
        return 0;
    }
    log_debug("hyperv", "hyperv: snapshot: reference time %llu (100 ns) saved", (unsigned long long)t);
    p->plat = SNAP_PLAT_WHP; p->has_time = 1; p->time = t;
    return 1;
}
/* Set once more with the partition's time suspended if WHP refuses it
 * while the time runs (which the documentation does not say). Every CPU
 * is parked (not running), as WHvSuspendPartitionTime wants. */
static HRESULT whp_ref_write(uint64_t t)
{
    WHV_PARTITION_PROPERTY prop;
    memset(&prop, 0, sizeof prop);
    prop.ReferenceTime = t;
    HRESULT hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeReferenceTime, &prop, sizeof prop.ReferenceTime);
    if (FAILED(hr)) {
        WhpPartTime sus = WHP_DYN(WhpPartTime, "WHvSuspendPartitionTime");
        WhpPartTime res = WHP_DYN(WhpPartTime, "WHvResumePartitionTime");
        if (sus && res && SUCCEEDED(sus(g_part))) {
            hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeReferenceTime, &prop, sizeof prop.ReferenceTime);
            HRESULT hr2 = res(g_part);
            if (FAILED(hr2)) fprintf(stderr, "vslop: snapshot: WHvResumePartitionTime failed (0x%08lX)\n", (unsigned long)hr2);
            if (SUCCEEDED(hr) && FAILED(hr2)) hr = hr2;
        }
    }
    return hr;
}
/* A load's reference time (T22-21). HYV0 sets it before any CPU's state;
 * then each CPU's TSC is written. Should the hypervisor's reference time
 * follow a TSC write (cpu_hyperv.h hv_ref_moved()), it is set again: on
 * each CPU's turn after its TSC and before its timers (whp_hv_set()), and
 * once more when every CPU is in (whp_hv_after_cpus()). VSLOP_DEBUG=hyperv
 * logs each read, what was set and what WHP took, and how the reference
 * time and the TSCs went on from the first run (whp_hv_run_log()).
 * want/at: written by the server thread before any CPU's turn (the
 * request's atomic exchange orders it). */
static struct {
    uint64_t want, at;          /* the snapshot's time; host_ns() when it was set */
    volatile LONG armed;        /* a load set it: checks and the first-run log pending */
    volatile LONG run_log[64];  /* per CPU: 2 = log at the first exit, 1 = at the first a second later */
    uint64_t run_ref, run_ns;   /* at the first CPU's first run */
    uint64_t run_tsc[64];
} whp_ref;
static int whp_hv_part_set(const SnapHvPart *p)
{
    if (!p->has_time) return 1;
    uint64_t was = 0, now = 0;
    HRESULT hr0, hr1;
    int had = whp_ref_read(&was, &hr0);
    HRESULT hr = whp_ref_write(p->time);
    int got = whp_ref_read(&now, &hr1);
    log_debug("hyperv", "hyperv: snapshot: reference time %s%llu -> %llu: %s (0x%08lX), reads %s%llu", had ? "" : "(unreadable) ",
              (unsigned long long)was, (unsigned long long)p->time, SUCCEEDED(hr) ? "taken" : "refused", (unsigned long)hr,
              got ? "" : "(unreadable) ", (unsigned long long)now);
    if (FAILED(hr)) {
        fprintf(stderr, "vslop: snapshot: the partition's reference time was refused (0x%08lX)\n", (unsigned long)hr);
        return 0;
    }
    whp_ref.want = p->time;
    whp_ref.at = host_ns();
    InterlockedExchange(&whp_ref.armed, 1);
    return 1;
}
/* The reference time against the one the load set, and set again if it
 * moved (hv_ref_moved()). when, cpu: for the log. No CPU running. */
static void whp_hv_ref_fix(const char *when, int cpu)
{
    if (!whp_ref.armed) return;
    uint64_t now, fix = 0, el = (host_ns() - whp_ref.at) / 100;
    HRESULT hr;
    if (!whp_ref_read(&now, &hr)) {
        log_debug("hyperv", "hyperv: snapshot: %s %d: the reference time cannot be read (0x%08lX)", when, cpu, (unsigned long)hr);
        return;
    }
    if (!hv_ref_moved(whp_ref.want, now, el, &fix)) {
        log_debug("hyperv", "hyperv: snapshot: %s %d: reference time %llu, %+lld since the load set it (host +%llu): kept",
                  when, cpu, (unsigned long long)now, (long long)(now - whp_ref.want), (unsigned long long)el);
        return;
    }
    hr = whp_ref_write(fix);
    uint64_t after = 0;
    HRESULT hr1;
    int got = whp_ref_read(&after, &hr1);
    vlog(LOG_NOTE, "snapshot: %s %d: the Hyper-V reference time had moved %+lld (100 ns) since the load set it; set again: "
                   "%s (0x%08lX), now %s%llu", when, cpu, (long long)(now - whp_ref.want), SUCCEEDED(hr) ? "taken" : "refused",
         (unsigned long)hr, got ? "" : "(unreadable) ", (unsigned long long)after);
}
/* Each CPU's TSC and the reference TSC page's registers, for the log. */
#define WHP_REG_REF_TSC_SEQ ((WHV_REGISTER_NAME)0x0000501A)   /* WHvRegisterReferenceTscSequence */
static void whp_hv_time_log(const char *when)
{
    uint64_t r = 0;
    HRESULT hr;
    int got = whp_ref_read(&r, &hr);
    for (int i = 0; i < g_ncpu && i < 64; i++) {
        WHV_REGISTER_NAME n[3] = { WHvX64RegisterTsc, WHP_REG_REF_TSC, WHP_REG_REF_TSC_SEQ };
        WHV_REGISTER_VALUE v[3];
        HRESULT h[3];
        memset(v, 0, sizeof v);
        for (int k = 0; k < 3; k++) h[k] = WHvGetVirtualProcessorRegisters(g_part, (UINT32)i, &n[k], 1, &v[k]);
        log_debug("hyperv", "hyperv: %s: CPU %d: TSC %llu (0x%08lX), reference time %llu (0x%08lX), MSR 40000021 %016llX, "
                  "TSC page sequence %llu (0x%08lX)", when, i, (unsigned long long)v[0].Reg64, (unsigned long)h[0],
                  got ? (unsigned long long)r : 0ull, (unsigned long)hr, (unsigned long long)v[1].Reg64,
                  (unsigned long long)v[2].Reg64, (unsigned long)h[2]);
    }
}
static void whp_hv_after_cpus(void)
{
    whp_hv_ref_fix("after every CPU's state, CPU", 0);
    if (whp_hv_dbg()) whp_hv_time_log("snapshot: loaded");
}
/* The first run after a load (before WHvRunVirtualProcessor, on the
 * CPU's thread; the reference time only read: another CPU may run). Then
 * whp_hv_run_log() after a run: at each CPU's first exit and its first a
 * second later, how far the reference time, its TSC and the host went -
 * a reference time that stands, goes back, or runs at another rate than
 * the host says which (VSLOP_DEBUG=hyperv). */
static void whp_hv_first_run(UINT32 vp)
{
    if (!whp_ref.armed || !InterlockedExchange(&whp_ref.armed, 0)) return;
    uint64_t r;
    HRESULT hr;
    if (!whp_ref_read(&r, &hr)) r = 0;
    log_debug("hyperv", "hyperv: snapshot: first run (CPU %u): reference time %llu, %+lld since the load set it, host +%llu",
              (unsigned)vp, (unsigned long long)r, (long long)(r - whp_ref.want),
              (unsigned long long)((host_ns() - whp_ref.at) / 100));
    if (!whp_hv_dbg()) return;
    whp_ref.run_ref = r;
    whp_ref.run_ns = host_ns();
    for (int i = 0; i < g_ncpu && i < 64; i++) {
        WHV_REGISTER_NAME n = WHvX64RegisterTsc;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        WHvGetVirtualProcessorRegisters(g_part, (UINT32)i, &n, 1, &v);
        whp_ref.run_tsc[i] = v.Reg64;
        InterlockedExchange(&whp_ref.run_log[i], 2);
    }
}
static void whp_hv_run_log(UINT32 vp)
{
    if (vp >= 64 || !whp_ref.run_log[vp]) return;
    uint64_t ns = host_ns() - whp_ref.run_ns;
    LONG k = whp_ref.run_log[vp];
    if (k == 1 && ns < 1000000000ull) return;
    InterlockedExchange(&whp_ref.run_log[vp], k - 1);
    uint64_t r = 0;
    HRESULT hr;
    whp_ref_read(&r, &hr);
    WHV_REGISTER_NAME n = WHvX64RegisterTsc;
    WHV_REGISTER_VALUE v;
    memset(&v, 0, sizeof v);
    WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &v);
    log_debug("hyperv", "hyperv: snapshot: CPU %u %s: since the first run the reference time %+lld (100 ns), the TSC %+lld, "
              "the host %+lld ns; reference time %llu, TSC %llu", (unsigned)vp, k == 2 ? "first exit" : "a second on",
              (long long)(r - whp_ref.run_ref), (long long)(v.Reg64 - whp_ref.run_tsc[vp]), (long long)ns,
              (unsigned long long)r, (unsigned long long)v.Reg64);
}
static int whp_hv_try(int cpu, const struct CpuState *s, char *why, size_t n);
static const SnapHvOps whp_hv_ops = { whp_hv_can, whp_hv_part_get, whp_hv_part_set, whp_hv_try, whp_hv_after_cpus };
static void whp_hv_snap_on(void) { snap_hv_ops = &whp_hv_ops; }
/* This CPU's synthetic registers and blocks into s. A page the guest has
 * not switched on may have no state to read: left out then. */
static int whp_hv_get(int cpu, struct CpuState *s)
{
    UINT32 vp = (UINT32)cpu;
    s->hv_n = 0;
    memset(s->hv_blob_n, 0, sizeof s->hv_blob_n);
    if (!vm_opts.hyperv) return 1;
    for (int i = 0; i < HV_SNAP_NMSRS; i++) {
        WHV_REGISTER_NAME n;
        WHV_REGISTER_VALUE v;
        if (!hv_snap_msr_known(HV_SNAP_MSRS[i].idx, vm_opts.hyperv) || !whp_hv_reg(HV_SNAP_MSRS[i].idx, &n)) continue;
        memset(&v, 0, sizeof v);
        HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &v);
        if (FAILED(hr)) {
            fprintf(stderr, "vslop: snapshot: CPU %d: Hyper-V register %04X (MSR %08X) cannot be read (0x%08lX)\n",
                    cpu, (unsigned)n, HV_SNAP_MSRS[i].idx, (unsigned long)hr);
            return 0;
        }
        snap_hv_put(s, HV_SNAP_MSRS[i].idx, v.Reg64);
    }
    WhpGetVpState g = WHP_DYN(WhpGetVpState, "WHvGetVirtualProcessorState");
    for (int k = 0; k < HV_NBLOBS; k++) {
        if (!whp_hv_blob_used(k)) continue;
        uint64_t page = 0;
        int on = k == HV_BLOB_TIMERS ? 1 : snap_hv_find(s, k == HV_BLOB_MSG_PAGE ? HVM_SIMP : HVM_SIEFP, &page) && (page & 1);
        UINT32 got = 0;
        HRESULT hr = g ? g(g_part, vp, whp_hv_state_type[k], s->hv_blob[k], SNAP_HV_BLOB_MAX, &got) : E_NOTIMPL;
        if (SUCCEEDED(hr) && got <= SNAP_HV_BLOB_MAX && hv_snap_blob_ok(k, got, vm_opts.hyperv)) { s->hv_blob_n[k] = got; continue; }
        if (!on) continue;   /* the page is off: nothing of the guest's in it */
        fprintf(stderr, "vslop: snapshot: CPU %d: Hyper-V state %u cannot be read (0x%08lX, %u bytes)\n", cpu,
                (unsigned)whp_hv_state_type[k], (unsigned long)hr, (unsigned)got);
        return 0;
    }
    return 1;
}
/* Restoring the synthetic registers (owner's run, AMD, Windows 11, 0.7
 * pre-release: every CPU's write of the hypercall MSR, 0x262003 - enabled
 * and locked -, came back HV_STATUS_INVALID_PARAMETER, 0xC0350005, both
 * in the running VM, where the guest had locked that value, and on a
 * fresh partition). The hypercall MSR is one per partition (TLFS
 * "Hypercall page"): once locked, the hypervisor refuses to change it, and
 * a write seems refused even of the value it holds - so CPU 0 of a
 * running VM, and CPU 1 after CPU 0 set it, fail the same way. Therefore:
 * a register that holds the snapshot's value already is not written (the
 * partition-wide ones - guest OS id, hypercall page, reference TSC page -
 * then go once, by CPU 0); a hypercall MSR WHP refuses locked is written
 * unlocked and then locked, and if only the unlocked write is taken it
 * stays so (the guest works the same; only a later change of its own by
 * the guest is then not refused); the VP run time, a statistic the guest
 * reads, may be refused (it counts on from its value). What WHP really
 * takes is to be confirmed by a run with VSLOP_DEBUG=hyperv, which logs
 * each register's value before, the snapshot's, and WHP's answer. */
#define WHP_HC_LOCKED 2ull   /* the hypercall MSR's bit 1 */
static int whp_hv_write(UINT32 vp, WHV_REGISTER_NAME n, uint64_t val, HRESULT *hr)
{
    WHV_REGISTER_VALUE v;
    memset(&v, 0, sizeof v);
    v.Reg64 = val;
    *hr = WHvSetVirtualProcessorRegisters(g_part, vp, &n, 1, &v);
    return SUCCEEDED(*hr);
}
static int whp_hv_reg_set(int cpu, uint32_t msr, WHV_REGISTER_NAME n, uint64_t val)
{
    UINT32 vp = (UINT32)cpu;
    WHV_REGISTER_VALUE cur;
    memset(&cur, 0, sizeof cur);
    int have = SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &cur));
    if (have && cur.Reg64 == val) {
        log_debug("hyperv", "hyperv: snapshot: CPU %d: MSR %08X = %016llX already: not written", cpu, msr, (unsigned long long)val);
        return 1;
    }
    HRESULT hr;
    int ok = whp_hv_write(vp, n, val, &hr);
    log_debug("hyperv", "hyperv: snapshot: CPU %d: MSR %08X %s%016llX -> %016llX: %s (0x%08lX)", cpu, msr, have ? "" : "(unreadable) ",
              (unsigned long long)cur.Reg64, (unsigned long long)val, ok ? "taken" : "refused", (unsigned long)hr);
    if (ok) return 1;
    WHV_REGISTER_VALUE now;   /* another CPU's thread may have set this partition-wide register meanwhile */
    memset(&now, 0, sizeof now);
    if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &now))) {
        if (now.Reg64 == val) {
            log_debug("hyperv", "hyperv: snapshot: CPU %d: MSR %08X holds %016llX now: taken", cpu, msr, (unsigned long long)val);
            return 1;
        }
        cur = now;
        have = 1;
    }
    if (msr == HVM_HYPERCALL && (val & WHP_HC_LOCKED) && !(have && (cur.Reg64 & WHP_HC_LOCKED))) {
        HRESULT hr2, hr3 = hr;
        int ok2 = whp_hv_write(vp, n, val & ~WHP_HC_LOCKED, &hr2), ok3 = ok2 && whp_hv_write(vp, n, val, &hr3);
        log_debug("hyperv", "hyperv: snapshot: CPU %d: MSR %08X unlocked %016llX: %s (0x%08lX), then locked: %s (0x%08lX)", cpu, msr,
                  (unsigned long long)(val & ~WHP_HC_LOCKED), ok2 ? "taken" : "refused", (unsigned long)hr2,
                  ok3 ? "taken" : ok2 ? "refused" : "not tried", (unsigned long)hr3);
        if (ok3) return 1;
        if (ok2) {
            log_once(LOG_NOTE, "snapshot: the hypercall page is restored unlocked: Windows refused its lock bit (0x%08lX)",
                     (unsigned long)hr3);
            return 1;
        }
    }
    if (msr == HVM_VP_RUNTIME) {
        log_once(LOG_NOTE, "snapshot: Windows does not take the CPUs' run time (MSR 40000010, 0x%08lX): it counts on from "
                           "its value", (unsigned long)hr);
        return 1;
    }
    int locked = msr == HVM_HYPERCALL && have && (cur.Reg64 & WHP_HC_LOCKED);
    fprintf(stderr, "vslop: snapshot: CPU %d: Hyper-V register %04X (MSR %08X) = %016llX refused (0x%08lX)%s\n", cpu, (unsigned)n,
            msr, (unsigned long long)val, (unsigned long)hr, locked ? ": the guest locked it" : "");
    return snap_cpu_fail(cpu, "Windows refused its Hyper-V register MSR %08X = %016llX (0x%08lX%s)", msr,
                         (unsigned long long)val, (unsigned long)hr, locked ? ", the guest locked it" : "");
}
/* Before a load changes anything (SnapHvOps.try_cpu): what can be known
 * without a write. A hypercall MSR the running guest locked cannot be
 * changed through WHP, so a snapshot with another value there (one taken
 * in another boot of the guest) cannot be loaded into this partition; a
 * reset makes a fresh partition, where it can. */
static int whp_hv_try(int cpu, const struct CpuState *s, char *why, size_t n)
{
    int blobs = s->hv_blob_n[0] || s->hv_blob_n[1] || s->hv_blob_n[2];
    if (blobs && !WHP_DYN(WhpSetVpState, "WHvSetVirtualProcessorState")) {
        snprintf(why, n, "this Windows has no WHvSetVirtualProcessorState for the SynIC and timer state");
        return 0;
    }
    uint64_t want;
    if (!snap_hv_find(s, HVM_HYPERCALL, &want)) return 1;
    WHV_REGISTER_NAME rn = WHP_REG_HYPERCALL;
    WHV_REGISTER_VALUE cur;
    memset(&cur, 0, sizeof cur);
    HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, (UINT32)cpu, &rn, 1, &cur);
    log_debug("hyperv", "hyperv: snapshot check: CPU %d: MSR 40000001 now %016llX (0x%08lX), snapshot %016llX", cpu,
              (unsigned long long)cur.Reg64, (unsigned long)hr, (unsigned long long)want);
    if (FAILED(hr)) {
        snprintf(why, n, "CPU %d: Windows does not give the Hyper-V hypercall register (0x%08lX)", cpu, (unsigned long)hr);
        return 0;
    }
    if ((cur.Reg64 & WHP_HC_LOCKED) && cur.Reg64 != want) {
        snprintf(why, n, "the running guest has locked its Hyper-V hypercall page (MSR 40000001 = %016llX) and the snapshot's "
                 "is %016llX (taken in another boot of the guest); Windows cannot change a locked one: reset the VM, pause "
                 "it before the guest's system starts and load the snapshot then", (unsigned long long)cur.Reg64,
                 (unsigned long long)want);
        return 0;
    }
    return 1;
}
/* Back: the registers in HV_SNAP_MSRS' order (the guest OS id before the
 * hypercall page, as the TLFS wants), the SynIC pages, the timers last.
 * snap_apply_ex() checked every value and block size. The partition-wide
 * ones (guest OS id, hypercall page, reference TSC page) are CPU 0's to
 * write: the control port sets every CPU at once on its own thread, and a
 * CPU 1 that read the hypercall MSR before CPU 0 locked it would write it
 * after, and be refused. */
static int whp_hv_part_msr(uint32_t msr) { return msr == HVM_GUEST_OS_ID || msr == HVM_HYPERCALL || msr == HVM_REFERENCE_TSC; }
static int whp_hv_set(int cpu, const struct CpuState *s)
{
    UINT32 vp = (UINT32)cpu;
    for (int i = 0; i < HV_SNAP_NMSRS; i++) {
        WHV_REGISTER_NAME n;
        uint64_t val;
        if (!snap_hv_find(s, HV_SNAP_MSRS[i].idx, &val) || !whp_hv_reg(HV_SNAP_MSRS[i].idx, &n)) continue;
        if (cpu != 0 && whp_hv_part_msr(HV_SNAP_MSRS[i].idx)) continue;
        if (!whp_hv_reg_set(cpu, HV_SNAP_MSRS[i].idx, n, val)) return 0;
    }
    whp_hv_ref_fix("before the timers of CPU", cpu);   /* after this CPU's TSC (whp_snap_set()) */
    WhpSetVpState st = WHP_DYN(WhpSetVpState, "WHvSetVirtualProcessorState");
    for (int k = 0; k < HV_NBLOBS; k++) {   /* HV_BLOB_TIMERS is the last */
        if (!s->hv_blob_n[k]) continue;
        HRESULT hr = st ? st(g_part, vp, whp_hv_state_type[k], s->hv_blob[k], s->hv_blob_n[k]) : E_NOTIMPL;
        log_debug("hyperv", "hyperv: snapshot: CPU %d: state %u (%u bytes): %s (0x%08lX)", cpu, (unsigned)whp_hv_state_type[k],
                  (unsigned)s->hv_blob_n[k], SUCCEEDED(hr) ? "taken" : "refused", (unsigned long)hr);
        if (FAILED(hr)) {
            fprintf(stderr, "vslop: snapshot: CPU %d: Hyper-V state %u refused (0x%08lX)\n", cpu,
                    (unsigned)whp_hv_state_type[k], (unsigned long)hr);
            return snap_cpu_fail(cpu, "Windows refused its Hyper-V %s (0x%08lX)", k == HV_BLOB_TIMERS ? "synthetic timer state"
                                 : k == HV_BLOB_MSG_PAGE ? "SynIC message page" : "SynIC event flag page", (unsigned long)hr);
        }
    }
    return 1;
}
/* -nested's snapshots (format 7, core/snap_fmt.h): the state of a
 * hypervisor running in the guest. WHP gives it as one block per CPU,
 * WHvGet/SetVirtualProcessorState with WHvVirtualProcessorStateTypeNestedState
 * (WHV_X64_NESTED_STATE, 8 KB: VMX - VMXON and current VMCS addresses,
 * flags, the VMCS's bytes; SVM - the host save area's address, VM_CR, the
 * guest hypervisor's own registers while a nested guest runs, the VMCB's
 * bytes), and the nested MSRs as registers (Ia32FeatureControl,
 * AmdVmCr, AmdVmHsavePa). Whether the guest hypervisor holds state:
 * CR4.VMXE / EFER.SVME, or the NestedGuestState register's
 * NestedVirtActive / NestedGuestMode bits (an Intel CPU running a nested
 * guest may show that guest's CR4). Numbers from mingw-w64's
 * winhvplatformdefs.h (master, 2026-12; it follows the Windows SDK's) and
 * Microsoft's documentation: the MinGW-w64 this builds with predates them. Microsoft's documentation
 * lists the state type without saying which Windows build has it, so a
 * read that fails is reported (the save is then refused) rather than
 * assumed. Restore order - not documented: as on KVM, the nested MSRs,
 * the registers (EFER.SVME, CR4.VMXE), the block, the general registers
 * again, the rest. No trial before a load changes anything (try_set
 * NULL): a refused block comes while the state is set, and the machine is
 * then partly loaded (reset it). Never run on WHP. */
#define WHP_STATE_NESTED       0x00001002u                      /* WHvVirtualProcessorStateTypeNestedState */
#define WHP_NESTED_STATE_SIZE  8192u                            /* sizeof(WHV_X64_NESTED_STATE) */
#define WHP_REG_NESTED_GUEST   ((WHV_REGISTER_NAME)0x00005050)  /* WHvX64RegisterNestedGuestState */
static const WHV_REGISTER_NAME whp_nest_regs[SNAP_NEST_NMSRS] = {   /* SNAP_NEST_MSRS' order */
    (WHV_REGISTER_NAME)0x000020A1,   /* WHvX64RegisterIa32FeatureControl (MSR 3Ah) */
    (WHV_REGISTER_NAME)0x000020B4,   /* WHvX64RegisterAmdVmCr (C0010114h) */
    (WHV_REGISTER_NAME)0x000020B3,   /* WHvX64RegisterAmdVmHsavePa (C0010117h) */
};
static char whp_nest_why[200];       /* why the last read failed (the save's refusal) */
static int whp_nest_can(char *why, size_t n)
{
    if (!WHP_DYN(WhpGetVpState, "WHvGetVirtualProcessorState") || !WHP_DYN(WhpSetVpState, "WHvSetVirtualProcessorState")) {
        snprintf(why, n, "this Windows has no WHvGetVirtualProcessorState to save its state");
        return 0;
    }
    if (!whp_nest_why[0]) return 1;
    snprintf(why, n, "%s", whp_nest_why);
    return 0;
}
static const SnapNestOps whp_nest_ops = { whp_nest_can, NULL };
static void whp_nest_snap_on(void) { snap_nest_ops = &whp_nest_ops; }
static void whp_nest_get(int cpu, struct CpuState *s)
{
    UINT32 vp = (UINT32)cpu;
    s->nx_n = 0; s->nest_n = 0;
    if (!vm_opts.nested) return;
    for (int i = 0; i < SNAP_NEST_NMSRS; i++) {
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &whp_nest_regs[i], 1, &v))) snap_nx_put(s, SNAP_NEST_MSRS[i], v.Reg64);
    }
    int held = (s->cr4 & (1ull << 13)) || (s->efer & (1ull << 12));
    WHV_REGISTER_NAME gn = WHP_REG_NESTED_GUEST;
    WHV_REGISTER_VALUE gv;
    memset(&gv, 0, sizeof gv);
    if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &gn, 1, &gv))) held |= (gv.Reg128.Low64 & 3) != 0;   /* NestedVirtActive, NestedGuestMode */
    if (!held) return;
    WhpGetVpState g = WHP_DYN(WhpGetVpState, "WHvGetVirtualProcessorState");
    UINT32 got = 0;
    HRESULT hr = g ? g(g_part, vp, WHP_STATE_NESTED, s->nest, SNAP_NEST_MAX, &got) : E_NOTIMPL;
    if (SUCCEEDED(hr) && got == WHP_NESTED_STATE_SIZE) { s->nest_n = got; whp_nest_why[0] = 0; return; }
    snprintf(whp_nest_why, sizeof whp_nest_why, "this Windows did not give its state (CPU %d, WHvGetVirtualProcessorState "
             "nested state: 0x%08lX, %u bytes)", cpu, (unsigned long)hr, (unsigned)got);
    fprintf(stderr, "vslop: snapshot: %s\n", whp_nest_why);
}
/* Before the plain registers: the nested MSRs. */
static int whp_nest_msrs_set(int cpu, const struct CpuState *s)
{
    for (int i = 0; i < SNAP_NEST_NMSRS; i++) {
        uint64_t val;
        if (!snap_nx_find(s, SNAP_NEST_MSRS[i], &val)) continue;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        v.Reg64 = val;
        HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, (UINT32)cpu, &whp_nest_regs[i], 1, &v);
        if (FAILED(hr)) {
            fprintf(stderr, "vslop: snapshot: CPU %d: MSR %08X = %016llX refused (0x%08lX)\n", cpu, SNAP_NEST_MSRS[i],
                    (unsigned long long)val, (unsigned long)hr);
            return snap_cpu_fail(cpu, "Windows refused its nested virtualization MSR %08X (0x%08lX)", SNAP_NEST_MSRS[i],
                                 (unsigned long)hr);
        }
    }
    return 1;
}
/* After the plain registers: the block (snap_apply_ex() checked its size,
 * vendor and flags). */
static int whp_nest_set(int cpu, const struct CpuState *s)
{
    if (!s->nest_n) return 1;
    WhpSetVpState st = WHP_DYN(WhpSetVpState, "WHvSetVirtualProcessorState");
    HRESULT hr = st ? st(g_part, (UINT32)cpu, WHP_STATE_NESTED, s->nest, s->nest_n) : E_NOTIMPL;
    if (FAILED(hr)) {
        fprintf(stderr, "vslop: snapshot: CPU %d: the nested virtualization state was refused (0x%08lX)\n", cpu, (unsigned long)hr);
        return snap_cpu_fail(cpu, "Windows refused its nested virtualization state (0x%08lX)", (unsigned long)hr);
    }
    return 1;
}
/* The event and activity registers, in the order ev[] keeps them. */
static const WHV_REGISTER_NAME whp_ev_names[5] = {
    WHvRegisterPendingInterruption, WHvRegisterInterruptState, WHvRegisterPendingEvent,
    WHvX64RegisterDeliverabilityNotifications, WHvRegisterInternalActivityState };
/* A snapshot's moment (control.h ctl_plat_snap_cpus(), control.c
 * ctl_snap_moment()): the CPUs take their turns one after another, on
 * their own threads, while the guest's TSCs go on counting - each CPU's
 * TSC read or written at its own moment left them apart (0.6.5: after a
 * load, a 4-CPU Linux guest saw "CPUs 2 ahead of CPU 3" and dropped the
 * TSC as its clock). Each CPU's value is moved by the host TSC ticks
 * between the moment and its turn (core/tsc_sync.h): a save keeps every
 * TSC as of the moment, a load makes every TSC stand as of it. The moment
 * is the devices' too (snap_now_ns): a save builds them as of it, a load
 * takes it before any device section is applied and sets them as of it,
 * so the PM timer, PIT and RTC agree with the TSCs however long the
 * sections take. Not WHvSuspendPartitionTime: suspended across a load,
 * the TSCs would go on from the resume, behind the devices' clocks.
 * whp_tsc_ref: the host TSC at the moment; set by the server thread
 * before any CPU's turn (the request's atomic exchange orders it). */
static volatile LONG64 whp_tsc_ref;
void ctl_plat_snap_cpus(int begin, int load)
{
    (void)load;
    uint64_t h = begin ? __rdtsc() : 0;
    InterlockedExchange64(&whp_tsc_ref, (LONG64)(h ? h : !begin ? 0 : 1));   /* 0 = no batch (tsc_sync.h) */
}
/* VSLOP_DEBUG=snap: the MSRs a fresh partition does not have as the
 * guest set them (core/snap_fmt.h: SPEC_CTRL, XSS, CET), XCR0, and what
 * WHP holds after a load - the evidence for T22-21's next run. */
static void whp_cpu_msr_log(int cpu, const struct CpuState *s, const char *what)
{
    static int seen, on;
    if (!debug_on("snap", &seen, &on)) return;
    static const uint32_t idx[] = { 0x48, 0xDA0, 0x6A0, 0x6A2, 0x6A4, 0x6A7, 0x6A8, SNAP_MSR_SSP, 0xC0000102u };
    char line[600];
    int at = snprintf(line, sizeof line, "snapshot: CPU %d %s: XCR0 %llX CR4 %llX XSAVE %u bytes;", cpu, what,
                      (unsigned long long)s->xcr0, (unsigned long long)s->cr4, (unsigned)s->xsave_n);
    for (size_t k = 0; k < sizeof idx / sizeof idx[0] && at > 0 && (size_t)at < sizeof line; k++) {
        uint64_t v = 0;
        int in = snap_msr_find(s, idx[k], &v);
        WHV_REGISTER_NAME n;
        WHV_REGISTER_VALUE now;
        memset(&now, 0, sizeof now);
        HRESULT hr = whp_msr_name(idx[k], &n) ? WHvGetVirtualProcessorRegisters(g_part, (UINT32)cpu, &n, 1, &now) : E_NOTIMPL;
        at += snprintf(line + at, sizeof line - (size_t)at, " %X=%s%llX/WHP %s%llX", (unsigned)idx[k], in ? "" : "(none)",
                       (unsigned long long)v, SUCCEEDED(hr) ? "" : "(unreadable)", (unsigned long long)now.Reg64);
    }
    log_debug("snap", "%s", line);
}
static int whp_snap_get(int cpu, struct CpuState *s)
{
    UINT32 vp = (UINT32)cpu;
    s->plat = SNAP_PLAT_WHP;
    s->nmsr = 0;
    for (int i = 0; i < SNAP_NMSRS; i++) {
        WHV_REGISTER_NAME n;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        if (whp_msr_name(SNAP_MSRS[i], &n) && SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &v))) {
            if (SNAP_MSRS[i] == 0x10)   /* the TSC as of the batch's start */
                v.Reg64 = tsc_sync_saved(v.Reg64, __rdtsc(), (uint64_t)whp_tsc_ref);
            snap_msr_add(s, SNAP_MSRS[i], v.Reg64);
        }
    }
    {   /* the shadow-stack pointer, where this Windows has the register (core/snap_fmt.h SNAP_MSR_SSP) */
        WHV_REGISTER_NAME n;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        if (whp_msr_name(SNAP_MSR_SSP, &n) && SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &v)))
            snap_msr_add(s, SNAP_MSR_SSP, v.Reg64);
    }
    whp_cpu_msr_log(cpu, s, "saved");
    {
        WHV_REGISTER_NAME n = WHvX64RegisterXCr0;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &v))) s->xcr0 = v.Reg64;
    }
    UINT32 got = 0;
    WhpGetBlob gx = WHP_DYN(WhpGetBlob, "WHvGetVirtualProcessorXsaveState");
    HRESULT hr = gx ? gx(g_part, vp, s->xsave, SNAP_XSAVE_MAX, &got) : E_NOTIMPL;
    if (FAILED(hr) || got > SNAP_XSAVE_MAX) {
        fprintf(stderr, "vslop: snapshot: CPU %d: WHvGetVirtualProcessorXsaveState failed (0x%08lX)\n", cpu, (unsigned long)hr);
        return 0;
    }
    s->xsave_n = got;
    s->ev_n = 0;
    uint64_t lapic_api = 0;
    s->lapic_n = 0;
    if (g_apic) {
        got = 0;
        WhpGetBlob g2 = WHP_DYN(WhpGetBlob, "WHvGetVirtualProcessorInterruptControllerState2");
        hr = g2 ? g2(g_part, vp, s->lapic, SNAP_LAPIC_MAX, &got) : E_NOTIMPL;
        if (SUCCEEDED(hr) && got <= SNAP_LAPIC_MAX) lapic_api = 2;
        else {
            got = 0;
            WhpGetBlob g1 = WHP_DYN(WhpGetBlob, "WHvGetVirtualProcessorInterruptControllerState");
            hr = g1 ? g1(g_part, vp, s->lapic, SNAP_LAPIC_MAX, &got) : E_NOTIMPL;
            if (SUCCEEDED(hr) && got <= SNAP_LAPIC_MAX) lapic_api = 1;
        }
        if (!lapic_api) {
            fprintf(stderr, "vslop: snapshot: CPU %d: cannot read the local APIC (0x%08lX)\n", cpu, (unsigned long)hr);
            return 0;
        }
        s->lapic_n = got;
    }
    snap_ev_put(s, lapic_api);
    for (int i = 0; i < 5; i++) {   /* each: present, low, high */
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        int ok = SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &whp_ev_names[i], 1, &v));
        snap_ev_put(s, (uint64_t)ok);
        snap_ev_put(s, ok ? v.Reg128.Low64 : 0);
        snap_ev_put(s, ok ? v.Reg128.High64 : 0);
    }
    if (!whp_hv_get(cpu, s)) return 0;
    whp_nest_get(cpu, s);   /* after the registers: CR4, EFER read */
    return 1;
}
/* The guest's TSC back to TSC. A write of the TSC register moves the
 * guest's IA32_TSC_ADJUST by the same step, as WRMSR does on hardware, and
 * a Linux guest then "restores" TSC_ADJUST ("TSC ADJUST differs: CPU0 0
 * --> -245217820156. Restoring" after a load) and its TSC jumps by it.
 * The partition's TSC offset (TscVirtualOffset) moves the TSC without
 * touching TSC_ADJUST. Which way the offset counts is not documented: the
 * step is tried, read back and checked, then the other sign; if neither
 * lands (or this Windows has no such register), the offset goes back and
 * the TSC is written as before. 1 = set. */
#define WHP_REG_TSC_OFFSET ((WHV_REGISTER_NAME)0x00002087)   /* WHvX64RegisterTscVirtualOffset: older SDKs lack the name */
#define WHP_TSC_SLACK (1ull << 28)                           /* ~0.1 s at 3 GHz: the read-back's margin */
static int whp_tsc_set(UINT32 vp, uint64_t tsc)
{
    static int told;
    WHV_REGISTER_NAME nt = WHvX64RegisterTsc, no = WHP_REG_TSC_OFFSET;
    WHV_REGISTER_VALUE off0, now, v;
    memset(&off0, 0, sizeof off0);
    memset(&now, 0, sizeof now);
    if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &no, 1, &off0)) &&
        SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &nt, 1, &now))) {
        uint64_t step = tsc - now.Reg64;   /* modulo 2^64 */
        for (int sign = 0; sign < 2; sign++) {
            memset(&v, 0, sizeof v);
            v.Reg64 = sign ? off0.Reg64 - step : off0.Reg64 + step;
            if (FAILED(WHvSetVirtualProcessorRegisters(g_part, vp, &no, 1, &v))) break;
            memset(&now, 0, sizeof now);
            if (FAILED(WHvGetVirtualProcessorRegisters(g_part, vp, &nt, 1, &now))) break;
            if (now.Reg64 - tsc < WHP_TSC_SLACK) {   /* at or just past TSC (unsigned: behind it is huge) */
                if (!told++) log_debug("snap", "snapshot: the TSC set through its offset (%s)", sign ? "subtracted" : "added");
                return 1;
            }
        }
        WHvSetVirtualProcessorRegisters(g_part, vp, &no, 1, &off0);   /* as it was */
    }
    if (!told++) vlog(LOG_NOTE, "snapshot: the TSC offset cannot be set here; the TSC is written (a Linux guest may "
                                "then report \"TSC ADJUST differs\")");
    memset(&v, 0, sizeof v);
    v.Reg64 = tsc;
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, vp, &nt, 1, &v);
    if (FAILED(hr)) fprintf(stderr, "vslop: snapshot: CPU %u: MSR 00000010 refused (0x%08lX)\n", (unsigned)vp, (unsigned long)hr);
    return SUCCEEDED(hr);
}
/* A load's TSC, set again just before the CPU first runs after it. The
 * owner's 4-CPU Linux guest on WHP (0.6.5, no settable TSC offset there,
 * so the TSC is written) found after a load "CPUs 1-3 ahead of CPU 0" and
 * its TSC 158 ms behind the ACPI PM timer, though every CPU's value was
 * written as of one moment. Both fit a TSC that, once written, does not
 * count until its CPU runs again: the TSCs then stand still from the
 * load until the resume while the PM timer runs on, and CPU 0, which
 * starts last (machine_poll() and inject() after the pause, its loop's
 * work after a load), comes out behind the others. Written again at the
 * CPU's first entry, as of the load's moment (core/tsc_sync.h), the TSC
 * is right either way: if it counts all along the second write changes
 * nothing. VSLOP_DEBUG=snap logs, per CPU, how far the TSC moved since the
 * load's write against the host's TSC - the evidence which it is. */
static struct { volatile LONG on; uint64_t saved, ref, w, h; } whp_tsc_pend[64];
static void whp_tsc_first_run(UINT32 vp)
{
    if (vp >= 64 || !whp_tsc_pend[vp].on || !InterlockedExchange(&whp_tsc_pend[vp].on, 0)) return;
    WHV_REGISTER_NAME nt = WHvX64RegisterTsc;
    WHV_REGISTER_VALUE now;
    memset(&now, 0, sizeof now);
    uint64_t h = __rdtsc();
    int got = SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &nt, 1, &now));
    uint64_t w = tsc_sync_load(whp_tsc_pend[vp].saved, h, whp_tsc_pend[vp].ref);
    whp_tsc_set(vp, w);
    if (got)
        log_debug("snap", "snapshot: CPU %u: TSC since the load's write %+lld ticks, the host's %+lld; set to %+lld of it",
                  (unsigned)vp, (long long)(now.Reg64 - whp_tsc_pend[vp].w), (long long)(h - whp_tsc_pend[vp].h),
                  (long long)(w - now.Reg64));
}

/* After the plain registers: XSAVE, XCR0, APIC_BASE, the local APIC, the
 * other MSRs (TSC first), the event registers, the activity state. */
static int whp_snap_set(int cpu, const struct CpuState *s)
{
    UINT32 vp = (UINT32)cpu;
    HRESULT hr = E_FAIL;
    if (s->xcr0) {
        WHV_REGISTER_NAME n = WHvX64RegisterXCr0;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        v.Reg64 = s->xcr0;
        if (FAILED(hr = WHvSetVirtualProcessorRegisters(g_part, vp, &n, 1, &v)))
            fprintf(stderr, "vslop: snapshot: CPU %d: XCR0 refused (0x%08lX)\n", cpu, (unsigned long)hr);
    }
    uint64_t xss;
    if (snap_msr_find(s, 0xDA0, &xss)) {   /* before the XSAVE area: its supervisor parts need XSS (core/snap_fmt.h) */
        WHV_REGISTER_NAME n;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        v.Reg64 = xss;
        if (whp_msr_name(0xDA0, &n) && FAILED(hr = WHvSetVirtualProcessorRegisters(g_part, vp, &n, 1, &v)))
            fprintf(stderr, "vslop: snapshot: CPU %d: MSR 00000da0 (XSS) refused (0x%08lX)\n", cpu, (unsigned long)hr);
    }
    WhpSetBlob sx = WHP_DYN(WhpSetBlob, "WHvSetVirtualProcessorXsaveState");
    if (s->xsave_n && (!sx || FAILED(hr = sx(g_part, vp, s->xsave, s->xsave_n)))) {
        fprintf(stderr, "vslop: snapshot: CPU %d: WHvSetVirtualProcessorXsaveState failed (0x%08lX)\n", cpu, (unsigned long)hr);
        return snap_cpu_fail(cpu, "Windows refused its x87/SSE/AVX state (0x%08lX)", (unsigned long)hr);
    }
    uint64_t abase;
    if (snap_msr_find(s, 0x1B, &abase)) {
        WHV_REGISTER_NAME n = WHvX64RegisterApicBase;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        v.Reg64 = abase;
        if (FAILED(hr = WHvSetVirtualProcessorRegisters(g_part, vp, &n, 1, &v)))
            fprintf(stderr, "vslop: snapshot: CPU %d: APIC_BASE refused (0x%08lX)\n", cpu, (unsigned long)hr);
    }
    uint32_t at = 0;
    uint64_t api = snap_ev_get(s, &at);
    uint64_t ev[15];
    for (int i = 0; i < 15; i++) ev[i] = snap_ev_get(s, &at);
    if (at > s->ev_n) return 0;
    if (s->lapic_n) {
        if (!g_apic) return 0;
        WhpSetBlob sl = WHP_DYN(WhpSetBlob, api == 2 ? "WHvSetVirtualProcessorInterruptControllerState2"
                                                     : "WHvSetVirtualProcessorInterruptControllerState");
        hr = (api == 1 || api == 2) && sl ? sl(g_part, vp, s->lapic, s->lapic_n) : E_FAIL;
        if (FAILED(hr)) {
            fprintf(stderr, "vslop: snapshot: CPU %d: the local APIC state was refused (0x%08lX)\n", cpu, (unsigned long)hr);
            return snap_cpu_fail(cpu, "Windows refused its local APIC state (0x%08lX)", (unsigned long)hr);
        }
    }
    for (uint32_t i = 0; i < s->nmsr && i < SNAP_MSR_MAX; i++) {
        WHV_REGISTER_NAME n;
        if (s->msr_idx[i] == 0x1B || s->msr_idx[i] == 0xDA0 || !whp_msr_name(s->msr_idx[i], &n)) continue;
        if (s->msr_idx[i] == 0x10) {   /* not moving TSC_ADJUST; as of the batch's start */
            uint64_t ref = (uint64_t)whp_tsc_ref, h = __rdtsc(), w = tsc_sync_load(s->msr_val[i], h, ref);
            whp_tsc_set(vp, w);
            if (vp < 64) {   /* and again just before this CPU next runs (whp_tsc_first_run()) */
                whp_tsc_pend[vp].saved = s->msr_val[i]; whp_tsc_pend[vp].ref = ref ? ref : h;
                whp_tsc_pend[vp].w = w; whp_tsc_pend[vp].h = h;
                InterlockedExchange(&whp_tsc_pend[vp].on, 1);
            }
            continue;
        }
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        v.Reg64 = s->msr_val[i];
        if (FAILED(hr = WHvSetVirtualProcessorRegisters(g_part, vp, &n, 1, &v)))
            fprintf(stderr, "vslop: snapshot: CPU %d: MSR %08x refused (0x%08lX)\n", cpu, s->msr_idx[i], (unsigned long)hr);
    }
    whp_cpu_msr_log(cpu, s, "loaded");
    if (!whp_hv_set(cpu, s)) return 0;   /* after the TSC: the timers count against it */
    for (int i = 0; i < 5; i++) {
        if (!ev[3 * i]) continue;
        /* without APIC emulation vslop handles HLT itself and WHP refuses the
         * activity state (0xC0350006, bench 2026-12-18): nothing to restore */
        if (i == 4 && !g_apic) continue;
        WHV_REGISTER_VALUE v, cur;
        memset(&v, 0, sizeof v);
        memset(&cur, 0, sizeof cur);
        v.Reg128.Low64 = ev[3 * i + 1]; v.Reg128.High64 = ev[3 * i + 2];
        /* Writing PendingEvent has upset the next run before (docs/BENCH_REPORTS.md, guest INT3):
         * write an event register only when it or the value there now is not empty. */
        if (i < 4 && SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &whp_ev_names[i], 1, &cur)) &&
            !cur.Reg128.Low64 && !cur.Reg128.High64 && !v.Reg128.Low64 && !v.Reg128.High64) continue;
        if (FAILED(hr = WHvSetVirtualProcessorRegisters(g_part, vp, &whp_ev_names[i], 1, &v)))
            fprintf(stderr, "vslop: snapshot: CPU %d: event register %d refused (0x%08lX)\n", cpu, i, (unsigned long)hr);
    }
    if (cpu == 0) win_ready = 0;   /* ask for a fresh interrupt window */
    return 1;
}
int cpu_state_get(int cpu, struct CpuState *s)
{
    static const WHV_REGISTER_NAME nm[41] = {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
        WHvX64RegisterR8, WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags,
        WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3, WHvX64RegisterCr4,
        WHvX64RegisterCr8, WHvX64RegisterEfer,
        WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterEs,
        WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterLdtr, WHvX64RegisterTr,
        WHvX64RegisterGdtr, WHvX64RegisterIdtr,
        WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2, WHvX64RegisterDr3,
        WHvX64RegisterDr6, WHvX64RegisterDr7,
        WHvRegisterInternalActivityState };
    WHV_REGISTER_VALUE v[41];
    memset(v, 0, sizeof v);
    if (!g_part || cpu < 0 || cpu >= g_ncpu || FAILED(WHvGetVirtualProcessorRegisters(g_part, (UINT32)cpu, nm, 41, v))) return 0;
    for (int i = 0; i < 16; i++) s->gpr[i] = v[i].Reg64;
    s->rip = v[16].Reg64; s->rflags = v[17].Reg64;
    s->cr0 = v[18].Reg64; s->cr2 = v[19].Reg64; s->cr3 = v[20].Reg64; s->cr4 = v[21].Reg64;
    s->cr8 = v[22].Reg64; s->efer = v[23].Reg64;
    for (int i = 0; i < 6; i++) {
        s->seg[i].selector = v[24 + i].Segment.Selector; s->seg[i].base = v[24 + i].Segment.Base;
        s->seg[i].limit = v[24 + i].Segment.Limit; s->seg[i].attrib = v[24 + i].Segment.Attributes;
    }
    s->ldtr.selector = v[30].Segment.Selector; s->ldtr.base = v[30].Segment.Base;
    s->ldtr.limit = v[30].Segment.Limit; s->ldtr.attrib = v[30].Segment.Attributes;
    s->tr.selector = v[31].Segment.Selector; s->tr.base = v[31].Segment.Base;
    s->tr.limit = v[31].Segment.Limit; s->tr.attrib = v[31].Segment.Attributes;
    s->gdtr_base = v[32].Table.Base; s->gdtr_limit = v[32].Table.Limit;
    s->idtr_base = v[33].Table.Base; s->idtr_limit = v[33].Table.Limit;
    for (int i = 0; i < 4; i++) s->dr[i] = v[34 + i].Reg64;
    s->dr6 = v[38].Reg64; s->dr7 = v[39].Reg64;
    s->halted = v[40].InternalActivity.HaltSuspend != 0;
    return whp_snap_get(cpu, s);
}
int cpu_state_set(int cpu, const struct CpuState *s)
{
    if (!g_part || cpu < 0 || cpu >= g_ncpu) return 0;
    if (s->plat != SNAP_PLAT_NONE && s->plat != SNAP_PLAT_WHP) return 0;   /* another platform's encoding */
    static const WHV_REGISTER_NAME nm[40] = {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
        WHvX64RegisterR8, WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags,
        WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3, WHvX64RegisterCr4,
        WHvX64RegisterCr8, WHvX64RegisterEfer,
        WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterEs,
        WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterLdtr, WHvX64RegisterTr,
        WHvX64RegisterGdtr, WHvX64RegisterIdtr,
        WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2, WHvX64RegisterDr3,
        WHvX64RegisterDr6, WHvX64RegisterDr7 };
    WHV_REGISTER_VALUE v[40];
    memset(v, 0, sizeof v);
    for (int i = 0; i < 16; i++) v[i].Reg64 = s->gpr[i];
    v[16].Reg64 = s->rip; v[17].Reg64 = s->rflags | 2;
    v[18].Reg64 = s->cr0; v[19].Reg64 = s->cr2; v[20].Reg64 = s->cr3; v[21].Reg64 = s->cr4;
    v[22].Reg64 = s->cr8; v[23].Reg64 = s->efer;
    for (int i = 0; i < 6; i++) {
        v[24 + i].Segment.Selector = s->seg[i].selector; v[24 + i].Segment.Base = s->seg[i].base;
        v[24 + i].Segment.Limit = s->seg[i].limit; v[24 + i].Segment.Attributes = s->seg[i].attrib;
    }
    v[30].Segment.Selector = s->ldtr.selector; v[30].Segment.Base = s->ldtr.base;
    v[30].Segment.Limit = s->ldtr.limit; v[30].Segment.Attributes = s->ldtr.attrib;
    v[31].Segment.Selector = s->tr.selector; v[31].Segment.Base = s->tr.base;
    v[31].Segment.Limit = s->tr.limit; v[31].Segment.Attributes = s->tr.attrib;
    v[32].Table.Base = s->gdtr_base; v[32].Table.Limit = s->gdtr_limit;
    v[33].Table.Base = s->idtr_base; v[33].Table.Limit = s->idtr_limit;
    for (int i = 0; i < 4; i++) v[34 + i].Reg64 = s->dr[i];
    v[38].Reg64 = s->dr6; v[39].Reg64 = s->dr7;
    if (s->plat == SNAP_PLAT_WHP && !whp_nest_msrs_set(cpu, s)) return 0;
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, (UINT32)cpu, nm, 40, v);
    if (FAILED(hr)) return snap_cpu_fail(cpu, "Windows refused its registers (0x%08lX)", (unsigned long)hr);
    if (s->plat == SNAP_PLAT_WHP && s->nest_n) {   /* the block, then the general registers again (not CR/EFER/segments) */
        if (!whp_nest_set(cpu, s)) return 0;
        hr = WHvSetVirtualProcessorRegisters(g_part, (UINT32)cpu, nm, 18, v);
        if (FAILED(hr)) return snap_cpu_fail(cpu, "Windows refused its registers after the nested state (0x%08lX)", (unsigned long)hr);
    }
    if (s->plat == SNAP_PLAT_WHP) return whp_snap_set(cpu, s);   /* its activity register says halted or not */
    /* HaltSuspend only: read-modify-write, same as whp_clear_halt() above,
     * so other InternalActivityState bits (e.g. StartupSuspend on an AP
     * that was never started) are not clobbered by this. */
    WHV_REGISTER_NAME an = WHvRegisterInternalActivityState;
    WHV_REGISTER_VALUE av;
    memset(&av, 0, sizeof av);
    if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, (UINT32)cpu, &an, 1, &av))) {
        av.InternalActivity.HaltSuspend = s->halted ? 1 : 0;
        WHvSetVirtualProcessorRegisters(g_part, (UINT32)cpu, &an, 1, &av);
    }
    return 1;
}

/* An exception exit (#BP or #DB: the only ones in the bitmap), lock held. */
static void whp_exception(UINT32 vp, const WHV_RUN_VP_EXIT_CONTEXT *ex)
{
    int cpu = (int)vp, at = 0;
    unsigned type = ex->VpException.ExceptionType;
    UINT64 dr6 = 0;
    if (type == 1) {
        WHV_REGISTER_NAME n = WHvX64RegisterDr6;
        WHV_REGISTER_VALUE v;
        memset(&v, 0, sizeof v);
        if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &n, 1, &v))) dr6 = v.Reg64;
        if (cpu < 64 && whp_dbg[cpu].tf_ours) {          /* our step is done: TF back as the guest had it */
            WHV_REGISTER_NAME fn = WHvX64RegisterRflags;
            WHV_REGISTER_VALUE fv;
            memset(&fv, 0, sizeof fv);
            if (SUCCEEDED(WHvGetVirtualProcessorRegisters(g_part, vp, &fn, 1, &fv)) && !whp_dbg[cpu].tf_guest) {
                fv.Reg64 &= ~0x100ull;
                WHvSetVirtualProcessorRegisters(g_part, vp, &fn, 1, &fv);
            }
            whp_dbg[cpu].tf_ours = 0;
        }
    }
    int ours = (type == 1 || type == 3) && gdb_exit(cpu, (int)type, dr6, &at);
    if (gdb_trace_inj())
        fprintf(stderr, "gdb: CPU %u: exception %u at %llx, dr6 %llx: %s\n", vp, type, (unsigned long long)ex->VpContext.Rip,
                (unsigned long long)dr6, ours ? "the debugger's" : "the guest's own");
    if (ours) return;
    if (cpu >= 64) return;
    whp_dbg[cpu].inj_vec = type;
    whp_dbg[cpu].inj_rip = ex->VpContext.Rip;
    whp_dbg[cpu].inj_at = at;
    whp_give_back(vp, 0);
}

/* Hand the guest's own #BP/#DB (a vector `inj_vec` exception exit at
 * inj_rip) back to it, trying the ways not yet known to fail, from
 * `from` on. While gdb's breakpoints fit in the debug registers
 * (gdb_plat_caps()) #BP is not intercepted and this sees only the guest's
 * own #DB, rare (a debugger in the guest); with INT3 breakpoints in use it
 * sees every guest INT3 too. History: the bench (2026-12-17 21:46) found that WHP accepted
 * none of seven ways to re-inject a #BP - a PendingEvent exception made the
 * next run fail with exit reason 5 (InvalidVpRegisterValue), a
 * PendingInterruption of type 3 (hardware exception) was refused
 * (0xC0350005, invalid parameter). Ways, in order:
 *  0  PendingInterruption, the interruption type the TLFS gives the event
 *     (HV_X64_PENDING_INTERRUPTION_TYPE: 6 software exception for INT3,
 *     with InstructionLength 1 and RIP on the INT3; 3 hardware exception
 *     for #DB) - MinGW's header names only types 0, 2 and 3, so 6 is the
 *     TLFS value. Bench host (AMD, 2026-12-18): refused for #BP too
 *     (0xC0350005)
 *  1  PendingEvent exception (what vslop did before; the run after it
 *     ends in exit reason 5 on the bench host)
 * A way whose write is refused, or whose next run ends in exit reason 5
 * (whp_bad_vp_state()), is not tried again. If none is left, gdb gets the
 * exception as a stop (SIGTRAP) instead of vslop dying. */
static unsigned whp_inj_bad;          /* bit n: way n failed once: do not use */
static void whp_give_back(UINT32 vp, int from)
{
    WhpDbg *w = &whp_dbg[vp];
    unsigned vec = w->inj_vec;
    w->inj = -1;
    for (int m = from; m < 2; m++) {
        if (whp_inj_bad & (1u << m)) continue;
        WHV_REGISTER_NAME nm[2] = { m == 0 ? WHvRegisterPendingInterruption : WHvRegisterPendingEvent, WHvX64RegisterRip };
        WHV_REGISTER_VALUE v[2];
        memset(v, 0, sizeof v);
        UINT64 rip = w->inj_rip;
        if (m == 0) {
            v[0].PendingInterruption.InterruptionPending = 1;
            v[0].PendingInterruption.InterruptionType = vec == 3 ? 6 : 3;
            v[0].PendingInterruption.InstructionLength = vec == 3 ? 1 : 0;
            v[0].PendingInterruption.InterruptionVector = vec;
            if (vec == 3 && !w->inj_at) rip -= 1;   /* onto the INT3, the instruction being "injected" */
        } else {
            v[0].ExceptionEvent.EventPending = 1;
            v[0].ExceptionEvent.EventType = WHvX64PendingEventException;
            v[0].ExceptionEvent.Vector = vec;
            if (vec == 3 && w->inj_at) rip += 1;    /* past the INT3, as the CPU would push it */
        }
        v[1].Reg64 = rip;
        HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, vp, nm, 2, v);
        if (gdb_trace_inj())
            fprintf(stderr, "gdb: CPU %u: guest's own #%s at %llx: way %d -> 0x%08lX\n", vp, vec == 3 ? "BP" : "DB",
                    (unsigned long long)w->inj_rip, m, (unsigned long)hr);
        if (SUCCEEDED(hr)) { w->inj = m; return; }
        whp_inj_bad |= 1u << m;
        fprintf(stderr, "vslop: gdb: WHP refused to hand the guest its own #%s (way %d, 0x%08lX)\n",
                vec == 3 ? "BP" : "DB", m, (unsigned long)hr);
    }
    WHV_REGISTER_NAME rn = WHvX64RegisterRip;   /* nothing worked: leave it at the exception, tell gdb */
    WHV_REGISTER_VALUE rv;
    memset(&rv, 0, sizeof rv);
    rv.Reg64 = w->inj_rip;
    WHvSetVirtualProcessorRegisters(g_part, vp, &rn, 1, &rv);
    if (!gdb_guest_exc((int)vp))
        fprintf(stderr, "vslop: CPU %u: the guest's own #%s at %llx was lost\n", vp, vec == 3 ? "BP" : "DB", (unsigned long long)w->inj_rip);
}
/* A run ended in exit reason 5 (WHvRunVpExitReasonInvalidVpRegisterValue).
 * Right after whp_give_back(): that way does not work here - undo it and
 * try the next. Otherwise fatal, as before. Lock held. */
static void whp_bad_vp_state(UINT32 vp)
{
    WhpDbg *w = vp < 64 ? &whp_dbg[vp] : NULL;
    if (!w || w->inj < 0) { crash("Unhandled exit reason 0x5 (invalid register value) on CPU %u", vp); return; }
    int m = w->inj;
    whp_inj_bad |= 1u << m;
    fprintf(stderr, "vslop: gdb: WHP could not run CPU %u after handing the guest its #%s back (way %d); %s\n",
            vp, w->inj_vec == 3 ? "BP" : "DB", m, m < 1 ? "trying the next way" : "telling gdb instead");
    WHV_REGISTER_NAME nm[2] = { WHvRegisterPendingInterruption, WHvRegisterPendingEvent };
    WHV_REGISTER_VALUE v[2];
    memset(v, 0, sizeof v);
    WHvSetVirtualProcessorRegisters(g_part, vp, nm, 2, v);
    whp_give_back(vp, m + 1);
}

static DWORD vcpu_run(void)
{
    static WHV_RUN_VP_EXIT_CONTEXT ex;
    static XsCpu xc0;
    xs_cpu_init(&xc0);
    LOCK();   /* held except while the guest runs, so other CPUs' threads can use the devices */
    while (!g_quit) {
        uint64_t xl = xs_start(), xp = xl;
        ctl_cpu0_point(NULL);   /* control port: requests; stay here while paused */
        xs_add(XS_LOOP_CTL, xp);
        if (g_quit) break;
        if (InterlockedExchange(&g_reset, 0)) machine_reset();
        xp = xs_start();
        machine_poll();
        xs_add(XS_LOOP_POLL, xp);
        xp = xs_start();
        inject();
        xs_add(XS_LOOP_INJECT, xp);
        if (vm_crashed) continue;   /* a WHP call just failed: park (ctl_cpu0_point) before running */
        xs_add(XS_LOOP, xl);
        xs_tick();
        UNLOCK();
        HRESULT hr;
        for (int q = 0; ; q++) {   /* quick port answers go straight back in (whp_quick_io()) */
            xs_run_enter(&xc0);
            whp_tsc_first_run(0);   /* after a load */
            whp_hv_first_run(0);   /* after a -hyperv load */
            hr = WHvRunVirtualProcessor(g_part, 0, &ex, sizeof ex);
            xs_run_exit(&xc0);
            whp_hv_run_log(0);
            if (FAILED(hr) || q >= QUICK_RUNS || g_quit || intr_dbg > 0 || !whp_quick_io(0, &ex, &xc0)) break;
        }
        uint64_t xe = xs_start();
        LOCK();
        xs_add(XS_LOCK, xe);
        xe = xs_handler_begin();
        whp_xkind = XS_OTHER;
        stat_exit(&ex);
        if (intr_log())
            fprintf(stderr, "exit %u at %04X:%llX if=%d\n", (unsigned)ex.ExitReason, (unsigned)ex.VpContext.Cs.Selector,
                    (unsigned long long)ex.VpContext.Rip, (int)((ex.VpContext.Rflags >> 9) & 1));
        if (intr_dbg > 0 && intr_left > 0 && ex.ExitReason == WHvRunVpExitReasonX64IoPortAccess)
            fprintf(stderr, "  port %X %s size %d\n", (unsigned)ex.IoPortAccess.PortNumber,
                    ex.IoPortAccess.AccessInfo.IsWrite ? "out" : "in", (int)ex.IoPortAccess.AccessInfo.AccessSize);
        if (FAILED(hr)) { crash("WHvRunVirtualProcessor failed: 0x%08lX", (unsigned long)hr); continue; }
        if (sandbox_escape_test()) host_sandbox_probe();   /* VSLOP_DEBUG=escapetest */
        if (vm_crash_test()) {   /* VSLOP_DEBUG=crashtest */
            crash("Unhandled exit reason 0x%X (simulated: VSLOP_DEBUG=crashtest)", (unsigned)ex.ExitReason);
            continue;
        }
        if (ex.ExitReason != WHvRunVpExitReasonInvalidVpRegisterValue) whp_dbg[0].inj = -1;   /* a give-back took */
        switch (ex.ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: handle_io(0, &ex); break;
        case WHvRunVpExitReasonX64Cpuid: cpuid_exit(0, &ex); whp_xkind = XS_CPUID; break;
        case WHvRunVpExitReasonX64MsrAccess: msr_exit(0, &ex); whp_xkind = XS_MSR; break;
        case WHvRunVpExitReasonX64Halt: {
            halt_wait(&ex);   /* timed with its sleep */
            whp_xkind = XS_HALT;
            break; }
        case WHvRunVpExitReasonX64InterruptWindow: {
            win_ready = 1;
            if (intr_log()) fprintf(stderr, "intr: window exit, deliverable type %d\n", (int)ex.InterruptWindow.DeliverableType);
            /* See WHP_VERIFY.md item 1: X64-prefixed name, matching inject(). */
            WHV_REGISTER_NAME dn = WHvX64RegisterDeliverabilityNotifications;
            WHV_REGISTER_VALUE dv;
            memset(&dv, 0, sizeof dv);
            CHECK(whp_set_regs(0, &dn, 1, &dv));
            whp_xkind = XS_IRQWIN;
            break; }
        case WHvRunVpExitReasonCanceled: whp_xkind = XS_CANCEL; break;
        case WHvRunVpExitReasonX64ApicEoi: ioapic_eoi((uint8_t)ex.ApicEoi.InterruptVector); whp_xkind = XS_EOI; break;
        case WHvRunVpExitReasonMemoryAccess: handle_mmio(0, &ex); break;   /* memory outside RAM: a device */
        /* SECURITY.md SEC-009: reset instead of exiting the process - a
         * triple fault resets a real PC, and g_reset is already checked at
         * the top of this same loop, so this is a same-thread, same-
         * iteration reset request, not a new synchronization path. */
        case WHvRunVpExitReasonUnrecoverableException:
            InterlockedExchange(&g_reset, 1);
            break;
        case WHvRunVpExitReasonException: whp_exception(0, &ex); break;
        case WHvRunVpExitReasonInvalidVpRegisterValue: whp_bad_vp_state(0); break;
        case WHvRunVpExitReasonHypercall: hypercall_exit(0, &ex); break;   /* VSLOP_DEBUG=gpup */
        default: crash("Unhandled exit reason 0x%X", (unsigned)ex.ExitReason);
        }
        xs_exit_done(&xc0, whp_xkind, xe);
    }
    xs_report();
    if (g_poweroff) {   /* the guest switched the machine off (ACPI S5) */
        console_restore();
        if (vm_crashed) fprintf(stderr, "\nvslop: switched off while crashed: %s\n", vm_crash_reason());
        else fprintf(stderr, "\nvslop: guest powered off\n");
        machine_save_state();
        vslop_exit(0);   /* 1 if crashed */
    }
    UNLOCK();
    return 0;
}
static DWORD WINAPI vcpu_thread(LPVOID unused)
{
    (void)unused;
    HANDLE av = prio_enter();   /* vslop_exit() inside ends the process: MMCSS lets go of it then */
    DWORD r = vcpu_run();
    prio_leave(av);
    return r;
}

/* -------------------------------------------------------- timer thread */
/* ---------------------------------------------------- paste by typing
 * Input > Type the clipboard's text (Right Ctrl+V) types the Windows clipboard's text into the
 * guest as keystrokes (US layout), through the PS/2 or USB keyboard like
 * real keys: works in any guest, with no guest software. The timer thread
 * types it, a key every 4 ms while the guest keeps up. */
static uint32_t paste_text[65536];
static volatile LONG paste_len, paste_at;
static void paste_start(HWND h)
{
    if (paste_at < paste_len || !OpenClipboard(h)) return;   /* one paste at a time */
    HANDLE d = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *t = d ? (const wchar_t *)GlobalLock(d) : NULL;
    LONG n = 0, skipped = 0;
    for (; t && *t && n < (LONG)(sizeof paste_text / sizeof paste_text[0]); t++) {
        uint32_t c = (uint16_t)*t;
        if (c == '\r') { if (t[1] != '\n') paste_text[n++] = '\n'; continue; }   /* CRLF or CR -> one Enter */
        if (c >= 0xD800 && c <= 0xDBFF && t[1] >= 0xDC00 && t[1] <= 0xDFFF) { t++; skipped++; continue; }
        if (c == '\n' || c == '\t' || (c >= 0x20 && c != 0x7F && kbd_can_type(c))) paste_text[n++] = c;
        else skipped++;
    }
    if (d) GlobalUnlock(d);
    CloseClipboard();
    InterlockedExchange(&paste_at, 0);
    InterlockedExchange(&paste_len, n);
    if (n) fprintf(stderr, "vslop: typing %ld characters from the clipboard (-kbd %s)\n", (long)n, g_kbd_fi ? "fi" : "us");
    if (skipped) fprintf(stderr, "vslop: %ld characters have no key in that layout and were left out\n", (long)skipped);
}
static void paste_step(void)
{
    static int tick;
    if (paste_at >= paste_len || ++tick < 4) return;
    tick = 0;
    /* not while Ctrl (the host key), Shift or Alt are still held from the shortcut */
    if ((GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_MENU)) & 0x8000) return;
    if (kbd_backlog() > 4) return;
    kbd_type_char(paste_text[paste_at]);
    InterlockedIncrement(&paste_at);
}

/* Which lines of the framebuffer the guest wrote since the last call:
 * 1 and the first and last line, 0 none, -1 cannot tell (no framebuffer
 * mode, not mapped, no tracking): repaint by the clock then. *sig: the
 * mode registers' signature (vga_fb_span()). Reading the dirty bits
 * clears them. Timer thread only. */
static int fb_dirty_rows(int *y0, int *y1, uint32_t *sig)
{
    uint64_t gpa, off;
    uint32_t line;
    int h;
    *sig = 0;
    if (!vga_fb_span(&gpa, &off, &line, &h, sig) || !gpa || !line || h <= 0) return -1;
    static UINT64 bm[VGA_FB_SIZE / 4096 / 64];
    int r = -1;
    EnterCriticalSection(&hv_map_lock);
    if (g_part && hv_maps[VGA_MAP_ID].dirty && hv_maps[VGA_MAP_ID].gpa == gpa && hv_maps[VGA_MAP_ID].size == VGA_FB_SIZE &&
        SUCCEEDED(WHvQueryGpaRangeDirtyBitmap(g_part, gpa, VGA_FB_SIZE, bm, (UINT32)sizeof bm)))
        r = 0;
    LeaveCriticalSection(&hv_map_lock);
    if (r < 0) return -1;
    uint64_t end = off + (uint64_t)line * (uint64_t)h;   /* shown bytes: [off, end) */
    if (end > VGA_FB_SIZE) end = VGA_FB_SIZE;
    if (off >= end) return 0;
    uint64_t first = off / 4096, last = (end - 1) / 4096, lo = 0, hi = 0;
    for (uint64_t pg = first; pg <= last; pg++) {
        if (!(pg & 63) && !bm[pg / 64] && pg + 63 <= last) { pg += 63; continue; }   /* a clean word */
        if (bm[pg / 64] >> (pg & 63) & 1) { if (!r) lo = pg; hi = pg; r = 1; }
    }
    if (!r) return 0;
    uint64_t a = lo * 4096 > off ? lo * 4096 - off : 0, b = (hi + 1) * 4096 - 1 - off;
    *y0 = (int)(a / line);
    *y1 = b / line >= (uint64_t)h ? h - 1 : (int)(b / line);
    return 1;
}

/* The same for a virtio-gpu scanout (dev_virtio_gpu.h): the guest says
 * what changed (RESOURCE_FLUSH, the pointer's old and new place), so no
 * page has to be looked at. -1 when no scanout is shown (the VGA is). The
 * counter is read without the device lock; the area only when it moved. */
static int vgpu_dirty_rows(int *y0, int *y1, uint32_t *sig)
{
    int w, h, r[4];
    if (!display_ext.size || !display_ext.size(&w, &h) || w <= 0 || h <= 0) return -1;
    *sig = 0x80000000u ^ ((uint32_t)w * 65599u) ^ (uint32_t)h;
    static unsigned seen;
    unsigned f = display_frame();
    if (f == seen) return 0;
    seen = f;
    if (!display_take_dirty(r)) return 0;
    *y0 = r[1] < 0 ? 0 : r[1];
    *y1 = r[3] > h ? h - 1 : r[3] - 1;
    return *y1 >= *y0;
}

/* The window's repaints, from timer_thread() every 1 ms. A window timer
 * (SetTimer) is rounded up to Windows' 15.6 ms tick: asked for 33 ms it
 * fired every 47 (VSLOP_DEBUG=frame, 2026-12-17), so the guest's screen
 * reached the window up to 77 ms late. With the framebuffer tracked
 * (fb_dirty_rows()), a change is painted within 1 ms - at most once per
 * refresh of the window's monitor - and only the lines that changed; an
 * unchanging screen is repainted 4 times a second (the DAC palette, which
 * no dirty page shows, and anything missed). Otherwise (text mode, mode
 * 13h, no tracking) every refresh, as before. InvalidateRect() may be
 * called from any thread; WM_PAINT then comes on the window's. */
static volatile LONG g_refresh_hz = 60;   /* the window's monitor; set in WM_TIMER */
static volatile LONG frame_polls, frame_dirty, frame_part, frame_full;   /* for VSLOP_DEBUG=frame */
static volatile LONG64 frame_seen_at;   /* when paint_step() last saw a change (host_ns), until painted */
/* parked: every CPU stopped (paused, held, crashed): the picture stands
 * still, so it is repainted when that starts or ends and 4 times a second,
 * also without tracking (a snapshot's progress bar comes from WM_TIMER). */
static void paint_step(int parked)
{
    static uint64_t next_ok, next_full;
    static uint32_t last_sig;
    static int was_parked;
    uint64_t t = host_ns();
    if (!g_hwnd || t < next_ok) return;
    if (parked != was_parked) { was_parked = parked; next_full = 0; }
    int y0 = 0, y1 = 0;
    uint32_t sig;
    int r = vgpu_dirty_rows(&y0, &y1, &sig);
    if (r < 0) r = fb_dirty_rows(&y0, &y1, &sig);
    if (r >= 0) InterlockedIncrement(&frame_polls);
    if (r > 0) { InterlockedIncrement(&frame_dirty); InterlockedCompareExchange64(&frame_seen_at, (LONG64)t, 0); }
    if (r < 0 && parked && t < next_full) return;
    if (r < 0 || sig != last_sig || t >= next_full) {
        InvalidateRect(g_hwnd, NULL, FALSE);
        InterlockedIncrement(&frame_full);
        next_full = t + 250000000ull;
    } else if (r == 0) {
        return;                  /* nothing new: look again in 1 ms */
    } else {
        RECT rc;
        int h, w;
        if (display_size(&w, &h) != DISPLAY_FB || h <= 0 || !GetClientRect(g_hwnd, &rc)) {
            InvalidateRect(g_hwnd, NULL, FALSE);
        } else {
            int v[4];   /* the window may show the screen scaled, with bars (display_view()) */
            display_view(rc.right - rc.left, rc.bottom - rc.top, w, h, v);
            RECT u = { rc.left, v[1] + (int)((int64_t)y0 * v[3] / h), rc.right,
                       v[1] + (int)(((int64_t)y1 + 1) * v[3] / h + 1) };
            InvalidateRect(g_hwnd, &u, FALSE);
        }
        InterlockedIncrement(&frame_part);
    }
    last_sig = sig;
    LONG hz = g_refresh_hz;
    next_ok = t + 1000000000ull / (uint64_t)(hz > 0 ? hz : 60) - 500000ull;   /* half a ms early: the 1 ms loop */
}

/* Windows 11 ignores timeBeginPeriod(1) for a process whose window is
 * hidden, minimised or covered (and one with no window, -display none),
 * and may run it at EcoQoS: this thread's Sleep(1) then lasts 15.6 ms and
 * the guest's timers, mouse and network wait that long. Opt out of both
 * (SetProcessInformation, ProcessPowerThrottling; Windows 10 1709+, the
 * timer part Windows 11). Looked up at run time: older MinGW headers have
 * neither the class nor the structure; the layout is the documented one. */
static void timer_unthrottle(void)
{
    struct { ULONG Version, ControlMask, StateMask; } st = { 1, 0x1 | 0x4, 0 };   /* EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION: off */
    typedef BOOL (WINAPI *SetPI)(HANDLE, int, LPVOID, DWORD);
    HMODULE k = GetModuleHandleA("kernel32.dll");
    SetPI f = k ? (SetPI)(void (*)(void))GetProcAddress(k, "SetProcessInformation") : NULL;
    if (f && !f(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof st)) {
        st.ControlMask = 0x1;   /* before Windows 11 the timer flag is refused: the EcoQoS part alone */
        f(GetCurrentProcess(), 4, &st, sizeof st);
    }
}

/* VSLOP_DEBUG=vpcount: every 5 s, from the hypervisor's own counters
 * (WHvGetVirtualProcessorCounters), per CPU: how much of the wall-clock time
 * it ran (the rest it was halted, or Windows ran something else on its
 * core), the hypervisor's part of that, each kind of intercept (count a
 * second, average time) and the APIC's and the guest's events. Says where
 * the CPU time goes without the guest's help; what vslop itself does with
 * an exit is VSLOP_DEBUG=exits. The counter layouts are written out: SDKs
 * differ in how many intercept kinds they list. */
typedef struct { UINT64 count, t100; } VpCnt;
typedef struct { VpCnt c[16]; } VpIcpt;   /* this many or fewer, as BytesWritten says */
typedef struct { UINT64 total100, hv100; } VpRun;
typedef struct { UINT64 mmio, eoi, tpr, ipi, selfipi; } VpApic;
typedef struct { UINT64 pf, exc, intr; } VpEvt;
static struct VpLast { uint64_t ns, tk, tu; VpRun r; VpIcpt i; VpApic a; VpEvt e; UINT32 ni; int have; } vp_last[64];
/* The CPU time Windows gave CPU vp's thread (100 ns units): its guest time
 * as well, if Windows counts that to the thread; what it did not get of a
 * spinning guest's wall-clock time it waited for a core. */
static void vp_thread_times(int vp, uint64_t *k, uint64_t *u)
{
    HANDLE th = vp == 0 ? vcpu0_th : aps[vp].th;
    FILETIME c, e, kt, ut;
    *k = *u = 0;
    if (!th || !GetThreadTimes(th, &c, &e, &kt, &ut)) return;
    *k = ((uint64_t)kt.dwHighDateTime << 32) | kt.dwLowDateTime;
    *u = ((uint64_t)ut.dwHighDateTime << 32) | ut.dwLowDateTime;
}
/* A CPU's counters restart when WHP sets it up again (a guest reset, an AP
 * started anew), and a thread's times when its thread is new: then a
 * difference wraps to an impossible rate. Any counter or the clock gone
 * backwards, or no time passed, means: take c as the new baseline, print
 * nothing for this CPU. */
static int vp_restarted(const struct VpLast *c, const struct VpLast *l)
{
    if (c->ns <= l->ns || c->tk < l->tk || c->tu < l->tu
        || c->r.total100 < l->r.total100 || c->r.hv100 < l->r.hv100
        || c->a.mmio < l->a.mmio || c->a.eoi < l->a.eoi || c->a.tpr < l->a.tpr
        || c->a.ipi < l->a.ipi || c->a.selfipi < l->a.selfipi
        || c->e.pf < l->e.pf || c->e.exc < l->e.exc || c->e.intr < l->e.intr)
        return 1;
    for (UINT32 k = 0; k < c->ni && k < 16; k++)
        if (c->i.c[k].count < l->i.c[k].count || c->i.c[k].t100 < l->i.c[k].t100) return 1;
    return 0;
}
static void vpstat_step(void)
{
    static int seen, on;
    static uint64_t next;
    if (!g_part || !debug_on("vpcount", &seen, &on)) return;   /* not "vpstat": debug_on() matches parts of words, and "stat" is a trace */
    uint64_t now = host_ns();
    if (now < next) return;
    next = now + 5000000000ULL;
    static const char *const kind[] = { "invlpg", "cr", "io", "hlt", "cpuid", "msr", "other", "pend-irq",
                                        "emulated", "dr", "pf", "npf", "hypercall", "rdpmc", "?14", "?15" };
    for (int vp = 0; vp < g_ncpu && vp < 64; vp++) {
        struct VpLast c, *l = &vp_last[vp];
        UINT32 got = 0;
        memset(&c, 0, sizeof c);
        c.ns = host_ns();
        if (FAILED(WHvGetVirtualProcessorCounters(g_part, (UINT32)vp, WHvProcessorCounterSetRuntime, &c.r, sizeof c.r, &got))) {
            fprintf(stderr, "vpcount: counters not available on this Windows\n");
            return;
        }
        WHvGetVirtualProcessorCounters(g_part, (UINT32)vp, WHvProcessorCounterSetIntercepts, &c.i, sizeof c.i, &got);
        c.ni = got / (UINT32)sizeof(VpCnt);
        WHvGetVirtualProcessorCounters(g_part, (UINT32)vp, WHvProcessorCounterSetApic, &c.a, sizeof c.a, &got);
        WHvGetVirtualProcessorCounters(g_part, (UINT32)vp, WHvProcessorCounterSetEvents, &c.e, sizeof c.e, &got);
        vp_thread_times(vp, &c.tk, &c.tu);
        c.have = 1;
        if (l->have && !vp_restarted(&c, l)) {
            double dt = (double)(c.ns - l->ns) / 1e9;           /* s */
            double ran = (double)(c.r.total100 - l->r.total100) / 1e7, hv = (double)(c.r.hv100 - l->r.hv100) / 1e7;
            char line[1400];
            double tk = (double)(c.tk - l->tk) / 1e7, tu = (double)(c.tu - l->tu) / 1e7;
            int o = snprintf(line, sizeof line, "vpcount cpu%d: ran %.1f%% (hypervisor %.1f%%), thread %.1f%% (kernel %.1f%%) |",
                             vp, 100 * ran / dt, 100 * hv / dt, 100 * (tk + tu) / dt, 100 * tk / dt);
            for (UINT32 k = 0; k < c.ni && k < 16 && o < (int)sizeof line - 64; k++) {
                UINT64 n = c.i.c[k].count - l->i.c[k].count, t = c.i.c[k].t100 - l->i.c[k].t100;
                if (n) o += snprintf(line + o, sizeof line - o, " %s %.0f/s %.1fus", kind[k], n / dt, t * 0.1 / n);
            }
            snprintf(line + o, sizeof line - o, " | apic: ipi %.0f/s self %.0f/s eoi %.0f/s mmio %.0f/s | guest: irq %.0f/s exc %.0f/s",
                     (c.a.ipi - l->a.ipi) / dt, (c.a.selfipi - l->a.selfipi) / dt, (c.a.eoi - l->a.eoi) / dt,
                     (c.a.mmio - l->a.mmio) / dt, (c.e.intr - l->e.intr) / dt, (c.e.exc - l->e.exc) / dt);
            fprintf(stderr, "%s\n", line);
        }
        *l = c;
    }
}

static DWORD WINAPI timer_thread(LPVOID unused)
{
    (void)unused;
    timeBeginPeriod(1);
    timer_unthrottle();
    if (prio_got != PRIO_NORMAL && prio_got != PRIO_HIGH)   /* -priority: not below the guest CPUs (see prio_enter()) */
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    int n = 0, n2 = 0;
    while (!g_quit) {
        /* Every CPU parked (paused, held, crashed): no guest timer or NAT
         * is served until one leaves (ctl_park_wake() brings it out), so
         * kicking CPU 0 each millisecond would only burn the host's CPU;
         * look every 15 ms instead. A pending kick_later stays for the
         * first look after the machine runs again. */
        int parked = ctl_all_parked();
        Sleep(parked ? 15 : 1);
        /* The guest programs its own timer (the PIT); the vCPU thread
         * raises the interrupt, this thread only makes sure it gets control
         * when one is due. */
        uint64_t at = timer_next_at(), now = host_ns(), nat = net_next_at();
        if (!parked && ((at && now >= at) || (nat && now >= nat) || net_active() || ATOM_XCHG(&kick_later, 0)))
            kick();   /* net_user.h: a NAT timer, or polling */
        if (++n >= 10) { n = 0; mouse_flush(); }
        paste_step();
        att_step();   /* -attach: the screen for a viewer */
        if (!n && !(n2 % 100)) svc_log_check();
        /* VSLOP_DEBUG=gpup: the VMBus poll every 10 ms from here too, not
         * only from CPU 0's loop (test39: a guest that stays in WHvRun-
         * VirtualProcessor would leave queued messages and unread rings) */
        if (!n && !parked && vmbus_wanted()) { LOCK(); vmbus_poll(); UNLOCK(); }   /* returns at once while the bus is off */
        if (stat_dbg > 0 && n == 0 && !(n2++ % 50)) kick();   /* stat: an exit at least every 0.5 s */
        paint_step(parked);
        vpstat_step();
    }
    return 0;
}

/* --------------------------------------------------------- window / GUI */
#define CELL_W 9
#define CELL_H 16
#define WIN_W  (80 * CELL_W)
#define WIN_H  (25 * CELL_H)
static wchar_t cp437w[256];
static int mouse_cap, cap_cx, cap_cy;
static int g_gditext;   /* -gditext: text and mode 13h drawn by GDI with a host font (the old way) */

static void cp_init(void)
{
    static const wchar_t lo[32] = { 0x20,0x263A,0x263B,0x2665,0x2666,0x2663,0x2660,0x2022,0x25D8,0x25CB,
        0x25D9,0x2642,0x2640,0x266A,0x266B,0x263C,0x25BA,0x25C4,0x2195,0x203C,0xB6,0xA7,0x25AC,0x21A8,
        0x2191,0x2193,0x2192,0x2190,0x221F,0x2194,0x25B2,0x25BC };
    for (int i = 0; i < 32; i++) cp437w[i] = lo[i];
    for (int i = 0x20; i < 0x7F; i++) cp437w[i] = (wchar_t)i;
    cp437w[0x7F] = 0x2302;
    for (int i = 0x80; i < 256; i++) {
        char c = (char)i;
        MultiByteToWideChar(437, 0, &c, 1, &cp437w[i], 1);
    }
}

/* The framebuffer (dev_vga.h), when the guest has switched it on: the window
 * takes the mode's size, scaled down if the screen is smaller.
 *
 * The window can be resized (ROADMAP Stage D, 2026-12-18). Once the user
 * has resized or maximized it, it keeps that size: a mode change no longer
 * resizes it (the picture is scaled into it, same shape, with bars:
 * display_view()), and with virtio-gpu the guest is asked for a display of
 * the window's size (win_ask_guest(), 300 ms after the last change, so a
 * drag does not ask at every step). Until then, and after "Fit window to
 * the guest screen" (View), the window follows the mode
 * as before. win_fitting: WM_SIZE caused by vslop itself, not the user. */
#define WIN_STYLE (WS_OVERLAPPEDWINDOW)     /* resizable, with maximize */
#define WIN_TIMER_ASK 2                     /* SetTimer id: ask the guest for the window's size */
static int fb_w, fb_h;              /* mode the window is sized for; 0 = text/13h */
static int win_user_sized, win_fitting;
static void win_fit(HWND h)
{
    int w = WIN_W, ht = WIN_H, mw, mh;
    /* the screen the guest shows: the std-VGA framebuffer or a virtio-gpu
     * scanout (only vga_fb_mode() was asked before: with virtio-gpu the
     * window fell back to the text size and squeezed the picture) */
    if (display_size(&mw, &mh) == DISPLAY_FB) { w = mw; ht = mh; } else mw = mh = 0;
    if (mw == fb_w && mh == fb_h) return;
    fb_w = mw; fb_h = mh;
    InvalidateRect(h, NULL, FALSE);   /* the bars move with the picture's shape */
    if (win_user_sized || vmw.fullscreen || IsZoomed(h) || IsIconic(h)) return;   /* the user's size stays */
    DWORD style = WIN_STYLE;
    RECT wa, fr = { 0, 0, 0, 0 };
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
    AdjustWindowRect(&fr, style, GetMenu(h) != NULL);   /* the frame's own size, the menu bar's too */
    int fw = fr.right - fr.left, fh = fr.bottom - fr.top;
    int aw = wa.right - wa.left - fw, ah = wa.bottom - wa.top - fh;
    if (aw > 0 && ah > 0 && (w > aw || ht > ah)) {   /* scale down, same shape */
        if ((int64_t)w * ah > (int64_t)ht * aw) { ht = (int)((int64_t)ht * aw / w); w = aw; }
        else { w = (int)((int64_t)w * ah / ht); ht = ah; }
    }
    win_fitting++;
    SetWindowPos(h, NULL, 0, 0, w + fw, ht + fh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    win_fitting--;
}

/* The user's window size to the guest (virtio-gpu; otherwise nothing
 * happens and the picture stays scaled). */
static void win_ask_guest(HWND h)
{
    RECT rc;
    if (IsIconic(h) || !GetClientRect(h, &rc) || rc.right < 1 || rc.bottom < 1) return;
    uint32_t ow, oh;
    int r = vgpu_request_size(rc.right, rc.bottom, &ow, &oh);
    if (r != VGPU_REQ_NONE && r != VGPU_REQ_SAME)
        fprintf(stderr, "vslop: window %ldx%ld: guest display %ux%u %s\n", (long)rc.right, (long)rc.bottom,
                (unsigned)ow, (unsigned)oh, r == VGPU_REQ_SENT ? "asked" : "kept until a virtio-gpu driver starts");
}
/* Every mode is drawn by dev_display.h, as on Linux and in screenshots, and
 * stretched to the window; with -gditext only the framebuffer is (text and
 * mode 13h then go to render()'s GDI code below). */
/* VSLOP_DEBUG=frame: how the window keeps up, every 5 s on the console -
 * repaints, the gaps between them (the redraw clock), the time to draw one
 * (convert + StretchDIBits/GDI), and how many showed nothing new (the
 * guest had not changed the picture). For measuring display latency. */
static int frame_seen, frame_on;
static int frame_changed = -1;   /* render_fb(): 1 new picture, 0 same as last, -1 not compared */
static void frame_note(uint64_t t0, uint64_t t1)
{
    static uint64_t last, since, gap_sum, gap_max, draw_sum, draw_max, lag_sum, lag_max;
    static unsigned n, same, compared, lags;
    if (!last || t0 - last > 1000000000ull) {   /* just switched on (repaints come at least 4 times a second) */
        InterlockedExchange(&frame_polls, 0); InterlockedExchange(&frame_dirty, 0);
        InterlockedExchange(&frame_part, 0); InterlockedExchange(&frame_full, 0);
        InterlockedExchange64(&frame_seen_at, 0);
        n = same = compared = lags = 0; gap_sum = gap_max = draw_sum = draw_max = lag_sum = lag_max = 0;
        since = 0; last = 0;
    }
    LONG64 seen = InterlockedExchange64(&frame_seen_at, 0);   /* a change seen before this paint: how long it waited */
    if (seen && (uint64_t)seen <= t0) {
        uint64_t l = t0 - (uint64_t)seen;
        lag_sum += l; if (l > lag_max) lag_max = l; lags++;
    }
    if (last) {
        uint64_t g = t0 - last;
        gap_sum += g; if (g > gap_max) gap_max = g;
    }
    last = t0;
    uint64_t d = t1 - t0;
    draw_sum += d; if (d > draw_max) draw_max = d;
    n++;
    if (frame_changed >= 0) { compared++; same += !frame_changed; }
    if (!since) since = t0;
    if (t1 - since >= 5000000000ull) {
        double secs = (double)(t1 - since) / 1e9;
        fprintf(stderr, "frame: %u repaints in %.1f s (%.1f/s); gap avg %.1f max %.1f ms; draw avg %.2f max %.2f ms; "
                "%u of %u showed no change; dirty polls %ld, changed %ld; asked: %ld lines, %ld whole; "
                "change to paint avg %.2f max %.2f ms; monitor %ld Hz\n",
                n, secs, n / secs, n > 1 ? (double)gap_sum / (n - 1) / 1e6 : 0.0,
                (double)gap_max / 1e6, (double)draw_sum / n / 1e6, (double)draw_max / 1e6, same, compared,
                (long)InterlockedExchange(&frame_polls, 0), (long)InterlockedExchange(&frame_dirty, 0),
                (long)InterlockedExchange(&frame_part, 0), (long)InterlockedExchange(&frame_full, 0),
                lags ? (double)lag_sum / lags / 1e6 : 0.0, (double)lag_max / 1e6, (long)g_refresh_hz);
        fflush(stderr);
        n = same = compared = lags = 0; gap_sum = gap_max = draw_sum = draw_max = lag_sum = lag_max = 0; since = 0;
    }
}

/* Black where the picture (view v, display_view()) does not reach. */
static void win_bars(HDC dc, const RECT *rc, const int v[4])
{
    HBRUSH b = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RECT t = { 0, 0, rc->right, v[1] }, bt = { 0, v[1] + v[3], rc->right, rc->bottom };
    RECT l = { 0, v[1], v[0], v[1] + v[3] }, r = { v[0] + v[2], v[1], rc->right, v[1] + v[3] };
    if (t.bottom > 0) FillRect(dc, &t, b);
    if (bt.top < bt.bottom) FillRect(dc, &bt, b);
    if (l.right > 0) FillRect(dc, &l, b);
    if (r.left < r.right) FillRect(dc, &r, b);
}

static void win_pause(HWND h, int on);
/* the pause picture's lines (render_fb(); the same for the click on its mark) */
#define WIN_PAUSE_LINE3 "or clear Machine > Pause"
static void win_pause_line2(char *b, size_t n) { snprintf(b, n, "Click the mark or press %s+P to resume", UI_HOSTKEY_NAME); }
/* A click while the pause picture shows: on its mark, it resumes. Any
 * click is the window's then, not the guest's (it is not running). 1 = taken. */
static int win_pause_click(HWND h, UINT m, LPARAM l)
{
    if (m != WM_LBUTTONDOWN && m != WM_RBUTTONDOWN && m != WM_MBUTTONDOWN) return 0;
    if (!ctl_paused || vm_crashed || disk_hold == DG_GONE) return 0;
    if (m == WM_LBUTTONDOWN && !snap_progress(NULL)) {   /* the progress bar shows, not the mark */
        RECT rc;
        GetClientRect(h, &rc);
        int w, ht, v[4], px, py;
        display_size(&w, &ht);
        display_view(rc.right, rc.bottom, w, ht, v);
        char l2[120];
        win_pause_line2(l2, sizeof l2);
        if (display_view_pixel(v, w, ht, (short)LOWORD(l), (short)HIWORD(l), &px, &py) &&
            ui_pause_hit(w, ht, "Paused", l2, WIN_PAUSE_LINE3, px, py))
            win_pause(h, 0);
    }
    return 1;
}

static int render_fb(HDC dc)
{
    static uint32_t *pix;
    static size_t pix_n;
    int w, h;
    int gone = disk_hold == DG_GONE && !vm_crashed;   /* held: the drive with a disk image went away */
    int sp_pct = 0, sp_op = snap_progress(&sp_pct);   /* a snapshot being saved or loaded: its progress bar */
    int paused = (ctl_paused || gone || sp_op) && !vm_crashed;   /* the pause picture is drawn on pixels: not the GDI text path */
    if (display_size(&w, &h) != DISPLAY_FB && g_gditext && !paused) return 0;
    if ((size_t)w * (size_t)h > pix_n) {
        free(pix);
        pix_n = (size_t)w * (size_t)h;
        pix = (uint32_t *)malloc(pix_n * 4);
        if (!pix) { pix_n = 0; return 0; }
    }
    display_render(pix, w, h, GetTickCount() | 1);
    frame_changed = -1;
    if (debug_on("frame", &frame_seen, &frame_on)) {   /* compare with the last picture: only while measuring */
        static uint32_t *prev;
        static size_t prev_n;
        size_t n = (size_t)w * (size_t)h;
        if (n != prev_n) { free(prev); prev = (uint32_t *)calloc(n, 4); prev_n = prev ? n : 0; }
        if (prev) { frame_changed = memcmp(prev, pix, n * 4) != 0; memcpy(prev, pix, n * 4); }
    }
    if (sp_op) {
        char l1[64];
        snprintf(l1, sizeof l1, "%s snapshot... %d%%", sp_op == SNAP_PROG_SAVE ? "Saving" : "Loading", sp_pct);
        ui_progress_overlay(pix, w, h, l1, sp_pct);
    } else if (gone) ui_pause_overlay(pix, w, h, "Paused: disk drive gone", "Plug the drive back in",
                                      "the machine resumes by itself");
    else if (paused) {
        char l2[120];
        win_pause_line2(l2, sizeof l2);
        ui_pause_overlay(pix, w, h, "Paused", l2, WIN_PAUSE_LINE3);
    }
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;   /* top-down */
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    int v[4];
    display_view(rc.right, rc.bottom, w, h, v);
    win_bars(dc, &rc, v);
    SetStretchBltMode(dc, (v[2] >= w && v[3] >= h) ? COLORONCOLOR : HALFTONE);   /* smooth only when shrinking */
    SetBrushOrgEx(dc, 0, 0, NULL);
    StretchDIBits(dc, v[0], v[1], v[2], v[3], 0, 0, w, h, pix, &bi, DIB_RGB_COLORS, SRCCOPY);
    return 1;
}

static void render(HDC dc)
{
    if (render_fb(dc)) return;
    static HDC mdc;
    static HBITMAP bmp;
    static HFONT font;
    static uint32_t pix[320 * 200];
    if (!mdc) {
        mdc = CreateCompatibleDC(dc);
        bmp = CreateCompatibleBitmap(dc, WIN_W, WIN_H);
        SelectObject(mdc, bmp);
        font = CreateFontW(CELL_H, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        SelectObject(mdc, font);
        SetBkMode(mdc, OPAQUE);
    }
    if (vga_mode == 0x13) {
        RECT all = { 0, 0, WIN_W, WIN_H };
        FillRect(mdc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
        const uint8_t *vm = gpa_fixed(0xA0000, 64000);
        for (int i = 0; i < 64000; i++) {
            const uint8_t *p = dac[vm[i]];
            pix[i] = ((uint32_t)((p[0] << 2) | (p[0] >> 4)) << 16) |
                     ((uint32_t)((p[1] << 2) | (p[1] >> 4)) << 8) | ((p[2] << 2) | (p[2] >> 4));
        }
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = 320; bi.bmiHeader.biHeight = -200;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        StretchDIBits(mdc, (WIN_W - 640) / 2, 0, 640, 400, 0, 0, 320, 200, pix, &bi, DIB_RGB_COLORS, SRCCOPY);
    } else {
        int phase = (int)((GetTickCount() >> 9) & 1);
        for (int row = 0; row < 25; row++)
            for (int col = 0; col < 80; col++) {
                uint16_t cell = disp_cell(row * 80 + col);
                int at = cell >> 8, fg = at & 15, bg = (at >> 4) & 7;
                if (!blink_on) bg = (at >> 4) & 15;
                else if ((at & 0x80) && !phase) fg = bg;
                SetTextColor(mdc, RGB(EGA[fg][0], EGA[fg][1], EGA[fg][2]));
                SetBkColor(mdc, RGB(EGA[bg][0], EGA[bg][1], EGA[bg][2]));
                RECT rc = { col * CELL_W, row * CELL_H, (col + 1) * CELL_W, (row + 1) * CELL_H };
                wchar_t ch = cp437w[cell & 0xFF];
                ExtTextOutW(mdc, rc.left, rc.top, ETO_OPAQUE | ETO_CLIPPED, &rc, &ch, 1, NULL);
            }
        int row, col;
        disp_cursor(&row, &col);
        uint16_t shape = rd16(0x460);
        int cs = shape >> 8, ce = shape & 0xFF;
        if (!(cs & 0x20) && cs <= ce && phase == 0 && row < 25 && col < 80) {
            cs &= 0x1F;
            if (ce < 8) { cs *= 2; ce = ce * 2 + 1; }
            if (ce > 15) ce = 15;
            PatBlt(mdc, col * CELL_W, row * CELL_H + cs, CELL_W, ce - cs + 1, DSTINVERT);
        }
    }
    RECT rc;
    int v[4];
    GetClientRect(g_hwnd, &rc);
    display_view(rc.right, rc.bottom, WIN_W, WIN_H, v);
    win_bars(dc, &rc, v);
    if (v[2] == WIN_W && v[3] == WIN_H) BitBlt(dc, v[0], v[1], WIN_W, WIN_H, mdc, 0, 0, SRCCOPY);
    else { SetStretchBltMode(dc, COLORONCOLOR); StretchBlt(dc, v[0], v[1], v[2], v[3], mdc, 0, 0, WIN_W, WIN_H, SRCCOPY); }
}

/* The title: "NAME - vslop VERSION" and what is going on (ui_title(), shared with
 * the SDL window): crashed, paused, a held disk write, shutting down, the
 * mouse captured, a note for a few seconds (a screenshot saved). The
 * typing layout is in the Input menu. win_title() redraws it only when
 * something changed (the control port's pause comes from another thread). */
static char win_name[200];          /* ui_vm_name(): -config's VM, else the disk... */
static const char *win_cfg_path;    /* -config FILE, seen before opts_parse() expands it */
static char win_flash[400];         /* a short note in the title ... */
static DWORD win_flash_until;       /* ... until this GetTickCount() */
static void win_note(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(win_flash, sizeof win_flash, fmt, a);
    va_end(a);
    win_flash_until = GetTickCount() + 5000;
    fprintf(stderr, "vslop: %s\n", win_flash);
}
static void win_title(HWND h)
{
    static char last[1400], m[768];
    static unsigned seen_gen = ~0u;
    static int held;
    char t[1400], note[600];
    UiTitle ut;
    memset(&ut, 0, sizeof ut);
    unsigned dg = disk_hold_gen;   /* a held disk write (disk_guard.h): its message, read when it changed */
    if (dg != seen_gen) {
        LOCK();
        held = disk_guard_msg(m, sizeof m);
        UNLOCK();
        seen_gen = dg;
    }
    ut.crashed = vm_crashed != 0;
    ut.crash_why = vm_crash_reason();   /* written once before vm_crashed is set */
    ut.paused = ctl_paused != 0;
    ut.name = win_name;
    ut.held = held ? m : NULL;
    ut.mouse_cap = mouse_cap;
    ut.recording = host_record_active();
    ut.menu_hint = vmwin_hint();
    int fl = win_flash[0] && (LONG)(win_flash_until - GetTickCount()) > 0;
    snprintf(note, sizeof note, "%s%s%s", closewin_title_note(), fl ? " - " : "", fl ? win_flash : "");
    ut.note = note;
    ui_title(&ut, t, sizeof t);
    if (!strcmp(t, last)) return;
    snprintf(last, sizeof last, "%s", t);
    wchar_t w[1400];
    if (MultiByteToWideChar(CP_UTF8, 0, t, -1, w, 1400)) SetWindowTextW(h, w);
}

static void kbd_layout_set(HWND h, int fi)
{
    LOCK(); g_kbd_fi = fi; UNLOCK();
    fprintf(stderr, "vslop: pasted text is now typed in the %s layout\n", fi ? "Finnish/Swedish" : "US");
    (void)h;
}

static void mouse_grab(HWND h, int on)
{
    if (on == mouse_cap) return;
    mouse_cap = on;
    if (on) {
        RECT rc; POINT p = { 0, 0 };
        GetClientRect(h, &rc);
        ClientToScreen(h, &p);
        cap_cx = rc.right / 2; cap_cy = rc.bottom / 2;
        RECT cl = { p.x, p.y, p.x + rc.right, p.y + rc.bottom };
        ClipCursor(&cl);
        ShowCursor(FALSE);
        SetCursorPos(p.x + cap_cx, p.y + cap_cy);
    } else {
        ClipCursor(NULL);
        ShowCursor(TRUE);
    }
    win_title(h);
}

static void update_shift(void)
{
    uint8_t f = 0;
    if (GetKeyState(VK_RSHIFT) & 0x8000) f |= 1;
    if (GetKeyState(VK_LSHIFT) & 0x8000) f |= 2;
    if (GetKeyState(VK_CONTROL) & 0x8000) f |= 4;
    if (GetKeyState(VK_MENU) & 0x8000) f |= 8;
    if (GetKeyState(VK_SCROLL) & 1) f |= 0x10;
    if (GetKeyState(VK_NUMLOCK) & 1) f |= 0x20;
    if (GetKeyState(VK_CAPITAL) & 1) f |= 0x40;
    wr8(0x417, f);
}

/* -usb: while the guest reads the USB tablet, the pointer is not captured:
 * its position in the window goes to the guest as absolute coordinates. */
/* The position maps through the picture's place in the window
 * (display_view(): scaled, with bars), not the whole window. With
 * virtio-gpu the guest's cursor image is drawn at the host pointer at once
 * (vgpu_host_pointer()); the guest's MOVE_CURSOR comes a frame or more
 * later. */
static int tab_btn, tab_tracking;
static void tablet_send(HWND h, LPARAM l, int wheel)
{
    RECT rc;
    GetClientRect(h, &rc);
    int x = (short)LOWORD(l), y = (short)HIWORD(l), w, ht, v[4], tx, ty, px, py;
    display_size(&w, &ht);
    display_view(rc.right, rc.bottom, w, ht, v);
    display_view_tablet(v, x, y, &tx, &ty);
    input_tablet_event(tx, ty, tab_btn, wheel);
    int sw, sh;
    if (display_ext.size && display_ext.size(&sw, &sh) && sw == w && sh == ht) {
        int in = display_view_pixel(v, w, ht, x, y, &px, &py);
        vgpu_host_pointer(in, px, py);
        if (in && !tab_tracking) {   /* WM_MOUSELEAVE when it leaves the window */
            TRACKMOUSEEVENT te = { sizeof te, TME_LEAVE, h, 0 };
            tab_tracking = TrackMouseEvent(&te) != 0;
        }
    }
}

/* AltGr on a Windows host arrives as two keys: a made-up left Ctrl, then
 * right Alt, both with the same message time. Passed on, the guest saw
 * Ctrl+AltGr: on a Finnish layout AltGr+2 (@), AltGr+7 ({) and the like
 * typed nothing (2026-12-17, owner). The made-up Ctrl is dropped, going
 * down and coming up; a real left Ctrl never has right Alt queued behind it
 * at the same time. The same test SDL and QEMU use. */
static int altgr_fake_ctrl(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (w != VK_CONTROL || ((l >> 24) & 1)) return 0;   /* left Ctrl only (right Ctrl is E0) */
    int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
    MSG nx;
    if (!PeekMessageA(&nx, h, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE)) return 0;
    int nx_down = nx.message == WM_KEYDOWN || nx.message == WM_SYSKEYDOWN;
    int nx_up = nx.message == WM_KEYUP || nx.message == WM_SYSKEYUP;
    return nx.wParam == VK_MENU && ((nx.lParam >> 24) & 1) && (down ? nx_down : nx_up) &&
           nx.time == (DWORD)GetMessageTime();
}

/* ---------------------------------------------- the guest agent (-agent)
 * Clipboard both ways and files dropped on the window (src/ctl/agent.c,
 * docs/GUEST_AGENT.md). Our clipboard goes to the guest only while the
 * window has the focus (when it changes then, and when the window gets
 * the focus), so what is copied in other programs does not stream into
 * the guest. The guest's clipboard is taken only while the window is
 * focused or lost the focus less than 2 s ago (its agent sees a copy
 * within half a second); otherwise it waits for the focus. Text is UTF-8
 * with LF line ends between vslop and the agents. */
#ifndef WM_CLIPBOARDUPDATE
#define WM_CLIPBOARDUPDATE 0x031D
#endif
/* looked up: MinGW declares it only for _WIN32_WINNT >= 0x0600 */
static void agent_clip_listen(HWND h)
{
    typedef BOOL (WINAPI *AddCfl)(HWND);
    HMODULE u = GetModuleHandleA("user32.dll");
    AddCfl add = u ? (AddCfl)(void (*)(void))GetProcAddress(u, "AddClipboardFormatListener") : NULL;
    if (!add || !add(h)) fprintf(stderr, "vslop: cannot watch the clipboard (%lu): copies on the host do not reach the guest\n", GetLastError());
}
static DWORD agent_unfocus_tick;
static int agent_was_connected;
static uint32_t agent_clip_seen;
static int win_focused(HWND h) { return GetForegroundWindow() == h; }
static void agent_clip_out(HWND h)
{
    if (!g_vser || !agent_connected() || !IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(h)) return;
    HANDLE d = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *w = d ? (const wchar_t *)GlobalLock(d) : NULL;
    char *u = NULL;
    int n = 0;
    if (w) {
        size_t wl = 0, cap = GlobalSize(d) / sizeof(wchar_t);
        while (wl < cap && w[wl]) wl++;
        if (wl && wl <= AGP_CLIP_MAX) {
            n = WideCharToMultiByte(CP_UTF8, 0, w, (int)wl, NULL, 0, NULL, NULL);
            u = n > 0 ? (char *)malloc((size_t)n) : NULL;
            if (u) WideCharToMultiByte(CP_UTF8, 0, w, (int)wl, u, n, NULL, NULL);
        }
        GlobalUnlock(d);
    }
    CloseClipboard();
    if (!u) return;
    int o = 0;   /* CR LF -> LF */
    for (int i = 0; i < n; i++) if (!(u[i] == '\r' && i + 1 < n && u[i + 1] == '\n')) u[o++] = u[i];
    if ((size_t)o <= AGP_CLIP_MAX) agent_clip_to_guest(u, (size_t)o);
    free(u);
}
static void agent_clip_in(HWND h)
{
    if (!g_vser || agent_clip_gen() == agent_clip_seen) return;
    if (!win_focused(h) && GetTickCount() - agent_unfocus_tick > 2000) return;   /* waits for the focus */
    size_t n = 0;
    char *t = agent_clip_from_guest(&agent_clip_seen, &n);
    if (!t) return;
    size_t extra = 0;   /* LF -> CR LF */
    for (size_t i = 0; i < n; i++) if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r')) extra++;
    char *c = (char *)malloc(n + extra + 1);
    int wl = 0;
    wchar_t *w = NULL;
    if (c) {
        size_t o = 0;
        for (size_t i = 0; i < n; i++) { if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r')) c[o++] = '\r'; c[o++] = t[i]; }
        wl = MultiByteToWideChar(CP_UTF8, 0, c, (int)o, NULL, 0);
        w = wl > 0 ? (wchar_t *)malloc(((size_t)wl + 1) * sizeof(wchar_t)) : NULL;
        if (w) { MultiByteToWideChar(CP_UTF8, 0, c, (int)o, w, wl); w[wl] = 0; }
    }
    free(c); free(t);
    if (!w) return;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, ((size_t)wl + 1) * sizeof(wchar_t));
    if (g) {
        memcpy(GlobalLock(g), w, ((size_t)wl + 1) * sizeof(wchar_t));
        GlobalUnlock(g);
        if (OpenClipboard(h)) {
            EmptyClipboard();
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
            CloseClipboard();
        } else GlobalFree(g);
    }
    free(w);
}
/* From WM_TIMER: the guest's clipboard, and ours once the agent comes up. */
static void agent_tick(HWND h)
{
    if (!g_vser) return;
    int c = agent_connected();
    if (c && !agent_was_connected && win_focused(h)) agent_clip_out(h);
    agent_was_connected = c;
    agent_clip_in(h);
}
static void agent_drop(HWND h, HDROP d)
{
    UINT n = DragQueryFileW(d, 0xFFFFFFFF, NULL, 0), sent = 0;
    char err[256] = "";
    for (UINT i = 0; i < n; i++) {
        wchar_t p[MAX_PATH * 4];
        if (!DragQueryFileW(d, i, p, sizeof p / sizeof p[0])) continue;
        DWORD at = GetFileAttributesW(p);
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) {
            snprintf(err, sizeof err, "folders cannot be sent (zip the folder first)");
            continue;
        }
        char u[AGENT_PATH_MAX];
        if (!WideCharToMultiByte(CP_UTF8, 0, p, -1, u, (int)sizeof u, NULL, NULL)) continue;
        if (agent_send_path(u, err, sizeof err)) sent++;
    }
    DragFinish(d);
    if (sent) fprintf(stderr, "vslop: %u file(s) going to the guest (Downloads\\vslop there)\n", sent);
    if (err[0]) {
        wchar_t m[300];
        MultiByteToWideChar(CP_UTF8, 0, err, -1, m, 300);
        MessageBoxW(h, m, L"vslop: files to the guest", MB_OK | MB_ICONINFORMATION);
    }
}
static void agent_open_folder(HWND h)
{
    const char *d = agent_dir();
    CreateDirectoryA(d, NULL);   /* the default folder is made on the first file; show it before that too */
    char full[MAX_PATH * 2];
    if (!GetFullPathNameA(d, sizeof full, full, NULL)) return;
    wchar_t w[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, full, -1, w, MAX_PATH * 2)) return;
    /* The sandbox (src/host/sandbox_win.c) forbids child processes, so
     * ShellExecute's new explorer.exe would be refused: ask the running
     * shell over COM to show the folder (it opens the window in its own
     * process), and only then try ShellExecute (in case the job object
     * could not be applied); failing both, say where the files are. */
    HRESULT ci = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE pidl = NULL;
    int shown = 0;
    if (SUCCEEDED(SHParseDisplayName(w, NULL, &pidl, 0, NULL)) && pidl) {
        shown = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, NULL, 0));
        CoTaskMemFree(pidl);
    }
    if (SUCCEEDED(ci)) CoUninitialize();
    if (!shown && (INT_PTR)ShellExecuteW(h, L"open", w, NULL, NULL, SW_SHOWNORMAL) <= 32) {
        wchar_t m[MAX_PATH * 2 + 64];
        _snwprintf(m, sizeof m / sizeof m[0], L"Received files are in:\n%ls", w);
        m[sizeof m / sizeof m[0] - 1] = 0;
        MessageBoxW(h, m, L"vslop: received files", MB_OK | MB_ICONINFORMATION);
    }
}

/* ------------------------------------------- the menu bar's commands
 * vmwin_win.h asks first where a command needs it (Reset, Power off) and
 * calls win_cmd(); the host key's chords come the same way. */
static void win_key_event(uint8_t sc, int ext, int down)   /* routed as a host key is */
{
    if (input_kbd_active()) { input_kbd_scan(sc, ext, down); return; }
    if (!down) input_kbd_release(sc, ext);
    kbd_raw(sc, ext, down, 0);
}
static void win_send_cad(void)
{
    win_key_event(0x1D, 0, 1); win_key_event(0x38, 0, 1); win_key_event(0x53, 1, 1);
    win_key_event(0x53, 1, 0); win_key_event(0x38, 0, 0); win_key_event(0x1D, 0, 0);
}
static void win_pause(HWND h, int on)
{
    int was = ctl_pause_set(on, NULL);
    if (was == CTL_PAUSE_CRASHED) { win_note("the machine crashed: reset it (Machine > Reset)"); return; }
    if (was != on) fprintf(stderr, "vslop: %s from the window\n", on ? "paused" : "resumed");
    win_title(h);
}
/* The file dialog failed (not cancelled): say so, it may be the sandbox's
 * mitigations refusing a shell extension. 1 if it did fail. */
static int win_filedlg_failed(HWND h)
{
    DWORD e = CommDlgExtendedError();
    if (!e) return 0;
    wchar_t m[200];
    _snwprintf(m, 199, L"The file dialog did not open (error 0x%lx).", (unsigned long)e);
    m[199] = 0;
    vmw.msgbox(h, m, L"vslop", MB_OK | MB_ICONWARNING);
    return 1;
}
/* A file name in the snapshot folder (-snapdir), for messages */
static void win_snap_where(const char *name, char *out, size_t n)
{
    char p[768];
    if (!snap_path(name, strlen(name), p, sizeof p) || !GetFullPathNameA(p, (DWORD)n, out, NULL)) snprintf(out, n, "%s", name);
}
/* The window's snapshot commands (Save snapshot, Load snapshot, Save
 * state) run on a worker thread (0.5): the window goes on painting - the
 * progress bar over the picture (snap_progress(), ui_pause.h) - while the
 * RAM is written or read, where it used to stand still until the end. One
 * at a time (win_snap_busy, the window thread's); the machine is paused
 * for it on the window thread first, and the result comes back as
 * WIN_MSG_SNAP_DONE. Meanwhile the window refuses what would end or reset
 * the machine under it (win_snap_refuse()). */
#define WIN_MSG_SNAP_DONE (WM_APP + 44)
enum { WSJ_SAVE, WSJ_LOAD, WSJ_SAVESTATE };
typedef struct {
    int kind, was, ok;
    char name[MAX_PATH * 3], shown[MAX_PATH * 3];
    char msg[1500];
} WinSnapJob;
static int win_snap_busy;
static DWORD WINAPI win_snap_thread(LPVOID p)
{
    WinSnapJob *j = (WinSnapJob *)p;
    if (j->kind == WSJ_SAVESTATE) j->ok = ctl_savestate(j->msg, sizeof j->msg);
    else j->ok = ctl_snapshot(j->kind == WSJ_LOAD, j->name, strlen(j->name), j->msg, sizeof j->msg);
    PostMessageW(g_hwnd, WIN_MSG_SNAP_DONE, 0, (LPARAM)j);
    return 0;
}
static void win_snap_start(HWND h, WinSnapJob *j)
{
    if (win_snap_busy) { free(j); win_note("a snapshot is being saved or loaded: wait for it"); return; }
    /* what refuses every save whatever the moment (-hyperv, a device that
     * cannot be saved): said now, before the machine is paused - as the
     * manager asks "snapshot check" first (owner, 2026-12-25: a Windows 11
     * guest with -hyperv sat paused a long while before the refusal) */
    if ((j->kind == WSJ_SAVE || j->kind == WSJ_SAVESTATE) && !vm_crashed && !snap_can_save()) {
        wchar_t wm[1500];
        char m[1200];
        snprintf(m, sizeof m, "%s: %s", j->kind == WSJ_SAVESTATE ? "save state" : "snapshot save", snap_err[0] ? snap_err : "not possible now");
        MultiByteToWideChar(CP_UTF8, 0, m, -1, wm, 1500);
        vmw.msgbox(h, wm, j->kind == WSJ_SAVESTATE ? L"vslop: save state" : L"vslop: snapshot", MB_OK | MB_ICONWARNING);
        free(j);
        return;
    }
    j->was = ctl_paused;
    if ((j->kind == WSJ_LOAD || (j->kind == WSJ_SAVE && !vm_crashed)) && !j->was) ctl_pause_set(1, NULL);   /* the CPUs park; ctl_snapshot() waits for their state */
    win_snap_busy = 1;
    InvalidateRect(h, NULL, FALSE);
    HANDLE t = CreateThread(NULL, 0, win_snap_thread, j, 0, NULL);
    if (t) { CloseHandle(t); return; }
    HCURSOR c = SetCursor(LoadCursor(NULL, IDC_WAIT));   /* no thread: here, as before */
    win_snap_thread(j);
    SetCursor(c);
}
static void win_snap_done(HWND h, WinSnapJob *j)
{
    win_snap_busy = 0;
    if (j->kind == WSJ_SAVESTATE) {
        if (j->ok) fprintf(stderr, "vslop: %s\n", j->msg);   /* vslop is switching off */
    } else if (j->kind == WSJ_SAVE) {
        if (!j->was && !vm_crashed) ctl_pause_set(0, NULL);
    } else if (j->ok || !strstr(j->msg, "partly loaded")) {
        if (!j->was) ctl_pause_set(0, NULL);   /* a part-loaded machine stays stopped */
    }
    if (j->ok && j->kind == WSJ_SAVE && cfg_file && drive_writable(0)) win_note("%s", j->msg);   /* a live snapshot in the VM's folder */
    else if (j->ok && j->kind == WSJ_SAVE) {
        char where[800];
        win_snap_where(j->name, where, sizeof where);
        win_note("snapshot saved: %s", where);
    } else if (j->ok && j->kind == WSJ_LOAD) win_note("snapshot loaded: %s", j->shown);
    else if (!j->ok) {
        wchar_t wm[1500];
        MultiByteToWideChar(CP_UTF8, 0, j->msg, -1, wm, 1500);
        vmw.msgbox(h, wm, j->kind == WSJ_SAVESTATE ? L"vslop: save state" : L"vslop: snapshot", MB_OK | MB_ICONWARNING);
    }
    free(j);
    InvalidateRect(h, NULL, FALSE);
    win_title(h);
}
/* While a snapshot works: commands that would end, reset or pause the
 * machine under it wait (1 = refused, said in the title) */
static int win_snap_refuse(int cmd)
{
    if (!win_snap_busy) return 0;
    if (cmd == VMC_DISK_ATTACH || (cmd >= VMC_DISK_DETACH0 && cmd <= VMC_DISK_DETACH_LAST)) {   /* 0.6: the disks being saved */
        win_note("a snapshot is being saved or loaded: wait for it to finish");
        return 1;
    }
    switch (cmd) {
    case VMC_PAUSE: case VMC_RESET: case VMC_POWER_BUTTON: case VMC_POWEROFF:
    case VMC_SNAP_SAVE: case VMC_SAVESTATE: case VMC_SNAP_LOAD:
        win_note("a snapshot is being saved or loaded: wait for it to finish");
        return 1;
    }
    return 0;
}
static void win_snap_save(HWND h)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    WinSnapJob *j = (WinSnapJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->kind = WSJ_SAVE;
    snprintf(j->name, sizeof j->name, "vslop-%04u%02u%02u-%02u%02u%02u.snap", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    win_snap_start(h, j);
}
/* Machine > Save state, the close dialog's Save state: a live snapshot
 * "Saved state", then off (ctl_savestate()) */
static void win_savestate(HWND h)
{
    WinSnapJob *j = (WinSnapJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->kind = WSJ_SAVESTATE;
    win_note("saving the state...");
    win_snap_start(h, j);
}
/* Load the snapshot NAME (a -snapdir file, or "#ID" of a VM folder's live
 * snapshot) into the running machine, pausing it for that; shown: what
 * the note in the title calls it. */
static void win_snap_do_load(HWND h, const char *name, const char *shown)
{
    WinSnapJob *j = (WinSnapJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->kind = WSJ_LOAD;
    snprintf(j->name, sizeof j->name, "%s", name);
    snprintf(j->shown, sizeof j->shown, "%s", shown);
    win_snap_start(h, j);
}
/* A snapshot's name from snapshots.cfg (file data) for a menu: control
 * characters shown as '?', '&' doubled (else it underlines the next letter). */
static void win_menu_text(const char *u8, wchar_t *out, int n)
{
    wchar_t w[DSNAP_NAME_MAX + 4];
    if (!MultiByteToWideChar(CP_UTF8, 0, u8, -1, w, DSNAP_NAME_MAX + 4)) wcscpy(w, L"?");
    int k = 0;
    for (const wchar_t *p = w; *p && k + 2 < n; p++) {
        if (*p == L'&') out[k++] = L'&';
        out[k++] = *p < 0x20 || *p == 0x7f ? L'?' : *p;
    }
    out[k] = 0;
}
/* Machine > Load snapshot on a VM started from its folder (-config) with a
 * disk it writes: its live snapshots (snapshots.cfg: Snapshots/{uuid}.state
 * and the disks' images, as vslop-manager's Snapshots window shows them),
 * listed by name, newest first; the chosen one is loaded by its id. Those
 * taken powered off hold no running state: listed, greyed. */
#define WIN_SNAP_LIST 40
static void win_snap_load_live(HWND h)
{
    static DsListed l[WIN_SNAP_LIST];
    char msg[1400];
    int n = 0;
    int r = dsnap_list_cfg(cfg_file, l, WIN_SNAP_LIST, &n, msg, sizeof msg);
    if (r < 0 || !n) {
        wchar_t wm[1400];
        if (r < 0) MultiByteToWideChar(CP_UTF8, 0, msg, -1, wm, 1400);
        else wcscpy(wm, L"This VM has no snapshots yet: Machine > Save snapshot takes one "
                        L"(vslop-manager's Snapshots window lists and restores them too).");
        vmw.msgbox(h, wm, L"vslop: snapshot", MB_OK | (r < 0 ? MB_ICONWARNING : MB_ICONINFORMATION));
        return;
    }
    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Load which snapshot? (newest first)");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    for (int k = 0; k < n; k++) {
        wchar_t t[DSNAP_NAME_MAX * 2 + 60], nm[DSNAP_NAME_MAX * 2 + 4];
        win_menu_text(l[k].name, nm, DSNAP_NAME_MAX * 2 + 4);
        _snwprintf(t, DSNAP_NAME_MAX * 2 + 59, L"%ls%ls", nm, l[k].state ? L"" : L"   (taken powered off: disks only)");
        t[DSNAP_NAME_MAX * 2 + 59] = 0;
        AppendMenuW(m, MF_STRING | (l[k].state ? 0 : MF_GRAYED), (UINT_PTR)(k + 1), t);
    }
    POINT p = { 8, 8 };
    ClientToScreen(h, &p);
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN, p.x, p.y, 0, h, NULL);
    DestroyMenu(m);
    if (id < 1 || id > n || !l[id - 1].state) return;
    const DsListed *s = &l[id - 1];
    wchar_t head[DSNAP_NAME_MAX * 2 + 40], nm[DSNAP_NAME_MAX * 2 + 4];
    win_menu_text(s->name, nm, DSNAP_NAME_MAX * 2 + 4);
    _snwprintf(head, DSNAP_NAME_MAX * 2 + 39, L"Load the snapshot \"%ls\"?", nm);
    head[DSNAP_NAME_MAX * 2 + 39] = 0;
    if (!vmwin_ask(h, head, L"The machine and its disks go back to the moment the snapshot was taken; what it is "
                            L"doing now, and what was written to its disks since, are lost.", L"&Load"))
        return;
    char ref[24], shown[DSNAP_NAME_MAX * 2 + 8];
    snprintf(ref, sizeof ref, "#%d", s->id);
    TermFilter tf;   /* the note goes to stderr too: snapshots.cfg's name is untrusted text (SEC-010) */
    memset(&tf, 0, sizeof tf);
    size_t k = 0;
    uint8_t ob[TF_SEQ_MAX + 2];
    for (const char *c = s->name; *c; c++) {
        size_t m = term_filter(&tf, (uint8_t)*c, ob);
        if (k + m >= sizeof shown) break;
        memcpy(shown + k, ob, m);
        k += m;
    }
    shown[k] = 0;
    win_snap_do_load(h, ref, shown);
}
/* Devices > Attach disk... (0.6): a raw image from the VM's folder (or
 * -snapdir), as the control port's `disk attach` takes it (control.c) */
static void win_disk_attach(HWND h)
{
    wchar_t file[MAX_PATH * 2] = L"", dir[MAX_PATH * 2];
    char d8[MAX_PATH * 2], f8[MAX_PATH * 2];
    if (cfg_file) sandbox_parent(cfg_file, f8, sizeof f8); else snprintf(f8, sizeof f8, "%s", g_snapdir);
    if (!GetFullPathNameA(f8, sizeof d8, d8, NULL) || !MultiByteToWideChar(CP_UTF8, 0, d8, -1, dir, MAX_PATH * 2)) return;
    OPENFILENAMEW of;
    memset(&of, 0, sizeof of);
    of.lStructSize = sizeof of;
    of.hwndOwner = h;
    of.lpstrFilter = L"Raw disk images (*.img, *.raw)\0*.img;*.raw\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH * 2;
    of.lpstrInitialDir = dir;
    of.lpstrTitle = cfg_file ? L"Attach a disk (a raw image in the VM's folder)" : L"Attach a disk (a raw image in the -snapdir folder)";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&of)) { win_filedlg_failed(h); return; }
    wchar_t *base = file + of.nFileOffset, chosen[MAX_PATH * 2];
    size_t dl = (size_t)(base - file);
    wcsncpy(chosen, file, dl);
    chosen[dl] = 0;
    while (dl && (chosen[dl - 1] == L'\\' || chosen[dl - 1] == L'/')) chosen[--dl] = 0;
    size_t sl = wcslen(dir);
    while (sl && (dir[sl - 1] == L'\\' || dir[sl - 1] == L'/')) dir[--sl] = 0;
    char name[MAX_PATH * 3], msg[1600];
    int ok = 0;
    if (_wcsicmp(chosen, dir)) snprintf(msg, sizeof msg, "Disks are attached only from %s:\n%s\n(copy or move the image there first)",
                                        cfg_file ? "the VM's folder" : "vslop's snapshot folder (-snapdir)", d8);
    else if (!WideCharToMultiByte(CP_UTF8, 0, base, -1, name, sizeof name, NULL, NULL)) return;
    else ok = ctl_disk_attach(name, msg, sizeof msg);
    if (ok) { win_note("%s", msg); return; }
    wchar_t wm[1600];
    MultiByteToWideChar(CP_UTF8, 0, msg, -1, wm, 1600);
    vmw.msgbox(h, wm, L"vslop: attach disk", MB_OK | MB_ICONWARNING);
}
/* Devices > Detach disk > one: asked first, then ctl_disk_detach() */
static void win_disk_detach(HWND h, int port)
{
    const char *f = NULL;
    LOCK();
    f = drive_file_at(HD_BUS_AHCI, port);
    char name[300];
    snprintf(name, sizeof name, "%s", f ? f : "?");
    UNLOCK();
    const char *b = name;
    for (const char *p = name; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    wchar_t wn[300], head[400];
    if (!MultiByteToWideChar(CP_UTF8, 0, b, -1, wn, 300)) wn[0] = 0;
    _snwprintf(head, 399, L"Detach %ls from the running machine?", wn);
    head[399] = 0;
    if (!vmwin_ask(h, head, L"The guest loses the disk at once, as if it were unplugged. Stop using it in the guest "
                            L"first (unmount it, or Safely Remove it in Windows).\n\nWith a VM folder, vm.cfg no "
                            L"longer names it either.", L"&Detach"))
        return;
    char msg[1600];
    if (ctl_disk_detach(port, msg, sizeof msg)) { win_note("%s", msg); return; }
    wchar_t wm[1600];
    MultiByteToWideChar(CP_UTF8, 0, msg, -1, wm, 1600);
    vmw.msgbox(h, wm, L"vslop: detach disk", MB_OK | MB_ICONWARNING);
}
static void win_snap_load(HWND h)
{
    if (cfg_file && drive_writable(0)) { win_snap_load_live(h); return; }
    wchar_t file[MAX_PATH * 2] = L"", dir[MAX_PATH * 2];
    char d8[MAX_PATH * 2];
    if (!GetFullPathNameA(g_snapdir, sizeof d8, d8, NULL) || !MultiByteToWideChar(CP_UTF8, 0, d8, -1, dir, MAX_PATH * 2)) return;
    OPENFILENAMEW of;
    memset(&of, 0, sizeof of);
    of.lStructSize = sizeof of;
    of.hwndOwner = h;
    of.lpstrFilter = L"vslop snapshots (*.snap)\0*.snap\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH * 2;
    of.lpstrInitialDir = dir;
    of.lpstrTitle = L"Load a snapshot (from the -snapdir folder)";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&of)) { win_filedlg_failed(h); return; }
    /* snapshots load from -snapdir only (control.c, a bare name): the same folder? */
    wchar_t *base = file + of.nFileOffset;
    wchar_t chosen[MAX_PATH * 2];
    size_t dl = (size_t)(base - file);
    wcsncpy(chosen, file, dl);
    chosen[dl] = 0;
    while (dl && (chosen[dl - 1] == L'\\' || chosen[dl - 1] == L'/')) chosen[--dl] = 0;
    size_t sl = wcslen(dir);
    while (sl && (dir[sl - 1] == L'\\' || dir[sl - 1] == L'/')) dir[--sl] = 0;
    if (_wcsicmp(chosen, dir)) {
        wchar_t m[MAX_PATH * 5];
        _snwprintf(m, MAX_PATH * 5 - 1, L"Snapshots load only from vslop's snapshot folder (-snapdir):\n%ls", dir);
        m[MAX_PATH * 5 - 1] = 0;
        vmw.msgbox(h, m, L"vslop: snapshot", MB_OK | MB_ICONWARNING);
        return;
    }
    wchar_t head[MAX_PATH + 40];
    _snwprintf(head, MAX_PATH + 39, L"Load the snapshot %ls?", base);
    head[MAX_PATH + 39] = 0;
    if (!vmwin_ask(h, head, L"The machine goes back to the moment it was saved; what it is doing now is lost.\n\n"
                            L"A snapshot file in this folder holds no disk contents (only a VM started from its "
                            L"folder with a disk keeps its disks in its snapshots): load one only while the disks "
                            L"are as they were when it was saved, or the guest's file systems may be damaged.", L"&Load"))
        return;
    char name[MAX_PATH * 3];
    if (!WideCharToMultiByte(CP_UTF8, 0, base, -1, name, sizeof name, NULL, NULL)) return;
    win_snap_do_load(h, name, name);
}
static void win_send_files(HWND h)
{
    static wchar_t files[32768];
    files[0] = 0;
    OPENFILENAMEW of;
    memset(&of, 0, sizeof of);
    of.lStructSize = sizeof of;
    of.hwndOwner = h;
    of.lpstrFilter = L"All files\0*.*\0";
    of.lpstrFile = files;
    of.nMaxFile = sizeof files / sizeof files[0];
    of.lpstrTitle = L"Send files to the guest (they arrive in Downloads\\vslop there)";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY | OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    if (!GetOpenFileNameW(&of)) { win_filedlg_failed(h); return; }
    /* one file: its full path; several: the folder, then each name */
    const wchar_t *dir = files, *f = files + wcslen(files) + 1;
    unsigned sent = 0;
    char err[256] = "";
    do {
        wchar_t p[MAX_PATH * 4];
        if (*f) _snwprintf(p, MAX_PATH * 4 - 1, L"%ls\\%ls", dir, f);
        else _snwprintf(p, MAX_PATH * 4 - 1, L"%ls", dir);
        p[MAX_PATH * 4 - 1] = 0;
        char u[AGENT_PATH_MAX];
        if (WideCharToMultiByte(CP_UTF8, 0, p, -1, u, (int)sizeof u, NULL, NULL) && agent_send_path(u, err, sizeof err)) sent++;
        if (*f) f += wcslen(f) + 1;
    } while (*f);
    if (sent) win_note("%u file(s) going to the guest (Downloads\\vslop there)", sent);
    if (err[0]) {
        wchar_t m[300];
        MultiByteToWideChar(CP_UTF8, 0, err, -1, m, 300);
        vmw.msgbox(h, m, L"vslop: files to the guest", MB_OK | MB_ICONINFORMATION);
    }
}
/* View > Save a screenshot / Start recording: into the capture folder
 * (host_record.h: -capture-dir, else the VM's folder\screenshots with
 * -config, else Pictures\vslop); new files only, owner-only. */
static void win_screenshot(HWND h)
{
    char msg[1200];
    if (host_screenshot(NULL, msg, sizeof msg)) win_note("screenshot saved: %s", msg);
    else win_note("screenshot NOT saved: %s", msg);
    (void)h;
}
static void win_record(HWND h)
{
    char msg[1200];
    int ok = host_record_toggle(msg, sizeof msg);
    win_note("%s%s", ok ? "" : "recording: ", msg);
    (void)h;
}
static void win_open_url(HWND h)
{
    /* the process sandbox refuses child processes: if the browser does
     * not start, the link goes to the clipboard */
    if ((INT_PTR)ShellExecuteW(h, L"open", L"" UI_PROJECT_URL, NULL, NULL, SW_SHOWNORMAL) > 32) return;
    static const wchar_t url[] = L"" UI_PROJECT_URL;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof url);
    if (g) {
        memcpy(GlobalLock(g), url, sizeof url);
        GlobalUnlock(g);
        if (OpenClipboard(h)) { EmptyClipboard(); if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g); CloseClipboard(); }
        else GlobalFree(g);
    }
    vmw.msgbox(h, L"vslop could not start the web browser (the sandbox refuses new processes). The address is on "
                  L"the clipboard:\n\n" UI_PROJECT_URL, L"vslop", MB_OK | MB_ICONINFORMATION);
}
static void win_fit_again(HWND h)   /* View > Fit: follow the guest's mode again */
{
    if (vmw.fullscreen) vmwin_fullscreen(h, 0);
    win_user_sized = 0;
    KillTimer(h, WIN_TIMER_ASK);
    if (IsZoomed(h)) { win_fitting++; ShowWindow(h, SW_RESTORE); win_fitting--; }
    fb_w = fb_h = -1;
    win_fit(h);
}
static void win_cmd(HWND h, int cmd)
{
    if (win_snap_refuse(cmd)) { win_title(h); return; }
    if (cmd >= VMC_DISK_DETACH0 && cmd <= VMC_DISK_DETACH_LAST) { win_disk_detach(h, cmd - VMC_DISK_DETACH0); win_title(h); return; }
    switch (cmd) {
    case VMC_PAUSE: win_pause(h, !ctl_paused); break;
    case VMC_RESET:
        if (ctl_paused) ctl_pause_set(0, NULL);   /* a reset runs: the machine starts again */
        InterlockedExchange(&g_reset, 1);
        kick();
        ctl_park_wake();   /* crashed: CPU 0 leaves its stopping point for the reset */
        fprintf(stderr, "vslop: reset from the window\n");
        break;
    case VMC_POWER_BUTTON: closewin_shutdown(h); break;   /* as the close dialog's Shut down: the title says so */
    case VMC_POWEROFF: closewin_do(h, CLOSE_POWEROFF); break;
    case VMC_SNAP_SAVE: win_snap_save(h); break;
    case VMC_SAVESTATE: win_savestate(h); break;
    case VMC_SNAP_LOAD: win_snap_load(h); break;
    case VMC_CAD: win_send_cad(); break;
    case VMC_PASTE: paste_start(h); break;
    case VMC_KBD_US: kbd_layout_set(h, 0); break;
    case VMC_KBD_FI: kbd_layout_set(h, 1); break;
    case VMC_KBD_TOGGLE: kbd_layout_set(h, !g_kbd_fi); win_note("typing layout: %s", g_kbd_fi ? "Finnish/Swedish" : "US"); break;
    case VMC_RELEASE_MOUSE: mouse_grab(h, 0); break;
    case VMC_SEND_WIN: win_key_event(0x5B, 1, 1); win_key_event(0x5B, 1, 0); break;   /* Host+W */
    case VMC_CD_TOOLS: case VMC_CD_EJECT: {   /* the CD drive's disc (control.c) */
        char msg[1500];
        if (cmd == VMC_CD_TOOLS) ctl_cdrom_insert(1, NULL, msg, sizeof msg);
        else ctl_cdrom_eject(msg, sizeof msg);
        win_note("%s", msg);
        break; }
    case VMC_DISK_ATTACH: win_disk_attach(h); break;
    case VMC_RECEIVED: if (g_vser) agent_open_folder(h); break;
    case VMC_SEND_FILES: if (g_vser) win_send_files(h); break;
    case VMC_FIT: win_fit_again(h); break;
    case VMC_SCREENSHOT: win_screenshot(h); break;
    case VMC_RECORD: win_record(h); break;
    case VMC_WEBSITE: win_open_url(h); break;
    }
    win_title(h);
}
static void win_state(VmwState *s)
{
    s->paused = ctl_paused != 0;
    s->crashed = vm_crashed != 0;
    s->agent = g_vser != 0;
    s->kbd_fi = g_kbd_fi;
    s->mouse_cap = mouse_cap;
    s->snapshot = !win_snap_busy;
    s->savestate = cfg_file && drive_writable(0) && !win_snap_busy;
    s->recording = host_record_active();
    s->usb = g_usb;
    s->cdrom = ctl_cdrom_drive(0) != NULL;
    LOCK();
    s->disk_attach = ahci.pci != NULL;
    for (int p = 0; p < AHCI_PORTS && s->ndisk < 6; p++) {   /* the extra disks Detach disk offers */
        const char *f = drive_file_at(HD_BUS_AHCI, p);
        Disk *d = ahci_port_disk(p);
        if (!f || !d || d->vdi || d == &cd || d == &tools_cd) continue;
        const char *b = f;
        for (const char *q = f; *q; q++) if (*q == '/' || *q == '\\') b = q + 1;
        s->disk_port[s->ndisk] = p;
        snprintf(s->disk_name[s->ndisk++], sizeof s->disk_name[0], "%s", b);
    }
    UNLOCK();
}
/* Devices > USB devices (vmwin_usb_win.h): usbipd-win's server on this computer */
static int win_usb_here(const char *busid) { return usb_pass_has(busid, 0x7F000001u, USBIP_PORT); }
static int win_usb_plug(int attach, const char *busid, char *msg, size_t n)
{
    return attach ? usb_pass_attach(busid, 0x7F000001u, USBIP_PORT, msg, n) : usb_pass_detach(busid, msg, n);
}
static void win_usb_note(HWND h, const char *m) { win_note("%s", m); win_title(h); }
static wchar_t win_about_text[900];
static void win_guest_key(int sc, int ext, int down) { win_key_event((uint8_t)sc, ext, down); }
static const VmwOps vmw_ops = { win_cmd, win_state, win_about_text, win_usb_here, win_usb_plug, win_usb_note,
                                win_guest_key };
static void win_about_init(void)
{
    _snwprintf(win_about_text, 899,
               L"Version %hs\nBuilt %hs, Windows Hypervisor Platform\nFeatures:%hs\n\n"
               L"Licence: GPL-3.0-or-later. "
               L"No warranty.\n\n"
               L"VirtualSlop is developed by AI: its code, tests and documents are written by AI agents "
               L"(Claude), directed and tested by the project's owner.",
               VSLOP_VERSION, VSLOP_BUILD_DATE,
#ifdef VSLOP_TPM
               " tpm"
#else
               " (none)"
#endif
               );
    win_about_text[899] = 0;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    LRESULT cr;
    if (m == WIN_MSG_SNAP_DONE) { win_snap_done(h, (WinSnapJob *)l); return 0; }
    if (win_snap_busy && (m == WM_CLOSE || (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_CLOSE))) {
        win_note("a snapshot is being saved or loaded: close the window when it is done");   /* not mid-file */
        win_title(h);
        return 0;
    }
    if (closewin_msg(h, m, w, l, &cr)) return cr;   /* the X (SC_CLOSE), the notification-area icon */
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP) && altgr_fake_ctrl(h, m, w, l)) {
        if (keys_dbg()) fprintf(stderr, "keys: %s left Ctrl made up by AltGr - not passed on\n",
                                m == WM_KEYDOWN || m == WM_SYSKEYDOWN ? "down" : "up  ");
        return 0;
    }
    /* the host key (Right Ctrl) and its chords, the menu bar's commands (vmwin_win.h) */
    if (vmwin_msg(h, m, w, l, &cr)) return cr;
    if (m == WM_CLIPBOARDUPDATE) { if (win_focused(h)) agent_clip_out(h); return 0; }
    if (m == WM_DROPFILES) { agent_drop(h, (HDROP)w); return 0; }
    if (m == WM_SETFOCUS) agent_clip_out(h);   /* then on to the usual handling */
    if (m == WM_KILLFOCUS) agent_unfocus_tick = GetTickCount();
    if (keys_dbg() && (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP)) {
        char st[256] = "";
        int usb = input_kbd_active();
        if (g_usb) xhci_dev_state(&usb_kbd.u, st, sizeof st);
        const uint8_t *c = usb_kbd.cur;   /* keys the USB keyboard reports held: modifiers, then up to six */
        fprintf(stderr, "keys: %s vk %02X scan %02X%s -> %s | held %02X: %02X %02X %02X %02X %02X %02X | %s\n",
                m == WM_KEYDOWN || m == WM_SYSKEYDOWN ? "down" : "up  ", (unsigned)w, (unsigned)((l >> 16) & 0xFF), (l >> 24) & 1 ? " E0" : "", usb ? input_kbd_where() : "PS/2",
                c[0], c[2], c[3], c[4], c[5], c[6], c[7], st);
    }
    /* -usb: keys go to the USB keyboard while the guest reads it, as make and
     * break scan codes (every key: the window's own are the host key's) */
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP) && input_kbd_active()) {
        input_kbd_scan((uint8_t)((l >> 16) & 0xFF), (int)((l >> 24) & 1), m == WM_KEYDOWN || m == WM_SYSKEYDOWN);
        return 0;
    }
    if ((m == WM_CHAR || m == WM_SYSCHAR) && input_kbd_active()) return 0;
    if (win_pause_click(h, m, l)) return 0;
    if (input_tablet_active()) {
        /* the tablet wins: a capture made earlier (a click before the guest's
         * USB driver ran) would send the pointer to the PS/2 mouse instead */
        if (mouse_cap) mouse_grab(h, 0);
        switch (m) {
        case WM_LBUTTONDOWN: tab_btn |= 1; SetCapture(h); tablet_send(h, l, 0); return 0;
        case WM_RBUTTONDOWN: tab_btn |= 2; SetCapture(h); tablet_send(h, l, 0); return 0;
        case WM_MBUTTONDOWN: tab_btn |= 4; SetCapture(h); tablet_send(h, l, 0); return 0;
        case WM_LBUTTONUP: tab_btn &= ~1; if (!tab_btn) ReleaseCapture(); tablet_send(h, l, 0); return 0;
        case WM_RBUTTONUP: tab_btn &= ~2; if (!tab_btn) ReleaseCapture(); tablet_send(h, l, 0); return 0;
        case WM_MBUTTONUP: tab_btn &= ~4; if (!tab_btn) ReleaseCapture(); tablet_send(h, l, 0); return 0;
        case WM_MOUSEMOVE: tablet_send(h, l, 0); return 0;
        case WM_MOUSELEAVE: tab_tracking = 0; vgpu_host_pointer(0, 0, 0); return 0;
        case WM_MOUSEWHEEL: {
            POINT p = { (short)LOWORD(l), (short)HIWORD(l) };   /* screen coordinates here */
            ScreenToClient(h, &p);
            tablet_send(h, MAKELPARAM(p.x, p.y), GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA);
            return 0; }
        }
    }
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        uint64_t t0 = host_ns();
        render(dc);
        vmwin_paint(dc);   /* full screen: how to leave, for a few seconds */
        if (debug_on("frame", &frame_seen, &frame_on)) frame_note(t0, host_ns());
        EndPaint(h, &ps);
        return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR:
        /* While the guest reads the USB tablet it draws its own pointer
         * where the host's is (absolute positions, no grab): hide the
         * host's over the screen, so there are not two (owner,
         * 2026-12-17). Without the tablet (firmware, text mode, the PS/2
         * mouse before a click grabs it) the host's stays. */
        if (LOWORD(l) == HTCLIENT && input_tablet_active()) { SetCursor(NULL); return TRUE; }
        break;
    case WM_SIZE:
        InvalidateRect(h, NULL, FALSE);
        if (!win_fitting && !vmw.resizing && w != SIZE_MINIMIZED) {   /* (not the menu bar showing or hiding) */   /* the user's resize (or maximize, restore) */
            win_user_sized = 1;
            SetTimer(h, WIN_TIMER_ASK, 300, NULL);   /* asks once the size has stayed put for 300 ms */
        }
        return 0;
    case WM_TIMER: {   /* the repaints come from timer_thread() */
        if (w == WIN_TIMER_ASK) { KillTimer(h, WIN_TIMER_ASK); win_ask_guest(h); return 0; }
        {   /* a snapshot saved or loaded (this window's, or the control port's): the bar moves */
            static int last_op, last_pct;
            int pct = 0, op = snap_progress(&pct);
            if (op != last_op || pct != last_pct) { last_op = op; last_pct = pct; InvalidateRect(h, NULL, FALSE); }
        }
        win_fit(h);
        win_title(h);
        agent_tick(h);
        static int n;
        if (!(n++ % 30)) {   /* about once a second: the refresh rate of the monitor the window is on */
            MONITORINFOEXW mi;
            DEVMODEW dm;
            memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
            memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
            if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi) &&
                EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmDisplayFrequency >= 24 && dm.dmDisplayFrequency <= 1000)
                g_refresh_hz = (LONG)dm.dmDisplayFrequency;   /* 0 or 1: "the hardware's default" - keep 60 */
        }
        return 0; }
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        /* every key goes to the guest as its own make code (F11, F12, Alt+F4
         * too: the window's close button asks what to do, close_win.h; the
         * host key never gets here, vmwin_win.h), with the BIOS key word for
         * INT 09h attached; WM_CHAR is not used */
        update_shift();
        uint8_t sc = (uint8_t)((l >> 16) & 0xFF);
        uint16_t key = 0;
        uint8_t f = rd8(0x417);
        if (w >= VK_F1 && w <= VK_F10) {
            int add = (f & 8) ? 0x2D : (f & 4) ? 0x23 : (f & 3) ? 0x19 : 0;
            key = (uint16_t)((sc + add) << 8);
        } else if (w == VK_F11) key = 0x8500;
        else if (w == VK_F12) key = 0x8600;
        else switch (w) {
            case VK_UP: key = 0x4800; break;    case VK_DOWN: key = 0x5000; break;
            case VK_LEFT: key = 0x4B00; break;  case VK_RIGHT: key = 0x4D00; break;
            case VK_HOME: key = 0x4700; break;  case VK_END: key = 0x4F00; break;
            case VK_PRIOR: key = 0x4900; break; case VK_NEXT: key = 0x5100; break;
            case VK_INSERT: key = 0x5200; break; case VK_DELETE: key = 0x5300; break;
        }
        if (!key) {
            if ((f & 8) && ((w >= 'A' && w <= 'Z') || (w >= '0' && w <= '9'))) key = (uint16_t)(sc << 8);   /* Alt+key */
            else {
                BYTE ks[256];
                WORD ch = 0;
                GetKeyboardState(ks);
                if (ToAscii((UINT)w, sc, ks, &ch, 0) == 1 && (ch & 0xFF) < 128) key = (uint16_t)((sc << 8) | (ch & 0xFF));
            }
        }
        kbd_raw(sc, (int)((l >> 24) & 1), 1, key);
        return 0; }
    case WM_KEYUP: case WM_SYSKEYUP:
        /* a key that went down to the USB keyboard comes up there too, or it
         * would stay held in its report (six such keys and no key gets in);
         * the guest's USB driver may stop reading for a moment between the
         * two, which sends this key-up here, to PS/2. A key not held: no-op. */
        input_kbd_release((uint8_t)((l >> 16) & 0xFF), (int)((l >> 24) & 1));
        update_shift();
        kbd_raw((uint8_t)((l >> 16) & 0xFF), (int)((l >> 24) & 1), 0, 0);
        return 0;
    case WM_SYSCHAR: return 0;
    case WM_CHAR: return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        if (!mouse_cap && !input_tablet_present()) { mouse_grab(h, 1); return 0; }   /* -usb, -virtio-input: the tablet, no capture */
        InterlockedOr(&m_btn, m == WM_LBUTTONDOWN ? 1 : m == WM_RBUTTONDOWN ? 2 : 4);
        return 0;
    case WM_LBUTTONUP: InterlockedAnd(&m_btn, ~1L); return 0;
    case WM_RBUTTONUP: InterlockedAnd(&m_btn, ~2L); return 0;
    case WM_MBUTTONUP: InterlockedAnd(&m_btn, ~4L); return 0;
    case WM_MOUSEMOVE:
        if (mouse_cap) {
            int x = (short)LOWORD(l), y = (short)HIWORD(l);
            int dx = x - cap_cx, dy = y - cap_cy;
            if (dx || dy) {
                InterlockedExchangeAdd(&acc_dx, dx); InterlockedExchangeAdd(&acc_dy, dy);
                POINT p = { cap_cx, cap_cy };
                ClientToScreen(h, &p);
                SetCursorPos(p.x, p.y);
            }
        }
        return 0;
    case WM_KILLFOCUS: mouse_grab(h, 0); return 0;
    case WM_POWERBROADCAST:   /* the host woke: the guest's clock is behind */
        if (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND) agent_host_woke();
        break;
    case WM_DESTROY:
        InterlockedExchange(&g_quit, 1);
        kick();
        ctl_park_wake();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

/* The close dialog's hooks (close_win.h) */
static void close_hiding(HWND h)
{
    mouse_grab(h, 0);
    if (tab_btn) { tab_btn = 0; ReleaseCapture(); }
    ATOM_XCHG(&m_btn, 0);
}
static int close_can_view(void) { return att.on; }
static int close_can_save(void) { return cfg_file && drive_writable(0) && !vm_crashed; }
static const CloseOps close_ops = { pm_power_button, close_hiding, close_can_view, close_can_save, win_savestate };

/* ------------------------------------------------------------ headless
 * -display none, and -service: no window. COM1 stays on this console when
 * there is one (as with -kernel); Ctrl-C presses the guest's power button
 * (a second Ctrl-C switches it off), closing the console switches it off.
 * -attach shows the screen in a viewer. */
static DWORD WINAPI serial_thread(LPVOID p);
static void com1_discard(uint8_t c) { (void)c; }
static BOOL WINAPI headless_ctrl(DWORD ev)
{
    static LONG presses;
    if ((ev == CTRL_C_EVENT || ev == CTRL_BREAK_EVENT) && !InterlockedExchange(&presses, 1)) {
        fprintf(stderr, "\nvslop: power button pressed (Ctrl-C again: switch off now)\n");
        pm_shutdown(0);
        return TRUE;
    }
    InterlockedExchange(&g_poweroff, 1);
    InterlockedExchange(&g_quit, 1);
    kick();
    ctl_park_wake();
    if (ev == CTRL_C_EVENT || ev == CTRL_BREAK_EVENT) return TRUE;
    Sleep(3000);   /* closing, logging off: the vCPU thread saves and exits meanwhile */
    return TRUE;
}
static void headless_run(int bios)
{
    if (svc.on && !stcp.on) com1_tx = com1_discard;   /* no console: nothing to show COM1 on */
    att_start();
    machine_reset();
    vcpu0_th = CreateThread(NULL, 0, vcpu_thread, NULL, 0, NULL);
    CreateThread(NULL, 0, timer_thread, NULL, 0, NULL);
    svc_report(SERVICE_RUNNING, 0, 0);
    if (!svc.on) {
        SetConsoleCtrlHandler(headless_ctrl, TRUE);
        DWORD mode;
        if (g_serial && !stcp.on && GetConsoleMode(con_in, &mode)) CreateThread(NULL, 0, serial_thread, NULL, 0, NULL);
    }
    (void)bios;
    while (!g_quit) Sleep(50);
    Sleep(2000);   /* the vCPU thread ends the process when the guest switched off; else: */
    machine_save_state();
    vslop_exit(0);
}

/* ------------------------------------------------------------------ main */
/* vslop.exe's own folder, UTF-8 (the manifest's process code page), or NULL */
static const char *exe_dir(void)
{
    static char p[MAX_PATH * 3 + 32];
    DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH * 3);
    if (!n || n >= MAX_PATH * 3) return NULL;
    char *s = strrchr(p, '\\');
    if (!s) return NULL;
    *s = 0;
    return p;
}
/* -guest-tools without FILE: vslop-tools.iso in vslop.exe's own folder. */
static const char *guest_tools_default(void)
{
    static char p[MAX_PATH * 3 + 32];
    const char *d = exe_dir();
    if (!d) return "vslop-tools.iso";
    snprintf(p, sizeof p, "%s\\vslop-tools.iso", d);
    return p;
}

/* The options only this build has (core/options.h has the shared ones). */
static int win_create(const char *path, const char *size)
{
    /* A sparse file: it takes host disk space only as the guest
     * writes. Without it NTFS reserves the whole size at once, and
     * SetEndOfFile failed - unchecked - on a drive with less free
     * space, leaving a 0-byte image (owner, 2026-12-16). A drive
     * without sparse files (exFAT, FAT32: most USB disks) writes the
     * whole size out instead - minutes for 30 GB (owner, 2026-12-25):
     * NAME.vdi makes a growing VDI there, a few hundred KB at once. */
    long long mb = _atoi64(size);
    if (mb <= 0) die("-create: size in MB must be a positive number, not \"%s\"", size);
    if (vdi_is_name(path)) {
        char err[600];
        if (!vdi_create_blank(path, mb, err, sizeof err)) die("-create: %s", err);
        printf("created %s (%lld MB, a growing VDI image: it uses host disk space only as the guest writes)\n", path, mb);
        return 0;
    }
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) die("cannot create %s (error %lu; does it exist already?)", path, GetLastError());
    DWORD ret = 0;
    int sparse = DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL) != 0;
    if (!sparse) {   /* said before the long write, not only after it */
        printf("%s: this drive has no sparse files: all %lld MB are written now, which can take minutes "
               "(a growing image instead: vslop -create NAME.vdi %lld)\n", path, mb, mb);
        fflush(stdout);
    }
    LARGE_INTEGER sz; sz.QuadPart = (LONGLONG)mb * 1024 * 1024;
    if (!SetFilePointerEx(h, sz, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        DeleteFileA(path);
        die("cannot make %s %lld MB (error %lu%s)", path, mb, e,
            e == ERROR_DISK_FULL ? ": not enough free space on the drive" : "");
    }
    CloseHandle(h);
    printf("created %s (%lld MB%s)\n", path, mb,
           sparse ? ", sparse: it uses host disk space only as the guest writes"
                  : ", not sparse: it takes its whole size on the drive");
    return 0;
}

static int win_option(int argc, char **argv, int *i, int *rc)
{
    const char *a = argv[*i];
    if (!strcmp(a, "-create") && *i + 2 < argc) { *rc = win_create(argv[*i + 1], argv[*i + 2]); return 1; }
    if (!strcmp(a, "-gditext")) { g_gditext = 1; return 1; }
    if (*i + 1 >= argc) return 0;   /* the rest take a value */
    const char *v = argv[*i + 1];
    if (!strcmp(a, "-display")) {
        if (!strcmp(v, "none")) g_headless = 1; else if (!strcmp(v, "window")) g_headless = 0;
        else die("-display: window or none");
    }
    else if (!strcmp(a, "-close")) {
        if ((g_close = close_parse(v)) < 0) die("-close: ask, background, shutdown or poweroff");
    }
    else if (!strcmp(a, "-menu")) {
        if ((g_menu = ui_menu_parse(v)) < 0) die("-menu: auto or always");
    }
    else if (!strcmp(a, "-host-key")) {
        if (ui_hostkey_set(v) < 0) die("-host-key %s: one of %s", v, ui_hostkey_choices());
        if (ui_hostkey_warning()) fprintf(stderr, "vslop: warning: host key %s\n", ui_hostkey_warning());
    }
    else if (!strcmp(a, "-attach")) {
        if (!att_parse_name(v)) die("-attach NAME: 1 to %d of letters, digits, - _ . (not starting with .)", ATT_NAME_MAX);
    }
    else if (!strcmp(a, "-attach-owner")) att.owner = v;
    else if (!strcmp(a, "-service") || !strcmp(a, "-service-timeout")) { }   /* svc_dispatch() */
    else if (!strcmp(a, "-accel")) {
        if (strcmp(v, "whp") && strcmp(v, "hyperv") && strcmp(v, "auto"))
            die("-accel %s is not available in the Windows build (only whp)", v);
    }
    else return 0;
    ++*i;   /* past the value */
    return 1;
}

static const OptDef *const win_tables[] = { opts_machine, opts_ctl, NULL };
/* the Linux terminal build's own options (vslop_kvm.c kvm_option()) */
static const char *const win_other_opts[] = { "-keys", "-expect", "-waitfor", "-failon", "-timeout", "-settle",
                                              "-screenshot", "-batch", "-trace", "-iotrace", NULL };
static const OptPlat win_plat = {
    .other_opts = win_other_opts,
    .other_name = "vslop's Linux build (the terminal one)",
    .version = "vslop " VSLOP_VERSION " (Windows Hypervisor Platform)",
    .built = VSLOP_BUILD_DATE,
#ifdef VSLOP_TPM
    .features = " tpm",   /* -version's "features:" line */
#endif
    .head = "vslop " VSLOP_VERSION " - minimal PC virtual machine (Windows Hypervisor Platform)\n\n"
            "  vslop [-m MB] [-hda disk.img] [-fda floppy.img] [-cdrom disc.iso] [-boot cda] [-nofast]\n"
            "  vslop -kernel bzImage [-initrd FILE] [-append \"CMDLINE\"] [-m MB]\n",
    .help = "  -accel    hypervisor to use: whp (the only one on Windows; kvm on Linux)\n"
            "  -display none  no window (headless): the control port, -serial tcp: and -attach still\n"
            "            work; Ctrl-C presses the guest's power button, a second one switches it off\n"
            "  -close C  what the window's close button (X) does: ask (default: a dialog),\n"
            "            background (the window closes, the VM keeps running; its notification-area\n"
            "            icon shows it again), shutdown (the guest's power button), poweroff (at once)\n"
            "  -menu M   the window's menu bar: auto (default: hidden; Right Ctrl pressed and let go\n"
            "            alone shows it) or always\n"
            "  -host-key K  the window's host key instead of Right Ctrl: rctrl, win (the Windows\n"
            "            key), ralt+rshift (both held), ralt, menu (the context-menu key),\n"
            "            scrolllock, rshift (not advised: capitals run shortcuts), lctrl or lalt\n"
            "  -attach NAME  let a viewer (vslop-manager's Open screen) show this VM's screen and\n"
            "            type into it, while it runs; only the VM's owner and administrators may\n"
            "            (-attach-owner SID: whose VM it is, default the user vslop runs as)\n"
            "  -service NAME  run as the Windows service vslop-manager installed (implies\n"
            "            -display none; stopping it presses the power button and waits\n"
            "            -service-timeout SEC, default 120, before switching the VM off)\n"
            "  -gditext  text mode (and mode 13h) drawn by Windows with the Consolas font, the\n"
            "            old way, instead of vslop's built-in VGA font (the same on every platform)\n",
    .tail = "  Window: menus Machine, Input, Devices, View, Help; the host key (-host-key; Right Ctrl) + R reset\n"
            "  (asks), P pause, Del Ctrl+Alt+Del, V types the clipboard, F full screen, Home the menu;\n"
            "  the host key alone releases the mouse; every other key (F11, F12, Alt) is the guest's\n",
    .tables = win_tables,
    .option = win_option,
    .guest_tools_default = guest_tools_default,
    .exe_dir = exe_dir,
};

/* -kernel mode: guest serial output -> this console */
static void serial_tx(uint8_t c)
{
    static TermFilter tf;   /* what the guest may send to this console (SEC-010) */
    uint8_t ob[TF_SEQ_MAX + 2];
    DWORD k = (DWORD)term_filter(&tf, c, ob), n;
    if (k) WriteFile(con_out, ob, k, &n, NULL);
}
/* -kernel mode: this console's keys -> guest serial input. Runs on the main
 * thread in place of the window's message loop. */
static void serial_console(void)
{
    if (stcp.on) for (;;) Sleep(1000);   /* -serial tcp: COM1 is the socket's; Ctrl-C ends vslop */
    if (GetConsoleMode(con_out, &con_out_mode)) {
        con_out_saved = 1;   /* let the guest's terminal escape sequences work */
        SetConsoleMode(con_out, con_out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    if (GetConsoleMode(con_in, &con_in_mode)) {
        con_in_saved = 1;    /* raw keys, arrows as escape sequences, Ctrl-C to the guest */
        SetConsoleMode(con_in, ENABLE_VIRTUAL_TERMINAL_INPUT);
    }
    for (;;) {
        uint8_t b[64];
        DWORD n = 0;
        if (!ReadFile(con_in, b, sizeof b, &n, NULL) || !n) break;  /* input closed or redirected and used up */
        for (DWORD i = 0; i < n; i++) {
            if (b[i] == 0x1D) { console_restore(); machine_save_state(); vslop_exit(0); }  /* Ctrl-] */
            com1_push(b[i]);
        }
    }
    for (;;) Sleep(1000);   /* no input to give; the guest runs until it halts */
}
/* -bios: the serial console as well as the window (UEFI firmware draws on the
 * framebuffer and also writes to COM1) */
static DWORD WINAPI serial_thread(LPVOID p) { (void)p; serial_console(); return 0; }

/* vslop_main()'s steps, in order. */

/* After the options: what they decide together; -kernel/-bios loaded, their
 * console is COM1 on this console. */
static void boot_setup(void)
{
    const char *kernel = vm_opts.kernel, *bios = vm_opts.bios;
    if (svc.on) g_headless = 1;
    /* -on-crash default: stop when something can look at the stopped
     * machine - the control port, a window (not -kernel alone), -attach,
     * the service - else exit as before */
    vm_crash_policy(ctl_cfg.on || att.name[0] || svc.on || (!g_headless && !(kernel && !bios)));
    if (bios) fw_load(bios);
    if (kernel || bios) {   /* a firmware's console is the serial port for now */
        g_serial = 1;
        con_in = GetStdHandle(STD_INPUT_HANDLE);
        con_out = GetStdHandle(STD_OUTPUT_HANDLE);
        com1_tx = serial_tx;
        if (kernel) linux_setup(kernel, vm_opts.initrd, vm_opts.append, vm_opts.ram_given);
    }
    if (ram_size < (2u << 20)) die("-m must be at least 2 MB");
}

static void whp_check(void)
{
    WHV_CAPABILITY cap;
    memset(&cap, 0, sizeof cap);
    if (FAILED(WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, NULL)) ||
        !cap.HypervisorPresent)
        die("Windows Hypervisor Platform is not available.\n"
            "Turn on 'Windows Hypervisor Platform' in Windows Features, then reboot.");
}

/* -mem-pages (core/mem_pages.h): SeLockMemoryPrivilege ("Lock pages in
 * memory") enabled for the one large-page allocation, then removed from the
 * token for good: nothing later needs it (the sandbox would remove it too). */
static int lock_memory_right(int on)
{
    HANDLE t;
    TOKEN_PRIVILEGES tp;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return 0;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = on ? SE_PRIVILEGE_ENABLED : SE_PRIVILEGE_REMOVED;
    int ok = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid) &&
             AdjustTokenPrivileges(t, FALSE, &tp, sizeof tp, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(t);
    return ok;
}
static uint8_t *ram_alloc_large(uint64_t want, const char **explain)
{
    SIZE_T pg = GetLargePageMinimum();
    if (!pg) { *explain = mem_pages_explain(MP_WHY_UNSUPPORTED, want, "GetLargePageMinimum() is 0"); return NULL; }
    if (!lock_memory_right(1)) { *explain = mem_pages_explain(MP_WHY_PRIVILEGE, want, NULL); return NULL; }
    uint64_t len = mp_align_up(want, pg);
    void *p = VirtualAlloc(NULL, (SIZE_T)len, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    DWORD e = GetLastError();
    lock_memory_right(0);
    if (!p) {
        char d[64];
        snprintf(d, sizeof d, "VirtualAlloc error %lu", (unsigned long)e);
        *explain = mem_pages_explain(e == ERROR_PRIVILEGE_NOT_HELD ? MP_WHY_PRIVILEGE : MP_WHY_MEMORY, want, d);
        return NULL;
    }
    mem_pages.large = 1; mem_pages.page = pg; mem_pages.start = (uintptr_t)p; mem_pages.bytes = len;
    return (uint8_t *)p;
}

/* Normal pages, but the buffer on a 2 MB boundary, so that guest RAM's 2 MB
 * pieces (guest address 0 and 4 GB are 2 MB-aligned) are 2 MB pieces of the
 * host's address space too, as the hypervisor would need to map them with
 * 2 MB entries should it find physical memory behind them that allows it.
 * Whether WHP ever does so for pageable memory is not documented (vslbench64's
 * tlb_4k measures it). Reserves 2 MB more address space than it commits and
 * never frees it (guest RAM lives as long as the process). NULL: not done
 * (VSLOP_DEBUG=noalign2m, or no address space), the caller allocates as before. */
static uint8_t *ram_alloc_aligned(uint64_t want)
{
    static int seen, on;
    if (debug_on("noalign2m", &seen, &on)) return NULL;
    uint64_t span = want + MP_LARGE_PAGE;
    if (span < want || span != (SIZE_T)span) return NULL;
    uint8_t *r = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)span, MEM_RESERVE, PAGE_READWRITE);
    if (!r) return NULL;
    uint8_t *a = (uint8_t *)(uintptr_t)mp_align_up((uint64_t)(uintptr_t)r, MP_LARGE_PAGE);
    if (!VirtualAlloc(a, (SIZE_T)want, MEM_COMMIT, PAGE_READWRITE)) { VirtualFree(r, 0, MEM_RELEASE); return NULL; }
    return a;
}

/* GPU-P route A (docs/GPUP_PLAN.md "Route A: guest RAM as a section"):
 * with VSLOP_DEBUG=gpup guest RAM is one section backed by the paging file
 * (CreateFileMappingW, SEC_COMMIT: all of it committed at once, charged to
 * the system's commit as VirtualAlloc's MEM_COMMIT is), mapped once in the
 * same layout - low RAM, the RAM above 4 GB, firmware - on a 2 MB boundary
 * when that address is still free. The partition maps that view as it
 * maps private memory. The handle stays open for host_ram_view(): another
 * view of a page range, for host GPU allocations over guest pages. Large
 * pages (-mem-pages large, or auto when it got them) keep their private
 * allocation: no section then (said once). A failure here falls back to
 * private memory, as vslop allocated it before: only route A is lost. */
static HANDLE ram_sec;   /* NULL: guest RAM is private memory */
static int ram_section_wanted(void)
{
    static int seen, on;
    if (!debug_on("gpup", &seen, &on)) return 0;
    const char *v = getenv("VSLOP_GPUP_RAMSECTION");
    if (v && !strcmp(v, "0")) {
        vlog(LOG_NOTE, "guest RAM: private memory (VSLOP_GPUP_RAMSECTION=0): GPU-P cannot wrap guest pages directly");
        return 0;
    }
    return 1;
}
static uint8_t *ram_alloc_section(uint64_t want)
{
    static int seen, on;
    if (want != (SIZE_T)want) return NULL;
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT,
                                  (DWORD)(want >> 32), (DWORD)want, NULL);
    if (!h) {
        vlog(LOG_WARN, "guest RAM: CreateFileMappingW for %llu MB failed (error %lu): private memory instead, "
             "GPU-P cannot wrap guest pages directly", (unsigned long long)(want >> 20), (unsigned long)GetLastError());
        return NULL;
    }
    void *p = NULL;
    uint64_t span = want + MP_LARGE_PAGE;
    if (!debug_on("noalign2m", &seen, &on) && span > want && span == (SIZE_T)span) {
        /* a free 2 MB-aligned address: reserved, released, the view put there
         * (another thread may take it meanwhile: then anywhere, below) */
        void *r = VirtualAlloc(NULL, (SIZE_T)span, MEM_RESERVE, PAGE_NOACCESS);
        if (r) {
            void *a = (void *)(uintptr_t)mp_align_up((uint64_t)(uintptr_t)r, MP_LARGE_PAGE);
            VirtualFree(r, 0, MEM_RELEASE);
            p = MapViewOfFileEx(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, (SIZE_T)want, a);
        }
    }
    if (!p) p = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, (SIZE_T)want);
    if (!p) {
        vlog(LOG_WARN, "guest RAM: MapViewOfFile for %llu MB failed (error %lu): private memory instead, "
             "GPU-P cannot wrap guest pages directly", (unsigned long long)(want >> 20), (unsigned long)GetLastError());
        CloseHandle(h);
        return NULL;
    }
    ram_sec = h;
    return (uint8_t *)p;
}
int host_ram_section(void) { return ram_sec != NULL; }
/* A view made of runs of the section, stitched together at 4 KB
 * granularity: one placeholder reservation (VirtualAlloc2), split in
 * front of each run (VirtualFree MEM_PRESERVE_PLACEHOLDER) and replaced
 * by a view of that run (MapViewOfFile3 MEM_REPLACE_PLACEHOLDER; the 64 KB
 * alignment rules do not apply there). Windows 10 1803 and later, looked up
 * at run time; without them only a single run, through MapViewOfFile on a
 * 64 KB boundary (the view then starts up to 60 KB early). */
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
typedef PVOID (WINAPI *RamVa2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID (WINAPI *RamMv3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
static int ram_view_fns(RamVa2Fn *va2, RamMv3Fn *mv3)
{
    static RamVa2Fn a;
    static RamMv3Fn m;
    static int looked;
    if (!looked) {
        HMODULE k = GetModuleHandleW(L"kernelbase.dll");
        if (k) {
            a = (RamVa2Fn)(void (*)(void))GetProcAddress(k, "VirtualAlloc2");
            m = (RamMv3Fn)(void (*)(void))GetProcAddress(k, "MapViewOfFile3");
        }
        looked = 1;
    }
    *va2 = a; *mv3 = m;
    return a && m;
}
static int ram_view_runs(HANDLE sec, const GpaRun *r, uint32_t nr, HostRamView *v)
{
    RamVa2Fn va2;
    RamMv3Fn mv3;
    uint64_t total = 0;
    for (uint32_t i = 0; i < nr; i++) total += r[i].bytes;   /* at most HOST_RAM_VIEW_PAGES pages: no wrap */
    if (!total || total != (SIZE_T)total) return 0;
    if (!ram_view_fns(&va2, &mv3)) {
        if (nr != 1) {
            log_once(LOG_NOTE, "guest RAM: no VirtualAlloc2/MapViewOfFile3 on this Windows: a view of scattered guest pages is refused");
            return 0;
        }
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        uint64_t g = si.dwAllocationGranularity ? si.dwAllocationGranularity : 65536;   /* a view starts on it */
        uint64_t at = r[0].off / g * g, d = r[0].off - at;
        void *b = MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_WRITE, (DWORD)(at >> 32), (DWORD)at, (SIZE_T)(d + total));
        void **part = b ? (void **)malloc(sizeof *part) : NULL;
        if (!part) { if (b) UnmapViewOfFile(b); return 0; }
        part[0] = b;
        v->part = part; v->nparts = 1; v->ptr = (uint8_t *)b + d; v->bytes = total;
        return 1;
    }
    void **part = (void **)calloc(nr, sizeof *part);
    if (!part) return 0;
    HANDLE me = GetCurrentProcess();
    uint8_t *base = (uint8_t *)va2(me, NULL, (SIZE_T)total, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
    if (!base) { free(part); return 0; }
    uint8_t *cur = base, *end = base + total;
    uint32_t i;
    DWORD err = 0;
    for (i = 0; i < nr; i++) {
        int split = cur + r[i].bytes < end;
        if (split && !VirtualFree(cur, (SIZE_T)r[i].bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { err = GetLastError(); break; }
        if (!mv3(sec, me, cur, r[i].off, (SIZE_T)r[i].bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0)) {
            err = GetLastError();
            VirtualFree(cur, 0, MEM_RELEASE);   /* this run's placeholder */
            cur += r[i].bytes;
            break;
        }
        part[i] = cur;
        cur += r[i].bytes;
    }
    if (i < nr) {
        if (cur < end) VirtualFree(cur, 0, MEM_RELEASE);   /* the rest, still one placeholder */
        for (uint32_t j = 0; j < i; j++) UnmapViewOfFile(part[j]);
        free(part);
        log_limit(5, LOG_NOTE, "guest RAM: a view of %u run(s), %llu KB, failed at run %u (error %lu)",
                  (unsigned)nr, (unsigned long long)(total >> 10), (unsigned)i, (unsigned long)err);
        return 0;
    }
    v->part = part; v->nparts = nr; v->ptr = base; v->bytes = total;
    return 1;
}
int host_ram_view(uint64_t gpa, uint64_t n, HostRamView *v)
{
    GpaRun r;
    if (!v) return 0;
    memset(v, 0, sizeof *v);
    if (!ram_sec || n > (uint64_t)HOST_RAM_VIEW_PAGES * GPA_PAGE || !gpa_ram_pages(gpa, n, &r.off)) return 0;
    r.bytes = n;
    return ram_view_runs(ram_sec, &r, 1, v);
}
int host_ram_view_span(uint64_t off, uint64_t bytes, HostRamView *v)
{
    if (!v) return 0;
    memset(v, 0, sizeof *v);
    if (!ram_sec || !bytes || bytes > (uint64_t)HOST_RAM_VIEW_PAGES * GPA_PAGE || ((off | bytes) & (GPA_PAGE - 1)) ||
        !gpa_ram_span(off, bytes))
        return 0;
    GpaRun r = { off, bytes };
    return ram_view_runs(ram_sec, &r, 1, v);
}
int host_ram_view_pages(const uint64_t *pfn, uint32_t count, HostRamView *v)
{
    if (!v) return 0;
    memset(v, 0, sizeof *v);
    if (!ram_sec || !pfn || !count || count > HOST_RAM_VIEW_PAGES) return 0;
    GpaRun *r = (GpaRun *)malloc(sizeof *r * HOST_RAM_VIEW_RUNS);
    if (!r) return 0;
    uint32_t nr = gpa_pfn_runs(pfn, count, r, HOST_RAM_VIEW_RUNS);
    int ok = nr && ram_view_runs(ram_sec, r, nr, v);
    free(r);
    return ok;
}
void host_ram_view_close(HostRamView *v)
{
    if (!v) return;
    for (uint32_t i = 0; i < v->nparts; i++) if (v->part[i]) UnmapViewOfFile(v->part[i]);
    free(v->part);
    memset(v, 0, sizeof *v);
}

/* gpup ramtest (control port; docs/GPUP_PLAN.md "Route A"): whether the
 * host driver takes a standard EXISTINGHEAP allocation (D3DKMTCreate-
 * Allocation2, ExistingSysMem) over (a) private memory, the baseline, (b)
 * a one-run view of a section, (c) a view stitched from PAGES scattered
 * runs of it, the way host_ram_view_pages() makes views of guest RAM, (d)
 * PAGES pages inside the section's own 64-page view (part of one region:
 * could guest RAM's one big view do without a view each?). The
 * section is a 64-page test section of its own, not guest RAM; each view
 * is checked against it (contents, and a write through the view seen in
 * the section) before the allocation. "guest": also a view of three guest
 * RAM pages (compared, never written) and, if the driver took (c), an
 * allocation over it, destroyed at once with no GPU work. Each allocation
 * is destroyed right after; a device of its own on the backing adapter. */
#define RT_PAGES 64u
static void rt_line(char *out, size_t n, const char *fmt, ...)
{
    char l[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l, sizeof l, fmt, ap);
    va_end(ap);
    vlog(LOG_NOTE, "gpup: ramtest: %s", l);
    size_t k = strlen(out);
    if (k < n) snprintf(out + k, n - k, "%s\n", l);
}
static int32_t rt_alloc(UINT dev, const void *p, uint64_t bytes)
{
    struct { UINT type, reserved; UINT64 size; UINT flags, reserved1; } sa;   /* D3DKMT_CREATESTANDARDALLOCATION, 24 bytes */
    KmtAllocInfo2 info;
    KmtCreateAlloc c;
    memset(&sa, 0, sizeof sa); memset(&info, 0, sizeof info); memset(&c, 0, sizeof c);
    sa.type = 1;   /* EXISTINGHEAP */
    sa.size = bytes;
    info.sysmem = p;
    c.hDevice = dev; c.priv = &sa; c.priv_len = 0; c.count = 1; c.info = &info;
    c.flags = (1u << 5) | (1u << 16);   /* ExistingSysMem | StandardAllocation */
    kmt_guard_on();
    int32_t st = kmt_guard_off((int32_t)kmt_calloc(&c), "D3DKMTCreateAllocation2 (ramtest)");
    if (st >= 0) {
        UINT h = info.hAllocation;
        whp_gpup_alloc_destroy(dev, c.hResource, c.hResource ? NULL : &h, c.hResource ? 0 : 1);
    }
    return st;
}
static int rt_check(const char *what, const HostRamView *v, uint8_t *sec_base, const GpaRun *r, uint32_t nr, char *out, size_t n)
{
    uint64_t at = 0;
    for (uint32_t i = 0; i < nr; i++) {
        if (memcmp(v->ptr + at, sec_base + r[i].off, (size_t)r[i].bytes)) {
            rt_line(out, n, "%s: run %u differs from the section", what, (unsigned)i);
            return 0;
        }
        at += r[i].bytes;
    }
    uint32_t mark = 0x56534C50u ^ (uint32_t)(uintptr_t)v->ptr;
    memcpy(v->ptr + 8, &mark, 4);   /* the first page of the first run: seen in the section? */
    uint32_t back;
    memcpy(&back, sec_base + r[0].off + 8, 4);
    if (back != mark) { rt_line(out, n, "%s: a write through the view is not in the section", what); return 0; }
    rt_line(out, n, "%s: %u run(s), %llu KB at %p: contents and a write match the section", what, (unsigned)nr,
            (unsigned long long)(v->bytes >> 10), (void *)v->ptr);
    return 1;
}
static int whp_gpup_ramtest(int pages, int guest, char *out, size_t n)
{
    if (pages < 1 || pages > 16) return 0;
    HANDLE ts = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT, 0, RT_PAGES * GPA_PAGE, NULL);
    uint8_t *tb = ts ? (uint8_t *)MapViewOfFile(ts, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, RT_PAGES * GPA_PAGE) : NULL;
    if (!tb) {
        rt_line(out, n, "the test section: error %lu", (unsigned long)GetLastError());
        if (ts) CloseHandle(ts);
        return 0;
    }
    for (uint32_t i = 0; i < RT_PAGES; i++) {
        uint32_t tag = 0x52414D00u | i;
        memcpy(tb + (uint64_t)i * GPA_PAGE, &tag, 4);
        memcpy(tb + (uint64_t)i * GPA_PAGE + GPA_PAGE - 4, &tag, 4);
    }
    RamVa2Fn va2;
    RamMv3Fn mv3;
    rt_line(out, n, "guest RAM is %s; VirtualAlloc2/MapViewOfFile3 %s; %d page(s) per allocation",
            ram_sec ? "a section" : "private memory", ram_view_fns(&va2, &mv3) ? "found" : "missing", pages);
    GpaRun one = { 8 * GPA_PAGE, (uint64_t)pages * GPA_PAGE }, many[16];
    for (int i = 0; i < pages; i++) { many[i].off = (uint64_t)(RT_PAGES - 1 - 2 * i) * GPA_PAGE; many[i].bytes = GPA_PAGE; }   /* 63, 61, 59, ...: every page a run, backwards */
    HostRamView v1, vm, vg;
    memset(&v1, 0, sizeof v1); memset(&vm, 0, sizeof vm); memset(&vg, 0, sizeof vg);
    int ok1 = ram_view_runs(ts, &one, 1, &v1) && rt_check("(b) one-run view", &v1, tb, &one, 1, out, n);
    if (!v1.ptr) rt_line(out, n, "(b) one-run view: not mapped");
    int okm = ram_view_runs(ts, many, (uint32_t)pages, &vm) && rt_check("(c) stitched view", &vm, tb, many, (uint32_t)pages, out, n);
    if (!vm.ptr) rt_line(out, n, "(c) stitched view: not mapped");
    uint64_t gp[3] = { 2, 1, 3 };
    if (guest && ram_sec && host_ram_view_pages(gp, 3, &vg)) {
        int same = 0;
        for (int i = 0; i < 3; i++) {
            const uint8_t *g = gpa_ptr(gp[i] << 12, GPA_PAGE);
            same += g && !memcmp(vg.ptr + (uint64_t)i * GPA_PAGE, g, GPA_PAGE);
        }
        rt_line(out, n, "(e) guest pages 2,1,3: a %u-part view, %d of 3 identical to guest RAM now (the guest may be writing them)",
                (unsigned)vg.nparts, same);
    } else if (guest) rt_line(out, n, "(e) guest pages: no view (%s)", ram_sec ? "refused or failed" : "guest RAM is not a section");
    uint8_t *priv = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)pages * GPA_PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    UINT dev = 0;
    LOCK();   /* the host adapter and device calls, as the bus makes them */
    int32_t sd = kmt_calloc && kmt_dalloc ? whp_gpup_device_create(0, &dev) : (int32_t)0xC00000BBu;
    if (sd < 0) rt_line(out, n, "D3DKMTCreateDevice on the backing adapter: NTSTATUS 0x%08lX (no allocations tried)", (unsigned long)sd);
    else {
        if (priv) rt_line(out, n, "(a) private memory: NTSTATUS 0x%08lX", (unsigned long)rt_alloc(dev, priv, (uint64_t)pages * GPA_PAGE));
        if (ok1) rt_line(out, n, "(b) one-run section view: NTSTATUS 0x%08lX", (unsigned long)rt_alloc(dev, v1.ptr, v1.bytes));
        rt_line(out, n, "(d) part of a bigger section view (pages 8.. of the 64-page view): NTSTATUS 0x%08lX",
                (unsigned long)rt_alloc(dev, tb + 8 * GPA_PAGE, (uint64_t)pages * GPA_PAGE));
        int32_t sm = okm ? rt_alloc(dev, vm.ptr, vm.bytes) : -1;
        if (okm) rt_line(out, n, "(c) stitched section view: NTSTATUS 0x%08lX", (unsigned long)sm);
        if (vg.ptr) {
            if (sm >= 0) rt_line(out, n, "(e) guest pages view: NTSTATUS 0x%08lX", (unsigned long)rt_alloc(dev, vg.ptr, vg.bytes));
            else rt_line(out, n, "(e) guest pages view: not tried, (c) was refused");
        }
        whp_gpup_device_destroy(dev);
    }
    UNLOCK();
    host_ram_view_close(&v1); host_ram_view_close(&vm); host_ram_view_close(&vg);
    if (priv) VirtualFree(priv, 0, MEM_RELEASE);
    UnmapViewOfFile(tb);
    CloseHandle(ts);
    return 1;
}

/* The locks, CPU 0's event, guest RAM. */
/* Ask Windows to keep the guest's RAM in memory: a working-set minimum of
 * its size on top of what the process has (a soft one: below it only when
 * Windows is short of memory). Without it Windows trims an idle-looking VM
 * like any program (the owner's DEV VM: 1.6 GB of 3 GB in RAM), and the
 * guest waits for every page it touches again. Large pages are locked
 * anyway. Before the sandbox, which takes away the right to raise it. */
static void ram_keep_resident(uint64_t bytes)
{
    SIZE_T mn = 0, mx = 0;
    DWORD fl = 0;
    if (!GetProcessWorkingSetSizeEx(GetCurrentProcess(), &mn, &mx, &fl)) return;
    static const int quarters[] = { 4, 3, 2, 1 };   /* Windows refuses a minimum it cannot promise: try less */
    for (int q = 0; q < 4; q++) {
        uint64_t b = bytes / 4 * (uint64_t)quarters[q];
        SIZE_T nmin = mn + (SIZE_T)b, nmax = nmin + mx;
        if (SetProcessWorkingSetSizeEx(GetCurrentProcess(), nmin, nmax, QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) {
            vlog(q == 0 ? LOG_NOTE : LOG_WARN, "guest RAM: Windows keeps %llu MB of it in memory%s",
                 (unsigned long long)(b >> 20), q == 0 ? "" : " (it refused all of it: the rest can be paged out)");
            return;
        }
    }
    vlog(LOG_WARN, "guest RAM: Windows refused to keep it in memory (error %lu): it can be paged out", (unsigned long)GetLastError());
}

static void host_setup(void)
{
    debug_load();   /* VSLOP_DEBUG before guest RAM (gpup's section, noalign2m), not only at legacy_devices_register() */
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&hv_map_lock);
    g_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    uint64_t want = (uint64_t)ram_size + ram_high + fw_size;
    const char *explain = NULL;
    uint8_t *p = g_mem_pages != MP_SMALL ? ram_alloc_large(want, &explain) : NULL;
    if (mp_decide(g_mem_pages, p != NULL) == MP_DO_REFUSE) {
        if (!explain) explain = mem_pages_explain(MP_WHY_OTHER, want, "cannot allocate the memory");
        /* in the window: ask; on the command line: refuse with the reason */
        if (g_headless || (vm_opts.kernel && !vm_opts.bios)) die("%s", explain);
        char q[1600];
        snprintf(q, sizeof q, "%s\n\nStart this VM with normal pages instead?", explain);
        if (MessageBoxA(NULL, q, "vslop: large pages for guest memory", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            vslop_exit(1);
    }
    int sec = ram_section_wanted();   /* VSLOP_DEBUG=gpup: route A's section */
    if (p && sec) vlog(LOG_NOTE, "guest RAM: private large pages (-mem-pages), not a section: GPU-P cannot wrap guest pages directly");
    if (!p && sec && (p = ram_alloc_section(want)) != NULL) {
        mem_pages.start = (uintptr_t)p; mem_pages.bytes = want;
        vlog(LOG_NOTE, "guest RAM: a %llu MB section backed by the paging file (GPU-P route A; VSLOP_GPUP_RAMSECTION=0: private memory)",
             (unsigned long long)(want >> 20));
    }
    if (!p) {
        p = ram_alloc_aligned(want);
        if (!p) p = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)want, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!p) die("cannot allocate %llu MB of guest RAM", (unsigned long long)((ram_size + ram_high) >> 20));
        mem_pages.start = (uintptr_t)p; mem_pages.bytes = want;
    }
    ram = p;   /* guest-ram-setup */
    fw_mem = fw_size ? ram + ram_size + ram_high : NULL;   /* guest-ram-setup */
    mem_pages_report();
    if (!mem_pages.large) ram_keep_resident(want);
    if (xs_on())   /* VSLOP_DEBUG=exits: for reading tlb_4k */
        fprintf(stderr, "vslop: guest RAM: %s pages, host address %s2 MB-aligned\n", mem_pages.large ? "large" : "normal",
                ((uintptr_t)p & (MP_LARGE_PAGE - 1)) ? "NOT " : "");
}

/* ------------------------------------------- doorbells (core/doorbell.h)
 * Each virtio queue's notify register is a WHP doorbell: the hypervisor
 * matches the guest's write, signals an event and lets the vCPU go on with
 * no exit to vslop; wdb_thread() waits on the events and runs the
 * notifications under the device lock. Any value and any size match
 * (Length 0, MatchOnValue/MatchOnLength clear). A write the hypervisor does
 * not recognise as a doorbell store exits as a memory access, as before
 * (Microsoft: "the set of supported instructions may change between
 * Windows releases"). WHvRegisterPartitionDoorbellEvent (Windows 10 2004+;
 * documented as equivalent to a doorbell-type WHvCreateNotificationPort,
 * whose types MinGW's headers lack) is looked up at run time; without it
 * there are no doorbells. The events and the thread are made before the
 * sandbox. VSLOP_DEBUG=nofast at start: none armed. */
typedef HRESULT (WINAPI *WhpDbReg)(WHV_PARTITION_HANDLE, const WHV_DOORBELL_MATCH_DATA *, HANDLE);
typedef HRESULT (WINAPI *WhpDbUnreg)(WHV_PARTITION_HANDLE, const WHV_DOORBELL_MATCH_DATA *);
static WhpDbReg wdb_reg;
static WhpDbUnreg wdb_unreg;
static HANDLE wdb_ev[DOORBELL_MAX + 1];   /* [0]: the thread's wake-up; [slot + 1]: the slot's */
static int wdb_sealed;
static int wdb_create(int slot)
{
    if (wdb_sealed || slot < 0 || slot >= DOORBELL_MAX) return 0;
    HANDLE h = CreateEventW(NULL, FALSE, FALSE, NULL);   /* auto-reset */
    if (!h) return 0;
    wdb_ev[slot + 1] = h;
    return 1;
}
static void wdb_match(WHV_DOORBELL_MATCH_DATA *m, uint64_t gpa)
{
    memset(m, 0, sizeof *m);
    m->GuestAddress = gpa;   /* Value 0, Length 0, no matching on either: any write there */
}
static int wdb_arm(int slot, uint64_t gpa)
{
    if (!g_part || fast_off()) return 0;
    WHV_DOORBELL_MATCH_DATA m;
    wdb_match(&m, gpa);
    HRESULT hr = wdb_reg(g_part, &m, wdb_ev[slot + 1]);
    if (FAILED(hr)) {
        log_limit(8, LOG_NOTE, "doorbell %d at 0x%llX: WHvRegisterPartitionDoorbellEvent refused it (0x%08lX): that queue's notifies exit as before",
                  slot, (unsigned long long)gpa, (unsigned long)hr);
        return 0;
    }
    log_debug("dbcount", "doorbell %d armed at 0x%llX", slot, (unsigned long long)gpa);
    return 1;
}
static void wdb_disarm(int slot, uint64_t gpa)
{
    (void)slot;
    if (!g_part) return;
    WHV_DOORBELL_MATCH_DATA m;
    wdb_match(&m, gpa);
    HRESULT hr = wdb_unreg(g_part, &m);
    if (FAILED(hr))
        log_limit(4, LOG_WARN, "doorbell at 0x%llX: the hypervisor would not remove it (0x%08lX)",
                  (unsigned long long)gpa, (unsigned long)hr);
}
static int wdb_pending(int slot) { return WaitForSingleObject(wdb_ev[slot + 1], 0) == WAIT_OBJECT_0; }
static void wdb_wake(void) { SetEvent(wdb_ev[0]); }
static DWORD WINAPI wdb_thread(LPVOID unused)
{
    (void)unused;
    DWORD n = (DWORD)doorbell_count() + 1;
    uint64_t spin = doorbell_spin_ns(), until = 0;
    while (!g_quit) {
        /* asleep, or looking without sleeping until `until` (doorbell.h: the spin) */
        DWORD r = WaitForMultipleObjects(n, wdb_ev, FALSE, until ? 0 : INFINITE);
        if (r == WAIT_TIMEOUT) {   /* nothing yet: spin on, or sleep */
            if (host_ns() >= until) until = 0;
            else YieldProcessor();
            continue;
        }
        if (r >= WAIT_OBJECT_0 + n) {   /* WAIT_FAILED: cannot go on */
            vlog(LOG_WARN, "doorbells: waiting failed (%lu); queue notifies exit to vslop again", (unsigned long)GetLastError());
            doorbell_shutdown();
            break;
        }
        DWORD first = r - WAIT_OBJECT_0;   /* that one is reset already; the others are looked at */
        for (DWORD i = first; i < n; i++)
            if (i && (i == first || WaitForSingleObject(wdb_ev[i], 0) == WAIT_OBJECT_0)) doorbell_signal((int)i - 1);
        doorbell_run(!until);
        until = spin ? host_ns() + spin : 0;
    }
    return 0;
}
static const DoorbellPlat wdb_plat = { wdb_create, wdb_arm, wdb_disarm, wdb_pending, wdb_wake };
/* Before the devices register: the platform, if this Windows has the calls. */
static void wdb_setup(void)
{
    wdb_reg = WHP_DYN(WhpDbReg, "WHvRegisterPartitionDoorbellEvent");
    wdb_unreg = WHP_DYN(WhpDbUnreg, "WHvUnregisterPartitionDoorbellEvent");
    if (wdb_reg && wdb_unreg) doorbell_platform(&wdb_plat);
}
/* After they did: the thread, which waits on the slots taken so far. */
static void wdb_start(void)
{
    wdb_sealed = 1;
    if (wdb_reg && wdb_unreg) doorbell_platform_note("WHP doorbell events (WHvRegisterPartitionDoorbellEvent)");
    else {
        static int seen, on;
        if (debug_on("doorbells", &seen, &on))   /* asked for, not there: say so whatever VSLOP_LOG is */
            vlog(LOG_NOTE, "doorbells: this Windows has no WHvRegisterPartitionDoorbellEvent (Windows 10 2004 or later): every notify exits to vslop");
        else doorbell_platform_note("none (no WHvRegisterPartitionDoorbellEvent in this Windows)");
    }
    if (!doorbell_count()) return;
    wdb_ev[0] = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE th = wdb_ev[0] ? CreateThread(NULL, 0, wdb_thread, NULL, 0, NULL) : NULL;
    if (!th) {   /* nothing may be armed without the thread */
        vlog(LOG_WARN, "doorbells: cannot start their thread; queue notifies exit to vslop as before");
        doorbell_shutdown();
        return;
    }
    CloseHandle(th);
}

/* The devices, the control port and COM1's listener, then the sandbox. */
static void devices_setup(void)
{
    debugcon_register();   /* optional modules register themselves here */
    agent_setup(vm_opts.tools_iso != NULL);
    agent_set_clock(host_utc_ns);
    agent_set_awake_clock(host_awake_ns);
    gpu3d_host_init();     /* -gpu3d: the host 3D backend (WHP build), before the device registers */
    gpu3d_notify = kick_try;   /* queued 3D work has run: CPU 0 hands the fenced answers back */
    wdb_setup();           /* doorbells, if this Windows has them: before the devices take their slots */
    legacy_devices_register();
    wdb_start();
    cp_init();
    host_pipe_owner = att.owner;   /* -attach-owner: whose pipes (-control/-serial pipe:) these are */
    ctl_start();    /* -control */
    stcp_start();   /* -serial tcp:/pipe: (after -kernel/-bios pointed COM1 at the console) */
    vnc_start();    /* -vnc: listening before the sandbox applies */
    net_cap_create = host_capture_create;   /* capture=: its file, before the sandbox */
    char cerr[1500];
    if (!net_cap_start(cerr, sizeof cerr)) die("-net %s", cerr);
    if (!ndc_start(cerr, sizeof cerr)) die("-net %s", cerr);   /* dns-hosts=: read before the sandbox too */
    inet_host = &host_inet;   /* internal networks: their sockets bound before the sandbox */
    if (!inet_start(cerr, sizeof cerr)) die("-net %s", cerr);
    bridge_host = &host_bridge;   /* bridged cards: their adapters opened before the sandbox */
    if (!bridge_start(cerr, sizeof cerr)) die("-net %s", cerr);
    if (g_audio) {  /* -audio: the host sink's thread; without it the card works, the sound is dropped */
        char err[300];
        if (!host_audio_start(g_audio_sink, err, sizeof err)) {
            vlog(LOG_WARN, "-audio %s: %s; the sound card runs without sound", g_audio_sink, err);
            if (!host_audio_start("none", err, sizeof err)) vlog(LOG_WARN, "-audio: %s", err);
        }
    }
    host_record_sandbox(ctl_cfg.on);   /* the control port's screenshot/record */
    /* No helper process for Devices > USB devices (owner, option B): this
     * sandboxed process never runs usbipd/winget; the menu attaches and
     * detaches devices that are already shared and otherwise prints the
     * manual steps. Sharing and installing are done from vslop-manager,
     * which is not sandboxed. */
    cpu_prio_prepare();     /* -priority: avrt.dll from System32, the process's class (before the sandbox) */
    host_sandbox_apply();   /* the process sandbox (always on): before the first partition (machine_reset()) is made */
    host_record_begin();    /* -record FILE */
}

/* The machine's first partition and its threads (CPU 0, the timer). */
static void cpus_start(void)
{
    machine_reset();
    vcpu0_th = CreateThread(NULL, 0, vcpu_thread, NULL, 0, NULL);
    CreateThread(NULL, 0, timer_thread, NULL, 0, NULL);
}

/* The window: its class, title-bar menu, the agent's clipboard and drops,
 * the close dialog, the frame timer. */
static void window_create(void)
{
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));   /* src/vslop.ico (vslop.rc) */
    wc.lpszClassName = "vslop";
    RegisterClassA(&wc);
    RECT rc = { 0, 0, WIN_W, WIN_H };
    AdjustWindowRect(&rc, WIN_STYLE, g_menu == UI_MENU_ALWAYS);   /* with the menu bar if it stays */
    win_fitting++;   /* WM_SIZE while it is created is not the user's */
    ui_vm_name(win_cfg_path, vm_opts.hda, vm_opts.cdrom, vm_opts.kernel, vm_opts.fda, win_name, sizeof win_name);
    g_hwnd = CreateWindowA("vslop", "vslop",
        WIN_STYLE | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, wc.hInstance, NULL);
    win_fitting--;
    win_about_init();
    vmw.trace = keys_dbg;   /* -debug keys: the Windows key's hook says what it takes */
    vmwin_init(g_hwnd, &vmw_ops, g_menu);   /* the menu bar: hidden until a host-key tap, or always (AdjustWindowRect above) */
    if (g_vser) {   /* the guest agent: our clipboard's changes, and files dropped on the window */
        agent_clip_listen(g_hwnd);
        DragAcceptFiles(g_hwnd, TRUE);
    }
    closewin_init(g_hwnd, g_close, &close_ops);
    win_title(g_hwnd);
    SetTimer(g_hwnd, 1, 33, NULL);
}

static int vslop_main(int argc, char **argv)
{
    dsnap_host = &host_dsnap;   /* disk snapshots' file operations (disk/disk_snap.h, host_*.c) */
    tpm_crypt = &host_tpm_dpapi;   /* -tpm-protect user: the TPM state encrypted for this user (host/tpm_dpapi_win.c) */
    for (int i = 1; i + 1 < argc; i++)   /* the VM's name for the title: -config's (opts_parse() expands it) */
        if (!strcmp(argv[i], "-config")) { win_cfg_path = argv[i + 1]; break; }
    int done = opts_parse(&argc, &argv, &win_plat);   /* -config, every option, -profile's checks */
    if (done >= 0) return done;
    boot_setup();
    whp_check();
    host_setup();
    machine_open_disks();
    devices_setup();

    if (g_headless) headless_run(vm_opts.bios != NULL);   /* does not return */
    att_start();   /* -attach with a window too: the manager's Open screen, and its Shut down */
    if (g_serial && !vm_opts.bios) {   /* -kernel alone: no window */
        cpus_start();
        serial_console();   /* does not return */
    }
    window_create();
    if (vm_opts.bios) CreateThread(NULL, 0, serial_thread, NULL, 0, NULL);
    cpus_start();

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    machine_save_state();   /* -bios-vars: persist the firmware's NVRAM, if asked to */
    vslop_exit(0);
    return 0;
}

/* bios_disk.h disk_snap_owner: a read-only disk frozen by a library VM's snapshots */
static int win_disk_snap_owner(const char *path, char *vm, size_t vmn)
{
    VmlibHost vh = vlw_host(NULL);
    return vmlib_disk_owner(&vh, path, dsnap_frozen_in, vm, vmn);
}
/* vslop set (ctl/vmlib.h): vslop's own check of a vm.cfg value, and the write */
static int win_check_opt(int argc, char **argv, char *why, size_t whyn) { return opts_check_words(argc, argv, &win_plat, why, whyn); }
static int win_save_file(const char *path, const void *p, size_t n) { return host_save_file(path, p, n); }
static int win_random(void *p, size_t n) { return host_random(p, n); }

int main(int argc, char **argv)
{
    win_keep_resident();   /* runs on when the drive with vslop.exe goes away (win_resident.h) */
    win_crash_note_init("vslop");
    disk_snap_owner = win_disk_snap_owner;
    /* before anything else: neither starts a VM, so neither reaches the sandbox */
    if (argc == 1 && vlw_own_console()) return vlw_open_manager();   /* double-clicked: the manager */
    if (argc > 1 && argv[1][0] && argv[1][0] != '-') {   /* a command on the manager's VM library */
        dsnap_host = &host_dsnap;
        VmlibHost core;
        memset(&core, 0, sizeof core);
        core.snapshot = dsnap_main;
        core.check_opt = win_check_opt;
        core.save_file = win_save_file;
        core.clone = dcopy_clone;
        core.random = win_random;
        core.linked_image = dcopy_linked_image;
        core.ova_read = ova_read;
        core.ova_import = ova_import;
        return vlw_main(argc, argv, &core);
    }
    if (argc > 1 && !strcmp(argv[1], "-check-args")) return opts_check(argc - 1, argv + 1, &win_plat);   /* vslop-manager's import */
    int r = svc_dispatch(argc, argv, vslop_main);   /* -service NAME: the SCM runs vslop_main() */
    return r >= 0 ? r : vslop_main(argc, argv);
}
