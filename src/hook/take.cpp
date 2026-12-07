// FrameLock hook DLL - take controller.
//
// Owns the per-Present state machine shared by every capture back-end (FrameStepPre / FrameStepPost), take start and
// stop, the flcore.h interface, and the control thread (hotkeys and stall monitor).
#include "take.h"
#include "encoder.h"
#include "runtime.h"
#include "virtual_clock.h"

// ============================================================ take state + failure reporting
// One gate protects the whole intercepted Present cycle, not just the capture callback.
// It also synchronizes with ControlThread's stop/release decision.
static flpresent::SequenceGate g_stepMx;
static thread_local flpresent::SequenceGate::Guard t_presentGuard;
std::atomic<bool> g_rec{ false };                 // a take is active
static bool              g_lockMode = true;        // take mode (locked vs realtime)
static void*             g_target = nullptr;       // swapchain/device/window being recorded
static int64_t           g_nextIdx = 0;            // next frame index to capture (== frames queued)
static int64_t           g_testTarget = 0;
static int64_t           g_takeStartReal = 0;
static std::atomic<int>  g_takeId{ 0 };
std::atomic<int>  g_failedTake{ -1 };              // take that hit an async (post-queue) failure
static std::atomic<bool> g_asyncFail{ false };
static std::wstring      g_takeDir;
static thread_local bool t_inPresent = false;
static thread_local bool t_ownsBusy = false;   // review5: only the thread that set g_targetBusy may clear it

void ReportAsyncFailure(int takeId, int64_t idx, const wchar_t* stage, HRESULT hr) {
    g_failedTake = takeId;
    if (g_sh) InterlockedExchange(&g_sh->lastHr, (LONG)hr);
    wchar_t m[512];
    wchar_t kept[80];
    if (idx > 0) swprintf_s(kept, L"frames 0..%lld are complete and contiguous", (long long)idx - 1);
    else wcscpy_s(kept, L"no frame was saved");
    swprintf_s(m, L"ERROR: frame_%06lld failed at stage '%s' (HRESULT 0x%08X). Recording stopped; %s.",
        (long long)idx, stage ? stage : L"unknown", (unsigned)hr, kept);
    SetStatus(m);
    g_asyncFail = true;
}

// ============================================================ take control (runs inside Present hooks)
static int64_t           g_preroll = 0;            // warm-up steps before frame 0 (locked mode)
static int               g_otherPresents = 0;      // presents of other objects since the target last presented
// (g_targetBusy is declared with the virtual clock: the AUTO hold-release logic must see it.)
static flclock::HoldTuner g_tuner;               // touched only inside the Present transaction / at take start

static bool StartTakeImpl(void* obj) {
    const bool lockedRequested = g_sh->mode != FL_MODE_REALTIME;
    if (lockedRequested && !g_timebaseReady.load(std::memory_order_acquire)) {
        SetStatus(L"ERROR: strict frame locking is unavailable because a reliable QPC baseline could not be established.");
        InterlockedExchange(&g_sh->wantRecord, 0); return false;
    }
    if (!EncoderAvailable()) {
        SetStatus(L"ERROR: encoder worker is unavailable; recording cannot start.");
        InterlockedExchange(&g_sh->wantRecord, 0); return false;
    }
    LONG n = g_sh->fpsNum, d = g_sh->fpsDen;
    int64_t firstBoundary = -1;
    const double requestedRate = (d > 0) ? (double)n / (double)d : 0.0;
    if (n <= 0 || d <= 0 || !std::isfinite(requestedRate) || requestedRate < 1.0 || requestedRate > 1000.0 ||
        !flclock::FrameTicks(1, g_freq, n, d, firstBoundary) || firstBoundary <= 0) {
        SetStatus(L"ERROR: invalid FPS rational in shared settings; recording was not started (no fallback FPS is substituted).");
        InterlockedExchange(&g_sh->wantRecord, 0); return false;
    }
    wchar_t base[MAX_PATH] = {};
    wcsncpy_s(base, g_sh->outDir, _TRUNCATE);
    if (!base[0]) {
        const DWORD profileLen = GetEnvironmentVariableW(L"USERPROFILE", base, MAX_PATH);
        if (profileLen > 0 && profileLen < MAX_PATH) {
            const size_t suffixLen = wcslen(L"\\Videos\\FrameLock");
            const size_t baseLen = wcslen(base);
            if (baseLen + suffixLen >= MAX_PATH) base[0] = 0;
            else memcpy(base + baseLen, L"\\Videos\\FrameLock", (suffixLen + 1) * sizeof(wchar_t));
        } else {
            base[0] = 0;
            const DWORD tempLen = GetTempPathW(MAX_PATH, base);
            const size_t suffixLen = wcslen(L"FrameLock");
            const size_t baseLen = base[0] ? wcslen(base) : MAX_PATH;
            if (tempLen == 0 || tempLen >= MAX_PATH || baseLen + suffixLen >= MAX_PATH) base[0] = 0;
            else memcpy(base + baseLen, L"FrameLock", (suffixLen + 1) * sizeof(wchar_t));
        }
        if (!base[0]) {
            SetStatus(L"ERROR: no usable output folder was configured and a default folder could not be resolved.");
            InterlockedExchange(&g_sh->wantRecord, 0); return false;
        }
    }
    int baseResult = SHCreateDirectoryExW(nullptr, base, nullptr);
    if (baseResult != ERROR_SUCCESS && baseResult != ERROR_ALREADY_EXISTS) {
        wchar_t m[600]; swprintf_s(m, L"ERROR: cannot create output folder %s (Win32 error %d)", base, baseResult); SetStatus(m);
        InterlockedExchange(&g_sh->wantRecord, 0); return false;
    }
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t dir[MAX_PATH] = {};
    bool dirCreated = false;
    DWORD lastError = ERROR_SUCCESS;
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        int chars = swprintf_s(dir, L"%s\\Take_%04d%02d%02d_%02d%02d%02d_%03d_%03u", base,
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, attempt);
        if (chars < 0) break;
        if (CreateDirectoryW(dir, nullptr)) { dirCreated = true; break; }
        lastError = GetLastError();
        if (lastError != ERROR_ALREADY_EXISTS) break;
    }
    if (!dirCreated) {
        wchar_t m[600]; swprintf_s(m, L"ERROR: cannot create a unique take folder under %s (Win32 error %lu)", base, lastError); SetStatus(m);
        InterlockedExchange(&g_sh->wantRecord, 0); return false;
    }
    // Frame JPEG paths use ordinary Win32 file APIs (not the extended \\?\ namespace).
    // Reject an overlong path before the take starts rather than saving a prefix of a sequence.
    if (wcslen(dir) + 24 >= MAX_PATH) {
        RemoveDirectoryW(dir);
        SetStatus(L"ERROR: output path is too long for Win32 image filenames. Choose a shorter output folder.");
        InterlockedExchange(&g_sh->wantRecord, 0); return false;
    }
    g_fpsNum = n; g_fpsDen = d;
    g_takeDir = dir; wcsncpy_s(g_sh->takeDir, dir, _TRUNCATE);
    g_lockMode = g_sh->mode != FL_MODE_REALTIME;
    g_testTarget = InterlockedExchange(&g_sh->testFrames, 0);
    InterlockedExchange64(&g_sh->framesSaved, 0); InterlockedExchange64(&g_sh->framesCommitted, 0);
    InterlockedExchange64(&g_sh->slipEvents, 0); InterlockedExchange(&g_sh->lastHr, 0);
    g_takeId++; g_asyncFail = false; g_nextIdx = 0; g_stepIdx.store(0, std::memory_order_relaxed);
    g_target = obj;
    g_preroll = g_lockMode ? 1 : 0; g_otherPresents = 0;
    {
        const LONG pol = g_sh->clockPolicy == FL_CLOCK_STRICT ? FL_CLOCK_STRICT : FL_CLOCK_AUTO;
        g_policy.store(pol == FL_CLOCK_STRICT ? (int)flclock::Policy::Strict : (int)flclock::Policy::Auto, std::memory_order_relaxed);
        // Adaptive hold window: 20 ms .. 1 s of real time, 100 ms until 4 work-time samples exist.
        g_tuner.Reset(g_freq / 50, g_freq, g_freq / 10);
        g_holdTicks.store(g_tuner.Hold(), std::memory_order_relaxed);
        g_boundaryReleases.store(0, std::memory_order_relaxed);
        g_suspectReleases.store(0, std::memory_order_relaxed);
        InterlockedExchange64(&g_sh->boundaryReleases, 0);
        InterlockedExchange(&g_sh->holdMs, (LONG)(g_tuner.Hold() * 1000 / g_freq));
        InterlockedExchange(&g_sh->takeResult, FL_RESULT_RUNNING);
    }
    g_takeStartReal = RealQPC();
    g_rec = true; InterlockedExchange(&g_sh->isRecording, 1);
    wchar_t m[700];
    swprintf_s(m, L"TAKE START: mode=%s, fps=%ld/%ld, test=%lld frames, target=%p -> %s",
        g_lockMode ? L"LOCKED (offline export: exactly 1/FPS of game time per captured frame)" : L"REAL-TIME (NOT frame-locked: only frames the game presents)",
        n, d, (long long)g_testTarget, obj, dir);
    SetStatus(m);
    return true;
}
static bool StartTake(void* obj) noexcept {
    try { return StartTakeImpl(obj); }
    catch (const std::bad_alloc&) {
        if (g_sh) InterlockedExchange(&g_sh->wantRecord, 0);
        SetStatus(L"ERROR: out of memory while preparing a take; recording was not started.");
        return false;
    } catch (...) {
        if (g_sh) InterlockedExchange(&g_sh->wantRecord, 0);
        SetStatus(L"ERROR: unexpected exception while preparing a take; recording was not started.");
        return false;
    }
}
static void StopTake(const wchar_t* why) noexcept {
    if (g_lockMode) {
        const int64_t steps = g_stepIdx.load(std::memory_order_relaxed);
        // At most one boundary may be pending when F9 arrives just after the previous
        // PresentPost already advanced to prepare the next frame. That uncommitted step
        // is discarded on stop and is not included in the exported sequence. More than
        // one pending step, or fewer boundaries than committed frames, is an integrity error.
        if (steps < g_nextIdx || steps - g_nextIdx > 1) {
            Log(L"ERROR: LOCKED boundary invariant failed at stop: %lld committed frames, %lld clock steps",
                (long long)g_nextIdx, (long long)steps);
            g_failedTake.store(g_takeId, std::memory_order_release);
            SetStatus(L"ERROR: LOCKED frame/clock boundary mismatch; this take is invalid and will not be finalized as successful.");
        } else if (steps - g_nextIdx == 1) {
            Log(L"CLOCK: one pending, uncommitted boundary discarded on stop (frames=%lld, current step=%lld)",
                (long long)g_nextIdx, (long long)steps);
        }
    }
    ClockStop();
    double wall = (RealQPC() - g_takeStartReal) / (double)g_freq;
    g_rec = false; g_target = nullptr;
    if (g_sh) { InterlockedExchange(&g_sh->isRecording, 0); InterlockedExchange(&g_sh->wantRecord, 0); }
    Log(L"TAKE STOP (%s): %lld frames committed, finalizing take", why, (long long)g_nextIdx);
    try {
        Job e; e.end = true; e.takeId = g_takeId; e.dir = g_takeDir; e.endCount = g_nextIdx; e.testTarget = g_testTarget; e.realtime = !g_lockMode; e.wallSec = wall;
        e.fpsNum = g_fpsNum; e.fpsDen = g_fpsDen;
        e.boundaryReleases = g_boundaryReleases.load(std::memory_order_relaxed);
        e.suspectReleases = g_suspectReleases.load(std::memory_order_relaxed);
        e.strictClock = g_policy.load(std::memory_order_relaxed) == (int)flclock::Policy::Strict;
        Enqueue(std::move(e));
    } catch (...) {
        g_failedTake.store(g_takeId.load(std::memory_order_relaxed), std::memory_order_relaxed);
        SetStatus(L"ERROR: could not enqueue take finalization (out of memory or queue failure); treat the take as incomplete.");
    }
}

// Before the original Present. Returns 0 = nothing, 1 = take started, 2 = frame captured, 3 = warm-up step.
// Cap: bool(int64_t idx, bool verbose, const wchar_t*& stage, HRESULT& hr) - returns true only after the completed
// image has been captured, encoded, flushed, and committed to its final sequential filename on disk.
static int FrameStepPre(void* obj, FLCaptureFn capFn, void* capCtx) {
    // Caller holds g_stepMx until FrameStepPost returns.
    if (!g_sh) return 0;
    bool want = InterlockedCompareExchange(&g_sh->wantRecord, 0, 0) != 0;
    if (!g_rec) return (want && StartTake(obj)) ? 1 : 0;
    if (obj != g_target) {
        // The recorded swapchain/window was replaced (resize, fullscreen toggle...). Follow the new one once the old
        // one has stopped presenting. Safe: the clock has not advanced, so no simulation step is lost.
        if (++g_otherPresents < 30) return 0;
        Log(L"Target %p stopped presenting; now recording %p (clock was held, no step lost)", g_target, obj);
        g_target = obj;
    }
    g_otherPresents = 0;
    g_targetBusy = true; t_ownsBusy = true;              // cleared in FrameStepPost (by this thread only)
    if (g_lockMode && g_lock.load(std::memory_order_acquire)) {
        // Adaptive hold: measure how long the game worked in this step before presenting (or before
        // it started polling the clock, when the step needed a release). Busy is already set, so no
        // release can happen while FrameLock captures, saves, or presents.
        const flclock::StepState c = ClockSnapshot();
        if (!c.released) {
            const int64_t now = RealQPC();
            int64_t work = now - c.anchor;
            if (c.boundaryReleased) {
                // Negative feedback: a release counts as a clean limiter release only if the game presented
                // promptly after it. If the game kept working (e.g. an audio thread polled the clock during a
                // long stall), sample the full work time so the hold grows and such releases become rarer,
                // and count the release as suspect in take_info.txt.
                const int64_t latency = now - c.boundaryReleaseAt;
                const int64_t slack = (std::max)(g_freq / 500, (c.boundaryReleaseAt - c.anchor) / 10);
                if (latency <= slack) work = g_lastWaitStart.load(std::memory_order_relaxed) - c.anchor;
                else g_suspectReleases.fetch_add(1, std::memory_order_relaxed);
            }
            g_tuner.Add(work);
            const int64_t hold = g_tuner.Hold();
            g_holdTicks.store(hold, std::memory_order_relaxed);
            if (g_sh) InterlockedExchange(&g_sh->holdMs, (LONG)(hold * 1000 / g_freq));
        }
    }
    if (g_asyncFail) { StopTake(L"async failure"); return 0; }
    if (!want || g_clockReleased) { StopTake(L"user"); return 0; }
    if (g_preroll > 0) {
        // One uncaptured warm-up step: the game's first dt after locking is (real time since its previous frame).
        // Skipping that one step before frame_000000 makes every captured frame - including the first - exactly 1/FPS.
        g_preroll--; return 3;
    }
    int64_t n = g_nextIdx;
    const wchar_t* stage = L"capture"; HRESULT hr = E_FAIL;
    bool captured = false;
    try { captured = capFn(capCtx, n, n < 2, &stage, &hr); }
    catch (const std::bad_alloc&) { stage = L"capture allocation (out of memory)"; hr = E_OUTOFMEMORY; }
    catch (...) { stage = L"capture callback exception"; hr = E_FAIL; }
    if (!captured) {                                    // any partial/failed capture is fatal; do not retry or invent another step
        if (g_failedTake.load(std::memory_order_acquire) != g_takeId.load(std::memory_order_relaxed))
            ReportAsyncFailure(g_takeId, n, stage, hr);
        InterlockedExchange(&g_sh->lastHr, (LONG)hr);
        wchar_t m[512]; swprintf_s(m, L"ERROR: frame_%06lld failed at stage '%s' (HRESULT 0x%08X). Recording stopped immediately; the clock did not advance.", (long long)n, stage, (unsigned)hr);
        SetStatus(m);
        StopTake(L"capture/write failure");
        return 0;
    }
    g_nextIdx = n + 1;                                   // frame n is committed on disk: only now may the simulation advance
    InterlockedExchange64(&g_sh->framesCommitted, n + 1);
    if (g_testTarget > 0 && n + 1 >= g_testTarget) InterlockedExchange(&g_sh->wantRecord, 0);   // stops at next Present
    return 2;
}
static void FrameStepPost(int r) {
    // Caller still holds g_stepMx, so stop/advance is ordered with FrameStepPre and
    // ControlThread's ClockRelease decision.
    const bool continueTake = g_sh && InterlockedCompareExchange(&g_sh->wantRecord, 0, 0) != 0;
    if (g_lockMode) {                                    // locked mode only (real-time mode never touches the clock)
        if (r == 1) {
            if (!continueTake) {
                StopTake(L"user stop before first locked step");
            } else if (!ClockStart()) {
                ReportAsyncFailure(g_takeId, g_nextIdx, L"strict clock initialisation", E_FAIL);
                SetStatus(L"ERROR: strict clock could not initialise its exact frame boundary; recording stopped.");
                g_asyncFail = true;
                if (g_sh) InterlockedExchange(&g_sh->wantRecord, 0);
            }
        } else if ((r == 2 || r == 3) && g_rec) {
            if (continueTake) {
                if (!ClockAdvance()) {
                    ReportAsyncFailure(g_takeId, g_nextIdx, L"strict clock boundary advance", E_FAIL);
                    SetStatus(L"ERROR: strict clock overflow while advancing a frame boundary; recording stopped.");
                    g_asyncFail = true;
                    if (g_sh) InterlockedExchange(&g_sh->wantRecord, 0);
                }
            } else {
                // This is the last committed frame (or the user stopped during its commit).
                // Hold its exact boundary; do not advance one unrecorded simulation interval.
                Log(L"CLOCK: final committed boundary held at step %lld; no unrecorded step advanced",
                    (long long)g_stepIdx.load(std::memory_order_relaxed));
            }
        }
    }
    // Only the thread that marked the target Present busy may clear this state.
    if (t_ownsBusy) { t_ownsBusy = false; g_targetBusy = false; }
}

// ============================================================ core interface (flcore.h) for separate capture modules
// The in-process hooks (capture.h PresentWrap) and the Vulkan layer (vk_layer.cpp) use exactly the same
// FrameStepPre/Post, nesting guard and encode queue.
bool FL_BeginPresent() {
    if (t_inPresent) return false;
    // Match the DXGI/D3D/OpenGL wrapper: Vulkan also holds the gate across the down-chain
    // vkQueuePresentKHR call and FrameStepPost, not merely around the capture callback.
    t_presentGuard = g_stepMx.Enter();
    t_inPresent = true;
    return true;
}
void FL_EndPresent() {
    t_inPresent = false;
    if (t_presentGuard.owns_lock()) t_presentGuard.unlock();
}
int FL_StepPre(void* target, FLCaptureFn fn, void* ctx) {
    return FrameStepPre(target, fn, ctx);
}
void FL_StepPost(int r) { FrameStepPost(r); }
bool FL_QueueFrame(int64_t idx, int w, int h, PF pf, size_t pitch, std::vector<uint8_t>&& raw,
                   const wchar_t** outStage, HRESULT* outHr, bool limitedRange) {
    const wchar_t* stage = L"JPEG encode/write/flush";
    HRESULT hr = E_FAIL;
    const size_t bpp = BppOf(pf);
    const bool layoutValid = w > 0 && h > 0 && w <= 32768 && h <= 32768 &&
        (size_t)w <= (std::numeric_limits<size_t>::max)() / bpp &&
        pitch >= (size_t)w * bpp && pitch > 0 &&
        (size_t)h <= (std::numeric_limits<size_t>::max)() / pitch &&
        raw.size() >= pitch * (size_t)h;
    if (!layoutValid) {
        stage = L"frame dimensions / input pitch / byte count";
        hr = E_INVALIDARG;
        if (outStage) *outStage = stage;
        if (outHr) *outHr = hr;
        return false;
    }
    Job j; j.takeId = g_takeId; j.idx = idx; j.dir = g_takeDir; j.w = w; j.h = h; j.pf = pf; j.pitch = pitch; j.raw = std::move(raw); j.limitedRange = limitedRange;
    const bool ok = EnqueueAndWait(std::move(j), stage, hr);
    if (outStage) *outStage = stage;
    if (outHr) *outHr = hr;
    return ok;
}
size_t FL_BytesPerPixel(PF pf) { return BppOf(pf); }
void FL_Log(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list a; va_start(a, fmt); _vsnwprintf_s(buf, _TRUNCATE, fmt, a); va_end(a);
    Log(L"%s", buf);
}
void FL_SetApi(const wchar_t* s) { SetApi(s); }
int64_t FL_RealQPC() { return RealQPC(); }
double FL_RealMs(int64_t ticks) { return RealMs(ticks); }

// True when the foreground window belongs to this process.
static bool GameHasFocus() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
// Hotkeys + stall monitor on its own thread (works even when the game is stuck waiting on the clock).
static DWORD WINAPI ControlThread(LPVOID) {
    t_internal = true;
    bool p9 = false, p10 = false; int64_t warnedStep = -1;
    for (;;) {
        Sleep(10);
        if (!g_sh) continue;
        // Hotkeys act only while this game has the keyboard focus, so F9/F10 typed in another application (or in a
        // second game) never start or stop this take. The launcher handles F9/F10 itself while it is focused.
        const bool focused = GameHasFocus();
        const bool d9 = focused && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        const bool d10 = focused && (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
        if (d9 && !p9) {
            const LONG cur = InterlockedCompareExchange(&g_sh->wantRecord, 0, 0);
            InterlockedCompareExchange(&g_sh->wantRecord, cur ? 0 : 1, cur);   // atomic toggle vs. the launcher
        }
        if (d10 && !p10 && !g_rec && InterlockedCompareExchange(&g_sh->wantRecord, 0, 0) == 0) {
            InterlockedExchange(&g_sh->testFrames, 120); InterlockedExchange(&g_sh->wantRecord, 1);
        }
        p9 = d9; p10 = d10;
        if (!g_lock.load()) { warnedStep = -1; continue; }
        bool busy = g_targetBusy.load();
        // Stop requested while the game is stuck inside a step: let it reach Present so the take can end.
        if (!busy && InterlockedCompareExchange(&g_sh->wantRecord, 0, 0) == 0) {
            // review5: re-check under the step mutex. Without it the render thread could set g_targetBusy, pass the
            // g_clockReleased check and start capturing between our busy read and ClockRelease(); the following
            // ClockAdvance would then move game time backwards from the released (running) value to B(n+1).
            auto sl = g_stepMx.TryEnter();
            if (sl.owns_lock() && !g_targetBusy.load() && InterlockedCompareExchange(&g_sh->wantRecord, 0, 0) == 0) ClockRelease();
            continue;
        }
        int64_t step = 0; const flclock::StepState c = ClockSnapshot(&step);
        if (busy || c.released) continue;
        double heldMs = RealMs(RealQPC() - c.anchor);   // wall time waiting at the immutable step timestamp
        if (heldMs > 3000.0 && warnedStep != step) {
            warnedStep = step;
            InterlockedIncrement64(&g_sh->slipEvents);   // now counts stall warnings (time is never slipped)
            wchar_t m[700];
            const bool strict = g_policy.load(std::memory_order_relaxed) == (int)flclock::Policy::Strict;
            swprintf_s(m, L"WAITING before frame_%06lld: no new frame for %.1f s. Game time is held at the frame boundary and will NOT be skipped or sped up. %s"
                L"Press F9 to stop; saved frames stay valid.",
                (long long)g_sh->framesCommitted, heldMs / 1000.0,
                strict ? L"STRICT clock: a game whose frame limiter waits on its own clock cannot continue. Use the AUTO clock policy or disable the in-game FPS cap. "
                       : (c.boundaryReleased ? L"The game still waits after reaching the next frame boundary: its FPS cap is BELOW the output FPS. Raise/disable the cap or choose an output FPS <= the cap. "
                                             : L"The game is not polling the clock (GPU/loading/blocked thread?). "));
            SetStatus(m);
        }
    }
    return 0;
}

bool StartControlThread() {
    HANDLE h = CreateThread(nullptr, 0, ControlThread, nullptr, 0, nullptr);
    if (!h) return false;
    CloseHandle(h);
    return true;
}
