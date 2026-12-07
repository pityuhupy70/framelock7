// FrameLock hook DLL - OpenGL capture back-end.
//
// Hooks wglSwapBuffers / SwapBuffers / wglSwapLayerBuffers. The default framebuffer's back buffer is read with
// glReadPixels (through a pixel-pack buffer unbind and saved/restored pack state) before the swap, then converted to
// BGR24. All GL state touched by the readback is restored.
#include "capture.h"
#include "runtime.h"

// ============================================================ OpenGL capture
typedef void(WINAPI* glGetIntegerv_t)(unsigned, int*);
typedef const unsigned char* (WINAPI* glGetString_t)(unsigned);
typedef void(WINAPI* glReadBuffer_t)(unsigned);
typedef void(WINAPI* glPixelStorei_t)(unsigned, int);
typedef void(WINAPI* glReadPixels_t)(int, int, int, int, unsigned, unsigned, void*);
typedef unsigned(WINAPI* glGetError_t)();
typedef void(WINAPI* glBind_t)(unsigned, unsigned);
typedef PROC(WINAPI* wglGetProcAddress_t)(LPCSTR);
typedef HGLRC(WINAPI* wglGetCurrentContext_t)();
typedef HDC(WINAPI* wglGetCurrentDC_t)();
static PROC SafeWglProc(wglGetProcAddress_t getProc, LPCSTR name) {
    PROC p = getProc ? getProc(name) : nullptr;
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    // WGL returns implementation-defined sentinel values (1, 2, 3, -1) for missing extensions.
    if (!p || v <= 3 || v == (std::numeric_limits<uintptr_t>::max)()) return nullptr;
    return p;
}

static bool CaptureGL(HDC hdc, Frame& fr, const wchar_t*& stage, HRESULT& hr) {
    SetApi(L"OpenGL");
    auto pCur = (wglGetCurrentContext_t)Proc(L"opengl32.dll", "wglGetCurrentContext");
    auto pCurDC = (wglGetCurrentDC_t)Proc(L"opengl32.dll", "wglGetCurrentDC");
    auto pGPA = (wglGetProcAddress_t)Proc(L"opengl32.dll", "wglGetProcAddress");
    auto glGetIntegerv = (glGetIntegerv_t)Proc(L"opengl32.dll", "glGetIntegerv");
    auto glGetString = (glGetString_t)Proc(L"opengl32.dll", "glGetString");
    auto glReadBuffer = (glReadBuffer_t)Proc(L"opengl32.dll", "glReadBuffer");
    auto glPixelStorei = (glPixelStorei_t)Proc(L"opengl32.dll", "glPixelStorei");
    auto glReadPixels = (glReadPixels_t)Proc(L"opengl32.dll", "glReadPixels");
    auto glGetError = (glGetError_t)Proc(L"opengl32.dll", "glGetError");
    if (!pCur || !pCurDC || !pGPA || !glGetIntegerv || !glGetString || !glReadBuffer || !glPixelStorei || !glReadPixels || !glGetError || !pCur() || pCurDC() != hdc) {
        stage = L"OpenGL entry points / current context for this HDC"; hr = E_UNEXPECTED; return false;
    }
    auto glBindFramebuffer = (glBind_t)SafeWglProc(pGPA, "glBindFramebuffer");
    if (!glBindFramebuffer) glBindFramebuffer = (glBind_t)SafeWglProc(pGPA, "glBindFramebufferEXT");
    auto glBindBuffer = (glBind_t)SafeWglProc(pGPA, "glBindBuffer");
    HWND wnd = WindowFromDC(hdc); RECT rc;
    if (!wnd || !GetClientRect(wnd, &rc)) { stage = L"OpenGL window client rectangle"; hr = HRESULT_FROM_WIN32(GetLastError()); return false; }
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    size_t outRow = 0, outBytes = 0;
    if (!CalcBgrBytes(w, h, outRow, outBytes) ||
        (size_t)w > (std::numeric_limits<size_t>::max)() / 4 ||
        (size_t)h > (std::numeric_limits<size_t>::max)() / ((size_t)w * 4)) {
        stage = L"OpenGL framebuffer dimensions (window minimized or larger than 32768)"; hr = E_INVALIDARG; return false;
    }
    const size_t rgbaBytes = (size_t)w * (size_t)h * 4;
    std::vector<uint8_t> tmp(rgbaBytes);   // allocate before changing any game GL state
    // review7: a failed glReadPixels leaves the buffer untouched (it would be saved as a black frame).
    // Drain errors the game left pending (bounded: a lost context returns errors forever), then check ours.
    for (int i = 0; i < 16 && glGetError() != 0; ++i) {}
    const unsigned VERSION = 0x1F02, EXTENSIONS = 0x1F03, READ_BUFFER = 0x0C02, DOUBLEBUFFER = 0x0C32,
        PACK_ALIGN = 0x0D05, PACK_ROW_LEN = 0x0D02, PACK_SKIP_ROWS = 0x0D03, PACK_SKIP_PIX = 0x0D04,
        READ_FB = 0x8CA8, READ_FB_BINDING = 0x8CAA,
        FRAMEBUFFER = 0x8D40, FRAMEBUFFER_BINDING = 0x8CA6, PACK_BUF = 0x88EB, PACK_BUF_BINDING = 0x88ED,
        BACK = 0x0405, FRONT = 0x0404, RGBA = 0x1908, UBYTE = 0x1401;
    int prevRead = 0, prevAlign = 4, prevFbo = 0, prevPbo = 0;
    int prevRow = 0, prevSkipRows = 0, prevSkipPixels = 0;
    glGetIntegerv(READ_BUFFER, &prevRead); glGetIntegerv(PACK_ALIGN, &prevAlign);

    // GL_FRAMEBUFFER can be used by GL 2.x EXT_framebuffer_object, but the separate
    // READ_FRAMEBUFFER target only exists in GL 3.0 / ARB_framebuffer_object / EXT_framebuffer_blit.
    // Detect that capability instead of assuming the extension entrypoint supports every target.
    const char* version = (const char*)glGetString(VERSION);
    int glMajor = 0, glMinor = 0;
    if (version) sscanf_s(version, "%d.%d", &glMajor, &glMinor);
    const char* extensions = glMajor < 3 ? (const char*)glGetString(EXTENSIONS) : nullptr;
    const bool hasArbFbo = extensions && strstr(extensions, "GL_ARB_framebuffer_object");
    const bool hasExtFbo = extensions && strstr(extensions, "GL_EXT_framebuffer_object");
    const bool hasExtBlit = extensions && strstr(extensions, "GL_EXT_framebuffer_blit");
    const bool separateReadTarget = glMajor >= 3 || hasArbFbo || hasExtBlit;
    const bool framebufferSupported = glMajor >= 3 || hasArbFbo || hasExtFbo;
    if (framebufferSupported && !glBindFramebuffer) { stage = L"OpenGL glBindFramebuffer entry point"; hr = E_NOTIMPL; return false; } // cannot guarantee a default-back-buffer read
    bool restoreSeparateRead = false;
    bool restoreCombinedFbo = false;
    if (glBindFramebuffer) {
        if (separateReadTarget) {
            glGetIntegerv(READ_FB_BINDING, &prevFbo);
            glBindFramebuffer(READ_FB, 0);
            restoreSeparateRead = true;
        } else {
            glGetIntegerv(FRAMEBUFFER_BINDING, &prevFbo);
            glBindFramebuffer(FRAMEBUFFER, 0);
            restoreCombinedFbo = true;
        }
    }

    // These pixel-store fields became core in GL 1.2. If present, reset and restore
    // them; otherwise a game's non-default row/skip state can corrupt or overrun the readback.
    const bool hasPackRows = glMajor > 1 || (glMajor == 1 && glMinor >= 2);
    if (hasPackRows) {
        glGetIntegerv(PACK_ROW_LEN, &prevRow); glGetIntegerv(PACK_SKIP_ROWS, &prevSkipRows); glGetIntegerv(PACK_SKIP_PIX, &prevSkipPixels);
        glPixelStorei(PACK_ROW_LEN, 0); glPixelStorei(PACK_SKIP_ROWS, 0); glPixelStorei(PACK_SKIP_PIX, 0);
    }

    // Pixel-pack buffers were introduced after GL 1.1. Do not issue their enums merely
    // because glBindBuffer (for vertex buffers) exists on an older extension set.
    bool hasPackBuffer = false;
    if (glMajor > 2 || (glMajor == 2 && glMinor >= 1)) hasPackBuffer = true;
    else {
        const char* exts = (const char*)glGetString(EXTENSIONS);
        if (exts && strstr(exts, "GL_ARB_pixel_buffer_object")) hasPackBuffer = true;
    }
    bool restorePbo = false;
    if (glBindBuffer && hasPackBuffer) { glGetIntegerv(PACK_BUF_BINDING, &prevPbo); glBindBuffer(PACK_BUF, 0); restorePbo = true; }

    int doubleBuffered = 1; glGetIntegerv(DOUBLEBUFFER, &doubleBuffered);
    glReadBuffer(doubleBuffered ? BACK : FRONT);
    glPixelStorei(PACK_ALIGN, 1);
    glReadPixels(0, 0, w, h, RGBA, UBYTE, tmp.data());   // synchronous GPU readback; GL_RGBA is core in OpenGL 1.1
    const unsigned readErr = glGetError();
    // Restore the read-buffer selector only after restoring its framebuffer binding.
    if (restoreSeparateRead) glBindFramebuffer(READ_FB, (unsigned)prevFbo);
    if (restoreCombinedFbo) glBindFramebuffer(FRAMEBUFFER, (unsigned)prevFbo);
    glReadBuffer((unsigned)prevRead);
    glPixelStorei(PACK_ALIGN, prevAlign);
    if (hasPackRows) { glPixelStorei(PACK_ROW_LEN, prevRow); glPixelStorei(PACK_SKIP_ROWS, prevSkipRows); glPixelStorei(PACK_SKIP_PIX, prevSkipPixels); }
    if (restorePbo) glBindBuffer(PACK_BUF, (unsigned)prevPbo);
    if (readErr != 0) { Log(L"[OpenGL] glReadPixels failed with GL error 0x%04X; frame not saved", readErr); stage = L"OpenGL glReadPixels"; hr = E_FAIL; return false; }
    if (!fr.alloc(w, h)) { stage = L"OpenGL frame buffer allocation"; hr = E_OUTOFMEMORY; return false; }
    for (int y = 0; y < h; y++) {
        const uint8_t* src = tmp.data() + (size_t)(h - 1 - y) * (size_t)w * 4;
        uint8_t* dst = fr.bgr.data() + (size_t)y * outRow;
        for (int x = 0; x < w; ++x) { dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; src += 4; dst += 3; }
    }
    return fr.bgr.size() == outBytes;
}

// ============================================================ present hooks
typedef BOOL(WINAPI* Swap_t)(HDC);
typedef BOOL(WINAPI* SwapLayer_t)(HDC, UINT);

static Swap_t o_wglSwap = nullptr, o_gdiSwap = nullptr; static SwapLayer_t o_wglSwapLayer = nullptr;

static BOOL WINAPI Hk_wglSwap(HDC hdc) {
    return PresentWrap(WindowFromDC(hdc), FL_CPU_CAPTURE(CaptureGL(hdc, f, stage, hr)), [&] { return o_wglSwap(hdc); });
}
static BOOL WINAPI Hk_gdiSwap(HDC hdc) {
    return PresentWrap(WindowFromDC(hdc), FL_CPU_CAPTURE(CaptureGL(hdc, f, stage, hr)), [&] { return o_gdiSwap(hdc); });
}
static BOOL WINAPI Hk_wglSwapLayer(HDC hdc, UINT planes) {
    // Overlay-only swaps do not present a new main color image and must not advance the
    // recording clock or consume a frame index.
    if (!(planes & WGL_SWAP_MAIN_PLANE)) return o_wglSwapLayer(hdc, planes);
    return PresentWrap(WindowFromDC(hdc), FL_CPU_CAPTURE(CaptureGL(hdc, f, stage, hr)), [&] { return o_wglSwapLayer(hdc, planes); });
}

// ============================================================ hook installation
bool HookGL() {
    bool ok = Hook(Proc(L"opengl32.dll", "wglSwapBuffers"), (void*)Hk_wglSwap, (void**)&o_wglSwap, "wglSwapBuffers");
    Hook(Proc(L"opengl32.dll", "wglSwapLayerBuffers"), (void*)Hk_wglSwapLayer, (void**)&o_wglSwapLayer, "wglSwapLayerBuffers");
    Hook(Proc(L"gdi32.dll", "SwapBuffers"), (void*)Hk_gdiSwap, (void**)&o_gdiSwap, "gdi32!SwapBuffers");
    return ok;
}
