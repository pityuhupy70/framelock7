// FrameLock core interface shared by every capture back-end (DXGI, D3D9, OpenGL, Vulkan layer).
//
// The clock/take/encode core lives in take.cpp, virtual_clock.cpp and encoder.cpp. Capture back-ends talk to it ONLY
// through the functions below. Timing contract:
//   * FL_BeginPresent() opens the process-wide Present transaction. It returns false for a nested present on the
//     same thread (a present hook reached twice through layered/loader trampolines); in that case call the original
//     present directly and do NOT call FL_StepPre/FL_StepPost/FL_EndPresent.
//   * FL_StepPre() must be called right before the original present, FL_StepPost() right after it, and
//     FL_EndPresent() last. capture/PresentWrap in capture.h does this for the in-process hooks.
//   * The capture callback is invoked (inside the Present transaction) only while a take is active. It must read
//     the completed frame back into CPU memory SYNCHRONOUSLY and hand it to FL_QueueFrame() before returning true.
//   * Returning true means the frame was read back, encoded, flushed and committed to its final filename.
//   * Returning false is a fatal take error: the core stops immediately and does not advance its frame index or
//     virtual clock. It does NOT retry, because engines may advance simulation independently of hooked clocks.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstddef>
#include <vector>
#include "pixel_format.h"

// bool cap(ctx, frameIndex, verboseLogging, outStage, outHr)
typedef bool (*FLCaptureFn)(void* ctx, int64_t idx, bool verbose, const wchar_t** stage, HRESULT* hr);

bool FL_BeginPresent();
void FL_EndPresent();
int  FL_StepPre(void* target, FLCaptureFn cap, void* ctx);   // returns the code to pass to FL_StepPost
void FL_StepPost(int r);

// Hand a frame already in CPU memory to the encoder and WAIT until the final JPEG has been flushed and atomically
// renamed. False means no simulation step may advance. limitedRange: the pixels use 16..235 studio-range RGB.
bool FL_QueueFrame(int64_t idx, int w, int h, PF pf, size_t pitch, std::vector<uint8_t>&& raw,
                   const wchar_t** outStage, HRESULT* outHr, bool limitedRange = false);
size_t FL_BytesPerPixel(PF pf);

void    FL_Log(const wchar_t* fmt, ...);
void    FL_SetApi(const wchar_t* s);
int64_t FL_RealQPC();
double  FL_RealMs(int64_t ticks);

// Implemented in vk_layer.cpp: true once the Vulkan layer has intercepted vkCreateInstance in this process.
bool FL_VkLayerActive();
// Implemented in vk_layer.cpp: true once the layer has seen a vkQueuePresentKHR in this process (sticky, never
// cleared). The DXGI Present hooks then call the original present directly, so a Vulkan game whose driver presents
// through DXGI on another thread cannot be stepped/captured twice. Stub build (FL_NO_VULKAN): always false.
bool FL_VkLayerPresenting();
