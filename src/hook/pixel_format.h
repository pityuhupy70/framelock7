// FrameLock - CPU pixel formats and conversion to the encoder's BGR24 layout.
// Portable (no Windows headers) so it can be unit-tested on any host.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// CPU pixel layouts produced by the capture back-ends.
enum class PF { BGRA8, RGBA8, RGB10A2, RGBA16F, RGBA16F_SRGB, D9_A2R10G10B10, BGR565, BGR24 };

// Row and total byte counts of a BGR24 image. False for empty, oversized (> 32768) or overflowing sizes,
// or for images larger than 4 GiB (the WIC encoder takes a 32-bit buffer size).
bool CalcBgrBytes(int w, int h, size_t& rowBytes, size_t& totalBytes);

// Bytes per pixel of a capture format.
size_t BppOf(PF pf);

// Builds the lookup tables used by Convert(). Call once before the first conversion.
void InitLut();

// Converts h rows of w pixels from `src` (rows `pitch` bytes apart) to tightly packed BGR24 in `dst`.
// flipY reads the source bottom-up.
void Convert(PF pf, const uint8_t* src, size_t pitch, int w, int h, uint8_t* dst, bool flipY = false);

// Expands limited-range (16..235) RGB to full range (0..255) in place.
void ExpandLimitedRange(uint8_t* bgr, size_t bytes);

// A tightly packed BGR24 image owned by the capture path until it is handed to the encoder.
struct Frame {
    int w = 0, h = 0;
    std::vector<uint8_t> bgr;
    bool alloc(int W, int H);
};
