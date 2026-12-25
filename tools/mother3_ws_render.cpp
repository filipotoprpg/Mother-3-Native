// mother3_ws_render — offline renderer for the MOTHER 3 field widescreen /
// zoom-out layers. Renders one captured frame at an arbitrary W x H with the
// real gbarecomp compositor (GbaPpu::render) plus the same FieldView /
// ObjectView providers the game uses, so taller-than-160 "zoom-out" views can
// be validated before the engine exposes them.
//
//   mother3_ws_render <capture_dir> <rom.gba> <W> <H> <out.png> [<extra_left> <extra_top>]
//
// <capture_dir> holds raw dumps taken over the TCP debugger in one paused
// moment: ewram.bin (256K), iwram.bin (32K), vram.bin (96K), pal.bin (1K),
// oam.bin (1K), io.bin (>= 0x60 bytes). Prints one JSON line of statistics.
// Exit code 0 when the field verified (Ready), 2 otherwise (image still written,
// pillarboxed like the game would be).

#include "mother3_extended_view.h"
#include "mother3_hud_view.h"
#include "mother3_object_view.h"
#include "gba_ppu.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> load(const std::string& path, std::size_t min_size) {
    std::vector<std::uint8_t> data;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        data.resize(n > 0 ? std::size_t(n) : 0);
        if (!data.empty() && std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        std::fclose(f);
    }
    if (data.size() < min_size) {
        std::fprintf(stderr, "cannot read %s (need %zu bytes)\n", path.c_str(), min_size);
        std::exit(1);
    }
    return data;
}

std::uint32_t crc_table[256];
void crc_init() {
    for (std::uint32_t n = 0; n < 256; ++n) {
        std::uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
std::uint32_t crc(const std::uint8_t* p, std::size_t n, std::uint32_t c = 0xFFFFFFFFu) {
    for (std::size_t i = 0; i < n; ++i) c = crc_table[(c ^ p[i]) & 255] ^ (c >> 8);
    return c;
}
void put32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(x >> 24); v.push_back(x >> 16); v.push_back(x >> 8); v.push_back(x);
}
void chunk(FILE* f, const char* type, const std::vector<std::uint8_t>& body) {
    std::vector<std::uint8_t> out;
    put32(out, std::uint32_t(body.size()));
    std::vector<std::uint8_t> typed(type, type + 4);
    typed.insert(typed.end(), body.begin(), body.end());
    out.insert(out.end(), typed.begin(), typed.end());
    put32(out, crc(typed.data(), typed.size()) ^ 0xFFFFFFFFu);
    std::fwrite(out.data(), 1, out.size(), f);
}
// Minimal PNG writer (stored deflate blocks), RGB888 input.
bool write_png(const std::string& path, const std::uint8_t* rgb, int w, int h) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    static const std::uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    std::fwrite(sig, 1, 8, f);
    std::vector<std::uint8_t> ihdr;
    put32(ihdr, std::uint32_t(w)); put32(ihdr, std::uint32_t(h));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(f, "IHDR", ihdr);
    std::vector<std::uint8_t> raw;
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb + std::size_t(y) * w * 3, rgb + std::size_t(y + 1) * w * 3);
    }
    std::vector<std::uint8_t> z = {0x78, 0x01};
    std::uint32_t a = 1, b = 0;
    for (std::uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    for (std::size_t off = 0; off < raw.size() || off == 0; off += 65535) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - off);
        const bool last = off + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(n & 255); z.push_back(n >> 8);
        z.push_back(~n & 255); z.push_back((~n >> 8) & 255);
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        if (last) break;
    }
    put32(z, (b << 16) | a);
    chunk(f, "IDAT", z);
    chunk(f, "IEND", {});
    std::fclose(f);
    return true;
}

mother3::FieldView g_view;
mother3::ObjectView g_objects;
mother3::HudView g_hud;
bool g_hud_on = true;
int tile_provider(int bg, int x, int y, std::uint16_t* e) {
    if (g_hud_on && g_hud.kind() == mother3::HudKind::FullMenu)
        return g_hud.menu_tile(bg, e) ? gba::kWsTilemapReplace : gba::kWsTilemapUnavailable;
    switch (g_view.tile_action(bg, x, y, e)) {
    case 1: return gba::kWsTilemapReplace;
    case 2: return gba::kWsTilemapKeepWrapped;
    default: return gba::kWsTilemapUnavailable;
    }
}
// HUD layout (same provider as the game; MOTHER3_WS_HUD=0 turns it off). A
// full render() declines the dialogue layout (it needs per-line registers),
// exactly like the game's re-present after a state load.
int hud_provider(const gba::WsComposeOrigin* o, int full_render, gba::WsHudFrame* out) {
    return g_hud_on && o ? g_hud.fill(*o, full_render, out) : 0;
}
const gba::WsMarginObjPixel* object_provider(int y, int* l, int* w) { return g_objects.row(y, l, w); }
} // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::fprintf(stderr, "usage: %s <capture_dir> <rom.gba> <W> <H> <out.png> [extra_left extra_top]\n", argv[0]);
        return 1;
    }
    crc_init();
    const std::string dir = argv[1];
    const auto ewram = load(dir + "/ewram.bin", 0x40000);
    const auto iwram = load(dir + "/iwram.bin", 0x8000);
    const auto vram = load(dir + "/vram.bin", 0x18000);
    const auto pal = load(dir + "/pal.bin", 0x400);
    const auto oam = load(dir + "/oam.bin", 0x400);
    auto io = load(dir + "/io.bin", 0x60);
    io.resize(0x400, 0);
    const auto rom = load(argv[2], 0x100000);
    const int w = std::atoi(argv[3]), h = std::atoi(argv[4]);
    if (w < 240 || h < 160 || w > 576 || h > 864) { std::fprintf(stderr, "bad size\n"); return 1; }

    // The capture tool is only used with the PT-BR / JP builds.
    mother3::select_rom("330c62deaf9d285ce316e13a65feb784cec9030f");
    const mother3::ViewMemory m{ewram.data(), iwram.data(), rom.data(), rom.size(),
                                vram.data(), io.data(), oam.data(), pal.data()};
    // Same native-rect placement as the engine (floor/ceil split), passed
    // explicitly exactly like the runtime glue passes extra_left/extra_top.
    const int extra_x = w - 240, extra_y = h - 160;
    int extra_left = extra_x / 2, extra_top = extra_y / 2;
    // Optional explicit placement (e.g. an asymmetric zoom geometry).
    if (argc >= 8) {
        extra_left = std::clamp(std::atoi(argv[6]), 0, extra_x);
        extra_top = std::clamp(std::atoi(argv[7]), 0, extra_y);
    }
    const auto status = g_view.prepare(m, w, h, extra_left, extra_top);
    const bool objects_ready = g_objects.prepare(m, g_view);
    // Same as the runtime glue: actors of a masked sub-room are cleared too.
    if (objects_ready && status == mother3::ViewStatus::Ready) g_objects.clear_sub_rooms(g_view);
    if (const char* e = std::getenv("MOTHER3_WS_HUD")) g_hud_on = *e != '0';
    g_hud.prepare(m, g_objects, status == mother3::ViewStatus::Ready);

    gba::g_ws_tilemap_provider = tile_provider;
    gba::g_ws_hud_provider = hud_provider;
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_obj_native_clip = 1;
    gba::g_ws_obj_margin_provider = object_provider;
    gba::g_ws_pillarbox = status == mother3::ViewStatus::Ready ? 0 : 1;
    if (g_hud_on && g_hud.kind() == mother3::HudKind::FullMenu) gba::g_ws_pillarbox = 0;

    gba::GbaPpu ppu;
    ppu.set_view_margins(std::uint32_t(extra_left), std::uint32_t(extra_x - extra_left),
                         std::uint32_t(extra_top), std::uint32_t(extra_y - extra_top));
    std::vector<std::uint8_t> rgb(ppu.render_bytes());
    const std::uint16_t dispcnt = static_cast<std::uint16_t>(io[0] | (io[1] << 8));
    ppu.render(rgb.data(), dispcnt, io.data(), vram.data(), oam.data(), pal.data());
    if (!write_png(argv[5], rgb.data(), int(ppu.render_width()), int(ppu.render_height()))) {
        std::fprintf(stderr, "cannot write %s\n", argv[5]);
        return 1;
    }
    // Native reference of the same capture, and the centre-equality check.
    gba::GbaPpu native;
    std::vector<std::uint8_t> ref(native.render_bytes());
    native.render(ref.data(), dispcnt, io.data(), vram.data(), oam.data(), pal.data());
    long diff = 0;
    const int ox = extra_left, oy = extra_top;
    for (int y = 0; y < 160; ++y)
        for (int x = 0; x < 240 * 3; ++x)
            diff += rgb[(std::size_t(y + oy) * ppu.render_width() + ox) * 3 + x] != ref[(std::size_t(y) * 240) * 3 + x];
    const std::string native_png = std::string(argv[5]) + ".native.png";
    write_png(native_png, ref.data(), 240, 160);

    // Cost of the per-frame host work vs the compositor (same inputs).
    double prepare_us = 0, render_us = 0;
    if (std::getenv("MOTHER3_WS_BENCH")) {
        using clock = std::chrono::steady_clock;
        constexpr int kIters = 200;
        auto t0 = clock::now();
        for (int i = 0; i < kIters; ++i) {
            g_view.prepare(m, w, h, extra_left, extra_top);
            g_objects.prepare(m, g_view);
        }
        auto t1 = clock::now();
        for (int i = 0; i < kIters / 4; ++i)
            ppu.render(rgb.data(), dispcnt, io.data(), vram.data(), oam.data(), pal.data());
        auto t2 = clock::now();
        prepare_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / kIters;
        render_us = std::chrono::duration<double, std::micro>(t2 - t1).count() / (kIters / 4);
        std::fprintf(stderr, "bench: prepare %.1f us/frame, compositor %.1f us/frame\n", prepare_us, render_us);
    }
    const auto& s = g_objects.stats();
    const auto& l2 = g_view.layer(2);
    const auto& l3 = g_view.layer(3);
    std::printf("{\"status\":\"%s\",\"reason\":\"%s\",\"hud\":\"%s\",\"w\":%u,\"h\":%u,\"center_diff_bytes\":%ld,"
                "\"bg2\":{\"active\":%d,\"base\":[%d,%d],\"mismatched\":%d,\"compared\":%d,\"runner_up\":%d,\"d\":[%d,%d]},"
                "\"bg3\":{\"active\":%d,\"base\":[%d,%d],\"mismatched\":%d,\"compared\":%d,\"runner_up\":%d,\"d\":[%d,%d]},"
                "\"objects_ready\":%d,\"actors\":%d,\"visible\":%d,\"bound\":%d,\"unbound\":%d,\"culled\":%d,"
                "\"culled_drawn\":%d,\"shadows\":%d,\"boxes\":%d,\"obj_pixels\":%d,\"phase\":[%d,%d],"
                "\"phase_votes\":%d,\"phase_samples\":%d,\"anim_match\":%d,\"anim_checks\":%d,\"shadow_match\":%d,\"shadow_checks\":%d,\"text_strip_rows\":%d}\n",
                mother3::view_status_name(status), g_view.reason(), mother3::hud_kind_name(g_hud.kind()), ppu.render_width(), ppu.render_height(), diff,
                l2.active, l2.base_x, l2.base_y, l2.mismatched, l2.compared, l2.runner_up_mismatched, l2.dx, l2.dy,
                l3.active, l3.base_x, l3.base_y, l3.mismatched, l3.compared, l3.runner_up_mismatched, l3.dx, l3.dy,
                objects_ready, s.actors, s.visible, s.visible_bound, s.visible_unbound, s.culled, s.culled_drawn,
                s.shadows_drawn, s.boxes_drawn, s.pixels, s.delta_x, s.delta_y, s.delta_votes, s.delta_samples,
                s.frame_matches, s.frame_checks, s.shadow_matches, s.shadow_checks, g_view.text_strip_rows());
    return status == mother3::ViewStatus::Ready ? 0 : 2;
}
