// mother3_shop_view.h -- widescreen layout of the shop screen (host
// presentation only; guest memory is only read).
//
// The native screen (pause-menu engine, gEngineMode 9, menu 10): BG1 + BG2 +
// OBJ on a black backdrop. Strip (rows 0..26): the party's portraits at the
// left, the money ("PD" and its digits) and the "Loja" label box at the right;
// the Buy/Sell/Leave box and the party box down the left (x 2..83); the item
// list at the right (x 89..237, rows 28..126); the description box across
// the bottom (rows 130..158). The user's design (round 22): like the Battle Memory, a black bar across the
// output top with the portraits at the left edge and the money + label at the
// right edge; the left boxes at the left edge, the item list at the right
// edge, the description box centred at the bottom; behind everything the
// shop's own room as the output last showed it before the menu opened,
// darkened like the chapter ends' text crawl. HudView lays the HUD out with
// the rectangles below (HudKind::Shop); this view keeps the room picture
// (gba::g_ws_frame_latched_provider) and paints the backdrop.
#pragma once

#include "mother3_extended_view.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mother3 {

struct ShopLayout {
    int bar_h = 27;                       // black bar, output rows [0, bar_h)
    int party_dx = 0, party_dy = 0;       // native [0, 100) x [0, 27): portraits
    int label_dx = 0, label_dy = 0;       // native [100, 240) x [0, 27): money + label box
    int left_dx = 0, left_dy = 0;         // native [0, 84) x [27, 130): Buy/Sell/Leave + party boxes
    int list_dx = 0, list_dy = 0;         // native [84, 240) x [27, 130): the item list
    int desc_dx = 0, desc_dy = 0;         // native [0, 240) x [130, 160): the description box
};
// The split and the body's end keep the bobbing cursors in their region (each
// sprite goes whole to the region of its centre): the list's feather bobs
// over x 76..80 (centre 84..88; the left boxes end at x 83), the list's
// scroll arrow over y 120..124 (centre 124..128; the description box starts
// at y 130). Measured in room 156's shop.
constexpr int kShopStripRows = 27, kShopPartyEnd = 100, kShopSplit = 84, kShopBodyEnd = 130;
ShopLayout shop_layout(int width, int height);

// The shop screen is on (menu 10 in the pause-menu engine; mode 0, BG1 + BG2,
// no window).
bool shop_screen(const ViewMemory& m);
// The item guy's store / take screens (menus 14, 15): one two-column item box
// across the whole width (native x 0..240, rows 26..126) instead of the left
// boxes and the list; it is laid out whole, centred.
bool shop_wide_list(const ViewMemory& m);
// (round 29) The description box at the bottom holds no text (hidden then).
bool shop_desc_empty(const ViewMemory& m);

class ShopView {
public:
    // Frame start: `field` = this frame may be kept as the room's picture (a
    // field frame the player controls, margins open, no HUD, no fade);
    // `on` = HudView laid this frame out as the shop.
    void prepare(const ViewMemory& m, bool field, bool on);
    // gba::g_ws_frame_latched_provider body: keeps the frame when prepare()
    // said so.
    void latched(const std::uint8_t* rgb, std::size_t stride, int width, int height);
    // gba::g_ws_hud_backdrop_provider body (shop frames).
    void paint(std::uint8_t* rgb, std::size_t stride, int width, int height, int left, int top) const;
    bool active() const { return active_; }
    bool have_picture() const { return pic_ok_; }

private:
    bool keep_ = false, active_ = false;
    int fade_ = 31;   // the menu's fade level (0 black .. 31 lit)
    unsigned room_now_ = 0xFFFF;
    // The kept picture (output size when kept) and its room.
    std::vector<std::uint8_t> pic_;
    int pic_w_ = 0, pic_h_ = 0;
    unsigned pic_room_ = 0xFFFF;
    bool pic_ok_ = false;
    unsigned pending_room_ = 0xFFFF;
};

}  // namespace mother3
