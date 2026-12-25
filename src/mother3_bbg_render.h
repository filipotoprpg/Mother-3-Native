// mother3_bbg_render.h -- host renderer of MOTHER 3 battle backgrounds (BBGs).
//
// Draws any of the 243 battle backgrounds outside a battle, from the ROM
// alone, as the battle engine draws them (spec and validation:
// (dev notes); ROM resources and the
// pixel pipeline checked against forced-BBG battles, (dev notes)
// bbgdec.py / bbgcmp.py / bbgpx.py):
//   - BBG entry (0x09D1EFC0 + 12 b): layer ids slot 0 (BG2) / slot 1 (BG3),
//     EVA, EVB, window top (the generator's start row);
//   - layer descriptor (0x09D0BCA0 + 0x90 id): tile / map resources of the
//     SAR archive 0x09D1FB28 (" gcc" / " gb" headers, type 2 = LZ77), its
//     32-colour palette, 4 palette cyclers, velocity, wave, row multipliers;
//   - VRAM as the game lays it out: BG2 tiles at 0x4000 + 448 tiles, map
//     0xE800 (+448 tiles, palette +3); BG3 tiles at 0x8000 + 192 tiles, map
//     0xE000 (+192, palette +5); slot 0 loaded first;
//   - per frame: cyclers, velocity (mode 2 circular), then the row generator
//     (H = Th[u8((pa + k) fh)] - X on rows of the start's parity, the mean
//     of the neighbours on the others), accumulators stepped after;
//   - BG2 over BG3 (equal priority), alpha EVA/EVB where both are opaque
//     (the PPU's own rounding and green precision), backdrop black.
// A fresh load starts like a new battle (accumulators 0, ROM palette).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mother3::bbg {

constexpr int kBbgCount = 243;

// gMonsterData[monster].battle_bg, or -1 for an id outside the table.
int monster_bbg(const std::uint8_t* rom, std::size_t rom_size, int monster);

class Renderer {
public:
    // Loads BBG `bbg` (0..242) and resets it to its first frame. False on a bad
    // index or ROM data (the renderer then draws black).
    bool load(const std::uint8_t* rom, std::size_t rom_size, int bbg);
    int bbg() const { return bbg_; }
    void clear() { bbg_ = -1; layers_ = 0; }
    // One game frame: the battle engine's AppClock work for every layer.
    void step();
    // Paints output pixels [x0,x1) x [y0,y1) of `rgb` (RGB888, `stride`
    // bytes per row): pixel (ox, oy) shows native column ox - left of native
    // row oy - top, as a battle laid out at (left, top) would.
    void render(std::uint8_t* rgb, std::size_t stride, int x0, int y0, int x1, int y1,
                int left, int top) const;

private:
    struct Cycler { std::uint32_t type = 0; int first = 0, last = 0, period = 0, counter = 0; };
    struct Layer {
        bool on = false;
        int char_base = 0, screen_base = 0;
        std::array<std::uint16_t, 256> th{}, tv{};
        int fh = 0, fv = 0;
        std::uint16_t spd_h = 0, spd_v = 0;
        std::uint16_t a0 = 0, a2 = 0, a4 = 0, a6 = 0;
        std::int16_t a8 = 0, aa = 0, vx0 = 0, vy0 = 0;
        std::uint32_t vel_mode = 0;
        std::uint16_t vel_step = 0, vel_t = 0;
        std::array<Cycler, 4> cyc{};
        std::array<std::uint16_t, 32> pal{}, rom_pal{}, shown_pal{};
        int pal_bank = 0;
        // The generation shown this frame.
        int pa = 0, pv = 0, xoff = 0, yoff = 0;
    };
    void reset();
    void row(const Layer& l, int k, int* h, int* v) const;
    int pixel(const Layer& l, int x, int y) const;  // palette index (bank << 4 | i), 0 transparent

    const std::uint8_t* rom_ = nullptr;
    std::size_t rom_size_ = 0;
    int bbg_ = -1;
    int layers_ = 0;
    int eva_ = 0, evb_ = 0, start_ = 0;
    std::vector<std::uint8_t> vram_;
    std::array<Layer, 2> layer_{};
};

}  // namespace mother3::bbg
