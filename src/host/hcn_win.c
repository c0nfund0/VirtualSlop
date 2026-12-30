/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hcn_win.c - an HCS VM's network adapter (docs/HCS_ENGINE.md "Network"):
 * an endpoint on Hyper-V's "Default Switch" (its NAT), made through the
 * Host Compute Network service (computenetwork.dll) before the compute
 * system is created, named in its Devices.NetworkAdapters, and deleted
 * when the VM is off - on every way out, the error paths' die() included
 * (vslop_exit() calls hcn_exit()). Hyper-V's VM worker serves the
 * synthetic NIC (netvsc in the guest); vslop carries none of the VM's
 * packets (docs/BRIDGED_NET.md: an HCN endpoint is only for a VM Hyper-V
 * runs).
 *
 * The endpoint's name is HCS_EP_PREFIX + 16 hex digits of the VM's disk
 * path (hcs_endpoint_name()): one per VM, recognisable, so an endpoint a
 * crashed run left behind is found by that name and deleted at the next
 * start; another VM's endpoints are never touched.
 *
 * Failures (no Default Switch, HCN refusing, an old Windows): said once,
 * and the VM starts without a network.
 *
 * Untrusted: nothing from the guest. HCN's answers are the system
 * service's JSON, read with hcs_json_str()/hcs_json_ids() (bounded).
 */
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host/hcs_win.h"
#include "core/hcs_doc.h"
#include "core/json_w.h"
#include "core/log.h"

typedef void *HCN_NETWORK;
typedef void *HCN_ENDPOINT;
static struct {
    HRESULT (WINAPI *EnumNetworks)(PCWSTR query, PWSTR *networks, PWSTR *err);
    HRESULT (WINAPI *OpenNetwork)(REFGUID id, HCN_NETWORK *n, PWSTR *err);
    HRESULT (WINAPI *QueryNetwork)(HCN_NETWORK n, PCWSTR query, PWSTR *props, PWSTR *err);
    HRESULT (WINAPI *CloseNetwork)(HCN_NETWORK n);
    HRESULT (WINAPI *CreateEndpoint)(HCN_NETWORK n, REFGUID id, PCWSTR settings, HCN_ENDPOINT *e, PWSTR *err);
    HRESULT (WINAPI *CloseEndpoint)(HCN_ENDPOINT e);
    HRESULT (WINAPI *DeleteEndpoint)(REFGUID id, PWSTR *err);
    HRESULT (WINAPI *EnumEndpoints)(PCWSTR query, PWSTR *endpoints, PWSTR *err);
} hcn;

static GUID hcn_ep;              /* the endpoint this run made */
static volatile LONG hcn_have;   /* 1: hcn_ep exists */

static char *hcn_utf8(PCWSTR w)
{
    if (!w) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = n > 0 ? malloc((size_t)n) : NULL;
    if (s && WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) != n) { free(s); s = NULL; }
    return s;
}
static wchar_t *hcn_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) { free(w); w = NULL; }
    return w;
}
/* HCN's strings are the caller's to free (CoTaskMemFree) */
static void hcn_free(PWSTR *s)
{
    if (*s) CoTaskMemFree(*s);
    *s = NULL;
}
static int hcn_guid(const char *text, GUID *g)
{
    wchar_t w[48];
    if (strlen(text) != 36) return 0;
    _snwprintf(w, 47, L"{%hs}", text);
    w[47] = 0;
    return SUCCEEDED(CLSIDFromString(w, g));
}
static void hcn_guid_text(const GUID *g, char out[40])
{
    snprintf(out, 40, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g->Data1, g->Data2, g->Data3,
             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static int hcn_load(char *why, size_t n)
{
    if (hcn.EnumNetworks) return 1;
    HMODULE m = LoadLibraryExW(L"computenetwork.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) { snprintf(why, n, "computenetwork.dll is not on this Windows (the Hyper-V feature brings it)"); return 0; }
    struct { void **slot; const char *name; } want[] = {
        { (void **)&hcn.EnumNetworks, "HcnEnumerateNetworks" }, { (void **)&hcn.OpenNetwork, "HcnOpenNetwork" },
        { (void **)&hcn.QueryNetwork, "HcnQueryNetworkProperties" }, { (void **)&hcn.CloseNetwork, "HcnCloseNetwork" },
        { (void **)&hcn.CreateEndpoint, "HcnCreateEndpoint" }, { (void **)&hcn.CloseEndpoint, "HcnCloseEndpoint" },
        { (void **)&hcn.DeleteEndpoint, "HcnDeleteEndpoint" }, { (void **)&hcn.EnumEndpoints, "HcnEnumerateEndpoints" },
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        *want[i].slot = (void *)GetProcAddress(m, want[i].name);
        if (!*want[i].slot) {
            memset(&hcn, 0, sizeof hcn);
            snprintf(why, n, "this Windows's computenetwork.dll has no %s", want[i].name);
            return 0;
        }
    }
    return 1;
}

/* an HRESULT as words (access denied: who may) */
static void hcn_why(const char *what, HRESULT hr, PWSTR rec, char *why, size_t n)
{
    char *r = hcn_utf8(rec);
    if (hr == E_ACCESSDENIED)
        snprintf(why, n, "%s: access denied (the Host Network Service takes administrators and members of \"Hyper-V "
                 "Administrators\")", what);
    else snprintf(why, n, "%s: 0x%08lX%s%.200s", what, (unsigned long)hr, r && *r ? ": " : "", r ? r : "");
    free(r);
}

/* the ids (JSON array of GUID strings) of what fn finds with a filter on
 * the name; -1 with why */
static int hcn_enum(HRESULT (WINAPI *fn)(PCWSTR, PWSTR *, PWSTR *), const char *filter_name, char ids[][40], int max,
                    const char *what, char *why, size_t n)
{
    JsonW f, q;
    jw_init(&f);
    jw_obj(&f);
    jw_key(&f, "Name"); jw_str(&f, filter_name);
    jw_end(&f);
    jw_init(&q);
    jw_obj(&q);
    jw_key(&q, "SchemaVersion"); jw_obj(&q); jw_key(&q, "Major"); jw_int(&q, 2); jw_key(&q, "Minor"); jw_int(&q, 0); jw_end(&q);
    jw_key(&q, "Flags"); jw_int(&q, 0);
    jw_key(&q, "Filter"); jw_str(&q, jw_text(&f));
    jw_end(&q);
    jw_free(&f);
    wchar_t *wq = hcn_wide(jw_text(&q));
    jw_free(&q);
    PWSTR out = NULL, rec = NULL;
    HRESULT hr = wq ? fn(wq, &out, &rec) : E_OUTOFMEMORY;
    free(wq);
    int k = -1;
    if (FAILED(hr)) hcn_why(what, hr, rec, why, n);
    else {
        char *j = hcn_utf8(out);
        k = j ? hcs_json_ids(j, ids, max) : 0;
        free(j);
    }
    hcn_free(&out);
    hcn_free(&rec);
    return k;
}

/* the network's Name (1 = read) */
static int hcn_network_name(const char *id, char *name, size_t n)
{
    GUID g;
    HCN_NETWORK h = NULL;
    PWSTR props = NULL, rec = NULL;
    int ok = 0;
    if (!hcn_guid(id, &g) || FAILED(hcn.OpenNetwork(&g, &h, &rec))) goto out;
    hcn_free(&rec);
    if (SUCCEEDED(hcn.QueryNetwork(h, L"{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Flags\":0}", &props, &rec))) {
        char *j = hcn_utf8(props);
        ok = j && hcs_json_str(j, "Name", name, n);
        free(j);
    }
    hcn.CloseNetwork(h);
out:
    hcn_free(&props);
    hcn_free(&rec);
    return ok;
}

int hcn_endpoint_make(const char *seed, const char *mac, char endpoint_id[40], char *why, size_t n)
{
    char ids[16][40], ep_name[64];
    endpoint_id[0] = 0;
    if (!hcn_load(why, n)) return 0;
    hcs_endpoint_name(seed, ep_name, sizeof ep_name);
    /* a crashed run's endpoint of this VM: deleted (by its name only) */
    int k = hcn_enum(hcn.EnumEndpoints, ep_name, ids, 16, "listing the endpoints", why, n);
    for (int i = 0; i < k; i++) {
        GUID g;
        PWSTR rec = NULL;
        if (hcn_guid(ids[i], &g) && SUCCEEDED(hcn.DeleteEndpoint(&g, &rec)))
            vlog(LOG_NOTE, "-engine hcs: deleted the network endpoint %s an earlier run left", ids[i]);
        hcn_free(&rec);
    }
    /* the Default Switch, by its name (its id is not a promise) */
    k = hcn_enum(hcn.EnumNetworks, HCS_NET_SWITCH, ids, 16, "looking for the Default Switch", why, n);
    if (k < 0) return 0;
    const char *net = NULL;
    char name[128];
    for (int i = 0; i < k && !net; i++)
        if (hcn_network_name(ids[i], name, sizeof name) && !strcmp(name, HCS_NET_SWITCH)) net = ids[i];
    if (!net) {
        snprintf(why, n, "Hyper-V's \"" HCS_NET_SWITCH "\" network is not on this computer. It comes only with the full Hyper-V "
                 "feature (Windows Features > Hyper-V, on Windows Pro, Enterprise or Education); the Virtual Machine Platform, which "
                 "is all HCS VMs need, does not bring it (WSL's network is its own and not used)");
        return 0;
    }
    GUID ng, eg;
    HCN_NETWORK h = NULL;
    HCN_ENDPOINT e = NULL;
    PWSTR rec = NULL;
    HRESULT hr;
    if (!hcn_guid(net, &ng)) { snprintf(why, n, "the Default Switch's id %s is not a GUID", net); return 0; }
    if (FAILED(hr = hcn.OpenNetwork(&ng, &h, &rec))) { hcn_why("opening the Default Switch", hr, rec, why, n); hcn_free(&rec); return 0; }
    hcn_free(&rec);
    JsonW w;
    jw_init(&w);
    int ok = hcs_doc_endpoint(&w, net, ep_name, mac);
    wchar_t *ws = ok ? hcn_wide(jw_text(&w)) : NULL;
    jw_free(&w);
    if (!ws || FAILED(CoCreateGuid(&eg))) {
        free(ws);
        hcn.CloseNetwork(h);
        snprintf(why, n, "out of memory");
        return 0;
    }
    hr = hcn.CreateEndpoint(h, &eg, ws, &e, &rec);
    free(ws);
    hcn.CloseNetwork(h);
    if (FAILED(hr)) { hcn_why("making the VM's endpoint on the Default Switch", hr, rec, why, n); hcn_free(&rec); return 0; }
    hcn_free(&rec);
    if (e) hcn.CloseEndpoint(e);
    hcn_ep = eg;
    InterlockedExchange(&hcn_have, 1);
    hcn_guid_text(&eg, endpoint_id);
    return 1;
}

void hcn_exit(void)
{
    if (!InterlockedExchange(&hcn_have, 0)) return;
    PWSTR rec = NULL;
    HRESULT hr = hcn.DeleteEndpoint(&hcn_ep, &rec);
    if (FAILED(hr)) {
        char why[300];
        hcn_why("deleting the VM's network endpoint", hr, rec, why, sizeof why);
        vlog(LOG_WARN, "-engine hcs: %s (the next start deletes it)", why);
    } else vlog(LOG_NOTE, "-engine hcs: the VM's network endpoint is deleted");
    hcn_free(&rec);
}
