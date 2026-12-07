# FrameLock

FrameLock is a Windows frame-sequence recorder for games. It injects a hook DLL into a game, holds the game's clock at exact frame boundaries, saves every presented frame as a full-quality JPEG, and writes an FFmpeg script that encodes the sequence at the exact requested rate.

> **Build status (2.0.0):** restructured and reviewed source. It has not been compiled in the environment that produced it. Push it to GitHub and let the **Build FrameLock** workflow compile both architectures and run the unit and runtime tests before you rely on it. See [CHANGELOG.md](CHANGELOG.md).

## Quick start

1. Put `FrameLock64.exe`, `FrameLock32.exe`, `FrameLockHook64.dll` and `FrameLockHook32.dll` in the **same folder**.
2. Run the launcher that matches the game: `FrameLock64.exe` for 64-bit games, `FrameLock32.exe` for 32-bit games. Run it at the same privilege level as the game.
3. Attach:
   - **Direct3D 9/10/11/12 or OpenGL:** pick the game in the list and press **Attach**.
   - **Vulkan:** use **Launch game .exe and attach...**. The Vulkan layer must be present when the game creates its Vulkan instance.
4. Enter the FPS (`24`, `30`, `60`, `24000/1001`, `30000/1001`, `60000/1001`, ...) and an output folder.
5. Press **F9** in the game (or **RECORD** in the launcher) to start, and F9 again to stop. **F10** records a 120-frame self-test. Hotkeys only act while the game or the launcher has focus.
6. Each take goes into its own `Take_...` folder with `frame_NNNNNN.jpg`, `take_info.txt` and `make_video.bat`. Install FFmpeg, put `ffmpeg.exe` on `PATH`, and run `make_video.bat`.

Decimal rates are taken literally: `23.976` is 2997/125, not NTSC. Use `24000/1001` for NTSC film rate.

## Recording modes

**Locked clock (default).** FrameLock virtualizes the Windows time APIs (QueryPerformanceCounter, GetTickCount, timeGetTime, system and interrupt time). During step *n* every hooked clock read returns exactly `n / FPS`. The clock advances only after frame *n* has been read back, encoded, flushed and renamed to its final name. Slow GPUs or disks make the game wait; frames are never dropped. Any capture or write error stops the take.

**Clock policy.** *Auto* (default) lets a game's own frame limiter finish its wait: when a thread demonstrably polls the clock in a wait loop, reads return the next boundary and never go beyond it. *Strict* never releases a held boundary; games whose limiter waits on the clock then stall. If the game's FPS cap is below the export FPS it stalls in either mode: raise the cap or lower the export FPS.

**Real-time capture.** Leaves the clock untouched and saves the frames the game actually presents. `make_video.bat` then uses the measured average rate, which is approximate.

## Building

**GitHub Actions (recommended, no local toolchain).** Push the repository. The **Build FrameLock** workflow runs the portable tests on Linux, builds x64 and Win32 (each with Vulkan ON and OFF) with MSVC, runs CTest and the runtime capture tests (D3D11/D3D12/D3D9/OpenGL on WARP), verifies the hook DLL exports with `dumpbin` and `tools/check_pe_exports.py`, and publishes a combined `FrameLock-dist` artifact.

**Local.** Run `build.bat` on Windows with Visual Studio 2022 ("Desktop development with C++"). It configures both presets, builds, runs the tests and copies the binaries to `dist\`. Python 3 on `PATH` is needed for the DLL export test; without it CMake warns and skips that test. Manual equivalent:

```bat
cmake --preset x64 && cmake --build --preset x64-release && ctest --preset x64-release
cmake --preset x86 && cmake --build --preset x86-release && ctest --preset x86-release
```

The portable unit tests also build on Linux or macOS: `cmake -S . -B build && cmake --build build && ctest --test-dir build`.

## Repository layout

```
src/common/    launcher <-> hook protocol (shared.h), FPS parsing, version
src/core/      portable clock math and Present gate (unit-tested)
src/hook/      hook DLL: runtime, virtual clock, take controller, encoder, pixel conversion,
               capture back-ends (DXGI, D3D9, OpenGL, Vulkan layer)
src/launcher/  launcher UI, DLL injector, Vulkan layer registration
tests/unit/    portable unit tests (clock, FPS parsing, Present gate, pixel conversion)
tests/runtime/ Windows runtime harness (real hook DLL + real graphics API)
tests/model/   Python model of the clock policy
tests/tools/   self-test of the DLL export checker
tools/         check_pe_exports.py: DLL export and machine-type verifier (CTest + CI)
docs/          architecture notes and the history of earlier review rounds
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how the pieces fit together.

## Limits and fail-closed cases

- FrameLock cannot control private simulation steps of an engine. Direct TSC reads (`RDTSC`), `KUSER_SHARED_DATA`, `NtQuerySystemTime`, audio or GPU clocks and custom timers are not virtualized. A strict one-update-per-frame guarantee needs engine integration.
- HDR and wide-gamut output is not tone-mapped. Known HDR color spaces are rejected; FP16 scRGB is saved as SDR with highlights above 1.0 clipped; studio-range RGB is expanded to full range.
- D3D12 capture needs the swapchain's present queue. Attach before the swapchain is created, or the take stops instead of guessing.
- Vulkan: only single-swapchain presents are captured.
- Two Presents happen before `frame_000000`: one starts the clock, one is a warm-up step.
- A failed take is incomplete. Use only the contiguous frames written before the reported failure.
- JPEG is lossy even at quality 100 with 4:4:4 chroma. No audio is recorded.

## Troubleshooting

The hook writes `%TEMP%\FrameLock_<pid>.log` with the active API, capture stage, HRESULT or Vulkan result, queue identification and disk-commit errors. `take_info.txt` records the rate, mode and clock releases. F10 writes `test_report.txt`.

If a take stalls, the game's own FPS limiter is usually lower than the requested rate. If the output disk fills up, recording pauses with the clock held and resumes when space is freed.
