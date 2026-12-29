/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * d3d12probe - does the D3D12 runtime for WSL work in this Linux guest,
 * apart from Mesa? (docs/GPUP_PLAN.md 6.4). Loads libdxcore.so, lists the
 * adapters DXCore offers for D3D12 graphics and core compute (name,
 * hardware or not, memory), then loads libd3d12.so and creates a D3D12
 * device at feature level 11_0 on each adapter and on the default one.
 * The names, GUIDs and vtable order are facts from Microsoft's public
 * DirectX-Headers (dxcore_interface.h, d3d12.h; MIT); written fresh, no
 * code copied. Plain C: a COM object is a pointer to a table of function
 * pointers, its first argument the object itself (no stdcall on Linux).
 *     gcc -O2 -Wall -o d3d12probe d3d12probe.c -ldl
 */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int32_t HRESULT;
typedef struct {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
} GUID;

static const GUID IID_IDXCoreAdapterFactory = {0x78ee5945, 0xc36e, 0x4b13,
                                               {0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06}};
static const GUID IID_IDXCoreAdapterList = {0x526c7776, 0x40e9, 0x459b,
                                            {0xb7, 0x11, 0xf3, 0x2a, 0xd7, 0x6d, 0xfc, 0x28}};
static const GUID IID_IDXCoreAdapter = {0xf0db4c7f, 0xfe5a, 0x42a2,
                                        {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
static const GUID ATTR_D3D12_GRAPHICS = {0x0c9ece4d, 0x2f6e, 0x4f01,
                                         {0x8c, 0x96, 0xe8, 0x9e, 0x33, 0x1b, 0x47, 0xb1}};
static const GUID ATTR_D3D12_CORE_COMPUTE = {0x248e2800, 0xa793, 0x4724,
                                             {0xab, 0xaa, 0x23, 0xa6, 0xde, 0x1b, 0xe0, 0x90}};
static const GUID ATTR_D3D11_GRAPHICS = {0x8c47866b, 0x7583, 0x450d,
                                         {0xf0, 0xf0, 0x6b, 0xad, 0xa8, 0x95, 0xaf, 0x4b}};
static const GUID ATTR_GENERIC_ML = {0xb71b0d41, 0x1088, 0x422f,
                                     {0xa2, 0x7c, 0x02, 0x50, 0xb7, 0xd3, 0xa9, 0x88}};
static const GUID ATTR_GENERIC_MEDIA = {0x8eb2c848, 0x82f6, 0x4b49,
                                        {0xaa, 0x87, 0xae, 0xcf, 0xcf, 0x01, 0x74, 0xc6}};
static const GUID IID_ID3D12Device = {0x189819f1, 0x1db6, 0x4b57,
                                      {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};

/* IUnknown, then each interface's methods in header order */
typedef struct Unk Unk;
typedef struct {
    HRESULT (*QueryInterface)(Unk *, const GUID *, void **);
    uint32_t (*AddRef)(Unk *);
    uint32_t (*Release)(Unk *);
} UnkVtbl;
struct Unk {
    const UnkVtbl *v;
};

typedef struct Adapter Adapter;
typedef struct {
    UnkVtbl u;
    bool (*IsValid)(Adapter *);
    bool (*IsAttributeSupported)(Adapter *, const GUID *);
    bool (*IsPropertySupported)(Adapter *, uint32_t);
    HRESULT (*GetProperty)(Adapter *, uint32_t, size_t, void *);
    HRESULT (*GetPropertySize)(Adapter *, uint32_t, size_t *);
} AdapterVtbl;
struct Adapter {
    const AdapterVtbl *v;
};

typedef struct List List;
typedef struct {
    UnkVtbl u;
    HRESULT (*GetAdapter)(List *, uint32_t, const GUID *, void **);
    uint32_t (*GetAdapterCount)(List *);
} ListVtbl;
struct List {
    const ListVtbl *v;
};

typedef struct Factory Factory;
typedef struct {
    UnkVtbl u;
    HRESULT (*CreateAdapterList)(Factory *, uint32_t, const GUID *, const GUID *, void **);
} FactoryVtbl;
struct Factory {
    const FactoryVtbl *v;
};

enum { P_LUID = 0, P_DRIVER_VERSION = 1, P_DESCRIPTION = 2, P_DEDICATED_MEM = 7, P_IS_HARDWARE = 11 };
#define FL_11_0 0xb000

static HRESULT (*create_factory)(const GUID *, void **);
static HRESULT (*create_device)(void *, int, const GUID *, void **);

static void try_device(const char *what, void *adapter)
{
    void *dev = NULL;
    HRESULT hr = create_device(adapter, FL_11_0, &IID_ID3D12Device, &dev);
    printf("d3d12probe: D3D12CreateDevice(%s, 11_0): hr=0x%08x%s\n", what, (unsigned)hr,
           hr >= 0 && dev ? " OK" : "");
    if (hr >= 0 && dev)
        ((Unk *)dev)->v->Release(dev);
}

static void list(Factory *f, const GUID *attr, const char *name, int devices)
{
    List *l = NULL;
    HRESULT hr = f->v->CreateAdapterList(f, 1, attr, &IID_IDXCoreAdapterList, (void **)&l);
    if (hr < 0 || !l) {
        printf("d3d12probe: CreateAdapterList(%s): hr=0x%08x\n", name, (unsigned)hr);
        return;
    }
    uint32_t n = l->v->GetAdapterCount(l);
    printf("d3d12probe: %u adapter(s) for %s\n", n, name);
    for (uint32_t i = 0; i < n && i < 16; i++) {
        Adapter *a = NULL;
        if (l->v->GetAdapter(l, i, &IID_IDXCoreAdapter, (void **)&a) < 0 || !a)
            continue;
        char desc[256] = "?";
        size_t sz = 0;
        if (a->v->GetPropertySize(a, P_DESCRIPTION, &sz) >= 0 && sz && sz < sizeof desc)
            a->v->GetProperty(a, P_DESCRIPTION, sz, desc);
        uint64_t mem = 0, ver = 0;
        bool hw = false;
        a->v->GetProperty(a, P_DEDICATED_MEM, sizeof mem, &mem);
        a->v->GetProperty(a, P_DRIVER_VERSION, sizeof ver, &ver);
        a->v->GetProperty(a, P_IS_HARDWARE, sizeof hw, &hw);
        printf("  %u: \"%s\" hardware %d, dedicated %llu MB, driver %u.%u.%u.%u\n", i, desc, hw,
               (unsigned long long)(mem >> 20), (unsigned)(ver >> 48), (unsigned)(ver >> 32) & 0xffff,
               (unsigned)(ver >> 16) & 0xffff, (unsigned)ver & 0xffff);
        printf("     attributes: d3d11-graphics %d, d3d12-graphics %d, d3d12-core-compute %d, "
               "generic-ml %d, generic-media %d\n",
               a->v->IsAttributeSupported(a, &ATTR_D3D11_GRAPHICS),
               a->v->IsAttributeSupported(a, &ATTR_D3D12_GRAPHICS),
               a->v->IsAttributeSupported(a, &ATTR_D3D12_CORE_COMPUTE),
               a->v->IsAttributeSupported(a, &ATTR_GENERIC_ML),
               a->v->IsAttributeSupported(a, &ATTR_GENERIC_MEDIA));
        if (devices && create_device)
            try_device(desc, a);
        a->v->u.Release((Unk *)a);
    }
    l->v->u.Release((Unk *)l);
}

int main(void)
{
    void *dx = dlopen("libdxcore.so", RTLD_NOW | RTLD_LOCAL);
    if (!dx) {
        printf("d3d12probe: dlopen libdxcore.so: %s\n", dlerror());
        return 1;
    }
    *(void **)&create_factory = dlsym(dx, "DXCoreCreateAdapterFactory");
    void *d3d = dlopen("libd3d12.so", RTLD_NOW | RTLD_LOCAL);
    if (!d3d)
        printf("d3d12probe: dlopen libd3d12.so: %s\n", dlerror());
    else
        *(void **)&create_device = dlsym(d3d, "D3D12CreateDevice");
    if (!create_factory) {
        printf("d3d12probe: no DXCoreCreateAdapterFactory\n");
        return 1;
    }
    Factory *f = NULL;
    HRESULT hr = create_factory(&IID_IDXCoreAdapterFactory, (void **)&f);
    printf("d3d12probe: DXCoreCreateAdapterFactory: hr=0x%08x\n", (unsigned)hr);
    if (hr < 0 || !f)
        return 1;
    list(f, &ATTR_D3D12_CORE_COMPUTE, "D3D12 core compute", 1);
    list(f, &ATTR_D3D12_GRAPHICS, "D3D12 graphics", 1);
    if (create_device)
        try_device("default adapter", NULL);
    f->v->u.Release((Unk *)f);
    return 0;
}
