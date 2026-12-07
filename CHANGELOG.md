# Changelog

## 2.0.1

### Fixed
- **CI: Win32 "Verify hook DLL exports" failed on a correct DLL.** 2.0.0 started building with debug information (`/Zi`, `/DEBUG`). With a PDB available, `dumpbin /exports` prints the linked symbol after the exported name: `vkNegotiateLoaderLayerInterfaceVersion = _vkNegotiateLoaderLayerInterfaceVersion@4`. The exported name is undecorated (which is what the Vulkan loader looks up), but the check searched the whole output for `_vkNegotiateLoaderLayerInterfaceVersion@` and matched the symbol column. x64 was not affected because x64 names are never decorated. Review 7 built without a PDB, so dumpbin printed no symbol column and the same check passed.

### Verification (stricter, not weaker)
- New `tools/check_pe_exports.py` reads the PE export directory directly and parses the dumpbin columns. It requires exactly the expected export set (nothing missing or extra), undecorated names, no ordinal-only or forwarded exports, matching dumpbin and PE results, the right machine type, and, on x86, the `__stdcall` symbol `_name@N` whenever dumpbin shows one (a cdecl entry point now fails).
- New CTest `FrameLockHookExports` runs the same check on the built DLL in every Windows configuration; CI fails if it is not registered. `FrameLockExportCheckerSelfTest` (20 cases, synthetic x86/x64 PE images) runs on Linux and Windows.
- Compile-time check that `vkNegotiateLoaderLayerInterfaceVersion` uses `VKAPI_CALL`.
- CI now builds and tests all four configurations: x64 and Win32, each with Vulkan ON and OFF. Runtime capture tests run in all four.

## 2.0.0

Full review and restructure of the Review 7 code base. The launcher <-> hook shared-memory protocol (`FLShared`, `FL_MAGIC`) is unchanged.

### Fixed
- **Hotkeys fired from any application.** F9/F10 were read with a global key-state poll, so typing F9 in a browser or a second game started or stopped the take. The hook now reacts only while the game has focus; the launcher handles F9/F10 while it has focus. The F9 toggle is now an atomic compare-exchange.
- **False injection failure on 64-bit.** The remote `LoadLibraryW` result is a 64-bit module handle, but a thread exit code keeps only its low 32 bits, which can be zero. A zero result is now confirmed against the target's module list.
- **Shared memory recreated on auto-attach.** After *Launch game*, the automatic Attach unmapped and recreated `Local\FrameLock_<pid>` while the suspended game could be opening it. The launcher now keeps the mapping when re-attaching to the same process.
- **`make_video.bat` line endings.** The file was written in text mode with explicit `\r\n`, producing `CR CR LF`. It now writes `\n`.
- **Odd resolutions failed to encode.** `yuv420p` needs even dimensions; the script now pads by at most one pixel.
- **Real-time takes had no encode script.** They now get one with the measured rate, marked as approximate. The script also checks that `ffmpeg` is on `PATH`.
- **Studio-range DXGI swapchains** (`RGB_STUDIO_G22_NONE_P709`) were saved as if full range (washed out). They are now expanded to full range.
- **D3D9 and OpenGL failures had no detail.** They reported a generic "readback" stage. Each failure point now reports its stage and HRESULT.
- **Debug builds did not compile.** CMake forced `/O2`, which conflicts with the Debug `/RTC1` flag.
- "frames 0..-1" in error messages when the first frame failed.
- Control-thread handle leak; unchecked `GetTempPathW` result for the log path.
- The FPS hint suggested `23.976`, which is not the NTSC rate. It now suggests `24000/1001`.

### Improved
- **Structure.** The 2,400-line `dllmain.cpp` is split into focused modules (`runtime`, `virtual_clock`, `take`, `encoder`, `pixel_format`, `capture_dxgi`, `capture_d3d9`, `capture_gl`). Every in-process capture path now uses the same `flcore.h` interface as the Vulkan layer. The launcher is split into UI, injector and Vulkan layer registration. Sources are grouped into `common/`, `core/`, `hook/` and `launcher/`.
- **Pixel conversion** runs its format switch once per row, uses alignment-safe loads, and converts FP16 through exact 64K lookup tables (the old path computed per pixel with a 4096-step approximation).
- **Logging** keeps one append handle open and writes UTF-8, instead of reopening the file for every line.
- **Late-module QPC patching** rescans imports only when the loader reports a new DLL, instead of every second.
- **Build.** CMake presets, `FetchContent_MakeAvailable` instead of the deprecated `FetchContent_Populate`, PDBs for release builds, parallel compilation, and portable tests that also build on Linux. CI gained a Linux job for the portable tests. New pixel-conversion unit tests.
- **Launcher** shows the version in its title and uses visual styles.
- Earlier review reports moved to `docs/history/`.
