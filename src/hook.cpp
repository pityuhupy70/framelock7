// FrameLockHook{64,32}.dll — injected into the game.
//
// Contract (the only thing that makes a take frame-exact):
//   * While recording, the game's clocks (QPC / GetTickCount / GetTickCount64 / timeGetTime) are FROZEN between
//     presents and advance by EXACTLY 1/FPS at every present. So however slow the machine (encode, readback, lag),
//     the game simulates exactly N * (1/FPS) of game time for N captured frames.
//   * Every present while recording captures the back buffer BEFORE the real Present (content is defined there)
//     and queues it to a writer thread. The queue applies back-pressure (never drops): a slow disk slows the game's
//     wall clock, not its game clock.
//   * The arming present is NOT captured: its frame-start clock read happened in real time. Capture begins with the
//     first frame whose clock read was virtual, so captured frame n saw  T0 + floor(n * freq * den / num).
//   * After the take, the clock resumes CONTINUOUSLY from T0 + step(N) (offset model) — never jumps backwards.
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <d3d9.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
#include "shared.h"
#include "third_party/minhook/include/MinHook.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "third_party/stb_image_write.h"

#ifndef GL_PIXEL_PACK_BUFFER_BINDING
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#define GL_PIXEL_PACK_BUFFER 0x88EB
#endif
#ifndef GL_READ_FRAMEBUFFER_BINDING
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#endif

// ---------------------------------------------------------------- shared block
static FLShared* g_sh = nullptr;
static HANDLE g_map = nullptr;

static void SetStatus(const wchar_t* fmt, ...) {
    if (!g_sh) return;
    wchar_t tmp[256]; va_list a; va_start(a, fmt); _vsnwprintf(tmp, 255, fmt, a); va_end(a); tmp[255] = 0;
    memcpy(g_sh->status, tmp, sizeof(tmp));
}

// ---------------------------------------------------------------- virtual clock
typedef BOOL(WINAPI* QPC_t)(LARGE_INTEGER*);
typedef DWORD(WINAPI* GTC_t)();
typedef ULONGLONG(WINAPI* GTC64_t)();
static QPC_t oQPC = nullptr; static GTC_t oGTC = nullptr; static GTC64_t oGTC64 = nullptr; static GTC_t oTGT = nullptr;

static SRWLOCK g_clk = SRWLOCK_INIT;
static LONGLONG g_freq = 0;
static volatile LONG g_frozen = 0;       // 1 while recording
static LONGLONG g_T0 = 0;                // virtual QPC at arm (+ any spin leak)
static LONGLONG g_n = 0;                 // frames captured so far
static LONGLONG g_offset = 0;            // virt = real + offset while not frozen
static LONG g_num = 30, g_den = 1;
static LONGLONG g_qpc0 = 0; static ULONGLONG g_tick0 = 0; static DWORD g_tgt0 = 0;   // anchors at install
static volatile LONGLONG g_frozenReads = 0;

static LONGLONG StepTicks(LONGLONG n) {                     // floor(n * freq * den / num), overflow-safe
    LONGLONG q = (LONGLONG)g_freq * g_den;
    return (n / g_num) * q + ((n % g_num) * q) / g_num;
}
static LONGLONG RealQPC() { LARGE_INTEGER q; oQPC(&q); return q.QuadPart; }

static LONGLONG VirtQPC() {
    if (g_frozen) {
        // busy-wait breaker: a frame limiter spinning on a frozen clock would hang forever. After 4M reads without a
        // present, leak 1 tick per read and REPORT it (spinLeakTicks > 0 => take no longer exact).
        LONGLONG r = InterlockedIncrement64(&g_frozenReads);
        AcquireSRWLockExclusive(&g_clk);
        if (r > 4000000) { g_T0 += 1; if (g_sh) g_sh->spinLeakTicks++; }
        LONGLONG v = g_T0 + StepTicks(g_n);
        ReleaseSRWLockExclusive(&g_clk);
        return v;
    }
    AcquireSRWLockShared(&g_clk);
    LONGLONG off = g_offset; LONG fr = g_frozen; LONGLONG v = fr ? g_T0 + StepTicks(g_n) : 0;
    ReleaseSRWLockShared(&g_clk);
    return fr ? v : RealQPC() + off;
}
static BOOL WINAPI hQPC(LARGE_INTEGER* p) { if (!p) return FALSE; p->QuadPart = VirtQPC(); return TRUE; }
static ULONGLONG VirtMs() { return g_tick0 + (ULONGLONG)((VirtQPC() - g_qpc0) * 1000 / g_freq); }
static DWORD WINAPI hGTC() { return (DWORD)VirtMs(); }
static ULONGLONG WINAPI hGTC64() { return VirtMs(); }
static DWORD WINAPI hTGT() { return g_tgt0 + (DWORD)((VirtQPC() - g_qpc0) * 1000 / g_freq); }

// ---------------------------------------------------------------- writer
struct Frame { LONGLONG idx; int w, h; std::vector<unsigned char> rgb; };
static CRITICAL_SECTION g_qcs; static CONDITION_VARIABLE g_qcv, g_qspace;
static std::deque<Frame> g_q; static bool g_takeClosing = false; static int g_quality = 95;
static wchar_t g_takeDir[MAX_PATH];
static const size_t kMaxQueue = 48;

static void PutBytes(void* ctx, void* data, int size) {
    auto* v = (std::vector<unsigned char>*)ctx; v->insert(v->end(), (unsigned char*)data, (unsigned char*)data + size);
}
static bool WriteJpeg(const Frame& f) {
    std::vector<unsigned char> out; out.reserve(f.w * f.h / 4);
    if (!stbi_write_jpg_to_func(PutBytes, &out, f.w, f.h, 3, f.rgb.data(), g_quality)) return false;
    wchar_t fin[MAX_PATH], tmp[MAX_PATH];
    _snwprintf(fin, MAX_PATH, L"%s\\frame_%06lld.jpg", g_takeDir, f.idx);
    _snwprintf(tmp, MAX_PATH, L"%s.part", fin);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0; BOOL ok = WriteFile(h, out.data(), (DWORD)out.size(), &wr, nullptr) && wr == out.size();
    CloseHandle(h);
    return ok && MoveFileExW(tmp, fin, MOVEFILE_REPLACE_EXISTING);   // a frame file is never visible half-written
}
static DWORD WINAPI WriterThread(void*) {
    for (;;) {
        EnterCriticalSection(&g_qcs);
        while (g_q.empty() && !g_takeClosing) SleepConditionVariableCS(&g_qcv, &g_qcs, INFINITE);
        if (g_q.empty() && g_takeClosing) {                        // take fully drained -> final status
            g_takeClosing = false; LeaveCriticalSection(&g_qcs);
            LONGLONG saved = g_sh->framesSaved, failed = g_sh->framesFailed;
            if (failed > 0)          SetStatus(L"ERROR: %lld of %lld frames failed; take invalid", failed, saved + failed);
            else if (g_sh->spinLeakTicks) SetStatus(L"TEST COMPLETE (INEXACT: spin leak %lld ticks): %lld frames", g_sh->spinLeakTicks, saved);
            else if (g_sh->testFrames > 0) SetStatus(L"TEST COMPLETE: %lld frames, exact 1/FPS game-time steps", saved);
            else                     SetStatus(L"SAVED: %lld frames", saved);
            continue;
        }
        Frame f = std::move(g_q.front()); g_q.pop_front();
        WakeConditionVariable(&g_qspace);
        LeaveCriticalSection(&g_qcs);
        if (WriteJpeg(f)) InterlockedIncrement64(&g_sh->framesSaved); else InterlockedIncrement64(&g_sh->framesFailed);
    }
}

// ---------------------------------------------------------------- record state machine (game thread, at present)
static bool g_recording = false; static LONGLONG g_testTarget = 0;

static void Arm(const wchar_t* api) {
    LONG num = g_sh->fpsNum > 0 ? g_sh->fpsNum : 30, den = g_sh->fpsDen > 0 ? g_sh->fpsDen : 1;
    g_quality = (g_sh->jpegQuality > 0 && g_sh->jpegQuality <= 100) ? g_sh->jpegQuality : 95;
    SYSTEMTIME st; GetLocalTime(&st);
    _snwprintf(g_takeDir, MAX_PATH, L"%s\\take_%04d%02d%02d_%02d%02d%02d_%03d", g_sh->outDir, st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (!CreateDirectoryW(g_takeDir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        SetStatus(L"ERROR: cannot create take dir %s (%lu)", g_takeDir, GetLastError()); return;
    }
    memcpy(g_sh->takeDir, g_takeDir, sizeof(g_takeDir));
    wcsncpy(g_sh->api, api, 15);
    g_sh->framesQueued = g_sh->framesSaved = g_sh->framesFailed = g_sh->spinLeakTicks = 0;
    g_testTarget = g_sh->testFrames > 0 ? g_sh->testFrames : 0;
    AcquireSRWLockExclusive(&g_clk);
    LONGLONG now = RealQPC() + g_offset;           // continuous with everything returned so far
    g_num = num; g_den = den; g_T0 = now; g_n = 0; g_frozenReads = 0; g_frozen = 1;
    ReleaseSRWLockExclusive(&g_clk);
    g_recording = true; g_sh->isRecording = 1;
    SetStatus(L"RECORDING %ld/%ld fps -> %s", num, den, g_takeDir);
}
static void Stop() {
    AcquireSRWLockExclusive(&g_clk);
    g_offset = g_T0 + StepTicks(g_n) - RealQPC();  // resume exactly where game time stands
    g_frozen = 0;
    ReleaseSRWLockExclusive(&g_clk);
    g_recording = false;
    SetStatus(L"FINALIZING %lld frames", g_sh->framesQueued);
    EnterCriticalSection(&g_qcs); g_takeClosing = true; WakeConditionVariable(&g_qcv); LeaveCriticalSection(&g_qcs);
    g_sh->isRecording = 0;
}

// D3D runtimes that are themselves built on GL (Wine's wined3d, GL-on-D3D layers, some overlays) call SwapBuffers
// from INSIDE the real D3D present, often on another thread. That must not count as a second game frame.
static volatile LONG g_d3dSeen = 0;
static CRITICAL_SECTION g_presentCs;

// capture callback fills f (w,h,rgb). Called BEFORE the real present.
template <class F> static void OnPresent(const wchar_t* api, F capture) {
    if (!g_sh) return;
    if (api[0] == L'g') { if (g_d3dSeen) return; } else g_d3dSeen = 1;
    EnterCriticalSection(&g_presentCs);
    struct Unlock { ~Unlock() { LeaveCriticalSection(&g_presentCs); } } unlock;
    if (!g_recording) {
        if (InterlockedExchange(&g_sh->wantRecord, 0)) Arm(api);
        return;                                     // the arming frame is not part of the take (see header)
    }
    Frame f; f.idx = g_n;
    if (!capture(f)) { InterlockedIncrement64(&g_sh->framesFailed); f.w = f.h = 0; }
    if (f.w > 0) {
        EnterCriticalSection(&g_qcs);
        while (g_q.size() >= kMaxQueue) SleepConditionVariableCS(&g_qspace, &g_qcs, INFINITE);   // back-pressure, no drop
        g_q.push_back(std::move(f)); WakeConditionVariable(&g_qcv);
        LeaveCriticalSection(&g_qcs);
    }
    AcquireSRWLockExclusive(&g_clk); g_n++; g_frozenReads = 0; ReleaseSRWLockExclusive(&g_clk);   // game time += 1/FPS
    g_sh->framesQueued = g_n;
    if ((g_testTarget && g_n >= g_testTarget) || InterlockedExchange(&g_sh->wantStop, 0)) Stop();
}

// ---------------------------------------------------------------- pixel conversion
static bool ToRGB(Frame& f, const unsigned char* src, int pitch, int w, int h, int fmt /*0 RGBA,1 BGRA,2 RGB10A2*/, bool flip) {
    f.w = w; f.h = h; f.rgb.resize((size_t)w * h * 3);
    for (int y = 0; y < h; y++) {
        const unsigned char* s = src + (size_t)(flip ? h - 1 - y : y) * pitch;
        unsigned char* d = &f.rgb[(size_t)y * w * 3];
        for (int x = 0; x < w; x++, s += 4, d += 3) {
            if (fmt == 0) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
            else if (fmt == 1) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; }
            else { UINT v = *(const UINT*)s; d[0] = (v & 1023) >> 2; d[1] = ((v >> 10) & 1023) >> 2; d[2] = ((v >> 20) & 1023) >> 2; }
        }
    }
    return true;
}
static int DxgiFmt(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return 0;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return 1;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 2;
    default: return -1;
    }
}

// ---------------------------------------------------------------- DXGI (D3D11 + D3D10 share IDXGISwapChain::Present)
typedef HRESULT(STDMETHODCALLTYPE* Present_t)(IDXGISwapChain*, UINT, UINT);
static Present_t oPresent = nullptr;

static bool Cap11(IDXGISwapChain* sc, ID3D11Device* dev, Frame& f) {
    ID3D11DeviceContext* ctx = nullptr; dev->GetImmediateContext(&ctx);
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) { ctx->Release(); return false; }
    D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d);
    int fmt = DxgiFmt(d.Format); bool ok = false;
    if (fmt >= 0) {
        ID3D11Texture2D* src = bb; ID3D11Texture2D* res = nullptr;
        if (d.SampleDesc.Count > 1) {
            D3D11_TEXTURE2D_DESC r = d; r.SampleDesc.Count = 1; r.SampleDesc.Quality = 0; r.BindFlags = 0; r.MiscFlags = 0;
            if (SUCCEEDED(dev->CreateTexture2D(&r, nullptr, &res))) { ctx->ResolveSubresource(res, 0, bb, 0, d.Format); src = res; }
        }
        D3D11_TEXTURE2D_DESC s = d; s.SampleDesc.Count = 1; s.SampleDesc.Quality = 0; s.Usage = D3D11_USAGE_STAGING;
        s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0; s.ArraySize = 1; s.MipLevels = 1;
        ID3D11Texture2D* st = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &st))) {
            ctx->CopySubresourceRegion(st, 0, 0, 0, 0, src, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
                ok = ToRGB(f, (const unsigned char*)m.pData, m.RowPitch, d.Width, d.Height, fmt, false); ctx->Unmap(st, 0);
            }
            st->Release();
        }
        if (res) res->Release();
    }
    bb->Release(); ctx->Release();
    return ok;
}
static bool Cap10(IDXGISwapChain* sc, ID3D10Device* dev, Frame& f) {
    ID3D10Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D10Texture2D), (void**)&bb))) return false;
    D3D10_TEXTURE2D_DESC d; bb->GetDesc(&d);
    int fmt = DxgiFmt(d.Format); bool ok = false;
    if (fmt >= 0) {
        ID3D10Texture2D* src = bb; ID3D10Texture2D* res = nullptr;
        if (d.SampleDesc.Count > 1) {
            D3D10_TEXTURE2D_DESC r = d; r.SampleDesc.Count = 1; r.SampleDesc.Quality = 0; r.BindFlags = 0; r.MiscFlags = 0;
            if (SUCCEEDED(dev->CreateTexture2D(&r, nullptr, &res))) { dev->ResolveSubresource(res, 0, bb, 0, d.Format); src = res; }
        }
        D3D10_TEXTURE2D_DESC s = d; s.SampleDesc.Count = 1; s.SampleDesc.Quality = 0; s.Usage = D3D10_USAGE_STAGING;
        s.BindFlags = 0; s.CPUAccessFlags = D3D10_CPU_ACCESS_READ; s.MiscFlags = 0; s.ArraySize = 1; s.MipLevels = 1;
        ID3D10Texture2D* st = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &st))) {
            dev->CopySubresourceRegion(st, 0, 0, 0, 0, src, 0, nullptr);
            D3D10_MAPPED_TEXTURE2D m;
            if (SUCCEEDED(st->Map(0, D3D10_MAP_READ, 0, &m))) {
                ok = ToRGB(f, (const unsigned char*)m.pData, m.RowPitch, d.Width, d.Height, fmt, false); st->Unmap(0);
            }
            st->Release();
        }
        if (res) res->Release();
    }
    bb->Release();
    return ok;
}
static HRESULT STDMETHODCALLTYPE hPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) {
        ID3D11Device* d11 = nullptr; ID3D10Device* d10 = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&d11))) {
            OnPresent(L"d3d11", [&](Frame& f) { return Cap11(sc, d11, f); }); d11->Release();
        } else if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D10Device), (void**)&d10))) {
            OnPresent(L"d3d10", [&](Frame& f) { return Cap10(sc, d10, f); }); d10->Release();
        }
    }
    return oPresent(sc, sync, flags);
}

// ---------------------------------------------------------------- D3D9
typedef HRESULT(STDMETHODCALLTYPE* Present9_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
static Present9_t oPresent9 = nullptr;
static bool Cap9(IDirect3DDevice9* dev, Frame& f) {
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    D3DSURFACE_DESC d; bb->GetDesc(&d); bool ok = false;
    if (d.Format == D3DFMT_X8R8G8B8 || d.Format == D3DFMT_A8R8G8B8) {
        IDirect3DSurface9* src = bb; IDirect3DSurface9* rt = nullptr;
        if (d.MultiSampleType != D3DMULTISAMPLE_NONE &&
            SUCCEEDED(dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr))) {
            dev->StretchRect(bb, nullptr, rt, nullptr, D3DTEXF_NONE); src = rt;
        }
        IDirect3DSurface9* sys = nullptr;
        if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr))) {
            if (SUCCEEDED(dev->GetRenderTargetData(src, sys))) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                    ok = ToRGB(f, (const unsigned char*)lr.pBits, lr.Pitch, d.Width, d.Height, 1, false); sys->UnlockRect();
                }
            }
            sys->Release();
        }
        if (rt) rt->Release();
    }
    bb->Release();
    return ok;
}
static HRESULT STDMETHODCALLTYPE hPresent9(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r) {
    OnPresent(L"d3d9", [&](Frame& f) { return Cap9(dev, f); });
    return oPresent9(dev, a, b, w, r);
}

// ---------------------------------------------------------------- OpenGL (gdi32!SwapBuffers + opengl32!wglSwapBuffers)
typedef BOOL(WINAPI* Swap_t)(HDC);
static Swap_t oSwap = nullptr, oWglSwap = nullptr;
static DWORD g_tlsInSwap = TLS_OUT_OF_INDEXES;   // gdi32 SwapBuffers calls wglSwapBuffers: capture once per frame
typedef void(APIENTRY* BindBuf_t)(GLenum, GLuint);
static bool CapGL(HDC dc, Frame& f) {
    if (!wglGetCurrentContext()) return false;
    HWND w = WindowFromDC(dc); RECT rc{};
    GLint vp[4] = { 0, 0, 0, 0 };
    if (w && GetClientRect(w, &rc)) { vp[2] = rc.right; vp[3] = rc.bottom; } else glGetIntegerv(GL_VIEWPORT, vp);
    int W = vp[2], H = vp[3]; if (W <= 0 || H <= 0) return false;
    GLint rb = 0, pack = 4, pbo = 0, rfb = 0; glGetIntegerv(GL_READ_BUFFER, &rb); glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pbo); glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb);
    static BindBuf_t bindBuf = (BindBuf_t)wglGetProcAddress("glBindBuffer");
    static BindBuf_t bindFb = (BindBuf_t)wglGetProcAddress("glBindFramebuffer");
    while (glGetError() != GL_NO_ERROR) {}
    if (pbo && bindBuf) bindBuf(GL_PIXEL_PACK_BUFFER, 0);
    if (rfb && bindFb) bindFb(GL_READ_FRAMEBUFFER_BINDING - 0x8CAA + 0x8CA8 /*GL_READ_FRAMEBUFFER*/, 0);
    glReadBuffer(GL_BACK); glPixelStorei(GL_PACK_ALIGNMENT, 4);
    std::vector<unsigned char> px((size_t)W * H * 4);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    bool ok = glGetError() == GL_NO_ERROR;
    glReadBuffer(rb); glPixelStorei(GL_PACK_ALIGNMENT, pack);
    if (pbo && bindBuf) bindBuf(GL_PIXEL_PACK_BUFFER, pbo);
    if (rfb && bindFb) bindFb(0x8CA8, rfb);
    return ok && ToRGB(f, px.data(), W * 4, W, H, 0, true);   // GL origin is bottom-left
}
static BOOL GLSwapCommon(Swap_t orig, HDC dc) {
    if (TlsGetValue(g_tlsInSwap)) return orig(dc);
    TlsSetValue(g_tlsInSwap, (void*)1);
    OnPresent(L"gl", [&](Frame& f) { return CapGL(dc, f); });
    BOOL r = orig(dc);
    TlsSetValue(g_tlsInSwap, nullptr);
    return r;
}
static BOOL WINAPI hSwap(HDC dc) { return GLSwapCommon(oSwap, dc); }
static BOOL WINAPI hWglSwap(HDC dc) { return GLSwapCommon(oWglSwap, dc); }

// ---------------------------------------------------------------- install
static LRESULT CALLBACK DummyWP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
static bool Hook(void* target, void* det, void** orig, const char* what, char* log, size_t logn) {
    if (!target) { strncat(log, what, logn); strncat(log, "=absent ", logn); return false; }
    MH_STATUS s = MH_CreateHook(target, det, orig);
    if (s == MH_OK) s = MH_EnableHook(target);
    strncat(log, what, logn); strncat(log, s == MH_OK ? "=ok " : "=FAIL ", logn);
    return s == MH_OK;
}

static DWORD WINAPI InitThread(void*) {
    wchar_t name[64]; swprintf(name, 64, FL_SHARED_FMT, GetCurrentProcessId());
    g_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!g_map) return 0;                                         // not launched by FrameLock: stay inert
    g_sh = (FLShared*)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FLShared));
    if (!g_sh || g_sh->magic != (LONG)FL_MAGIC) { g_sh = nullptr; return 0; }
    g_sh->version = FL_VERSION;
    InitializeCriticalSection(&g_presentCs);
    InitializeCriticalSection(&g_qcs); InitializeConditionVariable(&g_qcv); InitializeConditionVariable(&g_qspace);
    g_tlsInSwap = TlsAlloc();
    char log[512] = "";
    MH_Initialize();
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    oQPC = (QPC_t)GetProcAddress(k32, "QueryPerformanceCounter");   // forwarders resolve to the real implementation
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); g_freq = fq.QuadPart;
    LARGE_INTEGER q0; oQPC(&q0); g_qpc0 = q0.QuadPart; g_tick0 = GetTickCount64();
    Hook((void*)oQPC, (void*)hQPC, (void**)&oQPC, "QPC", log, sizeof(log) - strlen(log) - 1);
    g_tick0 = GetTickCount64();
    Hook((void*)GetProcAddress(k32, "GetTickCount"), (void*)hGTC, (void**)&oGTC, "GTC", log, sizeof(log) - strlen(log) - 1);
    Hook((void*)GetProcAddress(k32, "GetTickCount64"), (void*)hGTC64, (void**)&oGTC64, "GTC64", log, sizeof(log) - strlen(log) - 1);
    if (HMODULE wm = GetModuleHandleW(L"winmm.dll")) {
        g_tgt0 = ((GTC_t)GetProcAddress(wm, "timeGetTime"))();
        Hook((void*)GetProcAddress(wm, "timeGetTime"), (void*)hTGT, (void**)&oTGT, "timeGetTime", log, sizeof(log) - strlen(log) - 1);
    }

    WNDCLASSW wc{}; wc.lpfnWndProc = DummyWP; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"FrameLockDummy";
    RegisterClassW(&wc);
    HWND dw = CreateWindowW(L"FrameLockDummy", L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (GetModuleHandleW(L"dxgi.dll") || GetModuleHandleW(L"d3d11.dll") || GetModuleHandleW(L"d3d10.dll")) {
        typedef HRESULT(WINAPI* Create_t)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                          const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        HMODULE d11 = LoadLibraryW(L"d3d11.dll");
        Create_t create = d11 ? (Create_t)GetProcAddress(d11, "D3D11CreateDeviceAndSwapChain") : nullptr;
        DXGI_SWAP_CHAIN_DESC sd{}; sd.BufferCount = 1; sd.BufferDesc.Width = 64; sd.BufferDesc.Height = 64;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = dw;
        sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
        IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
        if (create && SUCCEEDED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx))) {
            Hook((*(void***)sc)[8], (void*)hPresent, (void**)&oPresent, "DXGI.Present", log, sizeof(log) - strlen(log) - 1);
            sc->Release(); ctx->Release(); dev->Release();
        } else strncat(log, "DXGI=nodevice ", sizeof(log) - strlen(log) - 1);
    }
    if (HMODULE d9 = GetModuleHandleW(L"d3d9.dll")) {
        typedef IDirect3D9*(WINAPI* C9_t)(UINT);
        IDirect3D9* d = ((C9_t)GetProcAddress(d9, "Direct3DCreate9"))(D3D_SDK_VERSION);
        D3DPRESENT_PARAMETERS pp{}; pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_UNKNOWN; pp.hDeviceWindow = dw;
        IDirect3DDevice9* dev = nullptr;
        if (d && SUCCEEDED(d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, dw, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev))) {
            Hook((*(void***)dev)[17], (void*)hPresent9, (void**)&oPresent9, "D3D9.Present", log, sizeof(log) - strlen(log) - 1);
            dev->Release();
        } else strncat(log, "D3D9=nodevice ", sizeof(log) - strlen(log) - 1);
        if (d) d->Release();
    }
    if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll"))
        Hook((void*)GetProcAddress(gdi, "SwapBuffers"), (void*)hSwap, (void**)&oSwap, "SwapBuffers", log, sizeof(log) - strlen(log) - 1);
    if (HMODULE gl = GetModuleHandleW(L"opengl32.dll"))
        Hook((void*)GetProcAddress(gl, "wglSwapBuffers"), (void*)hWglSwap, (void**)&oWglSwap, "wglSwapBuffers", log, sizeof(log) - strlen(log) - 1);
    DestroyWindow(dw);

    CloseHandle(CreateThread(nullptr, 0, WriterThread, nullptr, 0, nullptr));
    wchar_t wl[512]; MultiByteToWideChar(CP_UTF8, 0, log, -1, wl, 512);
    SetStatus(L"READY %s", wl);
    g_sh->hooksReady = 1;
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID) {
    if (r == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); CloseHandle(CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr)); }
    return TRUE;
}
