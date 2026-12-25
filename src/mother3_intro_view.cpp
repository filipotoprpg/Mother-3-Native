// MOTHER 3 widescreen: the new-game screens (round 6). See the header and
// docs/WIDESCREEN_MOTHER3.md ("New-game screens"). Read-only.

#include "mother3_intro_view.h"

#include <algorithm>
#include <cstdlib>

namespace mother3 {
namespace {

constexpr std::uint32_t kEngineMode = 0x02004848;

bool env_off(const char* name) {
    const char* e = std::getenv(name);
    return e && *e == '0';
}

// 4bpp tile data of map entry e in charblock `cb`, or nullptr.
const std::uint8_t* tile4(const ViewMemory& m, unsigned cb, std::uint16_t e) {
    const std::uint32_t at = cb * 0x4000u + (e & 0x3FFu) * 32u;
    return at + 32 <= 0x10000 ? m.vram + at : nullptr;
}

} // namespace

// ---- Text cards ------------------------------------------------------------------
// The title cards (gGame.mode 4: "Bem-vindo ao Mundo de MOTHER 3", "Ilhas Lugar
// Nenhum", "Vila Tazmily", chapter titles) draw BG0 text over the room the
// script left loaded, faded to black (measured on the slot 1 intro: room 202,
// every BG palette 0 except the text's palette 1, no sprite). The any-mode probe
// verifies that room, so the camera clamp placed the native picture where the
// room's camera put it (native_at 40 of a default 72 at 384x216), and the HUD
// layout cannot move the text back: BG0 is the first target of the card's
// alpha fade (BLDCNT 0x1E41), and the engine never moves a blended HUD pixel.
// The text stood 32 px left of the output centre (user report round 6). With
// nothing of the world visible, the placement does not matter for the world:
// the glue centres such a frame like any non-field screen.
bool text_card_world_black(const ViewMemory& m) {
    if (!m.pal || !m.vram || !m.io || !m.oam) return false;
    const unsigned dc = m.io16(0x00);
    unsigned text_pals = 0;
    if (dc & 0x100) {
        const unsigned cnt = m.io16(0x08);
        if (cnt & 0x80) return false;   // 8bpp text: one shared palette, cannot tell
        const std::uint32_t map = ((cnt >> 8) & 31u) * 0x800u;
        const unsigned cb = (cnt >> 2) & 3u;
        const int hofs = int(m.io16(0x10) & 0x1FF), vofs = int(m.io16(0x12) & 0x1FF);
        for (int ty = 0; ty < 21; ++ty)
            for (int tx = 0; tx < 31; ++tx) {
                const int col = ((tx * 8 + hofs) & 255) >> 3, row = ((ty * 8 + vofs) & 255) >> 3;
                const std::uint32_t at = map + std::uint32_t(row * 32 + col) * 2u;
                const std::uint16_t e = std::uint16_t(m.vram[at] | (m.vram[at + 1] << 8));
                const std::uint8_t* t = tile4(m, cb, e);
                if (!t) return false;
                for (int i = 0; i < 32; ++i)
                    if (t[i]) { text_pals |= 1u << (e >> 12); break; }
            }
    }
    auto black = [&](std::uint32_t offset, int first, int count) {
        for (int i = first; i < first + count; ++i)
            if ((m.pal[offset + 2 * i] | (m.pal[offset + 2 * i + 1] << 8)) & 0x7FFF) return false;
        return true;
    };
    // The backdrop, then every BG palette the text does not use.
    if (!black(0, 0, 1)) return false;
    for (int p = 0; p < 16; ++p)
        if (!(text_pals & (1u << p)) && !black(std::uint32_t(p) * 32u, 1, 15)) return false;
    // Visible sprites: their palettes must be black too.
    if (dc & 0x1000) {
        for (int i = 0; i < 128; ++i) {
            const std::uint8_t* e = m.oam + i * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200) continue;
            if (a0 & 0x2000) return false;   // 8bpp sprite
            if (!black(0x200u + (a2 >> 12) * 32u, 1, 15)) return false;
        }
    }
    return true;
}

// ---- Picture rooms ---------------------------------------------------------------
// Cutscene pictures 256x256 px (16x16 metatiles, exactly one hardware ring):
// the camera barely moves (layer bounds 0,0,16,96: the 240x160 window inside
// the 256x256 map). Narrower than a wide view, they were centred with black
// beside them (FieldView: nothing beyond a non-looping map unless its edge is
// a uniform filler). Their content reaches the map's sides (sky, sea, forest,
// mountain), so no edge rule applies, and the obvious continuations fail:
// wrapping or a seam-matched period repeats the moon, the mountain, the
// islands; mirroring repeats whatever is near the edge (the moon is 40 px from
// the left side of room 201). A heuristic (seam match minus a penalty for
// copying tiles unique in their row) did not separate texture from features
// (tools\picprev.py in the round-6 intro work folder). Each known picture
// therefore names, per layer and side, a source window of plain texture
// (sky, sea, forest, ground) that continues the map at that side without a
// seam; layers or sides without a window stay see-through (the islands of room
// 233 lie inside the map, the sea of BG3 shows around them). The clouds of
// room 233 (BG1) loop horizontally and are continued from their own map.
//
// Round 38 (the user; slot 1 "basta flipar o cenario dos lados"; slot 6): the
// night forest (rooms 201 and 213, the same BG3) and the desert where the
// Pigmask ship lands (room 29, chapter 3, also explorable) continue by
// MIRRORING each layer about the map's side edge (PictureRecipe::mirror), with
// the unique features kept single:
//  * BG3 sky (201/213): the moon (tile cols 6..8, rows 3..5) is outside the 6
//    reflected columns of its rows; the mountain's foot reaches col 28 on rows
//    3..12, so the right side reflects cols 29..31 only there (bands; the
//    left bands for rows 6..12 keep the mountain out at views wider than 384).
//  * BG2 of room 213: the house (tile cols 4..9, rows 21..24) is drawn from
//    donor tiles: its roof row from the forest-floor rim beside it (cols 2..3),
//    its walls from the plain ground of row 26.
//  * Room 201, the lightning: the scene's map animations (gGame+0x5D60 slots,
//    started by script cmd 0x43, three per strike: slot 4 frames 83, 204,
//    243) rewrite BG2 cells (5,5) (5,6) (7..8,6..7) (3..4,7..8) with burnt
//    trees and flash three BG3 cells for 5 frames. The mirror reads the live
//    map, so cells (3..4,7..8) (tile cols 6..9) would draw a black tree in the
//    left margin; those cells are decoded from their original values instead
//    (restore tables, value-checked), so only the native picture shows the
//    burnt trees.
//  * Room 29: BG2 (edge rocks, dune ridge) and BG3 (sky, mountains, sand) are
//    mirrored; BG1 (only the ship, its own camera) is not continued (the ship
//    spans map x 33..225: a mirror would put half a ship at each side).
// MOTHER3_WS_FOREST_MIRROR=0 / MOTHER3_WS_DESERT_MIRROR=0: the old recipes.
namespace {
struct PictureEntry {
    int room, bg;
    int w_mt, h_mt;   // the layer map this recipe was authored on
    PictureRecipe recipe;
};
constexpr PictureBand kForestSky[] = {
    {3, 5, 6, 0},                               // left: the moon (cols 6..8)
    {6, 7, 16, 0}, {8, 11, 10, 0}, {12, 12, 12, 0},   // left: the mountain (views wider than 384)
    {3, 12, 0, 3},                              // right: the mountain's foot reaches col 28
};
constexpr PictureDonor kHouse213[] = {
    // Roof row: the forest-floor rim of cols 2..3, flipped to keep its slope.
    {4, 21, 3, 21, true}, {5, 21, 2, 21, true}, {6, 21, 2, 21, false},
    {7, 21, 3, 21, false}, {8, 21, 3, 21, true}, {9, 21, 2, 21, true},
    // Walls and door: the plain ground of row 26.
    {4, 22, 4, 26, false}, {5, 22, 5, 26, false}, {6, 22, 6, 26, false},
    {7, 22, 7, 26, false}, {8, 22, 8, 26, false}, {9, 22, 9, 26, false},
    {4, 23, 4, 26, false}, {5, 23, 5, 26, false}, {6, 23, 6, 26, false},
    {7, 23, 7, 26, false}, {8, 23, 8, 26, false}, {9, 23, 9, 26, false},
    {4, 24, 4, 26, false}, {5, 24, 5, 26, false}, {6, 24, 6, 26, false},
    {7, 24, 7, 26, false}, {8, 24, 8, 26, false}, {9, 24, 9, 26, false},
};
constexpr PictureRestore kBurn201Bg2[] = {
    {5, 5, 0x2954, 0x294F}, {5, 6, 0x2955, 0x2A05},
    {7, 6, 0x2990, 0x28CE}, {8, 6, 0x2991, 0x29CD}, {7, 7, 0x2992, 0x29C7}, {8, 7, 0x2993, 0x29C8},
    {3, 7, 0x29E0, 0x29C3}, {4, 7, 0x29E1, 0x29C4}, {3, 8, 0x29E2, 0x2983}, {4, 8, 0x29E3, 0x2984},
};
constexpr PictureRestore kFlash201Bg3[] = {
    {5, 4, 0x0851, 0x0845}, {6, 4, 0x0852, 0x0846}, {5, 5, 0x080D, 0x0803},
};
// Room 226 (round 44): the valley at night with the airship over it, seen from
// the Crossroads; a 256 x 512 picture (its last two tile columns are empty) the
// camera pans up, so it was centred with black beside it. BG2 / BG3 mirrored
// about x 0 and x 240; the peak (tile cols 4..8) and the cabin (cols 6..11) at
// the left stay single, the hedge at the right (cols ..22) too.
constexpr PictureBand kValley226[] = {
    {16, 24, 4, 7}, {25, 28, 7, 7}, {29, 36, 6, 7},
};
template <typename T, std::size_t N> constexpr int count_of(const T (&)[N]) { return int(N); }
constexpr PictureRecipe mirror_recipe(const PictureBand* b = nullptr, int nb = 0,
                                      const PictureDonor* d = nullptr, int nd = 0,
                                      const PictureRestore* r = nullptr, int nr = 0) {
    PictureRecipe p{};
    p.mirror = true;
    p.bands = b; p.band_count = nb;
    p.donors = d; p.donor_count = nd;
    p.restore = r; p.restore_count = nr;
    return p;
}
constexpr PictureRecipe valley_recipe() {
    PictureRecipe p = mirror_recipe(kValley226, count_of(kValley226));
    p.right_edge = 30;
    return p;
}
constexpr PictureEntry kMirrorPictures[] = {
    {201, 3, 16, 16, mirror_recipe(kForestSky, count_of(kForestSky), nullptr, 0, kFlash201Bg3, count_of(kFlash201Bg3))},
    {201, 2, 16, 16, mirror_recipe(nullptr, 0, nullptr, 0, kBurn201Bg2, count_of(kBurn201Bg2))},
    {201, 1, 16, 16, mirror_recipe()},
    {213, 3, 16, 16, mirror_recipe(kForestSky, count_of(kForestSky))},
    {213, 2, 16, 16, mirror_recipe(nullptr, 0, kHouse213, count_of(kHouse213))},
    {213, 1, 16, 16, mirror_recipe()},
    {29, 3, 16, 32, mirror_recipe()},
    {29, 2, 16, 32, mirror_recipe()},
    {226, 3, 16, 32, valley_recipe()},
    {226, 2, 16, 32, valley_recipe()},
    {226, 1, 16, 32, valley_recipe()},
};
// Tile columns 0..31 of each 16-metatile-wide map.
constexpr PictureEntry kPictures[] = {
    // Room 233: the Nowhere Islands seen from the sky (slot 1 intro, after the
    // names). BG3 sky + haze band + sea: right side continues with columns
    // 14..31 (the haze band's own repeat), left side with 0..30.
    {233, 3, 16, 16, {14, 31, 0, 30}},
    // Room 201: the night forest under the mountain (round 6; replaced by the
    // mirror recipe in round 38, kept for MOTHER3_WS_FOREST_MIRROR=0). BG3 sky + tree
    // line: right 29..31, left 0..4 (no moon, no mountain); BG2 forest: right
    // 6..31 (its 13-metatile period), left 0..12; BG1 foreground trees and
    // ledge: right 22..31, left 0..15.
    {201, 3, 16, 16, {29, 31, 0, 4}},
    {201, 2, 16, 16, {6, 31, 0, 12}},
    {201, 1, 16, 16, {22, 31, 0, 15}},
    // Room 208: the tower in the forest seen from the sky (chapter 4, the
    // airship flies to it; the camera pans down a 256x512 picture). BG3 sky
    // with a few clouds and the haze band: both sides continue with the
    // cloudless columns 6..13 (before, each margin row continued the sky only
    // where the map's edge cell was the plain sky, so a cloud at the left edge
    // drew a black bar across the sky and the rows below it were black: a
    // striped, moving left margin, round 13 story sweep). BG2 forest, river,
    // snow cliffs, two rail bridges and the station (lower 160 px; its last two
    // columns are empty): forest, river and the snow mound between the
    // bridges (no tower, no bridge, so both bridges start and end at a
    // cliff), the windows with the smallest seam on the forest rows (pixel
    // difference, tools of the round 13 work folder): right 12..15 from
    // column 30, left 10..13.
    {208, 3, 16, 32, {6, 13, 6, 13}},
    {208, 2, 16, 32, {12, 15, 10, 13, 30}},
};
} // namespace

const PictureRecipe* picture_room_recipe(int room, int bg, int w_mt, int h_mt) {
    static const bool off = env_off("MOTHER3_WS_PICTURE");
    if (off) return nullptr;
    static const bool forest = !env_off("MOTHER3_WS_FOREST_MIRROR");
    static const bool desert = !env_off("MOTHER3_WS_DESERT_MIRROR");
    static const bool valley = !env_off("MOTHER3_WS_VALLEY_MIRROR");
    if ((forest && (room == 201 || room == 213)) || (desert && room == 29) || (valley && room == 226)) {
        for (const auto& p : kMirrorPictures)
            if (p.room == room && p.bg == bg && p.w_mt == w_mt && p.h_mt == h_mt) return &p.recipe;
        return nullptr;
    }
    for (const auto& p : kPictures)
        if (p.room == room && p.bg == bg && p.w_mt == w_mt && p.h_mt == h_mt) return &p.recipe;
    return nullptr;
}

// ---- Naming screen -----------------------------------------------------------------
// Measured on the new game (slot 1 confirmation and every page after "Não"):
// DISPCNT 0x1E40, BG1/2/3CNT 0x1D49/0x1E42/0x1F43, all scroll 0, no windows or
// blend; BG3 (screenblock 31, charblock 0) map rows 0-6 the scenery strip
// (Lucas's house, Boney's doghouse, the shed: tiles 0xA0.. read from ROM
// 0x09B9FD9C, static; columns 20-29 the sky, tree line and grass under the
// name boxes), rows 7-19 one solid entry 0x3086 (the brown); on the
// confirmation all 20 rows are that entry. BG2 the boxes and the keyboard, OBJ
// the characters, cursor and portraits. Pillarboxed, the screen sat in the
// middle of the output with black around it (user report round 6). Every
// naming opens this screen (the script command cmd_open_naming enters the
// menu engine with kind 0xC, the new game runs the same menu code), so
// Duster, Kumatora and the player's own name take the same path.
// Round 7 (user sketch): the native screen stays exactly as it is, centred;
// the output around it is the brown, and the scenery strip is framed by a
// 1 px outline in the margins (top row -1, columns -1 and 240 down to the
// strip's last row), so it reads as a window onto the scenery. Measured on
// every page (names, food/thing, text speed): the strip covers native rows
// 0..55 (grass at x 0..2 and 237..239 of row 55, the keyboard box's black top
// border between), the brown starts at row 56; the name boxes' black borders
// sit at native row 1 and column 238, the keyboard box's at column 1.
namespace {
constexpr unsigned kNamingDispcnt = 0x1E00;   // & 0xFF87: BG1-3 + OBJ, mode 0, no windows, no blank
constexpr unsigned kNamingBgCnt[4] = {0, 0x1D49, 0x1E42, 0x1F43};
constexpr int kMaxStripRows = 8;

// GBATEK brightness increase / decrease of one BGR555 colour by EVY (0..16).
std::uint16_t brightness(std::uint16_t c, unsigned evy, bool up) {
    std::uint16_t out = 0;
    for (int s = 0; s < 15; s += 5) {
        const unsigned v = (c >> s) & 31u;
        const unsigned w = up ? v + (((31u - v) * evy) >> 4) : v - ((v * evy) >> 4);
        out = std::uint16_t(out | (w << s));
    }
    return out;
}
} // namespace

// The outline colour: the keyboard box's top border, native pixel (10, 55)
// (BG2 map column 1, row 6, tile pixel (2, 7)), sampled live so a palette
// fade takes the outline with the picture; a brightness effect on BG2 is
// applied too (margin OBJ pixels are never colour-effect targets). Index 0
// (nothing there): black.
std::uint16_t NamingView::sample_outline(const ViewMemory& m) const {
    if (!m.pal) return 0;
    const unsigned cnt = kNamingBgCnt[2];
    const std::uint32_t at = ((cnt >> 8) & 31u) * 0x800u + std::uint32_t(6 * 32 + 1) * 2u;
    const std::uint16_t e = std::uint16_t(m.vram[at] | (m.vram[at + 1] << 8));
    const std::uint8_t* t = tile4(m, (cnt >> 2) & 3u, e);
    if (!t) return 0;
    const int px = (e & 0x400) ? 5 : 2, py = (e & 0x800) ? 0 : 7;   // h/v flip
    const unsigned idx = (t[py * 4 + (px >> 1)] >> ((px & 1) * 4)) & 15u;
    if (!idx) return 0;
    const unsigned slot = ((e >> 12) & 15u) * 16u + idx;
    std::uint16_t c = std::uint16_t((m.pal[slot * 2] | (m.pal[slot * 2 + 1] << 8)) & 0x7FFF);
    const unsigned bld = m.io16(0x50), effect = (bld >> 6) & 3u;
    if ((effect == 2 || effect == 3) && (bld & 0x4)) {
        const unsigned evy = std::min(16u, unsigned(m.io16(0x54) & 31u));
        if (evy) c = brightness(c, evy, effect == 2);
    }
    return c;
}

bool NamingView::prepare(const ViewMemory& m, bool battle_active) {
    active_ = false;
    strip_rows_ = 0;
    static const bool off = env_off("MOTHER3_WS_NAMING");
    if (off) { reason_ = "disabled"; return false; }
    if (!m.ewram || !m.io || !m.vram) { reason_ = "memory"; return false; }
    // The death screen uses the same BG setup under the battle engine.
    if (battle_active || m.u8(kEngineMode) == 8) { reason_ = "engine-mode"; return false; }
    const unsigned dc = m.io16(0x00);
    if ((dc & 0xFF87) != kNamingDispcnt) { reason_ = "dispcnt"; return false; }
    for (int bg = 1; bg <= 3; ++bg)
        if (m.io16(0x08 + 2 * bg) != kNamingBgCnt[bg]) { reason_ = "bgcnt"; return false; }
    for (int bg = 1; bg <= 3; ++bg)
        if ((m.io16(0x10 + 4 * bg) | m.io16(0x12 + 4 * bg)) & 0x1FF) { reason_ = "scroll"; return false; }
    if (m.io16(0x4C)) { reason_ = "mosaic"; return false; }
    for (int c = 0; c < 4; ++c) {
        const unsigned cnt_h = m.io16(0xBA + 12 * c);
        if ((cnt_h & 0x8000) && ((cnt_h >> 12) & 3) == 2) { reason_ = "hblank-dma"; return false; }
    }
    const unsigned cnt = kNamingBgCnt[3];
    const unsigned cb = (cnt >> 2) & 3u;
    const std::uint32_t sb = ((cnt >> 8) & 31u) * 0x800u;
    auto at = [&](int col, int row) {
        const std::uint32_t off_ = sb + std::uint32_t(row * 32 + col) * 2u;
        return std::uint16_t(m.vram[off_] | (m.vram[off_ + 1] << 8));
    };
    // The background entry: map row 19, one solid tile across the 30 columns.
    const std::uint16_t fill = at(0, 19);
    {
        const std::uint8_t* t = tile4(m, cb, fill);
        if (!t) { reason_ = "tile-range"; return false; }
        const std::uint8_t v = t[0];
        if (!(v & 0x0F) || (v >> 4) != (v & 0x0F)) { reason_ = "fill-tile"; return false; }
        for (int i = 1; i < 32; ++i)
            if (t[i] != v) { reason_ = "fill-tile"; return false; }
    }
    // Rows [s, 20) all the fill, rows [0, s) the strip (each with some other entry).
    int s = 20;
    while (s > 0) {
        bool all = true;
        for (int c = 0; c < 30 && all; ++c) all = at(c, s - 1) == fill;
        if (!all) break;
        --s;
    }
    if (s > kMaxStripRows) { reason_ = "layout"; return false; }
    for (int r = 0; r < s; ++r) {
        bool other = false;
        for (int c = 0; c < 30 && !other; ++c) other = at(c, r) != fill;
        if (!other) { reason_ = "layout"; return false; }
    }
    fill_ = fill;
    strip_rows_ = s;
    if (s) {
        // Row -1: the whole top edge (columns -1..240); strip rows: the two
        // side columns, see-through between (inside the native picture the
        // engine never composes these pixels anyway).
        const gba::WsMarginObjPixel line{sample_outline(m), 0, 0};
        for (auto& p : outline_) p = line;
        for (auto& p : sides_) p = gba::WsMarginObjPixel{};
        sides_[0] = sides_[kOutlineWidth - 1] = line;
    }
    reason_ = s ? "naming" : "naming-confirm";
    active_ = true;
    return true;
}

void NamingView::placement(int width, int height, int* left, int* top) const {
    *left = std::max(0, (width - 240) / 2);
    *top = std::max(0, (height - 160) / 2);
}

int NamingView::tile(int bg, int x, int y, std::uint16_t* entry) const {
    if (!active_ || !entry || bg != 3) return 0;   // BG1/BG2: see-through beside the picture
    if (x >= 0 && x < 240 && y >= 0 && y < 160) return 0;   // the native picture is never replaced
    *entry = fill_;
    return 1;
}

const gba::WsMarginObjPixel* NamingView::outline_row(int y, int* left, int* width) const {
    if (!active_ || !strip_rows_ || !left || !width || y < -1 || y >= strip_rows_ * 8) return nullptr;
    *left = -1;
    *width = kOutlineWidth;
    return y < 0 ? outline_ : sides_;
}

} // namespace mother3
