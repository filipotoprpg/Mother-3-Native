// mother3_bbg_render.cpp -- see mother3_bbg_render.h.
#include "mother3_bbg_render.h"

#include <algorithm>
#include <cstring>

namespace mother3::bbg {

namespace {

constexpr std::uint32_t kRomBase = 0x08000000u;
constexpr std::uint32_t kArchive = 0x09D1FB28u;   // SAR: u32 'sar ', u32 count, {u32 offset, u32 size}[]
constexpr std::uint32_t kDescs = 0x09D0BCA0u;     // layer descriptors, 0x90 bytes each
constexpr std::uint32_t kBbgs = 0x09D1EFC0u;      // BBG entries, 12 bytes each
constexpr std::uint32_t kWaves = 0x081006BCu;     // 8 wave tables, 256 x s16
constexpr std::uint32_t kSine = 0x080EF880u;      // gBattleSineTable, 1280 x u32
constexpr std::uint32_t kMonsters = 0x080D0D28u;  // gMonsterData, 0x90 per monster
constexpr int kMonsterCount = 0x200;
constexpr std::uint32_t kHeaderBg = 0x20206762u, kHeaderCcg = 0x20676363u;

struct Rom {
    const std::uint8_t* p;
    std::size_t n;
    bool ok(std::uint32_t a, std::size_t len) const {
        return a >= kRomBase && a - kRomBase + len <= n;
    }
    unsigned u8(std::uint32_t a) const { return ok(a, 1) ? p[a - kRomBase] : 0u; }
    unsigned u16(std::uint32_t a) const {
        return ok(a, 2) ? unsigned(p[a - kRomBase]) | (unsigned(p[a - kRomBase + 1]) << 8) : 0u;
    }
    std::uint32_t u32(std::uint32_t a) const { return u16(a) | (std::uint32_t(u16(a + 2)) << 16); }
    int s16(std::uint32_t a) const { return static_cast<std::int16_t>(u16(a)); }
};

// GBA BIOS LZ77 (type 0x10) at `a`; empty on bad data.
std::vector<std::uint8_t> lz77(const Rom& rom, std::uint32_t a) {
    std::vector<std::uint8_t> out;
    const std::uint32_t hdr = rom.u32(a);
    if ((hdr & 0xFFu) != 0x10u) return out;
    const std::size_t n = hdr >> 8;
    if (n > 0x40000) return out;
    out.reserve(n);
    std::uint32_t p = a + 4;
    while (out.size() < n) {
        if (!rom.ok(p, 1)) return {};
        const unsigned flags = rom.u8(p++);
        for (int b = 0; b < 8 && out.size() < n; ++b) {
            if (flags & (0x80u >> b)) {
                if (!rom.ok(p, 2)) return {};
                const unsigned v = (rom.u8(p) << 8) | rom.u8(p + 1);
                p += 2;
                const std::size_t len = (v >> 12) + 3, disp = (v & 0xFFFu) + 1;
                if (disp > out.size()) return {};
                for (std::size_t i = 0; i < len && out.size() < n; ++i) out.push_back(out[out.size() - disp]);
            } else {
                if (!rom.ok(p, 1)) return {};
                out.push_back(static_cast<std::uint8_t>(rom.u8(p++)));
            }
        }
    }
    return out;
}

// LoadRes(archive, idx) + CCGHandle / BGHandle init: a headed type-2
// resource is LZ77 from +0xC; anything else is used raw from its start.
std::vector<std::uint8_t> resource(const Rom& rom, unsigned idx, std::uint32_t magic) {
    if (idx >= rom.u32(kArchive + 4)) return {};
    const std::uint32_t a = kArchive + rom.u32(kArchive + 8 + 8 * idx);
    const std::uint32_t size = rom.u32(kArchive + 12 + 8 * idx);
    if (!rom.ok(a, size) || size == 0) return {};
    if (rom.u32(a) == magic && rom.u16(a + 4) == 2) return lz77(rom, a + 0xC);
    return std::vector<std::uint8_t>(rom.p + (a - kRomBase), rom.p + (a - kRomBase) + size);
}

int sine_entry(const Rom& rom, int i) {
    const std::uint32_t e = rom.u32(kSine + 4u * static_cast<std::uint32_t>(i));
    return static_cast<std::int32_t>(e << 8) >> 16;
}

inline std::uint16_t blend(std::uint16_t top, std::uint16_t bottom, unsigned eva, unsigned evb) {
    eva = std::min(eva, 16u);
    evb = std::min(evb, 16u);
    const unsigned tr = top & 31u, tg = ((top >> 4) & 62u) | (top >> 15), tb = (top >> 10) & 31u;
    const unsigned br = bottom & 31u, bg = ((bottom >> 4) & 62u) | (bottom >> 15), bb = (bottom >> 10) & 31u;
    const unsigned r = std::min(31u, (tr * eva + br * evb + 8u) >> 4);
    const unsigned g6 = std::min(63u, (tg * eva + bg * evb + 8u) >> 4);
    const unsigned b = std::min(31u, (tb * eva + bb * evb + 8u) >> 4);
    return static_cast<std::uint16_t>((b << 10) | ((g6 >> 1) << 5) | r);
}

inline void put555(std::uint8_t* d, std::uint16_t c) {
    const unsigned r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
    d[0] = static_cast<std::uint8_t>((r << 3) | (r >> 2));
    d[1] = static_cast<std::uint8_t>((g << 3) | (g >> 2));
    d[2] = static_cast<std::uint8_t>((b << 3) | (b >> 2));
}

}  // namespace

int monster_bbg(const std::uint8_t* rom, std::size_t rom_size, int monster) {
    if (!rom || monster < 0 || monster >= kMonsterCount) return -1;
    const Rom r{rom, rom_size};
    const std::uint32_t a = kMonsters + 0x90u * static_cast<std::uint32_t>(monster) + 0xAu;
    if (!r.ok(a, 1)) return -1;
    const int b = static_cast<int>(r.u8(a));
    return b < kBbgCount ? b : -1;
}

bool Renderer::load(const std::uint8_t* rom, std::size_t rom_size, int bbg) {
    clear();
    rom_ = rom;
    rom_size_ = rom_size;
    if (!rom || bbg < 0 || bbg >= kBbgCount) return false;
    const Rom r{rom, rom_size};
    const std::uint32_t e = kBbgs + 12u * static_cast<std::uint32_t>(bbg);
    if (!r.ok(e, 12) || !r.ok(kArchive, 8) || r.u32(kArchive) != 0x20726173u) return false;  // 'sar '
    eva_ = static_cast<int>(r.u16(e + 4));
    evb_ = static_cast<int>(r.u16(e + 6));
    start_ = static_cast<int>(r.u16(e + 8));
    vram_.assign(0x10000, 0);
    static constexpr int kCharBase[2] = {0x4000, 0x8000}, kTileOff[2] = {448, 192};
    static constexpr int kScreenBase[2] = {0xE800, 0xE000}, kPalBank[2] = {3, 5};
    for (int s = 0; s < 2; ++s) {
        Layer& l = layer_[s];
        l = Layer{};
        const unsigned id = r.u16(e + 2u * static_cast<unsigned>(s));
        if (!id) continue;
        const std::uint32_t d = kDescs + 0x90u * id;
        if (!r.ok(d, 0x90)) continue;
        const std::vector<std::uint8_t> tiles = resource(r, r.u16(d), kHeaderCcg);
        const std::vector<std::uint8_t> map = resource(r, r.u16(d + 2), kHeaderBg);
        if (tiles.empty() || map.size() < 2) continue;
        const int a = kCharBase[s] + kTileOff[s] * 32;
        const std::size_t nt = std::min<std::size_t>(tiles.size(), static_cast<std::size_t>(0x10000 - a));
        std::memcpy(vram_.data() + a, tiles.data(), nt);
        for (std::size_t i = 0; i < 1024 && 2 * i + 1 < map.size(); ++i) {
            const unsigned m = map[2 * i] | (unsigned(map[2 * i + 1]) << 8);
            const unsigned v = (m & 0x0C00u) | (((m & 0x3FFu) + kTileOff[s]) & 0x3FFu) |
                               ((((m >> 12) + kPalBank[s]) & 15u) << 12);
            vram_[kScreenBase[s] + 2 * i] = static_cast<std::uint8_t>(v);
            vram_[kScreenBase[s] + 2 * i + 1] = static_cast<std::uint8_t>(v >> 8);
        }
        l.on = true;
        l.char_base = kCharBase[s];
        l.screen_base = kScreenBase[s];
        l.pal_bank = kPalBank[s];
        for (int i = 0; i < 32; ++i) l.rom_pal[i] = static_cast<std::uint16_t>(r.u16(d + 4 + 2 * i));
        for (int c = 0; c < 4; ++c) {
            const std::uint32_t ca = d + 0x44u + 12u * static_cast<std::uint32_t>(c);
            l.cyc[c].type = r.u32(ca);
            l.cyc[c].first = static_cast<int>(r.u16(ca + 4));
            l.cyc[c].last = static_cast<int>(r.u16(ca + 6));
            l.cyc[c].period = r.s16(ca + 8);
        }
        const std::uint32_t w = std::min<std::uint32_t>(r.u32(d + 0x78), 7u);
        const int amp_h = r.s16(d + 0x7C), amp_v = r.s16(d + 0x7E);
        for (int i = 0; i < 256; ++i) {
            const int wv = r.s16(kWaves + 0x200u * w + 2u * static_cast<std::uint32_t>(i));
            l.th[i] = static_cast<std::uint16_t>(wv * amp_h / 256 + 8);       // C division: toward zero
            l.tv[i] = static_cast<std::uint16_t>(wv * amp_v / 256 + 0x30);
        }
        l.fh = static_cast<int>(r.u8(d + 0x80));
        l.fv = static_cast<int>(r.u8(d + 0x82));
        l.spd_h = static_cast<std::uint16_t>(r.u16(d + 0x84));
        l.spd_v = static_cast<std::uint16_t>(r.u16(d + 0x86));
        l.vel_mode = r.u32(d + 0x88);
        l.vel_step = static_cast<std::uint16_t>(r.u16(d + 0x8C));
        l.vx0 = static_cast<std::int16_t>(r.s16(d + 0x74));
        l.vy0 = static_cast<std::int16_t>(r.s16(d + 0x76));
        ++layers_;
    }
    bbg_ = bbg;
    reset();
    step();   // the first table is generated before the first frame shows it
    return true;
}

void Renderer::reset() {
    for (Layer& l : layer_) {
        if (!l.on) continue;
        l.a0 = l.a2 = l.a4 = l.a6 = 0;
        l.a8 = l.vx0;
        l.aa = l.vy0;
        l.vel_t = 0;
        l.pal = l.rom_pal;
        for (Cycler& c : l.cyc) c.counter = 0;
    }
}

void Renderer::step() {
    if (bbg_ < 0) return;
    const Rom r{rom_, rom_size_};
    for (Layer& l : layer_) {
        if (!l.on) continue;
        // The palette a battle frame shows is one cycler call behind its table
        // (measured: BBG 1 / 63, the rotation reaches PAL one frame after the
        // call), so this generation is drawn with the palette before the call.
        l.shown_pal = l.pal;
        // Palette cyclers (sub_0806F600 / sub_0806F6E0): every `period` frames
        // colours first..last of the layer palette rotate left by 1 (types 1,
        // 3, 4: types 3/4 only act on counter 0, where they rotate by 1) or by
        // n - 1 (type 2).
        for (Cycler& c : l.cyc) {
            if (c.period > 0 && c.counter == 0 && c.type >= 1 && c.type <= 4) {
                const int n = c.last - c.first + 1;
                if (c.first >= 0 && n > 0 && c.first + n <= 32) {
                    const int shift = c.type == 2 ? n - 1 : 1;
                    std::array<std::uint16_t, 32> old = l.pal;
                    for (int i = 0; i < n; ++i) l.pal[c.first + i] = old[c.first + (i + shift) % n];
                }
            }
            if (++c.counter >= c.period) c.counter = 0;
        }
        // Velocity mode 2 (sub_0806F8B0): circular scroll. The angle comes
        // from the current t, which then steps; sub_08069594 multiplies two
        // s16 and keeps bits 8..23 (checked: BBG 15 at age 57, A4/A6/A8/AA/t
        // equal the battle's RAM).
        if (l.vel_mode == 2) {
            const int i = (static_cast<std::int16_t>(l.vel_t) / 32) & 0x3FF;
            auto mul = [](int a, int b) {
                return static_cast<std::int16_t>(static_cast<std::int32_t>(static_cast<std::uint32_t>(a * b) << 8) >> 16);
            };
            l.a8 = mul(l.vx0, sine_entry(r, i + 256));
            l.aa = mul(l.vy0, sine_entry(r, i));
            l.vel_t = static_cast<std::uint16_t>(l.vel_t + l.vel_step);
        }
        // Generator (sub_0806F380): this frame's generation, then the steps.
        l.pa = static_cast<std::int16_t>(l.a0) >> 8;
        l.pv = static_cast<std::int16_t>(l.a2) >> 8;
        l.xoff = static_cast<std::int8_t>(static_cast<std::uint8_t>(static_cast<std::int16_t>(l.a4) >> 8));
        l.yoff = static_cast<std::int8_t>(static_cast<std::uint8_t>(static_cast<std::int16_t>(l.a6) >> 8));
        l.a0 = static_cast<std::uint16_t>(l.a0 + l.spd_h);
        l.a2 = static_cast<std::uint16_t>(l.a2 + l.spd_v);
        l.a4 = static_cast<std::uint16_t>(l.a4 + static_cast<std::uint16_t>(l.a8));
        l.a6 = static_cast<std::uint16_t>(l.a6 + static_cast<std::uint16_t>(l.aa));
    }
}

void Renderer::row(const Layer& l, int k, int* h, int* v) const {
    auto direct = [&](int kk, int* hh, int* vv) {
        *hh = (l.th[static_cast<std::uint8_t>((l.pa + kk) * l.fh)] - l.xoff) & 0xFFFF;
        *vv = (l.tv[static_cast<std::uint8_t>((l.pv + kk) * l.fv)] - l.yoff) & 0xFFFF;
    };
    if (((k - start_) & 1) == 0) { direct(k, h, v); return; }
    int h0, v0, h1, v1;
    direct(k - 1, &h0, &v0);
    direct(k + 1, &h1, &v1);
    *h = ((h0 + h1) >> 1) & 0xFFFF;
    *v = ((v0 + v1) >> 1) & 0xFFFF;
}

int Renderer::pixel(const Layer& l, int x, int y) const {
    const int at = l.screen_base + 2 * (((y >> 3) & 31) * 32 + ((x >> 3) & 31));
    const unsigned m = vram_[at] | (unsigned(vram_[at + 1]) << 8);
    const int px = (m & 0x400u) ? 7 - (x & 7) : (x & 7);
    const int py = (m & 0x800u) ? 7 - (y & 7) : (y & 7);
    const int a = l.char_base + static_cast<int>(m & 0x3FFu) * 32 + py * 4 + px / 2;
    if (a >= 0x10000) return 0;
    const unsigned b = vram_[a];
    const unsigned i = (px & 1) ? (b >> 4) : (b & 15u);
    return i ? static_cast<int>(((m >> 12) << 4) | i) : 0;
}

void Renderer::render(std::uint8_t* rgb, std::size_t stride, int x0, int y0, int x1, int y1,
                      int left, int top) const {
    if (!rgb || x1 <= x0 || y1 <= y0) return;
    if (bbg_ < 0 || layers_ == 0) {
        for (int y = y0; y < y1; ++y) std::memset(rgb + static_cast<std::size_t>(y) * stride + 3u * x0, 0, 3u * (x1 - x0));
        return;
    }
    std::array<std::uint16_t, 256> pal{};
    for (const Layer& l : layer_) {
        if (!l.on) continue;
        for (int i = 0; i < 32; ++i) pal[(l.pal_bank * 16 + i) & 255] = l.shown_pal[i];
    }
    const Layer& l2 = layer_[0];
    const Layer& l3 = layer_[1];
    for (int oy = y0; oy < y1; ++oy) {
        const int k = oy - top;
        int h2 = 0, v2 = 0, h3 = 0, v3 = 0;
        if (l2.on) row(l2, k, &h2, &v2);
        if (l3.on) row(l3, k, &h3, &v3);
        std::uint8_t* d = rgb + static_cast<std::size_t>(oy) * stride + 3u * static_cast<std::size_t>(x0);
        for (int ox = x0; ox < x1; ++ox, d += 3) {
            const int x = ox - left;
            const int c2 = l2.on ? pixel(l2, (x + h2) & 255, (k + v2) & 255) : 0;
            const int c3 = l3.on ? pixel(l3, (x + h3) & 255, (k + v3) & 255) : 0;
            std::uint16_t c = 0;
            if (c2 && c3) c = blend(pal[c2], pal[c3], static_cast<unsigned>(eva_), static_cast<unsigned>(evb_));
            else if (c2) c = pal[c2];
            else if (c3) c = pal[c3];
            put555(d, c);
        }
    }
}

}  // namespace mother3::bbg
