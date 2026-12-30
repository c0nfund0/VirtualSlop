/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * relay_control.c - test1-relay-control (docs/GPUP_PLAN.md): a known-good
 * D3D11 workload of our own on the host's GPU, run either unmodified
 * (--direct) or with its D3DKMT calls carried by vslop's GPU-P relay
 * (--relay=GROUP, relay_hook_win.h): does the relay carry valid work?
 *
 * The workload: a 64x64 RGBA8 render target cleared to a known colour,
 * two triangles drawn over its left half when a shader compiler is at
 * hand (d3dcompiler_47.dll), copied to a staging texture, mapped, and
 * every pixel checked. Output: RESULT/RELAY/SUBMIT lines on stdout and
 * in the log; exit 0 PASS, 1 wrong pixels, 2 could not run, 3 the device
 * was removed.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "relay_hook_win.h"

#define W 64
#define H 64
static const uint8_t CLEAR[4] = { 32, 96, 160, 255 };
static const uint8_t DRAWN[4] = { 255, 0, 0, 255 };
static FILE *lg;

static void say(const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fputs(b, stdout);
    fflush(stdout);
    if (lg && lg != stdout) { fputs(b, lg); fflush(lg); }
}
static void usage(void)
{
    puts("gpup-relay-control: test1-relay-control (docs/GPUP_PLAN.md)\n"
         "  --direct              the D3D11 workload unmodified (the baseline)\n"
         "  --relay[=GROUP]       its D3DKMT calls through vslop's relay: none, adapter, device, alloc, sync,\n"
         "                        submit (default; each group includes the ones before it)\n"
         "  --adapter=HI:LO       the adapter by LUID (hex, as logged); default: the first NVIDIA one,\n"
         "  --name=TEXT           or the first whose description contains TEXT\n"
         "  --log=FILE            the call log (default: stdout only)\n"
         "  --loops=N             clear, draw, read back N times (1..20, default 2)\n"
         "  --qai-passthrough=T   QueryAdapterInfo types (comma separated, e.g. 48) sent to the host directly\n"
         "                        even when adapter is relayed\n"
         "  --escpid=on           keep the relay's escape process-id rewrite (as run 1; default off here)\n"
         "Save your work first: a bad submission can reset the display driver.");
}

/* environment that would change what the relay does: dropped, said so */
static void clear_gpup_env(void)
{
    char *env = GetEnvironmentStringsA(), names[64][96];
    int n = 0;
    for (char *e = env; e && *e && n < 64; e += strlen(e) + 1)
        if (!strncmp(e, "VSLOP_GPUP_", 11)) {
            size_t k = strcspn(e, "=");
            if (k < sizeof names[0]) { memcpy(names[n], e, k); names[n][k] = 0; n++; }
        }
    if (env) FreeEnvironmentStringsA(env);
    for (int i = 0; i < n; i++) {
        char s[100];
        snprintf(s, sizeof s, "%s=", names[i]);
        _putenv(s);
        say("note: %s was set in the environment: removed (the test sets the relay's switches itself)\n", names[i]);
    }
}

static IDXGIAdapter1 *pick_adapter(const char *luid, const char *name, LUID *out)
{
    IDXGIFactory1 *f = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f))) { say("FAIL: CreateDXGIFactory1\n"); return NULL; }
    unsigned long hi = 0, lo = 0;
    int by_luid = luid && sscanf(luid, "%lx:%lx", &hi, &lo) == 2;
    IDXGIAdapter1 *a = NULL, *pick = NULL;
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        IDXGIAdapter1_GetDesc1(a, &d);
        char nm[128];
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, nm, sizeof nm, NULL, NULL);
        say("adapter %u: %08lX:%08lX vendor 0x%04X device 0x%04X %u MB %s, \"%s\"\n", i, (unsigned long)d.AdapterLuid.HighPart,
            (unsigned long)d.AdapterLuid.LowPart, d.VendorId, d.DeviceId, (unsigned)(d.DedicatedVideoMemory >> 20),
            (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "software" : "hardware", nm);
        int take = by_luid ? (unsigned long)d.AdapterLuid.HighPart == hi && d.AdapterLuid.LowPart == lo :
                   name ? strstr(nm, name) != NULL : d.VendorId == 0x10DE;
        if (take && !pick) { pick = a; *out = d.AdapterLuid; continue; }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
    if (!pick) say("FAIL: no adapter %s%s\n", by_luid ? "with LUID " : name ? "named " : "from NVIDIA (vendor 0x10DE)", by_luid ? luid : name ? name : "");
    return pick;
}

typedef HRESULT (WINAPI *CompileFn)(LPCVOID, SIZE_T, LPCSTR, const void *, void *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
static const char VS[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p[6] = { float2(-1,-1), float2(-1,1), float2(0,1), float2(-1,-1), float2(0,1), float2(0,-1) };\n"
    "  return float4(p[id], 0, 1);\n}\n";
static const char PS[] = "float4 main() : SV_Target { return float4(1, 0, 0, 1); }\n";
/* the two shaders, or 0 (no compiler: the clear alone is checked) */
static int shaders(ID3D11Device *dev, ID3D11VertexShader **vs, ID3D11PixelShader **ps)
{
    HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, 0x800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    CompileFn cf = m ? (CompileFn)(void (*)(void))GetProcAddress(m, "D3DCompile") : NULL;
    if (!cf) { say("note: no d3dcompiler_47.dll: the triangles are skipped, the clear alone is checked\n"); return 0; }
    ID3DBlob *bv = NULL, *bp = NULL, *e = NULL;
    HRESULT h1 = cf(VS, sizeof VS - 1, "vs", NULL, NULL, "main", "vs_4_0", 0, 0, &bv, &e);
    if (e) ID3D10Blob_Release(e), e = NULL;
    HRESULT h2 = cf(PS, sizeof PS - 1, "ps", NULL, NULL, "main", "ps_4_0", 0, 0, &bp, &e);
    if (e) ID3D10Blob_Release(e);
    int ok = SUCCEEDED(h1) && SUCCEEDED(h2) &&
             SUCCEEDED(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(bv), ID3D10Blob_GetBufferSize(bv), NULL, vs)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(bp), ID3D10Blob_GetBufferSize(bp), NULL, ps));
    if (bv) ID3D10Blob_Release(bv);
    if (bp) ID3D10Blob_Release(bp);
    if (!ok) say("note: the shaders did not compile or load (0x%08lX, 0x%08lX): the clear alone is checked\n", (unsigned long)h1, (unsigned long)h2);
    return ok;
}

/* one round: clear, draw, copy, map, check. Returns the wrong pixels (-1: could not run) */
static long round_once(ID3D11Device *dev, ID3D11DeviceContext *cx, ID3D11VertexShader *vs, ID3D11PixelShader *ps, unsigned r, long *okp)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = NULL, *st = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &st);
    if (FAILED(hr)) { say("FAIL: round %u: textures 0x%08lX\n", r, (unsigned long)hr); return -1; }
    const float c[4] = { CLEAR[0] / 255.0f, CLEAR[1] / 255.0f, CLEAR[2] / 255.0f, CLEAR[3] / 255.0f };
    ID3D11DeviceContext_ClearRenderTargetView(cx, rtv, c);
    if (vs && ps) {
        D3D11_VIEWPORT vp = { 0, 0, W, H, 0, 1 };
        ID3D11DeviceContext_OMSetRenderTargets(cx, 1, &rtv, NULL);
        ID3D11DeviceContext_RSSetViewports(cx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(cx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetInputLayout(cx, NULL);
        ID3D11DeviceContext_VSSetShader(cx, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(cx, ps, NULL, 0);
        ID3D11DeviceContext_Draw(cx, 6, 0);
    }
    ID3D11DeviceContext_CopyResource(cx, (ID3D11Resource *)st, (ID3D11Resource *)rt);
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ID3D11DeviceContext_Map(cx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m);
    long bad = 0, ok = 0;
    if (FAILED(hr)) { say("FAIL: round %u: Map 0x%08lX\n", r, (unsigned long)hr); bad = -1; }
    else {
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++) {
                const uint8_t *px = (const uint8_t *)m.pData + (size_t)y * m.RowPitch + 4u * x;
                const uint8_t *want = vs && ps && x < W / 2 ? DRAWN : CLEAR;
                if (!memcmp(px, want, 4)) { ok++; continue; }
                if (!bad++) say("round %u: first wrong pixel (%u,%u): %u %u %u %u, expected %u %u %u %u\n", r, x, y, px[0], px[1], px[2], px[3],
                                want[0], want[1], want[2], want[3]);
            }
        ID3D11DeviceContext_Unmap(cx, (ID3D11Resource *)st, 0);
    }
    ID3D11DeviceContext_OMSetRenderTargets(cx, 0, NULL, NULL);
    ID3D11RenderTargetView_Release(rtv);
    ID3D11Texture2D_Release(rt);
    ID3D11Texture2D_Release(st);
    *okp += ok;
    return bad;
}

int main(int argc, char **argv)
{
    int relay = 0, level = RG_SUBMIT, loops = 2;
    const char *luid = NULL, *name = NULL, *logp = NULL, *qpass = NULL;
    int escpid = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--direct")) relay = 0;
        else if (!strcmp(a, "--relay")) { relay = 1; level = RG_SUBMIT; }
        else if (!strncmp(a, "--relay=", 8)) {
            relay = 1; level = -1;
            for (int g = RG_NONE; g < RG_COUNT; g++) if (!strcmp(a + 8, rh_group_names[g])) level = g;
            if (level < 0) { usage(); return 2; }
        } else if (!strncmp(a, "--adapter=", 10)) luid = a + 10;
        else if (!strncmp(a, "--name=", 7)) name = a + 7;
        else if (!strncmp(a, "--log=", 6)) logp = a + 6;
        else if (!strncmp(a, "--qai-passthrough=", 18)) qpass = a + 18;
        else if (!strcmp(a, "--escpid=on")) escpid = 1;
        else if (!strcmp(a, "--escpid=off")) escpid = 0;
        else if (!strncmp(a, "--loops=", 8)) { loops = atoi(a + 8); if (loops < 1 || loops > 20) { usage(); return 2; } }
        else { usage(); return 2; }
    }
    if (argc < 2) { usage(); return 2; }
    if (logp && !(lg = fopen(logp, "w"))) { printf("FAIL: cannot write the log %s\n", logp); return 2; }
    char mode[96];
    if (relay)
        snprintf(mode, sizeof mode, "relay=%s%s%s%s", rh_group_names[level], escpid ? ",escpid" : "", qpass ? ",qai-passthrough=" : "", qpass ? qpass : "");
    else snprintf(mode, sizeof mode, "direct");
    say("gpup-relay-control: mode %s. Save your work first: a bad submission can reset the display driver.\n", mode);
    clear_gpup_env();
    LUID l;
    memset(&l, 0, sizeof l);
    IDXGIAdapter1 *ad = pick_adapter(luid, name, &l);
    if (!ad) { say("RESULT: mode=%s SETUP-FAIL (no adapter)\n", mode); return 2; }
    say("using adapter %08lX:%08lX\n", (unsigned long)l.HighPart, (unsigned long)l.LowPart);
    if (relay) {
        char err[300];
        rh_options(escpid, qpass);
        if (rh_start((uint32_t)l.HighPart, l.LowPart, level, lg ? lg : stdout, err, sizeof err)) {
            say("RESULT: mode=%s SETUP-FAIL (the relay did not start: %s)\n", mode, err);
            return 2;
        }
    }
    static const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *cx = NULL;
    D3D_FEATURE_LEVEL got = 0;
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, fls, 4, D3D11_SDK_VERSION, &dev, &got, &cx);
    if (hr == E_INVALIDARG) hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, fls + 1, 3, D3D11_SDK_VERSION, &dev, &got, &cx);
    if (relay) rh_rescan();   /* the user-mode driver, if loaded some other way */
    int code = 0;
    long bad = 0, ok = 0;
    unsigned rounds = 0;
    int drew = 0;
    if (FAILED(hr)) {
        say("D3D11CreateDevice: 0x%08lX\n", (unsigned long)hr);
        code = 2;
    } else {
        say("D3D11CreateDevice: feature level 0x%X\n", (unsigned)got);
        ID3D11VertexShader *vs = NULL;
        ID3D11PixelShader *ps = NULL;
        drew = shaders(dev, &vs, &ps);
        for (int r = 0; r < loops; r++) {
            long b = round_once(dev, cx, drew ? vs : NULL, drew ? ps : NULL, (unsigned)r, &ok);
            if (b < 0) { code = 2; break; }
            bad += b;
            rounds++;
        }
        HRESULT rm = ID3D11Device_GetDeviceRemovedReason(dev);
        if (rm != S_OK) { say("the device was removed: 0x%08lX\n", (unsigned long)rm); code = 3; }
        else if (!code && bad) code = 1;
        if (vs) ID3D11VertexShader_Release(vs);
        if (ps) ID3D11PixelShader_Release(ps);
        ID3D11DeviceContext_ClearState(cx);
        ID3D11DeviceContext_Flush(cx);
        ID3D11DeviceContext_Release(cx);
        ID3D11Device_Release(dev);
    }
    IDXGIAdapter1_Release(ad);
    static const char *const word[] = { "PASS", "FAIL", "SETUP-FAIL", "DEVICE-REMOVED" };
    say("RESULT: mode=%s %s pixels ok %ld wrong %ld (%u round(s) of %u, %s) D3D11CreateDevice 0x%08lX\n", mode, word[code], ok, bad, rounds,
        (unsigned)(W * H), drew ? "clear + triangles" : "clear only", (unsigned long)hr);
    if (relay) {
        rh_stop();
        int first = rh_summary(stdout);
        if (lg) rh_summary(lg);
        say("FIRST-REFUSED-GROUP: %s\n", first ? rh_group_names[first] : "none");
        if (level >= RG_SUBMIT && !rh_submissions())
            say("NOTE: no D3DKMTSubmitCommand passed the hooks: the submit step is INCONCLUSIVE (see the import lines in the log)\n");
    }
    if (lg) fclose(lg);
    return code;
}
