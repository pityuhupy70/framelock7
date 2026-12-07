# FrameLock Review7: audit, repairs and verification status

## Verification status (read first)

| Level | Status |
|---|---|
| Source audit of every file (hook DLL, Vulkan layer, launcher, tests, CI) | Done |
| Python model of the new clock policy (`FrameLock/tests/model`) | Run, all expectations met (output file included) |
| C++ compilation (portable tests, DLL, launcher, runtime harness) | **NOT done.** The Review7 environment had no C++ compiler and no network. |
| GitHub Actions build x64 / Win32 | **NOT triggered.** Workflow updated, must be pushed and run. |
| Windows runtime tests (real hook DLL, real D3D/GL runtime) | **Harness written, NOT run.** Runs automatically in CI after push. |
| Real GPU, real game, Vulkan runtime | **NOT done.** CI VMs have no GPU and no Vulkan driver. |

Nothing in this package should be treated as verified on Windows until the CI run is green. The first CI run may surface compile errors in the Review7 code, since none of it has been compiled yet.

## Critical and major bugs fixed

1. **Frame-limiter deadlock (critical).** Review6 froze the clock for the whole step with no release path. Any game whose frame limiter waits on its own clock (spin or Sleep loop before Present) waits for a time that never arrives and hangs in the first step. The old advice to pick an FPS at or below the cap does not help, because the limiter's target is computed from the frozen step time.
   Fix: new **AUTO** clock policy (default). A held boundary is released only when all of these hold: FrameLock is not capturing, saving or presenting; the adaptive hold has expired; and a thread is demonstrably polling the clock in a wait loop (read, Sleep or yield, read, at least twice; or 4096 reads in one step). The release returns exactly **B(n+1)**, the next boundary, never anything beyond it. The next step starts at B(n+1), so frame-start timestamps stay exact.
   **STRICT** policy (launcher checkbox) never releases. It is for games without clock-based limiters.
2. **Adaptive hold 20 ms to 1 s** (`HoldTuner`): 3 x median of measured game work per step, 100 ms until 4 samples exist. On weak hardware the hold grows with the work time.
   Negative feedback: if the game keeps working after a release instead of presenting, the full work time is sampled (the hold grows) and the release is counted as *suspect*.
3. **Wrong back buffer on D3D10/D3D11 flip model (critical).** Review6 used `GetCurrentBackBufferIndex` and `GetBuffer(index)`. D3D10/11 rename buffers at every Present, so `GetBuffer(0)` is always the current image, and the old path could save an older frame. Fixed. D3D12 still uses the current index, which is correct there.
4. **FP16 colour (major).** DXGI FP16 swapchains default to linear scRGB, but Review6 recorded G22 for every swapchain, so FP16 frames were saved without the sRGB transfer (too dark). The default colour space is now derived from the format, linear scRGB is accepted for FP16 (values above 1.0 are clipped and logged once), and the record is re-derived on format-changing `ResizeBuffers` / `ResizeBuffers1`.
5. **D3D12 queue tracking:** `ResizeBuffers1` can move a swapchain to a new present queue. The queue record is now updated.
6. **Possible deadlock:** `ClockRelease` wrote the log while holding the clock lock exclusively. The log write now happens after the lock is released (the same rule applies to the new release path).
7. **Storage (major):**
   - Transient write errors (sharing or lock violation, antivirus holding the `.tmp`, network share busy) are retried up to 8 times with 25 ms to 1 s backoff.
   - **Disk full** pauses the take with the clock held and a status message. The take resumes automatically when space is freed, or F9 stops it with frames 0..N-1 valid.
   - Permanent errors still stop the take and are reported.
8. **Resolution change mid-take** now stops the take with a clear error instead of writing mixed-size frames.
9. **OpenGL:** `glReadPixels` errors are checked. Before, a failed readback could be saved as a black frame.
10. **DXGI `DO_NOT_SEQUENCE` presents** (re-present of an old image) no longer consume a frame or advance the clock.
11. **Take verdict** (`takeResult` in shared memory) is published after the final status. `take_info.txt` now records `clock_policy`, `boundary_releases` and `suspect_releases`.

## Tests

- **Portable tests** (`tests/clock_test.cpp`) now call the production decision functions (`Evaluate`, `ShouldReleaseBoundary`, `HoldTuner`, `FrameTicks`). The new game-loop simulations fail on any timestamp deviation, duplicate or gap. They cover weak and spiky hardware, slow storage, Sleep and spin limiters, NTSC rates, STRICT stalls, and a cap below the export FPS. The old `SimulatedRecorder` is labelled as a model test. The final line no longer claims more than it tests.
- **Runtime harness** (`tests/runtime/fltest.cpp`, new): injects the real hook DLL into itself and renders through D3D11 (flip with 3 buffers, and legacy), D3D12, D3D9 or OpenGL. It writes the clock value it read at frame start into the pixels as 40 bars, records a LOCKED take, decodes every JPEG and requires `value(k) - value(0) == FrameTicks(k+1) - FrameTicks(1)` exactly. This catches skipped, duplicated or stale frames, wrong back buffers, clock errors, missing files and leftover `.tmp` files. A concurrent reader thread checks that the clock never goes backwards.
- **CI cases** (x64 and Win32): D3D11 flip and legacy, 59.94 and 23.976, Sleep and spin limiters, slow CPU with 400 ms stalls plus a reader thread, strict, 250 ms/frame slow storage, transient I/O errors, an injected write failure (the take must fail with exactly 17 frames), 4K, and 3000 frames. D3D12, D3D9 and OpenGL are optional (SKIP if the VM lacks the device; a SKIP is never counted as a pass). Results go to the job summary and a `FrameLock-runtime-tests-*` artifact.
- Fault injection is controlled only by environment variables (`FRAMELOCK_TEST_*`) and is logged loudly when active.

## Limits that cannot be removed by a hook

- **RDTSC/RDTSCP and `KUSER_SHARED_DATA` reads** cannot be intercepted from user mode. Games timing with them bypass the virtual clock. The existing timebase diagnostics log the risk. The only exact fix is engine-specific integration.
- **Engines whose simulation runs on its own thread more than one frame ahead of Present** can simulate two updates in one step. Present-based capture cannot detect that.
- **AUTO policy trade-off:** a background thread that polls the clock with Sleep (for example audio) during a long stall can trigger a release. Frame-start timestamps stay exact. Only clock reads made later in that same step see B(n+1), and they are counted as `suspect_releases`. Use STRICT for a hard guarantee of zero, at the cost of stalls in games with clock-based limiters.
- **A game FPS cap below the export FPS** can never be satisfied without giving more than one frame of time per frame. FrameLock stalls and warns; it never skips.
- **Vulkan** has no runtime test (no Vulkan driver on CI VMs). It needs a real GPU run.
- **WARP is a software rasterizer**, so CI proves hook, clock and capture logic, not vendor-driver behaviour.

## Release gate

A release can be called verified only after: (1) the CI build is green for x64 and Win32; (2) all required runtime cases PASS; (3) the D3D12, D3D9, GL and Vulkan paths are run on a real GPU machine (`fltest --hw`, plus at least one real game per API).
