# FrameLock architecture

## Processes

```
FrameLock64.exe / FrameLock32.exe (launcher)          game process
  main.cpp      UI, settings, status                    FrameLockHook64.dll / 32.dll
  injector.cpp  remote LoadLibraryW       ---------->     loaded by injection or by the Vulkan loader
  vulkan_layer_registration.cpp  HKCU implicit layer
           \______ Local\FrameLock_<pid> (FLShared, src/common/shared.h) ______/
```

The launcher creates the shared-memory block before the DLL runs. The DLL stays dormant in any process without that block (for example a child process that inherited `FRAMELOCK_VK_CAPTURE=1`). All fields are plain `volatile` values written with `Interlocked*`; the layout is versioned by `FL_MAGIC`.

## Hook DLL modules (`src/hook/`)

| Module | Responsibility |
|---|---|
| `dllmain.cpp` | Entry point, shared memory, init thread, module-load notifications |
| `runtime.cpp` | Log file, status and API text, MinHook helpers, dummy window |
| `virtual_clock.cpp` | Time-API detours, QPC import patching, locked step clock, AUTO boundary release |
| `take.cpp` | Take start/stop, per-Present state machine, `flcore.h` interface, hotkeys, stall monitor |
| `encoder.cpp` | Bounded job queue, WIC JPEG encode, durable commit (flush + atomic rename), take verification, `take_info.txt`, `make_video.bat` |
| `pixel_format.cpp` | Conversion of every capture format to BGR24 (portable, unit-tested) |
| `capture_dxgi.cpp` | Direct3D 10/11/12 readback, swapchain color space and D3D12 queue tracking, DXGI hooks |
| `capture_d3d9.cpp` | Direct3D 9/9Ex readback and hooks |
| `capture_gl.cpp` | OpenGL readback and WGL/GDI swap hooks |
| `vk_layer.cpp` | Vulkan implicit layer: dispatch tables, swapchain image copy, present interception |

Portable logic shared with the unit tests lives in `src/core/`: `clock_math.h` (rational frame boundaries, AUTO release decisions, adaptive hold) and `present_gate.h` (the Present transaction lock).

## One locked frame

Every back-end runs the same sequence, through `PresentWrap` (capture.h) or directly (Vulkan):

1. `FL_BeginPresent` takes the process-wide Present gate. A nested present on the same thread passes straight through.
2. `FL_StepPre` checks the take state. For the target swapchain it calls the back-end's capture callback, which copies the back buffer to CPU memory **synchronously** and calls `FL_QueueFrame`.
3. `FL_QueueFrame` hands the pixels to the encoder and waits until the JPEG is encoded, flushed and renamed to `frame_NNNNNN.jpg`.
4. The original Present runs.
5. `FL_StepPost` advances the virtual clock to the next boundary, only if the frame was committed.
6. `FL_EndPresent` releases the gate.

A failure at any step stops the take without advancing the clock, so the saved sequence is always contiguous.

## Threads in the game process

- **Init thread:** initialises, then polls every second for late-loaded graphics DLLs and re-patches QPC imports after new modules load.
- **Encoder worker:** one job in flight; the render thread waits for it.
- **Control thread:** hotkeys (only while the game has focus), stop requests while the game waits at a boundary, and stall warnings.

## Tests

- `tests/unit/clock_test.cpp`: clock math, AUTO policy, Present gate, FPS parsing.
- `tests/unit/pixel_test.cpp`: every pixel format, FP16 edge cases, flip, pitch, studio range.
- `tests/runtime/fltest.cpp`: Windows only. Injects the real DLL into itself, renders known frames with D3D11/D3D12/D3D9/OpenGL, records a locked take and checks each saved image against the schedule. CI runs it on WARP.
- `tests/model/`: Python model of the clock policy.
