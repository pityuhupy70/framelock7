// FrameLock hook DLL - Direct3D 9 / 9Ex capture back-end.
//
// Hooks IDirect3DDevice9::Present, IDirect3DDevice9Ex::PresentEx and IDirect3DSwapChain9::Present through the vtables
// of a dummy device. The back buffer is resolved (if multisampled), copied to system memory with
// GetRenderTargetData (synchronous) and converted to BGR24.
#include "capture.h"
#include "runtime.h"

// ============================================================ synchronous readback
static bool CaptureD9Surface(IDirect3DDevice9* dev, IDirect3DSurface9* bb, Frame& fr, const wchar_t*& stage, HRESULT& hr) {
    D3DSURFACE_DESC d;
    stage = L"D3D9 back-buffer GetDesc";
    if (FAILED(hr = bb->GetDesc(&d))) return false;
    if (!d.Width || !d.Height || d.Width > 32768 || d.Height > 32768) {
        stage = L"D3D9 back-buffer dimensions unsupported"; hr = E_INVALIDARG; return false;
    }
    PF pf;
    switch (d.Format) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: pf = PF::BGRA8; break;
    case D3DFMT_A2R10G10B10: pf = PF::D9_A2R10G10B10; break;
    case D3DFMT_R5G6B5: pf = PF::BGR565; break;
    default:
        Log(L"[D3D9] unsupported back-buffer format %d", (int)d.Format);
        stage = L"D3D9 back-buffer format unsupported"; hr = E_NOTIMPL; return false;
    }
    IDirect3DSurface9* src = bb; IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* sys = nullptr; bool ok = false;
    do {
        if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {
            stage = L"D3D9 CreateRenderTarget (MSAA resolve)";
            if (FAILED(hr = dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr))) break;
            stage = L"D3D9 StretchRect (MSAA resolve)";
            if (FAILED(hr = dev->StretchRect(bb, nullptr, rt, nullptr, D3DTEXF_NONE))) break;
            src = rt;
        }
        stage = L"D3D9 CreateOffscreenPlainSurface (system memory)";
        if (FAILED(hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr))) break;
        stage = L"D3D9 GetRenderTargetData";
        if (FAILED(hr = dev->GetRenderTargetData(src, sys))) break;
        stage = L"D3D9 frame buffer allocation";
        if (!fr.alloc((int)d.Width, (int)d.Height)) { hr = E_OUTOFMEMORY; break; }
        D3DLOCKED_RECT lr;
        stage = L"D3D9 LockRect";
        if (FAILED(hr = sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) break;
        if (lr.Pitch <= 0 || (size_t)lr.Pitch < (size_t)fr.w * BppOf(pf)) {
            sys->UnlockRect(); stage = L"D3D9 locked pitch"; hr = E_UNEXPECTED; break;
        }
        Convert(pf, (const uint8_t*)lr.pBits, (size_t)lr.Pitch, fr.w, fr.h, fr.bgr.data());
        sys->UnlockRect();
        hr = S_OK; ok = true;
    } while (0);
    if (sys) sys->Release();
    if (rt) rt->Release();
    return ok;
}
static bool CaptureD9Dev(IDirect3DDevice9* dev, Frame& fr, const wchar_t*& stage, HRESULT& hr) {
    SetApi(L"Direct3D 9");
    IDirect3DSurface9* bb = nullptr;
    stage = L"D3D9 Device::GetBackBuffer";
    if (FAILED(hr = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) { if (SUCCEEDED(hr)) hr = E_POINTER; return false; }
    const bool r = CaptureD9Surface(dev, bb, fr, stage, hr);
    bb->Release();
    return r;
}
static bool CaptureD9Swap(IDirect3DSwapChain9* sw, Frame& fr, const wchar_t*& stage, HRESULT& hr) {
    SetApi(L"Direct3D 9");
    IDirect3DDevice9* dev = nullptr; IDirect3DSurface9* bb = nullptr;
    stage = L"D3D9 SwapChain::GetDevice";
    if (FAILED(hr = sw->GetDevice(&dev)) || !dev) { if (SUCCEEDED(hr)) hr = E_POINTER; return false; }
    bool r = false;
    stage = L"D3D9 SwapChain::GetBackBuffer";
    if (SUCCEEDED(hr = sw->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) { r = CaptureD9Surface(dev, bb, fr, stage, hr); bb->Release(); }
    else if (SUCCEEDED(hr)) hr = E_POINTER;
    dev->Release();
    return r;
}

// ============================================================ present hooks
typedef HRESULT(STDMETHODCALLTYPE* D9Present_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT(STDMETHODCALLTYPE* D9PresentEx_t)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* D9SwPresent_t)(IDirect3DSwapChain9*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);

static D9Present_t o_D9Present = nullptr, o_D9Present2 = nullptr; static D9PresentEx_t o_D9PresentEx = nullptr; static D9SwPresent_t o_D9SwPresent = nullptr;

static HRESULT STDMETHODCALLTYPE Hk_D9Present(IDirect3DDevice9* d, const RECT* s, const RECT* r, HWND w, const RGNDATA* rg) {
    return PresentWrap(d, FL_CPU_CAPTURE(CaptureD9Dev(d, f, stage, hr)), [&] { return o_D9Present(d, s, r, w, rg); });
}
static HRESULT STDMETHODCALLTYPE Hk_D9Present2(IDirect3DDevice9* d, const RECT* s, const RECT* r, HWND w, const RGNDATA* rg) {
    return PresentWrap(d, FL_CPU_CAPTURE(CaptureD9Dev(d, f, stage, hr)), [&] { return o_D9Present2(d, s, r, w, rg); });
}
static HRESULT STDMETHODCALLTYPE Hk_D9PresentEx(IDirect3DDevice9Ex* d, const RECT* s, const RECT* r, HWND w, const RGNDATA* rg, DWORD fl) {
    return PresentWrap((IDirect3DDevice9*)d, FL_CPU_CAPTURE(CaptureD9Dev(d, f, stage, hr)), [&] { return o_D9PresentEx(d, s, r, w, rg, fl); });
}
static HRESULT STDMETHODCALLTYPE Hk_D9SwPresent(IDirect3DSwapChain9* sw, const RECT* s, const RECT* r, HWND w, const RGNDATA* rg, DWORD fl) {
    IDirect3DDevice9* dev = nullptr; sw->GetDevice(&dev); if (dev) dev->Release();   // device pointer used as target id
    return PresentWrap(dev ? (void*)dev : (void*)sw, FL_CPU_CAPTURE(CaptureD9Swap(sw, f, stage, hr)), [&] { return o_D9SwPresent(sw, s, r, w, rg, fl); });
}

// ============================================================ hook installation
bool HookD3D9() {
    HMODULE m = GetModuleHandleW(L"d3d9.dll"); if (!m) return false;
    typedef IDirect3D9* (WINAPI* C9_t)(UINT); typedef HRESULT(WINAPI* C9Ex_t)(UINT, IDirect3D9Ex**);
    auto pC9 = (C9_t)GetProcAddress(m, "Direct3DCreate9"); auto pC9Ex = (C9Ex_t)GetProcAddress(m, "Direct3DCreate9Ex");
    D3DPRESENT_PARAMETERS pp = {}; pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = DummyWnd(); pp.BackBufferFormat = D3DFMT_UNKNOWN;
    const DWORD fl = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_DISABLE_DRIVER_MANAGEMENT;
    bool ok = false; void* devPresent = nullptr;
    if (pC9) {
        if (IDirect3D9* d3d = pC9(D3D_SDK_VERSION)) {
            IDirect3DDevice9* dev = nullptr;
            if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, pp.hDeviceWindow, fl, &pp, &dev)))
                d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, pp.hDeviceWindow, fl, &pp, &dev);
            if (dev) {
                void** vt = *(void***)dev; devPresent = vt[17];
                ok = Hook(vt[17], (void*)Hk_D9Present, (void**)&o_D9Present, "IDirect3DDevice9::Present");
                IDirect3DSwapChain9* sw = nullptr;
                if (SUCCEEDED(dev->GetSwapChain(0, &sw)) && sw) { Hook((*(void***)sw)[3], (void*)Hk_D9SwPresent, (void**)&o_D9SwPresent, "IDirect3DSwapChain9::Present"); sw->Release(); }
                dev->Release();
            }
            d3d->Release();
        }
    }
    if (pC9Ex) {
        IDirect3D9Ex* d3d = nullptr;
        if (SUCCEEDED(pC9Ex(D3D_SDK_VERSION, &d3d)) && d3d) {
            IDirect3DDevice9Ex* dev = nullptr;
            d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, pp.hDeviceWindow, fl, &pp, nullptr, &dev);
            if (dev) {
                void** vt = *(void***)dev;
                ok |= Hook(vt[121], (void*)Hk_D9PresentEx, (void**)&o_D9PresentEx, "IDirect3DDevice9Ex::PresentEx");
                if (vt[17] != devPresent) Hook(vt[17], (void*)Hk_D9Present2, (void**)&o_D9Present2, "IDirect3DDevice9Ex::Present");
                dev->Release();
            }
            d3d->Release();
        }
    }
    return ok;
}
