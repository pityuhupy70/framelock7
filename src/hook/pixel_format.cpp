// FrameLock - CPU pixel conversion to BGR24. Portable: no Windows headers.
// The format switch runs once per row (not per pixel) and multi-byte pixels are loaded with memcpy, so the
// conversion is free of unaligned-access undefined behaviour and lets the compiler vectorize the inner loops.
#include "pixel_format.h"
#include <cmath>
#include <cstring>
#include <limits>

namespace {
uint8_t g_halfLinearToSrgb[65536];   // FP16 bit pattern, linear light  -> sRGB-encoded byte
uint8_t g_halfEncodedToByte[65536];  // FP16 bit pattern, already encoded -> byte
uint8_t g_limitedToFull[256];        // 16..235 -> 0..255

float HalfToFloat(uint16_t h) {
    const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 31u, m = h & 1023u;
    float v;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);           // subnormal
    else if (e == 31) v = m ? 0.f : 65504.f;                         // NaN -> 0, +/-inf -> clipped
    else v = std::ldexp(static_cast<float>(m | 1024u), static_cast<int>(e) - 25);
    return s ? -v : v;
}
uint8_t Saturate(double v) {
    if (!(v > 0.0)) return 0;
    if (v >= 1.0) return 255;
    return static_cast<uint8_t>(v * 255.0 + 0.5);
}
double LinearToSrgb(double c) {
    return c <= 0.0031308 ? 12.92 * c : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
}
inline uint32_t Load32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, sizeof(v)); return v; }
inline uint16_t Load16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, sizeof(v)); return v; }
inline uint8_t Ten(uint32_t v) { return static_cast<uint8_t>((v & 1023u) >> 2); }
} // namespace

bool CalcBgrBytes(int w, int h, size_t& rowBytes, size_t& totalBytes) {
    rowBytes = totalBytes = 0;
    if (w <= 0 || h <= 0 || w > 32768 || h > 32768) return false;
    const size_t sw = static_cast<size_t>(w);
    const size_t sh = static_cast<size_t>(h);
    if (sw > (std::numeric_limits<size_t>::max)() / 3) return false;
    rowBytes = sw * 3;
    if (sh > (std::numeric_limits<size_t>::max)() / rowBytes) return false;
    totalBytes = rowBytes * sh;
    return totalBytes <= static_cast<size_t>((std::numeric_limits<uint32_t>::max)());
}

size_t BppOf(PF pf) {
    switch (pf) {
    case PF::RGBA16F: case PF::RGBA16F_SRGB: return 8;
    case PF::BGR565: return 2;
    case PF::BGR24: return 3;
    default: return 4;
    }
}

bool Frame::alloc(int W, int H) {
    size_t row = 0, bytes = 0;
    if (!CalcBgrBytes(W, H, row, bytes)) return false;
    bgr.resize(bytes); w = W; h = H;
    return true;
}

void InitLut() {
    for (uint32_t i = 0; i < 65536; ++i) {
        const double v = HalfToFloat(static_cast<uint16_t>(i));
        g_halfEncodedToByte[i] = Saturate(v);
        g_halfLinearToSrgb[i] = (v > 0.0 && v < 1.0) ? Saturate(LinearToSrgb(v)) : Saturate(v);
    }
    for (int i = 0; i < 256; ++i) {
        const int v = static_cast<int>(std::lround((i - 16) * 255.0 / 219.0));
        g_limitedToFull[i] = static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
}

void Convert(PF pf, const uint8_t* src, size_t pitch, int w, int h, uint8_t* dst, bool flipY) {
    const size_t outRow = static_cast<size_t>(w) * 3;
    for (int y = 0; y < h; y++) {
        const uint8_t* s = src + static_cast<size_t>(flipY ? (h - 1 - y) : y) * pitch;
        uint8_t* d = dst + static_cast<size_t>(y) * outRow;
        switch (pf) {
        case PF::BGR24:
            std::memcpy(d, s, outRow);
            break;
        case PF::BGRA8:
            for (int x = 0; x < w; x++, s += 4, d += 3) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
            break;
        case PF::RGBA8:
            for (int x = 0; x < w; x++, s += 4, d += 3) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; }
            break;
        case PF::RGB10A2:          // R in bits 0..9 (DXGI R10G10B10A2, Vulkan A2B10G10R10)
            for (int x = 0; x < w; x++, s += 4, d += 3) { const uint32_t v = Load32(s); d[2] = Ten(v); d[1] = Ten(v >> 10); d[0] = Ten(v >> 20); }
            break;
        case PF::D9_A2R10G10B10:   // B in bits 0..9 (D3D9 A2R10G10B10, Vulkan A2R10G10B10)
            for (int x = 0; x < w; x++, s += 4, d += 3) { const uint32_t v = Load32(s); d[0] = Ten(v); d[1] = Ten(v >> 10); d[2] = Ten(v >> 20); }
            break;
        case PF::RGBA16F:          // linear light: sRGB transfer applied, values above 1.0 clipped
            for (int x = 0; x < w; x++, s += 8, d += 3) {
                d[2] = g_halfLinearToSrgb[Load16(s)]; d[1] = g_halfLinearToSrgb[Load16(s + 2)]; d[0] = g_halfLinearToSrgb[Load16(s + 4)];
            }
            break;
        case PF::RGBA16F_SRGB:     // values already carry the sRGB transfer
            for (int x = 0; x < w; x++, s += 8, d += 3) {
                d[2] = g_halfEncodedToByte[Load16(s)]; d[1] = g_halfEncodedToByte[Load16(s + 2)]; d[0] = g_halfEncodedToByte[Load16(s + 4)];
            }
            break;
        case PF::BGR565:
            for (int x = 0; x < w; x++, s += 2, d += 3) {
                const uint16_t v = Load16(s);
                d[2] = static_cast<uint8_t>(((v >> 11) & 31) * 255 / 31);
                d[1] = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63);
                d[0] = static_cast<uint8_t>((v & 31) * 255 / 31);
            }
            break;
        }
    }
}

void ExpandLimitedRange(uint8_t* bgr, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) bgr[i] = g_limitedToFull[bgr[i]];
}
