/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * screen_dxgi.c - see screen_dxgi.h.
 *
 * What Microsoft documents and this file follows:
 * - AcquireNextFrame gives DXGI_ERROR_ACCESS_LOST after a desktop switch, a
 *   mode change, and a change to or from another full-screen program; the
 *   interface must then be released and made anew.
 * - DuplicateOutput1 (Windows 10 1703) takes the formats the caller can
 *   read and gives a full-screen program's own buffer without a conversion;
 *   DuplicateOutput converts to BGRA. B8G8R8A8 must be in the list.
 * - ReleaseFrame is best called just before the next AcquireNextFrame:
 *   while no frame is held, Windows copies every desktop update.
 * Not documented: why a new duplication can be lost at once while a
 * full-screen game runs. So both calls are tried in turn (screen_core.c)
 * and the log says which one held.
 */
#define COBJMACROS
#define INITGUID
#include "screen_dup.h"
#include <d3d11.h>
#include <dxgi1_5.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

struct dxs {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutput *out;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *tex;                  /* the acquired frame's picture */
    ID3D11Texture2D *staging[DXS_STAGING];
    DXGI_FORMAT fmt[DXS_STAGING];
    int w, h, held;
    RECT *rects;
    UINT rects_cap; /* bytes */
    unsigned char *shape;
    UINT shape_cap;
};

void dxs_close(struct dxs *d)
{
    if (!d)
        return;
    if (d->tex)
        ID3D11Texture2D_Release(d->tex);
    if (d->held)
        IDXGIOutputDuplication_ReleaseFrame(d->dup);
    for (int k = 0; k < DXS_STAGING; k++)
        if (d->staging[k])
            ID3D11Texture2D_Release(d->staging[k]);
    if (d->dup)
        IDXGIOutputDuplication_Release(d->dup);
    if (d->out)
        IDXGIOutput_Release(d->out);
    if (d->ctx)
        ID3D11DeviceContext_Release(d->ctx);
    if (d->dev)
        ID3D11Device_Release(d->dev);
    free(d->rects);
    free(d->shape);
    free(d);
}

/* The output holding the desktop's origin (the primary) and its adapter. */
static IDXGIOutput *primary_output(IDXGIAdapter1 **adapter, struct dxs_info *info)
{
    IDXGIFactory1 *fac = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac)))
        return NULL;
    IDXGIAdapter1 *ad = NULL;
    IDXGIOutput *out = NULL;
    for (UINT i = 0; !out && IDXGIFactory1_EnumAdapters1(fac, i, &ad) == S_OK; i++) {
        IDXGIOutput *o = NULL;
        for (UINT j = 0; IDXGIAdapter1_EnumOutputs(ad, j, &o) == S_OK; j++) {
            DXGI_OUTPUT_DESC od;
            IDXGIOutput_GetDesc(o, &od);
            const RECT *r = &od.DesktopCoordinates;
            if (od.AttachedToDesktop && r->left <= 0 && r->top <= 0 && r->right > 0 && r->bottom > 0) {
                out = o;
                info->x = r->left;
                info->y = r->top;
                info->w = r->right - r->left;
                info->h = r->bottom - r->top;
                wcsncpy(info->name, od.DeviceName, 31);
                info->name[31] = 0;
                DXGI_ADAPTER_DESC1 ds;
                IDXGIAdapter1_GetDesc1(ad, &ds);
                logf_("output %ls on adapter %ls, %dx%d\n", od.DeviceName, ds.Description, info->w, info->h);
                break;
            }
            IDXGIOutput_Release(o);
        }
        if (!out)
            IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(fac);
    *adapter = ad;
    return out;
}

static HRESULT duplicate(struct dxs *d, IDXGIOutput *out, struct dxs_info *info, int how)
{
    HRESULT hr = E_NOINTERFACE;
    IDXGIOutput5 *o5 = NULL;
    info->how = 0;
    if (how && SUCCEEDED(IDXGIOutput_QueryInterface(out, &IID_IDXGIOutput5, (void **)&o5))) {
        /* only what the packing reads without a loss: Windows converts the rest */
        static const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM};
        hr = IDXGIOutput5_DuplicateOutput1(o5, (IUnknown *)d->dev, 0, 2, fmts, &d->dup);
        IDXGIOutput5_Release(o5);
        if (SUCCEEDED(hr)) {
            info->how = 1;
            return hr;
        }
        logf_("DuplicateOutput1: 0x%08lX: DuplicateOutput instead\n", (unsigned long)hr);
    }
    IDXGIOutput1 *o1 = NULL;
    hr = IDXGIOutput_QueryInterface(out, &IID_IDXGIOutput1, (void **)&o1);
    if (SUCCEEDED(hr)) {
        hr = IDXGIOutput1_DuplicateOutput(o1, (IUnknown *)d->dev, &d->dup);
        IDXGIOutput1_Release(o1);
    }
    return hr;
}

struct dxs *dxs_open(int how, struct dxs_info *info, long *err)
{
    memset(info, 0, sizeof *info);
    *err = DXGI_ERROR_NOT_FOUND;
    IDXGIAdapter1 *ad = NULL;
    IDXGIOutput *out = primary_output(&ad, info);
    if (!out)
        return NULL;
    struct dxs *d = calloc(1, sizeof *d);
    HRESULT hr = E_OUTOFMEMORY;
    if (d)
        hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
                               &d->dev, NULL, &d->ctx);
    IDXGIAdapter1_Release(ad);
    if (SUCCEEDED(hr))
        hr = duplicate(d, out, info, how);
    if (d)
        d->out = out;
    else
        IDXGIOutput_Release(out);
    *err = hr;
    if (FAILED(hr)) {
        dxs_close(d);
        return NULL;
    }
    d->w = info->w;
    d->h = info->h;
    /* one copy a frame, before a game's queued work: the highest relative
     * priority (documented as -7..7; what it does in a GPU partition is not) */
    IDXGIDevice *xd = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void **)&xd))) {
        HRESULT pr = IDXGIDevice_SetGPUThreadPriority(xd, 7);
        if (FAILED(pr))
            logf_("SetGPUThreadPriority: 0x%08lX\n", (unsigned long)pr);
        IDXGIDevice_Release(xd);
    }
    DXGI_OUTDUPL_DESC dd;
    memset(&dd, 0, sizeof dd);
    IDXGIOutputDuplication_GetDesc(d->dup, &dd);
    logf_("%s: made, %ux%u, format %d, rotation %d%s\n", info->how ? "DuplicateOutput1" : "DuplicateOutput",
          dd.ModeDesc.Width, dd.ModeDesc.Height, (int)dd.ModeDesc.Format, (int)dd.Rotation,
          dd.DesktopImageInSystemMemory ? ", picture in system memory" : "");
    return d;
}

int dxs_again(struct dxs *d, int how, struct dxs_info *info, long *err)
{
    if (d->tex)
        ID3D11Texture2D_Release(d->tex);
    d->tex = NULL;
    if (d->held)
        IDXGIOutputDuplication_ReleaseFrame(d->dup);
    d->held = 0;
    if (d->dup)
        IDXGIOutputDuplication_Release(d->dup);
    d->dup = NULL;
    HRESULT hr = duplicate(d, d->out, info, how);
    *err = hr;
    return SUCCEEDED(hr);
}

static void frame_rects(struct dxs *d, UINT bytes, struct dxs_frame *f)
{
    if (bytes > d->rects_cap) {
        free(d->rects);
        d->rects = malloc(bytes);
        d->rects_cap = d->rects ? bytes : 0;
    }
    if (!d->rects)
        return;
    int nr = 0;
    UINT got = 0;
    /* move rectangles: their destinations changed too */
    DXGI_OUTDUPL_MOVE_RECT *mv = (DXGI_OUTDUPL_MOVE_RECT *)d->rects;
    if (SUCCEEDED(IDXGIOutputDuplication_GetFrameMoveRects(d->dup, d->rects_cap, mv, &got))) {
        int nm = (int)(got / sizeof *mv);
        for (int i = 0; i < nm; i++) { /* in place: RECT is smaller */
            RECT dst = mv[i].DestinationRect;
            d->rects[nr++] = dst;
        }
    }
    UINT left = d->rects_cap - (UINT)nr * (UINT)sizeof(RECT);
    if (SUCCEEDED(IDXGIOutputDuplication_GetFrameDirtyRects(d->dup, left, d->rects + nr, &got)))
        nr += (int)(got / sizeof(RECT));
    f->rects = d->rects;
    f->nr = nr;
}

static void frame_shape(struct dxs *d, UINT bytes, struct dxs_frame *f)
{
    if (bytes > FV_MAX_SHAPE)
        return;
    if (bytes > d->shape_cap) {
        free(d->shape);
        d->shape = malloc(bytes);
        d->shape_cap = d->shape ? bytes : 0;
        if (!d->shape)
            return;
    }
    UINT got = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO si;
    if (FAILED(IDXGIOutputDuplication_GetFramePointerShape(d->dup, d->shape_cap, d->shape, &got, &si)))
        return;
    if ((uint64_t)si.Pitch * si.Height > got)
        return;
    struct fv_shape s = {si.Type, si.Width, si.Height, si.Pitch, si.HotSpot.x, si.HotSpot.y};
    f->shape = s;
    f->shape_px = d->shape;
    f->shape_n = (size_t)si.Pitch * si.Height;
}

int dxs_acquire(struct dxs *d, unsigned ms, struct dxs_frame *f, long *err)
{
    memset(f, 0, sizeof *f);
    if (d->tex)
        ID3D11Texture2D_Release(d->tex);
    d->tex = NULL;
    if (d->held) {
        d->held = 0;
        IDXGIOutputDuplication_ReleaseFrame(d->dup);
    }
    DXGI_OUTDUPL_FRAME_INFO fi;
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(d->dup, ms, &fi, &res);
    *err = hr;
    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return 0;
    if (FAILED(hr))
        return -1;
    d->held = 1;
    if (fi.LastMouseUpdateTime.QuadPart) {
        f->pointer = 1;
        f->ptr.x = fi.PointerPosition.Position.x;
        f->ptr.y = fi.PointerPosition.Position.y;
        f->ptr.visible = (uint32_t)fi.PointerPosition.Visible;
        if (fi.PointerShapeBufferSize)
            frame_shape(d, fi.PointerShapeBufferSize, f);
    }
    if (fi.LastPresentTime.QuadPart && fi.TotalMetadataBufferSize) {
        f->image = 1;
        f->present_t = (uint64_t)fi.LastPresentTime.QuadPart;
        f->acc = fi.AccumulatedFrames;
        frame_rects(d, fi.TotalMetadataBufferSize, f);
        if (FAILED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&d->tex)))
            d->tex = NULL;
    }
    IDXGIResource_Release(res);
    return 1;
}

int dxs_copy(struct dxs *d, int k)
{
    if (!d->tex)
        return 0;
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D_GetDesc(d->tex, &td);
    if ((int)td.Width != d->w || (int)td.Height != d->h || /* a rotated output: GDI shows it */
        (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM && td.Format != DXGI_FORMAT_R8G8B8A8_UNORM)) {
        logf_("a frame of %ux%u, format %d: not usable\n", td.Width, td.Height, (int)td.Format);
        return 0;
    }
    if (d->staging[k] && d->fmt[k] != td.Format) {
        ID3D11Texture2D_Release(d->staging[k]);
        d->staging[k] = NULL;
    }
    if (!d->staging[k]) {
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        HRESULT hr = ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &d->staging[k]);
        if (FAILED(hr)) {
            logf_("staging texture: 0x%08lX\n", (unsigned long)hr);
            d->staging[k] = NULL;
            return 0;
        }
        d->fmt[k] = td.Format;
    }
    ID3D11DeviceContext_CopyResource(d->ctx, (ID3D11Resource *)d->staging[k], (ID3D11Resource *)d->tex);
    ID3D11DeviceContext_Flush(d->ctx);
    return 1;
}

int dxs_map(struct dxs *d, int k, int wait, const unsigned char **px, size_t *pitch, int *rgba)
{
    D3D11_MAPPED_SUBRESOURCE ms;
    HRESULT hr = ID3D11DeviceContext_Map(d->ctx, (ID3D11Resource *)d->staging[k], 0, D3D11_MAP_READ,
                                         wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
        return 0;
    if (FAILED(hr)) {
        logf_("Map: 0x%08lX\n", (unsigned long)hr);
        return -1;
    }
    *px = ms.pData;
    *pitch = ms.RowPitch;
    *rgba = d->fmt[k] == DXGI_FORMAT_R8G8B8A8_UNORM;
    return 1;
}

void dxs_unmap(struct dxs *d, int k)
{
    ID3D11DeviceContext_Unmap(d->ctx, (ID3D11Resource *)d->staging[k], 0);
}
