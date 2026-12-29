/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hvshot - runs inside a Windows guest of gpup_hcs_probe's windows mode
 * (docs/GPUP_PLAN.md, option C step 5): sends screenshots (PNG) and text
 * files to the host over an HvSocket, which the probe tool writes to its
 * --out folder. No driver and no network: AF_HYPERV to the parent
 * partition, service 0000c3cc-facb-11e6-bd58-64006a7986d3 (port 50124 in
 * the vsock template; the VM's document lists it in its ServiceTable).
 *
 *   hvshot probe SECONDS        exit 0 once the host's service answers
 *                               (sends a "hello" text), 1 if it never does
 *                               (not in the HCS VM: under vslop, say)
 *   hvshot text FILE [LABEL]    send FILE (at most 32 MB) as a text item
 *   hvshot shots SECONDS [COUNT] [-watch FILE]...
 *                               a screenshot every SECONDS (COUNT of them,
 *                               0 = until the host goes away: 10 failed
 *                               sends in a row); each -watch FILE's new
 *                               bytes (at most 64 KB a time) go as text
 *   hvshot save FILE.png        one screenshot to a file (a local test)
 *   hvshot fetch DIR            the files the host serves (the probe's
 *                               --in folder) into DIR; prints their names
 *                               and exits 0 if there were any, 3 if none
 * "shots" also asks the host for a command every round; "shutdown" shuts
 * Windows down (the host's fallback when the shutdown integration
 * service does not answer).
 *
 * Item format (the host checks it): "VSH1", u32 type (1 text, 2 PNG,
 * 3 request: name "cmd" or "files", no data; the host answers "VSR1", u32
 * count, then per entry u32 name length, u32 data length, name, data), u32
 * name length (<= 64), u32 data length (<= 32 MB), name, data;
 * little-endian, one item per connection.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -municode -o build/hvshot.exe \
 *            tools/gpup-hcs/win/hvshot.c -lws2_32 -lole32 -lgdi32 -luser32
 * Screenshots need the interactive desktop: start it in the user's
 * session (gpup-logon.ps1 does, from a logon task).
 */
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define AF_HYPERV_ 34
#define HV_PROTOCOL_RAW_ 1
#define SHOT_PORT 50124u
#define MAX_ITEM (32u << 20)

typedef struct {
    USHORT Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV_;

/* HV_GUID_PARENT: the host, seen from a guest */
static const GUID PARENT = {0xa42e7cda, 0xd03f, 0x480c, {0x9c, 0xc2, 0xa4, 0xde, 0x20, 0xab, 0xb8, 0x78}};
/* the public WIC identifiers (wincodec.h), defined here so no import
 * library is needed for them */
static const GUID CLSID_WicFactory = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
static const GUID IID_WicFactory = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
static const GUID FORMAT_PNG = {0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}};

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

/* Connect with a 5 s limit. */
static SOCKET hv_connect(void)
{
    /* VSLOP_HV_TCP=PORT: TCP to 127.0.0.1:PORT instead (tests under Wine) */
    const char *tcp = getenv("VSLOP_HV_TCP");
    if (tcp) {
        struct sockaddr_in in;
        SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        memset(&in, 0, sizeof in);
        in.sin_family = AF_INET;
        in.sin_port = htons((u_short)atoi(tcp));
        in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (t != INVALID_SOCKET && connect(t, (struct sockaddr *)&in, sizeof in)) {
            closesocket(t);
            t = INVALID_SOCKET;
        }
        return t;
    }
    SOCKET s = socket(AF_HYPERV_, SOCK_STREAM, HV_PROTOCOL_RAW_);
    if (s == INVALID_SOCKET)
        return s;
    SOCKADDR_HV_ a;
    memset(&a, 0, sizeof a);
    a.Family = AF_HYPERV_;
    a.VmId = PARENT;
    a.ServiceId.Data1 = SHOT_PORT;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const unsigned char d4[8] = {0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3};
    memcpy(a.ServiceId.Data4, d4, 8);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    if (connect(s, (struct sockaddr *)&a, sizeof a) && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    fd_set w, e;
    FD_ZERO(&w);
    FD_ZERO(&e);
    FD_SET(s, &w);
    FD_SET(s, &e);
    struct timeval tv = {5, 0};
    if (select(0, NULL, &w, &e, &tv) != 1 || !FD_ISSET(s, &w)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    DWORD tmo = 30000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tmo, sizeof tmo);
    return s;
}

static void le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static int send_item(uint32_t type, const char *name, const void *data, uint32_t n)
{
    unsigned char h[16];
    uint32_t nl = (uint32_t)strlen(name);
    if (nl > 64)
        nl = 64;
    if (n > MAX_ITEM)
        n = MAX_ITEM;
    SOCKET s = hv_connect();
    if (s == INVALID_SOCKET)
        return 0;
    memcpy(h, "VSH1", 4);
    le32(h + 4, type);
    le32(h + 8, nl);
    le32(h + 12, n);
    int ok = send_all(s, h, 16) && send_all(s, name, (int)nl) && (!n || send_all(s, data, (int)n));
    shutdown(s, SD_SEND);
    closesocket(s);
    return ok;
}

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

static uint32_t rd32(const unsigned char *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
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

/* Sends request `what`; for each answer entry calls fn(name, data, len).
 * Returns the number of entries, -1 if the host did not answer. At most
 * 32 entries, 32 MB each. */
typedef void (*entry_fn)(const char *name, const unsigned char *data, uint32_t len, void *ctx);
static int request(const char *what, entry_fn fn, void *ctx)
{
    unsigned char h[16];
    SOCKET s = hv_connect();
    if (s == INVALID_SOCKET)
        return -1;
    DWORD tmo = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    memcpy(h, "VSH1", 4);
    le32(h + 4, 3);
    le32(h + 8, (uint32_t)strlen(what));
    le32(h + 12, 0);
    int n = -1;
    if (!send_all(s, h, 16) || !send_all(s, what, (int)strlen(what)) || !recv_all(s, h, 8) ||
        memcmp(h, "VSR1", 4) || rd32(h + 4) > 32)
        goto out;
    uint32_t count = rd32(h + 4);
    for (n = 0; n < (int)count; n++) {
        char name[65];
        if (!recv_all(s, h, 8))
            break;
        uint32_t nl = rd32(h), dl = rd32(h + 4);
        if (nl > 64 || dl > MAX_ITEM || !recv_all(s, name, (int)nl))
            break;
        name[nl] = 0;
        unsigned char *d = malloc(dl + 1);
        if (!d || (dl && !recv_all(s, d, (int)dl))) {
            free(d);
            break;
        }
        d[dl] = 0;
        fn(name, d, dl, ctx);
        free(d);
    }
out:
    closesocket(s);
    return n;
}

static void cmd_entry(const char *name, const unsigned char *data, uint32_t len, void *ctx)
{
    (void)name;
    if (len == 8 && !memcmp(data, "shutdown", 8))
        *(int *)ctx = 1;
}

static void file_entry(const char *name, const unsigned char *data, uint32_t len, void *ctx)
{
    const wchar_t *dir = ctx;
    wchar_t w[80], path[MAX_PATH * 2];
    DWORD put = 0;
    if (!len || !plain_name(name) || !MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 80))
        return;
    _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\%ls", dir, w);
    path[MAX_PATH * 2 - 1] = 0;
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, data, len, &put, NULL) && put == len;
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    printf("%s %s (%u bytes)\n", ok ? "fetched" : "FAILED", name, len);
}

static void shut_windows_down(void)
{
    wchar_t cmd[] = L"shutdown.exe /s /t 5 /f /d p:0:0";
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* The whole virtual screen as PNG bytes (malloc'd), or NULL. */
static unsigned char *screenshot_png(uint32_t *len)
{
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    unsigned char *out = NULL;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384)
        return NULL;
    HDC scr = GetDC(NULL), mem = CreateCompatibleDC(scr);
    HBITMAP bm = CreateCompatibleBitmap(scr, w, h);
    if (!scr || !mem || !bm)
        goto gdi_done;
    HGDIOBJ old = SelectObject(mem, bm);
    BitBlt(mem, 0, 0, w, h, scr, x, y, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);

    IWICImagingFactory *f = NULL;
    IWICBitmap *b = NULL;
    IStream *st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    HGLOBAL hg = NULL;
    if (FAILED(CoCreateInstance(&CLSID_WicFactory, NULL, CLSCTX_INPROC_SERVER, &IID_WicFactory,
                                (void **)&f)) ||
        FAILED(IWICImagingFactory_CreateBitmapFromHBITMAP(f, bm, NULL, WICBitmapIgnoreAlpha, &b)) ||
        FAILED(CreateStreamOnHGlobal(NULL, TRUE, &st)) ||
        FAILED(IWICImagingFactory_CreateEncoder(f, &FORMAT_PNG, NULL, &enc)) ||
        FAILED(IWICBitmapEncoder_Initialize(enc, st, WICBitmapEncoderNoCache)) ||
        FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &fr, NULL)) ||
        FAILED(IWICBitmapFrameEncode_Initialize(fr, NULL)) ||
        FAILED(IWICBitmapFrameEncode_WriteSource(fr, (IWICBitmapSource *)b, NULL)) ||
        FAILED(IWICBitmapFrameEncode_Commit(fr)) || FAILED(IWICBitmapEncoder_Commit(enc)) ||
        FAILED(GetHGlobalFromStream(st, &hg)))
        goto wic_done;
    {
        ULARGE_INTEGER pos;
        LARGE_INTEGER zero = {0};
        if (FAILED(IStream_Seek(st, zero, STREAM_SEEK_CUR, &pos)) || !pos.QuadPart ||
            pos.QuadPart > MAX_ITEM)
            goto wic_done;
        void *p = GlobalLock(hg);
        if (p) {
            out = malloc((size_t)pos.QuadPart);
            if (out) {
                memcpy(out, p, (size_t)pos.QuadPart);
                *len = (uint32_t)pos.QuadPart;
            }
            GlobalUnlock(hg);
        }
    }
wic_done:
    if (fr)
        IWICBitmapFrameEncode_Release(fr);
    if (enc)
        IWICBitmapEncoder_Release(enc);
    if (st)
        IStream_Release(st);
    if (b)
        IWICBitmap_Release(b);
    if (f)
        IWICImagingFactory_Release(f);
gdi_done:
    if (bm)
        DeleteObject(bm);
    if (mem)
        DeleteDC(mem);
    if (scr)
        ReleaseDC(NULL, scr);
    return out;
}

static unsigned char *read_file(const wchar_t *path, uint64_t from, uint32_t max, uint32_t *len,
                                uint64_t *size)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz, at;
    unsigned char *buf = NULL;
    DWORD got = 0;
    *len = 0;
    if (f == INVALID_HANDLE_VALUE)
        return NULL;
    if (GetFileSizeEx(f, &sz)) {
        *size = (uint64_t)sz.QuadPart;
        if ((uint64_t)sz.QuadPart > from) {
            uint64_t n = (uint64_t)sz.QuadPart - from;
            if (n > max)
                n = max;
            at.QuadPart = (LONGLONG)from;
            buf = malloc((size_t)n + 1);
            if (buf && SetFilePointerEx(f, at, NULL, FILE_BEGIN) &&
                ReadFile(f, buf, (DWORD)n, &got, NULL))
                *len = got;
        }
    }
    CloseHandle(f);
    return buf;
}

static void label_of(const wchar_t *path, char *out, int n)
{
    const wchar_t *b = path;
    for (const wchar_t *p = path; *p; p++)
        if (*p == L'\\' || *p == L'/')
            b = p + 1;
    if (!WideCharToMultiByte(CP_UTF8, 0, b, -1, out, n, NULL, NULL))
        snprintf(out, (size_t)n, "file");
}

int wmain(int argc, wchar_t **argv)
{
    WSADATA wd;
    if (argc < 2 || WSAStartup(MAKEWORD(2, 2), &wd))
        goto usage;
    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_MULTITHREADED);

    if (!wcscmp(argv[1], L"probe") && argc == 3) {
        int secs = _wtoi(argv[2]);
        char hello[512], host[128] = "?";
        DWORD hn = sizeof host;
        GetComputerNameA(host, &hn);
        snprintf(hello, sizeof hello, "hvshot: hello from %s\n", host);
        for (int t = 0; t <= secs; t += 2) {
            if (send_item(1, "hello", hello, (uint32_t)strlen(hello)))
                return 0;
            Sleep(2000);
        }
        return 1;
    }
    if (!wcscmp(argv[1], L"text") && (argc == 3 || argc == 4)) {
        uint32_t n;
        uint64_t size = 0;
        char label[65];
        unsigned char *d = read_file(argv[2], 0, MAX_ITEM, &n, &size);
        if (argc == 4)
            label_of(argv[3], label, sizeof label);
        else
            label_of(argv[2], label, sizeof label);
        int ok = d && send_item(1, label, d, n);
        free(d);
        return ok ? 0 : 1;
    }
    if (!wcscmp(argv[1], L"save") && argc == 3) {
        uint32_t n = 0;
        unsigned char *png = screenshot_png(&n);
        HANDLE f = png ? CreateFileW(argv[2], GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL)
                       : INVALID_HANDLE_VALUE;
        DWORD put = 0;
        int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, png, n, &put, NULL) && put == n;
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        printf("hvshot: %s (%u bytes)\n", ok ? "saved" : "FAILED", n);
        return ok ? 0 : 1;
    }
    if (!wcscmp(argv[1], L"fetch") && argc == 3) {
        CreateDirectoryW(argv[2], NULL);
        int n = request("files", file_entry, argv[2]);
        printf("hvshot: fetch: %d file(s)\n", n);
        return n > 0 ? 0 : n == 0 ? 3 : 1;
    }
    if (!wcscmp(argv[1], L"shots") && argc >= 3) {
        int secs = _wtoi(argv[2]), count = 0, i = 3, nw = 0, fails = 0;
        wchar_t *watch[8];
        uint64_t done[8] = {0};
        if (i < argc && argv[i][0] != L'-')
            count = _wtoi(argv[i++]);
        for (; i + 1 < argc && !wcscmp(argv[i], L"-watch") && nw < 8; i += 2)
            watch[nw++] = argv[i + 1];
        if (secs < 1 || secs > 3600 || i != argc)
            goto usage;
        for (int k = 0; !count || k < count; k++) {
            uint32_t n = 0;
            unsigned char *png = screenshot_png(&n);
            int ok = png && send_item(2, "screen", png, n);
            free(png);
            for (int j = 0; j < nw; j++) {
                uint32_t len;
                uint64_t size = 0;
                unsigned char *d = read_file(watch[j], done[j], 64u << 10, &len, &size);
                if (size < done[j])
                    done[j] = 0; /* rewritten */
                if (d && len) {
                    char label[65];
                    label_of(watch[j], label, sizeof label);
                    if (send_item(1, label, d, len))
                        done[j] += len;
                }
                free(d);
            }
            fails = ok ? 0 : fails + 1;
            if (fails >= 10)
                return 1; /* the host is gone */
            int down = 0;
            if (request("cmd", cmd_entry, &down) >= 0 && down) {
                send_item(1, "hvshot", "hvshot: shutting Windows down\n", 30);
                shut_windows_down();
                return 0;
            }
            Sleep((DWORD)secs * 1000u);
        }
        return 0;
    }
usage:
    fprintf(stderr, "usage: hvshot probe SECONDS | text FILE [LABEL] | shots SECONDS [COUNT] "
                    "[-watch FILE]... | save FILE.png | fetch DIR\n");
    return 2;
}
