// mother3_ui_font.cpp -- see mother3_ui_font.h.
//
// Measured round 36 ((dev notes): otfinfo.txt, advcheck.txt,
// rom_5f_9f.txt, rom_7c_9f.txt):
// - mother-3.otf: 2000 units per em, every outline point on a 2000/11 grid
//   (11 font pixels per em: cap height 8, x-height 6, descent 3). All 52
//   ASCII letters are bit-identical to the cartridge's main font rows 4..14;
//   its advance is max(cartridge advance, ink width + 1).
//   (round 46: so are ! " $ & ( ) * , . / : ; = ? @ ~, and the digits, which
//   the cartridge centres in a 6-pixel cell and the font puts at the left.)
// - Cartridge main font: 16x16 1bpp glyphs at 0x08CE39F0 (32 bytes each, 2
//   bytes per row, MSB left), advances at 0x08D1CE78, both indexed by the
//   game's character code. Cap top on row 4, last row above the baseline 11.
//   Accented codes (dumped): lower case à 80 á 81 â 82 ã 83 ä 84 ç 87 è 88
//   é 89 ê 8A ë 8B ì 8C í 8D î 8E ï 8F ñ 90 ò 92 ó 93 ô 94 õ 95 ö 96 ù 98
//   ú 99 û 9A ü 9B; capitals À 62 Á 63 Â 64 Ã 65 Ä 66 Ç 69 È 6A É 6B Ê 6C
//   Ë 6D Ì 6E Í 6F Î 70 Ï 71 Ñ 72 Ò 74 Ó 75 Ô 76 Õ 77 Ö 78 Ù 7A Ú 7B Û 7C
//   Ü 7D (capitals keep the accent inside the cap height).
#include "mother3_ui_font.h"

#include "gba_bus.h"
#include "host_window.h"          // gbarecomp::UiPixelGlyph
#include "runtime_bus_bridge.h"   // gbarecomp::active_bus

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace mother3::uifont {
namespace {

constexpr const char* kPtbrSha1 = "330c62deaf9d285ce316e13a65feb784cec9030f";
constexpr std::uint32_t kFont = 0x08CE39F0, kFontWidths = 0x08D1CE78;
constexpr int kFirstRow = 4, kBaselineRow = 12;   // cap top; first row below the baseline

bool g_enabled = false;

struct Map { unsigned short cp; unsigned char code; };
constexpr Map kMap[] = {
    {0xC0, 0x62}, {0xC1, 0x63}, {0xC2, 0x64}, {0xC3, 0x65}, {0xC4, 0x66}, {0xC7, 0x69},
    {0xC8, 0x6A}, {0xC9, 0x6B}, {0xCA, 0x6C}, {0xCB, 0x6D}, {0xCC, 0x6E}, {0xCD, 0x6F},
    {0xCE, 0x70}, {0xCF, 0x71}, {0xD1, 0x72}, {0xD2, 0x74}, {0xD3, 0x75}, {0xD4, 0x76},
    {0xD5, 0x77}, {0xD6, 0x78}, {0xD9, 0x7A}, {0xDA, 0x7B}, {0xDB, 0x7C}, {0xDC, 0x7D},
    {0xE0, 0x80}, {0xE1, 0x81}, {0xE2, 0x82}, {0xE3, 0x83}, {0xE4, 0x84}, {0xE7, 0x87},
    {0xE8, 0x88}, {0xE9, 0x89}, {0xEA, 0x8A}, {0xEB, 0x8B}, {0xEC, 0x8C}, {0xED, 0x8D},
    {0xEE, 0x8E}, {0xEF, 0x8F}, {0xF1, 0x90}, {0xF2, 0x92}, {0xF3, 0x93}, {0xF4, 0x94},
    {0xF5, 0x95}, {0xF6, 0x96}, {0xF9, 0x98}, {0xFA, 0x99}, {0xFB, 0x9A}, {0xFC, 0x9B},
};

// Symbols the cartridge does not have in this style, on the same grid: code,
// width, rows above the baseline, advance, rows (MSB = left pixel).
struct Symbol { char ch; signed char width, top, advance, height; std::uint16_t rows[11]; };
constexpr Symbol kSymbols[] = {
    {'#', 5, 7, 6, 7, {0x5000, 0x5000, 0xF800, 0x5000, 0xF800, 0x5000, 0x5000}},
    {'%', 9, 7, 10, 7, {0x6200, 0x9400, 0x9400, 0x6B00, 0x1480, 0x1480, 0x2300}},
    {'\'', 1, 8, 2, 2, {0x8000, 0x8000}},
    {'+', 5, 5, 6, 5, {0x2000, 0x2000, 0xF800, 0x2000, 0x2000}},
    {'-', 4, 3, 5, 1, {0x7000}},
    {'<', 6, 5, 7, 5, {0x0C00, 0x3000, 0xC000, 0x3000, 0x0C00}},
    {'>', 6, 5, 7, 5, {0xC000, 0x3000, 0x0C00, 0x3000, 0xC000}},
    {'[', 2, 7, 3, 10, {0xC000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0xC000}},
    {'\\', 4, 8, 5, 8, {0x8000, 0x8000, 0x4000, 0x4000, 0x2000, 0x2000, 0x1000, 0x1000}},
    {']', 2, 7, 3, 10, {0xC000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0xC000}},
    {'^', 5, 8, 6, 3, {0x2000, 0x5000, 0x8800}},
    {'_', 5, 1, 6, 1, {0xF800}},
    {'`', 2, 8, 3, 2, {0x8000, 0x4000}},
    {'{', 3, 8, 4, 11, {0x2000, 0x4000, 0x4000, 0x4000, 0x4000, 0x8000, 0x4000, 0x4000, 0x4000, 0x4000, 0x2000}},
    {'|', 1, 8, 2, 11, {0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000}},
    {'}', 3, 8, 4, 11, {0x8000, 0x4000, 0x4000, 0x4000, 0x4000, 0x2000, 0x4000, 0x4000, 0x4000, 0x4000, 0x8000}},
};

struct Rom {
    const std::uint8_t* p = nullptr;
    std::size_t size = 0;
    bool in(std::uint32_t a, std::size_t n) const {
        return p && a >= 0x08000000u && std::size_t(a - 0x08000000u) + n <= size;
    }
    unsigned r8(std::uint32_t a) const { return p[a - 0x08000000u]; }
    std::uint16_t row(unsigned code, int r) const {
        const std::uint32_t a = kFont + 32u * code + 2u * unsigned(r);
        return std::uint16_t((r8(a) << 8) | r8(a + 1));
    }
};

// The mapped cartridge, checked once: 'M' as the game draws it.
bool cartridge_font(Rom* out) {
    static int state = 0;   // 0 unchecked, 1 ok, -1 not this font
    auto* bus = gbarecomp::active_bus();
    if (!bus || !bus->rom_ptr()) return false;
    Rom m{bus->rom_ptr(), bus->rom_size()};
    if (state == 0) {
        bool ok = m.in(kFont, 0xA0 * 32) && m.in(kFontWidths, 0xA0);
        static const std::uint16_t kM[8] = {0x8200, 0x8200, 0xC600, 0xC600, 0xAA00, 0xAA00, 0x9200, 0x9200};
        const unsigned code_m = 'M' - 0x20;
        for (int r = 0; ok && r < 8; ++r) ok = m.row(code_m, kFirstRow + r) == kM[r];
        ok = ok && m.r8(kFontWidths + code_m) == 8;
        state = ok ? 1 : -1;
        if (!ok) std::fprintf(stderr, "[mother3:uifont] cartridge font not found at %08X\n", kFont);
    }
    if (state < 0) return false;
    *out = m;
    return true;
}

}  // namespace

void enable(const char* rom_sha1) {
    if (!rom_sha1) return;
    std::string sha(rom_sha1);
    for (char& ch : sha) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (sha != kPtbrSha1) return;
    if (const char* e = std::getenv("MOTHER3_UI_FONT"); e && *e == '0') {
        std::fprintf(stderr, "[mother3:uifont] off (MOTHER3_UI_FONT=0)\n");
        return;
    }
    g_enabled = true;
}

bool enabled() { return g_enabled; }

int pixel_em() { return 11; }

bool pixel_glyph(unsigned codepoint, gbarecomp::UiPixelGlyph* out) {
    if (!out) return false;
    *out = gbarecomp::UiPixelGlyph{};
    // Drawn on the font's grid, at the height of its hyphen (3 font pixels
    // above the baseline).
    if (codepoint == 0x2014) {   // em dash
        out->rows[5] = 0x7F00;
        out->width = 8; out->height = 11; out->top = 8; out->advance = 9;
        return true;
    }
    if (codepoint == 0x2022) {   // bullet
        out->rows[4] = out->rows[5] = 0x6000;
        out->width = 3; out->height = 11; out->top = 8; out->advance = 4;
        return true;
    }
    Rom m;
    if (!cartridge_font(&m)) return false;
    if (codepoint == ' ') {
        out->advance = 2;
        return true;
    }
    if (codepoint > ' ' && codepoint < 0x7F) {
        for (const Symbol& s : kSymbols)
            if (unsigned(s.ch) == codepoint) {
                for (int r = 0; r < s.height; ++r) out->rows[r] = s.rows[r];
                out->width = s.width; out->height = s.height; out->top = s.top; out->advance = s.advance;
                return true;
            }
        const unsigned code = codepoint - 0x20;
        int first = 16, last = -1, left = 16, right = -1;
        for (int r = 0; r < 16; ++r)
            for (int x = 0; x < 16; ++x)
                if (m.row(code, r) & (0x8000u >> x)) {
                    if (r < first) first = r;
                    last = r;
                    if (x < left) left = x;
                    if (x > right) right = x;
                }
        if (last < 0) return false;
        for (int r = first; r <= last; ++r) out->rows[r - first] = std::uint16_t(m.row(code, r) << left);
        out->width = right - left + 1;
        out->height = last - first + 1;
        out->top = kBaselineRow - first;
        // Digits, ':' ';' and '@' sit at the left of their cell, one pixel
        // apart; everything else keeps the cartridge's cell.
        const bool tight = (codepoint >= '0' && codepoint <= '9') || codepoint == ':' || codepoint == ';' ||
                           codepoint == '@';
        const int adv = int(m.r8(kFontWidths + code));
        if (!tight) out->left = left;
        out->advance = tight ? out->width + 1 : (adv > right + 2 ? adv : right + 2);
        return true;
    }
    unsigned code = 0;
    for (const Map& e : kMap)
        if (e.cp == codepoint) { code = e.code; break; }
    if (!code) return false;
    // Rows 4..14 (the em), widened to any ink outside them.
    int first = kFirstRow, last = kFirstRow + 10, ink = 0;
    for (int r = 0; r < 16; ++r) {
        const std::uint16_t bits = m.row(code, r);
        if (!bits) continue;
        if (r < first) first = r;
        if (r > last) last = r;
        for (int x = 15; x >= 0; --x)
            if (bits & (0x8000u >> x)) { if (x + 1 > ink) ink = x + 1; break; }
    }
    if (!ink) return false;
    for (int r = first; r <= last; ++r) out->rows[r - first] = m.row(code, r);
    out->width = ink;
    out->height = last - first + 1;
    out->top = kBaselineRow - first;
    const int adv = int(m.r8(kFontWidths + code));
    out->advance = adv > ink + 1 ? adv : ink + 1;
    return true;
}

}  // namespace mother3::uifont
