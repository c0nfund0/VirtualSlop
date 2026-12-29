/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * d3dspin - a Direct3D 11 smoke test and frame-rate meter to run inside a
 * Windows guest: lists the DXGI adapters, renders a spinning cube on the
 * chosen one (in a window with a flip-model swap chain, or offscreen with
 * -headless), reads back two pixels once a second to prove the GPU drew
 * what was asked, and prints frames per second. -heavy N adds N thousand
 * small instanced cubes per frame so the GPU's time dominates; every frame
 * that takes over 50 ms is logged with the time of day, to see whether
 * stalls come at a regular period. Every call that can block
 * in a driver runs under a watchdog, so a broken GPU path ends the program
 * with a distinct exit code instead of hanging. tools/d3dspin/README.md
 * says how to run it and read the output.
 */
#define _WIN32_WINNT 0x0A00
#define __USE_MINGW_ANSI_STDIO 1 /* C99 printf formats (%llu) */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
	EXIT_OK = 0,
	EXIT_USAGE = 1,
	EXIT_SETUP = 2,     /* an API call failed; the HRESULT is printed */
	EXIT_NOADAPTER = 3, /* no hardware adapter, or -adapter N out of range */
	EXIT_HANG = 4,      /* a call did not return in time (watchdog) */
	EXIT_GPUWAIT = 5,   /* the GPU did not finish work in time */
	EXIT_PIXEL = 6,     /* the pixels read back are not what was drawn */
	EXIT_REMOVED = 7,   /* device removed or reset while running */
};

#define WIN_W 800
#define WIN_H 600
#define CALL_TIMEOUT_MS 5000u   /* Present, Map, ResizeBuffers ... */
#define CREATE_TIMEOUT_MS 30000u /* device and swap chain creation */
#define GPU_TIMEOUT_MS 5000u     /* a query or staging copy completing */
#define QUERY_RING 3             /* frames in flight in -headless */

/* ---- log: stdout and d3dspin.log next to the exe, flushed per line ---- */

static FILE *g_log;
static CRITICAL_SECTION g_log_lock;

static void log_open(void)
{
	wchar_t path[MAX_PATH + 16];
	DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
	SYSTEMTIME st;

	InitializeCriticalSection(&g_log_lock);
	if (n == 0 || n >= MAX_PATH)
		return;
	while (n > 0 && path[n - 1] != L'\\' && path[n - 1] != L'/')
		n--;
	wcscpy(path + n, L"d3dspin.log");
	g_log = _wfopen(path, L"a");
	if (!g_log) {
		fprintf(stderr, "d3dspin: cannot open d3dspin.log next to the exe; logging to stdout only\n");
		return;
	}
	GetLocalTime(&st);
	fprintf(g_log, "---- d3dspin run %04u-%02u-%02u %02u:%02u:%02u\n",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	fflush(g_log);
}

static void logf_(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
	va_list ap;

	EnterCriticalSection(&g_log_lock);
	va_start(ap, fmt);
	vfprintf(stdout, fmt, ap);
	va_end(ap);
	fflush(stdout);
	if (g_log) {
		va_start(ap, fmt);
		vfprintf(g_log, fmt, ap);
		va_end(ap);
		fflush(g_log);
	}
	LeaveCriticalSection(&g_log_lock);
}

static void __attribute__((noreturn)) fail_hr(const char *what, HRESULT hr, int code)
{
	logf_("FAIL: %s failed, HRESULT 0x%08lx\n", what, (unsigned long)hr);
	if (g_log)
		fclose(g_log);
	exit(code);
}

static void __attribute__((noreturn)) fail(int code, const char *fmt, ...)
	__attribute__((format(gnu_printf, 2, 3)));
static void __attribute__((noreturn)) fail(int code, const char *fmt, ...)
{
	char msg[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	logf_("FAIL: %s\n", msg);
	if (g_log)
		fclose(g_log);
	exit(code);
}

/* ---- watchdog: a blocking call that overruns its deadline ends the process ---- */

static const char *volatile g_wd_what;
static volatile LONG64 g_wd_deadline; /* GetTickCount64 value; 0 = disarmed */

static DWORD WINAPI wd_thread(LPVOID arg)
{
	(void)arg;
	for (;;) {
		LONG64 dl = InterlockedCompareExchange64(&g_wd_deadline, 0, 0);

		Sleep(100);
		if (dl != 0 && (LONG64)GetTickCount64() > dl &&
		    InterlockedCompareExchange64(&g_wd_deadline, 0, 0) == dl) {
			logf_("FAIL: %s did not return within its time limit; the driver or the display path is stuck\n",
			      g_wd_what);
			if (g_log)
				fflush(g_log);
			/* TerminateProcess, not exit(): the stuck thread may hold
			 * locks that the runtime's exit handlers need. */
			TerminateProcess(GetCurrentProcess(), EXIT_HANG);
		}
	}
	return 0;
}

static void wd_arm(const char *what, unsigned ms)
{
	g_wd_what = what;
	InterlockedExchange64(&g_wd_deadline, (LONG64)(GetTickCount64() + ms));
}

static void wd_disarm(void)
{
	InterlockedExchange64(&g_wd_deadline, 0);
}

/* ---- options ---- */

struct opts {
	int adapter; /* -1: first hardware adapter */
	int seconds; /* 0: until the window is closed */
	int vsync;
	int headless;
	int list;
	int present; /* 0 auto, else the first mode to try (enum present_mode) */
	int heavy;   /* thousands of extra instanced cubes per frame */
	int nocheck; /* no pixel read-back */
	int quiet;   /* no per-second line; slow frames listed after the run */
};

/* How frames reach the window, tried in this order. A render-only adapter
 * whose window lives on another adapter's display (a GPU-P vGPU next to
 * Hyper-V's synthetic video) may refuse the flip models; the last resort
 * renders offscreen, reads the frame back and draws it with GDI. */
enum present_mode { PM_FLIP_DISCARD = 1, PM_FLIP_SEQUENTIAL, PM_DISCARD, PM_GDI };
static const char *const pm_name[] = { "", "flip discard", "flip sequential",
				       "discard (blt model)", "GDI (offscreen render + readback)" };

static int parse_int(const char *s, int lo, int hi, int *out)
{
	char *end;
	long v = strtol(s, &end, 10);

	if (*s == '\0' || *end != '\0' || v < lo || v > hi)
		return -1;
	*out = (int)v;
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: d3dspin [-adapter N] [-seconds N] [-novsync] [-headless] [-list] [-present MODE]\n"
		"               [-heavy N] [-nocheck] [-quiet]\n"
		"  -adapter N  render on DXGI adapter N (default: first hardware adapter)\n"
		"  -seconds N  stop after N seconds and print a summary (default: until closed)\n"
		"  -novsync    present without waiting for vertical blank (max fps)\n"
		"  -headless   render offscreen, no window\n"
		"  -list       list the adapters and exit\n"
		"  -present M  start the present fallback chain at M: flip, sequential, discard, gdi\n"
		"              (default flip; each mode that fails falls to the next)\n"
		"  -heavy N    also draw N thousand small cubes each frame (1-1000), so the GPU's\n"
		"              time dominates the frame\n"
		"  -nocheck    skip the once-a-second pixel read-back (it can stall a GPU-P guest)\n"
		"  -quiet      no per-second line or title; the slow frames are listed after the run\n"
		"frames over 50 ms are logged (\"slow frame\") with the time of day\n"
		"exit codes: 0 ok, 1 usage, 2 API call failed, 3 no adapter, 4 call hung,\n"
		"            5 GPU did not finish, 6 wrong pixels, 7 device removed\n");
}

static void parse_args(int argc, char **argv, struct opts *o)
{
	memset(o, 0, sizeof *o);
	o->adapter = -1;
	o->vsync = 1;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "-adapter") && i + 1 < argc) {
			if (parse_int(argv[++i], 0, 63, &o->adapter) < 0)
				goto bad;
		} else if (!strcmp(a, "-seconds") && i + 1 < argc) {
			if (parse_int(argv[++i], 1, 86400, &o->seconds) < 0)
				goto bad;
		} else if (!strcmp(a, "-novsync")) {
			o->vsync = 0;
		} else if (!strcmp(a, "-headless")) {
			o->headless = 1;
		} else if (!strcmp(a, "-list")) {
			o->list = 1;
		} else if (!strcmp(a, "-quiet")) {
			o->quiet = 1;
		} else if (!strcmp(a, "-nocheck")) {
			o->nocheck = 1;
		} else if (!strcmp(a, "-heavy") && i + 1 < argc) {
			if (parse_int(argv[++i], 1, 1000, &o->heavy) < 0)
				goto bad;
		} else if (!strcmp(a, "-present") && i + 1 < argc) {
			const char *m = argv[++i];

			if (!strcmp(m, "flip"))
				o->present = PM_FLIP_DISCARD;
			else if (!strcmp(m, "sequential"))
				o->present = PM_FLIP_SEQUENTIAL;
			else if (!strcmp(m, "discard"))
				o->present = PM_DISCARD;
			else if (!strcmp(m, "gdi"))
				o->present = PM_GDI;
			else
				goto bad;
		} else {
			goto bad;
		}
	}
	return;
bad:
	usage();
	exit(EXIT_USAGE);
}

/* ---- adapters ---- */

static int is_basic_or_soft(const DXGI_ADAPTER_DESC1 *d)
{
	/* Microsoft Basic Render Driver: vendor 0x1414, device 0x8c (WARP) */
	return (d->Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
	       (d->VendorId == 0x1414 && d->DeviceId == 0x8c);
}

static void wide_to_utf8(const WCHAR *w, char *out, int outsz)
{
	if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, outsz, NULL, NULL) == 0)
		snprintf(out, (size_t)outsz, "(unnamed)");
}

/* Lists every adapter; returns the chosen one (a reference) and its name. */
static IDXGIAdapter1 *pick_adapter(IDXGIFactory1 *fac, int want, char *name, int namesz)
{
	IDXGIAdapter1 *chosen = NULL;
	int chosen_idx = -1;

	logf_("DXGI adapters:\n");
	for (UINT i = 0; i < 64; i++) {
		IDXGIAdapter1 *ad;
		DXGI_ADAPTER_DESC1 d;
		char desc[256];
		HRESULT hr = IDXGIFactory1_EnumAdapters1(fac, i, &ad);

		if (hr == DXGI_ERROR_NOT_FOUND)
			break;
		if (FAILED(hr))
			fail_hr("IDXGIFactory1::EnumAdapters1", hr, EXIT_SETUP);
		hr = IDXGIAdapter1_GetDesc1(ad, &d);
		if (FAILED(hr))
			fail_hr("IDXGIAdapter1::GetDesc1", hr, EXIT_SETUP);
		wide_to_utf8(d.Description, desc, sizeof desc);
		logf_("  [%u] %s  vendor %04x device %04x subsys %08x rev %02x\n"
		      "      dedicated video %llu MB, dedicated system %llu MB, shared system %llu MB\n"
		      "      LUID %08lx:%08lx%s\n",
		      i, desc, d.VendorId, d.DeviceId, d.SubSysId, d.Revision,
		      (unsigned long long)d.DedicatedVideoMemory >> 20,
		      (unsigned long long)d.DedicatedSystemMemory >> 20,
		      (unsigned long long)d.SharedSystemMemory >> 20,
		      (unsigned long)d.AdapterLuid.HighPart, d.AdapterLuid.LowPart,
		      is_basic_or_soft(&d) ? "  (software / Basic Render)" : "");
		if (!chosen && ((want < 0 && !is_basic_or_soft(&d)) || want == (int)i)) {
			chosen = ad;
			chosen_idx = (int)i;
			snprintf(name, (size_t)namesz, "%s", desc);
		} else {
			IDXGIAdapter1_Release(ad);
		}
	}
	if (!chosen) {
		if (want >= 0)
			fail(EXIT_NOADAPTER, "there is no adapter %d", want);
		fail(EXIT_NOADAPTER, "no hardware adapter found (only software / Basic Render); "
		     "use -adapter N to test one of those");
	}
	logf_("using adapter [%d] %s\n", chosen_idx, name);
	return chosen;
}

/* ---- scene: a cube with per-corner colors, drawn without a depth buffer ---- */

/* Every cube channel is at least CUBE_MIN and every background channel at
 * most BG_MAX, so a read-back pixel tells the cube from the background. */
#define CUBE_MIN 0.40f
#define BG_MAX 0.25f

struct vertex { float pos[3]; float col[4]; };

static const char k_hlsl[] =
	"cbuffer C : register(b0) { row_major float4x4 m; };\n"
	"struct V { float4 pos : SV_Position; float4 col : COLOR; };\n"
	"V vs(float3 p : POSITION, float4 c : COLOR) {\n"
	"  V o; o.pos = mul(float4(p, 1), m); o.col = c; return o; }\n"
	"float4 ps(V i) : SV_Target { return i.col; }\n"
	/* -heavy: small copies of the cube, each moved in clip space to a
	 * pseudo-random spot inside |x|,|y| < 0.8, so the top-left pixel stays
	 * background and the big cube, drawn last, still covers the centre */
	"V vsi(float3 p : POSITION, float4 c : COLOR, uint id : SV_InstanceID) {\n"
	"  float f = (float)id;\n"
	"  float2 h = frac(sin(float2(f * 12.9898 + 1.0, f * 78.233 + 2.0)) * 43758.5453);\n"
	"  V o; o.pos = mul(float4(p * 0.12, 1), m);\n"
	"  o.pos.xy += (h * 1.5 - 0.75) * o.pos.w; o.col = c; return o; }\n";

static void build_cube(struct vertex v[8], UINT16 idx[36])
{
	/* the six faces as corner numbers (bit 0 = x, bit 1 = y, bit 2 = z) */
	static const int faces[6][4] = {
		{ 0, 2, 3, 1 }, { 4, 5, 7, 6 }, { 0, 1, 5, 4 },
		{ 2, 6, 7, 3 }, { 0, 4, 6, 2 }, { 1, 3, 7, 5 },
	};

	for (int c = 0; c < 8; c++) {
		for (int k = 0; k < 3; k++) {
			int bit = (c >> k) & 1;

			v[c].pos[k] = bit ? 1.0f : -1.0f;
			v[c].col[k] = CUBE_MIN + (1.0f - CUBE_MIN) * (float)bit;
		}
		v[c].col[3] = 1.0f;
	}
	/* The default rasterizer culls counter-clockwise triangles, and
	 * clockwise on screen means cross(b-a, c-a) points at the viewer, so
	 * orient each triangle along its face's outward normal: then culling
	 * alone draws a convex cube correctly. */
	for (int f = 0; f < 6; f++) {
		const int *q = faces[f];
		const float *a = v[q[0]].pos, *b = v[q[1]].pos, *c = v[q[2]].pos;
		float e1[3], e2[3], n[3], centre[3], dot = 0;

		for (int k = 0; k < 3; k++) {
			e1[k] = b[k] - a[k];
			e2[k] = c[k] - a[k];
			centre[k] = (a[k] + c[k]) * 0.5f; /* a and c are diagonal */
		}
		n[0] = e1[1] * e2[2] - e1[2] * e2[1];
		n[1] = e1[2] * e2[0] - e1[0] * e2[2];
		n[2] = e1[0] * e2[1] - e1[1] * e2[0];
		for (int k = 0; k < 3; k++)
			dot += n[k] * centre[k];
		UINT16 *t = idx + f * 6;
		if (dot > 0) {
			t[0] = (UINT16)q[0]; t[1] = (UINT16)q[1]; t[2] = (UINT16)q[2];
			t[3] = (UINT16)q[0]; t[4] = (UINT16)q[2]; t[5] = (UINT16)q[3];
		} else {
			t[0] = (UINT16)q[0]; t[1] = (UINT16)q[2]; t[2] = (UINT16)q[1];
			t[3] = (UINT16)q[0]; t[4] = (UINT16)q[3]; t[5] = (UINT16)q[2];
		}
	}
}

/* row-vector convention (v * M): rotate, move 4 units away, project
 * (left-handed perspective, 60 degree vertical field of view) */
static void cube_matrix(float t, float aspect, float m[16])
{
	const float ay = t * 1.1f, ax = t * 0.7f;
	const float cy = cosf(ay), sy = sinf(ay), cx = cosf(ax), sx = sinf(ax);
	const float zn = 0.5f, zf = 10.0f, ys = 1.7320508f, xs = ys / aspect;
	const float q = zf / (zf - zn);
	/* R = RotX(ax) * RotY(ay) */
	const float r[9] = { cy, 0, -sy, sy * sx, cx, cy * sx, sy * cx, -sx, cy * cx };
	const float tz = 4.0f;

	memset(m, 0, 16 * sizeof(float));
	for (int i = 0; i < 3; i++) {
		m[i * 4 + 0] = r[i * 3 + 0] * xs;
		m[i * 4 + 1] = r[i * 3 + 1] * ys;
		m[i * 4 + 2] = r[i * 3 + 2] * q;
		m[i * 4 + 3] = r[i * 3 + 2];
	}
	m[14] = tz * q - zn * q;
	m[15] = tz;
}

static void bg_color(UINT64 frame, float c[4])
{
	const float t = (float)(frame % 600) * (6.2831853f / 600.0f);

	c[0] = BG_MAX * (0.6f + 0.4f * sinf(t));
	c[1] = BG_MAX * (0.6f + 0.4f * sinf(t + 2.0944f));
	c[2] = BG_MAX * (0.6f + 0.4f * sinf(t + 4.1888f));
	c[3] = 1.0f;
}

/* ---- D3D state ---- */

struct gfx {
	ID3D11Device *dev;
	ID3D11DeviceContext *ctx;
	IDXGISwapChain1 *sc;
	ID3D11Texture2D *target; /* back buffer or offscreen texture */
	ID3D11RenderTargetView *rtv;
	ID3D11Texture2D *staging; /* 2x1, for the pixel check */
	ID3D11Buffer *cb;
	ID3D11Query *queries[QUERY_RING];
	UINT w, h;
	UINT sc_flags;
	int tearing;
	int mode;                 /* enum present_mode; 0 headless */
	ID3D11Texture2D *frame;   /* PM_GDI: full-size staging copy of target */
	UINT heavy;               /* instanced small cubes per frame, 0 = none */
	ID3D11VertexShader *vs, *vsi;
	HWND hwnd;
	IDXGIAdapter1 *ad;
};

static void compile_shaders(struct gfx *g)
{
	HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
	pD3DCompile compile;
	ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
	ID3D11VertexShader *vs;
	ID3D11PixelShader *ps;
	ID3D11InputLayout *il;
	HRESULT hr;
	static const D3D11_INPUT_ELEMENT_DESC layout[2] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};

	if (!dll)
		fail(EXIT_SETUP, "cannot load d3dcompiler_47.dll (error %lu); it ships with Windows 10 and 11",
		     GetLastError());
	compile = (pD3DCompile)(void (*)(void))GetProcAddress(dll, "D3DCompile");
	if (!compile)
		fail(EXIT_SETUP, "d3dcompiler_47.dll has no D3DCompile");
	hr = compile(k_hlsl, sizeof k_hlsl - 1, "d3dspin", NULL, NULL, "vs", "vs_4_0", 0, 0, &vsb, &err);
	if (SUCCEEDED(hr))
		hr = compile(k_hlsl, sizeof k_hlsl - 1, "d3dspin", NULL, NULL, "ps", "ps_4_0", 0, 0, &psb, &err);
	if (FAILED(hr)) {
		if (err)
			logf_("%.*s\n", (int)ID3D10Blob_GetBufferSize(err),
			      (const char *)ID3D10Blob_GetBufferPointer(err));
		fail_hr("D3DCompile", hr, EXIT_SETUP);
	}
	hr = ID3D11Device_CreateVertexShader(g->dev, ID3D10Blob_GetBufferPointer(vsb),
					     ID3D10Blob_GetBufferSize(vsb), NULL, &vs);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateVertexShader", hr, EXIT_SETUP);
	hr = ID3D11Device_CreatePixelShader(g->dev, ID3D10Blob_GetBufferPointer(psb),
					    ID3D10Blob_GetBufferSize(psb), NULL, &ps);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreatePixelShader", hr, EXIT_SETUP);
	hr = ID3D11Device_CreateInputLayout(g->dev, layout, 2, ID3D10Blob_GetBufferPointer(vsb),
					    ID3D10Blob_GetBufferSize(vsb), &il);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateInputLayout", hr, EXIT_SETUP);
	ID3D11DeviceContext_VSSetShader(g->ctx, vs, NULL, 0);
	ID3D11DeviceContext_PSSetShader(g->ctx, ps, NULL, 0);
	ID3D11DeviceContext_IASetInputLayout(g->ctx, il);
	/* the context holds its own references */
	g->vs = vs; /* kept: draw_frame switches between vs and vsi */
	if (g->heavy) {
		ID3DBlob *vib = NULL;

		hr = compile(k_hlsl, sizeof k_hlsl - 1, "d3dspin", NULL, NULL, "vsi", "vs_4_0", 0, 0,
			     &vib, &err);
		if (FAILED(hr)) {
			if (err)
				logf_("%.*s\n", (int)ID3D10Blob_GetBufferSize(err),
				      (const char *)ID3D10Blob_GetBufferPointer(err));
			fail_hr("D3DCompile (vsi)", hr, EXIT_SETUP);
		}
		hr = ID3D11Device_CreateVertexShader(g->dev, ID3D10Blob_GetBufferPointer(vib),
						     ID3D10Blob_GetBufferSize(vib), NULL, &g->vsi);
		if (FAILED(hr))
			fail_hr("ID3D11Device::CreateVertexShader (vsi)", hr, EXIT_SETUP);
		ID3D10Blob_Release(vib);
	}
	ID3D11PixelShader_Release(ps);
	ID3D11InputLayout_Release(il);
	ID3D10Blob_Release(vsb);
	ID3D10Blob_Release(psb);
}

static ID3D11Buffer *make_buffer(struct gfx *g, UINT bind, const void *data, UINT size, int dynamic)
{
	D3D11_BUFFER_DESC bd = { 0 };
	D3D11_SUBRESOURCE_DATA sd = { 0 };
	ID3D11Buffer *b;
	HRESULT hr;

	bd.ByteWidth = size;
	bd.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_IMMUTABLE;
	bd.BindFlags = bind;
	bd.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
	sd.pSysMem = data;
	hr = ID3D11Device_CreateBuffer(g->dev, &bd, data ? &sd : NULL, &b);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateBuffer", hr, EXIT_SETUP);
	return b;
}

static void setup_scene(struct gfx *g)
{
	struct vertex v[8];
	UINT16 idx[36];
	ID3D11Buffer *vb, *ib;
	const UINT stride = sizeof(struct vertex), offset = 0;
	D3D11_TEXTURE2D_DESC td = { 0 };
	D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
	HRESULT hr;

	build_cube(v, idx);
	compile_shaders(g);
	vb = make_buffer(g, D3D11_BIND_VERTEX_BUFFER, v, sizeof v, 0);
	ib = make_buffer(g, D3D11_BIND_INDEX_BUFFER, idx, sizeof idx, 0);
	g->cb = make_buffer(g, D3D11_BIND_CONSTANT_BUFFER, NULL, 16 * sizeof(float), 1);
	ID3D11DeviceContext_IASetVertexBuffers(g->ctx, 0, 1, &vb, &stride, &offset);
	ID3D11DeviceContext_IASetIndexBuffer(g->ctx, ib, DXGI_FORMAT_R16_UINT, 0);
	ID3D11DeviceContext_IASetPrimitiveTopology(g->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D11DeviceContext_VSSetConstantBuffers(g->ctx, 0, 1, &g->cb);
	ID3D11Buffer_Release(vb);
	ID3D11Buffer_Release(ib);

	td.Width = 2;
	td.Height = 1;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = ID3D11Device_CreateTexture2D(g->dev, &td, NULL, &g->staging);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateTexture2D (staging)", hr, EXIT_SETUP);
	for (int i = 0; i < QUERY_RING; i++) {
		hr = ID3D11Device_CreateQuery(g->dev, &qd, &g->queries[i]);
		if (FAILED(hr))
			fail_hr("ID3D11Device::CreateQuery", hr, EXIT_SETUP);
	}
}

static void create_device(struct gfx *g, IDXGIAdapter1 *ad)
{
	static const D3D_FEATURE_LEVEL levels[] = {
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
	};
	D3D_FEATURE_LEVEL got;
	HRESULT hr;

	wd_arm("D3D11CreateDevice", CREATE_TIMEOUT_MS);
	hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL,
			       D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 4,
			       D3D11_SDK_VERSION, &g->dev, &got, &g->ctx);
	wd_disarm();
	if (FAILED(hr))
		fail_hr("D3D11CreateDevice", hr, EXIT_SETUP);
	logf_("feature level %u_%u\n", ((unsigned)got >> 12) & 0xf, ((unsigned)got >> 8) & 0xf);
}

static void bind_target(struct gfx *g)
{
	D3D11_VIEWPORT vp = { 0, 0, (float)g->w, (float)g->h, 0, 1 };
	HRESULT hr = ID3D11Device_CreateRenderTargetView(g->dev, (ID3D11Resource *)g->target,
							 NULL, &g->rtv);

	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateRenderTargetView", hr, EXIT_SETUP);
	ID3D11DeviceContext_OMSetRenderTargets(g->ctx, 1, &g->rtv, NULL);
	ID3D11DeviceContext_RSSetViewports(g->ctx, 1, &vp);
}

static void get_backbuffer(struct gfx *g)
{
	HRESULT hr = IDXGISwapChain1_GetBuffer(g->sc, 0, &IID_ID3D11Texture2D, (void **)&g->target);

	if (FAILED(hr))
		fail_hr("IDXGISwapChain1::GetBuffer", hr, EXIT_SETUP);
	bind_target(g);
}

static void create_offscreen(struct gfx *g)
{
	D3D11_TEXTURE2D_DESC td = { 0 };
	HRESULT hr;

	td.Width = g->w;
	td.Height = g->h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET;
	hr = ID3D11Device_CreateTexture2D(g->dev, &td, NULL, &g->target);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateTexture2D (offscreen target)", hr, EXIT_SETUP);
	bind_target(g);
}

static void __attribute__((noreturn)) device_lost(struct gfx *g, const char *what, HRESULT hr);

static void create_frame_copy(struct gfx *g)
{
	D3D11_TEXTURE2D_DESC td = { 0 };
	HRESULT hr;

	td.Width = g->w;
	td.Height = g->h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = ID3D11Device_CreateTexture2D(g->dev, &td, NULL, &g->frame);
	if (FAILED(hr))
		fail_hr("ID3D11Device::CreateTexture2D (GDI frame copy)", hr, EXIT_SETUP);
}

/* The swap chain is made by the factory that owns the render adapter (its
 * parent), not by a separate one: on a system with several adapters that
 * is the factory DXGI expects. Modes are tried from `first` on. */
static void create_swapchain(struct gfx *g, IDXGIAdapter1 *ad, HWND hwnd, int first)
{
	IDXGIFactory2 *fac2;
	IDXGIFactory5 *fac5;
	HRESULT hr = IDXGIAdapter1_GetParent(ad, &IID_IDXGIFactory2, (void **)&fac2);

	g->hwnd = hwnd;
	g->ad = ad;
	if (FAILED(hr))
		fail_hr("IDXGIAdapter::GetParent(IDXGIFactory2) (needs Windows 8 or later)", hr, EXIT_SETUP);
	if (SUCCEEDED(IDXGIFactory2_QueryInterface(fac2, &IID_IDXGIFactory5, (void **)&fac5))) {
		BOOL allow = FALSE;

		if (SUCCEEDED(IDXGIFactory5_CheckFeatureSupport(fac5, DXGI_FEATURE_PRESENT_ALLOW_TEARING,
								&allow, sizeof allow)) && allow)
			g->tearing = 1;
		IDXGIFactory5_Release(fac5);
	}
	for (int m = first ? first : PM_FLIP_DISCARD; m <= PM_GDI; m++) {
		DXGI_SWAP_CHAIN_DESC1 sd = { 0 };

		if (m == PM_GDI) {
			g->mode = PM_GDI;
			g->tearing = 0;
			g->sc_flags = 0;
			create_offscreen(g);
			create_frame_copy(g);
			logf_("present: %s\n", pm_name[m]);
			IDXGIFactory2_Release(fac2);
			return;
		}
		sd.Width = g->w;
		sd.Height = g->h;
		sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		sd.SampleDesc.Count = 1;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = m == PM_DISCARD ? 1 : 2;
		sd.Scaling = DXGI_SCALING_STRETCH;
		sd.SwapEffect = m == PM_FLIP_DISCARD ? DXGI_SWAP_EFFECT_FLIP_DISCARD
			      : m == PM_FLIP_SEQUENTIAL ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
			      : DXGI_SWAP_EFFECT_DISCARD;
		sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		g->sc_flags = (m == PM_FLIP_DISCARD && g->tearing) ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		sd.Flags = g->sc_flags;
		wd_arm("IDXGIFactory2::CreateSwapChainForHwnd", CREATE_TIMEOUT_MS);
		hr = IDXGIFactory2_CreateSwapChainForHwnd(fac2, (IUnknown *)g->dev, hwnd, &sd, NULL, NULL, &g->sc);
		wd_disarm();
		if (FAILED(hr)) {
			logf_("present: %s refused (CreateSwapChainForHwnd HRESULT 0x%08lx), trying the next\n",
			      pm_name[m], (unsigned long)hr);
			continue;
		}
		g->mode = m;
		if (m != PM_FLIP_DISCARD)
			g->tearing = 0;
		IDXGIFactory2_MakeWindowAssociation(fac2, hwnd, DXGI_MWA_NO_ALT_ENTER);
		IDXGIFactory2_Release(fac2);
		logf_("present: %s, %u buffer(s), tearing %s\n", pm_name[m], sd.BufferCount,
		      g->tearing ? "supported" : "not used");
		get_backbuffer(g);
		return;
	}
}

/* PM_GDI: copy the finished frame to the CPU and draw it into the window. */
static void present_gdi(struct gfx *g)
{
	D3D11_MAPPED_SUBRESOURCE ms;
	ULONGLONG start = GetTickCount64();
	HRESULT hr;

	ID3D11DeviceContext_CopyResource(g->ctx, (ID3D11Resource *)g->frame, (ID3D11Resource *)g->target);
	for (;;) {
		wd_arm("ID3D11DeviceContext::Map (GDI frame)", CALL_TIMEOUT_MS);
		hr = ID3D11DeviceContext_Map(g->ctx, (ID3D11Resource *)g->frame, 0, D3D11_MAP_READ,
					     D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
		wd_disarm();
		if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
			break;
		if (GetTickCount64() - start > GPU_TIMEOUT_MS)
			fail(EXIT_GPUWAIT, "the GPU did not finish a frame within %u ms", GPU_TIMEOUT_MS);
		Sleep(0);
	}
	if (FAILED(hr))
		device_lost(g, "ID3D11DeviceContext::Map (GDI frame)", hr);
	BITMAPINFO bi = { 0 };
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = (LONG)(ms.RowPitch / 4); /* the row pitch, in pixels */
	bi.bmiHeader.biHeight = -(LONG)g->h;            /* top-down */
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	HDC dc = GetDC(g->hwnd);
	if (dc) {
		SetDIBitsToDevice(dc, 0, 0, g->w, g->h, 0, 0, 0, g->h, ms.pData, &bi, DIB_RGB_COLORS);
		ReleaseDC(g->hwnd, dc);
	}
	ID3D11DeviceContext_Unmap(g->ctx, (ID3D11Resource *)g->frame, 0);
}

static void resize(struct gfx *g, UINT w, UINT h)
{
	HRESULT hr;

	ID3D11DeviceContext_OMSetRenderTargets(g->ctx, 0, NULL, NULL);
	ID3D11RenderTargetView_Release(g->rtv);
	ID3D11Texture2D_Release(g->target);
	g->w = w;
	g->h = h;
	if (g->mode == PM_GDI) {
		ID3D11Texture2D_Release(g->frame);
		create_offscreen(g);
		create_frame_copy(g);
		return;
	}
	wd_arm("IDXGISwapChain::ResizeBuffers", CALL_TIMEOUT_MS);
	hr = IDXGISwapChain1_ResizeBuffers(g->sc, 0, w, h, DXGI_FORMAT_UNKNOWN, g->sc_flags);
	wd_disarm();
	if (FAILED(hr))
		fail_hr("IDXGISwapChain::ResizeBuffers", hr, EXIT_SETUP);
	get_backbuffer(g);
}

static void __attribute__((noreturn)) device_lost(struct gfx *g, const char *what, HRESULT hr)
{
	HRESULT why = ID3D11Device_GetDeviceRemovedReason(g->dev);

	fail(EXIT_REMOVED, "%s: device removed or reset (HRESULT 0x%08lx, reason 0x%08lx)",
	     what, (unsigned long)hr, (unsigned long)why);
}

/* ---- frame and checks ---- */

static void draw_frame(struct gfx *g, UINT64 frame, float t)
{
	float bg[4], m[16];
	D3D11_MAPPED_SUBRESOURCE ms;
	HRESULT hr;

	/* every frame: a flip-model Present unbinds the back buffer, so
	 * without this only the clear (which takes the view) reached it and
	 * the cube was never drawn after the first frame (run 12's failed
	 * pixel check: background at the cube's centre) */
	D3D11_VIEWPORT vp = { 0, 0, (float)g->w, (float)g->h, 0, 1 };
	ID3D11DeviceContext_OMSetRenderTargets(g->ctx, 1, &g->rtv, NULL);
	ID3D11DeviceContext_RSSetViewports(g->ctx, 1, &vp);
	bg_color(frame, bg);
	cube_matrix(t, (float)g->w / (float)g->h, m);
	wd_arm("ID3D11DeviceContext::Map (constant buffer)", CALL_TIMEOUT_MS);
	hr = ID3D11DeviceContext_Map(g->ctx, (ID3D11Resource *)g->cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
	wd_disarm();
	if (FAILED(hr))
		device_lost(g, "ID3D11DeviceContext::Map (constant buffer)", hr);
	memcpy(ms.pData, m, sizeof m);
	ID3D11DeviceContext_Unmap(g->ctx, (ID3D11Resource *)g->cb, 0);
	ID3D11DeviceContext_ClearRenderTargetView(g->ctx, g->rtv, bg);
	if (g->heavy) {
		ID3D11DeviceContext_VSSetShader(g->ctx, g->vsi, NULL, 0);
		ID3D11DeviceContext_DrawIndexedInstanced(g->ctx, 36, g->heavy, 0, 0, 0);
		ID3D11DeviceContext_VSSetShader(g->ctx, g->vs, NULL, 0);
	}
	ID3D11DeviceContext_DrawIndexed(g->ctx, 36, 0, 0);
}

/* Polls a query or a staging map without blocking, so a GPU that never
 * finishes gives a clear message instead of a hang. */
static void gpu_wait_query(struct gfx *g, ID3D11Query *q)
{
	ULONGLONG start = GetTickCount64();

	for (;;) {
		HRESULT hr = ID3D11DeviceContext_GetData(g->ctx, (ID3D11Asynchronous *)q, NULL, 0, 0);

		if (hr == S_OK)
			return;
		if (FAILED(hr))
			device_lost(g, "ID3D11DeviceContext::GetData", hr);
		if (GetTickCount64() - start > GPU_TIMEOUT_MS)
			fail(EXIT_GPUWAIT, "the GPU did not finish a frame within %u ms", GPU_TIMEOUT_MS);
		Sleep(0);
	}
}

static int near_u8(BYTE got, float want)
{
	int w = (int)lroundf(want * 255.0f);

	return abs((int)got - w) <= 2;
}

/* Copies the top-left pixel (always background: the cube's bounding sphere
 * stays inside the 60 degree view) and the centre pixel (always cube: the
 * cube contains the point the view axis passes through) and checks both. */
static void check_pixels(struct gfx *g, UINT64 frame)
{
	D3D11_BOX corner = { 0, 0, 0, 1, 1, 1 };
	D3D11_BOX centre = { g->w / 2, g->h / 2, 0, g->w / 2 + 1, g->h / 2 + 1, 1 };
	D3D11_MAPPED_SUBRESOURCE ms;
	ULONGLONG start = GetTickCount64();
	float bg[4];
	HRESULT hr;
	const BYTE *p;

	ID3D11DeviceContext_CopySubresourceRegion(g->ctx, (ID3D11Resource *)g->staging, 0, 0, 0, 0,
						  (ID3D11Resource *)g->target, 0, &corner);
	ID3D11DeviceContext_CopySubresourceRegion(g->ctx, (ID3D11Resource *)g->staging, 0, 1, 0, 0,
						  (ID3D11Resource *)g->target, 0, &centre);
	for (;;) {
		wd_arm("ID3D11DeviceContext::Map (readback)", CALL_TIMEOUT_MS);
		hr = ID3D11DeviceContext_Map(g->ctx, (ID3D11Resource *)g->staging, 0, D3D11_MAP_READ,
					     D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
		wd_disarm();
		if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
			break;
		if (GetTickCount64() - start > GPU_TIMEOUT_MS)
			fail(EXIT_GPUWAIT, "the GPU did not finish the pixel readback within %u ms", GPU_TIMEOUT_MS);
		Sleep(0);
	}
	if (FAILED(hr))
		device_lost(g, "ID3D11DeviceContext::Map (readback)", hr);
	p = ms.pData; /* B, G, R, A per pixel */
	bg_color(frame, bg);
	int bg_ok = near_u8(p[2], bg[0]) && near_u8(p[1], bg[1]) && near_u8(p[0], bg[2]);
	int lim = (int)(CUBE_MIN * 255.0f) - 2;
	int cube_ok = p[6] >= lim && p[5] >= lim && p[4] >= lim;
	BYTE b[8];
	memcpy(b, p, sizeof b);
	ID3D11DeviceContext_Unmap(g->ctx, (ID3D11Resource *)g->staging, 0);
	if (!bg_ok || !cube_ok)
		fail(EXIT_PIXEL, "pixel check: background rgb %u,%u,%u (want %ld,%ld,%ld), "
		     "cube centre rgb %u,%u,%u (want each >= %d)",
		     b[2], b[1], b[0], lroundf(bg[0] * 255.0f), lroundf(bg[1] * 255.0f),
		     lroundf(bg[2] * 255.0f), b[6], b[5], b[4], lim);
}

/* ---- window ---- */

static volatile LONG g_new_w, g_new_h, g_quit;

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_SIZE:
		InterlockedExchange(&g_new_w, LOWORD(lp));
		InterlockedExchange(&g_new_h, HIWORD(lp));
		return 0;
	case WM_KEYDOWN:
		if (wp == VK_ESCAPE)
			DestroyWindow(hwnd);
		return 0;
	case WM_DESTROY:
		g_quit = 1;
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND make_window(void)
{
	WNDCLASSW wc = { 0 };
	RECT r = { 0, 0, WIN_W, WIN_H };
	HWND hwnd;

	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
	wc.lpszClassName = L"d3dspin";
	if (!RegisterClassW(&wc))
		fail(EXIT_SETUP, "RegisterClass failed (error %lu)", GetLastError());
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	hwnd = CreateWindowW(L"d3dspin", L"d3dspin", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
			     r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd)
		fail(EXIT_SETUP, "CreateWindow failed (error %lu)", GetLastError());
	ShowWindow(hwnd, SW_SHOWNORMAL);
	return hwnd;
}

static void pump_messages(void)
{
	MSG m;

	while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
		if (m.message == WM_QUIT)
			g_quit = 1;
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
}

/* ---- main loop ---- */

#define SLOW_FRAME_S 0.050
#define SLOW_LOG_MAX 500

struct stats {
	UINT64 frames, sec_frames, slow, slow_after_check;
	double sec_start, sec_worst, last, last_slow;
	double check_s;  /* how long the last pixel check took */
	int quiet;
	int nbuf;        /* -quiet: slow-frame lines kept for the end */
	int check_prev;  /* the pixel check ran right after the previous frame */
	double fps_min, fps_max;
	int seconds;
};

static double now_s(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER c;

	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart / (double)freq.QuadPart;
}

/* Called once per frame; once a second prints a line (and sets the window
 * title) and returns 1, which is when the caller checks the pixels. */
static char g_slow_lines[SLOW_LOG_MAX][320]; /* -quiet */

static int stats_frame(struct stats *s, HWND hwnd, const char *name, double t)
{
	double ft = t - s->last, span, fps;
	char line[384];

	s->last = t;
	s->frames++;
	s->sec_frames++;
	/* the first frame includes the set-up; a slow frame is logged with the
	 * time of day, the time since the previous one (a regular period shows)
	 * and when it began relative to the per-second line (sec_start: the
	 * moment that line was printed, or would have been with -quiet), to
	 * tell whether the stall follows d3dspin's own once-a-second work */
	if (ft > SLOW_FRAME_S && s->frames > 1) {
		char chk[160] = "", msg[320];
		size_t cl;

		s->slow++;
		if (s->check_prev) {
			s->slow_after_check++;
			snprintf(chk, sizeof chk, "; the pixel check in it took %.1f ms", s->check_s * 1000.0);
		}
		cl = strlen(chk);
		snprintf(chk + cl, sizeof chk - cl, "; began %.1f ms after the per-second %s",
			 (t - ft - s->sec_start) * 1000.0, s->quiet ? "mark (not printed)" : "line");
		if (s->slow <= SLOW_LOG_MAX) {
			SYSTEMTIME st;

			GetLocalTime(&st);
			if (s->last_slow > 0)
				snprintf(msg, sizeof msg,
					 "slow frame: %.1f ms at %02u:%02u:%02u.%03u, %.3f s after the previous one%s",
					 ft * 1000.0, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
					 t - s->last_slow, chk);
			else
				snprintf(msg, sizeof msg, "slow frame: %.1f ms at %02u:%02u:%02u.%03u (first)%s",
					 ft * 1000.0, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, chk);
			if (s->quiet) {
				memcpy(g_slow_lines[s->nbuf++], msg, sizeof msg);
			} else {
				logf_("%s\n", msg);
				if (s->slow == SLOW_LOG_MAX)
					logf_("slow frame: %d logged, counting the rest silently\n", SLOW_LOG_MAX);
			}
		}
		s->last_slow = t;
	}
	s->check_prev = 0;
	if (ft > s->sec_worst)
		s->sec_worst = ft;
	span = t - s->sec_start;
	if (span < 1.0)
		return 0;
	fps = (double)s->sec_frames / span;
	s->seconds++;
	if (s->seconds == 1 || fps < s->fps_min)
		s->fps_min = fps;
	if (fps > s->fps_max)
		s->fps_max = fps;
	if (!s->quiet) {
		snprintf(line, sizeof line, "%3d s  %7.1f fps  %6.2f ms avg  %6.2f ms worst  %s",
			 s->seconds, fps, span * 1000.0 / (double)s->sec_frames, s->sec_worst * 1000.0,
			 name);
		logf_("%s\n", line);
		if (hwnd)
			SetWindowTextA(hwnd, line);
	}
	s->sec_start = t;
	s->sec_frames = 0;
	s->sec_worst = 0;
	return 1;
}

static void run(struct gfx *g, HWND hwnd, const struct opts *o, const char *name)
{
	struct stats s = { 0 };
	double t0 = now_s();
	UINT64 frame = 0;

	s.sec_start = s.last = t0;
	s.quiet = o->quiet;
	if (o->quiet)
		logf_("quiet: no per-second lines; slow frames listed after the run\n");
	while (!g_quit) {
		double t;

		if (hwnd) {
			UINT w, h;

			pump_messages();
			if (g_quit)
				break;
			w = (UINT)g_new_w;
			h = (UINT)g_new_h;
			if (w == 0 || h == 0) { /* minimized: nothing to draw */
				Sleep(50);
				continue;
			}
			if (w != g->w || h != g->h)
				resize(g, w, h);
		}
		t = now_s();
		draw_frame(g, frame, (float)(t - t0));
		if (!hwnd) {
			/* No Present to throttle the CPU: wait for the frame
			 * QUERY_RING-1 back so at most that many are queued. */
			ID3D11Query *q = g->queries[frame % QUERY_RING];

			if (frame >= QUERY_RING)
				gpu_wait_query(g, q);
			ID3D11DeviceContext_End(g->ctx, (ID3D11Asynchronous *)q);
		}
		if (stats_frame(&s, hwnd, name, now_s()) && !o->nocheck) {
			double c0 = now_s();

			check_pixels(g, frame);
			s.check_s = now_s() - c0;
			s.check_prev = 1;
		}
		if (hwnd && g->mode == PM_GDI) {
			present_gdi(g);
		} else if (hwnd) {
			HRESULT hr;

			wd_arm("IDXGISwapChain::Present", CALL_TIMEOUT_MS);
			hr = IDXGISwapChain1_Present(g->sc, o->vsync ? 1 : 0,
						     (!o->vsync && g->tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0);
			wd_disarm();
			if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
				device_lost(g, "IDXGISwapChain::Present", hr);
			if (FAILED(hr)) {
				/* the swap chain was made but cannot present (a
				 * cross-adapter case): the next mode */
				logf_("present: %s: Present failed (HRESULT 0x%08lx), trying the next mode\n",
				      pm_name[g->mode], (unsigned long)hr);
				ID3D11DeviceContext_OMSetRenderTargets(g->ctx, 0, NULL, NULL);
				ID3D11RenderTargetView_Release(g->rtv);
				ID3D11Texture2D_Release(g->target);
				IDXGISwapChain1_Release(g->sc);
				g->sc = NULL;
				ID3D11DeviceContext_Flush(g->ctx);
				create_swapchain(g, g->ad, hwnd, g->mode + 1);
			}
		}
		frame++;
		if (o->seconds && s.seconds >= o->seconds)
			break;
	}
	t0 = now_s() - t0;
	for (int i = 0; i < s.nbuf; i++)
		logf_("%s\n", g_slow_lines[i]);
	logf_("summary: %s, %s, %s, heavy %d%s%s: %d s, %llu frames, average %.1f fps, min %.1f, max %.1f "
	      "(per-second), %llu frames over %.0f ms (%llu of them with the pixel check)\n",
	      name, hwnd ? pm_name[g->mode] : "headless", o->vsync ? "vsync" : "no vsync", o->heavy,
	      o->nocheck ? ", no check" : "", o->quiet ? ", quiet" : "", s.seconds, (unsigned long long)s.frames,
	      t0 > 0 ? (double)s.frames / t0 : 0.0, s.fps_min, s.fps_max, (unsigned long long)s.slow,
	      SLOW_FRAME_S * 1000.0, (unsigned long long)s.slow_after_check);
}

int main(int argc, char **argv)
{
	struct opts o;
	struct gfx g = { 0 };
	IDXGIFactory1 *fac;
	IDXGIAdapter1 *ad;
	HWND hwnd = NULL;
	char name[256];
	HRESULT hr;

	parse_args(argc, argv, &o);
	log_open();
	if (!CreateThread(NULL, 0, wd_thread, NULL, 0, NULL))
		fail(EXIT_SETUP, "cannot start the watchdog thread (error %lu)", GetLastError());
	hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac);
	if (FAILED(hr))
		fail_hr("CreateDXGIFactory1", hr, EXIT_SETUP);
	ad = pick_adapter(fac, o.adapter, name, sizeof name);
	if (o.list)
		return EXIT_OK;
	create_device(&g, ad);
	g.w = WIN_W;
	g.h = WIN_H;
	g.heavy = (UINT)o.heavy * 1000u;
	if (g.heavy)
		logf_("heavy: %u extra cubes per frame\n", g.heavy);
	setup_scene(&g);
	if (o.headless) {
		create_offscreen(&g);
		logf_("headless: offscreen %ux%u target%s\n", g.w, g.h,
		      o.vsync ? "" : " (-novsync has no effect: nothing is presented)");
	} else {
		/* before the window exists: its first WM_SIZE has the real
		 * client size, which may differ from the requested one */
		g_new_w = (LONG)g.w;
		g_new_h = (LONG)g.h;
		hwnd = make_window();
		create_swapchain(&g, ad, hwnd, o.present);
	}
	logf_("rendering, %s; pixels checked once a second\n", o.vsync ? "vsync on" : "vsync off");
	run(&g, hwnd, &o, name);
	if (g_log)
		fclose(g_log);
	/* No cleanup: the process ends here and Windows frees everything. */
	return EXIT_OK;
}
