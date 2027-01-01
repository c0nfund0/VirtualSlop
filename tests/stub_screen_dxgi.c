/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stub_screen_dxgi.c - stands in for tools/guest-agent/win/screen_dxgi.c
 * in tests/test_screen_wine.sh (Wine has no desktop duplication).
 * STUB_DUP="OPEN LOSSES HOLD PERIOD COPY": making a duplication takes OPEN
 * ms; the first LOSSES are lost at once, the next one after HOLD ms (0
 * never); a frame comes every PERIOD ms and takes COPY ms to copy. The
 * picture is one colour, 1 more in blue with each frame; red is 0xD0,
 * which nothing else on the screen has. A window that changes its colour
 * all the time gives GDI something to see.
 */
#include "screen_dup.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct dxs {
    int w, h, lose_at_once;
    ULONGLONG made, next, ready[DXS_STAGING];
    unsigned char *px[DXS_STAGING];
    int mapped[DXS_STAGING];
    int colour, acquired;
};
static int c_open, c_losses, c_hold, c_period = 10, c_copy, n_open;
static LONG n_alive;

static DWORD WINAPI moving_window(void *arg)
{
    (void)arg;
    HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 4000, 3000, NULL,
                             NULL, NULL, NULL);
    for (int i = 0;; i++) {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        HDC dc = GetDC(h);
        RECT r = {0, 0, 4000, 3000};
        HBRUSH b = CreateSolidBrush(RGB(40, 100 + i % 100, 200));
        FillRect(dc, &r, b);
        DeleteObject(b);
        ReleaseDC(h, dc);
        GdiFlush();
        Sleep(10);
    }
    return 0;
}

static void __attribute__((constructor)) start(void)
{
    const char *e = getenv("STUB_DUP");
    if (e && sscanf(e, "%d %d %d %d %d", &c_open, &c_losses, &c_hold, &c_period, &c_copy) != 5) c_period = 10;
    if (c_period < 1) c_period = 1;
    CreateThread(NULL, 0, moving_window, NULL, 0, NULL);
}

struct dxs *dxs_open(int how, struct dxs_info *info, long *err)
{
    memset(info, 0, sizeof *info);
    if (InterlockedIncrement(&n_alive) > 1) logf_("STUB: two duplications at once\n");
    Sleep((DWORD)c_open);
    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    POINT z = {0, 0};
    GetMonitorInfoW(MonitorFromPoint(z, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO *)&mi);
    struct dxs *d = calloc(1, sizeof *d);
    if (!d) {
        *err = (long)E_OUTOFMEMORY;
        return NULL;
    }
    memcpy(info->name, mi.szDevice, sizeof info->name);
    d->w = info->w = GetSystemMetrics(SM_CXSCREEN);
    d->h = info->h = GetSystemMetrics(SM_CYSCREEN);
    info->how = how;
    d->lose_at_once = n_open++ < c_losses;
    d->made = d->next = GetTickCount64();
    for (int k = 0; k < DXS_STAGING; k++) d->px[k] = malloc((size_t)d->w * (size_t)d->h * 4);
    *err = 0;
    return d;
}

int dxs_again(struct dxs *d, int how, struct dxs_info *info, long *err)
{
    for (int k = 0; k < DXS_STAGING; k++)
        if (d->mapped[k]) logf_("STUB: made again while mapped\n");
    info->how = how;
    d->acquired = 0;
    d->lose_at_once = n_open++ < c_losses;
    d->made = d->next = GetTickCount64();
    *err = 0;
    return 1;
}

void dxs_close(struct dxs *d)
{
    for (int k = 0; k < DXS_STAGING; k++) {
        if (d->mapped[k]) logf_("STUB: closed while mapped\n");
        if (d->px[k]) memset(d->px[k], 0xEE, (size_t)d->w * (size_t)d->h * 4);
        free(d->px[k]);
    }
    free(d);
    InterlockedDecrement(&n_alive);
}

int dxs_acquire(struct dxs *d, unsigned ms, struct dxs_frame *f, long *err)
{
    memset(f, 0, sizeof *f);
    d->acquired = 0;
    *err = 0;
    ULONGLONG now = GetTickCount64();
    if (d->lose_at_once || (c_hold && now - d->made > (ULONGLONG)c_hold)) {
        if (!d->lose_at_once) c_hold = 0;
        *err = (long)0x887A0026;
        return -1;
    }
    if (now < d->next) {
        ULONGLONG w = d->next - now;
        Sleep((DWORD)(w < ms ? w : ms));
        if (w > ms) return 0;
    }
    now = GetTickCount64();
    if (now < d->next) now = d->next;
    int n = (int)((now - d->next) / (ULONGLONG)c_period) + 1;
    d->next += (ULONGLONG)n * (ULONGLONG)c_period;
    d->colour += n;
    d->acquired = f->image = 1;
    f->present_t = qpc();
    f->acc = (uint32_t)n;
    return 1;
}

int dxs_copy(struct dxs *d, int k)
{
    if (!d->acquired || d->mapped[k]) {
        logf_("STUB: a bad copy\n");
        return 0;
    }
    uint32_t v = 0xffd05000u | (uint32_t)(d->colour & 0xff), *p = (uint32_t *)d->px[k];
    for (int i = 0; i < d->w * d->h; i++) p[i] = v;
    d->ready[k] = GetTickCount64() + (ULONGLONG)c_copy;
    return 1;
}

int dxs_map(struct dxs *d, int k, int wait, const unsigned char **px, size_t *pitch, int *rgba)
{
    ULONGLONG now = GetTickCount64();
    if (d->mapped[k]) logf_("STUB: mapped twice\n");
    if (now < d->ready[k]) {
        if (!wait) return 0;
        Sleep((DWORD)(d->ready[k] - now));
    }
    d->mapped[k] = 1;
    *px = d->px[k];
    *pitch = (size_t)d->w * 4;
    *rgba = 0;
    return 1;
}

void dxs_unmap(struct dxs *d, int k)
{
    if (!d->mapped[k]) logf_("STUB: not mapped\n");
    d->mapped[k] = 0;
}
