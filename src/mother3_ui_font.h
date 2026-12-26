// mother3_ui_font.h -- the "Mother 3" font for the port's menu bar.
//
// (round 36, the user) That font is the game's own main font, pixel for pixel,
// on an 11-pixel em. Round 46: the menus take the letters from the cartridge
// itself (mother3_rom_font.h), so they look the same on a computer without
// that font installed. Round 50: in Japanese, the characters of the Japanese
// cartridge, with the same Latin letters. The few symbols the cartridge does not
// have in that style (brackets, hyphen, plus ...) are drawn here on the same
// grid. A ROM without those tables keeps the port's own font.
#pragma once

#include <string>

namespace gbarecomp { struct UiPixelGlyph; }

namespace mother3::uifont {

// On for the game's three versions, unless MOTHER3_UI_FONT=0.
void enable(const char* rom_sha1);
bool enabled();

int pixel_em();                // 11 font pixels per em

// One character of the menus: ASCII and Latin-1 letters from the cartridge
// font, the other symbols from the table in the .cpp. Reads the mapped ROM;
// call after it is mapped.
bool pixel_glyph(unsigned codepoint, gbarecomp::UiPixelGlyph* out);

// The other characters the menus use in the current language.
std::string characters();

}  // namespace mother3::uifont
