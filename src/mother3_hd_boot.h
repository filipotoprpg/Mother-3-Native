#pragma once

// MOTHER 3 PT-BR boot screens in HD (engine: gbarecomp hd_screens.h).
//
// The player supplies the pictures (PNG files in <exe dir>/assets/hd/boot,
// named by manifest.ini there); this file only recognises which native boot
// screen is on the picture and how far its native fade has gone, once per
// frame, from read-only guest state. See docs/HD_BOOT_SCREENS.md.

namespace gbarecomp { struct HdScreenCatalog; }

namespace mother3 {

// The catalog for the game that runs (its language's own pictures of the health
// warning and of the translation's credits), nullptr for any other ROM.
const gbarecomp::HdScreenCatalog* hd_boot_catalog(const char* builtin_sha1);

}  // namespace mother3
