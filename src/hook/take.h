// FrameLock hook DLL - take controller: start/stop, the per-Present step state machine, hotkeys and stall monitor.
#pragma once
#include "hook_common.h"

extern std::atomic<bool> g_rec;          // a take is active
extern std::atomic<int>  g_failedTake;   // id of a take that hit a failure (-1 = none)

void ReportAsyncFailure(int takeId, int64_t idx, const wchar_t* stage, HRESULT hr);
bool StartControlThread();
