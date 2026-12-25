// mother3_ui_font.h -- the "Mother 3" font for the port's menu bar (PT-BR ROM).
//
// (round 36, the user) That font is the game's own main font, pixel for pixel,
// on an 11-pixel em. Round 46: the menus take the letters from the cartridge
// itself (16x16 1bpp glyphs at 0x08CE39F0), so they look the same on a
// computer without that font installed. The few symbols the cartridge does not
// have in that style (brackets, hyphen, plus ...) are drawn here on the same
// grid. A ROM without those tables keeps the port's own font.
#pragma once

namespace gbarecomp { struct UiPixelGlyph; }

namespace mother3::uifont {

// On only for the PT-BR ROM (its font tables are the verified ones), unless
// MOTHER3_UI_FONT=0.
void enable(const char* rom_sha1);
bool enabled();

int pixel_em();                // 11 font pixels per em

// One character of the menus: ASCII and Latin-1 letters from the cartridge
// font, the other symbols from the table in the .cpp. Reads the mapped ROM;
// call after it is mapped.
bool pixel_glyph(unsigned codepoint, gbarecomp::UiPixelGlyph* out);

}  // namespace mother3::uifont
