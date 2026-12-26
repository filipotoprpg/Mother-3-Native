// mother3_rom_font.cpp -- see mother3_rom_font.h.
//
// Measured (round 36: (dev notes); round 50: round50\fcmp*.py):
// - The font is at 0x08CE39F0 in the three versions, each in its own layout.
//   Portuguese: 16x16 1bpp, 32 bytes a letter, 2 bytes a row. English (v1.3):
//   the same drawings in 8x8 tiles, 32 bytes a letter: rows 4..11 are bytes
//   8..15, rows 12..19 bytes 24..31 (all 0x9F letters compared: identical).
//   Both: advances at 0x08D1CE78, code = ASCII - 0x20, accents in kAccents.
// - Japanese: from 0x08CE39F8, 22 bytes a character: its Shift-JIS code (big
//   endian), then 10 rows of 2 bytes, 6680 characters in JIS X 0208 order. The
//   game's texts use the number of the character.
#include "mother3_rom_font.h"

#include "gba_bus.h"
#include "mother3_language.h"
#include "runtime_bus_bridge.h"   // gbarecomp::active_bus

#include <cstdio>
#include <fstream>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <iconv.h>
#endif

namespace mother3::romfont {
namespace {

constexpr std::uint32_t kRom = 0x08000000u, kFont = 0x08CE39F0u, kWidths = 0x08D1CE78u;
constexpr std::uint32_t kJapanese = 0x08CE39F8u;
constexpr unsigned kLatinCodes = 0xA0, kJapaneseSize = 22, kJapaneseCount = 6680;

struct Accent { unsigned short cp; unsigned char code; };
constexpr Accent kAccents[] = {
    {0xC0, 0x62}, {0xC1, 0x63}, {0xC2, 0x64}, {0xC3, 0x65}, {0xC4, 0x66}, {0xC7, 0x69},
    {0xC8, 0x6A}, {0xC9, 0x6B}, {0xCA, 0x6C}, {0xCB, 0x6D}, {0xCC, 0x6E}, {0xCD, 0x6F},
    {0xCE, 0x70}, {0xCF, 0x71}, {0xD1, 0x72}, {0xD2, 0x74}, {0xD3, 0x75}, {0xD4, 0x76},
    {0xD5, 0x77}, {0xD6, 0x78}, {0xD9, 0x7A}, {0xDA, 0x7B}, {0xDB, 0x7C}, {0xDC, 0x7D},
    {0xE0, 0x80}, {0xE1, 0x81}, {0xE2, 0x82}, {0xE3, 0x83}, {0xE4, 0x84}, {0xE7, 0x87},
    {0xE8, 0x88}, {0xE9, 0x89}, {0xEA, 0x8A}, {0xEB, 0x8B}, {0xEC, 0x8C}, {0xED, 0x8D},
    {0xEE, 0x8E}, {0xEF, 0x8F}, {0xF1, 0x90}, {0xF2, 0x92}, {0xF3, 0x93}, {0xF4, 0x94},
    {0xF5, 0x95}, {0xF6, 0x96}, {0xF9, 0x98}, {0xFA, 0x99}, {0xFB, 0x9A}, {0xFC, 0x9B},
};

struct Latin {
    bool ok = false;
    Glyph g[kLatinCodes];
};

// The letters out of the font (32 bytes each) and the advances of a ROM.
bool read_latin(const std::uint8_t* font, const std::uint8_t* widths, bool tiles, Latin* out) {
    for (unsigned c = 0; c < kLatinCodes; ++c) {
        const std::uint8_t* p = font + 32u * c;
        for (int r = 0; r < 16; ++r) {
            if (!tiles) out->g[c].rows[r] = std::uint16_t((p[2 * r] << 8) | p[2 * r + 1]);
            else out->g[c].rows[r] = std::uint16_t(p[r < 12 ? r + 4 : r + 12] << 8);
        }
        out->g[c].advance = widths[c];
    }
    // The 'M' as the game draws it: this is the font it is taken for.
    static const std::uint16_t kM[8] = {0x8200, 0x8200, 0xC600, 0xC600, 0xAA00, 0xAA00, 0x9200, 0x9200};
    bool ok = out->g['M' - 0x20].advance == 8;
    for (int r = 0; r < 8; ++r) ok = ok && out->g['M' - 0x20].rows[4 + r] == kM[r];
    return ok;
}

bool latin_from_file(int id, Latin* out) {
    std::ifstream f(lang::rom_path(id), std::ios::binary);
    std::vector<std::uint8_t> font(32u * kLatinCodes), widths(kLatinCodes);
    f.seekg(std::streamoff(kFont - kRom));
    f.read(reinterpret_cast<char*>(font.data()), std::streamsize(font.size()));
    f.seekg(std::streamoff(kWidths - kRom));
    f.read(reinterpret_cast<char*>(widths.data()), std::streamsize(widths.size()));
    return f && read_latin(font.data(), widths.data(), id == lang::kEnglish, out);
}

bool cartridge(const std::uint8_t** rom, std::size_t* size) {
    auto* bus = gbarecomp::active_bus();
    if (!bus || !bus->rom_ptr()) return false;
    *rom = bus->rom_ptr();
    *size = bus->rom_size();
    return true;
}

const Latin* latin() {
    static Latin l;
    static bool done = false;
    if (done) return l.ok ? &l : nullptr;
    const std::uint8_t* rom;
    std::size_t size;
    if (!cartridge(&rom, &size)) return nullptr;
    done = true;
    if (lang::current() == lang::kJapanese)
        l.ok = latin_from_file(lang::kPortuguese, &l) || latin_from_file(lang::kEnglish, &l);
    else if (kWidths - kRom + kLatinCodes <= size)
        l.ok = read_latin(rom + (kFont - kRom), rom + (kWidths - kRom), lang::current() == lang::kEnglish, &l);
    if (!l.ok) std::fprintf(stderr, "[mother3:romfont] no Latin letters at %08X\n", kFont);
    return l.ok ? &l : nullptr;
}

// The Unicode character of a two-byte Shift-JIS code.
unsigned from_sjis(unsigned code) {
    const char in[2] = {char(code >> 8), char(code)};
#if defined(_WIN32)
    wchar_t w[2] = {};
    return MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, in, 2, w, 2) == 1 ? unsigned(w[0]) : 0u;
#else
    static const iconv_t cd = iconv_open("UTF-16LE", "CP932");
    if (cd == iconv_t(-1)) return 0;
    char* src = const_cast<char*>(in);
    unsigned char u[4] = {};
    char* dst = reinterpret_cast<char*>(u);
    std::size_t a = 2, b = sizeof u;
    return iconv(cd, &src, &a, &dst, &b) != std::size_t(-1) && b == 2 ? unsigned(u[0] | (u[1] << 8)) : 0u;
#endif
}

struct Japanese {
    std::vector<unsigned> cp;                       // number -> Unicode
    std::unordered_map<unsigned, unsigned> number;  // and back
};

const Japanese* japanese(const std::uint8_t* rom, std::size_t size) {
    static const Japanese j = [&] {
        Japanese t;
        const std::size_t at = kJapanese - kRom;
        if (at + std::size_t(kJapaneseSize) * kJapaneseCount > size) return t;
        t.cp.resize(kJapaneseCount);
        for (unsigned i = 0; i < kJapaneseCount; ++i) {
            const std::uint8_t* p = rom + at + kJapaneseSize * i;
            t.cp[i] = from_sjis(unsigned(p[0] << 8) | p[1]);
            if (t.cp[i]) t.number.emplace(t.cp[i], i);
        }
        return t;
    }();
    return j.cp.empty() ? nullptr : &j;
}

// (the Japanese cartridge; the other two still have the drawings of 日本語
// where it has them, for the name of the language in its menu)
bool japanese_glyph(const std::uint8_t* rom, std::size_t size, unsigned cp, Glyph* out) {
    unsigned n = 0;
    if (lang::current() == lang::kJapanese) {
        const Japanese* j = japanese(rom, size);
        if (!j) return false;
        const auto it = j->number.find(cp);
        if (it == j->number.end()) return false;
        n = it->second;
    } else {
        n = cp == 0x65E5 ? 3005u : cp == 0x672C ? 3443u : cp == 0x8A9E ? 1673u : 0u;
        if (!n) return false;
    }
    const std::size_t at = kJapanese - kRom + std::size_t(kJapaneseSize) * n;
    if (at + kJapaneseSize > size || from_sjis(unsigned(rom[at] << 8) | rom[at + 1]) != cp) return false;
    for (int r = 0; r < 10; ++r) out->rows[3 + r] = std::uint16_t((rom[at + 2 + 2 * r] << 8) | rom[at + 3 + 2 * r]);
    out->advance = 11;
    return true;
}

void put_utf8(std::string& s, unsigned cp) {
    if (cp < 0x80) s += char(cp);
    else if (cp < 0x800) { s += char(0xC0 | (cp >> 6)); s += char(0x80 | (cp & 0x3F)); }
    else { s += char(0xE0 | (cp >> 12)); s += char(0x80 | ((cp >> 6) & 0x3F)); s += char(0x80 | (cp & 0x3F)); }
}

}  // namespace

bool glyph(unsigned cp, Glyph* out) {
    *out = Glyph{};
    const Latin* l = latin();
    if (l) {
        unsigned code = cp >= 0x20 && cp < 0x7F ? cp - 0x20 : 0xFFFFu;
        for (const Accent& a : kAccents)
            if (a.cp == cp) code = a.code;
        if (code < kLatinCodes) { *out = l->g[code]; return true; }
    }
    const std::uint8_t* rom;
    std::size_t size;
    if (!cartridge(&rom, &size)) return false;
    if (cp > 0x20 && cp < 0x7F) {   // (its own Latin letters are the wide ones)
        if (!japanese_glyph(rom, size, cp + 0xFEE0u, out)) return false;
        int left = 16, right = 0;
        for (const std::uint16_t row : out->rows)
            for (int x = 0; x < 16; ++x)
                if (row & (0x8000u >> x)) { left = x < left ? x : left; right = x > right ? x : right; }
        if (left > right) return false;
        for (std::uint16_t& row : out->rows) row = std::uint16_t(row << left);
        out->advance = right - left + 2;
        return true;
    }
    return japanese_glyph(rom, size, cp, out);
}

std::string text(const std::uint8_t* rom, std::size_t size, std::uint32_t address, int max_chars) {
    std::string s;
    const bool ja = lang::current() == lang::kJapanese;
    const Japanese* j = ja ? japanese(rom, size) : nullptr;
    const std::size_t at = address - kRom;
    for (int k = 0; k < max_chars; ++k) {
        const std::size_t o = at + 2u * unsigned(k);
        if (o + 1 >= size) break;
        const unsigned c = rom[o] | (rom[o + 1] << 8);
        if (c == 0xFFFF) break;
        if (c == 0xFF01) { s += " - "; continue; }
        if (ja) {
            if (!j || c >= j->cp.size() || !j->cp[c]) continue;
            const unsigned cp = j->cp[c];
            put_utf8(s, cp == 0x3000 ? 0x20u : cp >= 0xFF01 && cp <= 0xFF5D ? cp - 0xFEE0u : cp);
            continue;
        }
        if (c == 0x40 || c == 0x00) { s += ' '; continue; }
        if (c < 0x5F) { s += char(c + 0x20); continue; }
        for (const Accent& a : kAccents)
            if (a.code == c) { put_utf8(s, a.cp); break; }
    }
    // (an area without a spot name ends in the separator: "Monte Oriander - ")
    for (bool trimmed = true; trimmed;) {
        trimmed = false;
        while (!s.empty() && s.back() == ' ') { s.pop_back(); trimmed = true; }
        if (s.size() >= 2 && s.compare(s.size() - 2, 2, " -") == 0) { s.resize(s.size() - 2); trimmed = true; }
    }
    return s;
}

std::string place_name(const std::uint8_t* rom, std::size_t size, unsigned room) {
    constexpr std::uint32_t kOffsets = 0x08D1EEC0u, kStrings = 0x08D1F690u;   // (in the three versions)
    const std::size_t o = kOffsets - kRom + 2u * room;
    if (room >= 999 || o + 1 >= size) return {};
    const unsigned off = rom[o] | (rom[o + 1] << 8);
    return off < 0x4000 ? text(rom, size, kStrings + off, 60) : std::string();
}

std::string all_names() {
    const std::uint8_t* rom;
    std::size_t size;
    std::string all;
    if (!cartridge(&rom, &size)) return all;
    for (unsigned r = 0; r < 999; ++r) all += place_name(rom, size, r);
    const auto table = [&](const Names& n, int count) {
        for (int i = 0; i < count; ++i) all += text(rom, size, n.first + 2u * unsigned(n.chars * i), n.chars);
    };
    table(kCharacterNames, 16);
    table(item_names(), 256);
    table(enemy_names(), 330);
    return all;
}

Names item_names() {
    return lang::current() == lang::kJapanese ? Names{0x08D22294u, 9} : Names{0x09F8C404u, 22};
}
Names enemy_names() {
    return lang::current() == lang::kJapanese ? Names{0x08D29054u, 12} : Names{0x08D23498u, 20};
}

unsigned next_char(const char** s) {
    const auto* p = reinterpret_cast<const unsigned char*>(*s);
    if (!*p) return 0;
    unsigned cp = *p++;
    const int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
    if (more) cp &= 0x3Fu >> more;
    for (int i = 0; i < more && (*p & 0xC0) == 0x80; ++i) cp = (cp << 6) | (*p++ & 0x3Fu);
    *s = reinterpret_cast<const char*>(p);
    return cp;
}

}  // namespace mother3::romfont
