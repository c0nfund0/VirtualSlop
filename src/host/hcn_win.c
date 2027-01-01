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
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>   /* GetAdaptersAddresses: the host's own networks, against our network's subnet */
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host/hcs_win.h"
#include "core/hcs_doc.h"
#include "core/json_w.h"
#include "core/log.h"
#include "core/base.h"   /* log_debug */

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
    /* vslop's own network (optional: without them, no Default Switch = no network) */
    HRESULT (WINAPI *CreateNetwork)(REFGUID id, PCWSTR settings, HCN_NETWORK *n, PWSTR *err);
    HRESULT (WINAPI *DeleteNetwork)(REFGUID id, PWSTR *err);
    HRESULT (WINAPI *OpenEndpoint)(REFGUID id, HCN_ENDPOINT *e, PWSTR *err);
    HRESULT (WINAPI *QueryEndpoint)(HCN_ENDPOINT e, PCWSTR query, PWSTR *props, PWSTR *err);
} hcn;
static volatile LONG hcn_own_used;   /* 1: this run's endpoint is on vslop's own network */
static HANDLE hcn_mutex;             /* Global\VirtualSlop-HCN: one vslop at a time makes, joins or deletes it */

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
    hcn.CreateNetwork = (void *)GetProcAddress(m, "HcnCreateNetwork");
    hcn.DeleteNetwork = (void *)GetProcAddress(m, "HcnDeleteNetwork");
    hcn.OpenEndpoint = (void *)GetProcAddress(m, "HcnOpenEndpoint");
    hcn.QueryEndpoint = (void *)GetProcAddress(m, "HcnQueryEndpointProperties");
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
    if (filter_name) { jw_key(&f, "Name"); jw_str(&f, filter_name); }   /* NULL: all */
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

/* ---- vslop's own network (HCS_OWN_NET_*), when there is no Default Switch */
/* one vslop at a time makes, joins or deletes it; 1 = held (or no lock to
 * be had: then as before, said in the debug log) */
static int hcn_lock(DWORD ms)
{
    if (!hcn_mutex) hcn_mutex = CreateMutexW(NULL, FALSE, L"Global\\VirtualSlop-HCN");
    if (!hcn_mutex) hcn_mutex = CreateMutexW(NULL, FALSE, L"Local\\VirtualSlop-HCN");
    if (!hcn_mutex) { log_debug("hcs", "hcs network: no lock (error %lu)", (unsigned long)GetLastError()); return 0; }
    DWORD r = WaitForSingleObject(hcn_mutex, ms);
    return r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
}
static void hcn_unlock(int held) { if (held && hcn_mutex) ReleaseMutex(hcn_mutex); }

/* the properties of what open (an HCN handle) has, as UTF-8 (free()) */
static char *hcn_props(HRESULT (WINAPI *query)(void *, PCWSTR, PWSTR *, PWSTR *), void *h)
{
    PWSTR props = NULL, rec = NULL;
    char *j = NULL;
    if (SUCCEEDED(query(h, L"{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Flags\":0}", &props, &rec))) j = hcn_utf8(props);
    hcn_free(&props);
    hcn_free(&rec);
    return j;
}
/* how many endpoints are on network id: -1 = cannot tell (then it stays) */
static int hcn_endpoints_on(const char *id)
{
    char ids[64][40], why[300];
    int k = hcn_enum(hcn.EnumEndpoints, NULL, ids, 64, "listing the endpoints", why, sizeof why);
    if (k < 0 || k >= 64) return -1;
    int on = 0;
    for (int i = 0; i < k; i++) {
        GUID g;
        HCN_ENDPOINT e = NULL;
        PWSTR rec = NULL;
        if (!hcn_guid(ids[i], &g)) continue;
        HRESULT hr = hcn.OpenEndpoint(&g, &e, &rec);
        hcn_free(&rec);
        if (FAILED(hr)) continue;   /* gone meanwhile */
        char *j = hcn_props((HRESULT (WINAPI *)(void *, PCWSTR, PWSTR *, PWSTR *))hcn.QueryEndpoint, e);
        char net[64];
        int known = j && hcs_json_str(j, "HostComputeNetwork", net, sizeof net);
        free(j);
        hcn.CloseEndpoint(e);
        if (!known) return -1;
        if (!_stricmp(net, id)) on++;
    }
    return on;
}
/* what on this computer already uses addresses of a.b.c.d/len: a name in
 * out (1), or 0 = nothing. The host's adapters (but our network's own
 * vEthernet) and every other HCN network. */
static int hcn_clash(uint32_t a, int len, char *out, size_t n)
{
    ULONG sz = 32768;
    IP_ADAPTER_ADDRESSES *aa = NULL;
    for (int t = 0; t < 3; t++) {
        free(aa);
        aa = malloc(sz);
        if (!aa) break;
        ULONG r = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &sz);
        if (r == ERROR_SUCCESS) break;
        if (r != ERROR_BUFFER_OVERFLOW) { free(aa); aa = NULL; break; }
    }
    for (IP_ADAPTER_ADDRESSES *p = aa; p; p = p->Next) {
        if (p->FriendlyName && wcsstr(p->FriendlyName, L"(" HCS_OWN_NET_NAME L")")) continue;   /* our network's own */
        for (IP_ADAPTER_UNICAST_ADDRESS_LH *u = (IP_ADAPTER_UNICAST_ADDRESS_LH *)p->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            uint32_t b = ntohl(((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr);
            if (hcs_prefix4_overlap(a, len, b, u->OnLinkPrefixLength)) {
                char *nm = hcn_utf8(p->FriendlyName);
                snprintf(out, n, "the host's adapter \"%.80s\"", nm ? nm : "?");
                free(nm);
                free(aa);
                return 1;
            }
        }
    }
    free(aa);
    char ids[32][40], why[300], name[128];
    int k = hcn_enum(hcn.EnumNetworks, NULL, ids, 32, "listing the networks", why, sizeof why);
    for (int i = 0; i < k; i++) {
        GUID g;
        HCN_NETWORK h = NULL;
        PWSTR rec = NULL;
        if (!_stricmp(ids[i], HCS_OWN_NET_ID) || !hcn_guid(ids[i], &g) || FAILED(hcn.OpenNetwork(&g, &h, &rec))) { hcn_free(&rec); continue; }
        hcn_free(&rec);
        char *j = hcn_props((HRESULT (WINAPI *)(void *, PCWSTR, PWSTR *, PWSTR *))hcn.QueryNetwork, h);
        hcn.CloseNetwork(h);
        uint32_t b;
        int bl;
        if (j && hcs_json_prefix4(j, &b, &bl) && hcs_prefix4_overlap(a, len, b, bl)) {
            if (!hcs_json_str(j, "Name", name, sizeof name)) snprintf(name, sizeof name, "%s", ids[i]);
            snprintf(out, n, "the network \"%.80s\"", name);
            free(j);
            return 1;
        }
        free(j);
    }
    return 0;
}
/* vslop's own network there, ours, and its subnet clashing with nothing:
 * made when missing (Windows chooses the subnet; a clash: deleted and made
 * again, three tries), joined when another VM (or a crashed run) left it.
 * Called with the lock held. 1 = ready; 0 with why. */
static int hcn_own_network(char *why, size_t n)
{
    if (!hcn.CreateNetwork || !hcn.DeleteNetwork || !hcn.OpenEndpoint || !hcn.QueryEndpoint) {
        snprintf(why, n, "this Windows's computenetwork.dll cannot make a network");
        return 0;
    }
    GUID id;
    hcn_guid(HCS_OWN_NET_ID, &id);
    int made = 0;
    /* each pass opens it; at most three remakes for a clashing subnet */
    for (int attempt = 0, clashes = 0; attempt < 10; attempt++) {
        HCN_NETWORK h = NULL;
        PWSTR rec = NULL;
        HRESULT hr = hcn.OpenNetwork(&id, &h, &rec);
        hcn_free(&rec);
        if (SUCCEEDED(hr)) {
            char *j = hcn_props((HRESULT (WINAPI *)(void *, PCWSTR, PWSTR *, PWSTR *))hcn.QueryNetwork, h);
            hcn.CloseNetwork(h);
            char name[128] = "", clash[160];
            uint32_t a = 0;
            int len = 0, have = j && hcs_json_prefix4(j, &a, &len);
            int ours = j && hcs_json_str(j, "Name", name, sizeof name) && !strcmp(name, HCS_OWN_NET_NAME);
            char fl[24], shape[600] = "";
            int flags = j && hcs_json_addr(j, "Flags", fl, sizeof fl) ? atoi(fl) : -1;
            if (j) hcs_json_keys(j, shape, sizeof shape);
            free(j);
            if (!ours) {   /* our fixed id with another name: not ours to use or delete */
                snprintf(why, n, "a network with vslop's id but the name \"%.60s\" is there: left alone", name);
                return 0;
            }
            /* Its flags are not read back reliably (HNS answers 0 on a network made with 11, and DHCP works):
             * joined whatever they say; the shape of the answer in the debug log (VSLOP_DEBUG=hcs) */
            log_debug("hcs", "hcs network: vslop's network as HNS has it: flags %d; keys %s", flags, shape);
            if (have && hcn_clash(a, len, clash, sizeof clash)) {
                int users = hcn_endpoints_on(HCS_OWN_NET_ID);
                if (users != 0 || ++clashes > 3) {
                    if (users == 0) {   /* no VM on it: not left behind */
                        PWSTR r3 = NULL;
                        hcn.DeleteNetwork(&id, &r3);
                        hcn_free(&r3);
                    }
                    snprintf(why, n, "vslop's network \"" HCS_OWN_NET_NAME "\" got the subnet %u.%u.%u.%u/%d, which %s uses too%s", a >> 24,
                             a >> 16 & 255, a >> 8 & 255, a & 255, len, clash, users != 0 ? " (and another VM is on it)" : "");
                    return 0;
                }
                PWSTR r2 = NULL;
                hcn.DeleteNetwork(&id, &r2);
                hcn_free(&r2);
                vlog(LOG_NOTE, "-engine hcs: vslop's network had the subnet %u.%u.%u.%u/%d, which %s uses: made again", a >> 24, a >> 16 & 255,
                     a >> 8 & 255, a & 255, len, clash);
                continue;
            }
            if (have)
                vlog(LOG_NOTE, "-engine hcs: no Default Switch on this computer: %s vslop's own network \"" HCS_OWN_NET_NAME "\" "
                     "(Windows' ICS NAT, %u.%u.%u.%u/%d; removed when the last VM on it stops)", made ? "made" : "joined", a >> 24,
                     a >> 16 & 255, a >> 8 & 255, a & 255, len);
            else
                vlog(LOG_NOTE, "-engine hcs: no Default Switch on this computer: %s vslop's own network \"" HCS_OWN_NET_NAME "\" "
                     "(Windows' ICS NAT, its subnet not said; removed when the last VM on it stops)", made ? "made" : "joined");
            return 1;
        }
        /* Microsoft's published schema first; the older form WSL sends if this Windows refuses it */
        for (int v1 = 0; v1 < 2; v1++) {
            JsonW w;
            jw_init(&w);
            wchar_t *ws = hcs_doc_own_network(&w, v1) ? hcn_wide(jw_text(&w)) : NULL;
            jw_free(&w);
            if (!ws) { snprintf(why, n, "out of memory"); return 0; }
            HCN_NETWORK nh = NULL;
            rec = NULL;
            hr = hcn.CreateNetwork(&id, ws, &nh, &rec);
            free(ws);
            if (SUCCEEDED(hr)) {
                if (nh) hcn.CloseNetwork(nh);
                hcn_free(&rec);
                made = 1;
                break;
            }
            hcn_why(v1 ? "making vslop's network (the older form)" : "making vslop's network", hr, rec, why, n);
            hcn_free(&rec);
            if (hr == E_ACCESSDENIED) return 0;
        }
        if (!made) return 0;
    }
    if (made && hcn_endpoints_on(HCS_OWN_NET_ID) == 0) {   /* not left behind */
        PWSTR r4 = NULL;
        hcn.DeleteNetwork(&id, &r4);
        hcn_free(&r4);
    }
    if (!why[0]) snprintf(why, n, "vslop's network could not be made");
    return 0;
}

/* what HNS gave the endpoint, in console.log: if the guest gets no DHCP
 * answer, these can be set by hand in it (docs/HCS_ENGINE.md), which tells
 * a DHCP fault from a NAT or firewall one. Only addresses and numbers
 * (hcs_json_addr()): no name or SID. v2 keys first, then v1's. */
static void hcn_say_endpoint(HCN_ENDPOINT e, const char *flags, const char *type)
{
    char ip[64] = "?", pl[8] = "?", gw[64] = "?", dns[160] = "?";
    char *j = hcn.QueryEndpoint ? hcn_props((HRESULT (WINAPI *)(void *, PCWSTR, PWSTR *, PWSTR *))hcn.QueryEndpoint, e) : NULL;
    if (j) {
        if (!hcs_json_addr(j, "IpAddress", ip, sizeof ip)) hcs_json_addr(j, "IPAddress", ip, sizeof ip);
        hcs_json_addr(j, "PrefixLength", pl, sizeof pl);
        if (!hcs_json_addr(j, "NextHop", gw, sizeof gw)) hcs_json_addr(j, "GatewayAddress", gw, sizeof gw);
        if (!hcs_json_addr(j, "ServerList", dns, sizeof dns)) hcs_json_addr(j, "DNSServerList", dns, sizeof dns);
        /* the answer's shape: key names only (no values: no names or SIDs); in the normal log when
         * the address was not found, so the next log shows where HNS keeps it */
        char shape[900];
        hcs_json_keys(j, shape, sizeof shape);
        if (!strcmp(ip, "?")) vlog(LOG_NOTE, "-engine hcs: the endpoint's address was not found in HNS's answer; its keys: %s", shape);
        else log_debug("hcs", "hcs network: the endpoint as HNS has it: keys %s", shape);
    }
    vlog(LOG_NOTE, "-engine hcs: the network (type %s, flags %s) gave the VM's endpoint address %s/%s, gateway %s, DNS %s%s", type, flags,
         ip, pl, gw, dns, j ? "" : " (its properties could not be read)");
    free(j);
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
    int held = 0, own = !net;
    if (own) {   /* vslop's own network instead; held until the endpoint is on it */
        char w2[400] = "";
        held = hcn_lock(30000);
        if (!hcn_own_network(w2, sizeof w2)) {
            hcn_unlock(held);
            snprintf(why, n, "Hyper-V's \"" HCS_NET_SWITCH "\" network is not on this computer (it comes only with the full Hyper-V "
                     "feature; the Virtual Machine Platform, which is all HCS VMs need, does not bring it), and vslop's own network "
                     "could not be used: %s", w2);
            return 0;
        }
        net = HCS_OWN_NET_ID;
    }
    const char *net_name = own ? "vslop's network" : "the Default Switch";
    GUID ng, eg;
    HCN_NETWORK h = NULL;
    HCN_ENDPOINT e = NULL;
    PWSTR rec = NULL;
    HRESULT hr;
    if (!hcn_guid(net, &ng)) { hcn_unlock(held); snprintf(why, n, "the Default Switch's id %s is not a GUID", net); return 0; }
    if (FAILED(hr = hcn.OpenNetwork(&ng, &h, &rec))) {
        hcn_unlock(held);
        hcn_why(own ? "opening vslop's network" : "opening the Default Switch", hr, rec, why, n);
        hcn_free(&rec);
        return 0;
    }
    hcn_free(&rec);
    JsonW w;
    jw_init(&w);
    int ok = hcs_doc_endpoint(&w, net, ep_name, mac);
    wchar_t *ws = ok ? hcn_wide(jw_text(&w)) : NULL;
    jw_free(&w);
    if (!ws || FAILED(CoCreateGuid(&eg))) {
        free(ws);
        hcn.CloseNetwork(h);
        hcn_unlock(held);
        snprintf(why, n, "out of memory");
        return 0;
    }
    hr = hcn.CreateEndpoint(h, &eg, ws, &e, &rec);
    free(ws);
    char h_props_flags[24] = "?", h_props_type[24] = "?";
    if (SUCCEEDED(hr)) {   /* the network as HNS has it, for the log */
        char *nj = hcn_props((HRESULT (WINAPI *)(void *, PCWSTR, PWSTR *, PWSTR *))hcn.QueryNetwork, h);
        char t[24];
        if (nj && !hcs_json_addr(nj, "Flags", h_props_flags, sizeof h_props_flags)) snprintf(h_props_flags, sizeof h_props_flags, "?");
        if (nj) {
            char shape[600];
            hcs_json_keys(nj, shape, sizeof shape);
            log_debug("hcs", "hcs network: the network as HNS has it: keys %s", shape);
        }
        if (nj && hcs_json_str(nj, "Type", t, sizeof t) && strspn(t, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == strlen(t))
            snprintf(h_props_type, sizeof h_props_type, "%s", t);
        free(nj);
    }
    hcn.CloseNetwork(h);
    if (FAILED(hr)) {
        char what[80];
        snprintf(what, sizeof what, "making the VM's endpoint on %s", net_name);
        hcn_why(what, hr, rec, why, n);
        hcn_free(&rec);
        if (own && hcn_endpoints_on(HCS_OWN_NET_ID) == 0) {   /* made or joined for nothing: not left behind */
            PWSTR r2 = NULL;
            hcn.DeleteNetwork(&ng, &r2);
            hcn_free(&r2);
        }
        hcn_unlock(held);
        return 0;
    }
    hcn_free(&rec);
    if (e) {
        hcn_say_endpoint(e, h_props_flags, h_props_type);
        hcn.CloseEndpoint(e);
    }
    hcn_ep = eg;
    InterlockedExchange(&hcn_own_used, own);
    InterlockedExchange(&hcn_have, 1);
    hcn_unlock(held);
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
    if (!InterlockedExchange(&hcn_own_used, 0)) return;
    /* the last VM on vslop's own network takes it away */
    int held = hcn_lock(10000);
    int users = hcn_endpoints_on(HCS_OWN_NET_ID);
    if (users == 0) {
        GUID id;
        hcn_guid(HCS_OWN_NET_ID, &id);
        rec = NULL;
        hr = hcn.DeleteNetwork(&id, &rec);
        if (FAILED(hr)) {
            char why[300];
            hcn_why("removing vslop's network", hr, rec, why, sizeof why);
            vlog(LOG_WARN, "-engine hcs: %s. It goes at the next restart of Windows, or by hand: hnsdiag delete networks "
                 HCS_OWN_NET_ID " (docs/HCS_ENGINE.md)", why);
        } else vlog(LOG_NOTE, "-engine hcs: vslop's network \"" HCS_OWN_NET_NAME "\" is removed (no VM is on it now)");
        hcn_free(&rec);
    } else if (users > 0)
        vlog(LOG_NOTE, "-engine hcs: vslop's network \"" HCS_OWN_NET_NAME "\" stays: %d other VM%s on it", users, users == 1 ? " is" : "s are");
    else vlog(LOG_NOTE, "-engine hcs: vslop's network \"" HCS_OWN_NET_NAME "\" stays (its endpoints could not be listed); it goes at the "
              "next restart of Windows");
    hcn_unlock(held);
}

int hcn_endpoint_own(void) { return hcn_own_used != 0; }
