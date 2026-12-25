// Expanded-view screen-effect hooks with synthetic VRAM/PAL:
//   (a) g_ws_native_stale_provider: the listed native edge columns (or a
//       whole row) of a BG take the tilemap provider's entry; Unavailable or
//       KeepWrapped keep the hardware pixel; everything else of the native
//       picture is unchanged; nullptr is byte-identical.
//   (b) g_ws_uniform_native_fill: a pillarboxed frame whose native picture is
//       one colour fills the output with it (scanline latch and full render);
//       a picture with two colours keeps the black bars; off keeps them too;
//       margins that are not pillarboxed are never touched.
//   (c) g_ws_line_override_provider: a row's window control reveals a layer
//       the window hides there; a scroll override equals the same register
//       write; a provider that declines is byte-identical to none; the
//       provider sees full_render in a full render() only.
//   (d) split override: a vertical edge across the whole output (margins,
//       extra rows and native columns), full render identical.
//   (e) g_ws_late_commit_provider: rows composed before a mid-frame commit
//       (and the rows above the native picture) are recomposed at VBlank with
//       the committed row's registers and the final VRAM; refused after an
//       HBlank DMA or for a non-mode-0 row; never asked at native size;
//       a declining provider is byte-identical.
#include "gba_ppu.h"

#include <array>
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
constexpr uint16_t kDispcnt = 0x0800;  // mode 0, BG3

struct Fixture {
    std::array<uint8_t, 0x400> io{};
    std::array<uint8_t, 0x18000> vram{};
    std::array<uint8_t, 0x400> oam{};
    std::array<uint8_t, 0x400> pal{};
    gba::GbaPpu ppu;
};

// Tile 1 = colour 1 (green, "the hardware ring"), tile 2 = colour 2 (red,
// "the room map").
void setup(Fixture& f, uint16_t dispcnt = kDispcnt) {
    for (int i = 0; i < 128; ++i) store16(&f.oam[i * 8], 0x0200);  // all OBJ hidden
    store16(&f.pal[0], 0x0000);
    store16(&f.pal[2], 0x03E0);
    store16(&f.pal[4], 0x001F);
    std::memset(&f.vram[kBg3Chars + 32u], 0x11, 32);
    std::memset(&f.vram[kBg3Chars + 64u], 0x22, 32);
    for (int r = 0; r < 32; ++r)
        for (int c = 0; c < 32; ++c) store16(&f.vram[kBg3Screen + uint32_t(r * 32 + c) * 2u], 1);
    store16(&f.io[0x00], dispcnt);
    store16(&f.io[0x0E], 0x1E07);
    f.ppu.set_view_margins(kLeft, kLeft, kTop, kTop);
}

int g_provider_action = gba::kWsTilemapReplace;
int map_provider(int bg, int, int, uint16_t* e) {
    if (bg != 3) return gba::kWsTilemapUnavailable;
    *e = 2;
    return g_provider_action;
}
int g_stale_left = 0, g_stale_right = 0, g_stale_row = -1;
int stale_provider(int bg, int y, int* left, int* right) {
    if (bg != 3) return 0;
    *left = y == g_stale_row ? 240 : g_stale_left;
    *right = y == g_stale_row ? 0 : g_stale_right;
    return *left || *right;
}

void reset_globals() {
    gba::g_ws_tilemap_provider = map_provider;
    gba::g_ws_native_stale_provider = nullptr;
    gba::g_ws_uniform_native_fill = 0;
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_pillarbox = 0;
    g_provider_action = gba::kWsTilemapReplace;
    g_stale_left = g_stale_right = 0;
    g_stale_row = -1;
}

std::vector<uint8_t> frame(Fixture& f, uint16_t dispcnt = kDispcnt) {
    f.ppu.tick(gba::GbaPpu::kCyclesPerFrame);
    for (uint32_t y = 0; y < 160; ++y)
        f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    f.ppu.mark_framebuffer_latched();
    return std::vector<uint8_t>(f.ppu.latched_framebuffer(),
                                f.ppu.latched_framebuffer() + std::size_t(kW) * kH * 3);
}
std::vector<uint8_t> full(Fixture& f, uint16_t dispcnt = kDispcnt) {
    std::vector<uint8_t> rgb(std::size_t(kW) * kH * 3);
    f.ppu.render(rgb.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    return rgb;
}
const uint8_t* at(const std::vector<uint8_t>& rgb, int x, int y) {
    return rgb.data() + (std::size_t(y) * kW + x) * 3;
}
bool is(const std::vector<uint8_t>& rgb, int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    const uint8_t* p = at(rgb, x, y);
    return p[0] == r && p[1] == g && p[2] == b;
}
bool green(const std::vector<uint8_t>& rgb, int x, int y) { const uint8_t* p = at(rgb, x, y); return p[0] == 0 && p[1] > 200 && p[2] == 0; }
bool red(const std::vector<uint8_t>& rgb, int x, int y) { const uint8_t* p = at(rgb, x, y); return p[0] > 200 && p[1] == 0 && p[2] == 0; }

// (a) stale native columns / rows
void test_native_stale() {
    reset_globals();
    auto base = std::make_unique<Fixture>();
    setup(*base);
    const auto plain = frame(*base);
    EXPECT(green(plain, kLeft, kTop + 5) && green(plain, kLeft + 239, kTop + 5), "plain: native is the ring");
    EXPECT(red(plain, kLeft - 1, kTop + 5), "plain: margins from the provider");

    // nullptr: byte-identical.
    auto same = std::make_unique<Fixture>();
    setup(*same);
    EXPECT(frame(*same) == plain, "no stale provider: identical");

    // 3 columns left, 2 right, and the whole of row 40.
    gba::g_ws_native_stale_provider = stale_provider;
    g_stale_left = 3; g_stale_right = 2; g_stale_row = 40;
    auto f = std::make_unique<Fixture>();
    setup(*f);
    const auto s = frame(*f);
    int wrong = 0, changed = 0;
    for (int y = 0; y < 160; ++y)
        for (int x = 0; x < 240; ++x) {
            const bool stale = y == 40 || x < 3 || x >= 238;
            if (stale ? !red(s, kLeft + x, kTop + y) : !green(s, kLeft + x, kTop + y)) ++wrong;
            if (std::memcmp(at(s, kLeft + x, kTop + y), at(plain, kLeft + x, kTop + y), 3)) ++changed;
        }
    EXPECT(wrong == 0, "stale: %d native pixels wrong", wrong);
    EXPECT(changed == 160 * 5 + 235, "stale: %d native pixels changed", changed);
    // Margins and extra rows unchanged.
    bool margins_same = true;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            if (x >= kLeft && x < kLeft + 240 && y >= kTop && y < kTop + 160) continue;
            if (std::memcmp(at(s, x, y), at(plain, x, y), 3)) margins_same = false;
        }
    EXPECT(margins_same, "stale: margins unchanged");
    // The full render path does the same.
    EXPECT(full(*f) == s, "stale: full render equals the scanline frame");

    // Unavailable / KeepWrapped keep the hardware pixel.
    for (int action : {int(gba::kWsTilemapUnavailable), int(gba::kWsTilemapKeepWrapped)}) {
        g_provider_action = action;
        auto k = std::make_unique<Fixture>();
        setup(*k);
        const auto u = frame(*k);
        bool native_same = true;
        for (int y = 0; y < 160; ++y)
            if (std::memcmp(at(u, kLeft, kTop + y), at(plain, kLeft, kTop + y), 240 * 3)) native_same = false;
        EXPECT(native_same, "stale with action %d: native unchanged", action);
    }
    reset_globals();
}

// (b) uniform native picture under the pillarbox
void test_uniform_fill() {
    reset_globals();
    gba::g_ws_pillarbox = 1;
    gba::g_ws_uniform_native_fill = 0;
    // Native picture: BG3 everywhere in a white palette entry (a palette fade
    // to white), backdrop black.
    auto white_bg = [&](Fixture& f) {
        store16(&f.pal[2], 0x7FFF);   // the ring tile is white, backdrop black
        store16(&f.pal[0], 0x0000);
    };
    // Off: black bars beside a white picture.
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        white_bg(*f);
        const auto a = frame(*f);
        EXPECT(is(a, kLeft + 10, kTop + 10, 255, 255, 255), "off: native white");
        EXPECT(is(a, 5, 100, 0, 0, 0) && is(a, 200, 5, 0, 0, 0), "off: pillarbox black");
    }
    gba::g_ws_uniform_native_fill = 1;
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        white_bg(*f);
        const auto a = frame(*f);
        bool all_white = true;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x)
                if (!is(a, x, y, 255, 255, 255)) all_white = false;
        EXPECT(all_white, "fill: whole output white");
        EXPECT(full(*f) == a, "fill: full render equals the scanline frame");
    }
    // Two colours on the edge: bars stay black. (Round 10: an edge column that
    // is >= 97% one colour fills, so the red tile sits on the left edge
    // itself, 8 of its 160 pixels, white-red-white: not a band either.)
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        white_bg(*f);
        store16(&f->vram[kBg3Screen + uint32_t(5 * 32 + 0) * 2u], 2);   // one red tile on the left edge
        const auto a = frame(*f);
        EXPECT(is(a, 5, 100, 0, 0, 0), "two colours: bars black");
        EXPECT(full(*f) == a, "two colours: full render equals the scanline frame");
    }
    // Not pillarboxed: margins are the provider's, never painted.
    gba::g_ws_pillarbox = 0;
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        white_bg(*f);
        const auto a = frame(*f);
        EXPECT(red(a, kLeft - 1, kTop + 5), "open margins: provider pixels kept");
    }
    reset_globals();
}

// (c) per-row override
int g_lo_rows0 = 0, g_lo_rows1 = 0;   // rows [rows0, rows1) get control 0x3F
int g_lo_scroll_row = -1;             // this row gets BG3 HOFS 8 / VOFS 3
int g_lo_calls = 0, g_lo_full_calls = 0, g_lo_min_y = 1000, g_lo_max_y = -1000;
int line_override(int y, int full_render, gba::WsLineOverride* out) {
    ++g_lo_calls;
    if (full_render) ++g_lo_full_calls;
    g_lo_min_y = y < g_lo_min_y ? y : g_lo_min_y;
    g_lo_max_y = y > g_lo_max_y ? y : g_lo_max_y;
    bool any = false;
    if (y >= g_lo_rows0 && y < g_lo_rows1) { out->control_set = 1; out->control = 0x3F; any = true; }
    if (y == g_lo_scroll_row) { out->scroll_mask = 0x08; out->hofs[3] = 8; out->vofs[3] = 3; any = true; }
    return any ? 1 : 0;
}
int line_override_decline(int, int, gba::WsLineOverride* out) {
    out->control_set = 1;   // filled but declined: must be ignored
    out->control = 0;
    return 0;
}

void test_line_override() {
    reset_globals();
    // BG3 shown inside WIN0 rows [40,120) only (WINOUT without BG3); the map
    // alternates the ring tile (green) and the room tile (red) by column and
    // row so a scroll shows.
    constexpr uint16_t kWinDispcnt = kDispcnt | 0x2000;
    auto win_setup = [&](Fixture& f) {
        setup(f, kWinDispcnt);
        for (int r = 0; r < 32; ++r)
            for (int c = 0; c < 32; ++c)
                store16(&f.vram[kBg3Screen + uint32_t(r * 32 + c) * 2u], uint16_t(((r + c) & 1) ? 2 : 1));
        store16(&f.io[0x40], 0x00F0);
        store16(&f.io[0x44], 0x2878);   // rows 40..119
        store16(&f.io[0x48], 0x003F);
        store16(&f.io[0x4A], 0x0037);   // WINOUT: no BG3
    };
    auto base = std::make_unique<Fixture>();
    win_setup(*base);
    const auto plain = frame(*base, kWinDispcnt);
    EXPECT(is(plain, kLeft + 10, kTop + 20, 0, 0, 0), "plain: row 20 outside the window is backdrop");
    EXPECT(!is(plain, kLeft + 10, kTop + 60, 0, 0, 0), "plain: row 60 shows BG3");

    // Declining provider: byte-identical.
    gba::g_ws_line_override_provider = line_override_decline;
    {
        auto f = std::make_unique<Fixture>();
        win_setup(*f);
        EXPECT(frame(*f, kWinDispcnt) == plain, "declined override: identical");
    }
    // Control override on rows [10,30): BG3 revealed there, nothing else changes.
    gba::g_ws_line_override_provider = line_override;
    g_lo_rows0 = 10; g_lo_rows1 = 30; g_lo_scroll_row = -1;
    g_lo_calls = g_lo_full_calls = 0; g_lo_min_y = 1000; g_lo_max_y = -1000;
    {
        auto f = std::make_unique<Fixture>();
        win_setup(*f);
        const auto a = frame(*f, kWinDispcnt);
        int changed_outside = 0, revealed = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const int ny = y - kTop, nx = x - kLeft;
                const bool native = nx >= 0 && nx < 240 && ny >= 0 && ny < 160;
                const bool diff = std::memcmp(at(a, x, y), at(plain, x, y), 3) != 0;
                if (native && ny >= 10 && ny < 30) revealed += !is(a, x, y, 0, 0, 0);
                else if (diff) ++changed_outside;
            }
        EXPECT(revealed == 240 * 20, "control override: %d of %d native pixels revealed", revealed, 240 * 20);
        EXPECT(changed_outside == 0, "control override: %d pixels changed outside its rows", changed_outside);
        // Same pixels as the window would give them: compare with WIN0V
        // covering rows 10..119 (no override).
        gba::g_ws_line_override_provider = nullptr;
        auto w = std::make_unique<Fixture>();
        win_setup(*w);
        store16(&w->io[0x44], 0x0A78);
        const auto wide = frame(*w, kWinDispcnt);
        bool same = true;
        for (int ny = 10; ny < 30; ++ny)
            if (std::memcmp(at(a, kLeft, kTop + ny), at(wide, kLeft, kTop + ny), 240 * 3)) same = false;
        EXPECT(same, "control override: rows equal a window covering them");
        gba::g_ws_line_override_provider = line_override;
        EXPECT(g_lo_full_calls == 0, "scanline compositor: full_render 0 (%d full calls)", g_lo_full_calls);
        EXPECT(g_lo_min_y == -kTop && g_lo_max_y == 160 + (kH - 160 - kTop) - 1,
               "asked for every composed row (%d..%d)", g_lo_min_y, g_lo_max_y);
        // Full render: full_render 1, same picture.
        g_lo_calls = g_lo_full_calls = 0;
        EXPECT(full(*f, kWinDispcnt) == a, "control override: full render equals the scanline frame");
        EXPECT(g_lo_calls > 0 && g_lo_full_calls == g_lo_calls, "full render: full_render 1 (%d/%d)",
               g_lo_full_calls, g_lo_calls);
    }
    // Scroll override on row 60 equals the same scroll in the registers.
    g_lo_rows0 = g_lo_rows1 = 0; g_lo_scroll_row = 60;
    {
        auto f = std::make_unique<Fixture>();
        win_setup(*f);
        const auto a = frame(*f, kWinDispcnt);
        gba::g_ws_line_override_provider = nullptr;
        auto r = std::make_unique<Fixture>();
        win_setup(*r);
        store16(&r->io[0x1C], 8);
        store16(&r->io[0x1E], 3);
        const auto reg = frame(*r, kWinDispcnt);
        EXPECT(std::memcmp(at(a, 0, kTop + 60), at(reg, 0, kTop + 60), std::size_t(kW) * 3) == 0,
               "scroll override: row 60 equals the register write");
        EXPECT(std::memcmp(at(a, 0, kTop + 60), at(plain, 0, kTop + 60), std::size_t(kW) * 3) != 0,
               "scroll override: row 60 changed");
        bool others = true;
        for (int y = 0; y < kH; ++y)
            if (y != kTop + 60 && std::memcmp(at(a, 0, y), at(plain, 0, y), std::size_t(kW) * 3)) others = false;
        EXPECT(others, "scroll override: other rows unchanged");
    }
    gba::g_ws_line_override_provider = nullptr;
    reset_globals();
}

// (d) split override: output columns [0, split_x) take control_left, the
// rest `control`, on every composed row (native and extra), native columns
// included; the full render agrees.
int g_split_x = 0;
int split_override(int, int, gba::WsLineOverride* out) {
    out->control_set = 1;
    out->control = 0x3F;          // right of the edge: BG3 shown
    out->split_set = 1;
    out->control_left = 0x37;     // left of the edge: no BG3 (backdrop)
    out->split_x = static_cast<int16_t>(g_split_x);
    return 1;
}
void test_line_split() {
    reset_globals();
    constexpr uint16_t kWinDispcnt = kDispcnt | 0x2000;
    auto win_setup = [&](Fixture& f) {
        setup(f, kWinDispcnt);
        store16(&f.io[0x40], 0x00F0);
        store16(&f.io[0x44], 0x00A0);
        store16(&f.io[0x48], 0x003F);
        store16(&f.io[0x4A], 0x0037);
    };
    gba::g_ws_line_override_provider = split_override;
    for (int split : {0, 100, kW, kW + 50}) {
        g_split_x = split;
        auto f = std::make_unique<Fixture>();
        win_setup(*f);
        const auto a = frame(*f, kWinDispcnt);
        int wrong = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const bool left = x < split;
                const bool black = is(a, x, y, 0, 0, 0);
                if (left != black) ++wrong;
            }
        EXPECT(wrong == 0, "split %d: %d pixels on the wrong side of the edge", split, wrong);
        EXPECT(full(*f, kWinDispcnt) == a, "split %d: full render equals the scanline frame", split);
    }
    gba::g_ws_line_override_provider = nullptr;
    reset_globals();
}

// (e) late frame commit: rows 0..k-1 composed before the "commit" (the map
// switched from the ring tile, green, to tile 2, red, at line k) are composed
// again at VBlank with row k's registers and the final VRAM, the rows above
// the native picture too; refused after an HBlank DMA, for a non-mode-0 row k,
// when row k's layer set differs from row 0's and at native size; nullptr is
// byte-identical.
int g_lc_rows = 0, g_lc_calls = 0, g_lc_count = -1;
int late_commit(const gba::WsVisibleDma* d, int n) {
    ++g_lc_calls;
    g_lc_count = n;
    (void)d;
    return g_lc_rows;
}
std::vector<uint8_t> torn_frame(Fixture& f, int commit_line, bool hblank_dma = false,
                                uint16_t dispcnt_after = kDispcnt) {
    f.ppu.tick(gba::GbaPpu::kCyclesPerFrame);
    f.ppu.note_visible_dma(0x05000000u, 0x400u);
    if (hblank_dma) f.ppu.note_hblank_dma();
    for (uint32_t y = 0; y < 160; ++y) {
        if (int(y) == commit_line) {
            for (int r = 0; r < 32; ++r)
                for (int c = 0; c < 32; ++c) store16(&f.vram[kBg3Screen + uint32_t(r * 32 + c) * 2u], 2);
            store16(&f.io[0x00], dispcnt_after);
        }
        const uint16_t dc = int(y) >= commit_line ? dispcnt_after : kDispcnt;
        f.ppu.render_scanline(y, dc, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    }
    f.ppu.repair_late_commit(f.vram.data(), f.oam.data(), f.pal.data());
    f.ppu.mark_framebuffer_latched();
    const std::size_t w = f.ppu.render_width(), h = f.ppu.render_height();
    return std::vector<uint8_t>(f.ppu.latched_framebuffer(), f.ppu.latched_framebuffer() + w * h * 3);
}
void test_late_commit() {
    reset_globals();
    g_provider_action = gba::kWsTilemapKeepWrapped;   // margins and extra rows show the ring
    gba::g_ws_late_commit_provider = nullptr;
    auto base = std::make_unique<Fixture>();
    setup(*base);
    const auto torn = torn_frame(*base, 10);
    EXPECT(green(torn, kLeft + 5, kTop + 3) && green(torn, kLeft + 5, 5), "no provider: rows 0..9 and above stale");
    EXPECT(red(torn, kLeft + 5, kTop + 20), "no provider: rows from 10 committed");
    // Provider declines (0): identical.
    gba::g_ws_late_commit_provider = late_commit;
    g_lc_rows = 0; g_lc_calls = 0;
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        EXPECT(torn_frame(*f, 10) == torn, "declined: identical");
        EXPECT(g_lc_calls == 1 && g_lc_count == 1, "provider asked once with the DMA (%d calls, %d dmas)", g_lc_calls,
               g_lc_count);
    }
    // Repair rows 0..9.
    g_lc_rows = 10;
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        const auto a = torn_frame(*f, 10);
        int wrong = 0, changed_below = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                if (y < kTop + 10 && !red(a, x, y)) ++wrong;
                if (y >= kTop + 10 && std::memcmp(at(a, x, y), at(torn, x, y), 3)) ++changed_below;
            }
        EXPECT(wrong == 0, "repair: %d pixels of rows above and 0..9 not committed", wrong);
        EXPECT(changed_below == 0, "repair: %d pixels changed from row 10 down", changed_below);
    }
    // Refused: an HBlank DMA ran, row k not mode 0.
    {
        auto f = std::make_unique<Fixture>();
        setup(*f);
        EXPECT(torn_frame(*f, 10, true) == torn, "hblank dma: refused");
        auto g = std::make_unique<Fixture>();
        setup(*g);
        auto torn1 = std::make_unique<Fixture>();
        setup(*torn1);
        gba::g_ws_late_commit_provider = nullptr;
        const auto ref = torn_frame(*torn1, 10, false, kDispcnt | 1);
        gba::g_ws_late_commit_provider = late_commit;
        EXPECT(torn_frame(*g, 10, false, kDispcnt | 1) == ref, "mode 1 at row k: refused");
        // A layer turned on at row k (a letterbox BG0): the frame's layout
        // was decided without it, refused.
        auto h = std::make_unique<Fixture>();
        setup(*h);
        auto torn2 = std::make_unique<Fixture>();
        setup(*torn2);
        gba::g_ws_late_commit_provider = nullptr;
        const auto ref2 = torn_frame(*torn2, 10, false, kDispcnt | 0x0100);
        gba::g_ws_late_commit_provider = late_commit;
        EXPECT(torn_frame(*h, 10, false, kDispcnt | 0x0100) == ref2, "layer change at row k: refused");
    }
    // Native size: never asked.
    {
        g_lc_calls = 0;
        auto f = std::make_unique<Fixture>();
        setup(*f);
        f->ppu.set_view_margins(0, 0, 0, 0);
        const auto a = torn_frame(*f, 10);
        EXPECT(g_lc_calls == 0, "native: provider not asked");
        const uint8_t* p = a.data() + (3u * 240u + 5u) * 3u;
        EXPECT(a.size() == 240u * 160u * 3u && p[0] == 0 && p[1] > 200 && p[2] == 0, "native: row 3 stays as composed");
    }
    gba::g_ws_late_commit_provider = nullptr;
    reset_globals();
}

}  // namespace

int main() {
    test_native_stale();
    test_uniform_fill();
    test_line_override();
    test_line_split();
    test_late_commit();
    gba::g_ws_line_override_provider = nullptr;
    gba::g_ws_tilemap_provider = nullptr;
    gba::g_ws_native_stale_provider = nullptr;
    gba::g_ws_uniform_native_fill = 0;
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_pillarbox = 0;
    if (g_failures) {
        std::fprintf(stderr, "ppu_ws_effects_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ppu_ws_effects_tests: OK\n");
    return 0;
}
