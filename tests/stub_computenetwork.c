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
    return n && n < sizeof v && !strcmp(v, m);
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

static int net_obj[2];

__declspec(dllexport) HRESULT WINAPI HcnEnumerateNetworks(PCWSTR q, PWSTR *nets, PWSTR *err)
{
    out("hcn-enum-networks", q);
    *nets = NULL;
    if (err) *err = NULL;
    if (mode("denied")) return E_ACCESSDENIED;
    *nets = dup(mode("noswitch") ? L"[\"" OTHER_ID L"\"]" : L"[\"" OTHER_ID L"\",\"" SWITCH_ID L"\"]");
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnOpenNetwork(REFGUID id, void **n, PWSTR *err)
{
    wchar_t t[40];
    guid_text(id, t);
    out("hcn-open-network", t);
    if (err) *err = NULL;
    *n = !wcscmp(t, SWITCH_ID) ? &net_obj[0] : &net_obj[1];
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnQueryNetworkProperties(void *n, PCWSTR q, PWSTR *props, PWSTR *err)
{
    (void)q;
    if (err) *err = NULL;
    *props = dup(n == &net_obj[0] ? L"{\"ID\":\"" SWITCH_ID L"\",\"Name\":\"Default Switch\",\"Type\":\"ICS\",\"Policies\":[{\"Name\":\"x\"}]}"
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
    if (n != &net_obj[0]) return E_INVALIDARG;
    out("hcn-create-endpoint", settings);
    out("hcn-endpoint-id", t);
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
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcnEnumerateEndpoints(PCWSTR q, PWSTR *eps, PWSTR *err)
{
    out("hcn-enum-endpoints", q);
    if (err) *err = NULL;
    *eps = NULL;
    if (mode("denied")) return E_ACCESSDENIED;
    *eps = dup(mode("stale") ? L"[\"" STALE_ID L"\"]" : L"[]");
    return S_OK;
}
