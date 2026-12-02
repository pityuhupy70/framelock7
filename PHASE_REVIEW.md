# FrameLock — Phase Review (hook DLL, 64-bit)

**Verdict: PASS for the 64-bit hook on all four APIs, measured under Wine 9.0 + Mesa lavapipe.**
**It has NOT been validated on real Windows / real GPUs, and the launcher, 32-bit build and injector are missing (see gaps).**

## What happened to the repo
The project only had `tests/wine_harness.cpp` and `tests/check_take.py`; `src/` was gone (the harness `#include`s `../src/shared.h`, which didn't exist).
Rebuilt to match exactly what the harness reads:
- `src/shared.h`: the `FLShared` control block. Fixed width, with a static_assert that its size doesn't depend on bitness.
- `src/hook.cpp`: the hook DLL (MinHook + stb_image_write, both vendored under `src/third_party/`).
- `build.sh`: MinGW-w64 cross-build. `tests/run_matrix.sh` runs the harness under Wine and checks each take.

## Design (the contract that makes a take exact)
- While recording, QPC / GetTickCount(64) / timeGetTime are **frozen between presents** and move forward **exactly floor-step(1/FPS)** on each present. Encode time, readback time and lag on a slow machine never reach game time.
- The back buffer is captured **before** the real Present and sent to a writer thread. When the queue is full (48), the game thread waits instead of dropping frames.
- The frame that arms recording is **not** captured, because its clock read happened in real time. Frame n of the take saw exactly `T0 + floor(n·freq·den/num)`.
- After stopping, the clock picks up again from `T0 + step(N)` using an offset, so it never jumps backwards.
- JPEGs are written as `.part` and then renamed, so no half-written frame file is ever visible. Any failure sets `framesFailed` and gives the final status `ERROR`.
- Busy-wait breaker: a frame limiter spinning on the frozen clock would hang forever. After 4M reads with no present, the clock leaks 1 tick per read, the leak goes into `spinLeakTicks`, and the status reads **INEXACT**. So it can't fail silently.

## Bugs found by actually running it (all fixed)
1. **Double counting under Wine:** wined3d runs D3D on GL, so `SwapBuffers` fired inside every D3D present and on another thread. The first run gave 46 of 90 frames with the wrong dt. Fix: once a D3D present has been seen, GL presents are ignored, and presents are serialized.
2. **Checker ambiguity:** G(k) repeats every 200 frames, so gray alone could match the wrong harness frame. `check_take.py` now anchors on the first harness row logged with `isRecording=1`. It also requires the first capture to be exactly that row, and every capture to come from a recording row.

## Evidence (clean rebuild, `tests/run_matrix.sh`: **11 passed, 0 failed**)
| API | FPS | Frames | Lag | dt set (ticks @10 MHz) | Result |
|---|---|---|---|---|---|
| d3d11 / d3d10 / d3d9 / gl | 30 | 90 | 0 | 333333, 333334 | PASS ×4 |
| d3d11 | 30000/1001 | 120 | 0 | 333666, 333667 | PASS |
| gl | 60 | 120 | 0 | 166666, 166667 | PASS |
| d3d9 | 24000/1001 | 48 | 0 | 417083, 417084 | PASS |
| d3d11 | 144 | 144 | 0 | 69444, 69445 | PASS |
| d3d11 | 30 | 60 | 40 ms | 333333, 333334 | PASS |
| gl | 60 | 60 | 25 ms | 166666, 166667 | PASS |
| d3d10 | 30 | 600 | 0 | 333333, 333334 | PASS |

**Negative controls** (to prove the checker can actually fail). Each corrupted take came back **FAIL** with the correct reason: one frame dropped, one frame duplicated, a torn frame (half from the next frame), the wrong FPS claimed, and 5000 ticks of clock jitter on one frame.

## Gaps / next phase (in priority order)
1. **Real Windows + real GPU run** (NVIDIA/AMD, D3D11 flip-model swapchains `FLIP_DISCARD`, `BufferCount>1`, `Present1`). Wine only proves the logic. Next to add: hooks for `IDXGISwapChain1::Present1` and `ResizeBuffers`.
2. **32-bit build** (`FrameLockHook32.dll`): needs `i686-w64-mingw32` and `hde32.c`. The struct layout is already bitness-stable.
3. **Launcher + injector** (CreateProcess suspended → create section → CreateRemoteThread(LoadLibraryW)). Not in the repo.
4. **More clock sources:** `NtQueryPerformanceCounter`, `QueryUnbiasedInterruptTime`, `GetSystemTimePreciseAsFileTime`, and `rdtsc` (can't be hooked, so document it). Some engines read these directly.
5. **D3D12 / Vulkan:** not covered.
6. HDR/FP16 back buffers (`R16G16B16A16_FLOAT`) are currently rejected and counted as a failure, never written wrong.
