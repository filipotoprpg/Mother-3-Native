#pragma once

#include <cstdlib>
#include <vector>

// MOTHER 3 widescreen / zoom-out: battle screen and the field encounter
// transition (host presentation only; guest memory is only read).
//
// Battle (gEngineMode 8). The battle background (BBG: 0, 1 or 2 layers, BG2
// over BG3, alpha blend) is shown by WIN0 on its window rows (23..140, 20..140
// or 0..160) with a per-scanline scroll table that an HBlank DMA0 feeds into
// BG2HOFS..BG3VOFS. The rows outside the window are black natively (WINOUT
// hides BG2/BG3). BattleView continues the background over the whole output
// width (the 256-px hardware ring: the battle maps are tiled patterns) and
// over a taller band of rows: the game's own table generator (one formula for
// every layer of every BBG, evaluated exactly from the layer objects and the
// live table at any row), and lays the battle HUD out against the output edges
// like the user's sketches: command strip across the top (icons left, label
// box right), message box / item, PSI and target lists at the top centre, the
// party HP/PP boxes at the bottom centre over the bottom band, with their
// members' own sprites (name, digits, status bubble, raised sprite: the OAM
// order the game emits them in). Enemies and effects (OBJ and BG0/BG1 effect
// layers) stay centred: HUD sprites are told from enemies by OBJ priority
// (HUD 0/1, enemies 2), an OBJ effect (sprites of one palette within 16 px; a
// damage digit only with its own row) goes with a box only when it lies on it
// as a whole, and glides over to its offset when it changes sides (a falling
// number early enough to be there before it reaches the member's sprites),
// an effect layer continues into
// the margins only as a full-screen fill or as straight bands across the
// whole picture, and a party box an effect layer or a world effect sprite
// covers is drawn whole where it moves (gba::WsHudFrame::uncover_bg). From the battle's
// first frame to its last the layout never drops to the pillarbox: frames
// without a scroll table (the battle's closing frames) continue the window
// with the scroll registers, frames without any BG (its opening frames) show
// the backdrop over the whole output.
//
// Encounter (field, gGame.mode 8/9 with transition type 5; story / boss
// battles: type 6, gGame.mode unchanged): the greyscale and the fade to black
// are palette effects, so open field margins follow them; the coloured
// overlay (BG0, alpha 12/7) is a ROM map animation that EncounterOverlay
// continues into the margins along its own 4-tile lattice.
//
// Death screen (gEngineMode 8 after a lost battle, "Tentar novamente?"):
// GameOverView continues its picture from the native edges (see below).
//
// Layout rules, measurements and evidence: docs/WIDESCREEN_MOTHER3.md
// ("Battle screen", "Battle entry", "Death screen").

#include "mother3_extended_view.h"
#include "gba_ppu.h"

#include <array>
#include <cstdint>

namespace mother3 {

// A battle-entry transition on the field: gEngineMode 0..7 and transition
// type 5 (gGame+0x595C, a field encounter) with gGame.mode 8 (greyscale) or 9
// (overlay), or type 6 (a scripted story / boss battle) while the transition
// runner's flags gGame+0x67C4 bits 6-7 are set. Always false while the battle
// widescreen is switched off (MOTHER3_WS_BATTLE=0).
bool field_encounter(const ViewMemory& m);
void set_battle_widescreen(bool on);

// Battle descriptions on by default (src/mother3_battle_hooks.cpp): with the
// widescreen battle layout the item / PSI / skill lists keep the game's own
// "description shown" state on while an entry is highlighted (SELECT then
// does nothing) and BattleView lays the description box out above the party
// HP boxes, without the "SELECT" sprite. The frame-start hook sets auto for
// the frame (view taller than 160, battle layout on, MOTHER3_WS_BATTLE_DESC
// not 0); the seams answer only then. note_battle_description_seam(): a seam
// answered (this build has them: [[mod_function_hook]]); the "SELECT" sprite is
// left out only after that.
void set_battle_descriptions_auto(bool on);
bool battle_descriptions_auto();
void note_battle_description_seam();
bool battle_description_seams_live();
void enable_battle_description_seams();   // mother3_battle_hooks.cpp
// A list menu's redraw asked its description getter (any build, any view
// size; host state only): the menu object, its vtable and the offset of its
// u32 state (5: closed). BattleView's list hold (see BattleView::holding).
void note_battle_list_redraw(std::uint32_t obj, std::uint32_t vtable, std::uint32_t state_off);
struct BattleListNote { unsigned count = 0; std::uint32_t obj = 0, vtable = 0, state_off = 0; };
BattleListNote battle_list_note();

class BattleView {
public:
    // Frame-start hook (and the rebuild after a state load). width/height:
    // output; def_left/def_top: the engine's default split (battles use it).
    bool prepare(const ViewMemory& m, int width, int height, int def_left, int def_top, bool after_load,
                 unsigned long long frame = 0);
    void reset();
    bool active() const { return active_; }
    const char* reason() const { return reason_; }
    // gba::g_ws_line_override_provider body (y native-relative).
    int line(int y, int full_render, gba::WsLineOverride* out);
    // gba::g_ws_tilemap_provider body for BG samples outside the native picture.
    int tile(int bg, int x, int y, std::uint16_t* entry) const;
    // gba::g_ws_hud_provider body.
    int hud(const gba::WsComposeOrigin& o, int full_render, gba::WsHudFrame* out) const;
    // gba::g_ws_hud_hold_provider body (the frame being latched): 1 = show the
    // kept HUD of the frame on screen again (the list hold, see
    // mother3_battle_view.cpp "List hold").
    int latch_hold(bool can_hold);
    // gba::g_ws_obj_attr_x_provider: an OAM entry left out of the picture this
    // frame (the description box's "SELECT" sprite while descriptions are
    // automatic).
    bool suppressed(int oam_index) const {
        return active_ && oam_index >= 0 && oam_index < 128 && obj_hidden_[std::size_t(oam_index)];
    }
    // (round 39) this frame's HUD classification of an OAM entry (obj_hud_)
    bool hud_obj(int oam_index) const {
        return active_ && oam_index >= 0 && oam_index < 128 && obj_hud_[std::size_t(oam_index)];
    }

    enum class Mode : std::uint8_t { Empty, Strip, Box, Unknown };
    // What the frame shows: Table = the background with its scroll table (the
    // battle proper); Static = the battle display without the table (the
    // battle's closing frames: the owner is gone, every line keeps the scroll
    // registers); Blank = no BG layer on (the battle's opening frames, forced
    // blank): the backdrop everywhere.
    enum class Scene : std::uint8_t { Off, Table, Static, Blank };
    static const char* mode_name(Mode mode);
    static const char* scene_name(Scene scene);
    struct Stats {
        Scene scene = Scene::Off;
        Mode mode = Mode::Empty;
        int box_rows = 0;          // Box: BG1 rows of the box
        int desc = 0;              // 1: the description box (BG1 rows 16-19) is up, laid out above the HP boxes
        int desc_hidden = 0;       // OAM entries left out (the "SELECT" sprite)
        int held = 0;              // 1: the top band matched no layout, the last one is kept
        int hold = 0;              // list hold: n-th frame in a row showing the last unchanged HUD (0: live)
        int top_objs = 0, bottom_objs = 0, hp_boxes = 0;
        int glide_objs = 0;        // OBJ gliding between the world and the bottom group
        int win_y0 = 0, win_y1 = 0;  // WIN0V (native rows)
        int band_y0 = 0, band_y1 = 0;  // band (native-relative rows)
        int start = 0, end = 0;    // the generator's rows (owner+0x34 / +0x36)
        int bbg = -1;              // owner+0x2C
        int layers = 0;            // bit s: layer slot s (0 = BG2, 1 = BG3) present
        unsigned hud_bg = 3;       // BG0/BG1 laid out as HUD this frame
        unsigned effect_bg = 0;    // BG0/BG1 holding a world effect (not laid out)
        unsigned effect_rows = 0;  // rows of BG1 below its box (an effect placed with the world)
        unsigned effect_fill = 0;  // bit bg: that effect layer continues as a fill (see classify_hud)
        int effect_bands = 0;      // map rows + columns of the effect layers continued as straight bands
        // Generator evaluation (cumulative): caught running (accumulators not
        // stepped yet), held (table half-written: the last generation kept),
        // failed (nothing to hold: the row is left as the hardware shows it).
        int eval_running = 0, eval_held = 0, eval_failures = 0;
        int table_changes = 0;     // debug: rows composed after the table changed mid-frame
    };
    const Stats& stats() const { return stats_; }
    // MOTHER3_WS_BATTLE_VERIFY=1 (Table frames, counts cumulative since the
    // last state load, per layer): at every frame start the generator,
    // evaluated from the window's first rows, is compared with every row the
    // game wrote (rows_ok / rows_bad; unevaluable = no generation fits: the
    // table caught half-written), and on the scanline frames the seams: the
    // generated row just above the window's first delivered row predicts it,
    // the generated row just below its last one repeats it (top / bottom ok /
    // break); generated = rows composed with the generator.
    struct Verify {
        long long frames = 0, rows_ok = 0, rows_bad = 0, unevaluable = 0, generated = 0;
        long long top_ok = 0, top_break = 0, bottom_ok = 0, bottom_break = 0;
        long long torn = 0;        // layer-frames whose table was in flux at the frame start (not checked)
        // Full windows: rows 0..22 / 140..158 the game wrote vs the extension
        // of rows 24..40 (what a 23..140 window's band would show).
        long long outer_ok = 0, outer_bad = 0;
    };
    const Verify& verify() const { return verify_; }
    bool verifying() const { return verify_on_; }

private:
    // A background layer (bg_engine.md 3): layer object, its u16 wave tables
    // Th/Tv (EWRAM), the descriptor's row multipliers and phase steps.
    struct Slot {
        bool present = false;
        std::uint32_t obj = 0, th = 0, tv = 0;
        unsigned fh = 0, fv = 0;
        std::uint16_t spd_h = 0, spd_v = 0;
    };
    // One generation of a layer's table: phases and offsets (u16), the
    // parity row (start). row(k) is defined for every integer k.
    struct Gen {
        bool ok = false;
        bool running = false;          // evaluated with the accumulators not stepped yet
        int pa = 0, pv = 0, start = 0;
        std::uint16_t x = 0, y = 0;
    };
    Gen gen_at(int slot, int anchor, int steps, int start) const;
    bool eval(int slot, int side, Gen* g, bool count = true);
    bool generation(int slot, int side, Gen* g);
    int side_of(int k) const;
    void verify_table();
    void verify_row(int y, bool hardware);
    void gen_row(int slot, const Gen& g, int k, std::uint16_t* h, std::uint16_t* v) const;
    std::uint16_t direct(int slot, const Gen& g, int k, int axis) const;
    std::uint16_t table(int k, int col) const;
    bool game_row(int k) const;
    bool in_band(int y) const { return y >= band_y0_ && y < band_y1_; }
    int map_edge(int e) const;
    void classify_hud(const ViewMemory& m, unsigned dc);
    // List hold (see mother3_battle_view.cpp "List hold").
    std::uint64_t hud_signature(const ViewMemory& m, unsigned dc) const;
    bool list_open(const ViewMemory& m) const;

    ViewMemory m_{};
    bool active_ = false;
    const char* reason_ = "init";
    Scene scene_ = Scene::Off;
    // Battle session of one gEngineMode 8 stretch: Intro until the first table
    // frame (Blank frames allowed), Battle after it (Static frames allowed),
    // Ended once the death screen shows (nothing until the engine mode leaves 8).
    enum class Phase : std::uint8_t { None, Intro, Battle, Ended };
    Phase phase_ = Phase::None;
    int width_ = 240, height_ = 160, def_left_ = 0, def_top_ = 0;
    std::uint32_t owner_ = 0;          // the BBG owner (vtable 0x09F80168)
    int bbg_ = -1;
    Slot slots_[2];
    Gen held_[2][2];                   // the last good generation of each slot / edge (this owner)
    unsigned winin_ = 0x3F;
    int nom_top_ = 23, nom_bottom_ = 140;  // the BBG's window (owner+0x34 / +0x36)
    int win_y0_ = 0, win_y1_ = 0;      // WIN0V of the frame
    int band_y0_ = 0, band_y1_ = 0;    // native-relative rows of the continued band
    int ty_ = 0, by_ = 0;              // band edge offsets (output = native + ty / + by)
    int hb_ = 0;                       // the party boxes' offset: the screen bottom they are cut at maps to 160 + hb
    unsigned long long frame_ = 0;
    // Row the engine is composing (line() then tile() for that row).
    int row_y_ = 1 << 20;
    bool row_band_ = false;
    // HUD
    Mode mode_ = Mode::Empty;
    Mode held_mode_ = Mode::Unknown;   // last recognised layout (Unknown frames keep it)
    int held_box_rows_ = 0;
    int top_end_ = 0;
    bool desc_ = false;                // the description box (classify_hud)
    unsigned trace_rows_[2] = {0, 0};  // MOTHER3_WS_BATTLE_TRACE: BG0/BG1 map rows with content
    // List hold: the HUD's BG0/BG1 signature at the last frame start, the
    // list redraws seen, holding this frame, frames held in a row, the last
    // unchanged frame showed an open list.
    std::uint64_t hud_sig_ = 0;
    bool hud_sig_valid_ = false;
    unsigned list_redraws_ = 0;
    bool holding_ = false;
    int hold_frames_ = 0;
    bool stable_list_ = false;
    std::array<std::uint8_t, 128> obj_hidden_{};   // suppressed()
    unsigned hud_bg_ = 3;              // BG0/BG1 that are HUD this frame
    // BG0/BG1 effect layers (world, unscrolled 256x256 4bpp): the map entry
    // each native edge cell continues with beyond the picture (a full-screen
    // fill, or a straight band across the whole picture such as a beam; see
    // classify_hud), kNoTile where it ends at the native edge; eff_edges_
    // bit bg: this frame's tables are valid.
    static constexpr std::uint16_t kNoTile = 0xFFFF;
    unsigned eff_edges_ = 0;
    std::uint16_t eff_left_[2][20] = {}, eff_right_[2][20] = {};
    std::uint16_t eff_top_[2][30] = {}, eff_bottom_[2][30] = {};
    std::uint16_t eff_corner_[2][4] = {};  // top-left, top-right, bottom-left, bottom-right
    // A lattice at the left / right edge repeating every eff_pl_ / eff_pr_
    // columns: that margin repeats the edge block (0 = none).
    int eff_pl_[2] = {}, eff_pr_[2] = {};
    int eff_hold_p_[2] = {};
    std::uint8_t eff_rl_[2][20] = {}, eff_rr_[2][20] = {};
    // per row and side (0 left, 1 right): a tile-number progression at the edge
    struct Prog { std::uint16_t e0 = 0; std::int8_t s = 0; std::uint8_t L = 0; std::uint16_t lo = 0; std::uint8_t tog = 0; };
    std::int8_t eff_diag_[2][2][2] = {};
    std::uint16_t eff_marg_[2][2][20][9] = {};   // per row: the 9 margin cells out from each edge
    std::uint8_t eff_mok_[2][2][20] = {};   // per side: the picture's diagonal invariance (dr, dc), 0 = none
    Prog eff_prog_[2][2][20] = {};
      // per row: the repeating edge block width (0 = none)   // the width found, held while the layer has ink
    static bool period_on() {
        static const bool on = [] { const char* v = std::getenv("MOTHER3_WS_EFFECT_PERIOD"); return !v || v[0] != '0'; }();
        return on;
    }
    std::uint16_t eff_map_[2][20][30] = {};
    // Line effects traced pixel by pixel into the margins (round 40): host
    // tiles per BG / side / row / margin cell, entry = palette | bank tile
    // (kNoTile = nothing). See synth_lines().
    void synth_lines(const ViewMemory& m, int bg, unsigned cnt, const std::uint16_t (*ent)[30]);
    static bool lines_on();
    static bool edges_on();
    void synth_period(const ViewMemory& m, int bg, unsigned cnt, const std::uint16_t (*ent)[30]);
    // The Masked Man's bolt (round 44): two crossed bundles of stripes, drawn
    // over the whole output from the rule its 38 pictures follow (crossed_match).
    bool crossed_match(const ViewMemory& m, int bg, unsigned cnt, const std::uint16_t (*ent)[30]);
    void crossed_tail();
    void crossed_profile();
    struct Crossed {
        bool on = false;             // margins drawn this frame
        int pic = -1;                // 0..16 opening, 17..37 closing, -1 none
        int whirl = -1;              // the whirlpool's turn (0..3), -1: the bolt
        int step = 0;                // closing: where the stripes start (px from the cross)
        std::uint16_t color = 0;
        std::uint8_t priority = 1;
        std::uint64_t hash = 0;
        unsigned long long born = 0, seen = 0;   // frames: this picture's first, last
    } crossed_;
    std::array<std::array<std::uint8_t, 2048>, 4> crossed_ink_{};   // by distance: both bundles, same / opposite signs
    std::vector<gba::WsMarginObjPixel> crossed_row_;
    // PK Love (round 42): the half-turned X, the hexagons' corners, the eye that
    // opens, the picture kept for it
    static bool love_turned(const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], std::uint16_t (*out)[160][72]);
    static bool love_tips(const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], std::uint16_t (*out)[160][72]);
    bool love_outward(int bg, const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], std::uint16_t (*out)[160][72]);
    void love_keep(int bg, const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], const std::uint16_t (*margins)[160][72], bool shown);
    std::array<std::array<std::uint16_t, 384>, 160> love_pic_{};
    bool love_kept_ = false;
    int love_bg_ = -1;
    unsigned long long love_frame_ = 0;
    std::vector<std::uint8_t> pt_bank_ = std::vector<std::uint8_t>(2 * 2 * 20 * 9 * 32);
    std::uint16_t pt_ent_[2][2][20][9] = {};
    bool pt_on_[2] = {};
    // Life Up / heal's wave of dots (dot_wave): a cell = 4x4 map entries, one
    // step = the stage at each distance from the centre (n of them known).
    void dot_wave(const ViewMemory& m, int bg, const std::uint16_t (*ent)[30]);
    void dot_wave_place(int bg, int tail);   // the margin cells, tail steps after the last native one
    int dot_wave_tail(const ViewMemory& m) const;   // -1: none
    std::uint32_t dot_wave_tiles(const ViewMemory& m) const;   // sum of the graphics the margins use
    using WaveCell = std::array<std::uint16_t, 16>;
    struct WaveStep { std::array<WaveCell, 9> at{}; int n = 0; };
    std::vector<WaveStep> wave_hist_;
    int wave_lag_ = 0, wave_anim_ = -1, wave_bg_ = -1, wave_tail_ = -1;
    unsigned long long wave_frame_ = 0;   // of the last step
    int wave_dt_ = 2;                     // frames between the last two steps
    std::uint32_t wave_sum_ = 0;
    bool wave_on_[2] = {};
    std::uint16_t wave_ent_[2][2][20][9] = {};   // side, row, margin cell out from the edge
    std::uint64_t pc_hash_[2] = {};          // synth_period's cache: last frame's edge bands
    unsigned long long pc_frame_[2] = {};
    bool pc_on_[2] = {};
    // whole effect shapes of the last frames (synth_period's twins)
    struct Shape { int w = 0, h = 0; std::vector<std::uint16_t> px; };
    std::vector<Shape> shape_lib_;
    int lib_anim_ = -1;
public:
    // One output row of the effect drawn outside the native picture (null: none).
    const gba::WsMarginObjPixel* effect_row(int y, int* left, int* width);
    const std::uint8_t* host_tiles(std::uint32_t* count) const {
        if (count) *count = (pt_on_[0] || pt_on_[1]) ? 2u * 2u * 20u * 9u : 0u;
        return (pt_on_[0] || pt_on_[1]) ? pt_bank_.data() : nullptr;
    }
private:
    unsigned eff_sig_ = 0;                 // debug log: the last continuation logged
    int eff_logs_ = 0;
    std::array<std::uint8_t, 128> obj_hud_{};
    // 1 top-left/box, 2 top-right, 3 bottom, 3 + k (k = 1 .. kGlideSteps - 1):
    // gliding between the world and the bottom group, k steps of the way down.
    std::array<std::uint8_t, 128> obj_group_{};
    static constexpr int kGlideSteps = 5;
    struct Track {
        bool valid = false;
        std::uint16_t key = 0;          // shape, size, priority, palette, affine
        std::int16_t x = 0, y = 0;
        std::uint8_t level = 0;         // 0 world .. kGlideSteps bottom group
    };
    std::array<Track, 128> track_{}, track_prev_{};
    unsigned long long track_frame_ = ~0ull;
    Stats stats_{};
    bool debug_ = false;
    std::uint32_t table_sum_ = 0;
    int table_sum_line_ = -1;
    // MOTHER3_WS_BATTLE_VERIFY
    bool verify_on_ = false;
    Verify verify_{};
    int first_hw_ = -1, last_hw_ = -1;          // the window's first / last delivered row this frame
    std::uint32_t top_pred_[2] = {}, bottom_seen_[2] = {};  // h | v << 16
    bool top_pred_ok_[2] = {}, bottom_seen_ok_[2] = {};
};

// The death screen ("Tentar novamente?  Sim  NÃ£o", gEngineMode 8 after a lost
// battle): black, a blue light beam from the top of the picture down onto the
// fallen character in a light circle, the question below (OBJ). Measured
// (docs/WIDESCREEN_MOTHER3.md, "Death screen"): DISPCNT 0x1E40 (BG1-3 + OBJ,
// no windows), BG1CNT 0x1D49 (empty), BG2CNT 0x1E42 (the beam's tint, first
// alpha target), BG3CNT 0x1F43 (black tile 0xA0 everywhere, the beam's
// columns 11-18 and the circle), scroll 0, MOSAIC 0, BLDCNT 0x1844, no HBlank
// DMA; the beam's tiles are vertically uniform from map row 0 down to row 10
// (BG3) / 13 (BG2), and the palette (cycling, fades) and BLDALPHA (the beam
// brightening after "Sim") do every effect.
//
// GameOverView continues every margin / extra-row pixel of BG1-3 with the
// map entry of the native edge pixel it is nearest to (clamp to the native
// picture's edge), and only after checking, from VRAM, that every such edge
// tile is uniform along the axis it is continued (vertically for the top and
// bottom rows, horizontally for the left and right columns, both at the
// corners). The compositor samples those tiles, the palette and the blend
// live, so every continued pixel is the native edge pixel's exact colour on
// every frame: the beam runs up to output row 0, the margins are the
// screen's own black tile. Fails closed (pillarbox, as before) on anything
// else. Read-only.
void set_gameover_widescreen(bool on);

class GameOverView {
public:
    // Frame-start hook (and the rebuild after a state load). battle_active:
    // BattleView took the frame.
    bool prepare(const ViewMemory& m, bool battle_active);
    void reset() { active_ = false; reason_ = "reset"; }
    bool active() const { return active_; }
    const char* reason() const { return reason_; }
    // gba::g_ws_tilemap_provider body: (x, y) native-relative, outside the
    // native picture.
    int tile(int bg, int x, int y, std::uint16_t* entry) const;
    struct Stats {
        int beam_x0 = -1, beam_x1 = -1;  // native columns where BG3's top edge differs from its corner
        int fail_bg = -1, fail_at = -1;  // the edge tile that failed (column or row)
    };
    const Stats& stats() const { return stats_; }

private:
    bool active_ = false;
    const char* reason_ = "init";
    // Map entries of the native edge pixels, per BG: top / bottom row by
    // column, left / right column by row.
    std::uint16_t top_[4][240] = {}, bottom_[4][240] = {};
    std::uint16_t left_[4][160] = {}, right_[4][160] = {};
    Stats stats_{};
};

// The coloured encounter overlay (gGame.mode 9 of a field encounter): BG0
// entries for the pixels outside the native picture.
class EncounterOverlay {
public:
    bool prepare(const ViewMemory& m);
    // The same squares when the Battle Memory's START (LUTAR!) starts a
    // battle (sub_08055E00: the pause-menu engine's own copy of the effect,
    // same archive and tables; BG0 map in screenblock 28, tiles at char block
    // 0 tile 0x380, palette 13; pattern gSomeBlend+0xC5B0).
    bool prepare_menu(const ViewMemory& m);
    void reset() { active_ = false; d_ = 0; }
    bool active() const { return active_; }
    const char* reason() const { return reason_; }
    // BG0 sample at native-relative (x, y) outside the native picture:
    // gba::kWsTilemapReplace with *entry, or kWsTilemapUnavailable.
    int tile(int x, int y, std::uint16_t* entry) const;
    int pattern() const { return p_; }
    int index() const { return vk_; }
    int shown() const { return shown_; }
    // At VBlank after a late commit: the map the game wrote during the frame
    // (true: the frame's map index advanced, its margins must be recomposed).
    bool refresh_shown(const ViewMemory& m);

private:
    int shown_map(const ViewMemory& m, int first, int count, std::uint32_t map_vram = 0x6000u) const;
    ViewMemory m_{};
    bool active_ = false;
    const char* reason_ = "init";
    int p_ = 0, first_ = 0, count_ = 0, vk_ = -1, shown_ = -1;
    int d_ = 0;                        // counter lag learnt while the maps play
    std::uint32_t archive_ = 0;        // ROM offset of the archive
};

} // namespace mother3
