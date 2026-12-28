/* SPDX-License-Identifier: EUPL-1.2 */
/* dxgi.cpp: DXGI, see dxgi.h */
#include "dxgi.h"

#include <algorithm>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/sysmacros.h>
#include <time.h>

namespace rxd3d {

RXG_D3D_HOST host;

RXG_SURFACE Screenless()
{
	RXG_SURFACE s = {};
	s.size = sizeof s;
	if (host.Query)
		host.Query(nullptr, &s);
	return s;
}

// ---- the graphics card ------------------------------------------------------------------

struct Card {
	Caps caps;
	UINT vendor, device, subsystem, revision;
	uint64_t memory, shared;
	bool good;
};

static UINT ReadId(dev_t node, const char *name)
{
	char path[128];
	unsigned v = 0;
	snprintf(path, sizeof path, "/sys/dev/char/%u:%u/device/%s", major(node), minor(node), name);
	if (FILE *f = fopen(path, "r")) {
		if (fscanf(f, "%x", &v) != 1)
			v = 0;
		fclose(f);
	}
	return v;
}

static Card Look()
{
	Card c = {};
	rxegl::Display *d = rxegl::display(Screenless());
	if (!d || !d->noconfig)
		return c;
	eglBindAPI(EGL_OPENGL_API);
	const EGLDisplay display = eglGetCurrentDisplay();
	const EGLContext context = eglGetCurrentContext();
	const EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	static const EGLint want[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
	const EGLContext mine = eglCreateContext(d->egl, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, want);
	if (!mine)
		return c;
	eglMakeCurrent(d->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, mine);
	const char *why = nullptr;
	if (LoadGl(&why)) {
		ReadCaps(&c.caps);
		c.good = true;
	}
	if (context != EGL_NO_CONTEXT)
		eglMakeCurrent(display, draw, read, context);
	else
		eglMakeCurrent(d->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(d->egl, mine);

	auto attribute = (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress("eglQueryDisplayAttribEXT");
	auto string = (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
	EGLAttrib device = 0;
	struct stat s;
	if (!c.caps.software && attribute && string && attribute(d->egl, EGL_DEVICE_EXT, &device) && device) {
		const char *path = string((EGLDeviceEXT)device, EGL_DRM_DEVICE_FILE_EXT);
		if (path && !stat(path, &s)) {
			c.vendor = ReadId(s.st_rdev, "vendor");
			c.device = ReadId(s.st_rdev, "device");
			c.subsystem = ReadId(s.st_rdev, "subsystem_device") << 16 | ReadId(s.st_rdev, "subsystem_vendor");
			c.revision = ReadId(s.st_rdev, "revision");
		}
	}
	if (!c.vendor)
		c.vendor = 0x10005;	// Mesa's own number at Khronos
	struct sysinfo i = {};
	sysinfo(&i);
	const uint64_t ram = (uint64_t)i.totalram * i.mem_unit;
	c.shared = ram / 2;
	c.memory = c.caps.memory ? c.caps.memory : ram / 4;
	c.memory = c.memory < 512u << 20 ? 512u << 20 : c.memory;
	return c;
}

static const Card &TheCard()
{
	static const Card c = Look();
	return c;
}

// ---- factory --------------------------------------------------------------------------------

HRESULT Factory::EnumAdapterByGpuPreference(UINT i, DXGI_GPU_PREFERENCE, REFIID riid, void **out)
{
	if (!out)
		return DXGI_ERROR_INVALID_CALL;
	*out = nullptr;
	if (i || !TheCard().good)
		return DXGI_ERROR_NOT_FOUND;
	Adapter *a = new Adapter(this);
	const HRESULT hr = a->QueryInterface(riid, out);
	a->Release();
	return hr;
}
HRESULT Factory::EnumAdapters(UINT i, IDXGIAdapter **out) { return EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_UNSPECIFIED, IID_IDXGIAdapter, (void **)out); }
HRESULT Factory::EnumAdapters1(UINT i, IDXGIAdapter1 **out) { return EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_UNSPECIFIED, IID_IDXGIAdapter1, (void **)out); }
HRESULT Factory::EnumWarpAdapter(REFIID riid, void **out) { return EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_UNSPECIFIED, riid, out); }
HRESULT Factory::EnumAdapterByLuid(LUID id, REFIID riid, void **out) { return EnumAdapterByGpuPreference(id.LowPart == 1 && !id.HighPart ? 0 : 1, DXGI_GPU_PREFERENCE_UNSPECIFIED, riid, out); }

HRESULT Factory::CheckFeatureSupport(DXGI_FEATURE f, void *out, UINT size)
{
	if (f != DXGI_FEATURE_PRESENT_ALLOW_TEARING || size != sizeof(BOOL) || !out)
		return DXGI_ERROR_INVALID_CALL;
	*(BOOL *)out = TRUE;
	return S_OK;
}

HRESULT Factory::CreateSwapChain(IUnknown *device, DXGI_SWAP_CHAIN_DESC *d, IDXGISwapChain **out)
{
	if (!d)
		return DXGI_ERROR_INVALID_CALL;
	const DXGI_SWAP_CHAIN_DESC1 e = { d->BufferDesc.Width, d->BufferDesc.Height, d->BufferDesc.Format, FALSE, d->SampleDesc, d->BufferUsage, d->BufferCount, DXGI_SCALING_STRETCH, d->SwapEffect, DXGI_ALPHA_MODE_UNSPECIFIED,
		d->Flags };
	const DXGI_SWAP_CHAIN_FULLSCREEN_DESC f = { d->BufferDesc.RefreshRate, d->BufferDesc.ScanlineOrdering, d->BufferDesc.Scaling, d->Windowed };
	IDXGISwapChain1 *s = nullptr;
	const HRESULT hr = CreateSwapChainForHwnd(device, d->OutputWindow, &e, &f, nullptr, out ? &s : nullptr);
	if (out)
		*out = s;
	return hr;
}

HRESULT Factory::CreateSwapChainForHwnd(IUnknown *u, HWND w, const DXGI_SWAP_CHAIN_DESC1 *d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *full, IDXGIOutput *, IDXGISwapChain1 **out)
{
	if (out)
		*out = nullptr;
	if (!u || !d || !out || !w || (host.IsWindow && !host.IsWindow(w)))
		return DXGI_ERROR_INVALID_CALL;
	const Format *f = FindFormat(d->Format);
	if (!f || !(f->support & (D3D11_FORMAT_SUPPORT_DISPLAY | D3D11_FORMAT_SUPPORT_BACK_BUFFER_CAST)) || d->BufferCount > 16 || !d->SampleDesc.Count)
		return DXGI_ERROR_INVALID_CALL;
	ID3D11Device *front = nullptr;
	if (u->QueryInterface(IID_ID3D11Device, (void **)&front) != S_OK)
		return DXGI_ERROR_UNSUPPORTED;
	Device11 *device = static_cast<Device11 *>(static_cast<ID3D11Device5 *>(front));
	static const DXGI_SWAP_CHAIN_FULLSCREEN_DESC windowed = { { 0, 0 }, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED, TRUE };
	SwapChain *s = new SwapChain(this, device, w, *d, full ? *full : windowed);
	front->Release();		// the chain has its own
	if (HRESULT hr = s->Start()) {
		s->Release();
		return hr;
	}
	*out = s;
	return S_OK;
}

// ---- adapter ----------------------------------------------------------------------------------

HRESULT Adapter::GetDesc3(DXGI_ADAPTER_DESC3 *out)
{
	if (!out)
		return E_INVALIDARG;
	const Card &c = TheCard();
	*out = {};
	for (size_t i = 0; i < 127 && c.caps.renderer[i]; i++)
		out->Description[i] = (unsigned char)c.caps.renderer[i];
	out->VendorId = c.vendor;
	out->DeviceId = c.device;
	out->SubSysId = c.subsystem;
	out->Revision = c.revision;
	out->DedicatedVideoMemory = c.memory;
	out->SharedSystemMemory = c.shared;
	out->AdapterLuid.LowPart = 1;
	out->GraphicsPreemptionGranularity = DXGI_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
	out->ComputePreemptionGranularity = DXGI_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
	return S_OK;
}
template<class D> static HRESULT Older(Adapter *a, D *out)	// the newer descriptions only add members at the end
{
	DXGI_ADAPTER_DESC3 d;
	if (!out)
		return E_INVALIDARG;
	a->GetDesc3(&d);
	memcpy(out, &d, sizeof *out);
	return S_OK;
}
HRESULT Adapter::GetDesc(DXGI_ADAPTER_DESC *out) { return Older(this, out); }
HRESULT Adapter::GetDesc1(DXGI_ADAPTER_DESC1 *out) { return Older(this, out); }
HRESULT Adapter::GetDesc2(DXGI_ADAPTER_DESC2 *out) { return Older(this, out); }

HRESULT Adapter::CheckInterfaceSupport(REFGUID id, LARGE_INTEGER *version)
{
	if (id != IID_IDXGIDevice && id != IID_ID3D10Device)	// "only for Direct3D 10": programs ask for the driver's version this way
		return DXGI_ERROR_UNSUPPORTED;
	if (version)
		version->QuadPart = 27ll << 48 | 20ll << 32 | 100ll << 16 | 9000;	// as the drivers of Windows 10 count: 27.20.100.9000
	return S_OK;
}

HRESULT Adapter::QueryVideoMemoryInfo(UINT, DXGI_MEMORY_SEGMENT_GROUP g, DXGI_QUERY_VIDEO_MEMORY_INFO *out)
{
	const Card &c = TheCard();
	const uint64_t all = g == DXGI_MEMORY_SEGMENT_GROUP_LOCAL ? c.memory : c.shared;
	*out = { all / 10 * 9, 0, all / 2, 0 };
	return S_OK;
}

HRESULT Adapter::EnumOutputs(UINT i, IDXGIOutput **out)
{
	if (!out)
		return DXGI_ERROR_INVALID_CALL;
	*out = nullptr;
	const std::vector<Screen> all = Screens();
	if (i >= all.size())
		return DXGI_ERROR_NOT_FOUND;
	*out = new Output(this, all[i]);
	return S_OK;
}

// ---- screens --------------------------------------------------------------------------------------

struct MonitorInfo { DWORD size; RECT monitor, work; DWORD flags; WCHAR device[32]; };		// MONITORINFOEXW
static_assert(sizeof(MonitorInfo) == 104, "MONITORINFOEXW");
struct DevMode {			// DEVMODEW, as displays use it
	WCHAR name[32];
	WORD spec, driver, size, extra;
	DWORD fields;
	LONG x, y;
	DWORD orientation, fixed;
	SHORT unused[5];
	WCHAR form[32];
	WORD pixels;
	DWORD bits, width, height, flags, frequency, rest[8];
};
static_assert(sizeof(DevMode) == 220, "DEVMODEW");

static BOOL CALLBACK Found(HMONITOR m, HDC, RECT *, LPARAM to)
{
	MonitorInfo i = {};
	i.size = sizeof i;
	if (host.GetMonitorInfoW(m, &i)) {
		Screen s = { m, i.monitor, {} };
		memcpy(s.name, i.device, sizeof s.name);
		std::vector<Screen> *all = (std::vector<Screen> *)to;
		all->insert(i.flags & 1 ? all->begin() : all->end(), s);	// the primary one first
	}
	return TRUE;
}

std::vector<Screen> Screens()
{
	std::vector<Screen> all;
	if (host.EnumDisplayMonitors && host.GetMonitorInfoW)
		host.EnumDisplayMonitors(nullptr, nullptr, (void *)Found, (LPARAM)&all);
	if (all.empty())
		all.push_back({ nullptr, { 0, 0, 1920, 1080 }, L"\\\\.\\DISPLAY1" });
	return all;
}

HRESULT Output::GetDesc1(DXGI_OUTPUT_DESC1 *out)
{
	if (!out)
		return E_INVALIDARG;
	*out = {};
	memcpy(out->DeviceName, screen.name, sizeof out->DeviceName);
	out->DesktopCoordinates = screen.at;
	out->AttachedToDesktop = TRUE;
	out->Rotation = DXGI_MODE_ROTATION_IDENTITY;
	out->Monitor = screen.monitor;
	out->BitsPerColor = 8;
	out->ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
	static const FLOAT srgb[8] = { 0.64f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f, 0.3127f, 0.3290f };
	memcpy(out->RedPrimary, srgb, sizeof srgb);
	out->MinLuminance = 0.5f;
	out->MaxLuminance = out->MaxFullFrameLuminance = 270;
	return S_OK;
}

HRESULT Output::GetDesc(DXGI_OUTPUT_DESC *out)
{
	DXGI_OUTPUT_DESC1 d;
	if (!out)
		return E_INVALIDARG;
	GetDesc1(&d);
	memcpy(out, &d, sizeof *out);
	return S_OK;
}

std::vector<DXGI_MODE_DESC1> Output::Modes(DXGI_FORMAT id, UINT flags) const
{
	std::vector<DXGI_MODE_DESC1> all;
	const Format *f = FindFormat(id);
	if (!f || !(f->support & D3D11_FORMAT_SUPPORT_DISPLAY))
		return all;
	auto add = [&](UINT w, UINT h, UINT hz) {
		for (DXGI_MODE_SCALING s : { DXGI_MODE_SCALING_UNSPECIFIED, DXGI_MODE_SCALING_CENTERED, DXGI_MODE_SCALING_STRETCHED }) {
			if (s != DXGI_MODE_SCALING_UNSPECIFIED && !(flags & DXGI_ENUM_MODES_SCALING))
				continue;
			const DXGI_MODE_DESC1 m = { w, h, { hz, 1 }, id, DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE, s, FALSE };
			bool there = false;
			for (const DXGI_MODE_DESC1 &o : all)
				there |= !memcmp(&o, &m, sizeof m);
			if (!there)
				all.push_back(m);
		}
	};
	DevMode m = {};
	m.size = sizeof m;
	for (DWORD i = 0; host.EnumDisplaySettingsW && host.EnumDisplaySettingsW(screen.name, i, &m); i++)
		if (m.bits == 32)
			add(m.width, m.height, m.frequency > 1 ? m.frequency : 60);
	if (all.empty()) {
		static const uint16_t usual[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 720 }, { 1280, 800 }, { 1280, 1024 }, { 1360, 768 }, { 1440, 900 }, { 1600, 900 }, { 1680, 1050 },
			{ 1920, 1080 }, { 1920, 1200 }, { 2560, 1440 }, { 2560, 1600 }, { 3840, 2160 } };
		const UINT w = (UINT)(screen.at.right - screen.at.left), h = (UINT)(screen.at.bottom - screen.at.top);
		for (const auto &u : usual)
			if (u[0] <= w && u[1] <= h && (u[0] != w || u[1] != h))
				add(u[0], u[1], 60);
		add(w, h, 60);
	}
	std::sort(all.begin(), all.end(), [](const DXGI_MODE_DESC1 &a, const DXGI_MODE_DESC1 &b) {
		return a.Width != b.Width ? a.Width < b.Width : a.Height != b.Height ? a.Height < b.Height : a.RefreshRate.Numerator != b.RefreshRate.Numerator ? a.RefreshRate.Numerator < b.RefreshRate.Numerator : a.Scaling < b.Scaling;
	});
	return all;
}

HRESULT Output::GetDisplayModeList1(DXGI_FORMAT f, UINT flags, UINT *n, DXGI_MODE_DESC1 *out)
{
	if (!n)
		return DXGI_ERROR_INVALID_CALL;
	const std::vector<DXGI_MODE_DESC1> all = Modes(f, flags);
	if (!out) {
		*n = (UINT)all.size();
		return S_OK;
	}
	const UINT room = *n;
	*n = (UINT)(all.size() < room ? all.size() : room);
	if (*n)
		memcpy(out, all.data(), *n * sizeof *out);
	return all.size() > room ? DXGI_ERROR_MORE_DATA : S_OK;
}

HRESULT Output::GetDisplayModeList(DXGI_FORMAT f, UINT flags, UINT *n, DXGI_MODE_DESC *out)
{
	if (!n || !out)
		return GetDisplayModeList1(f, flags, n, nullptr);
	std::vector<DXGI_MODE_DESC1> all(*n + 1);
	const HRESULT hr = GetDisplayModeList1(f, flags, n, all.data());
	for (UINT i = 0; i < *n; i++)
		memcpy(&out[i], &all[i], sizeof *out);
	return hr;
}

HRESULT Output::FindClosestMatchingMode1(const DXGI_MODE_DESC1 *want, DXGI_MODE_DESC1 *out, IUnknown *device)
{
	if (!want || !out || !want->Width != !want->Height || (want->Format == DXGI_FORMAT_UNKNOWN && !device))
		return DXGI_ERROR_INVALID_CALL;
	const DXGI_FORMAT f = want->Format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_R8G8B8A8_UNORM : want->Format;
	const std::vector<DXGI_MODE_DESC1> all = Modes(f, 0);
	const long w = want->Width ? (long)want->Width : screen.at.right - screen.at.left, h = want->Height ? (long)want->Height : screen.at.bottom - screen.at.top;
	const double hz = want->RefreshRate.Denominator && want->RefreshRate.Numerator ? (double)want->RefreshRate.Numerator / want->RefreshRate.Denominator : 60;
	double best = 1e30;
	for (const DXGI_MODE_DESC1 &m : all) {
		const double mhz = (double)m.RefreshRate.Numerator / m.RefreshRate.Denominator;
		const double off = (double)(labs((long)m.Width - w) + labs((long)m.Height - h)) * 1000 + (mhz > hz ? mhz - hz : hz - mhz);
		if (off < best) {
			best = off;
			*out = m;
		}
	}
	return all.empty() ? DXGI_ERROR_NOT_FOUND : S_OK;
}

HRESULT Output::FindClosestMatchingMode(const DXGI_MODE_DESC *want, DXGI_MODE_DESC *out, IUnknown *device)
{
	DXGI_MODE_DESC1 w = {}, o = {};
	if (!want || !out)
		return DXGI_ERROR_INVALID_CALL;
	memcpy(&w, want, sizeof *want);
	const HRESULT hr = FindClosestMatchingMode1(&w, &o, device);
	memcpy(out, &o, sizeof *out);
	return hr;
}

HRESULT Output::WaitForVBlank()
{
	const long frame = 16666667;	// no display server tells an outsider: the next multiple of a frame's time
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	t.tv_nsec = (t.tv_nsec / frame + 1) * frame;
	if (t.tv_nsec >= 1000000000) {
		t.tv_nsec -= 1000000000;
		t.tv_sec++;
	}
	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr);
	return S_OK;
}

HRESULT Output::GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *out)
{
	*out = {};
	out->MaxConvertedValue = 1;
	out->NumGammaControlPoints = 256;
	for (int i = 0; i < 256; i++)
		out->ControlPointPositions[i] = (float)i / 255;
	return S_OK;
}

HRESULT Output::GetGammaControl(DXGI_GAMMA_CONTROL *out)
{
	*out = {};
	out->Scale = { 1, 1, 1 };
	for (int i = 0; i < 1025; i++) {
		const float v = i < 256 ? (float)i / 255 : 1;
		out->GammaCurve[i] = { v, v, v };
	}
	return S_OK;
}

// ---- swap chains -------------------------------------------------------------------------------------

SwapChain::SwapChain(Factory *f, Device11 *d, HWND w, const DXGI_SWAP_CHAIN_DESC1 &desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC &full) :
	Dxgi(static_cast<IDXGIFactory7 *>(f)), device(d), window(w), desc(desc), full(full)
{
	device->AddRef();
}

SwapChain::~SwapChain()
{
	if (!full.Windowed)
		SetFullscreenState(FALSE, nullptr);
	if (back)
		back->Drop();
	if (shown)
		shown->Drop();
	if (waitable && host.CloseHandle)
		host.CloseHandle(waitable);
	device->Send();			// the window may go right after us
	hung.Clear();
	device->Release();
}

bool SwapChain::Where(RXG_SURFACE *s)
{
	*s = {};
	s->size = sizeof *s;
	return (host.Query && host.Query(window, s)) || (host.Acquire && host.Acquire(window, 0, s));
}

void SwapChain::Fill()
{
	if (desc.Width && desc.Height)
		return;
	RECT r = {};
	RXG_SURFACE s;
	if (host.GetClientRect && host.GetClientRect(window, &r)) {
		s.width = r.right;
		s.height = r.bottom;
	} else {
		Where(&s);
	}
	desc.Width = desc.Width ? desc.Width : s.width > 0 ? (UINT)s.width : 8;
	desc.Height = desc.Height ? desc.Height : s.height > 0 ? (UINT)s.height : 8;
}

HRESULT SwapChain::Buffers()
{
	const D3D11_TEXTURE2D_DESC1 d = { desc.Width, desc.Height, 1, 1, desc.Format, desc.SampleDesc, D3D11_USAGE_DEFAULT, BindOf(desc.BufferUsage), 0, 0, D3D11_TEXTURE_LAYOUT_UNDEFINED };
	ID3D11Texture2D1 *t = nullptr;
	if (HRESULT hr = device->CreateTexture2D1(&d, nullptr, &t))
		return hr;
	Texture2D11 *next = static_cast<Texture2D11 *>(t);
	next->backbuffer = true;
	next->castable = true;
	next->Inner();
	if (back)
		back->Drop();
	back = next;
	return S_OK;
}

HRESULT SwapChain::Start()
{
	Fill();
	if (!desc.BufferCount)
		desc.BufferCount = 1;
	if (HRESULT hr = Buffers())
		return hr;
	shown = new Window(device);
	shown->Inner();
	latency = desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT ? 1 : 0;	// 0: the device's
	if (!full.Windowed) {
		full.Windowed = TRUE;
		SetFullscreenState(TRUE, nullptr);
	}
	return S_OK;
}

HRESULT SwapChain::GetBuffer(UINT i, REFIID riid, void **out)
{
	if (!out)
		return E_INVALIDARG;
	*out = nullptr;
	return i < desc.BufferCount ? back->QueryInterface(riid, out) : DXGI_ERROR_INVALID_CALL;
}

HRESULT SwapChain::Present(UINT interval, UINT flags)
{
	if (interval > 4)
		return DXGI_ERROR_INVALID_CALL;
	if (device->lost)
		return DXGI_ERROR_DEVICE_RESET;
	RXG_SURFACE at;
	const bool there = Where(&at);
	const bool hidden = !there || at.width <= 0 || at.height <= 0 || (host.IsIconic && host.IsIconic(window));
	if (flags & DXGI_PRESENT_TEST)
		return hidden ? DXGI_STATUS_OCCLUDED : S_OK;
	if (hidden)
		at.platform = RXG_NONE;
	const std::unique_lock<std::recursive_mutex> gate = device->guarded ? std::unique_lock<std::recursive_mutex>(device->gate) : std::unique_lock<std::recursive_mutex>();
	Window *w = shown;
	Texture *t = back;
	const uint32_t every = hidden && !interval ? 1 : flags & DXGI_PRESENT_ALLOW_TEARING ? 0 : interval;
	device->main.Emit([w, at, t, every](Gpu &g) { g.Present(w, at, t, every, 60); });
	if (Flips())
		device->immediate->Unbind(back);
	device->Send();
	presents++;
	frames++;
	const UINT behind = latency ? latency : device->latency;
	if (frames > behind)
		device->WaitFor(w->shown, frames - behind);
	if (waitable && host.ReleaseSemaphore)
		host.ReleaseSemaphore(waitable, 1, nullptr);
	return hidden ? DXGI_STATUS_OCCLUDED : S_OK;
}

HRESULT SwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC *out)
{
	if (!out)
		return E_INVALIDARG;
	*out = { { desc.Width, desc.Height, full.RefreshRate, desc.Format, full.ScanlineOrdering, full.Scaling }, desc.SampleDesc, desc.BufferUsage, desc.BufferCount, window, full.Windowed, desc.SwapEffect, desc.Flags };
	return S_OK;
}

HRESULT SwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *out)
{
	*out = full;
	return S_OK;
}

HRESULT SwapChain::ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags)
{
	if (back->Used() || n > 16)
		return DXGI_ERROR_INVALID_CALL;		// the program must have given the old ones back
	device->immediate->Unbind(back);
	const DXGI_SWAP_CHAIN_DESC1 old = desc;
	desc.Width = w;
	desc.Height = h;
	desc.BufferCount = n ? n : desc.BufferCount;
	desc.Format = f == DXGI_FORMAT_UNKNOWN ? desc.Format : f;
	desc.Flags = flags;
	Fill();
	const HRESULT hr = Buffers();
	if (hr != S_OK)
		desc = old;
	return hr;
}

HRESULT SwapChain::GetContainingOutput(IDXGIOutput **out)
{
	if (!out)
		return DXGI_ERROR_INVALID_CALL;
	const std::vector<Screen> all = Screens();
	const HMONITOR m = host.MonitorFromWindow ? host.MonitorFromWindow(window, 2) : nullptr;	// MONITOR_DEFAULTTONEAREST
	size_t i = 0;
	while (i + 1 < all.size() && all[i].monitor != m)
		i++;
	if (all[i].monitor != m)
		i = 0;
	Adapter *a = new Adapter(static_cast<Factory *>(static_cast<IDXGIFactory7 *>(parent)));
	*out = new Output(a, all[i]);
	a->Release();
	return S_OK;
}

// ---- fullscreen: a window without a frame over the whole screen. Present scales the picture, so the screen keeps its mode.

HRESULT SwapChain::SetFullscreenState(WINBOOL on, IDXGIOutput *target)
{
	if (!on == !!full.Windowed || !host.SetWindowPos || !host.SetWindowLongPtrW || !host.GetWindowLongPtrW || !host.GetWindowRect)
		return !on == !!full.Windowed ? S_OK : DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
	constexpr int STYLE = -16, EXSTYLE = -20;		// GWL_*
	constexpr LONG_PTR FRAME = 0x00cf0000, POPUP = 0x80000000ll, EDGES = 0x00020301;	// WS_OVERLAPPEDWINDOW, WS_POPUP; client, static, window edge and dialog frame
	constexpr UINT CHANGED = 0x0020 | 0x0040, KEEPORDER = 0x0004;	// SWP_FRAMECHANGED | SWP_SHOWWINDOW, SWP_NOZORDER
	if (on) {
		DXGI_OUTPUT_DESC d = {};
		IDXGIOutput *o = target;
		if (o)
			o->AddRef();
		else
			GetContainingOutput(&o);
		o->GetDesc(&d);
		o->Release();
		style = host.GetWindowLongPtrW(window, STYLE);
		exstyle = host.GetWindowLongPtrW(window, EXSTYLE);
		host.GetWindowRect(window, &before);
		full.Windowed = FALSE;
		host.SetWindowLongPtrW(window, STYLE, (style & ~FRAME) | POPUP);
		host.SetWindowLongPtrW(window, EXSTYLE, exstyle & ~EDGES);
		const RECT &r = d.DesktopCoordinates;
		host.SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, CHANGED);
	} else {
		full.Windowed = TRUE;
		host.SetWindowLongPtrW(window, STYLE, style);
		host.SetWindowLongPtrW(window, EXSTYLE, exstyle);
		host.SetWindowPos(window, nullptr, before.left, before.top, before.right - before.left, before.bottom - before.top, CHANGED | KEEPORDER);
	}
	return S_OK;
}

HRESULT SwapChain::GetFullscreenState(WINBOOL *on, IDXGIOutput **out)
{
	if (on)
		*on = !full.Windowed;
	if (out) {
		*out = nullptr;
		if (!full.Windowed)
			return GetContainingOutput(out);
	}
	return S_OK;
}

HRESULT SwapChain::ResizeTarget(const DXGI_MODE_DESC *m)
{
	if (!m)
		return DXGI_ERROR_INVALID_CALL;
	RECT w = {}, c = {};
	if (!full.Windowed || !m->Width || !m->Height || !host.SetWindowPos || !host.GetWindowRect || !host.GetClientRect || !host.GetWindowRect(window, &w) || !host.GetClientRect(window, &c))
		return S_OK;
	host.SetWindowPos(window, nullptr, 0, 0, (int)m->Width + (w.right - w.left) - c.right, (int)m->Height + (w.bottom - w.top) - c.bottom, 0x0002 | 0x0004 | 0x0010);	// NOMOVE, NOZORDER, NOACTIVATE
	return S_OK;
}

HRESULT SwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS *out)
{
	if (!out)
		return DXGI_ERROR_INVALID_CALL;
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	*out = {};
	out->PresentCount = out->PresentRefreshCount = out->SyncRefreshCount = (UINT)shown->shown.load();
	out->SyncQPCTime.QuadPart = (LONGLONG)t.tv_sec * 10000000 + t.tv_nsec / 100;
	return S_OK;
}

HRESULT SwapChain::SetMaximumFrameLatency(UINT n)
{
	if (!(desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) || !n || n > 16)
		return DXGI_ERROR_INVALID_CALL;
	if (waitable && host.ReleaseSemaphore && n > latency)
		host.ReleaseSemaphore(waitable, (LONG)(n - latency), nullptr);
	latency = n;
	return S_OK;
}

HRESULT SwapChain::GetMaximumFrameLatency(UINT *out)
{
	if (!(desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
		return DXGI_ERROR_INVALID_CALL;
	*out = latency;
	return S_OK;
}

HANDLE SwapChain::GetFrameLatencyWaitableObject()
{
	if (!(desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) || !host.CreateSemaphoreW)
		return nullptr;
	if (!waitable)
		waitable = host.CreateSemaphoreW(nullptr, (LONG)latency, 16, nullptr);
	return waitable;
}

}
