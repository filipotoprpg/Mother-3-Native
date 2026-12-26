// mother3_rom_font.h -- the game's main font and its text, read from the
// cartridge that runs, in the three versions of the game (mother3_language.h).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace mother3::romfont {

// One letter. Portuguese and English: rows 4..11 are the capitals, 12..14 what
// goes below the line. Japanese characters: rows 3..12, 9 pixels high.
struct Glyph {
    std::uint16_t rows[16] = {};   // MSB = left pixel
    int advance = 0;
};
constexpr int kBaseline = 12;      // the first row below the letters

// The letter of a Unicode character. The Japanese cartridge has no letters in
// the style of the other two: Latin ones come from the Portuguese or English
// ROM of the same installation (the user keeps that font), or, when
// neither is there, from its own. False: no such letter.
bool glyph(unsigned codepoint, Glyph* out);

// One text of the game (u16 characters, 0xFFFF ends it) at a ROM address, as
// UTF-8; the mark between a place and its spot becomes " - ".
std::string text(const std::uint8_t* rom, std::size_t size, std::uint32_t address, int max_chars);

// The name of a room (0..998); empty when it has none.
std::string place_name(const std::uint8_t* rom, std::size_t size, unsigned room);

// The tables of names: the first entry and the characters each one takes.
struct Names { std::uint32_t first; int chars; };
Names item_names();
Names enemy_names();
constexpr Names kCharacterNames{0x08D28F2Cu + 4u, 9};

// Every character of the places, characters, items and enemies, as UTF-8.
std::string all_names();

// UTF-8, one character at a time; 0 at the end.
unsigned next_char(const char** s);

}  // namespace mother3::romfont
