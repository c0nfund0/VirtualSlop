/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stub_computenetwork.c - a stand-in for Windows' computenetwork.dll (the
 * Host Compute Network service's client library), for
 * tests/test_hcs_wine.sh, beside stub_computecore.c: it logs each call
 * as one line to %VSLOP_STUB_HCS_LOG% ("hcn-enum-networks FILTER",
 * "hcn-create-endpoint SETTINGS", "hcn-delete-endpoint ID", ...).
 *
 * The one network is the "Default Switch" (and a second one of another
 * name). VSLOP_STUB_HCN: "noswitch" - only the other network, WSL's (a
 * host with the Virtual Machine Platform but not the full Hyper-V feature,
 * as hnsdiag shows it there); "denied" -
 * every call E_ACCESSDENIED; "stale" - listing the endpoints by name finds
 * one a crashed run left. Test code only: never part of a vslop build.
 *
 * vslop's own network (made when there is no Default Switch): its state
 * is shared between vslop processes in the file %VSLOP_STUB_HCN_STATE%:
 * a line "own PREFIX FLAGS" while it exists, one line "ep ID" per endpoint on
 * it. VSLOP_STUB_HCN also: "noswitch-createfail" - HcnCreateNetwork
 * fails; "noswitch-v1" - the schema 2.0 form is refused, the older one
 * taken; "noswitch-clash" - its subnet is 127.0.0.0/24 (the loopback
 * adapter's), every time.
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SWITCH_ID L"c08cb7b8-9b3c-408e-8e30-5e16a3aeb444"
#define OTHER_ID  L"11111111-2222-3333-4444-555555555555"
#define STALE_ID  L"99999999-8888-7777-6666-555555555555"

static void out(const char *what, PCWSTR w)
{
    char path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VSLOP_STUB_HCS_LOG", path, sizeof path);
    if (!n || n >= sizeof path) return;
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    char line[8192];
    int k = snprintf(line, sizeof line, "%s", what);
    if (w && k > 0 && k < (int)sizeof line - 2) {
        line[k++] = ' ';
        int m = WideCharToMultiByte(CP_UTF8, 0, w, -1, line + k, (int)sizeof line - k - 2, NULL, NULL);
        k = m > 0 ? k + m - 1 : k;
    }
    line[k++] = '\n';
    DWORD wr;
    WriteFile(h, line, (DWORD)k, &wr, NULL);
    CloseHandle(h);
}
static int mode(const char *m)
{
    char v[32];
    DWORD n = GetEnvironmentVariableA("VSLOP_STUB_HCN", v, sizeof v);
    if (!strcmp(m, "noswitch")) return n && n < sizeof v && !strncmp(v, "noswitch", 8);
    return n && n < sizeof v && !strcmp(v, m);
}
#define OWN_ID L"5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90"
/* the shared state: "own PREFIX\n" and "ep ID\n" lines */
static int st_read(char *b, size_t n)
{
    char path[MAX_PATH];
    DWORD k = GetEnvironmentVariableA("VSLOP_STUB_HCN_STATE", path, sizeof path);
    b[0] = 0;
    if (!k || k >= sizeof path) return 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 1;
    DWORD got = 0;
    ReadFile(h, b, (DWORD)n - 1, &got, NULL);
    b[got] = 0;
    CloseHandle(h);
    return 1;
}
static void st_write(const char *b)
{
    char path[MAX_PATH];
    DWORD k = GetEnvironmentVariableA("VSLOP_STUB_HCN_STATE", path, sizeof path);
    if (!k || k >= sizeof path) return;
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr;
    WriteFile(h, b, (DWORD)strlen(b), &wr, NULL);
    CloseHandle(h);
}
/* a bounded append: a full buffer stops the stand-in, visibly (a test must not go on with a cut state) */
static void full(const char *what)
{
    fprintf(stderr, "stand-in computenetwork.dll: %s is full\n", what);
    fflush(stderr);
    ExitProcess(70);
}
static void cat(char *b, size_t n, const char *s)
{
    size_t have = strnlen(b, n), add = strlen(s);
    if (have >= n || add >= n - have) full("the state buffer");
    memcpy(b + have, s, add + 1);
}
static void wcat(wchar_t *b, size_t n, const wchar_t *s)
{
    size_t have = wcsnlen(b, n), add = wcslen(s);
    if (have >= n || add >= n - have) full("the endpoint list");
    memcpy(b + have, s, (add + 1) * sizeof *s);
}
static int st_has_own(void) { char b[4096]; st_read(b, sizeof b); return !strncmp(b, "own ", 4) || strstr(b, "\nown "); }
/* drop every line starting with prefix (and, for "own ", the endpoints: a deleted network has none) */
static void st_drop(const char *prefix)
{
    char b[4096], o[4096] = "";
    st_read(b, sizeof b);
    for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n"))
        if (strncmp(l, prefix, strlen(prefix))) { cat(o, sizeof o, l); cat(o, sizeof o, "\n"); }
    st_write(o);
}
static void st_add(const char *line)
{
    char b[4096];
    st_read(b, sizeof b);
    cat(b, sizeof b, line);
    cat(b, sizeof b, "\n");
    st_write(b);
}
static PWSTR dup(const wchar_t *s)
{
    size_t n = (wcslen(s) + 1) * sizeof *s;
    PWSTR d = (PWSTR)CoTaskMemAlloc(n);
    if (d) memcpy(d, s, n);
    return d;
}
static void guid_text(const GUID *g, wchar_t out[40])
{
    swprintf(out, 40, L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g->Data1, g->Data2, g->Data3,
             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static int net_obj[3];   /* the Default Switch, the other (WSL's), vslop's own */
static int ep_obj[64];

__declspec(dllexport) HRESULT WINAPI HcnEnumerateNetworks(PCWSTR q, PWSTR *nets, PWSTR *err)
{
    out("hcn-enum-networks", q);
    *nets = NULL;
    if (err) *err = NULL;
    if (mode("denied")) return E_ACCESSDENIED;
    wchar_t list[256];
    swprintf(list, 256, L"[\"%ls\"%ls%ls%ls%ls]", OTHER_ID, mode("noswitch") ? L"" : L",\"", mode("noswitch") ? L"" : SWITCH_ID,
             mode("noswitch") ? L"" : L"\"", st_has_own() ? L",\"" OWN_ID L"\"" : L"");
    if (q && wcsstr(q, L"Default Switch") && mode("noswitch")) swprintf(list, 256, L"[]");   /* the name filter, as HCN */
    *nets = dup(list);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnCreateNetwork(REFGUID id, PCWSTR settings, void **n, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    out("hcn-create-network", settings);
    if (err) *err = NULL;
    *n = NULL;
    if (mode("noswitch-createfail")) { if (err) *err = dup(L"{\"Error\":\"stand-in: refused\"}"); return E_FAIL; }
    if (mode("noswitch-v1") && wcsstr(settings, L"SchemaVersion")) return E_INVALIDARG;
    if (wcscmp(t, OWN_ID) || !wcsstr(settings, L"\"ICS\"") || !wcsstr(settings, L"\"VirtualSlop\"")) return E_INVALIDARG;
    if (st_has_own()) return (HRESULT)0x803B0013;   /* already there */
    static int tries;
    char line[64];
    const wchar_t *f = wcsstr(settings, L"\"Flags\":");
    snprintf(line, sizeof line, "own %s %d", mode("noswitch-clash") ? "127.0.0.0/24" : tries++ ? "172.29.16.0/20" : "172.20.0.0/20",
             f ? _wtoi(f + 8) : 0);
    st_add(line);   /* first a subnet that clashes with WSL's network: made again */
    *n = &net_obj[2];
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnDeleteNetwork(REFGUID id, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    out("hcn-delete-network", t);
    if (err) *err = NULL;
    if (wcscmp(t, OWN_ID)) return E_ACCESSDENIED;   /* never another's */
    if (mode("noswitch-hang")) Sleep(INFINITE);     /* a Host Network Service that never answers */
    st_drop("own ");
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnOpenNetwork(REFGUID id, void **n, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    out("hcn-open-network", t);
    if (err) *err = NULL;
    *n = NULL;
    if (!wcscmp(t, OWN_ID)) {
        if (!st_has_own()) return (HRESULT)0x803B0002;   /* not found */
        *n = &net_obj[2];
        return S_OK;
    }
    *n = !wcscmp(t, SWITCH_ID) ? &net_obj[0] : &net_obj[1];
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnQueryNetworkProperties(void *n, PCWSTR q, PWSTR *props, PWSTR *err)
{
    (void)q;
    if (err) *err = NULL;
    if (n == &net_obj[2]) {
        char b[4096];
        st_read(b, sizeof b);
        char *o = strstr(b, "own ");
        char pre[40] = "";
        int flags = 0;
        if (o && sscanf(o + 4, "%39s %d", pre, &flags) < 1) pre[0] = 0;   /* "own PREFIX FLAGS" */
        wchar_t j[512];
        swprintf(j, 512, L"{\"ID\":\"%ls\",\"Name\":\"VirtualSlop\",\"Type\":\"ICS\",\"Flags\":%d,\"Ipams\":[{\"Type\":\"Static\",\"Subnets\":[{\"IpAddressPrefix\":\"%hs\"}]}]}",
                 OWN_ID, flags, pre);
        *props = dup(j);
        return S_OK;
    }
    *props = dup(n == &net_obj[0] ? L"{\"ID\":\"" SWITCH_ID L"\",\"Name\":\"Default Switch\",\"Type\":\"ICS\",\"Flags\":11,\"Policies\":[{\"Name\":\"x\"}]}"
                                  : L"{\"ID\":\"" OTHER_ID L"\",\"Name\":\"WSL (Hyper-V firewall)\",\"Type\":\"ICS\",\"Subnets\":[{\"IpAddressPrefix\":\"172.20.0.0/20\"}]}");
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnCloseNetwork(void *n) { (void)n; return S_OK; }
__declspec(dllexport) HRESULT WINAPI HcnCreateEndpoint(void *n, REFGUID id, PCWSTR settings, void **e, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    if (err) *err = NULL;
    *e = NULL;
    if (n != &net_obj[0] && n != &net_obj[2]) return E_INVALIDARG;
    if (n == &net_obj[2] && !wcsstr(settings, OWN_ID)) return E_INVALIDARG;
    out("hcn-create-endpoint", settings);
    out("hcn-endpoint-id", t);
    if (n == &net_obj[2]) {
        char line[64];
        snprintf(line, sizeof line, "ep %ls", t);
        st_add(line);
    }
    *e = &net_obj[1];
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnCloseEndpoint(void *e) { (void)e; return S_OK; }
__declspec(dllexport) HRESULT WINAPI HcnDeleteEndpoint(REFGUID id, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    if (err) *err = NULL;
    out("hcn-delete-endpoint", t);
    char line[64];
    snprintf(line, sizeof line, "ep %ls", t);
    st_drop(line);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnEnumerateEndpoints(PCWSTR q, PWSTR *eps, PWSTR *err)
{
    out("hcn-enum-endpoints", q);
    if (err) *err = NULL;
    *eps = NULL;
    if (mode("denied")) return E_ACCESSDENIED;
    if (mode("stale")) { *eps = dup(L"[\"" STALE_ID L"\"]"); return S_OK; }
    if (q && wcsstr(q, L"\\\"Name\\\"")) { *eps = dup(L"[]"); return S_OK; }   /* by name: none (a crashed run's: "stale") */
    char b[4096];
    wchar_t list[2048] = L"[";
    st_read(b, sizeof b);
    int first = 1;
    for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n"))
        if (!strncmp(l, "ep ", 3)) {
            wchar_t id[40];
            if (!MultiByteToWideChar(CP_UTF8, 0, l + 3, -1, id, 40)) full("an endpoint id");
            if (!first) wcat(list, 2048, L",");
            wcat(list, 2048, L"\"");
            wcat(list, 2048, id);
            wcat(list, 2048, L"\"");
            first = 0;
        }
    wcat(list, 2048, L"]");
    *eps = dup(list);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnOpenEndpoint(REFGUID id, void **e, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    if (err) *err = NULL;
    static wchar_t ids[64][40];
    for (int i = 0; i < 64; i++)
        if (!ids[i][0] || !wcscmp(ids[i], t)) { swprintf(ids[i], 40, L"%ls", t); *e = &ep_obj[i]; return S_OK; }
    return E_OUTOFMEMORY;
}
__declspec(dllexport) HRESULT WINAPI HcnQueryEndpointProperties(void *e, PCWSTR q, PWSTR *props, PWSTR *err)
{
    (void)e; (void)q;
    if (err) *err = NULL;
    /* the stand-in's listed endpoints are all on it; what HNS gives an endpoint (schema 2) */
    if (mode("noswitch-epshape")) {   /* another shape (as a real HNS's may be): no address where vslop looks */
        *props = dup(L"{\"ID\":\"" OWN_ID L"\",\"Name\":\"VirtualSlop-user S-1-5-21-1\",\"Health\":{\"Data\":0},\"S-1-5-21-7\":1}");
        return S_OK;
    }
    *props = dup(L"{\"HostComputeNetwork\":\"" OWN_ID L"\",\"IpConfigurations\":[{\"IpAddress\":\"172.29.16.5\",\"PrefixLength\":20}],"
                 L"\"Dns\":{\"ServerList\":[\"172.29.16.1\"]},\"Routes\":[{\"NextHop\":\"172.29.16.1\",\"DestinationPrefix\":\"0.0.0.0/0\"}],"
                 L"\"Name\":\"VirtualSlop-user S-1-5-21-1\"}");
    return S_OK;
}
