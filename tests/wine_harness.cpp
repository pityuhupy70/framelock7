// FrameLock runtime harness (Wine or real Windows). Acts as "the game" AND as "the launcher":
//   1. creates Local\FrameLock_<pid> (like the launcher does before injection), sets fps / test frames / output dir
//   2. LoadLibrary(FrameLockHook{64,32}.dll)   (= what Inject() makes the game do)
//   3. renders with the chosen API; each frame is cleared to gray level G(k) and the virtual QPC read at frame start
//      is logged, so the checker can prove (a) every saved JPEG is the right frame, in order, no gap/duplicate, and
//      (b) game time advanced by exactly 1/FPS per captured frame.
// usage: wine_harness <d3d11|d3d9|gl|d3d10> <outdir> <fpsNum> <fpsDen> <frames> [lagMs]
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <d3d9.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "../src/shared.h"

static int G(long long k) { return (int)((k * 53) % 200) + 28; }
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

int wmain(int argc, wchar_t** argv) {
    if (argc < 6) { printf("usage\n"); return 2; }
    std::wstring api = argv[1];
    LONG fn = _wtol(argv[3]), fd = _wtol(argv[4]); long long want = _wtoi64(argv[5]);
    int lag = argc > 6 ? _wtoi(argv[6]) : 0;
    wchar_t name[64]; swprintf(name, 64, FL_SHARED_FMT, GetCurrentProcessId());
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FLShared), name);
    FLShared* sh = (FLShared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FLShared));
    ZeroMemory(sh, sizeof(FLShared)); sh->magic = FL_MAGIC; sh->fpsNum = fn; sh->fpsDen = fd;
    wcsncpy(sh->outDir, argv[2], MAX_PATH - 1);
    HMODULE hk = LoadLibraryW(sizeof(void*) == 8 ? L"FrameLockHook64.dll" : L"FrameLockHook32.dll");
    if (!hk) { printf("LoadLibrary hook failed %lu\n", GetLastError()); return 3; }
    for (int i = 0; i < 100 && !sh->hooksReady; i++) Sleep(50);
    printf("hooksReady=%ld\n", sh->hooksReady);

    WNDCLASSW wc{}; wc.lpfnWndProc = WP; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"flh"; wc.style = CS_OWNDC;
    RegisterClassW(&wc);
    HWND wnd = CreateWindowW(L"flh", L"harness", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 336, 239, nullptr, nullptr, wc.hInstance, nullptr);
    RECT rc; GetClientRect(wnd, &rc); int W = rc.right, H = rc.bottom;

    IDXGISwapChain* sc = nullptr; ID3D11Device* d11 = nullptr; ID3D11DeviceContext* c11 = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    ID3D10Device* d10 = nullptr; ID3D10RenderTargetView* rtv10 = nullptr;
    IDirect3DDevice9* d9 = nullptr; HDC dc = nullptr;
    DXGI_SWAP_CHAIN_DESC sd{}; sd.BufferCount = 1; sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = wnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    if (api == L"d3d11") {
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &d11, nullptr, &c11);
        if (FAILED(hr)) { printf("d3d11 create failed %08lx\n", hr); return 4; }
        ID3D11Texture2D* bb; sc->GetBuffer(0, IID_PPV_ARGS(&bb)); d11->CreateRenderTargetView(bb, nullptr, &rtv); bb->Release();
    } else if (api == L"d3d10") {
        HRESULT hr = D3D10CreateDeviceAndSwapChain(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0, D3D10_SDK_VERSION, &sd, &sc, &d10);
        if (FAILED(hr)) { printf("d3d10 create failed %08lx\n", hr); return 4; }
        ID3D10Texture2D* bb; sc->GetBuffer(0, IID_PPV_ARGS(&bb)); d10->CreateRenderTargetView(bb, nullptr, &rtv10); bb->Release();
    } else if (api == L"d3d9") {
        IDirect3D9* d = Direct3DCreate9(D3D_SDK_VERSION);
        D3DPRESENT_PARAMETERS pp{}; pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
        pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.hDeviceWindow = wnd; pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        HRESULT hr = d ? d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &d9) : E_FAIL;
        if (FAILED(hr)) { printf("d3d9 create failed %08lx\n", hr); return 4; }
    } else {
        dc = GetDC(wnd);
        PIXELFORMATDESCRIPTOR pfd{ sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
        SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
        HGLRC rcx = wglCreateContext(dc); wglMakeCurrent(dc, rcx);
        if (!rcx) { printf("gl create failed\n"); return 4; }
    }
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    std::wstring logp = std::wstring(argv[2]) + L"\\harness_" + api + L".csv";
    FILE* lf = _wfopen(logp.c_str(), L"w");
    fprintf(lf, "freq,%lld,W,%d,H,%d\n", f.QuadPart, W, H);
    DWORD t0 = GetTickCount(); bool started = false, seenRec = false;
    for (long long k = 0;; k++) {
        MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        if (lag) Sleep(lag);                                 // simulated slow frame start (weak CPU)
        LARGE_INTEGER q; QueryPerformanceCounter(&q);        // "frame start": the game's dt source
        fprintf(lf, "%lld,%lld,%d,%ld\n", k, q.QuadPart, G(k), sh->isRecording);
        float g = G(k) / 255.f; float col[4] = { g, g, g, 1 };
        if (c11) { c11->OMSetRenderTargets(1, &rtv, nullptr); c11->ClearRenderTargetView(rtv, col); sc->Present(0, 0); }
        else if (d10) { d10->OMSetRenderTargets(1, &rtv10, nullptr); d10->ClearRenderTargetView(rtv10, col); sc->Present(0, 0); }
        else if (d9) { d9->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(G(k), G(k), G(k)), 1, 0); d9->BeginScene(); d9->EndScene(); d9->Present(nullptr, nullptr, nullptr, nullptr); }
        else { glClearColor(g, g, g, 1); glClear(GL_COLOR_BUFFER_BIT); SwapBuffers(dc); }
        if (!started && GetTickCount() - t0 > 2500) { sh->testFrames = (LONG)want; sh->wantRecord = 1; started = true; }
        if (sh->isRecording) seenRec = true;
        if (started && seenRec && !sh->isRecording) {
            for (int i = 0; i < 200 && wcsstr(sh->status, L"TEST") == nullptr && wcsstr(sh->status, L"ERROR") == nullptr; i++) Sleep(50);
            break;
        }
        if (GetTickCount() - t0 > 240000) { printf("TIMEOUT\n"); break; }
    }
    fclose(lf);
    printf("api=%ls framesQueued=%lld framesSaved=%lld\nstatus=%ls\ntakeDir=%ls\n", sh->api, sh->framesQueued, sh->framesSaved, sh->status, sh->takeDir);
    return 0;
}
