// mother3_rom_sprite.h -- field sprites decoded straight from the cartridge
// (PT-BR ROM; the same tables as JP). Shared by the save screen's frog
// (mother3_save_view.cpp) and the Depuração character editor
// (mother3_debug_menu.cpp). Read-only on the ROM image; no guest state.
//
// Layout (measured on the PT-BR ROM, round 7 and round 36):
// - Blobs: u32 count, then u32 offsets (from the blob start) of each entry.
// - Frame bank 0x09A442A4, entry = sprite: u16 at +2 is the offset of the
//   frame list; the list is u16 frame count, then the frames in order, each
//   u16 piece count n (1..8), n pieces of 4 bytes (s8 dy, s8 dx, u16 shape
//   << 14 | size << 12 | vflip 0x800 | hflip 0x400 | first tile 0x3FF), then
//   a u16 not used here. Piece offsets are from the object's position.
//   Frame 0 of a character stands facing down.
// - Sheet bank 0x094383E4, entry = sprite: the 4bpp tiles (32 bytes each).
// - Sprite info table: entry 0 of blob 0x09433D7C, 12 bytes per sprite; byte
//   1 bits 0-3 pick one of the shared field palettes (entry 0 of blob
//   0x09A41548, 32 bytes each); with bit 4 set a sprite above 255 has its
//   own palette, entry sprite - 255 of the same blob (the decomp's
//   sub_08030190 / sub_08030354; checked against live OBJ palette RAM).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mother3::romsprite {

constexpr std::uint32_t kFrameBank0 = 0x09A442A4;
constexpr std::uint32_t kSheetBank0 = 0x094383E4;
constexpr std::uint32_t kSpriteInfo = 0x09433D7C;
constexpr std::uint32_t kFieldPalettes = 0x09A41548;

struct Rom {
    const std::uint8_t* p = nullptr;
    std::size_t size = 0;
    bool in(std::uint32_t a, std::size_t n) const {
        return p && a >= 0x08000000u && std::size_t(a - 0x08000000u) + n <= size;
    }
    unsigned r8(std::uint32_t a) const { return p[a - 0x08000000u]; }
    unsigned r16(std::uint32_t a) const { return r8(a) | (r8(a + 1) << 8); }
    std::uint32_t r32(std::uint32_t a) const { return r16(a) | (std::uint32_t(r16(a + 2)) << 16); }
    // Entry `index` of the blob at `src` (0 = none).
    std::uint32_t blob(std::uint32_t src, unsigned index) const {
        if (!in(src, 8) || index >= r32(src) || !in(src + 4 * (index + 1), 4)) return 0;
        const std::uint32_t off = r32(src + 4 * (index + 1));
        return off ? src + off : 0;
    }
};

// One frame: colour indices (0 = transparent), w x h, its top-left pixel at
// the object's position + (ox, oy).
struct Frame {
    int w = 0, h = 0, ox = 0, oy = 0;
    std::vector<std::uint8_t> ci;
    unsigned at(int x, int y) const { return ci[std::size_t(y) * std::size_t(w) + std::size_t(x)]; }
};

// Frames 0 .. max_frames-1 of field sprite `sprite`, in order. Stops at the
// sprite's frame count or at the first frame that cannot be decoded; returns
// how many frames are in `out`.
inline int decode_frames(const std::uint8_t* rom, std::size_t size, unsigned sprite, int max_frames,
                         std::vector<Frame>* out) {
    static const int kW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static const int kH[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    out->clear();
    const Rom m{rom, size};
    const std::uint32_t rec = m.blob(kFrameBank0, sprite);
    const std::uint32_t sheet = m.blob(kSheetBank0, sprite);
    if (!rec || !sheet || !m.in(rec, 8)) return 0;
    const std::uint32_t base = rec + m.r16(rec + 2);
    if (!m.in(base, 2)) return 0;
    const int count = std::min(int(m.r16(base)), max_frames);
    std::uint32_t p = base + 2;
    struct Piece { int dx, dy, w, h; bool hf, vf; std::uint32_t tiles; };
    for (int f = 0; f < count; ++f) {
        if (!m.in(p, 4)) break;
        const unsigned n = m.r16(p);
        if (n == 0 || n > 8 || !m.in(p, 4 + 4 * n)) break;
        int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20);
        std::vector<Piece> pieces;
        for (unsigned k = 0; k < n; ++k) {
            const std::uint32_t q = p + 2 + 4 * k;
            const int dy = std::int8_t(m.r8(q)), dx = std::int8_t(m.r8(q + 1));
            const unsigned hw = m.r16(q + 2);
            const int shape = int(hw >> 14), sz = int((hw >> 12) & 3);
            if (shape >= 3) continue;
            Piece pc{dx, dy, kW[shape][sz], kH[shape][sz], (hw & 0x400) != 0, (hw & 0x800) != 0,
                     sheet + (hw & 0x3FF) * 32};
            if (!m.in(pc.tiles, std::size_t(pc.w) * std::size_t(pc.h) / 2)) continue;
            pieces.push_back(pc);
            x0 = std::min(x0, dx); y0 = std::min(y0, dy);
            x1 = std::max(x1, dx + pc.w); y1 = std::max(y1, dy + pc.h);
        }
        if (pieces.empty()) break;
        Frame fr;
        fr.ox = x0; fr.oy = y0;
        fr.w = x1 - x0; fr.h = y1 - y0;
        fr.ci.assign(std::size_t(fr.w) * std::size_t(fr.h), 0);
        for (const Piece& pc : pieces)
            for (int y = 0; y < pc.h; ++y)
                for (int x = 0; x < pc.w; ++x) {
                    const int tx = x / 8, ty = y / 8;
                    const std::uint32_t t = pc.tiles + std::uint32_t((ty * (pc.w / 8) + tx) * 32);
                    const unsigned b = m.r8(t + std::uint32_t((y % 8) * 4 + (x % 8) / 2));
                    const unsigned ci = (x & 1) ? (b >> 4) : (b & 15);
                    if (!ci) continue;
                    const int X = pc.dx - x0 + (pc.hf ? pc.w - 1 - x : x);
                    const int Y = pc.dy - y0 + (pc.vf ? pc.h - 1 - y : y);
                    fr.ci[std::size_t(Y) * std::size_t(fr.w) + std::size_t(X)] = std::uint8_t(ci);
                }
        out->push_back(std::move(fr));
        p += 4 + 4 * n;
    }
    return int(out->size());
}

// The 16 colours (GBA BGR555) the field gives `sprite`.
inline bool field_palette(const std::uint8_t* rom, std::size_t size, unsigned sprite, std::uint16_t out[16]) {
    const Rom m{rom, size};
    const std::uint32_t info = m.blob(kSpriteInfo, 0);
    if (!info || !m.in(info + 12 * sprite, 12)) return false;
    const unsigned b = m.r8(info + 12 * sprite + 1);
    std::uint32_t pal = 0;
    if ((b & 0x10) && sprite > 255) pal = m.blob(kFieldPalettes, sprite - 255);
    else if (const std::uint32_t shared = m.blob(kFieldPalettes, 0)) pal = shared + 32 * (b & 15);
    if (!pal || !m.in(pal, 32)) return false;
    for (int i = 0; i < 16; ++i) out[i] = std::uint16_t(m.r16(pal + 2 * std::uint32_t(i)) & 0x7FFF);
    return true;
}

}  // namespace mother3::romsprite
