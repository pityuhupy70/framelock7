// FrameLock launcher - hook DLL injection.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "injector.h"
#include <tlhelp32.h>
#include <cwchar>

// True when `dllPath` is loaded in `pid`. Used to confirm the remote LoadLibraryW result: a remote thread's exit code
// holds only the low 32 bits of the 64-bit HMODULE, which can legitimately be zero.
static bool RemoteModuleLoaded(DWORD pid, const wchar_t* dllPath) {
    for (int attempt = 0; attempt < 5; ++attempt) {   // snapshots can fail transiently (ERROR_BAD_LENGTH)
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_BAD_LENGTH) return false;
            Sleep(20);
            continue;
        }
        MODULEENTRY32W me = { sizeof(me) };
        bool found = false;
        for (BOOL ok = Module32FirstW(snap, &me); ok && !found; ok = Module32NextW(snap, &me))
            found = _wcsicmp(me.szExePath, dllPath) == 0;
        CloseHandle(snap);
        return found;
    }
    return false;
}

bool InjectHookDll(DWORD pid, const wchar_t* dllName, HANDLE& outProcess, std::wstring& err) {
    outProcess = nullptr;
    wchar_t dll[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, dll, MAX_PATH);
    if (!n || n >= MAX_PATH) { err = L"Cannot resolve the launcher path (GetModuleFileNameW failed)."; return false; }
    wchar_t* slash = wcsrchr(dll, L'\\');
    if (!slash) { err = L"Cannot resolve the launcher folder."; return false; }
    *(slash + 1) = 0;
    if (wcscat_s(dll, dllName) != 0 || GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        err = L"Hook DLL not found next to the launcher."; return false;
    }
    HANDLE p = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
        PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, FALSE, pid);
    if (!p) { err = L"Cannot open the game process. Run FrameLock with sufficient permissions."; return false; }
    BOOL tw = FALSE, sw = FALSE;
    if (!IsWow64Process(p, &tw) || !IsWow64Process(GetCurrentProcess(), &sw)) {
        CloseHandle(p); err = L"Cannot determine process architecture."; return false;
    }
    if (tw != sw) { CloseHandle(p); err = sw ? L"This game is 64-bit: use FrameLock64.exe." : L"This game is 32-bit: use FrameLock32.exe."; return false; }
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    auto ll = kernel ? (LPTHREAD_START_ROUTINE)GetProcAddress(kernel, "LoadLibraryW") : nullptr;
    if (!ll) { CloseHandle(p); err = L"LoadLibraryW was not found in kernel32.dll."; return false; }
    size_t bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) { CloseHandle(p); err = L"Allocating memory in the game process failed."; return false; }
    SIZE_T written = 0;
    if (!WriteProcessMemory(p, mem, dll, bytes, &written) || written != bytes) {
        VirtualFreeEx(p, mem, 0, MEM_RELEASE); CloseHandle(p);
        err = L"Writing the DLL path into the game process failed."; return false;
    }
    HANDLE t = CreateRemoteThread(p, nullptr, 0, ll, mem, 0, nullptr);
    if (!t) {
        VirtualFreeEx(p, mem, 0, MEM_RELEASE); CloseHandle(p);
        err = L"CreateRemoteThread failed (anti-cheat or protected process?)."; return false;
    }
    // The remote thread may still be reading `mem` until LoadLibraryW returns. Never time out and free it early.
    DWORD wait = WaitForSingleObject(t, INFINITE);
    DWORD code = 0;
    BOOL gotCode = wait == WAIT_OBJECT_0 && GetExitCodeThread(t, &code);
    CloseHandle(t);
    if (wait != WAIT_OBJECT_0 || !gotCode) {
        // Keep the remote allocation alive on an abnormal wait failure to avoid a use-after-free in LoadLibraryW.
        CloseHandle(p); err = L"Waiting for the remote loader thread failed."; return false;
    }
    VirtualFreeEx(p, mem, 0, MEM_RELEASE);
    if (!code && !RemoteModuleLoaded(pid, dll)) {
        CloseHandle(p); err = L"LoadLibraryW failed inside the game (possibly blocked by anti-cheat)."; return false;
    }
    outProcess = p;
    return true;
}
