// FrameLock hook DLL - DXGI capture back-end (Direct3D 10, 11 and 12).
//
// Hooks IDXGISwapChain::Present/Present1 (plus SetColorSpace1/ResizeBuffers for color-space tracking) through the
// vtables of dummy swapchains, and the factory CreateSwapChain* methods to learn which queue owns a D3D12 swapchain.
// The back buffer is copied to a staging/readback resource, waited on synchronously, and handed to the encoder.
#include "capture.h"
#include "runtime.h"
#include "virtual_clock.h"

// Pixels read back from the GPU, before they are handed to the encoder.
struct CpuImage { int w = 0, h = 0; PF pf = PF::BGRA8; size_t pitch = 0; std::vector<uint8_t> raw; };
static bool QueueImage(int64_t idx, CpuImage&& img, bool limitedRange, const wchar_t*& stage, HRESULT& hr) {
    return FL_QueueFrame(idx, img.w, img.h, img.pf, img.pitch, std::move(img.raw), &stage, &hr, limitedRange);
}

// ============================================================ formats and color space
static bool PFFromDXGI(DXGI_FORMAT f, PF& pf) {
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: pf = PF::BGRA8; return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: pf = PF::RGBA8; return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: pf = PF::RGB10A2; return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: pf = PF::RGBA16F; return true;
    default: return false;
    }
}
// JPEG output is SDR Rec.709/sRGB. Refuse DXGI HDR/wide-gamut color spaces rather than
// treating PQ/HLG/scRGB/P3 values as ordinary SDR pixels. FP16 in SDR gamma space uses
// a separate conversion path so it is not accidentally gamma-encoded twice.
static std::mutex g_qMx;
static std::unordered_map<void*, DXGI_COLOR_SPACE_TYPE> g_scColorSpace;
static std::atomic<bool> g_colorSpaceHookReady{ false };

static bool LookupDXGIColorSpace(IUnknown* sc, DXGI_COLOR_SPACE_TYPE& colorSpace) {
    if (!sc) return false;
    IUnknown* identity = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&identity))) || !identity) return false;
    const void* key = identity;
    identity->Release(); // sc itself still owns a reference during this call
    std::lock_guard<std::mutex> lock(g_qMx);
    auto it = g_scColorSpace.find(const_cast<void*>(key));
    if (it == g_scColorSpace.end()) return false;
    colorSpace = it->second;
    return true;
}

static bool ValidateDXGIColorSpace(IDXGISwapChain* sc, PF& pf, bool& limitedRange, const wchar_t*& stage, HRESULT& hr) {
    limitedRange = false;
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const bool known = LookupDXGIColorSpace(sc, cs);
    const bool highBitDepth = pf == PF::RGBA16F || pf == PF::RGB10A2 || pf == PF::D9_A2R10G10B10;
    if (highBitDepth && !g_colorSpaceHookReady.load(std::memory_order_acquire)) {
        stage = L"DXGI SetColorSpace1 hook unavailable; cannot safely identify HDR/FP16 color space";
        hr = E_NOTIMPL;
        return false;
    }
    if (!known && highBitDepth) {
        stage = L"DXGI color space unknown (attach before swapchain creation or use a known SDR format)";
        hr = E_NOTIMPL;
        return false; // HDR/FP16 cannot be interpreted safely when its SetColorSpace1 call was missed
    }
    if (!known) {
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true)) Log(L"[DXGI] color space was not observed for an existing 8-bit swapchain; assuming conventional SDR G22/P709. HDR 10-bit/FP16 swapchains fail closed.");
        hr = S_OK;
        return true;
    }
    if (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 && pf == PF::RGBA16F) {
        // Linear scRGB: SDR content occupies [0,1] and is sRGB-encoded by Convert(); values above 1.0
        // (HDR highlights) are clipped. Logged once so a clipped HDR take is never silent.
        static std::atomic<bool> noted{ false };
        if (!noted.exchange(true)) Log(L"[DXGI] FP16 linear scRGB swapchain: saving sRGB-encoded SDR range; values above 1.0 (HDR highlights) are clipped");
        hr = S_OK;
        return true;
    }
    if (cs != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 && cs != DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709) {
        stage = L"DXGI HDR/wide-gamut color space unsupported by the SDR JPEG encoder";
        hr = E_NOTIMPL;
        return false;
    }
    if (pf == PF::RGBA16F) pf = PF::RGBA16F_SRGB;
    // Studio-range RGB stores black at 16 and white at 235; the JPEG must be full range.
    limitedRange = cs == DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709;
    hr = S_OK;
    return true;
}

static DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

// Back-buffer selection (review7):
//  * D3D10/D3D11: the runtime renames buffer identities at every Present, for bitblt and flip model alike,
//    so GetBuffer(0) is always the image about to be presented (Review6 used GetCurrentBackBufferIndex here,
//    which on flip-model swapchains can address a different, older buffer).
//  * D3D12: no renaming; IDXGISwapChain3::GetCurrentBackBufferIndex selects the buffer (SubmitD3D12).
// The CI runtime test encodes each frame's clock value into its pixels and fails on a stale buffer.

// ============================================================ Direct3D 11 capture (synchronous: copy + blocking Map)
struct D3D11ContextLock {
    ID3D11Multithread* mt = nullptr; bool held = false;
    explicit D3D11ContextLock(ID3D11Multithread* p) : mt(p) { if (mt) { mt->Enter(); held = true; } }
    void Leave() { if (held) { mt->Leave(); held = false; } }
    ~D3D11ContextLock() { Leave(); }
};
static struct { ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; ID3D11Multithread* mt = nullptr;
                ID3D11Texture2D* staging = nullptr; ID3D11Texture2D* resolved = nullptr;
                D3D11_TEXTURE2D_DESC desc = {}; PF pf = PF::BGRA8; } g11;

static void D11ReleaseTex() {
    if (g11.staging) { g11.staging->Release(); g11.staging = nullptr; }
    if (g11.resolved) { g11.resolved->Release(); g11.resolved = nullptr; }
    g11.desc = {};
}
// GPU readback is synchronous. The frame only counts after the encoder worker has written and
// durably flushed the final image. Any failure aborts the take; we do not retry a game step because
// simulation may be advancing on an independent thread or clock.
static bool SubmitD3D11(IDXGISwapChain* sc, ID3D11Device* dev, int64_t idx, bool v, const wchar_t*& stage, HRESULT& hr) {
    ID3D11Texture2D* bb = nullptr; bool ok = false;
    do {
        if (g11.dev != dev || !g11.ctx || !g11.mt) {
            D11ReleaseTex();
            if (g11.mt) g11.mt->Release(); g11.mt = nullptr;
            if (g11.ctx) g11.ctx->Release(); if (g11.dev) g11.dev->Release();
            g11.ctx = nullptr; dev->AddRef(); g11.dev = dev; dev->GetImmediateContext(&g11.ctx);
            if (!g11.ctx) { stage = L"D3D11 GetImmediateContext"; hr = E_POINTER; break; }
            stage = L"D3D11 immediate-context multithread guard";
            hr = g11.ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&g11.mt);
            if (FAILED(hr) || !g11.mt) { hr = FAILED(hr) ? hr : E_NOINTERFACE; break; }
            g11.mt->SetMultithreadProtected(TRUE); // serialize our readback with any game worker using the immediate context
            Log(L"[D3D11] device %p, feature level 0x%X, immediate-context multithread protection enabled", dev, (unsigned)dev->GetFeatureLevel());
        }
        DXGI_SWAP_CHAIN_DESC sd = {};
        stage = L"D3D11 SwapChain::GetDesc"; hr = sc->GetDesc(&sd); if (FAILED(hr)) break;
        // review7: D3D10/D3D11 swapchains (bitblt AND flip model) rename buffer identities on every
        // Present: GetBuffer(0) is ALWAYS the image about to be presented. GetCurrentBackBufferIndex is
        // a D3D12 concept; using it here selected a different (older) buffer on flip-model swapchains.
        const UINT bi = 0;
        stage = L"D3D11 SwapChain::GetBuffer(current)"; hr = sc->GetBuffer(bi, __uuidof(ID3D11Texture2D), (void**)&bb); if (FAILED(hr)) break;
        D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d);
        if (!d.Width || !d.Height || d.Width > 32768 || d.Height > 32768) {
            stage = L"D3D11 back-buffer dimensions/size"; hr = E_INVALIDARG; break;
        }
        if (v) {
            Log(L"[D3D11] frame %lld: swapchain %ux%u fmt %d buffers %u effect %d | current backbuffer %u: %ux%u fmt %d samples %u",
                (long long)idx, sd.BufferDesc.Width, sd.BufferDesc.Height, (int)sd.BufferDesc.Format, sd.BufferCount, (int)sd.SwapEffect,
                bi, d.Width, d.Height, (int)d.Format, d.SampleDesc.Count);
        }
        PF pf; stage = L"D3D11 back buffer format"; if (!PFFromDXGI(d.Format, pf)) { hr = E_NOTIMPL; break; }
        bool limitedRange = false; if (!ValidateDXGIColorSpace(sc, pf, limitedRange, stage, hr)) break;
        if (d.Width != g11.desc.Width || d.Height != g11.desc.Height || d.Format != g11.desc.Format || d.SampleDesc.Count != g11.desc.SampleDesc.Count) {
            D11ReleaseTex(); g11.desc = d; g11.pf = pf;
        }
        DXGI_FORMAT copyFmt = d.SampleDesc.Count > 1 ? Typed(d.Format) : d.Format;
        if (!g11.staging) {
            D3D11_TEXTURE2D_DESC sd = d; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0; sd.Usage = D3D11_USAGE_STAGING; sd.Format = copyFmt;
            sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0; sd.MipLevels = 1; sd.ArraySize = 1;
            stage = L"D3D11 CreateTexture2D(staging)"; hr = dev->CreateTexture2D(&sd, nullptr, &g11.staging); if (FAILED(hr)) break;
        }
        D3D11ContextLock contextLock(g11.mt);
        ID3D11Texture2D* src = bb;
        if (d.SampleDesc.Count > 1) {
            if (!g11.resolved) {
                D3D11_TEXTURE2D_DESC rd = d; rd.SampleDesc.Count = 1; rd.SampleDesc.Quality = 0; rd.Format = copyFmt;
                rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = 0; rd.CPUAccessFlags = 0; rd.MiscFlags = 0; rd.MipLevels = 1; rd.ArraySize = 1;
                stage = L"D3D11 CreateTexture2D(MSAA resolve)"; hr = dev->CreateTexture2D(&rd, nullptr, &g11.resolved); if (FAILED(hr)) break;
            }
            g11.ctx->ResolveSubresource(g11.resolved, 0, bb, 0, copyFmt); src = g11.resolved;
        }
        g11.ctx->CopyResource(g11.staging, src);
        int64_t t0 = RealQPC();
        D3D11_MAPPED_SUBRESOURCE m = {};
        stage = L"D3D11 staging Map (wait for GPU copy)"; hr = g11.ctx->Map(g11.staging, 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr)) { Log(L"[D3D11] staging Map failed hr=0x%08X, device removed reason 0x%08X", (unsigned)hr, (unsigned)dev->GetDeviceRemovedReason()); break; }
        CpuImage j; j.w = (int)d.Width; j.h = (int)d.Height; j.pf = pf;
        j.pitch = (size_t)j.w * BppOf(pf);
        if ((size_t)j.h > (std::numeric_limits<size_t>::max)() / j.pitch) { g11.ctx->Unmap(g11.staging, 0); stage = L"D3D11 mapped row size overflow"; hr = E_INVALIDARG; break; }
        if (m.RowPitch < j.pitch) { g11.ctx->Unmap(g11.staging, 0); stage = L"D3D11 mapped row pitch smaller than packed row"; hr = E_UNEXPECTED; break; }
        try { j.raw.resize(j.pitch * (size_t)j.h); }
        catch (...) { g11.ctx->Unmap(g11.staging, 0); throw; }
        for (int y = 0; y < j.h; y++) memcpy(j.raw.data() + (size_t)y * j.pitch, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, j.pitch);
        g11.ctx->Unmap(g11.staging, 0);
        contextLock.Leave(); // never hold the game's immediate-context lock while waiting for slow storage
        if (v) Log(L"[D3D11] frame %lld: copied + read back in %.2f ms (rowPitch %u)", (long long)idx, RealMs(RealQPC() - t0), m.RowPitch);
        stage = L"JPEG encode/write/flush";
        ok = QueueImage(idx, std::move(j), limitedRange, stage, hr);
    } while (0);
    if (bb) bb->Release();
    return ok;
}

// ============================================================ Direct3D 12 capture (synchronous: copy + fence wait + Map)
static std::unordered_map<void*, ID3D12CommandQueue*> g_scQueue;
static constexpr size_t kMaxTrackedSwapchains = 128;
static void* ComIdentity(IUnknown* o) {
    IUnknown* u = nullptr;
    if (!o || FAILED(o->QueryInterface(IID_PPV_ARGS(&u))) || !u) return o;
    u->Release(); return u; // identity pointer is used only as a key while the caller owns sc
}
static void RememberSwapchainColorSpace(IUnknown* sc, DXGI_COLOR_SPACE_TYPE cs) noexcept {
    if (!sc) return;
    void* key = ComIdentity(sc);
    try {
        std::lock_guard<std::mutex> l(g_qMx);
        g_scColorSpace[key] = cs;
        while (g_scColorSpace.size() > kMaxTrackedSwapchains) g_scColorSpace.erase(g_scColorSpace.begin());
    } catch (...) {
        Log(L"[DXGI] color-space state allocation failed; high-bit-depth capture will fail closed");
    }
}
static void RememberSwapchainQueue(IUnknown* devOrQueue, IUnknown* sc) noexcept {
    if (!devOrQueue || !sc) return;
    ID3D12CommandQueue* q = nullptr;
    if (FAILED(devOrQueue->QueryInterface(IID_PPV_ARGS(&q))) || !q) return; // D3D10/11 device: nothing to record
    void* key = ComIdentity(sc);
    try {
        std::lock_guard<std::mutex> l(g_qMx);
        auto it = g_scQueue.find(key);
        if (it != g_scQueue.end()) {
            if (it->second) it->second->Release();
            it->second = q;
        } else {
            g_scQueue.emplace(key, q); // keeps the QueryInterface reference
        }
        while (g_scQueue.size() > kMaxTrackedSwapchains) {
            auto old = g_scQueue.begin();
            if (old->first == key && g_scQueue.size() > 1) ++old;
            if (old == g_scQueue.end()) break;
            if (old->second) old->second->Release();
            g_scQueue.erase(old); // bounded cache; a later capture fails closed if its queue was evicted
        }
    } catch (...) {
        q->Release();
        Log(L"[D3D12] swapchain->queue tracking allocation failed; capture will fail closed if GetDevice(queue) is unavailable");
        return;
    }
    Log(L"[D3D12] swapchain %p created on command queue %p (recorded as its present queue)", key, q);
}
static ID3D12CommandQueue* LookupSwapchainQueue(IUnknown* sc) { // returns an AddRef'd queue or nullptr
    void* key = ComIdentity(sc);
    std::lock_guard<std::mutex> l(g_qMx);
    auto it = g_scQueue.find(key);
    if (it == g_scQueue.end() || !it->second) return nullptr;
    it->second->AddRef(); return it->second;
}

static struct { ID3D12Device* dev = nullptr; ID3D12Fence* fence = nullptr; UINT64 fv = 0; HANDLE ev = nullptr;
                ID3D12Resource* rb = nullptr; ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; UINT64 size = 0; } g12;

static void D12Retire() { g12.rb = nullptr; g12.al = nullptr; g12.cl = nullptr; g12.size = 0; }   // GPU may still use them: leak, never reuse
static HRESULT D12Ensure(ID3D12Device* dev, const wchar_t*& stage) {
    if (!g12.ev) { stage = L"CreateEvent"; g12.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); if (!g12.ev) return HRESULT_FROM_WIN32(GetLastError()); }
    if (g12.dev == dev) return S_OK;
    // every previous copy was waited for synchronously, so the old objects are idle
    if (g12.cl) g12.cl->Release(); if (g12.al) g12.al->Release(); if (g12.rb) g12.rb->Release(); D12Retire();
    if (g12.fence) g12.fence->Release(); g12.fence = nullptr;
    if (g12.dev) g12.dev->Release(); g12.dev = nullptr;
    stage = L"D3D12 CreateFence";
    HRESULT hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g12.fence)); if (FAILED(hr)) return hr;
    dev->AddRef(); g12.dev = dev; g12.fv = 0;
    Log(L"[D3D12] capture context created for device %p", dev);
    return S_OK;
}
static bool SubmitD3D12(IDXGISwapChain* sc, int64_t idx, bool v, const wchar_t*& stage, HRESULT& hr) {
    IDXGISwapChain3* sc3 = nullptr; ID3D12CommandQueue* q = nullptr; ID3D12Device* dev = nullptr; ID3D12Resource* bb = nullptr;
    bool open = false, ok = false;
    do {
        stage = L"QueryInterface(IDXGISwapChain3)"; hr = sc->QueryInterface(IID_PPV_ARGS(&sc3)); if (FAILED(hr)) break;
        // The swapchain's own queue: the copy is then ordered after the game's frame and before Present.
        stage = L"SwapChain::GetDevice(ID3D12CommandQueue)"; hr = sc->GetDevice(IID_PPV_ARGS(&q));
        if ((FAILED(hr) || !q) && (q = LookupSwapchainQueue(sc)) != nullptr) {
            if (v) Log(L"[D3D12] GetDevice(queue) hr=0x%08X; using the queue %p recorded when this swapchain was created", (unsigned)hr, q);
            hr = S_OK;
        }
        if (FAILED(hr) || !q) {
            if (q) { q->Release(); q = nullptr; }
            stage = L"identify this swapchain's exact D3D12 present queue (attach before swapchain creation)";
            hr = FAILED(hr) ? hr : E_NOINTERFACE;
            Log(L"[D3D12] ERROR: exact present queue unavailable; refusing to guess from another queue. Attach before this swapchain is created.");
            break;
        }
        D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
        stage = L"D3D12 queue type"; if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) { hr = E_INVALIDARG; break; }
        stage = L"CommandQueue::GetDevice"; hr = q->GetDevice(IID_PPV_ARGS(&dev)); if (FAILED(hr)) break;
        hr = D12Ensure(dev, stage); if (FAILED(hr)) break;
        UINT bi = sc3->GetCurrentBackBufferIndex();       // buffer about to be presented
        stage = L"SwapChain3::GetBuffer(current)"; hr = sc3->GetBuffer(bi, IID_PPV_ARGS(&bb)); if (FAILED(hr)) break;
        D3D12_RESOURCE_DESC rd = bb->GetDesc();
        if (!rd.Width || !rd.Height || rd.Width > 32768 || rd.Height > 32768) {
            stage = L"D3D12 back-buffer dimensions/size"; hr = E_INVALIDARG; break;
        }
        if (v) {
            DXGI_SWAP_CHAIN_DESC sd = {}; HRESULT hs = sc->GetDesc(&sd);
            Log(L"[D3D12] frame %lld: device %p queue %p | swapchain GetDesc hr=0x%08X %ux%u fmt %d buffers %u | back buffer index %u: %llux%u fmt %d samples %u | state assumed PRESENT (required at Present)",
                (long long)idx, dev, q, (unsigned)hs, sd.BufferDesc.Width, sd.BufferDesc.Height, (int)sd.BufferDesc.Format, sd.BufferCount,
                bi, (unsigned long long)rd.Width, rd.Height, (int)rd.Format, rd.SampleDesc.Count);
        }
        PF pf; stage = L"D3D12 back buffer format"; if (!PFFromDXGI(rd.Format, pf)) { hr = E_NOTIMPL; break; }
        bool limitedRange = false; if (!ValidateDXGIColorSpace(sc, pf, limitedRange, stage, hr)) break;
        // D3D12 only supports flip-model swapchains, and DXGI requires SampleDesc.Count == 1 for flip model, so a
        // multisampled D3D12 back buffer cannot be created; engines resolve MSAA themselves before Present.
        // This check therefore only guards against an impossible/invalid state - no resolve path is needed.
        stage = L"D3D12 MSAA back buffer (invalid for flip-model swapchains)"; if (rd.SampleDesc.Count > 1) { hr = E_NOTIMPL; break; }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        if (!total || total > (UINT64)(std::numeric_limits<SIZE_T>::max)() ||
            fp.Footprint.RowPitch == 0 || fp.Offset > total) {
            stage = L"D3D12 copyable footprint size"; hr = E_INVALIDARG; break;
        }
        if (g12.size < total) {
            if (g12.rb) { g12.rb->Release(); g12.rb = nullptr; } g12.size = 0;
            D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd = {}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            stage = L"D3D12 CreateCommittedResource(READBACK)";
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g12.rb)); if (FAILED(hr)) break;
            g12.size = total;
        }
        if (!g12.al || !g12.cl) {
            if (g12.cl) { g12.cl->Release(); g12.cl = nullptr; }
            if (g12.al) { g12.al->Release(); g12.al = nullptr; }
            stage = L"D3D12 CreateCommandAllocator";
            hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g12.al));
            if (FAILED(hr)) break;
            stage = L"D3D12 CreateCommandList";
            hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g12.al, nullptr, IID_PPV_ARGS(&g12.cl));
            if (FAILED(hr)) { g12.al->Release(); g12.al = nullptr; break; }
            stage = L"D3D12 initial CommandList::Close";
            hr = g12.cl->Close();
            if (FAILED(hr)) { g12.cl->Release(); g12.cl = nullptr; g12.al->Release(); g12.al = nullptr; break; }
        }
        // The previous copy was fully waited for, so resetting the allocator is safe.
        stage = L"D3D12 CommandAllocator::Reset"; hr = g12.al->Reset(); if (FAILED(hr)) break;
        stage = L"D3D12 CommandList::Reset"; hr = g12.cl->Reset(g12.al, nullptr); if (FAILED(hr)) break;
        open = true;
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = bb; b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g12.cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {}; dst.pResource = g12.rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION srcl = {}; srcl.pResource = bb; srcl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; srcl.SubresourceIndex = 0;
        g12.cl->CopyTextureRegion(&dst, 0, 0, 0, &srcl, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;   // restore for Present
        g12.cl->ResourceBarrier(1, &b);
        stage = L"D3D12 CommandList::Close"; hr = g12.cl->Close(); open = false; if (FAILED(hr)) break;
        ID3D12CommandList* lists[] = { g12.cl };
        q->ExecuteCommandLists(1, lists);
        UINT64 val = ++g12.fv;
        int64_t t0 = RealQPC();
        stage = L"D3D12 CommandQueue::Signal"; hr = q->Signal(g12.fence, val);
        if (FAILED(hr)) { Log(L"[D3D12] Signal failed: readback objects retired (GPU may still use them)"); D12Retire(); break; }
        // Wait right here for the GPU copy: the frame must be in memory before the game may simulate the next step.
        stage = L"D3D12 copy fence wait";
        const UINT64 completed = g12.fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            hr = dev->GetDeviceRemovedReason();
            if (SUCCEEDED(hr)) hr = DXGI_ERROR_DEVICE_REMOVED;
            stage = L"D3D12 fence reports device lost"; D12Retire(); goto d12_done;
        }
        if (completed < val) {
            hr = g12.fence->SetEventOnCompletion(val, g12.ev);
            if (FAILED(hr)) { stage = L"D3D12 SetEventOnCompletion"; D12Retire(); break; }
            for (;;) {
                const DWORD wr = WaitForSingleObject(g12.ev, 1000);
                if (wr == WAIT_OBJECT_0) break;
                if (wr == WAIT_FAILED) { hr = HRESULT_FROM_WIN32(GetLastError()); stage = L"D3D12 fence event wait"; D12Retire(); goto d12_done; }
                // A slow GPU is allowed to take arbitrarily long. Only a reported device-removal
                // error aborts the wait; there is deliberately no arbitrary 10-second cutoff.
                hr = dev->GetDeviceRemovedReason();
                if (FAILED(hr)) { stage = L"D3D12 device removed while waiting for capture fence"; D12Retire(); goto d12_done; }
            }
        }
        stage = L"D3D12 readback Map";
        D3D12_RANGE r = { (SIZE_T)fp.Offset, (SIZE_T)total }; void* mapped = nullptr;
        hr = g12.rb->Map(0, &r, &mapped); if (FAILED(hr)) break;
        CpuImage j; j.w = (int)rd.Width; j.h = (int)rd.Height; j.pf = pf;
        j.pitch = (size_t)j.w * BppOf(pf);
        if ((size_t)j.h > (std::numeric_limits<size_t>::max)() / j.pitch) {
            D3D12_RANGE wr = { 0, 0 }; g12.rb->Unmap(0, &wr); stage = L"D3D12 mapped row size overflow"; hr = E_INVALIDARG; break;
        }
        if (fp.Footprint.RowPitch < j.pitch) { D3D12_RANGE wr = { 0, 0 }; g12.rb->Unmap(0, &wr); stage = L"D3D12 footprint row pitch smaller than packed row"; hr = E_UNEXPECTED; break; }
        try { j.raw.resize(j.pitch * (size_t)j.h); }
        catch (...) { D3D12_RANGE wr = { 0, 0 }; g12.rb->Unmap(0, &wr); throw; }
        const uint8_t* base = (const uint8_t*)mapped + fp.Offset;
        for (int y = 0; y < j.h; y++) memcpy(j.raw.data() + (size_t)y * j.pitch, base + (size_t)y * fp.Footprint.RowPitch, j.pitch);
        D3D12_RANGE wr = { 0, 0 }; g12.rb->Unmap(0, &wr);
        if (v) Log(L"[D3D12] frame %lld: barrier PRESENT->COPY_SOURCE->PRESENT, CopyTextureRegion %ux%u rowPitch %u, fence %llu, read back in %.2f ms",
            (long long)idx, fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.RowPitch, val, RealMs(RealQPC() - t0));
        stage = L"JPEG encode/write/flush";
        ok = QueueImage(idx, std::move(j), limitedRange, stage, hr);
    } while (0);
d12_done:
    if (open && g12.cl) g12.cl->Close();
    if (bb) bb->Release(); if (dev) dev->Release(); if (q) q->Release(); if (sc3) sc3->Release();
    return ok;
}

// ============================================================ Direct3D 10 capture (synchronous: copy + blocking Map)
// D3D10 shares the DXGI IDXGISwapChain::Present hook with D3D11/D3D12, so the Present slot was already hooked;
// only this device-specific readback path was missing. It mirrors the D3D11 path (the D3D10 device is also its
// own immediate context, so CopyResource/ResolveSubresource/Map are called directly on the device/texture).
struct D3D10DeviceLock {
    ID3D10Multithread* mt = nullptr; bool held = false;
    explicit D3D10DeviceLock(ID3D10Multithread* p) : mt(p) { if (mt) { mt->Enter(); held = true; } }
    void Leave() { if (held) { mt->Leave(); held = false; } }
    ~D3D10DeviceLock() { Leave(); }
};
static struct { ID3D10Device* dev = nullptr; ID3D10Multithread* mt = nullptr; ID3D10Texture2D* staging = nullptr; ID3D10Texture2D* resolved = nullptr;
                D3D10_TEXTURE2D_DESC desc = {}; PF pf = PF::BGRA8; } g10;

static void D10ReleaseTex() {
    if (g10.staging) { g10.staging->Release(); g10.staging = nullptr; }
    if (g10.resolved) { g10.resolved->Release(); g10.resolved = nullptr; }
    g10.desc = {};
}
static bool SubmitD3D10(IDXGISwapChain* sc, ID3D10Device* dev, int64_t idx, bool v, const wchar_t*& stage, HRESULT& hr) {
    ID3D10Texture2D* bb = nullptr; bool ok = false;
    do {
        if (g10.dev != dev || !g10.mt) {
            D10ReleaseTex();
            if (g10.mt) g10.mt->Release(); g10.mt = nullptr;
            if (g10.dev) g10.dev->Release();
            dev->AddRef(); g10.dev = dev;
            stage = L"D3D10 device multithread guard";
            hr = dev->QueryInterface(__uuidof(ID3D10Multithread), (void**)&g10.mt);
            if (FAILED(hr) || !g10.mt) { hr = FAILED(hr) ? hr : E_NOINTERFACE; break; }
            g10.mt->SetMultithreadProtected(TRUE);
            Log(L"[D3D10] device %p, multithread protection enabled", dev);
        }
        D3D10DeviceLock deviceLock(g10.mt);
        DXGI_SWAP_CHAIN_DESC sd = {};
        stage = L"D3D10 SwapChain::GetDesc"; hr = sc->GetDesc(&sd); if (FAILED(hr)) break;
        const UINT bi = 0;   // review7: see SubmitD3D11 - D3D10/11 buffer 0 is always the current back buffer
        stage = L"D3D10 SwapChain::GetBuffer(current)"; hr = sc->GetBuffer(bi, __uuidof(ID3D10Texture2D), (void**)&bb); if (FAILED(hr)) break;
        D3D10_TEXTURE2D_DESC d; bb->GetDesc(&d);
        if (!d.Width || !d.Height || d.Width > 32768 || d.Height > 32768) {
            stage = L"D3D10 back-buffer dimensions/size"; hr = E_INVALIDARG; break;
        }
        if (v) {
            Log(L"[D3D10] frame %lld: swapchain %ux%u fmt %d buffers %u effect %d | current backbuffer %u: %ux%u fmt %d samples %u",
                (long long)idx, sd.BufferDesc.Width, sd.BufferDesc.Height, (int)sd.BufferDesc.Format, sd.BufferCount, (int)sd.SwapEffect,
                bi, d.Width, d.Height, (int)d.Format, d.SampleDesc.Count);
        }
        PF pf; stage = L"D3D10 back buffer format"; if (!PFFromDXGI(d.Format, pf)) { hr = E_NOTIMPL; break; }
        bool limitedRange = false; if (!ValidateDXGIColorSpace(sc, pf, limitedRange, stage, hr)) break;
        if (d.Width != g10.desc.Width || d.Height != g10.desc.Height || d.Format != g10.desc.Format || d.SampleDesc.Count != g10.desc.SampleDesc.Count) {
            D10ReleaseTex(); g10.desc = d; g10.pf = pf;
        }
        DXGI_FORMAT copyFmt = d.SampleDesc.Count > 1 ? Typed(d.Format) : d.Format;
        if (!g10.staging) {
            D3D10_TEXTURE2D_DESC sd = d; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0; sd.Usage = D3D10_USAGE_STAGING; sd.Format = copyFmt;
            sd.BindFlags = 0; sd.CPUAccessFlags = D3D10_CPU_ACCESS_READ; sd.MiscFlags = 0; sd.MipLevels = 1; sd.ArraySize = 1;
            stage = L"D3D10 CreateTexture2D(staging)"; hr = dev->CreateTexture2D(&sd, nullptr, &g10.staging); if (FAILED(hr)) break;
        }
        ID3D10Texture2D* src = bb;
        if (d.SampleDesc.Count > 1) {
            if (!g10.resolved) {
                D3D10_TEXTURE2D_DESC rd = d; rd.SampleDesc.Count = 1; rd.SampleDesc.Quality = 0; rd.Format = copyFmt;
                rd.Usage = D3D10_USAGE_DEFAULT; rd.BindFlags = 0; rd.CPUAccessFlags = 0; rd.MiscFlags = 0; rd.MipLevels = 1; rd.ArraySize = 1;
                stage = L"D3D10 CreateTexture2D(MSAA resolve)"; hr = dev->CreateTexture2D(&rd, nullptr, &g10.resolved); if (FAILED(hr)) break;
            }
            dev->ResolveSubresource(g10.resolved, 0, bb, 0, copyFmt); src = g10.resolved;
        }
        dev->CopyResource(g10.staging, src);
        int64_t t0 = RealQPC();
        D3D10_MAPPED_TEXTURE2D m = {};
        stage = L"D3D10 staging Map (wait for GPU copy)"; hr = g10.staging->Map(0, D3D10_MAP_READ, 0, &m);
        if (FAILED(hr)) break;
        CpuImage j; j.w = (int)d.Width; j.h = (int)d.Height; j.pf = pf;
        j.pitch = (size_t)j.w * BppOf(pf);
        if ((size_t)j.h > (std::numeric_limits<size_t>::max)() / j.pitch) { g10.staging->Unmap(0); stage = L"D3D10 mapped row size overflow"; hr = E_INVALIDARG; break; }
        if (m.RowPitch < j.pitch) { g10.staging->Unmap(0); stage = L"D3D10 mapped row pitch smaller than packed row"; hr = E_UNEXPECTED; break; }
        try { j.raw.resize(j.pitch * (size_t)j.h); }
        catch (...) { g10.staging->Unmap(0); throw; }
        for (int y = 0; y < j.h; y++) memcpy(j.raw.data() + (size_t)y * j.pitch, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, j.pitch);
        g10.staging->Unmap(0);
        deviceLock.Leave(); // release the game device lock before WIC/disk backpressure
        if (v) Log(L"[D3D10] frame %lld: copied + read back in %.2f ms (rowPitch %u)", (long long)idx, RealMs(RealQPC() - t0), m.RowPitch);
        stage = L"JPEG encode/write/flush";
        ok = QueueImage(idx, std::move(j), limitedRange, stage, hr);
    } while (0);
    if (bb) bb->Release();
    return ok;
}

static bool SubmitDXGI(IDXGISwapChain* sc, int64_t idx, bool v, const wchar_t*& stage, HRESULT& hr) {
    ID3D11Device* d11 = nullptr;
    hr = sc->GetDevice(__uuidof(ID3D11Device), (void**)&d11);
    if (SUCCEEDED(hr) && d11) { SetApi(L"Direct3D 11"); bool r = SubmitD3D11(sc, d11, idx, v, stage, hr); d11->Release(); return r; }
    if (v) Log(L"SwapChain::GetDevice(ID3D11Device) hr=0x%08X -> trying D3D10", (unsigned)hr);
    ID3D10Device* d10 = nullptr;
    hr = sc->GetDevice(__uuidof(ID3D10Device), (void**)&d10);
    if (SUCCEEDED(hr) && d10) { SetApi(L"Direct3D 10"); bool r = SubmitD3D10(sc, d10, idx, v, stage, hr); d10->Release(); return r; }
    if (v) Log(L"SwapChain::GetDevice(ID3D10Device) hr=0x%08X -> trying D3D12", (unsigned)hr);
    SetApi(L"Direct3D 12");
    return SubmitD3D12(sc, idx, v, stage, hr);
}

// ============================================================ present hooks
typedef HRESULT(STDMETHODCALLTYPE* Present_t)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* Present1_t)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static Present_t o_Present = nullptr; static Present1_t o_Present1 = nullptr;

// review2/3: once the Vulkan layer has presented in this process (sticky; e.g. NVIDIA "layered on DXGI" routes Vulkan
// presents through DXGI on another thread), DXGI presents bypass FrameStepPre entirely, so the clock can never be
// stepped by both paths. Deliberately NOT time-windowed (review3): a single Vulkan present can block for > 1 s.
static void DxgiStandDownLog() {
    static std::atomic<bool> once{ false };
    if (!once.exchange(true)) Log(L"DXGI Present seen while the Vulkan layer is presenting: DXGI hooks stand down (Vulkan path owns capture/clock)");
}
// DXGI_PRESENT_TEST presents nothing; DXGI_PRESENT_DO_NOT_SEQUENCE re-presents an earlier image without a
// new frame. Neither may consume a frame index or advance the game clock.
static HRESULT STDMETHODCALLTYPE Hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE)) return o_Present(sc, sync, flags);
    if (FL_VkLayerPresenting()) { DxgiStandDownLog(); return o_Present(sc, sync, flags); }   // review2: Vulkan layer owns the take
    return PresentWrap(sc, [&](int64_t i, bool v, const wchar_t*& s, HRESULT& h) { return SubmitDXGI(sc, i, v, s, h); }, [&] { return o_Present(sc, sync, flags); });
}
static HRESULT STDMETHODCALLTYPE Hk_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp) {
    if (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE)) return o_Present1(sc, sync, flags, pp);
    if (FL_VkLayerPresenting()) { DxgiStandDownLog(); return o_Present1(sc, sync, flags, pp); }   // review2
    return PresentWrap((IDXGISwapChain*)sc, [&](int64_t i, bool v, const wchar_t*& s, HRESULT& h) { return SubmitDXGI(sc, i, v, s, h); }, [&] { return o_Present1(sc, sync, flags, pp); });
}
// Swapchain creation hooks retain the exact D3D12 direct queue associated with that swapchain.
// Never infer it from the most recently observed ExecuteCommandLists call.
typedef HRESULT(STDMETHODCALLTYPE* CSC_t)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
typedef HRESULT(STDMETHODCALLTYPE* CSCHwnd_t)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
typedef HRESULT(STDMETHODCALLTYPE* CSCCore_t)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
typedef HRESULT(STDMETHODCALLTYPE* CSCComp_t)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
typedef HRESULT(STDMETHODCALLTYPE* SetColorSpace1_t)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
static CSC_t o_CSC = nullptr; static CSCHwnd_t o_CSCHwnd = nullptr; static CSCCore_t o_CSCCore = nullptr; static CSCComp_t o_CSCComp = nullptr;
static SetColorSpace1_t o_SetColorSpace1 = nullptr;
static HRESULT STDMETHODCALLTYPE Hk_SetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE colorSpace) {
    HRESULT hr = o_SetColorSpace1(sc, colorSpace);
    if (SUCCEEDED(hr)) RememberSwapchainColorSpace(sc, colorSpace);
    return hr;
}
// review7: the DXGI default colour space depends on the buffer format. FP16 swapchains are composed as
// linear scRGB (G10/P709) unless the game calls SetColorSpace1; 8- and 10-bit default to sRGB-like G22/P709.
// Review6 recorded G22 for every swapchain, so FP16 frames were saved without the linear->sRGB transfer.
static DXGI_COLOR_SPACE_TYPE DefaultColorSpace(DXGI_FORMAT f) {
    return (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS)
        ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}
static HRESULT STDMETHODCALLTYPE Hk_CSC(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    HRESULT hr = o_CSC(f, dev, d, out);
    if (SUCCEEDED(hr) && out && *out) { RememberSwapchainColorSpace(*out, DefaultColorSpace(d ? d->BufferDesc.Format : DXGI_FORMAT_UNKNOWN)); RememberSwapchainQueue(dev, *out); }
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CSCHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out) {
    HRESULT hr = o_CSCHwnd(f, dev, w, d, fd, o, out);
    if (SUCCEEDED(hr) && out && *out) { RememberSwapchainColorSpace(*out, DefaultColorSpace(d ? d->Format : DXGI_FORMAT_UNKNOWN)); RememberSwapchainQueue(dev, *out); }
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CSCCore(IDXGIFactory2* f, IUnknown* dev, IUnknown* win, const DXGI_SWAP_CHAIN_DESC1* d, IDXGIOutput* o, IDXGISwapChain1** out) {
    HRESULT hr = o_CSCCore(f, dev, win, d, o, out);
    if (SUCCEEDED(hr) && out && *out) { RememberSwapchainColorSpace(*out, DefaultColorSpace(d ? d->Format : DXGI_FORMAT_UNKNOWN)); RememberSwapchainQueue(dev, *out); }
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_CSCComp(IDXGIFactory2* f, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* d, IDXGIOutput* o, IDXGISwapChain1** out) {
    HRESULT hr = o_CSCComp(f, dev, d, o, out);
    if (SUCCEEDED(hr) && out && *out) { RememberSwapchainColorSpace(*out, DefaultColorSpace(d ? d->Format : DXGI_FORMAT_UNKNOWN)); RememberSwapchainQueue(dev, *out); }
    return hr;
}
// review7: ResizeBuffers can change the buffer format (and thus the default colour space); ResizeBuffers1 can
// also move a D3D12 swapchain to a different present queue. Keep both records exact.
typedef HRESULT(STDMETHODCALLTYPE* ResizeBuffers_t)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* ResizeBuffers1_t)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
static ResizeBuffers_t o_ResizeBuffers = nullptr; static ResizeBuffers1_t o_ResizeBuffers1 = nullptr;
// The colour space set by SetColorSpace1 survives a resize; only a FORMAT change re-derives the default.
static bool FormatChanges(IDXGISwapChain* sc, DXGI_FORMAT fmt) {
    if (fmt == DXGI_FORMAT_UNKNOWN) return false;
    DXGI_SWAP_CHAIN_DESC d = {};
    return FAILED(sc->GetDesc(&d)) || d.BufferDesc.Format != fmt;
}
static HRESULT STDMETHODCALLTYPE Hk_ResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl) {
    const bool changes = FormatChanges(sc, fmt);
    HRESULT hr = o_ResizeBuffers(sc, n, w, h, fmt, fl);
    if (SUCCEEDED(hr) && changes) RememberSwapchainColorSpace(sc, DefaultColorSpace(fmt));
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hk_ResizeBuffers1(IDXGISwapChain3* sc, UINT n, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl, const UINT* nodes, IUnknown* const* queues) {
    const bool changes = FormatChanges(sc, fmt);
    HRESULT hr = o_ResizeBuffers1(sc, n, w, h, fmt, fl, nodes, queues);
    if (SUCCEEDED(hr)) {
        if (changes) RememberSwapchainColorSpace(sc, DefaultColorSpace(fmt));
        if (queues && queues[0]) RememberSwapchainQueue(queues[0], sc);   // the present queue may have moved
    }
    return hr;
}

// ============================================================ hook installation
// IDXGIFactory vtable: 10 CreateSwapChain. IDXGIFactory2: 15 CreateSwapChainForHwnd, 16 CreateSwapChainForCoreWindow,
// 24 CreateSwapChainForComposition (IUnknown 0-2, IDXGIObject 3-6, IDXGIFactory 7-11, IDXGIFactory1 12-13, IDXGIFactory2 14-24).
static bool HookDXGIFactory() {
    typedef HRESULT(WINAPI* CF1_t)(REFIID, void**);
    auto pCF = (CF1_t)Proc(L"dxgi.dll", "CreateDXGIFactory1"); if (!pCF) return false;
    IDXGIFactory1* f = nullptr;
    if (FAILED(pCF(IID_PPV_ARGS(&f))) || !f) { Log(L"CreateDXGIFactory1 failed: swapchain->queue association disabled"); return false; }
    void** vt = *(void***)f;
    bool ok = Hook(vt[10], (void*)Hk_CSC, (void**)&o_CSC, "IDXGIFactory::CreateSwapChain");
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(f->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
        void** v2 = *(void***)f2;
        ok &= Hook(v2[15], (void*)Hk_CSCHwnd, (void**)&o_CSCHwnd, "IDXGIFactory2::CreateSwapChainForHwnd");
        Hook(v2[16], (void*)Hk_CSCCore, (void**)&o_CSCCore, "IDXGIFactory2::CreateSwapChainForCoreWindow");
        Hook(v2[24], (void*)Hk_CSCComp, (void**)&o_CSCComp, "IDXGIFactory2::CreateSwapChainForComposition");
        f2->Release();
    }
    f->Release();
    return ok;
}
bool HookDXGI() {
    HMODULE m = LoadLibraryW(L"d3d11.dll"); if (!m) return false;
    auto pCreate = (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)GetProcAddress(m, "D3D11CreateDeviceAndSwapChain"); if (!pCreate) return false;
    DXGI_SWAP_CHAIN_DESC sd = {}; sd.BufferCount = 1; sd.BufferDesc.Width = 64; sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = DummyWnd();
    sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = pCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) hr = pCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr) || !sc) { Log(L"Dummy D3D11 swapchain failed 0x%08X", hr); return false; }
    void** vt = *(void***)sc;
    bool ok = Hook(vt[8], (void*)Hk_Present, (void**)&o_Present, "IDXGISwapChain::Present");
    Hook(vt[13], (void*)Hk_ResizeBuffers, (void**)&o_ResizeBuffers, "IDXGISwapChain::ResizeBuffers");
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
        Hook((*(void***)sc1)[22], (void*)Hk_Present1, (void**)&o_Present1, "IDXGISwapChain1::Present1"); sc1->Release();
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
        const bool colorHook = Hook((*(void***)sc3)[38], (void*)Hk_SetColorSpace1, (void**)&o_SetColorSpace1, "IDXGISwapChain3::SetColorSpace1");
        Hook((*(void***)sc3)[39], (void*)Hk_ResizeBuffers1, (void**)&o_ResizeBuffers1, "IDXGISwapChain3::ResizeBuffers1");
        g_colorSpaceHookReady.store(colorHook, std::memory_order_release);
        sc3->Release();
    } else {
        g_colorSpaceHookReady.store(false, std::memory_order_release);
        Log(L"[DXGI] IDXGISwapChain3 unavailable: flip-model back-buffer indexing and color-space tracking may be unsupported");
    }
    sc->Release(); ctx->Release(); dev->Release();
    HookDXGIFactory();   // optional: D3D12 present-queue association; failure only disables that refinement
    return ok;
}
