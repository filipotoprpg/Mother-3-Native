// Runtime glue for the MOTHER 3 field widescreen layers (RunOptions
// extended_view_init / extended_view_frame). No mod_runtime dependency.
//
// Policy: every frame starts from "pillarbox"; margins open only when the
// FieldView verified this exact frame against VRAM (a field frame, or a
// verified field that is fading out/in: see field_fade). Nothing here writes
// guest memory.
//
// Restarts and state loads: the runtime bumps g_runtime_state_epoch, and the
// PPU re-opens authored margins (g_ws_pillarbox = 0) for the immediate
// re-present, which renders the restored state before the next frame-start
// hook. Margin tables built before the load must never be drawn with the
// restored VRAM, so both providers check the epoch the tables were built in.
// On a mismatch they rebuild once, right there, from the restored memory with
// the last published view geometry (same verification, so it still fails
// closed), and drop the cross-frame host animation replica. If no rebuild is
// possible the margins go black.
//
// Camera clamp (world window stays inside the room): see the "Camera clamp"
// block below and docs/WIDESCREEN_MOTHER3.md. The engine's per-frame native
// placement (gba::g_ws_view_origin_provider) moves the native 240x160 picture
// inside the fixed surface; every field layer (native BG + hardware OBJ, BG
// margin tiles, NPC/shadow margin layer) is authored in native-relative
// coordinates and moves with it. The HUD (field UI and full-screen menus) is
// the exception: it is laid out against the output edges ("HUD layout"
// below, mother3_hud_view.cpp). Host presentation only: guest memory and
// logic are untouched.

#include "mother3_battle_memory_view.h"
#include "mother3_shop_view.h"
#include "mother3_credits_view.h"
#include "mother3_test_anim_hook.h"
#include "mother3_scroll_view.h"
#include "mother3_battle_view.h"
#include "mother3_extended_view.h"
#include "mother3_hud_view.h"
#include "mother3_intro_view.h"
#include "mother3_object_view.h"
#include "mother3_save_slots.h"
#include "mother3_debug_menu.h"
#include "mother3_audio_mix.h"
#include "mother3_challenges.h"
#include "mother3_secret_room.h"
#include "mother3_save_view.h"

#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "host_window.h"   // g_host_right_stick_* (the camera peek)

#include <bitset>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mother3 {
namespace {
FieldView view;
// Camera-clamp probe: a field picture still on screen outside field mode.
FieldView probe;
// The view the margins are authored from this frame: `view`, or `probe` while
// a verified field fades (see field_fade).
FieldView* margins = &view;
ObjectView objects;
ViewStatus last_status = ViewStatus::Native;
const char* last_reason = "";
bool last_objects_ready = true;
// Epoch the current FieldView/ObjectView tables were built in.
unsigned long long prepared_epoch = 0;
// Animation replica epoch (reset when the guest state jumps).
unsigned long long anim_epoch = 0;
int trace = -1;

// Last view geometry published by the runtime (host state; a save-state load
// does not change it).
struct Geometry {
    bool wide = false;
    int width = 240, height = 160, left = 0, top = 0;
    const std::uint8_t* io = nullptr;
    unsigned long long frame = 0;
} geometry;

bool refreshing = false;

// Re-open hysteresis. Margins close on the first frame that fails
// verification but re-open only after kReopenFrames consecutive verified
// frames. Without it, scenes whose lock holds for a frame or two at a time
// (the prologue's scrolling aerial flyover verified 2 of every ~16 frames)
// flicker between margins and pillarbox. A state load re-opens at once: the
// restored frame was verified on its own and there is no history to trust.
//
// (round 44) That is for a lock that comes and goes. A cut (the camera written
// to another place while the picture still shows the old one, or a room load)
// fails for a frame or two once: after it, the first verified frame opens the
// margins. "Once": they had been open for kSettledFrames before it closed, and
// it was closed for at most kCutFrames, or a room was loaded or another screen
// (a battle, a menu) shown meanwhile.
// MOTHER3_WS_CUT_OPEN=0: the streak always.
constexpr int kReopenFrames = 4;
constexpr std::uint64_t kSettledFrames = 8, kCutFrames = 8;
int ready_streak = 0;
bool margins_open = false;
std::uint64_t margins_opened_at = 0, margins_closed_at = 0;
bool closed_by_load = false;
bool cut_reopens(std::uint64_t frame) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_CUT_OPEN"); return !(e && *e == '0'); }();
    if (!on) return false;
    if (closed_by_load) return true;
    return margins_closed_at - margins_opened_at >= kSettledFrames && frame - margins_closed_at <= kCutFrames;
}

// Validation aid (host-only, off by default): MOTHER3_WS_ORIGIN_OVERRIDE=
// <left>,<top> places the native picture there (clamped) on every field
// placement (anything but the default split of non-field screens), e.g. 0,0
// or <W-240>,<H-160>, to check that the HUD layout does not depend on where
// the native picture sits.
bool origin_override = false;
int override_left = 0, override_top = 0;

// ---- Camera clamp ------------------------------------------------------------
// Per frame, the presented world window (view W x H) is kept inside the room
// on every axis where the room is at least as large as the view:
//   wide_cam = clamp(native_cam - default_split, room_lo, room_hi - W)
// and the native picture is placed at (native_cam - wide_cam) instead of the
// default (centred) split. native_cam is the VERIFIED world origin of the
// camera (main) layer as displayed this frame (FieldView lock), so the world
// stays put in the output while Lucas walks off-centre near an edge, and the
// view recentres seamlessly when he walks back. Looping axes are not clamped;
// a room smaller than the view is centred (the unavoidable outside stays
// backdrop/black). The room extent: FieldView::measure_room.
//
// Frame-to-frame policy (placement is host presentation state). Measured on
// the door 21 -> 103 -> 21 frame by frame: the old room fades out under
// gGame.mode 7, the screen is black for ~8 frames, the new room fades in under
// mode 6 (visible, dim, not a verified field frame), then the lock verifies.
//  * verified field, previous frame verified in the same room/geometry:
//    follow the clamp exactly (tracking; this is what keeps walking smooth).
//    "Verified" includes the any-mode probe: when the game leaves field mode
//    but the screen still shows the room (measured: choosing a dropdown item
//    sets gGame.mode 0xA and the field keeps fading out for ~20 frames before
//    the black frames and the menu screen), the picture keeps its place;
//  * unverified frame right after verified ones in the same room (mode 7 fade
//    out, a lock that did not verify): hold the last placement (kHoldFrames);
//  * a room fading in (new room, or the field coming back after a menu or a
//    battle) under mode 6 or a failed lock: place it from the unverified
//    EWRAM camera (FieldView::predict; never under mode 7, whose layer state
//    can still be the previous room's) - the new room is laid out from its
//    first (black or dim) frame instead of jumping when it verifies;
//  * verified field after held/predicted frames: ease the remainder over a
//    few frames (max(8 px, 1/3) per frame) until converged; right after a
//    different screen (a cut) it snaps;
//  * non-field screens (menus, battle, title...): the default (centred)
//    split. Those are scene cuts, so this snaps;
//  * new geometry, first frame, restart/state load: snap.
struct Placement {
    bool valid = false;       // left/top belong to the current geometry
    int left = 0, top = 0;    // published native placement
    int width = 0, height = 0;
    int room = -1;            // room of the last verified/predicted placement
    bool tracking = false;    // previous frame was a verified field frame
    bool predicted = false;   // left/top come from FieldView::predict
    bool easing = false;      // converging on the clamp after held/predicted frames
    int hold = 0;
    int seen_room = -1;       // room of the last VERIFIED placement
    // Diagnostics: what decided the last placement.
    const char* why = "default";
    int cam_x = 0, cam_y = 0;
    RoomExtent extent{};
} placement;
constexpr int kHoldFrames = 120;
const char* last_why = "";

int ease(int from, int to) {
    const int d = to - from;
    if (!d) return to;
    const int step = std::max(8, std::abs(d) / 3);
    return std::abs(d) <= step ? to : from + (d > 0 ? step : -step);
}

// Reasons that mean "a field frame that did not verify this time", as opposed
// to a different screen (menu, battle, title, naming...). gGame.mode 7
// (MODE_LOAD_ROOM) and 6 (MODE_FADE_IN) are the door/room transition itself.
bool transient_reason(const char* reason, unsigned engine_mode, unsigned game_mode) {
    for (const char* r : {"room-load", "probe-coverage", "weak-unique", "tile-mismatch",
                          "ambiguous-origin", "table"})
        if (!std::strcmp(reason, r)) return true;
    // A field BG setup the margins cannot continue (an opaque overlay without
    // a room map, an active mosaic, every BG off for a moment) while the game
    // is still in field mode: the same room is on screen, so this is not a
    // scene cut. Before, these snapped the picture to the centred split and
    // back on the next verified frame (camera jumps).
    if (engine_mode <= 7 && (game_mode == 0 || game_mode == 1 || game_mode == 0xE))
        for (const char* r : {"bg-without-map", "bgcnt", "no-layers"})
            if (!std::strcmp(reason, r)) return true;
    // Anything that fails while the overworld engine runs a room transition
    // (blank/BG-less frames of the load included) is part of that transition.
    return engine_mode <= 7 && (game_mode == 6 || game_mode == 7);
}

// cam: the verified camera of this frame - the margin view itself (Ready), or
// the any-mode probe when the game left field mode but the screen still shows
// the room (fade-out to the pause menu, a room load). In the latter case the
// margins stay pillarboxed; only the native picture keeps its place.
// ---- Right-stick peek (round 19, the user). Presentation only: the
// native picture moves inside the output (never out of it, so the peek
// reaches as far as the margins), the output still stops at the room's edge
// (clamp_native_offset with the peeked camera), and the offset springs to the
// stick's target and back. Free field only (gGame.mode 0, the player walks):
// cutscenes keep their framing. MOTHER3_WS_PEEK=0 turns it off.
float peek_x = 0.0f, peek_y = 0.0f;

void peek_placement(const ViewMemory& m, int cam_x, int cam_y, const RoomExtent& r, int def_left, int def_top,
                    bool allowed, int* left, int* top) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_PEEK"); return !(e && *e == '0'); }();
    float tx = 0.0f, ty = 0.0f;
    // test aid: MOTHER3_WS_PEEK_TEST="x,y" holds the stick there (any mode)
    static float test_x = 0.0f, test_y = 0.0f;
    static const bool test = [] {
        const char* e = std::getenv("MOTHER3_WS_PEEK_TEST");
        return e && std::sscanf(e, "%f%*[,:]%f", &test_x, &test_y) == 2;
    }();
    if (on && allowed && (m.u8(0x02005C00) == 0 || test)) {
        float sx = gbarecomp::g_host_right_stick_x, sy = gbarecomp::g_host_right_stick_y;
        if (test) { sx = test_x; sy = test_y; }
        // (the user: sideways went much farther than up/down; the vertical
        // reach is the top margin, the most the picture can move: sideways
        // is held to 1.4x it, 39 px against 28 at 0.74x)
        const float ry = static_cast<float>(def_top);
        const float rx = std::min(static_cast<float>(def_left), std::round(ry * 1.4f));
        tx = sx * rx;
        ty = sy * ry;
    }
    peek_x += (tx - peek_x) * 0.18f;
    peek_y += (ty - peek_y) * 0.18f;
    if (std::fabs(peek_x - tx) < 0.3f) peek_x = tx;
    if (std::fabs(peek_y - ty) < 0.3f) peek_y = ty;
    const int px = static_cast<int>(std::lround(peek_x)), py = static_cast<int>(std::lround(peek_y));
    if (!px && !py) return;
    // The picture moves against the peek; the output's origin (camera - offset)
    // stays inside the room (a room narrower than the output keeps its
    // centring on that axis), and the picture inside the output.
    auto axis = [](int cur, int p, int cam, int out, int nat, int a0, int a1, bool loop) {
        if (!p) return cur;
        if (!loop && a1 - a0 < out) return cur;
        int off = cur - p;
        if (!loop) {
            off = std::min(off, cam - a0);
            off = std::max(off, cam + out - a1);
        }
        return std::clamp(off, 0, out - nat);
    };
    *left = axis(*left, px, cam_x, geometry.width, 240, r.x0, r.x1, r.loop_x);
    *top = axis(*top, py, cam_y, geometry.height, 160, r.y0, r.y1, r.loop_y);
}

void choose_placement(const FieldView& cam, const ViewMemory& m, bool immediate) {
    auto& p = placement;
    const int def_left = geometry.left, def_top = geometry.top;
    const bool same_geometry = p.valid && p.width == geometry.width && p.height == geometry.height;
    const int room = m.u16(0x0200C3AC);  // gGame.cur_room
    int left = def_left, top = def_top;
    bool snap = immediate || !same_geometry;
    const char* why = "default";
    if (cam.status() == ViewStatus::Ready && cam.room().valid) {
        const auto& r = cam.room();
        const auto& main = cam.layer(cam.main_layer_bg());
        left = clamp_native_offset(main.base_x, geometry.width, 240, def_left, r.x0, r.x1, !r.loop_x);
        top = clamp_native_offset(main.base_y, geometry.height, 160, def_top, r.y0, r.y1, !r.loop_y);
        // (round 44, room 201: the sky, the mountain and the hill hopped 1 px up
        // and down all through the lightning scene's slow pan) The clamp slides
        // the native picture down the output as the camera leaves the map's top,
        // which holds the main layer still; the parallax layers step on other
        // frames than it, so each of them hopped back and forth. The picture
        // stays at one place instead and every layer moves one way, as natively:
        // the map's top row right under the letterbox's top bar at the start,
        // its last drawn row (232) reaching the bottom bar only when the scene
        // has faded to black. MOTHER3_WS_PAN_HOLD=0: off.
        {
            static const bool pan_hold = [] { const char* e = std::getenv("MOTHER3_WS_PAN_HOLD"); return !(e && *e == '0'); }();
            constexpr int kPanHoldRoom = 201, kBarRows = 16, kLastRow = 232;
            if (pan_hold && room == kPanHoldRoom && !r.loop_y && r.y1 - r.y0 >= geometry.height) {
                const int over_top = main.base_y - r.y0 + kBarRows;                         // lower: void under the top bar
                const int over_bottom = main.base_y + geometry.height - kBarRows - kLastRow;   // higher: void over the bottom bar
                top = std::clamp(std::max(std::min(kBarRows, over_top), over_bottom), 0, geometry.height - 160);
            }
        }
        p.cam_x = main.base_x; p.cam_y = main.base_y; p.extent = r;
        const bool small_x = !r.loop_x && r.x1 - r.x0 < geometry.width;
        const bool small_y = !r.loop_y && r.y1 - r.y0 < geometry.height;
        why = &cam != &view ? "field-visible" :
              (small_x || small_y) ? "room-centred" : (left != def_left || top != def_top) ? "clamped" : "free";
        if (p.room != room) snap = true;
        // Coming from a different screen (menu, battle: default split) is a
        // scene cut, so the field appears directly at its place.
        if (!p.tracking && !p.predicted && p.hold == 0) snap = true;
        // (round 51) The first verified frame of a room whose place was only
        // predicted while it loaded (the camera of the room before): a cut too.
        // Room 88, reached under a white screen: the picture slid 28 -> 19 ->
        // 10 -> 0 and black blocks (above the map) showed on the white for
        // three frames. MOTHER3_WS_FIRST_SNAP=0: old.
        static const bool first_snap = [] { const char* e = std::getenv("MOTHER3_WS_FIRST_SNAP"); return !(e && *e == '0'); }();
        if (first_snap && p.seen_room != room) snap = true;
        p.seen_room = room;
        if (!snap && (!p.tracking || p.easing)) {
            const int target_left = left, target_top = top;
            left = ease(p.left, left);
            top = ease(p.top, top);
            // Keep easing on the following frames until it has converged.
            p.easing = left != target_left || top != target_top;
            if (left != p.left || top != p.top) why = "easing";
        } else {
            p.easing = false;
        }
        // (not while the placement eases in after a cut, or on a snap)
        peek_placement(m, main.base_x, main.base_y, r, def_left, def_top, !p.easing && !snap && &cam == &view,
                       &left, &top);
        if (left != p.left || top != p.top) {
            if (!std::strcmp(why, "free") || !std::strcmp(why, "clamped")) why = (peek_x != 0.0f || peek_y != 0.0f) ? "peek" : why;
        }
        p.tracking = true;
        p.hold = 0;
        p.predicted = false;
        p.room = room;
    } else if (transient_reason(view.reason(), m.u8(0x02004848), m.u8(0x02005C00))) {
        if (m.u32(0x020281E0) & 2) p.seen_room = -1;   // (round 51) a room is loading (also the same one again): see first_snap
        int cam_x = 0, cam_y = 0;
        RoomExtent r;
        const unsigned game_mode = m.u8(0x02005C00);
        const bool field_mode = game_mode == 0 || game_mode == 1 || game_mode == 0xE;
        if (field_mode && same_geometry && !immediate && p.room == room && (p.tracking || p.hold > 0) &&
            FieldView::predict(m, &cam_x, &cam_y, &r)) {
            // Same room, still a field frame (gGame.mode 0/1/0xE), but this
            // frame did not verify: follow the EWRAM camera (as for a fade-in)
            // instead of freezing the picture. The next verified frame then
            // corrects at most the camera's one-frame lead (<= 8 px snaps)
            // instead of easing a frozen backlog in 8-px steps (measured with
            // the rain layer before it was wrapped: the picture slid 72 -> 80
            // -> 88 -> 72 while Flint stood still).
            left = clamp_native_offset(cam_x, geometry.width, 240, def_left, r.x0, r.x1, !r.loop_x);
            top = clamp_native_offset(cam_y, geometry.height, 160, def_top, r.y0, r.y1, !r.loop_y);
            p.cam_x = cam_x; p.cam_y = cam_y; p.extent = r;
            p.hold = 1;
            p.predicted = true;
            why = "predicted";
        } else if (same_geometry && !immediate && p.room == room && p.hold < kHoldFrames &&
            (p.tracking || (p.hold > 0 && !p.predicted))) {
            // Same room, just stopped verifying (fade-out, a missed lock).
            left = p.left; top = p.top;
            ++p.hold;
            why = "hold";
        } else if (FieldView::predict(m, &cam_x, &cam_y, &r)) {
            // A room fading in: lay it out from its (unverified) camera,
            // re-evaluated every frame until the lock verifies.
            left = clamp_native_offset(cam_x, geometry.width, 240, def_left, r.x0, r.x1, !r.loop_x);
            top = clamp_native_offset(cam_y, geometry.height, 160, def_top, r.y0, r.y1, !r.loop_y);
            p.cam_x = cam_x; p.cam_y = cam_y; p.extent = r;
            p.room = room;
            p.hold = 1;
            p.predicted = true;
            why = "predicted";
        } else if (same_geometry && !immediate && (p.tracking || p.hold > 0) && p.hold < kHoldFrames) {
            // gGame.cur_room already names the next room but its data is not
            // loaded yet (pending load): keep the picture where it is.
            left = p.left; top = p.top;
            ++p.hold;
            why = "hold";
        } else {
            p.hold = 0;
        }
        p.tracking = false;
        p.easing = false;
    } else {
        // A different screen (menu, battle...): centred, as a cut.
        p.tracking = false;
        p.predicted = false;
        p.easing = false;
        p.hold = 0;
    }
    p.valid = true;
    p.width = geometry.width; p.height = geometry.height;
    p.left = left; p.top = top;
    p.why = why;
    if (origin_override && std::strcmp(why, "default") != 0) {
        p.left = std::clamp(override_left, 0, geometry.width - 240);
        p.top = std::clamp(override_top, 0, geometry.height - 160);
    }
}

// ---- HUD layout ----------------------------------------------------------------
// The field UI (BG0 + UI OBJ: dropdown strip, dialogue window, SELECT box,
// Sleep confirm) and the full-screen menus (BG0-2 + all OBJ over the BG3
// background) are laid out against the OUTPUT edges by the engine's HUD
// compositor (gba::g_ws_hud_provider): HudView (mother3_hud_view.cpp)
// detects the screen at the frame-start hook from IO/VRAM signatures and
// publishes per-frame rectangles whose anchors depend only on the output size
// and the default split, so the HUD stays put whatever the camera clamp does
// with the world and at any zoom. MOTHER3_WS_HUD=0 turns it off (validation:
// then the HUD simply moves with the native picture).
HudView hud;
BattleMemoryView battle_memory;
ShopView shop;   // (round 22) the shop screen's backdrop
CreditsView credits;   // (round 40) the ending's cast and staff roll
int last_bm_monster = -2;
int hud_enabled = 1;
HudKind last_hud_kind = HudKind::None;
const char* last_hud_reason = "";
int last_hud_vetoed = 0, last_hud_unlisted = 0, last_hud_box = 0, last_hud_fill = 0;

// A verified field picture still on screen while the game left field mode
// only to fade it: gGame.mode 0xA (fading out to the pause menu after a
// dropdown choice, ~20 frames), 7 (room fade-out) and 6 (room fade-in), under
// the overworld engine (gEngineMode 0..7). The any-mode probe verified the
// camera against VRAM; its margins are authored like a field frame instead of
// pillarboxing a large one-sided black area next to the clamped picture.
bool field_fade(const ViewMemory& m) {
    const unsigned game_mode = m.u8(0x02005C00);
    return m.u8(0x02004848) <= 7 && (game_mode == 0xA || game_mode == 7 || game_mode == 6);
}

// A verified field picture under a full-screen text mode: gGame.mode 3, the
// letter reader (draw_message, decomp rom.cpp, returns early for modes 3, 4
// and 5: the message window is replaced by a text scroller). Measured on
// Hinawa's letter (user bugs S2/S8: room 21 by day and room 1 at night with
// the rain): the letter is BG0 text scrolling over the unchanged field layers
// (gEngineMode 5, mode 0, no blend on BG0, no windows); the any-mode probe
// verifies the camera on every frame. Before, the margins stayed
// pillarboxed (game-mode) for the whole letter. The letter text is a HUD
// layer (HudKind::Center) and stays at the centre of the output; the margins
// show the field around it. A text screen without the field behind it does
// not verify and stays pillarboxed.
// Every text screen of this kind: draw_message skips modes 3, 4 and 5, and
// only three functions ever store them to gGame.mode (a scan of every
// decomp asm store of an immediate to gGame+0): sub_0800494C (3, the letter
// scroller), sub_08004BB8 (4, MODE_TITLE_CARD) and sub_08004CB8 (5, the paged
// notebook: left/right turn pages, sound 0x246), each entered only from the
// script commands cmd_disp_text_special (argument 0/1/2) and cmd_80. All three
// draw BG0 text and run their own frame loop over whatever the screen shows.
// Before, only mode 3 opened the margins: the Pigmask notebook ("Caderno do
// Porco", mode 5, slot6, room 109) was pillarboxed for its whole reading
// (user report round 5).
// (round 44) gGame.mode 2: the field picture kept on screen by a script that
// left the field (room 68's sky, faded out over 600 frames): the same, when
// the any-mode probe verifies it.
bool left_field = false;   // the frame before was one
bool field_left(const ViewMemory& m) { return m.u8(0x02004848) <= 7 && m.u8(0x02005C00) == 2; }

bool field_text(const ViewMemory& m) {
    const unsigned game_mode = m.u8(0x02005C00);
    return m.u8(0x02004848) <= 7 && (game_mode == 3 || game_mode == 4 || game_mode == 5);
}

// The BIOS boot logo ("GAME BOY" / "Nintendo", docs/HD_BOOT_SCREENS.md screen
// 0): the recompiled BIOS runs before the cartridge has executed anything, so
// EWRAM is still all zero (measured: 0 nonzero bytes on every frame from
// power-on to 270, 2631 at 275 once the game has started; a game state has
// tens of thousands). Its picture is OBJ (the letters) and BG3 (the logo, only
// inside the OBJ window: WINOUT 0x3F27 leaves it out elsewhere) in mode 2 over
// a white backdrop; the fades are BLDALPHA on the OBJ and BLDY with the
// backdrop as a first target (BLDCNT 0x3F5F, 0x3FBF), forced blank white
// before and after. Pillarboxed, the margins were black except the side
// columns of the OBJ-only frames (the engine keeps an OBJ-only picture's
// backdrop there), and the forced-blank frames were filled white: black extra
// rows from frame 8, black sides from 116 (BG3 on), white again at 269, which
// read as flicker (user report after ecc4397). On these frames the margins
// and extra rows are composed like the native backdrop instead: nothing but
// the backdrop is drawn there (no BG margin tables, the OBJ window and WIN0/1
// are native-only, hardware OBJ stays clipped to the native picture), with
// the colour effects the native backdrop gets on that line, so the whole
// output stays the backdrop's white through every fade. Read-only.
bool bios_intro(const ViewMemory& m) {
    if (!m.ewram) return false;
    const unsigned dispcnt = m.io16(0x00);
    // Forced blank or mode 2: the only setups of the BIOS logo.
    if (!(dispcnt & 0x0080) && (dispcnt & 7u) != 2) return false;
    constexpr std::size_t kWords = 0x40000 / sizeof(std::uint64_t);
    std::uint64_t w;
    for (std::size_t i = 0; i < kWords; ++i) {
        std::memcpy(&w, m.ewram + i * sizeof w, sizeof w);
        if (w) return false;
    }
    return true;
}
bool last_bios_intro = false;

// ---- Battle screen and battle entry ------------------------------------------
// Battle (gEngineMode 8): BattleView (mother3_battle_view.cpp) continues the
// battle background across the output (hardware ring horizontally, the game's
// own scroll generator, evaluated exactly, on the rows beyond its window
// through the engine's per-row override) and lays the battle HUD out against
// the output edges, on every frame of the battle.
// Field encounter (field_encounter: gGame.mode 8 greyscale, 9 coloured
// overlay, then the fade to black): the any-mode probe still verifies the
// field, so its margins are authored like a fade (they follow the palette),
// and EncounterOverlay continues the BG0 overlay into them.
// MOTHER3_WS_BATTLE=0 turns both off (pillarbox, as before).
BattleView battle;
EncounterOverlay overlay;
int battle_enabled = 1;
// Battle descriptions on by default (mother3_battle_hooks.cpp): the guest
// seams answer only on frames with the widescreen battle layout (taller than
// 160, battle + HUD layout on). MOTHER3_WS_BATTLE_DESC=0 turns them off.
int battle_desc_enabled = 1;
const char* last_battle_reason = "";
BattleView::Mode last_battle_mode = BattleView::Mode::Empty;
int last_band0 = 0, last_band1 = 0, last_hp = -1, last_bbg = -1, last_desc = 0;
unsigned last_hud_bg = 3, last_effect_bg = 0;
const char* last_overlay_reason = "";
int last_overlay_pattern = -1;

// ---- Death screen ("Tentar novamente?") --------------------------------------
// After a lost battle the battle engine (gEngineMode 8) shows a black screen
// with a blue light beam from the top of the picture down onto the fallen
// character, and the question below it. BattleView does not take it (no WIN0,
// no scroll table), so it was pillarboxed: at 384x216 the beam stopped 28
// rows below the top of the output. GameOverView (mother3_battle_view.cpp)
// recognises it and continues every margin / extra-row pixel from the native
// edge pixel nearest to it, after checking that those edge tiles are uniform
// along the continued axis: the beam runs up to the top of the output in its
// native colours on every frame (palette cycling, fades and the brightening
// after "Sim" are all applied live by the compositor), the margins are the
// screen's own black, and everything stays centred (default split).
// MOTHER3_WS_GAMEOVER=0 turns it off (pillarboxed, as before).
GameOverView gameover;
int gameover_enabled = 1;
const char* last_gameover_reason = "";
bool last_gameover_active = false;

// ---- New-game screens (round 6, mother3_intro_view.cpp) -----------------------
// The naming screen (NamingView): the native screen centred, the brown
// background over the rest of the output, the scenery strip framed by a 1 px
// outline (object_provider) (MOTHER3_WS_NAMING=0: pillarboxed). Text cards
// over a black world (gGame.mode 3/4/5, text_card_world_black) are centred
// like a non-field screen instead of where the camera clamp put the room.
NamingView naming;
const char* last_naming_reason = "";
int last_naming_strip = -1;
bool last_text_card = false;
// The placement of a screen that is not the field (a cut): the camera clamp's
// frame-to-frame state starts over.
void place_as_cut(int left, int top, const char* why) {
    auto& p = placement;
    p.tracking = false;
    p.predicted = false;
    p.easing = false;
    p.hold = 0;
    p.valid = true;
    p.width = geometry.width; p.height = geometry.height;
    p.left = left; p.top = top;
    p.why = why;
}

// ---- Binocular view (round 26, slot 5: "Olhar? Sim" by the ropeway, room 236) ----
// (the user) The game masks the view with BG1 (BG1CNT 0x0D41, HOFS/VOFS 0): a
// screen-fixed map of one solid tile (0x1011: tile 0x11 all index 1, PAL 0x21
// = 0x1084, grey 33,33,33) with two circular holes; BG2/BG3 scroll behind it.
// Natively nothing outside the eyepieces is visible, so every margin pixel
// takes that BG1 tile (real BG1: windows, wipes, palette and priority apply as
// natively), and the picture stays at the default (centred) place: the camera
// clamp of the 256-px room slid the eyepieces 28 px. MOTHER3_WS_BINOCULAR=0
// turns it off (the room's margins, as before).
int binocular_enabled = 1;
bool binocular_on = false, last_binocular = false;
std::uint16_t binocular_entry = 0;
bool binocular_scene(const ViewMemory& m, std::uint16_t* entry) {
    // gGame.cur_room: the binocular views (236 by the ropeway; round 31, slot 5:
    // 237, the other one, whose sky showed above the eyepieces)
    const unsigned room = m.u16(0x0200C3AC);
    if ((room != 236 && room != 237) || !m.vram) return false;
    const unsigned disp = m.io16(0x00), cnt = m.io16(0x0A);           // DISPCNT, BG1CNT
    if ((disp & 7) || (disp & 0x80) || !(disp & 0x0200) || (cnt & 0x80)) return false;  // mode 0, shown, BG1 on, 4bpp
    if ((m.io16(0x14) & 0x1FF) || (m.io16(0x16) & 0x1FF)) return false;  // the mask is screen-fixed
    const std::uint32_t map = ((cnt >> 8) & 0x1Fu) * 0x800u;
    const std::uint16_t e = static_cast<std::uint16_t>(m.vram[map] | (m.vram[map + 1] << 8));  // native tile (0,0)
    const std::uint32_t tile = ((cnt >> 2) & 3u) * 0x4000u + (e & 0x3FFu) * 32u;
    if (tile + 32u > 0x10000u) return false;
    const std::uint8_t b = m.vram[tile];
    if (!(b & 0xF) || (b >> 4) != (b & 0xF)) return false;            // one opaque colour index
    for (int i = 1; i < 32; ++i) if (m.vram[tile + i] != b) return false;
    *entry = static_cast<std::uint16_t>(e & 0xF3FFu);                  // solid: flips irrelevant
    return true;
}

// Engine hook (gba::g_ws_view_origin_provider): the placement chosen for the
// frame being composed. A state load is caught here too (current()), so even
// the immediate re-present after a load uses the restored state's placement.
bool current();
int origin_provider(int, int, int extra_x, int extra_y, int* left, int* top) {
    if (!current()) return 0;
    const auto& p = placement;
    if (!p.valid || p.width != 240 + extra_x || p.height != 160 + extra_y) return 0;
    *left = p.left;
    *top = p.top;
    return 1;
}

// The composition in progress is a full GbaPpu::render() (a re-present after
// a load, a pause or a view change: one register value on every line), not the
// scanline compositor. The engine asks the HUD provider first in both.
bool composing_full_render = false;
void reset_wave_rows();
void publish_line_scroll(const ViewMemory& m, ViewStatus status);
void note_hook_oam(const ViewMemory& m);   // late_oam_provider
void box_trace(const char* when, const ViewMemory& m);
extern std::bitset<128> late_hidden;

// Engine hook (gba::g_ws_hud_provider): the HUD layout of the frame being
// composed (prepared at the frame-start hook; a state load is caught by
// current() like every provider).
int hud_provider(const gba::WsComposeOrigin* o, int full_render, gba::WsHudFrame* out) {
    composing_full_render = full_render != 0;
    reset_wave_rows();
    if (!hud_enabled || !o || !current()) return 0;
    // The save / file list is recomposed by the present filter from the
    // native box rectangles (mother3_save_view.cpp): a plain native picture.
    if (save_view_active()) return 0;
    if (battle.active()) return battle.hud(*o, full_render, out);
    return hud.fill(*o, full_render, out);
}
// The frame being latched: the battle list hold (BattleView::latch_hold);
// closing the Battle Memory (B) shows its last complete picture.
int hud_hold_provider(int can_hold) {
    if (!hud_enabled || prepared_epoch != g_runtime_state_epoch || save_view_active()) {
        battle.latch_hold(false);
        return 0;
    }
    // The frame B closes the Battle Memory on, the game re-lays BG1's rows
    // for the key-item list (12 px apart) under the screen still shown: the
    // enemy names squeezed together for a frame (natively 3, measured on the
    // build before round 15b too).
    if (hud.kind() == HudKind::BattleMemory && !std::strcmp(hud.reason(), "battle-memory-closing")) {
        battle.latch_hold(false);
        return can_hold ? 1 : 0;
    }
    return battle.latch_hold(can_hold != 0);
}

// ---- Screen wipes (read_screen_wipe, mother3_extended_view.cpp) ---------------
// The slide transition's WIN0 edge is continued as one vertical edge across
// the whole output at the same fraction of the width: output column
// round(edge * W / 240), every row (extra rows included) and every column
// (the native columns too), WININ on the window's side, WINOUT on the other
// (gba::WsLineOverride split). The wipe then starts at the output's left edge
// and reaches its right edge on the frame the native one does, as a straight
// edge, in the same direction. Only while the margins are open on a field
// frame (pillarboxed frames keep the native wipe). MOTHER3_WS_WIPE=0 turns it
// off (the legacy margins: the room stays visible beside the native wipe).
int wipe_enabled = 1;
bool wipe_on = false;
ScreenWipe wipe;
int wipe_line(gba::WsLineOverride* out) {
    if (!wipe_on || !out) return 0;
    const int W = gba::g_ws_compose_origin.width;
    if (W <= 240) return 0;
    const int split = (wipe.edge * W + 120) / 240;
    out->control_set = 1;
    out->split_set = 1;
    out->split_x = static_cast<std::int16_t>(split);
    out->control = wipe.inside_right ? wipe.winin : wipe.winout;
    out->control_left = wipe.inside_right ? wipe.winout : wipe.winin;
    return 1;
}

// Engine hook (gba::g_ws_line_override_provider): the battle background band
// beyond its window (BattleView::line), else a screen wipe's edge.
int line_provider(int y, int full_render, gba::WsLineOverride* out) {
    if (!current()) return 0;
    if (battle_enabled && battle.line(y, full_render, out)) return 1;
    return wipe_line(out);
}

// Builds both views from the live guest state. Returns the field status.
ViewStatus refresh(const char* origin, bool immediate = false) {
    prepared_epoch = g_runtime_state_epoch;
    scroll_view_note(false);   // set again after hud.prepare when this frame lays out a scroller
    auto* bus = gbarecomp::active_bus();
    if (!geometry.wide || !bus || !geometry.io) {
        view.prepare(ViewMemory{}, 240, 160);  // Native: drops any old table
        probe.prepare(ViewMemory{}, 240, 160);
        margins = &view;
        objects.prepare(ViewMemory{}, view);
        ready_streak = 0;
        margins_open = false;
        placement = Placement{};
        hud.reset();
        battle.reset();
        overlay.reset();
        gameover.reset();
        naming.reset();
        credits.reset();
        wipe_on = false;
        binocular_on = false;
        gba::g_ws_pillarbox = 1;
        gba::g_ws_bg_xy_provider_layers = 0;
        gba::g_ws_margin_only_layers = 0;
        gba::g_ws_window_rows_continuation = 0;
        return ViewStatus::Native;
    }
    // A state load (also when the frame-start hook, not a provider, is the
    // first to see it): views that keep memory across frames start over.
    const bool loaded = anim_epoch != g_runtime_state_epoch;
    if (loaded) {
        objects.reset();
        credits.reset();
        hud.reset();  // dialogue window session (box vs letterbox) restarts from the restored state
        view.clear_hold();   // layer hold: no history from before the load
        probe.clear_hold();
        left_field = false;
        anim_epoch = g_runtime_state_epoch;
    }
    const ViewMemory memory{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                            bus->vram_ptr(), geometry.io, bus->oam_ptr(), bus->pal_ptr()};
    // Lock the camera first (independent of placement), choose where the
    // native picture goes, then author the margins for that placement.
    // (the field's last placement, before lock() forgets it: field_left)
    if (field_left(memory) && !left_field) probe.take_over(memory, view);
    left_field = field_left(memory);
    view.lock(memory, geometry.width, geometry.height);
    const FieldView* cam = &view;
    margins = &view;
    const bool probe_runs = view.status() != ViewStatus::Ready &&
        (!std::strcmp(view.reason(), "game-mode") || !std::strcmp(view.reason(), "engine-mode"));
    if (probe_runs && probe.lock(memory, geometry.width, geometry.height, true) == ViewStatus::Ready) {
        cam = &probe;
        if (field_fade(memory) || field_text(memory) || field_encounter(memory) || field_left(memory)) margins = &probe;
    }
    {
        static const char* last_probe = "";
        const char* pr = probe_runs ? probe.reason() : "";
        if (probe_runs && field_fade(memory) && std::strcmp(pr, last_probe))
            std::fprintf(stderr, "[mother3:view] fade probe %s frame=%llu\n", *pr ? pr : "ok", geometry.frame);
        last_probe = pr;
    }
    // A field fade's window shape the engine has no class for (curtain bars,
    // rotating quads, sawtooth, ovals...): continued row by row instead of the
    // legacy rules (the room at full brightness around a black picture, round
    // 12 audit). Field windows outside fades (dialogue masks) keep the legacy
    // rules.
    gba::g_ws_window_rows_continuation = margins == &probe && field_fade(memory) ? 1 : 0;
    // (round 40, spell sweep) A battle effect drawn through WIN0 (Giant Wave:
    // the water's body is the window's tint up to the crest, full native width
    // on each row) ended at the native edge: battle windows continue row by row
    // too. Off by default (the wave is continued by its BG rows instead):
    // MOTHER3_WS_BATTLE_WINDOW_ROWS=1: on.
    {
        static const bool battle_rows = [] { const char* e = std::getenv("MOTHER3_WS_BATTLE_WINDOW_ROWS"); return e && *e == '1'; }();   // off: it stretched flashes and window-drawn lines (NK Cyborg) into the margins
        if (battle_rows && battle.active()) gba::g_ws_window_rows_continuation = 1;
    }
    // (round 32, slot 2; the user)
    // Room 206's entrance is a left-to-right curtain wipe: continued row by
    // row, the whole left margin opened (and closed) the moment the first
    // native column did. A wipe's rows are stretched over the output width
    // instead (gba_ppu.h, g_ws_window_rows_stretch). MOTHER3_WS_WIPE_STRETCH=0: off.
    {
        static const bool wipe_stretch = [] { const char* e = std::getenv("MOTHER3_WS_WIPE_STRETCH"); return !(e && *e == '0'); }();
        gba::g_ws_window_rows_stretch = wipe_stretch && gba::g_ws_window_rows_continuation ? 1 : 0;
    }
    // The probe's layer hold counts consecutive probe frames only.
    if (!probe_runs) probe.clear_hold();
    choose_placement(*cam, memory, immediate);
    binocular_on = binocular_enabled && binocular_scene(memory, &binocular_entry);
    if (binocular_on != last_binocular) {
        std::fprintf(stderr, "[mother3:binocular] %s frame=%llu entry=%04x dispcnt=%04x\n", binocular_on ? "on" : "off",
                     geometry.frame, unsigned(binocular_entry), memory.io16(0x00));
        last_binocular = binocular_on;
    }
    // New-game screens: the naming screen's own placement; a text card over
    // a black world centred (the world is invisible, the text is not).
    const bool naming_on = naming.prepare(memory, false);
    const bool text_card = !naming_on && field_text(memory) && text_card_world_black(memory);
    if (naming_on) {
        int l = 0, t = 0;
        naming.placement(geometry.width, geometry.height, &l, &t);
        place_as_cut(l, t, "naming");
    } else if (text_card) {
        place_as_cut(geometry.left, geometry.top, "text-card");
    } else if (binocular_on) {
        place_as_cut(geometry.left, geometry.top, "binocular");   // eyepieces centred and still, as natively
    }
    // (round 40) the ending's cast / staff roll / FIM: their own placement
    credits.prepare(memory, geometry.width, geometry.height, geometry.frame);
    {
        int cl = 0, ct = 0;
        if (!naming_on && !text_card && !binocular_on && credits.placement(&cl, &ct)) place_as_cut(cl, ct, "credits");
    }
    if (naming.reason() != last_naming_reason || naming.strip_rows() != last_naming_strip || text_card != last_text_card) {
        if (naming_on || !std::strcmp(last_naming_reason, "naming") || !std::strcmp(last_naming_reason, "naming-confirm") ||
            text_card != last_text_card)
            std::fprintf(stderr, "[mother3:intro] naming=%s strip_rows=%d text_card=%d frame=%llu dispcnt=%04x mode=%u/%u%s\n",
                         naming.reason(), naming.strip_rows(), text_card ? 1 : 0, geometry.frame, memory.io16(0x00),
                         unsigned(memory.u8(0x02004848)), unsigned(memory.u8(0x02005C00)), *origin ? origin : "");
        last_naming_reason = naming.reason();
        last_naming_strip = naming.strip_rows();
        last_text_card = text_card;
    }
    // (round 28, slot 6) the HUD's top bar of the frame before (the cutscene
    // letterbox at the output's top): where the airship's entrance starts
    static int ship_top_cover = 0;
    margins->set_top_cover(ship_top_cover);
    const auto status = margins->place(placement.left, placement.top);
    const bool objects_ready = objects.prepare(memory, *margins);
    if (objects_ready && status == ViewStatus::Ready) objects.clear_sub_rooms(*margins);
    // HUD layout of this frame (after the object binding: actor-owned OAM
    // entries are never HUD). field_ok gates the generic "centred" layout.
    hud.prepare(memory, objects, status == ViewStatus::Ready || cam == &probe, immediate);
    note_hook_oam(memory);
    box_trace("p", memory);
    ship_top_cover = hud_enabled && hud.kind() == HudKind::Dialogue ? hud.stats().h : 0;
    objects.set_hud_box(hud_enabled && hud.kind() == HudKind::Dialogue && hud.stats().box == 1);
    {
        // (round 40; the user) Room 445, the end of the
        // world: Osohe Castle sinks past the burning plain's last ground row
        // into the map's void, natively under the letterbox's bottom bar (native
        // rows 144-159); with the bar moved to the output's bottom those rows
        // showed the void and the castle in it. They keep the bar's colour, one
        // block with the moved bar. MOTHER3_WS_CASTLE_SINK=0: as before.
        static const bool castle_sink = [] { const char* e = std::getenv("MOTHER3_WS_CASTLE_SINK"); return !(e && *e == '0'); }();
        int world_end = status == ViewStatus::Ready ? margins->tower_end_native_row() : -1;
        if (castle_sink && world_end < 0 && memory.u16(0x0200C3AC) == 445) world_end = 124;   // (the native bar + empty box start at row 124)
        hud.set_world_end_row(world_end);
    }
    // (round 27b) room 208's table numbers its own host bank
    if (status == ViewStatus::Ready && margins->tower_active())
        gba::g_ws_host_tiles = FieldView::tower_host_tiles(&gba::g_ws_host_tile_count);
    else if (status == ViewStatus::Ready && margins->sky_active())   // (round 28) the sunflower sky
        gba::g_ws_host_tiles = FieldView::sky_host_tiles(&gba::g_ws_host_tile_count);
    else if (status == ViewStatus::Ready && margins->ship_active())   // (round 28, slot 6) the airship's top
        gba::g_ws_host_tiles = FieldView::ship_host_tiles(&gba::g_ws_host_tile_count);
    else
        gba::g_ws_host_tiles = FieldView::host_tiles(&gba::g_ws_host_tile_count);
    // Upward-scrolling text (round 24): the present pass draws the rows above
    // the moved text layer and the cinema bars (mother3_scroll_view.cpp).
    scroll_view_memory(memory);
    scroll_view_note(hud_enabled && hud.kind() == HudKind::Scroller,
                     hud_enabled && memory.u8(0x02005C00) == 5 && memory.u8(0x02004848) <= 7);
    // Battle Memory: the hovered enemy's battle background behind the layout.
    battle_memory.prepare(memory, hud_enabled && hud.kind() == HudKind::BattleMemory);
    if (battle_memory.monster() != last_bm_monster) {
        if (battle_memory.active())
            std::fprintf(stderr, "[mother3:battle-memory] monster=%d bbg=%d frame=%llu\n", battle_memory.monster(),
                         battle_memory.bbg(), geometry.frame);
        last_bm_monster = battle_memory.monster();
    }
    {
        const auto& s = hud.stats();
        if (hud.kind() != last_hud_kind || hud.reason() != last_hud_reason ||
            s.vetoed != last_hud_vetoed || s.unlisted != last_hud_unlisted || s.box != last_hud_box ||
            (s.fill_k != 0) != (last_hud_fill != 0)) {
            std::fprintf(stderr,
                "[mother3:hud] kind=%s reason=%s frame=%llu h=%d split=%d box=%d fill_col=%+d ui=%d veto=%d "
                "unlisted=%d native_at=%d,%d default=%d,%d view=%dx%d ie=%04x ds=%04x "
                "vh=%08x vofs0=%u gate=%02x%s\n",
                hud_kind_name(hud.kind()), hud.reason(), geometry.frame, s.h, s.split, s.box,
                hud_fill_column_offset(s.fill_k), s.ui_objs, s.vetoed, s.unlisted, placement.left, placement.top,
                geometry.left, geometry.top, geometry.width, geometry.height,
                unsigned(memory.io16(0x200)), unsigned(memory.io16(0x04)),
                unsigned(memory.u32(0x020051F8)), unsigned(memory.io16(0x12) & 0x1FF),
                unsigned(s.gate), hud_enabled ? "" : " (MOTHER3_WS_HUD=0: not applied)");
            last_hud_kind = hud.kind();
            last_hud_reason = hud.reason();
            last_hud_vetoed = s.vetoed;
            last_hud_unlisted = s.unlisted;
            last_hud_box = s.box;
            last_hud_fill = s.fill_k;
        }
    }
    static int logged_w = 0, logged_h = 0;
    if (placement.why != last_why || logged_w != geometry.width || logged_h != geometry.height) {
        const auto& p = placement;
        logged_w = geometry.width; logged_h = geometry.height;
        std::fprintf(stderr,
            "[mother3:camera] %s frame=%llu view=%dx%d native_at=%d,%d (default %d,%d) cam=%d,%d "
            "lock=%s mode=%u/%u room=%d extent=[%d,%d)x[%d,%d) bounds=%d,%d,%d,%d map=%dx%d loop=%d%d\n",
            p.why, geometry.frame, geometry.width, geometry.height, p.left, p.top, geometry.left,
            geometry.top, p.cam_x, p.cam_y, *view.reason() ? view.reason() : "ok",
            unsigned(memory.u8(0x02004848)), unsigned(memory.u8(0x02005C00)),
            p.room, p.extent.x0, p.extent.x1, p.extent.y0, p.extent.y1, p.extent.bounds[0],
            p.extent.bounds[1], p.extent.bounds[2], p.extent.bounds[3], p.extent.map_w,
            p.extent.map_h, p.extent.loop_x ? 1 : 0, p.extent.loop_y ? 1 : 0);
        last_why = placement.why;
    }
    const bool was_open = margins_open;
    // A field frame that shows no world layer at all: the field gates passed
    // (gEngineMode 0..7, gGame.mode 0/1/0xE, no room load, mode 0, no forced
    // blank) but BG1-3 are all off (FieldView: "no-layers"), so the native
    // picture is the backdrop (PAL[0]) plus BG0 and OBJ. Measured: the
    // lightning of the rain scene (slot4, room 17) is one frame of DISPCNT
    // 0x0140 (BG0 only) with PAL[0] = 0x7FFF; the margins were pillarboxed
    // black around a white picture, and the re-open hysteresis kept them
    // black for the next 3 verified frames (user bug K7). Its margins are the
    // backdrop (no tables: every BG margin pixel is see-through, the
    // compositor applies the colour effects as to the native backdrop), and
    // the frame neither closes the margins nor breaks the verified streak.
    const bool backdrop_frame = view.status() == ViewStatus::Unverified && !std::strcmp(view.reason(), "no-layers");
    if (status == ViewStatus::Ready) {
        ++ready_streak;
        // A verified fade (field_fade) opens at once: the hysteresis guards
        // field scenes whose lock flickers, and a fade-in that waited 4 frames
        // would show its (centred) UI cut by the pillarbox meanwhile.
        // The first verified frame after a state load opens at once too (the
        // load is seen here as often as by current(): measured, the 3 frames
        // after every load were pillarboxed, a black flash at each load).
        if (immediate || loaded || margins == &probe || ready_streak >= kReopenFrames || cut_reopens(geometry.frame)) {
            if (!margins_open) margins_opened_at = geometry.frame;
            margins_open = true;
            closed_by_load = false;
        }
    } else if (!backdrop_frame) {
        ready_streak = 0;
        if (margins_open) margins_closed_at = geometry.frame;
        margins_open = false;
        // (another screen, a battle or a menu: the field comes back whole)
        if (!std::strcmp(view.reason(), "room-load") || memory.u8(0x02004848) > 7) closed_by_load = true;
    }
    gba::g_ws_pillarbox = margins_open || backdrop_frame ? 0 : 1;
    // (round 28, user slot 1, room 453) A world faded out by its palettes:
    // the script blacks the screen between an iris close and open with the
    // OBJ palettes all 0 and every BG bank 0 but the ones it does not fade
    // (there bank 11, the text, and part of bank 3, the capsule lights): the
    // native picture is black, but the capsules stand only in the margins and
    // their lit lids stayed on screen over the transition ("alguns elementos
    // do cenario ficam por cima da transicao"). Such a frame shows black
    // margins. MOTHER3_WS_FADE_BLACK=0: off.
    if (status == ViewStatus::Ready && memory.pal && !gba::g_ws_pillarbox) {
        static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_FADE_BLACK"); return !(e && *e == '0'); }();
        auto zero = [&](int from, int bytes) {
            for (int i = from; i < from + bytes; ++i) if (memory.pal[i]) return false;
            return true;
        };
        // (only room 453: a night scene's dark palette, user state m5 of the
        // round 25 regression, passed the test on 3 lone frames while its
        // native picture still showed the dim forest: black margins blinked)
        if (on && memory.ewram && memory.u16(0x0200C3AC) == 453 && zero(0x200, 0x200) && zero(0, 2)) {
            int lit = 0;
            for (int b = 0; b < 16; ++b) lit += !zero(32 * b, 32);
            if (lit <= 2) gba::g_ws_pillarbox = 1;
        }
    }
    // Room layers switched off for a frame or two (FieldView::lock): margins only.
    gba::g_ws_margin_only_layers = status == ViewStatus::Ready && margins_open ? margins->margin_only_layers() : 0u;
    // The BIOS boot logo: margins and extra rows show the backdrop (bios_intro).
    const bool bios_frame = status != ViewStatus::Ready && bios_intro(memory);
    if (bios_frame) gba::g_ws_pillarbox = 0;
    if (bios_frame != last_bios_intro) {
        std::fprintf(stderr, "[mother3:view] bios logo %s frame=%llu dispcnt=%04x\n",
                     bios_frame ? "backdrop margins" : "ended", geometry.frame, memory.io16(0x00));
        last_bios_intro = bios_frame;
    }
    // Full-screen menus fill the output: the background (BG3) continues from
    // HudView::menu_tile into every margin column and extra row.
    if (hud_enabled && hud.kind() == HudKind::FullMenu) gba::g_ws_pillarbox = 0;
    // The Battle Memory paints the whole output (BattleMemoryView::paint).
    if (hud_enabled && (hud.kind() == HudKind::BattleMemory || hud.kind() == HudKind::Shop)) gba::g_ws_pillarbox = 0;
    // (round 22) The shop: the room's last field picture behind it
    // (ShopView). A frame is kept when the player walks the room (gGame.mode
    // 0), the margins show the world, no HUD is up and no fade runs.
    {
        const unsigned bld = memory.io16(0x50);
        const bool fading = ((bld >> 6) & 3) >= 2 && (memory.io16(0x54) & 0x1F);
        const bool field = status == ViewStatus::Ready && !gba::g_ws_pillarbox && memory.u8(0x02004848) <= 7 &&
                           memory.u8(0x02005C00) == 0 && hud.kind() == HudKind::None && !fading;
        shop.prepare(memory, field, hud_enabled && hud.kind() == HudKind::Shop);
    }
    // The naming screen fills the output with its brown (NamingView::tile).
    if (naming_on) gba::g_ws_pillarbox = 0;
    if (binocular_on) gba::g_ws_pillarbox = 0;   // margins = the mask (tile_provider_run)
    publish_line_scroll(memory, status);
    // Battle: the background band fills the output width (BattleView).
    if (battle_enabled) {
        const bool on = battle.prepare(memory, geometry.width, geometry.height, geometry.left, geometry.top,
                                       immediate || loaded, geometry.frame);
        if (on) gba::g_ws_pillarbox = 0;
        // (round 40) line effects traced into the margins: the battle's host tiles
        if (on) {
            std::uint32_t n = 0;
            if (const std::uint8_t* bank = battle.host_tiles(&n)) {
                gba::g_ws_host_tiles = bank;
                gba::g_ws_host_tile_count = n;
            }
        }
        const auto& s = battle.stats();
        if (battle.reason() != last_battle_reason ||
            (on && (s.mode != last_battle_mode || s.band_y0 != last_band0 || s.band_y1 != last_band1 ||
                    s.hp_boxes != last_hp || s.held || s.hud_bg != last_hud_bg || s.effect_bg != last_effect_bg ||
                    s.bbg != last_bbg || (s.desc | s.desc_hidden << 1) != last_desc))) {
            // Only the first frames of a shake / window animation are worth a
            // line: the band is logged when the mode, the HUD layers or the HP
            // boxes change, or when it moves while the reason stays
            // (rate-limited).
            static int band_logs = 0;
            const bool band_only = battle.reason() == last_battle_reason && s.mode == last_battle_mode &&
                                   s.hp_boxes == last_hp && !s.held && s.hud_bg == last_hud_bg &&
                                   s.effect_bg == last_effect_bg && s.bbg == last_bbg &&
                                   (s.desc | s.desc_hidden << 1) == last_desc;
            if (!band_only || band_logs++ < 64)
                std::fprintf(stderr,
                    "[mother3:battle] %s reason=%s frame=%llu mode=%s%s box_rows=%d desc=%d/%d top_objs=%d hp_boxes=%d "
                    "bottom_objs=%d win=%d..%d band=%d..%d rows=%d..%d bbg=%d layers=%d hud_bg=%u effect_bg=%u "
                    "effect_rows=%05x view=%dx%d%s\n",
                    on ? "active" : "off", battle.reason(), geometry.frame, BattleView::mode_name(s.mode),
                    s.held ? "(held)" : "", s.box_rows, s.desc, s.desc_hidden,
                    s.top_objs, s.hp_boxes, s.bottom_objs, s.win_y0, s.win_y1, s.band_y0, s.band_y1, s.start, s.end,
                    s.bbg, s.layers, s.hud_bg, s.effect_bg, s.effect_rows,
                    geometry.width, geometry.height, *origin ? origin : "");
            last_battle_reason = battle.reason();
            last_battle_mode = s.mode;
            last_band0 = s.band_y0; last_band1 = s.band_y1; last_hp = s.hp_boxes;
            last_hud_bg = s.hud_bg; last_effect_bg = s.effect_bg; last_bbg = s.bbg;
            last_desc = s.desc | s.desc_hidden << 1;
        }
        overlay.prepare(memory);
        if (overlay.reason() != last_overlay_reason || overlay.pattern() != last_overlay_pattern) {
            if (std::strcmp(overlay.reason(), "not-overlay") || std::strcmp(last_overlay_reason, "not-overlay"))
                std::fprintf(stderr, "[mother3:encounter] overlay %s reason=%s frame=%llu pattern=%d map=%d margins=%s%s\n",
                             overlay.active() ? "on" : "off", overlay.reason(), geometry.frame, overlay.pattern(),
                             overlay.shown(), margins == &probe ? "probe" : status == ViewStatus::Ready ? "field" : "closed",
                             *origin ? origin : "");
            last_overlay_reason = overlay.reason();
            last_overlay_pattern = overlay.pattern();
        }
        // MOTHER3_WS_ENCOUNTER_TRACE=1: the overlay's map per frame.
        static const bool trace = [] { const char* e = std::getenv("MOTHER3_WS_ENCOUNTER_TRACE"); return e && *e == '1'; }();
        if (trace && overlay.active())
            std::fprintf(stderr, "[mother3:encounter] frame=%llu shown=%d index=%d\n", geometry.frame, overlay.shown(),
                         overlay.index());
    }
    // Death screen: margins and extra rows continue the native edges.
    {
        const bool on = gameover_enabled && gameover.prepare(memory, battle.active());
        if (!gameover_enabled) gameover.reset();
        if (on) gba::g_ws_pillarbox = 0;
        // Logged when it switches on or off, and when a check deeper than
        // "not this screen" (engine mode, display setup, a battle) fails.
        const char* r = gameover.reason();
        const bool shallow = !std::strcmp(r, "engine-mode") || !std::strcmp(r, "dispcnt") ||
                             !std::strcmp(r, "battle") || !std::strcmp(r, "reset");
        if (gameover_enabled && (on != last_gameover_active || (r != last_gameover_reason && !shallow))) {
            const auto& s = gameover.stats();
            std::fprintf(stderr,
                "[mother3:gameover] %s reason=%s frame=%llu dispcnt=%04x bld=%04x/%04x beam=%d..%d fail=bg%d@%d "
                "view=%dx%d%s\n",
                on ? "active" : "off", r, geometry.frame, memory.io16(0x00), memory.io16(0x50), memory.io16(0x52),
                s.beam_x0, s.beam_x1, s.fail_bg, s.fail_at, geometry.width, geometry.height, *origin ? origin : "");
        }
        last_gameover_active = on;
        last_gameover_reason = r;
    }
    // Screen wipe over open field margins (wipe_line).
    {
        const bool on = wipe_enabled && !gba::g_ws_pillarbox && !battle.active() && !gameover.active() && !naming_on &&
                        !(hud_enabled && (hud.kind() == HudKind::FullMenu || hud.kind() == HudKind::BattleMemory || hud.kind() == HudKind::Shop)) &&
                        read_screen_wipe(memory, &wipe);
        if (on != wipe_on)
            std::fprintf(stderr, "[mother3:wipe] %s frame=%llu edge=%d side=%s winin=%02x winout=%02x%s\n",
                         on ? "on" : "off", geometry.frame, on ? wipe.edge : 0,
                         wipe.inside_right ? "right" : "left", wipe.winin, wipe.winout, *origin ? origin : "");
        wipe_on = on;
    }
    if (margins_open != was_open && status == ViewStatus::Ready)
        std::fprintf(stderr, "[mother3:view] margins %s frame=%llu streak=%d\n",
                     margins_open ? "open" : "held", geometry.frame, ready_streak);
    // Fade frames log the field-mode reason they bypassed (" fade").
    if (status != last_status || (status != ViewStatus::Ready && view.reason() != last_reason) ||
        (status == ViewStatus::Ready && view.reason() != last_reason) || *origin) {
        const auto& l2 = margins->layer(2);
        const auto& l3 = margins->layer(3);
        std::fprintf(stderr,
            "[mother3:view] %s%s%s%s%s frame=%llu view=%dx%d+%d+%d bg2=%d/%d(d%d,%d) bg3=%d/%d(d%d,%d)%s\n",
            view_status_name(status), *view.reason() ? " reason=" : "", view.reason(),
            margins == &probe ? " fade" : "", origin,
            geometry.frame, geometry.width, geometry.height, geometry.left, geometry.top,
            l2.compared - l2.mismatched, l2.compared, l2.dx, l2.dy,
            l3.compared - l3.mismatched, l3.compared, l3.dx, l3.dy,
            status == ViewStatus::Ready ? "" : backdrop_frame ? " -> backdrop" : " -> pillarbox");
        last_status = status;
        last_reason = view.reason();
    }
    {
        // Probes beyond the game's streamed BG window (screen shake): not
        // compared by the lock (FieldView::lock). Logged when it changes.
        static int last_unstreamed = 0;
        int unstreamed = 0;
        for (int bg = 1; bg <= 3; ++bg) unstreamed += view.layer(bg).unstreamed;
        if (unstreamed != last_unstreamed) {
            std::fprintf(stderr, "[mother3:view] unstreamed probes bg1=%d bg2=%d bg3=%d frame=%llu status=%s\n",
                         view.layer(1).unstreamed, view.layer(2).unstreamed, view.layer(3).unstreamed,
                         geometry.frame, view_status_name(view.status()));
            last_unstreamed = unstreamed;
        }
    }
    {
        // How each BG is continued (FieldView::lock pass 2b). Logged when it
        // changes on a verified frame, so a scene's overlays show up in the log.
        static LayerMode last_modes[4] = {};
        if (status == ViewStatus::Ready) {
            bool changed = false;
            for (int bg = 1; bg <= 3; ++bg) changed |= margins->layer(bg).mode != last_modes[bg];
            if (changed) {
                for (int bg = 1; bg <= 3; ++bg) last_modes[bg] = margins->layer(bg).mode;
                std::fprintf(stderr, "[mother3:view] layers bg1=%s bg2=%s bg3=%s main=bg%d frame=%llu\n",
                             layer_mode_name(last_modes[1]), layer_mode_name(last_modes[2]),
                             layer_mode_name(last_modes[3]), margins->main_layer_bg(), geometry.frame);
            }
        }
    }
    if (status == ViewStatus::Ready && objects_ready != last_objects_ready) {
        std::fprintf(stderr, "[mother3:objects] %s frame=%llu\n",
                     objects_ready ? "ready" : "unavailable", geometry.frame);
        last_objects_ready = objects_ready;
    }
    return status;
}

// Called by the providers: tables from before a save-state load are stale.
// Rebuild them from the restored state (fails closed like any frame).
bool current() {
    if (prepared_epoch == g_runtime_state_epoch) return true;
    if (refreshing) return false;
    refreshing = true;
    refresh(" origin=state-load", true);
    refreshing = false;
    return prepared_epoch == g_runtime_state_epoch;
}

int tile_provider_run(int bg, int x, int y, std::uint16_t* entry, int* run);
int tile_provider(int bg, int x, int y, std::uint16_t* entry) {
    return tile_provider_run(bg, x, y, entry, nullptr);
}
// gba::g_ws_tilemap_run_provider (round 24 performance): the same answer plus
// how many following columns share it (FieldView::tile_action; every other
// source answers one column at a time).
int tile_provider_run(int bg, int x, int y, std::uint16_t* entry, int* run) {
    if (run) *run = 1;
    if (!current()) { gba::g_ws_pillarbox = 1; return gba::kWsTilemapUnavailable; }
    // (runs, round 41: a menu's margin tile and the battle backgrounds' answer
    // depend on the row only; the effect layers' on the 8-px screen cell)
    if (hud_enabled && hud.kind() == HudKind::FullMenu) {
        if (run) *run = 4096;
        return hud.menu_tile(bg, entry) ? gba::kWsTilemapReplace : gba::kWsTilemapUnavailable;
    }
    if (hud_enabled && (hud.kind() == HudKind::BattleMemory || hud.kind() == HudKind::Shop)) {
        if (run) *run = 4096;
        return gba::kWsTilemapUnavailable;
    }
    if (battle.active()) {
        if (run) *run = bg >= 2 ? 4096 : 8 - (x & 7);
        return battle.tile(bg, x, y, entry);
    }
    if (gameover.active()) return gameover.tile(bg, x, y, entry);
    if (naming.active()) return naming.tile(bg, x, y, entry) ? gba::kWsTilemapReplace : gba::kWsTilemapUnavailable;
    // The binocular mask (binocular_scene): BG1's solid tile everywhere.
    if (binocular_on) {
        if (bg != 1) return gba::kWsTilemapUnavailable;   // under the opaque mask: nothing to author
        *entry = binocular_entry;
        if (run) *run = 4096;                             // the whole row: same answer
        return gba::kWsTilemapReplace;
    }
    // The encounter's coloured overlay (BG0) over the field margins.
    if (bg == 0 && overlay.active()) return overlay.tile(x, y, entry);
    switch (margins->tile_action(bg, x, y, entry, run)) {
    case 1: return gba::kWsTilemapReplace;
    case 2: return gba::kWsTilemapKeepWrapped;  // Wrap layer: the hardware ring continues it
    case 3: return gba::kWsTilemapHostTile;     // authored scenery (FieldView::host_tiles, round 23)
    default: return gba::kWsTilemapUnavailable;
    }
}
// Native edge columns/rows a screen shake pushed outside the game's streamed
// BG window (FieldView::native_stale): sampled through tile_provider.
int native_stale_provider(int bg, int y, int* left, int* right) {
    if (!current() || gba::g_ws_pillarbox || binocular_on) return 0;
    if (hud_enabled && (hud.kind() == HudKind::FullMenu || hud.kind() == HudKind::BattleMemory || hud.kind() == HudKind::Shop)) return 0;
    if (battle.active() || gameover.active() || naming.active()) return 0;
    return margins->native_stale(bg, y, left, right);
}
const gba::WsMarginObjPixel* object_provider(int y, int* left, int* width) {
    if (!current()) { gba::g_ws_pillarbox = 1; return nullptr; }
    if (naming.active()) return naming.outline_row(y, left, width);   // the scenery strip's outline
    if (binocular_on) return nullptr;                     // nothing exists outside the eyepieces
    if (battle.active())
        if (const auto* row = battle.effect_row(y, left, width)) return row;
    return objects.row(y, left, width);
}

// ---- Iris transitions ----------------------------------------------------------
// The script's iris tasks (sub_080152E0 0->240, sub_08015730 0->60,
// sub_080157C4 / sub_08015844 60->240, sub_0801591C 240->0, sub_08016984
// 120->30) draw a midpoint circle (sub_08019408) into the WIN0H table
// gUnknown_02029238 each frame: centre {x, y} at gUnknown_0200B564/66, radius at
// gUnknown_0200B568 (lerped after the draw). The VBlank side copies the table
// to IWRAM 0x030040F0 and DMA0 walks it at HBlank (line y shows table row
// y-1); WININ 0x3F, WINOUT 0. The engine continues WIN0 into the margins from
// the spans of each frame (gba::g_ws_window_continuation). While the circle is
// larger than the native picture (every line fully inside: radius ~144..240
// when opening, 240..~144 when it starts closing) the spans cannot tell its
// size; this hint gives the radius the game draws with. Measured on slot7
// (sub_08015730 + sub_080157C4): the fitted disc is (x, y + 1.5, drawn r +
// 0.07) (+1 line: the HDMA delay, +0.5: pixel centres); when the engine asks,
// the RAM radius is up to one lerp step ahead of the drawn one. The engine uses
// it only on such "full" frames, only if the disc contains the whole native
// picture and only if it agreed with the measured disc on the last frame that
// had one. Read-only.
int iris_hint(int win, gba::WsWindowDisc* out) {
    auto* bus = gbarecomp::active_bus();
    if (win != 0 || !out || !bus) return 0;
    const ViewMemory m{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                       bus->vram_ptr(), nullptr, bus->oam_ptr(), bus->pal_ptr()};
    const int x = m.s16(0x0200B564), y = m.s16(0x0200B566), r = m.s16(0x0200B568);
    if (x < 0 || x >= 240 || y < 0 || y >= 160 || r <= 0 || r > 240) return 0;
    out->cx = float(x);
    out->cy = float(y) + 1.5f;
    out->r = float(r);
    // (round 25, slot 6) the engine samples this at VBlank start, where every
    // iris task (draw the table with B568, VBlankIntrWait, sub_08005C4C, then
    // the lerp) holds the radius the next frame shows; at scanline 0 it was the
    // drawn one on some frames and one step ahead on others (frozen frames and
    // double steps in the margins). r_full: the opening tasks' last drawn disc
    // is 234 before the window switches off (60->240, 3 per step; closing
    // starts from 240): from there the margins are fully open (reach_output).
    out->r_full = 234.0f;
    return 1;
}
// ---- Window lines written by the game's HBlank IRQ routine -------------------
// Every script fade that draws a window shape (box 21, stripes 22, iris 3 after
// set_fade(0,3), ...), except an iris close followed by an iris open
// (sub_0801468C with fade-in style 3 arms DMA0 instead), calls
// sub_08005900(0): HBlank IRQ on, an ARM routine DMA3-copied (0x100 bytes) to
// IWRAM 0x03004B14 (sub_0803D0E4: WIN0H; sub_0803D13C: + WIN1H; sub_0803D474:
// WIN0H + BG scroll). At the HBlank of VCOUNT v <= 0x9D it stores
// gUnknown_030040F0[v] (WIN1: 0x03004230) into WINnH while the flag at
// 0x03004AF0 (WIN1: +2) is set: line v + 1 shows table[v], line 159 keeps
// table[157]. The engine previews only armed HBlank DMAs, so without this the
// continuation dropped at the shape's first line and the margins showed the
// room at full brightness around a black picture (round 12 audit: the box /
// stripes door fades, ~56 scripts). The field's VCount chain (sub_08005730)
// parks the handler at LYC: the lines after it keep the last value written.
// Read-only; a wrong prediction drops the frame at its first mismatching line.
// Drawn values of the last hblank_window_lines call per window (consumed by
// hblank_window_display right after it, the same frame).
std::array<std::array<std::uint16_t, 160>, 2> g_window_disp{};
bool g_window_disp_ok[2] = {false, false};
bool g_window_disp_covered = false;
int g_window_disp_ctl[2] = {-1, -1};
int hblank_window_lines(int win, std::uint16_t line0, std::uint16_t* rows, int count) {
    if (win >= 0 && win <= 1) g_window_disp_ok[win] = false;
    auto* bus = gbarecomp::active_bus();
    if (win < 0 || win > 1 || !rows || count != 160 || !bus || !geometry.io) return 0;
    const ViewMemory m{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                       bus->vram_ptr(), geometry.io, bus->oam_ptr(), bus->pal_ptr()};
    // HBlank interrupt enabled and requested (IME, IE bit 1, DISPSTAT bit 4).
    if (!(m.io16(0x208) & 1) || !(m.io16(0x200) & 2) || !(m.io16(0x04) & 0x10)) return 0;
    constexpr std::uint32_t kHandlers = 0x020051F0;   // gIntrHandlers: +4 HBlank, +8 VCount
    constexpr std::uint32_t kArm = 0x03004B14, kNullsub60 = 0x08005845, kParked = 0x03004B0A;
    const std::uint32_t handler = m.u32(kHandlers + 4);
    if (handler != kArm && !(handler == kNullsub60 && m.u16(kParked))) return 0;
    // An armed HBlank DMA to the same register wins (the engine's own preview).
    for (int ch = 0; ch < 4; ++ch) {
        const unsigned c = m.io16(0xBA + 12 * ch);
        const std::uint32_t dad = m.io16(0xB4 + 12 * ch) | (std::uint32_t(m.io16(0xB6 + 12 * ch)) << 16);
        if ((c & 0x8000) && ((c >> 12) & 3) == 2 && (dad & 0x0FFFFFFEu) == 0x04000040u + 2u * unsigned(win)) return 0;
    }
    struct Routine { std::uint32_t rom; bool win1; };
    static constexpr Routine kRoutines[] = {{0x0803D0E4, false}, {0x0803D13C, true}, {0x0803D474, false}};
    const std::uint8_t* code = m.bytes(kArm, 0x100);
    if (!code) return 0;
    const Routine* found = nullptr;
    for (const auto& r : kRoutines) {
        const std::uint8_t* rom = m.bytes(r.rom, 0x100);
        if (rom && !std::memcmp(code, rom, 0x100)) { found = &r; break; }
    }
    if (!found || (win == 1 && !found->win1)) return 0;
    if (!m.u16(0x03004AF0 + 2u * unsigned(win))) return 0;   // the routine leaves WINnH alone
    // VCount chain: parked at LYC, so lines after LYC keep table[LYC - 1].
    // sub_08005730 at 0x50 only writes BG0VOFS and re-arms LYC 0x83; the park
    // on nullsub_60 is at 0x83 (0xB4 restores the handler). A frame that
    // starts with LYC 0x50 therefore parks at 0x83: before, the preview froze
    // lines 81.. at table[79], an iris read as a disc with a vertical band
    // below it, dropped at line ~84 while closing and was "shape" (margins =
    // the room) while held (round 25, slot 1, room 31; the user).
    // MOTHER3_WS_LYC_CHAIN=0: the frame-start LYC as before.
    static const bool lyc_chain = [] { const char* e = std::getenv("MOTHER3_WS_LYC_CHAIN"); return !(e && *e == '0'); }();
    int last = 157;
    // The PT-BR ROM's handler (0x080055E4, the taller text) parks at 0x7F
    // instead (round 44, room 304: the stage window of the Club Titiboo opens
    // past line 127; the preview missed the park, dropped at line 128 and the
    // margins lit up).
    const std::uint32_t vcount = m.u32(kHandlers + 8);
    if ((m.io16(0x200) & 4) && (vcount == 0x08005731u || (lyc_chain && vcount == 0x080055E5u))) {
        int lyc = int(m.io16(0x04) >> 8);
        if (lyc_chain && lyc == 0x50) lyc = vcount == 0x080055E5u ? 0x7F : 0x83;
        if (lyc >= 1 && lyc <= 158) last = std::min(last, lyc - 1);
    }
    const std::uint32_t table = win ? 0x03004230u : 0x030040F0u;
    rows[0] = line0;
    for (int y = 1; y < count; ++y) rows[y] = m.u16(table + 2u * std::uint32_t(std::min(y - 1, last)));
    // The lines after the park keep the last span (a vertical band under an
    // iris), which the GBA hides under the bottom letterbox bar of the same
    // chain (round 25, slot 1: native rows ~124-159 black); the widened layout
    // moves that bar to the output's bottom edge and the band showed as a
    // rectangle under the circle. They are drawn
    // with the game's own table (the whole circle): hblank_window_display.
    g_window_disp_ok[win] = false;
    static const bool band_fix = [] { const char* e = std::getenv("MOTHER3_WS_PARK_DISPLAY"); return !(e && *e == '0'); }();
    // Only with the bars laid out: without them (the blinds between rooms,
    // round 44) the native picture shows those lines and stays as it is; the
    // margins follow the table's shape (hblank_window_display returns 2).
    g_window_disp_covered = hud_enabled && current() && hud.kind() == HudKind::Dialogue;
    if (band_fix && last < 157) {
        for (int y = 0; y < count; ++y)
            // (line 159 drawn with the table's row 158: the hardware keeps row 157
            // there, a flat ledge under the circle's bottom)
            g_window_disp[win][std::size_t(y)] = y == 0 ? rows[0] : m.u16(table + 2u * std::uint32_t(std::min(y - 1, 158)));
        g_window_disp_ok[win] = true;
        // the park also writes WINOUT 0x11 (BG0 + OBJ outside the window): the
        // sprites' feet showed in the black under the circle; those lines keep
        // the frame's controls (the user)
        g_window_disp_ctl[win] = last + 1;
    }
    return 1;
}
int hblank_window_display(int win, const std::uint16_t* rows, std::uint16_t* disp, int count, int* ctl_from) {
    if (win < 0 || win > 1 || !rows || !disp || count != 160 || !g_window_disp_ok[win]) return 0;
    g_window_disp_ok[win] = false;
    std::memcpy(disp, g_window_disp[win].data(), sizeof(std::uint16_t) * 160);
    if (ctl_from) *ctl_from = g_window_disp_ctl[win];
    return g_window_disp_covered ? 1 : 2;
}
// ---- Wave transitions (per-line scroll) --------------------------------------
// The flashback wave (slot5: room 18 fades out waving, room 1 fades in) shifts
// every native line by its own HOFS from the game's HBlank tables (LineScroll,
// mother3_extended_view.cpp). FieldView locks such a layer at the HOFS without
// the effect and shifts each native row by its live register (row_shift), so
// the margins of native rows wave with the picture. The extra rows above and
// below it are composed once, with the frame-start / post-line-159 registers,
// so they were flat bands under a waving picture. This engine hook
// (gba::g_ws_bg_xy_provider, layers in g_ws_bg_xy_provider_layers, set per
// frame) moves an extra row's samples by the difference between the register
// it is composed with and the periodic continuation of the native lines, so
// the wave goes on above and below the picture with the same phase and
// amplitude: above, of the table's lines 1..period (LineScroll::
// continued_above: the band is composed before line 1 is drawn); below, of
// the HOFS the native rows were drawn with, recorded by this same hook
// (continue_below: the game parks its handler for the last 28 lines, which
// then stay flat, and so does the band below). The tile lookup follows the
// moved column (FieldView::tile). Native rows, full re-renders (one register
// on every line: the native rows do not wave either) and frames with windows
// are left alone. MOTHER3_WS_LINE_SCROLL=0 turns the whole line-scroll
// handling off; MOTHER3_WS_WAVE_TRACE=1 logs it per frame, =2 also checks the
// drawn native lines against the table, =3 dumps BG2's lines.
int wave_trace = -1;
struct WaveRowCache { int y = 1 << 30; int live = -1; int delta = 0; bool ok = false; };
std::array<WaveRowCache, 4> wave_rows;
// HOFS each native row of the composition in progress was drawn with, per BG
// (-1: not seen). The rows below the picture continue these (the game can
// stop its table mid-frame), the rows above the table's prediction.
std::array<std::array<int, 160>, 4> wave_drawn;
std::array<int, 4> wave_drawn_y;
// Round 17 (slot 6, the Hinawa flashback): with the cutscene letterbox up the
// game parks its HOFS handler from native line 128; on the GBA those lines lie
// under the box (rows 124-159) and nobody sees them, but the HUD layout shows
// the world there: a flat band under a waving picture (in every build). A box
// row whose live HOFS is parked (same as the line above) continues the wave
// drawn one period up; wave_row_delta shifts the whole row (native columns
// included) by that, and continue_below then finds the period for the band.
std::array<int, 4> wave_row_delta{};
std::array<int, 4> wave_live_prev{};
void reset_wave_rows() {
    wave_rows.fill(WaveRowCache{});
    for (auto& r : wave_drawn) r.fill(-1);
    wave_drawn_y.fill(-1);
    wave_row_delta.fill(0);
    wave_live_prev.fill(-1);
}
int wave_checked = 0, wave_mismatched = 0, wave_first_bad = -1, wave_first_live = 0, wave_first_want = 0;
int wave_below_period = 0, wave_table_lines = 0, wave_first_table = -1;
int line_scroll_xy(int bg, int x, int y, int* source_x, int* source_y) {
    if (bg < 1 || bg > 3 || !geometry.io) return 0;
    // (round 28, slot 6) the airship comes out of the output's top edge
    // (FieldView::ship_entry): BG1's rows above the native picture are drawn
    // lifted (a source row further down)
    if (bg == 1 && y < 0 && !composing_full_render && current() && margins->ship_entry_offset() > 0) {
        *source_x = x;
        *source_y = y + margins->ship_entry_offset();
        return 1;
    }
    // (round 38, slot 7) room 228's limousine drives in from the output's left
    // edge (FieldView::limo_drive): BG1's left margin is drawn shifted left
    // (beyond the shift: the native picture's left columns of a layer that
    // holds only the limousine, see-through)
    if (bg == 1 && !composing_full_render && current() && margins->limo_drive_offset() > 0) {
        if (x >= 0) return 0;
        if (x + margins->limo_drive_offset() >= 0) return -1;
        *source_x = x + margins->limo_drive_offset();
        *source_y = y;
        return 1;
    }
    const int live = int(geometry.io[0x10 + 4 * bg] | (geometry.io[0x11 + 4 * bg] << 8)) & 0x1FF;
    if (y >= 0 && y < 160) {
        // First call of the row (the PPU asks for every column in turn).
        if (wave_drawn_y[bg] != y && !composing_full_render) {
            wave_drawn_y[bg] = y;
            const auto& ls = margins->line_scroll();
            int drawn = live;
            static const bool box_wave = [] { const char* e = std::getenv("MOTHER3_WS_BOX_WAVE"); return !(e && *e == '0'); }();
            const int p = (ls.bgs & (1u << bg)) ? ls.period[bg] : 0;
            if (box_wave && p > 1 && y >= 124 && y - p >= 0 && live == wave_live_prev[bg] && hud_enabled &&
                hud.kind() == HudKind::Dialogue && wave_drawn[bg][y - p] >= 0)
                drawn = wave_drawn[bg][y - p];
            wave_live_prev[bg] = live;
            wave_drawn[bg][y] = drawn;
            wave_row_delta[bg] = ((drawn - live) % 512 + 512 + 256) % 512 - 256;
            if (wave_trace >= 2 && (ls.bgs & (1u << bg)) && y >= 1 && y <= 158) {
                if (live == ls.line[bg][y]) {
                    ++wave_table_lines;
                    if (wave_first_table < 0 || y < wave_first_table) wave_first_table = y;
                }
                if (ls.above_ok && y <= ls.period[bg]) {
                    ++wave_checked;
                    if (live != ls.line[bg][y] && !wave_mismatched++) {
                        wave_first_bad = y; wave_first_live = live; wave_first_want = ls.line[bg][y];
                    }
                }
            }
        }
        if (!wave_row_delta[bg] || composing_full_render || !current()) return 0;
        *source_x = x + wave_row_delta[bg];
        *source_y = y;
        return 1;
    }
    if (composing_full_render || !current()) return 0;
    auto& c = wave_rows[bg];
    if (c.y != y || c.live != live) {
        int want = 0, period = 0;
        c.y = y;
        c.live = live;
        c.ok = y < 0 ? margins->line_scroll().continued_above(bg, y, &want)
                     : continue_below(wave_drawn[bg].data(), y, &period, &want);
        if (y >= 160) wave_below_period = c.ok ? period : -1;
        c.delta = c.ok ? ((want - live) % 512 + 512 + 256) % 512 - 256 : 0;
    }
    if (!c.ok || !c.delta) return 0;
    *source_x = x + c.delta;
    *source_y = y;
    return 1;
}

// Frame start: which layers the hook serves this frame (the table-driven
// layers of verified margins without a window, else none), and the log.
void publish_line_scroll(const ViewMemory& m, ViewStatus status) {
    if (wave_trace < 0) {
        const char* t = std::getenv("MOTHER3_WS_WAVE_TRACE");
        wave_trace = t && *t ? std::atoi(t) : 0;
    }
    const auto& ls = margins->line_scroll();
    // The hook also records the native rows (continue_below), so it serves
    // every table-driven layer of a verified frame without windows.
    const unsigned mask = status == ViewStatus::Ready && !(m.io16(0) & 0xE000) ? ls.bgs : 0;
    gba::g_ws_bg_xy_provider_layers = mask | (status == ViewStatus::Ready && (margins->ship_entry_offset() > 0 ||
                                                                              margins->limo_drive_offset() > 0) ? 2u : 0u);
    if (wave_trace >= 2 && (wave_checked || wave_below_period || wave_table_lines)) {
        std::fprintf(stderr, "[mother3:wave] frame %llu: drawn as the table: %d lines from line %d; "
                     "above checked=%d mismatched=%d; below_period=%d",
                     geometry.frame - 1, wave_table_lines, wave_first_table, wave_checked, wave_mismatched,
                     wave_below_period);
        if (wave_mismatched)
            std::fprintf(stderr, " first y=%d drawn=%d table=%d", wave_first_bad, wave_first_live, wave_first_want);
        std::fprintf(stderr, "\n");
    }
    if (wave_trace >= 3 && wave_drawn_y[2] >= 0) {
        std::fprintf(stderr, "[mother3:wave] frame %llu drawn bg2:", geometry.frame - 1);
        for (int y = 0; y < 160; ++y) std::fprintf(stderr, " %d", wave_drawn[2][y]);
        std::fprintf(stderr, "\n[mother3:wave] frame %llu table bg2:", geometry.frame);
        for (int y = 0; y < 160; ++y) std::fprintf(stderr, " %d", int(ls.line[2][y]));
        std::fprintf(stderr, "\n");
    }
    wave_checked = wave_mismatched = wave_below_period = wave_table_lines = 0;
    wave_first_table = -1;
    reset_wave_rows();
    // Logged when the set of waving layers or their period changes, and every
    // frame with MOTHER3_WS_WAVE_TRACE.
    static unsigned last_bgs = 0, last_mask = 0;
    static std::array<int, 4> last_period{};
    if (ls.bgs != last_bgs || mask != last_mask || ls.period != last_period || (wave_trace && ls.bgs)) {
        std::fprintf(stderr, "[mother3:wave] frame=%llu bgs=%x continued=%x", geometry.frame, ls.bgs, mask);
        for (int bg = 1; bg <= 3; ++bg)
            if (ls.bgs & (1u << bg))
                std::fprintf(stderr, " bg%d(nominal=%d live=%d period=%d max=%d)", bg, ls.nominal[bg],
                             int(m.io16(0x10 + 4 * bg) & 0x1FF), ls.period[bg], ls.max_shift[bg]);
        std::fprintf(stderr, " above=%d status=%s\n", ls.above_ok ? 1 : 0, view_status_name(status));
        last_bgs = ls.bgs;
        last_mask = mask;
        last_period = ls.period;
    }
}

// Margin actor continuity (ObjectView): the hardware entries of an actor the
// margins present elsewhere this frame are left out of the expanded render.
// Such an actor is natively unseen (its pixels are outside the native rect or
// under rows BG0 covers), so the native picture does not change; without this
// the HUD layout's world under the letterbox box rows would show them as a
// double. In battle, the description box's "SELECT" sprite while the
// descriptions are automatic (BattleView::suppressed). Every other entry is
// declined (hardware placement).
// (round 39c) its composition order among the sprites of its new place
int obj_order_provider(int oam_index) {
    int dx = 0, dy = 0;
    if (!current() || binocular_on || !objects.shifted(oam_index, &dx, &dy)) return -1;
    return objects.shifted_order(oam_index);
}
// (round 39b) the Y half of an entry ObjectView presents shifted (kDrawShift)
int obj_attr_y_provider(int oam_index, std::uint16_t, std::uint16_t, std::uint16_t, int* out_y) {
    int dx = 0, dy = 0;
    if (!out_y || !current() || binocular_on || !objects.shifted(oam_index, &dx, &dy) || !dy) return 0;
    *out_y += dy;
    return 1;
}
// priority-0 effect sprites placed whole: only on the animations checked
// (Brainshock / Hypnosis / Paralysis Omega, Mr. Genetor recharging / reviving);
// elsewhere they stretched flashes and thin lines into the margins (round 40)
bool fx_wide_anim() {
    switch (mother3::last_battle_animation()) {
    case 37: case 41: case 39: case 140: case 141: return true;
    default: return false;
    }
}
int obj_attr_x_provider(int oam_index, std::uint16_t attr0, std::uint16_t attr1, std::uint16_t attr2, int* out_x) {
    // (round 39, slot 9; the user) Battle: an enemy (OBJ priority 2/3; the HUD uses 0/1) standing
    // partly beyond the screen's side (the Absolutely Safe Capsule, OAM x 496 =
    // -16) was cut at the native edge (the hardware OBJ stays in the native
    // columns). It is placed at its signed X and anchored to the output: its
    // parts beyond the edge show in the margins. MOTHER3_WS_BATTLE_OBJ_WIDE=0: off.
    static const bool wide_on = [] { const char* e = std::getenv("MOTHER3_WS_BATTLE_OBJ_WIDE"); return !(e && *e == '0'); }();
    // (the capsule also uses priority 1 once it is in front of Porky: any
    // entry the battle layout does not count as HUD, priority 0 never)
    // (round 40, spell sweep) priority 0 too, when no HUD entry: Brainshock /
    // Hypnosis / Paralysis Omega's rings and Mr. Genetor's bolts are priority-0
    // effect sprites crossing the screen's sides. MOTHER3_WS_BATTLE_FX_WIDE=0: off.
    static const bool fx_wide = [] { const char* e = std::getenv("MOTHER3_WS_BATTLE_FX_WIDE"); return !(e && *e == '0'); }();
    if (out_x && wide_on && current() && battle.active() && !battle.suppressed(oam_index) && !battle.hud_obj(oam_index) &&
        (((attr2 >> 10) & 3) >= 1 || (fx_wide && fx_wide_anim())) && (attr0 & 0x300) != 0x200) {
        static constexpr int kW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
        const int shape = attr0 >> 14, size = attr1 >> 14;
        const int raw = int(attr1 & 511);
        const int sx = raw >= 256 ? raw - 512 : raw;
        const int w = shape < 3 ? kW[shape][size] * ((attr0 & 0x300) == 0x300 ? 2 : 1) : 0;
        // only a sprite the native picture shows in part (never one the game parks
        // wholly beyond the screen's side), or a piece of one: wholly beyond the
        // side within 64 px, of a palette a piece crossing that side has
        // (palettes per side, worked out once per frame)
        static unsigned long long pal_frame = ~0ull;
        static unsigned pal_left = 0, pal_right = 0;
        if (pal_frame != geometry.frame) {
            pal_frame = geometry.frame;
            pal_left = pal_right = 0;
            auto* bus = gbarecomp::active_bus();
            const std::uint8_t* oam = bus ? bus->oam_ptr() : nullptr;
            for (int k = 0; oam && k < 128; ++k) {
                const unsigned a0 = oam[k * 8] | (oam[k * 8 + 1] << 8), a1 = oam[k * 8 + 2] | (oam[k * 8 + 3] << 8),
                               a2 = oam[k * 8 + 4] | (oam[k * 8 + 5] << 8);
                if ((a0 & 0x300) == 0x200 || (a0 >> 14) >= 3) continue;
                const int kx = int(a1 & 511) >= 256 ? int(a1 & 511) - 512 : int(a1 & 511);
                const int kw = kW[a0 >> 14][a1 >> 14] * ((a0 & 0x300) == 0x300 ? 2 : 1);
                if (kx < 0 && kx + kw > 0) pal_left |= 1u << (a2 >> 12);
                if (kx < 240 && kx + kw > 240) pal_right |= 1u << (a2 >> 12);
            }
        }
        const unsigned pbit = 1u << (attr2 >> 12);
        const bool piece = (sx + w <= 0 && sx + w > -64 && (pal_left & pbit)) || (sx >= 240 && sx < 304 && (pal_right & pbit));
        if (w && ((sx < 240 && sx + w > 0) || piece)) {
            *out_x = sx;
            return gba::kWsObjOutputAnchored;
        }
    }
    if (out_x && late_hidden.any() && oam_index >= 0 && oam_index < 128 && late_hidden[std::size_t(oam_index)]) {
        *out_x = -4096;
        return gba::kWsObjPlaced;
    }
    // (round 39b) an entry ObjectView presents shifted (kDrawShift)
    {
        int dx = 0, dy = 0;
        if (out_x && current() && !binocular_on && objects.shifted(oam_index, &dx, &dy)) {
            const int raw = int(attr1 & 511);
            *out_x = (raw >= 256 ? raw - 512 : raw) + dx;
            return gba::kWsObjPlaced;
        }
    }
    if (!out_x || !current() || binocular_on ||
        !(objects.suppressed_attrs(oam_index, attr0, attr1, attr2) || battle.suppressed(oam_index)))
        return gba::kWsObjDecline;
    *out_x = -4096;   // far outside the output: drawn nowhere (native clip and output bounds)
    return gba::kWsObjPlaced;
}

// Late frame commit (gba::g_ws_late_commit_provider, round 6). MOTHER 3 does
// its per-frame VBlank work after VBlankIntrWait in the main loop: the field's
// sub_08005C4C (shadow registers -> IO in sub_08005FB4, then OAM, the BG
// tilemap ring and the palette by DMA3 in sub_080061CC), the title logo's
// sub_08056C8C (OAM, tiles by CpuSet, maps, palette). When the frame's logic
// ran long, that work ends during the first visible lines: measured in the
// intro tour (slot3) register commit at line 10-13, tilemap DMA at 11-15,
// palette at 19; on the MOTHER 3 logo (slot5 frame 48) the new tile set is
// copied until line 33. Those rows show the previous frame's scroll and tiles.
// Natively the field's are under the 16-row cutscene letterbox, which the HUD
// layout moves to the output edge, and the rows above the native picture are
// composed at scanline 0 with the old registers: the scenery jumped back and
// forth by a pixel and tore at native rows 0-15 for one frame (user report
// round 6, slots 2-4); the logo's dotted line was native row 0 showing the
// first bytes of the old tile behind the new blank tile (slot5). Every such
// commit ends with a full palette copy by DMA3 (1 KB to 0x05000000), the last
// step of both routines: the rows up to that line are recomposed with the
// registers of the next row and the final VRAM. Battle has its own VBlank work
// and seams (BattleView) and is left alone. MOTHER3_WS_LATE_COMMIT=0 turns
// this off.
constexpr int kLateCommitMaxLine = 64;   // below the dialogue split (line 79)
int late_commit_provider(const gba::WsVisibleDma* dmas, int count) {
    auto* bus = gbarecomp::active_bus();
    if (!bus || !dmas || count <= 0) return 0;
    if (bus->ewram_ptr()[0x4848] == 8) return 0;   // gEngineMode: battle
    int rows = 0;
    for (int i = 0; i < count; ++i) {
        const gba::WsVisibleDma& d = dmas[i];
        if (d.dest == 0x05000000u && d.bytes >= 0x400u && d.line < kLateCommitMaxLine)
            rows = std::max(rows, int(d.line) + 1);
    }
    return rows;
}
// (round 41; the user) When that VBlank work overruns, the frame's
// OAM is copied during the first visible lines, after the views were prepared
// with the old one: on the frame a talk's first text appears (2 of 604 talks,
// rooms 22 and 82) the name tag's sprites were in no list, so they stayed at
// their native place, 12 px above the moved box, for that one frame. Here the
// new entries are matched with the old ones (same tile, palette and shape,
// nearest position) and what the views decided per entry moves with them; the
// UI sprites are then found again (HudView::late_oam). Asked once per late
// OAM copy, before the next row is composed. MOTHER3_WS_LATE_OAM=0: off.
std::array<std::uint8_t, 1024> hook_oam{};
bool hook_oam_valid = false;
unsigned hook_dispcnt = 0;
std::bitset<128> late_hidden;   // new UI sprites of a window whose BG0 is not laid out yet
void note_hook_oam(const ViewMemory& m) {
    late_hidden.reset();
    hook_oam_valid = m.oam != nullptr;
    if (m.oam) std::memcpy(hook_oam.data(), m.oam, hook_oam.size());
    hook_dispcnt = m.io16(0x00);
}
// MOTHER3_HUD_BOX_TRACE=1: per dialogue frame, the message's parts in memory
// (HudView::text_parts) and whether the box is laid out ("p" at the frame
// start, "l" after a late OAM copy).
void box_trace(const char* when, const ViewMemory& m) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_HUD_BOX_TRACE"); return e && *e == '1'; }();
    if (!on || hud.kind() != HudKind::Dialogue) return;
    std::fprintf(stderr, "[boxt] %s %llu parts=%u box=%d win=%02x%02x%02x txt=%02x mode=%u room=%u\n", when, geometry.frame,
                 hud.text_parts(m), hud.dialogue_box() ? 1 : 0, unsigned(m.u8(0x0200F084)), unsigned(m.u8(0x0200F085)),
                 unsigned(m.u8(0x0200F086)), unsigned(m.u8(0x0201AB40)), unsigned(m.u8(0x02005C00)), unsigned(m.u16(0x0200C3AC)));
}
int late_oam_provider(const std::uint8_t* oam, gba::WsHudFrame* f) {
    auto* bus = gbarecomp::active_bus();
    if (!bus || !oam || !hook_oam_valid || !hud_enabled || prepared_epoch != g_runtime_state_epoch || battle.active() ||
        save_view_active() || bus->ewram_ptr()[0x4848] == 8 || !std::memcmp(oam, hook_oam.data(), hook_oam.size()))
        return 0;
    struct Entry { bool shown = false; int x = 0, y = 0; unsigned pal = 0, key = 0; };
    auto read = [](const std::uint8_t* o, int i) {
        const std::uint8_t* e = o + i * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
        Entry r;
        r.shown = (a0 & 0x300) != 0x200;
        r.x = int(a1 & 0x1FF); if (r.x & 0x100) r.x -= 0x200;
        r.y = int(a0 & 0xFF); if (r.y >= 160) r.y -= 256;
        r.pal = a2 >> 12;
        r.key = (a2 & 0x3FF) | (r.pal << 10) | ((a0 >> 14) << 14) | ((a1 >> 14) << 16);
        return r;
    };
    std::array<Entry, 128> was{}, now{};
    for (int i = 0; i < 128; ++i) { was[std::size_t(i)] = read(hook_oam.data(), i); now[std::size_t(i)] = read(oam, i); }
    std::array<std::int16_t, 128> from;
    from.fill(-1);
    std::bitset<128> used;
    for (std::size_t i = 0; i < 128; ++i) {
        if (!now[i].shown) continue;
        int best = -1, cost = 33;
        for (std::size_t j = 0; j < 128; ++j) {
            if (used[j] || !was[j].shown || was[j].key != now[i].key) continue;
            const int d = std::abs(was[j].x - now[i].x) + std::abs(was[j].y - now[i].y);
            if (d < cost || (d == cost && i == j)) { cost = d; best = int(j); }
        }
        if (best >= 0) { from[i] = std::int16_t(best); used.set(std::size_t(best)); }
    }
    // the same tiles under another shape: an actor's pose of other pieces
    for (std::size_t i = 0; i < 128; ++i) {
        if (!now[i].shown || from[i] >= 0) continue;
        int best = -1, cost = 33;
        for (std::size_t j = 0; j < 128; ++j) {
            if (used[j] || !was[j].shown || (was[j].key & 0x3FFF) != (now[i].key & 0x3FFF)) continue;
            const int d = std::abs(was[j].x - now[i].x) + std::abs(was[j].y - now[i].y);
            if (d < cost) { cost = d; best = int(j); }
        }
        if (best >= 0) { from[i] = std::int16_t(best); used.set(std::size_t(best)); }
    }
    // a sprite that changed its tile (an animation step) in its own place
    for (std::size_t i = 0; i < 128; ++i)
        if (now[i].shown && from[i] < 0 && was[i].shown && !used[i] && was[i].pal == now[i].pal) {
            from[i] = std::int16_t(i);
            used.set(i);
        }
    objects.late_oam(from, oam);
    objects.late_pieces(from, hook_oam.data(), oam);
    std::memcpy(hook_oam.data(), oam, hook_oam.size());
    int ui = 0;
    if (f && hud.kind() != HudKind::None) {
        const ViewMemory m{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                           bus->vram_ptr(), geometry.io, oam, bus->pal_ptr()};
        const bool box = hud.dialogue_box();
        hud.late_oam(m, objects);
        box_trace("l", m);
        gba::WsHudFrame g{};
        if (hud.fill(gba::g_ws_compose_origin, 0, &g)) {
            if (hud.dialogue_box() != box) *f = g;   // the box group comes or goes with its text
            std::copy(std::begin(g.obj_hud), std::end(g.obj_hud), f->obj_hud);
            std::copy(std::begin(g.obj_region), std::end(g.obj_region), f->obj_region);
        }
        ui = hud.stats().ui_objs;
    } else if (!(hook_dispcnt & 0x100)) {
        // No layout this frame because BG0 was off when it started: the new
        // text sprites of the window that comes on wait for the next frame, as
        // the window does (GbaPpu::recompose_without_layers).
        for (std::size_t i = 0; i < 128; ++i) {
            const unsigned tile = now[i].key & 0x3FF;
            if (now[i].shown && from[i] < 0 &&
                ((now[i].pal == 15 && tile >= 0x2C0 && tile < 0x380) || (now[i].pal == 12 && tile >= 0x380 && tile < 0x3C0)))
                late_hidden.set(i);
        }
    }
    static const bool trace = [] { const char* e = std::getenv("GBARECOMP_WS_LATE_LOG"); return e && *e == '1'; }();
    if (trace)
        std::fprintf(stderr, "[mother3:hud] late oam frame=%llu kind=%s ui=%d hidden=%d\n", geometry.frame,
                     hud_kind_name(hud.kind()), ui, int(late_hidden.count()));
    return 1;
}
// After a recomposed late commit (gba::g_ws_margin_refresh_provider): the
// battle entry's coloured overlay map the commit wrote during the frame
// (EncounterOverlay::refresh_shown, room 623).
int margin_refresh_provider() {
    auto* bus = gbarecomp::active_bus();
    if (!bus || !overlay.active() || prepared_epoch != g_runtime_state_epoch) return 0;
    const ViewMemory m{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                       bus->vram_ptr(), geometry.io, bus->oam_ptr(), bus->pal_ptr()};
    const int before = overlay.index();
    const bool changed = overlay.refresh_shown(m);
    static const bool trace = [] { const char* e = std::getenv("MOTHER3_WS_ENCOUNTER_TRACE"); return e && *e == '1'; }();
    if (trace)
        std::fprintf(stderr, "[mother3:encounter] vblank refresh %d -> %d\n", before, overlay.index());
    return changed ? 1 : 0;
}
} // namespace

// Discord presence (mother3_discord.cpp): the death screen this frame.
bool gameover_screen_active() { return gameover.active(); }

void install_extended_view(std::uint32_t, std::uint32_t) {
    if (!rom_selected()) return;
    gba::g_ws_tilemap_provider = tile_provider;
    {
        // MOTHER3_WS_TILE_RUNS=0: one question per margin pixel (as before).
        const char* e = std::getenv("MOTHER3_WS_TILE_RUNS");
        gba::g_ws_tilemap_run_provider = e && *e == '0' ? nullptr : tile_provider_run;
    }
    gba::g_ws_host_tiles = FieldView::host_tiles(&gba::g_ws_host_tile_count);
    // A screen shake past the streamed BG window: the native picture's stale
    // edge columns/rows take the room map like the margins (FieldView::
    // native_stale). MOTHER3_WS_SHAKE_EDGE=0 leaves them as the hardware shows them.
    {
        const char* e = std::getenv("MOTHER3_WS_SHAKE_EDGE");
        gba::g_ws_native_stale_provider = e && *e == '0' ? nullptr : native_stale_provider;
    }
    // A pillarboxed frame whose native picture is one colour (the white of a
    // fade to white during a room load, a lightning flash) fills the output
    // with it instead of black bars. MOTHER3_WS_UNIFORM_FILL=0 turns it off.
    {
        const char* e = std::getenv("MOTHER3_WS_UNIFORM_FILL");
        gba::g_ws_uniform_native_fill = e && *e == '0' ? 0 : 1;
    }
    // (round 44) A frame whose margins are closed while the native picture is
    // still the last open frame's keeps that frame's output: the camera state
    // of a cut is written 1-2 frames before the new picture, and a room load
    // starts while the old room is on screen; the sides went black meanwhile.
    // MOTHER3_WS_KEEP_PICTURE=0 turns it off.
    {
        const char* e = std::getenv("MOTHER3_WS_KEEP_PICTURE");
        gba::g_ws_keep_last_picture = e && *e == '0' ? 0 : 1;
    }
    // A VBlank commit that ends during the first visible lines: those rows
    // and the rows above the picture are recomposed with the committed state
    // (late_commit_provider). MOTHER3_WS_LATE_COMMIT=0 turns it off.
    {
        const char* e = std::getenv("MOTHER3_WS_LATE_COMMIT");
        gba::g_ws_late_commit_provider = e && *e == '0' ? nullptr : late_commit_provider;
        gba::g_ws_margin_refresh_provider = e && *e == '0' ? nullptr : margin_refresh_provider;
        const char* o = std::getenv("MOTHER3_WS_LATE_OAM");
        gba::g_ws_late_oam_provider = o && *o == '0' ? nullptr : late_oam_provider;
    }
    // Margins are authored from the room map, independent of native windows;
    // also required for extra rows (zoom-out).
    gba::g_ws_authored_margin_layers = 1;
    // Hardware OBJ stays inside the native 240 columns; the object layer
    // redraws edge-straddling and culled actors in the margins.
    gba::g_ws_obj_native_clip = 1;
    gba::g_ws_obj_margin_provider = object_provider;
    // Continuity copies under the letterbox box rows the HUD layout erases
    // (ObjectView: drawn only on BG0-covered native rows, world under HUD only).
    gba::g_ws_obj_margin_under_hud = 1;
    // Walk-in copies the native picture does not have yet (ObjectView
    // kNativeWalkIn, round 21: only its pieces carry order bit 7).
    gba::g_ws_obj_margin_native = 1;
    // Camera clamp: per-frame placement of the native picture.
    gba::g_ws_view_origin_provider = origin_provider;
    // HUD layout against the output edges (mother3_hud_view.cpp).
    {
        const char* e = std::getenv("MOTHER3_WS_HUD");
        hud_enabled = e && *e == '0' ? 0 : 1;
        const char* o = std::getenv("MOTHER3_WS_ORIGIN_OVERRIDE");
        int l = 0, t = 0;
        origin_override = o && std::sscanf(o, "%d,%d", &l, &t) == 2;
        override_left = l;
        override_top = t;
        if (!hud_enabled)
            std::fprintf(stderr, "[mother3:hud] disabled (MOTHER3_WS_HUD=0)\n");
        if (origin_override)
            std::fprintf(stderr, "[mother3:camera] origin override %d,%d (MOTHER3_WS_ORIGIN_OVERRIDE)\n",
                         override_left, override_top);
    }
    gba::g_ws_hud_provider = hud_provider;
    gba::g_ws_hud_backdrop_provider = [](std::uint8_t* rgb, std::size_t stride, int w, int h, int left, int top) {
        if (shop.active()) shop.paint(rgb, stride, w, h, left, top);
        else battle_memory.paint(rgb, stride, w, h, left, top);
    };
    // The shop's backdrop: the room's last field picture (ShopView).
    gba::g_ws_frame_latched_provider = [](const std::uint8_t* rgb, std::size_t stride, int w, int h) {
        shop.latched(rgb, stride, w, h);
    };
    // (round 40) the ending's rolls continued into the margins (CreditsView)
    gba::g_ws_frame_post_provider = [](std::uint8_t* rgb, std::size_t stride, int w, int h, int left, int top) {
        if (current()) credits.paint(rgb, stride, w, h, left, top);
    };
    // The Battle Memory's battle transition beyond the native picture.
    gba::g_ws_hud_overlay_provider = [](int x, int y, std::uint16_t* color) {
        return battle_memory.overlay_pixel(x, y, color);
    };
    // Battle screen and battle entry (BattleView, EncounterOverlay).
    // MOTHER3_WS_BATTLE=0 turns them off (pillarboxed battles, as before).
    {
        const char* e = std::getenv("MOTHER3_WS_BATTLE");
        battle_enabled = e && *e == '0' ? 0 : 1;
        set_battle_widescreen(battle_enabled != 0);
        if (!battle_enabled)
            std::fprintf(stderr, "[mother3:battle] disabled (MOTHER3_WS_BATTLE=0)\n");
        const char* d = std::getenv("MOTHER3_WS_BATTLE_DESC");
        battle_desc_enabled = d && *d == '0' ? 0 : 1;
        set_battle_descriptions_auto(false);
        enable_battle_description_seams();
        // The list hold (BattleView::latch_hold; MOTHER3_WS_BATTLE_HOLD=0: off).
        gba::g_ws_hud_hold_provider = battle_enabled ? hud_hold_provider : nullptr;
        if (!battle_desc_enabled)
            std::fprintf(stderr, "[mother3:battle] automatic descriptions disabled (MOTHER3_WS_BATTLE_DESC=0)\n");
    }
    // Screen wipes continued over the output (wipe_line); MOTHER3_WS_WIPE=0
    // turns them off. The per-row override serves the battle band and wipes.
    {
        const char* e = std::getenv("MOTHER3_WS_WIPE");
        wipe_enabled = e && *e == '0' ? 0 : 1;
        if (!wipe_enabled)
            std::fprintf(stderr, "[mother3:wipe] disabled (MOTHER3_WS_WIPE=0)\n");
        gba::g_ws_line_override_provider = battle_enabled || wipe_enabled ? line_provider : nullptr;
    }
    // Death screen ("Tentar novamente?", GameOverView). MOTHER3_WS_GAMEOVER=0
    // turns it off (pillarboxed, as before); independent of MOTHER3_WS_BATTLE.
    {
        const char* e = std::getenv("MOTHER3_WS_GAMEOVER");
        gameover_enabled = e && *e == '0' ? 0 : 1;
        set_gameover_widescreen(gameover_enabled != 0);
        if (!gameover_enabled)
            std::fprintf(stderr, "[mother3:gameover] disabled (MOTHER3_WS_GAMEOVER=0)\n");
    }
    // Binocular view (round 26): the mask's grey over the margins.
    {
        const char* e = std::getenv("MOTHER3_WS_BINOCULAR");
        binocular_enabled = e && *e == '0' ? 0 : 1;
        if (!binocular_enabled) std::fprintf(stderr, "[mother3:binocular] disabled (MOTHER3_WS_BINOCULAR=0)\n");
    }
    // No presentation remap of BG/OBJ X: the HUD layout moves the UI pixels.
    // The OBJ hook only leaves out the hardware entries of actors the margin
    // continuity presents elsewhere (ObjectView::suppressed). The BG XY hook
    // only continues a per-line scroll wave into the extra rows, on the layers
    // publish_line_scroll() lists for the frame (none otherwise).
    gba::g_ws_bg_xy_provider = line_scroll_xy;
    gba::g_ws_bg_xy_provider_layers = 0;
    gba::g_ws_obj_attr_x_provider = obj_attr_x_provider;
    gba::g_ws_obj_attr_y_provider = obj_attr_y_provider;
    gba::g_ws_obj_order_provider = obj_order_provider;
    // Iris transitions (WIN0 disc) continue over the margins and extra rows.
    // MOTHER3_WS_IRIS=0 turns it off, MOTHER3_WS_IRIS_HINT=0 only the radius
    // hint (validation of the engine's own extrapolation).
    {
        const char* e = std::getenv("MOTHER3_WS_IRIS");
        gba::g_ws_window_continuation = e && *e == '0' ? 0 : 1;
        const char* h = std::getenv("MOTHER3_WS_IRIS_HINT");
        gba::g_ws_window_disc_hint_provider = h && *h == '0' ? nullptr : iris_hint;
        // Window lines of the game's HBlank IRQ routine (script fade shapes).
        // MOTHER3_WS_WINDOW_LINES=0 turns it off (DMA previews only).
        const char* l = std::getenv("MOTHER3_WS_WINDOW_LINES");
        gba::g_ws_window_line_provider = (e && *e == '0') || (l && *l == '0') ? nullptr : hblank_window_lines;
        gba::g_ws_window_display_provider = gba::g_ws_window_line_provider ? hblank_window_display : nullptr;
        if (!gba::g_ws_window_continuation)
            std::fprintf(stderr, "[mother3:iris] window continuation disabled (MOTHER3_WS_IRIS=0)\n");
    }
    gba::g_ws_pillarbox = 1;
}

void update_extended_view(const gbarecomp::ExtendedViewFrameInfo* frame) {
    if (!frame || !rom_selected()) return;
    saveslots::frame_tick(int(frame->view_height));   // 99 save slots + AUTO (any view size)
    debugmenu::frame_tick();                          // "Depuração": guest writes only for options on
    audiomix::frame_tick();                           // music / sound-effect volume changes
    challenges::frame_tick();                         // Desafios: level-1 run (guest writes only when on)
    secretroom::frame_tick(int(frame->view_width), int(frame->view_height), int(frame->extra_left),
                           int(frame->extra_top));    // round 35: the port's own room (camera, older states' room 180)
    // Menus (the Battle Memory since round 15b, every pause menu and the
    // battle's command menus since round 21): the guest CPU runs faster while
    // one is open (any view size), so moving the cursor, switching character
    // or scrolling never drops frames.
    if (auto* bus = gbarecomp::active_bus()) {
        const ViewMemory m{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                           bus->vram_ptr(), frame->io, bus->oam_ptr(), bus->pal_ptr()};
        g_runtime_overclock = menu_overclock(m);
        // (round 33/34) smooth music positioning a song, or the sound kept
        // running through the pause-menu engine switch: the audio hooks raise the
        // speed inside the frame; this keeps it across the frame boundary
        if (const std::uint32_t oc = audiomix::turbo()) g_runtime_overclock = std::max(g_runtime_overclock, oc);
    }
    geometry.frame = frame->frame_count;
    geometry.io = frame->io;
    geometry.width = int(frame->view_width);
    geometry.height = int(frame->view_height);
    geometry.left = int(frame->extra_left);
    geometry.top = int(frame->extra_top);
    geometry.wide = frame->view_width > 240 || frame->view_height > 160;
    // Battle descriptions: decided per frame, for the guest code that runs
    // until the next frame start (the seams read it).
    set_battle_descriptions_auto(battle_desc_enabled && battle_enabled && hud_enabled &&
                                 frame->view_height > 160 && frame->view_width >= 240);
    if (trace < 0) {
        const char* t = std::getenv("MOTHER3_WS_TRACE");
        trace = t && *t && *t != '0' ? 1 : 0;
    }
    if (!geometry.wide) {
        // Native: nothing to author. Drop the tables so a later resize never
        // shows a stale frame, and keep the policy closed.
        if (last_status != ViewStatus::Native) refresh("");
        prepared_epoch = g_runtime_state_epoch;
        last_status = ViewStatus::Native;
        return;
    }
    const auto status = refresh("");
    if (trace && status == ViewStatus::Ready) {
        auto* bus = gbarecomp::active_bus();
        const ViewMemory memory{bus->ewram_ptr(), bus->iwram_ptr(), bus->rom_ptr(), bus->rom_size(),
                                bus->vram_ptr(), frame->io, bus->oam_ptr(), bus->pal_ptr()};
        const auto& s = objects.stats();
        const auto& l2 = margins->layer(2);
        const auto& l3 = margins->layer(3);
        std::fprintf(stderr,
            "[mother3:trace] f=%llu bg2=%d,%d mis=%d/%d run=%d bg3=%d,%d mis=%d/%d run=%d "
            "actors=%d vis=%d bound=%d unbound=%d culled=%d culled_drawn=%d shadows=%d boxes=%d px=%d "
            "phase=%d,%d (%d/%d) anim=%d/%d fade=%d scam=%d,%d shadowchk=%d/%d exact=%d strips=%d "
            "view=%dx%d at=%d,%d cam=%d,%d why=%s hud=%s%s%s bg1=%s cont=%d conv=%d ent=%d hid=%d supp=%d cover=%d\n",
            static_cast<unsigned long long>(frame->frame_count),
            l2.base_x, l2.base_y, l2.mismatched, l2.compared, l2.runner_up_mismatched,
            l3.base_x, l3.base_y, l3.mismatched, l3.compared, l3.runner_up_mismatched,
            s.actors, s.visible, s.visible_bound, s.visible_unbound, s.culled, s.culled_drawn,
            s.shadows_drawn, s.boxes_drawn, s.pixels, s.delta_x, s.delta_y, s.delta_votes,
            s.delta_samples, s.frame_matches, s.frame_checks, s.faded ? 1 : 0,
            int(memory.s16(0x02001004)), int(memory.s16(0x02001006)), s.shadow_matches, s.shadow_checks, s.shadow_exact, margins->text_strip_rows(),
            geometry.width, geometry.height, placement.left, placement.top, placement.cam_x,
            placement.cam_y, placement.why, hud_kind_name(hud.kind()),
            hud.kind() == HudKind::Dialogue ? (hud.dialogue_box() ? "+box" : "-box") : "",
            margins == &probe ? " fade" : "", layer_mode_name(margins->layer(1).mode),
            s.continued, s.converging, s.entering, s.hidden, s.suppressed, s.cover_rows);
    }
}

} // namespace mother3
