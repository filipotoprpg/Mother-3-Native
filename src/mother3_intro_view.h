#pragma once

// MOTHER 3 widescreen: the new-game screens (round 6, host presentation only).
//
//  * Text cards over a black world (gGame.mode 3/4/5 with nothing of the room
//    visible: "Bem-vindo ao Mundo de MOTHER 3", place and chapter titles):
//    the text is centred on the output (the glue places the native picture at
//    the default split instead of the camera clamp's place).
//  * Picture rooms (the Nowhere Islands map, room 233; the night forest under
//    the mountain, room 201): 256x256 cutscene pictures narrower than the
//    view. Their sides are continued from authored source windows of each
//    layer's own map (PictureRecipe, used by FieldView's margin tables).
//  * The naming screen (NamingView, round 7 per the user's sketch): the
//    native screen centred, the brown background over the rest of the output,
//    and the scenery strip framed by a 1 px outline like a window.
// Guest memory is only read. Rules and measurements: docs/WIDESCREEN_MOTHER3.md
// ("New-game screens").

#include "mother3_extended_view.h"
#include "gba_ppu.h"

#include <cstdint>

namespace mother3 {

// A text card's world is black: every BG palette not used by BG0's visible
// text, the backdrop, and every visible sprite's palette are all black.
bool text_card_world_black(const ViewMemory& m);

// Side continuation of a picture room's layer (map tile columns, 8 px). A
// column beyond the map's right edge, k columns past it, takes source column
// right0 + k mod (right1 - right0 + 1); one beyond the left edge, k columns
// before column 0 (k = 0 nearest), takes left1 - k mod (left1 - left0 + 1).
// right1 < right0 (or left1 < left0): that side stays see-through.
// right_edge > 0: the right continuation starts at that tile column instead
// of the map's width (its last columns are empty, the camera never shows them).
//
// (round 38) mirror = true: instead of source windows, the layer's own tiles
// are reflected about the map's left/right edge (column -1 = column 0 flipped,
// -2 = column 1 flipped, ...; the user).
// A band confines the reflection, on tile rows row0..row1, to the n columns
// next to that edge (n_left / n_right, 0 = no limit; the smallest n of the
// bands covering a row wins); beyond them it bounces back (ping-pong), so a
// unique feature further in (the moon, the mountain) is never reflected. A
// donor replaces one reflected source tile (a unique feature inside the
// reflected columns, the house) by another tile of the same layer, flip XORed.
// A restore entry decodes a reflected source cell (16 px) that the game has
// changed (value `burnt`) from its original value, so the margins keep the
// pristine art while the native picture shows the change.
struct PictureBand { int row0, row1, n_left, n_right; };
struct PictureDonor { int col, row, src_col, src_row; bool flip; };
struct PictureRestore { int cx, cy; std::uint16_t burnt, original; };
struct PictureRecipe {
    int right0 = 0, right1 = -1;
    int left0 = 0, left1 = -1;
    int right_edge = 0;
    bool mirror = false;
    const PictureBand* bands = nullptr; int band_count = 0;
    const PictureDonor* donors = nullptr; int donor_count = 0;
    const PictureRestore* restore = nullptr; int restore_count = 0;
};
// The recipe for layer `bg` (1..3) of room `room` whose layer map is
// w_mt x h_mt metatiles, or nullptr. MOTHER3_WS_PICTURE=0: none.
// MOTHER3_WS_FOREST_MIRROR=0: rooms 201/213 as before round 38 (201 source
// windows, 213 nothing); MOTHER3_WS_DESERT_MIRROR=0: room 29 nothing;
// MOTHER3_WS_VALLEY_MIRROR=0: room 226 nothing.
const PictureRecipe* picture_room_recipe(int room, int bg, int w_mt, int h_mt);

// The naming screen (new game: Lucas, Claus, Flint, Hinawa, Boney, favourite
// food and thing, text speed, the confirmation; later Duster, Kumatora and
// the player's own name): one menu screen, DISPCNT BG1-3 + OBJ, BG1/2/3CNT
// 0x1D49/0x1E42/0x1F43, no scroll. BG3 holds the scenery strip on its top map
// rows (the name pages) over one solid background entry (the brown).
class NamingView {
public:
    // Frame-start hook. battle_active: BattleView took the frame.
    bool prepare(const ViewMemory& m, bool battle_active);
    void reset() { active_ = false; reason_ = "reset"; }
    bool active() const { return active_; }
    const char* reason() const { return reason_; }
    // Rows of the scenery strip (0: the confirmation, all brown).
    int strip_rows() const { return strip_rows_; }
    // Where the native picture goes: centred (the default split), on every
    // page; the native screen is shown exactly as it is.
    void placement(int width, int height, int* left, int* top) const;
    // gba::g_ws_tilemap_provider body: (x, y) native-relative, outside the
    // native picture. BG3 only: the brown entry everywhere (BG1/BG2
    // see-through).
    // Sprites stay clipped to the native picture: the characters wait outside
    // it before they walk in (Claus stood ~40 px left of it for 500 frames of
    // the Lucas page), so drawing them in the margins showed them parked there.
    int tile(int bg, int x, int y, std::uint16_t* entry) const;
    // gba::g_ws_obj_margin_provider body: the strip's outline, native-relative
    // row y (-1 = the row above the picture). nullptr: nothing on that row.
    const gba::WsMarginObjPixel* outline_row(int y, int* left, int* width) const;

private:
    std::uint16_t sample_outline(const ViewMemory& m) const;
    static constexpr int kOutlineWidth = 242;   // native columns -1..240
    bool active_ = false;
    const char* reason_ = "init";
    int strip_rows_ = 0;           // map rows 0..strip_rows_-1 are the scenery strip
    std::uint16_t fill_ = 0;       // the solid background entry
    gba::WsMarginObjPixel outline_[kOutlineWidth] = {};   // row -1
    gba::WsMarginObjPixel sides_[kOutlineWidth] = {};     // strip rows: columns -1 and 240
};

} // namespace mother3
