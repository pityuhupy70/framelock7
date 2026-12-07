// FrameLock runtime test harness (Windows only, review7).
//
// This is a REAL runtime test of the hook DLL, not a model: the harness injects FrameLockHook{64,32}.dll into
// itself (LoadLibrary after creating the per-PID shared memory exactly like the launcher does), renders frames
// through a real graphics API, and behaves like a game: it reads QueryPerformanceCounter once at frame start and
// writes that value into the frame's pixels as 40 black/white bars. FrameLock records a LOCKED take. The harness
// then decodes every saved JPEG and requires, for every frame k:
//     value(k) - value(0) == FrameTicks(k+1) - FrameTicks(1)      (exact integer QPC ticks)
// This fails on a skipped, duplicated, interpolated or stale (wrong back buffer) frame, on any clock deviation,
// on a missing/extra/undecodable file, and on a leftover .tmp file.
//
// Exit codes: 0 = PASS, 1 = FAIL, 77 = SKIP (the API/device is not available on this machine; NOT a pass).
// Usage: fltest --dll <FrameLockHookNN.dll> --out <dir> [--api d3d11|d3d11-legacy|d3d12|d3d9|gl] [--frames N]
//        [--fps 60 | 60000/1001] [--size 640x360] [--limiter none|sleep|spin] [--strict] [--slowcpu] [--reader]
//        [--inject-fail-at N] [--inject-transient K] [--inject-delay-ms MS] [--hw] [--timeout S]
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>
#include <GL/gl.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "../../src/shared.h"
#include "../../src/hook/clock_math.h"

namespace {

constexpr int kBars = 42;          // [white guard][40 data bits, MSB first][black guard]
constexpr int kPass = 0, kFail = 1, kSkip = 77;

struct Options {
    std::wstring api = L"d3d11", dll, out, limiter = L"none";
    int frames = 120; LONG fpsNum = 60, fpsDen = 1; int w = 640, h = 360;
    bool strict = false, slowcpu = false, reader = false, hw = false;
    long long injectFailAt = -1; int injectTransient = 0; int injectDelayMs = 0; int timeoutSec = 600;
};

int64_t Qpc() { LARGE_INTEGER li; QueryPerformanceCounter(&li); return li.QuadPart; }   // hooked once the DLL is active
int64_t Freq() { LARGE_INTEGER li; QueryPerformanceFrequency(&li); return li.QuadPart; }

void Say(const wchar_t* fmt, ...) {
    va_list a; va_start(a, fmt); vfwprintf(stdout, fmt, a); va_end(a); fwprintf(stdout, L"\n"); fflush(stdout);
}

void Pattern(std::vector<uint32_t>& img, int w, int h, uint64_t v) {
    img.assign((size_t)w * h, 0xFF808080u);
    const int bw = w / kBars;
    for (int b = 0; b < kBars; ++b) {
        const bool white = b == 0 ? true : b == kBars - 1 ? false : ((v >> (39 - (b - 1))) & 1u) != 0;
        const uint32_t c = white ? 0xFFFFFFFFu : 0xFF000000u;
        for (int y = 0; y < h; ++y)
            for (int x = b * bw; x < (b + 1) * bw; ++x) img[(size_t)y * w + x] = c;
    }
}

// ------------------------------------------------------------------ renderers
LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) { return DefWindowProcW(w, m, wp, lp); }
HWND MakeWindow(int w, int h) {
    WNDCLASSEXW wc = { sizeof(wc) }; wc.style = CS_OWNDC; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FrameLockRuntimeTest"; RegisterClassExW(&wc);
    RECT r = { 0, 0, w, h }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"FrameLock runtime test", WS_OVERLAPPEDWINDOW, 0, 0,
                               r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (wnd) ShowWindow(wnd, SW_SHOWNOACTIVATE);
    return wnd;
}
void Pump() { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } }

struct Renderer {
    virtual ~Renderer() {}
    virtual bool Init(HWND wnd, const Options& o, std::wstring& why) = 0;
    virtual bool Frame(const std::vector<uint32_t>& img) = 0;   // draw + Present
};

struct D3D11R : Renderer {
    bool legacy; IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; int w = 0, h = 0;
    explicit D3D11R(bool l) : legacy(l) {}
    bool Init(HWND wnd, const Options& o, std::wstring& why) override {
        w = o.w; h = o.h;
        DXGI_SWAP_CHAIN_DESC sd = {};
        sd.BufferDesc.Width = w; sd.BufferDesc.Height = h; sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = wnd; sd.Windowed = TRUE;
        // Flip model with 3 buffers is the configuration in which a wrong back-buffer choice shows up as stale frames.
        sd.BufferCount = legacy ? 1 : 3; sd.SwapEffect = legacy ? DXGI_SWAP_EFFECT_DISCARD : DXGI_SWAP_EFFECT_FLIP_DISCARD;
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, o.hw ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                                   nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
        if (FAILED(hr)) { wchar_t b[96]; swprintf_s(b, L"D3D11CreateDeviceAndSwapChain 0x%08X", (unsigned)hr); why = b; return false; }
        return true;
    }
    bool Frame(const std::vector<uint32_t>& img) override {
        ID3D11Texture2D* bb = nullptr;
        if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return false;
        ctx->UpdateSubresource(bb, 0, nullptr, img.data(), (UINT)w * 4, 0);
        bb->Release();
        return SUCCEEDED(sc->Present(0, 0));
    }
};

struct D3D12R : Renderer {
    ID3D12Device* dev = nullptr; ID3D12CommandQueue* q = nullptr; IDXGISwapChain3* sc = nullptr;
    ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fence = nullptr;
    ID3D12Resource* up = nullptr; HANDLE ev = nullptr; UINT64 fv = 0; int w = 0, h = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; uint8_t* upPtr = nullptr;
    bool Init(HWND wnd, const Options& o, std::wstring& why) override {
        w = o.w; h = o.h;
        IDXGIFactory4* fac = nullptr; IDXGIAdapter1* ad = nullptr;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)))) { why = L"CreateDXGIFactory2"; return false; }
        HRESULT hr = o.hw ? fac->EnumAdapters1(0, &ad) : fac->EnumWarpAdapter(IID_PPV_ARGS(&ad));
        if (FAILED(hr) || !ad) { why = L"no D3D12 adapter (WARP/hardware)"; fac->Release(); return false; }
        hr = D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)); ad->Release();
        if (FAILED(hr)) { wchar_t b[96]; swprintf_s(b, L"D3D12CreateDevice 0x%08X", (unsigned)hr); why = b; fac->Release(); return false; }
        D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) { why = L"CreateCommandQueue"; fac->Release(); return false; }
        DXGI_SWAP_CHAIN_DESC1 d1 = {}; d1.Width = w; d1.Height = h; d1.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d1.SampleDesc.Count = 1;
        d1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d1.BufferCount = 3; d1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* sc1 = nullptr;
        hr = fac->CreateSwapChainForHwnd(q, wnd, &d1, nullptr, nullptr, &sc1); fac->Release();
        if (FAILED(hr) || !sc1) { wchar_t b[96]; swprintf_s(b, L"CreateSwapChainForHwnd 0x%08X", (unsigned)hr); why = b; return false; }
        hr = sc1->QueryInterface(IID_PPV_ARGS(&sc)); sc1->Release(); if (FAILED(hr)) { why = L"IDXGISwapChain3"; return false; }
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl))) ||
            FAILED(cl->Close()) || FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { why = L"D3D12 command objects"; return false; }
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ID3D12Resource* bb = nullptr; if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) { why = L"GetBuffer"; return false; }
        D3D12_RESOURCE_DESC rd = bb->GetDesc(); bb->Release();
        UINT64 total = 0; dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)))) { why = L"upload buffer"; return false; }
        D3D12_RANGE none = { 0, 0 }; if (FAILED(up->Map(0, &none, (void**)&upPtr))) { why = L"Map upload"; return false; }
        return true;
    }
    bool Frame(const std::vector<uint32_t>& img) override {
        for (int y = 0; y < h; ++y) memcpy(upPtr + fp.Offset + (size_t)y * fp.Footprint.RowPitch, img.data() + (size_t)y * w, (size_t)w * 4);
        const UINT idx = sc->GetCurrentBackBufferIndex();
        ID3D12Resource* bb = nullptr; if (FAILED(sc->GetBuffer(idx, IID_PPV_ARGS(&bb)))) return false;
        if (FAILED(al->Reset()) || FAILED(cl->Reset(al, nullptr))) { bb->Release(); return false; }
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = bb;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {}; dst.pResource = bb; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src = {}; src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &b);
        bool ok = SUCCEEDED(cl->Close());
        if (ok) { ID3D12CommandList* l[] = { cl }; q->ExecuteCommandLists(1, l); ok = SUCCEEDED(sc->Present(0, 0)); }
        bb->Release();
        const UINT64 v = ++fv;   // fully synchronous: the upload buffer and allocator are reused next frame
        if (FAILED(q->Signal(fence, v))) return false;
        if (fence->GetCompletedValue() < v) { fence->SetEventOnCompletion(v, ev); WaitForSingleObject(ev, INFINITE); }
        return ok;
    }
};

struct D3D9R : Renderer {
    IDirect3D9* d3d = nullptr; IDirect3DDevice9* dev = nullptr; int w = 0, h = 0;
    bool Init(HWND wnd, const Options& o, std::wstring& why) override {
        w = o.w; h = o.h;
        d3d = Direct3DCreate9(D3D_SDK_VERSION); if (!d3d) { why = L"Direct3DCreate9"; return false; }
        D3DPRESENT_PARAMETERS pp = {}; pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = wnd;
        pp.BackBufferWidth = w; pp.BackBufferHeight = h; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.BackBufferCount = 1;
        pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        if (FAILED(hr)) { wchar_t b[96]; swprintf_s(b, L"IDirect3D9::CreateDevice(HAL) 0x%08X", (unsigned)hr); why = b; return false; }
        return true;
    }
    bool Frame(const std::vector<uint32_t>& img) override {
        if (FAILED(dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0))) return false;
        std::vector<D3DRECT> rs; const int bw = w / kBars;
        for (int b = 0; b < kBars; ++b)
            if (img[(size_t)b * bw] == 0xFFFFFFFFu) { D3DRECT r = { b * bw, 0, (b + 1) * bw, h }; rs.push_back(r); }
        if (!rs.empty() && FAILED(dev->Clear((DWORD)rs.size(), rs.data(), D3DCLEAR_TARGET, D3DCOLOR_XRGB(255, 255, 255), 1.0f, 0))) return false;
        return SUCCEEDED(dev->Present(nullptr, nullptr, nullptr, nullptr));
    }
};

struct GLR : Renderer {
    HDC dc = nullptr; HGLRC rc = nullptr; int w = 0, h = 0;
    bool Init(HWND wnd, const Options& o, std::wstring& why) override {
        w = o.w; h = o.h; dc = GetDC(wnd);
        PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1 };
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER; pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32;
        const int pf = ChoosePixelFormat(dc, &pfd);
        if (!pf || !SetPixelFormat(dc, pf, &pfd)) { why = L"OpenGL pixel format"; return false; }
        rc = wglCreateContext(dc); if (!rc || !wglMakeCurrent(dc, rc)) { why = L"wglCreateContext/MakeCurrent"; return false; }
        return true;
    }
    bool Frame(const std::vector<uint32_t>& img) override {
        glViewport(0, 0, w, h); glDisable(GL_SCISSOR_TEST);
        glClearColor(0.f, 0.f, 0.f, 1.f); glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST); glClearColor(1.f, 1.f, 1.f, 1.f);
        const int bw = w / kBars;
        for (int b = 0; b < kBars; ++b)
            if (img[(size_t)b * bw] == 0xFFFFFFFFu) { glScissor(b * bw, 0, bw, h); glClear(GL_COLOR_BUFFER_BIT); }
        glDisable(GL_SCISSOR_TEST);
        return SwapBuffers(dc) != FALSE;
    }
};

// ------------------------------------------------------------------ verification
bool DecodeBgr(IWICImagingFactory* f, const std::wstring& path, UINT& w, UINT& h, std::vector<uint8_t>& px) {
    IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr; IWICFormatConverter* cv = nullptr;
    HRESULT hr = f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &fr);
    if (SUCCEEDED(hr)) hr = fr->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = f->CreateFormatConverter(&cv);
    if (SUCCEEDED(hr)) hr = cv->Initialize(fr, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) { px.resize((size_t)w * h * 3); hr = cv->CopyPixels(nullptr, w * 3, (UINT)px.size(), px.data()); }
    if (cv) cv->Release(); if (fr) fr->Release(); if (dec) dec->Release();
    return SUCCEEDED(hr);
}
// Returns false if the guard bars are not where they must be (unreadable / wrong image).
bool ReadValue(const std::vector<uint8_t>& px, UINT w, UINT h, uint64_t& v) {
    const int bw = (int)w / kBars; v = 0;
    for (int b = 0; b < kBars; ++b) {
        const int cx = b * bw + bw / 2, cy = (int)h / 2; int sum = 0, n = 0;
        for (int y = cy - 2; y <= cy + 2; ++y) for (int x = cx - 2; x <= cx + 2; ++x) {
            const uint8_t* p = px.data() + ((size_t)y * w + x) * 3; sum += (p[0] + p[1] + p[2]) / 3; ++n;
        }
        const int lum = sum / n;
        if (lum > 64 && lum < 192) return false;                 // neither black nor white: not our pattern
        const bool white = lum >= 192;
        if (b == 0 && !white) return false;
        if (b == kBars - 1 && white) return false;
        if (b > 0 && b < kBars - 1) v = (v << 1) | (white ? 1u : 0u);
    }
    return true;
}

bool ParseArgs(int argc, wchar_t** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t* { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--api") o.api = next();
        else if (a == L"--dll") o.dll = next();
        else if (a == L"--out") o.out = next();
        else if (a == L"--frames") o.frames = _wtoi(next());
        else if (a == L"--fps") { const wchar_t* s = next(); LONG n = 0, d = 1; if (swscanf_s(s, L"%ld/%ld", &n, &d) < 1) return false; o.fpsNum = n; o.fpsDen = d; }
        else if (a == L"--size") { if (swscanf_s(next(), L"%dx%d", &o.w, &o.h) != 2) return false; }
        else if (a == L"--limiter") o.limiter = next();
        else if (a == L"--strict") o.strict = true;
        else if (a == L"--slowcpu") o.slowcpu = true;
        else if (a == L"--reader") o.reader = true;
        else if (a == L"--hw") o.hw = true;
        else if (a == L"--inject-fail-at") o.injectFailAt = _wtoi64(next());
        else if (a == L"--inject-transient") o.injectTransient = _wtoi(next());
        else if (a == L"--inject-delay-ms") o.injectDelayMs = _wtoi(next());
        else if (a == L"--timeout") o.timeoutSec = _wtoi(next());
        else return false;
    }
    return !o.dll.empty() && !o.out.empty() && o.frames > 1 && o.fpsNum > 0 && o.fpsDen > 0 && o.w >= kBars * 4 && o.h >= 16;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    Options o;
    if (!ParseArgs(argc, argv, o)) { Say(L"usage error (see the header of fltest.cpp)"); return kFail; }
    std::wstring tag = L"api=" + o.api + L" frames=" + std::to_wstring(o.frames) + L" fps=" + std::to_wstring(o.fpsNum) + L"/" +
        std::to_wstring(o.fpsDen) + L" size=" + std::to_wstring(o.w) + L"x" + std::to_wstring(o.h) + L" limiter=" + o.limiter +
        (o.strict ? L" strict" : L" auto") + (o.slowcpu ? L" slowcpu" : L"") + (o.reader ? L" reader" : L"") +
        (o.injectFailAt >= 0 ? L" fail_at=" + std::to_wstring(o.injectFailAt) : L"") +
        (o.injectTransient ? L" transient=" + std::to_wstring(o.injectTransient) : L"") +
        (o.injectDelayMs ? L" write_delay_ms=" + std::to_wstring(o.injectDelayMs) : L"");
    auto fail = [&](const std::wstring& why) { Say(L"FLTEST FAIL [%s]: %s", tag.c_str(), why.c_str()); return kFail; };

    const int64_t freq = Freq();
    const int64_t t0 = Qpc();   // real QPC before any hook: values encoded below are (virtual QPC - t0)

    // Shared memory exactly as the launcher creates it, BEFORE the DLL initialises.
    wchar_t name[64]; swprintf_s(name, FL_SHARED_FMT, GetCurrentProcessId());
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FLShared), name);
    if (!map) return fail(L"CreateFileMapping");
    FLShared* sh = (FLShared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FLShared));
    if (!sh) return fail(L"MapViewOfFile");
    ZeroMemory(sh, sizeof(FLShared));
    sh->magic = FL_MAGIC; sh->fpsNum = o.fpsNum; sh->fpsDen = o.fpsDen; sh->mode = FL_MODE_LOCKED;
    sh->clockPolicy = o.strict ? FL_CLOCK_STRICT : FL_CLOCK_AUTO;
    wcsncpy_s(sh->outDir, o.out.c_str(), _TRUNCATE);
    CreateDirectoryW(o.out.c_str(), nullptr);
    if (o.injectFailAt >= 0) SetEnvironmentVariableW(L"FRAMELOCK_TEST_FAIL_AT", std::to_wstring(o.injectFailAt).c_str());
    if (o.injectTransient) SetEnvironmentVariableW(L"FRAMELOCK_TEST_TRANSIENT_FAILS", std::to_wstring(o.injectTransient).c_str());
    if (o.injectDelayMs) SetEnvironmentVariableW(L"FRAMELOCK_TEST_WRITE_DELAY_MS", std::to_wstring(o.injectDelayMs).c_str());

    // Load the hook first (like the launcher's early injection), so swapchain/device creation is observed.
    if (!LoadLibraryW(o.dll.c_str())) return fail(L"LoadLibrary(hook DLL) error " + std::to_wstring(GetLastError()));
    for (int i = 0; i < 300 && !sh->hooksReady; ++i) Sleep(100);
    if (!sh->hooksReady) return fail(L"hook DLL never reported hooksReady");
    Sleep(2500);   // the DLL installs graphics hooks from its init thread (1 s module scan)

    HWND wnd = MakeWindow(o.w, o.h);
    if (!wnd) return fail(L"CreateWindow");
    Renderer* r = nullptr;
    if (o.api == L"d3d11") r = new D3D11R(false);
    else if (o.api == L"d3d11-legacy") r = new D3D11R(true);
    else if (o.api == L"d3d12") r = new D3D12R();
    else if (o.api == L"d3d9") r = new D3D9R();
    else if (o.api == L"gl") r = new GLR();
    else return fail(L"unknown --api");
    std::wstring why;
    if (!r->Init(wnd, o, why)) { Say(L"FLTEST SKIP [%s]: graphics API unavailable on this machine: %s", tag.c_str(), why.c_str()); return kSkip; }

    std::atomic<bool> stopReader{ false }; std::atomic<long long> backwards{ 0 }, readerReads{ 0 };
    std::thread reader;
    if (o.reader) reader = std::thread([&] {   // another thread reading the clock continuously: must never go backwards
        int64_t last = Qpc();
        while (!stopReader.load()) { const int64_t v = Qpc(); if (v < last) backwards++; last = v; readerReads++; }
    });

    std::vector<uint32_t> img; std::mt19937 rng(1234);
    const int64_t capTicks = freq * o.fpsDen / (2 * (int64_t)o.fpsNum);   // limiter at 2x the export FPS: needs time to pass in a step
    InterlockedExchange(&sh->testFrames, o.frames);   // auto-stop after N frames + DLL-side VerifyTake
    InterlockedExchange(&sh->wantRecord, 1);
    const ULONGLONG start = GetTickCount64();
    bool sawRecording = false; long long presents = 0;
    for (;;) {
        Pump();
        const int64_t frameStart = Qpc();
        const int64_t v = frameStart - t0;
        if (v < 0 || v >= (int64_t(1) << 40)) return fail(L"clock value outside the 40-bit test encoding");
        Pattern(img, o.w, o.h, (uint64_t)v);
        if (o.slowcpu) { Sleep(rng() % 25); if (presents % 25 == 24) Sleep(400); }   // weak CPU + sudden stalls
        if (o.limiter == L"sleep") { while (Qpc() < frameStart + capTicks) Sleep(1); }
        else if (o.limiter == L"spin") { while (Qpc() < frameStart + capTicks) YieldProcessor(); }
        if (!r->Frame(img)) return fail(L"render/Present failed");
        ++presents;
        if (sh->isRecording) sawRecording = true;
        const LONG res = sh->takeResult;
        if (sawRecording && !sh->isRecording && (res == FL_RESULT_OK || res == FL_RESULT_FAILED)) break;
        if (GetTickCount64() - start > (ULONGLONG)o.timeoutSec * 1000ull)
            return fail(sawRecording ? L"timeout: take did not finish (stall?) status: " + std::wstring(sh->status)
                                     : L"timeout: the Present hook never started a take");
    }
    stopReader = true; if (reader.joinable()) reader.join();

    const std::wstring dir = sh->takeDir;
    const bool expectFail = o.injectFailAt >= 0;
    const int expectFrames = expectFail ? (int)o.injectFailAt : o.frames;
    Say(L"take finished: result=%ld frames committed=%lld releases=%lld hold=%ld ms dir=%s", sh->takeResult,
        (long long)sh->framesCommitted, (long long)sh->boundaryReleases, sh->holdMs, dir.c_str());
    Say(L"status: %s", sh->status);
    if (expectFail) {
        if (sh->takeResult != FL_RESULT_FAILED) return fail(L"injected write failure did not fail the take");
        if (wcsstr(sh->status, L"ERROR") == nullptr) return fail(L"injected failure was not reported in the status");
    } else if (sh->takeResult != FL_RESULT_OK) return fail(L"take did not finish OK: " + std::wstring(sh->status));
    if (backwards) return fail(L"a concurrent reader saw the clock go backwards " + std::to_wstring(backwards.load()) + L" times");

    // Files: exactly frame_000000..frame_(N-1), no extras, no .tmp left.
    WIN32_FIND_DATAW fd; int files = 0, tmps = 0;
    HANDLE fh = FindFirstFileW((dir + L"\\frame_*.jpg").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) { do ++files; while (FindNextFileW(fh, &fd)); FindClose(fh); }
    fh = FindFirstFileW((dir + L"\\*.tmp").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) { do ++tmps; while (FindNextFileW(fh, &fd)); FindClose(fh); }
    if (files != expectFrames) return fail(L"expected " + std::to_wstring(expectFrames) + L" frame files, found " + std::to_wstring(files));
    if (tmps) return fail(L"leftover .tmp files: " + std::to_wstring(tmps));

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return fail(L"WIC factory");
    std::vector<uint64_t> vals; std::vector<uint8_t> px;
    for (int k = 0; k < expectFrames; ++k) {
        wchar_t p[MAX_PATH + 32]; swprintf_s(p, L"%s\\frame_%06d.jpg", dir.c_str(), k);
        UINT w = 0, h = 0; uint64_t v = 0;
        if (!DecodeBgr(wic, p, w, h, px)) return fail(std::wstring(L"cannot decode ") + p);
        if ((int)w != o.w || (int)h != o.h) return fail(std::wstring(L"wrong frame size in ") + p);
        if (!ReadValue(px, w, h, v)) return fail(std::wstring(L"test pattern unreadable (wrong/blank image?) in ") + p);
        vals.push_back(v);
    }
    int64_t ft1 = 0; flclock::FrameTicks(1, freq, o.fpsNum, o.fpsDen, ft1);
    for (int k = 0; k < (int)vals.size(); ++k) {
        int64_t ftk = 0; flclock::FrameTicks(k + 1, freq, o.fpsNum, o.fpsDen, ftk);
        const int64_t got = (int64_t)(vals[k] - vals[0]), want = ftk - ft1;
        if (got != want) {
            int64_t prev = 0; flclock::FrameTicks(k, freq, o.fpsNum, o.fpsDen, prev);
            const wchar_t* hint = (got == prev - ft1) ? L" (frame shows the PREVIOUS step: stale back buffer or duplicated step)" : L"";
            return fail(L"frame_" + std::to_wstring(k) + L": clock delta " + std::to_wstring(got) + L" ticks, expected exactly " +
                        std::to_wstring(want) + hint);
        }
    }
    if (!expectFail) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, (dir + L"\\take_info.txt").c_str(), L"r, ccs=UTF-8") != 0 || !f) return fail(L"take_info.txt missing");
        fclose(f);
    }
    Say(L"FLTEST PASS [%s]: %d frames, every frame k has clock delta exactly FrameTicks(k+1)-FrameTicks(1); "
        L"limiter releases %lld; concurrent reads %lld (0 backwards); dir %s",
        tag.c_str(), (int)vals.size(), (long long)sh->boundaryReleases, (long long)readerReads.load(), dir.c_str());
    return kPass;
}
