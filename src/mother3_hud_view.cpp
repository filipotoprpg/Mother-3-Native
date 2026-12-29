// MOTHER 3 HUD layout for widescreen / zoom-out. See mother3_hud_view.h and
// docs/WIDESCREEN_MOTHER3.md ("HUD layout"). Host presentation only: reads
// IO/VRAM/OAM/EWRAM, writes nothing to the guest.

#include "mother3_hud_view.h"
#include "mother3_battle_memory_view.h"
#include "mother3_battle_view.h"
#include "mother3_object_view.h"
#include "mother3_shop_view.h"
#include "mother3_scroll_view.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>

namespace mother3 {
namespace {

// gEngineMode (overworld 0..7, pause menus 9) and the VCount handler pointer
// gIntrHandlers.vcount: the dialogue window's raster split (PT-BR patched
// handler 0x080055E5; the unpatched alternative sub_08005730).
constexpr std::uint32_t kEngineMode = 0x02004848;
constexpr std::uint32_t kGameMode = 0x02005C00;   // gGame.mode
constexpr unsigned kEncounterBlend = 0x1E41;      // BLDCNT of the battle entry's overlay (EncounterOverlay)
constexpr std::uint32_t kVcountHandler = 0x020051F8;
constexpr std::uint32_t kDialogueSplitHandler = 0x080055E5;
constexpr std::uint32_t kDialogueSplitHandlerAlt = 0x08005731;
// The split handler's scroll inputs (PT-BR ROM 0x080055E4 disassembly):
// gUnknown_03004B06 (box BG0VOFS) and gUnknown_03004B08 (text line scroll);
// its line-143 stage copies gUnknown_03004B04 to gSomeBlend+0x1A, the shadow
// the VBlank register commit (sub_08005FB4) writes to BG0VOFS for the next
// frame's top band.
constexpr std::uint32_t kSplitScroll = 0x03004B06;
constexpr std::uint32_t kBg0VofsShadow = 0x02016028 + 0x1A;
// Field UI layer: BG0CNT 0x0C08 = priority 0, charblock 2, screenblock 12,
// 4bpp, 32x32. What identifies the layer is where its map and tiles live;
// the priority bits and the mosaic enable bit (0x40) are not part of the
// signature: every chapter-1 room measured sets the mosaic bit on all four
// BGs (Flint's house room 101, the yard room 1 and the village room 2 at
// night: BG0CNT 0x0C48; the prologue's attic room 141 too), and a mosaic
// that is actually on (MOSAIC != 0, scene transitions) only changes how the
// window's pixels look, which the engine's per-pixel capture moves as shown.
constexpr unsigned kFieldBg0Cnt = 0x0C08;
constexpr unsigned kBg0CntIgnored = 0x40 | 0x3;   // mosaic enable, priority
// Windows that cannot hide the UI (BG0 and OBJ enabled inside every enabled
// window and outside them) do not change what the HUD shows.
constexpr unsigned kUiLayers = 0x11;              // WININ/WINOUT bits: BG0 | OBJ
// Dropdown strip filler (map rows 0-2, cols 11-20; palette 12 index 7).
constexpr std::uint16_t kDropdownFiller = 0xC134;
// HudView::split_ of a Dropdown frame that is the closing slide's tail.
constexpr int kDropdownTail = 255;
// Dropdown money placement (MOTHER3_WS_MONEY_STRIP=0 restores the old
// behaviour: the money stayed at the picture's place).
bool money_strip_on() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_MONEY_STRIP"); return !(e && *e == '0'); }();
    return on;
}

// Native layout constants (docs/WIDESCREEN_MOTHER3.md, HUD inventory).
constexpr int kStripRows = 24;          // dropdown / menu strip: native y 0-23
constexpr int kStripFillColumn = 128;   // an interior filler column of the strip
constexpr int kDropdownLeftEnd = 88;    // icons: map cols 0-10 (four icons)
// The icons' end column range the dropdown check accepts (four icons end at
// col 10, five at col 13); the filler must still hold the fill column (128).
constexpr int kDropdownMinLeftCol = 8, kDropdownMaxLeftCol = 16;
constexpr int kStripRightStart = 168;   // label box: map cols 21-29
constexpr int kMenuLeftEnd = 168;       // menus: icons + filler, cols 0-20
constexpr int kDialogueFillColumn = 120;
constexpr int kSelectSplit = 80;        // SELECT box: lower half rides the output bottom

// (round 36, slot 3, room 326; the user) The
// underwater breath meter: OBJ only, palette 12, at a FIXED screen place,
// native box [0,80) x [144,160). Frame = a 32x16 at x 0 (tile 0x20C), a 32x16
// at x 32 (0x214), a 16x16 at x 64 (0x21C), y 144, priority 1; air = 8x8
// pieces at y 152, x 9 + 8k (0x201 full .. 0x208), priority 0. Visible x 0-75,
// rows 147-159: natively flush with the screen's bottom-left corner. OAM
// (0,144) on every frame measured (4000 idle frames; swims across the room at
// 240x160/284x160/384x216/480x270). Shown only in free play with BG0 off: the
// dropdown and the SELECT box remove it the frame BG0 comes on and restore it
// the frame BG0 goes off; a script (air out, mode 1) removes it at once.
// Before, it rode the camera clamp with the native picture (384x216: output
// x 15..112, y 147..172 in one swim).
constexpr int kMeterTop = 144, kMeterRight = 80;
// As the strip (D1): its native distance (0 px) to the output's left and bottom edges.
constexpr int kMeterInsetLeft = 0, kMeterInsetBottom = 0;
// MOTHER3_WS_METER=0: the meter moves with the native picture, as before.
bool breath_meter_on() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_METER"); return !(e && *e == '0'); }();
    return on;
}
// A regular palette-12 OAM entry wholly inside the meter's box.
bool breath_meter_piece(unsigned a0, unsigned a1, unsigned a2) {
    if ((a0 & 0x300) || (a0 >> 14) >= 3 || (a2 >> 12) != 12) return false;
    static constexpr std::uint8_t kWH[3][4][2] = {
        {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
        {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
        {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};
    const int w = kWH[a0 >> 14][a1 >> 14][0], h = kWH[a0 >> 14][a1 >> 14][1];
    int x = int(a1 & 0x1FF), y = int(a0 & 0xFF);
    if (x & 0x100) x -= 0x200;
    if (y >= 160) y -= 256;
    return x >= 0 && x + w <= kMeterRight && y >= kMeterTop && y + h <= 160;
}
// The meter is up: OBJ on and both ends of its frame there (the 32x16 at
// (0,144) and the 16x16 at (64,144), palette 12).
bool breath_meter(const ViewMemory& m) {
    if (!m.oam || !m.io || !(m.io16(0x00) & 0x1000)) return false;
    bool left = false, right = false;
    for (int i = 0; i < 128; ++i) {
        const std::uint8_t* e = m.oam + i * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
        if ((a0 & 0xFF) != unsigned(kMeterTop) || !breath_meter_piece(a0, a1, a2)) continue;
        const unsigned shape = a0 >> 14, size = a1 >> 14, x = a1 & 0x1FF;
        left = left || (x == 0 && shape == 1 && size == 2);
        right = right || (x == 64 && shape == 0 && size == 1);
    }
    return left && right;
}

// Dialogue box vs cutscene letterbox. A cutscene opens the same BG0 dialogue
// window (bars, raster split, box rows 124-159) with an EMPTY text canvas and
// keeps it open between its messages; natively that is the cinematic
// letterbox. Only the two bars are laid out then; the box group appears while
// the window holds text.
// gGame._9484/_9485/_9486 (gGame 0x02005C00 + 0x9484): window animation frame
// 0..9, direction (0 open, 1 close), bit 1 = animation done.
constexpr std::uint32_t kWindowAnim = 0x0200F084;
// gSomeBlend._4b18 (gSomeBlend 0x02016028 + 0x4B18) bit 0: a message is in
// progress. Set by the message start sub_08021930 (cmd_disp_msg), cleared by
// its end sub_08023E44; the printer sub_08022710 runs while (_4b18 & 9) == 1.
// Measured on every A-press talk/check and cutscene message: set on the frame
// the window finishes opening (the script starts then) or 1 frame before the
// first name tag/glyph, clear through the letterbox gaps and the closing.
constexpr std::uint32_t kTextFlags = 0x0201AB40;
constexpr unsigned kTextMessage = 0x01;
// Text canvas: map rows 16-19, cols 0-29, one tile per cell; an empty cell is
// pixel-identical to the bar tile (solid index 7, palette 12).
constexpr int kCanvasRow0 = 16, kCanvasRowEnd = 20;
// Open-window frames without text that keep the box (box already laid out,
// or a message in progress): a page clear (1 frame), the frames between the
// end of a window's opening and its first name tag/glyph (2 frames in every
// A-press talk/check measured: prologue yard, Flint's village, Lighter's yard
// and house; text speed fast and slow; 1 for a walk-in message), and the 1-2
// frames between a talk's last text and its closing animation. Past it only
// the bars stay (the cutscene letterbox between messages, S9).
constexpr int kTextGapFrames = 4;
// (round 41; the user) That gap holds only while a message is in progress: once it is
// over (kTextFlags bit 0 clear) the box goes on the frame its name tag and text
// sprites go. Measured on 111 message ends: the canvas is wiped, the tag goes 2
// frames later, and the box stayed 4 more frames (11 with a closing window: it
// slid down with the bars). MOTHER3_WS_BOX_WITH_TEXT=0: as before.
bool box_with_text() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_BOX_WITH_TEXT"); return !(e && *e == '0'); }();
    return on;
}
// WsHudFrame::tag bit: the dialogue frame laid its box group out.
constexpr std::uint32_t kTagDialogueBox = 1u << 24;
// WsHudFrame::tag bits 25-31: the fills' sample column (choose_fill_column).
constexpr int kTagFillShift = 25;
constexpr int kFillColumnSteps = 128;
int fill_column_offset(int k) { return hud_fill_column_offset(k); }
// Frames a dialogue window that is still up keeps its layout through a
// failed signature (HudView::prepare). The longest drop measured on the
// builds before the start/end fixes was 1 frame (user_state4 f17326, f17896).
constexpr int kDialogueHoldFrames = 3;

struct Map {
    const ViewMemory& m;
    std::uint32_t screen = 0, chars = 0;
    std::uint16_t at(int row, int col) const {
        const std::uint32_t off = screen + std::uint32_t(row * 32 + col) * 2u;
        return static_cast<std::uint16_t>(m.vram[off] | (m.vram[off + 1] << 8));
    }
    const std::uint8_t* tile(std::uint16_t entry) const {
        const std::uint32_t off = chars + (entry & 0x3FFu) * 32u;
        return off + 32 <= 0x10000 ? m.vram + off : nullptr;  // BG tiles: first 64K
    }
    // Every pixel of the 4bpp tile opaque.
    bool opaque(std::uint16_t entry) const {
        const auto* t = tile(entry);
        if (!t) return false;
        for (int i = 0; i < 32; ++i)
            if (!(t[i] & 0x0F) || !(t[i] & 0xF0)) return false;
        return true;
    }
    bool transparent(std::uint16_t entry) const {
        const auto* t = tile(entry);
        if (!t) return false;
        for (int i = 0; i < 32; ++i)
            if (t[i]) return false;
        return true;
    }
    // One non-zero colour index everywhere.
    bool solid(std::uint16_t entry) const {
        const auto* t = tile(entry);
        if (!t) return false;
        const std::uint8_t b = t[0];
        if ((b & 0x0F) == 0 || (b >> 4) != (b & 0x0F)) return false;
        for (int i = 1; i < 32; ++i)
            if (t[i] != b) return false;
        return true;
    }
};

Map bg_map(const ViewMemory& m, unsigned cnt) {
    return Map{m, ((cnt >> 8) & 31u) * 0x800u, ((cnt >> 2) & 3u) * 0x4000u};
}

// The bar entry of the dialogue window's map. (round 51) A chapter's title card
// leaves entry (0, 0) empty, an 8x8 hole in the letterbox's corner that stays
// until the next message rewrites the map (the same hole as detect()'s round 16
// note). Read there, the bar was a transparent tile, so every canvas cell of an
// empty window differed from it and counted as text: chapter 3's opening (room
// 29, the desert) had the empty box, a black block 240 px wide, over the bottom
// of the picture until Fassad's first message. MOTHER3_WS_BAR_HOLE=0: old.
bool bar_hole(const Map& bg0) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_BAR_HOLE"); return !(e && *e == '0'); }();
    return on && bg0.transparent(bg0.at(0, 0)) && bg0.at(0, 1) == bg0.at(0, 15) && bg0.opaque(bg0.at(0, 15));
}
std::uint16_t bar_entry(const Map& bg0) { return bar_hole(bg0) ? bg0.at(0, 15) : bg0.at(0, 0); }

// The dialogue window's BG0 map (SB12), independent of the raster split:
// map rows 0-1 (top bar) and 14-15 (box top) one opaque entry across cols
// 0-29, rows 16-19 the text canvas, one run of consecutive tiles per row 32
// tiles apart (measured 0xC200 + 32*(row-16) + col on every window frame).
// init: the window's (re)initialisation map instead, seen at the frame start
// of a window's FIRST frame when the previous frame ran long (the game resets
// the canvas rows 16-19 to the bar entry during the VBlank before, BG0 is
// already on, and it arms the raster split and writes the canvas run only
// later in the frame; measured house.state f15127: IE 0x2001, DISPSTAT 0xB408,
// window anim 00 00 01, rows 0-1/14-19 = 0xC001, rows 2-13 = 0x0000; the
// reset can also be caught half-way, measured upstairs.state f15039: rows
// 16-18 still the canvas run, row 19 already 0xC001). Rows 0-1 and 14-15 one
// opaque entry, each of rows 16-19 either that entry or its canvas-run row
// (at least one the entry), rows 2-13 transparent across cols 0-29.
bool dialogue_map(const Map& bg0, bool* init) {
    *init = false;
    const bool hole = bar_hole(bg0);
    const std::uint16_t bar = bar_entry(bg0);
    if (!bg0.opaque(bar)) return false;
    for (int r : {0, 1, 14, 15})
        for (int c = 0; c < 30; ++c)
            if (bg0.at(r, c) != bar && !(hole && r == 0 && c == 0)) return false;
    // The canvas run's first entry, from the first canvas row not reset yet.
    int canvas = -1;
    for (int r = 16; r < 20 && canvas < 0; ++r)
        if (bg0.at(r, 0) != bar) canvas = int(bg0.at(r, 0)) - (r - 16) * 32;
    for (int r = 16; r < 20; ++r) {
        bool row_bar = true, row_canvas = canvas >= 0;
        for (int c = 0; c < 30; ++c) {
            const std::uint16_t e = bg0.at(r, c);
            row_bar = row_bar && e == bar;
            row_canvas = row_canvas && e == std::uint16_t(canvas + (r - 16) * 32 + c);
        }
        if (!row_bar && !row_canvas) return false;
        *init = *init || row_bar;
    }
    if (*init)
        for (int r = 2; r < 14; ++r)
            for (int c = 0; c < 30; ++c)
                if (!bg0.transparent(bg0.at(r, c))) return false;
    return true;
}

// The game's split line when the window arms the VCount IRQ itself
// (DISPSTAT compare 0x50 on every armed frame start measured).
constexpr int kDialogueDefaultSplit = 80;

// A mode-0 text BG's pixel at native (x, y) with the frame-start registers:
// (palette << 4 | index) for 4bpp, the index for 8bpp, 0 transparent; -1 when
// it cannot be told (an active mosaic, out of VRAM).
int bg_pixel(const ViewMemory& m, int bg, int x, int y) {
    const unsigned cnt = m.io16(0x08 + 2u * unsigned(bg));
    if ((cnt & 0x40) && (m.io16(0x4C) & 0xFF)) return -1;
    const int hofs = int(m.io16(0x10 + 4u * unsigned(bg)) & 0x1FF);
    const int vofs = int(m.io16(0x12 + 4u * unsigned(bg)) & 0x1FF);
    const int w = (cnt & 0x4000) ? 512 : 256, h = (cnt & 0x8000) ? 512 : 256;
    const int px = (x + hofs) & (w - 1), py = (y + vofs) & (h - 1);
    const unsigned sb = ((cnt >> 8) & 31u) + unsigned(px >> 8) + unsigned(py >> 8) * (w == 512 ? 2u : 1u);
    const std::uint32_t mo = sb * 0x800u + unsigned(((py & 255) >> 3) * 32 + ((px & 255) >> 3)) * 2u;
    if (mo + 2 > 0x10000) return -1;
    const unsigned e = m.vram[mo] | (unsigned(m.vram[mo + 1]) << 8);
    const int tx = (e & 0x400) ? 7 - (px & 7) : (px & 7);
    const int ty = (e & 0x800) ? 7 - (py & 7) : (py & 7);
    const std::uint32_t chars = ((cnt >> 2) & 3u) * 0x4000u;
    if (cnt & 0x80) {
        const std::uint32_t o = chars + (e & 0x3FFu) * 64u + unsigned(ty * 8 + tx);
        return o < 0x10000 ? m.vram[o] : -1;
    }
    const std::uint32_t o = chars + (e & 0x3FFu) * 32u + unsigned(ty * 4 + tx / 2);
    if (o >= 0x10000) return -1;
    const int c = (tx & 1) ? (m.vram[o] >> 4) : (m.vram[o] & 15);
    return c ? int(((e >> 12) << 4) | unsigned(c)) : 0;
}

// Sample column of a fill (E1). A band copies the composed colour of ONE
// native column across the whole output row, so a sprite over that column on
// a sampled row paints its own colour edge to edge: in the Equip item list
// the cursor bobs into the strip rows (native y 21-23 at x 124-140), and the
// menu strip band (column 128) drew a white line under the strip, output row
// 23 (user screenshot equip_white_line.png). The column moves to the nearest
// one (k: default + 0, +1, -1, +2, ... inside [lo, hi)) that no visible OBJ
// covers on the sampled rows [y0, y1) and whose HUD BG pixels equal the
// default column's on every sampled row, so the band shows exactly what the
// default column shows without sprites. None found: k = 0 (the default).
struct ObjBox { int x0, y0, x1, y1; };
int choose_fill_column(const ViewMemory& m, const ObjBox* box, const std::uint8_t* shown, int def,
                       int lo, int hi, int y0, int y1, unsigned bg_mask) {
    const unsigned dc = m.io16(0x00);
    auto covered = [&](int x) {
        if (!(dc & 0x1000)) return false;
        for (int i = 0; i < 128; ++i)
            if (shown[i] && box[i].x0 <= x && x < box[i].x1 && box[i].y0 < y1 && box[i].y1 > y0) return true;
        return false;
    };
    if (!covered(def)) return 0;
    for (int k = 1; k < kFillColumnSteps; ++k) {
        const int x = def + fill_column_offset(k);
        if (x < lo || x >= hi || covered(x)) continue;
        bool same = true;
        for (int bg = 0; bg < 4 && same; ++bg) {
            if (!((bg_mask >> bg) & 1u) || !(dc & (0x100u << bg))) continue;
            for (int y = y0; y < y1 && same; ++y) {
                const int a = bg_pixel(m, bg, x, y), b = bg_pixel(m, bg, def, y);
                same = a >= 0 && a == b;
            }
        }
        if (same) return k;
    }
    return 0;
}

// Layout parameters travel with the engine's capture (WsHudFrame::tag), so a
// kept capture can be laid out again for another geometry.
std::uint32_t encode_tag(HudKind kind, int split, int h) {
    return std::uint32_t(kind) | (std::uint32_t(split & 0xFF) << 8) |
           (std::uint32_t(h & 0xFF) << 16);
}

// The dropdown strip's map in BG0 rows 0-2: the icons from map col 0, then the
// filler through col 20, cols 30-31 empty. left_col: the icons' end column.
bool dropdown_map(const Map& bg0, int* left_col) {
    int left = 21;
    while (left > 0 && bg0.at(0, left - 1) == kDropdownFiller && bg0.at(1, left - 1) == kDropdownFiller &&
           bg0.at(2, left - 1) == kDropdownFiller)
        --left;
    bool map = left >= kDropdownMinLeftCol && left <= kDropdownMaxLeftCol;
    for (int r = 0; map && r < 3; ++r) {
        for (int c = 0; map && c < left; ++c) map = bg0.at(r, c) != 0;
        map = map && bg0.at(r, 30) == 0 && bg0.at(r, 31) == 0;
    }
    if (left_col) *left_col = left;
    return map;
}

} // namespace

bool hud_dialogue_window_map(const ViewMemory& m, bool* init) {
    return dialogue_map(bg_map(m, kFieldBg0Cnt), init);
}

// (round 25, slot 9; the user) The pause dropdown's money (the
// "PD" sign, its digits): a normal priority-0 OBJ with palette < 12 wholly
// inside the strip rows [-24, 24) between the icons' end and the label box,
// while the dropdown's map is in BG0. While the strip slides in or out it sits
// wholly above the picture (OAM y -12..-8), where the object view's effect
// pass took it for the balloon of room 75's statue and drew it in the top
// margin (frames 139-141 and 212 of the slot's film). HudView lays these out
// as HUD (prepare, the Dropdown money); the object view skips them.
bool hud_dropdown_money_obj(const ViewMemory& m, int k) {
    if (!m.vram || !m.oam || !m.io || k < 0 || k >= 128) return false;
    const unsigned dc = m.io16(0x00);
    if ((dc & 7) || !(dc & 0x100) || (m.io16(0x08) & ~kBg0CntIgnored) != kFieldBg0Cnt) return false;
    const std::uint8_t* e = m.oam + k * 8;
    const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
    if ((a0 & 0x300) || (a0 >> 14) >= 3 || (a2 >> 12) >= 12 || ((a2 >> 10) & 3) != 0) return false;
    static constexpr std::uint8_t kHt[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    const int h = kHt[a0 >> 14][a1 >> 14];
    int x = int(a1 & 0x1FF), y = int(a0 & 0xFF);
    if (x & 0x100) x -= 0x200;
    if (y >= 160) y -= 256;
    if (y < -kStripRows || y + h > kStripRows || x < kDropdownLeftEnd || x >= kStripRightStart) return false;
    return dropdown_map(bg_map(m, kFieldBg0Cnt), nullptr);
}

const char* hud_kind_name(HudKind kind) {
    switch (kind) {
    case HudKind::None: return "none";
    case HudKind::Dropdown: return "dropdown";
    case HudKind::Center: return "center";
    case HudKind::Dialogue: return "dialogue";
    case HudKind::BottomBox: return "bottom-box";
    case HudKind::FullMenu: return "full-menu";
    case HudKind::BattleMemory: return "battle-memory";
    case HudKind::Shop: return "shop";
    case HudKind::Scroller: return "scroller";
    case HudKind::Meter: return "breath-meter";
    }
    return "?";
}

void HudView::reset() {
    kind_ = HudKind::None;
    reason_ = "native";
    h_ = 0;
    split_ = 80;
    bands_ = false;
    e3_ = 0;
    obj_hud_.fill(0);
    stats_ = {};
    box_ = true;
    session_ = false;
    idle_ = 0;
    hold_ = 0;
    fill_k_ = 0;
}

// Text in the window: name tag, name glyphs, arrow or choice cursor (UI OBJ of
// the allow-list below the raster split), or a canvas cell that is not blank.
bool HudView::dialogue_text(const ViewMemory& m) const {
    for (int i = 0; i < 128; ++i) {
        if (!obj_hud_[std::size_t(i)]) continue;
        const std::uint8_t* e = m.oam + i * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
        const unsigned pal = a2 >> 12, tile = a2 & 0x3FF;
        const bool listed = (pal == 15 && tile >= 0x2C0 && tile < 0x380) ||
                            (pal == 12 && tile >= 0x380 && tile < 0x3C0);
        if (listed && int(a0 & 0xFF) >= split_ && int(a0 & 0xFF) < 160) return true;
    }
    const Map bg0 = bg_map(m, kFieldBg0Cnt);
    const std::uint16_t bar = bar_entry(bg0);
    const std::uint8_t* blank = bg0.tile(bar);
    if (!blank) return true;  // fail open: today's look
    for (int r = kCanvasRow0; r < kCanvasRowEnd; ++r)
        for (int c = 0; c < 30; ++c) {
            const std::uint16_t e = bg0.at(r, c);
            const std::uint8_t* t = bg0.tile(e);
            if (!t || (e >> 12) != (bar >> 12) || !std::equal(t, t + 32, blank)) return true;
        }
    return false;
}

unsigned HudView::text_parts(const ViewMemory& m) const {
    unsigned r = 0;
    for (int i = 0; i < 128; ++i) {
        if (!obj_hud_[std::size_t(i)]) continue;
        const std::uint8_t* e = m.oam + i * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
        const unsigned pal = a2 >> 12, tile = a2 & 0x3FF;
        if (int(a0 & 0xFF) < split_ || int(a0 & 0xFF) >= 160) continue;
        if (pal == 12 && tile >= 0x3A0 && tile < 0x3B0) r |= 1;
        else if ((pal == 15 && tile >= 0x2C0 && tile < 0x380) || (pal == 12 && tile >= 0x380 && tile < 0x3C0)) r |= 2;
    }
    const Map bg0 = bg_map(m, kFieldBg0Cnt);
    const std::uint16_t bar = bar_entry(bg0);
    const std::uint8_t* blank = bg0.tile(bar);
    if (!blank) return r | 4;
    for (int y = kCanvasRow0; y < kCanvasRowEnd; ++y)
        for (int c = 0; c < 30; ++c) {
            const std::uint16_t e = bg0.at(y, c);
            const std::uint8_t* t = bg0.tile(e);
            if (!t || (e >> 12) != (bar >> 12) || !std::equal(t, t + 32, blank)) return r | 4;
        }
    return r;
}

// The dialogue window is still up (see the hold in prepare()): overworld
// engine, BG0 on as the field UI layer, window animation not finished closing,
// map row 0 one opaque entry across the 30 visible columns (the top bar).
bool HudView::dialogue_still_up(const ViewMemory& m) const {
    if (m.u8(kEngineMode) > 7) return false;
    const unsigned dc = m.io16(0x00);
    if ((dc & 7) || !(dc & 0x100)) return false;
    if ((m.io16(0x08) & ~kBg0CntIgnored) != kFieldBg0Cnt) return false;
    if (m.u8(kWindowAnim + 1) == 1 && (m.u8(kWindowAnim + 2) & 2)) return false;
    const Map bg0 = bg_map(m, kFieldBg0Cnt);
    const std::uint16_t bar = bar_entry(bg0);
    if (!bg0.opaque(bar)) return false;
    for (int c = 1; c < 30; ++c)
        if (bg0.at(0, c) != bar) return false;
    return true;
}

// Per Dialogue frame: lay the box out while the window holds text, and while
// a message is in progress within kTextGapFrames of the opening or of the last
// text; with the message over it goes with its text (box_with_text; before
// round 41 a closing window kept what it showed). An open window without text
// keeps the box kTextGapFrames frames, so a cutscene's window shows the bars
// only between its messages.
// The window OPENING shows the bars only, an A-button talk/check's too: until
// the window is open nothing tells a talk whose text follows the opening from
// one whose script pauses first (the script starts on the frame the window
// finishes opening; a RAM comparison of 12 talks found no signal). The old
// rule laid the box out from a talk's first opening frame (the talk flag
// gUnknown_02034D38 bit 2), so a talk that turns into a cutscene showed an
// empty box growing with the window and vanishing 4 frames after it (K6,
// slot4: Bronson's scene in the rainy forest, room 17, 241 frames of
// letterbox before the first text; S5b: Fuel's "!" in room 341, 70 frames).
// A talk whose text follows now gets its box on the frame the window is
// open (the message starts then), the frame the native box reaches its full
// height; it no longer rises with the bars.
// Closing means the close ANIMATION (direction 1, done bit clear). A window
// that is on screen while the state still reads "closed, done" (0x0200F084..86
// = 0A 01 03) is an open window: measured in Flint's house (slot9.state,
// room 101, Isaac's cutscene), where that state holds for all 822 frames the
// window stays up from the user's save (then 00..08 01 01 when it closes)
// while it keeps the empty letterbox between messages. Taking "closed" as
// closing froze the box on through every text gap (S9: the black box stayed
// up all the time).
void HudView::update_dialogue_box(const ViewMemory& m) {
    const unsigned dir = m.u8(kWindowAnim + 1), flags = m.u8(kWindowAnim + 2);
    const bool opening = dir == 0 && !(flags & 2);
    const bool closing = dir == 1 && !(flags & 2);
    const bool message = (m.u8(kTextFlags) & kTextMessage) != 0;
    if (dialogue_text(m)) {
        box_ = true;
        idle_ = 0;
    } else if (!session_) {
        // A window first seen open (a state load in a talk's page clear).
        box_ = message && !opening && !closing;
        idle_ = 0;
    } else if (!message && box_with_text()) {
        box_ = false;
        idle_ = 0;
    } else if (opening) {
        idle_ = 0;
    } else if (!closing) {
        // A fade with the window up (room fade 6/7, the fade to a menu 0xA)
        // does not count as a text gap: natively the empty window stays a
        // black band to the fade's end. Counting it dropped the box in the
        // middle of the fade to the save menu (the frog's "Salvar", rooms
        // 887-890, round 14): the room under the box showed for one fade step
        // (grey 16) next to rows already black, a near-black flash.
        // A transition WINDOW over the window (an iris or a wipe: window_clip_,
        // set by detect this frame) is not such a fade even though the script
        // runs it in mode 7: those frames count. Room 35 (round 25, slot 6;
        // the user): the iris closes in mode
        // 7 for 51 frames right after the last page; the frozen gap kept the
        // empty box laid out, a 240x36 black panel cutting the disc with the
        // world beside it, while the reopening iris (box already dropped)
        // showed the world under the box rows.
        const unsigned gm = m.u8(kGameMode);
        // MOTHER3_WS_IRIS_GAP=0: frozen as before.
        static const bool iris_gap = [] { const char* e = std::getenv("MOTHER3_WS_IRIS_GAP"); return !(e && *e == '0'); }();
        const bool fade = (gm == 6 || gm == 7 || gm == 0xA) && !(iris_gap && window_clip_);
        if (!fade) ++idle_;
        // ... and the empty window goes at once: its 4-frame gap still showed
        // the black panel cutting the starting circle (the user).
        if (iris_gap && window_clip_ && (gm == 6 || gm == 7 || gm == 0xA)) idle_ = std::max(idle_, kTextGapFrames + 1);
        // (a message whose first text is still to come: the box waits for it)
        box_ = (box_ || (message && !box_with_text())) && idle_ <= kTextGapFrames;
    }
    session_ = true;
}

HudKind HudView::detect(const ViewMemory& m, bool field_ok, bool after_load) {
    const unsigned eng = m.u8(kEngineMode);
    const unsigned dc = m.io16(0x00);
    window_clip_ = false;
    // ---- the Battle Memory screen (its own layout and backdrop:
    // mother3_battle_memory_view.h)
    if (battle_memory_screen(m)) {
        bm_regs_ = {m.io16(0x00), m.io16(0x0A), m.io16(0x0C)};
        bm_hold_ = 0;
        bm_overlay_ = battle_memory_transition(m);
        reason_ = bm_overlay_ ? "battle-memory-transition" : "battle-memory";
        return HudKind::BattleMemory;
    }
    // Closing (B): the menu id changes at once, but the screen stays up for
    // two more frames with the same display (measured: menu 0, DISPCNT 1640,
    // then the key-item list's 1E40); without this hold those frames were
    // the native picture, centred, between the layout and the list.
    if (kind_ == HudKind::BattleMemory && bm_hold_ < kBattleMemoryHoldFrames && eng == 9 &&
        bm_regs_ == std::array<unsigned, 3>{m.io16(0x00), m.io16(0x0A), m.io16(0x0C)} && !(m.io16(0x50) & 0xC0)) {
        ++bm_hold_;
        reason_ = "battle-memory-closing";
        return HudKind::BattleMemory;
    }
    // ---- the shop screen (round 22; its own layout and backdrop:
    // mother3_shop_view.h). MOTHER3_WS_SHOP=0: centred, as before.
    {
        static const bool shop_on = [] { const char* e = std::getenv("MOTHER3_WS_SHOP"); return !(e && *e == '0'); }();
        if (shop_on && shop_screen(m)) {
            // split_ 1: the item guy's wide list (shop_wide_list)
            // (round 29; the user) The screen shows the menu of the frame before: on the
            // frame B leaves the wide list (menu 14/15 -> 9) the wide box is
            // still up, and on the frame A opens it the left boxes still are
            // (film round29 f\dep_a 64 / 106: the layout of the other screen
            // split the box in two, the feather flew with the strip). The
            // layout follows the last frame's menu. MOTHER3_WS_SHOP_LAG=0: off.
            static const bool lag_on = [] { const char* e = std::getenv("MOTHER3_WS_SHOP_LAG"); return !(e && *e == '0'); }();
            const bool wide_now = shop_wide_list(m);
            const bool wide = lag_on && kind_ == HudKind::Shop && shop_wide_prev_ >= 0 ? shop_wide_prev_ == 1 : wide_now;
            shop_wide_prev_ = wide_now ? 1 : 0;
            split_ = wide ? 1 : 0;
            shop_desc_empty_ = shop_desc_empty(m);
            reason_ = split_ ? "shop-wide" : "shop";
            return HudKind::Shop;
        }
        shop_wide_prev_ = -1;
        shop_desc_empty_ = false;
    }
    // ---- the upward-scrolling text (round 24: mother3_scroll_view.cpp).
    // Nothing else owns BG0 in gGame.mode 3 (no dialogue window is drawn).
    if (scroll_screen(m)) {
        reason_ = "scroller";
        return HudKind::Scroller;
    }
    // ---- full-screen pause menus (Goods, key items, Equip, Status)
    if (eng == 9) {
        const HudKind full = [&]() -> HudKind {
        if ((dc & 7) || (dc & 0xC00) != 0xC00) { reason_ = "menu-layers"; return HudKind::None; }
        const unsigned cnt2 = m.io16(0x0C), cnt3 = m.io16(0x0E);
        if ((cnt2 | cnt3) & 0xC080) { reason_ = "menu-bgcnt"; return HudKind::None; }
        if ((m.io16(0x18) | m.io16(0x1A) | m.io16(0x1C) | m.io16(0x1E)) & 0x1FF) {
            reason_ = "menu-scroll"; return HudKind::None;
        }
        // BG3: rows 0-19 x cols 0-29 are one solid entry (the brown background).
        const Map bg3 = bg_map(m, cnt3);
        const std::uint16_t e3 = bg3.at(0, 0);
        for (int r = 0; r < 20; ++r)
            for (int c = 0; c < 30; ++c)
                if (bg3.at(r, c) != e3) { reason_ = "menu-bg3"; return HudKind::None; }
        if (!bg3.solid(e3)) { reason_ = "menu-bg3-tile"; return HudKind::None; }
        // BG2: the strip, rows 0-2: cols 0-20 one solid filler, the label box
        // from col 21 on.
        const Map bg2 = bg_map(m, cnt2);
        const std::uint16_t f = bg2.at(0, 0);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c <= 20; ++c)
                if (bg2.at(r, c) != f) { reason_ = "menu-strip"; return HudKind::None; }
            if (bg2.at(r, 21) == f || bg2.at(r, 29) == f) { reason_ = "menu-label"; return HudKind::None; }
        }
        if (!bg2.solid(f)) { reason_ = "menu-strip-tile"; return HudKind::None; }
        e3_ = e3;
        reason_ = "menu";
        return HudKind::FullMenu;
        }();
        // Closing the Battle Memory: the frame the key-item list's display
        // comes on, BG2 still holds the Battle Memory's strip (its label box
        // from column 18; the list's from 21 arrives a frame later, measured)
        // under the old label sprites: a mixed native frame, which failed the
        // full-menu checks and showed pillarboxed. The layout stays the Battle
        // Memory's and the hold (hud_hold_provider) shows its last complete
        // picture instead.
        if (full == HudKind::None && kind_ == HudKind::BattleMemory && bm_hold_ < kBattleMemoryHoldFrames) {
            ++bm_hold_;
            reason_ = "battle-memory-closing";
            return HudKind::BattleMemory;
        }
        return full;
    }
    // ---- field UI on BG0 (overworld engine)
    if (eng > 7) { reason_ = "engine-mode"; return HudKind::None; }
    // Battle entry (field encounter): BG0 is the transition's overlay, part of
    // the picture (its margins come from EncounterOverlay), not a HUD.
    // (round 44, rooms 179 and 640) A talk that turns into a battle: on the
    // transition's first frame the screen still shows the talk (its black bars
    // and box; the overlay's blend comes a frame later). Without the layout
    // they stood at the native picture's place for that frame, bars across the
    // middle of the picture. MOTHER3_WS_TALK_BATTLE=0: as before.
    static const bool talk_battle = [] { const char* e = std::getenv("MOTHER3_WS_TALK_BATTLE"); return !(e && *e == '0'); }();
    const bool still_talk = talk_battle && kind_ == HudKind::Dialogue && m.io16(0x50) != kEncounterBlend;
    if (field_encounter(m) && !still_talk) { reason_ = "encounter"; return HudKind::None; }
    if (dc & 7) { reason_ = "bg-mode"; return HudKind::None; }
    if (!(dc & 0x100)) {
        // (round 36) the breath meter: the only field UI shown with BG0 off.
        if (breath_meter_on() && breath_meter(m)) {
            if (dc & 0xE000) {
                // A transition window: what it shows of the meter is laid out
                // (kWsHudWindowClip); an OBJ window stays native.
                if (dc & 0x8000) { reason_ = "window"; return HudKind::None; }
                const unsigned winin = m.io16(0x48), winout = m.io16(0x4A);
                bool shown = (winout & 0x10) != 0;
                if (dc & 0x2000) shown = shown && (winin & 0x10);
                if (dc & 0x4000) shown = shown && ((winin >> 8) & 0x10);
                window_clip_ = !shown;
            }
            reason_ = "breath-meter";
            return HudKind::Meter;
        }
        reason_ = "bg0-off";
        return HudKind::None;
    }
    if (dc & 0xE000) {
        const unsigned winin = m.io16(0x48), winout = m.io16(0x4A);
        bool shown = (winout & kUiLayers) == kUiLayers;
        if (dc & 0x2000) shown = shown && (winin & kUiLayers) == kUiLayers;
        if (dc & 0x4000) shown = shown && ((winin >> 8) & kUiLayers) == kUiLayers;
        if (dc & 0x8000) shown = shown && ((winout >> 8) & kUiLayers) == kUiLayers;
        // A scene transition's window over the field UI: an iris (WIN0 disc,
        // WININ 0x3F, WINOUT 0: the cutscene letterbox is visible inside the
        // disc only, slot1) or a screen wipe (WIN0 [x, 240) on every line,
        // WININ/WINOUT 0x3F/0x21 and 0x21/0x3F: BG0 everywhere, OBJ on one
        // side, slot2). The UI is laid out as the native frame shows it
        // (gba::kWsHudWindowClip: a pixel the window hides is not HUD), so the
        // letterbox bars sit at the output edges during the transition as
        // they do before and after it. Before, these frames were "window"
        // (None): the bars stayed at their native rows, black rectangles in
        // the middle of the wide picture (user report round 5). Only
        // coordinate windows whose inside shows BG0; an OBJ window or a
        // window that hides BG0 inside stays None.
        if (!shown) {
            const bool bg0_inside = (!(dc & 0x2000) || (winin & 1)) && (!(dc & 0x4000) || ((winin >> 8) & 1));
            if ((dc & 0x8000) || !bg0_inside) { reason_ = "window"; return HudKind::None; }
            window_clip_ = true;
        }
    }
    if ((m.io16(0x08) & ~kBg0CntIgnored) != kFieldBg0Cnt) { reason_ = "bg0cnt"; return HudKind::None; }
    const Map bg0 = bg_map(m, kFieldBg0Cnt);
    const unsigned ie = m.io16(0x200), dispstat = m.io16(0x04);
    const int v0 = int(m.io16(0x12) & 0x1FF);
    const std::uint16_t e00 = bg0.at(0, 0);
    // Dialogue window. (a) The VCount raster split armed at frame start with
    // the dialogue handler, map row 0 a full-width opaque bar: split = the
    // compare line. (b) The window's own map (dialogue_map) while the split is
    // not armed yet at frame start: the game arms it later in the frame on the
    // first frame of a window and after a re-initialisation that clears IE
    // for a moment (measured IE 0x2001/0x2000, compare 180 at line 0, the
    // native frame split at line 80 as usual): split = 80. Not with a foreign
    // VCount handler armed. (c) The window's initialisation map (canvas rows
    // still the bar entry) on a window's first frame, only with the dialogue
    // handler installed: split = 80.
    {
        const std::uint32_t handler = m.u32(kVcountHandler);
        const bool armed = (ie & 4) && (dispstat & 0x20);
        const bool dlg_handler = handler == kDialogueSplitHandler || handler == kDialogueSplitHandlerAlt;
        int split = -1;
        if (armed && dlg_handler) {
            // Row 0 one opaque entry across the 30 visible columns, up to two
            // of them holes: in the Pigmask ship scene (room 29, user report
            // round 16, slot 6) the window's map keeps entry (0, 0)
            // transparent through the cutscene letterbox, so this check failed
            // and the bars stayed in the middle of the output ("full-width-
            // strip") until the next message rewrote the map.
            const std::uint16_t eb = bg0.at(0, 15);
            int same = 0;
            for (int c = 0; c < 30; ++c) same += bg0.at(0, c) == eb;
            const bool bar = bg0.opaque(eb) && same >= 28;
            int compare = int(dispstat >> 8);
            // A state saved in the middle of a dialogue frame holds the PT-BR
            // handler re-armed for its next band (127 or 143; measured in the
            // user's slot2: DISPSTAT 0x7F28, BG0VOFS 0xF4). The frame's split
            // is still the first one; before, the layout took 127, missed the
            // bands and drew the letterbox bars across the middle of the
            // picture on the two full renders after the load (round 6).
            if (after_load && handler == kDialogueSplitHandler && compare > kDialogueDefaultSplit)
                compare = kDialogueDefaultSplit;
            if (bar && compare >= 16 && compare <= 159) {
                split = compare;
                reason_ = "dialogue";
            }
        }
        bool init = false;
        if (split < 0 && (!armed || dlg_handler) && dialogue_map(bg0, &init) && (!init || dlg_handler)) {
            split = kDialogueDefaultSplit;
            reason_ = init ? "dialogue-init" : "dialogue-map";
        }
        stats_.gate = (armed ? 1 : 0) | (dlg_handler ? 2 : 0);
        if (split >= 0) {
            // Bar height: the frame's top-band BG0VOFS. At the frame start it
            // is the register itself; after a state load the register holds
            // whatever band the save interrupted, so use the commit shadow.
            const int top = after_load ? int(m.u16(kBg0VofsShadow) & 0x1FF) : v0;
            int h = 0;
            for (int y = 0; y < split; ++y) h += ((y + top) & 255) < 16;
            split_ = split;
            h_ = h;
            // Mid-frame BG0VOFS writes of the PT-BR handler (0x080055E4, split
            // 80), for full renders: rows [80,127) B06, [127,143) B06+12+B08,
            // [143,160) B06+12; rows [0,80) the top band.
            bands_ = handler == kDialogueSplitHandler && split == kDialogueDefaultSplit;
            if (bands_) {
                const unsigned b06 = m.u16(kSplitScroll), b08 = m.u16(kSplitScroll + 2);
                band_vofs_[0] = std::uint16_t(top);
                band_vofs_[1] = std::uint16_t(b06 & 0x1FF);
                band_vofs_[2] = std::uint16_t((b06 + 12 + b08) & 0x1FF);
                band_vofs_[3] = std::uint16_t((b06 + 12) & 0x1FF);
            }
            return HudKind::Dialogue;
        }
    }
    // Dropdown strip: the icons from map col 0, then the filler through col 20
    // (rows 0-2), slide VOFS 24..0. The icon count follows the party: four
    // icons (cols 0-10, filler from 11) in chapter 1, five (cols 0-13, filler
    // from 14) once a PSI user is in it. Before, only the four-icon strip was
    // known and from chapter 2 on the dropdown stayed in the middle of the
    // output ("full-width-strip"; user report round 16, rooms 645 and 111).
    // split_ carries the icons' end (pixels) to the layout.
    {
        int left = 21;
        const bool map = dropdown_map(bg0, &left);
        const bool strip = map && v0 <= kStripRows;
        // The strip's map is there but slid out of the picture (the last
        // frames of the closing slide): prepare() keeps the money sprites,
        // which the game still shows for 1-2 frames, at the output top.
        strip_hidden_ = map && !strip;
        if (strip) {
            split_ = left * 8;
            reason_ = "dropdown";
            return HudKind::Dropdown;
        }
    }
    // SELECT party box: a transparent filler everywhere except map rows 16-19,
    // where the boxes sit centred, 8 columns per party member (one member:
    // cols 11-18; two: 7-22, measured in the rain of room 17, user report
    // round 10: the two-member box was "center" and stayed in the middle of
    // the output), no dialogue raster split.
    if (!(ie & 4) && bg0.transparent(e00)) {
        bool filler = true;
        int first = 32, last = -1;
        for (int r = 0; filler && r < 32; ++r)
            for (int c = 0; filler && c < 32; ++c) {
                const std::uint16_t e = bg0.at(r, c);
                if (r >= 16 && r <= 19) {
                    if (e != e00) { first = std::min(first, c); last = std::max(last, c); }
                } else {
                    filler = e == e00;
                }
            }
        const bool box = last >= first && last < 30 && std::abs(first + last - 29) <= 1;
        if (filler && box) { reason_ = "select-box"; return HudKind::BottomBox; }
    }
    // The blinds between two rooms (round 44): one pair of tiles over the whole
    // map, a pattern of the native picture, not a box. Centred, its slats
    // moved off the picture's own place in rooms whose picture is not in the
    // middle of the output (room 14). MOTHER3_WS_BLINDS=0: centred as before.
    {
        static const bool blinds_on = [] { const char* e = std::getenv("MOTHER3_WS_BLINDS"); return !(e && *e == '0'); }();
        const std::uint16_t e01 = bg0.at(0, 1);
        bool blinds = blinds_on && e00 != e01;
        for (int r = 0; blinds && r < 32; ++r)
            for (int c = 0; blinds && c < 32; ++c) blinds = bg0.at(r, c) == (c & 1 ? e01 : e00);
        if (blinds) { reason_ = "blinds"; return HudKind::None; }
    }
    // Any other field BG0 layout without a full-width opaque scanline (Sleep
    // confirm): keep it centred on the output.
    if (field_ok) {
        const int hofs = int(m.io16(0x10) & 0x1FF);
        bool full_row = false;
        for (int y = 0; y < 160 && !full_row; ++y) {
            const int ty = (y + v0) & 255, row = ty >> 3;
            bool all = true;
            for (int tx = 0; tx <= 30 && all; ++tx) {
                const int hx = std::min(tx * 8, 239);
                const std::uint16_t e = bg0.at(row, ((hx + hofs) & 255) >> 3);
                const auto* t = bg0.tile(e);
                if (!t) { all = false; break; }
                const int line = (e & 0x800) ? 7 - (ty & 7) : (ty & 7);
                for (int i = 0; i < 4 && all; ++i)
                    all = (t[line * 4 + i] & 0x0F) && (t[line * 4 + i] & 0xF0);
            }
            full_row = all;
        }
        if (!full_row) { reason_ = "center"; return HudKind::Center; }
        reason_ = "full-width-strip";
        return HudKind::None;
    }
    reason_ = "field-unverified";
    return HudKind::None;
}

void HudView::classify_objs(const ViewMemory& m, const ObjectView& objects) {
    obj_hud_.fill(0);
    // UI OBJ: every visible entry in the menus; in the field, palette >= 12
    // unless the entry belongs to an actor, its shadow or a gift box
    // (ObjectView binding). World sprites measured in the field use palettes
    // 0-2; UI uses 12 (highlight, name tag, arrow, cursors), 14 (SELECT
    // digits) and 15 (glyphs).
    struct Box { int x0, y0, x1, y1; unsigned pal; };
    std::array<Box, 128> box{};
    // Every displayed entry's box (fill sample columns avoid all of them).
    shown_.fill(0);
    for (int i = 0; i < 128; ++i) {
        const std::uint8_t* e = m.oam + i * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
        if ((a0 & 0x300) == 0x200) continue;
        {
            // Bounding box, decoded like the PPU: signed 9-bit X, Y >= 160
            // wraps to the top, affine double-size doubles the box.
            static constexpr std::uint8_t kWH[3][4][2] = {
                {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
                {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
                {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};
            const unsigned shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
            int w = shape < 3 ? kWH[shape][size][0] : 8, h = shape < 3 ? kWH[shape][size][1] : 8;
            if ((a0 & 0x300) == 0x300) { w *= 2; h *= 2; }
            int x = int(a1 & 0x1FF), y = int(a0 & 0xFF);
            if (x & 0x100) x -= 0x200;
            if (y >= 160) y -= 256;
            box[std::size_t(i)] = Box{x, y, x + w, y + h, a2 >> 12};
            shown_box_[std::size_t(i)] = {x, y, x + w, y + h};
            shown_[std::size_t(i)] = 1;
        }
        if (kind_ == HudKind::FullMenu || kind_ == HudKind::BattleMemory || kind_ == HudKind::Shop) {
            obj_hud_[std::size_t(i)] = 1;
            ++stats_.ui_objs;
            continue;
        }
        if (kind_ == HudKind::Scroller) continue;   // the text is BG0 only: no sprite moves with it
        // (round 36) only the breath meter's own pieces move; any other sprite stays world.
        if (kind_ == HudKind::Meter) {
            if (breath_meter_piece(a0, a1, a2) && !objects.world_owned(i)) {
                obj_hud_[std::size_t(i)] = 1;
                ++stats_.ui_objs;
            }
            continue;
        }
        const unsigned pal = a2 >> 12, tile = a2 & 0x3FF;
        // Dropdown money: the "PD" sign (32x8, palette 0) and its digits (8x8,
        // palette 2) are priority-0 entries wholly inside the strip rows,
        // between the icons' end and the label box (slot 3 of round 22: PD at
        // x 108, digit at x 161, y 12). World sprites never sit there at
        // priority 0 with the strip down; actors are vetoed anyway.
        if (pal < 12 && kind_ == HudKind::Dropdown && money_strip_on() && ((a2 >> 10) & 3) == 0 &&
            !objects.world_owned(i)) {
            const Box& b = box[std::size_t(i)];
            // y0 may be above the screen while the strip slides (VOFS 24..0).
            if (b.y0 >= -kStripRows && b.y1 <= kStripRows && b.x0 >= kDropdownLeftEnd &&
                b.x0 < kStripRightStart) {
                obj_hud_[std::size_t(i)] = 1;
                ++stats_.ui_objs;
                continue;
            }
        }
        if (pal < 12) continue;
        if (objects.world_owned(i)) { ++stats_.vetoed; continue; }
        obj_hud_[std::size_t(i)] = 1;
        ++stats_.ui_objs;
        // Diagnostic allow-list only (never used to classify).
        const bool listed = (pal == 15 && tile >= 0x2C0 && tile < 0x380) ||
                            (pal == 12 && tile >= 0x380 && tile < 0x3C0) ||
                            (pal == 14 && tile >= 0x240 && tile < 0x2C0);
        stats_.unlisted += !listed;
    }
    // Sprites built from several OAM entries (the Goods cursor is two 16x8
    // pieces stacked; a portrait is a column of 32x8 pieces plus its "OK"
    // plate): HUD entries of one palette whose boxes touch or overlap form
    // one sprite, placed by the centre of their joint box. Measured in the
    // Goods menu (goods5.state): the cursor bobs between y 19 and 22, so its
    // upper piece alone has its centre on either side of the strip line
    // (y 24), while the portrait's plate (y 18-25) belongs to the strip.
    {
        std::array<std::uint8_t, 128> parent{};
        for (int i = 0; i < 128; ++i) parent[std::size_t(i)] = std::uint8_t(i);
        auto find = [&](int i) {
            while (parent[std::size_t(i)] != i) i = parent[std::size_t(i)] = parent[parent[std::size_t(i)]];
            return i;
        };
        for (int i = 0; i < 128; ++i) {
            if (!obj_hud_[std::size_t(i)]) continue;
            const Box& a = box[std::size_t(i)];
            for (int j = i + 1; j < 128; ++j) {
                if (!obj_hud_[std::size_t(j)]) continue;
                const Box& b = box[std::size_t(j)];
                if (a.pal != b.pal || a.x0 > b.x1 || b.x0 > a.x1 || a.y0 > b.y1 || b.y0 > a.y1) continue;
                const int ri = find(i), rj = find(j);
                if (ri != rj) parent[std::size_t(std::max(ri, rj))] = std::uint8_t(std::min(ri, rj));
            }
        }
        std::array<Box, 128> joint{};
        std::array<std::uint8_t, 128> seen{};
        for (int i = 0; i < 128; ++i) {
            if (!obj_hud_[std::size_t(i)]) continue;
            const int r = find(i);
            Box& j = joint[std::size_t(r)];
            const Box& b = box[std::size_t(i)];
            if (!seen[std::size_t(r)]) { j = b; seen[std::size_t(r)] = 1; continue; }
            j.x0 = std::min(j.x0, b.x0); j.y0 = std::min(j.y0, b.y0);
            j.x1 = std::max(j.x1, b.x1); j.y1 = std::max(j.y1, b.y1);
        }
        for (int i = 0; i < 128; ++i) {
            if (!obj_hud_[std::size_t(i)]) continue;
            const Box& j = joint[std::size_t(find(i))];
            obj_cx_[std::size_t(i)] = std::int16_t((j.x0 + j.x1) / 2);
            obj_cy_[std::size_t(i)] = std::int16_t((j.y0 + j.y1) / 2);
        }
    }
}

void HudView::late_oam(const ViewMemory& m, const ObjectView& objects) {
    if (kind_ == HudKind::None || !m.oam) return;
    stats_.ui_objs = stats_.vetoed = stats_.unlisted = 0;
    classify_objs(m, objects);
    // The box follows the text sprites the frame really shows: a talk's first
    // ones came with a late copy in 5 of 106 talks, one frame before the box.
    if (kind_ == HudKind::Dialogue && box_with_text()) {
        if (dialogue_text(m)) {
            box_ = true;
            idle_ = 0;
        } else if (!(m.u8(kTextFlags) & kTextMessage)) {
            box_ = false;
        }
        stats_.box = box_ ? 1 : 0;
    }
}

HudKind HudView::prepare(const ViewMemory& m, const ObjectView& objects, bool field_ok, bool after_load) {
    obj_hud_.fill(0);
    stats_ = {};
    fill_k_ = 0;
    if (!m.vram || !m.io || !m.ewram || !m.oam) {
        kind_ = HudKind::None;
        reason_ = "memory";
        return kind_;
    }
    const HudKind prev = kind_;
    strip_hidden_ = false;
    kind_ = detect(m, field_ok, after_load);
    // Closing dropdown: the strip has slid out but the money sprites are still
    // shown (1-2 frames, measured on slot 3 of round 22). Natively they sit at
    // the screen's top edge; here they go to the output's top edge next to
    // where the label box was, not to the picture's top in the middle of it.
    if (money_strip_on() && strip_hidden_ && (kind_ == HudKind::None || kind_ == HudKind::Center)) {
        bool money = false;
        for (int i = 0; i < 128 && !money; ++i) {
            const std::uint8_t* e = m.oam + i * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) || (a2 >> 12) >= 12 || ((a2 >> 10) & 3) != 0 || objects.world_owned(i)) continue;
            int x = int(a1 & 0x1FF), y = int(a0 & 0xFF);
            if (x & 0x100) x -= 0x200;
            if (y >= 160) y -= 256;
            money = y >= -kStripRows && y + 8 <= kStripRows && x >= kDropdownLeftEnd && x < kStripRightStart;
        }
        if (money) {
            kind_ = HudKind::Dropdown;
            split_ = kDropdownTail;
            reason_ = "dropdown-tail";
        }
    }
    // Hold: a dialogue window that is still up (guest window state not
    // closed, BG0 on and still the field UI layer, map row 0 the bar across
    // the screen) keeps the dialogue layout of the frame before for up to
    // kDialogueHoldFrames frames when a frame's signature fails (the window's
    // frame-start registers caught between two states), instead of dropping
    // the whole HUD back to its native place for that frame. The layout's
    // own split and bar height are those of the last detected frame.
    if (kind_ == HudKind::Dialogue) {
        hold_ = 0;
    } else if (prev == HudKind::Dialogue && !after_load && session_ && hold_ < kDialogueHoldFrames &&
               (kind_ == HudKind::None || kind_ == HudKind::Center) && dialogue_still_up(m)) {
        ++hold_;
        kind_ = HudKind::Dialogue;
        reason_ = "dialogue-hold";
        // The bars are the live picture's (the fills copy its bar rows), so
        // the box sits on the bottom bar with the live bar height: the held
        // one left one output row of room between them while the bars were
        // receding (room 463, a dialogue closing into an encounter: h 11 held,
        // bars at 10, round 14).
        const int top = int(m.io16(0x12) & 0x1FF);
        int h = 0;
        for (int y = 0; y < split_; ++y) h += ((y + top) & 255) < 16;
        h_ = h;
    } else {
        hold_ = 0;
    }
    if (kind_ == HudKind::Dialogue) { stats_.h = h_; stats_.split = split_; }
    // The window session ends when the window is gone (BG0 off, closed, another
    // HUD); a one-frame detection drop with the window still up keeps it.
    if (kind_ != HudKind::Dialogue &&
        (kind_ != HudKind::None || !(m.io16(0x00) & 0x100) ||
         (m.u8(kWindowAnim + 1) == 1 && (m.u8(kWindowAnim + 2) & 2)))) {
        session_ = false;
        idle_ = 0;
        box_ = true;
    }
    if (kind_ == HudKind::None) return kind_;
    classify_objs(m, objects);
    std::array<ObjBox, 128> shown_box{};
    for (std::size_t i = 0; i < 128; ++i)
        shown_box[i] = ObjBox{shown_box_[i].x0, shown_box_[i].y0, shown_box_[i].x1, shown_box_[i].y1};
    const auto& shown = shown_;
    // Fill sample columns (choose_fill_column): the strip filler spans
    // [88,168) (dropdown, BG0 cols 11-20) and [0,168) (menus, BG2 cols 0-20);
    // the dialogue's top bar spans the 240 columns.
    switch (kind_) {
    case HudKind::Dropdown:
        if (split_ == kDropdownTail) break;
        fill_k_ = choose_fill_column(m, shown_box.data(), shown.data(), kStripFillColumn, split_,
                                     kStripRightStart, 0, kStripRows, 0x1);
        break;
    case HudKind::FullMenu:
        fill_k_ = choose_fill_column(m, shown_box.data(), shown.data(), kStripFillColumn, 0, kMenuLeftEnd, 0,
                                     kStripRows, 0x7);
        break;
    case HudKind::Dialogue:
        fill_k_ = choose_fill_column(m, shown_box.data(), shown.data(), kDialogueFillColumn, 0, 240, 0, split_, 0x1);
        break;
    default:
        break;
    }
    stats_.fill_k = fill_k_;
    if (kind_ == HudKind::Dialogue) {
        update_dialogue_box(m);
        stats_.box = box_ ? 1 : 0;
    }
    return kind_;
}

int HudView::fill(const gba::WsComposeOrigin& o, int full_render, gba::WsHudFrame* out) const {
    if (!out) return 0;
    HudKind kind = kind_;
    int split = split_, h = h_;
    bool box = box_;
    int fill_k = fill_k_;
    if (full_render == 2) {
        // Re-layout of the engine's kept capture of the frame on screen (a
        // re-present after a view change): that frame's own parameters, the
        // current geometry.
        const std::uint32_t t = out->tag;
        if ((t & 0xFF) > std::uint32_t(HudKind::Meter)) return 0;
        kind = HudKind(t & 0xFF);
        split = int((t >> 8) & 0xFF);
        h = int((t >> 16) & 0xFF);
        box = (t & kTagDialogueBox) != 0;
        fill_k = int((t >> kTagFillShift) & (kFillColumnSteps - 1));
    }
    const int strip_col = kStripFillColumn + fill_column_offset(fill_k);
    const int bar_col = kDialogueFillColumn + fill_column_offset(fill_k);
    if (kind == HudKind::None) return 0;
    const int D = o.default_left, DT = o.default_top, W = o.width, H = o.height;
    if (W < 240 || H < 160) return 0;
    gba::WsHudFrame f{};
    auto region = [&](int x0, int y0, int x1, int y1, int dx, int dy) {
        auto& r = f.regions[f.region_count++];
        r.x0 = std::int16_t(x0); r.y0 = std::int16_t(y0);
        r.x1 = std::int16_t(x1); r.y1 = std::int16_t(y1);
        r.dx = std::int16_t(dx); r.dy = std::int16_t(dy);
    };
    auto band = [&](int y0, int y1, int x, int dst, int step) {
        auto& b = f.fills[f.fill_count++];
        b.src_y0 = std::int16_t(y0); b.src_y1 = std::int16_t(y1);
        b.src_x = std::int16_t(x); b.dst_y0 = std::int16_t(dst);
        b.step = std::int8_t(step);
    };
    // Every output row of [dst, dst + count) in the world colour of native
    // row y (kWsHudFillWorld).
    auto world_rows = [&](int y, int x, int dst, int count) {
        if (count <= 0) return;
        auto& b = f.fills[f.fill_count++];
        b.src_y0 = std::int16_t(y); b.src_y1 = std::int16_t(y + 1);
        b.src_x = std::int16_t(x); b.dst_y0 = std::int16_t(dst);
        b.step = 0;
        b.mode = gba::kWsHudFillWorld;
        b.dst_count = std::int16_t(count);
    };
    switch (kind) {
    case HudKind::Dropdown:
        // Strip across the output top; icons at the left edge, label box at
        // the right edge; anything else of BG0/UI OBJ at the default place.
        f.bg_mask = 0x1;
        if (split == kDropdownTail) {
            // Closing slide's last frames (prepare): only the money sprites
            // are HUD, at the output top beside the label box's place.
            region(kDropdownLeftEnd, 0, kStripRightStart, kStripRows, W - 240 - kStripInsetRight, 0);
            region(0, 0, 240, 160, D, DT);
            break;
        }
        band(0, kStripRows, strip_col, 0, 1);
        // split = the icons' end (detect); a capture tagged before it was
        // carried (0) is the four-icon strip.
        region(0, 0, split > 0 ? split : kDropdownLeftEnd, kStripRows, kStripInsetLeft, 0);
        region(kStripRightStart, 0, 240, kStripRows, W - 240 - kStripInsetRight, 0);
        // The money (the "PD" sign and its digits, right-aligned against the
        // label box) sits in the strip between the icons and the label box:
        // it goes with the label box (user, round 22 - it stayed at the picture's place,
        // under the moved strip).
        if (money_strip_on())
            region(split > 0 ? split : kDropdownLeftEnd, 0, kStripRightStart, kStripRows,
                   W - 240 - kStripInsetRight, 0);
        region(0, kStripRows, 240, 160, D, DT);
        break;
    case HudKind::Center:
        f.bg_mask = 0x1;
        region(0, 0, 240, 160, D, DT);
        break;
    case HudKind::Scroller:
        // (round 24) the text layer lower, its native row 159 at the inner
        // edge of the bottom cinema bar: each line enters from under the bar
        // on the frame it enters natively; the rows above native row 0 (lines
        // already scrolled out) and the bars are drawn by the scroll view's
        // present pass (mother3_scroll_view.cpp). Recomputed from H on a
        // re-layout (the tag holds only the kind).
        f.bg_mask = 0x1;
        region(0, 0, 240, 160, D, scroller_dy(H));
        break;
    case HudKind::Dialogue:
        // Top bar across the output top, a mirrored bar of the same height
        // across the output bottom, and the box group (box, name tag, glyphs,
        // arrow, choice cursor) centred on top of the bottom bar.
        f.bg_mask = 0x1;
        f.flags = gba::kWsHudNeedsLineRegisters;
        band(0, split, bar_col, 0, 1);
        band(0, split, bar_col, H - 1, -1);
        region(0, 0, 240, split, D, 0);
        // Cutscene letterbox (no text): no box group; its HUD pixels (the
        // empty box rows) fall in no region and are erased to the world.
        if (box) region(0, split, 240, 160, D, H - 160 - h);
        // (round 27b) the rows past the map's end (the guest's repeat of its
        // last rows, under the native bottom bar) take the bar's colour up to
        // the moved bar: one black block, no repeated cliffs or car.
        if (!box && world_end_row_ >= 0 && full_render != 2 && h > 0 && f.fill_count < gba::kWsHudMaxFills) {
            const int from = o.top + world_end_row_, to = H - h;
            if (from < to) {
                auto& b = f.fills[f.fill_count++];
                b.src_y0 = 0; b.src_y1 = 1; b.src_x = std::int16_t(bar_col);
                b.dst_y0 = std::int16_t(from); b.step = 0;
                b.mode = gba::kWsHudFillComposed;
                b.dst_count = std::int16_t(to - from);
            }
        }
        // The handler's mid-frame BG0VOFS writes: a full render with no kept
        // capture (the re-present right after a state load, the latch of a
        // frame resumed mid-way) composes each band with its own scroll.
        if (full_render == 1 && bands_) {
            static constexpr int kBandRows[5] = {0, kDialogueDefaultSplit, 127, 143, 160};
            f.flags |= gba::kWsHudLineIo;
            for (int b = 0; b < 4; ++b) {
                auto& l = f.line_io[f.line_io_count++];
                l.y0 = std::int16_t(kBandRows[b]);
                l.y1 = std::int16_t(kBandRows[b + 1]);
                l.offset = 0x12;   // BG0VOFS
                l.value = band_vofs_[b];
            }
        }
        break;
    case HudKind::BottomBox:
        f.bg_mask = 0x1;
        region(0, 0, 240, kSelectSplit, D, DT);
        region(0, kSelectSplit, 240, 160, D, H - 160);
        break;
    case HudKind::FullMenu:
        // Background (BG3) fills the output through menu_tile(); strip across
        // the output top, icons left, label right; panels centred.
        f.bg_mask = 0x7;
        // The strip's filler column is HUD on every row here (BG2 rows 0-2
        // are one solid filler: the signature), so the band always paints and
        // the engine does not compose the extra rows under it. Its column
        // avoids sprites (choose_fill_column: the Equip cursor, E1).
        band(0, kStripRows, strip_col, 0, 1);
        f.fills[f.fill_count - 1].mode = gba::kWsHudFillComposed;
        // The rows between the moved strip and native row 24 (extra rows
        // above the picture, then native rows 0-23 under the strip) take
        // native row 24's background: the game writes its fade step to PAL
        // around line 20, natively under the strip, so their own scanlines
        // can show the previous step (a one-frame seam on the fade out). The
        // extra rows below take native row 159's (what the compositor would
        // draw there; the engine then skips composing them). These two fills
        // follow the native picture's own rows, so they use its actual top.
        world_rows(kStripRows, kStripFillColumn, kStripRows, o.top);
        world_rows(159, kStripFillColumn, o.top + 160, H - o.top - 160);
        region(0, 0, kMenuLeftEnd, kStripRows, kStripInsetLeft, 0);
        region(kStripRightStart, 0, 240, kStripRows, W - 240 - kStripInsetRight, 0);
        region(0, kStripRows, 240, 160, D, DT);
        // A list cursor (the feather) left of a panel's first column goes past
        // the native left edge (Thief Tools / key items: OAM x down to about
        // -7); the brown background continues into the margin, so the cut tip
        // showed. Its columns left of the picture are drawn in the margin. The
        // strip's L arrow (x -3) is in the icon region at the output's left
        // edge: still cut there, as natively.
        f.obj_overscan_left = std::uint8_t(gba::kWsHudMaxObjOverscan);
        break;
    case HudKind::BattleMemory: {
        // The user's design (mother3_battle_memory_view.h): the game paints
        // the bar, the brown block and the hovered enemy's battle background
        // over the whole output (kWsHudBackdrop); the strip's two groups go to
        // the output's top corners, the list box to the left, the enemy box to
        // the right. Every region moves, so nothing native stays.
        const BattleMemoryLayout l = battle_memory_layout(W, H);
        f.bg_mask = 0xF;
        f.flags |= gba::kWsHudBackdrop;
        region(0, 0, kBattleMemoryStartEnd, kBattleMemoryStripRows, l.start_dx, l.start_dy);
        region(kBattleMemoryStartEnd, 0, 240, kBattleMemoryStripRows, l.label_dx, l.label_dy);
        region(0, kBattleMemoryStripRows, kBattleMemorySplit, 160, l.list_dx, l.list_dy);
        region(kBattleMemorySplit, kBattleMemoryStripRows, 240, 160, l.info_dx, l.info_dy);
        f.obj_overscan_left = std::uint8_t(gba::kWsHudMaxObjOverscan);
        // The list's lower scroll arrow (OBJ 8x8 at y 155) is cut by the
        // screen bottom natively; the box moves up, so its rows 160..162
        // would show cut (user, round 15). No sprite is parked there.
        f.obj_overscan_bottom = 8;
        // START (LUTAR!): the battle transition's squares (BG0) over the
        // whole output, not only over the native picture's place.
        if (bm_overlay_) f.overlay_bg = 0x1;
        break;
    }
    case HudKind::Shop: {
        // (round 22) the user's design (mother3_shop_view.h): the room's
        // darkened picture over the whole output (kWsHudBackdrop), the strip's
        // two groups at the output's top corners, the left boxes at the left
        // edge, the item list at the right edge, the description box centred
        // at the bottom. Every region moves; nothing native stays.
        const ShopLayout l = shop_layout(W, H);
        f.bg_mask = 0xF;
        f.flags |= gba::kWsHudBackdrop;
        region(0, 0, kShopPartyEnd, kShopStripRows, l.party_dx, l.party_dy);
        region(kShopPartyEnd, 0, 240, kShopStripRows, l.label_dx, l.label_dy);
        int desc_dy = l.desc_dy;
        if (split == 1) {
            // the item guy's two-column list: whole, centred
            // (round 28, user slot 3) the list and the description box keep their
            // native 4-row gap, the pair centred between the bar and the
            // output's bottom. MOTHER3_WS_SHOP_WIDE_PAIR=0: as before.
            static const bool pair_on = [] { const char* e = std::getenv("MOTHER3_WS_SHOP_WIDE_PAIR"); return !(e && *e == '0'); }();
            const int pair_dy = (H - l.bar_h - (160 - kShopStripRows)) / 2 + l.bar_h - kShopStripRows;
            const int list_dy = pair_on ? pair_dy : l.list_dy;
            if (pair_on) desc_dy = pair_dy;
            region(0, kShopStripRows, 240, kShopBodyEnd, (W - 240) / 2, list_dy);
        } else {
            region(0, kShopStripRows, kShopSplit, kShopBodyEnd, l.left_dx, l.left_dy);
            region(kShopSplit, kShopStripRows, 240, kShopBodyEnd, l.list_dx, l.list_dy);
        }
        // (round 29; the user) the description box with no
        // text in it (shop_desc_empty) is left out. MOTHER3_WS_SHOP_DESC_HIDE=0: shown.
        static const bool desc_hide = [] { const char* e = std::getenv("MOTHER3_WS_SHOP_DESC_HIDE"); return !(e && *e == '0'); }();
        if (!(desc_hide && shop_desc_empty_)) region(0, kShopBodyEnd, 240, 160, l.desc_dx, desc_dy);
        // The feather cursors start at native x 0 / 80 (left of their box):
        // drawn whole.
        f.obj_overscan_left = std::uint8_t(gba::kWsHudMaxObjOverscan);
        // The list's feather lies over the left box's right edge (native x
        // 76..83) and goes with the list: the box pixels under it are captured
        // and drawn with the box (the user saw a bite in its corner).
        f.uncover_bg |= gba::kWsUncoverHudUnderHud;
        break;
    }
    case HudKind::Meter:
        // (round 36, slot 3) the breath meter at the output's bottom-left
        // corner, its native distance to both edges (kMeterInset*), wherever
        // the camera clamp puts the native picture. OBJ only; a world OBJ over
        // it natively (Lucas's bubbles, OBJ priority 1 like the frame) leaves
        // no hole in the moved meter.
        f.bg_mask = 0;
        f.uncover_bg = 0x10;
        region(0, kMeterTop, kMeterRight, 160, kMeterInsetLeft, H - 160 - kMeterInsetBottom);
        break;
    case HudKind::None:
        return 0;
    }
    // A re-layout keeps the capture's own masks and sprite placement (the
    // engine uses only the regions and fills of that answer).
    if (full_render == 2) {
        f.bg_mask = out->bg_mask;
        std::copy(std::begin(out->obj_hud), std::end(out->obj_hud), f.obj_hud);
        std::copy(std::begin(out->obj_region), std::end(out->obj_region), f.obj_region);
    } else {
        std::copy(obj_hud_.begin(), obj_hud_.end(), f.obj_hud);
        // Every HUD sprite as a whole in the region that contains its centre
        // (clamped to the native picture); none: each pixel by its own region.
        for (int i = 0; i < 128; ++i) {
            if (!obj_hud_[std::size_t(i)]) continue;
            int cx = std::clamp<int>(obj_cx_[std::size_t(i)], 0, 239);
            int cy = std::clamp<int>(obj_cy_[std::size_t(i)], 0, 159);
            // (round 23; the user) The feather on the
            // left box's first line bobs up to a centre above native row 27,
            // the strip's end: it went with the party group, ~25 px up. A
            // sprite centred within 12 rows above the strip's end at the left edge
            // (the feather, native x 0..15; the party's faces start further right)
            // stays with the left box.
            if (kind_ == HudKind::Shop && cx < 12 && cy < kShopStripRows && cy >= kShopStripRows - 12)
                cy = kShopStripRows;
            // (round 28, user slot 3; "a peninha ... da uma pulada gigante",
            // "o elemento de hud R ... chegando perto da extremidade direita")
            // The item guy's wide list: its feather over the right column's
            // first line bobs up to a centre above the strip's end once in 64
            // frames (8 frames, 40 px up with the strip); the "R" page marker
            // right of the portraits blinks with a centre at x 100..103 and
            // went with the label box to the right edge. Both stay with their
            // own group. MOTHER3_WS_SHOP_WIDE_OBJ=0: off.
            static const bool wide_obj_on = [] { const char* e = std::getenv("MOTHER3_WS_SHOP_WIDE_OBJ"); return !(e && *e == '0'); }();
            if (wide_obj_on && kind_ == HudKind::Shop && split == 1 && cy < kShopStripRows) {
                // (the feather: centre x 112..159, right of the portraits (x <
                // 100) and left of the label's text (x >= 160), at most 12 rows
                // above the strip's end)
                if (cx >= kShopPartyEnd + 12 && cx < 160 && cy >= kShopStripRows - 12) cy = kShopStripRows;
                else if (cx >= kShopPartyEnd && cx < kShopPartyEnd + 12) cx = kShopPartyEnd - 1;
            }
            for (int r = 0; r < f.region_count; ++r) {
                const auto& g = f.regions[r];
                if (cx >= g.x0 && cx < g.x1 && cy >= g.y0 && cy < g.y1) {
                    f.obj_region[i] = std::uint8_t(r + 1);
                    break;
                }
            }
        }
    }
    // A transition window clips the UI (detect): lay out what is shown.
    if (window_clip_ && full_render != 2) f.flags |= gba::kWsHudWindowClip;
    f.tag = encode_tag(kind, split, h) | (kind == HudKind::Dialogue && box ? kTagDialogueBox : 0u) |
            (std::uint32_t(fill_k & (kFillColumnSteps - 1)) << kTagFillShift);
    *out = f;
    return 1;
}

bool HudView::menu_tile(int bg, std::uint16_t* entry) const {
    if (kind_ != HudKind::FullMenu || bg != 3 || !entry) return false;
    *entry = e3_;
    return true;
}

} // namespace mother3
