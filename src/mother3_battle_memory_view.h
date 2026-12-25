// mother3_battle_memory_view.h -- widescreen layout of the Battle Memory
// ("Diário de Batalhas") screen (host presentation only; guest memory is
// only read).
//
// The native screen (menu 7, gEngineMode 9): BG2 the boxes and the label box,
// BG1 the enemy list, OBJ the START / LUTAR! button, TIME, the label text, the
// enemy sprite, its description, the feather cursor and the scroll arrows, on
// a black backdrop. The user's design (round 15, sketch: 1920x1080 = 5x of
// 384x216): a black bar across the output top with the START button group at
// the left edge and the label at the right edge; a brown block (the menus'
// background colour) down the left side with a 1-px black line at its right
// edge, the list box on it at the left; the enemy box at the right edge; and
// behind everything the hovered enemy's own battle background, animated as in
// its battle (mother3_bbg_render.h). HudView lays the HUD out with the
// rectangles below (HudKind::BattleMemory); this view paints the backdrop
// (gba::g_ws_hud_backdrop_provider).
#pragma once

#include "mother3_battle_view.h"
#include "mother3_bbg_render.h"
#include "mother3_extended_view.h"

#include <cstddef>
#include <cstdint>

namespace mother3 {

// Native rectangles of the screen's parts and where the layout puts them for
// a width x height output (offset = output - native).
struct BattleMemoryLayout {
    int bar_h = 24;        // black bar, output rows [0, bar_h)
    int block_w = 100;     // brown block, output columns [0, block_w), rows [bar_h, H); black line at block_w
    int start_dx = 0, start_dy = 0;   // native [0, 140) x [0, 24): START / LUTAR! and TIME
    int label_dx = 0, label_dy = 0;   // native [140, 240) x [0, 24): the label box
    int list_dx = 0, list_dy = 0;     // native [0, 112) x [24, 160): the list box, cursor, arrows
    int info_dx = 0, info_dy = 0;     // native [112, 240) x [24, 160): the enemy box
};
constexpr int kBattleMemoryStripRows = 24, kBattleMemoryStartEnd = 140, kBattleMemorySplit = 112;
BattleMemoryLayout battle_memory_layout(int width, int height);

// The Battle Memory screen is on (menu 7 in the pause-menu engine, its
// display signature: mode 0, BG1 + BG2 + OBJ, no window, no blend).
bool battle_memory_screen(const ViewMemory& m);
// The screen with the battle transition START (LUTAR!) starts: rotating
// squares drawn on BG0 over everything (alpha-blended) until the screen is
// blue, then a fade to black. The layout draws BG0 over the whole output
// (gba::WsHudFrame::overlay_bg) instead of inside the native picture only.
bool battle_memory_transition(const ViewMemory& m);

// The guest CPU speed-up while the Battle Memory menu is open (gba
// g_runtime_overclock; 1 = hardware speed): on hardware moving the cursor
// costs 3 dropped frames (the enemy sprite and description are rebuilt) and a
// list scroll more (every name is redrawn glyph by glyph while the screen
// shows the half-drawn list). MOTHER3_BM_OVERCLOCK=n overrides it (0/1: off).
std::uint32_t battle_memory_overclock(const ViewMemory& m);

// (round 21; the user)
// The same speed-up for every pause menu (gEngineMode 9, menus 0-15: goods,
// equip, PSI, status, skills, memos, Battle Memory, shops, item guy; not the
// save list, naming or try-again screens) and for the battle's command menus
// (the command strip on screen: item / PSI / skill lists). Only the CPU cost
// per instruction changes: VBlank-paced animations keep their length; frames
// the menus dropped are no longer dropped. MOTHER3_MENU_OVERCLOCK=n (pause
// menus other than the Battle Memory), MOTHER3_BATTLE_MENU_OVERCLOCK=n (battle
// command menus); 0/1: off.
std::uint32_t menu_overclock(const ViewMemory& m);

class BattleMemoryView {
public:
    // Frame start: `on` = HudView laid this frame out as the Battle Memory.
    // Follows the hovered enemy (its battle background starts from its first
    // frame when the cursor reaches it) and advances the animation one frame.
    void prepare(const ViewMemory& m, bool on);
    // gba::g_ws_hud_backdrop_provider body.
    void paint(std::uint8_t* rgb, std::size_t stride, int width, int height, int left, int top) const;
    // gba::g_ws_hud_overlay_provider body: the transition's squares at
    // native-relative (x, y) outside the native picture, continued on the
    // effect's lattice (EncounterOverlay::prepare_menu); -1 when unknown.
    int overlay_pixel(int x, int y, std::uint16_t* color) const;
    const EncounterOverlay& encounter() const { return encounter_; }
    bool active() const { return active_; }
    int monster() const { return monster_; }
    int bbg() const { return renderer_.bbg(); }
    void reset();

private:
    bbg::Renderer renderer_;
    EncounterOverlay encounter_;
    ViewMemory mem_{};   // live guest memory pointers (read at the latch)
    bool active_ = false;
    int monster_ = -1;
    int last_ram_monster_ = -1;   // the cursor's monster in RAM at the previous frame start
    // The transition's fade to black scales every palette colour by
    // level/31 (level 31, 30, 27, ... 6; measured); the backdrop follows.
    // ref_pal_: the BG palette on the last frame before the transition.
    std::uint16_t ref_pal_[256] = {};
    bool have_ref_ = false;
    int fade_level_ = 31;
};

}  // namespace mother3
