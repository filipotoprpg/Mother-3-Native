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
// - The cartridge's font: mother3_rom_font.cpp.
#include "mother3_ui_font.h"

#include "mother3_rom_font.h"
#include "mother3_language.h"
#include "host_window.h"          // gbarecomp::UiPixelGlyph

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace mother3::uifont {
namespace {

constexpr int kBaselineRow = romfont::kBaseline;   // first row below the baseline

bool g_enabled = false;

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

}  // namespace

void enable(const char* rom_sha1) {
    if (!lang::game(rom_sha1)) return;
    if (const char* e = std::getenv("MOTHER3_UI_FONT"); e && *e == '0') {
        std::fprintf(stderr, "[mother3:uifont] off (MOTHER3_UI_FONT=0)\n");
        return;
    }
    g_enabled = true;
}

bool enabled() { return g_enabled; }

int pixel_em() { return 11; }

std::string characters() {
    return lang::characters() + (lang::current() == lang::kJapanese ? romfont::all_names() : std::string());
}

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
    if (codepoint == ' ') {
        out->advance = 2;
        return true;
    }
    if (codepoint < 0x7F)
        for (const Symbol& s : kSymbols)
            if (unsigned(s.ch) == codepoint) {
                for (int r = 0; r < s.height; ++r) out->rows[r] = s.rows[r];
                out->width = s.width; out->height = s.height; out->top = s.top; out->advance = s.advance;
                return true;
            }
    romfont::Glyph g;
    if (!romfont::glyph(codepoint, &g)) return false;
    int first = 16, last = -1, left = 16, right = -1;
    for (int r = 0; r < 16; ++r)
        for (int x = 0; x < 16; ++x)
            if (g.rows[r] & (0x8000u >> x)) {
                if (r < first) first = r;
                last = r;
                if (x < left) left = x;
                if (x > right) right = x;
            }
    if (last < 0) {   // a blank of the writing system
        if (codepoint != 0x3000) return false;
        first = last = 4; left = right = 0;
    }
    for (int r = first; r <= last; ++r) out->rows[r - first] = std::uint16_t(g.rows[r] << left);
    out->width = right - left + 1;
    out->height = last - first + 1;
    out->top = kBaselineRow - first;
    // Digits, ':' ';' and '@' sit at the left of their cell, one pixel apart;
    // everything else keeps the cartridge's cell. Among Japanese characters the
    // digits keep it too: "1" was lost between them.
    const bool tight = lang::current() != lang::kJapanese && ((codepoint >= '0' && codepoint <= '9') || codepoint == ':' || codepoint == ';' || codepoint == '@');
    if (!tight) out->left = left;
    out->advance = tight ? out->width + 1 : (g.advance > right + 2 ? g.advance : right + 2);
    return true;
}

}  // namespace mother3::uifont
