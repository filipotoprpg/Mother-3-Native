// HUD layout compositor (g_ws_hud_provider) tests with synthetic VRAM/PAL.
//   (a) BG0 strip + BG3 world: regions move, the erased footprint shows BG3,
//       the fill paints the full output width.
//   (b) mid-frame BG0VOFS change (scanline compositor): the lower band is
//       moved exactly as it was rendered line by line.
//   (c) alpha blend involving a HUD pixel: no moves, skip counter increments.
//   (d) provider null / declining / empty layout: byte-identical output.
#include "gba_ppu.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_failures = 0;
#define EXPECT(cond, ...)                                          \
    do {                                                           \
        if (!(cond)) {                                             \
            std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);                     \
            std::fprintf(stderr, "\n");                            \
            ++g_failures;                                          \
        }                                                          \
    } while (0)

void store16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }

struct Fixture {
    std::array<uint8_t, 0x400> io{};
    std::array<uint8_t, 0x18000> vram{};
    std::array<uint8_t, 0x400> oam{};
    std::array<uint8_t, 0x400> pal{};
    gba::GbaPpu ppu;
    std::vector<uint8_t> rgb;
};

constexpr uint32_t kBg0Chars = 0x0000, kBg0Screen = 0xE000;  // CNT 0x1C00
constexpr uint32_t kBg3Chars = 0x4000, kBg3Screen = 0xF000;  // CNT 0x1E07

void solid_tile(Fixture& f, uint32_t chars, unsigned tile, unsigned index) {
    std::memset(&f.vram[chars + tile * 32u], int(index | (index << 4)), 32);
}
void entry(Fixture& f, uint32_t screen, int row, int col, uint16_t e) {
    store16(&f.vram[screen + uint32_t(row * 32 + col) * 2u], e);
}

// Colours (BG palette 0): 1 world, 2 strip, 3 icon, 4 label, 5 box, 6 band A, 7 band B.
void setup(Fixture& f) {
    for (int i = 0; i < 128; ++i) store16(&f.oam[i * 8], 0x0200);  // all OBJ hidden
    const uint16_t colors[] = {0, 0x03E0, 0x0000, 0x001F, 0x7C00, 0x7FFF, 0x1234, 0x4321};
    for (int i = 1; i < 8; ++i) store16(&f.pal[i * 2], colors[i]);
    store16(&f.pal[0], 0x2108);  // backdrop
    for (unsigned t = 1; t < 8; ++t) solid_tile(f, kBg0Chars, t, t);
    solid_tile(f, kBg3Chars, 1, 1);
    for (int r = 0; r < 32; ++r)
        for (int c = 0; c < 32; ++c) entry(f, kBg3Screen, r, c, 1);
    // BG0: strip on map row 0 (native y 0-7): icons cols 0-4, label cols 25-29.
    for (int c = 0; c < 30; ++c)
        entry(f, kBg0Screen, 0, c, uint16_t(c < 5 ? 3 : c >= 25 ? 4 : 2));
    // BG0: a box at map row 1, cols 12-16 (native x 96-135, y 8-15).
    for (int c = 12; c <= 16; ++c) entry(f, kBg0Screen, 1, c, 5);
    store16(&f.io[0x00], 0x0900);  // mode 0, BG0 + BG3
    store16(&f.io[0x08], 0x1C00);  // BG0: prio 0, chars 0, screen 28
    store16(&f.io[0x0E], 0x1E07);  // BG3: prio 3, chars 1, screen 30
}

const uint8_t* at(const std::vector<uint8_t>& rgb, int w, int x, int y) {
    return rgb.data() + (std::size_t(y) * w + x) * 3;
}
bool same(const uint8_t* a, const uint8_t* b) { return std::memcmp(a, b, 3) == 0; }

// ---- providers
// BG3 (world) continues into margins/extra rows from the wrapped map; other
// layers get no continuation.
int bg3_world(int bg, int, int, uint16_t*) {
    return bg == 3 ? int(gba::kWsTilemapKeepWrapped) : int(gba::kWsTilemapUnavailable);
}
int g_origin_left = 0, g_origin_top = 0;
int origin_provider(int, int, int, int, int* l, int* t) {
    *l = g_origin_left; *t = g_origin_top; return 1;
}
gba::WsHudFrame g_frame{};
gba::WsHudFrame g_frame2{};      // answer to full_render 2 (re-layout of the kept capture)
int g_hud_result = 1;
int g_mode2_result = 0;
int g_hud_calls = 0;
int g_mode2_calls = 0;
uint32_t g_mode2_tag = 0;
int hud_provider(const gba::WsComposeOrigin*, int full_render, gba::WsHudFrame* out) {
    ++g_hud_calls;
    if (full_render == 2) {
        ++g_mode2_calls;
        g_mode2_tag = out->tag;
        if (!g_mode2_result) return 0;
        *out = g_frame2;
        return 1;
    }
    if (!g_hud_result) return 0;
    *out = g_frame;
    return 1;
}
void region(gba::WsHudFrame& f, int x0, int y0, int x1, int y1, int dx, int dy) {
    auto& r = f.regions[f.region_count++];
    r.x0 = int16_t(x0); r.y0 = int16_t(y0); r.x1 = int16_t(x1); r.y1 = int16_t(y1);
    r.dx = int16_t(dx); r.dy = int16_t(dy);
}
void band(gba::WsHudFrame& f, int y0, int y1, int x, int dst, int step) {
    auto& b = f.fills[f.fill_count++];
    b.src_y0 = int16_t(y0); b.src_y1 = int16_t(y1); b.src_x = int16_t(x);
    b.dst_y0 = int16_t(dst); b.step = int8_t(step);
}

void reset_globals() {
    gba::g_ws_hud_provider = nullptr;
    gba::g_ws_hud_hold_provider = nullptr;
    gba::g_ws_hud_overlay_provider = nullptr;
    gba::g_ws_view_origin_provider = nullptr;
    gba::g_ws_tilemap_provider = nullptr;
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_pillarbox = 0;
    g_frame = gba::WsHudFrame{};
    g_frame2 = gba::WsHudFrame{};
    g_hud_result = 1;
    g_mode2_result = 0;
    g_mode2_calls = 0;
    g_mode2_tag = 0;
}

// (a) full render: strip anchored to the output edges, box to the default split.
void test_strip_and_world() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    f->ppu.set_view_margins(24, 24, 0, 0);       // 288x160, default split 24
    const int W = 288, H = 160;
    f->rgb.assign(std::size_t(W) * H * 3, 0);
    g_origin_left = 0; g_origin_top = 0;          // native picture moved to the left edge
    gba::g_ws_view_origin_provider = origin_provider;
    // BG3 continues into the margins as world (repeat-wrapped map: keep it).
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    band(g_frame, 0, 8, 100, 0, 1);
    region(g_frame, 0, 0, 40, 8, 0, 0);              // icons: left edge
    region(g_frame, 200, 0, 240, 8, W - 240, 0);     // label: right edge
    region(g_frame, 0, 8, 240, 160, 24, 0);          // rest: default split
    gba::g_ws_hud_provider = hud_provider;
    f->ppu.render(f->rgb.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    const auto& rgb = f->rgb;
    const uint8_t* world = at(rgb, W, 287, 100);
    const uint8_t* strip = at(rgb, W, 120, 0);
    const uint8_t* icon = at(rgb, W, 0, 0);
    const uint8_t* label = at(rgb, W, 287, 0);
    EXPECT(!same(world, strip) && !same(icon, strip) && !same(label, strip), "distinct colours");
    // Fill: every row 0-7 is strip colour across the full width except the regions.
    for (int y = 0; y < 8; ++y) {
        EXPECT(same(at(rgb, W, 39, y), icon), "icon at x 39 row %d", y);
        EXPECT(same(at(rgb, W, 40, y), strip), "fill at x 40 row %d", y);
        EXPECT(same(at(rgb, W, 239, y), strip), "fill over the old label place row %d", y);
        EXPECT(same(at(rgb, W, 247, y), strip), "fill at x 247 row %d", y);
        EXPECT(same(at(rgb, W, 248, y), label), "label moved to x 248 row %d", y);
        EXPECT(same(at(rgb, W, 287, y), label), "label at x 287 row %d", y);
    }
    // Box: native x 96-135 (output 96-135 at L=0) erased to world, drawn at 120-159.
    const uint8_t* box = at(rgb, W, 130, 10);
    EXPECT(!same(box, world), "box present");
    EXPECT(same(at(rgb, W, 100, 10), world), "erased box footprint shows BG3 world");
    EXPECT(same(at(rgb, W, 119, 10), world), "left of moved box is world");
    EXPECT(same(at(rgb, W, 120, 10), box), "moved box starts at x 120");
    EXPECT(same(at(rgb, W, 159, 15), box), "moved box ends at x 159");
    EXPECT(same(at(rgb, W, 160, 15), world), "right of moved box is world");
    EXPECT(same(at(rgb, W, 130, 16), world), "below the box is world");
    EXPECT(f->ppu.hud_composed_frames() == 1, "one composed frame");
}

// (b) scanline compositor with a raster split at line 80.
void test_raster_split() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    // Map rows 10 / 12: bands A / B across the whole width.
    for (int c = 0; c < 30; ++c) { entry(*f, kBg0Screen, 10, c, 6); entry(*f, kBg0Screen, 12, c, 7); }
    f->ppu.set_view_margins(24, 24, 20, 20);     // 288x200, default 24,20
    const int W = 288, H = 200;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    region(g_frame, 0, 80, 240, 160, 24, 40);      // lower band to the output bottom
    gba::g_ws_hud_provider = hud_provider;
    for (uint32_t y = 0; y < 160; ++y) {
        store16(&f->io[0x12], y < 80 ? 0 : 16);    // BG0VOFS raster split
        f->ppu.render_scanline(y, 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    }
    f->ppu.mark_framebuffer_latched();
    std::vector<uint8_t> rgb(f->ppu.latched_framebuffer(), f->ppu.latched_framebuffer() + std::size_t(W) * H * 3);
    const uint8_t* world = at(rgb, W, 0, 100);
    // Native line 80 shows map y 96 (row 12, band B) thanks to VOFS 16; it
    // lands on output row 80 + 40 = 120, at x 24..263.
    const uint8_t* b = at(rgb, W, 100, 120);
    EXPECT(!same(b, world), "band B moved to output row 120");
    EXPECT(same(at(rgb, W, 24, 120), b) && same(at(rgb, W, 263, 127), b), "band B spans x 24..263, rows 120..127");
    EXPECT(same(at(rgb, W, 100, 100), world), "erased native footprint (row 100) shows world");
    // Map row 10 (band A) would show at native y 80..87 without the split; the
    // row above the moved band is world.
    EXPECT(same(at(rgb, W, 100, 119), world), "row above the moved band is world");
    EXPECT(f->ppu.hud_composed_frames() == 1, "composed once");
}

// (c) blend involving a HUD pixel: fail closed.
void test_blend_skips() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    store16(&f->io[0x50], 0x0841);   // effect 1 (alpha), BG0 1st target, BG3 2nd target
    store16(&f->io[0x52], 0x0808);
    f->ppu.set_view_margins(24, 24, 0, 0);
    const int W = 288, H = 160;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    std::vector<uint8_t> plain(std::size_t(W) * H * 3), hud(std::size_t(W) * H * 3);
    f->ppu.render(plain.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    g_frame.bg_mask = 0x1;
    region(g_frame, 0, 0, 240, 160, 0, 0);
    gba::g_ws_hud_provider = hud_provider;
    const uint64_t skipped = f->ppu.hud_skipped_frames();
    f->ppu.render(hud.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(f->ppu.hud_skipped_frames() == skipped + 1, "skip counter incremented");
    EXPECT(plain == hud, "blended frame left native-relative (byte-identical)");
}

// (d) null / declining / empty layouts change nothing.
void test_identity() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    f->ppu.set_view_margins(24, 24, 8, 8);
    const int W = 288, H = 176;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    auto frame = [&]() {
        for (uint32_t y = 0; y < 160; ++y)
            f->ppu.render_scanline(y, 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
        f->ppu.mark_framebuffer_latched();
        return std::vector<uint8_t>(f->ppu.latched_framebuffer(), f->ppu.latched_framebuffer() + std::size_t(W) * H * 3);
    };
    const auto none = frame();
    gba::g_ws_hud_provider = hud_provider;
    g_hud_result = 0;
    g_hud_calls = 0;
    const auto declined = frame();
    EXPECT(g_hud_calls == 1, "provider asked once per frame (got %d)", g_hud_calls);
    g_hud_result = 1;
    g_frame = gba::WsHudFrame{};          // capture only: no HUD layers, no moves
    const auto empty = frame();
    g_frame.bg_mask = 0x1;                 // HUD layer but no regions/fills: HUD erased...
    region(g_frame, 0, 0, 240, 160, 24, 8);  // ...unless a region keeps it in place (default split)
    const auto kept = frame();
    EXPECT(none == declined, "declining provider is byte-identical");
    EXPECT(none == empty, "empty layout is byte-identical");
    EXPECT(none == kept, "unmoved region is byte-identical");
    std::vector<uint8_t> full(std::size_t(W) * H * 3), full_none(std::size_t(W) * H * 3);
    f->ppu.render(full.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    gba::g_ws_hud_provider = nullptr;
    f->ppu.render(full_none.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(full == full_none, "full render with an unmoved region is byte-identical");
    // A layout needing per-line registers is declined by full render() when
    // the provider does not lay out the kept capture again (full_render 2).
    g_frame.flags = gba::kWsHudNeedsLineRegisters;
    g_frame.region_count = 0;
    region(g_frame, 0, 0, 240, 160, 0, 0);   // would move everything left by 24
    gba::g_ws_hud_provider = hud_provider;
    g_mode2_calls = 0;
    f->ppu.render(full.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(g_mode2_calls == 1, "kept capture offered for a re-layout (got %d)", g_mode2_calls);
    EXPECT(full == full_none, "kWsHudNeedsLineRegisters declined by full render()");
}

// (e) a frame laid out with per-line registers, then a view change: the full
// render lays the kept capture of the frame on screen out again (full_render
// 2, with its tag), erasing every BG0 pixel the one-register render drew.
void test_relayout_after_view_change() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    for (int c = 0; c < 30; ++c) { entry(*f, kBg0Screen, 10, c, 6); entry(*f, kBg0Screen, 12, c, 7); }
    f->ppu.set_view_margins(24, 24, 20, 20);     // 288x200
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    g_frame.flags = gba::kWsHudNeedsLineRegisters;
    g_frame.tag = 0xABCD;
    region(g_frame, 0, 0, 240, 80, 24, 20);        // upper band stays
    region(g_frame, 0, 80, 240, 160, 24, 40);      // lower band to the output bottom
    gba::g_ws_hud_provider = hud_provider;
    for (uint32_t y = 0; y < 160; ++y) {
        store16(&f->io[0x12], y < 80 ? 0 : 16);    // BG0VOFS raster split
        f->ppu.render_scanline(y, 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    }
    f->ppu.mark_framebuffer_latched();
    // New geometry: 288x240 (default 24,40). The one-register render (VOFS
    // 16 everywhere) would draw band A (map row 10) at native y 64..71.
    f->ppu.set_view_margins(24, 24, 40, 40);
    const int W = 288, H = 240;
    g_frame2.bg_mask = 0x1;
    region(g_frame2, 0, 0, 240, 80, 24, 40);
    region(g_frame2, 0, 80, 240, 160, 24, 80);     // lower band: output rows 160..
    g_mode2_result = 1;
    std::vector<uint8_t> rgb(std::size_t(W) * H * 3), plain(std::size_t(W) * H * 3);
    f->ppu.render(rgb.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(g_mode2_calls == 1 && g_mode2_tag == 0xABCD, "re-layout asked with the kept tag (%d, %x)",
           g_mode2_calls, g_mode2_tag);
    const uint8_t* world = at(rgb, W, 0, 120);
    // Native line 80 (band B, thanks to the split) at output row 80 + 80.
    const uint8_t* b = at(rgb, W, 100, 160);
    EXPECT(!same(b, world), "band B laid out at output row 160");
    EXPECT(same(at(rgb, W, 24, 160), b) && same(at(rgb, W, 263, 167), b), "band B spans x 24..263, rows 160..167");
    // The one-register render's band A (native 64..71 -> output 104..111) and
    // band B (native 80..87 -> output 120..127) are erased.
    for (int y = 104; y < 128; ++y)
        EXPECT(same(at(rgb, W, 100, y), world), "one-register BG0 erased at output row %d", y);
    // Without a kept capture (after a load) the layout is declined.
    gba::g_ws_hud_provider = nullptr;
    f->ppu.render(plain.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    gba::g_ws_hud_provider = hud_provider;
    f->ppu.reset();
    f->ppu.set_view_margins(24, 24, 40, 40);
    g_mode2_calls = 0;
    std::vector<uint8_t> after_reset(std::size_t(W) * H * 3);
    f->ppu.render(after_reset.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(g_mode2_calls == 0, "no kept capture after reset");
    EXPECT(after_reset == plain, "declined without a kept capture (byte-identical)");
}

// (f) fills: kWsHudFillWorld with step 0 paints the world colour of one
// native row into a run of output rows, even where the sample is HUD (world
// under it); a HUD fill paints nothing where the sample is not HUD.
void test_world_fill() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    // BG3 map row 1 (native y 8-15) in colour 7: the world under the box.
    solid_tile(*f, kBg3Chars, 2, 7);
    for (int c = 0; c < 32; ++c) entry(*f, kBg3Screen, 1, c, 2);
    f->ppu.set_view_margins(24, 24, 20, 20);     // 288x200
    const int W = 288, H = 200;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    region(g_frame, 0, 0, 240, 160, 24, 20);       // nothing moves
    {
        auto& w = g_frame.fills[g_frame.fill_count++];   // native row 8 at x 100 is the box (HUD)
        w.src_y0 = 8; w.src_y1 = 9; w.src_x = 100; w.dst_y0 = 0; w.step = 0;
        w.mode = gba::kWsHudFillWorld; w.dst_count = 5;
        auto& h = g_frame.fills[g_frame.fill_count++];   // native row 100 at x 100: no HUD pixel
        h.src_y0 = 100; h.src_y1 = 101; h.src_x = 100; h.dst_y0 = 6; h.step = 1;
    }
    gba::g_ws_hud_provider = hud_provider;
    std::vector<uint8_t> rgb(std::size_t(W) * H * 3), plain(std::size_t(W) * H * 3);
    f->ppu.render(rgb.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    gba::g_ws_hud_provider = nullptr;
    f->ppu.render(plain.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    // The world under the box at native (100, 8): BG3 row 1, colour 7 (also
    // what the margin at native row 8 shows).
    const uint8_t* world8 = at(plain, W, 0, 20 + 8);
    EXPECT(!same(world8, at(plain, W, 0, 0)), "row 8 world differs from the extra rows");
    for (int y = 0; y < 5; ++y)
        for (int x : {0, 100, 287})
            EXPECT(same(at(rgb, W, x, y), world8), "world fill row %d x %d", y, x);
    EXPECT(std::memcmp(rgb.data() + std::size_t(5) * W * 3, plain.data() + std::size_t(5) * W * 3,
                       std::size_t(H - 5) * W * 3) == 0,
           "rows 5.. untouched (HUD fill of a non-HUD sample paints nothing)");
}

// (g) scanline compositor: extra rows that a world fill paints are not
// composed, and are painted even when the layout fails closed (blend).
void test_world_fill_skips_rows() {
    for (int blend = 0; blend < 2; ++blend) {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        solid_tile(*f, kBg3Chars, 2, 7);
        for (int c = 0; c < 32; ++c) entry(*f, kBg3Screen, 1, c, 2);   // world under native rows 8-15: colour 7
        if (blend) {
            store16(&f->io[0x50], 0x0841);   // alpha: BG0 1st target, BG3 2nd target -> fails closed
            store16(&f->io[0x52], 0x0808);
        }
        f->ppu.set_view_margins(24, 24, 20, 20);     // 288x200
        const int W = 288, H = 200;
        gba::g_ws_tilemap_provider = bg3_world;
        gba::g_ws_authored_margin_layers = 1;
        g_frame.bg_mask = 0x1;
        region(g_frame, 0, 0, 240, 160, 24, 20);      // nothing moves
        auto& w = g_frame.fills[g_frame.fill_count++];  // all 20 rows above: native row 8's world
        w.src_y0 = 8; w.src_y1 = 9; w.src_x = 100; w.dst_y0 = 0; w.step = 0;
        w.mode = gba::kWsHudFillWorld; w.dst_count = 20;
        gba::g_ws_hud_provider = hud_provider;
        const uint64_t skipped = f->ppu.hud_skipped_frames();
        for (uint32_t y = 0; y < 160; ++y)
            f->ppu.render_scanline(y, 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
        f->ppu.mark_framebuffer_latched();
        std::vector<uint8_t> rgb(f->ppu.latched_framebuffer(), f->ppu.latched_framebuffer() + std::size_t(W) * H * 3);
        EXPECT(f->ppu.hud_skipped_frames() == skipped + (blend ? 1u : 0u), "blend=%d skip count", blend);
        const uint8_t* world8 = at(rgb, W, 0, 20 + 8);
        for (int y = 0; y < 20; ++y)
            EXPECT(same(at(rgb, W, 0, y), world8) && same(at(rgb, W, 287, y), world8),
                   "blend=%d extra row %d painted with the world fill", blend, y);
        // Rows below (no fill) composed as usual: BG3 world colour 1 (map rows 28-31).
        EXPECT(!same(at(rgb, W, 0, 199), world8), "blend=%d row below composed", blend);
    }
}

// (h) kWsHudFillComposed: always paints, with the sample's composed colour
// (HUD colour on a HUD sample, the world on a non-HUD one).
void test_composed_fill() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    f->ppu.set_view_margins(24, 24, 20, 20);     // 288x200
    const int W = 288, H = 200;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    region(g_frame, 0, 0, 240, 160, 24, 20);       // nothing moves
    auto composed = [&](int sy, int dst, int count) {
        auto& b = g_frame.fills[g_frame.fill_count++];
        b.src_y0 = int16_t(sy); b.src_y1 = int16_t(sy + 1); b.src_x = 100; b.dst_y0 = int16_t(dst);
        b.step = 0; b.mode = gba::kWsHudFillComposed; b.dst_count = int16_t(count);
    };
    composed(8, 0, 3);      // native (100, 8): the box (HUD)
    composed(100, 3, 2);    // native (100, 100): world
    gba::g_ws_hud_provider = hud_provider;
    std::vector<uint8_t> rgb(std::size_t(W) * H * 3), plain(std::size_t(W) * H * 3);
    f->ppu.render(rgb.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    gba::g_ws_hud_provider = nullptr;
    f->ppu.render(plain.data(), 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    const uint8_t* box = at(plain, W, 24 + 100, 20 + 8);
    const uint8_t* world = at(plain, W, 24 + 100, 20 + 100);
    EXPECT(!same(box, world), "box and world differ");
    for (int y = 0; y < 3; ++y)
        EXPECT(same(at(rgb, W, 0, y), box) && same(at(rgb, W, 287, y), box), "composed fill (HUD sample) row %d", y);
    for (int y = 3; y < 5; ++y)
        EXPECT(same(at(rgb, W, 0, y), world) && same(at(rgb, W, 287, y), world), "composed fill (world sample) row %d", y);
}

// (i) a HUD OBJ straddling two regions: by default each pixel follows the
// region that contains it (the sprite is split); with obj_region the whole
// sprite follows the chosen region, in the full render and the scanline
// compositor.
void test_obj_whole_region() {
    for (int mode = 0; mode < 3; ++mode) {          // 0 by pixel, 1 whole -> A, 2 whole -> B
        for (int scan = 0; scan < 2; ++scan) {
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            // OBJ 0: 16x16 at native (50, 0), 4bpp 1D, OBJ colour 1 (tiles 0-3 at 0x10000).
            std::memset(&f->vram[0x10000], 0x11, 4 * 32);
            store16(&f->pal[0x200 + 2], 0x7C1F);
            store16(&f->oam[0], 0x0000);               // y 0, square
            store16(&f->oam[2], uint16_t(0x4000 | 50)); // x 50, size 1 (16x16)
            store16(&f->oam[4], 0x0000);               // tile 0, prio 0, palette 0
            const uint16_t dispcnt = 0x1940;           // mode 0, BG0 + BG3 + OBJ, 1D
            store16(&f->io[0x00], dispcnt);
            f->ppu.set_view_margins(24, 24, 20, 20);   // 288x200, default 24,20
            const int W = 288, H = 200;
            gba::g_ws_tilemap_provider = bg3_world;
            gba::g_ws_authored_margin_layers = 1;
            g_frame.bg_mask = 0;
            g_frame.obj_hud[0] = 1;
            region(g_frame, 0, 0, 240, 8, 0, 0);       // A: native rows 0-7 -> output top-left
            region(g_frame, 0, 8, 240, 160, 24, 40);   // B: the rest, 20 rows further down
            g_frame.obj_region[0] = uint8_t(mode);
            // The sprite's colour as composed (no HUD layout: native at 24,20).
            std::vector<uint8_t> plain(std::size_t(W) * H * 3);
            f->ppu.render(plain.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            uint8_t obj[3];
            std::memcpy(obj, at(plain, W, 24 + 50, 20), 3);
            EXPECT(same(at(plain, W, 24 + 65, 20 + 15), obj) && !same(at(plain, W, 24 + 66, 20), obj),
                   "sprite composed at native (50..65, 0..15)");
            gba::g_ws_hud_provider = hud_provider;
            std::vector<uint8_t> rgb(std::size_t(W) * H * 3);
            if (scan) {
                for (uint32_t y = 0; y < 160; ++y)
                    f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                f->ppu.mark_framebuffer_latched();
                std::memcpy(rgb.data(), f->ppu.latched_framebuffer(), rgb.size());
            } else {
                f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            }
            auto is_obj = [&](int x, int y) { return same(at(rgb, W, x, y), obj); };
            // Native rows 0-7 of the sprite: A puts them at output (50, 0..7),
            // B at (74, 40..47); rows 8-15: A (50, 8..15), B (74, 48..55).
            const bool top_in_a = mode != 2, bottom_in_a = mode == 1;
            for (int y = 0; y < 16; ++y) {
                const bool in_a = y < 8 ? top_in_a : bottom_in_a;
                EXPECT(is_obj(50, y) == in_a && is_obj(65, y) == in_a,
                       "mode %d scan %d: sprite row %d at output (50, %d) %s", mode, scan, y, y,
                       in_a ? "missing" : "unexpected");
                EXPECT(is_obj(74, 40 + y) == !in_a && is_obj(89, 40 + y) == !in_a,
                       "mode %d scan %d: sprite row %d at output (74, %d) %s", mode, scan, y, 40 + y,
                       in_a ? "unexpected" : "missing");
                EXPECT(!is_obj(74, 20 + y), "mode %d scan %d: native place of sprite row %d erased",
                       mode, scan, y);
            }
            EXPECT(f->ppu.hud_composed_frames() == 1, "mode %d scan %d composed once", mode, scan);
        }
    }
}

// (k) re-layout of the kept capture after a view change (full_render 2): the
// whole-sprite placement of the capture's own answer is kept even when the
// re-layout answer carries none.
void test_obj_whole_region_relayout() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    std::memset(&f->vram[0x10000], 0x11, 4 * 32);
    store16(&f->pal[0x200 + 2], 0x7C1F);
    store16(&f->oam[0], 0x0000);
    store16(&f->oam[2], uint16_t(0x4000 | 50));
    store16(&f->oam[4], 0x0000);
    const uint16_t dispcnt = 0x1940;
    store16(&f->io[0x00], dispcnt);
    f->ppu.set_view_margins(24, 24, 20, 20);
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0;
    g_frame.flags = gba::kWsHudNeedsLineRegisters;
    g_frame.obj_hud[0] = 1;
    region(g_frame, 0, 0, 240, 8, 0, 0);
    region(g_frame, 0, 8, 240, 160, 24, 40);
    g_frame.obj_region[0] = 2;                     // whole sprite -> B
    gba::g_ws_hud_provider = hud_provider;
    for (uint32_t y = 0; y < 160; ++y)
        f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    f->ppu.mark_framebuffer_latched();
    // New geometry 288x240 (default 24,40); re-layout answer: B 40 rows down.
    f->ppu.set_view_margins(24, 24, 40, 40);
    const int W = 288, H = 240;
    g_frame2.bg_mask = 0;
    g_frame2.obj_hud[0] = 1;
    region(g_frame2, 0, 0, 240, 8, 0, 0);
    region(g_frame2, 0, 8, 240, 160, 24, 80);
    g_mode2_result = 1;
    std::vector<uint8_t> rgb(std::size_t(W) * H * 3), plain(std::size_t(W) * H * 3);
    f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(g_mode2_calls == 1, "re-layout asked (%d)", g_mode2_calls);
    gba::g_ws_hud_provider = nullptr;
    f->ppu.render(plain.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    uint8_t obj[3];
    std::memcpy(obj, at(plain, W, 24 + 50, 40), 3);
    for (int y = 0; y < 16; ++y) {
        EXPECT(same(at(rgb, W, 74, 80 + y), obj), "re-layout: sprite row %d at output (74, %d)", y, 80 + y);
        EXPECT(!same(at(rgb, W, 50, y), obj), "re-layout: sprite row %d not in region A", y);
    }
}

// (j) windows: a window that keeps every HUD layer on composes the layout
// (the HUD is exactly what was captured); one that hides a HUD layer on a HUD
// line fails closed.
void test_window_keeps_hud() {
    for (int hides = 0; hides < 2; ++hides) {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        const uint16_t dispcnt = 0x2900;              // mode 0, BG0 + BG3, WIN0
        store16(&f->io[0x00], dispcnt);
        store16(&f->io[0x40], 120);                   // WIN0H: x 0..119
        store16(&f->io[0x44], 160);                   // WIN0V: y 0..159
        store16(&f->io[0x48], 0x003F);                // WININ: everything
        store16(&f->io[0x4A], hides ? 0x003E : 0x003F);  // WINOUT: BG0 off when hiding
        f->ppu.set_view_margins(24, 24, 0, 0);
        const int W = 288, H = 160;
        gba::g_ws_tilemap_provider = bg3_world;
        gba::g_ws_authored_margin_layers = 1;
        g_frame.bg_mask = 0x1;
        region(g_frame, 0, 0, 240, 160, 0, 0);        // move everything 24 px left
        gba::g_ws_hud_provider = hud_provider;
        std::vector<uint8_t> rgb(std::size_t(W) * H * 3);
        const uint64_t skipped = f->ppu.hud_skipped_frames(), composed = f->ppu.hud_composed_frames();
        f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
        EXPECT(f->ppu.hud_skipped_frames() == skipped + (hides ? 1u : 0u), "hides=%d skip count", hides);
        EXPECT(f->ppu.hud_composed_frames() == composed + (hides ? 0u : 1u), "hides=%d composed count", hides);
        if (!hides) {
            // The box (native x 96-135, y 8-15) is drawn 24 px left: output
            // x 96-135, its native place (x 120-159) shows the world again.
            EXPECT(!same(at(rgb, W, 100, 10), at(rgb, W, 287, 100)), "moved box at output x 100");
            EXPECT(same(at(rgb, W, 150, 10), at(rgb, W, 287, 100)), "native place of the box erased");
        }
    }
}

// (n) kWsHudWindowClip: the window of (j) that hides BG0 right of x 120 no
// longer fails the layout; the box (native x 96-135) moves only its visible
// part (96-119), the hidden part is world in place, nothing is skipped.
void test_window_clip() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    const uint16_t dispcnt = 0x2900;
    store16(&f->io[0x00], dispcnt);
    store16(&f->io[0x40], 120);
    store16(&f->io[0x44], 160);
    store16(&f->io[0x48], 0x003F);
    store16(&f->io[0x4A], 0x003E);                    // WINOUT: BG0 off
    f->ppu.set_view_margins(24, 24, 0, 0);
    const int W = 288, H = 160;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    g_frame.flags = gba::kWsHudWindowClip;
    region(g_frame, 0, 0, 240, 160, 0, 0);
    gba::g_ws_hud_provider = hud_provider;
    std::vector<uint8_t> rgb(std::size_t(W) * H * 3);
    const uint64_t skipped = f->ppu.hud_skipped_frames(), composed = f->ppu.hud_composed_frames();
    f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
    EXPECT(f->ppu.hud_skipped_frames() == skipped, "clip: not skipped");
    EXPECT(f->ppu.hud_composed_frames() == composed + 1, "clip: composed");
    const uint8_t* world = at(rgb, W, 287, 100);
    EXPECT(!same(at(rgb, W, 100, 10), world), "clip: visible part of the box moved to output x 100");
    EXPECT(same(at(rgb, W, 125, 10), world), "clip: native place of the visible part erased");
    EXPECT(same(at(rgb, W, 150, 10), world), "clip: hidden part neither drawn nor moved");
    // The scanline compositor agrees with the full render.
    auto g = std::make_unique<Fixture>();
    setup(*g);
    store16(&g->io[0x00], dispcnt);
    store16(&g->io[0x40], 120);
    store16(&g->io[0x44], 160);
    store16(&g->io[0x48], 0x003F);
    store16(&g->io[0x4A], 0x003E);
    g->ppu.set_view_margins(24, 24, 0, 0);
    for (uint32_t y = 0; y < 160; ++y)
        g->ppu.render_scanline(y, dispcnt, g->io.data(), g->vram.data(), g->oam.data(), g->pal.data());
    g->ppu.mark_framebuffer_latched();
    EXPECT(std::memcmp(g->ppu.latched_framebuffer(), rgb.data(), rgb.size()) == 0,
           "clip: scanline frame equals the full render");
}

// (l) uncover_bg: a HUD OBJ (priority 1) partly hidden by a world BG0 tile
// (priority 0). Moved without the flag, the sprite has a hole where BG0 hid
// it; with BG0 in uncover_bg it is whole at its new place, its native place
// keeps the BG0 tile; in a region that does not move nothing changes.
void test_uncover_obj_under_world_bg() {
    for (int scan = 0; scan < 2; ++scan) {
        for (int mode = 0; mode < 3; ++mode) {   // 0 moved, flag off; 1 moved, flag on; 2 in place, flag on
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            std::memset(&f->vram[0x10000], 0x11, 4 * 32);   // OBJ tiles 0-3: colour 1
            store16(&f->pal[0x200 + 2], 0x7C1F);
            store16(&f->oam[0], 0x0010);                    // y 16, square
            store16(&f->oam[2], uint16_t(0x4000 | 100));    // x 100, 16x16
            store16(&f->oam[4], 0x0400);                    // tile 0, prio 1, palette 0
            entry(*f, kBg0Screen, 2, 12, 6);                // BG0 (world) x 96-103, y 16-23 over the sprite's left part
            const uint16_t dispcnt = 0x1940;
            store16(&f->io[0x00], dispcnt);
            f->ppu.set_view_margins(24, 24, 20, 20);        // 288x200, default 24,20
            const int W = 288, H = 200;
            gba::g_ws_tilemap_provider = bg3_world;
            gba::g_ws_authored_margin_layers = 1;
            std::vector<uint8_t> plain(std::size_t(W) * H * 3), rgb(std::size_t(W) * H * 3);
            auto compose = [&](std::vector<uint8_t>& out) {
                if (scan) {
                    for (uint32_t y = 0; y < 160; ++y)
                        f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                    f->ppu.mark_framebuffer_latched();
                    std::memcpy(out.data(), f->ppu.latched_framebuffer(), out.size());
                } else {
                    f->ppu.render(out.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                }
            };
            compose(plain);
            g_frame.bg_mask = 0;
            g_frame.obj_hud[0] = 1;
            region(g_frame, 0, 0, 240, 160, 24, 20);        // A: in place
            region(g_frame, 0, 0, 0, 0, 24, 60);            // B: 40 rows down (OBJ only)
            g_frame.obj_region[0] = uint8_t(mode == 2 ? 1 : 2);
            g_frame.uncover_bg = uint8_t(mode ? 0x1 : 0);
            gba::g_ws_hud_provider = hud_provider;
            compose(rgb);
            const uint8_t* obj = at(plain, W, 24 + 110, 20 + 20);
            const uint8_t* bg0 = at(plain, W, 24 + 100, 20 + 20);
            const uint8_t* world = at(plain, W, 24 + 110, 20 + 60);
            EXPECT(!same(obj, bg0) && !same(obj, world) && !same(bg0, world), "scan %d: distinct colours", scan);
            if (mode == 2) {
                EXPECT(rgb == plain, "scan %d: unmoved region with uncover_bg is byte-identical", scan);
                continue;
            }
            // Moved: output rows 76..91, x 124..139. The covered part (x 124..127, rows 76..83).
            for (int y = 76; y < 84; ++y) {
                EXPECT(same(at(rgb, W, 126, y), mode ? obj : world), "scan %d mode %d: covered part at row %d %s",
                       scan, mode, y, mode ? "missing" : "unexpected");
                EXPECT(same(at(rgb, W, 130, y), obj), "scan %d mode %d: uncovered part at row %d", scan, mode, y);
            }
            EXPECT(same(at(rgb, W, 126, 88), obj), "scan %d mode %d: lower rows whole", scan, mode);
            // Native place: the BG0 tile stays, the rest of the sprite is erased to the world.
            EXPECT(same(at(rgb, W, 126, 40), bg0), "scan %d mode %d: BG0 kept at the native place", scan, mode);
            EXPECT(same(at(rgb, W, 130, 40), at(plain, W, 0, 40)), "scan %d mode %d: native place erased", scan, mode);
        }
    }
}

// (m) uncover_bg bit 4 (OBJ): a HUD OBJ (entry 1, priority 1) and a HUD BG0
// box partly hidden by a world OBJ (entry 0, priority 0). Moved without the
// bit, both have a hole where the world sprite hid them; with it they are
// whole at their new place, the native place keeps the world sprite; with
// the region in place nothing changes; BG bits alone do not uncover under OBJ.
void test_uncover_under_world_obj() {
    for (int scan = 0; scan < 2; ++scan) {
        for (int mode = 0; mode < 4; ++mode) {   // 0 moved, off; 1 moved, bit 4; 2 in place, bit 4; 3 moved, BG bits only
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            std::memset(&f->vram[0x10000], 0x11, 4 * 32);   // OBJ tiles 0-3: colour 1
            std::memset(&f->vram[0x10000 + 4 * 32], 0x22, 4 * 32);  // tiles 4-7: colour 2
            store16(&f->pal[0x200 + 2], 0x7C1F);
            store16(&f->pal[0x200 + 4], 0x03FF);
            // entry 0: world 16x16 at (96,8), priority 0, colour 2 (over the box's left part and the sprite)
            store16(&f->oam[0], 0x0008);
            store16(&f->oam[2], uint16_t(0x4000 | 96));
            store16(&f->oam[4], 0x0004);
            // entry 1: HUD 16x16 at (104,16), priority 1, colour 1
            store16(&f->oam[8], 0x0010);
            store16(&f->oam[10], uint16_t(0x4000 | 104));
            store16(&f->oam[12], 0x0400);
            const uint16_t dispcnt = 0x1940;   // BG0 + BG3 + OBJ, 1D
            store16(&f->io[0x00], dispcnt);
            f->ppu.set_view_margins(24, 24, 20, 20);        // 288x200, default 24,20
            const int W = 288, H = 200;
            gba::g_ws_tilemap_provider = bg3_world;
            gba::g_ws_authored_margin_layers = 1;
            std::vector<uint8_t> plain(std::size_t(W) * H * 3), rgb(std::size_t(W) * H * 3);
            auto compose = [&](std::vector<uint8_t>& out) {
                if (scan) {
                    for (uint32_t y = 0; y < 160; ++y)
                        f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                    f->ppu.mark_framebuffer_latched();
                    std::memcpy(out.data(), f->ppu.latched_framebuffer(), out.size());
                } else {
                    f->ppu.render(out.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                }
            };
            compose(plain);
            g_frame.bg_mask = 0x1;                          // BG0 (the box, map row 1: y 8-15, x 96-135) is HUD
            g_frame.obj_hud[1] = 1;
            const int dy = mode == 2 ? 20 : 60;             // in place / 40 rows down
            region(g_frame, 0, 0, 240, 160, 24, dy);
            g_frame.obj_region[1] = 1;
            g_frame.uncover_bg = uint8_t(mode == 1 || mode == 2 ? 0x10 : mode == 3 ? 0x0F : 0);
            gba::g_ws_hud_provider = hud_provider;
            compose(rgb);
            const uint8_t* wobj = at(plain, W, 24 + 100, 20 + 10);   // world sprite over the box
            const uint8_t* hobj = at(plain, W, 24 + 116, 20 + 20);   // HUD sprite, uncovered part
            const uint8_t* box = at(plain, W, 24 + 120, 20 + 10);    // box, uncovered part
            const uint8_t* world = at(plain, W, 24 + 110, 20 + 100);
            EXPECT(!same(wobj, hobj) && !same(wobj, box) && !same(hobj, box) && !same(box, world) &&
                   !same(wobj, world), "scan %d: distinct colours", scan);
            if (mode == 2) {
                EXPECT(rgb == plain, "scan %d: unmoved region with bit 4 is byte-identical", scan);
                continue;
            }
            const bool on = mode == 1;
            // Moved 40 rows: the box's covered part x 96..111 (output 120..135), rows 8..15 (output 68..75).
            for (int y = 68; y < 76; ++y) {
                EXPECT(same(at(rgb, W, 24 + 100, y), on ? box : world), "scan %d mode %d: box covered part row %d",
                       scan, mode, y);
                EXPECT(same(at(rgb, W, 24 + 120, y), box), "scan %d mode %d: box uncovered part row %d", scan, mode, y);
            }
            // The HUD sprite's covered part x 104..111, rows 16..23 (output 76..83).
            for (int y = 76; y < 84; ++y) {
                EXPECT(same(at(rgb, W, 24 + 106, y), on ? hobj : world), "scan %d mode %d: sprite covered part row %d",
                       scan, mode, y);
                EXPECT(same(at(rgb, W, 24 + 116, y), hobj), "scan %d mode %d: sprite uncovered part row %d",
                       scan, mode, y);
            }
            // Native place: the world sprite stays where it covered them.
            EXPECT(same(at(rgb, W, 24 + 100, 20 + 10), wobj), "scan %d mode %d: world sprite kept (box)", scan, mode);
            EXPECT(same(at(rgb, W, 24 + 106, 20 + 20), wobj), "scan %d mode %d: world sprite kept (sprite)", scan, mode);
        }
    }
}

// (o) uncover_bg bit 5 (HUD under HUD): a HUD BG0 box (x 96..119, y 16..23,
// in place) natively covers most of a HUD OBJ (entry 1, priority 1, 16x16 at
// (100,16)) that the layout moves 40 rows down; a HUD OBJ (entry 0, priority
// 0, 8x8 at (96,16)) over both is moved out of the picture. Without the bit
// the moved sprite has a hole where the box hid it and the box a hole where
// entry 0 was; with it both are whole; with every region in place nothing
// changes.
void test_uncover_hud_under_hud() {
    for (int scan = 0; scan < 2; ++scan) {
        for (int mode = 0; mode < 3; ++mode) {   // 0 moved, off; 1 moved, bit 5; 2 in place, bit 5
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            std::memset(&f->vram[0x10000], 0x11, 4 * 32);           // OBJ tiles 0-3: colour 1
            std::memset(&f->vram[0x10000 + 4 * 32], 0x22, 32);      // tile 4: colour 2
            store16(&f->pal[0x200 + 2], 0x7C1F);
            store16(&f->pal[0x200 + 4], 0x03FF);
            store16(&f->oam[0], 0x0010);                            // entry 0: y 16, 8x8, prio 0, tile 4
            store16(&f->oam[2], 96);
            store16(&f->oam[4], 0x0004);
            store16(&f->oam[8], 0x0010);                            // entry 1: y 16, 16x16, prio 1, tile 0
            store16(&f->oam[10], uint16_t(0x4000 | 100));
            store16(&f->oam[12], 0x0400);
            for (int c = 12; c <= 14; ++c) entry(*f, kBg0Screen, 2, c, 6);  // the box: x 96..119, y 16..23
            const uint16_t dispcnt = 0x1940;
            store16(&f->io[0x00], dispcnt);
            f->ppu.set_view_margins(24, 24, 20, 20);        // 288x200, default 24,20
            const int W = 288, H = 200;
            gba::g_ws_tilemap_provider = bg3_world;
            gba::g_ws_authored_margin_layers = 1;
            std::vector<uint8_t> plain(std::size_t(W) * H * 3), rgb(std::size_t(W) * H * 3);
            auto compose = [&](std::vector<uint8_t>& out) {
                if (scan) {
                    for (uint32_t y = 0; y < 160; ++y)
                        f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                    f->ppu.mark_framebuffer_latched();
                    std::memcpy(out.data(), f->ppu.latched_framebuffer(), out.size());
                } else {
                    f->ppu.render(out.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                }
            };
            compose(plain);
            g_frame.bg_mask = 0x1;
            g_frame.obj_hud[0] = g_frame.obj_hud[1] = 1;
            region(g_frame, 0, 0, 240, 160, 24, 20);        // A: in place (the box)
            region(g_frame, 0, 0, 0, 0, 24, 60);            // B: 40 rows down (entry 1)
            region(g_frame, 0, 0, 0, 0, -4096, 20);         // C: out of the picture (entry 0)
            g_frame.obj_region[1] = uint8_t(mode == 2 ? 1 : 2);
            g_frame.obj_region[0] = uint8_t(mode == 2 ? 1 : 3);
            g_frame.uncover_bg = uint8_t(mode ? gba::kWsUncoverHudUnderHud : 0);
            gba::g_ws_hud_provider = hud_provider;
            compose(rgb);
            const uint8_t* obj1 = at(plain, W, 24 + 110, 20 + 28);
            const uint8_t* obj0 = at(plain, W, 24 + 98, 20 + 18);
            const uint8_t* box = at(plain, W, 24 + 117, 20 + 18);
            const uint8_t* world = at(plain, W, 24 + 150, 20 + 100);
            EXPECT(!same(obj1, obj0) && !same(obj1, box) && !same(obj0, box) && !same(box, world) &&
                   !same(obj1, world) && !same(obj0, world), "scan %d: distinct colours", scan);
            if (mode == 2) {
                EXPECT(rgb == plain, "scan %d: unmoved regions with bit 5 are byte-identical", scan);
                continue;
            }
            const bool on = mode == 1;
            // Entry 1 moved: native rows 16..23 (under the box; x 100..103 also
            // under entry 0) -> output 76..83; rows 24..31 uncovered.
            for (int y = 76; y < 84; ++y) {
                EXPECT(same(at(rgb, W, 24 + 110, y), on ? obj1 : world), "scan %d mode %d: under the box, row %d",
                       scan, mode, y);
                EXPECT(same(at(rgb, W, 24 + 101, y), on ? obj1 : world), "scan %d mode %d: under box + entry 0, row %d",
                       scan, mode, y);
            }
            EXPECT(same(at(rgb, W, 24 + 110, 88), obj1), "scan %d mode %d: uncovered rows", scan, mode);
            // The box in place: whole where entry 0 left (with the bit), else a hole.
            EXPECT(same(at(rgb, W, 24 + 98, 20 + 18), on ? box : world), "scan %d mode %d: box under entry 0", scan,
                   mode);
            EXPECT(same(at(rgb, W, 24 + 117, 20 + 18), box), "scan %d mode %d: box kept", scan, mode);
            EXPECT(same(at(rgb, W, 24 + 110, 20 + 18), box), "scan %d mode %d: box over entry 1's place", scan, mode);
            EXPECT(same(at(rgb, W, 24 + 110, 20 + 28), world), "scan %d mode %d: entry 1's place erased", scan, mode);
        }
    }
}

}  // namespace

// (k) g_ws_obj_margin_under_hud: margin OBJ pixels inside the native picture
// are never composed there; with the flag they are the world under erased
// HUD pixels only (the erased box footprint), never elsewhere in the picture.
constexpr int kUnderW = 288;
gba::WsMarginObjPixel g_under_row[kUnderW];
const gba::WsMarginObjPixel* under_provider(int y, int* left, int* width) {
    for (auto& p : g_under_row) p = gba::WsMarginObjPixel{};
    const gba::WsMarginObjPixel px{0x7C1F, 2, 0};
    if (y >= 8 && y < 16)
        for (int x = 96; x < 136; ++x) g_under_row[x] = px;   // under the BG0 box (HUD, erased)
    if (y == 100) { g_under_row[10] = px; g_under_row[250] = px; }  // native world pixel / margin pixel
    *left = 0; *width = kUnderW;
    return g_under_row;
}
void test_margin_under_hud() {
    auto run = [](int flag, bool hud, std::vector<uint8_t>* out) {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        store16(&f->io[0x00], 0x1900);  // + OBJ layer
        f->ppu.set_view_margins(24, 24, 0, 0);
        const int W = 288, H = 160;
        f->rgb.assign(std::size_t(W) * H * 3, 0);
        g_origin_left = 0; g_origin_top = 0;
        gba::g_ws_view_origin_provider = origin_provider;
        gba::g_ws_tilemap_provider = bg3_world;
        gba::g_ws_authored_margin_layers = 1;
        gba::g_ws_obj_margin_provider = under_provider;
        gba::g_ws_obj_margin_under_hud = flag;
        g_frame.bg_mask = 0x1;
        region(g_frame, 0, 0, 240, 160, 24, 0);       // everything moves: the box footprint is erased
        gba::g_ws_hud_provider = hud ? hud_provider : nullptr;
        f->ppu.render(f->rgb.data(), 0x1900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
        *out = f->rgb;
        gba::g_ws_obj_margin_provider = nullptr;
        gba::g_ws_obj_margin_under_hud = 0;
    };
    const int W = 288;
    std::vector<uint8_t> off, on, nohud_off, nohud_on;
    run(0, true, &off);
    run(1, true, &on);
    run(0, false, &nohud_off);
    run(1, false, &nohud_on);
    const uint8_t magenta[3] = {0xFF, 0x00, 0xFF};
    const uint8_t* world = at(off, W, 200, 100);
    EXPECT(same(at(off, W, 100, 10), world), "flag off: erased box footprint is BG3 world");
    EXPECT(same(at(on, W, 96, 8), magenta) && same(at(on, W, 119, 15), magenta),
           "flag on: erased box footprint shows the margin pixel");
    EXPECT(same(at(on, W, 95, 10), world), "flag on: left of the footprint is world");
    EXPECT(same(at(on, W, 10, 100), world) && same(at(off, W, 10, 100), world),
           "native non-HUD pixel never shows the margin layer");
    EXPECT(same(at(on, W, 250, 100), magenta) && same(at(off, W, 250, 100), magenta), "margin pixel drawn");
    EXPECT(same(at(on, W, 130, 10), at(off, W, 130, 10)), "moved box unchanged");
    std::size_t diff = 0;
    for (std::size_t i = 0; i < on.size(); i += 3) diff += std::memcmp(&on[i], &off[i], 3) != 0;
    EXPECT(diff == 24u * 8u, "only the erased footprint left of the moved box changes (%zu px)", diff);
    EXPECT(nohud_on == nohud_off, "no HUD layout: the flag changes nothing");
}

// (p) WsHudFrame::obj_overscan: a HUD OBJ (16x16 at native y -6, natively cut
// by the screen top) in a region moved 20 rows down. Without obj_overscan only
// its native rows 0..9 move (output 40..49); with it rows -6..-1 come too
// (output 34..39), in the full render and the scanline compositor; with the
// region in place nothing above the picture is drawn.
int g_hold_answer = 0, g_hold_calls = 0, g_hold_can = -1;
int hold_provider(int can_hold) {
    ++g_hold_calls;
    g_hold_can = can_hold;
    return g_hold_answer;
}
void test_obj_overscan() {
    for (int scan = 0; scan < 2; ++scan) {
        for (int mode = 0; mode < 3; ++mode) {      // 0 no overscan, 1 overscan moved, 2 overscan in place
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            std::memset(&f->vram[0x10000], 0x11, 4 * 32);
            store16(&f->pal[0x200 + 2], 0x7C1F);
            store16(&f->oam[0], uint16_t(256 - 6));      // y -6, square
            store16(&f->oam[2], uint16_t(0x4000 | 50));  // x 50, 16x16
            store16(&f->oam[4], 0x0000);
            const uint16_t dispcnt = 0x1940;
            store16(&f->io[0x00], dispcnt);
            f->ppu.set_view_margins(24, 24, 20, 20);     // 288x200, default 24,20
            const int W = 288, H = 200;
            gba::g_ws_tilemap_provider = bg3_world;
            gba::g_ws_authored_margin_layers = 1;
            std::vector<uint8_t> plain(std::size_t(W) * H * 3);
            f->ppu.render(plain.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            uint8_t obj[3];
            std::memcpy(obj, at(plain, W, 24 + 50, 20), 3);
            EXPECT(!same(at(plain, W, 24 + 50, 19), obj), "natively nothing above the picture");
            g_frame.bg_mask = 0;
            g_frame.obj_hud[0] = 1;
            if (mode == 2) region(g_frame, 0, -16, 240, 160, 24, 20);
            else region(g_frame, 0, -16, 240, 160, 24, 40);
            g_frame.obj_overscan = mode ? 16 : 0;
            gba::g_ws_hud_provider = hud_provider;
            std::vector<uint8_t> rgb(std::size_t(W) * H * 3);
            if (scan) {
                for (uint32_t y = 0; y < 160; ++y)
                    f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                f->ppu.mark_framebuffer_latched();
                std::memcpy(rgb.data(), f->ppu.latched_framebuffer(), rgb.size());
            } else {
                f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            }
            auto is_obj = [&](int x, int y) { return same(at(rgb, W, x, y), obj); };
            const int top = mode == 2 ? 20 : 40;
            for (int r = -6; r < 10; ++r) {
                const bool want = r >= 0 || mode == 1;
                EXPECT(is_obj(74, top + r) == want && is_obj(89, top + r) == want,
                       "scan %d mode %d: sprite row %d at output row %d %s", scan, mode, r, top + r,
                       want ? "missing" : "unexpected");
            }
            if (mode != 2) EXPECT(!is_obj(74, 20), "scan %d mode %d: native place erased", scan, mode);
        }
    }
}

// (p2) WsHudFrame::obj_overscan_left: a HUD OBJ (16x16 at native x -6, natively
// cut by the screen's left edge) in a region at the default place. Without it
// its native columns 0..9 show (output 24..33); with it columns -6..-1 come
// into the left margin (output 18..23) as well, in the full render and the
// scanline compositor; a region moved to output x 0 puts them off the output.
void test_obj_overscan_left() {
    for (int scan = 0; scan < 2; ++scan) {
        for (int mode = 0; mode < 3; ++mode) {      // 0 off, 1 on (default place), 2 on (region at x 0)
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            std::memset(&f->vram[0x10000], 0x11, 4 * 32);
            store16(&f->pal[0x200 + 2], 0x7C1F);
            store16(&f->oam[0], uint16_t(60));                   // y 60, square
            store16(&f->oam[2], uint16_t(0x4000 | (512 - 6)));   // x -6, 16x16
            store16(&f->oam[4], 0x0000);
            const uint16_t dispcnt = 0x1940;
            store16(&f->io[0x00], dispcnt);
            f->ppu.set_view_margins(24, 24, 20, 20);
            const int W = 288, H = 200;
            gba::g_ws_tilemap_provider = bg3_world;
            gba::g_ws_authored_margin_layers = 1;
            g_frame.bg_mask = 0;
            g_frame.obj_hud[0] = 1;
            region(g_frame, 0, 0, 240, 160, mode == 2 ? 0 : 24, 20);
            g_frame.obj_overscan_left = mode ? 16 : 0;
            gba::g_ws_hud_provider = hud_provider;
            std::vector<uint8_t> rgb(std::size_t(W) * H * 3);
            if (scan) {
                for (uint32_t y = 0; y < 160; ++y)
                    f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                f->ppu.mark_framebuffer_latched();
                std::memcpy(rgb.data(), f->ppu.latched_framebuffer(), rgb.size());
            } else {
                f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            }
            const int left = mode == 2 ? 0 : 24;
            uint8_t obj[3];
            std::memcpy(obj, at(rgb, W, left + 5, 20 + 65), 3);
            for (int c = -6; c < 10; ++c) {
                if (left + c < 0) continue;
                // Mode 0: this fixture's margin renderer may draw the sprite's
                // off-screen columns itself (MOTHER 3's menus do not); not checked.
                if (mode == 0 && c < 0) continue;
                const bool want = c >= 0 || mode == 1;
                EXPECT(same(at(rgb, W, left + c, 20 + 65), obj) == want,
                       "scan %d mode %d: sprite column %d at output x %d %s", scan, mode, c, left + c,
                       want ? "missing" : "unexpected");
            }
        }
    }
}

// (p3) kWsHudBackdrop + obj_overscan_bottom: the provider paints the whole
// output green; a HUD OBJ (16x16 at native y 152, rows 160..167 natively cut)
// in a region at the default place is drawn over it, its 8 rows below the
// picture too; a non-HUD pixel of the native picture shows the backdrop.
std::uint8_t g_backdrop_rgb[3] = {0, 200, 0};
void backdrop_provider(std::uint8_t* rgb, std::size_t stride, int w, int h, int, int) {
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) std::memcpy(rgb + y * stride + x * 3, g_backdrop_rgb, 3);
}
void test_backdrop_and_bottom() {
    for (int scan = 0; scan < 2; ++scan) {
        reset_globals();
        auto f = std::make_unique<Fixture>();
        setup(*f);
        std::memset(&f->vram[0x10000], 0x11, 4 * 32);
        store16(&f->pal[0x200 + 2], 0x7C1F);
        store16(&f->oam[0], uint16_t(152));
        store16(&f->oam[2], uint16_t(0x4000 | 50));
        store16(&f->oam[4], 0x0000);
        const uint16_t dispcnt = 0x1940;
        store16(&f->io[0x00], dispcnt);
        f->ppu.set_view_margins(24, 24, 20, 20);
        const int W = 288, H = 200;
        gba::g_ws_tilemap_provider = bg3_world;
        gba::g_ws_authored_margin_layers = 1;
        g_frame.bg_mask = 0;
        g_frame.obj_hud[0] = 1;
        g_frame.flags = gba::kWsHudBackdrop;
        g_frame.obj_overscan_bottom = 8;
        region(g_frame, 0, 0, 240, 160, 24, 20);
        gba::g_ws_hud_provider = hud_provider;
        gba::g_ws_hud_backdrop_provider = backdrop_provider;
        std::vector<uint8_t> rgb(std::size_t(W) * H * 3);
        if (scan) {
            for (uint32_t y = 0; y < 160; ++y)
                f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            f->ppu.mark_framebuffer_latched();
            std::memcpy(rgb.data(), f->ppu.latched_framebuffer(), rgb.size());
        } else {
            f->ppu.render(rgb.data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
        }
        EXPECT(same(at(rgb, W, 24 + 100, 20 + 50), g_backdrop_rgb), "scan %d: native world shows the backdrop", scan);
        EXPECT(same(at(rgb, W, 2, 2), g_backdrop_rgb), "scan %d: margin shows the backdrop", scan);
        const uint8_t* obj = at(rgb, W, 24 + 55, 20 + 155);
        EXPECT(!same(obj, g_backdrop_rgb), "scan %d: HUD sprite drawn over the backdrop", scan);
        for (int y = 160; y < 168; ++y)
            EXPECT(same(at(rgb, W, 24 + 55, 20 + y), obj), "scan %d: sprite row %d below the picture", scan, y);
        gba::g_ws_hud_backdrop_provider = nullptr;
    }
}

// (q) g_ws_hud_hold_provider (scanline compositor): frame 1 lays a BG0 box
// (colour 5) out 20 rows down; frame 2 redraws it in colour 4 and the game
// holds: the latch shows frame 1's box at the moved place, the native place
// is world; frame 3 is not held: colour 4. Without a kept capture (the first
// frame) the provider is asked with can_hold 0 and its answer is ignored.
void test_hold_shown() {
    reset_globals();
    auto f = std::make_unique<Fixture>();
    setup(*f);
    f->ppu.set_view_margins(24, 24, 20, 20);
    const int W = 288, H = 200;
    gba::g_ws_tilemap_provider = bg3_world;
    gba::g_ws_authored_margin_layers = 1;
    g_frame.bg_mask = 0x1;
    region(g_frame, 0, 8, 240, 16, 24, 40);      // the box row (native y 8..15) 20 rows down
    region(g_frame, 0, 0, 240, 8, 24, 20);       // the strip in place
    gba::g_ws_hud_provider = hud_provider;
    gba::g_ws_hud_hold_provider = hold_provider;
    auto frame = [&](int answer, std::vector<uint8_t>* out) {
        g_hold_answer = answer;
        for (uint32_t y = 0; y < 160; ++y)
            f->ppu.render_scanline(y, 0x0900, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
        f->ppu.mark_framebuffer_latched();
        out->assign(f->ppu.latched_framebuffer(), f->ppu.latched_framebuffer() + std::size_t(W) * H * 3);
    };
    std::vector<uint8_t> f1, f2, f3;
    frame(1, &f1);                                // nothing kept: answer ignored
    EXPECT(g_hold_calls == 1 && g_hold_can == 0, "first frame asked with can_hold 0 (calls %d can %d)",
           g_hold_calls, g_hold_can);
    const uint8_t* box5 = at(f1, W, 24 + 100, 20 + 8 + 20);
    const uint8_t* world = at(f1, W, 24 + 100, 20 + 8);
    EXPECT(!same(box5, world), "frame 1: box moved, native place world");
    for (int c = 12; c <= 16; ++c) entry(*f, kBg0Screen, 1, c, 4);   // the box redrawn in colour 4
    frame(1, &f2);
    EXPECT(g_hold_can == 1, "frame 2 can hold");
    EXPECT(same(at(f2, W, 24 + 100, 48), at(f1, W, 24 + 100, 48)), "frame 2 held: the old box colour");
    EXPECT(same(at(f2, W, 24 + 100, 28), world), "frame 2 held: native place world");
    EXPECT(same(at(f2, W, 24 + 100, 20), at(f1, W, 24 + 100, 20)), "frame 2 held: strip unchanged");
    frame(0, &f3);
    EXPECT(!same(at(f3, W, 24 + 100, 48), at(f1, W, 24 + 100, 48)) && !same(at(f3, W, 24 + 100, 48), world),
           "frame 3 live: the new box colour");
    EXPECT(same(at(f3, W, 24 + 100, 28), world), "frame 3: native place world");
    // A held frame keeps the shown capture: frame 4 held shows frame 3's box.
    for (int c = 12; c <= 16; ++c) entry(*f, kBg0Screen, 1, c, 5);
    std::vector<uint8_t> f4;
    frame(1, &f4);
    EXPECT(same(at(f4, W, 24 + 100, 48), at(f3, W, 24 + 100, 48)), "frame 4 held: frame 3's box");
    gba::g_ws_hud_hold_provider = nullptr;
}

// (r) WsHudFrame::overlay_bg: BG0 (strip on row 0, box on row 1) is the
// effect layer over a HUD BG3 moved 10 px right. BG0 is never composed with
// the native picture; it is drawn over the whole output in screen space
// (reflected into the native picture at its edges), alpha-blended (BLDCNT
// 0x0841, EVA = EVB = 8) over what the output shows without it (the same
// frame with BG0 off). Both compositors.
uint16_t test_blend(uint16_t top, uint16_t bottom, uint32_t eva, uint32_t evb) {
    const uint32_t tr = top & 31u, tg = ((top >> 4) & 62u) | (top >> 15), tb = (top >> 10) & 31u;
    const uint32_t br = bottom & 31u, bg = ((bottom >> 4) & 62u) | (bottom >> 15), bb = (bottom >> 10) & 31u;
    const uint32_t r = std::min(31u, (tr * eva + br * evb + 8u) >> 4);
    const uint32_t g6 = std::min(63u, (tg * eva + bg * evb + 8u) >> 4);
    const uint32_t b = std::min(31u, (tb * eva + bb * evb + 8u) >> 4);
    return uint16_t((b << 10) | ((g6 >> 1) << 5) | r);
}
int overlay_provider(int x, int y, uint16_t* color) {
    if (y < 0 || y >= 160) return -1;
    if (x < 0) { *color = 0x001F; return 1; }
    return x >= 240 ? 0 : -1;
}
void test_overlay_bg() {
    auto reflect = [](int v, int n) { int m = v % (2 * n); if (m < 0) m += 2 * n; return m < n ? m : 2 * n - 1 - m; };
    // Native BG0 colour at (x, y): -1 transparent (setup(): row 0 strip, row 1 box).
    auto bg0 = [](int x, int y) -> int {
        const int c = x / 8;
        if (y < 8) return c < 5 ? 0x001F : c >= 25 ? 0x7C00 : 0x0000;
        if (y < 16 && c >= 12 && c <= 16) return 0x7FFF;
        return -1;
    };
    // prov: g_ws_hud_overlay_provider answers for the native rows' margins
    // (left: opaque 0x001F, right: transparent; extra rows: -1 = reflection).
    for (int pass = 0; pass < 4; ++pass) {
        const int scan = pass & 1, prov = pass >> 1;
        const int W = 288, H = 200, L = 24, T = 20;
        auto run = [&](bool overlay, std::vector<uint8_t>* out) {
            reset_globals();
            auto f = std::make_unique<Fixture>();
            setup(*f);
            const uint16_t dispcnt = overlay ? 0x0900 : 0x0800;
            store16(&f->io[0x00], dispcnt);
            store16(&f->io[0x50], 0x0841);
            store16(&f->io[0x52], 0x0808);
            f->ppu.set_view_margins(24, 24, 20, 20);
            g_frame.bg_mask = 0x8;
            g_frame.overlay_bg = overlay ? 0x1 : 0;
            region(g_frame, 0, 0, 240, 160, L + 10, T);
            gba::g_ws_hud_provider = hud_provider;
            gba::g_ws_hud_overlay_provider = overlay && prov ? overlay_provider : nullptr;
            out->assign(std::size_t(W) * H * 3, 0);
            if (scan) {
                for (uint32_t y = 0; y < 160; ++y)
                    f->ppu.render_scanline(y, dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
                f->ppu.mark_framebuffer_latched();
                std::memcpy(out->data(), f->ppu.latched_framebuffer(), out->size());
            } else {
                f->ppu.render(out->data(), dispcnt, f->io.data(), f->vram.data(), f->oam.data(), f->pal.data());
            }
        };
        std::vector<uint8_t> base, ov;
        run(false, &base);
        run(true, &ov);
        gba::g_ws_hud_overlay_provider = nullptr;
        int bad = 0, opaque = 0;
        for (int y = 0; y < H && bad < 5; ++y) {
            for (int x = 0; x < W && bad < 5; ++x) {
                const bool nrow = y - T >= 0 && y - T < 160;
                int c = bg0(reflect(x - L, 240), reflect(y - T, 160));
                if (prov && nrow && x - L < 0) c = 0x001F;
                if (prov && nrow && x - L >= 240) c = -1;
                const uint8_t* b = at(base, W, x, y);
                uint8_t want[3] = {b[0], b[1], b[2]};
                if (c >= 0) {
                    ++opaque;
                    const uint16_t under = uint16_t((b[0] >> 3) | ((b[1] >> 3) << 5) | ((b[2] >> 3) << 10));
                    const uint16_t v = test_blend(uint16_t(c), under, 8, 8);
                    const int r = v & 31, g = (v >> 5) & 31, bl = (v >> 10) & 31;
                    want[0] = uint8_t((r << 3) | (r >> 2));
                    want[1] = uint8_t((g << 3) | (g >> 2));
                    want[2] = uint8_t((bl << 3) | (bl >> 2));
                }
                const uint8_t* got = at(ov, W, x, y);
                if (!same(got, want)) {
                    ++bad;
                    EXPECT(false, "scan %d prov %d: (%d,%d) got %02x%02x%02x want %02x%02x%02x (bg0 %d)", scan, prov, x, y, got[0],
                           got[1], got[2], want[0], want[1], want[2], c);
                }
            }
        }
        // Rows 0-7 of the native picture reflect into output rows 12..19 above
        // it, and 16 rows of every 320 are opaque: the layer covers the margins.
        EXPECT(prov || opaque > W * 16, "scan %d: the layer covers the whole output (%d px)", scan, opaque);
    }
}

int main() {
    test_overlay_bg();
    test_strip_and_world();
    test_raster_split();
    test_blend_skips();
    test_identity();
    test_relayout_after_view_change();
    test_world_fill();
    test_world_fill_skips_rows();
    test_composed_fill();
    test_obj_whole_region();
    test_obj_whole_region_relayout();
    test_window_keeps_hud();
    test_window_clip();
    test_margin_under_hud();
    test_uncover_obj_under_world_bg();
    test_uncover_under_world_obj();
    test_uncover_hud_under_hud();
    test_obj_overscan();
    test_obj_overscan_left();
    test_backdrop_and_bottom();
    test_hold_shown();
    reset_globals();
    if (g_failures) {
        std::fprintf(stderr, "ppu_hud_compose_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ppu_hud_compose_tests: OK\n");
    return 0;
}
