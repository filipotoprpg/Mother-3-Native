// present_filter_test.cpp — RunOptions::present_filter contract
// (src/runtime/present_filter.h): the filter works on a copy, the original
// frame is never written, null/declining filters present the original buffer
// byte-identically, and the native origin/frame/screenshot fields reach the
// filter unchanged.

#include "present_filter.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int failures = 0;
#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

gbarecomp::PresentFilterInfo g_seen;
int g_calls = 0;

// Paints the native picture's top-left pixel and a pixel of the margin.
bool paint(std::uint8_t* rgb, std::uint32_t w, std::uint32_t h,
           const gbarecomp::PresentFilterInfo* info) {
    ++g_calls;
    g_seen = *info;
    if (w < 2 || h < 2) return false;
    std::uint8_t* p = rgb + (static_cast<std::size_t>(info->native_top) * w + info->native_left) * 3;
    p[0] = 1; p[1] = 2; p[2] = 3;
    rgb[0] = 0xAA;
    return true;
}

// Scribbles over the copy, then declines: nothing it wrote may be presented.
bool decline(std::uint8_t* rgb, std::uint32_t w, std::uint32_t h,
             const gbarecomp::PresentFilterInfo*) {
    ++g_calls;
    std::memset(rgb, 0x55, static_cast<std::size_t>(w) * h * 3);
    return false;
}

std::vector<std::uint8_t> frame(std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> f(static_cast<std::size_t>(w) * h * 3);
    for (std::size_t i = 0; i < f.size(); ++i) f[i] = static_cast<std::uint8_t>(i * 7 + 3);
    return f;
}

}  // namespace

int main() {
    using gbarecomp::apply_present_filter;
    gbarecomp::PresentFilterInfo info;
    info.frame_count = 1234;
    info.native_left = 72;
    info.native_top = 28;

    // Null filter: the original pointer, no copy, no call.
    {
        auto f = frame(384, 216);
        const auto before = f;
        std::vector<std::uint8_t> scratch;
        g_calls = 0;
        const std::uint8_t* out = apply_present_filter(nullptr, f.data(), 384, 216, info, &scratch);
        CHECK(out == f.data());
        CHECK(scratch.empty());
        CHECK(f == before);
        CHECK(g_calls == 0);
        gbarecomp::RunOptions opts;
        CHECK(opts.present_filter == nullptr);   // default off
    }
    // Painting filter: the presented buffer is the copy; the canonical frame
    // is byte-identical afterwards; info reaches the filter.
    {
        auto f = frame(384, 216);
        const auto before = f;
        std::vector<std::uint8_t> scratch;
        g_calls = 0;
        const std::uint8_t* out = apply_present_filter(paint, f.data(), 384, 216, info, &scratch);
        CHECK(g_calls == 1);
        CHECK(out == scratch.data());
        CHECK(out != f.data());
        CHECK(f == before);
        CHECK(g_seen.frame_count == 1234 && g_seen.native_left == 72 && g_seen.native_top == 28);
        CHECK(!g_seen.screenshot);
        const std::size_t o = (28u * 384u + 72u) * 3u;
        CHECK(out[o] == 1 && out[o + 1] == 2 && out[o + 2] == 3);
        CHECK(out[0] == 0xAA);
        // Everything the filter did not paint equals the frame.
        std::size_t diff = 0;
        for (std::size_t i = 0; i < f.size(); ++i) diff += out[i] != f[i];
        CHECK(diff <= 4);
    }
    // Declining filter: the original pointer, whatever it wrote to the copy.
    {
        auto f = frame(240, 160);
        const auto before = f;
        std::vector<std::uint8_t> scratch;
        g_calls = 0;
        const std::uint8_t* out = apply_present_filter(decline, f.data(), 240, 160, info, &scratch);
        CHECK(g_calls == 1);
        CHECK(out == f.data());
        CHECK(f == before);
    }
    // Screenshot flag and a size change reuse the scratch buffer safely.
    {
        auto f = frame(240, 160);
        std::vector<std::uint8_t> scratch(10, 0);
        gbarecomp::PresentFilterInfo s;
        s.screenshot = true;
        const std::uint8_t* out = apply_present_filter(paint, f.data(), 240, 160, s, &scratch);
        CHECK(g_seen.screenshot);
        CHECK(scratch.size() == 240u * 160u * 3u);
        // Native at 0,0: the origin pixel (1,2,3) then the margin byte 0xAA.
        CHECK(out == scratch.data() && out[0] == 0xAA && out[1] == 2 && out[2] == 3);
    }
    // Degenerate input never calls the filter.
    {
        std::vector<std::uint8_t> scratch;
        g_calls = 0;
        CHECK(apply_present_filter(paint, nullptr, 240, 160, info, &scratch) == nullptr);
        auto f = frame(240, 160);
        CHECK(apply_present_filter(paint, f.data(), 0, 160, info, &scratch) == f.data());
        CHECK(apply_present_filter(paint, f.data(), 240, 160, info, nullptr) == f.data());
        CHECK(g_calls == 0);
    }
    if (failures) {
        std::fprintf(stderr, "present_filter_tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("present_filter_tests: OK\n");
    return 0;
}
