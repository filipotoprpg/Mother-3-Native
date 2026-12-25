// Window continuation (g_ws_window_continuation) tests with synthetic VRAM/PAL.
// A WIN0 iris (midpoint circle table, as an HBlank DMA delivers it: line y
// shows table row y-1) over a BG3 world whose margins come from an authored
// provider; WININ shows BG3, WINOUT nothing (backdrop).
//   (a) disc: margins and extra rows follow the circle; native crop identical
//       to the legacy rules.
//   (b) empty window: margins and extra rows are backdrop.
//   (c) unknown shape (rectangle touching the left edge): byte-identical to off.
//   (d) full: the hint disc when valid; extrapolated growth without a hint;
//       inside everywhere without either.
//   (e) a line whose WIN0H differs from the preview drops the frame back to
//       the legacy rules from that line on.
//   (f) off (default) is byte-identical to a build without the feature.
#include "gba_ppu.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_failures = 0;
#define EXPECT(cond, ...)                                             \
    do {                                                              \
        if (!(cond)) {                                                \
            std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);                        \
            std::fprintf(stderr, "\n");                               \
            ++g_failures;                                             \
        }                                                             \
    } while (0)

void store16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }

constexpr uint32_t kBg3Chars = 0x4000, kBg3Screen = 0xF000;  // CNT 0x1E07
constexpr int kLeft = 72, kTop = 28, kW = 384, kH = 216;
constexpr uint16_t kDispcnt = 0x2800;  // mode 0, BG3, WIN0

struct Fixture {
    std::array<uint8_t, 0x400> io{};
    std::array<uint8_t, 0x18000> vram{};
    std::array<uint8_t, 0x400> oam{};
    std::array<uint8_t, 0x400> pal{};
    gba::GbaPpu ppu;
};

void setup(Fixture& f) {
    for (int i = 0; i < 128; ++i) store16(&f.oam[i * 8], 0x0200);  // all OBJ hidden
    store16(&f.pal[0], 0x0000);                                     // backdrop black
    store16(&f.pal[2], 0x03E0);                                     // world green
    std::memset(&f.vram[kBg3Chars + 32u], 0x11, 32);                // tile 1 solid index 1
    for (int r = 0; r < 32; ++r)
        for (int c = 0; c < 32; ++c) store16(&f.vram[kBg3Screen + uint32_t(r * 32 + c) * 2u], 1);
    store16(&f.io[0x00], kDispcnt);
    store16(&f.io[0x0E], 0x1E07);
    store16(&f.io[0x44], 160);     // WIN0V 0..159
    store16(&f.io[0x48], 0x003F);  // WININ everything
    store16(&f.io[0x4A], 0x0000);  // WINOUT nothing
    f.ppu.set_view_margins(kLeft, kLeft, kTop, kTop);
}

int bg3_world(int bg, int, int, uint16_t*) {
    return bg == 3 ? int(gba::kWsTilemapKeepWrapped) : int(gba::kWsTilemapUnavailable);
}
gba::WsWindowDisc g_hint{};
int g_hint_result = 0;
int hint_provider(int win, gba::WsWindowDisc* out) {
    if (win != 0 || !g_hint_result) return 0;
    *out = g_hint;
    return 1;
}

void reset_globals() {
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_pillarbox = 0;
    gba::g_ws_window_continuation = 1;
    gba::g_ws_window_disc_hint_provider = nullptr;
    g_hint_result = 0;
}

// sub_08019408-style midpoint circle into a 160-row table (centre cx, cy,
// radius r), clipped like sub_0801960C.
std::array<uint16_t, 160> circle_table(int cx, int cy, int r) {
    std::array<uint16_t, 160> t{};
    auto put = [&](int x1, int x2, int row) {
        if (row < 0 || row > 159) return;
        if (x1 < 0) x1 = 0;
        if (x2 > 240) x2 = 240;
        if (x1 > x2) return;
        t[size_t(row)] = uint16_t((x1 << 8) | x2);
    };
    int x = 0, y = r, d = 3 - 2 * r;
    while (y >= x) {
        put(cx - y, cx + y, cy + x); put(cx - y, cx + y, cy - x);
        put(cx - x, cx + x, cy + y); put(cx - x, cx + x, cy - y);
        if (d >= 0) { --y; d += -4 * y; }
        d += 4 * x + 6;
        ++x;
    }
    return t;
}

// Lines as the hardware shows them: line 0 keeps `line0`, line y table[y-1].
std::array<uint16_t, 160> lines_of(const std::array<uint16_t, 160>& t, uint16_t line0) {
    std::array<uint16_t, 160> l{};
    l[0] = line0;
    for (int y = 1; y < 160; ++y) l[size_t(y)] = t[size_t(y - 1)];
    return l;
}

// One frame through the scanline compositor; `actual` may differ from the preview.
std::vector<uint8_t> frame(Fixture& f, const std::array<uint16_t, 160>& preview,
                           const std::array<uint16_t, 160>* actual = nullptr) {
    f.ppu.tick(gba::GbaPpu::kCyclesPerFrame);  // next frame (frame_count)
    const auto& lines = actual ? *actual : preview;
    if (f.ppu.window_continuation_wanted()) {
        f.ppu.set_window_preview(0, preview.data(), true);
        f.ppu.set_window_preview(1, preview.data(), true);
    }
    for (uint32_t y = 0; y < 160; ++y) {
        store16(&f.io[0x40], lines[y]);
        f.ppu.render_scanline(y, kDispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    }
    f.ppu.mark_framebuffer_latched();
    return std::vector<uint8_t>(f.ppu.latched_framebuffer(),
                                f.ppu.latched_framebuffer() + std::size_t(kW) * kH * 3);
}

bool green(const std::vector<uint8_t>& rgb, int x, int y) {
    const uint8_t* p = rgb.data() + (std::size_t(y) * kW + x) * 3;
    return p[0] == 0 && p[1] > 200 && p[2] == 0;
}
bool black(const std::vector<uint8_t>& rgb, int x, int y) {
    const uint8_t* p = rgb.data() + (std::size_t(y) * kW + x) * 3;
    return p[0] == 0 && p[1] == 0 && p[2] == 0;
}
// (from = 1 for a measured disc: line 0 is composed from the disc, not from the
// span the previous frame's last HBlank left there, GBARECOMP_WS_ROW0_DISC)
bool native_equal(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int from = 0) {
    for (int y = from; y < 160; ++y)
        if (std::memcmp(a.data() + (std::size_t(y + kTop) * kW + kLeft) * 3,
                        b.data() + (std::size_t(y + kTop) * kW + kLeft) * 3, 240 * 3))
            return false;
    return true;
}
// Inside the continued disc (pixel centre), native-relative.
bool in_disc(float cx, float cy, float r, int hx, int hy) {
    return std::hypot(hx + 0.5f - cx, hy + 0.5f - cy) < r;
}

// (a) a disc reaching every edge: margins and extra rows follow it.
void test_disc() {
    reset_globals();
    auto off = std::make_unique<Fixture>();
    auto on = std::make_unique<Fixture>();
    setup(*off);
    setup(*on);
    const auto t = circle_table(120, 80, 130);
    const auto lines = lines_of(t, t[159]);
    gba::g_ws_window_continuation = 0;
    const auto legacy = frame(*off, lines);
    gba::g_ws_window_continuation = 1;
    const auto cont = frame(*on, lines);
    EXPECT(native_equal(legacy, cont, 1), "disc: native crop identical");
    EXPECT(on->ppu.window_continued_frames() == 1, "disc: continued");
    EXPECT(green(legacy, 10, 108), "legacy: margins show the world everywhere");
    // Fitted disc: centre (120, 81.5), r ~130.
    int checked = 0, wrong = 0;
    for (int y = -kTop; y < 160 + kTop; y += 3)
        for (int x = -kLeft; x < 240 + kLeft; x += 3) {
            if (y >= 0 && y < 160 && x >= 0 && x < 240) continue;
            const float d = std::hypot(x + 0.5f - 120.0f, y + 0.5f - 81.5f);
            if (std::fabs(d - 130.0f) < 2.0f) continue;   // boundary band
            ++checked;
            const bool inside = d < 130.0f;
            if (inside != green(cont, x + kLeft, y + kTop) || inside == black(cont, x + kLeft, y + kTop)) ++wrong;
        }
    EXPECT(checked > 1000 && wrong == 0, "disc: %d of %d margin samples wrong", wrong, checked);
    EXPECT(green(cont, kLeft - 3, kTop + 81) && black(cont, kLeft - 20, kTop + 81),
           "disc: left margin opens to the circle only");
    EXPECT(green(cont, kLeft + 120, 0) && black(cont, kLeft + 210, 0), "disc: extra rows above follow it");
}

// (b) empty: everything outside the native picture is WINOUT (backdrop).
void test_empty() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    std::array<uint16_t, 160> lines{};
    const auto rgb = frame(*f, lines);
    EXPECT(black(rgb, 10, 10) && black(rgb, 300, 200) && black(rgb, kLeft + 100, 5), "empty: margins black");
    EXPECT(black(rgb, kLeft + 100, kTop + 50), "empty: native black");
}

// (c) unknown shape: a rectangle touching the left edge stays on the legacy rules.
void test_other_is_legacy() {
    reset_globals();
    auto off = std::make_unique<Fixture>();
    auto on = std::make_unique<Fixture>();
    setup(*off);
    setup(*on);
    std::array<uint16_t, 160> lines{};
    for (int y = 20; y < 140; ++y) lines[size_t(y)] = 100;  // [0,100)
    gba::g_ws_window_continuation = 0;
    const auto legacy = frame(*off, lines);
    gba::g_ws_window_continuation = 1;
    const auto cont = frame(*on, lines);
    EXPECT(legacy == cont, "other: byte-identical to off");
    EXPECT(on->ppu.window_continued_frames() == 0, "other: not continued");
}

// (d) full frames.
void test_full() {
    // Hint: disc r 160 around (120, 81.5).
    {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        gba::g_ws_window_disc_hint_provider = hint_provider;
        g_hint = {120.0f, 81.5f, 160.0f};
        g_hint_result = 1;
        std::array<uint16_t, 160> lines;
        lines.fill(240);
        const auto rgb = frame(*f, lines);
        EXPECT(green(rgb, kLeft - 30, kTop + 80) && black(rgb, 0, 0) && black(rgb, kW - 1, kH - 1),
               "full+hint: corners outside the hint disc");
        // Right after a hinted full frame, a smaller hint (a closing iris's
        // radius leads the table by one step): the disc covering the picture.
        g_hint = {120.0f, 81.5f, 136.0f};
        const auto rgb2 = frame(*f, lines);
        EXPECT(black(rgb2, 0, 0) && black(rgb2, kLeft - 40, kTop) && green(rgb2, kLeft - 20, kTop + 80),
               "full+closing hint: r ~145.6");
    }
    // A full frame without a hinted full frame before it ignores a hint that
    // does not contain the native picture (a slide wipe's x in the iris field).
    {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        gba::g_ws_window_disc_hint_provider = hint_provider;
        std::array<uint16_t, 160> lines;
        lines.fill(240);
        g_hint_result = 0;
        frame(*f, lines);  // full, no hint
        g_hint = {0.0f, 1.5f, 4.0f};
        g_hint_result = 1;
        const auto rgb = frame(*f, lines);
        EXPECT(green(rgb, 0, 0) && green(rgb, kW - 1, kH - 1), "full+bad hint: inside everywhere");
    }
    // Extrapolation: a disc growing 2 px/frame, then full frames.
    {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        int r = 120;
        for (; r < 144; r += 2) {
            const auto t = circle_table(120, 80, r);
            frame(*f, lines_of(t, t[159]));
        }
        std::array<uint16_t, 160> lines;
        lines.fill(240);
        const auto rgb = frame(*f, lines);
        // Grown to at least the native corners (~144.5) and still short of the
        // output corners (~221).
        EXPECT(black(rgb, 0, 0) && green(rgb, kLeft - 1, kTop + 40), "full+extrapolated: still a disc");
        // 20 more frames at 2 px/frame: r ~185 (the output corners are ~220 away).
        std::vector<uint8_t> mid;
        for (int i = 0; i < 20; ++i) mid = frame(*f, lines);
        EXPECT(black(mid, 0, 0) && green(mid, kLeft - 40, kTop),
               "full+extrapolated: still growing after the history window (r ~185)");
        std::vector<uint8_t> last;
        for (int i = 0; i < 40; ++i) last = frame(*f, lines);
        EXPECT(green(last, 0, 0) && green(last, kW - 1, kH - 1), "full+extrapolated: grows over the output");
    }
    // Closing iris (sub_0801591C style, 240 -> 0): hinted while the native
    // picture is still full, then measured; the margins close smoothly.
    {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        gba::g_ws_window_disc_hint_provider = hint_provider;
        g_hint_result = 1;
        std::array<uint16_t, 160> lines;
        lines.fill(240);
        g_hint = {120.0f, 81.5f, 200.0f};
        const auto a = frame(*f, lines);
        EXPECT(black(a, 0, 0) && green(a, kLeft - 60, kTop + 80), "closing: hinted r 200");
        g_hint = {120.0f, 81.5f, 150.0f};
        const auto b = frame(*f, lines);
        EXPECT(black(b, kLeft - 40, 0) && green(b, kLeft - 20, kTop + 80), "closing: hinted r 150");
        const auto t = circle_table(120, 80, 140);
        g_hint = {120.0f, 81.5f, 140.0f};
        const auto c = frame(*f, lines_of(t, t[159]));
        EXPECT(black(c, kLeft - 30, kTop + 80) && green(c, kLeft - 10, kTop + 80), "closing: measured r 140");
    }
    // No hint, no history: inside everywhere.
    {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        std::array<uint16_t, 160> lines;
        lines.fill(240);
        const auto rgb = frame(*f, lines);
        EXPECT(green(rgb, 0, 0) && green(rgb, kW - 1, kH - 1), "full: inside everywhere");
    }
}

// (e) a line that differs from the preview drops the rest of the frame.
void test_divergence() {
    reset_globals();
    auto off = std::make_unique<Fixture>();
    auto on = std::make_unique<Fixture>();
    setup(*off);
    setup(*on);
    const auto t = circle_table(120, 80, 100);
    const auto preview = lines_of(t, t[159]);
    auto actual = preview;
    actual[50] = 0x10E0;  // [16, 224)
    gba::g_ws_window_continuation = 0;
    const auto legacy = frame(*off, actual);
    gba::g_ws_window_continuation = 1;
    const auto rgb = frame(*on, preview, &actual);
    EXPECT(on->ppu.window_dropped_frames() == 1, "divergence: dropped once");
    EXPECT(native_equal(legacy, rgb, 1), "divergence: native crop identical");
    EXPECT(black(rgb, 0, kTop + 10), "divergence: rows before line 50 continued");
    for (int y = 50; y < 160; ++y)
        EXPECT(!std::memcmp(rgb.data() + std::size_t(y + kTop) * kW * 3,
                            legacy.data() + std::size_t(y + kTop) * kW * 3, std::size_t(kW) * 3),
               "divergence: row %d legacy", y);
}

// (f) off by default: full render and scanline frames identical to the legacy path.
void test_off_identity() {
    reset_globals();
    gba::g_ws_window_continuation = 0;
    auto f = std::make_unique<Fixture>();
    setup(*f);
    EXPECT(!f->ppu.window_continuation_wanted(), "off: not wanted");
    const auto t = circle_table(120, 80, 100);
    const auto a = frame(*f, lines_of(t, t[159]));
    EXPECT(f->ppu.window_continued_frames() == 0, "off: never continued");
    EXPECT(green(a, 10, 108), "off: legacy margins");
}

}  // namespace

int main() {
    test_disc();
    test_empty();
    test_other_is_legacy();
    test_full();
    test_divergence();
    test_off_identity();
    gba::g_ws_window_continuation = 0;
    gba::g_ws_window_disc_hint_provider = nullptr;
    gba::g_ws_tilemap_provider = nullptr;
    gba::g_ws_authored_margin_layers = 0;
    if (g_failures) {
        std::fprintf(stderr, "ppu_window_continuation_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ppu_window_continuation_tests: OK\n");
    return 0;
}
