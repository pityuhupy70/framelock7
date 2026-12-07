// FrameLock hook DLL - process-wide runtime services: logging, status, MinHook helpers, dummy window.
#include "runtime.h"

HMODULE   g_hMod = nullptr;
FLShared* g_sh = nullptr;

// ============================================================ logging / status
// One append-mode handle for the life of the process (the old code reopened the file for every line).
// Lines are UTF-8. Stack buffers are kept small because Log() also runs on game threads.
static wchar_t    g_logPath[MAX_PATH] = {};
static HANDLE     g_logFile = INVALID_HANDLE_VALUE;
static std::mutex g_logMx;
static std::atomic<bool> g_apiDetected{ false };

void LogInit() {
    wchar_t tmp[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH) tmp[0] = 0;   // fall back to the working directory
    _snwprintf_s(g_logPath, _TRUNCATE, L"%sFrameLock_%lu.log", tmp, GetCurrentProcessId());
}
void Log(const wchar_t* fmt, ...) {
    wchar_t msg[1024];
    va_list a; va_start(a, fmt); _vsnwprintf_s(msg, _TRUNCATE, fmt, a); va_end(a);
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t line[1100];
    _snwprintf_s(line, _TRUNCATE, L"[%02d:%02d:%02d.%03d][T%05lu] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                 GetCurrentThreadId(), msg);
    const int chars = (int)wcslen(line);
    char utf8[sizeof(line) / sizeof(line[0]) * 3];
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, line, chars, utf8, (int)sizeof(utf8), nullptr, nullptr);
    if (bytes <= 0) return;
    std::lock_guard<std::mutex> l(g_logMx);
    if (g_logFile == INVALID_HANDLE_VALUE) {
        if (!g_logPath[0]) return;
        g_logFile = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_logFile == INVALID_HANDLE_VALUE) return;
    }
    DWORD written = 0;
    WriteFile(g_logFile, utf8, (DWORD)bytes, &written, nullptr);
}
void SetStatus(const wchar_t* s) { if (g_sh) wcsncpy_s(g_sh->status, s, _TRUNCATE); Log(L"%s", s); }
void SetApi(const wchar_t* s) {
    g_apiDetected.store(true, std::memory_order_relaxed);
    if (g_sh && wcscmp(g_sh->api, s) != 0) { wcsncpy_s(g_sh->api, s, _TRUNCATE); Log(L"API: %s", s); }
}
void SetApiHint(const wchar_t* s) {
    if (g_apiDetected.load(std::memory_order_relaxed)) return;
    if (g_sh && wcscmp(g_sh->api, s) != 0) { wcsncpy_s(g_sh->api, s, _TRUNCATE); Log(L"API hint: %s", s); }
}
bool ApiDetected() { return g_apiDetected.load(std::memory_order_relaxed); }

// ============================================================ hook helpers
void* Proc(const wchar_t* mod, const char* fn) {
    HMODULE h = GetModuleHandleW(mod);
    return h ? (void*)GetProcAddress(h, fn) : nullptr;
}
bool Hook(void* target, void* detour, void** orig, const char* name) {
    if (!target) return false;
    MH_STATUS s = MH_CreateHook(target, detour, orig);
    if (s != MH_OK && s != MH_ERROR_ALREADY_CREATED) {
        Log(L"Hook create failed: %S (%d)", name, (int)s); return false;
    }
    // Every MinHook operation in this DLL goes through this helper. If CreateHook
    // reports an existing entry and EnableHook reports MH_ERROR_ENABLED, that target
    // is already active in this DLL's MinHook instance (status 5 is not unsupported).
    s = MH_EnableHook(target);
    if (s == MH_ERROR_ENABLED) {
        Log(L"Hook already enabled: %S (MinHook status %d)", name, (int)s);
        return true;
    }
    if (s != MH_OK) { Log(L"Hook enable failed: %S (%d)", name, (int)s); return false; }
    Log(L"Hooked %S", name);
    return true;
}

// Hidden window used to create the dummy D3D devices whose vtables are hooked.
HWND DummyWnd() {
    static HWND w = nullptr; if (w) return w;
    WNDCLASSEXW wc = { sizeof(wc) }; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = g_hMod; wc.lpszClassName = L"FrameLockDummyWnd";
    RegisterClassExW(&wc);
    w = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, g_hMod, nullptr);
    return w;
}
