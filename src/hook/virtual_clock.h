// FrameLock hook DLL - virtual clock: time-API detours, the LOCKED step state and the AUTO hold-release policy.
// The decision logic itself is portable and lives in core/clock_math.h (unit-tested).
#pragma once
#include "hook_common.h"

extern int64_t g_freq;                         // real QPC frequency
extern int64_t g_fpsNum, g_fpsDen;             // rational rate of the current take
extern std::atomic<bool>    g_timebaseReady;   // every QPC export is virtualized: LOCKED takes are allowed
extern std::atomic<bool>    g_lock;            // the clock is locked to frame boundaries
extern std::atomic<int64_t> g_stepIdx;         // current simulation step
extern std::atomic<bool>    g_clockReleased;   // user stop released the in-flight step
extern std::atomic<bool>    g_targetBusy;      // target render thread is inside FrameLock's Present transaction
extern std::atomic<int>     g_policy;          // flclock::Policy of the current take
extern std::atomic<int64_t> g_holdTicks;       // current adaptive hold (AUTO policy)
extern std::atomic<int64_t> g_boundaryReleases;
extern std::atomic<int64_t> g_suspectReleases;
extern std::atomic<int64_t> g_lastWaitStart;
extern thread_local bool    t_internal;        // FrameLock's own threads never contribute wait evidence

int64_t RealQPC();
double  RealMs(int64_t ticks);

// Consistent copy of the step state (and optionally the step index) taken under the clock lock.
flclock::StepState ClockSnapshot(int64_t* stepIdx = nullptr);

bool ClockStart();     // step 0 begins now
bool ClockAdvance();   // called only after the previous frame was committed
void ClockRelease();   // user stop while the game waits inside a step
void ClockStop();      // unlock; virtual time continues from the last value

void   InstallTimeHooks();
size_t PatchQpcIATs();
void   ReportTimebases();
