// FrameLock hook DLL - entry point and initialization.
//
// Module map (see docs/ARCHITECTURE.md):
//   runtime.cpp        logging, status, MinHook helpers
//   virtual_clock.cpp  time-API detours and the locked step clock
//   take.cpp           take start/stop, per-Present state machine, hotkeys, stall monitor, flcore.h interface
//   encoder.cpp        JPEG encoder worker, durable commit, take verification, take_info.txt / make_video.bat
//   pixel_format.cpp   pixel conversion to BGR24
//   capture_dxgi.cpp   Direct3D 10/11/12 capture        capture_d3d9.cpp  Direct3D 9 capture
//   capture_gl.cpp     OpenGL capture                   vk_layer.cpp      Vulkan implicit layer
#include "capture.h"
#include "encoder.h"
#include "runtime.h"
#include "take.h"
#include "virtual_clock.h"

// ============================================================ shared memory
static void OpenShared() {
    wchar_t name[64]; swprintf_s(name, FL_SHARED_FMT, GetCurrentProcessId());
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FLShared), name);
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    if (!map) return;
    g_sh = (FLShared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FLShared));
    CloseHandle(map);
    if (g_sh && (!existed || g_sh->magic != FL_MAGIC)) {
        ZeroMemory(g_sh, sizeof(FLShared)); g_sh->magic = FL_MAGIC; g_sh->fpsNum = 24; g_sh->fpsDen = 1;
    }
}
// Child-process guard: the launcher (Attach, or 'Launch game' while the game is still suspended) always creates
// Local\FrameLock_<pid> BEFORE the DLL can run in that process. If the mapping does not exist, the DLL was loaded by the
// Vulkan loader into a process FrameLock did not start, typically a child of the launched game that inherited
// FRAMELOCK_VK_CAPTURE=1 (crash reporter, shader compiler, the real game behind a launcher stub). Such a process must not
// get clock hooks, hotkeys or a take: it stays dormant (the layer passes everything through because g_sh is null) and
// initialises only if FrameLock later attaches to that PID. This also makes Vulkan games behind launcher stubs
// capturable: start the stub with 'Launch game', then Attach to the real game process.
static bool SharedExists() {
    wchar_t name[64]; swprintf_s(name, FL_SHARED_FMT, GetCurrentProcessId());
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!h) return false;
    CloseHandle(h);
    return true;
}

// ============================================================ module-load notifications
// Late-loaded modules may import QueryPerformanceCounter directly; their IATs must be redirected to the locked-clock
// detour. Instead of rescanning every module once per second, rescan only after the loader reports a new DLL
// (LdrRegisterDllNotification, ntdll, Vista+). Polling stays as the fallback if registration fails.
typedef VOID(CALLBACK* FlDllNotification_t)(ULONG reason, const void* data, PVOID context);
typedef LONG(NTAPI* LdrRegisterDllNotification_t)(ULONG flags, FlDllNotification_t fn, PVOID context, PVOID* cookie);
static std::atomic<bool> g_modulesChanged{ true };
static VOID CALLBACK OnDllNotification(ULONG reason, const void*, PVOID) {
    if (reason == 1 /* LDR_DLL_NOTIFICATION_REASON_LOADED */) g_modulesChanged.store(true, std::memory_order_release);
}
static bool RegisterModuleNotifications() {
    auto reg = (LdrRegisterDllNotification_t)Proc(L"ntdll.dll", "LdrRegisterDllNotification");
    PVOID cookie = nullptr;
    return reg && reg(0, OnDllNotification, nullptr, &cookie) >= 0;   // never unregistered: the DLL is never unloaded
}

// ============================================================ init
static DWORD WINAPI InitThread(LPVOID) {
    t_internal = true;
    LogInit();
    if (!SharedExists()) {
        Log(L"No FrameLock session for PID %lu (e.g. child process that inherited FRAMELOCK_VK_CAPTURE): dormant, pass-through until FrameLock attaches", GetCurrentProcessId());
        while (!SharedExists()) Sleep(500);
        Log(L"FrameLock session appeared for this process: initialising");
    }
    OpenShared();
    if (!g_sh) { Log(L"Shared memory failed"); return 0; }
    Log(L"FrameLock %s hook initialising in PID %lu (%s build)", FRAMELOCK_VERSION_W, GetCurrentProcessId(),
        sizeof(void*) == 8 ? L"x64" : L"x86");
    LoadTestFaultInjection();
    InitLut();
    if (!StartEncoderWorker()) SetStatus(L"ERROR: encoder worker could not start; recording is disabled.");
    if (MH_Initialize() != MH_OK) { SetStatus(L"ERROR: MinHook init failed"); return 0; }
    InstallTimeHooks();
    ReportTimebases();
    if (!StartControlThread()) Log(L"WARNING: control thread could not start (hotkeys and stall monitor unavailable)");
    InterlockedExchange(&g_sh->hooksReady, 1);
    if (g_timebaseReady.load(std::memory_order_acquire) && EncoderAvailable())
        SetStatus(L"Hooks active. Strict locked capture available; press F9 to record or F10 for a 120-frame self-test.");
    else
        SetStatus(L"Hooks active for capture, but strict locked mode is unavailable (QPC hook or encoder worker failed); use real-time mode only.");

    const bool notifications = RegisterModuleNotifications();
    if (!notifications) Log(L"LdrRegisterDllNotification unavailable: polling all modules for late QPC imports");
    bool dxgi = false, d9 = false, gl = false; int tDxgi = 0, tD9 = 0, tGl = 0;
    for (;;) {   // graphics DLLs may be loaded later: keep scanning
        if (!dxgi && tDxgi < 5 && GetModuleHandleW(L"dxgi.dll")) { dxgi = HookDXGI(); tDxgi++; }
        if (!d9 && tD9 < 5 && GetModuleHandleW(L"d3d9.dll")) { d9 = HookD3D9(); tD9++; }
        if (!gl && tGl < 5 && GetModuleHandleW(L"opengl32.dll")) { gl = HookGL(); tGl++; }
        if (!notifications || g_modulesChanged.exchange(false, std::memory_order_acq_rel)) {
            const size_t lateQpcImports = PatchQpcIATs();
            if (lateQpcImports) Log(L"QPC IAT patch: %zu late-loaded import entries redirected to the locked-clock detour", lateQpcImports);
        }
        if (GetModuleHandleW(L"vulkan-1.dll") && !FL_VkLayerActive() && !ApiDetected() && !g_rec)
            SetApiHint(L"Vulkan loaded, FrameLock Vulkan layer NOT active: Vulkan capture needs the game started with 'Launch game .exe and attach' (ignore if the game renders with D3D/OpenGL)");
        Sleep(1000);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hMod = h;
        DisableThreadLibraryCalls(h);
        HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
