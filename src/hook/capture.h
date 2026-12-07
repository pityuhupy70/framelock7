// FrameLock hook DLL - helpers shared by the in-process capture back-ends (DXGI, D3D9, OpenGL).
#pragma once
#include "hook_common.h"

bool HookDXGI();
bool HookD3D9();
bool HookGL();

// Runs one intercepted Present inside the process-wide Present transaction:
//   FL_BeginPresent -> FL_StepPre (capture) -> original Present -> FL_StepPost -> FL_EndPresent.
// The gate stays held until after the original Present returns and FL_StepPost advanced the clock, so another
// render thread can never capture the same frame index or a different state against the same virtual timestamp.
// cap: bool(int64_t idx, bool verbose, const wchar_t*& stage, HRESULT& hr).
template <class Cap, class Call>
auto PresentWrap(void* obj, Cap cap, Call call) -> decltype(call()) {
    if (!FL_BeginPresent()) return call();   // nested present on this thread (e.g. Present -> Present1)
    struct EndPresent { ~EndPresent() { FL_EndPresent(); } } endPresent;
    const FLCaptureFn thunk = [](void* ctx, int64_t idx, bool verbose, const wchar_t** stage, HRESULT* hr) -> bool {
        return (*static_cast<Cap*>(ctx))(idx, verbose, *stage, *hr);
    };
    const int r = FL_StepPre(obj, thunk, &cap);
    auto res = call();
    FL_StepPost(r);
    return res;
}

// Hands a BGR24 frame read back by the D3D9/OpenGL paths to the encoder.
inline bool QueueCpuFrame(Frame& f, int64_t idx, const wchar_t*& stage, HRESULT& hr) {
    size_t row = 0, bytes = 0;
    if (!CalcBgrBytes(f.w, f.h, row, bytes) || f.bgr.size() != bytes) {
        stage = L"CPU capture dimensions / byte count"; hr = E_INVALIDARG; return false;
    }
    const int w = f.w, h = f.h;
    return FL_QueueFrame(idx, w, h, PF::BGR24, row, std::move(f.bgr), &stage, &hr);
}

// Capture callback for the CPU-readback paths. `expr` reads the frame into `f` and sets stage/hr on failure.
#define FL_CPU_CAPTURE(expr) [&](int64_t idx, bool, const wchar_t*& stage, HRESULT& hr) { \
    Frame f; stage = L"synchronous GPU/CPU readback"; hr = E_FAIL;                    \
    if (!(expr)) return false;                                                         \
    return QueueCpuFrame(f, idx, stage, hr); }
