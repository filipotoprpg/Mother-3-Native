#pragma once

#include "mother3_extended_view.h"
#include "gba_ppu.h"

#include "mother3_restage_plan.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <future>
#include <memory>
#include <algorithm>
#include <vector>

namespace mother3 {

// Host-side NPC/object margin layer ("opcao 1").
//
// The guest culls every actor whose box misses the native 240x160 rect
// (sub_08035600) and the culled flag feeds collision/AI, so the guest test is
// never touched. Instead this view reads the actor array, gift-box list and
// hardware OAM and draws, into the margins only:
//   * visible actors: their hardware OAM pieces (bound by VRAM slot + palette),
//     decoded from VRAM exactly as the PPU would — these straddle the edge;
//   * culled actors: their CURRENT position/direction/animation frame decoded
//     from ROM sprite sheets (frame chosen by a host replica of the guest
//     animation stepper, since the guest only steps drawn actors);
//   * visible actors whose OAM entries are not on screen yet (RAM leads the
//     displayed OAM by one frame): the frame the guest just emitted, from ROM,
//     while no piece reaches the native rect;
//   * actor shadows and gift boxes from their resident VRAM tiles (a box type
//     not uploaded yet: from the ROM source of that upload).
// Everything drawn from RAM is placed with the OAM<->camera phase of the
// verified BG lock (bound visible actors only cross-check it, or stand in
// when there is no lock). A script-parked actor listed in the scene-staging
// table (kStaging) is drawn at the place/pose its event script will give it.
// Margin actor continuity (started in script mode): an actor that walked out of the
// natively seen picture and stops where only the margins show it keeps
// walking out of the output (exit continuation) and then stays out of view,
// also after the cutscene, until the game shows it again; an actor the script
// jumps between two natively unseen spots the margins show (also back to its
// spot as the script ends) walks from the old spot to meet its real path
// before the native picture can show it (teleport smoothing; to a standing
// spot along axis-aligned legs clear of walls and other actors); an actor the
// script moves out of the output while it walks there keeps walking off
// (warped); an actor that waits natively unseen for the cutscene script to
// walk it into the native picture is kept out of view and walks in from
// beyond the output edge on its walk line, arriving on its spot as the script
// starts the walk (scripted entrance, from the event script's upcoming
// commands); a hidden actor the script will show where it stands and move at
// once runs in from beyond the output edge to that spot first (appear
// entrance); one the script hides while it runs out through the margins
// runs on until it has left the output (vanish). Exit copies move on the
// screen at least at their own pace, and runs dash off (up to 6 px per
// frame). Exit copies follow the map's priority even when the script fixed
// the actor's. See docs/WIDESCREEN_MOTHER3.md "Margin actor continuity".
// Native pixels are never written.
struct ObjectStats {
    int actors = 0;            // actors passing the guest draw conditions
    int visible = 0, visible_bound = 0, visible_unbound = 0;
    int culled = 0, culled_drawn = 0;  // culled actors with pixels in the margins
    int staged = 0;            // culled actors drawn at a scene-staging place/pose (kStaging)
    int boxes_drawn = 0, shadows_drawn = 0;
    int pixels = 0;            // margin pixels written
    int delta_x = 0, delta_y = 0, delta_samples = 0, delta_votes = 0;
    int frame_checks = 0, frame_matches = 0; // host anim replica vs guest frame ptr (visible actors)
    int shadow_checks = 0, shadow_matches = 0, shadow_exact = 0; // visible actors: hardware shadow bound / at predicted px
    int continued = 0;         // actors presented by an exit continuation (still in the output)
    int converging = 0;        // actors walking from a jump's old spot to their real path
    int entering = 0;          // actors presented by a scripted entrance (walking in, in the output)
    int hidden = 0;            // actors held out of the margins (continued past the output edge)
    int suppressed = 0;        // hardware OAM entries of presented actors left out of the expanded render
    int cover_rows = 0;        // native rows BG0 covers edge to edge (dialogue window / letterbox)
    int effects = 0;           // unbound effect sprites (emote balloons) drawn on a visible actor
    int guarded = 0;           // actors presented by a continuity guard copy (round 16)
    bool faded = false;
};

class ObjectView {
public:
    // Uses the view geometry the FieldView was just prepared with.
    bool prepare(const ViewMemory& memory, const FieldView& field);
    // gba::g_ws_obj_margin_provider contract.
    const gba::WsMarginObjPixel* row(int y, int* left, int* width) const;
    void reset() {
        anim_.fill({}); phase_.fill({}); tracks_.fill({}); vis_seen_.fill(false); have_counter_ = false; last_script_ = false; cam_count_ = 0; cut_age_ = 99; reopen_age_ = 99; move_end_.fill(0); anim_end_.fill(0); move_end_room_ = 0xFFFF;
        staged_done_ = 0; staged_room_ = 0xFFFF; last_bind_.fill({});
        guards_.fill({}); pres_.fill({}); guard_room_ = 0xFFFF; guard_room_age_ = 0;
        stand_run_.clear(); stand_room_ = 0xFFFF;
        looks_.fill({}); stays_.fill({}); lives_.fill({}); pace_.fill({});
        hide_room_ = -1; hide_walked_.reset(); last_walk_.fill({});
    }
    bool ready() const { return ready_; }
    // Clears the margin pixels that fall in a masked sub-room of `field`
    // (FieldView::sub_room_masked): actors of another room stay hidden.
    void clear_sub_rooms(const FieldView& field);
    const ObjectStats& stats() const { return stats_; }
    // OAM entry bound this frame to an actor (piece or hardware shadow) or a
    // gift box (resident tiles + palette): world, never HUD. False while the
    // view is not ready (HUD classification then has no veto).
    bool world_owned(int oam_index) const {
        return ready_ && oam_index >= 0 && oam_index < 128 && world_oam_.test(std::size_t(oam_index));
    }
    // OAM entry (body piece or hardware shadow) of an actor that the margin
    // continuity presents elsewhere this frame. Such an actor is natively
    // unseen: its hardware pixels are outside the native rect or under rows
    // BG0 covers (which the HUD layout would otherwise expose as a double),
    // so the expanded renderer leaves the entry out (g_ws_obj_attr_x_provider).
    bool shifted(int oam_index, int* dx, int* dy) const {
        if (!ready_ || oam_index < 0 || oam_index >= 128 || !oam_shift_.test(std::size_t(oam_index))) return false;
        *dx = oam_dx_[std::size_t(oam_index)]; *dy = oam_dy_[std::size_t(oam_index)];
        return true;
    }
    int shifted_order(int oam_index) const {
        return oam_index >= 0 && oam_index < 128 ? oam_order_[std::size_t(oam_index)] : -1;
    }
    // (round 39h) by the entry's attributes too: the guest may re-order OAM
    // between this view's frame hook and the scanlines (room 804, f299: the
    // cage body hidden, the chain shown mid-screen for a frame)
    bool suppressed_attrs(int oam_index, std::uint16_t a0, std::uint16_t a1, std::uint16_t a2) const {
        if (!ready_) return false;
        const std::uint64_t key = std::uint64_t(a0) | (std::uint64_t(a1) << 16) | (std::uint64_t(a2) << 32);
        if (oam_index >= 0 && oam_index < 128 && suppress_oam_.test(std::size_t(oam_index)) &&
            sup_key_[std::size_t(oam_index)] == key)
            return true;
        return std::binary_search(sup_keys_.begin(), sup_keys_.end(), key);
    }
    void seal_suppressed(const std::uint8_t* oam) {
        sup_keys_.clear();
        for (int k = 0; oam && k < 128; ++k) {
            if (!suppress_oam_.test(std::size_t(k))) continue;
            const std::uint8_t* e = oam + k * 8;
            const std::uint64_t key = std::uint64_t(e[0] | (e[1] << 8)) | (std::uint64_t(e[2] | (e[3] << 8)) << 16) |
                                      (std::uint64_t(e[4] | (e[5] << 8)) << 32);
            sup_key_[std::size_t(k)] = key;
            sup_keys_.push_back(key);
        }
        std::sort(sup_keys_.begin(), sup_keys_.end());
    }
    // (round 41) The frame's OAM changed after prepare() (late_oam_provider,
    // mother3_view_glue.cpp): what this frame says about each entry moves to
    // the entry that shows the same sprite in the new OAM. from[i]: the old
    // index of new entry i, -1 for a sprite that was not there.
    void late_oam(const std::array<std::int16_t, 128>& from, const std::uint8_t* oam) {
        if (!ready_) return;
        const auto world = world_oam_, suppress = suppress_oam_, shift = oam_shift_;
        const auto dx = oam_dx_, dy = oam_dy_;
        const auto order = oam_order_;
        world_oam_.reset(); suppress_oam_.reset(); oam_shift_.reset(); oam_order_.fill(-1);
        for (std::size_t i = 0; i < 128; ++i) {
            if (from[i] < 0) continue;
            const std::size_t j = std::size_t(from[i]);
            world_oam_[i] = world[j]; suppress_oam_[i] = suppress[j]; oam_shift_[i] = shift[j];
            oam_dx_[i] = dx[j]; oam_dy_[i] = dy[j]; oam_order_[i] = order[j];
        }
        seal_suppressed(oam);
    }
    // (round 44) The same late OAM for the margin pieces: was / now, 1 KB each.
    void late_pieces(const std::array<std::int16_t, 128>& from, const std::uint8_t* was, const std::uint8_t* now);
    // (round 40) the HUD's dialogue box was laid out last frame (set by the glue
    // after HudView::prepare; read by the next frame's pass)
    void set_hud_box(bool up) { hud_box_ = up; }
    bool suppressed(int oam_index) const {
        return ready_ && oam_index >= 0 && oam_index < 128 && suppress_oam_.test(std::size_t(oam_index));
    }

    // Per-actor host animation replica (guest only steps actors it draws).
    // (round 19) Walk-cycle continuity of an actor the guest stops culling in
    // the margins: the guest froze its animation counter while it was culled
    // and restarts it, the margins drew it walking with our own counter; the
    // drawing keeps our counter, eased onto the guest's, until they meet.
    struct Phase {
        bool on = false;
        std::uint8_t anim = 0;
        std::uint16_t counter = 0;
        bool have_x = false;      // its feet x the frame before (step, for the steer)
        int x16 = 0;
        int y16 = 0;              // (round 28) its feet y the frame before (moving culled walkers loop)
    };
    struct Anim {
        bool valid = false;
        std::uint16_t counter = 0;       // value the guest would use at its next draw
        std::uint16_t guest_counter = 0; // last observed obj+0x92
        std::uint16_t sprite = 0;
        std::uint8_t anim = 0;
        // Hop replica (hop_lift in the .cpp): the tick +0xB0 the arc froze at
        // and the guest frame counter from which it counts as frozen.
        bool hop = false;
        std::uint16_t hop_b0 = 0;
        std::uint32_t hop_since = 0;
        std::uint32_t fix_frame = 0;     // frame of its last walk-cycle steer correction (round 25)
    };

    // Margin actor continuity: per-actor history and presentation override
    // (host state; positions in 1/16 px world units like the guest's).
    struct Track {
        bool valid = false;
        std::uint16_t room = 0, sprite = 0;
        int x16 = 0, y16 = 0;          // real position last frame (+0x00/+0x02)
        std::uint8_t anim = 0;         // real +0x8B last frame
        bool seen = false;             // an opaque pixel was natively seen last frame
        bool shown = false;            // a margin-only copy was drawn last frame (unseen, in the output)
        // Current straight run (one nonzero step v per frame; the frame-start
        // hook may catch the guest before or after its actor update, so a
        // steady walk reads as steps of 0, v and 2v).
        int vx = 0, vy = 0, run = 0;
        int pause = 0;                 // consecutive frames without a step
        int last_k = 0;                // last step as a multiple of v (1 or 2)
        bool run_seen = false;         // natively seen at some frame of the run
        std::uint8_t run_anim = 0;     // the run's (stable) animation
        std::uint16_t run_counter = 0; // its animation counter
        int oam_dx = 0, oam_dy = 0;    // hardware piece vs RAM position (visible actors, px)
        // Presentation override.
        enum Mode : std::uint8_t { kNone, kExit, kConverge, kEnter };
        Mode mode = kNone;
        int qx16 = 0, qy16 = 0;        // presented position
        int ovx = 0, ovy = 0;          // exit: presented step per frame
        std::uint8_t q_anim = 0;
        std::uint16_t q_counter = 0;
        bool hidden = false;           // presented box entirely outside the output
        bool warp = false;             // exit: the script put the actor out of the output while the copy walks
        bool edge_exit = false;        // warp from a natively seen run: the copy is drawn in the native picture too
        bool leaving = false;          // script-fixed priority, running out through the margins: map priority
        // (round 19) An exit released because the actor took one more step
        // or shuffled: where, its step and walk, and when (guest frame); a
        // stop near there soon after starts the exit again.
        int mex_x16 = 0, mex_y16 = 0, mex_vx = 0, mex_vy = 0;
        std::uint8_t mex_anim = 0;
        std::uint16_t mex_counter = 0;
        std::uint32_t mex_frame = 0;
        bool mex = false;
        // (round 20) the seen run a turn ended (no stop between): its step,
        // walk and frame, for a stop of the unseen run after it
        int chain_vx = 0, chain_vy = 0;
        std::uint8_t chain_anim = 0;
        std::uint16_t chain_counter = 0;
        std::uint32_t chain_frame = 0;
        bool chain = false;
        // (round 20) gone, kept out of view after the letterbox lifted
        // (round 20) appear entrance behind the player's input: -1 not read
        // yet (holds), 1 holds beyond the edge, 0 sets off (oheld_wait frames
        // to the first step, read at oheld_at)
        std::int8_t oheld = -1;
        int oheld_wait = -1;
        std::uint32_t oheld_at = 0;
        bool fade_kept = false;        // (round 51) exit not released by the fade's lifting letterbox bar
        bool gone_keep = false;
        bool behind_bar = false;   // last frame: the exit copy drawn only behind a letterbox bar
        int gone_cx = 0, gone_cy = 0;
        // A jump of an actor the guest still drew (its pieces were the old
        // OAM) is decided on the next frame, from the spot before it.
        bool pend = false, pend_shown = false, pend_seen = false, pend_script = false;
        int pend_x16 = 0, pend_y16 = 0;
        std::uint8_t pend_anim = 0;
        int age = 0;
        int walk16 = 0;                // converge toward a standing spot: speed (the actor's own last run)
        // Converge route to a standing spot (teleport smoothing): the copy
        // walks the points wpx/wpy[wp_i..wp_n) (1/16 px; axis-aligned legs,
        // maybe after a short diagonal step). wp_leave: it started on the old
        // spot across the native edge and is still leaving the native rect
        // (its overlap with it may only shrink until it is out).
        int wpx[3] = {}, wpy[3] = {};
        std::uint8_t wp_n = 0, wp_i = 0;
        bool wp_leave = false;
        // Scripted entrance: the copy stands edist16 behind the (standing)
        // actor on the first leg of its upcoming walk (unit step edx, edy at
        // ev16 per frame) and walks up to it as the walk command approaches.
        int edx = 0, edy = 0, ev16 = 0, edist16 = 0;
        int ehide16 = 0;               // parking distance (copy just beyond the output edge) last frame
        std::uint8_t eidle = 0;        // frames the copy has stood on the spot (2: the actor itself is drawn)
        std::uint8_t ehand = 0;        // hand-over: frames the actor's own picture walks too
        std::uint8_t ehold = 0;        // hand-over: frames since the actor's first step
        bool eexact = false;           // the walk cue was exact last frame
        // Put entrance: the walk-in goes to the spot a script put (cmd 0x5B)
        // will place an actor the guest does not draw yet, arriving as its
        // first move starts (PutCue in the .cpp).
        bool eput = false;
        // Appear entrance: the script shows a hidden actor where it stands
        // (cmd 0x5A, no put) and moves it at once; the copy walks in from
        // beyond the output edge to that spot (eput is set too: same pacing
        // and hand-over). egroup: the animation group the copy walks in with
        // (8 walk; 24 run for a fast first move).
        bool eappear = false;
        std::uint8_t egroup = 8;
        // Appear entrance behind an earlier walker on (about) the same spot:
        // the copy keeps kLeadGap16 behind it along its leg (round 17).
        std::int8_t elead = -1;
        // Exit copies: animation steps per frame (a run dashing off the
        // output steps its animation faster) and the run's own animation
        // speed (+0x8E), used while the actor's own animation is stopped.
        // dash: frames the exit copy has dashed (0: not dashing; latched once
        // the camera pans along the run, see exit_step).
        std::uint8_t xmult = 1;
        std::int8_t run_aspeed = 0;
        unsigned run_cframe = 0;       // guest frame run_counter was read (round 25, slot 8)
        // (round 25) exit copy pose/step alignment: the pose drawn last, the
        // counter it started at, its px, a tick owed
        std::uint32_t pose_frame = 0;
        std::uint16_t pose_counter = 0;
        int pose_px = 0, pose_py = 0;
        std::uint8_t pose_owe = 0;
        int run_pace16 = 0;            // the actor's averaged RAM pace during the run (round 16c)
        std::uint8_t dash = 0;
        // An exit copy that left the output ("gone") outlives frames without
        // a usable history (not drawn, counter jump): it resumes only if the
        // actor is back on the same spot.
        bool absent = false;
    };

    // Continuity guard (round 16): what the output presented of each actor
    // on the last guest frame, and the guard copy that keeps an actor from
    // appearing, vanishing or jumping in the margins (see the .cpp).
    struct Pres {
        bool valid = false, vis = false, seen = false, blink = false;
        bool placed = false;           // its place was known (listed and drawable), presented or not
        // Its RAM state: shown (+0xBC & 3 == 3) and feet, listed for drawing or
        // not (a draw-skip flag that blinks the actor is no vanish).
        bool raw_shown = false;
        int rx16 = 0, ry16 = 0;
        std::uint16_t room = 0, sprite = 0;
        int fx16 = 0, fy16 = 0;        // presented feet (world, 1/16 px)
        int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;   // body box relative to the feet (px)
        int vx16 = 0, vy16 = 0;        // presented step from the frame before
        // The last presented step that moved it and the frames since: an actor
        // that walks one px every few frames is still walking between steps.
        int lvx16 = 0, lvy16 = 0;
        int still = 1 << 20;
        bool copy = false;             // presented by a copy (not the actor itself)
    };
    struct Guard {
        // kHold: kept out of view where it stands (parked on another actor,
        // or back after walking out) until it walks or is natively seen.
        // kTravel (round 16c): a walk planned from the event script (PlanCue):
        // at the actor's own speed from where the output shows it (or from
        // beyond the output edge) to where the script will put it, setting
        // off as late as still arrives in time.
        enum Kind : std::uint8_t { kNone, kEnter, kJump, kExit, kHold, kTravel };
        Kind kind = kNone;
        std::uint16_t room = 0, sprite = 0;
        int qx16 = 0, qy16 = 0;        // copy feet (world, 1/16 px)
        int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;   // body box relative to the feet (px)
        int tx16 = 0, ty16 = 0;        // target feet last frame (chase pace)
        bool have_t = false;
        int ex16 = 0, ey16 = 0;        // exit: step per frame
        std::uint8_t axis = 0;         // chase legs: 0 x first, 1 y first
        std::uint8_t pend = 0;         // pop-in: frames left to learn the actor's first step (its way in)
        // pop-in: where the actor was (shown, out of the output) the frame
        // before: put here from there (a teleport), not appeared from nothing
        bool from = false;
        int ox16 = 0, oy16 = 0;
        bool after = false;            // learning again after its scene ended (held till then)
        bool hold_after = false;       // exit: then held out of view (its new spot is on another actor)
        std::uint8_t anim = 0;         // drawn animation
        std::uint16_t counter = 0;
        bool vis = false;              // the copy's box is in the output
        int age = 0;
        // kTravel
        int dest16x = 0, dest16y = 0;  // where the script puts the actor (feet, world 1/16 px)
        int hold16x = 0, hold16y = 0;  // yield: waits here until `prio` has walked off its spot
        int v16 = 0;                   // the actor's own speed (per axis, 1/16 px per frame)
        int r = 0;                     // frames left until the copy must be there
        bool open = false;             // r is a lower bound behind the player's input
        bool hidden = false;           // entrance from beyond the output edge
        bool departed = false;         // walking (else waiting where it is / hidden)
        bool put_done = false;         // the actor stands on its put spot (RAM)
        bool fresh = false;            // kTravel of an actor the game had not shown in the room (round 17)
        bool stepped = false;          // its actor has walked off its put spot (round 17)
        bool had_put = false;          // planned with a put (not an appearance where it stands)
        bool clean = false;            // its first move comes with no move wait / CALLF before it (round 18)
        int put_age = 0;               // frames since (the displayed OAM lags RAM by one)
        int prio = -1;                 // the actor it yields to (-1: none)
        bool prio_put = false;         // prio seen on its put spot
        int prio16x = 0, prio16y = 0;  // prio's put spot
        int ux = 0, uy = 0;            // entrance: its walk line
        int seen_after = 0;            // entrance: frames from its first step until natively seen
        int r_after = 0;               // entrance behind an open wait: exact frames once it has passed
        bool open_now = false;         // that open wait is the one the script is in now (a message up)
        int hide_k = 0;                // entrance: px back from the put spot where it is out of the output
        int stood = 0;                 // frames stood on the spot in its held stride (round 19)
        int phase_k = -1;              // frames until the guest animates its actor's walk (-1 unknown)
        int phase_base = 0;            // the guest's counter then (0 first step, 1 after culling)
        bool was_queued = false;       // entrance: waited for another copy to clear its start (round 19)
        bool hurry = false;            // entrance staged fully hidden: up to 1.5x its pace to meet (round 20)
        std::uint8_t via = 0;          // 1 leaving by an output edge, 2 waiting beyond the other to walk in (round 51)
        std::int8_t via_x = 0, via_y = 0, in_x = 0, in_y = 0;   // ... its ways out and in
        bool on_spot = false;          // entrance behind a text: waits on its spot, the edge is too far (round 51)
        bool listed = false;           // entrance listed in kWallOk: may wait on its spot during the text (round 20)
        bool door = false, door_in = false;   // exit into a door (kDoorExits), in it (round 20)
        bool hide_walk = false;        // entrance of a kHideUntilWalk actor: catches up before it is seen (round 20)
        bool hide_early = false;       // ... listed early: sets off at its own pace to be on the spot by the step (round 25)
        bool native_walk = false;      // kNativeWalkIn entrance: its copy is drawn in native rows too (round 21)
        bool native_exit = false;      // kVanishWalkOuts exit: drawn in native rows too (round 22)
        bool keep_anim = false;        // kVanishWalkOuts exit in the animation it had (round 25)
        int accel16 = 0, v_now16 = 0;  // kVanishWalkOuts exit pulling out: growth per frame, pace now (round 25)
        bool nowait = false;           // no move wait (0x01) before its first move (round 19)
    };
    // What an actor drawn on the output looked like (its animation, palette,
    // place offsets, priority, shadow), kept per slot from the frame before:
    // a stay copy draws it without the slot (the game may give the slot to
    // another actor: room 79's sign).
    struct Look {
        bool ok = false;
        std::uint16_t sprite = 0, counter = 0;
        std::uint8_t anim = 0, bank = 0;
        std::int8_t speed = 0;
        bool hold = false, paused = false;
        std::uint32_t sheet0 = 0;
        int ox16 = 0, oy16 = 0;        // +0x04, +0x06 + 0xB6 (1/16 px)
        std::uint8_t b8 = 3, b9 = 3, ba = 3;
        int order = 127;
        std::array<std::uint16_t, 16> pal{};
        std::uint8_t palnum = 0;       // the OBJ palette bank it was drawn with
        bool shadow = false;
        std::uint8_t shadow_mode = 0;
        int shadow_dy = 0;
    };
    // Stay: a standing actor the game removed (hidden, freed or its slot given
    // to another actor) while only the margins showed it is drawn where it
    // stood until the camera takes the spot out of the output (the user, round
    // 16b). Released earlier
    // when the native picture would show the spot (it shows it empty), on a
    // camera cut or room change, or when the game shows the actor again.
    struct Stay {
        bool on = false;
        std::uint16_t room = 0, sprite = 0, counter = 0;
        int qx16 = 0, qy16 = 0;        // feet (world, 1/16 px)
        int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;   // body box relative to the feet (px)
        int prio = 0;
        bool pinned = false;           // kStayPinned: kept while the native picture shows the spot, drawn there too
        std::array<std::uint16_t, 16> live_pal{};   // pinned: its colours as the game fades them now
        std::array<std::uint16_t, 256> obj_ref{};   // pinned: the OBJ palettes when it was kept
        Look look;
    };
    // Time the game has drawn the slot's actor (shown bits set, same sprite,
    // with pixels; gaps of up to 8 frames kept) in this room: an effect that
    // ends its own animation (a splash drawn for 70 frames, room 458) is no
    // stay.
    struct Life { std::uint16_t room = 0xFFFF, sprite = 0; bool live = false, ever = false; int since = 0, gap = 0; };

private:
    void late_row(int y) const;
    mutable std::vector<gba::WsMarginObjPixel> pixels_;   // (late_row redraws a row when it is asked for)
    std::array<Anim, 25> anim_{};
    std::array<Phase, 25> phase_{};
    struct StillCam { int x = 0, y = 0, room = -1, frames = 0; std::uint32_t at = 0; };
    struct CullStep { std::array<int, 4> x{}, y{}; std::array<bool, 4> culled{}; int n = 0, dx = 0, dy = 0, room = -1; std::uint32_t at = 0; };
    std::array<CullStep, 25> cull_step_{};   // (round 44) an actor stepping every other frame at the cull edge
    int script_ago_ = 1000;   // (round 44) frames since the script last ran the field
    StillCam still_cam_;   // (round 44) how long the camera has stood still (prepare: the OAM phase)
    std::array<unsigned, 25> vis_frame_{};   // (round 28) frame an actor was last drawn (pop-in check)
    std::array<bool, 25> vis_seen_{};
    std::array<unsigned, 25> vis_prev_{};    // (round 28) the frame it was drawn before that (blink gap)
    std::array<Track, 25> tracks_{};
    std::array<Guard, 25> guards_{};
    struct SideWait { bool on = false; int x16 = 0, y16 = 0; };
    std::array<SideWait, 5> side_wait_{};   // a party member put aside the frame before, and where (round 44)
    std::array<Pres, 25> pres_{};
    std::array<Look, 25> looks_{};
    std::array<Stay, 25> stays_{};
    std::array<Life, 25> lives_{};
    // Each actor's own walking pace (1/16 px per frame, per axis) from its
    // RAM steps over 8 guest frames, and its last nonzero value.
    struct Pace { int x16[8] = {}, y16[8] = {}; int n = 0, head = 0; int now16 = 0, last16 = 0, peak16 = 0, peak_age = 0;
                  std::uint16_t room = 0xFFFF; };
    std::array<Pace, 25> pace_{};
    unsigned guard_room_ = 0xFFFF;    // the room the guard last ran in, and its frames there
    int guard_room_age_ = 0;
    // The OAM binding of each visible actor on its last bound frame (tile
    // range, palette, guest frame counter): kept for a frame whose actor
    // RAM is being re-initialised (frame record 0) while the displayed OAM
    // still shows the actor as before.
    struct LastBind { std::uint32_t counter = 0; unsigned tile0 = 0, tiles = 0, palette = 0; bool ok = false; };
    std::array<LastBind, 25> last_bind_{};
    std::uint32_t last_counter_ = 0;
    bool have_counter_ = false;
    // Room script (gGame+0x8498) the staged mask was computed for, and the
    // mask: actors some line of it shows where they stand (staged_reveals).
    std::uint32_t staged_script_ = 0;
    std::uint32_t staged_mask_ = 0;
    std::array<std::vector<std::uint16_t>, 25> staged_flags_{};   // event flags the revealing lines set
    // Actors no longer staged this room visit: shown by the guest once, or
    // hidden on a spot the native picture showed (nobody stands there).
    std::uint32_t staged_done_ = 0;
    unsigned staged_room_ = 0xFFFF;
    // Stand reveals (kStandReveals, round 16): per entry, the scene's code
    // before the reveal is running (sticky across CALLFs) and frames the
    // thread has spent outside it; the room they were tracked in.
    struct StandRun { bool live = false; int away = 0; int off = 0; bool done = false; };
    std::vector<StandRun> stand_run_;
    unsigned stand_room_ = 0xFFFF;
    bool last_script_ = false;     // gGame.mode was 1 on the last guest frame
    // Sprite camera of the last 8 guest frames (converge pace vs a moving camera).
    std::array<std::array<int, 2>, 8> cam_hist_{};
    int cam_count_ = 0, cam_head_ = 0;
    int cut_age_ = 99;   // guest frames since the last camera cut
    std::array<std::uint32_t, 25> seam_until_{};   // (round 51) last frame a copy that came in is still drawn whole at the seam
    int reopen_age_ = 99;   // (round 51) guest frames since the picture came back to the room it had left (a title card)
    // Extended plans (round 17): guest frame each slot's last planned move ends.
    std::array<std::uint32_t, 25> move_end_{};
    // (round 19) per slot: the end (absolute guest frames) of the sequence a
    // play_anim (0x51) the extended scan saw starts, for a later 0x06 on it
    std::array<std::uint32_t, 25> anim_end_{};
    unsigned move_end_room_ = 0xFFFF;
    std::bitset<128> world_oam_;
    std::bitset<128> suppress_oam_;
    // (round 39b) hardware OBJ entries presented a few px away (kDrawShift):
    // the engine composes them there like any OBJ (layer, windows)
    std::bitset<128> oam_shift_;
    std::array<std::int8_t, 128> oam_dx_{}, oam_dy_{};
    std::array<std::int16_t, 128> oam_order_{};   // -1: its own index
    std::array<std::uint64_t, 128> sup_key_{};
    std::vector<std::uint64_t> sup_keys_;
    bool hud_box_ = false;
    // Actors that flew out of the output for good (the fly-away pass), and the
    // room they did it in: the stay pass keeps no copy of them.
    std::bitset<25> fly_gone_;
    unsigned fly_gone_room_ = 0xFFFF;
    // (round 34) actors a walk-to-the-put copy presents (kPathTo): no guard or
    // continuity of their own meanwhile, nor for a while after the handover
    std::bitset<25> path_block_;
    // (round 37, slot 6) an actor drawn on another slot's spot after the game
    // swapped them (kSlotHandOvers): its draw offset (1/16 px), folding to 0
    // while it walks
    struct HandOver { bool on = false; int room = -1; unsigned sprite = 0; int dx16 = 0, dy16 = 0, lx16 = 0, ly16 = 0; };
    std::array<HandOver, 25> handover_{};
    std::uint32_t ho_from_frame_ = 0, ho_counter_ = 0;
    int ho_from_room_ = -1;
    bool ho_have_ = false;
    int last_cover_rows_ = 0;   // covered (letterbox) rows last frame
    int last_cover_top_ = 0;    // of those, the ones from the top down without a gap (round 51)
    // (round 20) door exits: the actor's object on its last live frame, put
    // back (hidden) in a copy of EWRAM while its exit runs (prepare)
    std::array<std::array<std::uint8_t, 0xD0>, 25> door_snap_{};
    std::array<int, 25> door_snap_room_ = [] { std::array<int, 25> a{}; a.fill(-1); return a; }();
    std::array<int, 25> door_snap_age_{};
    std::vector<std::uint8_t> ghost_buf_;
    // A stand-in walking an actor's way instead of it (kStandIns, round 21,
    // slot 4): world position, waypoint index, walk animation.
    struct StandIn {
        bool on = false;
        int id = -1, room = -1, route = -1, leg = 1, age = 0, wait = 0;
        int qx16 = 0, qy16 = 0;
        unsigned anim = 0, counter = 0;
        // (round 25, slot 3) the actor's RAM position the frame before (what
        // the OAM shows this frame) and the frames it has been within 1 px
        int px16 = 1 << 30, py16 = 1 << 30;
        int near = 0;
        // (round 25, slot 2) a hurried timed entrance: frames since the start,
        // its length, start / base pace (1/16 px per frame), animation tick
        // accumulator and the ticks to step this frame
        int t = 0, T = 0, v0_16 = 0, vb16 = 0, acc16 = 0, xticks = 1;
    };
    // (round 51) two at a time: room 231's two birds walk in one behind the other
    std::array<StandIn, 2> stand_ins_{};
    StandIn* stand_in_of(int id) {
        for (auto& s : stand_ins_) if (s.on && s.id == id) return &s;
        return nullptr;
    }
    // Objects put back from door_snap_ this frame: hidden by the script, never
    // natively seen (round 21, slot 2).
    std::bitset<25> ghost_ids_;
    // The door a door exit opens (round 21, slot 2: drawn dark for a few frames
    // while the copy goes in, world rect inclusive). tail < 0 while the copy
    // walks in; then counts down after it vanished.
    struct DoorOpen {
        bool on = false, running = false;
        int room = -1, id = -1, x0 = 0, y0 = 0, x1 = 0, y1 = 0, tail = -1, age = 0;
    } door_open_;
    // (round 22, slot 1) room 88 while the Draco is shown (prepare).
    bool draco_scene_ = false;
    // (round 22, slot 1) thrown actors lying where they fell: last RAM spot
    // and frames unmoved (their shadow is left out).
    std::array<std::array<int, 11>, 25> fallen_{};   // x16, y16, frames unmoved, thrown, last anim/counter, flight anim/counter, flight art place (set, world x, y)
    // (round 23, slot 3) kFaceUp: actors that took a walk step in this room.
    int face_room_ = -1;
    std::bitset<25> face_walked_;
    // (round 25, slot 7) kHideUntilWalk early entries whose actor took its
    // first step in this room: no longer hidden or re-entered.
    int hide_room_ = -1;
    std::bitset<25> hide_walked_;
    // (round 25) each actor's last presented walk frame (animation with bit 3,
    // its counter, RAM feet, the guest frame): a guard exit goes on in that
    // walk at that phase, and a margin-only walker's stop is shown one frame
    // late (the game stands an actor for one frame before it hides it).
    struct LastWalk { std::uint8_t anim = 0; std::uint16_t counter = 0; int x16 = 0, y16 = 0; std::uint32_t frame = 0; bool ok = false, held = false; };
    std::array<LastWalk, 25> last_walk_{};
    // (round 23, slot 2) kDetours: a copy walking an actor's way around an obstacle.
    struct Detour {
        bool on = false, done = false;
        int room = -1, route = 0, leg = 0;
        unsigned sprite = 0;
        int qx16 = 0, qy16 = 0;
        unsigned base = 0, anim = 0, counter = 0;
    };
    std::array<Detour, 25> detour_{};
    // (round 38, slot 3) kPutEscorts: an actor the script puts far off its spot
    // walked there by a copy at its own pace, then handed to the guest.
    struct Escort {
        bool on = false, put = false, fresh = false, lock = false, latched = false;   // latched: done in this scene
        int room = -1, entry = 0, id = -1, age = 0, put_age = 0;
        int qx16 = 0, qy16 = 0;           // the copy's feet (world, 1/16 px)
        int px16 = 0, py16 = 0;           // the actor's RAM feet on the frame before (what its OAM shows now)
        unsigned anim = 0, counter = 0;   // the copy's animation and counter
        unsigned pcounter = 0, pc8 = 0x80, panim = 0;   // the actor's counter, +0xC8, animation on the frame before
    };
    Escort escort_{};
    // (round 28, slot 6) re-staging walks (kRestageWalks), per actor slot: owned
    // (on its follow-line spot, then walking), put seen, finished this room visit;
    // the entry, waypoint index, wait and age; the walker's place, animation, counter.
    // (round 29, slot 3) the walk comes from the planner (mother3_restage_plan.h)
    // at the put, from the spot the member really left.
    struct Restage {
        bool on = false, put = false, done = false, planned = false;
        int room = -1, entry = -1, leg = 0, wait = 0, age = 0;
        int qx16 = 0, qy16 = 0;
        unsigned anim = 0, counter = 0;
        m3restage::Walk walk{};
    };
    std::array<Restage, 25> restage_{};
    // the plan being searched (a worker thread: up to ~0.5 s for four walkers),
    // the slots it covers, frames since it was asked
    struct RestagePlan {
        std::shared_ptr<std::future<m3restage::Result>> job;
        std::array<int, m3restage::kMaxMembers> slot{};
        int n = 0, age = 0, room = -1;
    };
    RestagePlan restage_plan_{};
    // (round 23, slot 5) OAM pieces of each actor on the last frame (tile buffer swaps).
    struct SwapRec { int x, y, shape, size; bool hflip, vflip; unsigned tile; std::vector<std::uint8_t> bytes; bool held = false; };
    std::array<std::vector<SwapRec>, 25> swap_last_{};
    std::uint32_t swap_frame_ = 0;
    // (round 27, slot 1) actors whose margin pieces are drawn from ROM this frame (relayout, VRAM not refilled yet)
    std::array<bool, 25> relayout_{};
    std::array<std::uint16_t, 25> relayout_ok_{};   // sprite + 1 whose record sheet matched VRAM on a steady frame
    // (round 23, slot 1) Fassad thrown by the Draco: behind the trees, then flying on.
    struct Fly {
        bool on = false, flying = false, gone = false;
        int room = -1, id = -1;
        int x16 = 0, y16 = 0, sx16 = 0, sy16 = 0;   // last RAM spot, the throw's start
        int vx16 = 0, vy16 = 0, ox16 = 0, oy16 = 0;   // step, offset past the game's stop
    } fly_;
    int left_ = 0, top_ = 0, width_ = 240, height_ = 160;
    bool ready_ = false;
    ObjectStats stats_{};
};

// The ROM pictures of a room object's animation (round 42, the cast roll):
// the sequence (sub_080318A4) and the tile sheet the game draws it from.
struct RomAnim {
    std::uint32_t frames = 0, seq = 0, sheet = 0;
    unsigned count = 0, total = 0;       // total: the counter's length
};
bool object_rom_anim(const ViewMemory& m, std::uint32_t object, unsigned sprite, unsigned anim, RomAnim* out);
// The frame record shown at a counter value: u16 count, then 4-byte pieces
// (s8 dy, s8 dx, u16 tile | hflip 0x400 | vflip 0x800 | size | shape). 0: none.
std::uint32_t object_rom_frame(const ViewMemory& m, const RomAnim& a, unsigned counter);

} // namespace mother3
