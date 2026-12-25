#pragma once

// MOTHER 3 widescreen / zoom-out: HUD layout (host presentation only).
//
// The field UI (dropdown strip, dialogue window, SELECT party box, Sleep
// confirm) and the full-screen menus are part of the native 240x160 picture.
// With a wide or tall output, and with the camera clamp moving the native
// picture off centre, that UI is laid out against the OUTPUT edges instead:
// the expanded PPU marks the HUD pixels while it composes the native frame
// (BG layers in bg_mask, OAM entries in obj_hud), keeps the world under them,
// and moves them by the rectangles this view publishes through
// gba::g_ws_hud_provider (see gbarecomp gba_ppu.h WsHudFrame). Anchors depend
// only on the output size and the engine's default split, never on where the
// native picture sits, so the layout is independent of the camera clamp and
// of zoom. Only what the native frame shows is moved; nothing is invented.
//
// Detection is per frame from IO/VRAM signatures (gGame.mode is wrong on the
// closing frames of both the dropdown and the dialogue) and fails closed:
// HudKind::None keeps today's look. Guest memory is only read.
// Layout rules, measurements and evidence: docs/WIDESCREEN_MOTHER3.md (HUD).

#include "mother3_extended_view.h"
#include "gba_ppu.h"

#include <array>
#include <cstdint>

namespace mother3 {

class ObjectView;

// Scroller (round 24): the game's upward-scrolling text (gGame.mode 3: Hinawa's
// letter, the chapter endings' crawl, the chapter openings) - see
// mother3_scroll_view.cpp.
// Meter (round 36): the underwater breath meter alone (OBJ, free play with BG0
// off), at the output's bottom-left corner.
enum class HudKind { None, Dropdown, Center, Dialogue, BottomBox, FullMenu, BattleMemory, Shop, Scroller, Meter };
// The text layer's place on the output while HudKind::Scroller: native row 159
// at the inner edge of a bottom bar of scroller_bar(H) rows.
inline int scroller_bar(int H) { const int b = (H - 160) / 2; return b < 0 ? 0 : b > 16 ? 16 : b; }
inline int scroller_dy(int H) { const int d = H - scroller_bar(H) - 160; return d < 0 ? 0 : d; }
const char* hud_kind_name(HudKind kind);
// BG0 (SB12, charblock 2) holds the dialogue window's map (HudView case (b),
// mother3_hud_view.cpp dialogue_map): with the dialogue handler installed the
// native frame then splits at line 80 even when the frame start catches the
// split unarmed or armed at another line (compare 180 at line 0 after a long
// frame). init: the window's (re)initialisation map. Shared with ObjectView's
// BG0 cover so both read the same native split.
bool hud_dialogue_window_map(const ViewMemory& m, bool* init);
// OAM entry k is the pause dropdown's money ("PD" sign or a digit: normal OBJ,
// palette < 12, priority 0, wholly inside the strip rows [-24, 24) between x 88
// and 168) while the dropdown's map is in BG0 (strip down, sliding, or just
// slid out). HudView lays these out as HUD; the object view never takes them
// for an actor's effect sprite (round 25, slot 9).
bool hud_dropdown_money_obj(const ViewMemory& m, int k);
// A fill's sample column candidate k (Stats::fill_k): default column + 0,
// +1, -1, +2, -2, ...
inline int hud_fill_column_offset(int k) { return (k & 1) ? (k + 1) / 2 : -(k / 2); }

// Decision D1 (default): the strip's icon group and label box keep the
// native strip's own distance to the output edge (label box right edge at
// W-3). The user's sketches draw the box ~12 px further in.
constexpr int kStripInsetLeft = 0;
constexpr int kStripInsetRight = 0;

class HudView {
public:
    // Frame-start hook (after ObjectView::prepare). field_ok: the field view
    // or the any-mode probe verified this frame (gates HudKind::Center only).
    // after_load: the restored state of a save-state load (not a frame start:
    // per-line registers hold whatever band the save interrupted).
    HudKind prepare(const ViewMemory& m, const ObjectView& objects, bool field_ok,
                    bool after_load = false);
    // gba::g_ws_hud_provider body: the layout of this composition. HUD
    // anchors use the output size and the default split only (never
    // o.left/o.top); only the full-menu background fills, which continue the
    // native picture's own rows, use its actual top.
    // full_render 0/1: the frame prepared at the last frame start; 2: the
    // engine's kept capture of the frame on screen, whose parameters come
    // back in out->tag (re-layout for a new geometry).
    int fill(const gba::WsComposeOrigin& o, int full_render, gba::WsHudFrame* out) const;
    // FullMenu: the menu background entry (BG3, solid tile) for every BG3
    // sample outside the native picture.
    bool menu_tile(int bg, std::uint16_t* entry) const;
    void reset();
    HudKind kind() const { return kind_; }
    // Why the frame is None (first failed signature test), or the kind's tag.
    const char* reason() const { return reason_; }
    struct Stats {
        int ui_objs = 0;   // OAM entries classified HUD
        int vetoed = 0;    // palette >= 12 but bound to an actor/shadow/gift box
        int unlisted = 0;  // HUD entries outside the diagnostic tile allow-list
        int h = 0;         // dialogue bar height (rows)
        int split = 0;     // dialogue raster split line
        int gate = 0;      // diagnostic (field frames): 1 VCount split armed at frame start, 2 dialogue handler
        int box = 0;       // dialogue: 1 = box group laid out, 0 = bars only (letterbox)
        int fill_k = 0;    // fill sample column candidate (0 = default column; >0 a sprite covered it)
    };
    const Stats& stats() const { return stats_; }
    // Dialogue: the box group (box, name tag, glyphs, arrow, choice cursor) is
    // laid out on top of the bottom bar. False while the window is only the
    // cutscene letterbox (the same BG0 window with an empty text canvas).
    bool dialogue_box() const { return box_; }
    // (round 27b) native row from which the world below is the guest's repeat
    // past its map's end (room 208's pan, FieldView::tower_end_native_row);
    // -1 none. Natively the letterbox's bottom bar covers those rows; with
    // the bar at the output bottom they are painted in the bar's colour.
    void set_world_end_row(int native_row) { world_end_row_ = native_row; }
    // (round 41) The frame's OAM changed after the layout was prepared (the
    // game's VBlank work overran into the first visible lines, see
    // late_oam_provider in mother3_view_glue.cpp): the UI sprites are found
    // again in the new entries (`objects` rebound to them), the layout stays.
    void late_oam(const ViewMemory& m, const ObjectView& objects);
    // Diagnostic (MOTHER3_HUD_BOX_TRACE): what of the message is in `m` now:
    // bit 0 name tag, bit 1 other text sprites, bit 2 canvas text.
    unsigned text_parts(const ViewMemory& m) const;

private:
    int world_end_row_ = -1;
    HudKind detect(const ViewMemory& m, bool field_ok, bool after_load);
    bool dialogue_text(const ViewMemory& m) const;
    bool dialogue_still_up(const ViewMemory& m) const;
    void update_dialogue_box(const ViewMemory& m);
    void classify_objs(const ViewMemory& m, const ObjectView& objects);
    struct ShownObj { int x0 = 0, y0 = 0, x1 = 0, y1 = 0; };
    std::array<ShownObj, 128> shown_box_{};   // classify_objs: every displayed entry's box
    std::array<std::uint8_t, 128> shown_{};
    HudKind kind_ = HudKind::None;
    const char* reason_ = "init";
    int h_ = 0, split_ = 80;
    // (round 29) shop: last frame's wide-list menu (-1 none), the description box empty
    int shop_wide_prev_ = -1;
    bool shop_desc_empty_ = false;
    // Dropdown: the strip's map is up but scrolled out of the picture (detect).
    bool strip_hidden_ = false;
    // Dialogue with the PT-BR split handler: BG0VOFS of native rows [0,80),
    // [80,127), [127,143), [143,160) (gba::WsHudLineIo for full renders).
    bool bands_ = false;
    std::uint16_t band_vofs_[4] = {};
    std::uint16_t e3_ = 0;
    std::array<std::uint8_t, 128> obj_hud_{};
    // Native centre of each HUD OAM entry's bounding box (frame start): the
    // whole sprite goes to the region that contains it
    // (gba::WsHudFrame::obj_region), so a sprite across a region boundary
    // (the Goods cursor and the portrait's "OK" plate at the strip/panel
    // line) is never cut in two.
    std::array<std::int16_t, 128> obj_cx_{}, obj_cy_{};
    Stats stats_{};
    // Dialogue window session (host state, reset when the window is gone or on
    // a state load): whether the box is laid out, and open-window frames
    // without text since the last text or the end of the opening.
    bool box_ = true;
    bool session_ = false;
    int idle_ = 0;
    // Consecutive frames the dialogue layout was held through a failed
    // signature (prepare()).
    int hold_ = 0;
    // The fills' sample column of this frame: candidate k of default + 0, +1,
    // -1, +2, ... (mother3_hud_view.cpp choose_fill_column; kept in the
    // capture's tag for a re-layout).
    int fill_k_ = 0;
    // This frame's UI is clipped by a scene transition's window (detect):
    // laid out with gba::kWsHudWindowClip.
    bool window_clip_ = false;
    // Battle Memory: its display registers (DISPCNT, BG1CNT, BG2CNT) on its
    // last detected frame and the frames held since (closing; detect).
    std::array<unsigned, 3> bm_regs_{};
    int bm_hold_ = 0;
    bool bm_overlay_ = false;   // battle_memory_transition: BG0 is the layout's effect layer
    static constexpr int kBattleMemoryHoldFrames = 6;
};

} // namespace mother3
