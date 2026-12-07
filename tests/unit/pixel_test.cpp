// Portable unit tests for src/hook/pixel_format.cpp (pixel conversion to BGR24).
#include "hook/pixel_format.h"
#include <cstdio>
#include <cstring>
#include <vector>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static std::vector<uint8_t> Run(PF pf, const void* px, size_t bytesPerPixel, int w = 1, int h = 1, bool flip = false) {
    std::vector<uint8_t> out((size_t)w * h * 3, 0xEE);
    Convert(pf, static_cast<const uint8_t*>(px), bytesPerPixel * (size_t)w, w, h, out.data(), flip);
    return out;
}
static bool Bgr(const std::vector<uint8_t>& v, uint8_t b, uint8_t g, uint8_t r, size_t at = 0) {
    return v[at * 3] == b && v[at * 3 + 1] == g && v[at * 3 + 2] == r;
}

int main() {
    InitLut();
    size_t row = 0, total = 0;
    CHECK(CalcBgrBytes(1920, 1080, row, total) && row == 5760 && total == 5760u * 1080u);
    CHECK(!CalcBgrBytes(0, 10, row, total));
    CHECK(!CalcBgrBytes(32769, 10, row, total));
    CHECK(BppOf(PF::BGRA8) == 4 && BppOf(PF::RGBA16F) == 8 && BppOf(PF::BGR565) == 2 && BppOf(PF::BGR24) == 3);

    { const uint8_t p[4] = { 10, 20, 30, 255 }; CHECK(Bgr(Run(PF::BGRA8, p, 4), 10, 20, 30)); }
    { const uint8_t p[4] = { 10, 20, 30, 255 }; CHECK(Bgr(Run(PF::RGBA8, p, 4), 30, 20, 10)); }
    { // R=1023, G=512, B=0 with R in the low bits
        const uint32_t v = 1023u | (512u << 10) | (0u << 20) | (3u << 30);
        CHECK(Bgr(Run(PF::RGB10A2, &v, 4), 0, 128, 255));
    }
    { // B=1023, G=512, R=0 with B in the low bits
        const uint32_t v = 1023u | (512u << 10) | (0u << 20);
        CHECK(Bgr(Run(PF::D9_A2R10G10B10, &v, 4), 255, 128, 0));
    }
    { const uint16_t white = 0xFFFF, red = 0xF800; CHECK(Bgr(Run(PF::BGR565, &white, 2), 255, 255, 255)); CHECK(Bgr(Run(PF::BGR565, &red, 2), 0, 0, 255)); }
    { // FP16 linear: 1.0 -> 255, 0.5 -> sRGB 188, 0 -> 0
        const uint16_t p[4] = { 0x3C00, 0x3800, 0x0000, 0x3C00 };
        CHECK(Bgr(Run(PF::RGBA16F, p, 8), 0, 188, 255));
    }
    { // FP16 already encoded: 0.5 -> 128
        const uint16_t p[4] = { 0x3800, 0x3800, 0x3800, 0x3C00 };
        CHECK(Bgr(Run(PF::RGBA16F_SRGB, p, 8), 128, 128, 128));
    }
    { // negative -> 0, +inf -> 255, NaN -> 0
        const uint16_t p[4] = { 0xBC00, 0x7C00, 0x7E00, 0x3C00 };
        CHECK(Bgr(Run(PF::RGBA16F, p, 8), 0, 255, 0));
    }
    { // flipY reads the source bottom-up
        const uint8_t p[2][4] = { { 1, 2, 3, 0 }, { 4, 5, 6, 0 } };
        const std::vector<uint8_t> v = Run(PF::BGRA8, p, 4, 1, 2, true);
        CHECK(Bgr(v, 4, 5, 6, 0) && Bgr(v, 1, 2, 3, 1));
    }
    { // pitch larger than the row
        const uint8_t p[2][8] = { { 1, 2, 3, 0, 9, 9, 9, 9 }, { 4, 5, 6, 0, 9, 9, 9, 9 } };
        std::vector<uint8_t> out(6);
        Convert(PF::BGRA8, &p[0][0], 8, 1, 2, out.data());
        CHECK(Bgr(out, 1, 2, 3, 0) && Bgr(out, 4, 5, 6, 1));
    }
    { uint8_t v[4] = { 16, 235, 126, 0 }; ExpandLimitedRange(v, 4); CHECK(v[0] == 0 && v[1] == 255 && v[2] == 128 && v[3] == 0); }
    { Frame f; CHECK(f.alloc(4, 3) && f.bgr.size() == 36); CHECK(!f.alloc(-1, 3)); }

    if (g_failures) { std::printf("%d pixel test(s) failed\n", g_failures); return 1; }
    std::printf("All pixel conversion tests passed\n");
    return 0;
}
