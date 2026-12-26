// MOTHER 3 battle screen and encounter transition for widescreen / zoom-out.
// See mother3_battle_view.h and docs/WIDESCREEN_MOTHER3.md ("Battle screen",
// "Battle entry"). Host presentation only: reads EWRAM/IO/VRAM/OAM/ROM, writes
// nothing to the guest.

#include "mother3_battle_view.h"
#include "mother3_test_anim_hook.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <algorithm>
#include <cmath>
#include <string>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mother3 {
namespace {

// gEngineMode (battle 8), gGame.mode, the transition type and counter of the
// field encounter (cmd_init_battle -> sub_08026508: type 5).
constexpr std::uint32_t kEngineMode = 0x02004848;
constexpr std::uint32_t kGameMode = 0x02005C00;
constexpr std::uint32_t kTransitionType = 0x0200B55C;   // gGame+0x595C
constexpr std::uint32_t kTransitionCounter = 0x0200B562; // gGame+0x5962
constexpr std::uint32_t kTransitionFlags = 0x0200C3C4;   // gGame+0x67C4 (bits 6-7: a transition is running)

// Battle background (bg_engine.md of the battle2 research: RasSystem /
// EfcSystem, decomp names). BBG table 0x09D1EFC0 (243 x {u16 layer slot 0
// -> BG2, layer slot 1 -> BG3, EVA, EVB, window top, window bottom}), layer
// descriptors 0x90 bytes from 0x09D0BCA0. The owner object (vtable 0x09F80168
// at +0x1C; DMA0 SAD - 0x44) holds +0x2C the BBG index, +0x34 / +0x36 the
// window rows (start / end) and rows 0..160 of the scroll table at +0x3C + 8k
// = {BG2H, BG2V, BG3H, BG3V}: line k (1..159) shows row k (the HBlank DMA of
// line k-1 copies it), line 0 the VBlank-committed scroll. Layer objects
// (vtable 0x09F80238, children of the owner, one per non-zero layer id):
// +0x2C slot, +0x30 descriptor (+0x80 / +0x82 u8 row multipliers fh / fv,
// +0x84 / +0x86 phase steps), +0xA0 / +0xA2 phase accumulators (8.8), +0xAC /
// +0x2AC the u16 wave tables Th / Tv. One generator writes every layer of every
// BBG (sub_0806F380 -> sub_0806F42C / sub_0806F52C, once per frame): direct
// rows k = start, start+2, ... < min(160, end+1)
//   H = Th[u8((pa + k) * fh)] - X,  V = Tv[u8((pv + k) * fv)] - Y   (u16)
// with pa = s16(A0) >> 8, pv = s16(A2) >> 8 (then A0/A2 step by the
// descriptor's steps), X / Y the scroll accumulators plus the screen shake;
// the other rows start+1 ... < end are the u16 mean of their neighbours. A
// missing layer slot keeps its columns 0. The formula is defined for every
// integer row, so BattleView evaluates it beyond the window: phases from the
// accumulators minus one step, X / Y from one written row (the shake that
// went into the table is not in RAM any more), checked on two more rows.
constexpr std::uint32_t kOwnerVtable = 0x09F80168;
constexpr std::uint32_t kLayerVtable = 0x09F80238;
constexpr std::uint32_t kTableOffset = 0x44;   // DMA0 SAD = owner + 0x44 (row 1)
constexpr std::uint32_t kRow0 = 0x3C;          // row k at owner + 0x3C + 8k
constexpr std::uint32_t kDescBase = 0x09D0BCA0;
constexpr std::uint32_t kDescCount = 546;
// The layout's reference rows: the window of 232 of the 243 BBGs (WIN0V
// 23..140, the user's sketch); other windows (20..140, 0..160) are mapped
// through them (map_edge).
constexpr int kWindowTop = 23, kWindowBottom = 140;

// HUD (native): command icons 32x32 OBJ at y 0, x 0..64; label box BG1 map
// rows 0-2 cols 15-29; message / item / PSI boxes BG1 from row 0, col 0; the
// party HP/PP boxes 64x64 OBJ priority 1 at y 128 (names, rolling digits and
// the acting member's sprite around them).
constexpr int kStripSplit = 104;      // icons left of it, label box right of it
constexpr int kStripLabelCol = 15;    // BG1 label box from map col 15
constexpr int kTopEnd = 64;           // top HUD rows (BG0/BG1) at least down to here
constexpr int kMaxBoxRows = 10;       // a BG1 run from row 0 taller than this is no battle box
constexpr int kBottomStart = 96;      // the HP box group's region rows
constexpr int kHpBoxAbove = 24;       // an effect starting this far above an HP box goes with it
constexpr int kEffectGap = 16;        // sprites of one palette / priority this close are one effect
constexpr int kFallAbove = 32;        // a falling effect goes with a box from this far above it / its member
constexpr int kFallStep = 6;          // rows per frame a falling effect moves down at most
// Description box of the item / PSI / skill lists (SELECT natively; on by
// default with the widescreen layout: mother3_battle_hooks.cpp). GoodsMenu /
// PsiMenu draw it as a 240x32 window at (0,128): BG1 map rows 16-19 (its
// outline on native rows 130..159), the text on BG0 in those rows, the item's
// icon (OBJ 32x32 priority 0 at (10,132), GoodsMenu+0x51C) and the "SELECT"
// sprite (32x16 priority 0 at (201,122), menu+0x604) on its top edge.
// Natively the box covers the party HP boxes (BG1 priority 0 over OBJ 1).
constexpr int kDescRow = 16;
constexpr int kDescY0 = kDescRow * 8;
constexpr int kDescOutlineTop = 130, kDescOutlineBottom = 159;
constexpr int kSelectX = 201, kSelectY = 122;
constexpr std::uint8_t kGroupDesc = 8;   // obj_group_: with the description box (beyond the glide steps 4..7)

// Arithmetic shift right by 8 of a signed value (floor division).
int asr8(int v) { return v >= 0 ? v >> 8 : -((-v + 255) >> 8); }

// Encounter overlay (sub_08015A64 / sub_08007F64 / sub_0800800C): archive
// gUnknown_09B0CA54 (entry 0 palettes; tilesets; 30x20-byte maps), pattern
// table gUnknown_080C2A90 {tiles, palette, first map, count}, frames per map
// gUnknown_080C2A9C (30 bytes per pattern). gSomeBlend+0x121C0 pattern,
// BG0 map in screenblock 12, tiles at char block 2 tile 0x380.
constexpr std::uint32_t kArchive = 0x09B0CA54;
constexpr std::uint32_t kPatterns = 0x080C2A90;
constexpr std::uint32_t kDurations = 0x080C2A9C;
constexpr std::uint32_t kPattern = 0x020281E8;
constexpr int kMapW = 30, kMapH = 20;
constexpr int kStep[3] = {2, 3, 2};   // map steps per lattice step (4 tiles)

bool debug_enabled() {
    const char* e = std::getenv("MOTHER3_WS_BATTLE_DEBUG");
    return e && *e && *e != '0';
}
// MOTHER3_WS_BATTLE_TRACE=1: one line per battle frame (HUD layout).
bool trace_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MOTHER3_WS_BATTLE_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

struct ObjBox { int x0, y0, x1, y1, w, h, prio, pal; bool affine; };

bool obj_box(const ViewMemory& m, int i, ObjBox* b) {
    const std::uint8_t* e = m.oam + i * 8;
    const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
    if ((a0 & 0x300) == 0x200) return false;                 // hidden
    const unsigned shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
    if (shape == 3) return false;
    static constexpr std::uint8_t kWH[3][4][2] = {
        {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
        {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
        {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};
    int w = kWH[shape][size][0], h = kWH[shape][size][1];
    const bool affine = (a0 & 0x100) != 0;
    int bw = w, bh = h;
    if ((a0 & 0x300) == 0x300) { bw *= 2; bh *= 2; }
    int x = int(a1 & 0x1FF), y = int(a0 & 0xFF);
    if (x & 0x100) x -= 0x200;
    if (y >= 160) y -= 256;
    *b = ObjBox{x, y, x + bw, y + bh, w, h, int((a2 >> 10) & 3), int(a2 >> 12), affine};
    return true;
}

// Every pixel of the 4bpp tile of `entry` is transparent.
bool tile_empty(const ViewMemory& m, std::uint32_t chars, std::uint16_t entry) {
    const std::uint32_t off = chars + (entry & 0x3FFu) * 32u;
    if (off + 32 > 0x10000) return true;
    for (int i = 0; i < 32; ++i)
        if (m.vram[off + i]) return false;
    return true;
}

// The 4bpp tile of `entry` (char block of `cnt`), or null beyond BG VRAM.
const std::uint8_t* tile4(const ViewMemory& m, unsigned cnt, std::uint16_t entry) {
    const std::uint32_t off = ((cnt >> 2) & 3u) * 0x4000u + (entry & 0x3FFu) * 32u;
    return off + 32 <= 0x10000 ? m.vram + off : nullptr;
}
// Every pixel row of the tile is the same: continued up / down, any row
// shows what the edge row shows (flips included).
bool rows_equal(const std::uint8_t* t) {
    for (int r = 1; r < 8; ++r)
        if (std::memcmp(t, t + 4 * r, 4)) return false;
    return true;
}
// Every pixel of each row is the same: continued left / right.
bool columns_equal(const std::uint8_t* t) {
    for (int r = 0; r < 8; ++r) {
        const std::uint8_t* p = t + 4 * r;
        if ((p[0] & 15) != (p[0] >> 4) || p[1] != p[0] || p[2] != p[0] || p[3] != p[0]) return false;
    }
    return true;
}

bool g_battle_widescreen = true;
std::atomic<bool> g_desc_auto{false};
std::atomic<bool> g_desc_seams{false};

} // namespace

void set_battle_widescreen(bool on) { g_battle_widescreen = on; }

void set_battle_descriptions_auto(bool on) { g_desc_auto.store(on, std::memory_order_relaxed); }
bool battle_descriptions_auto() { return g_desc_auto.load(std::memory_order_relaxed); }
void note_battle_description_seam() { g_desc_seams.store(true, std::memory_order_relaxed); }
bool battle_description_seams_live() { return g_desc_seams.load(std::memory_order_relaxed); }
namespace {
BattleListNote g_list_note;   // emulation thread only (guest seams, frame-start hook)
}
void note_battle_list_redraw(std::uint32_t obj, std::uint32_t vtable, std::uint32_t state_off) {
    ++g_list_note.count;
    g_list_note.obj = obj;
    g_list_note.vtable = vtable;
    g_list_note.state_off = state_off;
}
BattleListNote battle_list_note() { return g_list_note; }

// The battle-entry transitions run on the field (gEngineMode 0..7) by the
// transition runner sub_08013EB8 (type at gGame+0x595C: init table
// 0x08D2D39C, per-frame step 0x08D2D494, end 0x08D2D58C; counter gGame+0x5962).
// Type 5, a field encounter (sub_0801480C / sub_08015A64): greyscale in
// gGame.mode 8 for 0x1E frames, then the coloured overlay in gGame.mode 9.
// Type 6, a scripted battle (story / boss: sub_080148D4 / sub_08015CEC): the
// same overlay (pattern 0) and greyscale from the first frame, gGame.mode
// unchanged (1); the runner's flags gGame+0x67C4 bits 6-7 are set from the
// init to the end (both types; no other transition shows the overlay).
bool field_encounter(const ViewMemory& m) {
    if (!g_battle_widescreen || m.u8(kEngineMode) > 7) return false;
    const unsigned type = m.u8(kTransitionType);
    if (type == 5) {
        const unsigned gm = m.u8(kGameMode);
        return gm == 8 || gm == 9;
    }
    return type == 6 && (m.u8(kTransitionFlags) & 0xC0u) == 0xC0u;
}

const char* BattleView::mode_name(Mode mode) {
    switch (mode) {
    case Mode::Empty: return "empty";
    case Mode::Strip: return "strip";
    case Mode::Box: return "box";
    case Mode::Unknown: return "unknown";
    }
    return "?";
}

const char* BattleView::scene_name(Scene scene) {
    switch (scene) {
    case Scene::Off: return "off";
    case Scene::Table: return "table";
    case Scene::Static: return "static";
    case Scene::Blank: return "blank";
    }
    return "?";
}

void BattleView::reset() {
    active_ = false;
    reason_ = "reset";
    scene_ = Scene::Off;
    phase_ = Phase::None;
    owner_ = 0;
    held_[0][0] = held_[0][1] = held_[1][0] = held_[1][1] = Gen{};
    row_y_ = 1 << 20;
}

bool BattleView::prepare(const ViewMemory& m, int width, int height, int def_left, int def_top, bool after_load,
                         unsigned long long frame) {
    frame_ = frame;
    debug_ = debug_enabled();
    {
        const char* e = std::getenv("MOTHER3_WS_BATTLE_VERIFY");
        verify_on_ = e && *e && *e != '0';
    }
    if (verify_on_) {
        // Summary of the Table frames since the last state load: every 10th
        // frame and when the scene leaves Table (cumulative counts).
        if (scene_ == Scene::Table) ++verify_.frames;
        if (scene_ == Scene::Table && (verify_.frames % 10 == 0 || after_load))
            std::fprintf(stderr, "[mother3:battle] verify frames=%lld rows_ok=%lld rows_bad=%lld unevaluable=%lld "
                         "generated=%lld top=%lld/%lld bottom=%lld/%lld held=%d failed=%d running=%d torn=%lld outer=%lld/%lld frame=%llu%s\n",
                         verify_.frames, verify_.rows_ok, verify_.rows_bad, verify_.unevaluable, verify_.generated,
                         verify_.top_ok, verify_.top_break, verify_.bottom_ok, verify_.bottom_break, stats_.eval_held,
                         stats_.eval_failures, stats_.eval_running, verify_.torn, verify_.outer_ok, verify_.outer_bad, frame, after_load ? " (before load)" : "");
        if (after_load) {
            verify_ = Verify{};
            stats_.eval_held = stats_.eval_failures = stats_.eval_running = 0;
        }
        top_pred_ok_[0] = top_pred_ok_[1] = bottom_seen_ok_[0] = bottom_seen_ok_[1] = false;
    }
    const bool was_active = active_;
    const Scene was_scene = scene_;
    active_ = false;
    scene_ = Scene::Off;
    stats_.scene = Scene::Off;
    row_y_ = 1 << 20;
    table_sum_line_ = -1;
    m_ = m;
    width_ = width; height_ = height; def_left_ = def_left; def_top_ = def_top;
    // A state load starts a new session (the restored moment decides); a
    // battle that was not shown restarts the HUD's memory.
    if (after_load) { phase_ = Phase::None; crossed_ = Crossed{}; }
    if (after_load || !was_active) {
        held_mode_ = Mode::Unknown;
        held_box_rows_ = 0;
    }
    if (!m.ewram || !m.io || !m.vram || !m.oam || !m.rom) { reason_ = "memory"; phase_ = Phase::None; return false; }
    if (m.u8(kEngineMode) != 8) {
        reason_ = "engine-mode";
        phase_ = Phase::None;
        owner_ = 0;
        return false;
    }
    if (phase_ == Phase::None) phase_ = Phase::Intro;
    const unsigned dc = m.io16(0x00);
    const unsigned winin = m.io16(0x48), winout = m.io16(0x4A);

    // ---- The scroll table: DMA0 HBlank, repeat, 32-bit, dest reload, 2 words
    // into BG2HOFS (sub_0806EF34 re-arms it every VBlank), from an owner with
    // valid layer objects.
    const char* table_why = nullptr;
    std::uint32_t owner = 0;
    Slot slots[2];
    {
        const std::uint32_t sad = m.io[0xB0] | (m.io[0xB1] << 8) | (m.io[0xB2] << 16) | (std::uint32_t(m.io[0xB3]) << 24);
        const std::uint32_t dad = m.io[0xB4] | (m.io[0xB5] << 8) | (m.io[0xB6] << 16) | (std::uint32_t(m.io[0xB7]) << 24);
        const unsigned count = m.io16(0xB8), cnt_h = m.io16(0xBA);
        owner = sad - kTableOffset;
        if (dad != 0x04000018 || count != 2 || cnt_h != 0xA660) table_why = "dma0";
        else if (owner < 0x02000000 || owner + 0x544 > 0x02040000 || m.u32(owner + 0x1C) != kOwnerVtable)
            table_why = "owner";
        else {
            const int start = m.u16(owner + 0x34), end = m.u16(owner + 0x36);
            if (start > 158 || end > 160 || end < start + 8) table_why = "rows";
            std::uint32_t l = m.u32(owner + 0x28);
            for (int n = 0; n < 4 && l && !table_why; ++n) {
                if (l < 0x02000000 || l + 0x4AC > 0x02040000 || m.u32(l + 0x1C) != kLayerVtable ||
                    m.u32(l + 0x20) != owner) {
                    table_why = "layer";
                    break;
                }
                const unsigned slot = m.u16(l + 0x2C);
                const std::uint32_t desc = m.u32(l + 0x30);
                if (slot > 1 || slots[slot].present || desc < kDescBase || desc >= kDescBase + kDescCount * 0x90u ||
                    (desc - kDescBase) % 0x90u || !m.bytes(desc, 0x90)) {
                    table_why = "layer-desc";
                    break;
                }
                slots[slot] = Slot{true, l, l + 0xAC, l + 0x2AC, m.u8(desc + 0x80), m.u8(desc + 0x82),
                                   m.u16(desc + 0x84), m.u16(desc + 0x86)};
                l = m.u32(l + 0x24);
            }
            if (!table_why && l) table_why = "layer";
        }
    }
    // ---- The battle display: mode 0, WIN0 only (WIN0H 0x00F0, WININ all,
    // WINOUT BG0/BG1/OBJ), BG2/BG3 256x256 4bpp. The owner's VBlank handler
    // sets it on every frame of the battle.
    const char* display_why = nullptr;
    if (dc & 0x87) display_why = "dispcnt";
    else if ((dc & 0xE000) != 0x2000) display_why = "windows";
    else if (m.io16(0x40) != 0x00F0) display_why = "win0h";
    else if ((winin & 0x3F) != 0x3F || (winout & 0x1F) != 0x13) display_why = "winin-winout";
    else if ((m.io16(0x0C) | m.io16(0x0E)) & 0xC080) display_why = "bgcnt";
    // No BG at all (the battle's opening frames: DISPCNT 0x0000 / 0x3040), or
    // forced blank: the native picture is the backdrop (and OBJ), the output
    // continues it.
    const bool blank = (dc & 0x80) || !(dc & 0x0F00);

    if (!table_why && !display_why && !blank) {
        scene_ = Scene::Table;
        phase_ = Phase::Battle;
        if (owner != owner_) {
            held_[0][0] = held_[0][1] = held_[1][0] = held_[1][1] = Gen{};
            owner_ = owner;
        }
        slots_[0] = slots[0];
        slots_[1] = slots[1];
        bbg_ = m.u16(owner + 0x2C);
        nom_top_ = m.u16(owner + 0x34);
        nom_bottom_ = m.u16(owner + 0x36);
        reason_ = "battle";
    } else if (blank && phase_ != Phase::Ended) {
        scene_ = Scene::Blank;
        reason_ = "battle-blank";
    } else if (!display_why && phase_ != Phase::Ended) {
        // The battle's closing frames (victory, flee, defeat: the owner is
        // gone, DMA0 stopped while the battle display stays; also right after
        // loading a state saved there): every line keeps the scroll registers,
        // so the window rows continue with them.
        scene_ = Scene::Static;
        reason_ = "battle-static";
    } else {
        // The death screen (DISPCNT BG1-3 + OBJ, no window; GameOverView) ends
        // the battle; anything else is not a battle display (fail closed).
        if (table_why && (dc & 0xFF87) == 0x1E00) phase_ = Phase::Ended;
        reason_ = phase_ == Phase::Ended ? "ended" : display_why ? display_why : table_why;
        return false;
    }
    if (verify_on_ && was_scene == Scene::Table && scene_ != Scene::Table)
        std::fprintf(stderr, "[mother3:battle] verify frames=%lld rows_ok=%lld rows_bad=%lld unevaluable=%lld "
                     "generated=%lld top=%lld/%lld bottom=%lld/%lld held=%d failed=%d running=%d torn=%lld outer=%lld/%lld frame=%llu (table ended)\n",
                     verify_.frames, verify_.rows_ok, verify_.rows_bad, verify_.unevaluable, verify_.generated,
                     verify_.top_ok, verify_.top_break, verify_.bottom_ok, verify_.bottom_break, stats_.eval_held,
                     stats_.eval_failures, stats_.eval_running, verify_.torn, verify_.outer_ok, verify_.outer_bad, frame);
    stats_.scene = scene_;
    stats_.start = nom_top_;
    stats_.end = nom_bottom_;
    stats_.bbg = bbg_;
    stats_.layers = (slots_[0].present ? 1 : 0) | (slots_[1].present ? 2 : 0);
    winin_ = winin & 0x3F;

    // ---- Band: the output rows that show the background. E = extra rows;
    // the black bands above and below the continued background keep 6/56 and
    // 4/56 of them (the user's sketch at 384x216: background on output rows
    // 29..191 = the window rows 23..139 moved to 23+ty .. 140+by; the strip /
    // box sit ty rows lower than native, see hud()). Window edges map through
    // native 0 -> 0, 23 -> 23+ty, 140 -> 140+by, 160 -> 160+hb: the screen
    // bottom that cuts the party boxes natively maps to the row where the
    // moved boxes are cut (208 of 216), so a 0..160 window (every victory,
    // BBG 201/208/239) fills the output down to the boxes' cut and the black
    // band stays under them; a 20..140 window starts 3 native rows higher. At
    // H 160 the band is the window's rows.
    const int E = height - 160;
    ty_ = (6 * E + 28) / 56;
    by_ = E - (4 * E + 28) / 56;
    hb_ = E - (7 * E + 28) / 56;   // the party boxes' offset (hud())
    int out0 = 0, out1 = 0;
    if (scene_ != Scene::Blank) {
        // WIN0V (hardware rule: Y2 > 160 or Y1 > Y2 -> to the bottom).
        const unsigned v = m.io16(0x44);
        win_y0_ = int(v >> 8);
        win_y1_ = int(v & 0xFF);
        if (win_y1_ > 160 || win_y0_ > win_y1_) win_y1_ = 160;
        const int top = nom_top_, bottom = std::min(nom_bottom_, 160);
        const int d0 = win_y0_ - top, d1 = win_y1_ - bottom;
        int shift = 0;
        bool rigid = false;
        // A window whose own edge is the screen's (0..160: every victory once
        // open) is never "cut" there: the victory's last opening frame (WIN0V
        // 3..160 under the owner's 0..160) maps each edge.
        if (d0 == d1) { rigid = true; shift = d0; }                                       // a shake moved the window
        else if (win_y1_ == 160 && bottom < 160 && d0 > 0) { rigid = true; shift = d0; }  // ... cut by the screen bottom
        else if (win_y0_ == 0 && top > 0 && d1 < 0) { rigid = true; shift = d1; }         // ... cut by the screen top
        if (win_y0_ >= win_y1_) {
            out0 = out1 = 0;
        } else if (rigid) {
            // The band moves with the window (screen shake: +-21 rows).
            out0 = map_edge(top) + shift;
            out1 = map_edge(bottom) + shift;
        } else {
            // A window that opens or closes (victory: 4 rows per frame to the
            // full screen; WIN0V follows the owner's rows one frame later).
            out0 = map_edge(win_y0_);
            out1 = map_edge(win_y1_);
        }
    } else {
        win_y0_ = win_y1_ = 0;
    }
    band_y0_ = std::clamp(out0 - def_top, -def_top, height - def_top);
    band_y1_ = std::clamp(out1 - def_top, band_y0_, height - def_top);
    first_hw_ = last_hw_ = -1;
    if (scene_ == Scene::Table)
        for (int y = std::max(win_y0_, 1); y < std::min(win_y1_, 160); ++y)
            if (game_row(y)) {
                if (first_hw_ < 0) first_hw_ = y;
                last_hw_ = y;
            }
    if (verify_on_ && scene_ == Scene::Table) verify_table();
    stats_.win_y0 = win_y0_; stats_.win_y1 = win_y1_;
    stats_.band_y0 = band_y0_; stats_.band_y1 = band_y1_;

    // ---- HUD: what the top band shows (BG1 boxes, BG0 text; effects drawn
    // on BG0/BG1 stay with the world).
    classify_hud(m, dc);
    if (after_load || !was_active) {
        // The list hold starts again (latch_hold).
        hud_sig_valid_ = false;
        holding_ = false;
        hold_frames_ = 0;
        stable_list_ = false;
    }
    obj_hud_.fill(0);
    obj_group_.fill(0);
    stats_.top_objs = stats_.bottom_objs = stats_.hp_boxes = 0;
    // ---- HUD OBJ (geometric: palettes and tiles are allocated per battle).
    std::array<ObjBox, 128> boxes{};
    std::array<std::uint8_t, 128> shown{};
    for (int i = 0; i < 128; ++i) shown[std::size_t(i)] = obj_box(m, i, &boxes[std::size_t(i)]);
    {
        const int box_bottom = mode_ == Mode::Box ? stats_.box_rows * 8 : mode_ == Mode::Strip ? 24 : 0;
        // Top group: the command icons (always, also behind a box) and the
        // small sprites of the strip / box (cursor, arrows, VITORIA glyphs).
        // The battle's HUD sprites other than the icons use OBJ priority 0
        // or 1 (above BG2/BG3; the boxes on BG1 have priority 0); the enemies
        // use 2 (below the boxes), so a small enemy part in the box rows (the
        // Jealous Bass's headstock, group 16, 16x16 at y 30) stays with the
        // world. A small sprite that is a piece of a row of larger sprites of
        // its priority / palette (same top row, within 16 px: the combo
        // counter "2 HITS", "SMAAAASH!!") stays with that row in the world,
        // also where a tall box reaches it.
        auto is_icon = [](const ObjBox& b) {
            return !b.affine && b.w == 32 && b.h == 32 && b.y0 >= -8 && b.y0 <= 8 && b.x0 >= -8 && b.x0 <= 72;
        };
        auto row_piece = [&](int i) {
            const ObjBox& b = boxes[std::size_t(i)];
            for (int j = 0; j < 128; ++j) {
                if (j == i || !shown[std::size_t(j)]) continue;
                const ObjBox& n = boxes[std::size_t(j)];
                if (n.affine || (n.w <= 16 && n.h <= 16) || is_icon(n) || n.prio != b.prio || n.pal != b.pal ||
                    n.y0 != b.y0)
                    continue;
                if (std::max(b.x0 - n.x1, n.x0 - b.x1) <= kEffectGap) return true;
            }
            return false;
        };
        for (int i = 0; i < 128; ++i) {
            if (!shown[std::size_t(i)]) continue;
            const ObjBox& b = boxes[std::size_t(i)];
            const int cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2;
            // (round 39, slot 9) not an icon: a 32x32 piece of a large sprite (a
            // 64-px piece of its palette and priority touching it), the Absolutely
            // Safe Capsule near the screen's top-left (it showed as a fragment
            // moved with the strip). MOTHER3_WS_BATTLE_ICON_BIG=0: off.
            static const bool icon_big = [] { const char* e = std::getenv("MOTHER3_WS_BATTLE_ICON_BIG"); return !(e && *e == '0'); }();
            auto big_neighbour = [&](int k) {
                const ObjBox& c = boxes[std::size_t(k)];
                for (int j = 0; j < 128; ++j) {
                    if (j == k || !shown[std::size_t(j)]) continue;
                    const ObjBox& n = boxes[std::size_t(j)];
                    if (n.affine || n.pal != c.pal || n.prio != c.prio || (n.w < 64 && n.h < 64)) continue;
                    if (std::max(c.x0 - n.x1, n.x0 - c.x1) <= 1 && std::max(c.y0 - n.y1, n.y0 - c.y1) <= 1) return true;
                }
                return false;
            };
            const bool icon = is_icon(b) && !(icon_big && big_neighbour(i));
            const bool small = !b.affine && b.w <= 16 && b.h <= 16 && b.prio <= 1 && box_bottom > 0 &&
                               cx >= -16 && cx < 248 && cy >= -16 && cy < box_bottom + 8 && !row_piece(i);
            if (!icon && !small) continue;
            obj_hud_[std::size_t(i)] = 1;
            obj_group_[std::size_t(i)] = std::uint8_t(mode_ == Mode::Strip && cx >= kStripSplit ? 2 : 1);
            ++stats_.top_objs;
        }
    }
    // The description box's sprites (kDescRow): priority 0, not affine, at
    // most 32x32, starting on the box's rows (the item's icon) go with the
    // box; the "SELECT" sprite on its top edge is left out of the picture
    // while the descriptions are automatic (nobody needs the button: the
    // seams keep the box up), else it goes with the box. Before the bottom
    // group: a priority-0 sprite there would otherwise be an effect laid on
    // the HP boxes.
    obj_hidden_.fill(0);
    stats_.desc_hidden = 0;
    if (desc_) {
        const bool auto_desc = battle_descriptions_auto() && battle_description_seams_live();
        for (int i = 0; i < 128; ++i) {
            if (!shown[std::size_t(i)] || obj_hud_[std::size_t(i)]) continue;
            const ObjBox& b = boxes[std::size_t(i)];
            if (b.affine || b.prio != 0 || b.w > 32 || b.h > 32) continue;
            const bool select = b.w == 32 && b.h == 16 && b.x0 == kSelectX && b.y0 == kSelectY;
            if (!select && (b.y0 < kDescY0 || b.y0 >= 160 || b.x0 < -8 || b.x1 > 248)) continue;
            if (select && auto_desc) {
                obj_hidden_[std::size_t(i)] = 1;
                ++stats_.desc_hidden;
                continue;
            }
            obj_hud_[std::size_t(i)] = 1;
            obj_group_[std::size_t(i)] = kGroupDesc;
        }
    }
    // Bottom group: each party HP/PP box (64x64, priority 1, y in [96,160),
    // the boxes of a party sharing one tile: their frame), its member's own
    // sprites and the effects laid on the boxes (below). Enemies (priority 2)
    // stay with the world, also where a large one reaches the boxes (the King
    // Statue's feet, group 15, 32x8 / 16x8 at y 119).
    std::array<std::uint8_t, 128> hp_box{};   // the OAM entries of the party boxes
    auto key_of = [&](int i) {
        const std::uint8_t* e = m.oam + i * 8;
        return std::uint16_t((e[5] >> 2) | (boxes[std::size_t(i)].affine ? 0x40u : 0u));  // prio, palette, affine
    };
    // The frame before's sprites (the glide's steps and the effects' motion).
    // A second call for the same frame (the rebuild after a state load)
    // starts again from the frame before.
    if (frame != track_frame_) {
        track_prev_ = track_;
        track_frame_ = frame;
    }
    const bool restart = after_load || !was_active;
    // This sprite on the frame before: the nearest sprite of the same
    // priority / palette that moved at most 32 px (the same OAM entry on a
    // tie). Not the entry of the same index alone: the game packs its OAM,
    // so when a sprite goes the ones after it move down one entry (two
    // numbers falling together swapped their steps).
    auto tracked = [&](int i) -> const Track* {
        if (restart) return nullptr;
        const ObjBox& b = boxes[std::size_t(i)];
        const std::uint16_t k = key_of(i);
        const Track* best = nullptr;
        int bd = 0;
        for (int j = 0; j < 128; ++j) {
            const Track& p = track_prev_[std::size_t(j)];
            if (!p.valid || p.key != k) continue;
            const int dx = std::abs(b.x0 - p.x), dy = std::abs(b.y0 - p.y);
            if (dx > 32 || dy > 32) continue;
            const int d = dx + dy;
            if (!best || d < bd || (d == bd && j == i)) { best = &p; bd = d; }
        }
        return best;
    };
    // Effects (union-find over OAM indices): member, parent, bottom, touch
    // (per root).
    std::array<std::uint8_t, 128> eff_member{}, eff_parent{}, eff_bottom{}, eff_touch{};
    auto eff_root = [&](int i) {
        while (eff_parent[std::size_t(i)] != i) {
            eff_parent[std::size_t(i)] = eff_parent[std::size_t(eff_parent[std::size_t(i)])];
            i = eff_parent[std::size_t(i)];
        }
        return i;
    };
    {
        struct Zone { int x0, x1, y0, obj; };
        std::array<Zone, 8> zones{};
        std::array<int, 8> zone_obj{};
        int nz = 0;
        for (int i = 0; i < 128 && nz < 8; ++i) {
            if (!shown[std::size_t(i)] || obj_hud_[std::size_t(i)]) continue;
            const ObjBox& b = boxes[std::size_t(i)];
            if (b.affine || b.w != 64 || b.h != 64 || b.prio != 1 || b.y0 < kBottomStart || b.y0 >= 160) continue;
            zone_obj[std::size_t(nz)] = i;
            zones[std::size_t(nz++)] = Zone{b.x0 - 8, b.x1 + 8, b.y0 - kHpBoxAbove, i};
        }
        // An HP/PP box carries its rolling digits: 32x8 sprites at x+29, y+12
        // (HP) and y+22 (PP) of the box (measured with 1-4 members: boxes at
        // x 0/60/120/180 or 90, y 128; the name, centred, at y+3). A 64x64
        // priority-1 effect sprite low on the screen (bbg_036: a four-way
        // pattern with sprites at y 96) has none. Candidates with them are
        // the boxes; with none anywhere (digits hidden), those at y >= 104.
        if (nz > 0) {
            auto has_digits = [&](const ObjBox& b) {
                for (int j = 0; j < 128; ++j) {
                    if (!shown[std::size_t(j)]) continue;
                    const ObjBox& d = boxes[std::size_t(j)];
                    if (!d.affine && d.w == 32 && d.h == 8 && d.x0 - (b.x0 + 29) >= -4 && d.x0 - (b.x0 + 29) <= 4 &&
                        d.y0 - b.y0 >= 10 && d.y0 - b.y0 <= 24)
                        return true;
                }
                return false;
            };
            int keep = 0, low = 0;
            std::array<Zone, 8> kept{}, lows{};
            for (int z = 0; z < nz; ++z) {
                const ObjBox& b = boxes[std::size_t(zone_obj[std::size_t(z)])];
                if (has_digits(b)) kept[std::size_t(keep++)] = zones[std::size_t(z)];
                if (b.y0 >= 104) lows[std::size_t(low++)] = zones[std::size_t(z)];
            }
            if (keep) { zones = kept; nz = keep; }
            else { zones = lows; nz = low; }
        }
        stats_.hp_boxes = nz;
        // Per box: its sprites (mzone: the box's index, the box included), the
        // top and the columns of its member's raised sprite / status bubble.
        std::array<std::int8_t, 128> mzone{};
        mzone.fill(-1);
        std::array<int, 8> ztop{}, zx0{}, zx1{};
        for (int z = 0; z < nz; ++z) {
            const std::size_t q = std::size_t(zones[std::size_t(z)].obj);
            hp_box[q] = 1;
            obj_hud_[q] = 1;
            obj_group_[q] = 3;
            mzone[q] = std::int8_t(z);
            ztop[std::size_t(z)] = boxes[q].y0;
            zx0[std::size_t(z)] = zx1[std::size_t(z)] = 0;
        }
        // The member's own sprites, emitted per member in this OAM order:
        // name (32x8 at y+3), HP / PP digits (32x8 at x+29, y+12 / y+22, the
        // box's palette), status bubble (16x16 priority 1, the entry right
        // before the box, x+30, y-20; y-24..-32 on the raised sprite while the
        // member acts), the box, the acting member's raised sprite (32x16 in
        // the box's palette at x+14, y-16..-8). Measured over every BBG, group
        // and situation state (tools\oamscan.py / oamana.py, round 3). They
        // always go with their box, wherever they are.
        for (int i = 0; i < 128 && nz; ++i) {
            if (!shown[std::size_t(i)] || obj_hud_[std::size_t(i)] || hp_box[std::size_t(i)]) continue;
            const ObjBox& b = boxes[std::size_t(i)];
            if (b.prio > 1) continue;
            for (int z = 0; z < nz; ++z) {
                const int qi = zones[std::size_t(z)].obj;
                const ObjBox& q = boxes[std::size_t(qi)];
                const int dx = b.x0 - q.x0, dy = b.y0 - q.y0;
                const bool text = !b.affine && b.w == 32 && b.h == 8 && (dy == 3 || dy == 12 || dy == 22) &&
                                  b.x1 > q.x0 && b.x0 < q.x1;
                const bool own = b.prio == 1 && b.pal == q.pal && b.x1 > q.x0 - 8 && b.x0 < q.x1 + 8 && dy >= -48 &&
                                 b.y0 < 160;
                const bool bubble = i == qi - 1 && !b.affine && b.w == 16 && b.h == 16 && b.prio == 1 && dx >= 24 &&
                                    dx <= 36 && dy >= -40 && dy <= -8;
                if (text || own || bubble) {
                    obj_hud_[std::size_t(i)] = 1;
                    obj_group_[std::size_t(i)] = 3;
                    mzone[std::size_t(i)] = std::int8_t(z);
                    if (bubble || (own && !b.affine && b.w == 32 && b.h == 16)) {
                        const std::size_t zz = std::size_t(z);
                        if (zx0[zz] == zx1[zz]) { zx0[zz] = b.x0; zx1[zz] = b.x1; }
                        else { zx0[zz] = std::min(zx0[zz], b.x0); zx1[zz] = std::max(zx1[zz], b.x1); }
                        ztop[zz] = std::min(ztop[zz], b.y0);
                    }
                    break;
                }
            }
        }
        // An enemy part (priority 2/3) lying entirely inside a party box's
        // rectangle is hidden by the box natively: it goes with the box and
        // stays hidden there instead of showing at its world place above the
        // moved box (BBG 205/210: an 8x8 black tile of the striped enemy's
        // base right above the member).
        for (int i = 0; i < 128 && nz; ++i) {
            if (!shown[std::size_t(i)] || obj_hud_[std::size_t(i)]) continue;
            const ObjBox& b = boxes[std::size_t(i)];
            if (b.prio < 2 || b.affine || b.y0 >= 160) continue;
            for (int z = 0; z < nz; ++z) {
                const ObjBox& q = boxes[std::size_t(zones[std::size_t(z)].obj)];
                if (b.x0 >= q.x0 && b.x1 <= q.x1 && b.y0 >= q.y0) {
                    obj_hud_[std::size_t(i)] = 1;
                    obj_group_[std::size_t(i)] = 3;
                    break;
                }
            }
        }
        // Everything else of priority 0 or 1 is an effect (numbers, cursors,
        // attacks; enemies use priority 2). Sprites of one priority and
        // palette within 16 px of each other are one effect (union-find on
        // OAM indices, root = the lowest index); a damage digit (16x16,
        // priority 0) only with the sprites of its own row: two numbers
        // falling close by are two effects, a number falling past the combo
        // counter is not a part of it. An effect goes with the boxes when it
        // overlaps one horizontally (+-8) and either starts at most
        // kHpBoxAbove rows above it (a damage / heal number landing on a box,
        // a cursor on a box, a plate thrown from a box) or is centred at
        // least 4 rows inside the box's rows (an attack drawn over a box,
        // group 6, reaching 26 rows above it). A falling number (damage
        // digits only, moved 0..kFallStep rows down since the frame before,
        // having started with >= 2 or being on its way already) goes from
        // kFallAbove rows above the box, or above the member's raised sprite /
        // status bubble over their columns, so that it is at the boxes before
        // it reaches them. An effect drawn on an enemy stays with the world as
        // a whole, also where a part of it reaches the boxes: the four-way X /
        // chevron pattern (group 20, bbg_064: its lower chevron at y 104 on
        // the box, 8 px from the rest), the star (bbg_036), the pieces
        // orbiting an enemy (group 46).
        for (int i = 0; i < 128; ++i) {
            eff_parent[std::size_t(i)] = std::uint8_t(i);
            eff_member[std::size_t(i)] = shown[std::size_t(i)] && !obj_hud_[std::size_t(i)] &&
                                         !hp_box[std::size_t(i)] && boxes[std::size_t(i)].prio <= 1;
        }
        auto digit = [](const ObjBox& b) { return !b.affine && b.w == 16 && b.h == 16 && b.prio == 0; };
        for (int i = 0; i < 128; ++i) {
            if (!eff_member[std::size_t(i)]) continue;
            const ObjBox& a = boxes[std::size_t(i)];
            for (int j = i + 1; j < 128; ++j) {
                if (!eff_member[std::size_t(j)] || key_of(j) != key_of(i)) continue;
                const ObjBox& c = boxes[std::size_t(j)];
                const int gap = std::max(std::max(a.x0 - c.x1, c.x0 - a.x1), std::max(a.y0 - c.y1, c.y0 - a.y1));
                if (gap > kEffectGap) continue;
                if ((digit(a) || digit(c)) && a.y0 != c.y0) continue;
                const int ri = eff_root(i), rj = eff_root(j);
                if (ri != rj) eff_parent[std::size_t(std::max(ri, rj))] = std::uint8_t(std::min(ri, rj));
            }
        }
        std::array<ObjBox, 128> ext{};   // per root: the effect's bounding box
        // Per root: only damage digits; tracked sprites, all of them
        // 0..kFallStep rows lower than on the frame before, one of them >= 2
        // rows lower or the effect on its way to the boxes already.
        std::array<std::uint8_t, 128> fall_n{}, fall_ok{}, fall_go{};
        fall_ok.fill(1);
        for (int i = 0; i < 128; ++i) {
            if (!eff_member[std::size_t(i)]) continue;
            const int r = eff_root(i);
            const ObjBox& b = boxes[std::size_t(i)];
            ObjBox& e = ext[std::size_t(r)];
            if (r == i) e = b;
            else {
                e.x0 = std::min(e.x0, b.x0); e.y0 = std::min(e.y0, b.y0);
                e.x1 = std::max(e.x1, b.x1); e.y1 = std::max(e.y1, b.y1);
            }
            if (!digit(b)) fall_ok[std::size_t(r)] = 0;
            if (const Track* p = tracked(i)) {
                const int dy = b.y0 - p->y;
                ++fall_n[std::size_t(r)];
                if (dy < 0 || dy > kFallStep) fall_ok[std::size_t(r)] = 0;
                if (dy >= 2 || p->level > 0) fall_go[std::size_t(r)] = 1;
            }
        }
        for (int r = 0; r < 128 && nz; ++r) {
            if (!eff_member[std::size_t(r)] || eff_root(r) != r) continue;
            const ObjBox& e = ext[std::size_t(r)];
            const int cy = (e.y0 + e.y1) >> 1;
            const bool falling = fall_n[std::size_t(r)] && fall_ok[std::size_t(r)] && fall_go[std::size_t(r)];
            for (int z = 0; z < nz; ++z) {
                const std::size_t zz = std::size_t(z);
                const ObjBox& q = boxes[std::size_t(zones[zz].obj)];
                if (e.x1 <= q.x0 - 8 || e.x0 >= q.x1 + 8 || e.y0 >= 160) continue;
                int top = q.y0 - kHpBoxAbove;
                if (falling) {
                    top = q.y0 - kFallAbove;
                    if (zx0[zz] != zx1[zz] && e.x1 > zx0[zz] - 8 && e.x0 < zx1[zz] + 8)
                        top = std::min(top, ztop[zz] - kFallAbove);
                }
                if (cy >= q.y0 + 4 || e.y0 >= top) {
                    eff_bottom[std::size_t(r)] = 1;
                    break;
                }
            }
        }
        // An effect drawn natively over a box's sprite (the box, its name /
        // digits, raised sprite, bubble): touch. It is then at the boxes
        // whenever it goes there or is on its way (never a glide step over
        // them: the step would cut its shape out of the moved sprite).
        for (int i = 0; i < 128 && nz; ++i) {
            if (!eff_member[std::size_t(i)]) continue;
            const ObjBox& a = boxes[std::size_t(i)];
            const int ka = a.prio * 256 + i;
            for (int j = 0; j < 128; ++j) {
                if (mzone[std::size_t(j)] < 0) continue;
                const ObjBox& c = boxes[std::size_t(j)];
                if (c.prio * 256 + j > ka && a.x0 < c.x1 && c.x0 < a.x1 && a.y0 < c.y1 && c.y0 < a.y1) {
                    eff_touch[std::size_t(eff_root(i))] = 1;
                    break;
                }
            }
        }
    }
    // ---- Glide between the world and the bottom group. An effect that moves
    // onto the boxes (a number falling onto a box, a plate thrown at a party
    // member) or away from them would jump by hb - DT rows (21 at 384x216) on
    // the frame it changes sides. Instead it moves one step of kGlideSteps per
    // frame between the two offsets, as one, from the step its sprites had on
    // the frame before (the nearest sprite of the same palette and priority
    // that moved at most 32 px). An effect with no such sprite (a heal number or a
    // cursor that appears on a box) takes its side at once, and so does one
    // that touches a box's sprite while going to the boxes or on its way; the
    // members' own sprites and the boxes never glide.
    {
        stats_.glide_objs = 0;
        const std::array<std::uint8_t, 128>& member = eff_member;
        auto root = eff_root;
        std::array<std::int8_t, 128> target{}, from{};
        from.fill(-1);
        for (int i = 0; i < 128; ++i)
            if (member[std::size_t(i)] && eff_bottom[std::size_t(i)]) target[std::size_t(i)] = kGlideSteps;
        for (int i = 0; i < 128; ++i) {
            if (!member[std::size_t(i)]) continue;
            const Track* p = tracked(i);
            if (!p) continue;
            // The effect's step: of its tracked sprites, the one nearest its target.
            const int r = root(i);
            std::int8_t& f = from[std::size_t(r)];
            if (f < 0 || std::abs(target[std::size_t(r)] - p->level) < std::abs(target[std::size_t(r)] - f))
                f = std::int8_t(p->level);
        }
        for (int i = 0; i < 128; ++i) {
            Track& t = track_[std::size_t(i)];
            if (!shown[std::size_t(i)]) { t = Track{}; continue; }
            const ObjBox& b = boxes[std::size_t(i)];
            int level = obj_group_[std::size_t(i)] == 3 ? kGlideSteps : 0;
            if (member[std::size_t(i)]) {
                const int r = root(i), to = target[std::size_t(r)], f = from[std::size_t(r)];
                if (eff_touch[std::size_t(r)] && (to == kGlideSteps || f >= 1)) level = kGlideSteps;
                else level = f < 0 || f == to ? to : f + (to > f ? 1 : -1);
                obj_hud_[std::size_t(i)] = level > 0;
                obj_group_[std::size_t(i)] = std::uint8_t(level == 0 ? 0 : level == kGlideSteps ? 3 : 3 + level);
                if (level > 0 && level < kGlideSteps) ++stats_.glide_objs;
            }
            t = Track{true, key_of(i), std::int16_t(b.x0), std::int16_t(b.y0), std::uint8_t(level)};
        }
        stats_.bottom_objs = 0;
        for (int i = 0; i < 128; ++i) stats_.bottom_objs += obj_group_[std::size_t(i)] == 3;
    }
    stats_.mode = mode_;
    active_ = true;
    if (trace_enabled())
        std::fprintf(stderr, "[mother3:battle] trace frame=%llu mode=%s rows=%u desc=%d held=%d hud_bg=%u bg0=%05x bg1=%05x\n",
                     frame, mode_name(mode_), unsigned(stats_.box_rows), stats_.desc, stats_.held, hud_bg_,
                     trace_rows_[0], trace_rows_[1]);
    return true;
}

// The top band's layout from the BG0/BG1 maps (rows 0-19, cols 0-29,
// non-transparent tiles). BG1 holds the boxes: the label box (rows 0-2 from
// col 15: strip) or a box from row 0, col 0 (message, item / PSI / target
// lists); BG0 their text. BG1 content that is not such a rectangle of rows
// from row 0 (PSI animations draw diamonds / beams across BG1, some attacks
// full-screen rings), and a scrolled or 8bpp / large layer are effects: that
// BG stays with the world (not HUD). Content of the box's BG below the box
// (after a gap) is placed with the world too.
void BattleView::classify_hud(const ViewMemory& m, unsigned dc) {
    stats_.box_rows = 0;
    stats_.effect_bg = 0;
    stats_.effect_rows = 0;
    unsigned rows[2] = {0, 0};   // bit r: map row r has content
    unsigned left[2] = {0, 0};   // bit r: ... left of the label box (cols < 15)
    int col0[20], col1[20];      // BG1: first / last column with content per row
    bool usable[2] = {false, false};
    for (int bg = 0; bg < 2; ++bg) {
        if (!(dc & (0x100u << bg))) continue;   // off: nothing to lay out
        const unsigned cnt = m.io16(0x08 + 2 * bg);
        if ((cnt & 0xC080) || ((m.io16(0x10 + 4 * bg) | m.io16(0x12 + 4 * bg)) & 0x1FF)) {
            stats_.effect_bg |= 1u << bg;
            continue;
        }
        usable[bg] = true;
        const std::uint32_t screen = ((cnt >> 8) & 31u) * 0x800u, chars = ((cnt >> 2) & 3u) * 0x4000u;
        for (int r = 0; r < 20; ++r) {
            if (bg) { col0[r] = 30; col1[r] = -1; }
            for (int c = 0; c < 30; ++c) {
                const std::uint32_t off = screen + std::uint32_t(r * 32 + c) * 2u;
                const std::uint16_t e = std::uint16_t(m.vram[off] | (m.vram[off + 1] << 8));
                if (tile_empty(m, chars, e)) continue;
                rows[bg] |= 1u << r;
                if (c < kStripLabelCol) left[bg] |= 1u << r;
                if (bg) { col0[r] = std::min(col0[r], c); col1[r] = std::max(col1[r], c); }
            }
        }
    }
    trace_rows_[0] = rows[0];
    trace_rows_[1] = rows[1];
    // The description box (kDescRow): BG1 content on exactly map rows 16-19,
    // one rectangle there, under a list box (a run of rows from row 0, at most
    // 10 rows) with nothing of BG1 in between. Its rows (and BG0's: its text)
    // are taken out before the rules below, which would make BG1 touching the
    // screen's bottom row an effect (BG0 and BG1 then world, centred: the
    // list box at the world's offset, the box and its text over the moved HP
    // boxes, the command icons, which the list box hides natively, in the
    // strip).
    desc_ = false;
    if (usable[1] && (rows[1] >> kDescRow) == 0xFu) {
        bool rect = true;
        for (int r = kDescRow + 1; r < 20 && rect; ++r) rect = col0[r] == col0[kDescRow] && col1[r] == col1[kDescRow];
        int top = 0;
        while (top < kDescRow && (rows[1] >> top & 1)) ++top;
        const unsigned between = rows[1] & ((1u << kDescRow) - 1u) & ~((1u << top) - 1u);
        if (rect && top > 0 && top <= kMaxBoxRows && !between) {
            desc_ = true;
            const unsigned keep = (1u << kDescRow) - 1u;
            rows[0] &= keep; left[0] &= keep;
            rows[1] &= keep; left[1] &= keep;
        }
    } else if (usable[0] && usable[1] && !(rows[1] >> 8) && (rows[0] >> kDescRow) && (rows[0] & 0xFFu) &&
               (left[0] & 0xFFu) && !((rows[0] >> 8) & 0xFFu)) {
        // A list opening: its text and its description's are drawn one or two
        // frames before their boxes (BG0, rows 0-7 and 16-19), while BG1 still
        // holds nothing, the command strip's label box (rows 0-2 from col 15:
        // the item list opened from the strip, or reopened after a target
        // choice) or the box that was up (a rectangle from row 0: the PSI list
        // entered from its category column). Laid out where the boxes come:
        // the description's text with its box, the list's text as a box (with
        // the label box, BG1 is laid out as BG0 text alone, below). Verifier,
        // round 5: the description's text was placed with the world there, over
        // the moved HP boxes (a frame of the user's broken picture).
        int n1 = 0;
        while (n1 < 8 && (rows[1] >> n1 & 1)) ++n1;
        bool box1 = n1 > 0 && !(rows[1] >> n1);
        for (int r = 1; r < n1 && box1; ++r) box1 = col0[r] == col0[0] && col1[r] == col1[0];
        const bool label1 = box1 && n1 <= 3 && !left[1];
        if (!rows[1] || box1) {
            desc_ = true;
            const unsigned keep = (1u << kDescRow) - 1u;
            rows[0] &= keep; left[0] &= keep;
            if (label1) rows[1] = left[1] = 0;
        }
    }
    stats_.desc = desc_ ? 1 : 0;
    // BG1: the run of rows from row 0. A battle box is a rectangle there
    // (measured: message, item, PSI and target boxes fill cols 0-29 of their
    // rows, the label box cols 15-29), never reaches the screen's bottom row
    // and is at most 10 rows tall. Anything else is an effect drawn on BG1
    // (PSI diamonds and beams; full-screen rings and irises, bbg_053 f233,
    // grp_59 f284), unless it is a box being redrawn: BG1 content confined to
    // the rows of the box or label that was up (keep that layout).
    int n = 0;
    while (n < 20 && (rows[1] >> n & 1)) ++n;
    bool rect = n > 0;
    for (int r = 1; r < n && rect; ++r) rect = col0[r] == col0[0] && col1[r] == col1[0];
    const bool boxed = held_mode_ == Mode::Box || held_mode_ == Mode::Strip;
    const int held_rows = held_mode_ == Mode::Box ? std::max(held_box_rows_, 1) : 3;
    const bool confined = boxed && !(rows[1] >> held_rows);
    bool ambiguous = false;
    auto effect1 = [&]() { stats_.effect_bg |= 2; usable[1] = false; rows[1] = left[1] = 0; n = 0; };
    // Life Up / heal's last step leaves only pieces of rings in the four corner
    // cells: rows 0-2 alone at the top, taken for a box (its pieces moved up
    // with the box layout for one frame). The grid of dots is an effect.
    auto dot_grid = [&]() {
        if (last_battle_animation() != 25 && last_battle_animation() != 29) return false;
        const std::uint32_t scr = ((m.io16(0x0A) >> 8) & 31u) * 0x800u;
        auto at = [&](int c, int r, int i) {
            const std::uint32_t off = scr + std::uint32_t((8 + 4 * r + i / 4) * 32 + 13 + 4 * c + i % 4) * 2u;
            return unsigned(m.vram[off] | (m.vram[off + 1] << 8));
        };
        for (int c = -3; c <= 3; ++c)
            for (int r = -2; r <= 2; ++r) {
                const int d = std::abs(c) + std::abs(r), c0 = std::min(d, 3), r0 = d - c0;
                for (int i = 0; i < 16; ++i)
                    if (at(c, r, i) != at(c0, r0, i)) return false;
            }
        return true;
    };
    wave_tail_ = rows[1] ? -1 : dot_wave_tail(m);
    if (wave_tail_ >= 0) {
        effect1();   // the emptied layer: its margins still show the end of the wave
    } else if (rows[1] && ((rows[1] >> 19) || n > kMaxBoxRows || dot_grid())) {
        effect1();
    } else if (rows[1] && (n == 0 || !rect)) {
        if (confined) ambiguous = true;
        else effect1();
    }
    const unsigned run = n ? (1u << n) - 1u : 0u;
    const unsigned below1 = rows[1] & ~run;            // BG1 below its box (after a gap): world
    mode_ = Mode::Unknown;
    int first_world = 20;                              // first map row placed with the world
    if (ambiguous) {
        mode_ = Mode::Unknown;
    } else if (!n) {
        // No box on BG1: BG0 text alone in rows 0-7 is a message's first
        // glyph one frame before its frame (BG1) is drawn (measured: the "O"
        // of the bird's turn message, bird battle f507), laid out like the box
        // (or label) it is about to get; BG0 content further down is an effect.
        // (round 40; the user) Hinawa's lines in the final battle are BG0 text
        // in the middle of the picture (map rows 5-7, no box): taken for a
        // box's first glyph, a one-line one was moved up 22 px with the box
        // layout and jumped back when its second line came. A box's text starts
        // in its first rows (row 0 frame, text from row 1): text that starts
        // lower is the world's. MOTHER3_WS_BATTLE_MIDTEXT=0: as before.
        static const bool midtext = [] { const char* e = std::getenv("MOTHER3_WS_BATTLE_MIDTEXT"); return !(e && *e == '0'); }();
        int first0 = 0;
        while (first0 < 20 && !(rows[0] >> first0 & 1)) ++first0;
        if (!rows[0]) {
            mode_ = Mode::Empty;
        } else if (!(rows[0] >> 8) && !(midtext && first0 > 2)) {
            int last = 0;
            for (int r = 0; r < 8; ++r)
                if (rows[0] >> r & 1) last = r;
            if (left[0]) { mode_ = Mode::Box; stats_.box_rows = last + 2; }
            else mode_ = Mode::Strip;
        } else {
            stats_.effect_bg |= 1;
            usable[0] = false;
            mode_ = Mode::Empty;
        }
    } else {
        // BG0 text of the box / label: its rows and the one below.
        const unsigned top0 = (1u << std::min(n + 1, 20)) - 1u;
        bool label_only = n <= 3 && !(left[0] & top0);
        for (int r = 0; r < n && label_only; ++r) label_only = !(left[1] >> r & 1);
        if (label_only) mode_ = Mode::Strip;
        else if (left[1] & 1) { mode_ = Mode::Box; stats_.box_rows = n; }
        const unsigned below0 = rows[0] & ~top0;
        const unsigned world = below0 | below1;
        if (world) {
            stats_.effect_rows = world;
            for (int r = 0; r < 20; ++r)
                if (world >> r & 1) { first_world = r; break; }
        }
    }
    // A frame whose top band matches no layout (a box being redrawn) keeps the
    // last one; with none yet, BG0/BG1 stay with the world.
    stats_.held = 0;
    if (mode_ == Mode::Unknown) {
        if (held_mode_ != Mode::Unknown) {
            mode_ = held_mode_;
            stats_.box_rows = held_box_rows_;
            stats_.held = 1;
        } else {
            mode_ = Mode::Empty;
            usable[0] = usable[1] = false;
        }
    } else {
        held_mode_ = mode_;
        held_box_rows_ = stats_.box_rows;
    }
    hud_bg_ = (usable[0] ? 1u : 0u) | (usable[1] ? 2u : 0u);
    stats_.hud_bg = hud_bg_;
    // The box and its text move together, or not at all.
    if (desc_ && (hud_bg_ & 3u) != 3u) desc_ = false;
    stats_.desc = desc_ ? 1 : 0;
    // Effect layers (BG0/BG1 on, not HUD, unscrolled 256x256 4bpp): what
    // continues beyond the native picture. Only two shapes are continued,
    // because only for them is the continuation what a wider screen shows:
    //  - fill: one solid colour tile covers at least half of the 96 native
    //    edge cells (a full-screen flash or tint, the white-out of grp_59's
    //    X-beam, an iris's dark frame): every non-transparent edge cell
    //    continues as that colour, the transparent ones (a hole reaching the
    //    edge) do not;
    //  - straight bands across the whole picture: a map row whose two edge
    //    cells and the cells next to them are the same horizontally uniform
    //    line tile (a beam: bbg_013, group 36, PK Fire), or whose 8 cells
    //    from each edge are the same solid tile, continues left and right; a
    //    map column likewise (vertically uniform) continues up and down; a
    //    corner only where its row and its column both continue and its tile
    //    is solid.
    // Anything else ends at the native edge, like the effect OBJ: an animated
    // pattern whose edge tiles happen to be uniform on some frames (the
    // whirlwind spiral of bbg_159/174/179/215 and group 50, a rotating
    // pattern of solid tiles) would otherwise grow stray bars and blocks
    // into the margins and the black bands on those frames only.
    eff_edges_ = 0;
    stats_.effect_fill = 0;
    crossed_.on = false;
    stats_.effect_bands = 0;
    for (int bg = 0; bg < 2; ++bg) {
        if (std::getenv("M3DBG_LAT"))
            std::fprintf(stderr, "[lat] f%llu bg%d on%d hud%d cnt%04X ofs%d,%d\n", frame_, bg, int(dc >> (8 + bg) & 1),
                         int(hud_bg_ >> bg & 1), unsigned(m.io16(0x08 + 2 * bg)), int(m.io16(0x10 + 4 * bg)),
                         int(m.io16(0x12 + 4 * bg)));
        pt_on_[bg] = wave_on_[bg] = false;
        if (!(dc & (0x100u << bg)) || (hud_bg_ >> bg & 1)) continue;
        const unsigned cnt = m.io16(0x08 + 2 * bg);
        if ((cnt & 0xC080) || ((m.io16(0x10 + 4 * bg) | m.io16(0x12 + 4 * bg)) & 0x1FF)) continue;
        const std::uint32_t screen = ((cnt >> 8) & 31u) * 0x800u;
        // Per visible cell: the entry and its kind (bit 0 content, bit 1
        // every pixel row constant: continues left / right, bit 2 every row
        // equal: continues up / down; both = one solid colour).
        enum : std::uint8_t { kInk = 1, kRowsConst = 2, kColsConst = 4, kSolid = kInk | kRowsConst | kColsConst };
        std::uint16_t ent[20][30];
        std::uint8_t kind[20][30];
        for (int r = 0; r < 20; ++r)
            for (int c = 0; c < 30; ++c) {
                const std::uint32_t off = screen + std::uint32_t(r * 32 + c) * 2u;
                const std::uint16_t e = std::uint16_t(m.vram[off] | (m.vram[off + 1] << 8));
                ent[r][c] = e;
                const std::uint8_t* t = tile4(m, cnt, e);
                std::uint8_t k = 0;
                if (!t) {
                    k = kInk;   // beyond BG VRAM: content of unknown shape
                } else {
                    for (int i = 0; i < 32 && !k; ++i)
                        if (t[i]) k = kInk;
                    if (k && columns_equal(t)) k |= kRowsConst;
                    if (k && rows_equal(t)) k |= kColsConst;
                }
                kind[r][c] = k;
            }
        if (crossed_match(m, bg, cnt, ent)) continue;   // drawn whole by effect_row
        for (int r = 0; r < 20; ++r) eff_left_[bg][r] = eff_right_[bg][r] = kNoTile;
        for (int c = 0; c < 30; ++c) eff_top_[bg][c] = eff_bottom_[bg][c] = kNoTile;
        for (int i = 0; i < 4; ++i) eff_corner_[bg][i] = kNoTile;
        // Fill: the most frequent solid colour (palette, colour index) of the
        // edge cells.
        auto solid_key = [&](int r, int c) -> int {
            if (kind[r][c] != kSolid) return -1;
            const std::uint8_t* t = tile4(m, cnt, ent[r][c]);
            return int((ent[r][c] >> 12) << 4) | (t[0] & 15);
        };
        int edge_keys[96], ne = 0;
        for (int c = 0; c < 30; ++c) { edge_keys[ne++] = solid_key(0, c); edge_keys[ne++] = solid_key(19, c); }
        for (int r = 1; r < 19; ++r) { edge_keys[ne++] = solid_key(r, 0); edge_keys[ne++] = solid_key(r, 29); }
        int fill_key = -1, fill_n = 0;
        for (int i = 0; i < ne; ++i) {
            if (edge_keys[i] < 0) continue;
            int n = 0;
            for (int j = 0; j < ne; ++j) n += edge_keys[j] == edge_keys[i];
            if (n > fill_n) { fill_n = n; fill_key = edge_keys[i]; }
        }
        if (fill_key >= 0 && 2 * fill_n >= ne) {
            std::uint16_t fill = kNoTile;
            for (int r = 0; r < 20 && fill == kNoTile; ++r)
                for (int c = 0; c < 30 && fill == kNoTile; ++c)
                    if (solid_key(r, c) == fill_key) fill = ent[r][c];
            auto f = [&](int r, int c) { return (kind[r][c] & kInk) ? fill : kNoTile; };
            for (int r = 0; r < 20; ++r) { eff_left_[bg][r] = f(r, 0); eff_right_[bg][r] = f(r, 29); }
            for (int c = 0; c < 30; ++c) { eff_top_[bg][c] = f(0, c); eff_bottom_[bg][c] = f(19, c); }
            eff_corner_[bg][0] = f(0, 0);
            eff_corner_[bg][1] = f(0, 29);
            eff_corner_[bg][2] = f(19, 0);
            eff_corner_[bg][3] = f(19, 29);
            stats_.effect_fill |= 1u << bg;
        } else {
            // Cells of the same tile in from both edges: 2 for a line (a tile
            // uniform along the axis only: it has a direction), 8 for a solid
            // colour (no direction of its own: the diagonal arms of grp_59's
            // X-beam cross the top and bottom edges with 2 solid cells each,
            // its white side wedges the left and right edges with up to 7).
            // The beam of bbg_013 / group 36 (line tiles) keeps runs of 13, 9,
            // 7, 5, 2 while the hexagon at its centre grows over it; the
            // spiral's arms never reach both edges of one row or column, its
            // rotated phases have single solid cells.
            constexpr int kBandLine = 2, kBandSolid = 8;
            bool row_band[20] = {}, col_band[30] = {};
            for (int r = 0; r < 20; ++r) {
                // hflip does not change a tile whose pixel rows are constant.
                const std::uint16_t e = std::uint16_t(ent[r][0] & ~0x0400u);
                if (!(kind[r][0] & kRowsConst) || (ent[r][29] & ~0x0400u) != e) continue;
                const int need = kind[r][0] == kSolid ? kBandSolid : kBandLine;
                bool ok = true;
                for (int i = 0; i < need && ok; ++i)
                    ok = (ent[r][i] & ~0x0400u) == e && (ent[r][29 - i] & ~0x0400u) == e;
                if (!ok) continue;
                row_band[r] = true;
                eff_left_[bg][r] = ent[r][0];
                eff_right_[bg][r] = ent[r][29];
                ++stats_.effect_bands;
            }
            // PK Love's frames close at the picture's own top and bottom: their
            // upright sides do not run on over the black bands.
            const int la_c = last_battle_animation();
            const bool closed = (la_c >= 5 && la_c <= 8) || la_c == 145;
            for (int c = 0; c < 30 && !closed; ++c) {
                const std::uint16_t e = std::uint16_t(ent[0][c] & ~0x0800u);
                if (!(kind[0][c] & kColsConst) || (ent[19][c] & ~0x0800u) != e) continue;
                const int need = kind[0][c] == kSolid ? kBandSolid : kBandLine;
                bool ok = true;
                for (int i = 0; i < need && ok; ++i)
                    ok = (ent[i][c] & ~0x0800u) == e && (ent[19 - i][c] & ~0x0800u) == e;
                if (!ok) continue;
                col_band[c] = true;
                eff_top_[bg][c] = ent[0][c];
                eff_bottom_[bg][c] = ent[19][c];
                ++stats_.effect_bands;
            }
            auto corner = [&](int r, int c) {
                return row_band[r] && col_band[c] && kind[r][c] == kSolid ? ent[r][c] : kNoTile;
            };
            eff_corner_[bg][0] = corner(0, 0);
            eff_corner_[bg][1] = corner(0, 29);
            eff_corner_[bg][2] = corner(19, 0);
            eff_corner_[bg][3] = corner(19, 29);
        }
        // A lattice (PK Fire's honeycomb, whose cells change stage with the
        // distance from the centre): on one side, the opaque pixels of the
        // edge block of p columns and of the two blocks inward overlap by at
        // least 60% (intersection over union, all rows), the edge block being
        // neither empty nor solid. That margin repeats the edge block. Decided
        // per frame from the picture alone.
        eff_pl_[bg] = eff_pr_[bg] = 0;
        if (period_on()) {
            std::uint64_t mask[20][30];
            for (int r = 0; r < 20; ++r)
                for (int c = 0; c < 30; ++c) {
                    std::uint64_t mk = 0;
                    const std::uint8_t* t = (kind[r][c] & kInk) ? tile4(m, cnt, ent[r][c]) : nullptr;
                    if (t) {
                        const bool hf = ent[r][c] & 0x0400u, vf = ent[r][c] & 0x0800u;
                        for (int y = 0; y < 8; ++y)
                            for (int x = 0; x < 8; ++x) {
                                const int sx = hf ? 7 - x : x, sy = vf ? 7 - y : y;
                                if ((t[sy * 4 + sx / 2] >> (4 * (sx & 1))) & 15) mk |= 1ull << (y * 8 + x);
                            }
                    } else if (kind[r][c] & kInk) {
                        mk = ~0ull;
                    }
                    mask[r][c] = mk;
                }
            for (int side = 0; side < 2; ++side) {
                int best = 0, best_q = 0, qs[7] = {}, nq = 0, qp[9] = {};
                for (int p = 2; p <= 8; ++p) {
                    long inter = 0, uni = 0, opaque = 0;
                    for (int r = 0; r < 20; ++r)
                        for (int i = 0; i < p; ++i) {
                            const int c0 = side ? 29 - i : i;
                            opaque += __builtin_popcountll(mask[r][c0]);
                            // over at least 12 columns (wider than one shape touching the edge)
                            const int kmax = std::max(2, (12 + p - 1) / p - 1);
                            for (int k = 1; k <= kmax; ++k) {
                                const std::uint64_t a = mask[r][c0], b = mask[r][side ? c0 - k * p : c0 + k * p];
                                inter += __builtin_popcountll(a & b);
                                uni += __builtin_popcountll(a | b);
                            }
                        }
                    const long px = 20L * p * 64;
                    if (std::getenv("M3DBG_LAT") && uni)
                        std::fprintf(stderr, "[lat] f%llu bg%d side%d p%d q%ld op%ld\n", frame_, bg, side, p, inter * 100 / uni,
                                     opaque * 100 / px);
                    if (uni == 0 || opaque * 50 < px) continue;
                    const int q = int(inter * 100 / uni);
                    qs[nq++] = q;
                    qp[p] = q;
                    if (q > best_q) { best_q = q; best = p; }
                }
                // A lattice has one width (and its multiples) far better than
                // the others; a solid rim or a sparse picture matches at every
                // width alike.
                std::sort(qs, qs + nq);
                // and its multiples fit too (a true lattice repeats at 2p, 3p:
                // PK Love beta's hexagons, spaced by no whole number of cells,
                // fit at one width only and show cut in half)
                bool mult_ok = true;
                for (int mp = 2 * best; mp <= 8 && best; mp += best) mult_ok &= qp[mp] * 4 >= best_q * 3;
                if (nq >= 5 && best_q >= 90 && mult_ok && best_q - qs[nq / 2] >= 20) (side ? eff_pr_ : eff_pl_)[bg] = best;
            }
            // Per row: the edge block of p cells (mostly inked) is the same
            // entries further inward (stripes, waves, a wipe's bands:
            // diagonal ones repeat along each row with their own phase): up to
            // 8 cells wide, at least 8 cells checked over the whole row; 9..14
            // wide (the Giant Wave's water, a V mirrored at the centre whose
            // halves repeat every 14 cells), checked within that half only and
            // held only by 4+ consecutive rows of the same width. That margin
            // row repeats the edge block.
            auto full_half = [&](int r, int side) {
                for (int d = 0; d < 15; ++d)
                    if (!(kind[r][side ? 29 - d : d] & kInk)) return false;
                return true;
            };
            for (int side = 0; side < 2; ++side) {
                std::uint8_t* rp = side ? eff_rr_[bg] : eff_rl_[bg];
                for (int r = 0; r < 20; ++r) {
                    rp[r] = 0;
                    for (int p = 1; p <= 14 && !rp[r]; ++p) {
                        int ink_n = 0, checked = 0;
                        bool ok = true;
                        for (int i = 0; i < p && ok; ++i) {
                            const int c0 = side ? 29 - i : i;
                            ink_n += kind[r][c0] & kInk;
                            const int reps = p > 8 ? 1 : std::max(2, (8 + p - 1) / p - 1);
                            for (int k = 1; k <= reps && ok; ++k) {
                                const int d = i + k * p;   // cells in from the edge
                                if (p > 8 && d > 14) break;   // the other half
                                ok = ent[r][c0] == ent[r][side ? 29 - d : d];
                                ++checked;
                            }
                        }
                        // a wide period only on a row inked edge to centre (the water)
                        if (ok && checked && ink_n * 2 >= p && (p <= 8 || full_half(r, side))) rp[r] = std::uint8_t(p);
                    }
                }
                for (int r = 0; r < 20;) {
                    int e2 = r;
                    while (e2 < 20 && rp[e2] == rp[r]) ++e2;
                    if (rp[r] > 8 && e2 - r < 4)
                        for (int k = r; k < e2; ++k) rp[k] = 0;
                    r = e2;
                }
                // All or nothing: a side where some inked edge row does not
                // repeat shows no continued row (a partial one breaks the
                // picture: PK Love beta's chevrons at the seam).
                // A ramp (attack / defence up / down stripes: the tile number
                // is the stripe's thickness, one step per cell, thinning towards
                // the wipe's front): the 6 edge cells step by s = +-1 with the
                // same attributes. Outward the number keeps stepping; a blank
                // tile ends the stripe (blank beyond), a solid one stays solid.
                Prog* pg = eff_prog_[bg][side];
                auto tile_blank = [&](std::uint16_t e) {
                    const std::uint8_t* tp = tile4(m, cnt, e);
                    if (!tp) return false;
                    for (int i = 0; i < 32; ++i) if (tp[i]) return false;
                    return true;
                };
                auto tile_solid = [&](std::uint16_t e) {
                    const std::uint8_t* tp = tile4(m, cnt, e);
                    if (!tp) return false;
                    for (int i = 0; i < 32; ++i) if ((tp[i] & 15) == 0 || (tp[i] >> 4) == 0) return false;
                    return true;
                };
                // the next cell out after e1 (nearer the edge) and e2
                // The next cell out after e1 (nearer the edge) and e2: the strip
                // of one 16-tile block (its first tile unused), counted on by
                // one per cell and cyclic, the tile mirrored at each turn (the
                // X's arms: ... E2 E1 | EF' EE' ...).
                int strip_lo[8], strip_hi[8], nstrip = 0;
                for (int r = 0; r < 20; ++r)
                    for (int c = 1; c < 30; ++c) {
                        const std::uint16_t A = ent[r][c - 1], B = ent[r][c];
                        if (((A ^ B) & 0xF800u) || !((A ^ B) & 0x0400u)) continue;
                        const int a = A & 0x3FF, b = B & 0x3FF;
                        if (std::abs(a - b) != 14) continue;
                        const int lo = std::min(a, b), hi = std::max(a, b);
                        bool have = false;
                        for (int k = 0; k < nstrip; ++k) have |= strip_lo[k] == lo;
                        if (!have && nstrip < 8) { strip_lo[nstrip] = lo; strip_hi[nstrip] = hi; ++nstrip; }
                    }
                auto ramp_next = [&](std::uint16_t e1, std::uint16_t e2, std::uint16_t* out) {
                    if (e2 == kNoTile) { *out = kNoTile; return true; }   // the stripe ended
                    if (e1 == kNoTile || ((e1 ^ e2) & 0xF800u)) return false;
                    const int i1 = e1 & 0x3FF, i2 = e2 & 0x3FF;
                    // the strip: one seen turning (mirrored) in this layer, else the 16-tile block
                    int lo = (i2 & ~15) + 1, hi = (i2 & ~15) + 15;
                    for (int k = 0; k < nstrip; ++k)
                        if (i2 >= strip_lo[k] && i2 <= strip_hi[k] && i1 >= strip_lo[k] && i1 <= strip_hi[k]) { lo = strip_lo[k]; hi = strip_hi[k]; break; }
                    if (i1 < lo || i1 > hi || i2 < lo || i2 > hi) return false;
                    int s;
                    if (!((e1 ^ e2) & 0x0400u)) {
                        s = i2 - i1;
                        if (s != 1 && s != -1) return false;
                    } else if (i1 == lo && i2 == hi) {
                        s = -1;
                    } else if (i1 == hi && i2 == lo) {
                        s = 1;
                    } else {
                        return false;
                    }
                    int i3 = i2 + s;
                    std::uint16_t fl = e2 & 0xFC00u;
                    if (i3 < lo) { i3 = hi; fl ^= 0x0400u; }
                    if (i3 > hi) { i3 = lo; fl ^= 0x0400u; }
                    const std::uint16_t e3 = std::uint16_t(fl | unsigned(i3));
                    *out = tile_blank(e3) ? kNoTile : e3;
                    return true;
                };                for (int r = 0; r < 20; ++r) {
                    pg[r] = Prog{};
                    if (rp[r] || !(kind[r][side ? 29 : 0] & kInk)) continue;
                    auto at = [&](int d) { return ent[r][side ? 29 - d : d]; };
                    const int i0 = at(0) & 0x3FF;
                    const int s = int(at(1) & 0x3FF) - i0;
                    if (s != 1 && s != -1) continue;
                    bool ok = true;
                    // 3 cells inside one 16-tile block (the ramp)
                    for (int d = 1; d < 3 && ok; ++d) ok = (at(d) & 0x3FF) == i0 + s * d && !((at(d) ^ at(0)) & 0xFC00u) && ((i0 + s * d) & ~15) == (i0 & ~15);
                    if (ok) pg[r] = Prog{at(0), std::int8_t(s), 1, 0, 0};
                }
                // A diagonal invariance (stripes: each cell equals the one dr
                // rows down and dc columns inward, exactly, over the 8 edge
                // columns): a margin cell takes the native cell along it.
                eff_diag_[bg][side][0] = eff_diag_[bg][side][1] = 0;
                bool drow[20] = {};   // row r and row r + dr match along the diagonal (8 edge columns)
                {
                    static constexpr int kV[6][2] = {{2, 2}, {1, 1}, {1, 2}, {2, 1}, {1, 3}, {3, 1}};
                    int best_n = 0;
                    for (const auto& v : kV) {
                        bool ok_r[20] = {};
                        int n = 0, rows_ink = 0;
                        for (int r = 0; r + v[0] < 20; ++r) {
                            bool ok = true;
                            int ink_r = 0;
                            for (int i = 0; i < 8 && ok; ++i) {
                                const int c = side ? 29 - i : i, c2 = side ? c - v[1] : c + v[1];
                                ok = ent[r][c] == ent[r + v[0]][c2];
                                ink_r += kind[r][c] & kInk;
                            }
                            ok_r[r] = ok && ink_r >= 4;
                            n += ok_r[r];
                            rows_ink += ink_r >= 4;
                        }
                        if (n > best_n && n * 2 >= rows_ink && n >= 2) {
                            best_n = n;
                            eff_diag_[bg][side][0] = std::int8_t(v[0]);
                            eff_diag_[bg][side][1] = std::int8_t(v[1]);
                            for (int r = 0; r < 20; ++r) drow[r] = ok_r[r];
                        }
                    }
                }                // The margin of each row, cell by cell (k = 1..9 out from the
                // edge): the diagonal's native cell while it is on screen, else
                // the progression counted on from the two cells before (the edge
                // row's own when it has one). A side shows continued rows only
                // when every inked edge row gets all 9.
                // MOTHER3_WS_EFFECT_RAMP=1: the stripes' margin builder (off: it
                // leaves steps at the X's corners and drops out while the wipe
                // retreats; round 40, attack / defence up / down)
                static const bool ramp_on = [] { const char* e = std::getenv("MOTHER3_WS_EFFECT_RAMP"); return e && *e == '1'; }();
                const bool ramp_here = ramp_on;
                bool all = true;
                for (int r = 0; r < 20; ++r) {
                    eff_mok_[bg][side][r] = 0;
                    if (!ramp_here) continue;
                    if (rp[r] || !(kind[r][side ? 29 : 0] & kInk)) continue;
                    std::uint16_t v[10];
                    for (auto& q : v) q = 0xEEEE;
                    v[0] = ent[r][side ? 29 : 0];
                    bool ok = true;
                    const int dr = eff_diag_[bg][side][0], dc = eff_diag_[bg][side][1];
                    for (int k = 1; k <= 9 && ok; ++k) {
                        const int mm = dc ? (k + dc - 1) / dc : 0;
                        const int rs = r + dr * mm, cs = side ? 29 + k - dc * mm : -k + dc * mm;
                        bool chain = dr && rs < 20 && cs >= 0 && cs < 30;
                        for (int j = 0; j < mm && chain; ++j) chain = drow[r + dr * j];
                        if (chain) {
                            v[k] = (kind[rs][cs] & kInk) ? ent[rs][cs] : kNoTile;
                        } else if (k == 1) {
                            // the first cell out: from the edge cell and the one inside it
                            ok = ramp_next(ent[r][side ? 28 : 1], v[0], &v[1]);
                        } else {
                            ok = k >= 2 && ramp_next(v[k - 2], v[k - 1], &v[k]);
                        }
                    }
                    if (!ok) {
                        if (std::getenv("M3DBG_LAT"))
                            std::fprintf(stderr, "[lat] f%llu bg%d side%d row%d uncovered diag %d,%d pg %d v %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X\n",
                                         frame_, bg, side, r, dr, dc, int(pg[r].L), v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
                        all = false;
                        continue;
                    }
                    for (int k = 1; k <= 9; ++k) eff_marg_[bg][side][r][k - 1] = v[k];
                    eff_mok_[bg][side][r] = 1;
                }
                if (!all)
                    for (int r = 0; r < 20; ++r) { rp[r] = 0; eff_mok_[bg][side][r] = 0; }            }
            for (int r = 0; r < 20; ++r)
                for (int c = 0; c < 30; ++c) eff_map_[bg][r][c] = (kind[r][c] & kInk) ? ent[r][c] : kNoTile;
            {
                static const bool period_px = [] { const char* v = std::getenv("MOTHER3_WS_EFFECT_PERIODPX"); return !(v && *v == '0'); }();
                const int la = last_battle_animation();
                // the spells checked one by one (PK Love beta, the Masked Man's PK Love);
                // MOTHER3_WS_PERIODPX_ALL=1: every spell (test sweep)
                static const bool all_px = [] { const char* v = std::getenv("MOTHER3_WS_PERIODPX_ALL"); return v && *v == '1'; }();
                auto px_spell = [](int a) {
                    switch (a) {
                    case 5: case 6: case 7: case 8: case 145:       // PK Love alpha, beta, gamma, omega, the Masked Man's PK Love
                    case 10: case 125: case 22: case 23:            // PK Fire beta, ShieldKiller, PK Starstorm, PK Ground
                    case 79: case 80: case 82: case 83: case 84: case 85:   // the monsters' PK (hexagon edges to their vertex)
                    case 142: case 143: case 146:                   // NK Cyborg's beam / bolt, the Masked Man's bolt
                    case 118: case 119: case 120:                   // whirlpools
                    case 42: case 43: case 61: case 62:             // attack / defence up / down stripes
                        return true;
                    default: return false;
                    }
                };
                if (period_px && (px_spell(la) || (all_px && la >= 5))) synth_period(m, bg, cnt, ent);
                if (bg == 1 && wave_tail_ >= 0) dot_wave_place(bg, wave_tail_);
                else if ((la == 25 || la == 29) && !(stats_.effect_fill >> bg & 1)) dot_wave(m, bg, ent);   // Life Up, heal
            }
            switch (last_battle_animation()) {   // line effects: traced pixel by pixel (synth_lines)
            case 42: case 43: case 61: case 62: case 6: case 145: case 9: case 10: case 79: case 80: case 82: case 83: case 84: case 85:
            case 142: case 143: case 146: case 52:
                if (lines_on()) synth_lines(m, bg, cnt, ent);
                break;
            default:
                break;
            }
        }
        eff_edges_ |= 1u << bg;
    }
    crossed_tail();
    if (debug_) {
        const unsigned sig = eff_edges_ | (stats_.effect_fill << 2) | (unsigned(stats_.effect_bands) << 4);
        if (sig != eff_sig_ && eff_logs_ < 400) {
            ++eff_logs_;
            std::fprintf(stderr, "[mother3:battle] debug: effect layers=%u fill=%u bands=%d frame=%llu\n", eff_edges_,
                         stats_.effect_fill, stats_.effect_bands, frame_);
        }
        eff_sig_ = sig;
    }
    const int box_bottom = mode_ == Mode::Box ? stats_.box_rows * 8 : mode_ == Mode::Strip ? 24 : 0;
    top_end_ = mode_ == Mode::Box ? std::max(kTopEnd, stats_.box_rows * 8 + 8)
             : mode_ == Mode::Strip ? kTopEnd : 0;
    if (top_end_ > first_world * 8) top_end_ = std::max(box_bottom, first_world * 8);
}

// ---- List hold -------------------------------------------------------------
// The battle's list menus (items, PSI, skills) draw their texts over several
// frames: a redraw (every cursor move with a description, a page scroll, the
// list opening) re-renders the glyph tiles of BG0 into the same map cells
// over 2-3 frames (measured, desc_saved + DOWN: the right column's last entry
// loses its second word and the description shows its new first line over
// the old second one for a frame), the opening draws the list's text one or
// two frames before its box (over the command icons and the label box), the
// closing erases the texts glyph by glyph and redraws an empty box. Natively
// these frames show at 240x160 too (with the description on); laid out for a
// wider screen they blink. The game writes these tiles while the frame is
// being composed (its main loop runs from the top of the picture: a change
// to the list's first line shows on the frame whose start still had the old
// tiles), so the decision is taken when the frame is latched (VBlank,
// gba::g_ws_hud_hold_provider): when the HUD's BG0/BG1 (maps and the tiles
// they show) differ from the last latch, the frame may show a half-drawn
// HUD, and while a list is involved it shows the HUD of the last frame whose
// HUD did not change instead (that frame's capture, already on screen, over
// this frame's world); the first frame after which nothing changed shows the
// new picture. "A list is involved": a list menu's redraw asked its getter
// since the last latch (the seams, mother3_battle_hooks.cpp), or the last
// unchanged frame showed an open list menu (its object alive, state not
// closed: the closing's frames). At most kMaxHold frames in a row (the
// closing takes 6). MOTHER3_WS_BATTLE_HOLD=0 turns it off.
namespace {
constexpr int kMaxHold = 10;
bool hold_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MOTHER3_WS_BATTLE_HOLD");
        return !(e && *e == '0');
    }();
    return on;
}
}

std::uint64_t BattleView::hud_signature(const ViewMemory& m, unsigned dc) const {
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) { h ^= (v >> (8 * i)) & 0xFFu; h *= 1099511628211ull; }
    };
    mix(dc & 0x0300u);
    for (int bg = 0; bg < 2; ++bg) {
        if (!(dc & (0x100u << bg))) continue;
        const unsigned cnt = m.io16(0x08 + 2 * bg);
        mix(cnt);
        mix(m.io16(0x10 + 4 * bg) | (std::uint32_t(m.io16(0x12 + 4 * bg)) << 16));
        const std::uint32_t screen = ((cnt >> 8) & 31u) * 0x800u;
        for (int r = 0; r < 20; ++r)
            for (int c = 0; c < 30; ++c) {
                const std::uint32_t off = screen + std::uint32_t(r * 32 + c) * 2u;
                const std::uint16_t e = std::uint16_t(m.vram[off] | (m.vram[off + 1] << 8));
                mix(e);
                if (const std::uint8_t* t = tile4(m, cnt, e))
                    for (int i = 0; i < 32; i += 4) mix(t[i] | (t[i + 1] << 8) | (t[i + 2] << 16) | (std::uint32_t(t[i + 3]) << 24));
            }
    }
    return h;
}

bool BattleView::list_open(const ViewMemory& m) const {
    const BattleListNote n = battle_list_note();
    if (!n.count || n.obj < 0x02000000u || n.obj + 0x60u > 0x02040000u) return false;
    return m.u32(n.obj + 0x1Cu) == n.vtable && m.u32(n.obj + n.state_off) != 5u;
}

int BattleView::latch_hold(bool can_hold) {
    stats_.hold = 0;
    if (!active_ || !hold_enabled() || !m_.vram || !m_.io) {
        hud_sig_valid_ = false;
        holding_ = false;
        hold_frames_ = 0;
        stable_list_ = false;
        return 0;
    }
    const ViewMemory& m = m_;
    const BattleListNote n = battle_list_note();
    const bool redraw = n.count != list_redraws_;
    list_redraws_ = n.count;
    const std::uint64_t sig = hud_signature(m, m.io16(0x00));
    const bool changed = hud_sig_valid_ && sig != hud_sig_;
    const bool first = !hud_sig_valid_;
    hud_sig_ = sig;
    hud_sig_valid_ = true;
    if (first) {
        holding_ = false;
        hold_frames_ = 0;
        stable_list_ = list_open(m);
    } else if (!changed) {
        holding_ = false;
        hold_frames_ = 0;
        stable_list_ = redraw || list_open(m);
    } else if (hold_frames_ < kMaxHold && (holding_ || redraw || stable_list_)) {
        holding_ = true;
        ++hold_frames_;
    } else {
        // Too long: the live picture until the HUD settles again.
        holding_ = false;
        hold_frames_ = kMaxHold;
    }
    // Without a kept picture to show (can_hold 0) the frame is live; it then
    // does not become the picture held next (the engine keeps the last one
    // laid out).
    stats_.hold = holding_ && can_hold ? hold_frames_ : 0;
    if (trace_enabled())
        std::fprintf(stderr, "[mother3:battle] trace latch frame=%llu hold=%d changed=%d redraw=%d list=%d can=%d sig=%08x\n",
                     frame_, stats_.hold, changed ? 1 : 0, redraw ? 1 : 0, stable_list_ ? 1 : 0, can_hold ? 1 : 0,
                     unsigned(sig));
    return stats_.hold ? 1 : 0;
}

int BattleView::map_edge(int e) const {
    const int H = height_;
    const int kx[4] = {0, kWindowTop, kWindowBottom, 160};
    const int ky[4] = {0, kWindowTop + ty_, kWindowBottom + by_, std::min(H, 160 + hb_)};
    for (int s = 0; s < 3; ++s) {
        if (e <= kx[s + 1] || s == 2) {
            const int dx = kx[s + 1] - kx[s];
            if (dx <= 0) return ky[s + 1];
            const int num = (e - kx[s]) * (ky[s + 1] - ky[s]);
            return ky[s] + (num >= 0 ? (num + dx / 2) / dx : -((-num + dx / 2) / dx));
        }
    }
    return H;
}

// Row k (0..160) of the owner's table, column col (0 BG2H, 1 BG2V, 2 BG3H, 3 BG3V).
std::uint16_t BattleView::table(int k, int col) const {
    if (k < 0 || k > 160) return 0;
    return m_.u16(owner_ + kRow0 + std::uint32_t(k) * 8u + std::uint32_t(col) * 2u);
}

// A row the game wrote this frame and the HBlank DMA delivers to line k:
// rows start..min(end, 159), an averaged row only between two written direct
// rows (the 0..160 window's row 159 averages row 158 with the never-written
// row 160: a half-value line natively), never row 0 (line 0 shows the
// VBlank-committed scroll of an older generation).
bool BattleView::game_row(int k) const {
    const int start = nom_top_, hi = std::min(nom_bottom_, 159);
    if (k < std::max(start, 1) || k > hi) return false;
    const int last = start + 2 * ((hi - start) / 2);
    return ((k - start) & 1) == 0 || k + 1 <= last;
}

std::uint16_t BattleView::direct(int slot, const Gen& g, int k, int axis) const {
    const Slot& L = slots_[slot];
    const unsigned mul = axis ? L.fv : L.fh;
    const int p = axis ? g.pv : g.pa;
    const unsigned idx = unsigned((p + k) * int(mul)) & 255u;
    const std::uint16_t t = m_.u16((axis ? L.tv : L.th) + idx * 2u);
    return std::uint16_t(t - (axis ? g.y : g.x));
}

void BattleView::gen_row(int slot, const Gen& g, int k, std::uint16_t* h, std::uint16_t* v) const {
    if (((k - g.start) & 1) == 0) {
        *h = direct(slot, g, k, 0);
        *v = direct(slot, g, k, 1);
    } else {
        *h = std::uint16_t((unsigned(direct(slot, g, k - 1, 0)) + direct(slot, g, k + 1, 0)) >> 1);
        *v = std::uint16_t((unsigned(direct(slot, g, k - 1, 1)) + direct(slot, g, k + 1, 1)) >> 1);
    }
}

// The generation whose phases are the accumulators minus `steps` steps and
// whose offsets make direct row `anchor` equal the table's row there.
BattleView::Gen BattleView::gen_at(int slot, int anchor, int steps, int start) const {
    const Slot& L = slots_[slot];
    const std::uint16_t a0 = m_.u16(L.obj + 0xA0), a2 = m_.u16(L.obj + 0xA2);
    Gen t;
    t.start = start;
    t.pa = asr8(std::int16_t(std::uint16_t(a0 - steps * L.spd_h)));
    t.pv = asr8(std::int16_t(std::uint16_t(a2 - steps * L.spd_v)));
    t.x = std::uint16_t(direct(slot, t, anchor, 0) - table(anchor, 2 * slot));
    t.y = std::uint16_t(direct(slot, t, anchor, 1) - table(anchor, 2 * slot + 1));
    return t;
}

// The edge of the window a row continues: 0 the top (rows above the
// window's middle), 1 the bottom.
int BattleView::side_of(int k) const {
    const int hi = std::min(nom_bottom_, 159);
    return 2 * k < nom_top_ + hi ? 0 : 1;
}

// The generation of slot's table in RAM right now near one edge of the
// window (bg_engine.md 6.1): the phases from the accumulators minus one step
// (the generator steps them right after writing), the offsets from the direct
// row at the edge (start, or the last direct row), checked on the 8 direct
// rows next to it. The generator caught running (rows new above its write
// position, accumulators not stepped yet) passes with the unstepped
// accumulators; the edge's own rows decide, so each band continues the
// generation the hardware shows next to it, also in a frame whose table is
// torn (the generator ran mid-picture). Half-written there: false.
bool BattleView::eval(int slot, int side, Gen* g, bool count) {
    constexpr int kChecks = 8;
    const int start = m_.u16(owner_ + 0x34), end = m_.u16(owner_ + 0x36);
    if (start > 158 || end > 160 || end < start + 8) return false;
    const int hi = std::min(end, 159);
    const int last = start + 2 * ((hi - start) / 2);
    const int anchor = side ? last : start, dir = side ? -2 : 2;
    const int col = 2 * slot;
    for (int steps = 1; steps >= 0; --steps) {
        Gen t = gen_at(slot, anchor, steps, start);
        bool ok = true;
        for (int j = 1, k = anchor + dir; j <= kChecks && ok && k >= start && k <= last; ++j, k += dir)
            ok = direct(slot, t, k, 0) == table(k, col) && direct(slot, t, k, 1) == table(k, col + 1);
        if (ok) {
            t.ok = true;
            t.running = steps == 0;
            *g = t;
            if (!steps && count) ++stats_.eval_running;
            return true;
        }
    }
    return false;
}

// The generation to continue slot's rows next to one edge with: the live one,
// else the last good one of this owner and edge (a table caught half-written
// there shows the generation before on the rows below its write position).
bool BattleView::generation(int slot, int side, Gen* g) {
    if (eval(slot, side, g)) {
        held_[slot][side] = *g;
        return true;
    }
    if (held_[slot][side].ok) {
        *g = held_[slot][side];
        ++stats_.eval_held;
        if (debug_ && stats_.eval_held <= 40)
            std::fprintf(stderr, "[mother3:battle] debug: table of bg%d not evaluable at the %s frame=%llu: last "
                         "generation held\n", 2 + slot, side ? "bottom" : "top", frame_);
        return true;
    }
    ++stats_.eval_failures;
    if (stats_.eval_failures <= 16 || (stats_.eval_failures & 255) == 0)
        std::fprintf(stderr, "[mother3:battle] scroll fit failed frame=%llu bg%d %s rows=%d..%d: the band stops at "
                     "the window, failures=%d\n", frame_, 2 + slot, side ? "bottom" : "top", nom_top_, nom_bottom_,
                     stats_.eval_failures);
    return false;
}

// MOTHER3_WS_BATTLE_VERIFY, at the frame start: the generation evaluated from
// the window's first rows against every row the game wrote. A table in flux
// (the generator running right now: new rows above its write position, old
// ones below, the averaged rows of either) is recognised by every row being a
// row of the new generation (accumulators not stepped yet, offsets of the
// first row) or of the old one (stepped, offsets of the last row): torn, not
// counted as rows; a table no generation fits at the top is unevaluable.
void BattleView::verify_table() {
    static int logged = 0;
    for (int s = 0; s < 2; ++s) {
        if (!slots_[s].present) continue;
        Gen g;
        if (!eval(s, 0, &g, false)) {
            ++verify_.unevaluable;
            continue;
        }
        const int start = m_.u16(owner_ + 0x34), end = m_.u16(owner_ + 0x36);
        const int hi = std::min(end, 159);
        const int last = start + 2 * ((hi - start) / 2);
        // The candidates: the new generation (accumulators not stepped yet)
        // and the current one, with the offsets of the first or of the last
        // row; and the generation before each of the first two (its rows
        // linger where the generator has not rewritten them yet, e.g. the
        // averaged rows before its second pass): phases one step back,
        // offsets one scroll step back (BGEngine shake assumed unchanged).
        Gen alt[6] = {gen_at(s, start, 0, start), gen_at(s, start, 1, start), gen_at(s, last, 1, start),
                      gen_at(s, last, 0, start), {}, {}};
        {
            const Slot& L = slots_[s];
            const std::uint32_t bge = m_.u32(0x02001CF0);
            const int shx = std::int16_t(m_.u16(bge + 0x28)), shy = std::int16_t(m_.u16(bge + 0x2A));
            const std::uint16_t a4 = m_.u16(L.obj + 0xA4), a6 = m_.u16(L.obj + 0xA6);
            const std::uint16_t a8 = m_.u16(L.obj + 0xA8), aa = m_.u16(L.obj + 0xAA);
            auto off = [](int sh, std::uint16_t acc) { return int(std::int8_t(std::uint8_t(sh + asr8(std::int16_t(acc))))); };
            for (int i = 0; i < 2; ++i) {
                const int st = i == 0 ? 0 : 1;   // steps of alt[i]
                Gen p = gen_at(s, start, st + 1, start);
                const std::uint16_t u4 = std::uint16_t(a4 - st * a8), u6 = std::uint16_t(a6 - st * aa);
                p.x = std::uint16_t(alt[i].x + off(shx, std::uint16_t(u4 - a8)) - off(shx, u4));
                p.y = std::uint16_t(alt[i].y + off(shy, std::uint16_t(u6 - aa)) - off(shy, u6));
                alt[4 + i] = p;
            }
        }
        long long ok = 0, torn = 0, bad = 0;
        int bad_k = -1;
        std::uint16_t bad_h = 0, bad_v = 0;
        for (int k = start; k <= hi; ++k) {
            if (((k - start) & 1) && k + 1 > last) continue;   // averaged with an unwritten row
            const std::uint16_t th = table(k, 2 * s), tv = table(k, 2 * s + 1);
            std::uint16_t h = 0, v = 0;
            gen_row(s, g, k, &h, &v);
            if (h == th && v == tv) { ++ok; continue; }
            // H and V of a row are separate stores (a row caught between
            // them), an averaged row may average neighbours of either
            // generation: each value of some generation (or such a mean).
            bool any_h = false, any_v = false;
            for (const Gen& a : alt) {
                std::uint16_t h2 = 0, v2 = 0;
                gen_row(s, a, k, &h2, &v2);
                any_h = any_h || h2 == th;
                any_v = any_v || v2 == tv;
                if ((k - start) & 1)
                    for (const Gen& b : alt) {
                        const unsigned mh = (unsigned(direct(s, a, k - 1, 0)) + direct(s, b, k + 1, 0)) >> 1;
                        const unsigned mv = (unsigned(direct(s, a, k - 1, 1)) + direct(s, b, k + 1, 1)) >> 1;
                        any_h = any_h || mh == th;
                        any_v = any_v || mv == tv;
                    }
            }
            if (any_h && any_v) { ++torn; continue; }
            ++bad;
            if (bad_k < 0) { bad_k = k; bad_h = h; bad_v = v; }
        }
        if (!torn && !bad) {
            verify_.rows_ok += ok;
            // A full window (0..160: BBG 0/189-194/201/202/208/239, every BBG
            // after a victory): the game itself writes the rows a 23..140
            // window's extension shows. Extend from rows 24..40 only (the
            // generation anchored there, as for a 23..140 window) and compare
            // with the game's rows 0..22 and 140..158 (159: the half-value row).
            if (start == 0 && hi == 159) {
                const Gen e = gen_at(s, 24, g.running ? 0 : 1, 0);
                bool fits = true;
                for (int k = 26; k <= 40 && fits; k += 2)
                    fits = direct(s, e, k, 0) == table(k, 2 * s) && direct(s, e, k, 1) == table(k, 2 * s + 1);
                if (fits)
                    for (int k = 0; k <= 158; ++k) {
                        if (k == kWindowTop) k = kWindowBottom;
                        std::uint16_t h = 0, v = 0;
                        gen_row(s, e, k, &h, &v);
                        if (h == table(k, 2 * s) && v == table(k, 2 * s + 1)) ++verify_.outer_ok;
                        else ++verify_.outer_bad;
                    }
            }
            continue;
        }
        if (!bad) {
            ++verify_.torn;
            continue;
        }
        verify_.rows_ok += ok;
        verify_.rows_bad += bad + torn;
        if (logged++ < 40) {
            std::fprintf(stderr, "[mother3:battle] verify: %lld rows of bg%d differ from the generator (first: row %d "
                         "table %04x,%04x generator %04x,%04x) frame=%llu bbg=%d rows=%d..%d\n", bad + torn, 2 + s,
                         bad_k, unsigned(table(bad_k, 2 * s)), unsigned(table(bad_k, 2 * s + 1)), unsigned(bad_h),
                         unsigned(bad_v), frame_, bbg_, start, end);
            if (debug_) {
                // Per row: H and V each as the generation of the top ('t'),
                // of alt[0..3] ('0'..'3'), or none ('.').
                char map[2][161] = {};
                for (int k = start; k <= hi; ++k)
                    for (int ax = 0; ax < 2; ++ax) {
                        const std::uint16_t t = table(k, 2 * s + ax);
                        std::uint16_t r[2];
                        gen_row(s, g, k, &r[0], &r[1]);
                        char c = r[ax] == t ? 't' : '.';
                        for (int i = 0; i < 6 && c == '.'; ++i) {
                            gen_row(s, alt[i], k, &r[0], &r[1]);
                            if (r[ax] == t) c = char('0' + i);
                        }
                        map[ax][k - start] = c;
                    }
                const Slot& L = slots_[s];
                std::fprintf(stderr, "[mother3:battle] debug: verify map bg%d A=%04x,%04x,%04x,%04x vel=%04x,%04x "
                             "shake=%04x,%04x g=%d,%d,%04x,%04x%s\n  H %s\n  V %s\n", 2 + s, unsigned(m_.u16(L.obj + 0xA0)),
                             unsigned(m_.u16(L.obj + 0xA2)), unsigned(m_.u16(L.obj + 0xA4)),
                             unsigned(m_.u16(L.obj + 0xA6)), unsigned(m_.u16(L.obj + 0xA8)),
                             unsigned(m_.u16(L.obj + 0xAA)), unsigned(m_.u16(m_.u32(0x02001CF0) + 0x28)),
                             unsigned(m_.u16(m_.u32(0x02001CF0) + 0x2A)), g.pa, g.pv, unsigned(g.x), unsigned(g.y),
                             g.running ? " running" : "", map[0], map[1]);
            }
        }
    }
}

// MOTHER3_WS_BATTLE_VERIFY, per composed scanline row: the seams (see Verify).
void BattleView::verify_row(int y, bool hardware) {
    for (int s = 0; s < 2; ++s) {
        if (!slots_[s].present) continue;
        if (hardware) {
            const std::uint32_t t = table(y, 2 * s) | (std::uint32_t(table(y, 2 * s + 1)) << 16);
            if (y == first_hw_ && top_pred_ok_[s]) {
                if (top_pred_[s] == t) ++verify_.top_ok; else ++verify_.top_break;
                top_pred_ok_[s] = false;
            }
            if (y == last_hw_) {
                bottom_seen_[s] = t;
                bottom_seen_ok_[s] = true;
            }
            continue;
        }
        ++verify_.generated;
        const bool pred_top = first_hw_ >= 0 && y == first_hw_ - 1;
        const bool check_bottom = last_hw_ >= 0 && y == last_hw_ + 1 && bottom_seen_ok_[s];
        if (!pred_top && !check_bottom) continue;
        // What line() composes this row with: the live evaluation, else the
        // held one (no side effects here).
        const int side = side_of(y);
        Gen g;
        if (!eval(s, side, &g, false)) {
            if (!held_[s][side].ok) continue;
            g = held_[s][side];
        }
        std::uint16_t h = 0, v = 0;
        if (pred_top) {
            gen_row(s, g, y + 1, &h, &v);
            top_pred_[s] = h | (std::uint32_t(v) << 16);
            top_pred_ok_[s] = true;
        }
        if (check_bottom) {
            gen_row(s, g, y - 1, &h, &v);
            if ((h | (std::uint32_t(v) << 16)) == bottom_seen_[s]) ++verify_.bottom_ok; else ++verify_.bottom_break;
            bottom_seen_ok_[s] = false;
        }
    }
}

int BattleView::line(int y, int full_render, gba::WsLineOverride* out) {
    row_y_ = y;
    row_band_ = false;
    if (!active_ || !out || scene_ == Scene::Blank) return 0;
    if (debug_ && scene_ == Scene::Table && y >= 0 && y < 160 && !full_render) {
        // Diagnostic: the native line at which the generator rewrote the table.
        std::uint32_t sum = 0;
        for (int k = nom_top_; k <= std::min(nom_bottom_, 159); ++k) {
            const std::uint32_t at = owner_ + kRow0 + std::uint32_t(k) * 8u;
            sum = sum * 31u + m_.u32(at) * 7u + m_.u32(at + 4u);
        }
        if (table_sum_line_ >= 0 && sum != table_sum_) {
            ++stats_.table_changes;
            if (stats_.table_changes <= 40)
                std::fprintf(stderr, "[mother3:battle] debug: table rewritten before line %d frame=%llu\n", y, frame_);
        }
        table_sum_ = sum;
        table_sum_line_ = y;
    }
    const bool in_window = y >= win_y0_ && y < win_y1_ && y >= 0 && y < 160;
    const bool hardware = in_window && game_row(y);
    if (verify_on_ && !full_render && scene_ == Scene::Table) verify_row(y, hardware);
    if (!in_band(y)) return 0;
    out->control_set = 1;
    out->control = std::uint8_t(winin_);
    row_band_ = true;
    // The battle's closing frames: every line shows the scroll registers.
    if (scene_ == Scene::Static) return 1;
    if (hardware && !full_render) return 1;   // the DMA wrote this line's scroll
    // Every other row of the band (above / below the window, the window's
    // rows the game did not write: line 0, the half-value row 159 of a full
    // window, the far edge of a shaken window) takes the generator at row y;
    // a full render (one set of registers for every row) gives the window's
    // rows their table row explicitly.
    out->scroll_mask = 0x0C;
    for (int s = 0; s < 2; ++s) {
        std::uint16_t h = 0, v = 0;   // a missing layer slot: its columns stay 0
        if (hardware) {
            h = table(y, 2 * s);
            v = table(y, 2 * s + 1);
        } else if (slots_[s].present) {
            Gen g;
            if (!generation(s, side_of(y), &g)) {
                // Fail closed: the row as the hardware shows it.
                if (in_window && y >= 1) {
                    out->scroll_mask = 0;
                    return 1;
                }
                out->control_set = 0;
                out->scroll_mask = 0;
                row_band_ = false;
                return 0;
            }
            gen_row(s, g, y, &h, &v);
        }
        out->hofs[2 + s] = h;
        out->vofs[2 + s] = v;
    }
    return 1;
}

// ---- Stripes continued by their own pixel period ----------------------------
// (round 40; the user: PK Love's stripes in widescreen, "precise and
// consistent with the original screen", nothing invented) Straight parallel
// stripes of equal spacing repeat along each row with one period in pixels
// (spacing over the sine of their angle: rarely a whole number of 8-px
// cells, which is why the cell-based repeats never fitted). The period is
// measured on the 48 edge columns of the effect layer (98% of the inked pixels
// equal one period further in); the margin is that edge band shifted by the
// period, pixel for pixel, through host tiles (the layer's own palette and
// blending): seamless by construction. No period: the native cut stays.
// MOTHER3_WS_EFFECT_PERIODPX=0: off.
// (round 42; the user)
// PK Love's X half turned: the stripes lie at 2:1. Each side of the picture is
// two regions split by a line along the stripes: past it the nested corners,
// which repeat by one whole step (32 columns, 8 rows: every pixel), before it
// plain stripes (every pixel equal to the next one along them). The split and
// the steps are searched on the 48 edge columns and must hold for all their
// pixels; a margin pixel then takes the pixel one step further in.
bool BattleView::love_turned(const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], std::uint16_t (*out)[160][72]) {
    constexpr int D = 48;
    for (int side = 0; side < 2; ++side) {
        auto px = [&](int y, int d) { const int x = side ? 239 - d : d; return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
        static std::uint16_t band[160][D + 49];
        for (int y = 0; y < 160; ++y) for (int d = 0; d < D + 49; ++d) band[y][d] = px(y, d);
        // twice the row a pixel's stripe has at the edge: every unlike pixel's
        // lowest and highest, for the plain stripes and for the corners' step
        // (first over a sample of the pixels: most steps end there)
        auto range = [&](int p, int q, int sp, int sq, int* lo, int* hi, bool sample) {
            *lo = INT32_MAX; *hi = INT32_MIN;
            for (int y = 0; y < 160; y += sample ? 5 : 1) {
                if (y + q < 0 || y + q >= 160) continue;
                for (int d = 0; d < D; d += sample ? 4 : 1)
                    if (band[y][d] != band[y + q][d + p]) {
                        const int u = 2 * y - 2 * d * sq / sp;
                        *lo = std::min(*lo, u); *hi = std::max(*hi, u);
                    }
            }
        };
        int ink = 0;
        for (int y = 0; y < 160; ++y) for (int d = 0; d < D; ++d) ink += (px(y, d) & 15) != 0;
        if (ink * 4 < 160 * D || ink * 4 > 160 * D * 3) return false;      // stripes: about as much ink as gap
        int best = 0, sp = 0, sq = 0, tp = 0, tq = 0, split = 0;
        bool corners_first = false;
        for (const auto& S : {std::pair<int, int>{2, 1}, {2, -1}, {1, 2}, {1, -2}}) {
            int slo, shi;
            range(S.first, S.second, S.first, S.second, &slo, &shi, false);
            if (shi > 400 - 8 && slo < -96 + 8) continue;
            for (int p = 24; p <= 48; ++p)
                for (int q = -16; q <= 16; ++q) {
                    if (!q) continue;
                    int clo, chi;
                    range(p, q, S.first, S.second, &clo, &chi, true);
                    if (std::min(clo, 800) - std::max(shi, -400) <= best && std::min(slo, 800) - std::max(chi, -400) <= best) continue;
                    range(p, q, S.first, S.second, &clo, &chi, false);
                    // corners above the split: their unlike pixels all at or past it, the stripes' all before it
                    const int a_lo = std::max(shi, -400), a_hi = std::min(clo, 800);
                    if (a_hi - a_lo > best) { best = a_hi - a_lo; sp = S.first; sq = S.second; tp = p; tq = q; split = (a_lo + a_hi) / 2; corners_first = true; }
                    const int b_lo = std::max(chi, -400), b_hi = std::min(slo, 800);
                    if (b_hi - b_lo > best) { best = b_hi - b_lo; sp = S.first; sq = S.second; tp = p; tq = q; split = (b_lo + b_hi) / 2; corners_first = false; }
                }
        }
        if (best < 8 || best > 400) return false;       // no split, or one rule for everything
        for (int k = 1; k <= 72; ++k)
            for (int y = 0; y < 160; ++y) {
                const int u = 2 * y + 2 * k * sq / sp;
                const bool corner = corners_first ? u < split : u > split;
                const int sy = y + (corner ? tq : sq), sd = -k + (corner ? tp : sp);
                if (sy < 0 || sy >= 160) return false;
                out[side][y][k - 1] = sd >= 0 ? px(sy, sd) : out[side][sy][-sd - 1];
            }
    }
    return true;
}
// PK Love alpha's end: an eye that opens. Every picture is the one before it
// moved outward by whole cells (32 or 64 px, the last one also 16 px up and
// down: measured), so what lies past the screen's side now is what the game
// showed at the side just before. The move is found per side: all the ink of
// the 32 edge columns is the kept picture's, that far further in. (The lids
// repeat along themselves: of several moves that fit, the longest, which reads
// the most of the game's own picture.) A bar right across the picture (omega's,
// between the lids) does not move with them: its rows go on level, and what was
// kept on them is left out.
bool BattleView::love_outward(int bg, const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], std::uint16_t (*out)[160][72]) {
    if (!love_kept_ || love_bg_ != bg || frame_ - love_frame_ > 6) return false;
    // the same picture again (frames in between left out): the same margins
    bool same = true;
    for (int y = 0; y < 160 && same; ++y)
        for (int x = 0; x < 240 && same; ++x)
            same = love_pic_[std::size_t(y)][std::size_t(72 + x)] == std::uint16_t(idx[y][x] | (pal[y][x] << 4));
    if (same) {
        for (int y = 0; y < 160; ++y)
            for (int k = 1; k <= 72; ++k) {
                out[0][y][k - 1] = love_pic_[std::size_t(y)][std::size_t(72 - k)];
                out[1][y][k - 1] = love_pic_[std::size_t(y)][std::size_t(311 + k)];
            }
        return true;
    }
    bool level[160];
    for (int y = 0; y < 160; ++y) {
        level[y] = idx[y][0] != 0 && idx[y][239] == idx[y][0] && pal[y][239] == pal[y][0];
        for (int d = 1; d < 64 && level[y]; ++d)     // the same in from both sides (a hexagon may sit at its middle)
            level[y] = idx[y][d] == idx[y][0] && pal[y][d] == pal[y][0] && idx[y][239 - d] == idx[y][0] && pal[y][239 - d] == pal[y][0];
    }
    for (int y = 0; y < 160;) {     // a bar is 8 rows or more: a lid's own level stretch is not one
        int e = y;
        while (e < 160 && level[e] == level[y]) ++e;
        if (e - y < 8) std::fill(level + y, level + e, false);
        y = e;
    }
    for (int side = 0; side < 2; ++side) {
        auto px = [&](int y, int d) { const int x = side ? 239 - d : d; return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
        // the kept picture v rows nearer the middle (each half from itself), d columns in
        auto was = [&](int y, int v, int d) {
            const int sy = y < 80 ? y + v : y - v;
            if ((sy < 80) != (y < 80) || d < -72 || level[sy]) return std::uint16_t(0);
            return love_pic_[std::size_t(sy)][std::size_t(side ? 72 + 239 - d : 72 + d)];
        };
        int move = 0, up = 0;
        for (int s = 96; s >= 8 && !move; s -= 8)
            for (int v = 0; v <= 32 && !move; v += 8) {
                int ink = 0;
                bool ok = true;
                for (int y = 0; y < 160 && ok; ++y)
                    for (int d = 0; d < 32 && ok && !level[y]; ++d) {
                        const std::uint16_t a = px(y, d);
                        if (!(a & 15)) continue;
                        ++ink;
                        ok = a == was(y, v, d + s);
                    }
                if (ok && ink >= 200) { move = s; up = v; }
            }
        if (!move) return false;
        for (int y = 0; y < 160; ++y)
            for (int k = 1; k <= 72; ++k) out[side][y][k - 1] = level[y] ? px(y, 0) : was(y, up, move - k);
    }
    return true;
}
// PK Love beta's cluster of hexagons reaches 9 px past both sides for two
// pictures: the outer hexagon's corner is cut off. Its two edges cross the
// side at 45 degrees; each goes on along itself (as it does for the 7
// columns before the side, pixel for pixel) until they meet in the corner.
bool BattleView::love_tips(const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], std::uint16_t (*out)[160][72]) {
    for (int side = 0; side < 2; ++side) {
        auto px = [&](int y, int d) { const int x = side ? 239 - d : d; return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
        int lo = 160, hi = -1;
        for (int y = 0; y < 160; ++y)
            if (px(y, 0) & 15) { lo = std::min(lo, y); hi = std::max(hi, y); }
        const int h = hi - lo + 1;
        if (h < 8 || h > 40 || lo < 12 || hi > 147) return false;
        const int mid2 = lo + hi;
        for (int y = lo - 2; y <= hi + 2; ++y) {
            if (2 * y == mid2) continue;
            for (int d = 1; d <= 7; ++d)
                if (px(2 * y < mid2 ? y - d : y + d, d) != px(y, 0)) return false;
        }
        for (int y = 0; y < 160; ++y)
            for (int k = 1; k <= 72; ++k) {
                const int sy = 2 * y < mid2 ? y - k : y + k;
                out[side][y][k - 1] = sy >= lo && sy <= hi ? px(sy, 0) : std::uint16_t(0);
            }
    }
    return true;
}
void BattleView::love_keep(int bg, const std::uint8_t (*idx)[240], const std::uint8_t (*pal)[240], const std::uint16_t (*margins)[160][72], bool shown) {
    love_kept_ = shown;
    love_bg_ = bg;
    love_frame_ = frame_;
    if (!shown) return;
    for (int y = 0; y < 160; ++y) {
        auto& row = love_pic_[std::size_t(y)];
        for (int x = 0; x < 240; ++x) row[std::size_t(72 + x)] = std::uint16_t(idx[y][x] | (pal[y][x] << 4));
        for (int k = 1; k <= 72; ++k) {
            row[std::size_t(72 - k)] = margins[0][y][k - 1];
            row[std::size_t(311 + k)] = margins[1][y][k - 1];
        }
    }
}

// ---- Whirlpools (round 44) ----------------------------------------------------
// Animations 118-120 (every enemy's whirlwind, waterspout and electromagnetic
// pulse) turn one square spiral of four arms, one colour, through four pictures.
// The game draws only its 240x160 middle: past the picture's sides the corners
// were missing and single arms ran on alone. Its geometry is exact in the
// game's own pixels: on each of the four sides the arms are bands at a fixed
// step, and each band runs from the ring inside it on one side to the ring
// outside it on the next. A picture that equals one of the four turns in its 24
// columns next to both edges (one of them has 8 stray pixels at two corners'
// tips) is drawn on over the whole output by that turn's own bands; any other
// (the small ones it grows from, clear at the edges) has nothing outside.
// MOTHER3_WS_WHIRLPOOL=0: off.
namespace {
// outward distance of the right side (a x + b y - c, doubled to stay whole),
// then the top's; the rings' widths and outer distances (the innermost one that
// reaches the picture's edges first, a step apart from the third on)
struct WhirlTurn { int ra, rb, rc, ta, tb, tc, rw, tw, r[3], t[3], step, core; };
constexpr WhirlTurn kWhirl[4] = {{2, 0, 239, 0, -2, -159, 20, 20, {88, 152, 216}, {88, 152, 216}, 64, 40},
                                 {4, 2, 637, 2, -4, -79, 46, 48, {190, 334, 478}, {192, 336, 480}, 144, 90},
                                 {2, 2, 398, 2, -2, 80, 30, 30, {125, 217, 317}, {125, 217, 317}, 92, 56},
                                 {4, -2, 319, -2, -4, -557, 48, 48, {208, 352, 496}, {208, 352, 496}, 144, 90}};
bool whirl_ink(const WhirlTurn& q, int x, int y) {
    const int ur = q.ra * x + q.rb * y - q.rc, ut = q.ta * x + q.tb * y - q.tc;
    auto ring = [&](const int* f, int k) { return k < 0 ? q.core : k < 3 ? f[k] : f[2] + (k - 2) * q.step; };
    // (right, top, left, bottom: each arm goes on outwards in this order)
    for (int s = 0; s < 4; ++s) {
        const int u = s == 0 ? ur : s == 1 ? ut : s == 2 ? -ur : -ut;
        const int v = s == 0 ? ut : s == 1 ? -ur : s == 2 ? -ut : ur;
        const int* a = s & 1 ? q.t : q.r;
        const int* b = s & 1 ? q.r : q.t;
        // the ring this distance falls in
        const int k = u < a[0] ? 0 : u < a[1] ? 1 : u < a[2] ? 2 : (u - a[2]) / q.step + 3;
        if (u > ring(a, k) - (s & 1 ? q.tw : q.rw) && v < ring(b, k + 1) && v > -ring(b, k - 1)) return true;
    }
    return false;
}
}

// ---- The Masked Man's bolt (round 44) -----------------------------------------
// Animation 146 (and 205, the same pictures in yellow, which no attack uses) is
// 38 pictures of two crossed bundles of stripes, cut at 240x160. Measured on the
// game's own pictures, one rule gives every one of them (0 to 8 pixels of 38400
// off, stray ones of the artist's):
//  - opening (17): a pixel is lit when it is on a stripe of either bundle. From
//    a bundle's outer end inwards the stripes sit at a fixed step (10 px at 45
//    degrees, 8 upright, 16 half units at the two others) and are 1, 2, 3 ...
//    px wide until they close up into the solid middle;
//  - closing (21): lit by the distance to the nearer of the two axes: dark
//    around the cross, then stripes 1, 2 ... 6 px wide at a step of 7, then
//    solid; every picture (2 frames) starts them 8 px farther out.
// The output outside the native picture is drawn by that rule, only while the
// native picture equals it. The game stops when the stripes leave its 240 px;
// the ones still in the margins go on out at the same pace (as the dots of
// dot_wave_tail do). MOTHER3_WS_CROSSED=0: off.
namespace {
struct CrossedPic { int turn, e[4]; };   // outer ends: bundle 1 / 2 where the two distances have the same sign, where opposite
constexpr CrossedPic kCrossed[17] = {
    {2, {7, 7, 7, 7}},         {3, {27, 27, 27, 27}},     {0, {21, 21, 21, 21}},     {1, {59, 59, 59, 59}},
    {2, {47, 47, 47, 47}},     {3, {91, 91, 91, 91}},     {0, {53, 53, 53, 53}},     {1, {123, 123, 123, 123}},
    {2, {107, 107, 107, 107}}, {3, {155, 155, 155, 155}}, {0, {77, 77, 77, 77}},     {1, {195, 179, 179, 195}},
    {2, {147, 147, 147, 147}}, {3, {219, 227, 211, 227}}, {0, {117, 117, 117, 117}}, {1, {259, 267, 259, 267}},
    {2, {187, 187, 187, 187}}};
constexpr int kCrossedOpen = 17, kCrossedAll = 38, kClosingFirst = -41, kClosingStep = 8;
// Doubled signed distances to the two axes, per turn: a x + b y + c.
struct CrossedAxes { int a1, b1, c1, a2, b2, c2, step, unit; };
constexpr CrossedAxes kCrossedAxes[4] = {{2, 0, -239, 0, 2, -159, 8, 1},
                                         {4, 2, -637, 2, -4, 79, 16, 2},
                                         {2, 2, -398, 2, -2, -80, 10, 1},
                                         {4, -2, -319, 2, 4, -557, 16, 2}};
int crossed_turn(int pic) { return pic < kCrossedOpen ? kCrossed[pic].turn : 2; }
bool crossed_open_ink(const CrossedAxes& ax, int e, int v) {
    const int s = e - 1 - v;
    return s >= 0 && s % ax.step < (s / ax.step + 1) * ax.unit;
}
bool crossed_close_ink(int start, int v) {
    const int t = v - start;
    return t >= 0 && t % 7 < t / 7 + 1;
}
bool crossed_on() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_CROSSED"); return !(e && *e == '0'); }();
    return on;
}
}

void BattleView::crossed_profile() {
    const int n = int(crossed_ink_[0].size());
    if (crossed_.pic < kCrossedOpen) {
        const auto& p = kCrossed[crossed_.pic];
        for (int i = 0; i < 4; ++i)
            for (int v = 0; v < n; ++v) crossed_ink_[std::size_t(i)][std::size_t(v)] = crossed_open_ink(kCrossedAxes[p.turn], p.e[i], v);
    } else {
        for (int v = 0; v < n; ++v) crossed_ink_[0][std::size_t(v)] = crossed_close_ink(crossed_.step, v);
    }
}

bool BattleView::crossed_match(const ViewMemory& m, int bg, unsigned cnt, const std::uint16_t (*ent)[30]) {
    const int la = last_battle_animation();
    static const bool whirl_on = [] { const char* e = std::getenv("MOTHER3_WS_WHIRLPOOL"); return !(e && *e == '0'); }();
    const bool whirl = whirl_on && la >= 118 && la <= 120;
    if (!whirl && (!crossed_on() || (la != 146 && la != 205))) return false;
    static std::uint8_t lit[160][240];
    std::uint64_t h = 1469598103934665603ull;
    int ink = -1, n = 0;
    for (int r = 0; r < 20; ++r)
        for (int c = 0; c < 30; ++c) {
            const std::uint16_t e = ent[r][c];
            const std::uint8_t* tp = tile4(m, cnt, e);
            const bool hf = e & 0x0400u, vf = e & 0x0800u;
            for (int y = 0; y < 8; ++y) {
                std::uint32_t bits = 0;
                for (int x = 0; x < 8; ++x) {
                    const int sx = hf ? 7 - x : x, sy = vf ? 7 - y : y;
                    const int v = tp ? (tp[sy * 4 + sx / 2] >> (4 * (sx & 1))) & 15 : 0;
                    lit[r * 8 + y][c * 8 + x] = v != 0;
                    if (!v) continue;
                    ++n;
                    bits |= 1u << x;
                    const int k = int(e >> 12) * 16 + v;
                    if (ink < 0) ink = k;
                    else if (ink != k) return false;   // more than one colour: not this figure
                }
                h = (h ^ bits) * 1099511628211ull;
            }
        }
    if (!n || n == 160 * 240) return false;   // blank, or the full flash (the fill rule)
    if (whirl) {
        if (h != crossed_.hash || crossed_.whirl < 0 || frame_ > crossed_.seen + 4) {
            crossed_.whirl = -1;
            crossed_.hash = h;
            for (int k = 0; k < 4 && crossed_.whirl < 0; ++k) {
                int bad = 0;
                for (int y = 0; y < 160 && bad <= 8; ++y)
                    for (int d = 0; d < 48; ++d) {
                        const int x = d < 24 ? d : 216 + d - 24;
                        bad += (lit[y][x] != 0) != whirl_ink(kWhirl[k], x, y);
                    }
                if (bad <= 8) crossed_.whirl = k;
            }
        }
        crossed_.pic = -1;
        crossed_.seen = frame_;
        if (crossed_.whirl < 0) return false;
        crossed_.priority = std::uint8_t(cnt & 3u);
        crossed_.color = m.pal ? std::uint16_t((m.pal[ink * 2] | (m.pal[ink * 2 + 1] << 8)) & 0x7FFF) : std::uint16_t(0x8000);
        crossed_.on = true;
        return true;
    }
    crossed_.whirl = -1;
    const bool same = crossed_.pic >= 0 && h == crossed_.hash && frame_ <= crossed_.seen + 4;
    if (!same) {
        auto wrong = [&](int pic) {
            const auto& ax = kCrossedAxes[crossed_turn(pic)];
            int bad = 0;
            for (int i = 0; i < 160 && bad <= 8; ++i) {
                const int y = i * 7 % 160;   // scattered rows: another picture is told apart at once
                int q1 = ax.b1 * y + ax.c1, q2 = ax.b2 * y + ax.c2;
                for (int x = 0; x < 240; ++x, q1 += ax.a1, q2 += ax.a2) {
                    const int v1 = std::abs(q1) >> 1, v2 = std::abs(q2) >> 1;
                    bool on;
                    if (pic < kCrossedOpen) {
                        const int* e = kCrossed[pic].e + ((q1 < 0) != (q2 < 0) ? 2 : 0);
                        on = crossed_open_ink(ax, e[0], v1) || crossed_open_ink(ax, e[1], v2);
                    } else {
                        on = crossed_close_ink(kClosingFirst + kClosingStep * (pic - kCrossedOpen), std::min(v1, v2));
                    }
                    bad += on != (lit[y][x] != 0);
                }
            }
            return bad;
        };
        int found = -1;
        for (int i = 0; i < kCrossedAll && found < 0; ++i) {
            const int pic = (std::max(crossed_.pic, 0) + i) % kCrossedAll;   // the next one is the usual answer
            if (wrong(pic) <= 8) found = pic;
        }
        if (found < 0) return false;
        crossed_.pic = found;
        crossed_.step = kClosingFirst + kClosingStep * (found - kCrossedOpen);
        crossed_.hash = h;
        crossed_.born = frame_;
        crossed_profile();
    }
    crossed_.seen = frame_;
    crossed_.priority = std::uint8_t(cnt & 3u);
    crossed_.color = m.pal ? std::uint16_t((m.pal[ink * 2] | (m.pal[ink * 2 + 1] << 8)) & 0x7FFF) : std::uint16_t(0x8000);
    crossed_.on = true;
    return true;
}

// The closing stripes that are still in the margins once the game's have left
// the native picture.
void BattleView::crossed_tail() {
    if (crossed_.on || crossed_.pic < kCrossedAll - 3) return;
    const int la = last_battle_animation();
    const int now = kClosingFirst + kClosingStep * (crossed_.pic - kCrossedOpen) +
                    kClosingStep * int(std::min<unsigned long long>((frame_ - crossed_.born) / 2, 100));
    if ((la != 146 && la != 205) || frame_ < crossed_.born || now > 120 + std::max(def_left_, width_ - 240 - def_left_)) {
        crossed_.pic = -1;
        return;
    }
    if (now != crossed_.step) { crossed_.step = now; crossed_profile(); }
    crossed_.on = true;
}

const gba::WsMarginObjPixel* BattleView::effect_row(int y, int* left, int* width) {
    if (!active_ || !crossed_.on || width_ <= 0) return nullptr;
    crossed_row_.assign(std::size_t(width_), gba::WsMarginObjPixel{});
    *left = -def_left_;
    *width = width_;
    if (crossed_.whirl >= 0) {
        for (int i = 0; i < width_; ++i) {
            const int x = i - def_left_;
            if (y >= 0 && y < 160 && x >= 0 && x < 240) { i += 239 - x; continue; }
            if (whirl_ink(kWhirl[crossed_.whirl], x, y)) crossed_row_[std::size_t(i)] = {crossed_.color, crossed_.priority, 126};
        }
        return crossed_row_.data();
    }
    const auto& ax = kCrossedAxes[crossed_turn(crossed_.pic)];
    const bool open = crossed_.pic < kCrossedOpen, native_row = y >= 0 && y < 160;
    const int last = int(crossed_ink_[0].size()) - 1;
    for (int i = 0; i < width_; ++i) {
        const int x = i - def_left_;
        if (native_row && x >= 0 && x < 240) { i += 239 - x; continue; }
        const int q1 = ax.a1 * x + ax.b1 * y + ax.c1, q2 = ax.a2 * x + ax.b2 * y + ax.c2;
        const int v1 = std::min(std::abs(q1) >> 1, last), v2 = std::min(std::abs(q2) >> 1, last);
        bool on;
        if (open) {
            const std::size_t k = (q1 < 0) != (q2 < 0) ? 2 : 0;
            on = crossed_ink_[k][std::size_t(v1)] || crossed_ink_[k + 1][std::size_t(v2)];
        } else {
            on = crossed_ink_[0][std::size_t(std::min(v1, v2))] != 0;
        }
        if (!on) continue;
        auto& p = crossed_row_[std::size_t(i)];
        p.color = crossed_.color;
        p.priority = crossed_.priority;
        p.order = 126;
    }
    return crossed_row_.data();
}

// The native picture of an effect layer counted from one side's edge inwards,
// a byte per pixel (colour | bank << 4), whole and split in even / odd columns.
namespace {
struct BandRows { std::uint8_t all[160][256]; std::uint8_t half[2][160][128]; };
// n += the places of the two runs where either is inked, bad += those that differ
// (count: a multiple of 8, both runs readable that far)
void band_compare(const std::uint8_t* a, const std::uint8_t* b, int count, int* n, int* bad) {
#if defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128(), low = _mm_set1_epi8(15), one = _mm_set1_epi8(1);
    __m128i sn = zero, sb = zero;
    for (int i = 0; i < count; i += 16) {
        const bool whole = count - i >= 16;
        const __m128i va = whole ? _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)) : _mm_loadl_epi64(reinterpret_cast<const __m128i*>(a + i));
        const __m128i vb = whole ? _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i)) : _mm_loadl_epi64(reinterpret_cast<const __m128i*>(b + i));
        const __m128i clear = _mm_cmpeq_epi8(_mm_and_si128(_mm_or_si128(va, vb), low), zero);
        const __m128i same = _mm_cmpeq_epi8(va, vb);
        sn = _mm_add_epi64(sn, _mm_sad_epu8(_mm_andnot_si128(clear, one), zero));
        sb = _mm_add_epi64(sb, _mm_sad_epu8(_mm_andnot_si128(_mm_or_si128(clear, same), one), zero));
    }
    *n += _mm_cvtsi128_si32(sn) + _mm_cvtsi128_si32(_mm_srli_si128(sn, 8));
    *bad += _mm_cvtsi128_si32(sb) + _mm_cvtsi128_si32(_mm_srli_si128(sb, 8));
    // (8 bytes loaded: the upper half is zero in both, clear)
#else
    for (int i = 0; i < count; ++i) {
        if (!((a[i] | b[i]) & 15)) continue;
        ++*n;
        *bad += a[i] != b[i];
    }
#endif
}
}

void BattleView::synth_period(const ViewMemory& m, int bg, unsigned cnt, const std::uint16_t (*ent)[30]) {
    static std::vector<std::uint16_t> stripe_core[2];   // a stripe profile seen whole (attack / defence up / down)
    static int stripe_core_c[2];
    if (last_battle_animation() != lib_anim_) {   // shapes of another effect: forget them
        lib_anim_ = last_battle_animation();
        shape_lib_.clear();
        stripe_core[0].clear();
        stripe_core[1].clear();
    }
    static std::uint8_t idx[160][240], pal[160][240];
    for (int r = 0; r < 20; ++r)
        for (int c = 0; c < 30; ++c) {
            const std::uint16_t e = ent[r][c];
            const std::uint8_t* tp = tile4(m, cnt, e);
            const bool hf = e & 0x0400u, vf = e & 0x0800u;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const int sx = hf ? 7 - x : x, sy = vf ? 7 - y : y;
                    const std::uint8_t v = tp ? std::uint8_t((tp[sy * 4 + sx / 2] >> (4 * (sx & 1))) & 15) : 0;
                    idx[r * 8 + y][c * 8 + x] = v;
                    pal[r * 8 + y][c * 8 + x] = v ? std::uint8_t(e >> 12) : 0;
                }
        }
    // the same edge bands as last frame (PK Love holds each picture for 2-3
    // frames): the same margins, no new search
    {
        std::uint64_t h = 1469598103934665603ull;
        for (int y = 0; y < 160; ++y)
            for (int d = 0; d < 112; ++d) {
                const int x = d < 56 ? d : 239 - (d - 56);
                h = (h ^ std::uint64_t(idx[y][x] | (pal[y][x] << 4))) * 1099511628211ull;
            }
        // the point symmetry needs the whole picture: fold in a sparse sample
        for (int y = 0; y < 160; y += 3)
            for (int x = 56; x < 184; x += 3) h = (h ^ std::uint64_t(idx[y][x] | (pal[y][x] << 4))) * 1099511628211ull;
        if (h == pc_hash_[bg] && frame_ == pc_frame_[bg] + 1) {
            pc_frame_[bg] = frame_;
            if (love_bg_ == bg) love_frame_ = frame_;
            pt_on_[bg] = pc_on_[bg];
            return;
        }
        pc_hash_[bg] = h;
        pc_frame_[bg] = frame_;
    }    bool any = false;
    static std::uint16_t mpxs[2][160][72];
    static bool knowns[2][160][72];
    int side_nv[2] = {};
    auto build_tiles = [&](bool show) {
        bool any = false;
        for (int side = 0; side < 2; ++side) {
            const auto& mpx = mpxs[side];
            for (int r = 0; r < 20; ++r)
                for (int j = 0; j < 9; ++j) {
                    const int slot = ((bg * 2 + side) * 20 + r) * 9 + j;
                    if (!show) { pt_ent_[bg][side][r][j] = kNoTile; continue; }
                    std::uint8_t* out = pt_bank_.data() + std::size_t(slot) * 32;
                    int count[16] = {};
                    bool inked = false;
                    for (int py = 0; py < 8; ++py)
                        for (int pxl = 0; pxl < 8; ++pxl) {
                            // margin pixel k out from the edge (1..72)
                            const int k = side ? j * 8 + pxl + 1 : j * 8 + 8 - pxl;
                            const std::uint16_t s = mpx[r * 8 + py][k - 1];
                            const std::uint8_t v = std::uint8_t(s & 15);
                            if (v) { inked = true; ++count[(s >> 4) & 15]; }
                            std::uint8_t& b = out[py * 4 + pxl / 2];
                            if (pxl & 1) b = std::uint8_t((b & 0x0F) | (v << 4));
                            else b = std::uint8_t((b & 0xF0) | v);
                        }
                    int pb = 0;
                    for (int i = 1; i < 16; ++i) if (count[i] > count[pb]) pb = i;
                    pt_ent_[bg][side][r][j] = inked ? std::uint16_t((pb << 12) | slot) : kNoTile;
                    any |= inked;
                }
        }    pt_on_[bg] = any;
        pc_on_[bg] = any;
    };
    {
        // Parallel stripes (attack / defence up / down): each side's band of
        // the picture is one family of straight stripes, every pixel equal to
        // the next one along them (one row down, dir columns over). A margin
        // pixel takes its stripe from the picture; a stripe the picture never
        // shows (past its corner) takes its mirror about the profile's centre
        // stripe, when the profile is mirror-symmetric wherever it is seen.
        const int la_s = last_battle_animation();
        if (la_s == 205) {
            // Chevrons (BrokenYellow's X): each side's stripes bend on a level
            // axis (A2 = twice its row), the arms at 45 degrees; along a chevron
            // q = d + (|2y - A2| - (A2 & 1)) / 2 is constant. The profile over q:
            // solid by the screen's side, stripes thinning (6 5 4 3 2 1) towards
            // the middle, then clear. A margin pixel takes its chevron from the
            // picture; past the outermost one seen, the solid side's colour when
            // the solid is seen for 24+, or the whole profile (kept from a frame
            // that showed it, solid 24+ to clear 17+) placed where it matches
            // pixel for pixel. Off (205 is not in px_spell): once the X leaves the
            // 240 px the game draws nothing, and the margins' yellow would vanish
            // at once halfway out.
            static std::vector<std::uint16_t> chev_core[2];
            static int chev_anim = -1;
            if (chev_anim != lib_anim_ || frame_ == 0) { chev_anim = lib_anim_; chev_core[0].clear(); chev_core[1].clear(); }
            bool sok = true, sink = false;
            for (int side = 0; side < 2 && sok; ++side) {
                auto px = [&](int y, int d) { const int x = side ? 239 - d : d; return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
                int A2 = -1, best_n = 0;
                for (int a2 = 0; a2 < 320; ++a2) {
                    int n = 0;
                    bool good = true;
                    for (int y = 0; y < 160 && good; ++y) {
                        const int y2 = 2 * y < a2 ? y + 1 : (2 * y > a2 ? y - 1 : -1);
                        if (y2 < 0 || y2 >= 160 || (2 * y2 < a2) != (2 * y < a2) || 2 * y2 == a2) continue;
                        for (int d = 0; d + 1 < 48 && good; ++d) {
                            const std::uint16_t a = px(y, d), b = px(y2, d + 1);
                            if (!(a & 15) && !(b & 15)) continue;
                            ++n;
                            good = a == b;
                        }
                    }
                    if (good && n > best_n) { best_n = n; A2 = a2; }
                }
                // with the whole profile kept, a few pixels of it are enough (it is placed exactly)
                if (A2 < 0 || best_n < (chev_core[side].empty() ? 400 : 8)) { sok = false; break; }
                const int par = A2 & 1;
                auto Q = [&](int y, int d) { return d + (std::abs(2 * y - A2) - par) / 2; };
                constexpr int OFS = 200;
                static std::uint16_t prof[600];
                static bool seen[600];
                for (int i = 0; i < 600; ++i) { prof[i] = 0; seen[i] = false; }
                for (int y = 0; y < 160 && sok; ++y)
                    for (int d = 0; d < 48; ++d) {
                        const int q = Q(y, d) + OFS;
                        const std::uint16_t c = px(y, d);
                        if (seen[q] && prof[q] != c) { sok = false; break; }
                        prof[q] = c;
                        seen[q] = true;
                        sink |= (c & 15) != 0;
                    }
                if (!sok) break;
                int qlo = 600, qhi = -1;
                for (int q = 0; q < 600; ++q) if (seen[q]) { qlo = std::min(qlo, q); qhi = q; }
                int solid = 0;
                while (qlo + solid <= qhi && seen[qlo + solid] && prof[qlo + solid] == prof[qlo] && (prof[qlo] & 15)) ++solid;
                int clear_hi = 0;
                while (qhi - clear_hi >= qlo && seen[qhi - clear_hi] && !(prof[qhi - clear_hi] & 15)) ++clear_hi;
                int band = 0;
                while (qhi - clear_hi - band >= qlo && seen[qhi - clear_hi - band] && (prof[qhi - clear_hi - band] & 15)) ++band;
                auto& core = chev_core[side];
                bool all_seen = true;
                for (int q = qlo; q <= qhi; ++q) all_seen &= seen[q];
                if (core.empty() && all_seen && solid >= 24 && clear_hi >= 17 && band == 1) core.assign(prof + qlo, prof + qhi + 1);
                int core_at = INT32_MIN;
                if (!core.empty()) {
                    int found = 0;
                    const int L = int(core.size());
                    for (int c = qlo - L; c <= qhi + L; ++c) {
                        int inked = 0;
                        bool good = true;
                        for (int q = qlo; q <= qhi && good; ++q) {
                            if (!seen[q]) continue;
                            const std::uint16_t e = q < c ? core[0] : (q - c < L ? core[std::size_t(q - c)] : 0);
                            good = e == prof[q];
                            inked += (e & 15) != 0 && q >= c;
                        }
                        if (good && inked >= 4) { ++found; core_at = c; }
                    }
                    if (found != 1) core_at = INT32_MIN;
                }
                auto& mpx = mpxs[side];
                for (int y = 0; y < 160 && sok; ++y)
                    for (int k = 1; k <= 72; ++k) {
                        const int q = Q(y, -k) + OFS;
                        if (q >= 0 && q < 600 && seen[q]) { mpx[y][k - 1] = prof[q]; continue; }
                        if (core_at != INT32_MIN) {
                            const int L = int(core.size());
                            mpx[y][k - 1] = q < core_at ? core[0] : (q - core_at < L ? core[std::size_t(q - core_at)] : 0);
                            continue;
                        }
                        if (q < qlo && solid >= 24) { mpx[y][k - 1] = prof[qlo]; continue; }
                        sok = false;
                        break;
                    }
                if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[chevron] f%llu side%d axis2 %d n %d solid %d core %d at %d ok %d\n", frame_, side, A2, best_n, solid, int(core.size()), core_at == INT32_MIN ? -9999 : core_at - OFS, int(sok));
            }
            build_tiles(sok && sink);
            return;
        }        if (la_s == 42 || la_s == 43 || la_s == 61 || la_s == 62) {
            bool sok = true, sink = false;
            for (int side = 0; side < 2 && sok; ++side) {
                auto px = [&](int y, int d) { const int x = side ? 239 - d : d; return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
                int dir = 0;
                for (int dd : {1, -1, 2, -2}) {
                    int n = 0, eq = 0;
                    for (int y = 0; y < 159; ++y)
                        for (int d = 0; d < 48; ++d) {
                            const int d2 = d + dd;
                            if (d2 < 0 || d2 >= 48) continue;
                            const std::uint16_t a = px(y, d), b = px(y + 1, d2);
                            if (!(a & 15) && !(b & 15)) continue;
                            ++n;
                            eq += a == b;
                        }
                    if (n >= 400 && eq == n) { dir = dd; break; }
                }
                if (!dir) { if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[stripes] f%llu side%d no direction\n", frame_, side); sok = false; break; }
                // the profile: u = d - dir * y is constant along a stripe
                constexpr int OFS = 400;
                static std::uint16_t prof[800];
                static bool seen[800];
                for (int i = 0; i < 800; ++i) { prof[i] = 0; seen[i] = false; }
                for (int y = 0; y < 160 && sok; ++y)
                    for (int d = 0; d < 48; ++d) {
                        const int u = d - dir * y + OFS;
                        const std::uint16_t v = px(y, d);
                        if (seen[u] && prof[u] != v) { sok = false; break; }
                        prof[u] = v;
                        seen[u] = true;
                        sink |= (v & 15) != 0;
                    }
                if (!sok) break;
                // past the band: stripes further along the top row (u = d there),
                // each the same for its first 16 pixels down its line
                for (int d = 48; d < 120; ++d) {
                    const int u = d + OFS;   // y = 0
                    if (seen[u]) continue;
                    const std::uint16_t v = px(0, d);
                    bool same = true;
                    for (int s = 1; s < 16 && same; ++s) {
                        const int d2 = d + dir * s;
                        if (d2 < 0 || d2 >= 240 || s >= 160) break;
                        same = px(s, d2) == v;
                    }
                    if (!same) break;   // another family from here on
                    prof[u] = v;
                    seen[u] = true;
                }
                // the pattern's outer end: the stripes thin out (13 11 9 7 5 3 1)
                // and stop; a clear run longer than any of its gaps (24) at the
                // outer end of what is seen means nothing lies past it
                int ulo = 800;
                for (int u = 0; u < 800; ++u) if (seen[u]) { ulo = u; break; }
                int clear_lo = 0;
                while (ulo + clear_lo < 800 && seen[ulo + clear_lo] && !(prof[ulo + clear_lo] & 15)) ++clear_lo;
                int uhi = -1;
                for (int u = 799; u >= 0; --u) if (seen[u]) { uhi = u; break; }
                int clear_hi = 0;
                while (uhi - clear_hi >= 0 && seen[uhi - clear_hi] && !(prof[uhi - clear_hi] & 15)) ++clear_hi;
                // the band next to the clear run must be the thinnest (1 px)
                auto band_at = [&](int u0, int step) { int n = 0; while (u0 >= 0 && u0 < 800 && seen[u0] && (prof[u0] & 15)) { ++n; u0 += step; } return n; };
                const bool ends_clear = clear_lo >= 17 && band_at(ulo + clear_lo, 1) == 1;
                const bool ends_clear_hi = clear_hi >= 17 && band_at(uhi - clear_hi, -1) == 1;
                // the centre: twice its u , every pair seen on both sides equal
                int c2 = INT32_MIN, best_pairs = 0;
                for (int c = 2 * ulo; c <= 2 * uhi; ++c) {
                    int inked = 0;
                    bool good = true;
                    for (int u = ulo; u <= uhi && good; ++u) {
                        const int w = c - u;
                        if (w < 0 || w >= 800 || !seen[u] || !seen[w]) continue;
                        good = prof[u] == prof[w];
                        inked += (prof[u] & 15) != 0;
                    }
                    if (good && inked > best_pairs && inked >= 30) { best_pairs = inked; c2 = c; }
                }
                if (std::getenv("M3DBG_LAT")) {
                    std::string sp;
                    int lo = 800, hi = -1;
                    for (int u = 0; u < 800; ++u) if (seen[u]) { lo = std::min(lo, u); hi = std::max(hi, u); }
                    for (int u = lo; u <= hi; ++u) sp += !seen[u] ? '?' : (prof[u] & 15) ? char('a' + ((prof[u] & 15) + (prof[u] >> 4)) % 26) : '.';
                    std::fprintf(stderr, "[prof] f%llu side%d u %d..%d %s\n", frame_, side, lo - OFS, hi - OFS, sp.c_str());
                }
                // the whole profile, once its centre is proven and one end is
                // seen clear: the clear end's half and its mirror
                auto& core = stripe_core[side];
                if (core.empty() && c2 != INT32_MIN && (c2 % 2 == 0) && (ends_clear || ends_clear_hi)) {
                    const int c = c2 / 2;
                    const int R = ends_clear ? c - (ulo + clear_lo) + 17 : (uhi - clear_hi) - c + 17;
                    std::vector<std::uint16_t> cv(std::size_t(2 * R + 1));
                    bool whole = R > 0;
                    for (int i = -R; i <= R && whole; ++i) {
                        const int u = c + i, w = c - i;
                        if (u >= 0 && u < 800 && seen[u]) cv[std::size_t(i + R)] = prof[u];
                        else if (w >= 0 && w < 800 && seen[w]) cv[std::size_t(i + R)] = prof[w];
                        else whole = false;
                    }
                    // both ends of it clear for 17
                    for (int i = 0; i < 17 && whole; ++i) whole = !(cv[std::size_t(i)] & 15) && !(cv[cv.size() - 1 - std::size_t(i)] & 15);
                    if (whole) { core = cv; stripe_core_c[side] = R; }
                }
                // with the whole profile: the one place it lies on what is seen,
                // pixel for pixel (clear past its ends)
                int core_at = INT32_MIN;
                if (!core.empty()) {
                    const int R = stripe_core_c[side];
                    int found = 0;
                    for (int c = ulo - R; c <= uhi + R; ++c) {
                        int inked = 0;
                        bool good = true;
                        for (int u = ulo; u <= uhi && good; ++u) {
                            if (!seen[u]) continue;
                            const int i = u - c + R;
                            const std::uint16_t cvv = (i >= 0 && i < int(core.size())) ? core[std::size_t(i)] : 0;
                            good = cvv == prof[u];
                            inked += (cvv & 15) != 0;
                        }
                        if (good && inked >= 12) { ++found; core_at = c; }
                    }
                    if (found != 1) core_at = INT32_MIN;
                }                auto& mpx = mpxs[side];
                for (int y = 0; y < 160 && sok; ++y)
                    for (int k = 1; k <= 72; ++k) {
                        const int u = -k - dir * y + OFS;
                        if (u >= 0 && u < 800 && seen[u]) { mpx[y][k - 1] = prof[u]; continue; }
                        if (core_at != INT32_MIN) {
                            const int i = u - core_at + stripe_core_c[side];
                            mpx[y][k - 1] = (i >= 0 && i < int(core.size())) ? core[std::size_t(i)] : 0;
                            continue;
                        }
                        const int w = c2 == INT32_MIN ? -1 : c2 - u;
                        if (w >= 0 && w < 800 && seen[w]) { mpx[y][k - 1] = prof[w]; continue; }
                        if (w > uhi && ends_clear_hi) { mpx[y][k - 1] = 0; continue; }   // the mirror of the clear past the far end
                        if (ends_clear && u < ulo) { mpx[y][k - 1] = 0; continue; }
                        sok = false;
                        break;
                    }
                if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[stripes] f%llu side%d dir %d centre %d pairs %d ok %d\n", frame_, side, dir, c2 == INT32_MIN ? -9999 : c2 - 2 * OFS, best_pairs, int(sok));
            }
            build_tiles(sok && sink);
            return;
        }
    }
    static BandRows bands;
    for (int side = 0; side < 2; ++side) {
        auto px = [&](int y, int d) { const int x = side ? 239 - d : d; return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
        for (int y = 0; y < 160; ++y)
            for (int d = 0; d < 240; ++d)
                bands.half[d & 1][y][d >> 1] = bands.all[y][d] = std::uint8_t(px(y, d));
        // Period vectors (P columns in, Q rows down) of the edge band (48
        // columns): the fraction of inked pixels equal one vector further in.
        auto fit = [&](int p, int q) {
            int n = 0, bad = 0;
            for (int y = 0; y < 160; y += 2) {
                const int y2 = y + q;
                if (y2 < 0 || y2 >= 160) continue;
                band_compare(bands.all[y], bands.all[y2] + p, 48, &n, &bad);
            }
            return n >= 400 ? (n - bad) * 1000 / n : 0;
        };
        // the search's quick estimate: every 4th row, every 2nd column, giving
        // up once over 40 samples and 25% of those seen are off
        auto quick = [&](int p, int q) {
            int n = 0, bad = 0;
            for (int y = 0; y < 160; y += 4) {
                const int y2 = y + q;
                if (y2 < 0 || y2 >= 160) continue;
                const std::uint8_t* ra = bands.half[0][y];
                const std::uint8_t* rb = bands.half[p & 1][y2] + (p >> 1);
                int rn = 0, rbad = 0;
                band_compare(ra, rb, 24, &rn, &rbad);
                if (rbad && bad + rbad > 40 && (bad + rbad) * 4 > n) {
                    // it may give up inside this row: sample by sample
                    for (int i = 0; i < 24; ++i) {
                        if (!(ra[i] & 15) && !(rb[i] & 15)) continue;
                        ++n;
                        if (ra[i] != rb[i] && ++bad > 40 && bad * 4 > n) return 0;
                    }
                    continue;
                }
                n += rn;
                bad += rbad;
            }
            return n >= 100 ? (n - bad) * 1000 / n : 0;
        };
        // diagonal structure (turned stripes) or upright (bars, mazes): pixels
        // equal their neighbour along a diagonal vs along a row / column
        int diag_eq = 0, axis_eq = 0;   // stripe edges going on slanted / straight down
        for (int y = 0; y < 159; ++y)
            for (int d = 1; d < 46; ++d) {
                const std::uint16_t c0 = px(y, d), n0 = px(y, d + 1);
                if (c0 == n0) continue;   // not an edge between columns d and d+1
                if (px(y + 1, d) == c0 && px(y + 1, d + 1) == n0) ++axis_eq;
                else if ((px(y + 1, d + 1) == c0 && px(y + 1, d + 2) == n0) || (px(y + 1, d - 1) == c0 && px(y + 1, d) == n0)) ++diag_eq;
            }        const bool diagonal = diag_eq > axis_eq;
        // one vector: level (chevrons on a level axis) or, for diagonal
        // structure, tilted (a turned X repeating along its axis), 98%
        int vp[4] = {}, vq[4] = {}, nv = 0;
        for (int p = 8; p <= 96 && !nv; ++p)
            if (quick(p, 0) >= 950 && fit(p, 0) >= 980) { vp[0] = p; vq[0] = 0; nv = 1; }
        if (!nv && diagonal) {
            // the two best vectors of different directions (the X's two
            // families), each 80%+; or one alone at 98%
            int best[2] = {0, 0};
            for (int p = 4; p <= 64; ++p)
                for (int q = -32; q <= 32; ++q) {
                    if (!q) continue;
                    if (quick(p, q) < 780) continue;
                    const int s = fit(p, q);
                    if (s < 800) continue;
                    if (s > best[0] && (best[0] == 0 || true)) {
                        // a new best: the old best moves down if its direction differs
                        if (best[0] && (vq[0] > 0) != (q > 0)) { best[1] = best[0]; vp[1] = vp[0]; vq[1] = vq[0]; }
                        best[0] = s; vp[0] = p; vq[0] = q;
                    } else if (s > best[1] && (vq[0] > 0) != (q > 0)) {
                        best[1] = s; vp[1] = p; vq[1] = q;
                    }
                }
            if (best[0] >= 980) nv = 1;
            else if (best[0] && best[1]) nv = 2;
        }
        // The margin, filled from the edge outward one period at a time: a
        // pixel copies the pixel one vector further in (native, or margin
        // already filled). With two vectors (the X's families), the one whose
        // source is exact: the source and its 4 neighbours equal one vector
        // further on (checked where known). A pixel with no source leaves the
        // whole side as it was natively (no half-filled rows).
        auto& mpx = mpxs[side];
        auto& known = knowns[side];
        auto V = [&](int y, int d, std::uint16_t* out) {
            if (y < 0 || y >= 160) return false;
            if (d >= 0) {
                if (d >= 240) return false;
                *out = px(y, d);
                return true;
            }
            const int k = -d;
            if (k > 72 || !known[y][k - 1]) return false;
            *out = mpx[y][k - 1];
            return true;
        };
        for (int y = 0; y < 160; ++y)
            for (int k = 0; k < 72; ++k) known[y][k] = false;
        int unknown = 0;
        for (int k = 1; k <= 72 && nv; ++k)
            for (int y = 0; y < 160; ++y) {
                bool got = false;
                std::uint16_t val = 0;
                for (int v = 0; v < nv && !got; ++v) {
                    const int sy = y + vq[v], sd = -k + vp[v];
                    std::uint16_t s;
                    if (!V(sy, sd, &s)) continue;
                    if (nv >= 2) {
                        static constexpr int kN[5][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                        int checked = 0;
                        bool ok = true;
                        for (const auto& o : kN) {
                            std::uint16_t a1, b1;
                            if (!V(sy + o[0], sd + o[1], &a1) || !V(sy + o[0] + vq[v], sd + o[1] + vp[v], &b1)) continue;
                            ++checked;
                            if (a1 != b1) { ok = false; break; }
                        }
                        if (!ok || checked < 3) continue;
                    }
                    got = true;
                    val = s;
                }
                if (!got) { ++unknown; continue; }
                mpx[y][k - 1] = val;
                known[y][k - 1] = true;
            }
        // No period vector (PK Love's maze of upright bars): a row whose 24
        // edge pixels are one colour (a level bar or the gap between two)
        // goes on as that colour; the other rows are left for the half turn.
        if (!nv) {
            for (int y = 0; y < 160; ++y) {
                const std::uint16_t c0 = px(y, 0);
                bool level = true;
                for (int d = 1; d < 24 && level; ++d) level = px(y, d) == c0;
                if (level) {
                    for (int k = 0; k < 72; ++k) { mpx[y][k] = c0; known[y][k] = true; }
                    continue;
                }
                if (!diagonal) {
                    // a maze of upright bars. An upright bar at the edge (its colour
                    // going on 20+ rows down the edge column): the row repeats its
                    // bars' spacing (nested L's, 97% of max(24, 2p)); else the colour
                    // at the edge goes on when it runs 8+ pixels in (a level bar's
                    // end at the screen's side); else the row is left for the half turn
                    int vrun = 1;
                    for (int yy = y - 1; yy >= 0 && px(yy, 0) == c0; --yy) ++vrun;
                    for (int yy = y + 1; yy < 160 && px(yy, 0) == c0; ++yy) ++vrun;
                    int run0 = 1;
                    while (run0 < 48 && px(y, run0) == c0) ++run0;
                    if (vrun >= 20 && run0 < 24) {   // upright structure at the edge (a bar, or the gap beside one)
                        for (int p = 8; p <= 48; ++p) {
                            const int w = p + 8;   // one period and a bar's width (the inner L's turn further in)
                            int eq = 0;
                            for (int d = 0; d < w; ++d) eq += px(y, d) == px(y, d + p);
                            if (eq * 100 < w * 97) continue;
                            for (int k = 1; k <= 72; ++k) { mpx[y][k - 1] = px(y, ((-k) % p + p) % p); known[y][k - 1] = true; }
                            break;
                        }
                        if (!known[y][0] && std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[maze] side%d y%d upright c%03X vrun%d no period\n", side, y, unsigned(c0), vrun);
                        continue;
                    }
                    int run = 1;
                    while (run < 48 && px(y, run) == c0) ++run;
                    if (run >= 8)
                        for (int k = 0; k < 72; ++k) { mpx[y][k] = c0; known[y][k] = true; }
                    else if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[maze] side%d y%d c%03X run%d vrun%d\n", side, y, unsigned(c0), run, vrun);
                    continue;
                }
                // turned stripes: per-row periods broke rows where the X's two
                // families meet (thin level lines through the stripes): none
            }
            side_nv[side] = -1;   // rows only
            if (std::getenv("M3DBG_LAT")) { int lv = 0; for (int y = 0; y < 160; ++y) lv += known[y][0]; std::fprintf(stderr, "[period] f%llu side%d rows-only level %d/160\n", frame_, side, lv); }
        } else {
            side_nv[side] = nv;
        }
        if (std::getenv("M3DBG_LAT"))
            std::fprintf(stderr, "[period] f%llu side%d diag %d (%d/%d) nv %d v0 %d,%d v1 %d,%d unknown %d\n", frame_, side, int(diagonal), diag_eq,
                         axis_eq, nv, vp[0], vq[0], vp[1], vq[1], unknown);
    }
    // A turned X is symmetric by a half turn about the screen's centre (the
    // native picture, 99.5%+): a margin pixel one side could not source is the
    // other side's pixel half a turn round. A side left with a hole, or a
    // side alone, shows nothing (both stay native).
    bool half_turn = false;
    {
        int n = 0, eq = 0;
        for (int y = 0; y < 160; y += 2)
            for (int x = 0; x < 240; ++x) {
                const std::uint16_t a = std::uint16_t(idx[y][x] | (pal[y][x] << 4)), b = std::uint16_t(idx[159 - y][239 - x] | (pal[159 - y][239 - x] << 4));
                if (!(a & 15) && !(b & 15)) continue;
                ++n;
                eq += a == b;
            }
        half_turn = n >= 1000 && eq * 1000 >= n * 995;
        if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[period] f%llu half-turn %d/1000\n", frame_, n ? eq * 1000 / n : 0);
        if (half_turn && (side_nv[0] || side_nv[1]))
            for (int s = 0; s < 2; ++s)
                for (int y = 0; y < 160; ++y)
                    for (int k = 0; k < 72; ++k)
                        if (!knowns[s][y][k] && knowns[1 - s][159 - y][k]) {
                            mpxs[s][y][k] = mpxs[1 - s][159 - y][k];
                            knowns[s][y][k] = true;
                        }
    }
    bool full[2];
    for (int s = 0; s < 2; ++s) {
        full[s] = side_nv[s] != 0 || (half_turn && side_nv[1 - s] != 0);
        for (int y = 0; y < 160 && full[s]; ++y)
            for (int k = 0; k < 72 && full[s]; ++k) full[s] = knowns[s][y][k];
    }
    bool show = full[0] && full[1];
    // (round 42) PK Love: the pictures no single step fits.
    const int la_love = last_battle_animation();
    const bool love = (la_love >= 5 && la_love <= 8) || la_love == 145;   // alpha, beta, gamma, omega, the Masked Man's
    const bool eye = la_love == 5 || la_love == 8;                       // the ones that end in an opening eye
    if (love && !show) show = love_turned(idx, pal, mpxs);
    if (eye && !show) show = love_outward(bg, idx, pal, mpxs);
    if (love && la_love != 5 && !show) show = love_tips(idx, pal, mpxs);
    if (eye) love_keep(bg, idx, pal, mpxs, show);
    // Shapes cut by the screen's side (PK Love's hexagons, the user's go-ahead
    // to complete them from an identical neighbour): every shape the edge cuts
    // takes its missing part from a twin inside the picture (same height, its
    // visible part equal pixel for pixel one translation further in). Only
    // when every cut shape of both sides has a twin; the rest of the margin
    // stays empty (the game's background).
    if (!show) {
        static int lab[160][240];
        struct Comp { int x0, y0, x1, y1, n; bool cl, cr; };
        static std::vector<Comp> comps;
        static std::vector<int> stack;
        comps.clear();
        for (int y = 0; y < 160; ++y)
            for (int x = 0; x < 240; ++x) lab[y][x] = -1;
        bool too_many = false;
        for (int y = 0; y < 160 && !too_many; ++y)
            for (int x = 0; x < 240 && !too_many; ++x) {
                if (!idx[y][x] || lab[y][x] >= 0) continue;
                if (comps.size() >= 400) { too_many = true; break; }
                const int id = int(comps.size());
                Comp c{x, y, x, y, 0, false, false};
                stack.clear();
                stack.push_back(y * 240 + x);
                lab[y][x] = id;
                while (!stack.empty()) {
                    const int v = stack.back();
                    stack.pop_back();
                    const int vy = v / 240, vx = v % 240;
                    ++c.n;
                    c.x0 = std::min(c.x0, vx); c.x1 = std::max(c.x1, vx);
                    c.y0 = std::min(c.y0, vy); c.y1 = std::max(c.y1, vy);
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int ny = vy + dy, nx = vx + dx;
                            if (ny < 0 || ny >= 160 || nx < 0 || nx >= 240 || !idx[ny][nx] || lab[ny][nx] >= 0) continue;
                            lab[ny][nx] = id;
                            stack.push_back(ny * 240 + nx);
                        }
                }
                c.cl = c.x0 == 0;
                c.cr = c.x1 == 239;
                comps.push_back(c);
            }
        auto P = [&](int y, int x) { return std::uint16_t(idx[y][x] | (pal[y][x] << 4)); };
        // whole shapes (not at a side, 40+ pixels, up to 96 x 96) kept for the
        // next frames' cut ones
        for (std::size_t ci = 0; ci < comps.size() && !too_many; ++ci) {
            const Comp& c = comps[ci];
            const int w = c.x1 - c.x0 + 1, h = c.y1 - c.y0 + 1;
            if (c.cl || c.cr || c.n < 40 || w > 96 || h > 96 || c.y0 == 0 || c.y1 == 159) continue;
            Shape s;
            s.w = w;
            s.h = h;
            s.px.assign(std::size_t(w * h), 0);
            for (int y = c.y0; y <= c.y1; ++y)
                for (int x = c.x0; x <= c.x1; ++x)
                    if (lab[y][x] == int(ci)) s.px[std::size_t((y - c.y0) * w + (x - c.x0))] = P(y, x);
            bool have = false;
            for (const auto& L : shape_lib_) have |= L.w == s.w && L.h == s.h && L.px == s.px;
            if (have) continue;
            if (shape_lib_.size() >= 24) shape_lib_.erase(shape_lib_.begin());
            shape_lib_.push_back(std::move(s));
        }
        bool ok = !too_many;
        int cut_n = 0;
        for (int side = 0; side < 2 && ok; ++side) {
            for (int y = 0; y < 160; ++y)
                for (int k = 0; k < 72; ++k) { mpxs[side][y][k] = 0; knowns[side][y][k] = true; }
            struct SideRun { int comp; double c0, s; int tx, ty; double lim; double hw; int partner; bool clipped; };
            std::vector<SideRun> side_runs;
            for (std::size_t ci = 0; ci < comps.size() && ok; ++ci) {
                const Comp& c = comps[ci];
                if (!(side ? c.cr : c.cl)) continue;
                const bool spans = c.cl && c.cr;   // spans the picture: no twin, only its edges' extension
                if (c.n < 8) continue;                       // a speck
                if (!spans) {
                    // touching the side but whole: mirror-symmetric in its own box
                    int nn = 0, eqm = 0;
                    for (int y = c.y0; y <= c.y1; ++y)
                        for (int x = c.x0; x <= c.x1; ++x) {
                            const int xm = c.x0 + c.x1 - x;
                            const bool a = lab[y][x] == int(ci), b = lab[y][xm] == int(ci);
                            if (!a && !b) continue;
                            ++nn;
                            eqm += a == b;
                        }
                    if (nn && eqm * 100 >= nn * 98) continue;
                }
                ++cut_n;
                // the nearest twin: an uncut shape of the same height whose
                // matching side lines up, the cut shape's pixels all equal there
                const int la_e = last_battle_animation();
                const bool edge_spell = (la_e >= 79 && la_e <= 85 && la_e != 81) || la_e == 142 || la_e == 143 || la_e == 146 ||
                                        (la_e >= 118 && la_e <= 120);   // straight edges only: no twins, no library
                int best = -1, best_dx = (spans || edge_spell) ? 0 : (1 << 30);
                int best_ty = 0;
                for (std::size_t cj = 0; cj < comps.size(); ++cj) {
                    const Comp& d = comps[cj];
                    if (cj == ci || d.cl || d.cr || d.y1 - d.y0 < c.y1 - c.y0) continue;
                    if (d.x1 - d.x0 < c.x1 - c.x0) continue;
                    const int tx = side ? d.x0 - c.x0 : d.x1 - c.x1;
                    if (std::abs(tx) >= best_dx || tx == 0) continue;
                    // the cut piece may be a tip: slide it along the twin's height
                    for (int ty = d.y0 - c.y0; ty <= d.y1 - c.y1; ++ty) {
                    bool match = true;
                    for (int y = c.y0; y <= c.y1 && match; ++y)
                        for (int x = c.x0; x <= c.x1 && match; ++x) {
                            if (lab[y][x] != int(ci)) continue;
                            const int y2 = y + ty, x2 = x + tx;
                            match = x2 >= 0 && x2 < 240 && y2 >= 0 && y2 < 160 && lab[y2][x2] == int(cj) && P(y2, x2) == P(y, x);
                        }
                    if (match) { best = int(cj); best_dx = std::abs(tx); best_ty = ty; break; }
                    }
                }
                if (best < 0) {
                    // a whole shape from the last frames of the effect (PK Love's
                    // hexagons touch both sides after their whole frames)
                    bool lib_ok = false;
                    for (const auto& L : shape_lib_) {
                        if (edge_spell) break;
                        if (L.h < c.y1 - c.y0 + 1 || L.w < c.x1 - c.x0 + 1) continue;
                        // line up the side the cut shape keeps whole
                        const int ox = side ? c.x0 : c.x1 - (L.w - 1);   // library x 0 at picture x ox
                        for (int oy = c.y1 - (L.h - 1); oy <= c.y0 && !lib_ok; ++oy) {   // library y 0 at picture y oy
                        bool match = true;
                        for (int y = c.y0; y <= c.y1 && match; ++y)
                            for (int x = c.x0; x <= c.x1 && match; ++x) {
                                const int lx = x - ox, ly = y - oy;
                                const std::uint16_t lv = (lx >= 0 && lx < L.w) ? L.px[std::size_t(ly * L.w + lx)] : 0;
                                const bool in_c = lab[y][x] == int(ci);
                                match = in_c ? (lv == P(y, x)) : true;
                                if (!in_c && lv && idx[y][x] && lab[y][x] != int(ci)) match = false;
                            }
                        if (!match) continue;
                        for (int ly = 0; ly < L.h; ++ly)
                            for (int lx = 0; lx < L.w; ++lx) {
                                const std::uint16_t lv = L.px[std::size_t(ly * L.w + lx)];
                                if (!lv) continue;
                                const int mx = ox + lx, my = oy + ly;
                                const int k = side ? mx - 239 : -mx;
                                if (k < 1 || k > 72 || my < 0 || my >= 160) continue;
                                mpxs[side][my][k - 1] = lv;
                            }
                        lib_ok = true;
                        }
                        if (lib_ok) break;
                    }
                    if (!lib_ok && edges_on() && edge_spell) {
                        // Straight edges crossing the side (a polygon outline bigger
                        // than the screen: the monsters' PK hexagons). Each run of the
                        // shape on the edge column is an edge: its centre line is
                        // followed 16 columns in (slope by least squares), its own
                        // pixel step (tx 1..8 columns, ty rows) maps 95% of its
                        // pixels near the line onto the shape; it goes on outward by
                        // that step up to where it meets the next edge (the vertex).
                        struct Run { double c0, s; int tx, ty; double lim; double hw; bool clipped; };
                        Run runs[8];
                        int nr = 0;
                        const int xe = side ? 239 : 0;
                        auto X = [&](int d) { return side ? 239 - d : d; };
                        bool edges_ok = true;
                        for (int y = c.y0; y <= c.y1 && edges_ok;) {
                            if (lab[y][xe] != int(ci)) { ++y; continue; }
                            int ye = y;
                            while (ye + 1 <= c.y1 && lab[ye + 1][xe] == int(ci)) ++ye;
                            if (nr >= 8) { edges_ok = false; break; }
                            double cen[16];
                            int ncen = 0;
                            bool clipped = y == 0 || ye == 159;   // cut by the top / bottom of the picture
                            double prev = 0.5 * (y + ye);
                            const double half = 0.5 * (ye - y) + 1.0;
                            for (int d = 0; d < 16; ++d) {
                                double sum = 0;
                                int cnt2 = 0;
                                for (int yy = int(prev - half - 4); yy <= int(prev + half + 4); ++yy)
                                    if (yy >= 0 && yy < 160 && lab[yy][X(d)] == int(ci)) { sum += yy; ++cnt2; if (yy == 0 || yy == 159) clipped = true; }
                                if (!cnt2) break;
                                prev = sum / cnt2;
                                cen[ncen++] = prev;
                            }
                            if (ncen < 8 && clipped) { runs[nr++] = Run{0.5 * (y + ye), 0.0, 0, 0, -72.0, 0.5 * (ye - y + 1), true}; y = ye + 1; continue; }
                            if (ncen < 8) { if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[edge] f%llu side%d comp%d run %d..%d ncen %d\n", frame_, side, int(ci), y, ye, ncen); edges_ok = false; break; }
                            double sx = 0, sy = 0, sxx = 0, sxy = 0;
                            for (int d = 0; d < ncen; ++d) { sx += d; sy += cen[d]; sxx += double(d) * d; sxy += d * cen[d]; }
                            const double sl = (ncen * sxy - sx * sy) / (ncen * sxx - sx * sx), c0l = (sy - sl * sx) / ncen;
                            int btx = 0, bty = 0;
                            for (int tx = 1; tx <= 8 && !btx; ++tx) {
                                const int ty = int(std::lround(sl * tx));
                                int nn = 0, eq = 0;
                                for (int d = 0; d < ncen; ++d)
                                    for (int yy = int(c0l + sl * d - half - 2); yy <= int(c0l + sl * d + half + 2); ++yy) {
                                        if (yy < 0 || yy >= 160 || lab[yy][X(d)] != int(ci)) continue;
                                        const int y2 = yy + ty, d2 = d + tx;
                                        if (y2 < 0 || y2 >= 160 || d2 >= 240) continue;
                                        ++nn;
                                        eq += lab[y2][X(d2)] == int(ci) && P(y2, X(d2)) == P(yy, X(d));
                                    }
                                // the step must follow the edge's slope, and map its pixels exactly
                                if (std::abs(ty - sl * tx) <= 0.2 && nn >= 10 && eq * 100 >= nn * 98) { btx = tx; bty = ty; }
                            }
                            if (!btx && clipped) { runs[nr++] = Run{c0l, sl, 0, 0, -72.0, 0.5 * (ye - y + 1) / std::sqrt(1.0 + sl * sl), true}; y = ye + 1; continue; }
                            if (!btx) { if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[edge] f%llu side%d comp%d run %d..%d no step s %.3f\n", frame_, side, int(ci), y, ye, sl); edges_ok = false; break; }
                            runs[nr++] = Run{c0l, sl, btx, bty, -72.0, 0.5 * (ye - y + 1) / std::sqrt(1.0 + sl * sl), clipped};
                            y = ye + 1;
                        }
                        if (edges_ok && nr) {
                            for (int i = 0; i < nr; ++i) side_runs.push_back(SideRun{int(ci), runs[i].c0, runs[i].s, runs[i].tx, runs[i].ty, -72.0, runs[i].hw, -1, runs[i].clipped});
                            lib_ok = true;
                        }
                    }                    if (!lib_ok) {
                        if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[period] f%llu side%d no twin for x%d..%d y%d..%d n%d (lib %d)\n", frame_, side, c.x0, c.x1, c.y0, c.y1, c.n, int(shape_lib_.size()));
                        ok = false;
                        break;
                    }
                    continue;
                }
                const Comp& d = comps[std::size_t(best)];
                const int tx = side ? d.x0 - c.x0 : d.x1 - c.x1, ty = best_ty;
                for (int y = d.y0; y <= d.y1; ++y)
                    for (int x = d.x0; x <= d.x1; ++x) {
                        if (lab[y][x] != best) continue;
                        const int mx = x - tx, my = y - ty;   // where it lands for the cut shape
                        const int k = side ? mx - 239 : -mx;  // pixels out from the edge
                        if (k < 1 || k > 72 || my < 0 || my >= 160) continue;
                        mpxs[side][my][k - 1] = P(y, x);
                    }
            }
            // the edges of every cut shape of this side: each goes on up to the
            // nearest crossing outward with another (the vertex, even when the
            // two halves of an outline came apart as two shapes)
            if (ok) {
                auto X = [&](int d) { return side ? 239 - d : d; };
                // from the edge outward: the first crossing of two edges both still
                // going is their corner; an edge that has ended no longer meets any
                struct Cross { double dv; int i, j; };
                std::vector<Cross> xs;
                for (std::size_t i = 0; i < side_runs.size(); ++i)
                    for (std::size_t j = i + 1; j < side_runs.size(); ++j) {
                        const auto& R = side_runs[i];
                        const auto& Q = side_runs[j];
                        if (R.s == Q.s) continue;
                        const double dv = (Q.c0 - R.c0) / (R.s - Q.s);
                        if (dv < 0 && dv > -72.0) xs.push_back(Cross{dv, int(i), int(j)});
                    }
                std::sort(xs.begin(), xs.end(), [](const Cross& a, const Cross& b) { return a.dv > b.dv; });
                for (const auto& x : xs) {
                    auto& R = side_runs[std::size_t(x.i)];
                    auto& Q = side_runs[std::size_t(x.j)];
                    if (R.partner >= 0 || Q.partner >= 0) continue;
                    R.lim = Q.lim = x.dv;
                    R.partner = x.j;
                    Q.partner = x.i;
                }
                // an edge meeting no other outward goes on only on the spells whose
                // lines do run on (rays, whirlpool arms); elsewhere (PK Love's whole
                // arrows, their arms ending at the side) it stays as drawn
                const int la2 = last_battle_animation();
                if (std::getenv("M3DBG_LAT")) for (const auto& R : side_runs) std::fprintf(stderr, "[edge] f%llu side%d comp%d c0 %.1f s %.3f t %d,%d lim %.1f\n", frame_, side, R.comp, R.c0, R.s, R.tx, R.ty, R.lim);
                const bool unpaired_ok = la2 == 146 || la2 == 143 || la2 == 118 || la2 == 119 || la2 == 120;
                for (const auto& R : side_runs)
                    for (int k = 1; k <= 72; ++k) {
                        if (R.lim <= -72.0 && !unpaired_ok) break;
                        // a band cut by the top / bottom of the picture is not known whole, nor
                        // is the corner it makes: both bands of that corner stay as drawn
                        if (R.clipped || (R.partner >= 0 && side_runs[std::size_t(R.partner)].clipped)) break;
                        const int d = -k;
                        // a band goes on up to its partner's far side (a square corner,
                        // as the bands of a thick outline meet; a thin line ends at the vertex)
                        const SideRun* Qp = R.partner >= 0 ? &side_runs[std::size_t(R.partner)] : nullptr;
                        if (Qp && d < R.lim - 2.0 * (R.hw + Qp->hw) - 1.0) break;
                        const int nn = (k + R.tx - 1) / R.tx, sd = d + nn * R.tx;
                        const double yc = R.c0 + R.s * d;
                        const int hv = int(R.hw * std::sqrt(1.0 + R.s * R.s)) + 3;   // the band's half height
                        for (int my = int(yc) - hv; my <= int(yc) + hv; ++my) {
                            if (my < 0 || my >= 160) continue;
                            const int sy = my + nn * R.ty;
                            if (sy < 0 || sy >= 160 || sd < 0 || sd >= 240) continue;
                            if (lab[sy][X(sd)] != R.comp) continue;
                            if (std::abs(sy - (R.c0 + R.s * sd)) > hv) continue;   // this edge's pixels only
                            if (Qp) {
                                const double dq = my - (Qp->c0 + Qp->s * d);
                                const bool src_side = (dq > 0) == (R.c0 - Qp->c0 > 0);
                                if (!src_side && std::abs(dq) / std::sqrt(1.0 + Qp->s * Qp->s) > Qp->hw) continue;
                            }
                            mpxs[side][my][k - 1] = P(sy, X(sd));
                        }
                    }
            }
        }
        show = ok && cut_n > 0;
        if (std::getenv("M3DBG_LAT")) std::fprintf(stderr, "[period] f%llu twins ok %d cut %d comps %d\n", frame_, int(ok), cut_n, int(comps.size()));
    }
    build_tiles(show);
}
// ---- Line effects traced into the margins ---------------------------------
// (round 40, the spell sweep; the user: diagonal lines mirrored "made a W"
// out of attack down's V) Effects drawn as lines and stripes (attack /
// defence up / down, PK Love's X, PK Fire's flame line, the monsters' PK
// hexagons, rays) are authored 240 px wide. A margin pixel continues the
// straight line it lies on: tracing inward along a slope (37 slopes from
// level to 4:1, steps of fifths), the first 24 native pixels of the layer the trace meets
// must be the same colour (23 of 24 at least, the first one included: a
// slightly slanted trace riding a thick line for a few pixels fails) for
// that colour to continue; a pixel whose traces meet nothing, or leave the
// picture first, stays empty. The pixels go to host tiles drawn through
// the layer's own palette and blending. Off (the user: the thin traced lines
// look random and nothing like the game's art); MOTHER3_WS_EFFECT_LINES=1: on.
bool BattleView::edges_on() {
    static const bool on = [] { const char* v = std::getenv("MOTHER3_WS_EFFECT_EDGES"); return !(v && *v == '0'); }();
    return on;
}

bool BattleView::lines_on() {
    static const bool on = [] { const char* v = std::getenv("MOTHER3_WS_EFFECT_LINES"); return v && *v == '1'; }();
    return on;
}

void BattleView::synth_lines(const ViewMemory& m, int bg, unsigned cnt, const std::uint16_t (*ent)[30]) {
    static std::uint8_t idx[160][240], pal[160][240];
    for (int r = 0; r < 20; ++r)
        for (int c = 0; c < 30; ++c) {
            const std::uint16_t e = ent[r][c];
            const std::uint8_t* tp = tile4(m, cnt, e);
            const bool hf = e & 0x0400u, vf = e & 0x0800u;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const int sx = hf ? 7 - x : x, sy = vf ? 7 - y : y;
                    const std::uint8_t v = tp ? std::uint8_t((tp[sy * 4 + sx / 2] >> (4 * (sx & 1))) & 15) : 0;
                    idx[r * 8 + y][c * 8 + x] = v;
                    pal[r * 8 + y][c * 8 + x] = std::uint8_t(e >> 12);
                }
        }
    // slopes dy / dx as fractions (num, den), dx = 1 per step inward
    static constexpr int kNS = 37;
    static constexpr int kS[kNS][2] = {{0, 1},  {1, 5},  {-1, 5}, {1, 4},  {-1, 4}, {1, 3},  {-1, 3}, {2, 5},  {-2, 5}, {1, 2},
                                       {-1, 2}, {3, 5},  {-3, 5}, {2, 3},  {-2, 3}, {3, 4},  {-3, 4}, {4, 5},  {-4, 5}, {1, 1},
                                       {-1, 1}, {5, 4},  {-5, 4}, {4, 3},  {-4, 3}, {3, 2},  {-3, 2}, {5, 3},  {-5, 3}, {2, 1},
                                       {-2, 1}, {5, 2},  {-5, 2}, {3, 1},  {-3, 1}, {4, 1},  {-4, 1}};
    constexpr int kRun = 24, kNeed = 23, kOut = 72;
    bool any = false;
    for (int side = 0; side < 2; ++side) {
        static std::uint8_t mi[160][kOut], mp[160][kOut];
        static std::int8_t ms[160][kOut];   // the slope taken (-1: none, -2: its trace left the picture)
        // pass 1 over all slopes, pass 2 (a field of parallel stripes: one
        // slope wins 60% of the decisive pixels) over that slope only
        // a field (30%+ of the 16 edge columns inked: stripes) or lines
        int inked_px = 0;
        for (int y = 0; y < 160; ++y)
            for (int x = 0; x < 16; ++x) inked_px += idx[y][side ? 239 - x : x] != 0;
        const bool field = inked_px * 10 >= 160 * 16 * 3;
        int allowed = -1, allowed2 = -1;
        int rank[kNS] = {};   // tie-break: the slopes ordered by how often they win (pass 2)
        for (int pass = 0; pass < 2; ++pass) {
            int hist[kNS] = {}, decisive = 0;
            for (int y = 0; y < 160; ++y)
                for (int k = 1; k <= kOut; ++k) {
                    std::uint8_t best_v = 0, best_p = 0;
                    int best_run = 0, best_s = -1;
                    bool left_pic = false;
                    for (int si = 0; si < kNS; ++si) {
                        if (allowed >= 0 && si != allowed && si != allowed2) continue;
                        const auto& s = kS[si];
                        auto ny = [&](int t) { const int num = s[0] * t; return y + (num >= 0 ? (num + s[1] / 2) / s[1] : -((-num + s[1] / 2) / s[1])); };
                        const int y0 = ny(k);
                        if (y0 < 0 || y0 >= 160) { left_pic = true; continue; }
                        const int x0 = side ? 239 : 0;
                        const std::uint8_t v0 = idx[y0][x0], p0 = v0 ? pal[y0][x0] : 0;
                        if (!v0 && !field) continue;   // gaps compete in stripe fields only (lines: the empty background runs everywhere)
                        // the run of this colour along the slope (one miss allowed);
                        // a gap (transparent) competes too: between thick stripes the
                        // true slope runs along the gap, a slightly turned one along a
                        // stripe (it filled the gaps into wedges); a tie goes to the
                        // colour (a thin line's pixels tie with the empty slopes)
                        int run = 0, miss = 0;
                        for (int t = k; t < k + 120; ++t) {
                            const int yy = ny(t), xx = side ? 239 - (t - k) : t - k;
                            if (yy < 0 || yy >= 160 || xx < 0 || xx >= 240) break;
                            if (idx[yy][xx] == v0 && (!v0 || pal[yy][xx] == p0)) ++run;
                            else if (++miss > 1) break;
                        }
                        if (run < kNeed) continue;
                        const bool better = run > best_run || (run == best_run && ((v0 && !best_v) || (best_s >= 0 && (v0 != 0) == (best_v != 0) && rank[si] > rank[best_s])));
                        if (better) { best_run = run; best_v = v0; best_p = p0; best_s = si; }
                    }
                    mi[y][k - 1] = best_v;
                    mp[y][k - 1] = best_p;
                    ms[y][k - 1] = std::int8_t(best_s >= 0 ? best_s : (left_pic ? -2 : -1));
                    if (best_s >= 0 && best_v && best_run >= 40) { ++hist[best_s]; ++decisive; }
                }
            if (pass == 1) break;
            for (int i = 0; i < kNS; ++i) rank[i] = hist[i];
            int top = 0;
            for (int i = 1; i < kNS; ++i) if (hist[i] > hist[top]) top = i;
            int top2 = top == 0 ? 1 : 0;
            for (int i = 0; i < kNS; ++i) if (i != top && hist[i] > hist[top2]) top2 = i;
            if (decisive >= 200 && hist[top] * 10 >= decisive * 6) {
                allowed = top;   // a field of parallel stripes
            } else if (decisive >= 200 && (hist[top] + hist[top2]) * 10 >= decisive * 7) {
                allowed = top;   // two crossing fields (PK Love's X)
                allowed2 = top2;
            }
            // else rays: every slope stays, ties broken by rank (pass 2)
        }
        if (allowed >= 0 && allowed2 < 0) {
            // the corner the stripes' slope cannot reach: the same row, one
            // stripe spacing further in (the spacing measured at the edge)
            int best_sp = 0, best_q = 0;
            for (int sp = 4; sp <= 48; ++sp) {
                int n = 0, q = 0;
                for (int y = 0; y < 160; y += 2)
                    for (int x = 0; x < 32; ++x) {
                        const int xa = side ? 239 - x : x, xb = side ? 239 - x - sp : x + sp;
                        if (!idx[y][xa] && !idx[y][xb]) continue;
                        ++n;
                        q += idx[y][xa] == idx[y][xb] && pal[y][xa] == pal[y][xb];
                    }
                if (n > 200 && q * 100 > best_q * n) { best_q = q * 100 / n; best_sp = sp; }
            }
            if (best_sp && best_q >= 85)
                for (int y = 0; y < 160; ++y)
                    for (int k = 1; k <= kOut; ++k) {
                        if (ms[y][k - 1] != -2) continue;
                        const int k2 = k - best_sp;   // nearer the edge: margin (k2 >= 1) or native
                        if (k2 >= 1) { mi[y][k - 1] = mi[y][k2 - 1]; mp[y][k - 1] = mp[y][k2 - 1]; ms[y][k - 1] = ms[y][k2 - 1]; }
                        else { const int xx = side ? 239 + k2 : -k2; mi[y][k - 1] = idx[y][xx]; mp[y][k - 1] = pal[y][xx]; ms[y][k - 1] = 0; }
                    }
        }        for (int r = 0; r < 20; ++r)
            for (int j = 0; j < 9; ++j) {
                const int slot = ((bg * 2 + side) * 20 + r) * 9 + j;
                std::uint8_t* out = pt_bank_.data() + std::size_t(slot) * 32;
                int count[16] = {};
                bool inked = false;
                for (int py = 0; py < 8; ++py)
                    for (int px = 0; px < 8; ++px) {
                        // left: tile column px is margin pixel k = j*8 + 8 - px; right: k = j*8 + px + 1
                        const int k = side ? j * 8 + px + 1 : j * 8 + 8 - px;
                        const std::uint8_t v = mi[r * 8 + py][k - 1];
                        if (v) { inked = true; ++count[mp[r * 8 + py][k - 1] & 15]; }
                        std::uint8_t& b = out[py * 4 + px / 2];
                        if (px & 1) b = std::uint8_t((b & 0x0F) | (v << 4));
                        else b = std::uint8_t((b & 0xF0) | v);
                    }
                int pb = 0;
                for (int i = 1; i < 16; ++i) if (count[i] > count[pb]) pb = i;
                pt_ent_[bg][side][r][j] = inked ? std::uint16_t((pb << 12) | slot) : kNoTile;
                any |= inked;
            }
    }
    pt_on_[bg] = any;
}
int BattleView::tile(int bg, int x, int y, std::uint16_t* entry) const {
    if (!active_) return gba::kWsTilemapUnavailable;
    if (bg == 0 || bg == 1) {
        // An effect layer: the native edge tile nearest to (x, y) where it is
        // uniform along the continued axis (corners: both), else nothing. The
        // HUD layers are never sampled outside the native picture.
        if (!entry || !(eff_edges_ >> bg & 1)) return gba::kWsTilemapUnavailable;
        const bool out_x = x < 0 || x >= 240, out_y = y < 0 || y >= 160;
        if (!out_x && !out_y) return gba::kWsTilemapUnavailable;
        const int c = std::clamp(x, 0, 239) / 8, r = std::clamp(y, 0, 159) / 8;
        std::uint16_t e = kNoTile;
        if (out_x && !out_y && wave_on_[bg]) {
            const int j = x < 0 ? (-x - 1) / 8 : (x - 240) / 8;
            if (j < 9) {
                *entry = wave_ent_[bg][x < 0 ? 0 : 1][r][j];
                return gba::kWsTilemapReplace;
            }
        }
        if (out_x && !out_y && pt_on_[bg]) {
            const int k = x < 0 ? -x : x - 239;   // pixels out from the edge, 1..
            const int j = (k - 1) / 8;
            if (j < 9) {
                const std::uint16_t he = pt_ent_[bg][x < 0 ? 0 : 1][r][j];
                if (he == kNoTile) return gba::kWsTilemapUnavailable;
                *entry = he;
                return gba::kWsTilemapHostTile;
            }
        }
        // The round 40 continuations (rows repeating, lattices) only for the
        // animations the user approved them on: Giant Wave, PK Fire gamma, the
        // zombie grid, Refresh, TV off. Elsewhere they drew thin lines nobody
        // asked for (the user, round 40).
        const bool exact_here = [] {
            switch (last_battle_animation()) {
            case 138: case 11: case 193: case 33: case 189: return true;
            default: return false;
            }
        }();
        const int row_p = out_x && !out_y && exact_here ? (x < 0 ? eff_rl_[bg][r] : eff_rr_[bg][r]) : 0;
        if (out_x && !out_y && !row_p && !(x < 0 ? eff_pl_[bg] : eff_pr_[bg]) && exact_here) {
            const int sd = x < 0 ? 0 : 1;
            if (eff_mok_[bg][sd][r]) {
                const int k = x < 0 ? (-x + 7) / 8 : (x - 240) / 8 + 1;
                if (k >= 1 && k <= 9) {
                    const std::uint16_t me = eff_marg_[bg][sd][r][k - 1];
                    if (me == kNoTile) return gba::kWsTilemapUnavailable;
                    *entry = me;
                    return gba::kWsTilemapReplace;
                }
            }
        }        const int lat_p = exact_here ? (x < 0 ? eff_pl_[bg] : eff_pr_[bg]) : 0;
        if (out_x && !out_y && (row_p || lat_p)) {
            const int p = lat_p ? lat_p : row_p;
            int cx = x >= 0 ? x / 8 : -((7 - x) / 8);
            while (cx < 0) cx += p;
            while (cx >= 30) cx -= p;
            e = eff_map_[bg][r][cx];
        } else if (out_x && out_y) e = eff_corner_[bg][(y < 0 ? 0 : 2) + (x < 0 ? 0 : 1)];
        else if (out_x) {
            e = x < 0 ? eff_left_[bg][r] : eff_right_[bg][r];
            // (round 40, spell sweep) an effect row with
            // no continuation shows its edge mirrored (seamless at the edge;
            // its motion mirrored too). MOTHER3_WS_EFFECT_MIRROR=0: off.
            static const bool mirror_on = [] { const char* v = std::getenv("MOTHER3_WS_EFFECT_MIRROR"); return !(v && *v == '0'); }();
            // only for the animations whose edges are symmetric shapes (dots,
            // rings, upright bars, fills: checked one by one); a diagonal line
            // mirrored bends into a W (attack / defence down's V, round 40)
            auto mirror_ok = [] {
                switch (last_battle_animation()) {
                case 12: case 21: case 49: case 55: case 58: return true;   // PK Fire O, PK Flash, shields, PSI counter (not PK Ground: its lone flames would get mirrored twins; not Life Up / heal: their wave runs outward, dot_wave)
                default: return false;
                }
            };
            if (e == kNoTile && mirror_on && mirror_ok()) {
                const int k = x < 0 ? (-x + 7) / 8 : (x - 240) / 8 + 1;
                if (k >= 1 && k <= 30) {
                    const std::uint16_t me = eff_map_[bg][r][x < 0 ? k - 1 : 30 - k];
                    if (me != kNoTile) e = std::uint16_t(me ^ 0x0400u);
                }
            }
        } else e = y < 0 ? eff_top_[bg][c] : eff_bottom_[bg][c];
        if (e == kNoTile) return gba::kWsTilemapUnavailable;
        *entry = e;
        return gba::kWsTilemapReplace;
    }
    if (bg != 2 && bg != 3) return gba::kWsTilemapUnavailable;
    // The battle maps are 256-px tiled patterns that the scroll table sweeps
    // around the whole ring: the hardware wrap IS the continuation.
    const bool band = y == row_y_ ? row_band_ : in_band(y);
    return band ? gba::kWsTilemapKeepWrapped : gba::kWsTilemapUnavailable;
}

// Life Up and heal: a grid of dots, one per 4x4 map cells (column 13 + 4c, row
// 8 + 4r, the centre one at c = r = 0), each at a stage that depends only on its
// distance d = |c| + |r|; the wave runs outward. Every step (the map changed)
// the stage at d is the one that was at d - 1 k steps before (k = 2 while it
// grows, 1 while it leaves). k is read from the native cells of each step, all
// of them exactly; the cells beyond the sides (c = 4..6, d up to 8) take their
// stage by the same rule. The game's own column 29 (the first quarter of the
// dots at c = 4) agrees with it. No fit, or the start not seen (a state loaded
// halfway): the wave ends at the native edge. The game empties the layer once
// the last ring has left its 240 px; the margins' rings (d 6..8) go on leaving
// at the same pace while the layer stays empty and their graphics are still in
// VRAM (dot_wave_tail). MOTHER3_WS_DOT_WAVE=0: off.
void BattleView::dot_wave(const ViewMemory& m, int bg, const std::uint16_t (*ent)[30]) {
    static const bool on = [] { const char* v = std::getenv("MOTHER3_WS_DOT_WAVE"); return !(v && *v == '0'); }();
    if (!on) return;
    constexpr int kNative = 6;   // distances 0..5 are on screen
    if (last_battle_animation() != wave_anim_ || bg != wave_bg_ || frame_ - wave_frame_ > 8) {   // another cast
        wave_anim_ = last_battle_animation();
        wave_bg_ = bg;
        wave_hist_.clear();
        wave_lag_ = 0;
    }
    WaveStep s;
    bool have[kNative] = {};
    for (int c = -3; c <= 3; ++c)
        for (int r = -2; r <= 2; ++r) {
            const int d = std::abs(c) + std::abs(r);
            WaveCell w;
            for (int i = 0; i < 16; ++i) w[std::size_t(i)] = ent[8 + 4 * r + i / 4][13 + 4 * c + i % 4];
            if (!have[d]) { s.at[std::size_t(d)] = w; have[d] = true; }
            else if (s.at[std::size_t(d)] != w) {   // not the grid of dots
                wave_hist_.clear();
                wave_lag_ = 0;
                return;
            }
        }
    s.n = kNative;
    const int H = int(wave_hist_.size());
    bool same = H > 0;
    for (int d = 0; d < kNative && same; ++d) same = wave_hist_[std::size_t(H - 1)].at[std::size_t(d)] == s.at[std::size_t(d)];
    if (!same) {
        auto fits = [&](int k) {
            if (k < 1 || k > H) return false;
            const WaveStep& p = wave_hist_[std::size_t(H - k)];
            for (int d = 1; d < kNative; ++d)
                if (s.at[std::size_t(d)] != p.at[std::size_t(d - 1)]) return false;
            return true;
        };
        int k = fits(wave_lag_) ? wave_lag_ : 0;
        for (int j = 1; j <= 8 && !k; ++j)
            if (fits(j)) k = j;
        bool flat = true;   // the wave has not left the centre yet: nothing further out
        for (int d = 2; d < kNative; ++d) flat &= s.at[std::size_t(d)] == s.at[1];
        if (k) {
            const WaveStep& p = wave_hist_[std::size_t(H - k)];
            s.n = std::min(9, p.n + 1);
            for (int d = kNative; d < s.n; ++d) s.at[std::size_t(d)] = p.at[std::size_t(d - 1)];
        } else if (flat) {
            s.n = 9;
            for (int d = kNative; d < 9; ++d) s.at[std::size_t(d)] = s.at[1];
        }
        wave_lag_ = k;
        if (H >= 8) wave_hist_.erase(wave_hist_.begin());
        wave_hist_.push_back(s);
        wave_dt_ = H ? int(std::clamp<unsigned long long>(frame_ - wave_frame_, 1, 4)) : 2;
        wave_frame_ = frame_;
        wave_sum_ = dot_wave_tiles(m);
    }
    if (wave_hist_.back().n == 9) dot_wave_place(bg, 0);
}

std::uint32_t BattleView::dot_wave_tiles(const ViewMemory& m) const {
    const unsigned cnt = m.io16(0x0A);
    std::uint32_t h = 2166136261u ^ cnt;
    const WaveStep& f = wave_hist_.back();
    for (int d = 5; d < f.n; ++d)
        for (const std::uint16_t e : f.at[std::size_t(d)])
            if (const std::uint8_t* t = tile4(m, cnt, e))
                for (int i = 0; i < 32; ++i) h = (h ^ t[i]) * 16777619u;
    return h;
}

int BattleView::dot_wave_tail(const ViewMemory& m) const {
    if (wave_hist_.empty() || wave_bg_ != 1 || wave_lag_ != 1) return -1;
    const WaveStep& f = wave_hist_.back();
    if (f.n < 9) return -1;
    for (int d = 1; d < 6; ++d)
        if (f.at[std::size_t(d)] != f.at[0]) return -1;   // cut short by the game: ends with it
    const unsigned long long t = (frame_ - wave_frame_) / unsigned(wave_dt_);
    return t < 3 && dot_wave_tiles(m) == wave_sum_ ? int(t) : -1;
}

void BattleView::dot_wave_place(int bg, int tail) {
    const WaveStep& f = wave_hist_.back();
    for (int r = 0; r < 20; ++r)
        for (int j = 0; j < 9; ++j) {
            const int c = 4 + (j + 1) / 4, i = (j + 1) % 4, d = c + std::abs(r / 4 - 2);
            const WaveCell& w = f.at[std::size_t(d - tail)];
            wave_ent_[bg][1][r][j] = w[std::size_t((r % 4) * 4 + i)];
            wave_ent_[bg][0][r][j] = w[std::size_t((r % 4) * 4 + 3 - i)];
        }
    wave_on_[bg] = true;
}

int BattleView::hud(const gba::WsComposeOrigin& o, int full_render, gba::WsHudFrame* out) const {
    if (!active_ || !out || full_render == 2 || mode_ == Mode::Unknown) return 0;
    const int W = o.width, H = o.height, D = o.default_left, DT = o.default_top;
    if (W < 240 || H < 160) return 0;
    const int E = H - 160;
    // ty: the strip / box rows (6 of the sketch's 56 extra rows above the
    // native ones); hb: the party boxes, which the screen edge cuts natively,
    // end 7 of the 56 rows above the output's bottom (the sketch: rows
    // 177..208 at 384x216, over the band's last rows and the black band).
    const int ty = (6 * E + 28) / 56, hb = E - (7 * E + 28) / 56;
    gba::WsHudFrame f{};
    auto region = [&](int x0, int y0, int x1, int y1, int dx, int dy) {
        if (f.region_count >= gba::kWsHudMaxRegions) return 0;   // full: such sprites stay in place
        auto& r = f.regions[f.region_count++];
        r.x0 = std::int16_t(x0); r.y0 = std::int16_t(y0);
        r.x1 = std::int16_t(x1); r.y1 = std::int16_t(y1);
        r.dx = std::int16_t(dx); r.dy = std::int16_t(dy);
        return int(f.region_count);   // r + 1
    };
    // BG0/BG1 that hold the boxes / text are HUD; a BG holding an effect
    // stays with the world (composed in place, centred).
    f.bg_mask = std::uint8_t(hud_bg_ & 0x3u);
    // A party box (OBJ priority 1) under an effect drawn on BG0/BG1 (priority
    // 0: PK Fire's bars, bbg_012's attack) is drawn whole where it moves; the
    // effect stays with the world. Not under a fill (a white-out hides the
    // boxes natively, and the fill continues over their new place too).
    // Likewise a HUD sprite or box under a world OBJ effect (bit 4: the X /
    // chevron's tip over a party box, a bomb's flash over the raised
    // sprite, a number appearing on a status bubble, the combo counter over
    // a tall box's border).
    f.uncover_bg = std::uint8_t((~hud_bg_ & 0x3u & ~stats_.effect_fill) | 0x10u);
    // The description box covers the party HP boxes natively (HUD over HUD):
    // the HP boxes, their members' sprites and anything else the box (or
    // its icon) hides are captured under it and drawn whole where they move.
    if (desc_) f.uncover_bg |= gba::kWsUncoverHudUnderHud;
    // The strip / box rows move ty rows down: the rows of their sprites above
    // the screen (the list's feather cursor on the first entry, y -6: natively
    // cut by the screen top) come into the output whole.
    if (ty > 0) f.obj_overscan = std::uint8_t(std::min(ty, gba::kWsHudMaxObjOverscan));
    int g_left = 0, g_right = 0;
    switch (mode_) {
    case Mode::Strip:
        // Command strip: icons at the output's left edge, label box at its
        // right edge (the native strip's own margins), both ty rows down.
        g_left = region(0, -16, kStripSplit, top_end_, 0, ty);
        g_right = region(kStripSplit, -16, 240, top_end_, W - 240, ty);
        break;
    case Mode::Box:
        // Message / item / PSI / target box: top centre.
        g_left = region(0, -16, 240, top_end_, D, ty);
        break;
    case Mode::Empty:
        // Icons alone (no box): where the strip puts them.
        g_left = region(0, -16, kStripSplit, 32, 0, ty);
        break;
    case Mode::Unknown:
        return 0;
    }
    // Gliding sprites (prepare): one region per step in use, placed only
    // through obj_region (empty rectangle), k / kGlideSteps of the way from
    // the world's offset to the boxes'; drawn before the boxes, which have
    // the lower OAM indices.
    auto glide = [](int g) { return g > 3 && g < 3 + kGlideSteps; };
    int g_glide[kGlideSteps] = {};
    auto glides = [&]() {
        for (int i = 0; i < 128; ++i) {
            const int g = obj_group_[std::size_t(i)];
            if (obj_hud_[std::size_t(i)] && glide(g) && !g_glide[g - 3])
                g_glide[g - 3] = region(0, 0, 0, 0, D, DT + ((hb - DT) * (g - 3) + kGlideSteps / 2) / kGlideSteps);
        }
    };
    int g_desc = 0, g_bottom = 0;
    if (desc_) {
        // The description box (prepare / classify_hud): bottom centre, its
        // outline's last row one row above the moved HP boxes' first (the
        // user's sketch at 384x216: rows 146..175, boxes from 177); without
        // extra rows where the game draws it. Drawn after the bottom group,
        // over the acting member's raised sprite / status bubbles that move
        // up under it (natively the box is in front of them too); the bottom
        // group is then placed through obj_region only (empty rectangle), so
        // that the box's BG pixels find the box's region before the world's.
        glides();
        g_bottom = region(0, 0, 0, 0, D, hb);
        const int dd = E > 0 ? kDescY0 + hb - 2 - kDescOutlineBottom : DT;
        g_desc = region(0, kDescY0, 240, 160, D, dd);
        region(0, top_end_, 240, 160, D, DT);   // anything else of BG0/BG1: the world
    } else {
        // Anything else of BG0/BG1 stays with the (centred) world.
        region(0, top_end_, 240, 160, D, DT);
        glides();
        g_bottom = region(0, kBottomStart, 240, 160, D, hb);
    }
    for (int i = 0; i < 128; ++i) {
        if (!obj_hud_[std::size_t(i)]) continue;
        f.obj_hud[i] = 1;
        const int g = obj_group_[std::size_t(i)];
        f.obj_region[i] = std::uint8_t(g == kGroupDesc && g_desc ? g_desc : glide(g) ? g_glide[g - 3] : g == 3 ? g_bottom
                                       : g == 2 && g_right ? g_right : g_left);
    }
    f.tag = 0xB0u | (std::uint32_t(mode_) << 8) | (std::uint32_t(hud_bg_) << 12);
    *out = f;
    return 1;
}

// ---- Death screen ----------------------------------------------------------------
// "Tentar novamente?" after a lost battle (still gEngineMode 8): BG3 the black
// screen with the beam's columns and the light circle, BG2 the beam's tint
// (first alpha target over BG3 / OBJ), BG1 empty, OBJ the character and the
// question. Measured on the worm battle lost (bs15 + MASH: the screen from
// frame 221 to 900, "Sim" and "NÃƒÆ’Ã‚Â£o"): the registers below on every frame, the
// maps static, the effects all palette (fade-in, cycling, fade-out) and
// BLDALPHA (0x0C00 -> 0x1010 after "Sim").

namespace {

bool g_gameover_widescreen = true;

// DISPCNT & 0xFF87: BG1-3 + OBJ, BG0 off, no windows, mode 0, no forced
// blank (bits 3-6 are free: the screen runs 0x1E40).
constexpr unsigned kGameOverDispcnt = 0x1E00;
constexpr unsigned kGameOverBgCnt[4] = {0, 0x1D49, 0x1E42, 0x1F43};

} // namespace

void set_gameover_widescreen(bool on) { g_gameover_widescreen = on; }

bool GameOverView::prepare(const ViewMemory& m, bool battle_active) {
    active_ = false;
    stats_ = Stats{};
    if (!g_gameover_widescreen) { reason_ = "disabled"; return false; }
    if (!m.ewram || !m.io || !m.vram) { reason_ = "memory"; return false; }
    if (m.u8(kEngineMode) != 8) { reason_ = "engine-mode"; return false; }
    if (battle_active) { reason_ = "battle"; return false; }
    const unsigned dc = m.io16(0x00);
    if ((dc & 0xFF87) != kGameOverDispcnt) { reason_ = "dispcnt"; return false; }
    for (int bg = 1; bg <= 3; ++bg)
        if (m.io16(0x08 + 2 * bg) != kGameOverBgCnt[bg]) { reason_ = "bgcnt"; return false; }
    // The BGCNT mosaic bits are set; the register keeps them without effect.
    if (m.io16(0x4C)) { reason_ = "mosaic"; return false; }
    for (int bg = 1; bg <= 3; ++bg)
        if ((m.io16(0x10 + 4 * bg) | m.io16(0x12 + 4 * bg)) & 0x1FF) { reason_ = "scroll"; return false; }
    // The registers hold for the whole frame: no HBlank DMA.
    for (int c = 0; c < 4; ++c) {
        const unsigned cnt_h = m.io16(0xBA + 12 * c);
        if ((cnt_h & 0x8000) && ((cnt_h >> 12) & 3) == 2) { reason_ = "hblank-dma"; return false; }
    }
    // The native edges (scroll 0, 256x256 maps: native (x, y) is map cell
    // (x / 8, y / 8)), each edge tile uniform along the axis it is continued.
    for (int bg = 1; bg <= 3; ++bg) {
        const unsigned cnt = kGameOverBgCnt[bg];
        const std::uint32_t sb = ((cnt >> 8) & 31u) * 0x800u;
        auto at = [&](int col, int row) {
            const std::uint32_t off = sb + std::uint32_t(row * 32 + col) * 2u;
            return std::uint16_t(m.vram[off] | (m.vram[off + 1] << 8));
        };
        stats_.fail_bg = bg;
        for (int col = 0; col < 30; ++col) {
            stats_.fail_at = col * 8;
            const std::uint16_t t = at(col, 0), b = at(col, 19);
            const std::uint8_t* pt = tile4(m, cnt, t);
            const std::uint8_t* pb = tile4(m, cnt, b);
            if (!pt || !pb) { reason_ = "tile-range"; return false; }
            if (!rows_equal(pt)) { reason_ = "top-edge"; return false; }
            if (!rows_equal(pb)) { reason_ = "bottom-edge"; return false; }
            for (int x = col * 8; x < col * 8 + 8; ++x) { top_[bg][x] = t; bottom_[bg][x] = b; }
        }
        for (int row = 0; row < 20; ++row) {
            stats_.fail_at = row * 8;
            const std::uint16_t l = at(0, row), r = at(29, row);
            const std::uint8_t* pl = tile4(m, cnt, l);
            const std::uint8_t* pr = tile4(m, cnt, r);
            if (!pl || !pr) { reason_ = "tile-range"; return false; }
            if (!columns_equal(pl)) { reason_ = "left-edge"; return false; }
            if (!columns_equal(pr)) { reason_ = "right-edge"; return false; }
            for (int y = row * 8; y < row * 8 + 8; ++y) { left_[bg][y] = l; right_[bg][y] = r; }
        }
    }
    stats_.fail_bg = stats_.fail_at = -1;
    // Diagnostics: the beam's columns (BG3's top edge differs from its corner).
    for (int x = 0; x < 240; ++x)
        if (top_[3][x] != top_[3][0]) {
            if (stats_.beam_x0 < 0) stats_.beam_x0 = x;
            stats_.beam_x1 = x;
        }
    reason_ = "death-screen";
    active_ = true;
    return true;
}

int GameOverView::tile(int bg, int x, int y, std::uint16_t* entry) const {
    if (!active_ || !entry || bg < 1 || bg > 3) return gba::kWsTilemapUnavailable;
    // The native edge pixel nearest to (x, y): same tile column (top / bottom)
    // or tile row (left / right), so the compositor's pixel inside the tile
    // lands on the uniform axis.
    const int cx = std::clamp(x, 0, 239), cy = std::clamp(y, 0, 159);
    if (y < 0) *entry = top_[bg][cx];
    else if (y >= 160) *entry = bottom_[bg][cx];
    else if (x < 0) *entry = left_[bg][cy];
    else if (x >= 240) *entry = right_[bg][cy];
    else return gba::kWsTilemapUnavailable;   // the native picture is never replaced
    return gba::kWsTilemapReplace;
}

// ---- Encounter overlay ---------------------------------------------------------

bool EncounterOverlay::prepare(const ViewMemory& m) {
    active_ = false;
    m_ = m;
    if (!m.ewram || !m.io || !m.vram || !m.rom) { reason_ = "memory"; return false; }
    // Type 5: the overlay is gGame.mode 9 (after the greyscale's 0x1E frames);
    // type 6 shows it from the first frame (field_encounter).
    const unsigned type = m.u8(kTransitionType);
    if (!field_encounter(m) || (type == 5 && m.u8(kGameMode) != 9)) { reason_ = "not-overlay"; d_ = 0; return false; }
    const unsigned dc = m.io16(0x00);
    if (!(dc & 0x100) || (dc & 7) || (dc & 0xE000)) { reason_ = "bg0"; return false; }
    if ((m.io16(0x08) & 0x1F8C) != 0x0C08) { reason_ = "bg0cnt"; return false; }
    if (m.io16(0x50) != 0x1E41 || m.io16(0x52) != 0x070C) { reason_ = "blend"; return false; }
    if ((m.io16(0x10) | m.io16(0x12)) & 0x1FF) { reason_ = "bg0-scroll"; return false; }
    const int p = m.u8(kPattern);
    if (p > 2) { reason_ = "pattern"; return false; }
    // Archive: count, then count+1 offsets.
    const std::uint32_t n = m.u32(kArchive);
    if (n < 77 || n > 256 || !m.bytes(kArchive, 4 + (n + 1) * 4)) { reason_ = "archive"; return false; }
    const std::uint8_t* rec = m.bytes(kPatterns + std::uint32_t(p) * 4u, 4);
    if (!rec) { reason_ = "archive"; return false; }
    const int first = rec[2], count = rec[3];
    if (count < 2 || count > 30 || first + count > int(n)) { reason_ = "archive"; return false; }
    for (int k = 0; k < count; ++k) {
        const std::uint32_t off = m.u32(kArchive + 4u + std::uint32_t(first + k) * 4u);
        if (!m.bytes(kArchive + off, kMapW * kMapH)) { reason_ = "archive"; return false; }
    }
    archive_ = kArchive;
    p_ = p; first_ = first; count_ = count;
    // The map on screen (BG0 screenblock 12, rows 0-19, cols 0-29).
    const int k_shown = shown_map(m, first, count);
    if (k_shown == -2) { reason_ = "not-started"; shown_ = -1; return false; }
    shown_ = k_shown;
    if (k_shown < 0) {
        static int logged = 0;
        if (logged++ < 4) std::fprintf(stderr, "[mother3:encounter] BG0 map is no overlay map of pattern %d: margins without it\n", p);
        reason_ = "map-mismatch";
        return false;
    }
    // Index of the map the transition counter has reached: map i is requested
    // at base + sum(dur[1..i]) and shown one frame later (base 0x1F for type
    // 5, whose overlay starts after the greyscale's 0x1E frames: sub_08015A64;
    // 0 for type 6: sub_08015CEC); after the last map the animation goes on
    // (virtually) STEP maps per frame, which the margins need (their cells
    // start later the farther they are from the centre).
    const std::uint8_t* dur = m.bytes(kDurations + std::uint32_t(p) * 30u, 30);
    if (!dur) { reason_ = "archive"; return false; }
    const int base = type == 5 ? 0x1F : 0;
    auto from_counter = [&](int c) {
        int t = base, k = -1, on_last = 0;
        for (int i = 0; i < count; ++i) {
            if (i > 0) t += dur[i];
            if (c >= t + 1) k = i;
            on_last = t + 1;
        }
        return k == count - 1 ? k + (c - on_last) : k;
    };
    const int c = m.u16(kTransitionCounter);
    if (k_shown < count - 1) {
        // Learn the counter's lag behind the picture at the frame start.
        for (int d = 0; d <= 2; ++d)
            if (from_counter(c - d) == k_shown) { d_ = d; break; }
        vk_ = k_shown;
    } else {
        // After the last map: STEP maps (one lattice step) per frame, so the
        // outer margins finish one frame per lattice step after the native
        // picture is solid (3-6 frames at 384x216) instead of STEP frames per
        // step (6-15, up to 36 at 569x320, round 12 audit). Every frame stays
        // a state of the lattice (no cut cells): spreading the per-ring delay
        // instead cut the diamonds at the ring boundaries (review).
        const int over = std::max(0, from_counter(c - d_) - (count - 1));
        vk_ = count - 1 + kStep[p] * over;
    }
    reason_ = type == 6 ? "overlay-scripted" : "overlay";
    active_ = true;
    return true;
}

// The Battle Memory's battle transition (sub_08055E00, a blocking 90-frame
// loop in the pause-menu engine; research round 15): pattern rand % 3 at
// gSomeBlend+0xC5B0, its own copies of the pattern / duration tables
// (0x080C714C / 0x080C7158, byte-identical to the field's), the map loader
// writing screenblock 28 (VRAM 0xE000), the countdown to the next map at
// gSomeBlend+0xC5B3 (it keeps counting down, wrapping, after the last map:
// frames since the last map = ((dur[count] - countdown) & 0xFF) - 1).
bool EncounterOverlay::prepare_menu(const ViewMemory& m) {
    constexpr std::uint32_t kMenuPattern = 0x020225D8, kMenuCountdown = 0x020225DB;
    constexpr std::uint32_t kMenuPatterns = 0x080C714C, kMenuDurations = 0x080C7158;
    active_ = false;
    m_ = m;
    if (!m.ewram || !m.io || !m.vram || !m.rom) { reason_ = "memory"; return false; }
    if (m.u8(0x02004848) != 9) { reason_ = "not-menu"; return false; }
    const unsigned dc = m.io16(0x00);
    if (!(dc & 0x100) || (dc & 7) || (dc & 0xE000)) { reason_ = "bg0"; return false; }
    if ((m.io16(0x08) & 0x1F8C) != 0x1C00) { reason_ = "bg0cnt"; return false; }
    if (m.io16(0x50) != 0x1E41 || m.io16(0x52) != 0x070C) { reason_ = "blend"; return false; }
    if ((m.io16(0x10) | m.io16(0x12)) & 0x1FF) { reason_ = "bg0-scroll"; return false; }
    const int p = m.u8(kMenuPattern);
    if (p > 2) { reason_ = "pattern"; return false; }
    const std::uint32_t n = m.u32(kArchive);
    if (n < 77 || n > 256 || !m.bytes(kArchive, 4 + (n + 1) * 4)) { reason_ = "archive"; return false; }
    const std::uint8_t* rec = m.bytes(kMenuPatterns + std::uint32_t(p) * 4u, 4);
    const std::uint8_t* dur = m.bytes(kMenuDurations + std::uint32_t(p) * 30u, 30);
    if (!rec || !dur) { reason_ = "archive"; return false; }
    const int first = rec[2], count = rec[3];
    if (count < 2 || count >= 30 || first + count > int(n)) { reason_ = "archive"; return false; }
    for (int k = 0; k < count; ++k) {
        const std::uint32_t off = m.u32(kArchive + 4u + std::uint32_t(first + k) * 4u);
        if (!m.bytes(kArchive + off, kMapW * kMapH)) { reason_ = "archive"; return false; }
    }
    archive_ = kArchive;
    p_ = p; first_ = first; count_ = count;
    const int k_shown = shown_map(m, first, count, 0xE000u);
    if (k_shown == -2) { reason_ = "not-started"; shown_ = -1; return false; }
    shown_ = k_shown;
    if (k_shown < 0) { reason_ = "map-mismatch"; return false; }
    if (k_shown < count - 1) {
        vk_ = k_shown;
    } else {
        // After the last map: one lattice step per frame (as the field's).
        const int over = std::max(0, ((dur[count] - m.u8(kMenuCountdown)) & 0xFF) - 1);
        vk_ = count - 1 + kStep[p] * over;
    }
    reason_ = "menu-overlay";
    active_ = true;
    return true;
}

// Index (0..count-1) of the archive map BG0 screenblock 12 holds: -2 while it
// holds no overlay tile at all, -1 for a map that is none of the pattern's.
int EncounterOverlay::shown_map(const ViewMemory& m, int first, int count, std::uint32_t map_vram) const {
    std::uint8_t shown[kMapW * kMapH];
    bool any = false;
    for (int r = 0; r < kMapH; ++r)
        for (int c = 0; c < kMapW; ++c) {
            const std::uint32_t off = map_vram + std::uint32_t(r * 32 + c) * 2u;
            const unsigned e = m.vram[off] | (m.vram[off + 1] << 8);
            const unsigned t = e & 0x3FF;
            const std::uint8_t b = t >= 0x380 ? std::uint8_t(((t - 0x380) & 0x3F) | ((e >> 4) & 0xC0)) : 0;
            shown[r * kMapW + c] = b;
            any = any || b;
        }
    if (!any) return -2;
    for (int k = 0; k < count; ++k) {
        const std::uint32_t off = m.u32(kArchive + 4u + std::uint32_t(first + k) * 4u);
        const std::uint8_t* map = m.bytes(kArchive + off, kMapW * kMapH);
        if (map && !std::memcmp(map, shown, sizeof shown)) return k;
    }
    return -1;
}

// The game's VBlank work writes the next map into VRAM; when that work ends
// late it lands during the visible frame (MOTHER 3 room 623's scripted battle
// entry: about every 8 frames, at lines 23-36), after prepare() took the old
// map at the frame start. The native picture showed the new map from the
// write (the late commit repair brings it to the rows above), the margins
// the old one: 1-frame margin states and returns. At VBlank (the late commit
// hook) the map in VRAM is read again; while the maps still play (up to the
// one before the last: the extrapolated tail is unchanged) a newer map
// replaces the frame's.
bool EncounterOverlay::refresh_shown(const ViewMemory& m) {
    if (!active_ || !m.vram || vk_ < 0 || vk_ >= count_ - 1) return false;
    const int k = shown_map(m, first_, count_);
    // The last map starts the extrapolated tail at the next frame start, as
    // before (its timing is learnt from the counter there).
    if (k <= vk_ || k >= count_ - 1) return false;
    vk_ = k;
    shown_ = k;
    return true;
}

int EncounterOverlay::tile(int x, int y, std::uint16_t* entry) const {
    if (!active_ || !entry) return gba::kWsTilemapUnavailable;
    auto floor_div8 = [](int v) { return v >= 0 ? v / 8 : -((-v + 7) / 8); };
    const int c = floor_div8(x), r = floor_div8(y);
    // The pattern grows from the centre on a lattice 4 tiles apart, a lattice
    // point starting STEP maps after its inner neighbour: a cell beyond the
    // map shows, a+b lattice steps later, what the cell 4a / 4b tiles inwards
    // showed.
    const int a = c < 0 ? (-c + 3) / 4 : c >= kMapW ? (c - (kMapW - 1) + 3) / 4 : 0;
    const int b = r < 0 ? (-r + 3) / 4 : r >= kMapH ? (r - (kMapH - 1) + 3) / 4 : 0;
    const int sc = c < 0 ? c + 4 * a : c >= kMapW ? c - 4 * a : c;
    const int sr = r < 0 ? r + 4 * b : r >= kMapH ? r - 4 * b : r;
    if (sc < 0 || sc >= kMapW || sr < 0 || sr >= kMapH) return gba::kWsTilemapUnavailable;
    const int kk = vk_ - kStep[p_] * (a + b);
    if (kk < 0) return gba::kWsTilemapUnavailable;
    const int k = std::min(kk, count_ - 1);
    const std::uint32_t off = m_.u32(archive_ + 4u + std::uint32_t(first_ + k) * 4u);
    const std::uint8_t* map = m_.bytes(archive_ + off, kMapW * kMapH);
    if (!map) return gba::kWsTilemapUnavailable;
    const unsigned v = map[sr * kMapW + sc];
    *entry = std::uint16_t(0xD000u | (0x380u + (v & 0x3Fu)) | ((v & 0xC0u) << 4));
    return gba::kWsTilemapReplace;
}

} // namespace mother3
