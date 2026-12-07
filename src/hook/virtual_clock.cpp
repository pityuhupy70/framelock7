// FrameLock hook DLL - virtual clock.
//
// LOCKED mode: every hooked clock read during simulation step n returns exactly B(n) = n * freq * den / num (integer
// math, no drift). The timestamp moves to B(n+1) only after frame n has been read back, encoded, flushed and renamed
// to its final path. The AUTO policy releases a held boundary to B(n+1) (never beyond) when a thread is demonstrably
// polling the clock in a frame-limiter wait loop; STRICT never releases. The decision functions live in
// core/clock_math.h so the portable unit tests exercise the production logic.
#include "virtual_clock.h"
#include "runtime.h"

static BOOL WINAPI Hk_QPC(LARGE_INTEGER* p); // defined with the virtual-clock detours below

// Windows API-set exports sometimes consist only of a short tail-jump. MinHook cannot
// safely trampoline every such 2/5-byte stub (MH_ERROR_UNSUPPORTED_FUNCTION), but the
// stub is still covered when its jump chain reaches an entrypoint that FrameLock hooked.
static void* TailJmpTarget(void* entry) {
    if (!entry) return nullptr;
    uint8_t code[6]{};
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), entry, code, sizeof(code), &got) || got < 2)
        return nullptr;
    const uintptr_t at = reinterpret_cast<uintptr_t>(entry);
    if (code[0] == 0xE9 && got >= 5) {                 // jmp rel32
        int32_t rel = 0; memcpy(&rel, code + 1, sizeof(rel));
        return reinterpret_cast<void*>(at + 5 + static_cast<intptr_t>(rel));
    }
    if (code[0] == 0xEB) {                            // jmp rel8
        const int8_t rel = static_cast<int8_t>(code[1]);
        return reinterpret_cast<void*>(at + 2 + static_cast<intptr_t>(rel));
    }
    if (code[0] == 0xFF && code[1] == 0x25 && got >= 6) { // jmp [rip+disp32] on x64 / jmp [abs32] on x86
        void* target = nullptr;
#ifdef _WIN64
        int32_t disp = 0; memcpy(&disp, code + 2, sizeof(disp));
        const void* slot = reinterpret_cast<const void*>(at + 6 + static_cast<intptr_t>(disp));
#else
        uint32_t address = 0; memcpy(&address, code + 2, sizeof(address));
        const void* slot = reinterpret_cast<const void*>(static_cast<uintptr_t>(address));
#endif
        SIZE_T read = 0;
        if (ReadProcessMemory(GetCurrentProcess(), slot, &target, sizeof(target), &read) && read == sizeof(target))
            return target;
    }
    return nullptr;
}

static void* ResolveTailJumps(void* entry) {
    void* current = entry;
    for (unsigned hop = 0; current && hop < 8; ++hop) {
        void* next = TailJmpTarget(current);
        if (!next || next == current) break;
        current = next;
    }
    return current;
}

static bool QpcExportCovered(void* exportAddress, void* resolvedBeforeHook,
                             bool directlyHooked, bool rtlHooked, void* rtlAddress) {
    if (directlyHooked) return true;
    // Resolve the export chain BEFORE MinHook patches the destination. After patching,
    // the first bytes of RtlQueryPerformanceCounter are a detour jump and no longer
    // describe the original forwarding chain.
    return rtlHooked && exportAddress && rtlAddress &&
           (exportAddress == rtlAddress || resolvedBeforeHook == rtlAddress);
}

// Redirect resolved IAT slots that still point at the system QPC exports in loaded modules.
// This also works when a linker omitted OriginalFirstThunk. The FrameLock DLL is excluded:
// RealQPC must use MinHook trampolines,
// never call its own virtual-time detour recursively. The scan is repeated during the
// module-watch loop so late-loaded game/plugin DLLs are covered as well.
size_t PatchQpcIATs() {
    // Only replace imports that still point at the real system exports. Do not overwrite
    // another component's IAT detour: that can break overlays, profilers, or accessibility tools.
    void* systemQpc[] = {
        Proc(L"kernelbase.dll", "QueryPerformanceCounter"),
        Proc(L"kernel32.dll", "QueryPerformanceCounter")
    };
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    size_t patched = 0;
    MODULEENTRY32W module{}; module.dwSize = sizeof(module);
    if (Module32FirstW(snapshot, &module)) do {
        if (!module.modBaseAddr || module.hModule == g_hMod || module.modBaseSize < sizeof(IMAGE_DOS_HEADER))
            continue;
        HMODULE pinned = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(module.modBaseAddr), &pinned)) continue;
        struct ModulePin { HMODULE h; ~ModulePin() { if (h) FreeLibrary(h); } } pin{ pinned };
        uint8_t* base = reinterpret_cast<uint8_t*>(module.modBaseAddr);
        const size_t imageSize = module.modBaseSize;
        auto inImage = [&](uintptr_t rva, size_t bytes) {
            return rva <= imageSize && bytes <= imageSize - static_cast<size_t>(rva);
        };
        IMAGE_DOS_HEADER dos{};
        memcpy(&dos, base, sizeof(dos));
        if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
            !inImage(static_cast<uintptr_t>(dos.e_lfanew), sizeof(IMAGE_NT_HEADERS))) continue;
        IMAGE_NT_HEADERS* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos.e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.SizeOfImage > imageSize ||
            nt->OptionalHeader.SizeOfImage < sizeof(IMAGE_DOS_HEADER) ||
            nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) continue;
        const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || dir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) ||
            !inImage(dir.VirtualAddress, dir.Size)) continue;
        const size_t descCount = dir.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
        auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
        for (size_t di = 0; di < descCount && desc[di].Name; ++di) {
            if (!inImage(desc[di].Name, 1) || !desc[di].FirstThunk ||
                !inImage(desc[di].FirstThunk, sizeof(IMAGE_THUNK_DATA))) continue;
            // The loader has resolved ordinary FirstThunk slots even when a linker
            // omitted OriginalFirstThunk. Match the resolved address, not the import
            // name, so stripped import-name tables are covered without touching other APIs.
            auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc[di].FirstThunk);
            const size_t maxThunks = (imageSize - desc[di].FirstThunk) / sizeof(IMAGE_THUNK_DATA);
            for (size_t ti = 0; ti < maxThunks && slots[ti].u1.Function; ++ti) {
                void** slot = reinterpret_cast<void**>(&slots[ti].u1.Function);
                void* currentTarget = reinterpret_cast<void*>(static_cast<uintptr_t>(slots[ti].u1.Function));
                if (currentTarget == reinterpret_cast<void*>(Hk_QPC)) continue;
                bool isSystemTarget = false;
                for (void* qpcExport : systemQpc) {
                    if (qpcExport && currentTarget == qpcExport) { isSystemTarget = true; break; }
                }
                if (!isSystemTarget) continue;
                DWORD oldProtect = 0;
                if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) continue;
                InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(slot), reinterpret_cast<void*>(Hk_QPC));
                DWORD ignored = 0; VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
                ++patched;
            }
        }
    } while (Module32NextW(snapshot, &module));
    CloseHandle(snapshot);
    return patched;
}

// ============================================================ virtual clock
typedef BOOLEAN(NTAPI* RtlQPC_t)(PLARGE_INTEGER);
typedef BOOL(WINAPI* QPC_t)(LARGE_INTEGER*);
typedef void(WINAPI* QIT_t)(PULONGLONG);
typedef BOOL(WINAPI* QUIT_t)(PULONGLONG);
static RtlQPC_t o_RtlQPC = nullptr;
static QPC_t    o_QPC_kb = nullptr, o_QPC_k32 = nullptr;
static void*    g_rtlQpcEntry = nullptr;

int64_t  g_freq = 10000000;
static int64_t  g_qpc0 = 0;     // real QPC at init
static uint64_t g_tick0 = 0;    // GetTickCount64 at init
static uint32_t g_tgt0 = 0;     // timeGetTime at init
static int64_t  g_ft0 = 0;      // system FILETIME at init
static int64_t  g_it0 = 0;      // interrupt time (100 ns) at init
static int64_t  g_uit0 = 0;     // unbiased interrupt time (100 ns) at init
static bool     g_haveIt0 = false, g_haveUit0 = false;
int64_t  g_fpsNum = 24, g_fpsDen = 1;
std::atomic<bool> g_timebaseReady{ false };

static int64_t MulDiv64(int64_t a, int64_t b, int64_t c) { return (a / c) * b + ((a % c) * b) / c; }
int64_t RealQPC() {
    LARGE_INTEGER li;
    if (o_RtlQPC) o_RtlQPC(&li);
    else if (o_QPC_kb) o_QPC_kb(&li);
    else if (o_QPC_k32) o_QPC_k32(&li);
    else QueryPerformanceCounter(&li);
    return li.QuadPart;
}
double RealMs(int64_t ticks) { return ticks * 1000.0 / (double)g_freq; }
// exact tick position of step n: n * freq * den / num (integer math, no drift)
static int64_t FrameTicks(int64_t n) {
    int64_t ticks = 0;
    if (!flclock::FrameTicks(n, g_freq, g_fpsNum, g_fpsDen, ticks)) return -1;
    return ticks;
}

// LOCKED clock: every clock read during simulation step n returns exactly B(n).
// The timestamp changes to B(n+1) only after the current image has been GPU-read back, encoded,
// flushed, and atomically renamed into its final frame_NNNNNN.jpg path.
// review7: Review6 removed every release path. That made ANY game whose frame limiter waits on
// its own clock (busy-wait or Sleep loop before Present) deadlock inside the first step, because
// the limiter waits for a time the frozen clock never reaches. The AUTO policy restores liveness
// without breaking the frame schedule: when a thread is demonstrably polling the clock in a wait
// loop, FrameLock is not busy, and the adaptive hold (20 ms .. 1 s, from measured game work time)
// has expired, reads return the NEXT boundary B(n+1) - never a value beyond it. The next step
// starts at exactly B(n+1), so the per-frame schedule stays exact. STRICT never releases.
static SRWLOCK              g_clk = SRWLOCK_INIT;
static flclock::StepState           g_cs = {};
std::atomic<bool>    g_lock{ false };
static std::atomic<int64_t> g_offset{ 0 };          // virtual - real while not locked
static int64_t              g_recBase = 0;
std::atomic<int64_t> g_stepIdx{ 0 };
std::atomic<bool>    g_clockReleased{ false };
std::atomic<bool>    g_targetBusy{ false };    // target render thread is inside FrameLock's Present transaction
std::atomic<int>     g_policy{ (int)flclock::Policy::Auto };
std::atomic<int64_t> g_holdTicks{ 0 };
std::atomic<int64_t> g_boundaryReleases{ 0 };
std::atomic<int64_t> g_suspectReleases{ 0 };   // releases after which the game kept working before Present
std::atomic<int64_t> g_lastWaitStart{ 0 };     // waitStartReal of the thread that triggered the last release
static thread_local flclock::ThreadWaitObs t_obs;
thread_local bool    t_internal = false;       // FrameLock's own threads never contribute wait evidence

static int64_t ClockEval(const flclock::StepState& c, int64_t real) {
    return flclock::Evaluate(c, real);
}
static void LogBoundaryRelease(int64_t step, int64_t heldTicks, uint32_t reads, uint32_t waits);
// AUTO policy: release the held boundary of `step` to B(step+1). Re-validated under the
// exclusive lock; returns the value the caller must report.
static int64_t ReleaseBoundary(int64_t step, const flclock::ThreadWaitObs& obs) {
    AcquireSRWLockExclusive(&g_clk);
    const int64_t real = RealQPC();
    bool did = false; int64_t held = 0;
    if (g_lock.load(std::memory_order_relaxed) && g_stepIdx.load(std::memory_order_relaxed) == step &&
        flclock::ShouldReleaseBoundary((flclock::Policy)g_policy.load(std::memory_order_relaxed),
            g_holdTicks.load(std::memory_order_relaxed), g_cs, step, real,
            g_targetBusy.load(std::memory_order_acquire), obs)) {
        g_cs.boundaryReleased = true;
        g_cs.boundaryReleaseAt = real;
        held = real - g_cs.anchor;
        g_lastWaitStart.store(obs.waitStartReal ? obs.waitStartReal : real, std::memory_order_relaxed);
        did = true;
    }
    const int64_t value = g_lock.load(std::memory_order_relaxed) ? ClockEval(g_cs, real)
                                                                 : real + g_offset.load(std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_clk);
    if (did) {                                    // never log/allocate while holding g_clk exclusively
        g_boundaryReleases.fetch_add(1, std::memory_order_relaxed);
        LogBoundaryRelease(step, held, obs.reads, obs.waits);
    }
    return value;
}
static int64_t VirtQPC() {
    // Keep the shared lock through the real-QPC read and evaluation. This linearizes
    // QPC calls with ClockAdvance/ClockStop so a delayed reader cannot return an old
    // step timestamp after another thread has observed the next step.
    AcquireSRWLockShared(&g_clk);
    const int64_t real = RealQPC();
    if (!g_lock.load(std::memory_order_relaxed)) {
        const int64_t v = real + g_offset.load(std::memory_order_relaxed);
        ReleaseSRWLockShared(&g_clk);
        return v;
    }
    const int64_t value = ClockEval(g_cs, real);
    bool wantRelease = false; int64_t step = 0;
    if (!t_internal) {
        step = g_stepIdx.load(std::memory_order_relaxed);
        flclock::ObserveRead(t_obs, step, real);
        wantRelease = flclock::ShouldReleaseBoundary((flclock::Policy)g_policy.load(std::memory_order_relaxed),
            g_holdTicks.load(std::memory_order_relaxed), g_cs, step, real,
            g_targetBusy.load(std::memory_order_acquire), t_obs);
    }
    ReleaseSRWLockShared(&g_clk);
    if (wantRelease) return ReleaseBoundary(step, t_obs);
    return value;
}
// Sleep / yield evidence for the AUTO wait detector (see clock_math.h). Called from the
// NtDelayExecution / NtYieldExecution detours; it never changes the wait itself.
static void NoteClockWait() {
    if (t_internal || !g_lock.load(std::memory_order_relaxed)) return;
    flclock::ObserveWait(t_obs, g_stepIdx.load(std::memory_order_relaxed), RealQPC());
}
static int64_t VirtDelta(int64_t unitsPerSec) {
    int64_t d = VirtQPC() - g_qpc0;
    return d >= 0 ? MulDiv64(d, unitsPerSec, g_freq) : -MulDiv64(-d, unitsPerSec, g_freq);
}
static bool SetStep(int64_t n, int64_t real) {   // caller holds g_clk exclusively
    if (n < 0 || n == (std::numeric_limits<int64_t>::max)()) return false;
    const int64_t f0 = FrameTicks(n);
    const int64_t f1 = FrameTicks(n + 1);
    if (f0 < 0 || f1 < 0 || f1 < f0 ||
        g_recBase > (std::numeric_limits<int64_t>::max)() - f1)
        return false;
    g_cs.base = g_recBase + f0;
    g_cs.step = f1 - f0;
    g_cs.anchor = real;
    g_cs.released = false;
    g_cs.releaseAt = 0;
    g_cs.boundaryReleased = false;
    g_cs.boundaryReleaseAt = 0;
    g_stepIdx.store(n, std::memory_order_relaxed);
    g_clockReleased.store(false, std::memory_order_release);
    return true;
}
// Step 0 begins when the Present that started the take returns.
bool ClockStart() {
    AcquireSRWLockExclusive(&g_clk);
    const int64_t real = RealQPC();
    const int64_t offset = g_offset.load(std::memory_order_relaxed);
    if ((offset > 0 && real > (std::numeric_limits<int64_t>::max)() - offset) ||
        (offset < 0 && real < (std::numeric_limits<int64_t>::min)() - offset)) {
        ReleaseSRWLockExclusive(&g_clk);
        return false;
    }
    g_recBase = real + offset;
    const bool ok = SetStep(0, real);
    if (ok) g_lock.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_clk);
    if (ok) Log(L"CLOCK: strict lock started at step 0 (each step has one immutable QPC value; frequency %lld)", (long long)g_freq);
    return ok;
}
// Called only after the previous frame has been completely saved to its final path.
bool ClockAdvance() {
    AcquireSRWLockExclusive(&g_clk);
    const int64_t current = g_stepIdx.load(std::memory_order_relaxed);
    if (current == (std::numeric_limits<int64_t>::max)()) {
        ReleaseSRWLockExclusive(&g_clk);
        return false;
    }
    const int64_t next = current + 1;
    const bool ok = SetStep(next, RealQPC());
    ReleaseSRWLockExclusive(&g_clk);
    return ok;
}
// Explicit user stop: the unrecorded in-flight step is discarded and time is released
// so a game blocked on a time-based wait can return to Present and stop cleanly.
void ClockRelease() {
    bool did = false;
    AcquireSRWLockExclusive(&g_clk);
    if (g_lock.load(std::memory_order_relaxed) && !g_cs.released) {
        g_cs.released = true;
        g_cs.releaseAt = RealQPC();
        g_clockReleased.store(true, std::memory_order_release);
        did = true;
    }
    ReleaseSRWLockExclusive(&g_clk);
    // review7: Log() performs file I/O. Never do that while holding g_clk exclusively: anything in
    // that path reading a hooked clock on this thread would deadlock on the SRW lock.
    if (did) Log(L"CLOCK: released on user stop during step %lld (no frame from this step will be saved)", (long long)g_stepIdx.load());
}
void ClockStop() {
    AcquireSRWLockExclusive(&g_clk);
    if (g_lock.load(std::memory_order_relaxed)) {
        const int64_t real = RealQPC();
        const int64_t v = ClockEval(g_cs, real);
        g_offset.store(v - real, std::memory_order_relaxed);
        g_lock.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_clk);
    Log(L"CLOCK: unlocked after %lld completed steps", (long long)g_stepIdx.load());
}

// ---- time detours (none of them call the original except for real QPC reads)
static BOOLEAN NTAPI Hk_RtlQPC(PLARGE_INTEGER p) { if (!p) return FALSE; p->QuadPart = VirtQPC(); return TRUE; }
static BOOL WINAPI Hk_QPC(LARGE_INTEGER* p) { if (!p) return FALSE; p->QuadPart = VirtQPC(); return TRUE; }
static DWORD WINAPI Hk_GetTickCount() { return (DWORD)(g_tick0 + VirtDelta(1000)); }
static ULONGLONG WINAPI Hk_GetTickCount64() { return (ULONGLONG)(g_tick0 + VirtDelta(1000)); }
static DWORD WINAPI Hk_timeGetTime() { return (DWORD)(g_tgt0 + VirtDelta(1000)); }
static void WINAPI Hk_GetSysTimeFT(LPFILETIME ft) {
    if (!ft) return;
    ULARGE_INTEGER u; u.QuadPart = (ULONGLONG)(g_ft0 + VirtDelta(10000000));
    ft->dwLowDateTime = u.LowPart; ft->dwHighDateTime = u.HighPart;
}
static void WINAPI Hk_QIT(PULONGLONG p) { if (p) *p = (ULONGLONG)(g_it0 + VirtDelta(10000000)); }
static void WINAPI Hk_QUITPrecise(PULONGLONG p) { if (p) *p = (ULONGLONG)(g_uit0 + VirtDelta(10000000)); }
// review7: wait-loop evidence. These detours only observe; durations are passed through unchanged.
typedef LONG(NTAPI* NtDelayExecution_t)(BOOLEAN, PLARGE_INTEGER);
typedef LONG(NTAPI* NtYieldExecution_t)();
static NtDelayExecution_t o_NtDelayExecution = nullptr;
static NtYieldExecution_t o_NtYieldExecution = nullptr;
static LONG NTAPI Hk_NtDelayExecution(BOOLEAN alertable, PLARGE_INTEGER interval) {
    NoteClockWait();
    return o_NtDelayExecution(alertable, interval);
}
static LONG NTAPI Hk_NtYieldExecution() {
    NoteClockWait();
    return o_NtYieldExecution();
}
static BOOL WINAPI Hk_QUIT(PULONGLONG p) {
    if (!p) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *p = (ULONGLONG)(g_uit0 + VirtDelta(10000000)); return TRUE;
}

void InstallTimeHooks() {
    LARGE_INTEGER f{};
    if (!QueryPerformanceFrequency(&f) || f.QuadPart <= 0) {
        SetStatus(L"ERROR: QueryPerformanceFrequency failed; frame-locked recording is unavailable.");
        return;
    }
    g_freq = f.QuadPart;
    g_qpc0 = RealQPC();
    if (g_qpc0 <= 0) {
        SetStatus(L"ERROR: QueryPerformanceCounter baseline failed; frame-locked recording is unavailable.");
        return;
    }
    g_timebaseReady.store(false, std::memory_order_release);
    LoadLibraryW(L"winmm.dll");
    // capture baselines with the ORIGINAL functions before hooking
    g_tick0 = GetTickCount64();
    typedef DWORD(WINAPI* tgt_t)();
    if (auto p = (tgt_t)Proc(L"winmm.dll", "timeGetTime")) g_tgt0 = p();
    typedef void(WINAPI* ft_t)(LPFILETIME);
    FILETIME ft;
    if (auto p = (ft_t)Proc(L"kernel32.dll", "GetSystemTimePreciseAsFileTime")) p(&ft); else GetSystemTimeAsFileTime(&ft);
    g_ft0 = (int64_t)(((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
    ULONGLONG t = 0;
    if (auto p = (QIT_t)Proc(L"kernelbase.dll", "QueryInterruptTime")) {
        p(&t); g_it0 = (int64_t)t; g_haveIt0 = true;
    }
    if (auto p = (QUIT_t)Proc(L"kernelbase.dll", "QueryUnbiasedInterruptTime")) {
        if (p(&t)) { g_uit0 = (int64_t)t; g_haveUit0 = true; }
    } else if (auto p2 = (QUIT_t)Proc(L"kernel32.dll", "QueryUnbiasedInterruptTime")) {
        if (p2(&t)) { g_uit0 = (int64_t)t; g_haveUit0 = true; }
    }

    g_rtlQpcEntry = Proc(L"ntdll.dll", "RtlQueryPerformanceCounter");
    void* baseQpcEntry = Proc(L"kernelbase.dll", "QueryPerformanceCounter");
    void* kernelQpcEntry = Proc(L"kernel32.dll", "QueryPerformanceCounter");
    // Cache original export forwarding before any inline hook changes the first bytes.
    void* baseQpcTerminal = ResolveTailJumps(baseQpcEntry);
    void* kernelQpcTerminal = ResolveTailJumps(kernelQpcEntry);
    const bool baseAliasesRtl = baseQpcEntry && g_rtlQpcEntry &&
        (baseQpcEntry == g_rtlQpcEntry || baseQpcTerminal == g_rtlQpcEntry);
    const bool kernelAliasesRtl = kernelQpcEntry && g_rtlQpcEntry &&
        (kernelQpcEntry == g_rtlQpcEntry || kernelQpcTerminal == g_rtlQpcEntry);
    const bool hRtlQpc = Hook(g_rtlQpcEntry, (void*)Hk_RtlQPC, (void**)&o_RtlQPC, "RtlQueryPerformanceCounter");
    // A public export that is only a tail-jump to RtlQPC is already covered by the Rtl
    // detour. Do not ask MinHook to install a second, ABI-different detour at the same
    // underlying address (MH_ERROR_ENABLED / status 5 means already enabled).
    const bool hBaseQpc = baseAliasesRtl ? hRtlQpc :
        Hook(baseQpcEntry, (void*)Hk_QPC, (void**)&o_QPC_kb, "kernelbase!QueryPerformanceCounter");
    const bool hKernelQpc = kernelAliasesRtl ? hRtlQpc :
        Hook(kernelQpcEntry, (void*)Hk_QPC, (void**)&o_QPC_k32, "kernel32!QueryPerformanceCounter");
    const bool baseCovered = QpcExportCovered(baseQpcEntry, baseQpcTerminal, hBaseQpc,
                                               hRtlQpc, g_rtlQpcEntry);
    const bool kernelCovered = QpcExportCovered(kernelQpcEntry, kernelQpcTerminal, hKernelQpc,
                                                 hRtlQpc, g_rtlQpcEntry);
    const bool qpcReady = hRtlQpc && baseCovered && kernelCovered;
    const size_t patched = PatchQpcIATs();
    if (patched) Log(L"QPC IAT patch: %zu QueryPerformanceCounter import entries redirected to the locked-clock detour", patched);
    g_timebaseReady.store(qpcReady, std::memory_order_release);
    if (!qpcReady) {
        wchar_t m[500];
        swprintf_s(m, L"ERROR: strict LOCKED mode unavailable: QPC coverage incomplete (ntdll=%d kernelbase=%d kernel32=%d; tail-jump coverage kernelbase=%d kernel32=%d).",
            (int)hRtlQpc, (int)hBaseQpc, (int)hKernelQpc, (int)baseCovered, (int)kernelCovered);
        SetStatus(m);
    } else {
        Log(L"Strict clock hook readiness: ntdll=1 kernelbase=%d kernel32=%d (both public QPC exports are directly hooked or verified to tail-jump into hooked ntdll RtlQPC)",
            (int)hBaseQpc, (int)hKernelQpc);
    }
    const wchar_t* mods[] = { L"kernelbase.dll", L"kernel32.dll" };
    for (auto m : mods) {
        Hook(Proc(m, "GetTickCount"), (void*)Hk_GetTickCount, nullptr, "GetTickCount");
        Hook(Proc(m, "GetTickCount64"), (void*)Hk_GetTickCount64, nullptr, "GetTickCount64");
        Hook(Proc(m, "GetSystemTimeAsFileTime"), (void*)Hk_GetSysTimeFT, nullptr, "GetSystemTimeAsFileTime");
        Hook(Proc(m, "GetSystemTimePreciseAsFileTime"), (void*)Hk_GetSysTimeFT, nullptr, "GetSystemTimePreciseAsFileTime");
        if (g_haveUit0) Hook(Proc(m, "QueryUnbiasedInterruptTime"), (void*)Hk_QUIT, nullptr, "QueryUnbiasedInterruptTime");
    }
    // Do not install a virtual-time detour unless its baseline was successfully sampled.
    if (g_haveIt0) {
        Hook(Proc(L"kernelbase.dll", "QueryInterruptTime"), (void*)Hk_QIT, nullptr, "QueryInterruptTime");
        Hook(Proc(L"kernelbase.dll", "QueryInterruptTimePrecise"), (void*)Hk_QIT, nullptr, "QueryInterruptTimePrecise");
    }
    if (g_haveUit0) Hook(Proc(L"kernelbase.dll", "QueryUnbiasedInterruptTimePrecise"), (void*)Hk_QUITPrecise, nullptr, "QueryUnbiasedInterruptTimePrecise");
    Hook(Proc(L"winmm.dll", "timeGetTime"), (void*)Hk_timeGetTime, nullptr, "winmm!timeGetTime");
    Hook(Proc(L"winmmbase.dll", "timeGetTime"), (void*)Hk_timeGetTime, nullptr, "winmmbase!timeGetTime");
    // Sleep/SleepEx/std::this_thread::sleep_for/SwitchToThread all end in these two ntdll entrypoints.
    // Failure is not fatal: pure busy-wait limiters are still detected from the read count alone.
    const bool hDelay = Hook(Proc(L"ntdll.dll", "NtDelayExecution"), (void*)Hk_NtDelayExecution, (void**)&o_NtDelayExecution, "NtDelayExecution");
    const bool hYield = Hook(Proc(L"ntdll.dll", "NtYieldExecution"), (void*)Hk_NtYieldExecution, (void**)&o_NtYieldExecution, "NtYieldExecution");
    if (!hDelay || !hYield)
        Log(L"WARNING: Sleep/yield observation incomplete (NtDelayExecution=%d NtYieldExecution=%d); AUTO clock policy will detect Sleep-based frame limiters only after %u clock reads",
            (int)hDelay, (int)hYield, (unsigned)flclock::kSpinReadsForRelease);
}

// Consistent copy of the step state, taken under the clock lock.
flclock::StepState ClockSnapshot(int64_t* stepIdx) {
    AcquireSRWLockShared(&g_clk);
    const flclock::StepState c = g_cs;
    if (stepIdx) *stepIdx = g_stepIdx.load(std::memory_order_relaxed);
    ReleaseSRWLockShared(&g_clk);
    return c;
}

// Every AUTO release is logged (first 20 in detail, then every 500th) and counted in take_info.txt.
static void LogBoundaryRelease(int64_t step, int64_t heldTicks, uint32_t reads, uint32_t waits) {
    // Every release is logged (first 20 in detail, then every 500th) and counted in take_info.txt.
    const int64_t n = g_boundaryReleases.load(std::memory_order_relaxed);
    if (g_sh) InterlockedExchange64(&g_sh->boundaryReleases, n);
    if (n <= 20 || n % 500 == 0)
        Log(L"CLOCK(auto): step %lld held %.1f ms while a thread polled the clock (%u reads, %u sleep/yield calls); "
            L"reads now return the next boundary B(n+1) exactly - never beyond it [release #%lld]",
            (long long)step, RealMs(heldTicks), reads, waits, (long long)n);
}

// ============================================================ timebase diagnostics (read-only)
// User mode cannot trap rdtsc/rdtscp: they only fault when CR4.TSD is set, which is kernel-controlled and not set
// by Windows, so a VEH never sees them. The only options would be patching the game's code or a hypervisor -
// both out of scope. What we CAN do honestly is report evidence: count rdtsc (0F 31) / rdtscp (0F 01 F9) byte
// patterns in the executable's code sections and compare with the count expected from random bytes. This is a
// heuristic for the log only; it changes nothing.
void ReportTimebases() {
    const uint8_t* base = (const uint8_t*)GetModuleHandleW(nullptr); if (!base) return;
    auto dos = (const IMAGE_DOS_HEADER*)base; if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew); if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    size_t c31 = 0, cF9 = 0, scanned = 0;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint8_t* p = base + sec->VirtualAddress; size_t n = sec->Misc.VirtualSize, off = 0;
        while (off < n) {
            MEMORY_BASIC_INFORMATION mbi; if (!VirtualQuery(p + off, &mbi, sizeof(mbi))) break;
            size_t end = (size_t)((const uint8_t*)mbi.BaseAddress + mbi.RegionSize - p); if (end > n) end = n;
            if (end <= off) break;
            DWORD pr = mbi.Protect & 0xFF;
            bool rd = mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) &&
                (pr == PAGE_EXECUTE_READ || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY || pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_WRITECOPY);
            if (rd) {
                for (size_t k = off; k + 1 < end; k++) if (p[k] == 0x0F) {
                    if (p[k + 1] == 0x31) c31++;
                    else if (p[k + 1] == 0x01 && k + 2 < end && p[k + 2] == 0xF9) cF9++;
                }
                scanned += end - off;
            }
            off = end;
        }
    }
    double expect = scanned / 65536.0;
    Log(L"Timebase scan (heuristic): %zu bytes of exe code, rdtsc patterns %zu (random-byte expectation ~%.0f), rdtscp patterns %zu. "
        L"rdtsc/rdtscp, audio/GPU clocks and KUSER_SHARED_DATA reads cannot be virtualized from user mode; if counts are well above the expectation and "
        L"locked takes play back at the wrong speed, the engine probably times itself with the TSC.", scanned, c31, expect, cF9);
}
