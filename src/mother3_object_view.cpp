#include "mother3_object_view.h"
#include "mother3_hud_view.h"
#include "mother3_scene_sfx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <map>
#include <utility>

// Addresses/formats (JP decomp names, identical in PT-BR; see
// docs/WIDESCREEN_MOTHER3.md). Asm references are third_party/mother3
// asm/non_matching/code_08021920/*.inc.
//   actors      0x0200C3C8  25 x 0xD0 (0-4 party, 5.. NPCs; NPC count gGame+0x8370)
//               +0x00/+0x02 s16 x/y (1/16 px, feet), +0x04/+0x06 sub-offsets,
//               +0x14/+0x16 w/h px, +0x18 sprite-info ptr, +0x1C frame ptr,
//               +0x20/+0x24 sheet, +0x81..0x84 bank thresholds, +0x88 sprite id,
//               +0x8A palette, +0x8B animation, +0x8E anim speed, +0x92 anim counter,
//               +0x94 VRAM slot tile, +0xB4 shadow dy, +0xB6 bob, +0xB8/B9/BA prio,
//               +0xBB depth bias, +0xBC bit0 drawn/bit1 slot, +0xC8 bit7 culled.
//   draw path   sub_08030810 (party), sub_08030A00 (NPCs), sub_08030D34 (emit),
//               sub_08031970 (pieces), sub_08032824/sub_08032888 (shadow),
//               sub_080318A4 + sub_08032B34 (animation), sub_08030B70/sub_08031730
//               (gift boxes), sub_08032958 (6-byte piece emitter).
namespace mother3 {
namespace {
constexpr std::uint32_t kGame = 0x02005C00;
constexpr std::uint32_t kObjects = 0x0200C3C8;
constexpr std::uint32_t kObjectStride = 0xD0;
// (round 39b, slot 5) room 804's Flint on the falling platform: his drawn
// offset from where the game puts him (1/16 px) and whether he is walking
// there (the walkaround block walks him, the draw-shift pass then holds it)
struct FlintSpot { unsigned room = 0xFFFF; bool placed = false, walking = false; int ox16 = 0, oy16 = 0; std::uint16_t counter = 0; };
FlintSpot g_flint_spot;
constexpr std::uint32_t kSpriteCamera = 0x02001004;
constexpr std::uint32_t kPrioritySplit = 0x02001008;
constexpr std::uint32_t kSomeBlend = 0x02016028;
constexpr std::uint32_t kGiftBoxes = kGame + 0x5990;
constexpr std::uint32_t kGiftDescs = 0x0200B680;
constexpr std::uint32_t kPartyBob = 0x080C2112;
constexpr std::uint32_t kFrameBanks[4] = {0x09A442A4, 0x09AE0638, 0x09AEE4C4, 0x09AF1ED0};
constexpr std::uint32_t kSheetBanks[4] = {0x094383E4, 0x0994BC30, 0x09A012B8, 0x09A36AA0};
// sub_08002F8C's literal pool: .4byte gSineTable (0x080C17D8: 256 x s16, Q8, 0x80 = half a turn).
constexpr std::uint32_t kSineLiteral = 0x08002FA0;

constexpr int kW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
constexpr int kH[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};

int wrap(int value, int modulus) { return (value % modulus + modulus) % modulus; }
int floor_div(int value, int d) { return value >= 0 ? value / d : -((-value + d - 1) / d); }
// The representative of raw (mod modulus) closest to near.
int unwrap(int raw, int near, int modulus) {
    return raw + modulus * floor_div(near - raw + modulus / 2, modulus);
}
bool in_rom(std::uint32_t a) { return a >= 0x08000000 && a < 0x0A000000; }
// Hop lift (sub_08034A10, which the guest draw sub_08030D34 calls while s16 +0xAE > 0 and
// adds to the sprite y): (+0xAE * sin(lerp(0, 0x80, t, +0xB2))) >> 8 px at tick t; none from
// t = +0xB2 on (the guest then clears +0xAE/+0xB0/+0xB2).
int hop_lift(const ViewMemory& m, int ae, unsigned t, unsigned b2) {
    if (ae <= 0 || !b2 || t >= b2) return 0;
    const std::uint32_t table = m.u32(kSineLiteral);
    if (!in_rom(table) || !m.bytes(table, 512)) return 0;
    const unsigned angle = 0x80u * t / b2;
    return (ae * m.s16(table + 2u * (angle & 0xFFu))) >> 8;
}

std::uint32_t blob_entry(const ViewMemory& m, std::uint32_t src, unsigned index) {
    if (!m.bytes(src, 4)) return 0;
    if (index >= m.u32(src)) return 0;
    const std::uint32_t off = m.u32(src + 4 * (index + 1));
    return off ? src + off : 0;
}

// sub_08035C64: animation bank from per-actor thresholds.
unsigned anim_bank(const ViewMemory& m, std::uint32_t o, unsigned anim) {
    for (unsigned i = 0; i < 4; ++i) if (anim < m.u8(o + 0x81 + i)) return i;
    return 0;
}

struct AnimSeq { std::uint32_t frames = 0, seq = 0; unsigned count = 0, total = 0; };
bool anim_seq(const ViewMemory& m, unsigned sprite, unsigned bank, unsigned anim, AnimSeq* out) {
    const std::uint32_t x = blob_entry(m, kFrameBanks[bank & 3], sprite);
    if (!x || !m.bytes(x, 6)) return false;
    out->frames = x + m.u16(x + 2);
    std::uint32_t seq = x + m.u16(x + 4) + 2;              // sub_08002C54 + sub_08002BCC
    for (unsigned i = 0; i < anim + 1; ++i) {
        const unsigned n = m.u16(seq);
        if (n > 256 || !m.bytes(seq, 2 + 2 * n)) return false;
        seq += 2 + 2 * n;
    }
    out->seq = seq;
    out->count = m.u16(seq);
    if (out->count > 256 || !m.bytes(seq, 2 + 2 * out->count)) return false;
    out->total = 0;
    for (unsigned i = 0; i < out->count; ++i) out->total += m.u8(seq + 2 + 2 * i + 1);
    return true;
}
// sub_080318A4 frame pick for a (wrapped) counter.
unsigned anim_frame_index(const ViewMemory& m, const AnimSeq& s, unsigned counter) {
    if (!s.count) return 0;
    std::uint32_t p = s.seq + 2;
    unsigned acc = m.u8(p + 1), i = 0;
    while (acc < counter && i + 1 < s.count) { ++i; p += 2; acc += m.u8(p + 1); }
    return m.u8(p);
}
// sub_08002AF4: frame record by index.
std::uint32_t frame_ptr(const ViewMemory& m, std::uint32_t frames, unsigned index) {
    std::uint32_t p = frames + 2, cur = p;
    for (unsigned i = 0; i <= index; ++i) {
        cur = p;
        const unsigned n = m.u16(cur);
        if (n > 64 || !m.bytes(cur, 4 + 4 * n)) return 0;
        p = cur + 4 + 4 * n;
    }
    return cur;
}

unsigned adjust_fade(unsigned color, unsigned effect, unsigned evy) {
    unsigned r = color & 31, g = (color >> 5) & 31, b = (color >> 10) & 31;
    if (effect == 2) { r += ((31 - r) * evy) >> 4; g += ((31 - g) * evy) >> 4; b += ((31 - b) * evy) >> 4; }
    else { r -= (r * evy) >> 4; g -= (g * evy) >> 4; b -= (b * evy) >> 4; }
    return r | (g << 5) | (b << 10);
}

// ---- Scene staging (host presentation only; guest memory is never written)
// A script-controlled actor that natively waits OFF-screen at a parking spot
// and is moved by its event script before the camera ever shows it. The
// margins show that spot, so the move appears as a teleport. For such an
// actor, a culled margin copy is drawn at the place/pose the script gives it
// instead, while the actor still holds the exact parked values (position,
// sub-offsets, direction, animation, sprite, room). The entry stops matching
// on the frame the script writes the staged values itself, so nothing changes
// on screen then. Each entry is derived offline from the event script; the
// trigger must make the parking spot unreachable by the native camera.
struct Staging {
    std::uint16_t room, sprite;
    std::int16_t x16, y16;             // parked position (1/16 px, feet)
    std::uint8_t dir, anim;            // parked +0xBC bits 2-4 / +0x8B
    std::int16_t to_x16, to_y16;       // staged position
    std::uint8_t to_anim;              // staged animation
};
constexpr Staging kStaging[] = {
    // Room 14 (prologue, Claus and the Dragos). Event script ROM 0x091C57F0,
    // run when Lucas reaches the x=127 barrier (the native camera never passes
    // x=7 before it, so Claus's parking spot (304,287) is never on screen):
    // cmd_5B(Claus, 320, 272) -> feet (328,280); set_member_sprite(Claus, 4)
    // (facing up); set_member_sprite(baby Drago, 3).
    {14, 0x005, 4864, 4592, 0, 0, 5248, 4480, 4},   // Claus
    {14, 0x073, 5760, 4208, 0, 0, 5760, 4208, 3},   // baby Drago
};
constexpr std::uint32_t kCurRoom = 0x02005C00 + 0x67AC;   // gGame.cur_room (0x0200C3AC)

const Staging* staging_for(const ViewMemory& m, std::uint32_t o) {
    const unsigned room = m.u16(kCurRoom);
    for (const auto& s : kStaging)
        if (room == s.room && m.u16(o + 0x88) == s.sprite && m.s16(o) == s.x16 &&
            m.s16(o + 2) == s.y16 && !m.s16(o + 4) && !m.s16(o + 6) &&
            ((m.u8(o + 0xBC) >> 2) & 7) == s.dir && m.u8(o + 0x8B) == s.anim)
            return &s;
    return nullptr;
}

// ---- Staged scenes (round 16; docs "Staged scenes")
// The user's rule: an actor a cutscene shows STANDING where the margins can
// see it was there all along: it stands there before the scene too. A walk-on
// trigger (hotspot) starts the scene; its first commands show hidden actors
// (+0xBC & 3 == 2) where they wait (or put them on a spot first) and the
// camera then pans to them, so natively they are simply there when the
// picture arrives, while the margins showed them pop in (user report round
// 16, slot 5, room 210: eight villagers around the well). Each entry is
// measured from the story films ((dev notes) standscan.py: an actor
// hidden on the node before the trigger, shown by the scene and standing for
// at least 30 frames on a spot natively unseen inside the output): the room,
// the trigger hotspot (cells and script line), the actor slot and sprite,
// where it waits hidden and where (and how) the scene shows it. The actor is
// drawn in the margins at that spot while the trigger is live (the game's
// own walk-on test: sub_0800EC30, its condition word sub_080263A4) and the
// actor still waits; never where the native picture can show the spot
// (nobody stands there natively), and no more once the guest shows it.
struct StagedScene {
    std::uint16_t room;
    std::uint8_t hx, hy;               // trigger hotspot cell
    std::uint16_t line;                // its script line
    std::uint8_t slot;
    std::uint16_t sprite;
    std::int16_t px16, py16;           // waits hidden here (1/16 px, feet)
    std::int16_t x16, y16;             // the scene shows it standing here
    std::uint8_t anim;                 // with this animation
    // 0 STAND: the native picture then shows it standing there (the camera
    // comes to it): drawn there from before the scene. 1 PARK: the scene
    // shows it on a spot the native picture never shows and later moves it
    // away by a jump (Flint and Boney in room 210, put under the letterbox
    // and walked up from there; user report round 16): never drawn in the margins on that
    // spot during a cutscene, so they first appear where they walk in.
    std::uint8_t kind;
};
constexpr StagedScene kStagedScenes[] = {
#include "mother3_staged_scenes.inc"
};
constexpr std::uint32_t kSave = 0x02004860;
// getMapDoorsHotspots' literal (0x0801B47C): gMapDoorHotspotTable.
constexpr std::uint32_t kHotspotTableLiteral = 0x0801B47C;

// sub_080263A4: a hotspot's condition word.
bool hotspot_condition(const ViewMemory& m, std::uint32_t w) {
    const unsigned op = (w >> 10) & 3, src = (w >> 8) & 3;
    const unsigned idx = (w & 0xFF) | ((w >> 28) << 8), value = (w >> 12) & 0xFFFF;
    unsigned v = 0;
    switch (src) {
    case 0: v = (m.u8(kSave + 0x240 + idx / 8) >> (idx % 8)) & 1; break;          // get_flag
    case 1: v = m.u8(kSave + 0x380 + idx); break;                                 // get_progression_flag
    case 2: v = m.u16(kSave + 0x3C0 + idx * 2); break;                            // sub_080029D4
    default: v = (m.u8(kSave + 0x340 + idx / 2) >> ((idx & 1) * 4)) & 0xF; break; // get_shop_flag
    }
    switch (op) {
    case 0: return v == value;
    case 1: return v != value;
    case 2: return v > value;
    default: return v < value;
    }
}

// The walk-on hotspot (cell hx, hy, script line) of the room would start its
// scene (sub_0800EC30's tests): valid, a walk-on kind, condition met.
bool hotspot_live(const ViewMemory& m, unsigned room, unsigned hx, unsigned hy, unsigned line) {
    if (!m.bytes(kHotspotTableLiteral, 4)) return false;
    const std::uint32_t table = m.u32(kHotspotTableLiteral);
    if (!in_rom(table)) return false;
    const std::uint32_t recs = blob_entry(m, table, room * 2 + 1);
    if (!recs) return false;
    for (unsigned k = 0; k < 50; ++k) {
        const std::uint32_t r = recs + 12u * k;
        if (!m.bytes(r, 12) || !(m.u8(r) & 1)) break;
        if (m.u8(r + 10) != hx || m.u8(r + 11) != hy || m.u16(r + 8) != line) continue;
        const unsigned type = (m.u8(r) >> 1) & 0x1F;
        if (type != 6 && (m.u32(r) & 0x01000040)) return false;
        if ((m.u8(r + 2) & 0x80) && !hotspot_condition(m, m.u32(r + 4))) return false;
        return true;
    }
    return false;
}

// The staged-scene entry of a hidden actor (slot id at o), if its scene is live.
const StagedScene* staged_scene_for(const ViewMemory& m, int id, std::uint32_t o) {
    const unsigned room = m.u16(kCurRoom);
    for (const auto& s : kStagedScenes) {
        if (s.kind != 0 || s.room != room || s.slot != id || m.u16(o + 0x88) != s.sprite) continue;
        if (std::abs(m.s16(o) - s.px16) > 16 || std::abs(m.s16(o + 2) - s.py16) > 16) continue;
        if (hotspot_live(m, room, s.hx, s.hy, s.line)) return &s;
    }
    return nullptr;
}

// ---- Stand reveals (round 16, the user's rule). A scene line shows (cmd 0x5A) or puts
// (cmd 0x5B) an actor on a spot the native picture does not show, where it
// then stands (measured from the direct runs of every scene line of the ROM,
// (dev notes) linesweep.py / standgen.py, and the story films). In the
// margins it popped in there mid-scene (room 429: the party put on top of the
// sphere while the camera follows the old man up the ladder; room 9: a zombie
// shown at the end of the room's load scene). It is drawn on that spot from
// before: while the scene's code before the reveal runs (lo .. pc, ROM; the
// thread's pc, sticky across CALLFs into the common script) and, for a line
// with a trigger of its own (hotspot, object talk or contact: pre), while that
// trigger is armed and the actor waits hidden where it waits before the scene.
// Never while the actor is shown anywhere in the output, nor where the native
// picture shows the spot (nobody stands there natively). The guest's own
// actor takes over once it stands there shown.
struct StandReveal {
    StagedScene s;             // room, line (table index), slot, sprite, waits px/py, spot x/y, anim (kind 0)
    std::uint32_t lo, pc;      // the scene's code from lo up to the reveal command at pc (ROM)
    std::uint8_t pre;          // 1: also while the line's trigger is armed (field mode)
};
constexpr StandReveal kStandReveals[] = {
#include "mother3_stand_reveals.inc"
};

// Line `line` (table index) of the room would start from a trigger the player
// can fire now: a hotspot record (walk-on or A check, not a bare barrier) whose
// condition holds, or a shown object whose talk or contact kind (4/5) starts
// it (sub_0800EC30 / sub_0800ECC8 / object_interact: index = n + 5).
// Sprites whose appearance is an animation of their own on their spot (round
// 18, the user: the river frog 0x1C2 of rooms 20/218 rises out of the water): no walk-in copy, no guard pop-in; the game
// shows them where they appear.
bool emerges_in_place(unsigned sprite) {
    return sprite == 0x1C2;
}

// Pose changes the game makes out of the native picture (round 19, the user's
// slot 2, room 211: the Pigmask tank, obj9 sprite 0x7C, rises behind the top
// bar in its driving pose, anim 4, and takes its parked pose, anim 5, four
// frames after it stops; natively both are above the picture. In the margin
// the driving pose's treads flickered under the bar for 5 frames before the
// parked tank came). While the actor is not natively seen it is
// presented in the pose it is about to take.
struct PoseAhead {
    std::uint16_t room;
    std::uint8_t slot;
    std::uint16_t sprite;
    std::uint8_t from, to;
};
constexpr PoseAhead kPoseAhead[] = {
    {211, 9, 0x7C, 4, 5},
};

// (round 23, slot 3; the user) Room 8, the boys'
// flashback: the script puts Claus (sprite 5) on 520,408 and Lucas (sprite 3)
// on 504,424 standing facing down (anim 0) while the scene fades in from white,
// and they face up only when they set off up the path (anim 12, guest frames
// ~170 and ~235 later). From the put until the actor's first walk step it is
// drawn standing facing up (anim 4) on its own spot, in the native picture too.
// The script's later turns (looking back down) are left as they are.
// MOTHER3_WS_FACE_UP=0: off.
// (round 23, slot 2) Detours: from (x, y) on its way down an actor's copy walks
// these waypoints at v16/16 px a frame (see the block before "Replace the real
// pieces"). Room 88: Kumatora (0x012) and Salsa (0x00B) around the tank.
struct DetourRoute { std::uint16_t room, sprite; std::int16_t x, y; std::uint8_t v16, points; std::int16_t pt[3][2]; };
constexpr DetourRoute kDetours[] = {
    {88, 0x012, 328, 456, 32, 3, {{328, 478}, {384, 478}, {384, 576}}},
    {88, 0x00B, 328, 456, 32, 3, {{328, 478}, {384, 478}, {384, 576}}},
};
// (round 38, slot 3; the user)
// Put escorts: the script puts the actor (standing on home_x,home_y) put_lag
// frames into the scene on (leader x + put_dx16/16, leader y) and walks it at
// v16/16 px a frame in walk_sx's direction. From the scene's first frame a copy
// walks from home at that pace (down to the leader's row, then along under the
// actor, never ahead of it), its walk cycle phased with the guest's, and hands
// over on the actor's pixel once the guest draws it. Room 14: Alec (0x058),
// "Espera, aonde voce vai?" (line 11; cmd_5B at 0x091C6664, cmd_52 left at 0.5).
// MOTHER3_WS_PUT_ESCORT=0: off (the continuity converge, as before).
struct PutEscort {
    std::uint16_t room, sprite; std::uint32_t script; std::uint16_t line; std::int16_t home_x, home_y;
    std::uint8_t put_lag; std::int16_t put_dx16; std::int8_t walk_sx; std::uint8_t v16, cycle;
};
constexpr PutEscort kPutEscorts[] = {
    {14, 0x058, 0x091C45A8, 11, 280, 303, 9, 3192, -1, 8, 48},
};
struct FaceUp { std::uint16_t room, sprite; std::int16_t x, y; std::uint8_t from, to; };
constexpr FaceUp kFaceUp[] = {
    {8, 5, 520, 408, 0, 4},   // Claus
    {8, 3, 504, 424, 0, 4},   // Lucas
};

// (round 20, slot 2; the user) Exits that go into a door instead of out of the output:
// room, sprite, the walk's row band, the door's middle x and floor y (world
// px), the sound. The exit copy turns (diagonally) to the door's middle, walks
// up until its feet are on the door's floor (the 32 px body inside the 32 px
// door), vanishes there and the door sound plays. MOTHER3_WS_DOOR_EXIT=0: off.
// (round 21, the user) The
// door's rect (world px, inclusive; its dark frame, measured) is drawn dark
// under the copy from when its feet are `open_lead` px below the floor until
// `close_tail` frames after it vanished. MOTHER3_WS_DOOR_DARK=0: off.
struct DoorExit {
    std::uint16_t room, sprite;
    std::int16_t y0, y1, door_x, door_floor;
    std::uint16_t sfx;
    std::int16_t rx0, ry0, rx1, ry1;
    std::uint8_t open_lead, close_tail;
};
constexpr DoorExit kDoorExits[] = {
    // the hotel bar, Fassad into the second door (SFX_DOOR_OPEN)
    {121, 0x11, 184, 200, 328, 159, 0x294, 312, 128, 343, 158, 12, 8},
};
const DoorExit* door_exit(unsigned room, unsigned sprite, int x16, int y16) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_EXIT"); return !(e && *e == '0'); }();
    if (!on) return nullptr;
    const int x = x16 >> 4, y = y16 >> 4;
    for (const auto& d : kDoorExits)
        if (d.room == room && d.sprite == sprite && x >= d.door_x - 96 && x <= d.door_x + 40 && y >= d.door_floor &&
            y <= d.y1)
            return &d;
    return nullptr;
}
// The next step toward the door (1/16 px, at `pace`): along the row to the
// door's middle, then up to its floor; true once in.
bool door_step(const DoorExit& d, int x16, int y16, int pace, int* sx, int* sy) {
    const int dx = d.door_x * 16 - x16, dy = d.door_floor * 16 - y16;
    *sx = *sy = 0;
    if (dx) { *sx = std::clamp(dx, -pace, pace); return false; }
    if (dy >= 0) return true;
    *sy = std::max(dy, -pace);
    return false;
}

// (round 20, slot 9; the user) Actors the game parks just under the bottom
// letterbox box before they arrive: room, sprites, the band (world px) they
// stand in. Hidden while they stand there; their first walk is a travel
// entrance from the output edge. MOTHER3_WS_HIDE_WALK=0: off.
// early (round 25): a first walk not behind an open wait sets off early at its
// own pace and is on the spot by the first step (Guard::hide_early); without
// it the copy left at the step and caught up at up to 2.5x. Room 80's
// approved entries keep the old way.
struct HideUntilWalk {
    std::uint16_t room, sprite;
    std::int16_t x0, y0, x1, y1;
    bool early = false;
};
constexpr HideUntilWalk kHideUntilWalk[] = {
    {80, 0x11, 336, 560, 432, 600},   // the well square: Fassad
    {80, 0x59, 336, 560, 432, 600},   // ... and his four Pigmasks
    // (round 25, slot 7; the user) room 209, the memory checking Hinawa's grave
    // (room 194) opens: the twins wait at 376,607 and 376,623 under the bottom
    // box (native rows 124-159) from the room's load, stand ~320 frames, then
    // walk up at 1 px per frame.
    {209, 0x005, 368, 600, 384, 632, true},
    {209, 0x003, 368, 600, 384, 632, true},
    // (round 26, slot 6; the user) room 49, Club Titiboo's door: after "Volte um outro
    // dia" Lucas and Boney walk down out of the picture; the script puts them
    // at 240,328 / 256,328 under the bottom box (native rows 124-159), Boney
    // turns into the disguised 0x089 (its cap 8 rows over the bar), they stand
    // ~336 frames, then walk up at 0.5 px per frame (Boney 193 frames later).
    // y0 324 keeps the band off the walk down (to 320).
    {49, 0x004, 236, 324, 244, 332, true},   // Lucas
    {49, 0x089, 252, 324, 260, 332, true},   // Boney, disguised
    // (round 27, slot 3; the user) room 208, chapter 5's pan down the Thunder Tower: the
    // party stands at 216,336 for the whole picture, above the native camera on
    // every frame (never seen on the GBA); the top margin showed them by the
    // tower's top. They never walk in this room.
    {208, 0x004, 208, 328, 224, 344},
    {208, 0x00F, 208, 328, 224, 344},
    {208, 0x00C, 208, 328, 224, 344},
    {208, 0x089, 208, 328, 224, 344},
    // (round 28, user slot 4) room 66, the Pork Bean leaving for New Pork City: after the
    // fade the party (and the Pigmask with them) stand at 120..152,376..400,
    // left of the native camera (x 192..432), while the Pigmask in the
    // vehicle talks; they are inside it.
    {66, 0x08D, 112, 368, 160, 408},   // Lucas
    {66, 0x08F, 112, 368, 160, 408},   // Kumatora
    {66, 0x096, 112, 368, 160, 408},   // Duster
    {66, 0x0F2, 112, 368, 160, 408},   // Boney
    {66, 0x1A2, 112, 368, 160, 408},   // the Pigmask beside them
    // (round 31c, user slot 4) room 194, the
    // sunflower field after the wipe: both are put at 120,424 under the bottom
    // box (native rows 124-159; zoom 0.74 showed Lucas's head over the bar for
    // ~200 frames), Boney walks up first, Lucas ~120 frames later.
    {194, 0x004, 112, 416, 128, 432, true},   // Lucas
    {194, 0x009, 112, 416, 128, 432, true},   // Boney
};
const HideUntilWalk* hide_until_walk_entry(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_HIDE_WALK"); return !(e && *e == '0'); }();
    if (!on) return nullptr;
    for (const auto& h : kHideUntilWalk)
        if (h.room == room && h.sprite == sprite && x >= h.x0 && x <= h.x1 && y >= h.y0 && y <= h.y1) return &h;
    return nullptr;
}
bool hide_until_walk(unsigned room, unsigned sprite, int x, int y) {
    return hide_until_walk_entry(room, sprite, x, y) != nullptr;
}
// (round 28, user slot 9) Actors that are gone
// once they leave the native picture: never drawn in the margins, no copy.
// Room 69, chapter 6's sunflower field: Hinawa walks left out of the GBA
// screen (drawn one frame in six) and the game walks her on, unseen, to
// x 330 before hiding her; the margins showed that walk. The band (world px,
// her walk line y 210) keeps the Hinawa standing on the clouds (y 168..183)
// as she is. MOTHER3_WS_GONE_OFFSCREEN=0: off.
// (round 38, user slot 8) Room 261, the landing pad: the script walks
// the chauffeur (0x278) right at 1 px a frame out of the output (camera 64,
// its right edge world x 383) and stops him at 408,175, culled and shown,
// until it hides him there ~1000 frames later; the scripted pan right
// (camera 64 -> 128 before the limo takes off) brought that spot into the
// right margin, where he stood through the take-off (and a stay copy after
// the hide). Past x 392 (his body fully off the output at camera 64) he is
// gone for the scene: not drawn, no guard or stay copy. An x box, gated by
// MOTHER3_WS_GONE_EXIT=0 (old: he stands in the corner).
struct GoneOffscreen {
    std::uint16_t room, sprite; std::int16_t y0, y1;
    std::int16_t x0 = -32768, x1 = 32767;
    bool exit_gate = false;   // (round 38) an exit box: MOTHER3_WS_GONE_EXIT
};
constexpr GoneOffscreen kGoneOffscreen[] = {
    {69, 0x214, 200, 220},
    {261, 0x278, 168, 184, 392, 440, true},
};
bool gone_offscreen(unsigned room, unsigned sprite, int x, int y, bool exit_only = false) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_GONE_OFFSCREEN"); return !(e && *e == '0'); }();
    static const bool exit_on = [] { const char* e = std::getenv("MOTHER3_WS_GONE_EXIT"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& g : kGoneOffscreen)
        if (g.room == room && g.sprite == sprite && y >= g.y0 && y <= g.y1 && x >= g.x0 && x <= g.x1 &&
            (g.exit_gate ? exit_on : !exit_only))
            return true;
    return false;
}
// (round 37, user slot 6) Stops that are no exit: the actor stays where the game stops it
// and later walks on from there. Room 465: the scene walks Duster (0x00F)
// left at 1 px per frame and stops him at 200,344, 46 px left of the native
// picture, where he stays (as an NPC) for the rest of the visit; the
// continuity exit walked his copy on another 28 px and it vanished in the
// margin. Room, sprite, world box of the stop spot.
// MOTHER3_WS_STOP_STAY=0: off.
struct StopStay { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; };
constexpr StopStay kStopStays[] = {
    {465, 0x00F, 196, 340, 204, 348},
};
bool stop_stays(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_STOP_STAY"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& s : kStopStays)
        if (s.room == room && s.sprite == sprite && x >= s.x0 && x <= s.x1 && y >= s.y0 && y <= s.y1) return true;
    return false;
}
// (round 37, user slot 6) The game swaps an actor for another slot's actor of
// the same sprite a few px away (room 465: the party Duster standing at
// 200,344 is cleared and NPC 8, the same Duster, is shown at 200,351; the
// guard held the NPC out of view until it walked: it vanished for ~35 frames
// and popped in 7 px lower). The new actor is drawn on the old one's spot
// (same pose), and the offset folds away at half its own pace while it walks
// (never while it stands). Room, sprite, from (the old actor's spot) and to
// (the new actor's spot), world px. MOTHER3_WS_HANDOVER=0: off.
struct SlotHandOver { std::uint16_t room, sprite; std::int16_t fx, fy, tx, ty; };
constexpr SlotHandOver kSlotHandOvers[] = {
    {465, 0x00F, 200, 344, 200, 351},
};
// (round 28, user slot 6)
// Room 429, top of the yellow balloon: the banana peel (sprite 0x0DC) slides
// down-right with Fassad at a fractional speed (RAM steps 5-6 / 4-5 /16 px,
// ~0.37,0.30 px per frame), so its step never repeated and no run was ever
// counted. It stops at 392,408 under the bottom letterbox box (native rows
// 124-159), where the GBA hides it; the HUD layout showed it standing on the
// balloon's edge for ~390 frames until the camera panned up. A listed actor's
// step within 1/16 px per axis of its run's step (same signs) continues the
// run, so the exit continuation carries the slide on out of the output.
// MOTHER3_WS_SUBPX_RUN=0: off.
struct SubpxRun { std::uint16_t room, sprite; };
constexpr SubpxRun kSubpxRuns[] = {
    {429, 0x0DC},
};
bool subpx_run(unsigned room, unsigned sprite) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SUBPX_RUN"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& s : kSubpxRuns)
        if (s.room == room && s.sprite == sprite) return true;
    return false;
}
// (round 28, user slot 8) Gift boxes never drawn in the margins: room, the box's spot
// (world px, inclusive). Room 711, chapter 6's white dream after the
// sunflower field: the room lists 20 gift boxes (ROM entries 0x09166D7C..
// 0x09166EAC) on a loop mostly outside its 512x256 map; the camera stays at
// 128,0 and the GBA never shows one (OAM empty the whole scene), but box 14
// at 248,224 stood in the bottom margin under the picture (output
// 184..199,207..215). Its hardware entries (none here) stay as they are.
// MOTHER3_WS_HIDE_BOX=0: off.
struct HiddenBox { std::uint16_t room; std::int16_t x0, y0, x1, y1; };
constexpr HiddenBox kHiddenBoxes[] = {
    {711, 240, 216, 256, 232},
};
bool hidden_box(unsigned room, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_HIDE_BOX"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& h : kHiddenBoxes)
        if (h.room == room && x >= h.x0 && x <= h.x1 && y >= h.y0 && y <= h.y1) return true;
    return false;
}
// MOTHER3_WS_HIDE_EARLY=0: the early entries leave at the step as before.
bool hide_walk_early(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_HIDE_EARLY"); return !(e && *e == '0'); }();
    const HideUntilWalk* h = hide_until_walk_entry(room, sprite, x, y);
    return on && h && h->early;
}

// (round 20, slot 6) Appear entrances that wait beyond the edge while their
// walk is behind the player's input (Track::oheld): room, sprite. Listed only:
// unlisted, round 19's approved room 654 Pigmask came in 30 frames later at
// 1.75x.
struct AppearHold { std::uint16_t room, sprite; };
constexpr AppearHold kAppearHold[] = {
    {662, 0x59},   // the aqueduct: the two Pigmasks after Fassad's lines
};
bool appear_hold(unsigned room, unsigned sprite) {
    for (const auto& h : kAppearHold)
        if (h.room == room && h.sprite == sprite) return true;
    return false;
}

// (round 20) Hidden entrances the user allowed over a blocking map cell: room,
// sprite, and the box (world px) their destination lies in. Room 210, the well
// square (slot 8): Salsa (0x12, obj0) and Fassad (0x11, obj1) come down past
// the bench under the top letterbox box onto 424,312 / 424,331. A listed
// entrance may also walk in while the text is up and wait on its spot (Guard::
// listed): the game shows Fassad the moment it puts him.
struct WallOk {
    std::uint16_t room, sprite;
    std::int16_t x0, y0, x1, y1;
};
constexpr WallOk kWallOk[] = {
    {210, 0x12, 416, 296, 432, 344},
    {210, 0x11, 416, 296, 432, 344},
    // (round 25, slot 1; the user; its wait is
    // Fassad's text, "o pigmask realmente tem um dialogo") room 31, the
    // square: the Pigmask Wess beats, hidden at 544,423 and shown after
    // Fassad's lines, then walked left: walks in from the right output edge
    // during the text and waits on its spot.
    {31, 0x059, 536, 415, 552, 431},
};
bool wall_ok(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_WALL_OK"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& w : kWallOk)
        if (w.room == room && w.sprite == sprite && x >= w.x0 && x <= w.x1 && y >= w.y0 && y <= w.y1) return true;
    return false;
}

// (round 26, slot 7; the user)
// Entrances through a door in a room's back wall: the game puts the actor in
// the open doorway (natively in the margin) and walks it out. No walk-in copy
// and no pop-in guard: the way in from the output edge crosses the void above
// the room and the closed door. The game shows it in the doorway. Room,
// sprite, the put spot's box (world px). MOTHER3_WS_DOOR_POPIN=0: off.
// Room 318: Violet (0x00D) put on 312,112 in her door (open from film f150),
// shown f169, walks down to 312,128.
// (round 28, slot 6; the user) Room 214, the airship's hatch: the Masked Man (0x090) stands
// hidden in the hatch at 232,48 and is shown there, stepping out to 232,52
// (film f5314; again at f7858 after the party falls, while the camera pans
// back up to the ship). The second time his spot was under the letterbox rows,
// so a travel guard walked a copy down from 232,18 over the hull (f7790-7850,
// "guard obj5 travel in: 232,18 -> put spot 232,48"). The game shows him in
// the hatch. MOTHER3_WS_HATCH_POPIN=0: this entry off.
struct DoorPopIn { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; };
constexpr DoorPopIn kDoorPopIns[] = {
    {318, 0x00D, 304, 104, 320, 120},
    {214, 0x090, 224, 40, 240, 56},
    // (round 28, slot 6; the user) room 429: the airship's ladder
    // (0x1DC) is put on 344,152 under the hatch on the frame the ship (BG1) is
    // placed above the picture. Its walk-in copy ("travel sets off: 2 px") stood
    // in the sky 4 frames before the ship (film f4274-4277). It comes with the
    // hull (FieldView::ship_entry).
    {429, 0x1DC, 336, 144, 352, 160},
};
bool door_pop_in(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_POPIN"); return !(e && *e == '0'); }();
    static const bool hatch = [] { const char* e = std::getenv("MOTHER3_WS_HATCH_POPIN"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& d : kDoorPopIns)
        if (d.room == room && d.sprite == sprite && x >= d.x0 && x <= d.x1 && y >= d.y0 && y <= d.y1)
            return d.room != 214 || hatch;
    return false;
}

// (round 32, slot 2; the user) Room 206, the Mr.
// Saturn tower: the five Saturns (0x05D) share one script (0926A350); while
// they stood in the tower the planner read later puts on 152,488 for two of
// them and walked copies in from the bottom left corner to that spot, where
// they stood until the room changed. The game never puts them there again.
// Put spots the planner never walks a copy in to: room, sprite, box (world px).
// Their entrances are the walk-in chase's (kWalkInChase). MOTHER3_WS_NO_TRAVEL=0: off.
struct NoTravelIn { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; };
constexpr NoTravelIn kNoTravelIns[] = {
    {206, 0x05D, 144, 480, 160, 496},
    {349, 0x0F2, 272, 216, 288, 232},   // (round 33) room 349's Boney: the chase at his own pace
};
bool no_travel_in(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_NO_TRAVEL"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& d : kNoTravelIns)
        if (d.room == room && d.sprite == sprite && x >= d.x0 && x <= d.x1 && y >= d.y0 && y <= d.y1) return true;
    return false;
}

// (round 21, slot 3 going down; the user) Entrances whose put
// spot lies in native rows the letterbox box covers only from the frame before
// the put (cmd 0x3A): Fassad put under the plaza's south gate, at 386,623, who
// walks down to 386,687. Their walk-in copy is drawn in the native rows too
// (with hardware OBJ ordering against the BGs: the gate's beam and sign cover
// it), from the top edge of the output to the spot, at his own pace; the game
// shows him on that spot the frame the copy reaches it. The put spot's box
// (world px). MOTHER3_WS_NATIVE_WALKIN=0: off.
// (round 21, slot 4; the user) Actors whose scripted
// way stops on a spot while the camera leaves them, then is warped (unseen) to
// another column and walks on: from the moment the actor reaches `start`, a
// stand-in walks the whole way at the actor's own pace (8/16: 0.5 px per
// frame, as the game walks him) through the waypoints, drawn in the native
// picture too, while the real actor is not drawn; at the last waypoint it hands
// over to the actor standing there. Room 80 (the square, Fassad's speech):
// the log carrier stops under the sign arch at 384,624 for 58 frames, steps up
// unseen, is warped to 416,535 under the text box and walks up to 416,496.
// MOTHER3_WS_STAND_IN=0: off.
// `from` (when set): the stand-in sets off there instead of at pt[0], the
// trigger spot (round 22, slot 1: room 88's Draco, put at 312,360 with its
// head out of the top of the screen while the camera pans up to it and walks
// down to 312,376; in the widescreen output it stood there whole in the top
// margin from one frame to the next. Its stand-in walks in from beyond the output's top edge, at 0.75 px
// per frame to reach the spot it stands on (the game's 0.5 never would).
// walk_anim / stand_anim (when not 0xFF): the stand-in's animation while it
// walks / once at the end of its way (default: the walk group facing its step,
// then that facing's stand). owned: while the stand-in is on, the actor's
// continuity and guard logic is idle and the presented reference is the
// stand-in, so nothing else starts on it or at the hand-over (round 22, slot
// 4: room 30's save frog hops up from Lucas behind the top letterbox bar,
// 0.5 px per frame with its hop animation 122, past the top of the screen to
// 504,472; at the scene's end it is put on its spot 520,512. The exit copy
// restarted at every pause of its hops and a pop-in copy walked down to the
// spot in a standing-up pose. Its stand-in hops straight to its spot and sits there.)
struct StandInRoute {
    std::uint16_t room, sprite;
    std::uint8_t v16, points;
    std::int16_t pt[4][2];
    std::int16_t from_x = 0, from_y = 0;
    std::uint8_t walk_anim = 0xFF, stand_anim = 0xFF;
    bool owned = false;
    // unseen: sets off only once the native picture no longer shows the actor
    // (its pieces natively unseen), so it never walks off a spot the native
    // picture shows it standing on (round 25).
    bool unseen = false;
    // hidden_start: sets off only when the output did not present the actor
    // the frame before (held out of view), so it never starts on an actor the
    // margins show standing, nor again when the actor walks back onto the
    // trigger spot (round 25).
    // chase: the last leg goes to where the actor is now; once it walks off
    // its spot before the stand-in got there (a text closed very fast), the
    // stand-in catches up at up to 1.75x its pace and hands over on it.
    bool hidden_start = false;
    bool chase = false;
    // timed (round 25): starts once the scene's thread runs [start_lo,
    // start_hi) (the text closed), from as far back along `from`'s side as its
    // own pace covers in lead(m) frames (the frames until the actor's first
    // step, computed from the scene's walks then), so it reaches the spot on
    // that step: no stop, no hurry.
    std::uint32_t start_lo = 0, start_hi = 0;
    int (*lead)(const ViewMemory&) = nullptr;
    // walk_in (timed): frames from the actor's first step until the guest stops
    // culling it (its walk then restarts from frame 0). The stand-in sets off at
    // the counter that is 0 then, so its walk is in step with the native
    // picture; it walks on in place up to kStandInStepWait frames on its spot
    // until that step, and hands its counter over.
    std::uint8_t walk_in = 0;
    // hurry (timed): it starts from beyond the output edge (behind what is
    // there) even when its pace cannot cover that by the step, faster at first
    // and slowing evenly to its own pace on the step (the user chose this for
    // room 37's man: "mais rapido no comeco"), its walk cycle sped up with it.
    bool hurry = false;
    // depart (timed, round 28): the actor stands in view on pt[0] (the margins
    // show it) until the game puts it on the last spot and walks it on from
    // there: the stand-in sets off from pt[0] itself the frame the lead is the
    // frames its way takes at its own pace (each axis up to v16 a frame), so it
    // is on the last spot on the put, walking, and hands over there (its walk
    // counter at 0 on the put, as the guest's new walk). Not on a scene joined
    // later (lead below that). MOTHER3_WS_STAND_DEPART=0: off.
    bool depart = false;
    // hidden (timed, round 51): the actor waits on pt[0] hidden (+0xBC bit 0
    // clear) and is shown there on its first step.
    bool hidden = false;
    // left_edge: drawn only right of this map outline (kHillEdge231).
    const struct LeftEdge* left_edge = nullptr;
    // near_x / near_y (round 51): sets off from wherever the actor stands within
    // this far of pt[0] (the player walked it into the scene), while the scene's
    // thread runs [start_lo, start_hi). MOTHER3_WS_STAND_NEAR=0: pt[0] only.
    std::int16_t near_x = 0, near_y = 0;
};
// (round 51) A map outline a copy comes out from behind: per world row the first
// column it shows in. pt[k] = {world y, world x}, linear between points, the end
// points' x beyond them.
struct LeftEdge {
    std::int16_t pt[4][2];
    int x_at(int y) const {
        if (y <= pt[0][0]) return pt[0][1];
        for (int k = 1; k < 4; ++k)
            if (y <= pt[k][0])
                return pt[k - 1][1] + (pt[k][1] - pt[k - 1][1]) * (y - pt[k - 1][0]) / std::max(1, pt[k][0] - pt[k - 1][0]);
        return pt[3][1];
    }
};
constexpr int kStandInStepWait = 8;
// frames a stand-in's way takes at its own pace (each axis up to v16 a frame)
int stand_in_frames(const StandInRoute& rt) {
    int n = 0;
    for (int k = 1; k < rt.points; ++k) {
        const int d = std::max(std::abs(rt.pt[k][0] - rt.pt[k - 1][0]), std::abs(rt.pt[k][1] - rt.pt[k - 1][1]));
        n += (d * 16 + int(rt.v16) - 1) / int(rt.v16);
    }
    return n;
}
// Room 37, "Espera espera ESPERA!" (091EAB90): after the text, Lucas walks to
// 880,352 (axis by axis, 1 px per frame), a CALLF wait (9 frames), Boney walks
// to 888,368, CALLF (8), delay 32, then the man's first step: measured 60 + 9 +
// 17 + 41 frames for Lucas's 61 px and Boney's 17 px (film d2\t1: text closed
// at 440, step at 567).
// (the walk command's spot + 8: Lucas to 888,360, Boney to 896,376; Boney
// stays put while Lucas walks)
int r37_man_lead(const ViewMemory& m) {
    const int lx = m.s16(kObjects + 0) >> 4, ly = m.s16(kObjects + 2) >> 4;
    const int bx = m.s16(kObjects + kObjectStride + 0) >> 4, by = m.s16(kObjects + kObjectStride + 2) >> 4;
    const int L = std::abs(888 - lx) + std::abs(360 - ly), B = std::abs(896 - bx) + std::abs(376 - by);
    return std::max(0, L - 1) + 9 + B + 41;
}
// Room 69, the sunflower field (slot 8): after the pan left to Boney the
// script runs delay(384) (0x0920538C) and delay(64) (0x09205394), then puts
// Lucas on 1655,191 and walks him left at 0.5 px per frame; the next command
// runs N + 1 frames after a delay starts (film wf\lucas_chase\w8: 3130, 3515,
// put 3580). Frames until the put; gGame+0x84BC / +0x947A are kLogicPc /
// kLogicDelay, declared further down.
int r69_lucas_lead(const ViewMemory& m) {
    const int d = m.u16(kGame + 0x947A);
    return m.u32(kGame + 0x84BC) == 0x0920538C ? d + 66 : d + 1;
}
// Room 231, the burning forest: the last pan (0x09285B28) takes the camera from
// y 221 to 56 in 160 frames, then delay(30) (0x09285B30), then the bird's first
// step (film t231c.py: 297, 457, 488). On its spot the frame before that step.
int r231_bird_lead(const ViewMemory& m) {
    if (m.u32(kGame + 0x84BC) != 0x09285B28) return m.u16(kGame + 0x947A);
    return (std::max(0, m.s16(kSpriteCamera + 2) - 56) * 32 + 16) / 33 + 30;
}
int r231_bird2_lead(const ViewMemory& m) { return r231_bird_lead(m) + 9; }   // delay(8) after the first one's step
// The hill at the left end of room 231, its right outline on the birds' rows
// (film borda.py). The user.
constexpr LeftEdge kHillEdge231{{{165, 67}, {169, 62}, {178, 62}, {195, 67}}};
constexpr StandInRoute kStandIns[] = {
    {80, 0x55, 8, 4, {{384, 624}, {384, 592}, {416, 560}, {416, 496}}},
    {88, 0x20D, 12, 2, {{312, 360}, {312, 376}, {0, 0}, {0, 0}}, 312, 296},
    {30, 0x81, 8, 3, {{504, 566}, {504, 528}, {520, 512}, {0, 0}}, 504, 566, 122, 0, true},
    // (round 25, slot 3; the user) Room 41, the railway
    // by the flowers: Lucas (0x004) stands at 334,382 while the camera pans to
    // Boney; out of the native picture the game puts him at 496,414 under the
    // bottom letterbox bar and walks him up to 496,351. The guard's walk-over
    // (0.5 px per frame from the left margin) blinked, crawled 28 px and
    // jumped 130 px when the native picture showed him. The stand-in sets off
    // when the native picture stops showing him, at his own field walk (1 px
    // per frame), along the rails to 496 and up, there with the real one.
    // (round 51) The trigger is a whole column of the map (16x192 px at 336,320):
    // Lucas stands where the player crossed it. The one spot of the user's slot
    // was listed; from any other (335,375 335,384 335,398 filmed, trilho.py) he
    // still jumped 129 px. The put is at 091EF3B0.
    {41, 0x004, 16, 3, {{334, 382}, {496, 382}, {496, 351}, {0, 0}}, 0, 0, 0xFF, 0xFF, true, true, false, false,
     0x091EF218, 0x091EF3B8, nullptr, 0, false, false, false, nullptr, 24, 100},
    // (round 25, slot 2; the user,
    // and on a walk-in that stood on his spot through the text) Room 37: the man with the railway map
    // (0x28D, facing right) is shown standing at 744,367 beyond the native left
    // edge as "Espera espera ESPERA!" starts and walks right after it and
    // Lucas's and Boney's walks. Held out of view through the text; when the
    // text closes (Lucas's walk command, 091EABB8) his stand-in sets off from
    // beyond the left output edge, as far back as his 0.5 px per frame covers
    // until his first step, and reaches his spot on it.
    {37, 0x28D, 8, 2, {{744, 367}, {744, 367}, {0, 0}, {0, 0}}, 616, 367, 0xFF, 0xFF, true, false, true, true,
     0x091EABB0, 0x091EABF8, r37_man_lead, 15, true},   // first step f567, shown f582 (s2n_wL)
    // (round 28, user slot 8; the user)
    // Room 69: Lucas (0x047) stands at 1696,200, in the right margin once the
    // camera pans left to Boney (native picture x 1416..1656); the game puts
    // him on 1655,191 at the native right edge (natively half seen from that
    // frame on) and walks him left at 0.5 px per frame. The continuity snapped
    // the 41 px (the new spot is natively seen). His stand-in walks up 9 px
    // and left 41 at that pace (100 frames), on 1655,191 on the put, walking.
    // (one straight walk, left at 0.5 px per frame rising 9 px on the way: 82
    // frames; up first read as a stop)
    {69, 0x047, 8, 2, {{1696, 200}, {1655, 191}, {0, 0}, {0, 0}}, 0, 0, 0xFF, 0xFF, true, false, false, false,
     0x0920538C, 0x09205398, r69_lucas_lead, 0, false, true},   // starts f3480, put f3580 (wf w8)
    // (round 51) Room 231, the burning forest: the bird chimera (0x128) waits
    // hidden at 120,191 while the native picture pans over that spot, and walks
    // right from there once the pan is over. Its entrance copy came in at once,
    // at over twice its pace, and stood on the spot as the native picture went
    // over it: cut to a tail or a half for 100 frames. It comes out from behind
    // the hill on the left at its own 1 px a frame and is on the spot on its
    // step; the native picture never reaches it on that way.
    {231, 0x128, 16, 2, {{120, 191}, {120, 191}, {0, 0}, {0, 0}}, -1, 191, 0xFF, 0xFF, true, false, true, false,
     0x09285B28, 0x09285B38, r231_bird_lead, 15, false, false, true, &kHillEdge231},
    // (the grey one, 0x16E, waits at 104,191 and walks 9 frames after it)
    {231, 0x16E, 16, 2, {{104, 191}, {104, 191}, {0, 0}, {0, 0}}, -1, 191, 0xFF, 0xFF, true, false, true, false,
     0x09285B28, 0x09285B38, r231_bird2_lead, 31, false, false, true, &kHillEdge231},
};

// (round 28, slot 6; the user) Re-staging walks. Room 429, the top
// of the yellow balloon (chapter 7, room script 092EE078): the scene pans the
// camera down and right while the party stands in its follow line, then (guest
// frame ~1216, camera parked at 176,351) puts all four at once (cmd 0x5B), each
// outside the native picture before and after (culled), and pans up at 0.5 px a
// frame: the native picture first shows Duster ~78 frames later, Lucas ~94,
// Kumatora ~110, Boney ~142, all standing. The margins showed four unrelated
// things: converge copies of Duster and Kumatora on straight lines (Duster's
// through Lucas's spot, released when seen: a 25 px hop), Lucas's pop-in copy
// from 10 px above, Boney's put-away copy walking up at 1/4 px a frame (slower
// than the pan), through Kumatora and Lucas, cut at the native seam, then
// snapped 57 px when seen. Instead each member is owned from its follow-line
// spot once the native picture no longer shows it (continuity and guard idle on
// it); on the put its walker waits `delay` frames in its pose, then walks the
// waypoints at v16/16 px a frame per axis (the party's field walk, 1 px a frame,
// measured in the same film before the scene) in its walk animation facing its
// step, drawn in the margins only, and hands over to the actor standing on its
// spot (the game's pose, facing down). The plan was searched offline
// ((dev notes)): footprints never within 2 px of
// each other, no shown body drawn over another, each walker on its spot before
// the native picture shows it (Duster at t=53 of 78, Boney 61 of 142, Lucas 74
// of 94, Kumatora 75 of 110). MOTHER3_WS_RESTAGE_WALK=0: off.
// (round 29, slot 3; the user) The round 28 table held one plan for one
// follow line; the follow line depends on how the player walked into the
// hotspot (from below, from either side of the hatch, running, after turning
// back: 16 ways filmed, (dev notes)), and any other line got
// the old copies (converging, hopping). Now the member is owned whatever spot
// it stands on; the put is its jump onto `to`; the walks of all the members put
// on that frame are planned from the spots they really left
// (m3restage::plan, a worker thread) and start kRestageStart frames after the
// put (the plan is joined there: deterministic, and the search, up to ~0.5 s,
// is normally done by then); meanwhile each stands on its spot in its pose.
// The walks: the field walk's 8 directions at the scene's pace (0.5 px a frame
// per axis), waits only before setting off, feet kept apart (2 px; any overlap
// the follow line had only shrinks), around the hatch (an ellipse the feet
// keep out of). Plans for the 16 ways: (dev notes)
struct RestageWalk {
    std::uint16_t room;
    std::uint32_t script;          // the room script (gGame+0x8498)
    std::uint16_t line;            // the event line (gGame+0x845C, = table index - 5)
    std::uint8_t slot;             // actor slot (the party: 0..3)
    std::uint16_t sprite;
    std::int16_t to_x, to_y;       // feet after the put (px)
    std::int8_t bx0, bx1, by0, by1;   // body box around the feet (px)
};
constexpr RestageWalk kRestageWalks[] = {
    {429, 0x092EE078, 3, 0, 0x004, 296, 320, -8, 6, -24, 0},    // Lucas
    {429, 0x092EE078, 3, 1, 0x00F, 271, 328, -8, 8, -29, 0},    // Duster
    {429, 0x092EE078, 3, 2, 0x00C, 312, 312, -8, 9, -27, 0},    // Kumatora
    {429, 0x092EE078, 3, 3, 0x009, 288, 296, -10, 10, -19, 0},  // Boney
};
constexpr int kRestageV16 = 8;        // 0.5 px a frame per axis (round 28b: the user found 1 px too fast)
constexpr int kRestageStart = 75;     // frames from the put to the plan's frame 0
// the hatch on the dome's top (room 429): its ring spans x 210..315, y 245..295 (measured against the formation in the native picture)
constexpr m3restage::Obstacle restage_obstacle(unsigned room) {
    m3restage::Obstacle o;
    if (room == 429) { o.on = true; o.cx = 262; o.cy = 270; o.rx = 56; o.ry = 28; o.half = 4; }
    return o;
}

// (round 22, slot 1) Standing actors that vanish and walk on out of the
// output in a given direction at a given pace, drawn in the native picture
// too. Room 88: the Draco walks up to the top edge of the screen with its
// child on its back (1 px per frame), stops there 24 frames and both vanish
// as the camera starts to pan up; the margins showed them standing above the
// picture, and the stay rule dropped them once the pan brought the spot in. They walk on up out of the output.
// Only while a Draco (sprite 0x20D) is in the room. MOTHER3_WS_DRACO=0: off.
// (round 25) More fields, defaulted for the Draco entries:
//  draco: only while a Draco is in the room (MOTHER3_WS_DRACO); otherwise
//    MOTHER3_WS_VANISH_WALKOUT=0 turns the entry off;
//  keep_anim: walks on in the animation it had (no walk-group re-pick: a push
//    pose, a vehicle);
//  x0..y1: its spot (world px; the defaults take any spot);
//  accel16: sets off from standstill, +accel16/16 px per frame each frame up
//    to v16 (a vehicle pulling out);
//  seen_ok: also when its pieces reach into the native rect hidden behind a
//    BG (OBJ priority 3 behind a building: piece_seen counts them seen).
struct VanishWalkOut {
    std::uint16_t room, sprite; std::int8_t ux, uy; std::uint8_t v16;
    bool draco = true;
    bool keep_anim = false;
    std::int16_t x0 = -32768, y0 = -32768, x1 = 32767, y1 = 32767;
    std::uint8_t accel16 = 0;
    bool seen_ok = false;
};
constexpr VanishWalkOut kVanishWalkOuts[] = {
    {88, 0x20D, 0, -1, 16},   // the Draco
    {88, 0x073, 0, -1, 16},   // its child, on its back
    // (round 25, slot 1; the user) Room 31, the square in
    // chapter 4: Wess (0x00E) pushes the Pigmask (0x059) right at 1 px per 4
    // frames (push poses 119 / 114), they stop at 480,407 / 502,407 and the
    // game removes both while the pan up shows them only under the bottom bar;
    // the stay dropped them when the pan back brought the spot in. They push on
    // to the right out of the output in their poses, the Pigmask facing left.
    {31, 0x00E, 1, 0, 4, false, true, 470, 395, 490, 419},
    {31, 0x059, 1, 0, 4, false, true, 492, 395, 512, 419},
    // (round 25, slot 8; the user) Room 37, Bronson's goodbye: the train behind the station (OBJ
    // priority 3, natively hidden behind the building, only the right margin
    // shows it) is removed as the scene ends. It pulls out east, from
    // standstill up to 2 px per frame.
    {37, 0x1F0, 1, 0, 32, false, true, 600, 340, 700, 400, 1, true},
};
const VanishWalkOut* vanish_walk_out(unsigned room, unsigned sprite, int x, int y, bool draco) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_VANISH_WALKOUT"); return !(e && *e == '0'); }();
    for (const auto& w : kVanishWalkOuts) {
        if (w.room != room || w.sprite != sprite || x < w.x0 || x > w.x1 || y < w.y0 || y > w.y1) continue;
        if (w.draco ? draco : on) return &w;
    }
    return nullptr;
}

// (round 22, slot 1) Stays kept while the native picture shows their spot,
// drawn there too. Room 88, end of chapter 3: the Pigmasks' tank (sprite
// 0x7C) parked under the bottom letterbox bar is removed by the game; its
// stay was dropped when the bar lifted for the chapter's closing text ().
// MOTHER3_WS_STAY_PIN=0: off.
struct StayPin { std::uint16_t room, sprite; };
constexpr StayPin kStayPinned[] = {
    {88, 0x07C},
};
bool stay_pinned(unsigned room, unsigned sprite) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_STAY_PIN"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& s : kStayPinned)
        if (s.room == room && s.sprite == sprite) return true;
    return false;
}

// (round 22, slot 2) Actors kept gone once their exit copy left the output,
// whatever the camera does after (continuity GONE). MOTHER3_WS_GONE_GOOD=0: off.
// native (round 25): once the game hides the actor, its exit copy is drawn in
// the native picture too (hardware OBJ ordering), so a letterbox bar lifting
// over it does not wipe it row by row. MOTHER3_WS_GONE_NATIVE=0: off.
// dash (round 28): its exit copy dashes off once the camera moves along its
// way (as a run's copy does), whatever its walk.
struct GoneForGood { std::uint16_t room, sprite; bool native = false; bool dash = false; };
constexpr GoneForGood kGoneForGood[] = {
    // the station, chapter 4's opening: the four who walk down out of the
    // picture from the train and stop under it (the man with the afro, then
    // the others; the user)
    {37, 0x030}, {37, 0x02D}, {37, 0x03A}, {37, 0x03E},
    // (round 25, slot 8; the user) Bronson's goodbye: he and the
    // bald man walk down into the bottom bar as the scene ends; natively they
    // go behind it, the widened picture showed Bronson standing and both
    // popping out as the bar lifted. They walk on down out of the output.
    {37, 0x028, true}, {37, 0x01B, true},
    // (round 28, user slot 2) New Pork City, room 58: the Pigmask carrying the
    // sack runs right and is hidden at x 296, 24 px beside the native
    // picture; his copy runs on at his 0.5 px per frame. When the player
    // walked right, the hidden spot came into the native picture and the copy
    // was released there, 40 px inside the output. It now runs on, dashing
    // off as the camera follows, then he stays gone.
    {58, 0x10E, true, true},
};
const GoneForGood* gone_for_good_entry(unsigned room, unsigned sprite) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_GONE_GOOD"); return !(e && *e == '0'); }();
    if (!on) return nullptr;
    for (const auto& g : kGoneForGood)
        if (g.room == room && g.sprite == sprite) return &g;
    return nullptr;
}
bool gone_for_good(unsigned room, unsigned sprite) { return gone_for_good_entry(room, sprite) != nullptr; }
bool gone_dash(unsigned room, unsigned sprite) {
    const GoneForGood* g = gone_for_good_entry(room, sprite);
    return g && g->dash;
}
bool gone_native(unsigned room, unsigned sprite) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_GONE_NATIVE"); return !(e && *e == '0'); }();
    const GoneForGood* g = gone_for_good_entry(room, sprite);
    return on && g && g->native;
}

struct NativeWalkIn { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; };
constexpr NativeWalkIn kNativeWalkIn[] = {
    {210, 0x11, 378, 616, 394, 632},   // the plaza's south gate, line 17
};
bool native_walk_in(unsigned room, unsigned sprite, int x, int y) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_NATIVE_WALKIN"); return !(e && *e == '0'); }();
    if (!on) return false;
    for (const auto& w : kNativeWalkIn)
        if (w.room == room && w.sprite == sprite && x >= w.x0 && x <= w.x1 && y >= w.y0 && y <= w.y1) return true;
    return false;
}

bool line_armed(const ViewMemory& m, unsigned room, unsigned line) {
    if (line < 5) return false;
    const unsigned n = line - 5;
    if (m.bytes(kHotspotTableLiteral, 4)) {
        const std::uint32_t table = m.u32(kHotspotTableLiteral);
        const std::uint32_t recs = in_rom(table) ? blob_entry(m, table, room * 2 + 1) : 0;
        for (unsigned k = 0; recs && k < 50; ++k) {
            const std::uint32_t r = recs + 12u * k;
            if (!m.bytes(r, 12) || !(m.u8(r) & 1)) break;
            if (m.u16(r + 8) != n) continue;
            const unsigned type = (m.u8(r) >> 1) & 0x1F;
            const bool check = (m.u32(r) & 0x40) != 0;
            if (type != 4 && type != 5 && type != 6) continue;
            if (type == 6 && !check) continue;   // a movement barrier
            if (type != 6 && !check && (m.u32(r) & 0x01000000)) continue;
            if ((m.u8(r + 2) & 0x80) && !hotspot_condition(m, m.u32(r + 4))) continue;
            return true;
        }
    }
    for (unsigned k = 5; k < 25; ++k) {
        const std::uint32_t o = kObjects + kObjectStride * k;
        if (!(m.u8(o + 0xBC) & 1)) continue;
        const unsigned talk = (m.u32(o + 0xBC) >> 15) & 0xF, tn = m.u16(o + 0xC0) & 0x1FF;
        const unsigned touch = (m.u16(o + 0xBE) >> 7) & 0xF, cn = (m.u16(o + 0xC2) >> 2) & 0x1FF;
        if (((talk == 4 || talk == 5) && tn == n) || ((touch == 4 || touch == 5) && cn == n)) return true;
    }
    return false;
}

// A shown actor on a scene's parking spot (kind 1), exactly where the scene put it.
bool parked_actor(const ViewMemory& m, int id, std::uint32_t o) {
    const unsigned room = m.u16(kCurRoom);
    for (const auto& s : kStagedScenes)
        if (s.kind == 1 && s.room == room && s.slot == id && m.u16(o + 0x88) == s.sprite && m.s16(o) == s.x16 &&
            m.s16(o + 2) == s.y16)
            return true;
    return false;
}

// The party a cutscene keeps out of its way under the top letterbox bar: shown
// (+0xBC & 3 == 3) on a spot the native picture never shows, where the widened
// layout moves the bar off it. Room 201, the first scene of chapter 1: Flint
// waits at 24,16 in the sky's corner while the forest is shown (round 44's
// MOTHER3_WS_PAN_HOLD put the picture 16 rows lower there and he came out from
// under the bar). Never drawn there, the room's fade-in included (the player has
// no control in these rooms). MOTHER3_WS_PARKED_PARTY=0: off.
// Not listed: the map's corner (feet at 9,1), where scenes that need no party
// leave it. One row of someone's soles shows there in the native picture too
// (rooms 1, 21, 406): the game's own, left as it is.
struct ParkedParty { std::uint16_t room; std::int16_t x, y; };
constexpr ParkedParty kParkedParty[] = {
    {201, 24, 16},
};
bool parked_party(const ViewMemory& m, std::uint32_t o) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_PARKED_PARTY"); return !(e && *e == '0'); }();
    if (!on) return false;
    const unsigned room = m.u16(kCurRoom);
    for (const auto& s : kParkedParty)
        if (s.room == room && m.s16(o) >> 4 == s.x && m.s16(o + 2) >> 4 == s.y) return true;
    return false;
}

// The covers of the mirrors (sprites 0x227-0x22B, rooms 101, 130, 141, 170, 224,
// 237, 253): the reflection is made for one character only, so with two or more
// in the party (gGame+0x8299), or in a scene (gGame+0x8494 bit 0) with flag
// 0x3E3 set, the guest draws the empty mirror over it (sub_08035A88). Round 51:
// the margins follow the same test; before, a cover was never drawn there and
// came up at the native picture's edge. MOTHER3_WS_MIRROR_COVER=0: old.
bool mirror_cover_hidden(const ViewMemory& m, unsigned sprite) {
    if (sprite < 0x227 || sprite > 0x22B) return false;
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_MIRROR_COVER"); return !(e && *e == '0'); }();
    if (!on) return true;
    if (m.u8(kGame + 0x8494) & 1) return !((m.u8(kSave + 0x240 + 0x3E3 / 8) >> (0x3E3 % 8)) & 1);
    return m.u8(kGame + 0x8299) <= 1;
}

// ---- Sprites with their own cull box (sub_08035600, 0x08035600)
// The guest cull test gives a few sprites a box other than the default one
// of sub_080357D0 (feet x +- w/2, feet y - h .. feet y; w/h at +0x14/+0x16).
// That only decides WHEN the guest calls the actor on screen; how it is drawn
// is chosen by flags, not by sprite. A culled actor of such a sprite is
// therefore drawn in the margins like any other, unless its own box can call
// it culled while the default box is still on the native camera (its margin
// copy would then be cut at the native edge):
//   0x027 anim 0x44, feet above the middle: box 4 px lower      -> never hides
//   0x0D9, feet below the bottom: box 32 px higher, 32 taller    -> never hides
//   0x0A8, feet in the lower part: culled once they are > 48 below the bottom
//   0x1D3, 0x1E0, feet below the bottom: box 40 px shorter
//   0x1DC, 0x1DF: never culled
// (proof for the first two: their box covers every on-screen row of the
// default box on the frames the special branch is taken). Those special
// branches use sub_080357D0 even in looping rooms, where the default test
// is the wrapping sub_08035820, so in a looping room they stay native.
// Before, every sprite of this list stayed native while culled; 0x027 is a
// common villager (the forest man and the man by the bed: user bugs B1, S4,
// S6), who then popped in at the native edge.
bool special_cull_may_hide(const ViewMemory& m, std::uint32_t o, int cam_x, int cam_y, bool looping) {
    const unsigned sprite = m.u16(o + 0x88);
    switch (sprite) {
    case 0x027: return looping && m.u8(o + 0x8B) == 0x44;
    case 0x0D9: return looping;
    case 0x0A8: case 0x1D3: case 0x1E0: break;
    default: return false;
    }
    if (looping) return true;
    const int px = m.s16(o) >> 4, py = m.s16(o + 2) >> 4;
    const int hw = m.u16(o + 0x14) >> 1, h = m.u16(o + 0x16);
    return cam_x <= px + hw && cam_x + 240 >= px - hw && cam_y <= py && cam_y + 160 >= py - h;
}

// ---- Actor OAM priorities (sub_080359DC, 0x080359DC)
// The guest draw loops (sub_08030810 / sub_0803092C / sub_08030A00) call
// sub_080359DC right before they emit an actor, and ONLY for actors that pass
// the cull test. It stores +0xB8 (shadow), +0xB9 (pieces above
// gUnknown_02001008) and +0xBA (pieces below) from the actor's layer
// (+0xBD bits 3-4) and the attribute of the 16x16 map cell under its feet. A
// culled actor therefore keeps the values of the last time it was on screen,
// or the allocation default 3 if it never was. In rooms whose walkable ground
// is a priority-2 BG (room 193, Hinawa's grave; rooms 8 and 9) the margin copy
// of a never-drawn NPC then sat BEHIND the ground layer and was invisible
// until the NPC had once entered the native picture (B1/B17 "pop-in").
// The replica below computes what the guest WILL store when the actor is
// next drawn, from the current RAM position (verified: equal to the stored
// values of every actor the guest has just drawn). Actors whose priority was
// fixed by a script (sub_0802F2CC sets +0xC7 bit0) keep the stored values,
// exactly like the guest.
constexpr std::uint32_t kLayerMapIndex = 0x08D2E114;  // gUnknown_08D2E114: u16[4] actor layer -> map layer (sub_08036CD0)
constexpr std::uint32_t kOutsideAttr = 0x08D2D640;    // attribute record outside the map (sub_0801A978)
constexpr std::uint32_t kInvalidAttr = 0x02000038;    // attribute record of an invalid cell set (sub_0801AD4C)

struct ActorPriority { unsigned b8 = 3, b9 = 3, ba = 3; };

ActorPriority stored_priority(const ViewMemory& m, std::uint32_t o) {
    return {m.u8(o + 0xB8), m.u8(o + 0xB9), m.u8(o + 0xBA)};
}

// False when the guest would not recompute (script-fixed) or the map data is
// unreadable; the caller then keeps the stored values. map_only: the map rule
// even for a script-fixed actor (an exit continuation copy, see below).
bool guest_priority(const ViewMemory& m, std::uint32_t o, int x16, int y16, ActorPriority* out,
                    bool map_only = false) {
    if ((m.u8(o + 0xC7) & 1) && !map_only) return false;
    const unsigned layer = (m.u8(o + 0xBD) >> 3) & 3;
    if (!m.bytes(kLayerMapIndex + 2 * layer, 2)) return false;
    const unsigned map = m.u16(kLayerMapIndex + 2 * layer);        // sub_08036CD0
    if (map > 3) return false;
    const unsigned flags = m.u8(kGame + 0x1C + 4 * map);            // sub_0801A61C / sub_0801A638
    const int cells_w = int(((flags & 7) + 1) * 256) >> 4;
    const int cells_h = int((((flags >> 3) & 7) + 1) * 256) >> 4;
    const int cx = static_cast<std::int16_t>(x16) >> 8, cy = static_cast<std::int16_t>(y16) >> 8;
    std::uint32_t record = kOutsideAttr;                            // sub_0801A978
    if (cx >= 0 && cx < cells_w && cy >= 0 && cy < cells_h) {
        const std::uint32_t at = m.u32(kGame + 0x5C + 4 * map) +    // sub_0801A904: u16 cells, row stride cells_w
                                 2u * unsigned(cx) + 2u * unsigned(cy) * unsigned(cells_w);
        if (!m.bytes(at, 2)) return false;
        const unsigned cell = m.u16(at), set = (cell >> 6) & 15, index = cell & 63;
        record = set > 11 ? kInvalidAttr : m.u32(kGame + 0x4088) + set * 512 + index * 8;  // sub_0801AD4C
    }
    if (!m.bytes(record, 2)) return false;
    const unsigned kind = (m.u16(record) >> 13) & 7;
    ActorPriority p;
    p.b8 = p.b9 = p.ba = (3 - layer) & 0xFF;
    switch (kind) {
    case 1: if (p.b9 > 1) --p.b9; if (p.ba > 1) --p.ba; break;
    case 2: if (p.b9 > 1) --p.b9; break;
    case 3: p.ba = 1; p.b9 = 1; break;
    case 4: p.b9 = 1; break;
    default: break;
    }
    // (round 20, slot 6) the map rule for a script-fixed actor, but not when
    // it would put the actor behind the room's main (ground) layer that its
    // fixed priority keeps it in front of: the aqueduct's Pigmasks (fixed 2,
    // map 3, the floor and walls a priority-2 BG) vanished at the native edge
    // and their exit copies were invisible (buried under the floor; cleared
    // bit, the guest buries them natively too). MOTHER3_WS_KEEP_FIXED=0: old.
    if (map_only && (m.u8(o + 0xC7) & 1)) {
        static const bool keep_fixed = [] { const char* e = std::getenv("MOTHER3_WS_KEEP_FIXED"); return !(e && *e == '0'); }();
        const unsigned main = ((m.u8(kGame + 0xE) >> 6) & 3) + 1;   // layer index -> BG (as FieldView)
        if (keep_fixed && main >= 1 && main <= 3 && m.io) {
            const unsigned dispcnt = m.io16(0);
            const unsigned main_prio = m.io16(0x08 + 2 * main) & 3;
            const unsigned fixed = m.u8(o + 0xB9) & 3;
            if ((dispcnt & (0x100u << main)) && fixed <= main_prio && p.b9 > main_prio) return false;
        }
    }
    *out = p;
    return true;
}

// ---- Map collision (read-only), for the route of a teleport-smoothing walk.
// The field movement code tests a point with sub_0801A9D8(map, 1, pos): when
// gGame+8 has bits 0 and 1 set, the attribute record of the 16x16 cell under
// the point (sub_0801A978, the same lookup as guest_priority above) blocks
// when its word has bit 0 set. Measured in slot5 room 17 (map 2): the bushes,
// the hedge and the big tree's trunk are bit 0; the paths around them, the
// villagers' spots and the gap in the bushes the purple-haired villager walks
// up into are clear. -1: not readable (no answer), 0 clear, 1 blocked.
int map_blocked(const ViewMemory& m, std::uint32_t o, int x, int y) {
    const unsigned g8 = m.u8(kGame + 8);
    if ((g8 & 3) != 3) return 0;
    const unsigned map = (m.u8(o + 0xBD) >> 5) & 3;                    // set by sub_08034BAC from sub_08036CD0
    if (map > 2) return -1;
    const unsigned flags = m.u8(kGame + 0x1C + 4 * map);
    const int cells_w = int(((flags & 7) + 1) * 256) >> 4;
    const int cells_h = int((((flags >> 3) & 7) + 1) * 256) >> 4;
    const int cx = x >> 4, cy = y >> 4;
    std::uint32_t record = kOutsideAttr;
    if (cx >= 0 && cx < cells_w && cy >= 0 && cy < cells_h) {
        const std::uint32_t at = m.u32(kGame + 0x5C + 4 * map) + 2u * unsigned(cx) + 2u * unsigned(cy) * unsigned(cells_w);
        if (!m.bytes(at, 2)) return -1;
        const unsigned cell = m.u16(at), set = (cell >> 6) & 15, index = cell & 63;
        record = set > 11 ? kInvalidAttr : m.u32(kGame + 0x4088) + set * 512 + index * 8;
    }
    if (!m.bytes(record, 4)) return -1;
    return (m.u32(record) & 1) ? 1 : 0;
}

// As map_blocked, but a cell outside the map counts as clear (round 18: the
// edge of the map under a moved letterbox bar is no obstacle one sees; slot 2's
// Thomas walks up from there).
int map_blocked_inside(const ViewMemory& m, std::uint32_t o, int x, int y) {
    const unsigned g8 = m.u8(kGame + 8);
    if ((g8 & 3) != 3) return 0;
    const unsigned map = (m.u8(o + 0xBD) >> 5) & 3;
    if (map > 2) return -1;
    const unsigned flags = m.u8(kGame + 0x1C + 4 * map);
    const int cells_w = int(((flags & 7) + 1) * 256) >> 4;
    const int cells_h = int((((flags >> 3) & 7) + 1) * 256) >> 4;
    const int cx = x >> 4, cy = y >> 4;
    if (cx < 0 || cx >= cells_w || cy < 0 || cy >= cells_h) return 0;
    return map_blocked(m, o, x, y);
}

struct Piece {
    int x = 0, y = 0;         // native-relative px of the top-left
    int shape = 0, size = 0;
    bool hflip = false, vflip = false;
    int priority = 3, palette = 0, order = 127;
    int kind = 0;             // 0 visible actor (OAM), 1 culled actor (ROM), 2 shadow, 3 gift box
    int owner = -1;           // actor id / box index
    bool from_rom = false;
    std::uint32_t rom = 0;    // ROM address of the first tile (from_rom)
    unsigned tile = 0;        // OBJ VRAM tile number (!from_rom)
    int oam = -1;             // hardware OAM entry it was bound to (visible actor piece / shadow)
    bool presented = false;   // margin continuity copy: also drawn under BG0-covered native rows
    bool native = false;      // also drawn in native rows, OBJ-ordered by the engine (kNativeWalkIn, round 21)
    bool lift_whole = false;  // (round 29) the airship's ladder: every row lifted with the hull
    bool fade_hold = false;   // (round 31) room 67's kept car: drawn even wholly inside the native rect
    // Rotation/scaling piece (OAM attr0 bit 8; visible actors only): the
    // hardware matrix (Q8.8, OAM group attr1 bits 9-13) and the double-size
    // flag (attr0 bit 9: the drawn box is twice the sprite size). The party
    // thrown spinning by the brooms (room 651, user report round 16) is drawn
    // this way; before, such pieces were never bound and the margins cut the
    // flight at the native picture's edge.
    bool affine = false, dbl = false;
    int pa = 256, pb = 0, pc = 0, pd = 256;
    // Its own 16 colours (a stay copy: the palette as it was when the game
    // removed the actor; the bank may be given to another actor since).
    const std::uint16_t* own_pal = nullptr;
    // Its own 4bpp tiles (1D, 32 bytes each) instead of VRAM: a double-buffered
    // tile block the game has not refilled yet (round 23, the tank).
    const std::uint8_t* own_tiles = nullptr;
    // (round 25, kFrontEdges) right of this outline (world px; front_ox/oy:
    // native-relative = world + front_o*) drawn at front_prio, left of it at
    // priority: a prop behind a building only, not behind the grass on the
    // same BG layer.
    const struct FrontEdge* front = nullptr;
    int front_ox = 0, front_oy = 0, front_prio = 2;
    // (round 25) the order its native-picture pixels are composed with against
    // the hardware OBJ, whose key is the OAM index (-1: order)
    int native_order = -1;
    // (round 34) columns left of this native-relative x are not drawn (a copy
    // leaving through a room's edge)
    int clip_x0 = -(1 << 20);
    // (round 51) only right of this map outline (native-relative = world + edge_o*)
    const LeftEdge* edge = nullptr;
    int edge_ox = 0, edge_oy = 0;
    int first_x(int y) const { return edge ? std::max(clip_x0, edge->x_at(y - edge_oy) + edge_ox) : clip_x0; }
};
// (round 25, slot 8; the user) Room 37: the train (OBJ priority 3, behind
// the station, which is on BG2 with the grass and flowers) pulls out east; its
// copy is drawn in front of BG2 except where the station is: left of the
// station's outline: pt[k] = {world y, world x}, linear between points, the
// last x below the last point, nothing above the first (the roof's peak, its
// right slope at 2 px per row to the roof's end, the roof's edge, then the
// posts), measured on the slot's film (cam 400,312). MOTHER3_WS_FRONT_EDGE=0: off.
// bottom_y: from this world row down it is behind everywhere (the platform's
// handrail in front of its wheels).
struct FrontEdge {
    std::uint16_t room, sprite;
    std::int16_t pt[4][2];
    std::int16_t bottom_y;
};
constexpr FrontEdge kFrontEdges[] = {
    // (outline pixels included: the roof's dark edge stays in front of it)
    // (the posts' top outline from row 344; the platform handrail from row 366)
    {37, 0x1F0, {{312, 611}, {331, 650}, {343, 650}, {344, 659}}, 366},
};
const FrontEdge* front_edge(unsigned room, unsigned sprite) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_FRONT_EDGE"); return !(e && *e == '0'); }();
    if (!on) return nullptr;
    for (const auto& f : kFrontEdges)
        if (f.room == room && f.sprite == sprite) return &f;
    return nullptr;
}
// World x right of which the prop is in front at world row wy (INT_MIN: the
// whole row, above the roof).
int front_split(const FrontEdge& f, int wy) {
    if (wy >= f.bottom_y) return 1 << 20;
    if (wy < f.pt[0][0]) return -(1 << 20);
    for (int k = 1; k < 4; ++k)
        if (wy < f.pt[k][0]) {
            const int y0 = f.pt[k - 1][0], x0 = f.pt[k - 1][1], y1 = f.pt[k][0], x1 = f.pt[k][1];
            return x0 + (wy - y0) * (x1 - x0) / std::max(1, y1 - y0);
        }
    return f.pt[3][1];
}

// Drawn box of a piece (twice the sprite for a double-size affine piece).
int piece_w(const Piece& p) { return kW[p.shape][p.size] * (p.affine && p.dbl ? 2 : 1); }
int piece_h(const Piece& p) { return kH[p.shape][p.size] * (p.affine && p.dbl ? 2 : 1); }

// Native-relative row of a hardware piece (OAM y = raw, drawn height h) bound
// to an actor the guest draws. OAM y has 8 bits: the hardware shows the piece
// on native line L when (L - raw) mod 256 < h, so it has two candidate rows,
// raw and raw - 256. Normally the one nearest the actor's feet. A piece about
// 128 rows from the feet is a tie there, and the RAM lead (RAM one camera step
// ahead of the displayed OAM on every frame the camera moved) flipped it from
// frame to frame: sprite 0x234 of the looping river (rooms 182/218, obj11) is
// 128 x 128 with its top pieces at dy -128, shown natively at the bottom
// through the wrap; its bridge blinked in the bottom margin and its deck in
// the top margin (round 16, r182_l006 / r218_l016). There the hardware
// decides: the candidate whose rows it draws in the native picture (the margin
// part continues them), else the one with more rows in the output.
int bound_piece_y(int raw, int h, int feet, int top, int height) {
    const int y = unwrap(raw, feet, 256);
    if (std::abs(y - feet) < 128 - 16) return y;
    const bool on_raw = raw < 160, on_wrap = raw + h > 256;
    if (on_raw != on_wrap) return on_raw ? raw : raw - 256;
    auto rows = [&](int y0) { return std::min(y0 + h, top + height) - std::max(y0, top); };
    const int below = rows(raw), above = rows(raw - 256);
    if (below <= 0 && above <= 0) return y;
    return below >= above ? raw : raw - 256;
}

// 4bpp colour index of piece pixel (px, py) of its drawn box (0 = transparent).
unsigned piece_index(const ViewMemory& m, const Piece& p, int px, int py) {
    const int w = kW[p.shape][p.size], h = kH[p.shape][p.size];
    if (p.affine) {
        // The hardware's texture lookup (as gba_ppu's affine OBJ path): from
        // the drawn box's centre through the matrix to the sprite's centre.
        const int dx = px - piece_w(p) / 2, dy = py - piece_h(p) / 2;
        const int tx = ((p.pa * dx + p.pb * dy) >> 8) + w / 2, ty = ((p.pc * dx + p.pd * dy) >> 8) + h / 2;
        if (tx < 0 || tx >= w || ty < 0 || ty >= h) return 0;
        Piece q = p;
        q.affine = false; q.hflip = q.vflip = false;
        return piece_index(m, q, tx, ty);
    }
    const int tx = p.hflip ? w - 1 - px : px, ty = p.vflip ? h - 1 - py : py;
    const unsigned t = unsigned((ty / 8) * (w / 8) + tx / 8);
    unsigned byte;
    if (p.from_rom) {
        const auto* b = m.bytes(p.rom + t * 32 + (ty & 7) * 4 + (tx & 7) / 2, 1);
        if (!b) return 0;
        byte = *b;
    } else {
        const unsigned off = 0x10000 + ((p.tile + t) & 1023) * 32 + (ty & 7) * 4 + (tx & 7) / 2;
        if (off >= 0x18000) return 0;
        byte = m.vram[off];
    }
    return (byte >> ((tx & 1) * 4)) & 15;
}

// ---- The frame's OAM copied late (round 44)
// (room 45: the train's front cut off at the picture's left edge for a frame,
// its roof and windows torn there by 4 px on the next ones) On a frame whose
// logic ran long, the game's register and OAM copies end during the first
// visible lines, after prepare() read the old ones: the native rows show the
// new sprites while the margins still drew the old. The frame's pieces are
// kept; when the new OAM arrives (ObjectView::late_pieces) each piece takes
// its entry's new place and tile, the others go with their actor or with the
// camera, and each margin row is drawn again when the compositor asks for it,
// from the video memory of that moment, as the hardware draws its own.
struct LateItem {
    Piece p;
    bool fill = false, sink = false;   // as in the frame's own pass (prepare)
    bool gone = false;                 // its tiles belong to another piece of the new pose
    int lift = 0;
    std::vector<std::uint8_t> tiles;   // own copies: the frame's may be gone by then
    std::array<std::uint16_t, 16> pal{};
};
struct LateDraw {
    const void* view = nullptr;
    bool usable = false, pending = false;
    ViewMemory m{};
    int bg = -1, hofs = 0, vofs = 0;   // the room map's layer and its scroll at the hook
    std::bitset<160> cover;
    int cover_prio = 4;
    bool native_ok = true, native_cover = true;
    std::vector<LateItem> items;
    std::size_t count = 0;
};
LateDraw g_late;

// ---- Margin actor continuity (host presentation only)
// Natively an actor is SEEN when one of its opaque OBJ pixels (body or
// shadow) lands inside the native 240x160 picture on a row that BG0 does not
// cover. BG0 covers a row when it is opaque across all 240 columns and drawn
// above the actor (BG0 priority < OBJ priority): the dialogue window, and the
// cutscene letterbox, whose bottom box (native rows 124-159) hides everything
// under it natively while the HUD layout shows the world there.
struct Cover {
    std::bitset<160> rows;
    int prio = 4;   // BG0 priority (4: no row covered)
};
constexpr std::uint32_t kVcountHandler = 0x020051F8;        // gIntrHandlers.vcount
constexpr std::uint32_t kDialogueSplitHandler = 0x080055E5; // PT-BR dialogue raster split
constexpr std::uint32_t kSplitScroll = 0x03004B06;          // gUnknown_03004B06 / _03004B08
// Conservative: a row whose BG0 scroll is not known for sure is NOT covered
// (an actor there counts as seen, so nothing is ever presented over it).
// Rows above the split (line 80, or an earlier armed VCount compare) use the
// frame-start BG0VOFS. The rows below use it too when no VCount handler is
// installed or armed (no raster split this frame), or the dialogue split's
// bands when the PT-BR handler is armed at frame start with its compare at
// line 80 (rows [80,127) B06, [127,143) B06+12+B08, [143,160) B06+12;
// handler 0x080055E4 disassembly, see mother3_hud_view.cpp). The same bands
// when the PT-BR handler is installed but the frame start catches the split
// unarmed or armed at another line while BG0 holds the dialogue window's map
// (the HUD view's case (b): the native frame still splits at line 80; after a
// long frame the hook sees compare 180 at line 0, e.g. on every other frame
// of the chapter-1 forest explosion, slot3, where the letterbox box rows read
// as unknown and a gone boar under them counted as seen: user bug K1).
// Otherwise (another handler, or another split line) they are unknown.
Cover bg0_cover(const ViewMemory& m) {
    Cover c;
    const unsigned dc = m.io16(0x00);
    if ((dc & 7) || !(dc & 0x100) || (dc & 0xE000)) return c;      // mode 0, BG0 on, no windows
    const unsigned bldcnt = m.io16(0x50);
    if (((bldcnt >> 6) & 3) == 1 && (bldcnt & 1)) return c;        // BG0 alpha-blended: see-through
    const unsigned cnt = m.io16(0x08);
    if ((cnt & 0x80) || (cnt >> 14)) return c;                      // 4bpp 256x256 only
    const std::uint32_t screen = ((cnt >> 8) & 31u) * 0x800u, chars = ((cnt >> 2) & 3u) * 0x4000u;
    const int hofs = int(m.io16(0x10) & 0x1FF), v0 = int(m.io16(0x12) & 0x1FF);
    const std::uint32_t handler = m.u32(kVcountHandler);
    const bool armed = (m.io16(0x200) & 4) && (m.io16(0x04) & 0x20);
    const int compare = int(m.io16(0x04) >> 8);
    bool late = false;   // split not armed at line 80 at frame start, but the window's map: split at 80
    if (handler == kDialogueSplitHandler && !(armed && compare >= 16 && compare <= 159) &&
        (cnt & ~0x43u) == 0x0C08u) {
        bool init = false;
        late = hud_dialogue_window_map(m, &init);
    }
    const int top_end = late ? 80 : armed ? std::min(80, compare) : 80;
    const bool split = handler == kDialogueSplitHandler && (late || (armed && compare == 80)) && m.bytes(kSplitScroll, 4);
    const bool no_split = handler == 0 && !armed;
    const int b06 = split ? int(m.u16(kSplitScroll)) : 0, b08 = split ? int(m.u16(kSplitScroll + 2)) : 0;
    for (int y = 0; y < 160; ++y) {
        int vofs;
        if (y < top_end || no_split) vofs = v0;
        else if (!split) continue;
        else vofs = y < 127 ? b06 : y < 143 ? b06 + 12 + b08 : b06 + 12;
        const int ty = (y + vofs) & 255, row = ty >> 3;
        bool all = true;
        for (int tx = 0; tx <= 30 && all; ++tx) {
            const int hx = std::min(tx * 8, 239);
            const std::uint32_t off = screen + std::uint32_t(row * 32 + (((hx + hofs) & 255) >> 3)) * 2u;
            const unsigned e = m.vram[off] | (m.vram[off + 1] << 8);
            const std::uint32_t toff = chars + (e & 0x3FFu) * 32u;
            if (toff + 32 > 0x10000) { all = false; break; }
            const int line = (e & 0x800) ? 7 - (ty & 7) : (ty & 7);
            for (int i = 0; i < 4 && all; ++i) {
                const unsigned b = m.vram[toff + line * 4 + i];
                all = (b & 0x0F) && (b & 0xF0);
            }
        }
        if (all) c.rows.set(std::size_t(y));
    }
    if (c.rows.any()) c.prio = int(cnt & 3);
    return c;
}

// Area of a box (native-relative px) inside the native 240x160 rect.
int native_overlap(int x0, int y0, int x1, int y1) {
    const int w = std::min(x1, 240) - std::max(x0, 0), h = std::min(y1, 160) - std::max(y0, 0);
    return w > 0 && h > 0 ? w * h : 0;
}

// 8-way facing of a step (the guest's +0xBC bits 2-4: 0 down, 1 down-left,
// 2 left, 3 up-left, 4 up, 5 up-right, 6 right, 7 down-right).
unsigned facing(int dx, int dy) {
    const int ax = std::abs(dx), ay = std::abs(dy);
    if (ax * 2 < ay) return dy > 0 ? 0 : 4;
    if (ay * 2 < ax) return dx > 0 ? 6 : 2;
    if (dy > 0) return dx > 0 ? 7 : 1;
    return dx > 0 ? 5 : 3;
}

// k when step (sx, sy) is k times the run step (vx, vy), k = 1 or 2; else 0.
int run_multiple(int sx, int sy, int vx, int vy) {
    for (int k = 1; k <= 2; ++k)
        if (sx == k * vx && sy == k * vy) return k;
    return 0;
}

// (round 28, kSubpxRuns) 1 when step (sx, sy) is within k/16 px per axis of k
// times the run step (k = 1 or 2: a frame not seen), with the same signs: a
// fractional-speed slide. Always 1, so the 2v speed-up rule never takes a
// jittered step as the new run step; else 0.
int run_multiple_near(int sx, int sy, int vx, int vy) {
    auto sgn = [](int v) { return (v > 0) - (v < 0); };
    if (sgn(sx) != sgn(vx) || sgn(sy) != sgn(vy)) return 0;
    for (int k = 1; k <= 2; ++k)
        if (std::abs(sx - k * vx) <= k && std::abs(sy - k * vy) <= k) return 1;
    return 0;
}

// The guest's cull test (sub_08035600 -> sub_080357D0, default path): the
// actor is drawn when [x - w/2, x + w/2] x [y - h, y] (feet x/y in px, w/h =
// +0x14/+0x16) meets the camera rect [cx, cx + 240] x [cy, cy + 160],
// bounds included.
bool guest_cull_visible(int x, int y, int w, int h, int cx, int cy) {
    return cx <= x + w / 2 && cx + 240 >= x - w / 2 && cy <= y && cy + 160 >= y - h;
}

constexpr int kRunFrames = 12;           // a straight run: >= 12 frames of one nonzero step
constexpr int kRunDistance16 = 32 * 16;  // ... covering >= 32 px (an NPC's idle wander is one 16-px cell)
constexpr int kJump16 = 8 * 16;          // a step > 8 px in one frame is a jump (walk 0.25-2, dash ~4)
constexpr int kConvergeMax16 = 96 * 16;  // jumps up to 96 px are walked; longer ones snap ...
constexpr int kConvergeLong16 = 256 * 16; // ... unless the whole straight way is unseen and in the output
constexpr int kConvergeStep16 = 3 * 16;  // presented walk at most 3 px per frame
constexpr int kConvergeIdle16 = 16;      // toward a standing target: 1 px per frame (or the actor's own pace)
constexpr int kConvergeMaxAge = 600;     // a walk not done after 10 s is dropped (the actor is drawn as it is)
constexpr int kHorizon = 240;            // frames of linear prediction
constexpr int kLeaveFrames = 32;         // an exit copy leaves the native rect within 32 frames

// ---- Scripted walk cues (host presentation only; guest memory is only read)
// The cutscene logic thread (salsa bytecode in ROM, 32-bit words: low byte
// 1 = PUSH imm24, 4 = EXT command w >> 16 taking argc values off the stack,
// u32 argc table 0x08D2D658, handlers 0x08D2DA58; 5 = CALLF a script
// function) keeps its current instruction at gGame+0x84BC.
//   cmd 0x00 delay(N), handler 0x0801BF48: while gGame+0x9480 & 7 == 5 it
//     blocks, the frames left are u16 gGame+0x947A, and the next command runs
//     N + 1 frames after the delay started.
//   cmd 0x53 walk(ref, x, y, speed, order), handler 0x0801E968, does not
//     block: ref 5..24 is the actor slot (sub_0802718C), destination feet
//     (x + 8, y + 8), speed byte 0x08D2E0DC[speed] in 1/16 px per frame
//     (speed <= 5, sub_08036048); the path is legs along x and y
//     (sub_08037020): order 0 x first, 1 y first, 2 the longer axis first,
//     3 the shorter first, >= 4 y first (a leg is skipped when that
//     coordinate is already right). The first step is taken in the guest frame
//     that runs the command.
//   cmd 0x5B put(ref, x, y), handler 0x0801EF04, does not block: re-stages.
// The scan reads the commands after the current one and stops at anything
// but PUSH, EXT and CALLF (jumps, returns, register loads): the commands it
// sees run in this order. The wait before a walk is exact when only delays,
// walks and puts precede it from a blocking delay; any other command or a
// CALLF makes it a lower bound (unknown duration). A walk of an actor put
// elsewhere before it starts from an unknown spot and is left out.
// Measured on slot3 (Tazmily square, room 2): every exact cue's first step
// is the frame the actor first moved (o5 1928, o8 2180, o5 2185, o8 2339,
// o5 2344); the slot1/3/4/5/9 sequences have no other cue.
constexpr std::uint32_t kLogicPc = kGame + 0x84BC;
constexpr std::uint32_t kLogicState = kGame + 0x9480;
constexpr std::uint32_t kLogicDelay = kGame + 0x947A;
constexpr std::uint32_t kLogicArgc = 0x08D2D658;
constexpr std::uint32_t kWalkSpeeds = 0x08D2E0DC;
constexpr int kCueInsns = 64;            // commands looked at ahead
constexpr int kCueHorizon = 1800;        // frames looked at ahead (exact waits)
constexpr int kEnterMargin = 8;          // px beyond the output edge where a waiting copy is parked
constexpr int kEnterSlack = 32;          // frames early on the spot when the walk's start is not known
constexpr int kChaseStep16 = 4 * 16;     // a copy behind an early walk catches up at most 4 px per frame
constexpr int kHandFrames = 3;           // the copy walks on the actor's spot at most 3 frames after its first step
constexpr int kAppearMaxAge = 1800;      // an appear entrance whose show does not come within 30 s is dropped
constexpr int kRunPace16 = 2 * 16;       // a first move this fast is walked in with the run animation (group 24)
constexpr int kExitFast16 = 6 * 16;      // a running exit copy dashes off the output at up to 6 px per frame (screen)
constexpr int kExitAccel16 = 8;          // ... gaining 0.5 px per frame each frame
constexpr int kGuardMax16 = 6 * 16;      // a continuity guard copy walks at most 6 px per frame
constexpr int kGuardMaxAge = 1200;       // ... and is dropped after 20 s (the actor is drawn as it is)
constexpr int kFarBehind = 96;           // px a pop-in's copy may start behind its walking actor (round 51)
constexpr int kGuardLearn = 16;          // frames a pop-in's copy waits beyond the edge to learn the first step
                                         // (none: it stands, and is shown in place, never walked in)
constexpr int kGuardRoomSettle = 8;      // guest frames after a room change before the guard starts copies
constexpr int kGuardWalkMemory = 8;      // a step within the last 8 frames: still walking (vanish -> walks out)
constexpr int kGuardWalkStep16 = 8 * 16; // a step of at most 8 px per frame is a walk; more is a put (teleport)
constexpr int kStayStill = 16;           // a stay: the actor stood (no presented step) for at least 16 frames,
constexpr int kStayBorn = 16;            // ... and the game showed it from the room's first frames
constexpr int kStayLife = 120;           // ... or for at least 2 s on end (shorter: an effect ending on its own)

struct WalkCue {
    bool valid = false;
    bool exact = false;   // wait is exact; else a lower bound
    int wait = 0;         // frames from this hook to the last hook before the first step
    int tx = 0, ty = 0;   // destination feet (px)
    int v16 = 0;          // 1/16 px per frame
    int order = 0;
};

// Put entrance cue (log carriers, slot5 room 17): an actor the guest does not
// draw yet (+0xBC bit 0 clear) that the script shows (cmd 0x5A(ref, 0), handler
// 0x0801EE78, sets bit 0), puts (cmd 0x5B, feet (x+8, y+8)) and then moves
// (cmd 0x52 linemove(ref, dir, speed, dist), handler 0x0801E8FC, dir = facing
// 0 down / 2 left / 4 up / 6 right, speed = the cmd 0x53 table; or cmd 0x53).
// 0x5A, 0x5B, 0x52 and 0x53 do not block (measured: one guest frame runs
// 5A, 5B, 5A, 5B, 52 and the next delay). Waits as for WalkCue (frames from
// this hook to the last hook before the event), with the scan's own exactness
// (0x5A and 0x52 do not end it; WalkCue's is left as it was). A first move of
// an actor already put (put = false) is a cue too: the entrance in progress
// after the put waits for it.
struct PutCue {
    bool valid = false;
    bool exact = false;   // the waits are exact
    bool put = false;     // the put is still ahead
    bool shown = false;   // the 0x5A(ref, 0) that makes it drawn comes first
    int wait_put = 0;     // frames to the last hook before the put
    bool step = false;    // the first move is known
    int wait_step = 0;    // frames to the last hook before the first step
    int x = 0, y = 0;     // feet after the put (px)
    int dx = 0, dy = 0;   // first leg (unit step, axis-aligned)
    int v16 = 0;          // its speed, 1/16 px per frame
    // Appear entrance (user report after 1ed435b, slot5 room 88: Boney hidden
    // at 56,943 in the left margin since the room load; the script runs
    // cmd 0x5A(10, 0), cmd 0x50, cmd 0x6C and linemove(10, right, speed 3, 9)
    // in one guest frame, after two CALLFs): shown where it stands (no put
    // before the move), then moved at once. wait_step is a lower bound when
    // the scan is not exact.
    bool appear = false;
};

bool cue_leg(const WalkCue& c, int x, int y, int* dx, int* dy, int* len);

// Staged in place (user report round 10, slot 2, room 11: walking left past
// the tomb starts a cutscene whose first command shows actor 6, hidden since
// the room load 25 px left of the native picture, where he stands; in the
// margin he popped in on that frame). The room's script is entry k of the
// script blob (literal at 0x08027E44, the loader around 0x08027E00) starting
// at gGame+0x8498; entry k-1 is its line table (u16 count, then the word
// index of each line: the event entry points hotspots and talks run). A line
// that opens (before its first delay, CALLF or anything but PUSH / EXT /
// the 0x0A/0x0B markers, within kStagedInsns words) with cmd 0x5A(ref, 0) as
// its first command about ref, and neither puts (0x5B) nor moves (0x52,
// 0x53) ref before that delay, reveals ref where it stands: the actor is
// already there in the story, only hidden while natively off-screen. Such an
// actor, hidden (+0xBC & 3 == 2) with a sprite, is drawn in the margins while
// the guest's cull would not draw it anyway (never inside the native picture,
// where the guest shows nothing), as long as the scene has not run: every
// event flag the revealing line sets to 1 (cmd 0x0A(flag, 1) in its body, up
// to the next line; gSave.event_flags at 0x02004AA0) is still clear, and it
// sets at least one (measured: the tomb scene ends with 0x0A(757, 1); after
// it the actor is no longer staged). A line that sets no flag stages nothing.
constexpr std::uint32_t kScriptBlobLiteral = 0x08027E44;
constexpr std::uint32_t kRoomScript = 0x02005C00 + 0x8498;
constexpr std::uint32_t kEventFlags = 0x02004860 + 0x240;   // gSave.event_flags[0x100]
constexpr int kStagedInsns = 24;
constexpr int kStagedBodyInsns = 1024;
struct StagedReveals {
    std::uint32_t mask = 0;
    std::array<std::vector<std::uint16_t>, 25> flags;   // per actor: flags its revealing lines set
};
StagedReveals staged_reveals(const ViewMemory& m, std::uint32_t start) {
    StagedReveals out;
    if (!in_rom(start) || !m.bytes(kScriptBlobLiteral, 4)) return out;
    const std::uint32_t blob = m.u32(kScriptBlobLiteral);
    if (!in_rom(blob) || !m.bytes(blob, 4)) return out;
    const std::uint32_t count = m.u32(blob);
    if (count < 2 || count > 8192 || !m.bytes(blob, 4 * (count + 2))) return out;
    std::uint32_t k = 0;
    for (std::uint32_t i = 1; i < count; ++i)
        if (blob + m.u32(blob + 4 * (i + 1)) == start) { k = i; break; }
    if (!k) return out;
    const std::uint32_t table = blob + m.u32(blob + 4 * k);
    const std::uint32_t table_end = start, end = blob + m.u32(blob + 4 * (k + 2));
    if (table >= table_end || end <= start || !m.bytes(table, table_end - table) || !m.bytes(start, end - start))
        return out;
    const unsigned lines = m.u16(table);
    if (lines == 0 || table + 2u * (lines + 1u) > table_end) return out;
    for (unsigned l = 0; l < lines; ++l) {
        const std::uint32_t at = start + 4u * m.u16(table + 2u * (l + 1u));
        // The line's body: up to the next line start (or the script's end).
        std::uint32_t body_end = end;
        for (unsigned j = 0; j < lines; ++j) {
            const std::uint32_t b = start + 4u * m.u16(table + 2u * (j + 1u));
            if (b > at && b < body_end) body_end = b;
        }
        // The opening: up to the first delay, CALLF or other terminator. A
        // reveal counts only within its first kStagedInsns words; a put or a
        // move of the revealed ref anywhere before the terminator cancels it
        // (round 10 review: rooms 81 and 211 show and put in the same guest
        // frame, past word 24), and so does an opening with no terminator in
        // kStagedBodyInsns words (fail closed). The opening must also pan the
        // camera (cmd 0x40(x, y, speed)) after the reveal: the scene shows the
        // actor off-screen and brings the camera to it, so the actor is
        // already there when it arrives (room 11: 0x5A(6, 0), 0x40(312, 328,
        // 64), delay 128). In the whole ROM only that line qualifies; the other
        // two in-place reveals (no pan) reveal actors the native picture can
        // show empty beforehand (room 193: actor 6 hidden in view).
        std::bitset<25> touched;
        std::uint32_t shown = 0;
        bool pan = false, terminated = false;
        int pushes[8];
        int np = 0;
        for (int w = 0; w < kStagedBodyInsns && at + 4u * unsigned(w) + 4u <= body_end; ++w) {
            const std::uint32_t word = m.u32(at + 4u * unsigned(w));
            const unsigned type = word & 0xFF;
            if (type == 0x0A || type == 0x0B) { np = 0; continue; }
            if (type == 1) {
                int v = int(word >> 8);
                if (v & 0x800000) v -= 1 << 24;
                if (np == 8) { std::memmove(pushes, pushes + 1, sizeof(int) * 7); --np; }
                pushes[np++] = v;
                continue;
            }
            if (type != 4) { terminated = true; break; }
            const unsigned cmd = word >> 16;
            if (cmd == 0x00 || cmd > 255 || !m.bytes(kLogicArgc + 4 * cmd, 4)) { terminated = true; break; }
            const unsigned argc = m.u32(kLogicArgc + 4 * cmd);
            const int* args = argc && argc <= unsigned(np) ? pushes + (np - int(argc)) : nullptr;
            np = 0;
            if (cmd == 0x40 && shown) pan = true;
            if (!args) continue;
            const int ref = args[0];
            if (ref < 5 || ref >= 25) continue;
            if (cmd == 0x5A && argc == 2 && args[1] == 0 && !touched.test(std::size_t(ref)) && w < kStagedInsns)
                shown |= 1u << ref;
            else if (cmd == 0x5B || cmd == 0x52 || cmd == 0x53 || cmd == 0x5A)
                shown &= ~(1u << ref);
            touched.set(std::size_t(ref));
        }
        if (!terminated || !pan) shown = 0;
        if (!shown) continue;
        // The event flags the line sets (constant arguments only).
        std::vector<std::uint16_t> sets;
        np = 0;
        for (int w = 0; w < kStagedBodyInsns && at + 4u * unsigned(w) + 4u <= body_end; ++w) {
            const std::uint32_t word = m.u32(at + 4u * unsigned(w));
            const unsigned type = word & 0xFF;
            if (type == 1) {
                int v = int(word >> 8);
                if (v & 0x800000) v -= 1 << 24;
                if (np == 8) { std::memmove(pushes, pushes + 1, sizeof(int) * 7); --np; }
                pushes[np++] = v;
                continue;
            }
            if (type == 4 && (word >> 16) == 0x0A && np >= 2 && pushes[np - 1] == 1 && pushes[np - 2] >= 0 &&
                pushes[np - 2] < 0x800)
                sets.push_back(std::uint16_t(pushes[np - 2]));
            np = 0;
        }
        if (sets.empty()) continue;
        out.mask |= shown;
        for (int ref = 5; ref < 25; ++ref)
            if (shown & (1u << ref)) out.flags[std::size_t(ref)].insert(out.flags[std::size_t(ref)].end(), sets.begin(), sets.end());
    }
    return out;
}

void script_walk_cues(const ViewMemory& m, std::array<WalkCue, 25>& cues, std::array<PutCue, 25>* puts) {
    cues.fill({});
    if (puts) puts->fill({});
    if (m.u8(kGame) != 1 || (m.u8(kLogicState) & 7) != 5) return;
    const std::uint32_t pc = m.u32(kLogicPc);
    if (!in_rom(pc) || (pc & 3) || !m.bytes(pc, 4)) return;
    bool exact = m.u32(pc) == 0x00000004u;   // blocked in cmd_delay
    bool pexact = exact;
    // The frame-start hook reads the logic thread one guest frame ahead of
    // the actors (it runs before the actor update): the delay counter reads
    // 0, then the walk command has run, and the hook after that shows the
    // first step (slot3 o8: counter 0 at hook 478, step at hook 480).
    int wait = exact ? int(m.u16(kLogicDelay)) + 1 : 0;
    std::bitset<25> restaged, shown, moved;
    int pushes[8];
    int np = 0;
    // A first move (linemove or walk) of ref: recorded for its put entrance.
    auto first_move = [&](int ref, int dx, int dy, int v16) {
        if (!puts || ref < 5 || ref >= 25 || moved.test(std::size_t(ref))) return;
        moved.set(std::size_t(ref));
        auto& p = (*puts)[std::size_t(ref)];
        if (!dx == !dy || v16 <= 0) { p = PutCue{}; return; }   // axis-aligned legs only
        if (!p.valid) { p.valid = true; p.exact = pexact; }
        p.exact = p.exact && pexact;
        p.step = true;
        p.wait_step = wait;
        p.dx = dx; p.dy = dy; p.v16 = v16;
        // Shown (0x5A) and moved with no put in between: it appears where it stands.
        p.appear = !p.put && shown.test(std::size_t(ref));
    };
    for (int k = 1; k <= kCueInsns && wait <= kCueHorizon; ++k) {
        const std::uint32_t p = pc + 4u * unsigned(k);
        if (!m.bytes(p, 4)) break;
        const std::uint32_t w = m.u32(p);
        const unsigned type = w & 0xFF;
        if (type == 1) {
            int v = int(w >> 8);
            if (v & 0x800000) v -= 1 << 24;
            if (np == 8) { std::memmove(pushes, pushes + 1, sizeof(int) * 7); --np; }
            pushes[np++] = v;
            continue;
        }
        if (type == 5) { exact = false; pexact = false; np = 0; continue; }
        if (type != 4) break;
        const unsigned cmd = w >> 16;
        if (cmd > 255 || !m.bytes(kLogicArgc + 4 * cmd, 4)) break;
        const unsigned argc = m.u32(kLogicArgc + 4 * cmd);
        const int* args = argc <= unsigned(np) ? pushes + (np - int(argc)) : nullptr;
        if (cmd == 0x00) {
            if (!args || argc != 1 || args[0] < 0) break;
            wait += args[0] + 1;
        } else if (cmd == 0x53) {
            if (args && argc == 5) {
                const int ref = args[0], x = args[1], y = args[2], speed = args[3];
                if (ref >= 5 && ref < 25 && !cues[std::size_t(ref)].valid && !restaged.test(std::size_t(ref)) &&
                    x >= 0 && y >= 0 && speed >= 0 && speed <= 5 && m.bytes(kWalkSpeeds + unsigned(speed), 1)) {
                    auto& c = cues[std::size_t(ref)];
                    c.valid = true; c.exact = exact; c.wait = wait;
                    c.tx = x + 8; c.ty = y + 8;
                    c.v16 = m.u8(kWalkSpeeds + unsigned(speed));
                    c.order = args[4];
                }
                // After a put the walk's first leg from the put spot is known.
                if (puts && ref >= 5 && ref < 25 && (*puts)[std::size_t(ref)].put && speed >= 0 && speed <= 5 &&
                    x >= 0 && y >= 0 && m.bytes(kWalkSpeeds + unsigned(speed), 1)) {
                    const auto& p = (*puts)[std::size_t(ref)];
                    WalkCue c;
                    c.tx = x + 8; c.ty = y + 8; c.order = args[4];
                    int dx = 0, dy = 0, len = 0;
                    if (cue_leg(c, p.x, p.y, &dx, &dy, &len))
                        first_move(ref, dx, dy, m.u8(kWalkSpeeds + unsigned(speed)));
                } else if (puts && ref >= 5 && ref < 25 && shown.test(std::size_t(ref)) && !moved.test(std::size_t(ref)) &&
                           speed >= 0 && speed <= 5 && x >= 0 && y >= 0 && m.bytes(kWalkSpeeds + unsigned(speed), 1)) {
                    // Shown where it stands, then walked (appear entrance):
                    // the first leg from its current feet.
                    const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(ref);
                    WalkCue c;
                    c.tx = x + 8; c.ty = y + 8; c.order = args[4];
                    int dx = 0, dy = 0, len = 0;
                    if (cue_leg(c, m.s16(o) >> 4, m.s16(o + 2) >> 4, &dx, &dy, &len))
                        first_move(ref, dx, dy, m.u8(kWalkSpeeds + unsigned(speed)));
                }
            }
        } else if (cmd == 0x5B) {
            if (!args || argc != 3) break;
            const int ref = args[0];
            if (ref >= 0 && ref < 25) restaged.set(std::size_t(ref));
            if (puts && ref >= 5 && ref < 25 && !moved.test(std::size_t(ref)) && !(*puts)[std::size_t(ref)].valid &&
                args[1] >= 0 && args[2] >= 0) {
                auto& p = (*puts)[std::size_t(ref)];
                p.valid = true; p.exact = pexact; p.put = true; p.shown = shown.test(std::size_t(ref));
                p.wait_put = wait;
                p.x = args[1] + 8; p.y = args[2] + 8;
            }
        } else if (cmd == 0x5A) {
            // Makes the actor drawn (args (ref, 0)); does not block.
            if (args && argc == 2 && args[0] >= 5 && args[0] < 25 && args[1] == 0) shown.set(std::size_t(args[0]));
            exact = false;
        } else if (cmd == 0x52) {
            // linemove(ref, dir, speed, dist); does not block.
            if (args && argc == 4 && args[0] >= 5 && args[0] < 25 && args[2] >= 0 && args[2] <= 5 &&
                m.bytes(kWalkSpeeds + unsigned(args[2]), 1)) {
                const int dir = args[1];
                const int dx = dir == 6 ? 1 : dir == 2 ? -1 : 0, dy = dir == 0 ? 1 : dir == 4 ? -1 : 0;
                first_move(args[0], dx, dy, m.u8(kWalkSpeeds + unsigned(args[2])));
            }
            exact = false;
        } else {
            exact = false;
            pexact = false;
        }
        np = 0;
    }
}

// Travel plan cue (round 16c, the user): for every actor slot
// (the party too) the next put (0x5B) and its first move after it (or the
// first move at all), read ahead of the blocked logic thread, so that a
// margin copy can walk there at the actor's own speed and set off in time
// instead of chasing it at a run. Moves: 0x52 linemove(ref, dir, speed,
// tiles), 0x6B (ref, dir, speed, px) (room 210 line 7: Flint and Boney walk up
// with 6B(7,4,1,64) / 6B(12,4,1,72)), 0x53 walk(ref, x, y, speed, order) (its
// first leg); dir 0 down, 1 down-left, 2 left, 3 up-left, 4 up, 5 up-right,
// 6 right, 7 down-right (measured: move(1,3,1,3) walks Wess up-left). Waits
// are exact through delays and the commands known not to block (show, put,
// moves, set_member_sprite 0x5D, play_anim_above 0x78, pan 0x40, cam follow
// 0x49: room 210's put lands on the frame its delay(64) ends, after a 0x78);
// past anything else (a CALLF, a message 0x32 waiting for the player, a wait
// for a move 0x01) they are lower bounds, and past a message or a move wait
// the wait has no upper bound at all (`open`).
// What the running thread's jumps count from. A scene that starts with its room
// (auto_room_load) runs before the room's own pointer is set (kRoomScript reads
// 0 until it ends); the running script's base stands beside its pc, at
// gGame+0x84B8 (0 while no script runs). With 0 the scans below stopped at the
// first conditional jump (round 51, room 349: Boney's put behind
// 'has_party_member(3)', known 34 frames before it instead of 98, and he jumped
// 37 px). MOTHER3_WS_LOAD_BASE=0: old.
std::uint32_t jump_base(const ViewMemory& m) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_LOAD_BASE"); return !(e && *e == '0'); }();
    const std::uint32_t room = m.u32(kRoomScript);
    return room || !on ? room : m.u32(kGame + 0x84B8);
}
struct PlanCue {
    bool put = false, put_exact = false, put_open = false;
    int wait_put = 0;              // frames to the last hook before the put
    int px = 0, py = 0;            // feet after the put (px)
    bool move = false, move_exact = false, move_open = false;
    int wait_move = 0;             // frames to the last hook before the first step
    int ux = 0, uy = 0;            // first leg unit step
    int v16 = 0;                   // its speed (1/16 px per frame, per axis)
    int len = 0;                   // first leg length (px), 0 unknown
    int seq = 0;                   // scan order of the first move (earlier moves first)
    int put_opens = 0, move_opens = 0;   // open waits (the player's input) before the event
    int move_after = 0;            // frames from the last open wait's end to the first step (exact part)
    bool move_open_now = false;    // its only open wait is the one the thread is blocked in now
    bool show = false;             // shown (0x5A(ref, 0)) before any put or move: it appears where it stands
    int wait_show = 0;
    bool resprite = false;         // a set-sprite (0x5D) of it comes before its first move (round 17)
    bool move_clean = false;       // no move wait (0x01) and no CALLF before its first move (round 18)
    bool move_nowait = false;      // no move wait (0x01) before its first move (round 19)
    bool branch = false;           // found past a conditional jump decided from RAM (extended, round 18)
    bool chase = false;            // (round 51) shown as the text closes and off to where the player stands (chase_plan)
    int chase_dx = 0, chase_dy = 0;   // from its spot to there (px)
    // (round 36, user slot 1, room 91's landing pod) its first straight-line move
    // 0x56(ref, x, y, frames), handler-measured: to feet (x + 8, y + 8) in
    // `frames` guest frames, the k-th step at start + (dest - start) * k / frames
    // (1/16 px, floored), the first in the guest frame that runs it; it does
    // not block. Read only by the fly-in pass (ObjectView::prepare,
    // kFlyIns); nothing else in the scan changes (0x56 still ends `exact` after it).
    bool line = false, line_exact = false;
    bool line_put = false;         // its put (above) comes before it in the scan
    int wait_line = 0;             // frames to the last hook before its first step
    int lx = 0, ly = 0;            // its destination feet (px)
    int lframes = 0;               // its length (guest frames)
};
constexpr int kPlanInsns = 256;
// extended (round 17, slot 4: villagers put under the box and walked up, never
// shown before): the scan also goes on past a short forward conditional jump
// over a block without actor or message commands (assumed taken; the waits
// after it lower bounds), and a wait for a move's end (0x01) whose move it saw
// (or whose end move_end caches, absolute guest frames) is bounded by that end
// instead of open. Used only for actors the game has not shown in the room.
void script_plans(const ViewMemory& m, std::array<PlanCue, 25>& plans, bool extended = false,
                  std::array<std::uint32_t, 25>* move_end = nullptr, std::uint32_t now = 0,
                  std::array<std::uint32_t, 25>* anim_end = nullptr, int fade_left = -1) {
    plans.fill({});
    // (fade_left >= 0: the thread waits for a fade-in that still takes so many frames)
    if ((m.u8(kGame) != 1 && fade_left < 0) || (m.u8(kLogicState) & 7) != 5) return;
    const std::uint32_t pc = m.u32(kLogicPc);
    if (!in_rom(pc) || (pc & 3) || !m.bytes(pc, 4)) return;
    bool exact = m.u32(pc) == 0x00000004u, open = false;
    int wait = exact ? int(m.u16(kLogicDelay)) + 1 : 0;
    int opens = 0, open_wait = 0;
    int end_[25];
    for (int& e : end_) e = -1;
    // The cache keeps the end of each slot's NEXT move only (the first one this
    // scan sees), and is left alone for the slot the thread waits on now (its
    // later moves, after the wait, would overwrite that end).
    std::bitset<25> cache_done;
    std::bitset<25> anim_new;   // slots this scan saw a play_anim (0x51) for
    int new_anim[25], new_at[25];   // that play_anim's animation (-1 unknown) and its start (scan wait)
    for (int& e : new_anim) e = -1;
    for (int& e : new_at) e = 0;
    std::bitset<25> anim_cached;    // slots whose next 0x06 this scan has met
    static const bool turn_on = [] { const char* e = std::getenv("MOTHER3_WS_MOVE_TURN"); return e && *e == '1'; }();
    if ((m.u32(pc) & 0xFF) == 4 && (m.u32(pc) >> 16) == 0x01 && m.bytes(pc - 4, 4) && (m.u32(pc - 4) & 0xFF) == 1 &&
        (m.u32(pc - 4) >> 8) < 25)
        cache_done.set(std::size_t(m.u32(pc - 4) >> 8));
    // Blocked in a message (the player's A) or a wait for a move: the wait
    // ahead starts with an open one (room 210: msg 35 before Flint's put).
    if (!exact && (m.u32(pc) & 0xFF) == 4 && ((m.u32(pc) >> 16) == 0x32 || (m.u32(pc) >> 16) == 0x01)) {
        open = true;
        opens = 1;
        // (extended) blocked in a wait for a move whose end an earlier scan saw
        if (extended && move_end && (m.u32(pc) >> 16) == 0x01 && m.bytes(pc - 4, 4) && (m.u32(pc - 4) & 0xFF) == 1) {
            const unsigned ref = m.u32(pc - 4) >> 8;
            if (ref < 25 && (*move_end)[ref] > now) {
                open = false;
                opens = 0;
                wait = int((*move_end)[ref] - now);
            }
        }
    }
    // Blocked in a wait for a slot's one-shot animation (0x06, cmd_06 blocks
    // while +0xCA bit 3 is clear): what is left of that sequence now (round 19,
    // room 654 on the story path: the thread sat 17 frames in 0x06(9) before
    // the Pigmask's show and walk; counted as 0, its copy reached the spot
    // early, walked on and handed over 7 px behind its actor). Only the wait
    // the thread is in now: a later 0x06 stays unbounded (MOTHER3_WS_ANIMWAIT).
    if (!exact && (m.u32(pc) & 0xFF) == 4 && (m.u32(pc) >> 16) == 0x06 && m.bytes(pc - 4, 4) &&
        (m.u32(pc - 4) & 0xFF) == 1 && (m.u32(pc - 4) >> 8) < 25) {
        const std::uint32_t o = kObjects + kObjectStride * (m.u32(pc - 4) >> 8);
        if (!(m.u8(o + 0xCA) & 8)) {
            const unsigned anim = m.u8(o + 0x8B);
            AnimSeq s;
            if (anim_seq(m, m.u16(o + 0x88), anim_bank(m, o, anim), anim, &s) && s.total) {
                const int ticks = int(s.total) - int(m.u16(o + 0x92));
                const int sp = static_cast<std::int8_t>(m.u8(o + 0x8E));
                if (ticks >= 0) {
                    if (sp >= 1 && sp <= 4) wait = (ticks + sp - 1) / sp;
                    else if (sp == -1) wait = 2 * ticks;
                    else if (sp == -2) wait = 4 * ticks;
                }
            }
        }
    }
    if (fade_left >= 0) wait += fade_left;
    const bool pc_open = open;
    int pushes[8];
    int np = 0, seq = 0;
    bool crossed = false;   // a move wait (0x01) or a CALLF lies behind (round 18)
    bool crossed_wait = false;   // a wait for a move ending in a turn lies behind (round 19)
    int mv_dir[25];              // direction of each slot's last move this scan saw (-1 none)
    for (int& d : mv_dir) d = -1;
    // set_fade's fade-in switch (gGame._595b[0], cmd_set_fade): 1 turns fade_in off
    int fade_in_off = m.u8(kGame + 0x595B) == 1 ? 1 : 0;
    bool branch = false;    // past a conditional jump decided from RAM (extended, round 18)
    std::bitset<25> moved;
    static constexpr int kDir[8][2] = {{0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}, {1, 0}, {1, 1}};
    auto speed16 = [&](int speed) { return speed >= 0 && speed <= 5 ? int(m.u8(kWalkSpeeds + unsigned(speed))) : 0; };
    auto move = [&](int ref, int ux, int uy, int v16, int len) {
        if (ref < 0 || ref >= 25 || moved.test(std::size_t(ref)) || v16 <= 0 || (!ux && !uy)) return;
        moved.set(std::size_t(ref));
        auto& p = plans[std::size_t(ref)];
        p.move = true; p.move_exact = exact; p.move_open = open; p.wait_move = wait;
        p.ux = ux; p.uy = uy; p.v16 = v16; p.len = len; p.seq = ++seq;
        p.move_opens = opens; p.move_after = wait - open_wait;
        p.move_open_now = pc_open && opens == 1;
        p.move_clean = !crossed;
        p.move_nowait = !crossed_wait;
        p.branch = branch;
    };
    // Locals: FRAME2STACK pushes stack[registers[arg byte] + arg imm16]
    // (exec_cmd; gGame.stack at +0x84C4, s32[1000], registers at +0x9464):
    // room 37's line 21 and room 31's line 7 name the actor by a local
    // (frame2stack(0, 3); 888; 368; 2; 0; walk) and the scan stopped there.
    constexpr int kUnknown = -0x7FFFFFFF;
    auto push = [&](int v) {
        if (np == 8) { std::memmove(pushes, pushes + 1, sizeof(int) * 7); --np; }
        pushes[np++] = v;
    };
    for (int k = 1; k <= kPlanInsns && wait <= kCueHorizon; ++k) {
        const std::uint32_t p = pc + 4u * unsigned(k);
        if (!m.bytes(p, 4)) break;
        const std::uint32_t w = m.u32(p);
        const unsigned type = w & 0xFF;
        if (type == 1) {
            int v = int(w >> 8);
            if (v & 0x800000) v -= 1 << 24;
            push(v);
            continue;
        }
        if (type == 0) {   // FRAME2STACK
            const unsigned reg = (w >> 8) & 0xFF, imm = w >> 16;
            const std::uint32_t ra = kGame + 0x9464 + 2u * (reg & 3u);
            int v = kUnknown;
            if (reg < 4 && m.bytes(ra, 2)) {
                const unsigned slot = unsigned(m.u16(ra)) + imm;
                if (slot < 1000 && m.bytes(kGame + 0x84C4 + 4u * slot, 4)) v = int(m.u32(kGame + 0x84C4 + 4u * slot));
            }
            push(v);
            continue;
        }
        if (type == 2) { push(kUnknown); continue; }               // FRAME_ADDR
        if (type == 3) { if (np) --np; continue; }                  // STACK2FRAME
        if (type == 0xE) {   // MATH (takes no time); (round 18, extended) a comparison of known values is known
            const unsigned op = (w >> 8) & 0xFFFF;
            int v = kUnknown;
            if (extended && op >= 0xA && op <= 0xF && np >= 2 && pushes[np - 2] != kUnknown && pushes[np - 1] != kUnknown) {
                const int a = pushes[np - 2], b = pushes[np - 1];
                v = op == 0xA ? a == b : op == 0xB ? a != b : op == 0xC ? a < b : op == 0xD ? a > b : op == 0xE ? a <= b : a >= b;
            }
            // (round 20, slot 3: Fassad's put at (local2 - 16, local3 - 112),
            // locals 394/569, shown at 386,467 = 378+8 / 457+8+2) op 2 is a
            // subtraction: it takes its two operands and leaves the rest of
            // the stack (the actor's id) for the command. Other ops as before.
            // MOTHER3_WS_MATH_SUB=0: old.
            static const bool math_sub = [] { const char* e = std::getenv("MOTHER3_WS_MATH_SUB"); return !(e && *e == '0'); }();
            if (math_sub && extended && op == 2 && np >= 2) {
                const int a = pushes[np - 2], b = pushes[np - 1];
                np -= 2;
                push(a != kUnknown && b != kUnknown ? a - b : kUnknown);
                continue;
            }
            np = 0; push(v); continue;
        }
        if (type == 5) { exact = false; np = 0; crossed = true; continue; }
        if (extended && type == 0xD) {
            // A short forward conditional jump (room 17 words 481 and 500 skip
            // "push 1; CMD 0x01" / "push 1; CALLF"): taken, if the block it
            // skips holds no actor or message command; the rest a lower bound.
            const std::uint32_t base = jump_base(m);
            const std::uint32_t tgt = base + 4u * (w >> 16);
            const int cond = np ? pushes[np - 1] : kUnknown;
            bool ok = in_rom(base) && tgt > p && tgt <= p + 36;
            for (std::uint32_t q = p + 4; q < tgt && ok; q += 4) {
                if (!m.bytes(q, 4)) { ok = false; break; }
                const std::uint32_t w2 = m.u32(q);
                const unsigned t2 = w2 & 0xFF;
                if (t2 == 4) {
                    const unsigned c2 = w2 >> 16;
                    ok = c2 != 0x5A && c2 != 0x5B && c2 != 0x52 && c2 != 0x53 && c2 != 0x6B && c2 != 0x32;
                } else {
                    ok = t2 <= 5 || t2 == 0xE;
                }
            }
            if (!ok) {
                // (round 18) a condition decided from RAM is followed as the game
                // will (room 349: Boney's put after 'has_party_member(3) == 1 ?'
                // and obj2's move; room 47: Boney's walk after 'local11 < 208 ?');
                // JUMP_IF jumps on zero
                if (cond == kUnknown || !in_rom(base) || tgt <= p || tgt >= pc + 4u * kPlanInsns) break;
                branch = true;
                exact = false;
                np = 0;
                if (cond == 0) k = int((tgt - pc) / 4u) - 1;
                continue;
            }
            exact = false;
            np = 0;
            k = int((tgt - pc) / 4u) - 1;   // the loop's ++k lands on the target
            continue;
        }
        if (type != 4) break;                                       // jumps, returns, ends
        const unsigned cmd = w >> 16;
        if (cmd > 255 || !m.bytes(kLogicArgc + 4 * cmd, 4)) break;
        const unsigned argc = m.u32(kLogicArgc + 4 * cmd);
        const int* args = argc <= unsigned(np) ? pushes + (np - int(argc)) : nullptr;
        {
            static const bool plandump = [] { const char* e = std::getenv("MOTHER3_WS_PLANDUMP"); return e && *e == '1'; }();
            if (plandump && extended && (now % 64) == 0) {
                std::fprintf(stderr, "[mother3:plandump] %08x k %d wait %d cmd %02x argc %u args", unsigned(p), k, wait, cmd, argc);
                for (unsigned j = 0; args && j < argc; ++j) std::fprintf(stderr, " %d", args[j]);
                std::fprintf(stderr, "\n");
            }
        }
        switch (cmd) {
        case 0x00:
            if (!args || argc != 1 || args[0] < 0) { k = kPlanInsns; break; }
            wait += args[0] + 1;
            break;
        case 0x3A:
            // (round 20, slot 3 going up) cmd_3A starts the cutscene letterbox
            // and the thread waits while the boxes slide in: 9 frames measured
            // (the scan read 0 and Fassad's copy stood 9 frames on its spot).
            // MOTHER3_WS_BOX_WAIT=0: counted as 0.
            {
                static const bool box_wait = [] { const char* e = std::getenv("MOTHER3_WS_BOX_WAIT"); return !(e && *e == '0'); }();
                if (box_wait && extended) wait += 9;
            }
            break;
        case 0x5B:
            if (args && argc == 3 && args[0] >= 0 && args[0] < 25 && !moved.test(std::size_t(args[0])) && args[1] > kUnknown &&
                args[2] > kUnknown) {
                auto& q = plans[std::size_t(args[0])];
                if (!q.put) {
                    q.put = true; q.put_exact = exact; q.put_open = open; q.wait_put = wait;
                    q.px = args[1] + 8; q.py = args[2] + 8;
                    q.put_opens = opens;
                    q.branch = q.branch || branch;
                }
            }
            break;
        case 0x52:
        case 0x6B:
            if (args && argc == 4 && args[1] >= 0 && args[1] < 8 && args[3] > kUnknown) {
                const int len = cmd == 0x52 ? args[3] * 16 : args[3];
                move(args[0], kDir[args[1]][0], kDir[args[1]][1], speed16(args[2]), len);
                if (args[0] >= 0 && args[0] < 25) mv_dir[args[0]] = args[1];
                // (extended) its end, for a later wait on it (0x01)
                const int v16 = speed16(args[2]);
                if (extended && args[0] >= 0 && args[0] < 25 && v16 > 0 && len > 0) {
                    end_[args[0]] = wait + (len * 16 + v16 - 1) / v16 + 1;
                    // (round 19) then it turns back to its own facing (+0x2B), 4
                    // frames per 45 degrees, before a wait on it (0x01) ends (room
                    // 654: the Pigmask walks left, turns right in 16 frames, and
                    // only then the golem is shown; counted as 0, the golem's copy
                    // stood 16 frames on its spot)
                    if (turn_on) {
                        const unsigned home = m.u8(kObjects + kObjectStride * std::uint32_t(args[0]) + 0x2B);
                        if (home < 8) {
                            const int d = std::abs(int(home) - args[1]);
                            end_[args[0]] += 4 * std::min(d, 8 - d);
                        }
                    }
                    if (move_end && !cache_done.test(std::size_t(args[0]))) {
                        (*move_end)[std::size_t(args[0])] = now + std::uint32_t(end_[args[0]]);
                        cache_done.set(std::size_t(args[0]));
                    }
                }
            }
            break;
        case 0x53:
            if (args && argc == 5 && args[0] >= 0 && args[0] < 25 && !moved.test(std::size_t(args[0])) && args[1] > kUnknown &&
                args[2] > kUnknown && args[4] > kUnknown) {
                const auto& q = plans[std::size_t(args[0])];
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(args[0]);
                WalkCue c;
                c.tx = args[1] + 8; c.ty = args[2] + 8; c.order = args[4];
                int dx = 0, dy = 0, len = 0;
                if (cue_leg(c, q.put ? q.px : m.s16(o) >> 4, q.put ? q.py : m.s16(o + 2) >> 4, &dx, &dy, &len))
                    move(args[0], dx, dy, speed16(args[3]), len);
            }
            break;
        case 0x5A:
            // Shown where it stands (no put, no move of it yet): an appearance.
            if (args && argc == 2 && args[0] >= 0 && args[0] < 25 && args[1] == 0 && !moved.test(std::size_t(args[0]))) {
                auto& q = plans[std::size_t(args[0])];
                if (!q.put && !q.show) { q.show = true; q.wait_show = wait; q.branch = q.branch || branch; }
            }
            break;   // does not block
        case 0x51:
            // play_anim: a later 0x06 on it waits for that new sequence
            if (args && argc >= 1 && args[0] >= 0 && args[0] < 25) {
                anim_new.set(std::size_t(args[0]));
                // (its argument counts from 1: play_anim(9, 114) runs +0x8B 113)
                new_anim[args[0]] = argc >= 2 && args[1] >= 1 && args[1] <= 256 ? args[1] - 1 : -1;
                new_at[args[0]] = wait;
            }
            exact = false;
            break;
        case 0x06:
            // (extended) wait for the end of a slot's running one-shot animation
            // (cmd_06 blocks while +0xCA bit 3 is clear): bounded by what is
            // left of the sequence now (round 18, room 654 on the story path:
            // 0x06(9) blocked 17 frames before the Pigmask's show and walk).
            // (off: it bounded room 654's golem plan more tightly, its copy set
            // off 16 frames later and hopped 5 px at the user's slot 3; kept for
            // MOTHER3_WS_ANIMWAIT=1)
            static const bool animwait_on = [] { const char* e = std::getenv("MOTHER3_WS_ANIMWAIT"); return e && *e == '1'; }();
            // (round 19) a wait for a sequence this scan saw started (0x51
            // play_anim(slot, anim)): it ends that sequence's length (ROM, at
            // the slot's animation speed) after its start (room 654 on the
            // story path: play_anim(9, 114), 26 frames of other commands,
            // 0x06(9), then the Pigmask's show and walk; counted as 0, the
            // copy set off for a show 17 frames too early and handed over 7 px
            // behind its actor)
            if (args && argc == 1 && args[0] >= 0 && args[0] < 25 && anim_new.test(std::size_t(args[0])) &&
                new_anim[args[0]] >= 0) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(args[0]);
                const unsigned anim = unsigned(new_anim[args[0]]);
                AnimSeq s;
                int len = -1;
                if (anim_seq(m, m.u16(o + 0x88), anim_bank(m, o, anim), anim, &s) && s.total) {
                    const int sp = static_cast<std::int8_t>(m.u8(o + 0x8E));
                    const int ticks = int(s.total);
                    if (sp >= 1 && sp <= 4) len = (ticks + sp - 1) / sp;
                    else if (sp == -1) len = 2 * ticks;
                    else if (sp == -2) len = 4 * ticks;
                }
                if (len >= 0) {
                    wait = std::max(wait, new_at[args[0]] + len);
                    // (kept for the scans after the play_anim has run)
                    // (the slot's next 0x06 only: a later pair of the same slot
                    // in this scan does not overwrite it)
                    if (anim_end && !anim_cached.test(std::size_t(args[0])))
                        (*anim_end)[std::size_t(args[0])] = now + std::uint32_t(new_at[args[0]] + len);
                    anim_cached.set(std::size_t(args[0]));
                    exact = false;
                    break;
                }
            }
            // ... and once it has run: the end an earlier scan saw
            if (args && argc == 1 && args[0] >= 0 && args[0] < 25 && !anim_new.test(std::size_t(args[0])))
                anim_cached.set(std::size_t(args[0]));
            if (anim_end && args && argc == 1 && args[0] >= 0 && args[0] < 25 && !anim_new.test(std::size_t(args[0])) &&
                (*anim_end)[std::size_t(args[0])] > now) {
                wait = std::max(wait, int((*anim_end)[std::size_t(args[0])] - now));
                exact = false;
                break;
            }
            if (animwait_on && extended && args && argc == 1 && args[0] >= 0 && args[0] < 25 && !anim_new.test(std::size_t(args[0]))) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(args[0]);
                int left = -1;
                if (m.u8(o + 0xCA) & 8) {
                    left = 0;
                } else {
                    const unsigned anim = m.u8(o + 0x8B);
                    AnimSeq s;
                    if (anim_seq(m, m.u16(o + 0x88), anim_bank(m, o, anim), anim, &s) && s.total) {
                        const int ticks = int(s.total) - int(m.u16(o + 0x92));
                        const int sp = static_cast<std::int8_t>(m.u8(o + 0x8E));
                        if (ticks >= 0) {
                            if (sp >= 1 && sp <= 4) left = (ticks + sp - 1) / sp;
                            else if (sp == -1) left = 2 * ticks;
                            else if (sp == -2) left = 4 * ticks;
                        }
                    }
                }
                if (left >= 0) {
                    wait = std::max(wait, left);
                    exact = false;
                    break;
                }
            }
            exact = false;
            break;
        case 0x5D:
        case 0x68:
            // set sprite (0x68(ref, sprite): room 7 line 8 gives obj19 sprite
            // 0x5D between its show and its put; 0x5D a member's): its look
            // changes (before its first move: noted)
            if (args && argc >= 1 && args[0] >= 0 && args[0] < 25 && !moved.test(std::size_t(args[0])))
                plans[std::size_t(args[0])].resprite = true;
            if (cmd == 0x68) exact = false;   // (not known to be instant)
            break;
        case 0x56:
            // (round 36) straight-line move (ref, x, y, frames): noted for the fly-in
            // pass only; the waits after it stay lower bounds, as before
            if (args && argc == 4 && args[0] >= 0 && args[0] < 25 && args[1] > kUnknown && args[2] > kUnknown && args[3] > 0 &&
                args[3] < 0x10000) {
                auto& q = plans[std::size_t(args[0])];
                if (!q.line) {
                    q.line = true; q.line_exact = exact; q.wait_line = wait; q.line_put = q.put;
                    q.lx = args[1] + 8; q.ly = args[2] + 8; q.lframes = args[3];
                }
            }
            exact = false;
            break;
        case 0x78: case 0x40: case 0x49:
            break;   // do not block
        case 0x01:
            crossed = true;
            // (round 19) a wait for the move of an actor the game has not shown
            // yet (its walk-in then a turn of a length the scan cannot tell:
            // room 654's golem waits on the Pigmask, which walks in and turns 4
            // steps of 4 frames) -- an uncertain end; a shown actor's (the
            // Pigmask's own wait on obj9) keeps the plan's
            if (args && argc == 1 && args[0] >= 0 && args[0] < 25 && mv_dir[args[0]] >= 0 &&
                (m.u8(kObjects + kObjectStride * std::uint32_t(args[0]) + 0xBC) & 3) != 3)
                crossed_wait = true;
            // (extended) a wait for a move this scan saw: until its end
            if (extended && args && argc == 1 && args[0] >= 0 && args[0] < 25) {
                // (its later moves come after this wait: the cache keeps this one)
                cache_done.set(std::size_t(args[0]));
                int e = end_[args[0]];
                // its move already running (behind the pc): the cached end
                if (e < 0 && move_end && (*move_end)[std::size_t(args[0])] > now) e = int((*move_end)[std::size_t(args[0])] - now);
                if (e >= 0) {
                    wait = std::max(wait, e);
                    exact = false;
                    break;
                }
            }
            [[fallthrough]];
        case 0x32:
            exact = false; open = true;   // a message (the player's A) or a move's end
            ++opens; open_wait = wait;
            break;
        case 0x1B:   // has_party_member(n): n among gSave bytes 0-4 (sub_0802B8C4)
            exact = false;
            if (extended && args && argc == 1 && args[0] > 0 && args[0] <= 15) {
                int v = 0;
                for (unsigned s = 0; s < 5; ++s) v |= m.u8(kSave + s) == unsigned(args[0]);
                np = 0; push(v); continue;
            }
            break;
        case 0x6E:   // set_fade(in, out): 1 turns that fade off
            fade_in_off = args && argc == 2 ? (args[0] == 1 ? 1 : 0) : -1;
            exact = false;
            break;
        case 0x6F:
            // (round 18) fade_in(N) runs N+1 frames inside the command
            // (cmd_fade_in -> sub_08013D38's own loop; room 349: fade_in(15)
            // held the thread 16 frames) unless set_fade turned it off; the
            // wait stays a lower bound
            if (fade_in_off == 0 && args && argc == 1 && args[0] >= 0) wait += args[0] + 1;
            exact = false;
            break;
        default:
            exact = false;
            break;
        }
        np = 0;
    }
}

// (round 51) Someone calls out to the player, is shown as the text closes and
// runs to the player at once (rooms 37 and 46: "Wait!", the man who keeps
// people off the railway): CMD 0x32, [JUMP], [CALLF], 0x5A(ref, 0),
// 0x5C(player, &x, &y), 0x53(ref, x - 24, y - 16, speed, order). script_plans
// stops at the JUMP and knows no local a command writes, so he was only learnt
// on his first step, set off from beyond the edge then, and jumped 40-55 px
// where the native picture showed him. Only that shape, only while the text is
// up; anything else ends the scan. (room script addresses; locals: script_plans)
void chase_plan(const ViewMemory& m, std::array<PlanCue, 25>& plans) {
    if (m.u8(kGame) != 1 || (m.u8(kLogicState) & 7) != 5) return;
    const std::uint32_t pc = m.u32(kLogicPc), base = jump_base(m);
    if (!in_rom(pc) || (pc & 3) || !m.bytes(pc, 4) || !in_rom(base)) return;
    if ((m.u32(pc) & 0xFF) != 4 || (m.u32(pc) >> 16) != 0x32) return;
    constexpr int kUnknown = -0x7FFFFFFF, kAddr = 0x40000000;
    int st[8], np = 0;
    int wslot[4], wval[4], nw = 0;       // locals written since
    int shown = -1;
    auto push = [&](int v) {
        if (np == 8) { std::memmove(st, st + 1, sizeof(int) * 7); --np; }
        st[np++] = v;
    };
    auto slot_of = [&](std::uint32_t w) {
        const unsigned reg = (w >> 8) & 0xFF;
        const std::uint32_t ra = kGame + 0x9464 + 2u * (reg & 3u);
        const unsigned s = reg < 4 && m.bytes(ra, 2) ? unsigned(m.u16(ra)) + (w >> 16) : 1000u;
        return s < 1000 ? int(s) : -1;
    };
    std::uint32_t p = pc + 4;
    for (int k = 0; k < 64; ++k, p += 4) {
        if (!m.bytes(p, 4)) return;
        const std::uint32_t w = m.u32(p);
        const unsigned type = w & 0xFF;
        if (type == 1) {
            int v = int(w >> 8);
            if (v & 0x800000) v -= 1 << 24;
            push(v);
        } else if (type == 0) {
            const int s = slot_of(w);
            int v = kUnknown;
            if (s >= 0 && m.bytes(kGame + 0x84C4 + 4u * unsigned(s), 4)) v = int(m.u32(kGame + 0x84C4 + 4u * unsigned(s)));
            for (int j = 0; j < nw; ++j)
                if (wslot[j] == s) v = wval[j];
            push(v);
        } else if (type == 2) {
            const int s = slot_of(w);
            push(s >= 0 ? kAddr + s : kUnknown);
        } else if (type == 0xE) {
            const unsigned op = (w >> 8) & 0xFFFF;
            if ((op != 1 && op != 2) || np < 2) return;
            const int a = st[np - 2], b = st[np - 1];
            np -= 2;
            push(a == kUnknown || b == kUnknown ? kUnknown : op == 1 ? a + b : a - b);
        } else if (type == 5) {
            if (shown >= 0) return;
            np = 0;
        } else if (type == 0xC) {
            const std::uint32_t tgt = base + 4u * (w >> 16);
            if (tgt <= p || tgt > pc + 4u * unsigned(kPlanInsns) || shown >= 0) return;
            p = tgt - 4;
        } else if (type == 4) {
            const unsigned cmd = w >> 16;
            if (cmd == 0x5A && np >= 2 && shown < 0) {
                if (st[np - 1] != 0 || st[np - 2] < 0 || st[np - 2] >= 25) return;
                shown = st[np - 2];
            } else if (cmd == 0x5C && np >= 3 && shown >= 0) {
                const int who = st[np - 3], ax = st[np - 2] - kAddr, ay = st[np - 1] - kAddr;
                if (who < 0 || who >= 25 || who == shown || ax < 0 || ay < 0 || nw + 2 > 4) return;
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(who);
                wslot[nw] = ax; wval[nw++] = (m.s16(o) >> 4) - 8;
                wslot[nw] = ay; wval[nw++] = (m.s16(o + 2) >> 4) - 8;
            } else if (cmd == 0x53 && np >= 5 && shown >= 0 && nw == 2) {
                const int* a = st + np - 5;
                auto& q = plans[std::size_t(shown)];
                if (a[0] != shown || a[1] == kUnknown || a[2] == kUnknown || a[3] < 0 || a[3] > 5 || q.put || q.move) return;
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(shown);
                WalkCue c;
                c.tx = a[1] + 8; c.ty = a[2] + 8; c.order = a[4];
                int dx = 0, dy = 0, len = 0;
                if (!cue_leg(c, m.s16(o) >> 4, m.s16(o + 2) >> 4, &dx, &dy, &len)) return;
                q.show = true; q.wait_show = 0;
                q.move = true; q.move_open = true; q.move_open_now = true; q.move_opens = 1;
                q.ux = dx; q.uy = dy; q.v16 = int(m.u8(kWalkSpeeds + unsigned(a[3]))); q.len = len;
                q.seq = 1;
                q.chase = true;
                q.chase_dx = c.tx - (m.s16(o) >> 4); q.chase_dy = c.ty - (m.s16(o + 2) >> 4);
                return;
            } else {
                return;
            }
            np = 0;
        } else {
            return;
        }
    }
}

// First leg of a cue's walk from feet (x, y) px: unit step and length (px).
bool cue_leg(const WalkCue& c, int x, int y, int* dx, int* dy, int* len) {
    const int ex = c.tx - x, ey = c.ty - y;
    if (!ex && !ey) return false;
    bool y_first;
    if (!ex) y_first = true;
    else if (!ey) y_first = false;
    else if (c.order == 0) y_first = false;
    else if (c.order == 2) y_first = std::abs(ex) <= std::abs(ey);
    else if (c.order == 3) y_first = std::abs(ex) > std::abs(ey);
    else y_first = true;
    *dx = y_first ? 0 : (ex > 0 ? 1 : -1);
    *dy = y_first ? (ey > 0 ? 1 : -1) : 0;
    *len = y_first ? std::abs(ey) : std::abs(ex);
    return true;
}
} // namespace

bool ObjectView::prepare(const ViewMemory& m_in, const FieldView& field) {
    // (round 20, slot 2) A door exit (kDoorExits) outlives its actor: the game
    // clears Fassad's object 12 frames into his walk to the door, and without
    // its object neither copy can be drawn (before, he). While
    // its exit runs, the object as it was on its last frame is put back,
    // hidden by the script (+0xBC = 2), in a copy of EWRAM this frame reads;
    // the guest's memory is not touched. MOTHER3_WS_DOOR_GHOST=0: off.
    const ViewMemory* mp = &m_in;
    ViewMemory mg;
    ghost_ids_.reset();
    {
        static const bool ghost_on = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_GHOST"); return !(e && *e == '0'); }();
        constexpr std::uint32_t kEwram = 0x02000000u, kEwramSize = 0x40000u;
        if (ghost_on && m_in.ewram && m_in.bytes(kObjects, kObjectStride * 25)) {
            const unsigned groom = m_in.u16(kCurRoom);
            int ghosts = 0;
            for (int id = 0; id < 25; ++id) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                const unsigned spr = m_in.u16(o + 0x88);
                bool listed = false;
                for (const auto& d : kDoorExits) listed = listed || (d.room == groom && d.sprite == spr);
                if (spr && listed && (m_in.u8(o + 0xBC) & 3) == 3) {
                    std::memcpy(door_snap_[std::size_t(id)].data(), m_in.bytes(o, kObjectStride), kObjectStride);
                    door_snap_room_[std::size_t(id)] = int(groom);
                    door_snap_age_[std::size_t(id)] = 0;
                    continue;
                }
                if (door_snap_room_[std::size_t(id)] != int(groom)) { door_snap_room_[std::size_t(id)] = -1; continue; }
                const auto& gt = tracks_[std::size_t(id)];
                const auto& gg = guards_[std::size_t(id)];
                const bool running = (gt.mode == Track::kExit && !gt.hidden) || (gg.kind == Guard::kExit && !gg.door_in);
                if (spr == 0 && running && door_snap_age_[std::size_t(id)] < 600) {
                    ++door_snap_age_[std::size_t(id)];
                    if (!ghosts++) {
                        ghost_buf_.assign(m_in.ewram, m_in.ewram + kEwramSize);
                    }
                    std::uint8_t* dst = ghost_buf_.data() + (o - kEwram);
                    std::memcpy(dst, door_snap_[std::size_t(id)].data(), kObjectStride);
                    dst[0xBC] = std::uint8_t((dst[0xBC] & ~3u) | 2u);
                    ghost_ids_.set(std::size_t(id));
                } else if (spr == 0 && !running) {
                    door_snap_room_[std::size_t(id)] = -1;
                }
            }
            if (ghosts) { mg = m_in; mg.ewram = ghost_buf_.data(); mp = &mg; }
        }
    }
    const ViewMemory& m = *mp;
    ready_ = false;
    stats_ = {};
    world_oam_.reset();
    suppress_oam_.reset();
    oam_shift_.reset();
    oam_order_.fill(-1);
    // Same view geometry (and native-rect placement) as the field layers,
    // which take it from the engine's extra_left/extra_top.
    width_ = field.width();
    height_ = field.height();
    left_ = -field.left();
    top_ = -field.top();
    if (g_late.view == this) g_late.usable = g_late.pending = false;
    if (field.status() != ViewStatus::Ready || !m.oam || !m.pal || !m.vram || !m.io || !m.rom)
        return false;
    pixels_.assign(std::size_t(width_) * height_, {});
    const unsigned dispcnt = m.io16(0);
    if (!(dispcnt & 0x1000) || !(dispcnt & 0x40)) { ready_ = true; return true; } // OBJ off / 2D map

    const int cam_x = m.s16(kSpriteCamera), cam_y = m.s16(kSpriteCamera + 2);
    const int shake_x = m.s16(kGame + 0x67A8), shake_y = m.s16(kGame + 0x67AA);
    const std::uint32_t frame_counter = m.u32(kGame + 0x9D10);
    const int prio_split = m.s16(kPrioritySplit);
    const unsigned room_flags = m.u8(kGame + 0x11);
    const int main_layer = (m.u8(kGame + 0xE) >> 6) & 3;
    const unsigned main_b0 = m.u8(kGame + 0x1C + 4 * main_layer);
    const int room_w = int(((main_b0 & 7) + 1) * 256), room_h = int((((main_b0 >> 3) & 7) + 1) * 256);
    const unsigned npc_count = m.u8(kGame + 0x8370);
    const bool party_alt = m.u8(kGame + 0x829B) == 6;
    const bool blink_phase = ((frame_counter >> 2) & 1) != 0;
    // (round 33, slot 7; the user) and the
    // room change (gGame.mode 7): the game freezes every actor for the fade;
    // room 349's Salsa, culled in the left margin as it began, trod on the
    // spot through the whole fade to black. MOTHER3_WS_FREEZE_MODE7=0: off.
    static const bool freeze7 = [] { const char* e = std::getenv("MOTHER3_WS_FREEZE_MODE7"); return !(e && *e == '0'); }();
    const bool anim_frozen = (m.u8(kGame + 0x8496) & 0x10) || (m.u8(kSomeBlend + 0x35BA) & 1) ||
                             (m.u8(kSomeBlend + 0x3668) & 1) || m.u8(kGame) == 5 || (freeze7 && m.u8(kGame) == 7);
    // A screen fade dims OBJ through BLDY; margin pixels are never blend
    // targets in the compositor, so pre-apply the same brightness change.
    const unsigned bldcnt = m.io16(0x50);
    const unsigned fade_effect = (bldcnt >> 6) & 3;
    const unsigned evy = std::min(16u, m.io16(0x54) & 31u);
    const bool fade = (fade_effect == 2 || fade_effect == 3) && (bldcnt & 0x10) && evy;
    stats_.faded = fade;

    auto wrap_room = [&](int& sx, int& sy) {
        // Looping rooms: show the copy nearest the view centre.
        if (room_flags & 0x20) sx = wrap(sx - 120 + room_w / 2, room_w) - room_w / 2 + 120;
        if (room_flags & 0x10) sy = wrap(sy - 80 + room_h / 2, room_h) - room_h / 2 + 80;
    };

    // ---- enumerate actors that the guest draw loops would draw (cull aside)
    struct Actor {
        int id = 0; std::uint32_t o = 0;
        bool culled = false;
        int sx = 0, sy = 0, shadow_y = 0, key = 0;
        unsigned tile0 = 0, tiles = 0, palette = 0;
        unsigned anim = 0;   // +0x8B, or the staged animation (kStaging)
        bool staged = false;
        // Not drawn by the guest yet: a put entrance's actor, placed at the
        // put spot (vx16, vy16) and only ever drawn as its presented copy.
        bool virt = false;
        bool appear = false;  // virt: an appear entrance's actor, where it stands (hidden)
        bool vanish = false;  // virt: hidden while running out through the margins, where it is
        bool in_place = false;  // virt: hidden where a room line will show it (staged_reveals): its own pieces
        bool parked = false;    // shown on a scene's parking spot (StagedScene kind 1): not drawn in the margins
        int vx16 = 0, vy16 = 0;
        ActorPriority prio;  // +0xB8/B9/BA; culled: what sub_080359DC will store
        bool prio_replaced = false;
        int lead_x = 0, lead_y = 0;  // visible: hardware piece minus RAM-predicted position (px)
        bool lead = false;
        bool unbound = false; // visible, but none of its pieces is in the displayed OAM
    };
    std::array<Actor, 25> actors{};
    int actor_count = 0;
    const std::uint32_t obj0 = kObjects;
    // Script cues (walk cues, put entrances), read once per frame.
    const bool script_mode = m.u8(kGame) == 1;
    // MOTHER3_WS_APPEAR=0: no appear entrances and no vanish copies;
    // MOTHER3_WS_EXIT_DASH=0: exit copies walk at their run's world step and
    // the actor's animation speed, as before (see exit_step).
    auto env_on = [](const char* name) { const char* e = std::getenv(name); return !(e && *e == '0'); };
    static const bool appear_on = env_on("MOTHER3_WS_APPEAR");
    // On again since round 17 (round 16c had turned it off; the user: Boney, the round-5 fix): =0 turns it off.
    static const bool dash_on = env_on("MOTHER3_WS_EXIT_DASH");
    // (round 33, slot 5) a natively seen run put away at the native edge walks
    // on out of the output (decide_jump). MOTHER3_WS_EDGE_WARP=0: off.
    static const bool edge_warp_on = env_on("MOTHER3_WS_EDGE_WARP");
    std::array<WalkCue, 25> cues{};
    std::array<PutCue, 25> puts{};
    if (script_mode) script_walk_cues(m, cues, &puts);
    std::array<PlanCue, 25> plans{};
    // (round 51) The picture comes back from a title card to the room it had left
    // and fades in (chapter 3's opening, room 29: 50 frames, engine mode 6): the
    // script thread waits for the fade, its next commands are known. Read only
    // once the fade was over, Fassad's walk in had 114 frames for its 82 px and
    // he jumped the last 18 onto himself. gGame+0x5960 is the fade's length,
    // +0x5962 its step. MOTHER3_WS_FADE_PLAN=0: old.
    static const bool fade_plan_on = env_on("MOTHER3_WS_FADE_PLAN");
    const int fade_left = fade_plan_on && m.u8(kGame) == 6 && (m.u8(kLogicState) & 7) == 5 && m.u16(kCurRoom) == guard_room_ &&
                                  reopen_age_ >= 2 && reopen_age_ <= 60 && m.u16(kGame + 0x5960) <= 120
                              ? std::max(0, int(m.u16(kGame + 0x5960)) - int(m.u16(kGame + 0x5962)))
                              : -1;
    const bool fade_plan = fade_left >= 0;
    const bool plans_fresh = (script_mode || fade_plan) && (m.u8(kLogicState) & 7) == 5;
    if (plans_fresh) script_plans(m, plans, false, nullptr, 0, nullptr, fade_left);
    // The extended plans (round 17), for actors the game has not shown in the
    // room; the move-end cache is the room's.
    std::array<PlanCue, 25> plans_x{};
    if (m.u16(kCurRoom) != move_end_room_) { move_end_.fill(0); anim_end_.fill(0); move_end_room_ = m.u16(kCurRoom); }
    if (plans_fresh && env_on("MOTHER3_WS_TRAVEL")) script_plans(m, plans_x, true, &move_end_, frame_counter, &anim_end_, fade_left);
    // (round 51) MOTHER3_WS_CHASE_PLAN=0: off
    static const bool chase_plan_on = env_on("MOTHER3_WS_CHASE_PLAN");
    if (plans_fresh && chase_plan_on) { chase_plan(m, plans); chase_plan(m, plans_x); }
    // MOTHER3_WS_STAGED=0: hidden actors a room line reveals in place stay hidden (as before).
    static const bool staged_on = env_on("MOTHER3_WS_STAGED");
    // MOTHER3_WS_GUARD=0: no continuity guard (round 16): actors may pop in,
    // vanish and jump in the margins as before.
    static const bool guard_on = env_on("MOTHER3_WS_GUARD");
    static const bool stay_on = env_on("MOTHER3_WS_STAY");   // =0: standing actors the game removes are not kept
    {
        const std::uint32_t script = m.u32(kRoomScript);
        if (script != staged_script_) {
            staged_script_ = script;
            auto r = staged_on ? staged_reveals(m, script) : StagedReveals{};
            staged_mask_ = r.mask;
            staged_flags_ = std::move(r.flags);
            staged_done_ = 0;
            if (staged_mask_)
                std::fprintf(stderr, "[mother3:obj] room script %08x: actors revealed in place %07x\n", unsigned(script),
                             unsigned(staged_mask_));
        }
        const unsigned room = m.u16(kCurRoom);
        if (room != staged_room_) { staged_room_ = room; staged_done_ = 0; }
    }
    // Stand reveals: the scene code before each reveal of this room running?
    // Sticky across CALLFs (the pc in the common script); off once the thread
    // runs the room's code elsewhere for a few frames, or leaves script mode.
    constexpr std::size_t kStandCount = sizeof(kStandReveals) / sizeof(kStandReveals[0]);
    {
        const unsigned room = m.u16(kCurRoom);
        if (stand_run_.size() != kStandCount) stand_run_.assign(kStandCount, {});
        if (room != stand_room_) { for (auto& s : stand_run_) s = {}; stand_room_ = room; }
        std::uint32_t code_lo = 0, code_hi = 0;
        if (staged_on && m.bytes(kScriptBlobLiteral, 4)) {
            const std::uint32_t blob = m.u32(kScriptBlobLiteral);
            if (in_rom(blob)) {
                code_lo = blob_entry(m, blob, 2 * room + 3);
                code_hi = blob_entry(m, blob, 2 * room + 4);
                if (code_lo && (!code_hi || code_hi <= code_lo)) code_hi = code_lo + 0x10000;
            }
        }
        const bool thread = script_mode && (m.u8(kLogicState) & 7) == 5;
        const std::uint32_t lpc = m.u32(kLogicPc);
        for (std::size_t i = 0; i < kStandCount; ++i) {
            const auto& e = kStandReveals[i];
            auto& st = stand_run_[i];
            if (e.s.room != room || !staged_on) { st = {}; continue; }
            {
                static const bool stand_dbg0 = std::getenv("MOTHER3_WS_DEBUG") != nullptr;
                if (stand_dbg0 && (m.u32(kGame + 0x9D10) & 15) == 0)
                    std::fprintf(stderr, "[mother3:obj] stand %u: thread %d pc %08x range %08x-%08x live %d\n", unsigned(i),
                                 thread ? 1 : 0, unsigned(lpc), unsigned(e.lo), unsigned(e.pc), st.live ? 1 : 0);
            }
            if (thread && lpc >= e.lo && lpc < e.pc) {
                static const bool stand_dbg = std::getenv("MOTHER3_WS_DEBUG") != nullptr;
                if (stand_dbg && !st.live)
                    std::fprintf(stderr, "[mother3:obj] stand reveal %u obj%u: scene running (pc %08x)%s\n", unsigned(i),
                                 unsigned(e.s.slot), unsigned(lpc), st.done ? " (done this visit)" : "");
                st.live = true; st.away = 0; st.off = 0;
            } else if (st.live) {
                // Ends with the scene, or once the thread is past the reveal
                // (just after it) and the actor still is not there. Helper
                // subroutines of the room's code the scene CALLs (elsewhere)
                // and CALLFs into the common script keep it.
                if (!script_mode) {
                    if (++st.off > 2) st.live = false;
                } else if (thread && lpc >= e.pc && lpc < e.pc + 0x400 && lpc >= code_lo && lpc < code_hi) {
                    if (++st.away > 8) st.live = false;
                }
            }
        }
    }
    // Staged actor id: in the mask, the scene not run yet (its flags clear),
    // not done this visit.
    auto staged_live = [&](int id) {
        if (!((staged_mask_ >> id) & 1u) || ((staged_done_ >> id) & 1u)) return false;
        const auto& fl = staged_flags_[std::size_t(id)];
        if (fl.empty()) return false;
        for (std::uint16_t f : fl)
            if ((m.u8(kEventFlags + f / 8u) >> (f % 8u)) & 1u) return false;
        return true;
    };
    // (round 37, slot 6) kSlotHandOvers: arm when the new actor shows on its
    // spot within 2 frames of the old one standing (drawn) on its own; fold
    // the offset at half the actor's own step while it walks; let go on a
    // room change or state load, once it is hidden, changes sprite or the
    // native picture shows it (a culled copy no more), and at offset 0.
    {
        static const bool ho_on = env_on("MOTHER3_WS_HANDOVER");
        const unsigned hroom = m.u16(kCurRoom);
        const bool ho_new = !ho_have_ || frame_counter != ho_counter_;
        const bool ho_contig = ho_have_ && frame_counter - ho_counter_ <= 2u;
        for (int id = 0; id < 25; ++id) {
            auto& h = handover_[std::size_t(id)];
            if (!h.on) continue;
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
            const char* why = !ho_on ? "off" : !ho_contig ? "restart" : h.room != int(hroom) ? "room"
                            : m.u16(o + 0x88) != h.sprite ? "sprite" : (m.u8(o + 0xBC) & 3) != 3 ? "hidden"
                            : !(m.u8(o + 0xC8) & 0x80) ? "native" : nullptr;
            if (why) {
                std::fprintf(stderr, "[mother3:obj] hand-over obj%d let go (%s) at offset %d,%d/16 frame=%u\n", id, why,
                             h.dx16, h.dy16, unsigned(frame_counter));
                h = HandOver{};
                continue;
            }
            if (!ho_new || anim_frozen) continue;
            const int x16 = m.s16(o), y16 = m.s16(o + 2);
            const int step = std::max(std::abs(x16 - h.lx16), std::abs(y16 - h.ly16));
            h.lx16 = x16; h.ly16 = y16;
            if (step <= 0 || step > 128) continue;
            const int fold = std::max(1, step / 2);
            auto toward0 = [fold](int v) { return v > 0 ? std::max(0, v - fold) : std::min(0, v + fold); };
            h.dx16 = toward0(h.dx16); h.dy16 = toward0(h.dy16);
            if (!h.dx16 && !h.dy16) {
                std::fprintf(stderr, "[mother3:obj] hand-over obj%d folded in at %d,%d: the game's own place frame=%u\n", id,
                             x16 >> 4, y16 >> 4, unsigned(frame_counter));
                h = HandOver{};
            }
        }
        for (const auto& e : kSlotHandOvers) {
            if (!ho_on || e.room != hroom) continue;
            for (int id = 0; id < 25; ++id) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                if (m.u16(o + 0x88) != e.sprite || (m.u8(o + 0xBC) & 3) != 3) continue;
                const int x = m.s16(o) >> 4, y = m.s16(o + 2) >> 4;
                if (id < 5 && std::abs(x - e.fx) <= 1 && std::abs(y - e.fy) <= 1) {
                    ho_from_frame_ = frame_counter; ho_from_room_ = int(hroom);
                } else if (id >= 5 && std::abs(x - e.tx) <= 1 && std::abs(y - e.ty) <= 1 && !handover_[std::size_t(id)].on &&
                           ho_from_room_ == int(hroom) && frame_counter - ho_from_frame_ <= 2u && (m.u8(o + 0xC8) & 0x80)) {
                    auto& h = handover_[std::size_t(id)];
                    h.on = true; h.room = int(hroom); h.sprite = e.sprite;
                    h.dx16 = (e.fx - e.tx) * 16; h.dy16 = (e.fy - e.ty) * 16;
                    h.lx16 = m.s16(o); h.ly16 = m.s16(o + 2);
                    ho_from_room_ = -1;
                    guards_[std::size_t(id)] = Guard{};
                    std::fprintf(stderr, "[mother3:obj] hand-over obj%d shown at %d,%d for the party's own at %d,%d: drawn there "
                                 "frame=%u\n", id, x, y, e.fx, e.fy, unsigned(frame_counter));
                }
            }
        }
        ho_counter_ = frame_counter; ho_have_ = true;
    }
    for (int id = 0; id < 25; ++id) {
        if (id < 5 ? party_alt : unsigned(id - 5) >= npc_count) continue;
        const std::uint32_t o = kObjects + kObjectStride * id;
        const unsigned bc = m.u8(o + 0xBC), c7 = m.u8(o + 0xC7), ca = m.u8(o + 0xCA);
        const unsigned cb = m.u8(o + 0xCB), cc = m.u8(o + 0xCC);
        // A hidden actor (+0xBC bit 0 clear) the script is about to show and
        // put (PutCue): listed at the put spot for its put entrance. Already
        // walking in (a track in that mode) it stays listed while the put is
        // ahead, exact or not.
        const auto& pc = puts[std::size_t(id)];
        const auto& tr = tracks_[std::size_t(id)];
        // A hidden actor with a sprite. OBJ palette 0 is a real one (the
        // Pigmasks of room 654 walk in with it, and party members use it);
        // before, a palette-0 actor was never taken and the room-654
        // Pigmasks popped in 40 px inside the output (user report round 16).
        const bool hidden_actor = (bc & 3) == 2 && id >= 5 && m.u16(o + 0x88) != 0;
        const bool put_virt = hidden_actor && script_mode && pc.valid && pc.put && pc.shown && pc.step &&
                              (pc.exact || (tr.mode == Track::kEnter && tr.eput && !tr.eappear));
        // Appear entrance (PutCue::appear): listed where it stands while the
        // cue is in view, and while its entrance goes on with the actor still
        // hidden on that spot (the cue is out of the scan's view while the
        // thread runs a CALLF before it, slot5 room 88: 16 frames).
        const bool appear_virt = appear_on && hidden_actor && script_mode && !put_virt &&
                                 ((pc.valid && pc.appear && pc.step) ||
                                  (tr.valid && tr.mode == Track::kEnter && tr.eappear && tr.age < kAppearMaxAge &&
                                   m.s16(o) == tr.x16 && m.s16(o + 2) == tr.y16));
        // Vanish: hidden by the script while it runs out through the margins
        // (an exit copy walking, or its own straight run there, natively
        // unseen): listed where it is so its copy can walk on (slot5 room 88:
        // Boney hidden at 376,1023, 27 px right of the native picture, while
        // running right at 2 px per frame).
        const bool vanish_virt = appear_on && hidden_actor && !put_virt && !appear_virt && tr.valid && !tr.hidden &&
                                 m.u16(o + 0x88) == tr.sprite &&
                                 (tr.mode == Track::kExit ||
                                  (tr.mode == Track::kNone && script_mode && tr.shown && tr.run >= kRunFrames &&
                                   tr.pause < 2 && tr.run_anim >= 8));
        // Staged in place (staged_reveals): hidden where a room script line
        // will show it, natively culled at that spot.
        bool staged_virt = false;
        // Not in looping rooms: the "spot in the native picture" test below
        // is the guest's plain cull, not its wrapping one.
        if (staged_on && id >= 5 && !(room_flags & 0x30) && staged_live(id)) {
            if ((bc & 3) == 3) {
                staged_done_ |= 1u << id;   // the guest shows it: the scene's actor from now on
            } else if ((bc & 3) == 2 && m.u16(o + 0x88) != 0 && m.bytes(m.u32(o + 0x18), 1)) {
                if (guest_cull_visible(m.s16(o) >> 4, m.s16(o + 2) >> 4, m.u16(o + 0x14), m.u16(o + 0x16), cam_x, cam_y))
                    staged_done_ |= 1u << id;   // its spot is (partly) in the native picture, empty there
                else
                    staged_virt = !put_virt && !appear_virt && !vanish_virt;
            }
        }
        // Staged scene (kStagedScenes): hidden where it waits for a live
        // walk-on scene that will show it standing; drawn on the scene's spot.
        const StagedScene* scene = nullptr;
        if (staged_on && id >= 5 && !(room_flags & 0x30) && !put_virt && !appear_virt && !vanish_virt && !staged_virt &&
            (bc & 3) == 2 && !((staged_done_ >> id) & 1u) && m.u16(o + 0x88) != 0 && m.bytes(m.u32(o + 0x18), 1)) {
            scene = staged_scene_for(m, id, o);
            // (Another scene of the room keeps it while its trigger stays
            // live: gating on the running line made the well's villagers
            // vanish whenever any scene started, a talk included; round 16.)
            if (scene && guest_cull_visible(scene->x16 >> 4, scene->y16 >> 4, m.u16(o + 0x14), m.u16(o + 0x16), cam_x, cam_y)) {
                staged_done_ |= 1u << id;   // the native picture shows the spot empty: not there natively
                scene = nullptr;
            }
        }
        // Stand reveal (kStandReveals): drawn standing on the spot a running
        // (or armed) scene will show it on. Party members too (room 429: the
        // party waits in the hatch, shown but with a no-draw flag, +0xC7 bit 3,
        // until the scene puts it on the sphere).
        bool stand_virt = false;
        if (staged_on && !scene && !(room_flags & 0x30) && !put_virt && !appear_virt && !vanish_virt && !staged_virt &&
            m.u16(o + 0x88) != 0 && m.bytes(m.u32(o + 0x18), 1)) {
            const unsigned room = m.u16(kCurRoom);
            for (std::size_t i = 0; i < kStandCount && !scene; ++i) {
                const auto& e = kStandReveals[i];
                if (e.s.room != room || e.s.slot != id || m.u16(o + 0x88) != e.s.sprite) continue;
                auto& st = stand_run_[i];
                const bool shown = (bc & 3) == 3;
                if (st.live && shown && std::abs(m.s16(o) - e.s.x16) <= 16 && std::abs(m.s16(o + 2) - e.s.y16) <= 16) {
                    st.live = false; st.done = true;   // revealed there: the guest's actor from now on
                    continue;
                }
                if (st.done) continue;
                bool want = st.live;
                static const bool stand_dbg2 = std::getenv("MOTHER3_WS_DEBUG") != nullptr;
                if (stand_dbg2 && st.live && (frame_counter & 15) == 0)
                    std::fprintf(stderr, "[mother3:obj] stand reveal obj%d live: bc %02x at %d,%d cam %d,%d\n", id, bc,
                                 m.s16(o) >> 4, m.s16(o + 2) >> 4, cam_x, cam_y);
                if (!want && (e.pre & 1) && (bc & 3) == 2 && std::abs(m.s16(o) - e.s.px16) <= 16 &&
                    std::abs(m.s16(o + 2) - e.s.py16) <= 16 && line_armed(m, room, e.s.line))
                    want = true;
                if (!want) continue;
                // Not while it is shown anywhere in the output (no second copy).
                if (shown) {
                    const int fx = (m.s16(o) >> 4) - cam_x, fy = (m.s16(o + 2) >> 4) - cam_y;
                    if (fx > left_ - 32 && fx < left_ + width_ + 32 && fy > top_ - 8 && fy < top_ + height_ + 48) continue;
                }
                // (round 39) pre bit 1: the guest's cull test passes the spot but
                // the native picture never shows it (room 810's mech above the top)
                if (!(e.pre & 2) && guest_cull_visible(e.s.x16 >> 4, e.s.y16 >> 4, m.u16(o + 0x14), m.u16(o + 0x16), cam_x, cam_y)) {
                    // The native picture shows the spot empty: nobody stands
                    // there natively, so not later this visit either (room
                    // 429: the spots on the sphere are on screen, empty, when
                    // the scene starts; the party is put there from the hatch
                    // later: a teleport, walked in by the guard).
                    st.done = true;
                    continue;
                }
                scene = &e.s;
                stand_virt = true;
                static const bool stand_debug = std::getenv("MOTHER3_WS_DEBUG") != nullptr;
                if (stand_debug && !st.live)
                    std::fprintf(stderr, "[mother3:obj] stand reveal obj%d armed: drawn at %d,%d (line %u)\n", id,
                                 e.s.x16 >> 4, e.s.y16 >> 4, unsigned(e.s.line));
            }
        }
        // Continuity guard copy of an actor the guest no longer draws (hidden
        // or released by the script while it stood or walked in the margins):
        // listed where it is so that its copy can walk on out of the output.
        // Also one presented in the margins on the frame before: the guard
        // decides this frame whether it vanished there (else it stays out).
        const auto& gd = guards_[std::size_t(id)];
        const auto& pv = pres_[std::size_t(id)];
        const unsigned spr_now = m.u16(o + 0x88);
        const bool guard_virt = guard_on && (bc & 3) != 3 && !put_virt && !appear_virt && !vanish_virt && !staged_virt &&
                                !scene && spr_now != 0 && m.bytes(m.u32(o + 0x18), 1) &&
                                ((gd.kind != Guard::kNone && spr_now == gd.sprite) ||
                                 (pv.valid && pv.vis && !pv.seen && spr_now == pv.sprite) ||
                                 // (round 25) a kVanishWalkOuts prop natively hidden behind a BG
                                 // (seen_ok: the train): listed on its vanish frame too, else its
                                 // copy was missing for that one frame
                                 (pv.valid && pv.vis && pv.seen && spr_now == pv.sprite && [&] {
                                     const VanishWalkOut* w =
                                         vanish_walk_out(m.u16(kCurRoom), spr_now, pv.fx16 >> 4, pv.fy16 >> 4, false);
                                     return w && w->seen_ok;
                                 }()));
        // (round 51) a hidden actor a timed stand-in walks in for (StandInRoute::hidden)
        bool timed_virt = false;
        if (hidden_actor && script_mode && !put_virt && !scene) {
            const std::uint32_t lpc = m.u32(kLogicPc);
            for (int q = 0; q < int(std::size(kStandIns)) && !timed_virt; ++q) {
                const auto& rt = kStandIns[q];
                if (!rt.hidden || rt.room != m.u16(kCurRoom) || rt.sprite != spr_now) continue;
                const StandIn* sn = stand_in_of(id);
                timed_virt = (sn && sn->route == q) ||
                             ((m.u8(kLogicState) & 7) == 5 && lpc >= rt.start_lo && lpc < rt.start_hi &&
                              m.s16(o) >> 4 == rt.pt[0][0] && m.s16(o + 2) >> 4 == rt.pt[0][1]);
            }
        }
        const bool virt = put_virt || appear_virt || vanish_virt || staged_virt || guard_virt || timed_virt || scene;
        if (((bc & 3) != 3 && !virt) || (!stand_virt && ((c7 & 8) || (cb & 0x80) || (cc & 4)))) continue;
        const bool blink = id < 5 ? ((m.u8(obj0 + 0xCA) & 1) || (ca & 1)) : (ca & 1);
        if (blink && blink_phase && !virt) continue;
        Actor a;
        a.id = id; a.o = o;
        a.culled = virt || (m.u8(o + 0xC8) & 0x80) != 0;
        a.virt = virt;
        a.appear = appear_virt;
        a.vanish = vanish_virt;
        a.in_place = staged_virt || scene;
        // (the party's: from the room's fade-in on, before its script runs)
        a.parked = (bc & 3) == 3 && (id >= 5 ? staged_on && script_mode && parked_actor(m, id, o) : parked_party(m, o));
        // Staging applies to margin copies only (a culled actor): the parked
        // spot is never on the native screen. Shadow and depth follow.
        const Staging* stg = a.culled && !virt ? staging_for(m, o) : nullptr;
        a.staged = stg != nullptr;
        a.anim = stg ? stg->to_anim : scene ? scene->anim : put_virt ? facing(pc.dx, pc.dy)
               : appear_virt ? (pc.valid && pc.appear ? facing(pc.dx, pc.dy) : facing(tr.edx, tr.edy))
               : m.u8(o + 0x8B);
        const int x16 = stg ? stg->to_x16 : scene ? scene->x16 : put_virt ? pc.x << 4 : m.s16(o);
        const int y16 = stg ? stg->to_y16 : scene ? scene->y16 : put_virt ? pc.y << 4 : m.s16(o + 2);
        a.vx16 = x16; a.vy16 = y16;
        const int x = (x16 + m.s16(o + 4)) >> 4;
        int y = (y16 + m.s16(o + 6) + m.s16(o + 0xB6)) >> 4;
        // Party bob (sub_08030D34 0x08030D9C..0x08030E10).
        const std::uint32_t info = m.u32(o + 0x18);
        if (((m.u32(kGame) << 13) >> 28) > 0 && !(m.u8(info) & 0x80) && m.u8(o + 0x85) <= 4)
            y += static_cast<std::int8_t>(m.u8(kPartyBob + (((frame_counter >> 3) + m.u8(o + 0x85)) & 7)));
        // Hop arc (hop_lift): the guest steps the tick +0xB0 only in its draw, so an actor it
        // culls mid-hop freezes in the air (room 333's monkeys at tick 26/32, 13 px up; room 45's
        // Lucas at 34/72, 159 px up). Its margin copy, drawn at the RAM feet, dropped to the floor
        // in one frame (round 16 r333_l005 / r045_l005; the grounded Lucas then read as a 128 px
        // jump to the guard). The copy runs the arc on from the frozen tick, one step per guest
        // frame, as the draw would have; visible actors are their own OAM.
        {
            auto& hs = anim_[std::size_t(id)];
            const int ae = m.s16(o + 0xAE);
            const unsigned b0 = m.u16(o + 0xB0), b2 = m.u16(o + 0xB2);
            if (ae <= 0 || (ca & 0x80) || b0 >= b2) {
                hs.hop = false;
            } else if (!a.culled) {
                // Drawn: the guest stepped it this frame; frozen from the next one.
                hs.hop = true;
                hs.hop_b0 = static_cast<std::uint16_t>(b0);
                hs.hop_since = frame_counter + 1;
            } else if (!virt && !stg) {
                unsigned t = b2;   // never seen hopping (a state load): landed
                if (hs.hop && std::int32_t(frame_counter - hs.hop_since) >= -1) {
                    if (hs.hop_b0 != b0) { hs.hop_b0 = static_cast<std::uint16_t>(b0); hs.hop_since = frame_counter; }
                    const std::int32_t d = std::int32_t(frame_counter - hs.hop_since);
                    t = (cc & 0x80) ? b0 : b0 + unsigned(std::max<std::int32_t>(0, d));
                }
                y -= hop_lift(m, ae, t, b2);
            }
        }
        a.sx = x - cam_x + shake_x;
        a.sy = y - cam_y + shake_y;
        const int feet = (y16 >> 4) - cam_y + shake_y;
        a.shadow_y = (c7 & 4) ? a.sy + m.u8(o + 0xB4) : feet + m.u8(o + 0xB4);
        int wx = a.sx, wy = a.sy;
        wrap_room(wx, wy);
        a.shadow_y += wy - a.sy;
        a.sx = wx; a.sy = wy;
        // (round 37, slot 6) drawn on the swapped-out actor's spot (kSlotHandOvers)
        if (const auto& ho = handover_[std::size_t(id)]; ho.on && a.culled && !virt) {
            const int hdx = (ho.dx16 + (ho.dx16 < 0 ? -8 : 8)) / 16, hdy = (ho.dy16 + (ho.dy16 < 0 ? -8 : 8)) / 16;
            a.sx += hdx; a.sy += hdy; a.shadow_y += hdy;
        }
        a.key = a.shadow_y - 160 + static_cast<std::int8_t>(m.u8(o + 0xBB));
        a.tile0 = m.u16(o + 0x94);
        a.tiles = unsigned(m.u16(o + 0x14) / 8) * unsigned(m.u16(o + 0x16) / 8);
        a.palette = m.u8(o + 0x8A) & 15;
        // Visible actors: the guest just stored fresh values (and their pieces
        // come from hardware OAM anyway). Culled actors: the stored values are
        // stale; use what the guest will compute at this (or the staged) spot.
        a.prio = stored_priority(m, o);
        ActorPriority replica;
        if (a.culled && guest_priority(m, o, x16, y16, &replica)) {
            a.prio_replaced = replica.b8 != a.prio.b8 || replica.b9 != a.prio.b9 || replica.ba != a.prio.ba;
            a.prio = replica;
        }
        actors[actor_count++] = a;
    }
    stats_.actors = actor_count;

    // ---- gift boxes (sub_08030B70): shared per-type descriptors, resident tiles
    struct Box { std::uint32_t desc = 0; unsigned layer = 0; int sx = 0, sy = 0, key = 0; bool from_rom = false; bool hidden = false; };
    std::array<Box, 20> boxes{};
    int box_count = 0;
    for (int j = 0; j < 20; ++j) {
        const std::uint32_t e = kGiftBoxes + 12 * j;
        const unsigned flags = m.u8(e + 0xA);
        if (!(flags & 1)) break;                 // the guest list ends at the first inactive entry
        if (flags & 4) continue;                 // opening animation: native only
        const std::uint32_t data = m.u32(e);
        if (!m.bytes(data, 1)) continue;
        const unsigned b0 = m.u8(data), type = (b0 >> 1) & 15;
        Box b;
        b.layer = (b0 >> 5) & 3;
        b.desc = kGiftDescs + (type * 3 + ((flags >> 1) & 1)) * 0x38;
        // Also while the type's upload is pending (+0x32: the pieces
        // sub_08032ADC queued, cleared once copied): the frame its tiles are
        // first allocated (+0x30 -1 -> 0), the VRAM at +0x34 still held another
        // sprite's tiles, and a box in the margins showed them for that frame
        // (round 16b, Osohe room 621: a pink blob instead of the box, user
        // report "caixas de presente" blinking).
        if (m.s16(b.desc + 0x30) == -1 || m.u8(b.desc + 0x32) != 0) {
            // The type's tiles are not in VRAM yet: sub_08030B70 queues them
            // (sub_08032ADC: per piece, ROM sheet +0x24 + tile * 32, at most 2
            // pieces, to consecutive tiles from +0x34) only on the first frame
            // a box of that type passes the cull test, i.e. once one is in the
            // native picture. Until then every box of the type is drawn from
            // that ROM source (before, it popped in at the native edge: E2).
            const std::uint32_t frame = m.u32(b.desc + 0x20);
            if (!in_rom(frame) || !in_rom(m.u32(b.desc + 0x24)) || !m.bytes(frame, 2) || m.u16(frame) > 2)
                continue;
            b.from_rom = true;
        }
        b.hidden = hidden_box(m.u16(kCurRoom), m.s16(e + 4), m.s16(e + 6));   // kHiddenBoxes
        b.sx = m.s16(e + 4) - cam_x + shake_x;
        b.sy = m.s16(e + 6) - cam_y + shake_y;
        wrap_room(b.sx, b.sy);
        b.key = b.sy - 160;                      // sub_08032958 sort key
        boxes[box_count++] = b;
    }
    // HUD veto (HudView): hardware entries drawn from a gift box type's
    // resident tiles with its palette are world. [Unverified live: no box in
    // the validation rooms.]
    for (int j = 0; j < box_count; ++j) {
        if (boxes[j].from_rom) continue;         // no hardware entry yet
        const std::uint32_t desc = boxes[j].desc;
        const std::uint32_t frame = m.u32(desc + 0x20);
        if (!m.bytes(frame, 2)) continue;
        const unsigned first = m.u16(desc + 0x34), palette = m.u8(desc + 0x2E) & 15u;
        unsigned tiles = 0;
        const unsigned count = std::min<unsigned>(m.u16(frame), 8);
        for (unsigned n = 0; n < count; ++n) {
            const std::uint32_t q = frame + 2 + 6 * n;
            if (!m.bytes(q, 6)) break;
            const unsigned shape = m.u8(q + 1) >> 6, size = m.u8(q + 3) >> 6;
            if (shape >= 3) break;
            tiles += unsigned(kW[shape][size] / 8 * (kH[shape][size] / 8));
        }
        for (int k = 0; k < 128 && tiles; ++k) {
            const auto* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200) continue;
            const unsigned t = a2 & 0x3FF;
            if (t >= first && t < first + tiles && (a2 >> 12) == palette) world_oam_.set(std::size_t(k));
        }
    }

    // Depth: the guest sorts scene OBJ by key (actors: shadowY-160+bias,
    // boxes: y-160); a larger key is drawn in front (lower OAM index).
    std::array<int, 25> rank{};
    std::array<int, 20> box_rank{};
    auto rank_of = [&](int key, int self_actor, int self_box) {
        int r = 0;
        for (int j = 0; j < actor_count; ++j)
            if (actors[j].key > key || (actors[j].key == key && j < self_actor)) ++r;
        for (int j = 0; j < box_count; ++j)
            if (boxes[j].key > key || (boxes[j].key == key && self_actor < 0 && j < self_box)) ++r;
        return std::min(r, 120);
    };
    for (int i = 0; i < actor_count; ++i) rank[i] = rank_of(actors[i].key, i, -1);
    for (int j = 0; j < box_count; ++j) box_rank[j] = rank_of(boxes[j].key, -1, j);
    // (round 31, slot 4; the user) Room
    // 194: Boney stands on Lucas's very spot under the bottom bar and walks
    // north out of it; the guest's depth bias draws him in front, so in the
    // margin he grew out of Lucas's head. Of two overlapping party members
    // the one further north is drawn behind (it comes out from behind).
    // MOTHER3_WS_PARTY_DEPTH=0: the guest's order.
    {
        static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_PARTY_DEPTH"); return !(e && *e == '0'); }();
        for (int i = 0; on && i < actor_count; ++i)
            for (int j = 0; j < actor_count; ++j) {
                const auto& ai = actors[i]; const auto& aj = actors[j];
                if (i == j || ai.virt || aj.virt || ai.id >= 5 || aj.id >= 5 || ai.id < 0 || aj.id < 0) continue;
                const int yi = m.s16(ai.o + 2) >> 4, yj = m.s16(aj.o + 2) >> 4;
                const int xi = m.s16(ai.o) >> 4, xj = m.s16(aj.o) >> 4;
                // i north of j (feet up to 24 px apart, bodies overlapping) but in front: swap
                if (yi < yj && yj - yi <= 24 && std::abs(xi - xj) < 16 && rank[i] < rank[j]) std::swap(rank[i], rank[j]);
            }
    }

    // ---- bind visible actors to hardware OAM and measure the OAM phase
    std::map<std::pair<int, int>, int> votes;
    std::vector<Piece> pieces;
    pieces.reserve(160);
    for (int i = 0; i < actor_count; ++i) {
        auto& a = actors[i];
        {
            static const int dbg_id = [] { const char* e = std::getenv("M3DBG_ID"); return e ? std::atoi(e) : -1; }();
            if (a.id == dbg_id)
                std::fprintf(stderr, "[dbg] obj%d culled %d virt %d tile0 %u tiles %u pal %u frame=%u\n", a.id, a.culled ? 1 : 0,
                             a.virt ? 1 : 0, a.tile0, a.tiles, a.palette, unsigned(frame_counter));
        }
        if (a.culled) continue;
        ++stats_.visible;
        bool bound = false;
        const std::uint32_t frame = m.u32(a.o + 0x1C);
        const unsigned count = in_rom(frame) ? std::min<unsigned>(m.u16(frame), 4) : 0;
        // Binding keys: the actor's own; on a frame whose actor RAM is being
        // re-initialised (no frame record; room 838, a script step: palette
        // read 0 while the displayed OAM still showed the hippo in palette 7,
        // so its margin part was lost for a frame) the keys of its binding on
        // the frame before, round 14.
        unsigned b_tile0 = a.tile0, b_tiles = a.tiles, b_pal = a.palette;
        {
            const auto& lb = last_bind_[std::size_t(a.id)];
            if (!in_rom(frame) && lb.ok && lb.counter + 1u == frame_counter) {
                b_tile0 = lb.tile0; b_tiles = lb.tiles; b_pal = lb.palette;
            }
        }
        const std::size_t first_piece = pieces.size();
        for (int k = 0; k < 128; ++k) {
            const auto* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200 || ((a0 >> 10) & 3) >= 2 || (a0 >> 14) >= 3) continue;
            const unsigned t = a2 & 0x3FF;
            if (t < b_tile0 || t >= b_tile0 + std::max(1u, b_tiles) || (a2 >> 12) != b_pal) continue;
            bound = true;
            world_oam_.set(std::size_t(k));  // HUD veto (HudView)
            Piece p;
            p.shape = int(a0 >> 14); p.size = int(a1 >> 14);
            p.priority = int((a2 >> 10) & 3); p.palette = int(a2 >> 12);
            p.order = rank[i]; p.tile = t;
            p.kind = 0; p.owner = a.id; p.oam = k;
            if (a0 & 0x100) {
                const auto* g = m.oam + ((a1 >> 9) & 31) * 32;
                auto s16 = [&](int off) { return int(static_cast<std::int16_t>(g[off] | (g[off + 1] << 8))); };
                p.affine = true;
                p.dbl = (a0 & 0x200) != 0;
                p.pa = s16(0x06); p.pb = s16(0x0E); p.pc = s16(0x16); p.pd = s16(0x1E);
            } else {
                p.hflip = (a1 & 0x1000) != 0; p.vflip = (a1 & 0x2000) != 0;
            }
            // Predicted piece with the same tile: phase sample (not from an
            // affine piece, whose box is placed around the transformed sprite).
            unsigned tile = a.tile0;
            bool sampled = p.affine;
            for (unsigned n = 0; n < count && !sampled; ++n) {
                const std::uint32_t q = frame + 2 + 4 * n;
                const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
                const unsigned hw = m.u16(q + 2), shape = hw >> 14, size = (hw >> 12) & 3;
                if (shape < 3 && tile == t && int(shape) == p.shape && int(size) == p.size) {
                    const int px = a.sx + dx, py = a.sy + dy;
                    const int hx = unwrap(int(a1 & 511), px, 512), hy = unwrap(int(a0 & 255), py, 256);
                    if (std::abs(hx - px) <= 16 && std::abs(hy - py) <= 16) {
                        ++votes[{hx - px, hy - py}];
                        ++stats_.delta_samples;
                        if (!a.lead) { a.lead = true; a.lead_x = hx - px; a.lead_y = hy - py; }
                    }
                    sampled = true;
                }
                if (shape < 3) tile += unsigned(kW[shape][size] / 8 * (kH[shape][size] / 8));
            }
            p.x = unwrap(int(a1 & 511), a.sx, 512);
            static const bool bound_y_on = std::getenv("MOTHER3_WS_BOUNDY") == nullptr || *std::getenv("MOTHER3_WS_BOUNDY") != '0';
            p.y = bound_y_on ? bound_piece_y(int(a0 & 255), piece_h(p), a.sy, top_, height_) : unwrap(int(a0 & 255), a.sy, 256);
            // (round 31d; the user) Rooms 182/218's
            // bridge (sprite 234): the hardware shows its upper pieces through
            // the OAM wrap on the native picture's last rows while the bridge
            // stands at its top; the margins continued that copy into a second
            // bridge under the picture. Its pieces go where its feet are (the
            // hardware copy is then a wrap ghost, left out below).
            // MOTHER3_WS_BRIDGE_FEET=0: as the hardware shows it.
            // Two bridge actors (obj11, obj12, 48 px apart) bind the same four
            // entries by their shared tiles: a piece belongs to the one whose
            // sprite (128 rows over its feet) holds it, at the wrap that puts
            // it there; the other one leaves it.
            {
                static const bool bridge_feet = [] { const char* e = std::getenv("MOTHER3_WS_BRIDGE_FEET"); return !(e && *e == '0'); }();
                if (bridge_feet && m.u16(a.o + 0x88) == 0x234) {
                    const int raw = int(a0 & 255);
                    int best = 1 << 20;
                    for (int c : {raw - 256, raw, raw + 256})
                        if (c >= a.sy - 144 && c <= a.sy + 16 && std::abs(c - (a.sy - 64)) < std::abs(best - (a.sy - 64))) best = c;
                    if (best == (1 << 20)) continue;   // not this bridge's piece
                    p.y = best;
                }
            }
            // (round 30; the user) A piece whose place is wholly outside the native rows
            // but whose 8-bit OAM y wraps into them: the hardware draws that
            // ghost in the native picture (room 429, f4241: the airship's
            // ladder parked at y 56 with the camera at 193 -> OAM y 119,
            // under Kumatora; natively the letterbox's bottom bar covers it,
            // with the bar at the output bottom it showed). The hardware
            // entry is left out; the piece stays at its place.
            // MOTHER3_WS_WRAP_GHOST=0: off.
            {
                static const bool ghost_on = [] { const char* e = std::getenv("MOTHER3_WS_WRAP_GHOST"); return !(e && *e == '0'); }();
                const int raw = int(a0 & 255), h = piece_h(p);
                const bool raw_in = raw < 160 || raw + h > 256;
                if (ghost_on && bound_y_on && p.y != raw && raw_in && (p.y + h <= 0 || p.y >= 160))
                    suppress_oam_.set(std::size_t(k));
            }
            pieces.push_back(p);
        }
        // (round 31d; the user) Rooms 182/218's bridge (sprite 234, a
        // 128x128 of four 64x64 pieces) sits above the native top: its lower
        // pieces' OAM y (231) wraps onto native rows -25..38, so the hardware
        // places them there; its upper pieces (167) show on no native row and
        // the margins' tie-break put them under the picture, a second bridge
        // blinking in the bottom margin. One actor's pieces wrap alike: when a
        // piece is placed by the wrap the hardware draws, the actor's pieces
        // that no native row shows take the same wrap.
        // MOTHER3_WS_WRAP_ALIKE=0: each piece on its own as before.
        {
            static const bool alike = [] { const char* e = std::getenv("MOTHER3_WS_WRAP_ALIKE"); return !(e && *e == '0'); }();
            bool wrapped = false;
            for (std::size_t j = first_piece; alike && j < pieces.size(); ++j) {
                const auto& p = pieces[j];
                if (p.owner != a.id || p.kind != 0 || p.oam < 0 || p.affine) continue;
                const int raw = m.oam[p.oam * 8];
                wrapped |= raw >= 160 && raw + piece_h(p) > 256 && p.y == raw - 256;
            }
            if (wrapped)
                for (std::size_t j = first_piece; j < pieces.size(); ++j) {
                    auto& p = pieces[j];
                    if (p.owner != a.id || p.kind != 0 || p.oam < 0 || p.affine) continue;
                    const int raw = m.oam[p.oam * 8];
                    if (raw >= 160 && raw + piece_h(p) <= 256 && p.y == raw) p.y = raw - 256;
                }
        }
        if (bound) ++stats_.visible_bound; else ++stats_.visible_unbound;
        a.unbound = !bound;
        {
            auto& lb = last_bind_[std::size_t(a.id)];
            lb.ok = bound;
            if (bound) { lb.counter = frame_counter; lb.tile0 = b_tile0; lb.tiles = b_tiles; lb.palette = b_pal; }
        }
        static const bool debug_unbound = std::getenv("MOTHER3_WS_DEBUG") != nullptr;
        if (!bound && debug_unbound)
            std::fprintf(stderr, "[mother3:obj] visible obj%d unbound: tile0=%#x tiles=%u pal=%u frame=%#x\n", a.id,
                         a.tile0, a.tiles, a.palette, unsigned(frame));
        // Validate the host animation replica against what the guest drew.
        const unsigned anim = m.u8(a.o + 0x8B), sprite = m.u16(a.o + 0x88);
        const unsigned bank = (m.u8(a.o + 0xCA) >> 5) & 3;
        AnimSeq s;
        if (in_rom(frame) && anim_seq(m, sprite, bank, anim, &s) && s.count) {
            // The guest stepped +0x92 after drawing; accept the frame for the
            // counter it used or the stepped one.
            const unsigned c = m.u16(a.o + 0x92);
            ++stats_.frame_checks;
            for (unsigned back : {0u, 1u, 2u, 3u, 4u}) {
                const unsigned cc = c >= back ? c - back : 0;
                const unsigned w = s.total && cc >= s.total ? 0 : cc;
                if (frame_ptr(m, s.frames, anim_frame_index(m, s, w)) == frame) { ++stats_.frame_matches; break; }
            }
        }
    }
    // OAM<->camera phase. The OAM on screen was built with the camera that
    // the displayed BG shows (verified: phase == spriteCam - main-layer BG
    // origin on every frame of a walking trace), while the sprite camera in
    // RAM may already be a step ahead (the frame-start hook runs after the
    // whole VBlank, when the guest has begun the next frame's logic). With a
    // verified BG lock the phase is ALWAYS derived from it: a culled actor is
    // then drawn at its RAM position minus the displayed BG origin, i.e.
    // exactly on its map spot. The votes compare each bound actor's OAM with
    // its own RAM position, so they carry that actor's own RAM-vs-OAM step
    // (the player's above all, often the only bound actor); letting them
    // override the lock made every margin NPC, shadow and gift box tremble by
    // the player's step (docs/WIDESCREEN_MOTHER3.md, margin NPC jitter). The
    // votes stay a diagnostic (agreeing count) and the fallback without a lock.
    int delta_x = 0, delta_y = 0, best_votes = 0, best_x = 0, best_y = 0;
    for (const auto& [d, n] : votes) if (n > best_votes) { best_votes = n; best_x = d.first; best_y = d.second; }
    bool phase_known = false;
    // MOTHER3_WS_STILL_CAM=0: off.
    static const bool still_cam_on = [] { const char* e = std::getenv("MOTHER3_WS_STILL_CAM"); return !(e && *e == '0'); }();
    {
        auto& sc = still_cam_;
        const std::uint32_t now = m.u32(kGame + 0x9D10);
        const int cam_room = m.u16(kCurRoom);
        if (now != sc.at) {
            // (a fade's own loop can skip a few counts)
            const bool same = now - sc.at <= 8u && sc.x == cam_x && sc.y == cam_y && sc.room == cam_room;
            sc.frames = same ? std::min(sc.frames + 1, 1000) : 0;
            sc.x = cam_x; sc.y = cam_y; sc.room = cam_room; sc.at = now;
        }
    }
    const auto& main = field.layer(field.main_layer_bg());
    if (main.active) {
        delta_x = cam_x - main.base_x;
        delta_y = cam_y - main.base_y;
        phase_known = std::abs(delta_x) <= 16 && std::abs(delta_y) <= 16;
        const auto it = votes.find({delta_x, delta_y});
        stats_.delta_votes = it == votes.end() ? 0 : it->second;
    } else if (best_votes * 2 > stats_.delta_samples) {
        delta_x = best_x; delta_y = best_y; phase_known = true;
        stats_.delta_votes = best_votes;
    } else if (still_cam_on && !stats_.delta_samples && still_cam_.frames >= 2) {
        // (round 44, room 229: the Pigmask flying off over the clouds, whose
        // layers all scroll by themselves) No verified layer and nobody left
        // in the native picture to compare: a camera that has stood still for
        // two frames has no lag, the OAM on screen was built with this very
        // camera. Before, the phase was unknown the moment the last actor left
        // the native picture and he vanished in mid-margin.
        phase_known = true;
    }
    stats_.delta_x = delta_x; stats_.delta_y = delta_y;

    // ---- culled actors from ROM (current position, direction, animation)
    static const bool debug = std::getenv("MOTHER3_WS_DEBUG") != nullptr;
    // Audit: a shown actor left out of the margins although it stands in the
    // output (round 51: the flying shoes of room 641 were), once per actor,
    // sprite and room.
    static const int skip_audit = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
    auto skip = [&](int id, const char* why) {
        if (skip_audit >= 2 && phase_known) {
            static std::array<std::uint32_t, 25> last{};
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
            const int x = (m.s16(o) >> 4) - cam_x, y = (m.s16(o + 2) >> 4) - cam_y;
            const std::uint32_t tag = (std::uint32_t(m.u16(kCurRoom)) << 16) | m.u16(o + 0x88);
            if ((m.u8(o + 0xBC) & 3) == 3 && x > -72 && x < 312 && y > -20 && y < 200 && last[std::size_t(id)] != tag) {
                last[std::size_t(id)] = tag;
                std::fprintf(stderr, "[mother3:audit2] not drawn obj%d spr %03x (%s) at %d,%d room=%u frame=%u\n", id,
                             unsigned(m.u16(o + 0x88)), why, x, y, unsigned(m.u16(kCurRoom)), unsigned(frame_counter));
            }
        }
        if (debug) std::fprintf(stderr, "[mother3:obj] culled obj%d skipped: %s\n", id, why);
    };
    if (debug) std::fprintf(stderr, "[mother3:obj] phase %d,%d votes %d/%d\n", delta_x, delta_y, best_votes, stats_.delta_samples);
    // Frame of (anim, counter) for an actor drawn from ROM: sub_080318A4 wraps
    // the counter, picks the frame; *next = the counter sub_08032B34 leaves.
    // Paths with special geometry or a non-standard emitter stay native (the
    // sprites with their own cull box are decided by special_cull_may_hide).
    struct RomFrame { std::uint32_t frame = 0, sheet = 0; };
    // loop: a copy's walk cycle wraps to its first frame whatever the actor's
    // own "hold the last frame" flags say (round 18, room 349: the hidden
    // actors' flags held the copies' walk on its last two frames, which they
    // swapped forever: they slid in one pose, "sem animaÃ§Ã£o nenhuma").
    auto rom_frame = [&](const Actor& a, unsigned anim, unsigned counter_in, unsigned* next, RomFrame* out,
                         bool loop = false) -> const char* {
        const unsigned sprite = m.u16(a.o + 0x88);
        const unsigned c8 = m.u8(a.o + 0xC8), cb = m.u8(a.o + 0xCB), cd = m.u8(a.o + 0xCD);
        const bool special_sprite = mirror_cover_hidden(m, sprite);   // sub_08035A88 visibility flags
        if ((c8 & 0x10) || (cb & 8) || (cd & 2) || m.u32(a.o + 0x3C) || special_sprite) return "special";
        const unsigned bank = anim_bank(m, a.o, anim);
        AnimSeq s;
        if (!anim_seq(m, sprite, bank, anim, &s)) return "anim-seq";
        // Step like sub_080318A4 (wrap) then sub_08032B34 (advance).
        unsigned counter = counter_in;
        // (round 28, user slot 1, room 453) a culled actor's guest counter
        // (+0x92) keeps counting past the sequence's end (measured on the clay
        // men: 80 = end, then 81, 82 ... 110 while they walk down the margin;
        // only the draw, sub_080318A4, wraps it, and a culled actor is not
        // drawn). Adopted every frame, it was put back to 0 every frame: one
        // pose. A looping sequence takes it modulo its length, where the
        // guest's own wraps would have put it. MOTHER3_WS_CULL_MOD=0: 0 as before.
        static const bool mod_on = [] { const char* e = std::getenv("MOTHER3_WS_CULL_MOD"); return !(e && *e == '0'); }();
        if (s.total && counter >= s.total) {
            const bool hold = !loop && ((m.u8(a.o + 0xBF) & 0x80) || (m.u8(a.o + 0xCC) & 8));
            counter = hold ? s.total - 1 : (mod_on ? counter % s.total : 0);
        }
        if (!s.count && bank == 0) return "empty-seq";   // guest draws nothing
        const unsigned index = anim_frame_index(m, s, counter);
        out->frame = frame_ptr(m, s.frames, index);
        if (!anim_frozen && !(m.u8(a.o + 0xCA) & 0x10)) {
            const int speed = static_cast<std::int8_t>(m.u8(a.o + 0x8E));
            int c = int(counter);
            if (speed > 0 && speed <= 4) c += speed;
            else if (speed > 4) c = c < 6 - speed ? int(s.total) - 1 : c + speed - 6;
            else if (speed == -1 && !(frame_counter & 1)) c += 1;
            else if (speed == -2 && !(frame_counter & 3)) c += 1;
            else if ((speed == -3 && !(frame_counter & 1)) || (speed == -4 && !(frame_counter & 3)))
                c = (c == 0 ? int(s.total) : c) - 1;
            counter = static_cast<std::uint16_t>(std::max(0, c));
        }
        *next = counter & 0xFFFF;
        if (!out->frame || !m.bytes(out->frame, 2)) return "frame";
        out->sheet = bank == 0 ? m.u32(a.o + 0x24) : blob_entry(m, kSheetBanks[bank], sprite);
        if (!in_rom(out->sheet)) return "sheet";
        return nullptr;
    };
    // Body pieces of a frame record (4-byte pieces, sub_08031970), pixels from
    // the ROM sheet, with the actor's feet-relative origin at (sx, sy)
    // (native-relative, phase included), appended to out.
    auto push_rom = [&](int i, const RomFrame& f, int sx, int sy, const ActorPriority& prio, std::vector<Piece>& out) {
        const auto& a = actors[i];
        const unsigned count = std::min<unsigned>(m.u16(f.frame), 4);
        for (unsigned n = 0; n < count; ++n) {
            const std::uint32_t q = f.frame + 2 + 4 * n;
            const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
            const unsigned hw = m.u16(q + 2);
            Piece p;
            p.shape = int(hw >> 14); p.size = int((hw >> 12) & 3);
            if (p.shape >= 3) continue;
            p.hflip = (hw & 0x400) != 0; p.vflip = (hw & 0x800) != 0;
            p.x = sx + dx; p.y = sy + dy;
            p.priority = int((dy >= prio_split ? prio.ba : prio.b9) & 3);
            p.palette = int(a.palette);
            p.order = rank[i];
            p.kind = 1; p.owner = a.id;
            p.from_rom = true;
            p.rom = f.sheet + (hw & 0x3FF) * 32;
            const int w = kW[p.shape][p.size], h = kH[p.shape][p.size];
            if (!m.bytes(p.rom, std::size_t(w) * h / 2)) continue;
            out.push_back(p);
        }
    };
    // (round 51, room 641: the winged shoes flying around Lord Passion) An item
    // flying about the field: +0xC8 bit 4, sprite 0x2D0 + item. sub_08030D34
    // gives it an emitter of its own (sub_08032AA8 / sub_080324D0): the item's
    // icon, 24x24, in one 32x32 entry at the feet - (12, 20), no animation; its
    // nine tiles come from the icon sheet (entry 1000 of the first bank, 288
    // bytes an item). It was left out while culled: gone at the native
    // picture's edge, back in mid-air. MOTHER3_WS_ITEM_ICON=0: left out.
    auto push_icon = [&](int i, int sx, int sy, std::vector<Piece>& out) {
        static const bool on = env_on("MOTHER3_WS_ITEM_ICON");
        const auto& a = actors[i];
        const unsigned sprite = m.u16(a.o + 0x88);
        if (!on || !(m.u8(a.o + 0xC8) & 0x10) || sprite < 0x2D0 || sprite >= 0x3D0) return false;
        const std::uint32_t icons = blob_entry(m, kSheetBanks[0], 1000), icon = icons + (sprite - 0x2D0) * 288u;
        if (!icons || !in_rom(icon) || !m.bytes(icon, 288)) return false;
        for (int k = 0; k < 9; ++k) {
            Piece p;
            p.x = sx - 12 + 8 * (k % 3); p.y = sy - 20 + 8 * (k / 3);
            p.priority = int(a.prio.b9 & 3); p.palette = int(a.palette); p.order = rank[i];
            p.kind = 1; p.owner = a.id;
            p.from_rom = true; p.rom = icon + 32u * unsigned(k);
            out.push_back(p);
        }
        return true;
    };
    // (round 25) Depth of a copy drawn where its actor is not (a stand-in, a
    // guard copy): ranked by the copy's own feet, as the guest would rank the
    // actor standing there. Ranked by the actor's real place, slot 3's Lucas
    // stand-in (the real one under the bottom bar, 60 px lower) was drawn in
    // front, and walked over Boney ... and the other way round elsewhere: the
    // user saw him under Boney. MOTHER3_WS_COPY_RANK=0: the actor's rank.
    auto copy_order = [&](int i, int copy_y16) {
        static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_COPY_RANK"); return !(e && *e == '0'); }();
        if (!on) return rank[i];
        const int dy = (copy_y16 - int(m.s16(actors[i].o + 2))) >> 4;
        if (!dy) return rank[i];
        const int key = actors[i].key + dy;
        int r = 0;
        for (int j = 0; j < actor_count; ++j)
            if (j != i && (actors[j].key > key || (actors[j].key == key && j < i))) ++r;
        for (int j = 0; j < box_count; ++j)
            if (boxes[j].key > key) ++r;
        return std::min(r, 120);
    };
    // (round 51) The sort key each actor is drawn with this frame: its own, or
    // that of the copy drawn in its place (its feet).
    std::array<int, 25> drawn_key{};
    std::array<int, 25> drawn_x{};   // world px
    std::bitset<25> drawn_copy;
    for (int i = 0; i < actor_count; ++i) {
        drawn_key[std::size_t(i)] = actors[i].key;
        drawn_x[std::size_t(i)] = m.s16(actors[i].o) >> 4;
    }
    auto copy_drawn = [&](int i, int copy_x16, int copy_y16) {
        drawn_x[std::size_t(i)] = copy_x16 >> 4;
        drawn_key[std::size_t(i)] = actors[i].key + ((copy_y16 - int(m.s16(actors[i].o + 2))) >> 4);
        drawn_copy.set(std::size_t(i));
    };
    std::vector<Piece> late;
    std::bitset<25> late_skip;   // bodies left out this frame as late-native (their shadows too)
    std::vector<Piece> late_native;   // hand-over frame pieces (see below), appended just before rasterising
    for (int i = 0; i < actor_count; ++i) {
        auto& a = actors[i];
        auto& st = anim_[a.id];
        const unsigned anim = a.anim, sprite = m.u16(a.o + 0x88);
        const std::uint16_t guest_counter = m.u16(a.o + 0x92);
        if (!st.valid || st.sprite != sprite || st.anim != anim || st.guest_counter != guest_counter || !a.culled) {
            st.counter = guest_counter;   // the guest set/stepped it: adopt
            // (round 19) a culled actor that starts the walk its walk-in copy is
            // showing goes on from the copy's place in the cycle (room 654: the
            // Pigmask's reset counter showed the other stride for a frame)
            const auto& gg = guards_[std::size_t(a.id)];
            if (a.culled && st.valid && st.anim != anim && gg.kind == Guard::kTravel && gg.anim == anim && (anim & 8))
                st.counter = gg.counter;
            // (round 25, slot 2) its first step under a timed stand-in that walks
            // on its spot: the walk goes on from the stand-in's place in the cycle
            const StandIn* sn = stand_in_of(a.id);
            if (a.culled && st.valid && st.anim != anim && (anim & 8) && sn &&
                sn->room == int(m.u16(kCurRoom)) && kStandIns[sn->route].lead && sn->leg >= kStandIns[sn->route].points &&
                (sn->anim == anim || kStandIns[sn->route].walk_anim == anim))
                st.counter = static_cast<std::uint16_t>(sn->counter);
        }
        st.valid = true; st.sprite = static_cast<std::uint16_t>(sprite); st.anim = static_cast<std::uint8_t>(anim);
        st.guest_counter = guest_counter;
        {
            static const int cull_dbg = [] { const char* e = std::getenv("MOTHER3_WS_CULL_DEBUG"); return e ? std::atoi(e) : -1; }();
            if (cull_dbg == a.id)
                std::fprintf(stderr, "[mother3:cull0] obj%d culled %d unbound %d anim %u guest %u frame1c %08x y %d frame=%u\n", a.id,
                             a.culled ? 1 : 0, a.unbound ? 1 : 0, anim, unsigned(guest_counter), unsigned(m.u32(a.o + 0x1C)),
                             m.s16(a.o + 2) >> 4, unsigned(frame_counter));
        }
        if (!a.culled) {
            // A visible actor none of whose pieces is in the displayed OAM.
            // RAM leads the displayed OAM by one frame (see the phase note
            // above): on the frame an actor stops being culled, its hardware
            // entries reach the screen one frame later, so it vanished from
            // the margins for that frame (measured: slot6 obj12, c8 cleared at
            // f7, OAM entries from f8). It is drawn from the frame record the
            // guest has just emitted (+0x1C, sheet +0x20), checked against its
            // current animation, only while no piece reaches the native rect
            // (the native picture shows nothing of it on that frame either).
            // (round 31, slot 1; the user) A visible actor whose
            // frame has pieces the guest leaves out of the OAM because they
            // lie wholly off the native screen: room 32's boat (sprite 0x26C,
            // two 64x64 pieces) lost its lower piece once it passed native
            // row 160, in the bottom margin (zoom 0.74: 66 rows). Each piece
            // of its frame record (+0x1C, sheet +0x20) that lies wholly
            // outside the native rect and that no hardware entry of the actor
            // draws is drawn from ROM there. MOTHER3_WS_PIECE_FILL=0: off.
            if (!a.unbound) {
                static const bool fill_on = [] { const char* e = std::getenv("MOTHER3_WS_PIECE_FILL"); return !(e && *e == '0'); }();
                const unsigned c8 = m.u8(a.o + 0xC8), cb = m.u8(a.o + 0xCB), cd = m.u8(a.o + 0xCD);
                const std::uint32_t frame = m.u32(a.o + 0x1C), sheet = m.u32(a.o + 0x20);
                {
                    static const int fill_dbg = [] { const char* e = std::getenv("MOTHER3_WS_CULL_DEBUG"); return e ? std::atoi(e) : -1; }();
                    if (fill_dbg == a.id)
                        std::fprintf(stderr, "[mother3:fill] obj%d phase %d c8 %02x cb %02x cd %02x 3c %08x frame %08x sheet %08x sy %d dy %d\n", a.id,
                                     phase_known ? 1 : 0, c8, cb, cd, unsigned(m.u32(a.o + 0x3C)), unsigned(frame), unsigned(sheet), a.sy, delta_y);
                }
                // The record is the one the hardware shows when every piece of
                // it inside the native rect has a hardware entry of the actor
                // there (shape, size, place within 4 px); the flags that mark
                // other emitters (+0xC8/CB/CD, +0x3C) are not read: the boat
                // has +0xCD bit 1 set and draws its record as is.
                if (fill_on && phase_known && !mirror_cover_hidden(m, sprite) && in_rom(frame) &&
                    m.bytes(frame, 2) && in_rom(sheet)) {
                    late.clear();
                    RomFrame lf; lf.frame = frame; lf.sheet = sheet;
                    push_rom(i, lf, a.sx + delta_x, a.sy + delta_y, a.prio, late);
                    auto on_hw = [&](const Piece& p) {
                        for (const auto& q : pieces)
                            if (q.kind == 0 && q.owner == a.id && q.shape == p.shape && q.size == p.size &&
                                std::abs(q.x - p.x) <= 4 && std::abs(q.y - p.y) <= 4) return true;
                        return false;
                    };
                    int inside = 0, matched = 0;
                    for (const auto& p : late) {
                        const int w = kW[p.shape][p.size], h = kH[p.shape][p.size];
                        if (p.x < 240 && p.x + w > 0 && p.y < 160 && p.y + h > 0) { ++inside; matched += on_hw(p); }
                    }
                    if (inside && matched == inside)
                        for (const auto& p : late) {
                            const int w = kW[p.shape][p.size], h = kH[p.shape][p.size];
                            if (p.x < 240 && p.x + w > 0 && p.y < 160 && p.y + h > 0) continue;   // the hardware's part
                            if (p.x >= 240 + 192 || p.x + w <= -192 || p.y >= 160 + 160 || p.y + h <= -160) continue;
                            if (on_hw(p)) continue;
                            pieces.push_back(p);
                            if (debug) std::fprintf(stderr, "[mother3:obj] visible obj%d piece off the native screen drawn from its frame\n", a.id);
                        }
                }
                continue;
            }
            if (!phase_known) continue;
            const unsigned c8 = m.u8(a.o + 0xC8), cb = m.u8(a.o + 0xCB), cd = m.u8(a.o + 0xCD);
            // (round 31c, slot 1; the user) Room 32's boat (sprite 26c) has +0xCD bit 1 set:
            // with both its 64x64 pieces off the native screen the guest
            // draws none and the boat vanished from the margins. Such an
            // actor is drawn from the record the guest emitted (+0x1C, sheet
            // +0x20) as it is, never from its animation.
            // MOTHER3_WS_CD2_RECORD=0: skipped as before.
            static const bool cd2_on = env_on("MOTHER3_WS_CD2_RECORD");
            const bool cd2 = (cd & 2) != 0 && cd2_on;
            if (push_icon(i, a.sx + delta_x, a.sy + delta_y, pieces)) continue;
            if ((c8 & 0x10) || (cb & 8) || ((cd & 2) && !cd2) || m.u32(a.o + 0x3C) || mirror_cover_hidden(m, sprite))
                continue;
            const std::uint32_t frame = m.u32(a.o + 0x1C), sheet = m.u32(a.o + 0x20);
            const unsigned bank = (m.u8(a.o + 0xCA) >> 5) & 3;
            AnimSeq s;
            const char* late_why = nullptr;
            if (!in_rom(frame) || !m.bytes(frame, 2)) late_why = "late-frame";
            else if (!in_rom(sheet)) late_why = "late-sheet";
            else if (cd2) late_why = m.u16(frame) >= 1 && m.u16(frame) <= 8 ? nullptr : "late-record";
            else if (!anim_seq(m, sprite, bank, anim, &s) || !s.count) late_why = "late-seq";
            else {
                bool current = false;
                for (unsigned back : {0u, 1u, 2u, 3u, 4u}) {
                    const unsigned cc = guest_counter >= back ? guest_counter - back : 0;
                    if (frame_ptr(m, s.frames, anim_frame_index(m, s, s.total && cc >= s.total ? 0 : cc)) == frame) {
                        current = true;
                        break;
                    }
                }
                if (!current) late_why = "late-stale";
            }
            late.clear();
            RomFrame lf;
            if (!late_why) {
                lf.frame = frame; lf.sheet = sheet;
            } else {
                // No usable record (round 14, room 453: a Clayman rising in
                // the machine's top chamber, +0x1C still 0 on the frame its
                // anchor entered the native rect while all of it was above;
                // it vanished from the top margin for that frame): drawn
                // like the frame before, from its animation (as culled).
                unsigned next = 0;
                const char* why = rom_frame(a, anim, guest_counter, &next, &lf);
                if (why) {
                    if (debug) std::fprintf(stderr, "[mother3:obj] culled obj%d skipped: %s, %s\n", a.id, late_why, why);
                    continue;
                }
            }
            push_rom(i, lf, a.sx + delta_x, a.sy + delta_y, a.prio, late);
            bool native = false;
            for (const auto& p : late)
                native |= p.x < 240 && p.x + kW[p.shape][p.size] > 0 && p.y < 160 && p.y + kH[p.shape][p.size] > 0;
            if (native) {
                // The hand-over frame of an actor that walks (falls) from the
                // margins into the native picture: the guest stops culling it
                // once its box meets the native rect, so its first frame record
                // always reaches it, and its entries reach the screen a frame
                // later. Skipping it blinked the actor out of the margins for
                // exactly that frame (round 16: r207 boar 295, r348 follower
                // 77, r051 Pigmask 92, r231 fish 518, r033/r035 falling kids).
                // When the output showed it on the frame before, a step away,
                // its margin part (and the rows BG0 covers natively, below) is
                // drawn now; it is kept out of the continuity history (that
                // frame still reads "no pieces", as before) and appended just
                // before rasterising unless a copy presents the actor. Any other
                // actor (put or shown there from out of view) stays skipped.
                const auto& pv = pres_[std::size_t(a.id)];
                const bool handover = pv.valid && pv.placed && pv.vis && pv.sprite == sprite &&
                                      pv.room == m.u16(kCurRoom) &&
                                      std::abs(m.s16(a.o) - pv.fx16) <= kGuardWalkStep16 &&
                                      std::abs(m.s16(a.o + 2) - pv.fy16) <= kGuardWalkStep16;
                if (!handover) { skip(a.id, "late-native"); late_skip.set(std::size_t(a.id)); continue; }
                if (debug) std::fprintf(stderr, "[mother3:obj] visible obj%d not in OAM yet: hand-over, margin part drawn\n", a.id);
                late_native.insert(late_native.end(), late.begin(), late.end());
                continue;
            }
            if (debug) std::fprintf(stderr, "[mother3:obj] visible obj%d not in OAM yet: drawn from its frame\n", a.id);
            pieces.insert(pieces.end(), late.begin(), late.end());
            continue;
        }
        ++stats_.culled;
        stats_.staged += a.staged;
        if (a.staged && debug) std::fprintf(stderr, "[mother3:obj] culled obj%d staged (anim %u)\n", a.id, anim);
        if (a.prio_replaced && debug)
            std::fprintf(stderr, "[mother3:obj] culled obj%d priority %u/%u/%u (stored %u/%u/%u)\n", a.id, a.prio.b8,
                         a.prio.b9, a.prio.ba, m.u8(a.o + 0xB8), m.u8(a.o + 0xB9), m.u8(a.o + 0xBA));
        // (round 51, room 99: the needle, sprite 0x1E0, gone for one frame as
        // the camera climbs) Hidden by its own cull box while the default box
        // is on the native camera: with its feet still behind the top letterbox
        // bar nothing of it is due in the native picture, and the copy may
        // cover the rows behind the bar. MOTHER3_WS_CULL_UNDER_BAR=0: left out.
        const std::size_t body_first = pieces.size();
        bool under_bar = false;
        if (special_cull_may_hide(m, a.o, cam_x, cam_y, (room_flags & 0x30) != 0)) {
            static const bool under_on = env_on("MOTHER3_WS_CULL_UNDER_BAR");
            under_bar = under_on && phase_known && last_cover_top_ > 0 && a.sy + delta_y <= last_cover_top_;
            if (!under_bar) { skip(a.id, "special-cull"); continue; }
        }
        if (phase_known && push_icon(i, a.sx + delta_x, a.sy + delta_y, pieces)) continue;
        RomFrame f;
        unsigned next = st.counter;
        // (round 28, user slot 1, room 453) a culled walker that is moving
        // loops its walk: the clay men leaving the capsules walk down the
        // margins for ~200 frames, past the end of their walk sequence, whose
        // hold-the-last-frame flags (+0xBF bit 7 / +0xCC bit 3) froze them in
        // one pose while they slid on ("param a animacao de andar"). The guest
        // restarts such a walk on its next step command; culled, it steps none.
        // MOTHER3_WS_CULL_LOOP=0: held as before.
        bool moving = false;
        {
            static const bool loop_on = [] { const char* e = std::getenv("MOTHER3_WS_CULL_LOOP"); return !(e && *e == '0'); }();
            auto& ph = phase_[std::size_t(a.id)];
            const int y16 = m.s16(a.o + 2);
            moving = loop_on && ph.have_x && (anim & 8) && (m.s16(a.o) != ph.x16 || y16 != ph.y16);
            ph.y16 = y16;
        }
        // (round 33, slot 7; the user) a
        // culled actor in its walk animation that stands still (3+ frames, a
        // slow walker's half steps are no stop) is drawn standing: the guest
        // animates nothing culled, our counter made it tread on the spot (room
        // 348: the party put in the right margin, still for 30 frames of the
        // fade-in before walking in), and a held walk frame stood mid-stride.
        // MOTHER3_WS_CULL_TREAD=0: off.
        bool tread_still = false;
        {
            static const bool tread_on = env_on("MOTHER3_WS_CULL_TREAD");
            static std::array<int, 25> still_n{};
            static std::array<int, 25> still_x{}, still_y{};
            static std::array<std::uint32_t, 25> still_f{};
            const std::size_t k = std::size_t(a.id);
            const int sx16 = m.s16(a.o), sy16 = m.s16(a.o + 2);
            if (still_f[k] != std::uint32_t(frame_counter)) {
                still_n[k] = (sx16 == still_x[k] && sy16 == still_y[k]) ? still_n[k] + 1 : 0;
                still_x[k] = sx16; still_y[k] = sy16; still_f[k] = std::uint32_t(frame_counter);
            }
            // (round 36, slots 4/5; the user) only a walk or run
            // of the 8-way facing stands: groups 8-15 / 24-31 with anim & 7 the
            // facing (+0xBC bits 2-4). Room 35's pig (06C, anim 107 = frame 83),
            // snake (200, anim 104 = frame 20) and barrel (0CB, anim 9, facing 0)
            // sit in still animations whose index has bit 3: drawn as anim & 7
            // they showed another frame in the margins (a pink head, an upright
            // snake, a frog) than in the native picture. Bisect: good up to the
            // round 32 install (r41q), bad from round 33's d45dc39 (r43a).
            // MOTHER3_WS_TREAD_WALK_ONLY=0: any anim with bit 3, as round 33.
            static const bool walk_only = env_on("MOTHER3_WS_TREAD_WALK_ONLY");
            const unsigned grp = anim & ~7u;
            const bool walk_anim = walk_only
                ? ((grp == 8u || grp == 24u) && (anim & 7u) == ((m.u8(a.o + 0xBC) >> 2) & 7u))
                : (anim & 8u) != 0;
            // (round 36, slot 6; the user) only while a scene runs or the screen fades
            // (gGame.mode 1, 6, 7), where round 33 needed it (rooms 349/348:
            // s7_4300/s7_4400 differ only in modes 7, 6, 1; s7_7900 only in
            // mode 1). In free play the guest stops every actor it culls, so
            // "still for 3 frames" only says "culled": room 333's cage creature
            // (obj8, sprite 18F, palette 8) idles in its walk 11 (frames
            // 37/45/37/49, a crouch, one 32x16 at dy -16); 4 frames after the
            // camera put it past the native right edge (walking left from slot 6)
            // its copy became its stand frame 1 (upright, head on the cage roof)
            // and went back to the crouch the frame the native picture took it
            // again. Free play draws the actor's own walk again, as up to round 32
            // (r41q, pixel-identical on that walk). MOTHER3_WS_TREAD_FREE=1: in free play too.
            static const bool tread_free = [] { const char* e = std::getenv("MOTHER3_WS_TREAD_FREE"); return e && *e == '1'; }();
            const unsigned gmode = m.u8(kGame);
            const bool tread_time = tread_free || gmode == 1u || gmode == 6u || gmode == 7u;
            tread_still = tread_on && tread_time && walk_anim && still_n[k] >= 3;
        }
        const char* why = tread_still ? rom_frame(a, anim & 7u, 0, &next, &f, false) : "-";
        if (why) why = rom_frame(a, anim, st.counter, &next, &f, moving);
        if (tread_still) next = st.counter;   // its walk resumes where it was
        const bool stepped = !why || !std::strcmp(why, "frame") || !std::strcmp(why, "sheet");
        {
            static const int cull_dbg = [] { const char* e = std::getenv("MOTHER3_WS_CULL_DEBUG"); return e ? std::atoi(e) : -1; }();
            if (cull_dbg == a.id) {
                AnimSeq sq;
                const bool ok = anim_seq(m, sprite, anim_bank(m, a.o, anim), anim, &sq);
                std::fprintf(stderr, "[mother3:cull] obj%d anim %u counter %u next %u total %u count %u ok %d speed %d bf %02x cc %02x ca %02x frozen %d moving %d why %s frame=%u\n",
                             a.id, anim, unsigned(st.counter), next, ok ? unsigned(sq.total) : 0u, ok ? unsigned(sq.count) : 0u, ok ? 1 : 0,
                             int(static_cast<std::int8_t>(m.u8(a.o + 0x8E))), m.u8(a.o + 0xBF), m.u8(a.o + 0xCC), m.u8(a.o + 0xCA),
                             anim_frozen ? 1 : 0, moving ? 1 : 0, why ? why : "-", unsigned(frame_counter));
            }
        }
        // (round 19) A walker the guest culls keeps its animation counter frozen
        // and restarts it from there (+1) on the frame it stops culling it: the
        // walk the margins draw (our counter) is steered, one tick per frame, to
        // be at that very place in the cycle when the guest takes over (room 654:
        // the Pigmask stepped twice on the same foot there). The guest stops
        // culling when its box (feet x +- w/2, +0x14) meets the screen
        // (sub_080357D0); the frames left follow from its step.
        {
            auto& ph = phase_[std::size_t(a.id)];
            const int x16 = m.s16(a.o);
            const int vx16 = ph.have_x ? x16 - ph.x16 : 0;
            ph.x16 = x16;
            ph.have_x = true;
            static const bool steer_on = [] { const char* e = std::getenv("MOTHER3_WS_CYCLE"); return !(e && *e == '0'); }();
            AnimSeq sq;
            if (steer_on && stepped && (anim & 8) && vx16 && !anim_frozen &&
                anim_seq(m, sprite, anim_bank(m, a.o, anim), anim, &sq) && sq.total >= 2) {
                const int half = m.u16(a.o + 0x14) / 2;
                const int fx = x16 >> 4;
                int k = -1;
                // (round 25, slot 2) frames until shown counted from the sub-pixel
                // feet (shown once fx + half >= cam_x: the man, cam 768, half 16,
                // 751 culled, 752 shown; the old count said 17, it was 15).
                // MOTHER3_WS_STEER_EXACT=0: the old count.
                static const bool steer_exact = env_on("MOTHER3_WS_STEER_EXACT");
                if (!steer_exact) {
                    if (vx16 < 0 && fx - half >= cam_x + 240) k = ((fx - half) - (cam_x + 240)) * 16 / -vx16 + 1;
                    else if (vx16 > 0 && fx + half <= cam_x) k = (cam_x - (fx + half)) * 16 / vx16 + 1;
                } else if (vx16 > 0 && fx + half < cam_x) {
                    k = ((cam_x - half) * 16 - x16 + vx16 - 1) / vx16;
                } else if (vx16 < 0 && fx - half >= cam_x + 240) {
                    const int L = (cam_x + 240 + half) * 16 - 1;
                    k = (x16 - L + -vx16 - 1) / -vx16;
                }
                if (k >= 0 && k < 120) {
                    const unsigned T = sq.total;
                    const unsigned target = (unsigned(guest_counter) + 1u + T * 8u - unsigned(k) % T) % T;
                    const unsigned d = (target + T - next % T) % T;
                    if (debug)
                        std::fprintf(stderr, "[mother3:obj] steer culled obj%d k %d target %u next %u d %u frame=%u\n", a.id, k, target,
                                     next % T, d, unsigned(frame_counter));
                    // (round 25, slot 2) the ticks to make up are spread over the
                    // frames left (on consecutive frames the man's first stride was
                    // held 15 frames while he slid); every frame only when k <= n.
                    // MOTHER3_WS_STEER_SPREAD=0: every frame.
                    static const bool steer_spread = env_on("MOTHER3_WS_STEER_SPREAD");
                    if (d) {
                        const unsigned n = d <= T / 2 ? d : T - d;
                        const std::uint32_t now = std::uint32_t(frame_counter);
                        if (!steer_spread || unsigned(k) <= n || now - st.fix_frame >= unsigned(k) / n) {
                            next = d <= T / 2 ? next + 1u : st.counter;   // one tick ahead, or held
                            st.fix_frame = now;
                        }
                    }
                }
            }
        }
        if (stepped) st.counter = static_cast<std::uint16_t>(next);
        if (!why && !phase_known) why = "phase";
        if (why) { skip(a.id, why); continue; }
        push_rom(i, f, a.sx + delta_x, a.sy + delta_y, a.prio, pieces);
        if (under_bar)
            for (std::size_t k = body_first; k < pieces.size(); ++k) pieces[k].presented = true;
    }
    // Looks of this frame's actors (Look in the header): the guard pass below
    // reads the frame before's (looks_) and then keeps these.
    std::array<Look, 25> look_now{};
    for (int i = 0; i < actor_count; ++i) {
        const auto& a = actors[i];
        if (a.virt || a.staged || a.parked) continue;
        const unsigned sprite = m.u16(a.o + 0x88);
        const unsigned c8 = m.u8(a.o + 0xC8), cb = m.u8(a.o + 0xCB), cd = m.u8(a.o + 0xCD);
        if ((c8 & 0x10) || (cb & 8) || (cd & 2) || m.u32(a.o + 0x3C) || mirror_cover_hidden(m, sprite)) continue;
        Look L;
        L.sprite = static_cast<std::uint16_t>(sprite);
        L.anim = static_cast<std::uint8_t>(a.anim);
        L.bank = static_cast<std::uint8_t>(anim_bank(m, a.o, a.anim));
        L.counter = anim_[std::size_t(a.id)].counter;
        L.speed = static_cast<std::int8_t>(m.u8(a.o + 0x8E));
        L.hold = (m.u8(a.o + 0xBF) & 0x80) || (m.u8(a.o + 0xCC) & 8);
        L.paused = (m.u8(a.o + 0xCA) & 0x10) != 0;
        L.sheet0 = m.u32(a.o + 0x24);
        AnimSeq s;
        if (!anim_seq(m, sprite, L.bank, L.anim, &s) || (!s.count && L.bank == 0)) continue;
        if (!in_rom(L.bank == 0 ? L.sheet0 : blob_entry(m, kSheetBanks[L.bank], sprite))) continue;
        L.ox16 = m.s16(a.o + 4);
        L.oy16 = m.s16(a.o + 6) + m.s16(a.o + 0xB6);
        L.b8 = static_cast<std::uint8_t>(a.prio.b8); L.b9 = static_cast<std::uint8_t>(a.prio.b9);
        L.ba = static_cast<std::uint8_t>(a.prio.ba);
        L.order = rank[i];
        const auto* pal = m.pal + 0x200 + (a.palette & 15) * 32;
        for (int k = 0; k < 16; ++k) L.pal[std::size_t(k)] = static_cast<std::uint16_t>(pal[2 * k] | (pal[2 * k + 1] << 8));
        L.palnum = static_cast<std::uint8_t>(a.palette & 15);
        const unsigned c7 = m.u8(a.o + 0xC7), mode = (m.u8(a.o + 0xC9) >> 1) & 3;
        L.shadow = !((c7 & 2) || mode == 3 || (m.u8(m.u32(a.o + 0x18)) & 0x80));
        L.shadow_mode = static_cast<std::uint8_t>(mode);
        L.shadow_dy = a.shadow_y - a.sy;
        L.ok = true;
        look_now[std::size_t(a.id)] = L;
    }

    // ---- shadows (sub_08032824): template from gSomeBlend, tiles resident at 0x3C0+
    std::array<bool, 128> shadow_claimed{};
    // Shadow pieces of actor i at (sx, sy) (native-relative, phase included);
    // bind: a visible actor's hardware shadow entry is looked up and used.
    auto push_shadow = [&](int i, int sx, int sy, ActorPriority prio, bool bind) {
        const auto& a = actors[i];
        const unsigned c7 = m.u8(a.o + 0xC7), mode = (m.u8(a.o + 0xC9) >> 1) & 3;
        if ((c7 & 2) || mode == 3 || (m.u8(m.u32(a.o + 0x18)) & 0x80)) return;
        const std::uint32_t tmpl = m.u32(kSomeBlend + (mode == 1 ? 0x121A8 : 0x121AC));
        if (!m.bytes(tmpl, 2)) return;
        const unsigned count = std::min<unsigned>(m.u16(tmpl), 4);
        for (unsigned n = 0; n < count; ++n) {
            const std::uint32_t q = tmpl + 2 + 6 * n;
            if (!m.bytes(q, 6)) break;
            Piece p;
            p.shape = int(m.u8(q + 1) >> 6);
            const unsigned b3 = m.u8(q + 3);
            p.size = int(b3 >> 6);
            if (p.shape >= 3) continue;
            p.hflip = (b3 & 0x10) != 0; p.vflip = (b3 & 0x20) != 0;
            p.x = sx + static_cast<std::int8_t>(m.u8(q + 2));
            p.y = sy + static_cast<std::int8_t>(m.u8(q));
            p.priority = int(prio.b8 & 3);
            p.palette = 0;
            p.order = 127;
            p.kind = 2; p.owner = a.id;
            p.tile = (m.u16(q + 4) & 0x3FF) + 0x3C0;
            if (bind) {
                ++stats_.shadow_checks;
                int found = -1, best = 1 << 30, fx = 0, fy = 0;
                for (int k = 0; k < 128; ++k) {
                    if (shadow_claimed[k]) continue;
                    const auto* e = m.oam + k * 8;
                    const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                    if ((a0 & 0x300) == 0x200 || (a2 & 0x3FF) != p.tile) continue;
                    const int hx = unwrap(int(a1 & 511), p.x, 512), hy = unwrap(int(a0 & 255), p.y, 256);
                    const int dist = std::abs(hx - p.x) + std::abs(hy - p.y);
                    if (std::abs(hx - p.x) <= 4 && std::abs(hy - p.y) <= 4 && dist < best) {
                        best = dist; found = k; fx = hx; fy = hy;
                    }
                }
                // Not where RAM puts it, but the body was bound far from there:
                // the frame of a jump (RAM holds the new spot, the displayed
                // OAM still the old one, see the deferred jump below). The
                // hardware shadow is then under the bound body; anything else
                // is left out. Before, the shadow was drawn for that one frame
                // at the new spot while the body stood at the old one (bugs5
                // K8 follow-up, slot5: a shadow flashed at each villager's
                // destination in the left margin).
                bool far_body = false;
                if (found < 0 && !a.unbound) {
                    int bx0 = 1 << 20, by0 = 1 << 20, bx1 = -(1 << 20), by1 = -(1 << 20);
                    for (const auto& q : pieces) {
                        if (q.kind != 0 || q.owner != a.id) continue;
                        bx0 = std::min(bx0, q.x); by0 = std::min(by0, q.y);
                        bx1 = std::max(bx1, q.x + piece_w(q)); by1 = std::max(by1, q.y + piece_h(q));
                    }
                    const int pw = kW[p.shape][p.size], ph = kH[p.shape][p.size];
                    if (bx0 < bx1 && (p.x + pw < bx0 - 8 || p.x > bx1 + 8 || p.y + ph < by0 - 8 || p.y > by1 + 8)) {
                        far_body = true;
                        for (int k = 0; k < 128; ++k) {
                            if (shadow_claimed[k]) continue;
                            const auto* e = m.oam + k * 8;
                            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                            if ((a0 & 0x300) == 0x200 || (a2 & 0x3FF) != p.tile) continue;
                            const int hx = unwrap(int(a1 & 511), (bx0 + bx1) / 2, 512), hy = unwrap(int(a0 & 255), by1, 256);
                            if (hx + pw < bx0 - 4 || hx > bx1 + 4 || hy < by1 - 16 || hy > by1 + 8) continue;
                            const int dist = std::abs(hx + pw / 2 - (bx0 + bx1) / 2) + std::abs(hy - by1);
                            if (dist < best) { best = dist; found = k; fx = hx; fy = hy; }
                        }
                    }
                }
                if (found >= 0) {
                    shadow_claimed[found] = true;
                    world_oam_.set(std::size_t(found));  // HUD veto (HudView)
                    ++stats_.shadow_matches;
                    stats_.shadow_exact += best == 0;
                    if ((best || far_body) && debug)
                        std::fprintf(stderr, "[mother3:obj] shadow off obj%d pred=%d,%d hw=%d,%d%s\n", a.id, p.x, p.y, fx, fy,
                                     far_body ? " (under the body: jump frame)" : "");
                    p.x = fx; p.y = fy;
                    p.oam = found;
                } else if (far_body) {
                    if (debug)
                        std::fprintf(stderr, "[mother3:obj] shadow left out obj%d pred=%d,%d: away from its body\n", a.id, p.x,
                                     p.y);
                    continue;
                } else if (late_skip.test(std::size_t(a.id))) {
                    // Its body is left out this frame (late-native): no shadow
                    // without it (round 17, slot 4 f78: two shadows on the grass
                    // with nobody on them for a frame).
                    continue;
                } else if (debug) {
                    std::fprintf(stderr, "[mother3:obj] shadow unbound obj%d pred=%d,%d tile=%#x\n", a.id, p.x, p.y, p.tile);
                }
            }
            pieces.push_back(p);
        }
    };
    // Culled actors: RAM position + camera phase (that is exactly where a
    // visible actor's hardware shadow sits when it is not itself moving).
    // Visible actors: bind the hardware shadow entry (same tile, nearest
    // within 4px) and use its published position, so the margin part of
    // the shadow follows the body even on the actor's own step frames.
    if (phase_known) for (int i = 0; i < actor_count; ++i)
        push_shadow(i, actors[i].sx + delta_x, actors[i].shadow_y + delta_y, actors[i].prio, !actors[i].culled);

    // ---- gift boxes (sub_08030B70): shared per-type descriptors, resident tiles
    // Every box (visible or culled) is drawn from its type descriptor: boxes
    // of one type share their VRAM tiles, so OAM binding would be ambiguous.
    if (phase_known) for (int j = 0; j < box_count; ++j) {
        const auto& b = boxes[j];
        if (b.hidden) continue;                  // kHiddenBoxes: never in the margins
        const std::uint32_t desc = b.desc;
        const unsigned layer = b.layer;
        const std::uint32_t frame = m.u32(desc + 0x20);
        if (!m.bytes(frame, 2)) continue;
        unsigned tile = m.u16(desc + 0x34);
        const int sx = b.sx + delta_x, sy = b.sy + delta_y;
        const unsigned count = std::min<unsigned>(m.u16(frame), 8);
        for (unsigned n = 0; n < count; ++n) {
            const std::uint32_t q = frame + 2 + 6 * n;
            if (!m.bytes(q, 6)) break;
            Piece p;
            p.shape = int(m.u8(q + 1) >> 6);
            const unsigned b3 = m.u8(q + 3);
            p.size = int(b3 >> 6);
            if (p.shape >= 3) break;
            p.hflip = (b3 & 0x10) != 0; p.vflip = (b3 & 0x20) != 0;
            p.x = sx + static_cast<std::int8_t>(m.u8(q + 2));
            p.y = sy + static_cast<std::int8_t>(m.u8(q));
            p.priority = int(3 - layer) & 3;
            p.palette = m.u8(desc + 0x2E) & 15;
            p.order = box_rank[j];
            p.kind = 3; p.owner = j;
            p.tile = tile;
            tile += unsigned(kW[p.shape][p.size] / 8 * (kH[p.shape][p.size] / 8));
            if (b.from_rom) {
                p.from_rom = true;
                p.rom = m.u32(desc + 0x24) + (m.u16(q + 4) & 0x3FFu) * 32;
                if (!m.bytes(p.rom, std::size_t(kW[p.shape][p.size]) * kH[p.shape][p.size] / 2)) continue;
            }
            pieces.push_back(p);
        }
    }

    // ---- margin actor continuity (host presentation only; docs "Margin actor continuity")
    // Natively a scripted actor that walks out of the picture and stops, or
    // that the script moves between two off-screen spots, is never seen
    // doing it; the margins show both. Two overrides of the margin copy, in
    // script mode (gGame.mode 1) only, for actors whose real pieces are known
    // this frame (bound hardware pieces, or ROM pieces of a culled actor):
    //  * EXIT CONTINUATION: the actor ran straight (>= kRunFrames frames of
    //    one nonzero step, >= 32 px), was natively seen during that run, stops
    //    natively unseen while its margin copy is inside the output, and the
    //    run leads out of the native rect (its overlap shrinks to nothing
    //    within kLeaveFrames). The copy keeps the run's step and animation
    //    until it has left the output, then stays hidden there (also when the
    //    camera turns back). Released when the guest moves the actor (a step
    //    along the run once the copy is where the actor is; any other step:
    //    the copy walks back to meet it, as after a jump), when it is
    //    natively seen, when the script ends with the actor outside the
    //    output, or on a room change. Once the copy has left the output the
    //    actor is GONE: it stays out of view in any mode and through frames
    //    without history (lag frames, frames it is not drawn) until it is
    //    natively seen, walks toward the native picture (the copy walks back
    //    in to meet it), is put elsewhere by a jump, or the room changes.
    //  * TELEPORT SMOOTHING: the actor jumps (> 8 px in one frame) from a spot
    //    the margins showed (or from a natively seen spot: the walk then
    //    starts where the way leaves the natively seen area) to a natively
    //    unseen spot inside the output at most 96 px away, in script mode or
    //    on the frame the script ends (a return to its spot). The copy walks
    //    from the old spot (8-way walk animation of the actor's own walk
    //    group) to meet the real path where the native picture would first
    //    show it, at most 3 px per frame; a standing target is walked to at
    //    the actor's own pace (its last run) or 1 px per frame, faster if the
    //    moving camera would show the copy first. The walk then finishes in
    //    any mode. It never enters the natively seen area (aborted: drawn at
    //    its real place, like any longer jump). Up to 256 px when the whole
    //    straight way is unseen and in the output. A jump of an actor the
    //    guest still draws is decided a frame later (its pieces are the old
    //    OAM on the jump frame). The way to a standing spot is a ROUTE of
    //    axis-aligned legs like the game's own walks (an L, maybe after a
    //    short diagonal step), chosen to keep clear of blocking map cells and
    //    other actors and to arrive facing the way the actor then stands; a
    //    walk from a spot across the native edge starts on that spot.
    //  * WARPED: an actor walking in the margins (or an exit copy still in
    //    the output) that the script puts out of the output keeps walking
    //    there as an exit copy until it has left the output.
    //  * SCRIPTED ENTRANCE: the event script's upcoming commands walk an actor
    //    that stands natively unseen (and is not shown in the margins, or was
    //    just put there by a jump) into the native picture (walk cue, see
    //    script_walk_cues). Natively it waits out of view; the copy is kept
    //    beyond the output edge on the line of the walk's first leg and walks
    //    in at the walk's speed to stand on the spot on the last frame before
    //    the walk command (or before the moving camera would show the actor
    //    natively), where the real actor takes over. Released when it is
    //    natively seen or put elsewhere; an unforeseen move or the end of the
    //    script with the copy still behind: it walks on to meet the actor.
    // An exit copy, and an actor with a script-fixed priority on the run an
    // exit would carry on (LEAVING), take the map cell's priority in the
    // margins (the fixed one belongs to the scripted walk).
    // A presented actor's own hardware entries are left out of the expanded
    // render (suppressed()): natively they are unseen, but the HUD layout
    // shows the world under the letterbox box rows, where they would double.
    const Cover cover = bg0_cover(m);
    stats_.cover_rows = int(cover.rows.count());
    // (round 20) the letterbox box lifted (fewer covered rows than last frame)
    const bool cover_lifted = int(cover.rows.count()) < last_cover_rows_;
    last_cover_rows_ = int(cover.rows.count());
    last_cover_top_ = 0;
    while (last_cover_top_ < 160 && cover.rows[std::size_t(last_cover_top_)]) ++last_cover_top_;
    const bool script = m.u8(kGame) == 1;
    const unsigned room = m.u16(kCurRoom);
    // (round 22, slot 1) The Drago Plateau at night, end of chapter 3 (room
    // 88): while the Draco (sprite 0x20D) is shown, it throws Pigmasks and
    // Fassad far away (hidden flights of 3-5 px per frame ending on spots the
    // margins show) and its child changes pose on its back (a 16 px step). No
    // copy walks over to the landing spot or runs on out of the output: the
    // margins show what the game does (the user). MOTHER3_WS_DRACO=0: off.
    {
        static const bool draco_on = [] { const char* e = std::getenv("MOTHER3_WS_DRACO"); return !(e && *e == '0'); }();
        draco_scene_ = false;
        if (draco_on && room == 88 && script)
            for (int id = 5; id < 25 && !draco_scene_; ++id) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                draco_scene_ = m.u16(o + 0x88) == 0x20D && (m.u8(o + 0xBC) & 1);
            }
    }
    // History needs consecutive guest frames: the counter + 1, or + 2 (one
    // guest frame went by without this view being prepared, e.g. a frame of
    // a dialogue page turn: the steps then read 2v, which the run logic
    // takes). The counter unchanged since the last hook: no guest frame ran
    // to its end (a lag frame, e.g. other page turns); the actors took no
    // step, so the history is kept and every override is presented where it
    // was. Before, both reset every track, and an actor whose exit copy had
    // left the output was drawn again where it stood (user bug A: after the
    // cockroach battle, lag frames during Alec's dialogue; slot3: lag frame at
    // counter 1223, then 1226 -> 1228 and 1231 -> 1233). Any other counter
    // (state load, room load): no history, no override, except that an actor
    // whose exit copy left the output stays out of view if it is back on the
    // same spot (checked per actor).
    const bool repeat = have_counter_ && frame_counter == last_counter_;
    const bool contiguous = have_counter_ && (repeat || frame_counter - last_counter_ - 1u <= 1u);
    if (!repeat)
        reopen_age_ = have_counter_ && frame_counter - last_counter_ > 20u && room == guard_room_ ? 0 : std::min(reopen_age_ + 1, 99);
    if (debug && contiguous && frame_counter != last_counter_ + 1)
        std::fprintf(stderr, "[mother3:obj] continuity counter %u -> %u (%s, history kept)\n", unsigned(last_counter_),
                     unsigned(frame_counter), repeat ? "lag frame" : "frame not seen");
    if (!contiguous) {
        int kept = 0;
        for (auto& t : tracks_) {
            if (t.valid && t.mode == Track::kExit && t.hidden) { t.absent = true; ++kept; }
            else t = Track{};
        }
        if (debug || kept)
            std::fprintf(stderr, "[mother3:obj] continuity history reset (counter %u -> %u, %d gone kept)\n",
                         have_counter_ ? unsigned(last_counter_) : 0u, unsigned(frame_counter), kept);
    }
    const bool was_script = last_script_;
    if (!repeat) {
        last_script_ = script;
        script_ago_ = script ? 0 : std::min(script_ago_ + 1, 1000);
    }
    last_counter_ = frame_counter;
    have_counter_ = true;
    // (round 21, slot 2) The door a door exit opens: dark from when the copy's
    // feet come within open_lead px of the floor on the door's column; once
    // it went in, close_tail more frames. Called each frame the exit runs.
    static const bool door_dark_on = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_DARK"); return !(e && *e == '0'); }();
    door_open_.running = false;
    auto door_note = [&](const DoorExit& de, int id, int qx16, int qy16, bool in) {
        if (!door_dark_on) return;
        door_open_.running = true;
        if (!door_open_.on && (qx16 >> 4) == de.door_x && (qy16 >> 4) - de.door_floor <= de.open_lead) {
            door_open_ = {};
            door_open_.on = door_open_.running = true;
            door_open_.room = int(room);
            door_open_.id = id;
            door_open_.x0 = de.rx0; door_open_.y0 = de.ry0; door_open_.x1 = de.rx1; door_open_.y1 = de.ry1;
            std::fprintf(stderr, "[mother3:obj] door %d,%d opens (obj%d) frame=%u\n", de.door_x, de.door_floor, id,
                         unsigned(frame_counter));
        }
        if (in && door_open_.on && door_open_.tail < 0) door_open_.tail = de.close_tail;
    };
    // Camera velocity (1/16 px per frame) over the last guest frames.
    if (!contiguous) cam_count_ = 0;
    int cam_vx16 = 0, cam_vy16 = 0;
    // A camera cut (a jump of more than 48 px in one frame): what enters or
    // leaves the output on it is the cut, not an actor's pop-in or vanish.
    bool cam_cut = false;
    if (!repeat && cam_count_ > 0) {
        const auto& last = cam_hist_[std::size_t((cam_head_ + 7) % 8)];
        cam_cut = std::abs(cam_x - last[0]) > 48 || std::abs(cam_y - last[1]) > 48;
    }
    if (!repeat) cut_age_ = cam_cut ? 0 : std::min(cut_age_ + 1, 99);
    // (round 18) a cut starts the velocity history again: the frames before it
    // belong to the old view (room 349: a -40,+56 cut read as a -5.7,+8 px/f pan
    // for 7 frames and put planned spots 400 px away)
    if (cam_cut) cam_count_ = 0;
    if (!repeat) {
        if (cam_count_ > 0) {
            const auto& old = cam_hist_[std::size_t((cam_head_ + 8 - cam_count_) % 8)];
            if (std::abs(cam_x - old[0]) <= 8 * cam_count_ && std::abs(cam_y - old[1]) <= 8 * cam_count_) {
                cam_vx16 = (cam_x - old[0]) * 16 / cam_count_;
                cam_vy16 = (cam_y - old[1]) * 16 / cam_count_;
            }
        }
        cam_hist_[std::size_t(cam_head_)] = {cam_x, cam_y};
        cam_head_ = (cam_head_ + 1) % 8;
        cam_count_ = std::min(cam_count_ + 1, 7);
    }
    auto piece_seen = [&](const Piece& p) {
        const int w = piece_w(p), h = piece_h(p);
        const int x0 = std::max(p.x, 0), x1 = std::min(p.x + w, 240);
        const int y0 = std::max(p.y, 0), y1 = std::min(p.y + h, 160);
        for (int y = y0; y < y1; ++y) {
            if (cover.rows.test(std::size_t(y)) && p.priority > cover.prio) continue;
            for (int x = x0; x < x1; ++x)
                if (piece_index(m, p, x - p.x, y - p.y)) return true;
        }
        return false;
    };
    // Box test against the natively seen area (native rect minus covered rows).
    auto box_seen = [&](int x0, int y0, int x1, int y1, int prio) {
        x0 = std::max(x0, 0); x1 = std::min(x1, 240); y0 = std::max(y0, 0); y1 = std::min(y1, 160);
        if (x0 >= x1) return false;
        for (int y = y0; y < y1; ++y)
            if (!(cover.rows.test(std::size_t(y)) && prio > cover.prio)) return true;
        return false;
    };
    // Box test against the whole native rect: the HUD layout shows the world
    // on the rows BG0 covers natively (letterbox box), so a scripted entrance
    // must be over before the actor reaches any native row.
    auto box_native = [](int x0, int y0, int x1, int y1) { return x1 > 0 && x0 < 240 && y1 > 0 && y0 < 160; };
    auto in_output = [&](int x0, int y0, int x1, int y1) {
        return x1 > left_ && x0 < left_ + width_ && y1 > top_ && y0 < top_ + height_;
    };
    struct Body { bool any = false, seen = false; int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20), prio = 0; };
    std::array<Body, 25> body{};
    for (const auto& p : pieces) {
        if (p.kind > 2 || p.owner < 0 || p.owner >= 25) continue;
        auto& b = body[std::size_t(p.owner)];
        if (p.kind < 2) {
            const int w = piece_w(p), h = piece_h(p);
            if (!b.any) b.prio = p.priority;
            b.any = true;
            b.x0 = std::min(b.x0, p.x); b.y0 = std::min(b.y0, p.y);
            b.x1 = std::max(b.x1, p.x + w); b.y1 = std::max(b.y1, p.y + h);
            b.prio = std::min(b.prio, p.priority);
        }
        // A door-exit ghost (the object the game already cleared, put back
        // hidden) is never shown natively: when the player walked east during
        // Fassad's walk to the door (slot 2, round 21) the camera reached the
        // ghost's old spot and the exit was released as "seen", so the copy
        // vanished mid-floor. MOTHER3_WS_DOOR_GHOST_UNSEEN=0: old.
        static const bool ghost_unseen = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_GHOST_UNSEEN"); return !(e && *e == '0'); }();
        if (ghost_unseen && ghost_ids_.test(std::size_t(p.owner))) continue;
        if (!b.seen && piece_seen(p)) b.seen = true;
    }
    std::array<bool, 25> present{};
    for (int i = 0; i < actor_count; ++i) present[std::size_t(actors[i].id)] = true;
    for (int id = 0; id < 25; ++id) {
        auto& t = tracks_[std::size_t(id)];
        if (present[std::size_t(id)]) continue;
        // Not drawn by the guest this frame (blink, inactive): a gone actor
        // (or one waiting out of view for its entrance) keeps that state for
        // when it is drawn again on the same spot.
        if (t.valid && (t.mode == Track::kExit || t.mode == Track::kEnter) && t.hidden) t.absent = true;
        else t = Track{};
    }
    // guard: a continuity guard copy (guards_: its own animation and counter).
    struct Show { bool active = false, hidden = false, guard = false, pose = false, stand = false, no_shadow = false, native = false, route = false, anchor = false, restage = false, escort = false; int dx = 0, dy = 0; unsigned anim = 0, counter = 0; };
    std::array<Show, 25> show{};
    // Actors with a script-fixed priority that are leaving through the
    // margins (see the end of the loop): drawn with the map's priority.
    std::array<bool, 25> leaving{};
    // (cues, puts: read before the actor list, which takes the put entrances' hidden actors)
    auto dist16 = [](int dx, int dy) { return int(std::lround(std::sqrt(double(dx) * dx + double(dy) * dy))); };
    for (int i = 0; i < actor_count; ++i) {
        const auto& a = actors[i];
        auto& t = tracks_[std::size_t(a.id)];
        const auto& b = body[std::size_t(a.id)];
        // A put entrance's hidden actor stands at its put spot (Actor::virt).
        const int x16 = a.virt ? a.vx16 : m.s16(a.o), y16 = a.virt ? a.vy16 : m.s16(a.o + 2);
        const unsigned sprite = m.u16(a.o + 0x88), anim = a.virt ? a.anim : m.u8(a.o + 0x8B);
        const bool usable = b.any && !a.staged && phase_known;
        const bool now_seen = b.seen;
        const bool real_out = b.any && in_output(b.x0, b.y0, b.x1, b.y1);
        // A walk planned from the script (guard kTravel) presents this actor:
        // no continuity override of its own (fresh history afterwards).
        if (guards_[std::size_t(a.id)].kind == Guard::kTravel) { t = Track{}; continue; }
        // (round 34) a walk-to-the-put copy presents it (kPathTo)
        if (path_block_.test(std::size_t(a.id))) { t = Track{}; continue; }
        // (round 28, slot 6) an actor a re-staging walk owns (kRestageWalks): no
        // continuity of its own either (no converge / jump on the put).
        if (restage_[std::size_t(a.id)].on) { t = Track{}; continue; }
        // (round 38, slot 3) an actor a put escort walks (kPutEscorts): the same
        if (escort_.on && escort_.id == a.id) { t = Track{}; continue; }
        auto present_override = [&] {
            // Stands on its spot: the actor itself (a hidden actor of a put
            // entrance never gets there: put_place keeps eidle below 2).
            if (t.mode == Track::kEnter && t.eidle >= 2) return;
            auto& s = show[std::size_t(a.id)];
            s.active = true;
            s.dx = (t.qx16 >> 4) - (x16 >> 4);
            s.dy = (t.qy16 >> 4) - (y16 >> 4);
        };
        // A gone actor (its exit copy left the output) back after frames
        // without history: same spot, still gone; anywhere else it is not the
        // actor that left (respawned or moved while not drawn): new history.
        if (t.absent) {
            t.absent = false;
            if (x16 != t.x16 || y16 != t.y16 || t.room != room || t.sprite != sprite) t = Track{};
        }
        // Lag frame: nothing stepped; overrides stay where they were.
        if (repeat && t.valid) {
            if (t.mode != Track::kNone) present_override();
            leaving[std::size_t(a.id)] = t.leaving;
            continue;
        }
        // A gone actor (or one waiting out of view for its entrance) that
        // cannot be placed this frame (no pieces, phase unknown): it stays out
        // of view (its hardware entries are left out).
        // Also a put entrance's copy on the put frame: the actor the guest
        // draws from now on has no pieces yet (its OAM entries reach the
        // screen a frame later and it is in the native rect: "late-native"),
        // so the copy stays where it was for that frame.
        if (t.valid && (t.mode == Track::kExit || t.mode == Track::kEnter) &&
            (t.hidden || (t.mode == Track::kEnter && t.eput)) && t.room == room && t.sprite == sprite && !usable) {
            present_override();
            continue;
        }
        if (!t.valid || t.room != room || t.sprite != sprite || !usable) {
            if (t.mode != Track::kNone && debug)
                std::fprintf(stderr, "[mother3:obj] continuity obj%d reset\n", a.id);
            t = Track{};
            t.valid = usable; t.room = static_cast<std::uint16_t>(room); t.sprite = static_cast<std::uint16_t>(sprite);
            t.x16 = x16; t.y16 = y16; t.anim = static_cast<std::uint8_t>(anim); t.seen = now_seen;
            continue;
        }
        const int sx = x16 - t.x16, sy = y16 - t.y16;
        const bool moved = sx || sy;
        const bool jump = std::abs(sx) > kJump16 || std::abs(sy) > kJump16;
        const bool was_seen = t.seen;
        const auto prev_mode = t.mode;
        const int prev_qx = t.qx16, prev_qy = t.qy16;
        const bool prev_shown = t.shown;
        const unsigned real_dir = (m.u8(a.o + 0xBC) >> 2) & 7;
        // Walk group (anim & ~7) when the animation follows the 8-way facing.
        // Otherwise the group of the actor's last straight run (walk/run
        // groups are anim >= 8 in every sprite measured: 0-7 stand, 8-15
        // walk, 24-31 run); else none (the copy keeps the real animation).
        unsigned group = 0x100;
        if (moved && !jump && (anim & 7) == real_dir) group = anim & ~7u;
        else if (t.run_anim >= 8) group = t.run_anim & ~7u;
        // Continuing the step (vx, vy), the actor's body would be natively
        // seen within kHorizon frames (camera still).
        auto heads_into_view = [&](int vx, int vy) {
            if (!vx && !vy) return false;
            for (int k = 1; k <= kHorizon; ++k) {
                const int ox = (k * vx) >> 4, oy = (k * vy) >> 4;
                if (box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio)) return true;
            }
            return false;
        };
        // Scripted entrance (an actor waiting out of view for the script to
        // walk it in). Distance (px) behind the actor along (-dx, -dy) where
        // its copy is entirely outside the output (kEnterMargin beyond).
        const WalkCue& cue = cues[std::size_t(a.id)];
        // Its opaque pixel bounds (the piece boxes hold transparent columns:
        // Thomas's reaches the native rect 6 px before his pixels do).
        Body ob = b;
        if (b.any && (cue.valid || t.mode == Track::kEnter || a.virt)) {
            ob.x0 = ob.y0 = 1 << 20; ob.x1 = ob.y1 = -(1 << 20);
            for (const auto& p : pieces) {
                if (p.kind > 1 || p.owner != a.id) continue;
                const int w = piece_w(p), h = piece_h(p);
                for (int py = 0; py < h; ++py)
                    for (int px = 0; px < w; ++px)
                        if (piece_index(m, p, px, py)) {
                            ob.x0 = std::min(ob.x0, p.x + px); ob.x1 = std::max(ob.x1, p.x + px + 1);
                            ob.y0 = std::min(ob.y0, p.y + py); ob.y1 = std::max(ob.y1, p.y + py + 1);
                        }
            }
            if (ob.x0 >= ob.x1) ob = b;
        }
        auto hide_px = [&](int dx, int dy) {
            // A vertical leg through a moved letterbox bar: just behind the
            // opaque bar, no margin (round 18, rooms 20/218: a frog's copy
            // started 24 px further back beyond the output edge, arrived 17 px
            // late at its own pace and jumped when the native picture showed it).
            int cbar = 0;
            if (!dx && dy) {
                int ct = 0, cb = 0;
                while (ct < 160 && cover.rows.test(std::size_t(ct))) ++ct;
                while (cb < 160 && cover.rows.test(std::size_t(159 - cb))) ++cb;
                if (ct && cb && ct + cb < 160 && ct <= 40) cbar = ct;
            }
            int d;
            if (dx > 0) d = ob.x1 - left_;
            else if (dx < 0) d = left_ + width_ - ob.x0;
            else if (dy > 0) d = ob.y1 - (top_ + cbar);
            else d = (top_ + height_ - cbar) - ob.y0;
            return std::max(0, d) + (cbar ? 0 : kEnterMargin);
        };
        // Frames until the actor, walking the entrance leg at step16 per
        // frame from here, reaches the native rect (0: not within kHorizon).
        auto leg_seen_in = [&](int step16) {
            for (int k = 1; k <= kHorizon; ++k) {
                const int o = (k * step16) >> 4;
                if (box_native(ob.x0 + o * t.edx, ob.y0 + o * t.edy, ob.x1 + o * t.edx, ob.y1 + o * t.edy)) return k;
            }
            return 0;
        };
        // Per-frame catch-up of a copy behind an actor walking at step16: the
        // copy walks at up to twice that (at least kConvergeStep16, at most
        // kChaseStep16).
        // (Round 16c: at most kNatFast faster than the walk, not twice; the
        // user: copies at the actor's own speed.)
        auto chase_close = [](int step16) {
            const int cap = std::max(1, (step16 * 9 + 7) / 8);
            return cap - std::min(step16, cap);
        };
        // Places the copy for this frame: parked beyond the output edge, it
        // walks in at the actor's walk speed so that it stands on the spot on
        // the last frame before the walk command (exact cue), or before the
        // moving camera would show the actor natively (as for a converge); at
        // most kConvergeStep16 per frame, never backwards once in the output.
        auto enter_place = [&] {
            const int hide16 = hide_px(t.edx, t.edy) * 16;
            long long target = hide16;
            int dx = 0, dy = 0, len = 0;
            const bool exact = cue.valid && cue.exact && cue_leg(cue, x16 >> 4, y16 >> 4, &dx, &dy, &len) &&
                               dx == t.edx && dy == t.edy;
            if (exact) target = std::min<long long>(target, (long long)cue.wait * t.ev16);
            // Without an exact cue the walk may start any time: the copy then
            // stands on the spot kEnterSlack frames before the camera would
            // show the actor (it would not catch up with an early walk).
            if (cam_vx16 || cam_vy16)
                for (int k = 1; k <= kHorizon; ++k) {
                    const int ox = -((k * cam_vx16) >> 4), oy = -((k * cam_vy16) >> 4);
                    if (!box_native(ob.x0 + ox, ob.y0 + oy, ob.x1 + ox, ob.y1 + oy)) continue;
                    target = std::min<long long>(target, (long long)std::max(0, k - 1 - (exact ? 0 : kEnterSlack)) * t.ev16);
                    break;
                }
            // A parked copy (not walking in yet) stays at the output edge as it
            // moves (the camera scrolls the spot into the output).
            const int prev = t.edist16 >= t.ehide16 ? hide16 : std::min(t.edist16, hide16);
            t.ehide16 = hide16;
            // Without an exact cue, a walk starting now must still be caught
            // up with (the chase, below) before the native picture shows the
            // actor; once that is no longer possible, the copy walks in to the
            // spot at the walk's speed and waits there.
            if (!exact) {
                const int T = leg_seen_in(t.ev16);
                // An exact cue gone: the walk command has run, the step is next.
                if (t.eexact || (T && (long long)chase_close(t.ev16) * (T - 1) < prev))
                    target = std::min<long long>(target, std::max(0, prev - t.ev16));
            }
            t.eexact = exact;
            const int next = std::min(prev, int(std::max<long long>(target, prev - std::max(1, (t.ev16 * 9 + 7) / 8))));
            const unsigned f = facing(t.edx, t.edy);
            if (debug)
                std::fprintf(stderr, "[mother3:obj] continuity obj%d entrance dist %d -> %d (target %lld, hide %d%s) frame=%u\n",
                             a.id, prev >> 4, next >> 4, target >> 4, hide16 >> 4, exact ? ", exact" : "",
                             unsigned(frame_counter));
            // On the spot the copy keeps walking one more frame: the hook may
            // catch the guest after the walk command but before the step.
            t.eidle = static_cast<std::uint8_t>(next == 0 && prev == 0 ? std::min(t.eidle + 1, 2) : 0);
            t.q_anim = static_cast<std::uint8_t>(next < prev || (next == 0 && t.eidle < 2) ? 8u | f : f);
            t.edist16 = next;
            t.qx16 = x16 - t.edx * next;
            t.qy16 = y16 - t.edy * next;
            ++t.age;
        };
        // Put entrance (PutCue): the copy walks from beyond the output edge
        // to the put spot at an even pace, so that it stands there on the
        // last hook before the actor's first move (the walk then goes on as
        // the actor's own: hand-over as for a scripted entrance); at most
        // kConvergeStep16 per frame. Without an exact first move it keeps its
        // pace. While the guest does not draw the actor yet (Actor::virt) it
        // never counts as standing there (eidle < 2): only the copy shows it.
        const PutCue& pcue = puts[std::size_t(a.id)];
        auto put_place = [&] {
            int left = -1;   // frames to the last hook before the first move
            if (pcue.valid && pcue.step && pcue.exact && pcue.dx == t.edx && pcue.dy == t.edy) left = pcue.wait_step;
            const int prev = t.edist16;
            // Round 16c (the user: copies at the actor's own speed): it walks
            // at its first move's speed, setting off as late as still arrives
            // (until then it waits where it is, beyond the edge), at most
            // kNatFast faster when late; an appear entrance (its wait a lower
            // bound) the same, arriving early at worst. Before, an even pace of
            // way over wait: up to 3-4 px per frame for a 0.5 px walker.
            const bool appear_cue = t.eappear && pcue.valid && pcue.appear && pcue.step && pcue.dx == t.edx && pcue.dy == t.edy;
            const int v = (pcue.valid && pcue.step && pcue.v16 > 0) ? pcue.v16 : (t.ev16 > 0 ? t.ev16 : 8);
            int fast = std::max(1, (v * 9 + 7) / 8);
            int wait_for = appear_cue ? pcue.wait_step : left;
            // (round 20, slot 6; the user: the Pigmasks) an appear entrance whose walk the extended
            // plan reads behind the player's input (Fassad's lines) waits
            // beyond the edge until that input is in; then it sets off to meet
            // the walk's first step, up to 1.75x its pace when late. Before, it
            // walked in at once and stood on its spot for ~170 frames.
            // MOTHER3_WS_APPEAR_OPEN=0: old.
            static const bool appear_open = [] { const char* e = std::getenv("MOTHER3_WS_APPEAR_OPEN"); return !(e && *e == '0'); }();
            bool hold_open = false;
            if (appear_open && t.eappear && appear_hold(room, sprite)) {
                // the last fresh reading is kept (the plans are only read while
                // the thread waits); until there is one, it holds
                if (plans_fresh) {
                    const PlanCue& xp = plans_x[std::size_t(a.id)];
                    const int ux = xp.ux > 0 ? 1 : xp.ux < 0 ? -1 : 0, uy = xp.uy > 0 ? 1 : xp.uy < 0 ? -1 : 0;
                    if (xp.move && ux == t.edx && uy == t.edy) {
                        t.oheld = xp.move_opens > 0 ? 1 : 0;
                        t.oheld_wait = xp.wait_move;
                        t.oheld_at = unsigned(frame_counter);
                    }   // not read this time: the last reading stands
                }
                if (t.oheld == 1 || (t.oheld < 0 && t.age < 40)) hold_open = true;
                else if (t.oheld_wait >= 0) {
                    wait_for = std::max(0, t.oheld_wait - int(unsigned(frame_counter) - t.oheld_at));
                    fast = std::max(v + 1, v * 7 / 4);
                }
            }
            int step;
            // Once walking in, an appear entrance walks on: its wait is a lower
            // bound that stops counting while the thread waits (round 17, slot
            // 3: the Pigmask stopped 7 px short for 8 frames, then walked the
            // rest during the screen shake: hops).
            const bool set_off = (appear_cue || (appear_open && t.eappear && !hold_open && wait_for >= 0)) && prev < t.ehide16;
            if (hold_open && prev >= t.ehide16) {
                step = 0;   // beyond the edge until the input is in
            } else if (wait_for >= 0) {
                const int w = std::max(wait_for, 1);
                if (!set_off && (long long)prev <= (long long)(w - 1) * v) step = 0;   // still in time next frame
                else step = std::min(fast, std::max(v, (prev + w - 1) / w));
            } else {
                step = v;
            }
            step = std::min(step, prev);
            int next = prev - step;
            // Behind an earlier walker (elead): never closer than kLeadGap16
            // along the leg to where the output shows it (its entrance copy,
            // else the actor if shown); it stands there until the way is clear.
            if (t.elead >= 0) {
                constexpr int kLeadGap16 = 24 * 16;
                const auto& lt = tracks_[std::size_t(t.elead)];
                const std::uint32_t lo = kObjects + kObjectStride * std::uint32_t(t.elead);
                int lx = 0, ly = 0;
                bool have = true;
                if (lt.valid && lt.mode == Track::kEnter) { lx = lt.qx16; ly = lt.qy16; }
                else if ((m.u8(lo + 0xBC) & 3) == 3) { lx = m.s16(lo); ly = m.s16(lo + 2); }
                else have = false;
                if (!have) {
                    t.elead = -1;
                } else {
                    const int cx = x16 - t.edx * next, cy = y16 - t.edy * next;
                    const int ahead = (lx - cx) * t.edx + (ly - cy) * t.edy;
                    const int across = std::abs((lx - cx) * t.edy - (ly - cy) * t.edx);
                    if (across < 12 * 16 && ahead >= 0 && ahead < kLeadGap16) next = std::min(prev, next + kLeadGap16 - ahead);
                }
            }
            step = prev - next;
            if (step > 0 && (!t.eappear || next > 0)) t.ev16 = v;
            const unsigned f = facing(t.edx, t.edy);
            t.eidle = static_cast<std::uint8_t>(next == 0 && prev == 0 ? std::min(t.eidle + 1, a.virt ? 1 : 2) : 0);
            t.q_anim = static_cast<std::uint8_t>(next < prev || (next == 0 && t.eidle < 2) ? t.egroup | f : f);
            t.edist16 = next;
            t.qx16 = x16 - t.edx * next;
            t.qy16 = y16 - t.edy * next;
            ++t.age;
            if (debug)
                std::fprintf(stderr, "[mother3:obj] continuity obj%d put entrance dist %d -> %d (%d frames%s) hold %d/%d wait %d "
                             "eappear %d fresh %d frame=%u\n",
                             a.id, prev >> 4, next >> 4, left, a.virt ? ", not drawn yet" : "", hold_open ? 1 : 0, int(t.oheld),
                             wait_for, t.eappear ? 1 : 0, plans_fresh ? 1 : 0, unsigned(frame_counter));
        };
        // One frame of an exit copy along its run (ovx, ovy). User report after
        // 1ed435b (slot1, room 17): Boney runs left out of the picture and is
        // put elsewhere; his warped copy walked on at his 2 px per frame
        // while the script panned the camera left at the same speed, so it
        // stood still on the screen for ~150 frames, sliding through the
        // trees. On the SCREEN the copy now moves at least at its own pace
        // (the camera's motion over its last frames is added along the run),
        // and a run (animation group 24 faster than 1 px per frame) that the
        // camera follows (panning along it at half its pace or more, where
        // natively the copy would crawl across the screen) dashes off: its
        // screen pace grows by kExitAccel16 per frame up to kExitFast16, the
        // animation stepping up to 3 times per frame with it (xmult); once
        // started, the dash goes on until the copy has left. A walk, and a run
        // under a still camera, keep their pace (verifier, round 5: the dash
        // made calm walk-offs zip out of the margins: Flint's 1 px per frame
        // walk in Claus's exit scene, Claus leaving Lucas behind on the Drago
        // plateau).
        // (round 25, slot 8) An exit copy starts one step past the actor's last
        // RAM sample: its walk counter goes on by the frames since that counter
        // was read (t.run_cframe, at most 4), so its pose changes fall on the
        // frames it steps, as in the actor's own walk (Bronson's copy was 3
        // frames behind and hopped up 1 px for a frame every cycle).
        // MOTHER3_WS_EXIT_PHASE=0: old.
        auto run_counter_now = [&](unsigned anim, unsigned counter) -> std::uint16_t {
            static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_EXIT_PHASE"); return !(e && *e == '0'); }();
            if (!on || anim_frozen || !(anim & 8)) return static_cast<std::uint16_t>(counter);
            // (+0x92 is already the next tick to draw: the frames since, less one)
            const unsigned since = unsigned(frame_counter) - t.run_cframe;
            const unsigned n = since ? std::min(3u, since - 1u) : 0u;
            for (unsigned k = 0; k < n; ++k) {
                RomFrame rf;
                unsigned nx = counter;
                if (rom_frame(a, anim, counter, &nx, &rf, true)) break;
                if (nx == counter && t.run_aspeed > 0 && t.run_aspeed <= 4) nx = counter + unsigned(t.run_aspeed);
                counter = nx;
            }
            return static_cast<std::uint16_t>(counter);
        };
        auto exit_step = [&] {
            // (round 20, slot 2) an exit into a door (kDoorExits)
            if (const DoorExit* de = t.ovx > 0 ? door_exit(room, sprite, t.qx16, t.qy16) : nullptr) {
                int sx = 0, sy = 0;
                const int pace = std::max(1, t.run_pace16 > 0 ? t.run_pace16 : std::abs(t.ovx));
                if (door_step(*de, t.qx16, t.qy16, pace, &sx, &sy)) {
                    if (!t.hidden) door_note(*de, a.id, t.qx16, t.qy16, true);
                    if (!t.hidden) {
                        t.hidden = true;
                        scene_sfx_request(de->sfx);
                        std::fprintf(stderr, "[mother3:obj] continuity obj%d went into the door at %d,%d frame=%u\n", a.id,
                                     t.qx16 >> 4, t.qy16 >> 4, unsigned(frame_counter));
                    }
                    return;
                }
                t.qx16 += sx; t.qy16 += sy; ++t.age;
                t.q_anim = static_cast<std::uint8_t>((t.q_anim & ~7u) | facing(sx, sy));
                t.xmult = 1;
                door_note(*de, a.id, t.qx16, t.qy16, false);
                return;
            }
            int wx = t.ovx, wy = t.ovy;
            t.xmult = 1;
            // The run's step can read twice the walk (the hook catches the
            // guest before/after its update: 0, v, 2v); never faster than the
            // actor's averaged RAM pace (round 16c: room 39's villagers, 0.5 px
            // walkers, walked out at 1 px per frame).
            {
                // (its pace during the run: once it stopped, its pace reads low)
                const int own = t.run_pace16;
                const int vv = std::max(std::abs(wx), std::abs(wy));
                // (round 25, slot 8) only a 2v reading is halved: own is a
                // 4-sample mean of the hook's 0/v/2v readings, noisy by about
                // 2/16 (Bronson read 10, the bald man 6), and scaling to it
                // walked the bald man out at 6/16 px per frame with uneven
                // steps. MOTHER3_WS_EXIT_PACE=0: the old scale-to-pace cap.
                static const bool half_only = [] { const char* e = std::getenv("MOTHER3_WS_EXIT_PACE"); return !(e && *e == '0'); }();
                if (half_only) {
                    if (own > 0 && 2 * vv >= 3 * own && !(wx & 1) && !(wy & 1)) { wx /= 2; wy /= 2; }
                } else {
                    const int cap = std::max(1, (own * 9 + 7) / 8);
                    if (own > 0 && vv > cap) { wx = wx * own / vv; wy = wy * own / vv; }
                }
            }
            const double v = std::sqrt(double(wx) * wx + double(wy) * wy);
            if (v > 0 && dash_on) {
                const double ux = wx / v, uy = wy / v;
                const double cam_along = cam_vx16 * ux + cam_vy16 * uy;
                double screen = v;
                if (!t.dash && (((t.q_anim & ~7u) == 24u && v > 16) || gone_dash(room, sprite)) && 2 * cam_along >= v &&
                    cam_along > 0)
                    t.dash = 1;
                if (t.dash) {
                    screen = std::max(v, std::min<double>(kExitFast16, v + kExitAccel16 * t.dash));
                    if (t.dash < 255) ++t.dash;
                }
                const double world = std::max(v, screen + cam_along);
                wx = int(std::lround(ux * world));
                wy = int(std::lround(uy * world));
                t.xmult = static_cast<std::uint8_t>(std::clamp(int(std::lround((world - cam_along) / v)), 1, 3));
            }
            t.qx16 += wx; t.qy16 += wy; ++t.age;
        };
        // VANISH (user report after 1ed435b, slot5 room 88): the script hides
        // an actor (+0xBC & 3 = 2) while it runs straight through the margins,
        // natively unseen; it vanished there (27 px beside the native
        // picture). Its run leading out of the output without ever being
        // natively seen, the copy walks on from where it was drawn last
        // (an exit copy: dash and gone rules as above).
        if (a.vanish && t.mode == Track::kNone && !now_seen && real_out && (t.vx || t.vy) &&
            !gone_offscreen(room, m.u16(a.o + 0x88), x16 >> 4, y16 >> 4)) {
            bool leaves = false;
            for (int k = 1; k <= kConvergeMaxAge; ++k) {
                const int ox = (k * t.vx) >> 4, oy = (k * t.vy) >> 4;
                if (box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio)) break;
                if (!in_output(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy)) { leaves = true; break; }
            }
            if (leaves) {
                t.mode = Track::kExit;
                t.warp = false;
                t.hidden = false;
                t.ovx = t.vx; t.ovy = t.vy; t.age = 0; t.dash = 0;
                t.qx16 = t.x16; t.qy16 = t.y16;
                t.q_anim = t.run_anim; t.q_counter = run_counter_now(t.run_anim, t.run_counter);
                std::fprintf(stderr, "[mother3:obj] continuity obj%d hidden at %d,%d while running: the copy runs on, step %d,%d "
                             "anim %u frame=%u\n", a.id, x16 >> 4, y16 >> 4, t.ovx, t.ovy, unsigned(t.q_anim),
                             unsigned(frame_counter));
            }
        }
        // 1) an override in progress
        if (t.mode == Track::kExit) {
            // Moving on along the run (the hook caught the guest late, or the
            // walk resumes): released once the copy is where the actor is;
            // while the copy is ahead (it kept walking while the actor stood,
            // or it already left the output), it keeps walking ahead and the
            // actor follows it unseen. Any other move (it turns back, or a new
            // walk): the copy walks from where it is to meet the actor (as
            // after a jump), else it is drawn there.
            // GONE (the copy left the output): the actor stays out of view,
            // whatever the mode (the cutscene may end), until it is natively
            // seen, walks back toward the native picture, or is put elsewhere
            // (a jump: the script re-stages it; then drawn as any actor);
            // walks elsewhere out of the native picture keep it gone.
            const bool resumed = moved && !jump && run_multiple(sx, sy, t.ovx, t.ovy);
            const long long vv = (long long)t.ovx * t.ovx + (long long)t.ovy * t.ovy;
            const long long ahead = (long long)(t.qx16 - x16) * t.ovx + (long long)(t.qy16 - y16) * t.ovy;
            const bool copy_ahead = t.hidden || ahead > 2 * vv;
            const char* why = nullptr;
            // (round 20, slot 1; the user) GONE and
            // standing where they stood unseen, revealed only because the
            // letterbox box lifted at the scene's end (no step, no put, the
            // camera still): kept gone until the actor moves, is put
            // elsewhere or the camera moves. MOTHER3_WS_KEEP_GONE=0: old.
            static const bool keep_gone_on = [] { const char* e = std::getenv("MOTHER3_WS_KEEP_GONE"); return !(e && *e == '0'); }();
            // (round 22, slot 2) kGoneForGood: gone (its copy walked out of the
            // output) and standing where it stopped, it stays gone even when
            // the camera then brings the spot into the picture (the station of
            // chapter 4's opening: the man with the afro walks down out of the
            // picture and stops 8 px under it; the camera pans down over him
            // as the screen fades out).
            const bool good = gone_for_good(room, m.u16(a.o + 0x88));
            const bool for_good = t.hidden && good;
            static const bool fade_keep = env_on("MOTHER3_WS_FADE_KEEP");
            if (keep_gone_on && now_seen && (t.hidden || t.behind_bar) && !moved && !jump &&
                (for_good || (t.gone_keep ? (cam_x == t.gone_cx && cam_y == t.gone_cy) : (!t.seen && cover_lifted)))) {
                if (!t.gone_keep) {
                    t.gone_keep = true; t.gone_cx = cam_x; t.gone_cy = cam_y;
                    t.hidden = true;   // the copy is not drawn any more either
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d gone, kept out of view as the letterbox lifts frame=%u\n",
                                 a.id, unsigned(frame_counter));
                }
            } else if (fade_keep && now_seen && !moved && !jump && m.u8(kGame) == 7) {
                // (round 51; the user) Room 2, before
                // "Chapter 1": Thomas runs down out of the square as it fades
                // out. The game freezes every actor for the fade (gGame.mode
                // 7); the letterbox bar lifting at its end uncovers the spot
                // where he froze and his exit was released there, so he came
                // back for the last frames before black. The copy walks on
                // instead, and once out stays out until the fade is over
                // (decided again then). MOTHER3_WS_FADE_KEEP=0: old.
                if (!t.fade_kept)
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d exit kept through the fade%s frame=%u\n", a.id,
                                 t.hidden ? " (already out)" : "", unsigned(frame_counter));
                t.fade_kept = true;
                if (t.hidden) {
                    present_override();
                    continue;
                }
            } else if (now_seen && good && !t.hidden && !moved && !jump) {
                // (kGoneForGood) its copy still walks out: not released, it
                // walks on until it has left the output, then stays gone
            } else if (now_seen) {
                why = "seen";
            }
            if (t.gone_keep && (moved || jump || why)) t.gone_keep = false;
            if (t.gone_keep) {
                present_override();
                continue;
            }
            if (why) {}
            // VANISHED: the script hid the actor (not drawn by the guest, listed
            // where it is): natively nothing shows, so the copy walks on until
            // it has left the output.
            else if (a.vanish) {}
            // A warped actor whose copy has left the output is somewhere else:
            // once the camera brings that spot into the output it is drawn
            // there (as when the copy still walks, below). Before the dash
            // (exit_step) the copy was still walking when that happened.
            else if (dash_on && t.hidden && t.warp && real_out) why = "back in the output";
            // WARPED: the script put the actor out of the output (a jump) while
            // its copy still walks there (also an actor warped away in the
            // middle of its walk, section 2): natively nothing shows either
            // way, so the copy walks on, whatever the actor does out of the
            // output, until it has left the output (then gone, as above).
            else if (!t.hidden && (t.warp || (jump && !real_out))) {
                if (real_out) {
                    why = "back in the output";
                } else if (!t.warp) {
                    t.warp = true;
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d warped %d,%d -> %d,%d: the exit copy walks on "
                                 "frame=%u\n", a.id, t.x16 >> 4, t.y16 >> 4, x16 >> 4, y16 >> 4, unsigned(frame_counter));
                }
            }
            else if (resumed) why = copy_ahead ? nullptr : "resumed";
            else if (moved && !t.hidden) why = "moved";
            else if (jump) why = "put elsewhere";   // re-staged by the script: drawn wherever it now is
            else if (moved && heads_into_view(sx, sy)) why = "walks back into view";
            else if (!moved && !script && !real_out && !t.hidden) why = "script-end";
            if (why) {
                // (round 19) one more step or a shuffle out of the native
                // picture: remembered, a stop near here soon starts it again
                // (slot 1's Fassad took his last step down and one aside)
                if ((!std::strcmp(why, "resumed") || !std::strcmp(why, "moved")) && !now_seen && real_out && !t.hidden) {
                    t.mex = true;
                    t.mex_x16 = x16; t.mex_y16 = y16; t.mex_vx = t.ovx; t.mex_vy = t.ovy;
                    t.mex_anim = t.q_anim; t.mex_counter = t.q_counter;
                    t.mex_frame = unsigned(frame_counter);
                }
                t.mode = Track::kNone;
                t.warp = false;
                const int d = dist16(x16 - t.qx16, y16 - t.qy16);
                if (moved && !jump && !resumed && (script || t.hidden) && !now_seen && real_out && d <= kConvergeMax16) {
                    t.mode = Track::kConverge;
                    t.age = 0;
                    t.walk16 = 0;
                    t.wp_n = t.wp_i = 0;
                    t.wp_leave = false;
                }
                if (debug || !resumed)
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d exit released (%s)%s frame=%u\n", a.id, why,
                                 t.mode == Track::kConverge ? ", walks back" : "", unsigned(frame_counter));
                t.hidden = false;
            } else if (!t.hidden) {
                exit_step();   // a hidden copy waits at the output edge
            } else if (moved && debug) {
                std::fprintf(stderr, "[mother3:obj] continuity obj%d gone, moved %d,%d -> %d,%d unseen frame=%u\n", a.id,
                             t.x16 >> 4, t.y16 >> 4, x16 >> 4, y16 >> 4, unsigned(frame_counter));
            }
        } else if (t.mode == Track::kConverge && !jump) {
            // A walk started in the script (or on the frame it ends: B, the
            // return to a spot) is finished after it, in any mode.
            if (now_seen || t.age > kConvergeMaxAge || cam_cut) {
                t.mode = Track::kNone;
                t.wp_n = t.wp_i = 0;
                t.wp_leave = false;
                std::fprintf(stderr, "[mother3:obj] continuity obj%d converge released (%s) frame=%u\n", a.id,
                             now_seen ? "seen" : cam_cut ? "camera cut" : "timeout", unsigned(frame_counter));
            } else {
                // The real path: the run's step (steady through the hook's
                // 0/v/2v readings), else this frame's step. Frames until the
                // guest's cull test would make the actor visible (its box is
                // larger than its pixels; the hardware takes it over then) or
                // its body would be natively seen (straight on, camera
                // still), and where: the copy meets the path there.
                const int vx = t.run > 0 ? t.vx : sx, vy = t.run > 0 ? t.vy : sy;
                const int cw = m.u16(a.o + 0x14), ch = m.u16(a.o + 0x16);
                int T = -1;
                if (vx || vy)
                    for (int k = 1; k <= kHorizon && T < 0; ++k) {
                        const int ox = (k * vx) >> 4, oy = (k * vy) >> 4;
                        // The guest's cull test only for an actor it culls now
                        // (it starts drawing it there); one it already draws is
                        // suppressed while the copy presents it, so only its
                        // native sight ends the walk (room 25: the old man's
                        // converge aborted on his first step, T = 1 from the
                        // cull test alone, and snapped 13 px, round 16 triage).
                        if ((a.culled && guest_cull_visible(((x16 + k * vx) >> 4), ((y16 + k * vy) >> 4), cw, ch, cam_x, cam_y)) ||
                            box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio))
                            T = k;
                    }
                const int tx = T > 0 ? x16 + vx * T : x16, ty = T > 0 ? y16 + vy * T : y16;
                const int ex = tx - t.qx16, ey = ty - t.qy16;
                // A route (to the standing spot) no longer leads to the actor
                // once it moves: the copy meets its path as before.
                if (t.wp_i < t.wp_n && (moved || T > 0)) {
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d route dropped (the actor moves) frame=%u\n", a.id,
                                 unsigned(frame_counter));
                    t.wp_n = t.wp_i = 0;
                    t.wp_leave = false;
                }
                const bool on_route = t.wp_i < t.wp_n;
                // The way left: along the route, else straight.
                int d = dist16(ex, ey);
                if (on_route) {
                    d = dist16(t.wpx[t.wp_i] - t.qx16, t.wpy[t.wp_i] - t.qy16);
                    for (int i = t.wp_i + 1; i < t.wp_n; ++i) d += dist16(t.wpx[i] - t.wpx[i - 1], t.wpy[i] - t.wpy[i - 1]);
                }
                int stx = 0, sty = 0;
                int lx = 0, ly = 0;                  // on a route: the leg the copy walks (faces)
                int next_i = t.wp_i;
                // The actor's own pace (round 16c, the user: a copy never
                // faster than the actor walks): its run, else its last walk
                // (guard pace), else the scripted default 0.5 px per frame; at
                // most kNatFast faster to catch up (it then may not meet the
                // path in time: released when natively seen).
                const int pace16 = pace_[std::size_t(a.id)].now16 ? pace_[std::size_t(a.id)].now16
                                                                   : pace_[std::size_t(a.id)].last16;
                const int own16 = pace16 > 0 ? pace16 : std::max(t.walk16 > 0 ? t.walk16 : 8, dist16(vx, vy));
                const int nat_cap = std::max(1, (own16 * 9 + 7) / 8);
                if (T > 0) {
                    stx = ex / T; sty = ey / T;
                    const int sm = std::max(std::abs(stx), std::abs(sty));
                    if (sm > nat_cap) { stx = stx * nat_cap / sm; sty = sty * nat_cap / sm; }
                } else {
                    // A standing target: at the actor's own pace (the run
                    // before a jump back to a spot), else 1 px per frame;
                    // faster (at most kConvergeStep16) when the moving camera
                    // would show the copy natively before it arrives (it then
                    // arrives the frame before).
                    int speed = own16;
                    if (cam_vx16 || cam_vy16) {
                        const int cdx = (t.qx16 >> 4) - (x16 >> 4), cdy = (t.qy16 >> 4) - (y16 >> 4);
                        for (int k = 1; k <= kHorizon; ++k) {
                            const int ox = cdx - ((k * cam_vx16) >> 4), oy = cdy - ((k * cam_vy16) >> 4);
                            if (!box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio)) continue;
                            if (k > 1) speed = std::min(std::max(speed, (d + k - 2) / (k - 1)), nat_cap);
                            break;
                        }
                    }
                    if (on_route) {
                        // Along the legs: `speed` of way this frame, turning
                        // at the corners; it faces the leg it walks (the next
                        // one on a corner).
                        int nx = t.qx16, ny = t.qy16, left = speed;
                        while (left > 0 && next_i < t.wp_n) {
                            const int wx = t.wpx[next_i] - nx, wy = t.wpy[next_i] - ny, wd = dist16(wx, wy);
                            if (wd <= left) { nx = t.wpx[next_i]; ny = t.wpy[next_i]; left -= wd; ++next_i; }
                            else {
                                nx += int(std::lround(double(wx) * left / wd)); ny += int(std::lround(double(wy) * left / wd));
                                left = 0;
                            }
                        }
                        stx = nx - t.qx16; sty = ny - t.qy16;
                        if (next_i < t.wp_n) { lx = t.wpx[next_i] - nx; ly = t.wpy[next_i] - ny; }
                    } else if (d <= speed) { stx = ex; sty = ey; }
                    else { stx = int(std::lround(double(ex) * speed / d)); sty = int(std::lround(double(ey) * speed / d)); }
                }
                if (!lx && !ly) { lx = stx; ly = sty; }
                const int qdx = ((t.qx16 + stx) >> 4) - (x16 >> 4), qdy = ((t.qy16 + sty) >> 4) - (y16 >> 4);
                bool abort = std::max(std::abs(stx), std::abs(sty)) > kConvergeStep16;
                bool left_picture = false;
                if (!abort && t.wp_leave) {
                    // Started on the old spot across the native edge: until it
                    // is out of the native rect it may only leave it.
                    const int cdx = (t.qx16 >> 4) - (x16 >> 4), cdy = (t.qy16 >> 4) - (y16 >> 4);
                    const int ov0 = native_overlap(b.x0 + cdx, b.y0 + cdy, b.x1 + cdx, b.y1 + cdy);
                    const int ov1 = native_overlap(b.x0 + qdx, b.y0 + qdy, b.x1 + qdx, b.y1 + qdy);
                    abort = ov1 > ov0;
                    left_picture = !ov1;
                } else if (!abort) {
                    abort = box_seen(b.x0 + qdx, b.y0 + qdy, b.x1 + qdx, b.y1 + qdy, b.prio);
                }
                if (abort) {
                    t.mode = Track::kNone;
                    t.wp_n = t.wp_i = 0;
                    t.wp_leave = false;
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d converge aborted (step %d,%d T=%d) frame=%u\n",
                                 a.id, stx, sty, T, unsigned(frame_counter));
                } else {
                    t.qx16 += stx; t.qy16 += sty; ++t.age;
                    t.wp_i = static_cast<std::uint8_t>(next_i);
                    if (left_picture) t.wp_leave = false;
                    if (stx || sty) {
                        const unsigned want = group < 0x100 ? group | facing(lx, ly) : anim;
                        RomFrame f;
                        unsigned nx = 0;
                        if (want != t.q_anim && !rom_frame(a, want, t.q_counter, &nx, &f)) t.q_anim = static_cast<std::uint8_t>(want);
                    } else {
                        t.q_anim = static_cast<std::uint8_t>(anim);
                    }
                    // (A route reaches the spot only on its last leg.)
                    if (std::abs(t.qx16 - x16) < 16 && std::abs(t.qy16 - y16) < 16) {
                        t.wp_n = t.wp_i = 0;
                        t.mode = Track::kNone;
                        std::fprintf(stderr, "[mother3:obj] continuity obj%d converge met its path frame=%u\n", a.id,
                                     unsigned(frame_counter));
                    }
                }
            }
        } else if (t.mode == Track::kEnter) {
            // Waiting out of view / walking in. Released on the actor's first
            // step along the leg once the copy stands on the spot (the real
            // actor takes over), when it is natively seen, or put elsewhere
            // (a jump, below). Any other move, or the end of the script, with
            // the copy still behind: the copy walks on to meet the actor (as
            // after a jump) when the actor is in the output.
            const bool along = moved && !jump && sx * t.edy == sy * t.edx && sx * t.edx + sy * t.edy > 0;
            const char* why = nullptr;
            bool meet = false;
            if (now_seen) why = "seen";
            else if (jump) why = "put elsewhere";
            else if (moved && !along) { why = "moved"; meet = true; }
            else if (along && t.eidle >= 2) why = "walks";
            else if (along && t.edist16 <= t.ev16) {
                // Hand-over: the copy walks on with the actor until the
                // actor's own picture walks too: its walk animation in RAM
                // (a culled actor is drawn from it), one more frame for a
                // visible one (the displayed OAM trails RAM by a frame); at
                // most kHandFrames.
                t.edist16 = 0;
                t.qx16 = x16; t.qy16 = y16;
                t.q_anim = static_cast<std::uint8_t>(t.egroup | facing(t.edx, t.edy));
                if ((anim & ~7u) == t.egroup && (anim & 7u) == facing(t.edx, t.edy)) ++t.ehand;
                if (t.ehand >= (a.culled ? 1 : 2) || ++t.ehold > kHandFrames) why = "walks";
                if (debug)
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d entrance hand-over anim %u culled %d (%d) frame=%u\n",
                                 a.id, anim, a.culled ? 1 : 0, t.ehand, unsigned(frame_counter));
            }
            else if (along) {
                // The walk started before the copy stood on the spot (no exact
                // cue): the copy follows it on the leg (chase_close) and must
                // meet it before the native picture shows it; else it is
                // drawn where it is (snapped).
                // The walk's speed: the cue's, when the hook read one or two
                // of its steps (it may catch the guest before or after its
                // actor update).
                const int step = run_multiple(sx, sy, t.edx * t.ev16, t.edy * t.ev16) ? t.ev16 : std::abs(sx) + std::abs(sy);
                const int T = leg_seen_in(step);
                const int close = chase_close(step);
                if (close > 0 && (!T || (T > 1 && (long long)close * (T - 1) >= t.edist16))) {
                    t.edist16 -= std::min(close, T ? (t.edist16 + T - 2) / (T - 1) : t.edist16);
                    t.q_anim = static_cast<std::uint8_t>(t.egroup | facing(t.edx, t.edy));
                    t.qx16 = x16 - t.edx * t.edist16;
                    t.qy16 = y16 - t.edy * t.edist16;
                    if (t.edist16 <= 0) why = "met";
                } else {
                    why = "walks before the copy arrives, snapped";
                    {   // round 17 audit: the snap is a hand-over jump
                        static const int sn_audit = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
                        if (sn_audit >= 2 && (t.edist16 >> 4) > 1)
                            std::fprintf(stderr, "[mother3:audit2] handover obj%d spr %03x gap %d px (entrance snapped) kind 9 room=%u "
                                         "frame=%u\n", a.id, unsigned(m.u16(a.o + 0x88)), t.edist16 >> 4, unsigned(m.u16(kCurRoom)),
                                         unsigned(frame_counter));
                    }
                    if (debug)
                        std::fprintf(stderr, "[mother3:obj] continuity obj%d entrance chase: step %d gap %d T %d close %d\n", a.id,
                                     step, t.edist16, T, close);
                }
            }
            else if (!script) { why = "script-end"; meet = true; }
            if (why) {
                t.mode = Track::kNone;
                t.eput = false;
                t.eappear = false;
                t.egroup = 8; t.elead = -1;
                const int d = dist16(x16 - t.qx16, y16 - t.qy16);
                if (meet && !now_seen && real_out && d > 0 && d <= kConvergeMax16) {
                    t.mode = Track::kConverge;
                    t.age = 0;
                    t.walk16 = t.ev16;
                    t.wp_n = t.wp_i = 0;
                    t.wp_leave = false;
                }
                std::fprintf(stderr, "[mother3:obj] continuity obj%d entrance released (%s)%s frame=%u\n", a.id, why,
                             t.mode == Track::kConverge ? ", walks on to meet it" : "", unsigned(frame_counter));
                t.hidden = false;
            } else if (!along) {
                if (t.eput) put_place();
                else enter_place();
            }
        }
        // 2) a jump: walk from the spot the margins showed, or snap. Also on
        // the frame the script ends (it may put an actor back on its spot as
        // its last command: B, Alec's return), and from a natively seen spot:
        // then the walk starts where the straight way to the new spot leaves
        // the natively seen area (natively the actor vanishes; the margins
        // show it walk on from the picture's edge).
        // A longer jump (up to kConvergeLong16) is walked too when the whole
        // straight way stays natively unseen and inside the output: the copy
        // is in view all along and never has to cross the native picture
        // (user bug K8, slot5: a villager the script walks out of the picture
        // and puts 129 px away in the left margin, at his 0.5 px per frame).
        // WARPED AWAY: an actor that walks straight in the margins (shown,
        // natively unseen) and is put out of the output by a jump (the script
        // parks or despawns it) is continued like an exit: its copy walks on
        // from where it was until it has left the output, then it is gone,
        // when that way stays natively unseen (user bug K8, slot5: a villager
        // walking left in the left margin vanished in mid-margin).
        // Natively the actor is unseen before and after the jump either way.
        // A jump of an actor the guest still draws (not culled at the frame
        // start) is decided one frame later: its pieces this frame are the
        // displayed OAM, built before the jump (the old spot, which the native
        // picture still shows), so neither where its body now is nor whether
        // it is seen there is known yet (measured: the slot5 villager reads
        // "seen" at his new spot in the margin on the jump frame).
        // ROUTE (user request after bugs5, slot5 room 17: the purple-haired
        // villager walked the straight 121-px diagonal from the picture's edge
        // to his spot, through the bushes, in front of the big tree's trunk and
        // through the girl standing there, and appeared 16,10 px away from
        // where the picture last showed him). The game's own walks (cmd_53,
        // sub_08037020) are axis-aligned legs, so the copy walks legs to the
        // spot too: an L (either axis first), maybe after a short diagonal step
        // toward the spot (at most 8 px per axis), or the straight way when it
        // is nearly axis-aligned (<= 2 px off on one axis: Alec's walks). Each
        // candidate is sampled every px (route_eval): the copy's body box (b
        // moved there) must never be natively seen and must stay (partly) in
        // the output; a sample costs 1 when the feet (x - 4 and x + 4) stand on
        // a blocking map cell (map_blocked) or the box (inset 2 px) overlaps
        // another actor's (a presented copy where it is shown). The cheapest
        // wins; ties prefer legs to the straight way, then a last leg facing
        // the way the actor stands at the spot (it arrives as it then stands:
        // no turn at the hand-over), then the diagonal start, then the longer
        // axis first, then the shorter route. The walk starts on the old spot
        // itself when the margins showed part of the actor there (its box
        // crossed the native edge) and the route only takes it out of the
        // native rect: until it is out only its margin part is drawn, as for an
        // exit, so nothing jumps (start mode 1); from a spot inside the
        // picture it starts where the route first leaves the natively seen
        // area (mode 2, as before); from a spot the margins showed (or the
        // copy's own) on that spot (mode 0). Read-only.
        struct Route {
            int n = 0;                     // points after the start (the last one is the spot)
            int x[3] = {}, y[3] = {};      // 1/16 px
            bool diag = false, straight = false, longer_first = false;
            int cost = 0, start_leg = 0, sx = 0, sy = 0, len16 = 0;   // evaluation
        };
        auto route_eval = [&](Route& r, int sx16, int sy16, int start_mode) -> bool {
            // Other actors' bodies this frame, inset 2 px.
            std::array<std::array<int, 4>, 25> others{};
            int others_n = 0;
            for (int j = 0; j < actor_count; ++j) {
                const int id = actors[j].id;
                const auto& ob2 = body[std::size_t(id)];
                if (id == a.id || !ob2.any) continue;
                const auto& tj = tracks_[std::size_t(id)];
                int dx = 0, dy = 0;
                if (tj.valid && tj.mode != Track::kNone && !tj.hidden) { dx = (tj.qx16 >> 4) - (tj.x16 >> 4); dy = (tj.qy16 >> 4) - (tj.y16 >> 4); }
                others[std::size_t(others_n++)] = {ob2.x0 + dx + 2, ob2.y0 + dy + 2, ob2.x1 + dx - 2, ob2.y1 + dy - 2};
            }
            r.cost = 0; r.start_leg = 0; r.sx = sx16; r.sy = sy16; r.len16 = 0;
            bool started = start_mode != 2;
            bool out = start_mode != 1;
            int prev_ov = 0;
            if (!out) {
                const int ox = (sx16 >> 4) - (x16 >> 4), oy = (sy16 >> 4) - (y16 >> 4);
                prev_ov = native_overlap(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy);
                out = prev_ov == 0;
            }
            int px = sx16, py = sy16;
            for (int i = 0; i < r.n; ++i) {
                const int ex = r.x[i] - px, ey = r.y[i] - py, len = dist16(ex, ey) >> 4;
                for (int s = 1; s <= len; ++s) {
                    const int qx = px + int(std::lround(double(ex) * s / len));
                    const int qy = py + int(std::lround(double(ey) * s / len));
                    const int ox = (qx >> 4) - (x16 >> 4), oy = (qy >> 4) - (y16 >> 4);
                    const int x0 = b.x0 + ox, y0 = b.y0 + oy, x1 = b.x1 + ox, y1 = b.y1 + oy;
                    if (!started) {
                        if (box_seen(x0, y0, x1, y1, b.prio)) continue;
                        started = true;
                        r.start_leg = i; r.sx = qx; r.sy = qy;
                    }
                    r.len16 += 16;
                    if (!out) {
                        const int ov = native_overlap(x0, y0, x1, y1);
                        if (ov > prev_ov) return false;
                        prev_ov = ov;
                        out = ov == 0;
                    }
                    if (out && (box_seen(x0, y0, x1, y1, b.prio) || !in_output(x0, y0, x1, y1))) return false;
                    const int fx = qx >> 4, fy = qy >> 4;
                    bool cost = map_blocked(m, a.o, fx - 4, fy) == 1 || map_blocked(m, a.o, fx + 4, fy) == 1;
                    for (int k = 0; k < others_n && !cost; ++k) {
                        const auto& o2 = others[std::size_t(k)];
                        cost = x0 + 2 < o2[2] && x1 - 2 > o2[0] && y0 + 2 < o2[3] && y1 - 2 > o2[1];
                    }
                    r.cost += cost;
                }
                px = r.x[i]; py = r.y[i];
            }
            return started && out;
        };
        auto route_plan = [&](int sx16, int sy16, int start_mode, Route* best) -> bool {
            const int dx = x16 - sx16, dy = y16 - sy16;
            const int adx = std::abs(dx) >> 4, ady = std::abs(dy) >> 4;
            const int gx = dx > 0 ? 1 : dx < 0 ? -1 : 0, gy = dy > 0 ? 1 : dy < 0 ? -1 : 0;
            std::array<Route, 5> c{};
            int n = 0;
            auto add = [&](std::initializer_list<std::array<int, 2>> pts, bool diag, bool straight, bool longer_first) {
                Route& r = c[std::size_t(n++)];
                for (const auto& p : pts) { r.x[r.n] = p[0]; r.y[r.n] = p[1]; ++r.n; }
                r.diag = diag; r.straight = straight; r.longer_first = longer_first;
            };
            add({{x16, y16}}, false, true, false);
            if (adx > 2 && ady > 2) {
                const bool h_longer = adx >= ady;
                add({{x16, sy16}, {x16, y16}}, false, false, h_longer);    // horizontal leg first
                add({{sx16, y16}, {x16, y16}}, false, false, !h_longer);   // vertical leg first
                const int dd = std::min(8, std::min(adx, ady) / 2) * 16;
                if (dd >= 2 * 16) {
                    const int qx = sx16 + gx * dd, qy = sy16 + gy * dd;
                    add({{qx, qy}, {x16, qy}, {x16, y16}}, true, false, h_longer);
                    add({{qx, qy}, {qx, y16}, {x16, y16}}, true, false, !h_longer);
                }
            }
            const unsigned stand = anim < 8 ? (anim & 7) : real_dir;
            bool have = false;
            auto key = [&](const Route& r) {
                const int lx = r.x[r.n - 1] - (r.n > 1 ? r.x[r.n - 2] : r.sx), ly = r.y[r.n - 1] - (r.n > 1 ? r.y[r.n - 2] : r.sy);
                return std::array<int, 6>{r.cost, r.straight && n > 1 ? 1 : 0, facing(lx, ly) != stand ? 1 : 0,
                                          r.diag ? 0 : 1, r.longer_first ? 0 : 1, r.len16};
            };
            for (int i = 0; i < n; ++i) {
                Route& r = c[std::size_t(i)];
                const bool ok = route_eval(r, sx16, sy16, start_mode);
                if (debug)
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d route %s%s%s %d pts: %s cost %d len %d start %d,%d\n",
                                 a.id, r.straight ? "straight" : "legs", r.diag ? " +diag" : "",
                                 r.longer_first ? " longer-first" : "", r.n, ok ? "ok" : "no", r.cost, r.len16 >> 4,
                                 r.sx >> 4, r.sy >> 4);
                if (!ok) continue;
                if (!have || key(r) < key(*best)) { *best = r; have = true; }
            }
            return have;
        };
        // (fx, fy): where the actor was before the jump; shown/seen_before:
        // the margins showed it there / it was natively seen there.
        auto decide_jump = [&](bool from_q, int fx, int fy, bool shown, bool seen_before, unsigned before_anim,
                               bool scripted) {
            const int ox0 = from_q ? prev_qx : fx, oy0 = from_q ? prev_qy : fy;   // the old spot (or the copy's)
            int ax = ox0, ay = oy0;
            bool emerge = false;
            if (!from_q && !shown && seen_before && b.any) {
                // First point (1 px steps) of the way whose body is unseen.
                const int len = dist16(x16 - ax, y16 - ay) >> 4;
                for (int k = 1; k < len && !emerge; ++k) {
                    const int px = ax + int(std::lround(double(x16 - ax) * k / len));
                    const int py = ay + int(std::lround(double(y16 - ay) * k / len));
                    const int ox = (px >> 4) - (x16 >> 4), oy = (py >> 4) - (y16 >> 4);
                    if (!box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio)) { ax = px; ay = py; emerge = true; }
                }
            }
            const int d = dist16(x16 - ax, y16 - ay);
            // The straight way from (ax, ay) to the new spot (1 px steps): never
            // natively seen, always (partly) inside the output.
            auto way_unseen = [&] {
                const int len = d >> 4;
                for (int k = 1; k < len; ++k) {
                    const int px = ax + int(std::lround(double(x16 - ax) * k / len));
                    const int py = ay + int(std::lround(double(y16 - ay) * k / len));
                    const int ox = (px >> 4) - (x16 >> 4), oy = (py >> 4) - (y16 >> 4);
                    if (box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio) ||
                        !in_output(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy))
                        return false;
                }
                return true;
            };
            // The run continued from the old spot (the copy's first frame one
            // step on): never natively seen until it has left the output.
            auto run_leaves = [&] {
                if (!t.vx && !t.vy) return false;
                for (int k = 1; k <= kConvergeMaxAge; ++k) {
                    const int ox = ((fx + k * t.vx) >> 4) - (x16 >> 4), oy = ((fy + k * t.vy) >> 4) - (y16 >> 4);
                    if (box_seen(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy, b.prio)) return false;
                    if (!in_output(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy)) return true;
                }
                return false;
            };
            if (debug)
                std::fprintf(stderr, "[mother3:obj] continuity obj%d jump %d,%d -> %d,%d d=%d from_q=%d shown=%d "
                             "was_seen=%d emerge=%d seen=%d out=%d way=%d run=%d pause=%d\n", a.id, ax >> 4, ay >> 4,
                             x16 >> 4, y16 >> 4, d >> 4, from_q, shown, seen_before, emerge, now_seen, real_out,
                             b.any ? int(way_unseen()) : -1, t.run, t.pause);
            // Whether the jump is walked at all is decided as before (on the
            // straight way); the route only changes how (a jump that snapped
            // still snaps: e.g. Thomas's re-staging jump in slot3, which the
            // scripted entrance takes over).
            // Not to a spot another actor stands on: the script parks actors
            // on top of each other off-screen (Kumatora and Wess 8 px apart in
            // room 210, round 16: walked there, they stood inside each other
            // in the margin); the continuity guard keeps such an actor out of
            // view until it walks (exit, hold, entrance).
            bool crowded_spot = false;
            for (int j = 0; j < actor_count && !crowded_spot; ++j) {
                const auto& o2 = actors[std::size_t(j)];
                if (o2.id == a.id || o2.virt) continue;
                crowded_spot = std::abs(m.s16(o2.o) - x16) < 12 * 16 && std::abs(m.s16(o2.o + 2) - y16) < 8 * 16;
            }
            // Not on a camera cut (the jump and the cut within 2 frames: the
            // scene changes, room 662's party put at the waterfall as the view
            // cuts there; walked, the two copies came out of one spot inside
            // each other for 30 frames at their own pace).
            const bool walk = scripted && (shown || emerge) && !now_seen && real_out && !crowded_spot && cut_age_ > 2 &&
                              (d <= kConvergeMax16 || (d <= kConvergeLong16 && b.any && way_unseen()));
            Route route;
            bool routed = false, leave = false;
            if (walk && b.any) {
                if (from_q || shown) {
                    routed = route_plan(ox0, oy0, 0, &route);
                } else {
                    // The margins showed part of it on the old spot (its box
                    // crossed the native edge): start right there if the
                    // route only takes it out of the native rect.
                    const int ox = (ox0 >> 4) - (x16 >> 4), oy = (oy0 >> 4) - (y16 >> 4);
                    const int ov = native_overlap(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy);
                    if (ov > 0 && ov < (b.x1 - b.x0) * (b.y1 - b.y0)) leave = routed = route_plan(ox0, oy0, 1, &route);
                    if (!routed) routed = route_plan(ox0, oy0, 2, &route);
                }
                if (routed) { ax = route.sx; ay = route.sy; emerge = emerge && !leave; }
            }
            if (walk) {
                // The actor's own pace for a standing destination: its last
                // straight run, if it walked right up to the jump.
                // A long walk at a slow pace still arrives within 400 frames
                // (kConvergeMaxAge drops a walk after 600).
                const int len = routed ? route.len16 : d;
                int pace = t.run >= kRunFrames && t.pause < 2 ? dist16(t.vx, t.vy) : 0;
                if (pace > 0 && len > kConvergeMax16) pace = std::max(pace, (len + 399) / 400);
                t.mode = Track::kConverge;
                t.qx16 = ax; t.qy16 = ay; t.age = 0;
                t.walk16 = std::min(pace, kConvergeStep16);
                t.wp_n = t.wp_i = 0;
                t.wp_leave = false;
                if (routed) {
                    for (int i = route.start_leg; i < route.n; ++i) {
                        t.wpx[t.wp_n] = route.x[i]; t.wpy[t.wp_n] = route.y[i]; ++t.wp_n;
                    }
                    t.wp_leave = leave;
                }
                if (!from_q) {
                    // Walking on from the actor's own walk (its last run): the
                    // walk animation toward the first move, at the run's
                    // counter, so the step cycle goes on. Before, the first
                    // frame showed the animation before the jump at the
                    // replica counter of the new one (an odd pose for a frame).
                    const int mx = (t.wp_n ? t.wpx[0] : x16) - ax, my = (t.wp_n ? t.wpy[0] : y16) - ay;
                    RomFrame f;
                    unsigned nx = 0;
                    const unsigned walk_anim = (t.run_anim & ~7u) | facing(mx, my);
                    if (t.run_anim >= 8 && (mx || my) && !rom_frame(a, walk_anim, t.run_counter, &nx, &f)) {
                        t.q_anim = static_cast<std::uint8_t>(walk_anim); t.q_counter = t.run_counter;
                    } else {
                        t.q_anim = static_cast<std::uint8_t>(before_anim); t.q_counter = anim_[std::size_t(a.id)].counter;
                    }
                }
                std::fprintf(stderr, "[mother3:obj] continuity obj%d converge from %d,%d to %d,%d (%d px%s%s) frame=%u\n",
                             a.id, ax >> 4, ay >> 4, x16 >> 4, y16 >> 4, dist16(x16 - ax, y16 - ay) >> 4,
                             emerge ? ", from the picture's edge" : "", script ? "" : ", script ended",
                             unsigned(frame_counter));
                if (routed) {
                    char pts[96];
                    int w = 0;
                    for (int i = 0; i < t.wp_n && w < 80; ++i)
                        w += std::snprintf(pts + w, sizeof pts - std::size_t(w), " %d,%d", t.wpx[i] >> 4, t.wpy[i] >> 4);
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d route%s:%s (%d px, cost %d%s) frame=%u\n", a.id,
                                 route.straight ? " straight" : route.diag ? " legs after a diagonal step" : " legs", pts,
                                 route.len16 >> 4, route.cost, leave ? ", leaves the picture from the old spot" : "",
                                 unsigned(frame_counter));
                }
            } else if (scripted && shown && !from_q && !now_seen && !real_out && b.any &&
                       t.run >= kRunFrames && t.pause < 2 && t.run_anim >= 8 && run_leaves()) {
                t.mode = Track::kExit;
                t.warp = true;
                t.hidden = false;
                t.ovx = t.vx; t.ovy = t.vy; t.age = 0; t.dash = 0;
                t.qx16 = fx + t.ovx; t.qy16 = fy + t.ovy;
                t.q_anim = t.run_anim; t.q_counter = run_counter_now(t.run_anim, t.run_counter);
                t.edge_exit = false;
                std::fprintf(stderr, "[mother3:obj] continuity obj%d warped %d,%d -> %d,%d while walking: the copy walks on, "
                             "step %d,%d anim %u frame=%u\n", a.id, fx >> 4, fy >> 4, x16 >> 4, y16 >> 4, t.ovx,
                             t.ovy, unsigned(t.q_anim), unsigned(frame_counter));
            } else if (edge_warp_on && scripted && seen_before && !shown && !from_q && !now_seen && !real_out && b.any &&
                       t.run >= kRunFrames && t.pause < 2 && t.run_anim >= 8 && [&] {
                           // (round 33, slot 5; the user) Room 35: the Rope Snake slithers right at 2
                           // px per frame in the native picture; the frame its body
                           // reaches the native right edge the script parks it out of
                           // the output (536,544), and it vanished in mid-margin. Its
                           // run carried on from the old spot leaves the native
                           // picture at once (the overlap only shrinks, gone within
                           // kLeaveFrames), then stays natively unseen until it has
                           // left the output: the copy slithers on out of the output.
                           if (!t.vx && !t.vy) return false;
                           int prev = -1;
                           bool out_native = false;
                           for (int k = 1; k <= kConvergeMaxAge; ++k) {
                               const int ox = ((fx + k * t.vx) >> 4) - (x16 >> 4), oy = ((fy + k * t.vy) >> 4) - (y16 >> 4);
                               const int x0 = b.x0 + ox, y0 = b.y0 + oy, x1 = b.x1 + ox, y1 = b.y1 + oy;
                               if (!out_native) {
                                   const int ov = native_overlap(x0, y0, x1, y1);
                                   if ((prev >= 0 && ov > prev) || k > kLeaveFrames) return false;
                                   prev = ov;
                                   out_native = ov == 0;
                                   continue;
                               }
                               if (box_seen(x0, y0, x1, y1, b.prio)) return false;
                               if (!in_output(x0, y0, x1, y1)) return true;
                           }
                           return false;
                       }()) {
                t.mode = Track::kExit;
                t.warp = true;
                t.edge_exit = true;
                t.hidden = false;
                t.ovx = t.vx; t.ovy = t.vy; t.age = 0; t.dash = 0;
                t.qx16 = fx + t.ovx; t.qy16 = fy + t.ovy;
                t.q_anim = t.run_anim; t.q_counter = run_counter_now(t.run_anim, t.run_counter);
                std::fprintf(stderr, "[mother3:obj] continuity obj%d put away %d,%d -> %d,%d at the native edge while walking: "
                             "the copy walks on out of the output, step %d,%d anim %u frame=%u\n", a.id, fx >> 4, fy >> 4,
                             x16 >> 4, y16 >> 4, t.ovx, t.ovy, unsigned(t.q_anim), unsigned(frame_counter));
            } else if (shown || from_q) {
                std::fprintf(stderr, "[mother3:obj] continuity obj%d jump %d,%d -> %d,%d (%d px) snapped frame=%u\n",
                             a.id, ax >> 4, ay >> 4, x16 >> 4, y16 >> 4, d >> 4, unsigned(frame_counter));
            }
        };
        bool pend_done = false;   // this frame decided a jump deferred from the last one
        if (jump && t.mode != Track::kExit) {
            t.mode = Track::kNone;
            const bool from_q = prev_mode != Track::kNone;
            t.pend = false;
            // (round 33, slot 5) its pieces this frame already at the new spot
            // (the game hid it for the put: no entry of the old OAM, they are
            // drawn from ROM where it now is), so nothing is stale: decided now.
            // Deferred, the Rope Snake was missing for the jump frame.
            bool fresh_pieces = false;
            if (edge_warp_on && b.any) {
                const int cx = (b.x0 + b.x1) / 2;
                const int osx = a.sx + ((t.x16 >> 4) - (x16 >> 4)), osy = a.sy + ((t.y16 >> 4) - (y16 >> 4));
                const int dn = std::abs(cx - a.sx) + std::abs(b.y1 - a.sy), dold = std::abs(cx - osx) + std::abs(b.y1 - osy);
                fresh_pieces = dn + 32 < dold;
            }
            if (!from_q && !a.culled && !fresh_pieces) {
                t.pend = true;
                t.pend_x16 = t.x16; t.pend_y16 = t.y16;
                t.pend_shown = prev_shown; t.pend_seen = was_seen; t.pend_anim = t.anim;
                t.pend_script = script || was_script;
                if (debug)
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d jump %d,%d -> %d,%d drawn from the old OAM: "
                                 "decided next frame\n", a.id, t.x16 >> 4, t.y16 >> 4, x16 >> 4, y16 >> 4);
            } else {
                decide_jump(from_q, t.x16, t.y16, prev_shown, was_seen, t.anim, script || was_script);
            }
        } else if (t.pend) {
            // The frame after a deferred jump (no new jump): decided now, from
            // the spot before it; the run before it ends here.
            t.pend = false;
            pend_done = true;
            if (t.mode == Track::kNone)
                decide_jump(false, t.pend_x16, t.pend_y16, t.pend_shown, t.pend_seen, t.pend_anim, t.pend_script);
            t.run = 0; t.run_seen = false; t.pause = 0; t.last_k = 0;
        }
        // 3) a straight run that stops out of the native picture
        // Outward: carried on, the body box's overlap with the native rect
        // never grows and is gone within kLeaveFrames (camera still). The
        // overlap can only hold transparent or BG0-covered pixels (the actor
        // is unseen), and the copy is never drawn inside the native rect, so
        // it must leave it at once: an actor that stops under the letterbox
        // box and would walk along it is left alone.
        // (round 19) rows the game covers with its letterbox box count as out
        // of the picture: the copy is drawn there (slot 1's Salsa walked down
        // under the bottom box at 1/4 px per frame and stood there visible)
        auto overlap = [&](int x0, int y0, int x1, int y1) {
            const int w = std::min(x1, 240) - std::max(x0, 0);
            if (w <= 0) return 0;
            int h = 0;
            for (int y = std::max(y0, 0); y < std::min(y1, 160); ++y)
                if (!(cover.rows.test(std::size_t(y)) && b.prio > cover.prio)) ++h;
            return w * h;
        };
        auto outward_by = [&](int vx, int vy) {
            int prev = overlap(b.x0, b.y0, b.x1, b.y1);
            for (int k = 1; k <= kLeaveFrames; ++k) {
                const int ox = (k * vx) >> 4, oy = (k * vy) >> 4;
                const int now = overlap(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy);
                if (now > prev) return false;
                if (!now) return true;
                prev = now;
            }
            return false;
        };
        auto outward = [&] {
            int prev = overlap(b.x0, b.y0, b.x1, b.y1);
            for (int k = 1; k <= kLeaveFrames; ++k) {
                const int ox = (k * t.vx) >> 4, oy = (k * t.vy) >> 4;
                const int now = overlap(b.x0 + ox, b.y0 + oy, b.x1 + ox, b.y1 + oy);
                if (now > prev) return false;
                if (!now) return true;
                prev = now;
            }
            return false;
        };
        // (round 25, slot 8) a walker slower than 1 px per frame skips a step on
        // every other frame: such a frame in its walk animation is no stop (room
        // 37's Bronson: an exit started on it, was released when he stepped on and
        // started again a frame later, its walk cycle jumping each time).
        // MOTHER3_WS_SLOW_STOP=0: old.
        static const bool slow_stop = env_on("MOTHER3_WS_SLOW_STOP");
        const bool half_step = slow_stop && (anim & 8) && std::max(std::abs(t.vx), std::abs(t.vy)) < 16;
        // (round 26, slot 6) a slow walker the script stops in its walk
        // animation (room 49: Lucas stops at 240,320 with anim 0x58) never had a
        // stop: half_step skipped the first still frame and the second has pause
        // 1, so no exit and he stood over the bar ~590 frames. Its stop is taken
        // on the third still frame (its run lives through two: a late hook read
        // beside its natural still frame, 0,0,2v, is no stop); a one-frame stall
        // of the walk is still no stop. MOTHER3_WS_SLOW_STOP2=0: off.
        static const bool slow_stop2 = env_on("MOTHER3_WS_SLOW_STOP2");
        const bool stop = t.mode == Track::kNone && !moved && t.run >= kRunFrames &&
                          (half_step ? slow_stop2 && t.pause == 2 : t.pause == 0);
        if (debug && stop)
            std::fprintf(stderr, "[mother3:obj] continuity obj%d stop: run %d step %d,%d seen-in-run %d seen %d out %d script %d\n",
                         a.id, t.run, t.vx, t.vy, t.run_seen, now_seen, real_out, script);
        // MOTHER3_WS_TURN_EXIT=0: no exit after a turn (below).
        static const bool chain_on = [] { const char* e = std::getenv("MOTHER3_WS_TURN_EXIT"); return !(e && *e == '0'); }();
        const bool stop_seen = now_seen;
        if (debug && stop)
            std::fprintf(stderr, "[mother3:obj] continuity obj%d stop chain %d (%d,%d) out %d outward %d dist %d box %d,%d-%d,%d\n",
                         a.id, t.chain ? 1 : 0, t.chain_vx, t.chain_vy, real_out, outward() ? 1 : 0,
                         t.run * std::max(std::abs(t.vx), std::abs(t.vy)), b.x0, b.y0, b.x1, b.y1);
        // (a run of the Draco scene with no walk/run animation - a throw, the
        // child's pose step - is no exit; the Pigmasks fleeing with their run
        // animation still run on out)
        const bool thrown = draco_scene_ && (!(t.run_anim & 8) || m.u16(a.o + 0x88) == 0x073);   // (0x073: the child)
        // (round 25, slot 8) a kGoneForGood actor's run counts from 28 px: the
        // run bookkeeping loses 1-2 frames at its start (the first step after a
        // stop, the hook's 0/v/2v readings); room 37's Bronson walks exactly 32
        // px down at 0.5 px per frame and read run 62 = 31 px: no exit, he
        // stood visible over the lifted bar's rows and popped out.
        // (the round-25 native entries only; MOTHER3_WS_GONE_RUN28=0: off)
        static const bool run28 = [] { const char* e = std::getenv("MOTHER3_WS_GONE_RUN28"); return !(e && *e == '0'); }();
        const GoneForGood* gg28 = gone_for_good_entry(room, m.u16(a.o + 0x88));
        const int run_min16 = run28 && gg28 && gg28->native ? 28 * 16 : kRunDistance16;
        // (round 27b, slot 1) a visible actor whose pieces are nowhere near its
        // RAM spot (no lead sample: drawn in the air, room 45's Lucas thrown up
        // by the train, his OAM ~180 px above his map spot) is no walker: the
        // exit copy stood on the tracks at his map spot for a frame.
        // MOTHER3_WS_AIR_EXIT=0: old.
        static const bool air_exit = env_on("MOTHER3_WS_AIR_EXIT");
        const bool airborne = air_exit && !a.culled && !a.virt && b.any && !a.lead;
        // (round 37, slot 6) a stop listed in kStopStays is no exit (nor again / after a turn)
        // (round 44, room 229: the Pigmask flies off to the right and stops 28
        // px past the native edge on the very frame the scene begins to fade
        // out, gGame.mode 7) the script's fade counts as the script: he flies
        // on out of the picture while it darkens. MOTHER3_WS_FADE_EXIT=0: off.
        static const bool fade_exit = env_on("MOTHER3_WS_FADE_EXIT");
        const bool fades_out = fade_exit && script_ago_ <= 4 && m.u8(kGame) == 7;
        const bool stays_here = stop_stays(room, m.u16(a.o + 0x88), x16 >> 4, y16 >> 4);
        if (stop && stays_here && script)
            std::fprintf(stderr, "[mother3:obj] continuity obj%d stops at %d,%d: stays there (kStopStays) frame=%u\n", a.id,
                         x16 >> 4, y16 >> 4, unsigned(frame_counter));
        if (stays_here) {
            // no exit from this spot
        } else if (stop && (script || fades_out) && !thrown && !airborne && t.run * std::max(std::abs(t.vx), std::abs(t.vy)) >= run_min16 &&
            t.run_seen && !stop_seen && real_out && outward()) {
            t.mode = Track::kExit;
            t.fade_kept = false;
            t.ovx = t.vx; t.ovy = t.vy; t.age = 0; t.dash = 0;
            // Continue from where the copy was last drawn: the hardware
            // position of a visible actor (its OAM may trail RAM by a step).
            const int lx = a.culled || !a.lead ? 0 : a.lead_x - delta_x, ly = a.culled || !a.lead ? 0 : a.lead_y - delta_y;
            t.qx16 = x16 + lx * 16 + t.ovx; t.qy16 = y16 + ly * 16 + t.ovy;
            t.q_anim = t.run_anim; t.q_counter = run_counter_now(t.run_anim, t.run_counter);
            std::fprintf(stderr, "[mother3:obj] continuity obj%d exit at %d,%d step %d,%d anim %u run %d%s frame=%u\n",
                         a.id, x16 >> 4, y16 >> 4, t.ovx, t.ovy, unsigned(t.q_anim), t.run,
                         fades_out && !script ? " as the scene fades out" : "", unsigned(frame_counter));
            t.mex = false;
        } else if (t.mex && t.mode == Track::kNone && !moved && t.pause >= 4 && script && !now_seen && real_out &&
                   unsigned(frame_counter) - t.mex_frame <= 90 &&
                   std::max(std::abs(x16 - t.mex_x16), std::abs(y16 - t.mex_y16)) <= 16 * 16 &&
                   outward_by(t.mex_vx, t.mex_vy)) {
            // (round 19) it stopped again near where an exit was released by
            // one more step or a shuffle: the exit goes on from here in the
            // remembered direction, with that walk, at that pace
            t.mex = false;
            t.mode = Track::kExit;
            t.ovx = t.mex_vx; t.ovy = t.mex_vy; t.age = 0; t.dash = 0;
            t.qx16 = x16 + t.ovx; t.qy16 = y16 + t.ovy;
            t.q_anim = t.mex_anim; t.q_counter = t.mex_counter;
            std::fprintf(stderr, "[mother3:obj] continuity obj%d exit again at %d,%d step %d,%d anim %u frame=%u\n", a.id,
                         x16 >> 4, y16 >> 4, t.ovx, t.ovy, unsigned(t.q_anim), unsigned(frame_counter));
        } else if (stop && script && t.chain && !t.run_seen && unsigned(frame_counter) - t.chain_frame <= 90 &&
                   !stop_seen && real_out && outward_by(t.chain_vx, t.chain_vy) && chain_on) {
            // (round 20, slot 1) a seen run turned without a stop into a short
            // unseen one that stops out of the native picture (Fassad walked
            // down behind the bottom letterbox box, then 15 px right, and
            // waited there for Salsa in plain view in the margin): the copy
            // exits from here in the seen run's direction, with its walk.
            t.chain = false;
            t.mex = false;
            t.mode = Track::kExit;
            t.ovx = t.chain_vx; t.ovy = t.chain_vy; t.age = 0; t.dash = 0;
            t.qx16 = x16 + t.ovx; t.qy16 = y16 + t.ovy;
            t.q_anim = t.chain_anim; t.q_counter = t.chain_counter;
            std::fprintf(stderr, "[mother3:obj] continuity obj%d exit after a turn at %d,%d step %d,%d anim %u frame=%u\n",
                         a.id, x16 >> 4, y16 >> 4, t.ovx, t.ovy, unsigned(t.q_anim), unsigned(frame_counter));
        } else if (t.mex && unsigned(frame_counter) - t.mex_frame > 90) {
            t.mex = false;
        }
        // 3b) a scripted entrance. The event script will walk this actor
        // (walk cue), which stands natively unseen and is not shown in the
        // margins (or was just put here by a jump), and the first leg of the
        // walk brings it into the native picture: natively it waits out of
        // view. The copy is kept beyond the output edge on that leg's line and
        // walks in so that it stands on the spot as the walk starts (the
        // native picture shows the actor only after that). Only standing
        // 8-way actors (animation < 8, walk animation 8 + facing drawable),
        // and only when the way back from the spot to beyond the output edge
        // stays natively unseen. A jump deferred to the next frame (section 2:
        // this frame's pieces are the old OAM, so the body's bounds and
        // whether it is seen are not known yet) is taken as the jump on the
        // frame that decides it, after the jump's own walk/exit rules.
        const bool put = jump || pend_done;
        if (t.mode == Track::kNone && script && cue.valid && a.id >= 5 && !t.pend && (!moved || put) && !now_seen &&
            (!t.shown || put) && anim < 8) {
            int dx = 0, dy = 0, len = 0;
            if (cue_leg(cue, x16 >> 4, y16 >> 4, &dx, &dy, &len)) {
                // Into the native picture: on the leg's axis the body is outside
                // the native span and the leg reaches it (the other axis is
                // left to the camera, which a cutscene often pans meanwhile).
                const int lo = dx ? ob.x0 : ob.y0, hi = dx ? ob.x1 : ob.y1, span = dx ? 240 : 160, s = dx ? dx : dy;
                const bool into = s > 0 ? hi <= 0 && hi + len > 0 : lo >= span && lo - len < span;
                const int hide = hide_px(dx, dy);
                bool clear = into;
                for (int k = 0; k <= hide && clear; ++k)
                    clear = !box_native(ob.x0 - k * dx, ob.y0 - k * dy, ob.x1 - k * dx, ob.y1 - k * dy);
                const unsigned walk = 8u | facing(dx, dy);
                RomFrame f;
                unsigned nx = 0;
                if (clear && !rom_frame(a, walk, 0, &nx, &f)) {
                    t.mode = Track::kEnter;
                    t.eput = false;
                    t.eappear = false;
                    t.egroup = 8; t.elead = -1;
                    t.edx = dx; t.edy = dy;
                    t.ev16 = std::max(cue.v16, 1);   // its own speed (round 16c: also a run's 4-8 px)
                    t.edist16 = t.ehide16 = hide * 16;
                    t.eidle = t.ehand = t.ehold = 0;
                    t.eexact = false;
                    t.q_anim = static_cast<std::uint8_t>(walk);
                    t.q_counter = 0;
                    t.age = 0;
                    t.hidden = true;
                    enter_place();
                    std::fprintf(stderr,
                                 "[mother3:obj] continuity obj%d entrance: waits at %d,%d, walk to %d,%d (leg %d,%d) at %d/16 px, "
                                 "%s %d frames frame=%u\n",
                                 a.id, x16 >> 4, y16 >> 4, cue.tx, cue.ty, dx, dy, cue.v16, cue.exact ? "in" : "not before",
                                 cue.wait, unsigned(frame_counter));
                }
            }
        }
        // 3c) a put entrance (user request, slot5 room 17: two villagers
        // carrying logs). The script will show this hidden actor (cmd 0x5A),
        // put it on a spot inside the output that the native picture does not
        // show (the letterbox box rows, which the HUD layout uncovers) and move
        // it from there (PutCue). Natively it appears behind the box; in the
        // output it popped in on the spot. Its copy now walks in from beyond
        // the output edge along its first leg, at an even pace (at most
        // kConvergeStep16), to stand on the spot when that move starts. Only
        // when the cue is exact, the pace fits and the way from the spot back
        // beyond the output edge stays natively unseen.
        if (t.mode == Track::kNone && a.virt && !a.appear && !a.vanish && !a.in_place && script && pcue.exact && !now_seen &&
            real_out) {
            const int dx = pcue.dx, dy = pcue.dy;
            const int hide = hide_px(dx, dy);
            bool clear = true;
            for (int k = 0; k <= hide && clear; ++k)
                clear = !box_seen(ob.x0 - k * dx, ob.y0 - k * dy, ob.x1 - k * dx, ob.y1 - k * dy, b.prio);
            const int frames = std::max(pcue.wait_step, 1);
            // At the first move's own speed, at most kNatFast faster (round 16c).
            const int pv = pcue.v16 > 0 ? pcue.v16 : 8;
            const bool fits = (long long)hide * 16 <= (long long)frames * std::max(1, (pv * 9 + 7) / 8);
            const unsigned walk = 8u | facing(dx, dy);
            RomFrame f;
            unsigned nx = 0;
            if (clear && fits && !rom_frame(a, walk, 0, &nx, &f)) {
                t.mode = Track::kEnter;
                t.eput = true;
                t.eappear = false;
                t.egroup = 8; t.elead = -1;
                t.edx = dx; t.edy = dy;
                t.ev16 = 0;
                t.edist16 = t.ehide16 = hide * 16;
                t.eidle = t.ehand = t.ehold = 0;
                t.eexact = true;
                t.q_anim = static_cast<std::uint8_t>(walk);
                t.q_counter = 0;
                t.age = 0;
                t.hidden = true;
                put_place();
                std::fprintf(stderr,
                             "[mother3:obj] continuity obj%d put entrance: put at %d,%d in %d frames, first move %d,%d at "
                             "%d/16 px in %d frames; walks in from %d px frame=%u\n",
                             a.id, pcue.x, pcue.y, pcue.wait_put, dx, dy, pcue.v16, pcue.wait_step, hide,
                             unsigned(frame_counter));
            }
        }
        // 3d) an appear entrance (user report after 1ed435b, slot5 room 88:
        // Boney "spawns in the middle of nowhere"). A hidden actor that stands
        // inside the output, natively unseen, and that the script will show
        // where it stands and move at once (PutCue::appear, never exact: the
        // CALLFs before it). Natively it appears off-screen and runs into the
        // picture; in the output it popped in 18 px beside the native edge.
        // Its copy now walks in from beyond the output edge along the first
        // move's leg (with the run animation for a move of >= 2 px per frame)
        // at the move's own speed, faster when the lower-bound wait in view is
        // shorter (put_place, at most kChaseStep16), and stands on the spot
        // until the show; the actor's own move then takes over (hand-over as
        // above) or, shown before the copy arrives, is chased or snapped as a
        // scripted entrance. Only when the way back beyond the output edge
        // stays natively unseen.
        // Not while another actor stands on (or walks in to) the same spot:
        // the room-654 Pigmasks are shown 8 px apart, one after the other
        // walked off it; both copies stood on top of each other in the
        // margin for 80 frames (round 16). The later one waits for the spot.
        // Round 17 (slot 3: the golem waited for the Pigmask's spot, set off
        // late at its own pace and jumped 37 px when the native picture showed
        // it): an actor on the spot that walks in now (its own entrance) or
        // that the script walks off is a LEAD, not a block: the copy walks in
        // behind it, kLeadGap16 back along its leg (put_place).
        // Off by default (round 17 triage, room 231: a creature given such an
        // entrance walked at twice its pace into another's copy and vanished
        // mid-margin); MOTHER3_WS_FOLLOW=1 turns it on.
        static const bool follow_on = [] { const char* e = std::getenv("MOTHER3_WS_FOLLOW"); return e && *e == '1'; }();
        bool crowded = false;
        int lead = -1;
        for (int j = 0; j < actor_count && !crowded; ++j) {
            const auto& o2 = actors[j];
            if (o2.id == a.id) continue;
            const int ox16 = o2.virt ? o2.vx16 : m.s16(o2.o), oy16 = o2.virt ? o2.vy16 : m.s16(o2.o + 2);
            const auto& t2 = tracks_[std::size_t(o2.id)];
            const bool there = !o2.virt || (t2.valid && t2.mode == Track::kEnter);
            if (!(there && std::abs(ox16 - x16) < 20 * 16 && std::abs(oy16 - y16) < 12 * 16)) continue;
            if (follow_on && ((t2.valid && t2.mode == Track::kEnter) || (plans_fresh && plans[std::size_t(o2.id)].move))) {
                if (lead < 0) lead = o2.id;
            } else {
                crowded = true;
            }
        }
        if (crowded) lead = -1;
        if (t.mode == Track::kNone && a.appear && script && pcue.valid && pcue.appear && pcue.step && !now_seen &&
            real_out && !crowded && !emerges_in_place(m.u16(a.o + 0x88))) {
            const int dx = pcue.dx, dy = pcue.dy;
            const int hide = hide_px(dx, dy);
            bool clear = true;
            for (int k = 0; k <= hide && clear; ++k)
                clear = !box_seen(ob.x0 - k * dx, ob.y0 - k * dy, ob.x1 - k * dx, ob.y1 - k * dy, b.prio);
            const unsigned f8 = facing(dx, dy);
            RomFrame f;
            unsigned nx = 0;
            unsigned group = 8;
            if (pcue.v16 >= kRunPace16 && !rom_frame(a, 24u | f8, 0, &nx, &f)) group = 24;
            if (clear && !rom_frame(a, group | f8, 0, &nx, &f)) {
                t.mode = Track::kEnter;
                t.eput = true;
                t.eappear = true;
                t.egroup = static_cast<std::uint8_t>(group);
                t.elead = static_cast<std::int8_t>(lead);
                t.edx = dx; t.edy = dy;
                t.ev16 = std::max(pcue.v16, 1);
                t.edist16 = t.ehide16 = hide * 16;
                t.eidle = t.ehand = t.ehold = 0;
                t.eexact = false;
                t.q_anim = static_cast<std::uint8_t>(group | f8);
                t.q_counter = 0;
                t.age = 0;
                t.hidden = true;
                put_place();
                std::fprintf(stderr,
                             "[mother3:obj] continuity obj%d appear entrance: shown at %d,%d, first move %d,%d at %d/16 px "
                             "not before %d frames; walks in from %d px (anim group %u)%s frame=%u\n",
                             a.id, x16 >> 4, y16 >> 4, dx, dy, pcue.v16, pcue.wait_step, hide, group,
                             lead >= 0 ? ", behind an earlier walker" : "", unsigned(frame_counter));
            }
        }
        // 4) run bookkeeping. One frame without a step does not end a run
        // (hook timing); a step of 2v continues it (twice in a row: the speed
        // doubled).
        if (jump) {
            // A deferred jump keeps the run before it for its decision.
            if (!t.pend) { t.run = 0; t.run_seen = false; t.pause = 0; t.last_k = 0; }
        } else if (!moved) {
            if (++t.pause >= (half_step && slow_stop2 ? 3 : 2)) { t.run = 0; t.run_seen = false; t.last_k = 0; }
        } else {
            int k = t.run > 0 ? run_multiple(sx, sy, t.vx, t.vy) : 0;
            // (round 28, slot 6) kSubpxRuns: a slide whose RAM step jitters by
            // 1/16 px (room 429's banana peel) is one run, so it can stop out
            // of the native picture and get its exit copy
            if (!k && t.run > 0 && subpx_run(room, sprite)) k = run_multiple_near(sx, sy, t.vx, t.vy);
            if (k) {
                t.run += 1 + t.pause;   // frames elapsed
                if (k == 2 && t.last_k == 2 && !t.pause) { t.vx = sx; t.vy = sy; }
                t.last_k = k;
            } else {
                // (round 20) a turn without a stop: remember a seen run it ends
                t.chain = t.run > 0 && t.run_seen && script &&
                          t.run * std::max(std::abs(t.vx), std::abs(t.vy)) >= kRunDistance16;
                if (t.chain) {
                    t.chain_vx = t.vx; t.chain_vy = t.vy;
                    t.chain_anim = t.run_anim; t.chain_counter = t.run_counter;
                    t.chain_frame = unsigned(frame_counter);
                }
                t.vx = sx; t.vy = sy; t.run = 1; t.run_seen = was_seen; t.last_k = 1;
            }
            t.pause = 0;
            t.run_seen = t.run_seen || now_seen;
            if (anim == t.anim) {
                t.run_anim = static_cast<std::uint8_t>(anim);
                t.run_counter = a.culled ? anim_[std::size_t(a.id)].counter : m.u16(a.o + 0x92);
                t.run_aspeed = static_cast<std::int8_t>(m.u8(a.o + 0x8E));
                t.run_cframe = unsigned(frame_counter);   // (round 25)
            }
            // Its averaged RAM pace while it runs (the run's step can read 2v).
            if (pace_[std::size_t(a.id)].now16 > 0) t.run_pace16 = pace_[std::size_t(a.id)].now16;
        }
        t.x16 = x16; t.y16 = y16; t.anim = static_cast<std::uint8_t>(anim); t.seen = now_seen;
        t.shown = !now_seen && real_out;
        if (t.mode == Track::kEnter && t.eidle >= 2) {
            t.hidden = false;   // arrived early and stands on its spot: the actor itself is drawn
        } else if (t.mode != Track::kNone) {
            auto& s = show[std::size_t(a.id)];
            s.active = true;
            s.dx = (t.qx16 >> 4) - (x16 >> 4);
            s.dy = (t.qy16 >> 4) - (y16 >> 4);
        }
        // LEAVING: a script-fixed priority (sub_0802F2CC) on an actor that runs
        // out of the native picture through the margins (script mode, a
        // straight run >= 32 px seen natively, in the output; its box still
        // across the native edge: the overlap only shrinks and is gone within
        // kLeaveFrames; already out: never heading back into the natively
        // seen area), i.e. the run an exit continuation would
        // carry on. Its MARGIN pixels follow the map like its exit copy (K3);
        // its native pixels are the hardware's as always. Before, the Pigmask
        // (slot3) crossed the tree's edge in front of the foliage until he
        // stopped, then his copy vanished behind it at once.
        t.leaving = t.mode == Track::kNone && script && (m.u8(a.o + 0xC7) & 1) && real_out &&
                    t.run >= kRunFrames && t.pause < 2 && t.run_seen &&
                    t.run * std::max(std::abs(t.vx), std::abs(t.vy)) >= kRunDistance16 &&
                    (overlap(b.x0, b.y0, b.x1, b.y1) ? outward() : !heads_into_view(t.vx, t.vy));
        leaving[std::size_t(a.id)] = t.leaving;
    }
    // Leaving actors' own pieces (body, shadow) with the priority the guest
    // would store from the map cell under their feet. Only their margin
    // pixels change: native pixels of a non-presented actor are never drawn
    // here. Head/body split as in push_rom (piece dy vs gUnknown_02001008;
    // a bound piece's lead already holds the phase).
    // (round 36, slot 2; the user) Room 327: the party
    // rides the octopus taxi (obj5, 0x0AA, map priority 3) up out of the
    // picture; the riders' script-fixed priority 2 keeps them on it natively.
    // Leaving, their margin pixels took the map's 3, tied with the octopus, and
    // the depth rank (its feet lower: in front) drew its head over them row by
    // row ("TAXI" showed), until the fade gave them back their 2. An actor
    // moving with it (same run step) that it covers natively stays covered: its
    // map priority is capped there (exit copies too). MOTHER3_WS_LEAVE_RIDE=0: off.
    std::array<int, 25> ride_cap;
    ride_cap.fill(3);
    {
        static const bool ride_on = env_on("MOTHER3_WS_LEAVE_RIDE");
        for (int i = 0; ride_on && i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.id < 0 || a.id >= 25) continue;
            const auto& ta = tracks_[std::size_t(a.id)];
            if (!leaving[std::size_t(a.id)] && ta.mode != Track::kExit) continue;
            if (!ta.vx && !ta.vy) continue;
            int own = 4, own_order = 127;
            int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20);
            for (const auto& p : pieces) {
                if (p.owner != a.id || p.kind > 1) continue;
                own = std::min(own, p.priority); own_order = std::min(own_order, p.order);
                x0 = std::min(x0, p.x); y0 = std::min(y0, p.y);
                x1 = std::max(x1, p.x + piece_w(p)); y1 = std::max(y1, p.y + piece_h(p));
            }
            if (own > 3) continue;
            auto& cap = ride_cap[std::size_t(a.id)];
            for (const auto& q : pieces) {
                if (q.owner < 0 || q.owner >= 25 || q.owner == a.id || q.kind > 1) continue;
                // rides only: the octopus taxi (a cap for any lockstep carrier could put a
                // script-fixed walker back in front of foliage, bug K3)
                if (m.u16(kObjects + kObjectStride * std::uint32_t(q.owner) + 0x88) != 0x0AA) continue;
                const auto& tq = tracks_[std::size_t(q.owner)];
                if (leaving[std::size_t(q.owner)] || tq.mode == Track::kExit) continue;
                if (tq.run < kRunFrames || tq.vx != ta.vx || tq.vy != ta.vy) continue;   // not moving with it
                if (q.x >= x1 || q.x + piece_w(q) <= x0 || q.y >= y1 || q.y + piece_h(q) <= y0) continue;
                if (q.priority > own) cap = std::min(cap, q.priority - 1);
                else if (q.priority == own && own_order < q.order) cap = std::min(cap, own);
            }
        }
    }
    for (int i = 0; i < actor_count; ++i) {
        const auto& a = actors[i];
        if (!leaving[std::size_t(a.id)] || show[std::size_t(a.id)].active) continue;
        ActorPriority r;
        if (!guest_priority(m, a.o, m.s16(a.o), m.s16(a.o + 2), &r, true)) continue;
        const int feet = !a.culled && a.lead ? a.sy + a.lead_y : a.sy + delta_y;
        for (auto& p : pieces) {
            if (p.owner != a.id || p.kind > 2) continue;
            p.priority = std::min(ride_cap[std::size_t(a.id)],
                                  int((p.kind == 2 ? r.b8 : p.y - feet >= prio_split ? r.ba : r.b9) & 3));
        }
        if (debug) std::fprintf(stderr, "[mother3:obj] continuity obj%d leaving: map priority %u/%u/%u (fixed %u) cap %d\n",
                                a.id, r.b8, r.b9, r.ba, m.u8(a.o + 0xB9), ride_cap[std::size_t(a.id)]);
    }
    // ---- continuity guard (round 16; docs "Continuity guard")
    // The user's rule for the margins: an actor never appears out of nothing,
    // vanishes or teleports where natively nobody sees it; it walks in from
    // beyond the output edge, walks out of it, or walks over. The overrides
    // above cover the cases measured before (exits, scripted/put/appear
    // entrances with their cues, short jumps); this final pass checks what
    // the OUTPUT presents of every actor against the frame before, whatever
    // decided it, and replaces a discontinuity by a guard copy:
    //  * POP-IN: presented now, not before, natively unseen, inside the output
    //    away from its edges. The copy starts just beyond the nearest output
    //    edge whose way in stays natively unseen and walks to the actor.
    //  * JUMP: presented on both frames, natively unseen on both, more than
    //    24 px apart (world). The copy walks from the old spot.
    //  * VANISH: presented before inside the output away from its edges,
    //    natively unseen, not presented now (hidden, released or put out of
    //    the output). The copy walks on in its last direction (a standing one:
    //    out through the nearest edge) until it has left the output.
    // A copy chases the actor's presented place in axis-aligned legs (the way
    // in first, like the game's own walks), at the actor's pace or 1 px per
    // frame, faster when the actor would otherwise be natively seen before
    // the copy meets it (at most 6 px per frame: the run animation above
    // 2 px), and hands over when it is within a pixel. If the native picture
    // shows the actor first, the actor is drawn where it is. Measured by the
    // presentation audit (MOTHER3_WS_ACTOR_AUDIT=2) over the story films.
    if (guard_on) {
        // The output's visible rows: with a cutscene letterbox or dialogue
        // window up (BG0 covering native rows at the top and at the bottom)
        // the HUD layout puts its bars at the output's top and bottom edges,
        // in front of every actor; an actor wholly behind them is not seen
        // there either (Flint and Boney, put under the letterbox box in room
        // 210, walk out from behind it).
        // The layout puts the top bar (its rows) at the output top and a
        // mirrored bar of the same height at the output bottom; the box rows
        // in between show the world (the box group only covers its own
        // columns while a message is up).
        int ctop = 0, cbot = 0;
        while (ctop < 160 && cover.rows.test(std::size_t(ctop))) ++ctop;
        while (cbot < 160 && cover.rows.test(std::size_t(159 - cbot))) ++cbot;
        if (!ctop || !cbot || ctop + cbot >= 160 || ctop > 40) ctop = 0;
        const int vis_y0 = top_ + ctop, vis_y1 = top_ + height_ - ctop;
        // A room's first frames (the room script places its actors while the
        // picture fades in) start no guard; nor a room-load mode frame.
        if (room != guard_room_ || !contiguous) { guard_room_ = room; guard_room_age_ = 0; }
        else if (!repeat) ++guard_room_age_;
        // Copies start in a cutscene (script mode, or the frame it ends) only,
        // like the other continuity overrides: free-roaming creatures (a frog
        // hopping in room 31, a gull in room 852) move fast on their own.
        const unsigned gmode = m.u8(kGame);
        const bool settled = guard_room_age_ >= kGuardRoomSettle && gmode != 6 && gmode != 7 && (script || was_script);
        // (round 51) entrances only: whoever the fade shows standing is there
        // (Salsa in room 51 was held out of view as a pop-in)
        const bool fade_settled = fade_plan && guard_room_age_ >= kGuardRoomSettle;
        auto in_vis = [&](int x0, int y0, int x1, int y1) {
            return x1 > left_ && x0 < left_ + width_ && y1 > vis_y0 && y0 < vis_y1;
        };
        struct Now { bool listed = false, known = false, vis = false, seen = false, blink = false; int i = -1;
                     bool raw_shown = false; int rx16 = 0, ry16 = 0;
                     int x16 = 0, y16 = 0, fx16 = 0, fy16 = 0, bx0 = 0, by0 = 0, bx1 = 0, by1 = 0; unsigned sprite = 0; };
        std::array<Now, 25> now{};
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[std::size_t(i)];
            auto& n = now[std::size_t(a.id)];
            const auto& b = body[std::size_t(a.id)];
            const auto& t = tracks_[std::size_t(a.id)];
            const auto& s = show[std::size_t(a.id)];
            n.listed = true; n.i = i;
            n.sprite = m.u16(a.o + 0x88);
            // A staged actor (kStaging) is drawn on the spot the script will
            // put it on, not its RAM parking spot: room 14's Claus, drawn at
            // 328,280 from before the scene, read as a 24 px jump at the put
            // from his parking spot 304,287 and walked over (round 17, he stands; only the camera moves).
            n.x16 = a.virt || a.staged ? a.vx16 : m.s16(a.o);
            n.y16 = a.virt || a.staged ? a.vy16 : m.s16(a.o + 2);
            if (!b.any || !phase_known) continue;
            const int ax = (n.x16 >> 4) - cam_x, ay = (n.y16 >> 4) - cam_y;
            n.bx0 = b.x0 - ax; n.by0 = b.y0 - ay; n.bx1 = b.x1 - ax; n.by1 = b.y1 - ay;
            // On a jump frame the bound pieces are the old OAM (RAM leads
            // the displayed OAM by a frame): a body far from the feet is not
            // this frame's place (Boney's put in room 210 read as a walk out
            // from behind the letterbox and popped in). Decided next frame.
            const int bcx = (n.bx0 + n.bx1) / 2;
            if (bcx < -40 || bcx > 40 || n.by1 < -24 || n.by1 > 40) continue;
            n.known = true;
            if (s.active) {
                n.fx16 = n.x16 + s.dx * 16; n.fy16 = n.y16 + s.dy * 16;
                n.vis = !(t.mode == Track::kExit && t.hidden) &&
                        in_vis(b.x0 + s.dx, b.y0 + s.dy, b.x1 + s.dx, b.y1 + s.dy);
            } else if ((a.virt && !a.in_place) || a.parked) {
                n.fx16 = n.x16; n.fy16 = n.y16;   // only ever drawn as a copy / parked: not presented
            } else {
                n.fx16 = n.x16; n.fy16 = n.y16;
                n.vis = in_vis(b.x0, b.y0, b.x1, b.y1);
                n.seen = b.seen;
            }
        }
        for (int id = 0; id < 25; ++id) {
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
            auto& n = now[std::size_t(id)];
            n.blink = id < 5 ? ((m.u8(obj0 + 0xCA) & 1) || (m.u8(o + 0xCA) & 1)) : (m.u8(o + 0xCA) & 1);
            n.raw_shown = (m.u8(o + 0xBC) & 3) == 3;
            n.rx16 = m.s16(o); n.ry16 = m.s16(o + 2);
        }
        // Audit: a party member that stands in the output through a cutscene and
        // that the native picture never shows (kParkedParty's kind of defect).
        {
            static const int level = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
            struct Still { int x16 = 0, y16 = 0, frames = 0, room = -1; };
            static std::array<Still, 5> still{};
            for (int id = 0; level >= 2 && id < 5; ++id) {
                const auto& n = now[std::size_t(id)];
                auto& s = still[std::size_t(id)];
                const bool same = s.room == int(room) && s.x16 == n.fx16 && s.y16 == n.fy16;
                // (a map corner: where scripts put the party out of the way; told
                // from the fade-in on, in any scene)
                const bool corner = n.fx16 <= 24 * 16 && n.fy16 <= 24 * 16;
                if (!(script_mode || (corner && m.u8(kGame))) || !n.vis || n.seen || !same) s = Still{n.fx16, n.fy16, 0, int(room)};
                else if (++s.frames == (corner ? 4 : 40))
                    std::fprintf(stderr, "[mother3:audit2] parked party obj%d spr %03x at %d,%d natively unseen room=%u frame=%u\n", id,
                                 unsigned(m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88)), s.x16 >> 4, s.y16 >> 4,
                                 unsigned(room), unsigned(frame_counter));
            }
        }
        // Screen box of feet (world 1/16 px) + a relative box.
        auto sbox = [&](int fx16, int fy16, int bx0, int by0, int bx1, int by1, int* r) {
            r[0] = (fx16 >> 4) - cam_x + bx0; r[1] = (fy16 >> 4) - cam_y + by0;
            r[2] = (fx16 >> 4) - cam_x + bx1; r[3] = (fy16 >> 4) - cam_y + by1;
        };
        auto out_of_output = [&](const int* r) { return !in_vis(r[0], r[1], r[2], r[3]); };
        // Way from box r straight to just beyond an output edge that stays
        // natively unseen: the shortest such offset (px), false if none.
        // pref: the edge to take when its way is clear (0 left, 1 right, 2
        // top, 3 bottom; -1 the nearest).
        auto edge_way = [&](const int* r, int prio, int* odx, int* ody, std::uint8_t* axis, int pref = -1) {
            const int cand[4][2] = {{(left_ - 2) - r[2], 0}, {(left_ + width_ + 2) - r[0], 0},
                                    {0, (vis_y0 - 2) - r[3]}, {0, (vis_y1 + 2) - r[1]}};
            int best = -1, bestd = 1 << 20;
            for (int k = 0; k < 4; ++k) {
                const int dx = cand[k][0], dy = cand[k][1];
                const int d = k == pref ? 0 : std::abs(dx) + std::abs(dy);
                if (d >= bestd) continue;
                // The way from one step off the spot (the spot itself may touch
                // the native rect with transparent columns) to beyond the edge.
                const int sx = dx > 0 ? 1 : dx < 0 ? -1 : 0, sy = dy > 0 ? 1 : dy < 0 ? -1 : 0;
                const int x0 = std::min(r[0] + sx, r[0] + dx), x1 = std::max(r[2] + sx, r[2] + dx);
                const int y0 = std::min(r[1] + sy, r[1] + dy), y1 = std::max(r[3] + sy, r[3] + dy);
                // A spot whose box reaches into the native rect (its columns
                // there transparent: Kumatora about to walk in, room 210) may
                // still be left straight away from it: the overlap only shrinks.
                // Only for a spot that does reach into it: a way from a spot
                // outside it that crosses the native rect is never taken (the
                // copy is not drawn there: Hinawa's ghost, room 69, walked in
                // from the far edge, was wiped at one seam and came out of the
                // other, round 16 triage).
                const int here = native_overlap(r[0], r[1], r[2], r[3]);
                const bool away = here > 0 && native_overlap(r[0] + dx, r[1] + dy, r[2] + dx, r[3] + dy) == 0 &&
                                  native_overlap(r[0] + sx, r[1] + sy, r[2] + sx, r[3] + sy) <= here;
                if (box_seen(x0, y0, x1, y1, prio) && !away) continue;
                best = k; bestd = d;
            }
            if (best < 0) return false;
            *odx = cand[best][0]; *ody = cand[best][1];
            *axis = best < 2 ? 0 : 1;
            return true;
        };
        // (round 44, the Fire Mountain needle, room 185) The party stands on one
        // spot, the others hidden by the leader, and the script puts them side by
        // side in one frame, the leader or another of them in the native picture (a
        // letterbox bar may be over it): a cut of the game itself. All of them take
        // their places at once (Kumatora was held out of view and came in from the
        // wrong edge), as soon as the next frame shows that they stay there: room
        // 87's party is put side by side for one frame and back behind the leader.
        std::array<bool, 5> side_by_side{};
        {
            static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SIDE_BY_SIDE"); return !(e && *e == '0'); }();
            for (int id = 0; id < 5 && on && contiguous && script; ++id) {
                const auto& p = pres_[std::size_t(id)];
                const auto& n = now[std::size_t(id)];
                const int step = std::max(std::abs(n.fx16 - p.fx16), std::abs(n.fy16 - p.fy16));
                if (!p.valid || p.room != room || !n.known || step <= 12 * 16 || step > 32 * 16) continue;
                for (int j = 0; j < 5; ++j) {
                    const auto& q = pres_[std::size_t(j)];
                    const auto& k = now[std::size_t(j)];
                    if (j == id || !q.valid || q.room != room || !k.known) continue;
                    int r[4];
                    sbox(k.fx16, k.fy16, k.bx0, k.by0, k.bx1, k.by1, r);
                    if (native_overlap(r[0], r[1], r[2], r[3]) <= 0) continue;
                    if (std::max(std::abs(q.fx16 - p.fx16), std::abs(q.fy16 - p.fy16)) > 2 * 16) continue;
                    if (k.fx16 == q.fx16 && k.fy16 == q.fy16) continue;
                    side_by_side[std::size_t(id)] = true;
                }
            }
        }
        for (int id = 0; id < 25; ++id) {
            auto& g = guards_[std::size_t(id)];
            auto& p = pres_[std::size_t(id)];
            const auto& n = now[std::size_t(id)];
            if (id < 5 && side_wait_[std::size_t(id)].on) {
                auto& sw = side_wait_[std::size_t(id)];
                sw.on = false;
                if (contiguous && g.kind == Guard::kJump && n.known && std::abs(n.fx16 - sw.x16) <= 32 && std::abs(n.fy16 - sw.y16) <= 32) {
                    g = Guard{};
                    p.fx16 = n.fx16; p.fy16 = n.fy16;
                    std::fprintf(stderr, "[mother3:obj] guard obj%d stays side by side at %d,%d: left to the game frame=%u\n", id,
                                 n.fx16 >> 4, n.fy16 >> 4, unsigned(frame_counter));
                }
            }
            if (!contiguous || (p.valid && p.room != room)) { g = Guard{}; p = Pres{}; }
            // (round 34) a walk-to-the-put copy presents it (kPathTo)
            if (path_block_.test(std::size_t(id))) { g = Guard{}; p = Pres{}; continue; }
            // A camera cut: copies walking in, out or over are dropped (their
            // way meant the old view: room 194's Boney, put away from the grave
            // before a cut, walked out through the sky after it), and nothing
            // that the cut brings into or out of the output is an event. An
            // actor held out of view stays held.
            if (cam_cut && g.kind != Guard::kHold) {
                if (g.kind != Guard::kNone)
                    std::fprintf(stderr, "[mother3:obj] guard obj%d released (camera cut) frame=%u\n", id,
                                 unsigned(frame_counter));
                g = Guard{};
                p = Pres{};
            }
            // (round 28, slot 6) a re-staging walk (kRestageWalks) owns the actor:
            // no guard event on it (pop-in, vanish, jump); the reference is the
            // walker's place after the put (the actor's own before it), shown
            // when its box is in the output, so the hand-over is no event.
            if (restage_[std::size_t(id)].on && restage_[std::size_t(id)].room == int(room)) {
                if (!repeat) {
                    const auto& rs = restage_[std::size_t(id)];
                    const bool nb = n.listed && n.known;
                    g = Guard{};
                    Pres q;
                    q.valid = true; q.room = static_cast<std::uint16_t>(room); q.placed = true; q.copy = rs.put;
                    q.sprite = static_cast<std::uint16_t>(n.listed ? n.sprite : p.sprite);
                    if (rs.put || !nb) { q.fx16 = rs.qx16; q.fy16 = rs.qy16; } else { q.fx16 = n.fx16; q.fy16 = n.fy16; }
                    q.bx0 = nb ? n.bx0 : p.bx0; q.by0 = nb ? n.by0 : p.by0; q.bx1 = nb ? n.bx1 : p.bx1; q.by1 = nb ? n.by1 : p.by1;
                    int r[4];
                    sbox(q.fx16, q.fy16, q.bx0, q.by0, q.bx1, q.by1, r);
                    q.vis = in_vis(r[0], r[1], r[2], r[3]);
                    q.raw_shown = n.raw_shown; q.rx16 = n.rx16; q.ry16 = n.ry16;
                    q.still = 0;
                    p = q;
                }
                continue;
            }
            // (round 22) an owned stand-in (kStandIns) presents the actor: no
            // guard event on it, and the reference is where the stand-in is.
            if (const StandIn* sn = stand_in_of(id); sn && sn->room == int(room) && kStandIns[sn->route].owned) {
                if (!repeat) {
                    g = Guard{};
                    Pres q;
                    q.valid = true; q.room = static_cast<std::uint16_t>(room); q.vis = true; q.placed = true; q.copy = true;
                    q.sprite = static_cast<std::uint16_t>(n.listed ? n.sprite : p.sprite);
                    q.fx16 = sn->qx16; q.fy16 = sn->qy16;
                    const bool nb = n.listed && n.known;
                    q.bx0 = nb ? n.bx0 : p.bx0; q.by0 = nb ? n.by0 : p.by0; q.bx1 = nb ? n.bx1 : p.bx1; q.by1 = nb ? n.by1 : p.by1;
                    q.raw_shown = n.raw_shown; q.rx16 = n.rx16; q.ry16 = n.ry16;
                    q.still = 0;
                    p = q;
                }
                continue;
            }
            // ---- stay copies (Stay in the header)
            const std::uint32_t oo = kObjects + kObjectStride * std::uint32_t(id);
            const unsigned rspr = m.u16(oo + 0x88);
            auto& st = stays_[std::size_t(id)];
            auto& lf = lives_[std::size_t(id)];
            const Life lf_prev = lf;
            if (!repeat) {
                if (lf.room != room || lf.sprite != rspr) {
                    lf = Life{};
                    lf.room = static_cast<std::uint16_t>(room); lf.sprite = static_cast<std::uint16_t>(rspr);
                }
                if (n.raw_shown && n.listed && body[std::size_t(id)].any) {
                    if (!lf.live) { lf.live = true; lf.since = guard_room_age_; }
                    lf.ever = true;
                    lf.gap = 0;
                } else if (lf.live && ++lf.gap > 8) {
                    lf.live = false;
                }
            }
            // Another actor the output shows on a spot (more than a quarter of
            // the smaller box): a stay copy there would cover it or be covered
            // (room 700: the game hides two of the party, who stand bunched on
            // the leader, and puts Lucas on one's spot; their copies hid him).
            auto occupied = [&](int fx16, int fy16, int bx0, int by0, int bx1, int by1) -> int {
                const int ax0 = (fx16 >> 4) + bx0, ay0 = (fy16 >> 4) + by0, ax1 = (fx16 >> 4) + bx1, ay1 = (fy16 >> 4) + by1;
                const int aa = std::max(0, ax1 - ax0) * std::max(0, ay1 - ay0);
                for (int j = 0; j < 25; ++j) {
                    if (j == id) continue;
                    const auto& o2 = now[std::size_t(j)];
                    if (!o2.listed || !o2.known || !(o2.vis || o2.seen)) continue;
                    const int b0x = (o2.fx16 >> 4) + o2.bx0, b0y = (o2.fy16 >> 4) + o2.by0;
                    const int b1x = (o2.fx16 >> 4) + o2.bx1, b1y = (o2.fy16 >> 4) + o2.by1;
                    const int ba = std::max(0, b1x - b0x) * std::max(0, b1y - b0y);
                    const int iw = std::min(ax1, b1x) - std::max(ax0, b0x), ih = std::min(ay1, b1y) - std::max(ay0, b0y);
                    if (iw <= 0 || ih <= 0 || !aa || !ba) continue;
                    if (4 * iw * ih > std::min(aa, ba)) return j;
                }
                return -1;
            };
            if (st.on) {
                int r[4];
                sbox(st.qx16, st.qy16, st.bx0, st.by0, st.bx1, st.by1, r);
                const char* why = nullptr;
                if (!contiguous || st.room != room) why = "room";
                else if (cam_cut) why = "camera cut";
                else if (!in_output(r[0], r[1], r[2], r[3])) why = "the camera moved away";
                else if (!st.pinned && box_seen(r[0], r[1], r[2], r[3], st.prio)) why = "natively seen";
                // Shown again in the output, or near its spot (shown far away out
                // of the output, a parking spot: still kept).
                else if (n.raw_shown && rspr == st.sprite &&
                         (n.vis || n.seen || !n.known ||
                          std::max(std::abs(n.fx16 - st.qx16), std::abs(n.fy16 - st.qy16)) <= 24 * 16))
                    why = "shown again";
                else if (occupied(st.qx16, st.qy16, st.bx0, st.by0, st.bx1, st.by1) >= 0) why = "another actor on its spot";
                if (why) {
                    std::fprintf(stderr, "[mother3:obj] stay obj%d released (%s) frame=%u\n", id, why,
                                 unsigned(frame_counter));
                    st.on = false;
                    // Shown again where the output presents it: the frame
                    // before presented it at the stay spot (no pop-in).
                    if (!std::strcmp(why, "shown again") && n.listed && n.known) {
                        p = Pres{};
                        p.valid = true; p.room = static_cast<std::uint16_t>(room); p.vis = true; p.placed = true;
                        p.sprite = st.sprite; p.fx16 = st.qx16; p.fy16 = st.qy16;
                        p.bx0 = st.bx0; p.by0 = st.by0; p.bx1 = st.bx1; p.by1 = st.by1;
                    }
                }
            }
            // Why a standing actor the game removed is not kept (nullptr: kept).
            auto stay_no = [&]() -> const char* {
                if (!stay_on) return "stays off";
                // The party (slots 0-4): a follower the game hides gathers on
                // its leader, it does not leave the world where it stood (room
                // 32: a follower that ran in place behind a fence for 130
                // frames would have run there until the camera moved; room
                // 700: two of the party bunched on Lucas would have covered him).
                if (id < 5) return "party member (gathers on the leader)";
                // (round 38) gone for the scene where it stands (room 261's chauffeur in his exit corner)
                if (gone_offscreen(room, p.sprite, p.fx16 >> 4, p.fy16 >> 4, true)) return "gone for the scene (kGoneOffscreen)";
                // (round 33; the user) Room 79: the Masked Man flew out of the top
                // (the fly-away pass); 45 frames later the script parks him at
                // 120,24, the camera rose to show his feet under the bar and a
                // stay copy of him was drawn there for a frame.
                if (fly_gone_room_ == unsigned(room) && fly_gone_.test(std::size_t(id))) return "flew out for good";
                if (!p.raw_shown) return "not shown by the game";   // the margins' own presentation
                // Still shown: kept only when put far away out of the output
                // with no clear way to walk out there (room 700: two of the
                // party put on a parking spot at 9,9 from the stage).
                if (n.raw_shown && rspr == p.sprite &&
                    (n.vis || n.seen || !n.listed || !n.known ||
                     std::max(std::abs(n.fx16 - p.fx16), std::abs(n.fy16 - p.fy16)) <= 24 * 16))
                    return "still shown";
                // (round 31, slot 8; the user) Room 79: the mole cricket (obj10,
                // sprite 080, standing up the path) is given sprite 093 and put
                // beside Lucas ("Eu te segui ate aqui!"); its old look was kept
                // where it stood: two crickets. The slot shown again in the
                // output under another sprite is the same character moved.
                // MOTHER3_WS_STAY_RESPRITE=0: kept as before.
                {
                    static const bool resprite_on = [] { const char* e = std::getenv("MOTHER3_WS_STAY_RESPRITE"); return !(e && *e == '0'); }();
                    if (resprite_on && n.raw_shown && n.listed && n.known && (n.vis || n.seen) && rspr != p.sprite)
                        return "shown again under another sprite";
                }
                if (p.still < kStayStill) return "not standing";
                if (occupied(p.fx16, p.fy16, p.bx0, p.by0, p.bx1, p.by1) >= 0) return "another actor on its spot";
                const auto& L = looks_[std::size_t(id)];
                if (!L.ok || L.sprite != p.sprite) return "no look";
                // Its kept colours all black: the game only showed it while the
                // screen was faded out (round 17, slot 6: room 1's two villagers
                // at the flashback's start stayed as black shapes at the right
                // edge through the whole flashback and the white fade-out).
                {
                    bool lit = false;
                    for (int k = 1; k < 16 && !lit; ++k) lit = (L.pal[std::size_t(k)] & 0x7FFFu) != 0;
                    if (!lit) return "drawn black (screen faded out)";
                }
                // A one-shot animation of several frames played to its end and
                // held there: an effect that ended (room 458's splash, 8 frames,
                // counter 53/53), removed by its script, not a standing actor.
                {
                    AnimSeq s;
                    if (L.hold && anim_seq(m, L.sprite, L.bank, L.anim, &s) && s.count > 1 && s.total &&
                        unsigned(L.counter) + 1 >= s.total)
                        return "its animation ended (an effect)";
                }
                if (lf_prev.room != room || lf_prev.sprite != p.sprite || !lf_prev.live) return "no life";
                if (lf_prev.since > kStayBorn && guard_room_age_ - lf_prev.since < kStayLife) return "short-lived (an effect)";
                return nullptr;
            };
            auto stay_start = [&]() {
                st = Stay{};
                st.on = true; st.room = static_cast<std::uint16_t>(room); st.sprite = p.sprite;
                st.qx16 = p.fx16; st.qy16 = p.fy16;
                st.bx0 = p.bx0; st.by0 = p.by0; st.bx1 = p.bx1; st.by1 = p.by1;
                st.look = looks_[std::size_t(id)];
                st.counter = st.look.counter;
                st.prio = std::min(st.look.b9, st.look.ba);
                st.pinned = stay_pinned(room, p.sprite);
                if (st.pinned && m.pal)
                    for (int k = 0; k < 256; ++k)
                        st.obj_ref[std::size_t(k)] = static_cast<std::uint16_t>(m.pal[0x200 + 2 * k] | (m.pal[0x201 + 2 * k] << 8));
                AnimSeq s;
                const bool sq = anim_seq(m, st.look.sprite, st.look.bank, st.look.anim, &s);
                std::fprintf(stderr, "[mother3:obj] stay obj%d at %d,%d (sprite %03x anim %u counter %u/%u count %u hold %d "
                             "speed %d, still %d, drawn since %d of %d): kept until the camera moves away frame=%u\n", id,
                             p.fx16 >> 4, p.fy16 >> 4, unsigned(p.sprite), unsigned(st.look.anim), unsigned(st.look.counter),
                             sq ? s.total : 0u, sq ? s.count : 0u, st.look.hold ? 1 : 0, int(st.look.speed),
                             std::min(p.still, 9999), lf_prev.since, guard_room_age_, unsigned(frame_counter));
            };
            // The slot given to another actor (or one that changed sprite far
            // from the spot) while its own stood in the margins: room 79's
            // sign, slot 10 reused by the scene's actor (sprite 147).
            if (!repeat && g.kind == Guard::kNone && !st.on && p.valid && p.vis && !p.seen && !n.blink && !p.blink &&
                settled && n.listed && n.sprite != p.sprite && p.room == room && p.bx1 - p.bx0 >= 12 &&
                p.by1 - p.by0 >= 12 &&
                !(n.known && std::max(std::abs(n.fx16 - p.fx16), std::abs(n.fy16 - p.fy16)) <= 32 * 16)) {
                if (const char* no = stay_no())
                    std::fprintf(stderr, "[mother3:obj] guard obj%d slot given to sprite %03x while sprite %03x stood at %d,%d: "
                                 "left to the game (%s) frame=%u\n", id, n.sprite, unsigned(p.sprite), p.fx16 >> 4,
                                 p.fy16 >> 4, no, unsigned(frame_counter));
                else
                    stay_start();
            }
            if (g.kind != Guard::kNone && (g.room != room || (n.listed && n.sprite != g.sprite))) g = Guard{};
            const auto* actor = n.listed ? &actors[std::size_t(n.i)] : nullptr;
            // Lag frame: nothing moved; a guard copy stays where it was.
            if (repeat) {
                if (g.kind != Guard::kNone && actor) {
                    auto& s = show[std::size_t(id)];
                    s.active = true; s.guard = true;
                    s.dx = (g.qx16 >> 4) - (n.x16 >> 4); s.dy = (g.qy16 >> 4) - (n.y16 >> 4);
                }
                continue;
            }
            // ---- the actor's own pace (Pace in the header): its RAM steps over
            // the last 7 guest frames, each at most 8 px (a put is no step).
            {
                auto& pc_ = pace_[std::size_t(id)];
                if (pc_.room != room) { pc_ = Pace{}; pc_.room = static_cast<std::uint16_t>(room); }
                pc_.x16[pc_.head] = n.rx16; pc_.y16[pc_.head] = n.ry16;
                pc_.head = (pc_.head + 1) & 7;
                if (pc_.n < 8) ++pc_.n;
                pc_.now16 = 0;
                if (pc_.n >= 5) {
                    // The last 4 steps (a start from standing reads low over 7:
                    // room 39's 4 px per frame mover read 1-3 px for 6 frames).
                    int sum = 0;
                    bool steady = true;
                    for (int k = 3; k < 7; ++k) {
                        const int a0 = (pc_.head + k) & 7, a1 = (pc_.head + k + 1) & 7;
                        const int st = std::max(std::abs(pc_.x16[a1] - pc_.x16[a0]), std::abs(pc_.y16[a1] - pc_.y16[a0]));
                        if (st > 128) steady = false;
                        sum += st;
                    }
                    if (steady && sum > 0) pc_.now16 = (sum + 2) / 4;
                }
                if (pc_.now16) pc_.last16 = pc_.now16;
                // Its top pace over about the last second (the audit: a copy
                // walking on at the pace the actor had before it stopped).
                if (pc_.now16 >= pc_.peak16) { pc_.peak16 = pc_.now16; pc_.peak_age = 0; }
                else if (++pc_.peak_age > 64) { pc_.peak16 = pc_.now16; pc_.peak_age = 0; }
            }
            // The actor's natural walking pace (1/16 px per frame, per axis):
            // walking now, its own; else the speed the script gives its next
            // move; else its last walk; else the scripted default (speed 1, 0.5
            // px per frame). A copy never goes faster than kNatFast times it.
            // An actor the game has not shown in this room reads the extended
            // plan (round 17, slot 4: the normal scan stopped at a conditional
            // jump and an open move wait, and the villagers popped in).
            const bool unseen_actor = !lives_[std::size_t(id)].ever;
            const PlanCue& px_ = plans_x[std::size_t(id)];
            const PlanCue& pn_ = plans[std::size_t(id)];
            // (round 18) also an actor whose normal plan is empty and whose next put or
            // walk lies past a branch the scan decided from RAM (rooms 349, 47)
            const bool px_any = px_.put || px_.move || px_.show;
            // (round 20, slot 3) or a put only the extended scan reads (its place
            // computed by a MATH subtraction: Fassad's above Salsa)
            static const bool put_x = [] { const char* e = std::getenv("MOTHER3_WS_PUT_X"); return !(e && *e == '0'); }();
            // (round 20, slot 9) an actor listed in kHideUntilWalk: hidden while it
            // stands, and its first walk taken as a put on its spot (a travel
            // entrance: the copy walks in from the output edge onto it by its
            // first step)
            PlanCue hide_pl;
            // (round 25, slot 7) an early entry whose actor has walked in this
            // room is done: after the hand-over the twins still walk inside the
            // band for a few px, and were hidden again and re-entered from the
            // edge at 2x.
            if (hide_room_ != int(room) || !contiguous) { hide_room_ = int(room); hide_walked_.reset(); }
            if (!repeat && actor && (n.rx16 != p.rx16 || n.ry16 != p.ry16) &&
                std::abs(n.rx16 - p.rx16) <= 48 && std::abs(n.ry16 - p.ry16) <= 48 &&   // a walk step, not a put
                hide_walk_early(room, n.sprite, p.rx16 >> 4, p.ry16 >> 4))
                hide_walked_.set(std::size_t(id));
            const bool hide_walk = n.listed && hide_until_walk(room, n.sprite, n.x16 >> 4, n.y16 >> 4) && !n.seen &&
                                   !hide_walked_.test(std::size_t(id));
            if (hide_walk && px_.move && !px_.put && !px_.show) {
                hide_pl = px_;
                hide_pl.put = true;
                hide_pl.px = n.x16 >> 4; hide_pl.py = n.y16 >> 4;
                hide_pl.wait_put = std::max(0, px_.wait_move - 1);
                hide_pl.put_open = px_.move_opens > 0;
                hide_pl.put_opens = px_.move_opens;
            }
            const PlanCue& pl = hide_pl.put ? hide_pl
                              : px_any && (unseen_actor || (px_.branch && !(pn_.put || pn_.move || pn_.show)) ||
                                           (put_x && px_.put && !pn_.put && !pn_.show)) ? px_ : pn_;
            if (hide_walk && g.kind == Guard::kNone && actor && !(n.rx16 != p.rx16 || n.ry16 != p.ry16)) {
                // standing: not drawn (the game has not brought it here yet)
                auto& s = show[std::size_t(id)];
                s.active = true;
                s.dx = 0; s.dy = 4096;
            }
            // (round 28) kGoneOffscreen: out of the native picture, not drawn
            // (and no guard copy for it)
            if (actor && n.listed && !n.seen && gone_offscreen(room, n.sprite, n.x16 >> 4, n.y16 >> 4)) {
                auto& s = show[std::size_t(id)];
                s.active = true;
                s.dx = 0; s.dy = 4096;
                g = Guard{};
            }
            auto natural16 = [&] {
                const auto& pc_ = pace_[std::size_t(id)];
                if (pc_.now16) return pc_.now16;
                if (plans_fresh && pl.move) return pl.v16;
                if (g.kind == Guard::kTravel && g.v16) return g.v16;
                if (pc_.last16) return pc_.last16;
                return 8;
            };
            auto fast16 = [](int v) { return std::max(1, (v * 9 + 7) / 8); };   // +12.5%
            // Shown in RAM on the same spot on both frames: drawn or not, the
            // guest never hid or moved it (a draw-skip flag blinking it, an
            // animation frame without pixels): no pop-in or vanish.
            const bool blink = n.blink || p.blink ||
                               (p.valid && p.raw_shown && n.raw_shown && p.rx16 == n.rx16 && p.ry16 == n.ry16 &&
                                p.vis != n.vis);
            if (debug && g.kind == Guard::kNone && p.valid && n.listed && n.vis && !p.vis && !n.seen)
                std::fprintf(stderr, "[mother3:obj] guard obj%d shown: blink %d known %d sprite %03x/%03x\n", id, blink ? 1 : 0,
                             n.known ? 1 : 0, n.sprite, p.sprite);
            if (debug && g.kind == Guard::kNone && p.valid && p.vis && !n.vis)
                std::fprintf(stderr, "[mother3:obj] guard obj%d gone: blink %d settled %d listed %d known %d seen %d sprite "
                             "%03x/%03x raw %d->%d\n", id, blink ? 1 : 0, settled ? 1 : 0, n.listed ? 1 : 0, n.known ? 1 : 0,
                             n.seen ? 1 : 0, n.sprite, p.sprite, p.raw_shown ? 1 : 0, n.raw_shown ? 1 : 0);
            // ---- start
            // Characters only: an effect sprite smaller than 12 x 12 px (a sweat
            // drop, a spark: room 1's 0x0BC, room 318's 0x20A) flashes and flies
            // on its own; walked in or out it only made more pops (round 16).
            const bool character = (n.listed && n.known) ? (n.bx1 - n.bx0 >= 12 && n.by1 - n.by0 >= 12)
                                                         : (p.bx1 - p.bx0 >= 12 && p.by1 - p.by0 >= 12);
            // An actor drawn where it waits for its scene (staged reveals, staged
            // scenes, stand reveals) is presented on purpose: no event.
            const bool on_purpose = actor && actor->in_place;
            // Put far away (shown, out of the output, so nothing of it is drawn
            // and its place there is not "known"): still a vanish to decide.
            const bool put_far = n.listed && !n.known && n.raw_shown && p.valid && p.vis &&
                                 std::max(std::abs(n.x16 - p.fx16), std::abs(n.y16 - p.fy16)) > 24 * 16;
            // ---- travel start (Guard::kTravel; the user, round 16c: margin walks
            // at the actor's own speed, set off early instead of running).
            static const bool travel_on = env_on("MOTHER3_WS_TRAVEL");
            if (debug && plans_fresh && (pl.put || pl.show || pl.move) && (frame_counter & 7) == 0)
                std::fprintf(stderr, "[mother3:obj] plan obj%d put %d@%d%s show %d@%d move %d@%d u %d,%d v %d opens %d%s frame=%u\n", id,
                             pl.put ? 1 : 0, pl.wait_put, pl.put_open ? "+" : "", pl.show ? 1 : 0, pl.wait_show, pl.move ? 1 : 0,
                             pl.wait_move, pl.ux, pl.uy, pl.v16, pl.move_opens, pl.move_open_now ? " now" : "",
                             unsigned(frame_counter));
            if (debug && plans_fresh && pl.put && (frame_counter & 7) == 0)
                std::fprintf(stderr, "[mother3:obj] travel? obj%d kind %d settled %d on_purpose %d track %d listed %d known %d vis %d "
                             "seen %d raw %d character %d put_open %d move %d frame=%u\n", id, int(g.kind), settled ? 1 : 0,
                             on_purpose ? 1 : 0, int(tracks_[std::size_t(id)].mode), n.listed ? 1 : 0, n.known ? 1 : 0,
                             n.vis ? 1 : 0, n.seen ? 1 : 0, n.raw_shown ? 1 : 0, character ? 1 : 0, pl.put_open ? 1 : 0,
                             pl.move ? 1 : 0, unsigned(frame_counter));
            // (round 26, slot 6) a kHideUntilWalk actor whose exit copy walked out
            // of the output before the script parked it under the box (room 49:
            // Lucas walks down out of the picture, is put at 240,328 and walks
            // back up ~590 frames later): its gone exit no longer owns it, the
            // travel entrance does (a kTravel guard clears the track). Before,
            // the gone copy converged from 21 px below him and snapped 15 px up
            // when the native picture reached him ("o lucas tem o problema do
            // pulo"). MOTHER3_WS_HIDE_GONE=0: off.
            static const bool hide_gone = env_on("MOTHER3_WS_HIDE_GONE");
            const auto& tr_ = tracks_[std::size_t(id)];
            const bool track_free = tr_.mode == Track::kNone ||
                                    (hide_gone && hide_walk && tr_.mode == Track::kExit && tr_.hidden);
            if (travel_on && plans_fresh && g.kind == Guard::kNone && (settled || fade_settled) && !on_purpose && (pl.put || (pl.show && pl.move)) &&
                track_free) {
                // The body box (feet-relative): the actor's own when known, else 16 x 24.
                int bx0 = -8, by0 = -24, bx1 = 8, by1 = 0;
                if (n.listed && n.known) { bx0 = n.bx0; by0 = n.by0; bx1 = n.bx1; by1 = n.by1; }
                else if (p.valid && p.bx1 > p.bx0) { bx0 = p.bx0; by0 = p.by0; bx1 = p.bx1; by1 = p.by1; }
                // Put there, or shown where it stands hidden now (an appearance).
                const int dx16 = pl.put ? pl.px * 16 : n.rx16, dy16 = pl.put ? pl.py * 16 : n.ry16;
                int dr[4];
                sbox(dx16, dy16, bx0, by0, bx1, by1, dr);
                // Judged where the camera will be at the put (it may still pan
                // there: room 210's pan to the well ends on the put's frame;
                // with the camera as now the spot was inside the native picture).
                {
                    const int ahead = std::min(pl.wait_put, 120);
                    const int ox = (cam_vx16 * ahead) / 16, oy = (cam_vy16 * ahead) / 16;
                    dr[0] -= ox; dr[2] -= ox; dr[1] -= oy; dr[3] -= oy;
                }
                const int prio = actor ? body[std::size_t(id)].prio : 2;
                bool dest_seen = box_seen(dr[0], dr[1], dr[2], dr[3], prio);
                // (round 20, slot 3 going down; off: MOTHER3_WS_BOX_AHEAD=1) a
                // scene whose letterbox box is not up yet puts the actor within
                // the top box's 16 rows (Fassad under the plaza's south gate,
                // the box comes up the frame before the put): its spot counts as
                // covered. Tried and left off: before the box is up the copy's
                // way in crosses native rows, where it is not drawn (it walked
                // in cut at the native top edge, only its head showing).
                static const bool box_ahead = [] { const char* e = std::getenv("MOTHER3_WS_BOX_AHEAD"); return e && *e == '1'; }();
                // (round 21, slot 3 going down; the user) kNativeWalkIn: this entrance's copy is drawn
                // in the native rows too (with hardware OBJ ordering), so it
                // walks in from the top edge through the gate whole.
                const bool nwi = top_ < 0 && pl.put &&
                                 native_walk_in(room, m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88), pl.px, pl.py);
                if ((box_ahead || nwi) && dest_seen && script && cover.rows.none() && pl.put && pl.wait_put > 0 && dr[1] < 16 &&
                    dr[3] <= 16) {
                    dest_seen = false;
                    if (debug)
                        std::fprintf(stderr, "[mother3:obj] guard obj%d put spot within the coming top box: unseen frame=%u\n", id,
                                     unsigned(frame_counter));
                }
                // (round 31, slot 3; the user)
                // Room 87: Boney, shown in the top margin, is put 96 px away
                // with 3 rows of his feet under the top box's edge: those rows
                // made the spot "seen" and he jumped there in the margin while
                // Lucas and the girl walked. A put spot of which at most 4
                // native rows show (outside the box) does not stop the walk of
                // an actor the margins show. MOTHER3_WS_DEST_EDGE=0: off.
                {
                    static const bool edge_on = [] { const char* e = std::getenv("MOTHER3_WS_DEST_EDGE"); return !(e && *e == '0'); }();
                    if (edge_on && dest_seen && pl.put && n.listed && n.known && n.vis && !n.seen && n.raw_shown &&
                        dr[2] > 0 && dr[0] < 240) {
                        int rows = 0;
                        for (int y = std::max(dr[1], 0); y < std::min(dr[3], 160); ++y)
                            if (!(cover.rows.test(std::size_t(y)) && prio > cover.prio)) ++rows;
                        if (rows <= 4) {
                            dest_seen = false;
                            if (debug)
                                std::fprintf(stderr, "[mother3:obj] guard obj%d put spot shows %d native rows: walked to frame=%u\n", id,
                                             rows, unsigned(frame_counter));
                        }
                    }
                }
                const bool dest_out = out_of_output(dr);
                const int v = pl.move ? pl.v16 : natural16();
                // (A) Shown in the margins, put elsewhere there by the script
                // (room 210: Kumatora and Wess, put 50-110 px away just beyond
                // the native edge, then walked in): it walks there.
                const bool shown_here = pl.put && n.listed && n.known && n.vis && !n.seen && n.raw_shown && character &&
                                        std::max(std::abs(dx16 - n.fx16), std::abs(dy16 - n.fy16)) > 8 * 16;
                // (B) Not in the output, put just beyond the native picture in it
                // and walked in at once (room 210: Flint and Boney under the
                // moved letterbox bar): it comes from beyond the output edge
                // along its walk line, so that it is on its path when the
                // native picture shows it.
                // Behind at most one open wait (the player's A; then it waits
                // just behind the edge, see below), never behind more.
                // (Also shown where it stands hidden and walked at once: room 31's
                // obj6, hidden at 528,423, shown and walked left; it walks in
                // from the edge behind its walk, user's rule.)
                // Only an actor the game has shown in this room with this sprite
                // (its colours are known: room 7's obj19, never shown before,
                // was drawn in another sprite's green palette).
                // Round 17 (slot 4): or one never shown whose palette bank holds
                // colours that no shown actor of another sprite uses (room 7's
                // obj19 bank was another sprite's), standing up to 24 frames
                // after its put (slot 4's obj17 stands 17).
                auto colours_known = [&] {
                    const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                    const unsigned bank = m.u8(o + 0x8A) & 15, spr = m.u16(o + 0x88);
                    const auto* pal = m.pal + 0x200 + bank * 32;
                    bool lit = false;
                    for (int k = 1; k < 16 && !lit; ++k) lit = ((pal[2 * k] | (pal[2 * k + 1] << 8)) & 0x7FFF) != 0;
                    if (!lit) {
                        if (debug && (frame_counter & 7) == 0)
                            std::fprintf(stderr, "[mother3:obj] colours obj%d bank %u black frame=%u\n", id, bank, unsigned(frame_counter));
                        return false;
                    }
                    (void)spr;   // (villagers share banks: slot 4's obj16/17 use obj11's)
                    // The script gives it another sprite before it shows it
                    // (room 7's obj19: 05d, then 1aa; its copy was drawn as 05d,
                    // a green figure): the look is not known.
                    if (pl.resprite) {
                        if (debug && (frame_counter & 7) == 0)
                            std::fprintf(stderr, "[mother3:obj] colours obj%d: the script changes its sprite first frame=%u\n", id,
                                         unsigned(frame_counter));
                        return false;
                    }
                    return true;
                };
                // A never-shown actor also needs (round 17 triage): no open wait
                // before its move (room 123: Fassad's copy staged behind a text,
                // peeking 28 frames, then walking offset), a walking character
                // sprite of its own (room 620: the ball shares the statue's
                // sprite 1f7; its copy was a second statue).
                auto own_walker = [&] {
                    // (golems share a sprite and walk; the ball is a statue's
                    // anim 3: its sprite has no walk and stand frames for the
                    // eight directions)
                    Actor tmp{};
                    tmp.id = id;
                    tmp.o = kObjects + kObjectStride * std::uint32_t(id);
                    RomFrame f;
                    unsigned nx = 0;
                    for (unsigned d = 0; d < 8; ++d)
                        if (rom_frame(tmp, 8u | d, 0, &nx, &f) || rom_frame(tmp, d, 0, &nx, &f)) return false;
                    return true;
                };
                // (round 25, slot 1) a kWallOk-listed entrance behind one open
                // wait (the user's exception: it walks in during the text and
                // waits on its spot) may also be a never-shown actor: room 31's
                // Pigmask, shown after Fassad's line, popped in mid-margin.
                const unsigned rspr0 = m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88);
                const bool open_listed = pl.move_opens == 1 && (pl.chase || wall_ok(room, rspr0, dx16 >> 4, dy16 >> 4));
                const bool known_look = lives_[std::size_t(id)].ever ||
                                        ((pl.move_opens == 0 || open_listed) && colours_known() && own_walker());
                const int stand_max = lives_[std::size_t(id)].ever ? 8 : 24;
                const bool enters = (!(n.listed && n.vis) || hide_walk) && known_look && pl.move && pl.move_opens <= 1 &&
                                    !dest_out && !dest_seen && v > 0 &&
                                    (pl.put ? pl.wait_move - pl.wait_put <= stand_max
                                            : pl.show && !n.raw_shown && pl.wait_move - pl.wait_show <= stand_max);
                if (debug && (frame_counter & 7) == 0)
                    std::fprintf(stderr, "[mother3:obj] travel?? obj%d enters %d known_look %d dest_seen %d dest_out %d v %d "
                                 "opens %d stand %d box %d,%d-%d,%d dr %d,%d-%d,%d frame=%u\n", id, enters ? 1 : 0,
                                 known_look ? 1 : 0, dest_seen ? 1 : 0, dest_out ? 1 : 0, v, pl.move_opens,
                                 pl.put ? pl.wait_move - pl.wait_put : -1, bx0, by0, bx1, by1, dr[0], dr[1], dr[2], dr[3],
                                 unsigned(frame_counter));
                // (round 26) a listed door entrance is left to the game (door_pop_in)
                const bool door_in = door_pop_in(room, rspr0, dx16 >> 4, dy16 >> 4);
                if (door_in && (enters || shown_here) && (frame_counter & 63) == 0)
                    std::fprintf(stderr, "[mother3:obj] guard obj%d door pop-in at %d,%d: left to the game frame=%u\n", id,
                                 dx16 >> 4, dy16 >> 4, unsigned(frame_counter));
                // (round 32) a put spot listed as never walked in to by the
                // planner: left to the game (and its walk-in chase)
                const bool no_travel = no_travel_in(room, rspr0, dx16 >> 4, dy16 >> 4);
                if (no_travel && (enters || shown_here) && debug && (frame_counter & 63) == 0)
                    std::fprintf(stderr, "[mother3:obj] guard obj%d travel to %d,%d not planned (listed) frame=%u\n", id,
                                 dx16 >> 4, dy16 >> 4, unsigned(frame_counter));
                if (!door_in && !no_travel && !dest_seen && !dest_out && v > 0 && ((shown_here && !pl.put_open) || enters)) {
                    g = Guard{};
                    g.kind = Guard::kTravel;
                    g.hide_walk = hide_walk;
                    g.hide_early = hide_walk && hide_walk_early(room, n.sprite, n.x16 >> 4, n.y16 >> 4);
                    g.native_walk = nwi && !dest_seen;
                    g.fresh = !lives_[std::size_t(id)].ever;
                    g.had_put = pl.put;
                    g.clean = pl.move_clean;
                    g.nowait = pl.move_nowait;
                    g.dest16x = dx16; g.dest16y = dy16;
                    g.hold16x = dx16; g.hold16y = dy16;
                    g.v16 = v;
                    g.bx0 = bx0; g.by0 = by0; g.bx1 = bx1; g.by1 = by1;
                    g.sprite = static_cast<std::uint16_t>(m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88));
                    g.room = static_cast<std::uint16_t>(room);
                    g.anim = static_cast<std::uint8_t>(actor ? m.u8(actor->o + 0x8B) & 7 : 0);
                    if (shown_here) {
                        g.qx16 = n.fx16; g.qy16 = n.fy16;
                        g.r = pl.move ? pl.wait_move : pl.wait_put;
                        g.open = pl.move && pl.move_open;
                        // Its put spot overlapping the put spot of an actor that
                        // walks off first (room 210: Wess at 600,448 and Kumatora
                        // 8 px from him, she walks 48 frames after him): it waits
                        // beside it, 24 px off on the side it comes from, until
                        // that actor has walked off, then steps onto its spot.
                        for (int j = 0; j < 25; ++j) {
                            const PlanCue& o2 = plans[std::size_t(j)];
                            if (j == id || !o2.put || !o2.move) continue;
                            if (pl.move && o2.seq > pl.seq) continue;
                            // It walks off soon: behind at most one more message
                            // than our put (room 210: Wess 1, Kumatora's put 0).
                            // Behind a talk (room 453: the actor Boney stands in
                            // front of walks off 5 messages later; 860 frames
                            // beside his spot) the two stand as the game puts them.
                            if (o2.move_opens - pl.put_opens > 1) continue;
                            if (std::abs(o2.px - pl.px) >= bx1 - bx0 || std::abs(o2.py - pl.py) >= by1 - by0) continue;
                            // Bodies, not just its own box: room 453's Boney (put
                            // 32 px beside Kumatora's spot, side by side as the
                            // game stands them) waited 24 px off his spot for 860
                            // frames; at least 4 px of the two boxes overlap.
                            {
                                const auto& nj = now[std::size_t(j)];
                                const int wj = nj.known && nj.bx1 > nj.bx0 ? nj.bx1 - nj.bx0 : bx1 - bx0;
                                const int hj = nj.known && nj.by1 > nj.by0 ? nj.by1 - nj.by0 : by1 - by0;
                                if (2 * std::abs(o2.px - pl.px) > (bx1 - bx0) + wj - 8 ||
                                    2 * std::abs(o2.py - pl.py) > (by1 - by0) + hj - 8)
                                    continue;
                            }
                            // (round 31b, slot 3; the user) Room 87: Boney's copy waited beside Lucas's
                            // spot until Lucas walked off, 8 frames before the game
                            // showed Boney 60 px away on his own spot: it jumped
                            // there. It yields only with time to spare for its own
                            // walk afterwards (48 frames past its straight walk).
                            // MOTHER3_WS_YIELD_SLACK=0: always yields as before.
                            if (env_on("MOTHER3_WS_YIELD_SLACK") && v > 0) {
                                const int walk = (std::max(std::abs(dx16 - g.qx16), std::abs(dy16 - g.qy16)) + v - 1) / v;
                                if (g.r - walk < 48) continue;
                            }
                            g.prio = j; g.prio16x = o2.px * 16; g.prio16y = o2.py * 16;
                            const int ex = pl.px - o2.px, ey = pl.py - o2.py;
                            int hx = 0, hy = 0;
                            if (std::abs(ex) >= std::abs(ey)) hy = n.fy16 >= dy16 ? 1 : -1;   // beside, vertically
                            else hx = n.fx16 >= dx16 ? 1 : -1;
                            g.hold16x = dx16 + hx * (bx1 - bx0 + 8) * 16;
                            g.hold16y = dy16 + hy * (by1 - by0) * 16;
                            break;
                        }
                        // A walk that cannot come anywhere near its deadline is not
                        // started (round 18, room 91: a pig pod's copy crept 130
                        // frames toward a spot 368 px away that needed 982, then
                        // vanished 306 px from it): the actor stays where the game
                        // has it, and the camera carries it out of view.
                        {
                            const int c = fast16(v);
                            const int need0 = (std::max(std::abs(dx16 - n.fx16), std::abs(dy16 - n.fy16)) + c - 1) / std::max(1, c);
                            if (need0 - g.r > kHorizon) {
                                static std::array<unsigned, 25> told{};
                                if (unsigned(frame_counter) - told[std::size_t(id)] > 120)
                                    std::fprintf(stderr, "[mother3:obj] guard obj%d travel refused: %d frames needed, due in %d frame=%u\n",
                                                 id, need0, g.r, unsigned(frame_counter));
                                told[std::size_t(id)] = unsigned(frame_counter);
                                g = Guard{};
                            }
                        }
                        // (round 51) The straight way there crosses the picture the
                        // GBA shows, where no copy is drawn: it stopped at its edge
                        // until the hand-over and jumped (room 210, line 17: the man
                        // in front of the shop, put at the top of the square 224
                        // frames later: 139 px). With time for it at his own pace he
                        // walks out over the nearest output edge and in again from
                        // the edge behind his put spot. MOTHER3_WS_WAY_ROUND=0: old.
                        static const bool way_round = env_on("MOTHER3_WS_WAY_ROUND");
                        if (way_round && g.kind == Guard::kTravel && g.prio < 0 && !g.open && v > 0) {
                            auto blocked = [&](int x16, int y16, int lim) {
                                int q4[4];
                                sbox(x16, y16, bx0, by0, bx1, by1, q4);
                                return box_seen(q4[0], q4[1], q4[2], q4[3], prio) && native_overlap(q4[0], q4[1], q4[2], q4[3]) > lim;
                            };
                            int qa[4], qb[4];
                            sbox(n.fx16, n.fy16, bx0, by0, bx1, by1, qa);
                            sbox(dx16, dy16, bx0, by0, bx1, by1, qb);
                            const int lim = std::max(native_overlap(qa[0], qa[1], qa[2], qa[3]), native_overlap(qb[0], qb[1], qb[2], qb[3]));
                            int wx = n.fx16, wy = n.fy16;
                            bool cross = false;
                            for (int s = 0; s < 1024 && !cross && (wx != dx16 || wy != dy16); ++s) {
                                wx += std::clamp(dx16 - wx, -16, 16);
                                wy += std::clamp(dy16 - wy, -16, 16);
                                cross = blocked(wx, wy, lim);
                            }
                            if (cross) {
                                // steps of 1 px from (x16, y16) until out of the output, -1: no way
                                auto way = [&](int x16, int y16, int ux, int uy, bool out) {
                                    for (int s = 1; s < 256; ++s) {
                                        int q4[4];
                                        sbox(x16 + ux * s * 16, y16 + uy * s * 16, bx0, by0, bx1, by1, q4);
                                        if (out_of_output(q4)) return s;
                                        if (blocked(x16 + ux * s * 16, y16 + uy * s * 16, lim)) return -1;
                                        if (out && actor && map_blocked_inside(m, actor->o, (x16 >> 4) + ux * s, (y16 >> 4) + uy * s) == 1) return -1;
                                    }
                                    return -1;
                                };
                                static constexpr int kD[4][2] = {{0, 1}, {0, -1}, {-1, 0}, {1, 0}};
                                int k1 = 1 << 20, k2 = 1 << 20;
                                for (const auto& d : kD) {
                                    const int a1 = way(n.fx16, n.fy16, d[0], d[1], true);
                                    if (a1 > 0 && a1 < k1) { k1 = a1; g.via_x = static_cast<std::int8_t>(d[0]); g.via_y = static_cast<std::int8_t>(d[1]); }
                                    const int a2 = way(dx16, dy16, d[0], d[1], false);
                                    if (a2 > 0 && a2 < k2) { k2 = a2; g.in_x = static_cast<std::int8_t>(d[0]); g.in_y = static_cast<std::int8_t>(d[1]); }
                                }
                                const bool ok = k1 < 1 << 20 && k2 < 1 << 20 && (k1 + k2 + 4) * 16 / v + 8 <= g.r;
                                if (ok) {
                                    g.via = 1;
                                    g.departed = true;
                                }
                                std::fprintf(stderr, "[mother3:obj] guard obj%d travel crosses the native picture: way round %s (out %d,%d %d px, "
                                             "in %d px, %d frames) frame=%u\n", id, ok ? "taken" : "refused", int(g.via_x), int(g.via_y),
                                             k1 < 1 << 20 ? k1 : -1, k2 < 1 << 20 ? k2 : -1, g.r, unsigned(frame_counter));
                            }
                        }
                    } else {
                        g.hidden = true;
                        g.put_done = !pl.put;   // an appearance: already on its spot (hidden)
                        int way_x = pl.ux, way_y = pl.uy;   // it walks in along this
                        if (pl.chase) {
                            // (round 51) he comes over the nearest output edge that
                            // is not on the player's side of him (his first leg may
                            // be 3 px: the player still turns while the text is up)
                            int best = 1 << 20;
                            for (const auto& d : {std::array<int, 2>{0, 1}, {1, 0}, {-1, 0}, {0, -1}}) {
                                if (d[0] * pl.chase_dx + d[1] * pl.chase_dy < -16) continue;
                                int kk = 0;
                                for (; kk < 512; ++kk) {
                                    int r2[4];
                                    sbox(dx16 - d[0] * kk * 16, dy16 - d[1] * kk * 16, bx0, by0, bx1, by1, r2);
                                    if (box_seen(r2[0], r2[1], r2[2], r2[3], prio)) { kk = 1 << 20; break; }
                                    if (out_of_output(r2)) break;
                                }
                                if (kk < best) { best = kk; way_x = d[0]; way_y = d[1]; }
                            }
                        }
                        g.ux = way_x; g.uy = way_y;
                        // Frames from its first step until the native picture
                        // shows it (camera as now).
                        // (chase: he stands on his spot while the text is up, no meeting
                        // further along his walk)
                        for (int k = 1; k <= kHorizon && !pl.chase; ++k) {
                            const int o16 = k * v;
                            int r2[4];
                            sbox(dx16 + way_x * o16, dy16 + way_y * o16, bx0, by0, bx1, by1, r2);
                            if (box_seen(r2[0], r2[1], r2[2], r2[3], prio)) { g.seen_after = k; break; }
                        }
                        // Start beyond the output edge, back along its line.
                        int k = 0;
                        for (; k < 512; ++k) {
                            int r2[4];
                            sbox(dx16 - way_x * k * 16, dy16 - way_y * k * 16, bx0, by0, bx1, by1, r2);
                            if (out_of_output(r2)) break;
                        }
                        g.qx16 = dx16 - way_x * (k + 2) * 16; g.qy16 = dy16 - way_y * (k + 2) * 16;
                        g.hide_k = k;
                        // Not through a blocking map cell where the output shows
                        // the way (round 18, the user: room 210 line 27's Kumatora
                        // and Wess came down through a bench): left to the game.
                        bool walled = false;
                        if (actor)
                            for (int s = 1; s <= k + 2 && !walled; ++s) {
                                const int fx = (dx16 - way_x * s * 16) >> 4, fy = (dy16 - way_y * s * 16) >> 4;
                                int r3[4];
                                sbox(fx * 16, fy * 16, bx0, by0, bx1, by1, r3);
                                if (out_of_output(r3)) break;
                                walled = map_blocked_inside(m, actor->o, fx - 4, fy) == 1 || map_blocked_inside(m, actor->o, fx + 4, fy) == 1;
                            }
                        // (round 20, slot 8; the user allowed it)
                        // Fassad and Salsa come down to the well square past
                        // the bench under the top letterbox box.
                        if (walled && actor && wall_ok(room, m.u16(actor->o + 0x88), dx16 >> 4, dy16 >> 4)) {
                            walled = false;
                            if (debug)
                                std::fprintf(stderr, "[mother3:obj] guard obj%d way in over a blocking cell allowed (listed) frame=%u\n",
                                             id, unsigned(frame_counter));
                        }
                        g.r = pl.wait_move + g.seen_after;
                        g.open = pl.move_open;
                        g.open_now = pl.move_open_now;
                        g.r_after = pl.move_after + g.seen_after;
                        // Staged behind an open wait, its spot natively seen at once
                        // (seen_after <= 1), and its waiting point clamped more than
                        // 2 px short of where its pace would need it: it cannot meet
                        // its actor (round 18, room 210 line 27: Wess's copy stood on
                        // Kumatora's, read as one figure, then jumped 12 px). Left to
                        // the game (he appears on his put spot, half under the bar).
                        if (debug)
                            std::fprintf(stderr, "[mother3:obj] travel-in obj%d k %d seen_after %d move_after %d open %d v %d frame=%u\n", id, k,
                                         g.seen_after, pl.move_after, g.open ? 1 : 0, v, unsigned(frame_counter));
                        // (only an entrance staged behind an open wait, which stands
                        // waiting near the edge: the map also marks ledges that
                        // scripted walks cross, slot 2's Thomas walks up over one)
                        if (walled && g.open) {
                            static std::array<unsigned, 25> told{};
                            if (unsigned(frame_counter) - told[std::size_t(id)] > 120)
                                std::fprintf(stderr, "[mother3:obj] guard obj%d travel in refused: its way in crosses a blocking map cell "
                                             "frame=%u\n", id, unsigned(frame_counter));
                            told[std::size_t(id)] = unsigned(frame_counter);
                            g = Guard{};
                        }
                        // (round 20, slot 8) a listed entrance (kWallOk, the user's
                        // exception) may walk in while the text is up and wait on
                        // its spot: Fassad, whom the game shows the moment it puts
                        // him, walks in from the top edge during Wess's line.
                        // (round 25: the slot's sprite from RAM; a hidden actor has
                        // no drawn entry yet, room 31's Pigmask)
                        g.listed = pl.chase || wall_ok(room, m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88), dx16 >> 4, dy16 >> 4);
                        const int peek_k = g.listed ? 1 << 10 : 16;
                        // (round 51) behind a text, more than 24 px short of its
                        // spot if it waits just inside the edge, and seen there
                        // within its first steps: it has the whole text to come, it
                        // walks in and waits on its spot (room 37: Boney at the
                        // tunnel's mouth, 40 px short, jumped as the native picture
                        // showed him). MOTHER3_WS_ON_SPOT=0: old.
                        static const bool on_spot = env_on("MOTHER3_WS_ON_SPOT");
                        g.on_spot = on_spot && g.open && g.open_now && !g.listed && !walled && g.seen_after > 2 && pl.move_after <= 2 &&
                                    (k - 16) * 16 > v * g.seen_after / 8 + 24 * 16;
                        if (g.open && g.seen_after <= 2 && -v * pl.move_after - (peek_k - k) * 16 > 32) {
                            static std::array<unsigned, 25> told{};
                            if (unsigned(frame_counter) - told[std::size_t(id)] > 120)
                                std::fprintf(stderr, "[mother3:obj] guard obj%d travel in refused: staged %d px short of a spot seen at "
                                             "once frame=%u\n", id, (-v * pl.move_after - (16 - k) * 16) >> 4, unsigned(frame_counter));
                            told[std::size_t(id)] = unsigned(frame_counter);
                            g = Guard{};
                        }
                        // A never-shown actor's copy that cannot reach its spot by
                        // the first step (its lower-bound wait plus 24 frames) is
                        // not started (round 17 triage, room 31: an old man walked
                        // in from the edge and jumped 50 px onto his actor).
                        if (g.fresh) {
                            const int cap = v <= 8 ? v + 2 : fast16(v);
                            const int dist0 = std::max(std::abs(dx16 - g.qx16), std::abs(dy16 - g.qy16));
                            // (nor one whose way in crosses the natively seen
                            // picture: room 58's officer, hidden in the landed
                            // capsule, came down from the top bar through the
                            // picture, cut at its edge, sinking into the capsule)
                            bool through = false;
                            for (int s = 1; s <= k + 2 && !through; ++s) {
                                int r3[4];
                                sbox(dx16 - way_x * s * 16, dy16 - way_y * s * 16, bx0, by0, bx1, by1, r3);
                                through = box_seen(r3[0], r3[1], r3[2], r3[3], prio);
                            }
                            if (through && !g.native_walk) {
                                static std::array<unsigned, 25> told{};
                                if (unsigned(frame_counter) - told[std::size_t(id)] > 120)
                                    std::fprintf(stderr, "[mother3:obj] guard obj%d travel in refused: its way in crosses the "
                                                 "native picture frame=%u\n", id, unsigned(frame_counter));
                                told[std::size_t(id)] = unsigned(frame_counter);
                                g = Guard{};
                            } else if (!(g.open && g.listed) && (dist0 + cap - 1) / std::max(1, cap) > pl.wait_move + 24) {
                                // (round 25: an open wait's lower bound is no deadline
                                // for a listed entrance, which waits on its spot)
                                // Too far to walk in from beyond the edge in time: it
                                // appears as near the edge as its own pace still
                                // allows, on its walk line, and walks to its spot by
                                // its first step (round 17, the user; room 31's old man).
                                // (round 51; Claus was seen to teleport as he
                                // comes into the jail) Room 109, line 6: Claus shown in the
                                // doorway 17 frames into the scene. Placed 10 px short of
                                // his spot he counted as a waiting copy in view, the round
                                // 32 rule parked him back beyond the output edge, and his
                                // hair came up through the dark under the room until he
                                // jumped 50 px onto himself. One placed here walks at once,
                                // at its own pace, and is never parked.
                                // MOTHER3_WS_NEAR_SPOT=0: old.
                                static const bool near_spot = env_on("MOTHER3_WS_NEAR_SPOT");
                                const int s16 = std::max(16, (near_spot ? v : cap) * std::max(1, pl.wait_move));
                                g.qx16 = dx16 - way_x * s16; g.qy16 = dy16 - way_y * s16;
                                g.hide_k = s16 >> 4;
                                if (near_spot) g.departed = true;
                                std::fprintf(stderr, "[mother3:obj] guard obj%d travel in: too far from the edge (%d px); appears %d px "
                                             "from its spot frame=%u\n", id, dist0 >> 4, s16 >> 4, unsigned(frame_counter));
                            }
                        }
                        // (round 18) planned within 2 frames of a camera cut (the whole
                        // picture is new) and too far to walk in from beyond the edge by
                        // its first step: it starts on its walk line inside the output,
                        // as near the edge as its pace (+12.5%) still brings it onto its
                        // spot exactly then, drawn from the cut on (room 349: Lucas put
                        // 74 px from the left output edge 98 frames after the pan's cut;
                        // the user)
                        if (g.kind == Guard::kTravel && !g.open && cut_age_ <= 2) {
                            const int cap = g.fresh && v <= 8 ? v + 2 : fast16(v);
                            const int W = std::max(1, pl.wait_move);
                            const int s16 = std::max(16, cap * W);
                            if (std::max(std::abs(dx16 - g.qx16), std::abs(dy16 - g.qy16)) > s16) {
                                int r3[4];
                                sbox(dx16 - pl.ux * s16, dy16 - pl.uy * s16, bx0, by0, bx1, by1, r3);
                                if (!box_seen(r3[0], r3[1], r3[2], r3[3], prio)) {
                                    g.qx16 = dx16 - pl.ux * s16; g.qy16 = dy16 - pl.uy * s16;
                                    g.hide_k = s16 >> 4;
                                    g.seen_after = 0; g.r = W; g.r_after = pl.move_after;   // deadline = first step
                                    g.departed = true;                                     // never waits in view
                                    std::fprintf(stderr, "[mother3:obj] guard obj%d travel in on a camera cut: appears %d px from "
                                                 "its spot frame=%u\n", id, s16 >> 4, unsigned(frame_counter));
                                }
                            }
                        }
                    }
                    if (g.kind == Guard::kTravel) {
                    if (debug)
                        std::fprintf(stderr, "[mother3:obj] guard obj%d travel box %d,%d-%d,%d listed %d known %d\n", id, g.bx0,
                                     g.by0, g.bx1, g.by1, n.listed ? 1 : 0, n.known ? 1 : 0);
                    std::fprintf(stderr, "[mother3:obj] guard obj%d travel%s: %d,%d -> put spot %d,%d at %d/16 px per frame, "
                                 "due in %d%s frames (put in %d)%s frame=%u\n", id, g.hidden ? " in" : "", g.qx16 >> 4,
                                 g.qy16 >> 4, dx16 >> 4, dy16 >> 4, v, g.r, g.open ? "+" : "", pl.put ? pl.wait_put : -1,
                                 g.prio >= 0 ? " (waits beside the spot of an earlier walker)" : "", unsigned(frame_counter));
                    if (g.prio >= 0)
                        std::fprintf(stderr, "[mother3:obj] guard obj%d yields to obj%d: its put %d,%d box %dx%d, ours box %dx%d, "
                                     "its move seq %d opens %d, ours seq %d put opens %d frame=%u\n", id, g.prio,
                                     plans[std::size_t(g.prio)].px, plans[std::size_t(g.prio)].py,
                                     now[std::size_t(g.prio)].bx1 - now[std::size_t(g.prio)].bx0,
                                     now[std::size_t(g.prio)].by1 - now[std::size_t(g.prio)].by0, bx1 - bx0, by1 - by0,
                                     plans[std::size_t(g.prio)].seq, plans[std::size_t(g.prio)].move_opens, pl.seq, pl.put_opens,
                                     unsigned(frame_counter));
                    }
                }
            }
            // (round 18) A camera cut shows an actor standing in the output margin,
            // out of the native picture, and the script walks it into the picture
            // later (room 349: Duster stood 56 px from the left output edge for 115
            // frames, then walked in behind Lucas, whose copy walked through him;
            // the user). The native picture
            // first shows it walking in, so by the user's rule it walks in from the
            // edge: held out of view; the held -> travel step walks it in from
            // beyond the edge behind its first step when its pace makes it, else
            // it is shown when it walks (room 37's "escondido atÃ© andar").
            if (g.kind == Guard::kNone && cut_age_ == 0 && actor && actor->virt == false && travel_on && plans_fresh && settled &&
                character && !on_purpose && n.raw_shown && n.listed && n.known && n.vis && !n.seen &&
                m.u8(actor->o + 0x8B) < 8 && pl.move && !pl.put && !pl.move_open && pl.move_opens == 0 && pl.v16 > 0 &&
                pl.wait_move > kGuardLearn && pl.wait_move <= kHorizon) {
                const int prio = body[std::size_t(id)].prio;
                bool walks_in = false;
                for (int k = 1; k <= kHorizon && !walks_in; ++k) {
                    int r2[4];
                    sbox(n.fx16 + pl.ux * k * pl.v16, n.fy16 + pl.uy * k * pl.v16, n.bx0, n.by0, n.bx1, n.by1, r2);
                    walks_in = box_seen(r2[0], r2[1], r2[2], r2[3], prio);
                }
                if (walks_in) {
                    g = Guard{};
                    g.kind = Guard::kHold;
                    g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                    g.room = static_cast<std::uint16_t>(room);
                    g.sprite = static_cast<std::uint16_t>(n.sprite);
                    g.bx0 = n.bx0; g.by0 = n.by0; g.bx1 = n.bx1; g.by1 = n.by1;
                    g.anim = static_cast<std::uint8_t>(m.u8(actor->o + 0x8B));
                    std::fprintf(stderr, "[mother3:obj] guard obj%d shown by a camera cut standing at %d,%d out of the native "
                                 "picture, walks into it in %d frames: held out of view frame=%u\n", id, n.fx16 >> 4,
                                 n.fy16 >> 4, pl.wait_move, unsigned(frame_counter));
                }
            }
            if (g.kind == Guard::kNone && p.valid && !blink && settled && character && (!n.listed || n.known || put_far) &&
                (!n.listed || !p.vis || n.sprite == p.sprite) && !on_purpose) {
                int pr[4], nr[4];
                sbox(p.fx16, p.fy16, p.bx0, p.by0, p.bx1, p.by1, pr);
                sbox(n.fx16, n.fy16, n.bx0, n.by0, n.bx1, n.by1, nr);
                const int dist = std::max(std::abs(n.fx16 - p.fx16), std::abs(n.fy16 - p.fy16)) >> 4;
                const unsigned spr = n.listed ? n.sprite : p.sprite;
                // A walk across the output edge is no event: the box was (is)
                // entirely outside the output, a step away.
                const bool walked_in = p.placed && out_of_output(pr) && dist <= 8;
                const bool walked_out = n.listed && n.known && out_of_output(nr) && dist <= 8;
                // A jump from a natively seen spot into the margins is one
                // too (the copy's way over is drawn only outside the native
                // picture); one into the natively seen area is the game's.
                const bool far_jump = n.vis && p.vis && !n.seen && dist > 12;
                // (not within 2 frames of a camera cut: what appears with the cut
            // belongs to the new picture, "stands -> visible from before";
            // round 17 triage, room 37: held, then walked in and jumped 66 px)
            // (round 19) nor an actor the game showed the frame before on the
            // same spot (behind a moved bar or the edge): the cover reveals it
            // (slot 2 at zoom 0.75: the parked tank coming out under the top
            // bar was held out of view for 37 frames, after a learning copy
            // drawn in its driving pose)
            // (placed the frame before too: drawn there, only out of the
            // visible area; room 69's walker the game draws every other frame
            // is not placed on its off frames, and kept its pop-in handling)
            const bool revealed = p.valid && p.placed && p.raw_shown && n.raw_shown &&
                                  std::abs(p.rx16 - n.rx16) <= 16 && std::abs(p.ry16 - n.ry16) <= 16;
            // (round 28, user slot 9, room 69) nor an actor drawn in the last
            // 12 frames: Hinawa is drawn one frame in six; walking out left
            // and on into the margins each of her "on" frames read as a
            // pop-in, whose learning copy then walked right from the output
            // edge to where the game left her hidden ("depois que ela some,
            // ela comeca a andar bem devagarinho pra direita").
            // MOTHER3_WS_POPIN_RECENT=0: off.
            static const bool recent_on = [] { const char* e = std::getenv("MOTHER3_WS_POPIN_RECENT"); return !(e && *e == '0'); }();
            const bool recent_vis = recent_on && vis_seen_[std::size_t(id)] &&
                                    unsigned(frame_counter) - vis_frame_[std::size_t(id)] <= 12u;
            if (n.vis && vis_frame_[std::size_t(id)] != unsigned(frame_counter)) {
                vis_prev_[std::size_t(id)] = vis_seen_[std::size_t(id)] ? vis_frame_[std::size_t(id)] : 0u;
                vis_frame_[std::size_t(id)] = unsigned(frame_counter);
                vis_seen_[std::size_t(id)] = true;
            }
            // ... and its "vanish" is one of those off frames: shown one frame
            // after an off gap of up to 12, it is blinking, not hidden; the
            // last hide (room 69: she stops at x 330, hidden) is the game's own
            // disappearance, no walk-out copy (that copy, slower than the
            // panning camera, drifted right across the screen).
            const unsigned vgap = vis_frame_[std::size_t(id)] - vis_prev_[std::size_t(id)];
            const bool blinking = recent_on && vis_seen_[std::size_t(id)] && vis_prev_[std::size_t(id)] &&
                                  vgap > 1u && vgap <= 12u;
            const bool popin = n.vis && !p.vis && !n.seen && !walked_in && !revealed && cut_age_ > 2 && !recent_vis &&
                               !emerges_in_place(spr) && !door_pop_in(room, spr, n.fx16 >> 4, n.fy16 >> 4) &&
                               !handover_[std::size_t(id)].on;   // (round 37) drawn on the swapped-out actor's spot
                // (round 25, slot 8) a kVanishWalkOuts prop natively hidden
                // behind a BG though its box reaches into the native rect (the
                // train behind the station) vanishes like a margin-only one
                const VanishWalkOut* seen_ok_wo = p.seen ? vanish_walk_out(room, spr, p.fx16 >> 4, p.fy16 >> 4, false) : nullptr;
                const bool vanish = p.vis && (!p.seen || (seen_ok_wo && seen_ok_wo->seen_ok)) && !n.seen && !n.vis && !walked_out &&
                                    // (round 44) the frame the game hides a kGoneOffscreen actor for
                                    // good is no walk-out either: Hinawa's ghost, already gone from the
                                    // margins, came back for it and crossed the left one (room 69)
                                    !gone_offscreen(room, spr, p.fx16 >> 4, p.fy16 >> 4);
                const int prio = actor ? body[std::size_t(id)].prio : 2;
                // Its new spot is on another (presented) actor: the script
                // parks them on top of each other off-screen until they walk
                // in (Kumatora and Wess, 8 px apart, room 210). Shown there,
                // they stood inside each other in the margin.
                // Of two such actors the one nearer the native picture (likely
                // the first to walk into it: Kumatora) stays shown; the other
                // (Wess) waits out of view.
                auto native_dist = [](const int* r) {
                    return std::max({0, -r[2], r[0] - 240, -r[3], r[1] - 160});
                };
                bool crowd = false;
                for (int j = 0; j < 25 && !crowd && n.listed && n.known; ++j) {
                    const auto& o2 = now[std::size_t(j)];
                    if (j == id || !o2.listed || !o2.known || !(o2.vis || o2.seen)) continue;
                    if (std::abs(o2.x16 - n.x16) >= 12 * 16 || std::abs(o2.y16 - n.y16) >= 8 * 16) continue;
                    int r2[4];
                    sbox(o2.x16, o2.y16, o2.bx0, o2.by0, o2.bx1, o2.by1, r2);
                    int rn[4];
                    sbox(n.x16, n.y16, n.bx0, n.by0, n.bx1, n.by1, rn);
                    const int d2 = native_dist(r2), dn = native_dist(rn);
                    crowd = d2 < dn || (d2 == dn && j < id);
                }
                if (debug && (n.vis != p.vis || dist > 8))
                    std::fprintf(stderr, "[mother3:obj] guard obj%d check: vis %d->%d seen %d->%d placed %d dist %d in %d out %d "
                                 "pbox %d,%d-%d,%d nbox %d,%d-%d,%d\n", id, p.vis, n.vis, p.seen, n.seen, p.placed, dist,
                                 walked_in, walked_out, pr[0], pr[1], pr[2], pr[3], nr[0], nr[1], nr[2], nr[3]);
                if (popin && actor && crowd) {
                    g = Guard{};
                    g.kind = Guard::kHold;
                    g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                    std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in at %d,%d on another actor: held out of view "
                                 "frame=%u\n", id, n.fx16 >> 4, n.fy16 >> 4, unsigned(frame_counter));
                } else if (popin && actor && [&] {
                               // (round 18) shown where it stood hidden, mostly behind the
                               // output edge or a moved letterbox bar already (room 24: a
                               // staged stander shown at the scene start with 8 rows of legs
                               // under the top bar while the camera pans up): the edge
                               // reveals it; no learning copy 10 px further out (it slid in
                               // with the pan and snapped back 10 px)
                               int ddx = 0, ddy = 0;
                               std::uint8_t ax2 = 0;
                               if (!edge_way(nr, prio, &ddx, &ddy, &ax2)) return false;
                               if (p.raw_shown || !n.raw_shown || p.rx16 != n.rx16 || p.ry16 != n.ry16) return false;
                               if (std::abs(ddx) + std::abs(ddy) > 12) return false;
                               std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in at %d,%d shown in place %d px inside the output "
                                            "edge: revealed by it frame=%u\n", id, n.fx16 >> 4, n.fy16 >> 4,
                                            std::abs(ddx) + std::abs(ddy) - 2, unsigned(frame_counter));
                               return true;
                           }()) {
                    // (no guard: the edge reveals it)
                } else if (popin && actor) {
                    int dx = 0, dy = 0;
                    std::uint8_t axis = 0;
                    if (edge_way(nr, prio, &dx, &dy, &axis)) {
                        g = Guard{};
                        g.kind = Guard::kEnter;
                        g.qx16 = n.fx16 + dx * 16; g.qy16 = n.fy16 + dy * 16;
                        g.axis = axis;
                        // The way in is decided by the actor's first step (it
                        // comes from behind, along its walk), learnt over the
                        // next kGuardLearn frames; the nearest edge otherwise.
                        g.pend = kGuardLearn;
                        g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                        // Shown elsewhere (out of the output) the frame before: put here from there.
                        g.from = p.raw_shown && std::max(std::abs(p.rx16 - n.fx16), std::abs(p.ry16 - n.fy16)) > 8 * 16;
                        g.ox16 = p.rx16; g.oy16 = p.ry16;
                        std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in at %d,%d: waits at %d,%d to learn whether it "
                                     "walks (sprite %03x raw %d,%d bc %02x room %u script %08x pc %08x) frame=%u\n", id,
                                     n.fx16 >> 4, n.fy16 >> 4, g.qx16 >> 4, g.qy16 >> 4, unsigned(n.sprite), p.rx16 >> 4,
                                     p.ry16 >> 4, unsigned(m.u8(kObjects + kObjectStride * std::uint32_t(id) + 0xBC)), room,
                                     unsigned(m.u32(kRoomScript)), unsigned(m.u32(kLogicPc)), unsigned(frame_counter));
                    } else {
                        std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in at %d,%d: no way in from the output edge "
                                     "(box %d,%d-%d,%d) frame=%u\n", id, n.fx16 >> 4, n.fy16 >> 4, nr[0], nr[1], nr[2], nr[3],
                                     unsigned(frame_counter));
                    }
                } else if (far_jump && actor && draco_scene_) {
                    // (round 22, slot 1) thrown by the Draco: no walk over.
                    std::fprintf(stderr, "[mother3:obj] guard obj%d jump %d,%d -> %d,%d while the Draco is shown: thrown, "
                                 "left to the game frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, n.fx16 >> 4, n.fy16 >> 4,
                                 unsigned(frame_counter));
                } else if (far_jump && actor && id < 5 && side_by_side[std::size_t(id)]) {
                    g = Guard{};
                    g.kind = Guard::kJump;
                    g.qx16 = p.fx16; g.qy16 = p.fy16;
                    g.axis = std::abs(n.fx16 - p.fx16) >= std::abs(n.fy16 - p.fy16) ? 0 : 1;
                    side_wait_[std::size_t(id)] = {true, n.fx16, n.fy16};
                    std::fprintf(stderr, "[mother3:obj] guard obj%d jump %d,%d -> %d,%d: the party is put side by side: there "
                                 "if it stays frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, n.fx16 >> 4, n.fy16 >> 4,
                                 unsigned(frame_counter));
                } else if (far_jump && actor && crowd) {
                    // Walks out from the old spot, then waits out of view.
                    g = Guard{};
                    g.kind = Guard::kExit;
                    g.hold_after = true;
                    g.qx16 = p.fx16; g.qy16 = p.fy16;
                    g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                    int dx = 0, dy = 0;
                    std::uint8_t axis = 0;
                    // At its own pace (round 16c), not at least 1 px per frame.
                    const int own = natural16();
                    if (std::abs(p.vx16) + std::abs(p.vy16) >= 4) {
                        const int sp = std::max(std::abs(p.vx16), std::abs(p.vy16));
                        g.ex16 = p.vx16 * own / sp; g.ey16 = p.vy16 * own / sp;
                    } else if (edge_way(pr, prio, &dx, &dy, &axis)) {
                        g.ex16 = dx > 0 ? own : dx < 0 ? -own : 0;
                        g.ey16 = dy > 0 ? own : dy < 0 ? -own : 0;
                    }
                    if (!g.ex16 && !g.ey16) { g.kind = Guard::kHold; g.hold_after = false; }
                    std::fprintf(stderr, "[mother3:obj] guard obj%d jump %d,%d -> %d,%d onto another actor: walks out "
                                 "(step %d,%d) and waits frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, n.fx16 >> 4,
                                 n.fy16 >> 4, g.ex16, g.ey16, unsigned(frame_counter));
                } else if ((debug && far_jump && actor &&
                            std::fprintf(stderr, "[mother3:obj] jumpcheck obj%d seen %d fresh %d move %d put %d@%d open %d v %d wait %d frame=%u\n",
                                         id, p.seen ? 1 : 0, plans_fresh ? 1 : 0, pl.move ? 1 : 0, pl.put ? 1 : 0, pl.wait_put,
                                         pl.move_open ? 1 : 0, pl.v16, pl.wait_move, unsigned(frame_counter)) < 0) ||
                           (far_jump && actor && travel_on && p.seen && plans_fresh && pl.move && (!pl.put || pl.wait_put <= 2) &&
                           !pl.move_open &&
                           pl.v16 > 0 && [&] {
                               // A walk over from a natively seen spot that its own pace
                               // cannot finish before the native picture shows the actor
                               // on its planned path (round 18, room 87: Kumatora's copy
                               // walked 49 frames, then hopped 55 px): held out of view
                               // until it walks (the user's choice for room 37).
                               const int c = fast16(natural16());
                               // (simply: it cannot reach the new spot by the actor's
                               // first step there; the predicted native sighting below
                               // misses a camera that starts to move later)
                               if ((std::max(std::abs(n.fx16 - p.fx16), std::abs(n.fy16 - p.fy16)) + c - 1) / std::max(1, c) >
                                   pl.wait_move + 8)
                                   return true;
                               int qx = p.fx16, qy = p.fy16, ax = n.fx16, ay = n.fy16;
                               for (int k = 1; k <= kHorizon; ++k) {
                                   if (k > pl.wait_move) { ax += pl.ux * pl.v16; ay += pl.uy * pl.v16; }
                                   qx += std::clamp(ax - qx, -c, c);
                                   qy += std::clamp(ay - qy, -c, c);
                                   if (std::abs(ax - qx) <= 16 && std::abs(ay - qy) <= 16) {
                                       if (debug) std::fprintf(stderr, "[mother3:obj] jumpsim obj%d meets at k %d c %d frame=%u\n", id, k, c,
                                                               unsigned(frame_counter));
                                       return false;
                                   }
                                   int r2[4];
                                   // (its box: the new one when known, else the one it had)
                                   if (n.known && n.bx1 > n.bx0) sbox(ax, ay, n.bx0, n.by0, n.bx1, n.by1, r2);
                                   else sbox(ax, ay, p.bx0, p.by0, p.bx1, p.by1, r2);
                                   const int ox = -((k * cam_vx16) >> 4), oy = -((k * cam_vy16) >> 4);
                                   if (box_seen(r2[0] + ox, r2[1] + oy, r2[2] + ox, r2[3] + oy, prio)) return true;
                               }
                               return false;
                           }())) {
                    g = Guard{};
                    g.kind = Guard::kHold;
                    g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                    std::fprintf(stderr, "[mother3:obj] guard obj%d jump %d,%d -> %d,%d (%d px): a walk over at its own pace would "
                                 "not meet it before the native picture shows it: held out of view frame=%u\n", id, p.fx16 >> 4,
                                 p.fy16 >> 4, n.fx16 >> 4, n.fy16 >> 4, dist, unsigned(frame_counter));
                } else if (far_jump && actor && p.seen && travel_on && plans_fresh && pl.move && !pl.put &&
                           pl.move_opens <= 1 && pl.v16 > 0 && pl.wait_move > kGuardLearn && [&] {
                               // (only when a walk over would run through the natively
                               // seen picture for more than 24 px, where a copy is not
                               // drawn: room 47's 160 px down the middle of the picture;
                               // a short walk over in the margins is drawn and kept,
                               // room 87's Lucas and Boney, r087_l007)
                               const int ddx = n.rx16 - p.fx16, ddy = n.ry16 - p.fy16;
                               const int len = std::max(std::abs(ddx), std::abs(ddy)) >> 4;
                               int seen_px = 0;
                               for (int s = 4; s < len; s += 4) {
                                   int rr[4];
                                   sbox(p.fx16 + ddx * s / std::max(1, len), p.fy16 + ddy * s / std::max(1, len), p.bx0, p.by0,
                                        p.bx1, p.by1, rr);
                                   if (box_seen(rr[0], rr[1], rr[2], rr[3], prio)) seen_px += 4;
                               }
                               // (or to a spot out of the output: room 885's party, put
                               // 80 px down out of view during a fade; their walk-over
                               // copies stood on the old spot as the picture came back)
                               int rn[4];
                               sbox(n.rx16, n.ry16, p.bx0, p.by0, p.bx1, p.by1, rn);
                               // (and its scripted walk then leads back the way it was put:
                               // a copy walking over would go there and turn back; room
                               // 87's Boney walks on from his new spot and keeps his)
                               const bool back = ddx * pl.ux + ddy * pl.uy < 0;
                               if (debug)
                                   std::fprintf(stderr, "[mother3:obj] jumppath obj%d len %d seen %d out %d back %d frame=%u\n", id, len,
                                                seen_px, out_of_output(rn) ? 1 : 0, back ? 1 : 0, unsigned(frame_counter));
                               return (seen_px > 24 && back) || out_of_output(rn);
                           }()) {
                    // (round 18) put from a natively seen spot to a spot it stands on until
                    // its scripted walk (room 47: Boney put from beside Lucas to 448,184
                    // under the bottom bar; the walk over ran through the native picture,
                    // drawn only where the native picture does not draw him: he grew out of
                    // a line in the middle of the floor). Natively it vanishes there; it is
                    // held out of view, and the held -> travel step walks it in from the
                    // edge behind its first move when its pace can make it (else it is
                    // shown when it walks). The continuity converge that would present it
                    // from the picture's edge is dropped.
                    g = Guard{};
                    g.kind = Guard::kHold;
                    g.tx16 = n.rx16; g.ty16 = n.ry16; g.have_t = true;
                    tracks_[std::size_t(id)] = Track{};
                    std::fprintf(stderr, "[mother3:obj] guard obj%d jump %d,%d -> %d,%d from a natively seen spot, walks in %d "
                                 "frames: held out of view frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, n.rx16 >> 4, n.ry16 >> 4,
                                 pl.wait_move, unsigned(frame_counter));
                } else if (far_jump && actor) {
                    g = Guard{};
                    g.kind = Guard::kJump;
                    g.qx16 = p.fx16; g.qy16 = p.fy16;
                    g.axis = std::abs(n.fx16 - p.fx16) >= std::abs(n.fy16 - p.fy16) ? 0 : 1;
                    std::fprintf(stderr, "[mother3:obj] guard obj%d jump %d,%d -> %d,%d (%d px): walks over frame=%u\n", id,
                                 p.fx16 >> 4, p.fy16 >> 4, n.fx16 >> 4, n.fy16 >> 4, dist, unsigned(frame_counter));
                } else if (vanish && blinking && actor) {
                    std::fprintf(stderr, "[mother3:obj] guard obj%d vanish at %d,%d while blinking (gap %u): left to the game "
                                 "frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, vgap, unsigned(frame_counter));
                } else if (vanish) {
                    // Only an actor that was walking walks on out of the output
                    // (the user's rule: it walks and vanishes -> it walks out).
                    // One that stood is left to the game: no walk is invented.
                    const int lsp = std::max(std::abs(p.lvx16), std::abs(p.lvy16));
                    const bool walking = p.still <= kGuardWalkMemory && lsp >= 4 && lsp <= kGuardWalkStep16;
                    // Its way on out of the output must not cross the native
                    // picture (the copy is never drawn there: room 356's trash
                    // can, hidden walking left at the right edge, was walked
                    // across the whole screen, wiped at one seam and back out of
                    // the other, round 16 triage).
                    auto way_out_clear = [&](int ux, int uy) {
                        int b[4] = {pr[0], pr[1], pr[2], pr[3]};
                        for (int k = 0; k < 512; ++k) {
                            if (out_of_output(b)) return true;
                            if (k > 0 && box_seen(b[0], b[1], b[2], b[3], prio) &&
                                native_overlap(b[0], b[1], b[2], b[3]) > native_overlap(pr[0], pr[1], pr[2], pr[3]))
                                return false;
                            b[0] += ux; b[2] += ux; b[1] += uy; b[3] += uy;
                        }
                        return false;
                    };
                    const int ux = p.lvx16 > 0 ? 1 : p.lvx16 < 0 ? -1 : 0, uy = p.lvy16 > 0 ? 1 : p.lvy16 < 0 ? -1 : 0;
                    const bool clear = walking && way_out_clear(ux, uy);
                    // A standing actor put far away out of the output (shown
                    // there, a teleport): walked out toward its new place (the
                    // user's rule: a teleport is walked; room 69: Lucas taken
                    // from the right margin to x 1655 vanished on the spot).
                    // (round 51) Room 32, the talk at the bridge (line 13): two men walk
                    // up under the native picture's bottom bar, and as the scene ends the
                    // game puts both back where they started. The first had just stopped:
                    // the mean of his last steps said 2/16 px a frame, and his part inside
                    // the native picture was not drawn, so he sank for 160 frames without
                    // a head. The second still walked, up into the picture, and vanished.
                    // Now: at the pace of the last second, drawn whole (the game draws
                    // him elsewhere), and one that walked into the picture turns back the
                    // way it was put. MOTHER3_WS_PUT_AWAY_WALK=0: old.
                    static const bool put_walk = env_on("MOTHER3_WS_PUT_AWAY_WALK");
                    const int put_pace = put_walk ? std::max(natural16(), std::min(pace_[std::size_t(id)].peak16, int(kGuardWalkStep16)))
                                                  : natural16();
                    bool put_away = false;
                    int pux = 0, puy = 0;
                    // (round 39, slot 1; the user) Room 700, the mole game: the game parks the
                    // three followers at 9,9 under the dialogue box; Kumatora's put-away
                    // walk crossed the stage for ~200 frames. Party members there are
                    // left to the game like the other two. MOTHER3_WS_PARTY_PARK_700=0: off.
                    static const bool park700 = [] { const char* e = std::getenv("MOTHER3_WS_PARTY_PARK_700"); return !(e && *e == '0'); }();
                    if ((!walking || (put_walk && !clear && !n.seen)) && n.listed && n.raw_shown && (n.known ? dist > 12 : put_far) &&
                        !(park700 && room == 700 && id < 5)) {
                        const int ddx = (n.known ? n.fx16 : n.x16) - p.fx16, ddy = (n.known ? n.fy16 : n.y16) - p.fy16;
                        if (std::abs(ddx) >= std::abs(ddy)) pux = ddx > 0 ? 1 : -1; else puy = ddy > 0 ? 1 : -1;
                        put_away = way_out_clear(pux, puy);
                        // A walk out the guard would not finish (slower than ~1/3 px
                        // per frame over its 1200 frames) is not started (round 18,
                        // room 700: Kumatora's copy stood inside Lucas and slid at
                        // 1/8 px per frame for 260 frames): left to the game, like
                        // the other party members gathering on the leader.
                        if (put_away) {
                            int b[4] = {pr[0], pr[1], pr[2], pr[3]};
                            int len = 0;
                            for (; len < 512 && !out_of_output(b); ++len) { b[0] += pux; b[2] += pux; b[1] += puy; b[3] += puy; }
                            if (len * 16 > put_pace * kGuardMaxAge) {
                                std::fprintf(stderr, "[mother3:obj] guard obj%d put away: its walk out (%d px at %d/16) outlasts the "
                                             "guard: left to the game frame=%u\n", id, len, put_pace, unsigned(frame_counter));
                                put_away = false;
                            }
                        }
                    }
                    if (walking && !clear && !put_away)
                        std::fprintf(stderr, "[mother3:obj] guard obj%d vanish at %d,%d walking into the native picture: left to "
                                     "the game frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, unsigned(frame_counter));
                    const VanishWalkOut* vwo = nullptr;
                    {
                        static const bool draco_on = [] { const char* e = std::getenv("MOTHER3_WS_DRACO"); return !(e && *e == '0'); }();
                        bool draco = false;
                        for (int j = 5; j < 25 && draco_on && !draco; ++j)
                            draco = m.u16(kObjects + kObjectStride * std::uint32_t(j) + 0x88) == 0x20D;
                        if (!walking) vwo = vanish_walk_out(room, spr, p.fx16 >> 4, p.fy16 >> 4, draco);
                        // (a prop seen through the BG's holes is natively hidden:
                        // its way out is checked from the margins only)
                        if (vwo && !vwo->seen_ok && !way_out_clear(vwo->ux, vwo->uy)) vwo = nullptr;
                    }
                    if (vwo) {
                        g = Guard{};
                        g.kind = Guard::kExit;
                        g.qx16 = p.fx16; g.qy16 = p.fy16;
                        g.ex16 = vwo->ux * vwo->v16; g.ey16 = vwo->uy * vwo->v16;
                        // (a prop behind a BG too, with its kFrontEdges outline: cut
                        // at the native seam the grass showed in its place)
                        g.native_exit = true;
                        g.keep_anim = vwo->keep_anim;
                        g.accel16 = vwo->accel16;
                        g.v_now16 = 0;
                        std::fprintf(stderr, "[mother3:obj] guard obj%d vanish at %d,%d standing (kVanishWalkOuts): walks out, "
                                     "step %d,%d frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, g.ex16, g.ey16,
                                     unsigned(frame_counter));
                    } else if (put_away) {
                        g = Guard{};
                        g.kind = Guard::kExit;
                        g.qx16 = p.fx16; g.qy16 = p.fy16;
                        g.ex16 = pux * put_pace; g.ey16 = puy * put_pace;   // its own pace (round 16c)
                        g.native_exit = put_walk && !n.seen;
                        std::fprintf(stderr, "[mother3:obj] guard obj%d vanish at %d,%d %s, put away to %d,%d: walks out, "
                                     "step %d,%d%s frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, walking ? "walking" : "standing",
                                     (n.known ? n.fx16 : n.x16) >> 4, (n.known ? n.fy16 : n.y16) >> 4, g.ex16, g.ey16,
                                     g.native_exit ? " (native too)" : "", unsigned(frame_counter));
                    } else if (walking && clear && tracks_[std::size_t(id)].mode != Track::kExit) {
                        // (an actor whose continuity exit copy already runs on,
                        // and dashes off, is left to it: round 17 triage, room 17's
                        // Boney walked out here at 0.5 px per frame against the
                        // camera's 2, drifting backwards into the picture)
                        g = Guard{};
                        g.kind = Guard::kExit;
                        g.qx16 = p.fx16; g.qy16 = p.fy16;
                        // On in its last direction at its own pace (round 16c:
                        // before, at least 1 px per frame, twice a 0.5 px walk);
                        // a runner at its run (round 17: its top pace of the last
                        // second, not a slower step read after it stopped).
                        const auto& pc2 = pace_[std::size_t(id)];
                        const int own_top = std::max(pc2.last16, pc2.peak16);
                        const int k16 = own_top ? std::min(own_top, lsp) : lsp;
                        g.ex16 = p.lvx16 * k16 / lsp; g.ey16 = p.lvy16 * k16 / lsp;
                        // (round 25, slot 2; the user) the game
                        // no longer draws it: its copy is drawn in the native rows too,
                        // so a camera panning over it (the player walking toward it)
                        // does not cut it at the native edge column by column.
                        // MOTHER3_WS_EXIT_NATIVE=0: off.
                        static const bool exit_native = [] { const char* e = std::getenv("MOTHER3_WS_EXIT_NATIVE"); return !(e && *e == '0'); }();
                        g.native_exit = exit_native && !n.raw_shown;
                        std::fprintf(stderr, "[mother3:obj] guard obj%d vanish at %d,%d walking: walks out, step %d,%d%s frame=%u\n",
                                     id, p.fx16 >> 4, p.fy16 >> 4, g.ex16, g.ey16, g.native_exit ? " (native too)" : "",
                                     unsigned(frame_counter));
                    } else if (st.on || walking) {
                        // (already kept / logged above)
                    } else if (const char* no = stay_no()) {
                        std::fprintf(stderr, "[mother3:obj] guard obj%d vanish at %d,%d standing (still %d): left to the game "
                                     "(%s) frame=%u\n", id, p.fx16 >> 4, p.fy16 >> 4, std::min(p.still, 9999), no,
                                     unsigned(frame_counter));
                    } else {
                        // A standing actor the game removed while only the
                        // margins showed it: kept where it stood until the
                        // camera moves away (the user, round 16b).
                        stay_start();
                    }
                }
                if (g.kind != Guard::kNone) {
                    g.room = static_cast<std::uint16_t>(room);
                    g.sprite = static_cast<std::uint16_t>(spr);
                    if (g.kind == Guard::kEnter || g.kind == Guard::kHold) { g.bx0 = n.bx0; g.by0 = n.by0; g.bx1 = n.bx1; g.by1 = n.by1; }
                    else { g.bx0 = p.bx0; g.by0 = p.by0; g.bx1 = p.bx1; g.by1 = p.by1; }
                    g.anim = static_cast<std::uint8_t>(actor ? m.u8(actor->o + 0x8B) : 0);
                    // (round 25) a keep_anim exit keeps the animation it was
                    // drawn with, also when the actor is not listed this frame
                    if (g.kind == Guard::kExit && g.keep_anim) {
                        const auto& L = looks_[std::size_t(id)];
                        g.anim = static_cast<std::uint8_t>(actor ? m.u8(actor->o + 0x8B)
                                                         : L.ok && L.sprite == spr ? L.anim : 0);
                    }
                    // (round 25; the user) an exit
                    // copy goes on from the animation phase the output showed,
                    // not from its first frame: in its kept pose (push poses),
                    // or in the walk the actor walked a frame or two before
                    // (the game stood it for one frame before hiding it).
                    // MOTHER3_WS_EXIT_PHASE=0: from the first frame as before.
                    static const bool exit_phase = [] { const char* e = std::getenv("MOTHER3_WS_EXIT_PHASE"); return !(e && *e == '0'); }();
                    if (exit_phase && g.kind == Guard::kExit) {
                        const auto& L = looks_[std::size_t(id)];
                        const auto& lw = last_walk_[std::size_t(id)];
                        const std::uint32_t since = std::uint32_t(frame_counter) - lw.frame;
                        if (!g.keep_anim && lw.ok && since >= 1 && since <= 2) {
                            g.anim = lw.anim;
                            g.counter = static_cast<std::uint16_t>(lw.counter + since - 1u);   // next-to-draw + frames since
                        } else if (L.ok && L.sprite == spr && L.anim == g.anim) {
                            g.counter = static_cast<std::uint16_t>(L.counter + 1u);
                        }
                    }
                }
            }
            // ---- step
            if (g.kind != Guard::kNone) {
                ++g.age;
                const char* why = nullptr;
                if (n.seen) why = "natively seen";
                // (round 25) a native exit copy still in the output walks on: the
                // player walking along with it keeps it there longer than its
                // walk out would take (released at age, it popped out)
                else if (g.age > kGuardMaxAge && g.kind != Guard::kHold && g.kind != Guard::kTravel &&
                         !(g.kind == Guard::kExit && g.native_exit && g.vis && g.age <= 4 * kGuardMaxAge))
                    why = "age";
                else if (g.kind == Guard::kExit && n.vis && !g.hold_after) { g.kind = Guard::kJump; g.have_t = false; }
                int mx = 0, my = 0, v = 16;
                // Held out of view with its first move in the script (no put
                // first): a planned entrance from beyond the edge behind that
                // move, at its own speed, setting off in time (round 16c; room
                // 37's 0x28D walked in from the edge at up to 5.8 px per frame
                // once it moved).
                if (!why && g.kind == Guard::kHold && travel_on && plans_fresh && pl.move && !pl.put && pl.move_opens <= 1 &&
                    pl.v16 > 0 && n.listed && n.known && !n.seen) {
                    // (the spot it is held on: the RAM spot for a hold from a jump; the
                    // same as n.fx16 for every other hold, set from it while it stands)
                    const int dx16 = g.have_t ? g.tx16 : n.fx16, dy16 = g.have_t ? g.ty16 : n.fy16;
                    const int prio = body[std::size_t(id)].prio;
                    int sa = 0;
                    for (int k = 1; k <= kHorizon && !sa; ++k) {
                        int r2[4];
                        sbox(dx16 + pl.ux * k * pl.v16, dy16 + pl.uy * k * pl.v16, n.bx0, n.by0, n.bx1, n.by1, r2);
                        if (box_seen(r2[0], r2[1], r2[2], r2[3], prio)) sa = k;
                    }
                    int k = 0;
                    for (; k < 512; ++k) {
                        int r2[4];
                        sbox(dx16 - pl.ux * k * 16, dy16 - pl.uy * k * 16, n.bx0, n.by0, n.bx1, n.by1, r2);
                        if (out_of_output(r2)) break;
                    }
                    // Only if its own pace (+12.5%) can bring it from beyond the
                    // edge to its spot by its first step (round 17 triage, room
                    // 37: a 122 px walk-in needing 244 frames set off ~100 frames
                    // before the step and jumped 66 px onto the actor).
                    bool reach = false;
                    if (sa && k < 512) {
                        const int cap = fast16(pl.v16);
                        const int need0 = ((pl.move_open ? k : k + 2) * 16 + cap - 1) / std::max(1, cap);
                        const int avail = pl.move_open ? pl.move_after : pl.wait_move;
                        reach = need0 <= avail + 24;
                        if (!reach) {
                            static std::array<unsigned, 25> told{};
                            if (unsigned(frame_counter) - told[std::size_t(id)] > 120)
                                std::fprintf(stderr, "[mother3:obj] guard obj%d held: its walk-in (%d px, %d frames) cannot reach "
                                             "its spot by its first step (%d%s): stays held frame=%u\n", id, k + 2, need0, avail,
                                             pl.move_open ? "+" : "", unsigned(frame_counter));
                            told[std::size_t(id)] = unsigned(frame_counter);
                        }
                    }
                    if (reach) {
                        g.kind = Guard::kTravel;
                        g.hidden = true; g.departed = false; g.put_done = true; g.put_age = 0; g.prio = -1;
                        g.dest16x = dx16; g.dest16y = dy16; g.hold16x = dx16; g.hold16y = dy16;
                        g.v16 = pl.v16; g.ux = pl.ux; g.uy = pl.uy; g.seen_after = sa; g.hide_k = k;
                        g.qx16 = dx16 - pl.ux * (k + 2) * 16; g.qy16 = dy16 - pl.uy * (k + 2) * 16;
                        g.r = pl.wait_move + sa; g.open = pl.move_open; g.open_now = pl.move_open_now;
                        g.r_after = pl.move_after + sa;
                        g.bx0 = n.bx0; g.by0 = n.by0; g.bx1 = n.bx1; g.by1 = n.by1;
                        // (round 18) held on a camera cut (the whole picture is new) and
                        // its walk from beyond the edge would arrive after its first
                        // step even at +12.5%: it starts on its walk line as near the
                        // edge as that pace still brings it onto its spot exactly then
                        // (room 349's Duster: 74 px, 131 frames for 114; he arrived 17
                        // frames late and hopped 10 px)
                        if (cut_age_ <= 2 && !pl.move_open) {
                            const int cap = fast16(pl.v16);
                            const int W = std::max(1, pl.wait_move);
                            const int s16 = std::max(16, cap * W);
                            if ((k + 2) * 16 > s16) {
                                g.qx16 = dx16 - pl.ux * s16; g.qy16 = dy16 - pl.uy * s16;
                                g.hide_k = s16 >> 4;
                                g.seen_after = 0; g.r = W; g.r_after = pl.move_after;
                                g.departed = true;
                            }
                        }
                        std::fprintf(stderr, "[mother3:obj] guard obj%d held, its walk is in the script: travel in from %d,%d "
                                     "at %d/16 px per frame, due in %d%s frames frame=%u\n", id, g.qx16 >> 4, g.qy16 >> 4,
                                     g.v16, g.r, g.open ? "+" : "", unsigned(frame_counter));
                    }
                }
                if (!why && g.kind == Guard::kHold) {
                    // Out of view where it stands; it walks in from beyond the
                    // edge (behind its first step) once it moves.
                    if (!n.listed || !n.known) why = "not drawn";
                    else if (!script && !was_script) {
                        // The scene is over: one more learning window. It walks
                        // off (a wandering NPC back to life, room 465's boy) ->
                        // walked in from the edge behind its step; it stands
                        // (room 9's zombie) -> shown as it is.
                        int r[4], dx = 0, dy = 0;
                        std::uint8_t axis = 0;
                        sbox(n.fx16, n.fy16, n.bx0, n.by0, n.bx1, n.by1, r);
                        if (edge_way(r, body[std::size_t(id)].prio, &dx, &dy, &axis)) {
                            g.kind = Guard::kEnter;
                            g.qx16 = n.fx16 + dx * 16; g.qy16 = n.fy16 + dy * 16;
                            g.axis = axis;
                            g.pend = kGuardLearn; g.after = true; g.from = false;
                            g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                            std::fprintf(stderr, "[mother3:obj] guard obj%d held, the scene is over: learns whether it walks "
                                         "frame=%u\n", id, unsigned(frame_counter));
                        } else {
                            why = "the scene is over";
                        }
                    } else if (std::max(std::abs(n.fx16 - g.tx16), std::abs(n.fy16 - g.ty16)) > kGuardWalkStep16) {
                        // Put somewhere else (not a step): still held, there.
                        std::fprintf(stderr, "[mother3:obj] guard obj%d held: put at %d,%d frame=%u\n", id, n.fx16 >> 4,
                                     n.fy16 >> 4, unsigned(frame_counter));
                        g.tx16 = n.fx16; g.ty16 = n.fy16;
                        g.bx0 = n.bx0; g.by0 = n.by0; g.bx1 = n.bx1; g.by1 = n.by1;
                    } else if (n.fx16 != g.tx16 || n.fy16 != g.ty16) {
                        const int tvx = n.fx16 - g.tx16, tvy = n.fy16 - g.ty16;
                        const int pref = std::abs(tvx) >= std::abs(tvy) ? (tvx > 0 ? 0 : 1) : (tvy > 0 ? 2 : 3);
                        int r[4], dx = 0, dy = 0;
                        std::uint8_t axis = 0;
                        sbox(n.fx16, n.fy16, n.bx0, n.by0, n.bx1, n.by1, r);
                        if (!n.vis) {
                            why = "moved out of view";
                        } else if (edge_way(r, body[std::size_t(id)].prio, &dx, &dy, &axis, pref)) {
                            // As a pop-in that walks (round 17 triage, room 37): a
                            // copy from beyond the edge at its own pace that would
                            // not meet the actor before the native picture shows it
                            // is not drawn (it trailed and jumped 66 px): the actor
                            // is shown where it is.
                            bool meets = true;
                            if (travel_on) {
                                const int own = std::max(natural16(), std::max(std::abs(tvx), std::abs(tvy)));
                                const int c = fast16(own);
                                int qx = n.fx16 + dx * 16, qy = n.fy16 + dy * 16;
                                meets = false;
                                bool seen_first = false;
                                for (int k = 1; k <= kHorizon && !meets && !seen_first; ++k) {
                                    const int ax = n.fx16 + tvx * k, ay = n.fy16 + tvy * k;
                                    qx += std::clamp(ax - qx, -c, c);
                                    qy += std::clamp(ay - qy, -c, c);
                                    if (std::abs(ax - qx) <= 16 && std::abs(ay - qy) <= 16) { meets = true; break; }
                                    const int ox = (k * (tvx - cam_vx16)) >> 4, oy = (k * (tvy - cam_vy16)) >> 4;
                                    if (box_seen(r[0] + ox, r[1] + oy, r[2] + ox, r[3] + oy, body[std::size_t(id)].prio))
                                        seen_first = true;
                                }
                                static const bool far_behind = env_on("MOTHER3_WS_FAR_BEHIND");
                                if (!seen_first && !(far_behind && std::max(std::abs(dx), std::abs(dy)) > kFarBehind)) meets = true;
                            }
                            if (!meets) {
                                std::fprintf(stderr, "[mother3:obj] guard obj%d walks off its spot: a copy at its own pace would not "
                                             "meet it before the native picture shows it: shown where it is frame=%u\n", id,
                                             unsigned(frame_counter));
                                why = "walks, too far behind";
                            } else {
                            g.kind = Guard::kEnter;
                            g.qx16 = n.fx16 + dx * 16; g.qy16 = n.fy16 + dy * 16;
                            g.axis = axis; g.pend = 0;
                            g.bx0 = n.bx0; g.by0 = n.by0; g.bx1 = n.bx1; g.by1 = n.by1;
                            g.tx16 = n.fx16; g.ty16 = n.fy16;
                            std::fprintf(stderr, "[mother3:obj] guard obj%d walks off its spot: walks in from %d,%d frame=%u\n",
                                         id, g.qx16 >> 4, g.qy16 >> 4, unsigned(frame_counter));
                            }
                        } else {
                            why = "no way in";
                        }
                    }
                } else if (!why && g.kind == Guard::kTravel) {
                    // Countdowns: refreshed from a fresh plan, else run down.
                    // (a held actor that has stepped: its next move must not push
                    // the deadline away, room 194: r 38 -> 335 after the step)
                    const bool stepped_now = g.stepped ||
                        (g.put_done && std::max(std::abs(n.rx16 - g.dest16x), std::abs(n.ry16 - g.dest16y)) > 8);
                    const int r_prev = g.r;
                    if (plans_fresh && pl.move && !(stepped_now && !g.had_put && !g.fresh)) {
                        g.r = pl.wait_move + (g.hidden ? g.seen_after : 0);
                        g.clean = pl.move_clean;
                        g.nowait = pl.move_nowait;
                        g.open = pl.move_open;
                        g.open_now = pl.move_open_now;
                        g.r_after = pl.move_after + (g.hidden ? g.seen_after : 0);
                    } else if (plans_fresh && pl.put && !g.put_done) {
                        g.r = pl.wait_put;
                    } else if (g.r > 0) {
                        --g.r;
                    }
                    // (round 21, kNativeWalkIn) the scan reads cmd 0x3A's running
                    // slide as no wait (r 11 -> 1 the frame the box starts): the
                    // deadline never runs down faster than a frame per frame.
                    if (g.native_walk && g.departed && r_prev > 0 && !repeat) g.r = std::max(g.r, r_prev - 1);
                    if (g.age > 4 * kGuardMaxAge) why = "travel too long";
                    // Its spot came into the native picture (the camera moved)
                    // before the game shows the actor, its copy still out of
                    // view: the game shows it there itself (round 17 triage,
                    // room 207: a caribou's copy walked in 120 frames early and
                    // vanished into the picture).
                    if (!why && g.hidden && !g.vis && !n.raw_shown && !g.native_walk) {   // (its spot is seen on purpose)
                        int rd[4];
                        sbox(g.dest16x, g.dest16y, g.bx0, g.by0, g.bx1, g.by1, rd);
                        if (box_seen(rd[0], rd[1], rd[2], rd[3], actor ? body[std::size_t(id)].prio : 2)) why = "its spot is natively seen";
                    }
                    // (an entrance's actor is not drawn until it is shown)
                    if (!n.listed && g.put_done && n.raw_shown) why = "not drawn";
                    const int rx = n.rx16, ry = n.ry16;
                    if (!g.put_done && std::max(std::abs(rx - g.dest16x), std::abs(ry - g.dest16y)) <= 32) g.put_done = true;
                    else if (g.put_done && g.put_age < 255) ++g.put_age;
                    if (g.put_done && !g.stepped && std::max(std::abs(rx - g.dest16x), std::abs(ry - g.dest16y)) > 8) g.stepped = true;
                    // Where to: the put spot (beside it while yielding); once the
                    // actor stands there, the actor itself (it may walk on).
                    int tx = g.put_done ? rx : g.dest16x, ty = g.put_done ? ry : g.dest16y;
                    int extra = 0;
                    if (g.prio >= 0) {
                        const auto& o2 = now[std::size_t(g.prio)];
                        const int off = std::max(std::abs(o2.rx16 - g.prio16x), std::abs(o2.ry16 - g.prio16y));
                        if (!g.prio_put && off <= 32) g.prio_put = true;
                        if (g.prio_put && off > 32) {
                            g.prio = -1;   // it walked off its spot: on to ours
                            std::fprintf(stderr, "[mother3:obj] guard obj%d travel: the earlier walker left, steps on frame=%u\n",
                                         id, unsigned(frame_counter));
                        } else {
                            tx = g.hold16x; ty = g.hold16y;
                            extra = (std::max(std::abs(g.hold16x - g.dest16x), std::abs(g.hold16y - g.dest16y)) + g.v16 - 1) /
                                    std::max(1, g.v16);
                        }
                    }
                    // (round 51) the way round (MOTHER3_WS_WAY_ROUND): out over one
                    // edge, then from beyond the one behind the put spot
                    if (g.via) {
                        int rv[4];
                        sbox(g.qx16, g.qy16, g.bx0, g.by0, g.bx1, g.by1, rv);
                        if (g.via == 1 && out_of_output(rv)) { g.via = 2; g.departed = false; }
                        if (g.via == 2 && g.departed) g.via = 0;   // on its way in: a travel like any other
                        if (g.via == 1) {
                            tx = g.qx16 + g.via_x * 1024; ty = g.qy16 + g.via_y * 1024;
                        } else if (g.via == 2) {
                            for (int s = 1; s < 256; ++s) {
                                g.qx16 = tx + g.in_x * s * 16; g.qy16 = ty + g.in_y * s * 16;
                                sbox(g.qx16, g.qy16, g.bx0, g.by0, g.bx1, g.by1, rv);
                                if (out_of_output(rv)) break;
                            }
                        }
                    }
                    // An entrance behind the player's input (open wait): the copy
                    // waits on its line where, once that input is in, its own
                    // pace brings it to the meeting point exactly in time: out
                    // of the output if that is far enough back, else at most
                    // kPeek px into it, just behind the edge (room 210: msg 35,
                    // then Flint's put 65 frames later; with his tall sprite a
                    // fully hidden start was 10 px short at his pace, so his hat
                    // shows above the moved letterbox bar while the text is up).
                    // (round 32, slot 1; the user) Room 79: the
                    // ape's entrance copy waited 5 px back from its put spot,
                    // under the top bar; the camera then panned down, the
                    // waiting point came into view, and at its set-off the copy
                    // stood there whole. A waiting entrance copy the output
                    // shows moves back along its line until it is out of view
                    // again (its set-off then comes earlier by the same way).
                    // MOTHER3_WS_REPARK=0: off.
                    {
                        static const bool repark = [] { const char* e = std::getenv("MOTHER3_WS_REPARK"); return !(e && *e == '0'); }();
                        if (repark && g.hidden && !g.departed && (g.ux || g.uy)) {
                            int moved = 0;
                            for (; moved < 256; ++moved) {
                                int r4[4];
                                sbox(g.qx16, g.qy16, g.bx0, g.by0, g.bx1, g.by1, r4);
                                if (out_of_output(r4)) break;
                                g.qx16 -= g.ux * 16; g.qy16 -= g.uy * 16;
                                ++g.hide_k;
                            }
                            if (moved && debug)
                                std::fprintf(stderr, "[mother3:obj] guard obj%d waiting copy back %d px out of view frame=%u\n", id, moved,
                                             unsigned(frame_counter));
                        }
                    }
                    bool staging = false;
                    bool staged_hidden = false;   // (round 33) staged on its hide point: still waiting, not set off
                    if (g.hidden && g.open && g.open_now && !(g.put_done && n.raw_shown)) {
                        static const int kPeek = [] { const char* e = std::getenv("MOTHER3_WS_PEEK_PX"); return e && *e ? std::atoi(e) : 16; }();
                        const int s_meet16 = g.v16 * g.seen_after;   // past the put spot along the line
                        int s16 = s_meet16 - g.v16 * g.r_after;
                        // (round 18) a never-shown actor's hide point taken again with
                        // the camera as now (room 207: the camera panned 14 px after the
                        // travel started and the waiting point showed 5 px of a Pigmask
                        // at the left output edge for 30 frames); only further back
                        int hide_now = g.hide_k;
                        if (g.fresh)
                            for (int kk = g.hide_k; kk < g.hide_k + 64; ++kk) {
                                int r3[4];
                                sbox(g.dest16x - g.ux * kk * 16, g.dest16y - g.uy * kk * 16, g.bx0, g.by0, g.bx1, g.by1, r3);
                                if (out_of_output(r3)) { hide_now = kk; break; }
                            }
                        // (round 20, slot 8; the user) rather than wait up to kPeek px into the
                        // output for the whole text (Fassad stood half under the top
                        // bar), it waits hidden and walks in up to 1.5x its pace,
                        // meeting its actor where the native picture first shows it.
                        // MOTHER3_WS_HURRY=0: old.
                        static const bool hurry_on = [] { const char* e = std::getenv("MOTHER3_WS_HURRY"); return !(e && *e == '0'); }();
                        // (listed entrances only: round 19's approved scenes, Boney in
                        // room 17's rain, keep their timing)
                        if (hurry_on && g.listed && s16 > -hide_now * 16) {
                            const int cap2 = std::max(g.v16 + 1, g.v16 * 7 / 4);
                            const int s16h = s_meet16 - cap2 * g.r_after;
                            if (s16h <= -hide_now * 16) {
                                s16 = -hide_now * 16;
                                if (!g.hurry && debug)
                                    std::fprintf(stderr, "[mother3:obj] guard obj%d waits hidden, will hurry (pace %d -> up to %d) frame=%u\n",
                                                 id, g.v16, cap2, unsigned(frame_counter));
                                g.hurry = true;
                            } else {
                                g.hurry = false;
                            }
                        }
                        s16 = std::clamp(s16, -hide_now * 16, g.listed || g.on_spot ? 0 : (-g.hide_k + kPeek) * 16);
                        if (g.fresh && !g.departed && hide_now > g.hide_k && s16 == -hide_now * 16) {
                            g.qx16 = g.dest16x + g.ux * s16; g.qy16 = g.dest16y + g.uy * s16;
                        }
                        // (round 51) A copy already past that point does not go back to
                        // it: room 364, the Pigmasks at the skeletons, had walked in
                        // when the script came to a wait; the copies turned round,
                        // walked back to the edge and jumped 34-60 px onto their actors
                        // as the game showed them. It goes on to its spot and stands
                        // there. MOTHER3_WS_NO_BACK=0: old.
                        static const bool no_back = env_on("MOTHER3_WS_NO_BACK");
                        const int past16 = (g.qx16 - g.dest16x) * g.ux + (g.qy16 - g.dest16y) * g.uy - s16;
                        if (!(no_back && g.departed && g.vis && (g.ux || g.uy) && past16 > 8 * 16)) {
                            tx = g.dest16x + g.ux * s16; ty = g.dest16y + g.uy * s16;
                            staging = true;
                            staged_hidden = s16 <= -hide_now * 16;
                        }
                    }
                    const int dist = std::max(std::abs(tx - g.qx16), std::abs(ty - g.qy16));
                    const int need = (dist + g.v16 - 1) / std::max(1, g.v16) + extra;
                    // (round 33, slot 7) staged on its hide point (out of the
                    // output): it only takes its waiting place, it has not set off.
                    // Counted as set off, room 349's trash can walked on to its
                    // spot the moment the text closed, 500 frames early.
                    // MOTHER3_WS_STAGE_HIDDEN=0: old.
                    static const bool stage_hidden_on = env_on("MOTHER3_WS_STAGE_HIDDEN");
                    if (!why && !g.departed && staging && stage_hidden_on && staged_hidden) {
                        g.qx16 = tx; g.qy16 = ty;   // out of view: placed there
                    } else if (!why && !g.departed && staging) {
                        g.departed = true;   // to its waiting point at its pace
                    }
                    // Yielding to an earlier walker: never into its body (room
                    // 210, y528: Kumatora and Wess set off 20 px apart on parallel
                    // diagonals, he slightly faster: he walked into her back for
                    // 60 frames). It sets off once 8 px clear of it, and stops
                    // rather than step into it.
                    auto prio_gap = [&](int qx16, int qy16) {
                        if (g.prio < 0) return 1 << 20;
                        // Where the output shows it: its own travel copy, else the actor.
                        const auto& g2 = guards_[std::size_t(g.prio)];
                        const auto& o2 = now[std::size_t(g.prio)];
                        int fx = 0, fy = 0, b0x = 0, b0y = 0, b1x = 0, b1y = 0;
                        if (g2.kind == Guard::kTravel) {
                            fx = g2.qx16; fy = g2.qy16; b0x = g2.bx0; b0y = g2.by0; b1x = g2.bx1; b1y = g2.by1;
                        } else if (o2.listed && o2.known) {
                            fx = o2.fx16; fy = o2.fy16; b0x = o2.bx0; b0y = o2.by0; b1x = o2.bx1; b1y = o2.by1;
                        } else {
                            return 1 << 20;
                        }
                        const int ax0 = (qx16 >> 4) + g.bx0, ay0 = (qy16 >> 4) + g.by0, ax1 = (qx16 >> 4) + g.bx1,
                                  ay1 = (qy16 >> 4) + g.by1;
                        const int bx0 = (fx >> 4) + b0x, by0 = (fy >> 4) + b0y, bx1 = (fx >> 4) + b1x, by1 = (fy >> 4) + b1y;
                        return std::max(std::max(bx0 - ax1, ax0 - bx1), std::max(by0 - ay1, ay0 - by1));
                    };
                    const bool crowded = g.prio >= 0 && prio_gap(g.qx16, g.qy16) < 8;
                    // A hidden entrance's g.r runs to the frame the native picture
                    // shows the actor (its first step + seen_after); its copy
                    // walks to the put spot the actor sets off from, so it must be
                    // there by that first step (round 17: slot 2's Thomas set off
                    // on g.r, reached the spot 13 frames after he left it and
                    // jumped 10 px when the native picture showed him).
                    // (an actor never shown before that stands on its put spot
                    // before its first step, natively under the box: its copy
                    // keeps that first step as its deadline, round 17 slot 4's
                    // plaid villager stands 17 frames after his put)
                    // (a put entrance only: an appearance where it stands keeps
                    // g.r; slot 3's golem set off 33 frames early with it and
                    // walked into the Pigmask)
                    // (and an actor held on its own spot whose walk is in the
                    // script, until its first step: round 17 triage, room 194's
                    // Boney waited for g.r, never set off, stayed hidden 30
                    // frames while the game showed his head, then popped in)
                    const bool held_entry = g.hidden && !g.had_put && !g.fresh && g.put_done && !g.stepped;
                    // (round 18: also a never-shown actor appearing where it stands
                    // whose move has no move wait or CALLF before it: room 654's
                    // Pigmask on the story path, 7 px short at the hand-over; the
                    // golem behind it, planned past such a wait, keeps g.r)
                    // (round 19: on, with the play_anim waits counted in the plans;
                    // MOTHER3_WS_CLEAN_DUE=0 turns it off)
                    static const bool clean_due = [] { const char* e = std::getenv("MOTHER3_WS_CLEAN_DUE"); return !(e && *e == '0'); }();
                    // (round 19) and whatever lies before its move: the plans now count
                    // play_anim waits (room 654's Pigmask: a move wait of the party
                    // before its show left it unclean until 35 frames before, too late
                    // to set off for its show; MOTHER3_WS_CLEAN_ANY=0 turns it off)
                    static const bool clean_any = [] { const char* e = std::getenv("MOTHER3_WS_CLEAN_ANY"); return !(e && *e == '0'); }();
                    // (round 25, slot 7) a kHideUntilWalk early entrance whose
                    // first step is not behind an open wait (room 209's twins): its
                    // copy sets off at its own pace to be on the spot by that step
                    // (due = the step), waits there for it (not "met" before the
                    // step: released standing, hide_walk would hide it again),
                    // instead of leaving at the step and catching up at ~1.9x.
                    const bool hide_hold = g.hide_early && !g.open && !g.stepped;
                    const int due = g.hidden && (!g.put_done || (g.fresh && (g.had_put || (clean_due && (g.clean || (clean_any && g.nowait)))) && !g.stepped) || held_entry || hide_hold)
                                        ? g.r - g.seen_after : g.r;
                    // Back from its staging point (the text is closed) and out of
                    // view: it waits there until its pace brings it onto the spot
                    // by the first step (round 17: slot 6's log carrier walked out
                    // at once, arrived 12 frames early and stood under the bar).
                    // Only a walker faster than 1 px per frame (2 px: 12 frames
                    // early is a stop of 24 px of walk); room 210's Boney (0.5 px,
                    // approved by the user as he comes out behind Flint) is kept.
                    // (also an actor never shown before, planned from lower
                    // bounds: round 17, slot 4's villagers arrived ~20 frames
                    // early, stood, then walked on: "uma paradinha esquisita")
                    // (round 19, the user on room 210's Boney: slow walkers too; MOTHER3_WS_EARLY_SLOW=0 keeps the old rule)
                    static const bool early_slow = [] { const char* e = std::getenv("MOTHER3_WS_EARLY_SLOW"); return !(e && *e == '0'); }();
                    const bool early = g.hidden && g.departed && !g.put_done && !staging && !g.vis && g.prio < 0 &&
                                       (g.v16 > 16 || g.fresh || early_slow) && need < due;
                    // Another hidden entrance that set off from (about) the same
                    // spot beyond the edge is still within 24 px of it: wait (round
                    // 17, room 654 on the story path: the Pigmask's and the golem's
                    // copies both start at 466,143, 7 frames apart, and walked in
                    // inside each other).
                    bool queued = false;
                    if (g.hidden && !g.departed)
                        for (int j = 0; j < 25 && !queued; ++j) {
                            if (j == id) continue;
                            const auto& g2 = guards_[std::size_t(j)];
                            if (g2.kind != Guard::kTravel || !g2.hidden || !g2.departed) continue;
                            // on the same line (slot 4's villagers walk up side by
                            // side, 16 px apart across their walk: not queued)
                            const int ddx = std::abs(g2.qx16 - g.qx16), ddy = std::abs(g2.qy16 - g.qy16);
                            const int along = g.ux ? ddx : ddy, across = g.ux ? ddy : ddx;
                            queued = along < 24 * 16 && across < 8 * 16;
                        }
                    // ... nor before another one waiting on the same spot whose actor
                    // the game shows first (round 19, room 654 on the story path:
                    // the slower golem, due later, set off first and the Pigmask's
                    // copy waited behind it, 42 px short at the hand-over)
                    if (g.hidden && !g.departed && !queued)
                        for (int j = 0; j < 25 && !queued; ++j) {
                            if (j == id) continue;
                            const auto& g2 = guards_[std::size_t(j)];
                            if (g2.kind != Guard::kTravel || !g2.hidden || g2.departed) continue;
                            const int ddx = std::abs(g2.qx16 - g.qx16), ddy = std::abs(g2.qy16 - g.qy16);
                            const int along = g.ux ? ddx : ddy, across = g.ux ? ddy : ddx;
                            if (along >= 24 * 16 || across >= 8 * 16) continue;
                            const int show1 = g.r - g.seen_after, show2 = g2.r - g2.seen_after;
                            queued = show2 < show1 || (show2 == show1 && j < id);
                        }
                    if (!why && !g.departed && g.hide_walk && g.stepped) {
                        // (round 20, slot 9) its actor walks already: off at once
                        // (its next wait read past the walk: two Pigmasks' copies
                        // stayed beyond the edge and jumped 39 px)
                        g.departed = true;
                        std::fprintf(stderr, "[mother3:obj] guard obj%d travel sets off behind its walking actor: %d px frame=%u\n", id,
                                     dist >> 4, unsigned(frame_counter));
                    } else if (!why && !g.departed && (crowded || queued)) {
                        // waits where it is (past its own set-off point: noted)
                        if (queued && need >= due) g.was_queued = true;
                    } else if (!why && !g.departed &&
                        // (round 25, slot 7: the plan reads an early hide entry's
                        // first step 4 frames early; it set off 4 frames early and
                        // stood that long on its spot)
                        ((need >= due + (hide_hold ? 4 : 0) && (!g.hidden || !g.open)) ||
                         (g.put_done && (!g.hidden || need >= g.r)))) {
                        g.departed = true;
                        std::fprintf(stderr, "[mother3:obj] guard obj%d travel sets off: %d px, %d frames needed, due in %d%s "
                                     "frame=%u\n", id, dist >> 4, need, g.r, g.open ? "+" : "", unsigned(frame_counter));
                        // (round 33, slot 7; the user: the copies at their own speed) set off in the room's fade-in with too little
                        // time (room 349's Lucas: 148 frames needed, 92 left): it starts
                        // where its own pace has it on the spot in time, on its line
                        // (the picture is still dark there), not beyond the edge to
                        // hurry in. MOTHER3_WS_FADE_START=0: off.
                        static const bool fade_start = env_on("MOTHER3_WS_FADE_START");
                        if (fade_start && need > due && due > 0 && guard_room_age_ < 48 && g.hidden && !g.vis && (g.ux || g.uy)) {
                            g.qx16 = tx - g.ux * g.v16 * due;
                            g.qy16 = ty - g.uy * g.v16 * due;
                            std::fprintf(stderr, "[mother3:obj] guard obj%d travel starts at %d,%d in the fade-in (its own pace, on "
                                         "time) frame=%u\n", id, g.qx16 >> 4, g.qy16 >> 4, unsigned(frame_counter));
                        }
                    }
                    int sp = g.v16;
                    // (round 19) Walk-cycle target of a copy walking in for an actor
                    // that has not started its walk: frames until the guest animates
                    // that walk -- from its first step (the walk's counter starts at
                    // 0), or, when it starts beyond the screen and the guest culls it
                    // (its counter frozen), from where its box meets the screen (the
                    // counter then goes on from 1).
                    g.phase_k = -1;
                    if (actor && g.hidden && g.departed && !g.stepped && g.v16 > 0 && (g.ux || g.uy)) {
                        const int first = std::max(0, g.r - g.seen_after);
                        const int half = m.u16(actor->o + 0x14) / 2;
                        const int dxp = g.dest16x >> 4;
                        int out_px = 0;
                        if (g.ux < 0) out_px = (dxp - half) - (cam_x + 240);
                        else if (g.ux > 0) out_px = cam_x - (dxp + half);
                        if (out_px > 0) { g.phase_k = first + out_px * 16 / g.v16 + 1; g.phase_base = 1; }
                        else { g.phase_k = first; g.phase_base = 0; }
                        // still out of the output (never drawn yet): its place in the
                        // cycle is simply set
                        AnimSeq sq;
                        if (!g.vis && (g.anim & 8) &&
                            anim_seq(m, m.u16(actor->o + 0x88), anim_bank(m, actor->o, g.anim), g.anim, &sq) && sq.total >= 2) {
                            const unsigned T = sq.total;
                            g.counter = static_cast<std::uint16_t>((unsigned(g.phase_base) + T * 64u - unsigned(g.phase_k) % T) % T);
                        }
                    }
                    if (!why && g.departed && dist && !early) {
                        // Its own pace; late, at most kNatFast faster (a staged
                        // entrance keeps its deadline: room 210's Flint and Boney).
                        const int dl = g.open ? g.r : due;
                        const int left = dl - extra;
                        // (an actor never shown before, from the extended plan's
                        // lower bounds: a slow walker up to 1/8 px faster; slot 4's
                        // log carrier needs 0.605 px for his 0.5)
                        const int cap = g.hurry ? std::max(g.v16 + 1, g.v16 * 7 / 4)
                                                : g.fresh && g.v16 <= 8 ? g.v16 + 2 : fast16(g.v16);
                        // (round 19) one that waited for another copy to clear its
                        // start is late by a lower bound only (room 654 on the story
                        // path: the golem behind the Pigmask, its show after a move
                        // wait that ends 16 frames later than the scan counts: it
                        // hurried, arrived early and stood on its spot): its own
                        // pace until the game shows its actor, then catching up
                        // (round 20, slot 8; the user: Salsa "dando uma pulada") a
                        // copy that waited hidden: past the put it walks at up to
                        // 1.75x until it meets its actor (it kept its own pace, 10
                        // px behind, and jumped when the native picture showed him)
                        if (g.hurry && g.put_done && !staging && dist > 0)
                            sp = cap;
                        // (round 25, slot 7) an early kHideUntilWalk copy walks at
                        // 7/8 of its pace: the plan reads its first step ~4 frames
                        // early, and the copy stood that long on its spot
                        else if (hide_hold && g.departed && dist > 0)
                            sp = g.v16;   // its own pace (7/8 dropped a step every 8 frames: stalls)
                        else if (g.hide_walk && g.stepped && !staging && dist > 0) {
                            // (round 20, slot 9) behind its walking actor: met by the
                            // frame the native picture shows the actor, counting the
                            // camera that pans with the walk (the Pigmasks were seen
                            // 34 frames after their first step, not 57), at up to 2.5x
                            int T = 0;
                            for (int k = 1; k <= 180 && !T; ++k) {
                                int r5[4];
                                sbox(n.rx16 + g.ux * k * g.v16 - k * cam_vx16, n.ry16 + g.uy * k * g.v16 - k * cam_vy16, g.bx0,
                                     g.by0, g.bx1, g.by1, r5);
                                if (box_seen(r5[0], r5[1], r5[2], r5[3], actor ? body[std::size_t(id)].prio : 2)) T = k;
                            }
                            const int want = T ? g.v16 + (dist + T - 1) / T : g.v16 * 5 / 2;
                            sp = std::clamp(want, g.v16, std::max(g.v16 + 1, g.v16 * 5 / 2));
                        }
                        // (round 31b, slot 3; the user) a queued copy far behind (room 87: Boney waited
                        // for Lucas to leave his spot, then needed 120 frames with
                        // 84 left, walked at his pace and jumped 60 px at the
                        // hand-over): more than a quarter late, it walks at the
                        // pace that arrives in time, at most 1.75x.
                        // MOTHER3_WS_QUEUE_HURRY=0: its own pace as before.
                        else if (need > dl && !staging && g.was_queued && !g.stepped && !n.raw_shown &&
                                 env_on("MOTHER3_WS_QUEUE_HURRY") && need * 4 > dl * 5 && left > 0)
                            sp = std::min(std::max(g.v16 + 1, g.v16 * 7 / 4), std::max(g.v16, (dist + left - 1) / left));
                        else if (need > dl && !staging && g.was_queued && !g.stepped && !n.raw_shown)
                            sp = g.v16;
                        else if (g.was_queued && (g.stepped || n.raw_shown) && !staging)
                            sp = cap;   // behind its actor that walks: catching up from the start
                        else if (need > dl && !staging)
                            sp = left > 0 ? std::min(cap, std::max(g.v16, (dist + left - 1) / left)) : cap;
                        // Early in view (its lower-bound wait grew while it
                        // walked): a little slower rather than a stop on the
                        // spot (never under 5/8 of its pace).
                        // (kNativeWalkIn: never under 7/8, the mirror of +12.5%)
                        else if ((g.fresh || g.native_walk) && (g.had_put || (clean_due && (g.clean || (clean_any && g.nowait)))) && g.hidden && !g.stepped && !staging && left > 0 &&
                                 need < dl)
                            sp = std::max(std::max(1, g.v16 * (g.native_walk ? 7 : 5) / 8), std::min(g.v16, (dist + left - 1) / left));
                        if (g.via == 1) sp = g.v16;
                        mx = std::clamp(tx - g.qx16, -sp, sp);
                        my = std::clamp(ty - g.qy16, -sp, sp);
                        // Never deeper into the natively seen picture than where it
                        // already is or where it goes (the game puts it there, its
                        // box reaching in by transparent columns: room 210's Wess
                        // at 600,448 overlaps the native edge by 4 px; a plain box
                        // test held his copy 10 px short, and it jumped there).
                        int r2[4], rc[4], rt[4];
                        sbox(g.qx16 + mx, g.qy16 + my, g.bx0, g.by0, g.bx1, g.by1, r2);
                        sbox(g.qx16, g.qy16, g.bx0, g.by0, g.bx1, g.by1, rc);
                        sbox(tx, ty, g.bx0, g.by0, g.bx1, g.by1, rt);
                        if (box_seen(r2[0], r2[1], r2[2], r2[3], actor ? body[std::size_t(id)].prio : 2) &&
                            native_overlap(r2[0], r2[1], r2[2], r2[3]) >
                                std::max(native_overlap(rc[0], rc[1], rc[2], rc[3]), native_overlap(rt[0], rt[1], rt[2], rt[3])))
                            mx = my = 0;
                        if (g.prio >= 0 && prio_gap(g.qx16 + mx, g.qy16 + my) < 0 &&
                            prio_gap(g.qx16 + mx, g.qy16 + my) < prio_gap(g.qx16, g.qy16))
                            mx = my = 0;   // would walk into the earlier walker
                    }
                    v = sp;
                    if (debug)
                        std::fprintf(stderr, "[mother3:obj] travel obj%d q %d.%02d,%d.%02d -> %d,%d step %d,%d sp %d need %d r %d due %d "
                                     "sa %d f%d h%d c%d s%d%s%s%s frame=%u\n", id, g.qx16 >> 4, (g.qx16 & 15) * 100 / 16, g.qy16 >> 4,
                                     (g.qy16 & 15) * 100 / 16, tx >> 4, ty >> 4, mx, my, sp, need, g.r, due, g.seen_after,
                                     g.fresh ? 1 : 0, g.had_put ? 1 : 0, g.clean ? 1 : 0, g.stepped ? 1 : 0,
                                     g.departed ? " walking" : " waiting", g.put_done ? " put" : "", g.prio >= 0 ? " yielding" : "",
                                     unsigned(frame_counter));
                    // Met: on the actor, at least 2 frames after its put (the
                    // displayed OAM lags RAM by a frame: released on the put's
                    // frame, room 25's Flint showed on his old spot for one frame).
                    // (round 25, slot 7) nor on the frame its actor makes its first
                    // step still in its standing pose (the game sets the walk a
                    // frame later): Claus showed his face for one frame between
                    // the copy's walk and his own. MOTHER3_WS_MET_WALK=0: off.
                    static const bool met_walk = env_on("MOTHER3_WS_MET_WALK");
                    // (the displayed OAM lags RAM by a frame: its walk must have
                    // been set on the frame before too)
                    const auto& Lp = looks_[std::size_t(id)];
                    const bool stand_step = met_walk && actor && (g.anim & 8) && g.stepped &&
                                            (!(m.u8(actor->o + 0x8B) & 8) || (Lp.ok && !(Lp.anim & 8)));
                    if (!why && g.put_done && g.put_age >= 2 && g.prio < 0 && n.listed && n.raw_shown && !hide_hold &&
                        !stand_step &&
                        std::abs(rx - (g.qx16 + mx)) <= 16 && std::abs(ry - (g.qy16 + my)) <= 16) {
                        why = "met";
                        // (round 19) the margins go on drawing the actor (culled: the
                        // guest froze its counter) from the copy's place in the walk
                        // cycle, not from the guest's frozen 0 (a pose repeated)
                        if (actor && actor->culled && m.u8(actor->o + 0x8B) == g.anim)
                            anim_[std::size_t(id)].counter = g.counter;
                    }
                    // Not stepping: standing, unless it is on its actor that walks
                    // (the frames before the hand-over: its own walk, room 210's
                    // Flint showed his standing pose for 2 frames mid-walk).
                    if (!mx && !my) {
                        if (g.put_done && actor && (m.u8(actor->o + 0x8B) & 8) && std::abs(rx - g.qx16) <= 16 &&
                            std::abs(ry - g.qy16) <= 16) {
                            // its walk at its own phase (no stride jump at the hand-over)
                            g.anim = m.u8(actor->o + 0x8B);
                            g.counter = anim_[std::size_t(id)].counter;
                        } else if (g.kind == Guard::kTravel && (g.anim & 8) && g.stood < 6 &&
                                   !(g.open && g.open_now && !g.stepped)) {
                            // (round 25, slot 1: not while it waits out the player's
                            // text on its spot: the Pigmask stood 7 frames mid-stride,
                            // then snapped to its stand)
                            // (round 19) a short wait on the spot for its actor's first
                            // step keeps the stride, held (room 654: 2 frames of the
                            // standing pose flashed between the copy's walk and the
                            // actor's)
                            ++g.stood;
                        } else
                            g.anim = static_cast<std::uint8_t>(g.anim & 7);
                    } else {
                        g.stood = 0;
                    }
                } else if (!why && g.kind == Guard::kExit) {
                    mx = g.ex16; my = g.ey16;
                    if (g.accel16) {
                        // (round 25, kVanishWalkOuts accel16) pulls out from
                        // standstill: its pace grows each frame up to ex/ey
                        const int vmax = std::max(std::abs(g.ex16), std::abs(g.ey16));
                        if (!anim_frozen) g.v_now16 = std::min(vmax, g.v_now16 + g.accel16);
                        mx = ((g.ex16 > 0) - (g.ex16 < 0)) * g.v_now16;
                        my = ((g.ey16 > 0) - (g.ey16 < 0)) * g.v_now16;
                    }
                    // (round 20, slot 2) an exit into a door (kDoorExits): on
                    // into it, then gone (left the output, below) with its sound
                    if (const DoorExit* de = g.ex16 > 0 || g.ey16 < 0 || g.door ? door_exit(room, p.sprite, g.qx16, g.qy16) : nullptr) {
                        g.door = true;
                        const bool going_in =
                            door_step(*de, g.qx16, g.qy16, std::max(1, std::max(std::abs(g.ex16), std::abs(g.ey16))), &mx, &my);
                        door_note(*de, id, g.qx16 + mx, g.qy16 + my, going_in && !g.door_in);
                        if (going_in) {
                            if (!g.door_in) {
                                g.door_in = true;
                                scene_sfx_request(de->sfx);
                                std::fprintf(stderr, "[mother3:obj] guard obj%d went into the door at %d,%d frame=%u\n", id,
                                             g.qx16 >> 4, g.qy16 >> 4, unsigned(frame_counter));
                            }
                        }
                    }
                    v = std::max(std::abs(mx), std::abs(my));
                } else if (!why) {
                    if (!n.listed || !n.known) why = "not drawn";
                    else if (g.pend) {
                        // Learning whether it walks: nothing is drawn meanwhile
                        // (the copy waits beyond the edge). It walks -> it walks
                        // in from the edge behind its first step. It stands for
                        // the whole window -> it is shown where it stands: a
                        // standing actor never walks in (the user's rule: it
                        // stands in the scene -> it is there from before the
                        // scene, a staged scene's job, kStagedScenes).
                        const int tvx = n.fx16 - g.tx16, tvy = n.fy16 - g.ty16;
                        g.tx16 = n.fx16; g.ty16 = n.fy16;
                        --g.pend;
                        const int tsp = std::max(std::abs(tvx), std::abs(tvy));
                        int r[4], dx = 0, dy = 0;
                        std::uint8_t axis = 0;
                        sbox(n.fx16, n.fy16, n.bx0, n.by0, n.bx1, n.by1, r);
                        if (tsp > kGuardWalkStep16) {
                            // Put somewhere else (not a step): learnt again there.
                            if (edge_way(r, body[std::size_t(id)].prio, &dx, &dy, &axis)) {
                                g.qx16 = n.fx16 + dx * 16; g.qy16 = n.fy16 + dy * 16;
                                g.axis = axis;
                                g.pend = kGuardLearn;
                                std::fprintf(stderr, "[mother3:obj] guard obj%d put again at %d,%d while learning frame=%u\n", id,
                                             n.fx16 >> 4, n.fy16 >> 4, unsigned(frame_counter));
                            } else {
                                why = "put again, no way in";
                            }
                        } else if (tsp) {
                            const int pref = std::abs(tvx) >= std::abs(tvy) ? (tvx > 0 ? 0 : 1) : (tvy > 0 ? 2 : 3);
                            bool way = edge_way(r, body[std::size_t(id)].prio, &dx, &dy, &axis, pref);
                            // The copy starts behind the actor, which walks away
                            // from it: at most kNatFast faster than the actor's
                            // own pace (round 16c) it gains 1/9 of the actor's
                            // step per frame. It must meet the actor before the
                            // native picture shows it (else a jump there: room
                            // 135's walker 15 px, room 90's villager); if it
                            // cannot, the actor is shown where it is, walking out
                            // from behind the bar or the edge that hides most of
                            // it (the copy started out of view only a few px
                            // further back).
                            if (way) {
                                const int own = std::max(natural16(), tsp);
                                const int c = fast16(own);
                                int qx = n.fx16 + dx * 16, qy = n.fy16 + dy * 16;
                                bool meets = false, seen_first = false;
                                for (int k = 1; k <= kHorizon && !meets && !seen_first; ++k) {
                                    const int ax = n.fx16 + tvx * k, ay = n.fy16 + tvy * k;
                                    qx += std::clamp(ax - qx, -c, c);
                                    qy += std::clamp(ay - qy, -c, c);
                                    if (std::abs(ax - qx) <= 16 && std::abs(ay - qy) <= 16) { meets = true; break; }
                                    const int ox = (k * (tvx - cam_vx16)) >> 4, oy = (k * (tvy - cam_vy16)) >> 4;
                                    if (box_seen(r[0] + ox, r[1] + oy, r[2] + ox, r[3] + oy, body[std::size_t(id)].prio))
                                        seen_first = true;
                                }
                                // (round 51) nor one that far behind an actor that walks
                                // away from it: it only meets it if the actor stops for
                                // seconds (room 364: 219 px, a jump of 156 as the native
                                // picture showed the ape). MOTHER3_WS_FAR_BEHIND=0: old.
                                static const bool far_behind = env_on("MOTHER3_WS_FAR_BEHIND");
                                if (far_behind && !meets && std::max(std::abs(dx), std::abs(dy)) > kFarBehind) seen_first = true;
                                if (seen_first && travel_on) {
                                    std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in walks (first step %d,%d): a copy from "
                                                 "%d,%d at its own pace would not meet it before the native picture shows "
                                                 "it: shown where it is frame=%u\n", id, tvx, tvy, (n.fx16 >> 4) + dx,
                                                 (n.fy16 >> 4) + dy, unsigned(frame_counter));
                                    why = "walks, too far behind";
                                    way = false;
                                }
                            }
                            if (way) {
                                g.qx16 = n.fx16 + dx * 16; g.qy16 = n.fy16 + dy * 16;
                                g.axis = axis;
                                std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in walks (first step %d,%d after %d frames): "
                                             "walks in from %d,%d frame=%u\n", id, tvx, tvy, kGuardLearn - g.pend,
                                             g.qx16 >> 4, g.qy16 >> 4, unsigned(frame_counter));
                                g.pend = 0;
                            } else if (!why) {
                                why = "walks, no way in";
                            }
                        } else if (!g.pend && g.after) {
                            why = "stands after the scene";   // shown as it is
                        } else if (!g.pend && g.from) {
                            // It stands, put here from where it was (shown, out
                            // of the output): a teleport, walked in from the
                            // edge on its origin's side (the user's rule: a
                            // teleport is walked; room 429: the party put on
                            // the sphere from the hatch above).
                            // The origin's side with the shorter way out (the
                            // hatch is above-left: the top edge, 10 px).
                            const int ox = g.ox16 - n.fx16, oy = g.oy16 - n.fy16;
                            const int ph = ox < 0 ? 0 : 1, pv = oy < 0 ? 2 : 3;
                            int hx = 0, hy = 0, vx = 0, vy = 0;
                            std::uint8_t ha = 0, va = 0;
                            const bool hok = ox && edge_way(r, body[std::size_t(id)].prio, &hx, &hy, &ha, ph) &&
                                             (hx < 0) == (ph == 0) && !hy;
                            const bool vok = oy && edge_way(r, body[std::size_t(id)].prio, &vx, &vy, &va, pv) &&
                                             (vy < 0) == (pv == 2) && !vx;
                            bool ok = hok || vok;
                            if (hok && (!vok || std::abs(hx) <= std::abs(vy))) { dx = hx; dy = hy; axis = ha; }
                            else if (vok) { dx = vx; dy = vy; axis = va; }
                            // (round 51) An axis the origin lies on by less than a quarter
                            // of the way is no side: room 348's monkey, put from 184,287 to
                            // 840,288, came down the wall from the top edge for that one
                            // pixel and jumped to the floor. The nearest edge then: the
                            // right one, she walks left from there.
                            // MOTHER3_WS_PUT_SIDE=0: old.
                            static const bool put_side = env_on("MOTHER3_WS_PUT_SIDE");
                            if (put_side && ok && std::abs(axis == 0 ? ox : oy) * 4 < std::max(std::abs(ox), std::abs(oy)))
                                ok = edge_way(r, body[std::size_t(id)].prio, &dx, &dy, &axis);
                            if (ok) {
                                g.qx16 = n.fx16 + dx * 16; g.qy16 = n.fy16 + dy * 16;
                                g.axis = axis;
                                std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in stands at %d,%d, put from %d,%d: walks in "
                                             "from %d,%d frame=%u\n", id, n.fx16 >> 4, n.fy16 >> 4, g.ox16 >> 4, g.oy16 >> 4,
                                             g.qx16 >> 4, g.qy16 >> 4, unsigned(frame_counter));
                            } else {
                                why = "put here, no way in";
                            }
                        } else if (!g.pend) {
                            // It stands, appeared from nothing. A scene actor
                            // that stands where it appears is drawn there from
                            // before (kStandReveals, never a pop-in). This one
                            // is not: it waits on a spot off the native picture
                            // (Flint and Boney's parking spot, room 210) until
                            // it walks in or is moved, so it is kept out of
                            // view meanwhile: it walks in from the edge when it
                            // walks (the user), and is shown once the
                            // native picture shows it.
                            std::fprintf(stderr, "[mother3:obj] guard obj%d pop-in stands at %d,%d (sprite %03x): held out of "
                                         "view until it walks frame=%u\n", id, n.fx16 >> 4, n.fy16 >> 4, unsigned(n.sprite),
                                         unsigned(frame_counter));
                            g.kind = Guard::kHold;
                            g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                        }
                        mx = my = 0;
                    } else {
                        const int tvx = g.have_t ? n.fx16 - g.tx16 : 0, tvy = g.have_t ? n.fy16 - g.ty16 : 0;
                        g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                        const int dx = n.fx16 - g.qx16, dy = n.fy16 - g.qy16;
                        const int tsp = std::max(std::abs(tvx), std::abs(tvy));
                        // At the actor's own pace (its RAM walk, else its next
                        // scripted move's speed, else 0.5 px per frame), at most
                        // kNatFast faster to meet it before the native picture
                        // shows it (round 16c, the user; before: at least 1 px per
                        // frame and up to kGuardMax16 = 6 px per frame, Flint in
                        // room 210 rose 30 px in 3 frames). Too far behind, it is
                        // released when the native picture shows the actor.
                        // (round 39, slot 2; the user) Room 701: the script walks the three
                        // followers at 1 px a frame, twice their walk animation's
                        // 0.5: the copies kept 0.5 and were 28-68 px behind when the
                        // camera showed the actors (a snap). The pace is the actor's
                        // own measured one (this step or its top pace of the last
                        // second) when faster. MOTHER3_WS_POPIN_OWNPACE=0: off.
                        static const bool popin_pace = [] { const char* e = std::getenv("MOTHER3_WS_POPIN_OWNPACE"); return !(e && *e == '0'); }();
                        const auto& pcw = pace_[std::size_t(id)];
                        const int own = popin_pace ? std::max(natural16(), std::max(tsp, std::max(pcw.last16, pcw.peak16)))
                                                   : natural16();
                        v = own;
                        // Frames until the actor's presented box is natively seen
                        // (its step and the camera's): the copy must meet it first.
                        int T = 0;
                        const int rvx = tvx - cam_vx16, rvy = tvy - cam_vy16;
                        if (rvx || rvy) {
                            int r[4];
                            sbox(n.fx16, n.fy16, n.bx0, n.by0, n.bx1, n.by1, r);
                            for (int k = 1; k <= kHorizon && !T; ++k) {
                                const int ox = (k * rvx) >> 4, oy = (k * rvy) >> 4;
                                if (box_seen(r[0] + ox, r[1] + oy, r[2] + ox, r[3] + oy, body[std::size_t(id)].prio)) T = k;
                            }
                        }
                        if (T) v = std::max(v, (std::abs(dx) + std::abs(dy)) / std::max(1, T - 1) + tsp + 1);
                        v = std::min(v, fast16(own));
                        if (travel_on) {
                            // Per axis, as the game walks (a diagonal step moves
                            // both axes at the walk's speed; the pace is per axis:
                            // a split budget fell behind diagonal walkers).
                            mx = std::clamp(dx, -v, v);
                            my = std::clamp(dy, -v, v);
                        } else {
                            int budget = v;
                            if (g.axis == 0) {
                                mx = std::clamp(dx, -budget, budget); budget -= std::abs(mx);
                                my = std::clamp(dy, -budget, budget);
                            } else {
                                my = std::clamp(dy, -budget, budget); budget -= std::abs(my);
                                mx = std::clamp(dx, -budget, budget);
                            }
                        }
                        if (std::abs(dx - mx) <= 16 && std::abs(dy - my) <= 16) {
                            if (n.vis) {
                                why = "met";
                            } else if (actor && actor->virt && !n.raw_shown && !lives_[std::size_t(id)].ever) {
                                // (round 18) the spot where the game keeps it hidden and
                                // will show it (an entrance's actor listed there): the copy
                                // stands on it and is met when the game shows it (room 231:
                                // the pink creature's copy walked on 35-44 px past its spot,
                                // then turned back). Only an actor the game has not shown
                                // in the room yet: room 620's falling ball, hidden where it
                                // landed, kept its copy standing there for good.
                                g.anim = static_cast<std::uint8_t>(g.anim & 7);
                            } else {
                                // The place it walked to is not presented (the
                                // actor is gone or hidden there): on out of
                                // the output in the way it walked.
                                g.kind = Guard::kExit;
                                const int sp = std::max(std::abs(mx), std::abs(my));
                                if (sp) {
                                    const int k16 = own;   // its own pace (round 16c)
                                    g.ex16 = mx * k16 / sp; g.ey16 = my * k16 / sp;
                                } else {
                                    int r[4], ex = 0, ey = 0;
                                    std::uint8_t axis = 0;
                                    sbox(g.qx16, g.qy16, g.bx0, g.by0, g.bx1, g.by1, r);
                                    if (edge_way(r, body[std::size_t(id)].prio, &ex, &ey, &axis)) {
                                        g.ex16 = ex > 0 ? own : ex < 0 ? -own : 0;
                                        g.ey16 = ey > 0 ? own : ey < 0 ? -own : 0;
                                    }
                                    if (!g.ex16 && !g.ey16) why = "met";
                                }
                            }
                        }
                    }
                }
                if (why) {
                    if (debug || std::strcmp(why, "met"))
                        std::fprintf(stderr, "[mother3:obj] guard obj%d released (%s) frame=%u\n", id, why,
                                     unsigned(frame_counter));
                    // Audit (round 17): a drawn copy dropped away from its actor
                    // is a hand-over jump (the user's "pulinhos").
                    {
                        static const int ho_audit = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
                        if (ho_audit >= 2 && g.vis && n.listed && n.known && std::strcmp(why, "met")) {
                            const int gap = std::max(std::abs(n.fx16 - g.qx16), std::abs(n.fy16 - g.qy16)) >> 4;
                            if (gap > 1)
                                std::fprintf(stderr, "[mother3:audit2] handover obj%d spr %03x gap %d px (%s) kind %d room=%u frame=%u\n",
                                             id, unsigned(n.sprite), gap, why, int(g.kind), unsigned(room), unsigned(frame_counter));
                        }
                    }
                    g = Guard{};
                } else if (g.kind == Guard::kHold) {
                    // Nothing drawn; the actor's own entries are left out.
                    g.vis = false;
                    g.qx16 = n.fx16; g.qy16 = n.fy16;
                    if (actor) {
                        auto& s = show[std::size_t(id)];
                        s.active = true; s.guard = true; s.dx = s.dy = 0;
                    }
                } else {
                    // (round 18) while the game freezes every object's animation
                    // its actors do not move either; a copy that kept walking slid
                    // in one pose (room 349: Lucas's copy for 13 frames after the
                    // cut, the user)
                    if (anim_frozen) mx = my = 0;
                    g.qx16 += mx; g.qy16 += my;
                    int r[4];
                    sbox(g.qx16, g.qy16, g.bx0, g.by0, g.bx1, g.by1, r);
                    g.vis = !out_of_output(r) && !g.door_in;
                    // A hidden entrance waiting to set off is never drawn (its
                    // spot beyond the edge may come into the output as the
                    // camera pans: room 7's copy stood in a hut's doorway for 44
                    // frames before the game put the actor there).
                    if (g.kind == Guard::kTravel && g.hidden && !g.departed) g.vis = false;
                    if (g.kind == Guard::kExit && !g.vis && g.hold_after && n.listed && n.known) {
                        std::fprintf(stderr, "[mother3:obj] guard obj%d left the output: waits out of view frame=%u\n", id,
                                     unsigned(frame_counter));
                        g.kind = Guard::kHold;
                        g.hold_after = false;
                        g.qx16 = n.fx16; g.qy16 = n.fy16;
                        g.tx16 = n.fx16; g.ty16 = n.fy16; g.have_t = true;
                        if (actor) {
                            auto& s = show[std::size_t(id)];
                            s.active = true; s.guard = true; s.dx = s.dy = 0;
                        }
                    } else if (g.kind == Guard::kExit && !g.vis) {
                        std::fprintf(stderr, "[mother3:obj] guard obj%d left the output frame=%u\n", id, unsigned(frame_counter));
                        g = Guard{};
                        p = Pres{};
                        p.valid = true; p.room = static_cast<std::uint16_t>(room); p.sprite = static_cast<std::uint16_t>(n.sprite);
                        p.blink = n.blink;
                        p.raw_shown = n.raw_shown; p.rx16 = n.rx16; p.ry16 = n.ry16;
                        continue;
                    }
                    // Animation: the actor's walk (run above 2 px per frame)
                    // facing the copy's step.
                    // When the actor itself moves facing the copy's step with a
                    // walk-type animation, the copy uses that animation: group
                    // 24 is not a run in every sprite (room 78's chimera, 0x206:
                    // a side pose and a 32x16 bump; its copy dipped, jumped 26
                    // px and flickered between poses, round 16 triage). The
                    // walk/run choice has some hysteresis (no per-frame toggle).
                    if (actor && g.kind == Guard::kTravel && g.put_done && (m.u8(actor->o + 0x8B) & 8) &&
                        std::abs(n.rx16 - g.qx16) <= 16 && std::abs(n.ry16 - g.qy16) <= 16) {
                        // On its actor that walks (the frames before the hand-
                        // over): its own walk at its own phase (round 16c: the
                        // reset counter showed Flint's feet-together frame for
                        // 2 frames, then the stride jumped).
                        g.anim = m.u8(actor->o + 0x8B);
                        g.counter = anim_[std::size_t(id)].counter;
                    } else if (actor && (mx || my) && !(g.kind == Guard::kExit && g.keep_anim)) {
                        const unsigned f8 = facing(mx, my);
                        const unsigned own = m.u8(actor->o + 0x8B);
                        const bool walks = (n.rx16 != p.rx16 || n.ry16 != p.ry16) && own >= 8 &&
                                           (own & 7) == ((m.u8(actor->o + 0xBC) >> 2) & 7u) && (own & 7) == f8;
                        // A planned walk (kTravel) runs only from 4 px per frame:
                        // scripted speed 3 (2 px) is walked with the walk group
                        // (round 17: slot 6's log carrier came out in sprite 055's
                        // group-24 pose, the log held sideways, then flipped).
                        const int run_pace = g.kind == Guard::kTravel ? 2 * kRunPace16
                                           : (g.anim & ~7u) == 24u ? kRunPace16 - 8 : kRunPace16;
                        RomFrame f;
                        unsigned nx = 0;
                        unsigned want = walks ? own
                                      : (v >= run_pace && !rom_frame(*actor, 24u | f8, 0, &nx, &f)) ? 24u | f8 : 8u | f8;
                        if (rom_frame(*actor, want, 0, &nx, &f)) want = own;
                        if (want != g.anim) { g.anim = static_cast<std::uint8_t>(want); g.counter = 0; }
                    }
                    if (actor) {
                        auto& s = show[std::size_t(id)];
                        s.active = true; s.guard = true;
                        s.dx = (g.qx16 >> 4) - (n.x16 >> 4); s.dy = (g.qy16 >> 4) - (n.y16 >> 4);
                    }
                }
            }
            // ---- what the output presents now (the frame after's reference)
            Pres q;
            q.valid = true; q.room = static_cast<std::uint16_t>(room); q.blink = n.blink;
            if (g.kind != Guard::kNone) {
                q.vis = g.vis; q.seen = false; q.sprite = g.sprite; q.placed = true;
                q.fx16 = g.qx16; q.fy16 = g.qy16;
                q.bx0 = g.bx0; q.by0 = g.by0; q.bx1 = g.bx1; q.by1 = g.by1;
            } else if (n.listed && n.known) {
                q.vis = n.vis; q.seen = n.seen; q.sprite = static_cast<std::uint16_t>(n.sprite); q.placed = true;
                q.fx16 = n.fx16; q.fy16 = n.fy16;
                q.bx0 = n.bx0; q.by0 = n.by0; q.bx1 = n.bx1; q.by1 = n.by1;
            } else if (n.listed) {
                q = p;   // listed, but not placeable this frame: keep the last reference
                q.blink = n.blink;
                q.placed = false;
                q.raw_shown = n.raw_shown; q.rx16 = n.rx16; q.ry16 = n.ry16;
                p = q;
                continue;
            } else {
                q.vis = false; q.sprite = p.sprite; q.placed = false;
                q.fx16 = p.fx16; q.fy16 = p.fy16;
                q.bx0 = p.bx0; q.by0 = p.by0; q.bx1 = p.bx1; q.by1 = p.by1;
            }
            q.raw_shown = n.raw_shown; q.rx16 = n.rx16; q.ry16 = n.ry16;
            q.vx16 = p.valid && p.vis && q.vis ? q.fx16 - p.fx16 : 0;
            q.vy16 = p.valid && p.vis && q.vis ? q.fy16 - p.fy16 : 0;
            if (q.vx16 || q.vy16) {
                q.lvx16 = q.vx16; q.lvy16 = q.vy16; q.still = 0;
            } else if (p.valid && q.vis) {
                q.lvx16 = p.lvx16; q.lvy16 = p.lvy16; q.still = std::min(p.still + 1, 1 << 20);
            }
            // Presentation audit (MOTHER3_WS_ACTOR_AUDIT=2, round 16c): shown
            // only by the margins on both frames, it moved farther than its
            // own pace allows (the actor's RAM walk now or last, else 0.5 px
            // per frame, plus kNatFast and 1/8 px): a copy outrunning it. A
            // step over 24 px is a jump (audited as such).
            {
                static const int fast_audit = [] {
                    const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT");
                    return e ? std::atoi(e) : 0;
                }();
                // Only a copy (or its hand-over to the actor): the actor itself
                // walks at its own pace by definition.
                q.copy = show[std::size_t(id)].active;
                // Round 17 audit: a margin copy that walked, stood 4-60 frames
                // and walked on (the user's "paradinhas").
                {
                    static std::array<int, 25> stall{}, moving{};
                    const std::size_t k = std::size_t(id);
                    if (fast_audit >= 2 && q.copy && p.valid && q.vis && p.vis && p.room == q.room && settled) {
                        const int st = std::max(std::abs(q.fx16 - p.fx16), std::abs(q.fy16 - p.fy16));
                        if (st == 0) {
                            if (moving[k] > 0) ++stall[k];
                        } else {
                            if (stall[k] >= 4 && stall[k] <= 60 && moving[k] >= 8)
                                std::fprintf(stderr, "[mother3:audit2] pause obj%d spr %03x len %d kind %d room=%u frame=%u\n", id,
                                             unsigned(q.sprite), stall[k], int(g.kind), unsigned(room), unsigned(frame_counter));
                            if (stall[k]) moving[k] = 0;
                            stall[k] = 0;
                            moving[k] = std::min(moving[k] + 1, 1000);
                        }
                    } else {
                        stall[k] = 0;
                        moving[k] = 0;
                    }
                }
                if (fast_audit >= 2 && p.valid && q.vis && p.vis && !q.seen && !p.seen && p.room == q.room &&
                    p.sprite == q.sprite && settled && (q.copy || p.copy)) {
                    const int step = std::max(std::abs(q.fx16 - p.fx16), std::abs(q.fy16 - p.fy16));
                    const auto& pc_ = pace_[std::size_t(id)];
                    const int own = std::max({pc_.now16, pc_.last16, pc_.peak16, 8, plans_fresh && pl.move ? pl.v16 : 0,
                                              g.kind == Guard::kTravel ? g.v16 : 0,
                                              g.kind == Guard::kExit ? std::max(std::abs(g.ex16), std::abs(g.ey16)) : 0});
                    if (step > fast16(own) + 2 && step <= 24 * 16)
                        std::fprintf(stderr, "[mother3:audit2] fast obj%d spr %03x step %d/16 own %d/16 kind %d room=%u frame=%u\n",
                                     id, unsigned(q.sprite), step, own, int(g.kind), room, unsigned(frame_counter));
                }
            }
            p = q;
        }
        looks_ = look_now;
    }
    // A put entrance's hidden actor (not drawn by the guest yet) is only ever
    // drawn as its presented copy: its pieces at the put spot (they gave the
    // body bounds) never reach the output.
    {
        std::array<bool, 25> drop{};
        bool any = false;
        // (round 29; the user) Room 429: the script puts the airship's ladder (0x1DC) under
        // the ship one frame before BG1 holds the ship (film f4279: the ladder
        // hung in the empty sky, the hull came at f4280; natively the hull is
        // above the picture anyway). Until the ship's table is on
        // (FieldView::ship_active) a ladder below the ship's line (y >= 100)
        // is left out, its hardware entries too. MOTHER3_WS_LADDER_WAIT=0: off.
        static const bool ladder_wait = [] { const char* e = std::getenv("MOTHER3_WS_LADDER_WAIT"); return !(e && *e == '0'); }();
        // (and while the entrance's hatch is still under the top bar: the
        // lifted ladder would hang below the bar with no hull above it)
        const bool hide_ladder = ladder_wait && room == 429 && (!field.ship_active() || field.ship_hull_hidden());
        for (int i = 0; i < actor_count; ++i)
            if ((actors[i].virt && !actors[i].in_place && !show[std::size_t(actors[i].id)].active) ||
                (actors[i].parked && !show[std::size_t(actors[i].id)].active) ||
                (hide_ladder && !actors[i].virt && actors[i].id >= 0 && actors[i].id < 25 &&
                 m.u16(actors[i].o + 0x88) == 0x1DC && (m.s16(actors[i].o + 2) >> 4) >= 100)) {
                drop[std::size_t(actors[i].id)] = true;
                any = true;
            }
        // A parked actor's hardware entries are left out too (natively it is
        // unseen there; under the letterbox's box rows the HUD layout would
        // show it as world).
        if (any)
            for (const auto& p : pieces)
                if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && drop[std::size_t(p.owner)] && p.oam >= 0)
                    suppress_oam_.set(std::size_t(p.oam));
        if (any)
            pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                             return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && drop[std::size_t(p.owner)];
                         }), pieces.end());
    }
    // (round 19, the user: the arriving Pigmask's walk "da uma repetida
    // estranha") Walk-cycle continuity when the guest stops culling an actor
    // that walks in the margins: the guest froze its animation counter while
    // it was culled (room 654: 0 for 15 frames) and restarts it from there, the
    // margins drew it walking with our own counter (st.counter): the pose
    // jumped back. While the actor is only in the margins, it is drawn with our
    // counter eased onto the guest's (one tick ahead or held per frame), and
    // handed to the guest's own drawing once they meet or the native picture
    // shows any of it. MOTHER3_WS_CYCLE=0 turns it off.
    {
        static const bool cycle_on = [] { const char* e = std::getenv("MOTHER3_WS_CYCLE"); return !(e && *e == '0'); }();
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[i];
            auto& ph = phase_[std::size_t(a.id)];
            if (!cycle_on || a.virt || a.parked) { ph.on = false; continue; }
            const unsigned anim = m.u8(a.o + 0x8B);
            if (a.culled) {
                ph.on = (anim & 8) != 0;   // walking while culled: our counter runs
                ph.anim = static_cast<std::uint8_t>(anim);
                ph.counter = anim_[std::size_t(a.id)].counter;
                continue;
            }
            auto& s = show[std::size_t(a.id)];
            const auto& b = body[std::size_t(a.id)];
            if (!ph.on) continue;
            // (seen only by its first 16 px: those edge columns are mostly the
            // sprite's transparent margin -- room 654's Pigmask counted as seen
            // 7 frames before the native picture showed any of it, and the
            // hand-back there repeated a stride)
            if (s.active || anim != ph.anim || !b.any || b.seen || anim_frozen) { ph.on = false; continue; }
            AnimSeq sq;
            if (!anim_seq(m, m.u16(a.o + 0x88), anim_bank(m, a.o, anim), anim, &sq) || sq.total < 2) {
                ph.on = false;
                continue;
            }
            const unsigned T = sq.total;
            const unsigned guest = m.u16(a.o + 0x92) % T;
            const unsigned d = (guest + T - ph.counter % T) % T;
            if (!d) { ph.on = false; continue; }
            // this frame: our counter one tick ahead (catching up) or held
            ph.counter = static_cast<std::uint16_t>((ph.counter + (d <= T / 2 ? 2u : 0u)) % T);
            s.active = true; s.pose = true; s.anim = anim; s.counter = ph.counter;
            if (debug)
                std::fprintf(stderr, "[mother3:obj] cycle obj%d eased %u -> guest %u (T %u) frame=%u\n", a.id, ph.counter, guest, T,
                             unsigned(frame_counter));
        }
    }
    // A pose the game takes out of the native picture (kPoseAhead): drawn in
    // that pose on the actor's own spot while it is not natively seen.
    if (script) {
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[i];
            auto& s = show[std::size_t(a.id)];
            const auto& b = body[std::size_t(a.id)];
            if (s.active || !b.any || b.seen) continue;
            const unsigned anim = m.u8(a.o + 0x8B), spr = m.u16(a.o + 0x88);
            for (const auto& e : kPoseAhead) {
                if (e.room != room || e.slot != a.id || e.sprite != spr || e.from != anim) continue;
                s.active = true; s.pose = true; s.anim = e.to; s.counter = 0;
                if (debug)
                    std::fprintf(stderr, "[mother3:obj] pose ahead obj%d anim %u -> %u frame=%u\n", a.id, anim, unsigned(e.to),
                                 unsigned(frame_counter));
            }
        }
    }
    // (round 23, slot 3) kFaceUp: standing on its put spot facing up until its
    // first walk step.
    {
        static const bool face_on = [] { const char* e = std::getenv("MOTHER3_WS_FACE_UP"); return !(e && *e == '0'); }();
        if (face_room_ != int(room)) { face_room_ = int(room); face_walked_.reset(); }
        for (int i = 0; i < actor_count && face_on; ++i) {
            const auto& a = actors[i];
            if (a.virt) continue;
            const unsigned anim = m.u8(a.o + 0x8B), spr = m.u16(a.o + 0x88);
            const int ax = m.s16(a.o) >> 4, ay = m.s16(a.o + 2) >> 4;
            for (const auto& e : kFaceUp) {
                if (e.room != room || e.sprite != spr) continue;
                if (anim & 8) face_walked_.set(std::size_t(a.id));
                auto& s = show[std::size_t(a.id)];
                if (face_walked_.test(std::size_t(a.id)) || s.active || anim != e.from || ax != e.x || ay != e.y) continue;
                s.active = true; s.pose = true; s.native = true; s.anim = e.to; s.counter = 0;
            }
        }
    }
    // (round 28, slot 6; round 29, slot 3) Re-staging walks (kRestageWalks):
    // own the member wherever it stands while the scene's event line runs, see
    // the put (its jump onto `to`), plan the walks of the members put on that
    // frame from the spots they left, walk them, hand over on the put spot.
    {
        static const bool restage_on = [] { const char* e = std::getenv("MOTHER3_WS_RESTAGE_WALK"); return !(e && *e == '0'); }();
        const std::uint32_t rscript = m.u32(kRoomScript);
        const unsigned rline = m.u16(kGame + 0x845C);
        auto& pl = restage_plan_;
        if (pl.room != int(room) || !contiguous || !restage_on) {
            pl.job.reset(); pl.n = 0; pl.age = 0; pl.room = int(room);
        }
        bool put_now = false;
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.virt || a.id < 0 || a.id >= 25) continue;
            auto& rs = restage_[std::size_t(a.id)];
            if (rs.room != int(room) || !contiguous || !restage_on) {
                if (rs.on)
                    std::fprintf(stderr, "[mother3:obj] restage obj%d dropped (%s) frame=%u\n", a.id,
                                 rs.room != int(room) ? "room" : "camera cut", unsigned(frame_counter));
                rs = Restage{};
                rs.room = int(room);
            }
            if (!restage_on || rs.done) continue;
            const unsigned spr = m.u16(a.o + 0x88), anim = m.u8(a.o + 0x8B);
            const int ax = m.s16(a.o) >> 4, ay = m.s16(a.o + 2) >> 4;
            if (!rs.on) {
                if (!script) continue;
                for (int r = 0; r < int(std::size(kRestageWalks)); ++r) {
                    const auto& e = kRestageWalks[r];
                    if (e.room != room || e.script != rscript || e.line != rline || e.slot != a.id || e.sprite != spr ||
                        (ax == e.to_x && ay == e.to_y))
                        continue;
                    rs.on = true; rs.entry = r; rs.put = false;
                    rs.qx16 = m.s16(a.o); rs.qy16 = m.s16(a.o + 2);
                    rs.anim = anim; rs.counter = anim_[std::size_t(a.id)].counter;
                    std::fprintf(stderr, "[mother3:obj] restage obj%d owned on %d,%d frame=%u\n", a.id, ax, ay,
                                 unsigned(frame_counter));
                    break;
                }
                if (!rs.on) continue;
            }
            const auto& e = kRestageWalks[rs.entry];
            const bool at_to = ax == e.to_x && ay == e.to_y;
            if (!rs.put) {
                if (!at_to) {
                    // still in the follow line (it may step): the margins draw the actor itself
                    rs.qx16 = m.s16(a.o); rs.qy16 = m.s16(a.o + 2);
                    rs.anim = anim; rs.counter = anim_[std::size_t(a.id)].counter;
                    continue;
                }
                const int jx = std::abs((rs.qx16 >> 4) - ax), jy = std::abs((rs.qy16 >> 4) - ay);
                if (jx + jy <= 2) {
                    // walked onto its spot itself: nothing to re-stage
                    rs = Restage{};
                    rs.room = int(room); rs.done = true;
                    continue;
                }
                rs.put = true; rs.planned = false; rs.leg = 0; rs.wait = 0; rs.age = 0;
                put_now = true;
                std::fprintf(stderr, "[mother3:obj] restage obj%d put %d,%d -> %d,%d frame=%u\n", a.id, rs.qx16 >> 4,
                             rs.qy16 >> 4, ax, ay, unsigned(frame_counter));
            }
            if (!at_to || rs.age > 900) {
                std::fprintf(stderr, "[mother3:obj] restage obj%d dropped (%s) frame=%u\n", a.id,
                             !at_to ? "moved again" : "too long", unsigned(frame_counter));
                tracks_[std::size_t(a.id)] = Track{};
                rs.on = false; rs.done = true;
                continue;
            }
            if (rs.planned && !repeat) {
                ++rs.age;
                const auto& w = rs.walk;
                if (rs.wait < w.delay) {
                    ++rs.wait;   // stands in its follow-line pose
                } else if (rs.leg < w.points) {
                    const int v = kRestageV16;
                    const int lx = w.pt[rs.leg][0] - rs.qx16, ly = w.pt[rs.leg][1] - rs.qy16;
                    const int sx = std::clamp(lx, -v, v), sy = std::clamp(ly, -v, v);
                    rs.qx16 += sx; rs.qy16 += sy;
                    if (sx || sy) {
                        // (round 29 review: a 1-2 px last adjustment flashed a
                        // diagonal sprite) faced along what is left of the leg;
                        // a leg's last 4 px keep the facing the walker had
                        // (only while that facing is within 45 degrees of the
                        // step: a step back aside turns the walker round)
                        static constexpr int kDirX[8] = {0, -1, -1, -1, 0, 1, 1, 1}, kDirY[8] = {1, 1, 0, -1, -1, -1, 0, 1};
                        const int fdx = kDirX[rs.anim & 7], fdy = kDirY[rs.anim & 7];
                        const int sdx = (sx > 0) - (sx < 0), sdy = (sy > 0) - (sy < 0);
                        const bool short_leg = std::max(std::abs(lx), std::abs(ly)) <= 4 * 16 && (rs.anim & 8) &&
                                               fdx * sdx + fdy * sdy >= 1;
                        const unsigned want = short_leg ? rs.anim : (8u | facing(lx, ly));
                        if (!(rs.anim & 8)) rs.counter = 0;   // sets off: its walk from the first frame
                        rs.anim = want;
                    }
                    while (rs.leg < w.points && rs.qx16 == w.pt[rs.leg][0] && rs.qy16 == w.pt[rs.leg][1]) ++rs.leg;
                }
                if (rs.leg >= w.points) {
                    // on its spot, where the actor stands in the game's pose: handed over
                    std::fprintf(stderr, "[mother3:obj] restage obj%d hands over on %d,%d after %d frames frame=%u\n", a.id,
                                 ax, ay, rs.age, unsigned(frame_counter));
                    tracks_[std::size_t(a.id)] = Track{};
                    rs.on = false; rs.done = true;
                    continue;
                }
            }
            tracks_[std::size_t(a.id)] = Track{};   // no continuity on it meanwhile
            static const bool rlog = [] { const char* e = std::getenv("MOTHER3_WS_RESTAGE_LOG"); return e && *e == '1'; }();
            if (rlog && !repeat)
                std::fprintf(stderr, "[mother3:restage] f=%u obj%d %d %d anim %u\n", unsigned(frame_counter), a.id, rs.qx16,
                             rs.qy16, rs.anim);
            auto& s = show[std::size_t(a.id)];
            s = Show{};
            s.active = true; s.restage = true;
        }
        // the plan: asked on the put frame for every member put and not planned
        if (put_now && !pl.job && !repeat) {
            m3restage::Member mem[m3restage::kMaxMembers];
            pl.n = 0;
            for (int id = 0; id < 25 && pl.n < m3restage::kMaxMembers; ++id) {
                const auto& rs = restage_[std::size_t(id)];
                if (!rs.on || !rs.put || rs.planned || rs.room != int(room)) continue;
                const auto& e = kRestageWalks[rs.entry];
                auto& mm = mem[pl.n];
                mm.fx16 = rs.qx16; mm.fy16 = rs.qy16; mm.tx = e.to_x; mm.ty = e.to_y;
                mm.bx0 = e.bx0; mm.bx1 = e.bx1; mm.by0 = e.by0; mm.by1 = e.by1;
                pl.slot[std::size_t(pl.n)] = id;
                ++pl.n;
            }
            const int n = pl.n;
            const m3restage::Obstacle ob = restage_obstacle(room);
            std::array<m3restage::Member, m3restage::kMaxMembers> copy{};
            for (int k = 0; k < n; ++k) copy[std::size_t(k)] = mem[k];
            pl.job = std::make_shared<std::future<m3restage::Result>>(std::async(std::launch::async, [copy, n, ob] {
                return m3restage::plan(copy.data(), n, kRestageV16, ob);
            }));
            pl.age = 0;
            std::fprintf(stderr, "[mother3:obj] restage plan asked for %d members frame=%u\n", n, unsigned(frame_counter));
        }
        if (pl.job && !repeat && ++pl.age >= kRestageStart) {
            const m3restage::Result res = pl.job->get();
            pl.job.reset();
            std::fprintf(stderr, "[mother3:obj] restage plan level %d cost %d (%lld expanded) frame=%u\n", res.level,
                         res.cost, res.expanded, unsigned(frame_counter));
            for (int k = 0; k < pl.n; ++k) {
                auto& rs = restage_[std::size_t(pl.slot[std::size_t(k)])];
                if (!rs.on || !rs.put) continue;
                rs.walk = res.walk[std::size_t(k)];
                rs.planned = true;
                const auto& w = rs.walk;
                std::fprintf(stderr, "[mother3:obj] restage obj%d plan: wait %d, %d points, arrives +%d\n",
                             pl.slot[std::size_t(k)], w.delay, w.points, w.arrive);
            }
        }
    }
    // (round 21, slot 4) Stand-ins (kStandIns): start, walk, hand over.
    for (auto& si : stand_ins_) {
        static const bool stand_on = [] { const char* e = std::getenv("MOTHER3_WS_STAND_IN"); return !(e && *e == '0'); }();
        if (si.on && (!stand_on || !contiguous || si.room != int(room))) si = StandIn{};
        if (stand_on && contiguous && !si.on && script) {
            for (int i = 0; i < actor_count && !si.on; ++i) {
                const auto& a = actors[i];
                const unsigned spr = m.u16(a.o + 0x88);
                const int ax = m.s16(a.o) >> 4, ay = m.s16(a.o + 2) >> 4;
                for (int r = 0; r < int(std::size(kStandIns)); ++r) {
                    const auto& rt = kStandIns[r];
                    if (a.virt && !rt.hidden) continue;
                    if (rt.room != room || rt.sprite != spr) continue;
                    if (ax != rt.pt[0][0] || ay != rt.pt[0][1]) {
                        static const bool near_on = env_on("MOTHER3_WS_STAND_NEAR");
                        const std::uint32_t npc = m.u32(kLogicPc);
                        if (!near_on || !(rt.near_x || rt.near_y) || std::abs(ax - rt.pt[0][0]) > rt.near_x ||
                            std::abs(ay - rt.pt[0][1]) > rt.near_y || npc < rt.start_lo || npc >= rt.start_hi)
                            continue;
                    }
                    bool taken = false;
                    for (const auto& o : stand_ins_) taken = taken || (&o != &si && o.on && (o.id == a.id || o.route == r));
                    if (taken) continue;
                    if (rt.unseen && body[std::size_t(a.id)].seen) continue;   // the native picture still shows it
                    if (rt.hidden_start && (pres_[std::size_t(a.id)].vis || body[std::size_t(a.id)].seen)) continue;
                    int lead = -1;
                    if (rt.lead) {
                        const std::uint32_t lpc = m.u32(kLogicPc);
                        if ((m.u8(kLogicState) & 7) != 5 || lpc < rt.start_lo || lpc >= rt.start_hi) continue;
                        lead = rt.lead(m);
                        // (round 28, depart) the frame its way takes until the put (up to
                        // 2 late: within 1 px of the actor's walk on the put)
                        static const bool depart_on = [] { const char* e = std::getenv("MOTHER3_WS_STAND_DEPART"); return !(e && *e == '0'); }();
                        if (rt.depart) {
                            const int need = stand_in_frames(rt);
                            // (it moves on its first frame too: need - 1 lands it on the
                            // spot on the put's own frame)
                            if (!depart_on || lead > need - 1 || lead < need - 3) continue;
                        }
                    }
                    si.on = true; si.id = a.id; si.room = int(room); si.route = r; si.leg = 1; si.age = 0; si.wait = 0;
                    const bool from = rt.from_x || rt.from_y;
                    const bool here = !from && (rt.near_x || rt.near_y);
                    si.qx16 = here ? ax * 16 : (from ? rt.from_x : rt.pt[0][0]) * 16;
                    si.qy16 = here ? ay * 16 : (from ? rt.from_y : rt.pt[0][1]) * 16;
                    if (lead >= 0 && !rt.depart) {
                        // as far back on from's side as its pace covers until the step
                        const int sx = rt.from_x < rt.pt[0][0] ? -1 : rt.from_x > rt.pt[0][0] ? 1 : 0;
                        const int sy = rt.from_y < rt.pt[0][1] ? -1 : rt.from_y > rt.pt[0][1] ? 1 : 0;
                        si.qx16 = rt.pt[0][0] * 16 + sx * lead * int(rt.v16);
                        si.qy16 = rt.pt[0][1] * 16 + sy * lead * int(rt.v16);
                        // (hurry) from beyond the output edge when that is farther
                        // (room 37 at the map's right edge: the output's left edge is
                        // the station, 102 px from his spot, 126 frames to his step)
                        if (rt.hurry && lead > 0) {
                            if (sx < 0) si.qx16 = std::min(si.qx16, (cam_x + left_ - 12) * 16);
                            if (sx > 0) si.qx16 = std::max(si.qx16, (cam_x + left_ + width_ + 12) * 16);
                            if (sy < 0) si.qy16 = std::min(si.qy16, (cam_y + top_ - 4) * 16);
                            if (sy > 0) si.qy16 = std::max(si.qy16, (cam_y + top_ + height_ + 28) * 16);
                            const int D16 = std::max(std::abs(rt.pt[0][0] * 16 - si.qx16), std::abs(rt.pt[0][1] * 16 - si.qy16));
                            si.T = lead; si.t = 0; si.vb16 = int(rt.v16); si.acc16 = 0;
                            si.v0_16 = std::max(si.vb16, (2 * D16 + lead - 1) / lead - si.vb16);
                        }
                    }
                    const int ux = rt.pt[1][0] - si.qx16 / 16, uy = rt.pt[1][1] - si.qy16 / 16;
                    si.anim = 8u | (rt.depart ? (std::abs(ux) >= std::abs(uy) ? facing(ux, 0) : facing(0, uy)) : facing(ux, uy));
                    si.counter = 0;
                    if (lead >= 0 && (rt.walk_in || rt.depart)) {
                        // (round 25) at 0 when the guest shows the actor: the walk's
                        // ticks until the step (its frames, or its distance at its own
                        // pace when hurried) + walk_in frames on
                        const unsigned wa = rt.walk_anim != 0xFF ? rt.walk_anim : si.anim;
                        const int D16 = std::max(std::abs(rt.pt[0][0] * 16 - si.qx16), std::abs(rt.pt[0][1] * 16 - si.qy16));
                        const unsigned ticks = si.T > 0 && si.vb16 > 0 ? unsigned(D16 / si.vb16) : unsigned(lead);
                        AnimSeq sq;
                        if (anim_seq(m, spr, anim_bank(m, a.o, wa), wa, &sq) && sq.total >= 2)
                            si.counter = (sq.total * 64u - (ticks + rt.walk_in) % sq.total) % sq.total;
                    }
                    std::fprintf(stderr, "[mother3:obj] stand-in obj%d starts at %d,%d from %d,%d (lead %d) frame=%u\n", a.id, ax, ay,
                                 si.qx16 >> 4, si.qy16 >> 4, lead, unsigned(frame_counter));
                    break;
                }
            }
        }
        if (si.on) {
            const Actor* a = nullptr;
            for (int i = 0; i < actor_count; ++i)
                if (actors[i].id == si.id && (!actors[i].virt || kStandIns[si.route].hidden)) a = &actors[i];
            const auto& rt = kStandIns[si.route];
            if (!a || m.u16(a->o + 0x88) != rt.sprite || si.age > 900) {
                std::fprintf(stderr, "[mother3:obj] stand-in obj%d dropped (%s) frame=%u\n", si.id, a ? "too long" : "gone",
                             unsigned(frame_counter));
                si = StandIn{};
            } else {
                if (!repeat) {
                    ++si.age;
                    si.xticks = 1;
                    if (si.leg < rt.points) {
                        int tx = rt.pt[si.leg][0] * 16, ty = rt.pt[si.leg][1] * 16;
                        int pace = int(rt.v16);
                        if (si.T > 0 && si.vb16 > 0) {
                            // (hurry) slowing evenly from v0 to its own pace on the step,
                            // its walk cycle sped up with it (ticks at its own pace's rate)
                            const int t = std::min(si.t, si.T);
                            pace = si.vb16 + (si.v0_16 - si.vb16) * (si.T - t) / si.T;
                            ++si.t;
                            si.acc16 += pace;
                            si.xticks = si.acc16 / si.vb16;
                            si.acc16 %= si.vb16;
                        }
                        if (rt.chase && si.leg == rt.points - 1) {
                            // (chase) to the actor; off its spot already: catching up
                            const int ax16 = m.s16(a->o), ay16 = m.s16(a->o + 2);
                            if (std::abs(ax16 - tx) > 16 || std::abs(ay16 - ty) > 16) pace = std::max(pace + 1, pace * 7 / 4);
                            tx = ax16; ty = ay16;
                        }
                        int sx = std::clamp(tx - si.qx16, -pace, pace);
                        int sy = std::clamp(ty - si.qy16, -pace, pace);
                        // (round 28, depart; the user)
                        // one straight walk: both axes in the same ratio every frame
                        // (the long axis at its pace), facing along the long axis
                        if (rt.depart) {
                            const int dx = tx - si.qx16, dy = ty - si.qy16;
                            const int n = std::max(1, (std::max(std::abs(dx), std::abs(dy)) + pace - 1) / pace);
                            sx = dx / n; sy = dy / n;
                            if (n == 1) { sx = dx; sy = dy; }
                        }
                        si.qx16 += sx; si.qy16 += sy;
                        if (rt.depart && debug)
                            std::fprintf(stderr, "[mother3:obj] stand-in obj%d depart at %d.%02d,%d.%02d actor %d,%d frame=%u\n", si.id,
                                         si.qx16 >> 4, (si.qx16 & 15) * 100 / 16, si.qy16 >> 4, (si.qy16 & 15) * 100 / 16,
                                         m.s16(a->o) >> 4, m.s16(a->o + 2) >> 4, unsigned(frame_counter));
                        if (rt.depart && (sx || sy))
                            si.anim = 8u | (std::abs(tx - (si.qx16 - sx)) >= std::abs(ty - (si.qy16 - sy)) ? facing(sx, 0) : facing(0, sy));
                        else if (sx || sy) si.anim = 8u | facing(sx, sy);
                        if (si.qx16 == tx && si.qy16 == ty && ++si.leg >= rt.points && rt.stand_anim != 0xFF)
                            si.counter = 0;   // its own stand from the start
                    }
                }
                // At the end of its way: hands over once the actor stands there.
                const int rx16 = m.s16(a->o), ry16 = m.s16(a->o + 2);
                // (round 25) a timed stand-in walks on, in place, until the actor's
                // first step (the man stood 2 frames: "parada do nada")
                const bool step_wait = rt.lead && si.wait < kStandInStepWait && !(m.u8(a->o + 0x8B) & 8);
                // (round 25, slot 3: room 41's Lucas stand-in handed over to the
                // real one 1 px short and still walking, whose OAM - a frame
                // behind its RAM - drew it 1 px off for two frames: a drop and
                // back, a walk pose between two stand poses) an `unseen` route
                // hands over once the actor is at rest (RAM unchanged since the
                // frame before, so the OAM shows it there) on the stand-in's
                // pixel; within 1 px for 8 frames without that: as before.
                // MOTHER3_WS_STAND_IN_REST=0: the old rule.
                static const bool rest_on = env_on("MOTHER3_WS_STAND_IN_REST");
                const bool near = std::abs(rx16 - si.qx16) <= 16 && std::abs(ry16 - si.qy16) <= 16;
                bool hand = false;
                if (si.leg >= rt.points && !step_wait) {
                    // (round 28, depart) the put's own frame still shows the
                    // stand-in: the actor's entries reach the screen a frame after
                    // its RAM (room 69: Lucas showed as a sliver at the native
                    // edge for that frame)
                    if (rt.depart) {
                        hand = near && si.near >= 1;
                        if (!repeat) si.near = near ? si.near + 1 : 0;
                        // on that frame it is where the actor is (walking on: no stop)
                        if (near && !hand) { si.qx16 = rx16; si.qy16 = ry16; }
                    } else if (!rt.unseen || rt.chase || !rest_on) hand = near;
                    else {
                        const bool rest = si.px16 == rx16 && si.py16 == ry16;
                        hand = (!repeat && rest && (rx16 >> 4) == (si.qx16 >> 4) && (ry16 >> 4) == (si.qy16 >> 4)) ||
                               (near && si.near >= 8);
                        if (!repeat) si.near = near ? si.near + 1 : 0;
                    }
                }
                if (!repeat) { si.px16 = rx16; si.py16 = ry16; }
                if (hand) {
                    std::fprintf(stderr, "[mother3:obj] stand-in obj%d hands over at %d,%d (actor %d,%d) frame=%u\n", si.id,
                                 si.qx16 >> 4, si.qy16 >> 4, rx16 >> 4, ry16 >> 4, unsigned(frame_counter));
                    if (rt.owned) tracks_[std::size_t(si.id)] = Track{};
                    si = StandIn{};
                } else {
                    if (si.leg >= rt.points && !repeat) ++si.wait;
                    if (rt.owned) tracks_[std::size_t(si.id)] = Track{};   // no continuity on it meanwhile
                    auto& s = show[std::size_t(si.id)];
                    s = Show{};
                    s.active = true; s.stand = true;
                }
            }
        }
    }
    // (round 22, slot 1; the user) Room 88 with the Draco: a Pigmask (0x059) or
    // Fassad (0x011) thrown (a step of 3 px or more in one frame) lies on the
    // spot it fell in a pose drawn well above its feet (its RAM offsets stay
    // 0), its shadow on the ground under it, apart from the body. Once it is
    // unmoved for 4 frames after a throw the shadow is left out.
    {
        static const bool draco_on = [] { const char* e = std::getenv("MOTHER3_WS_DRACO"); return !(e && *e == '0'); }();
        bool draco = false;
        for (int j = 5; j < 25 && draco_on && room == 88 && !draco; ++j)
            draco = m.u16(kObjects + kObjectStride * std::uint32_t(j) + 0x88) == 0x20D;
        std::bitset<25> fallen;
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[i];
            auto& fs = fallen_[std::size_t(a.id)];
            const unsigned spr = m.u16(a.o + 0x88);
            const int x16 = m.s16(a.o), y16 = m.s16(a.o + 2);
            if (!draco || a.virt || (spr != 0x059 && spr != 0x011)) { fs = {}; continue; }
            const int anim = m.u8(a.o + 0x8B), cnt = m.u16(a.o + 0x92);
            if (!repeat) {
                // fs[3]: bits 0-7 consecutive throw steps (3..15 px a frame),
                // bit 8 thrown (3 such steps). A walk step or a put (16 px or
                // more at once: re-staged elsewhere) clears it. fs[4], fs[5]:
                // the frame before's animation and counter; fs[6], fs[7]: those
                // of the flight (the frame before its last step).
                if (fs[0] == x16 && fs[1] == y16) {
                    ++fs[2];
                    fs[3] &= 0x100;
                } else {
                    const int d = std::abs(x16 - fs[0]) + std::abs(y16 - fs[1]);
                    int t = fs[3];
                    if (!(fs[0] || fs[1]) || d >= 16 * 16 || d < 3 * 16) t = 0;
                    else if (((t & 0xFF) + 1) >= 3) t = 0x100 | std::min((t & 0xFF) + 1, 0xFF);
                    else t = (t & 0x100) | ((t & 0xFF) + 1);
                    fs = {x16, y16, 0, t, fs[4], fs[5], fs[4], fs[5], 0, 0, 0};
                }
                fs[4] = anim; fs[5] = cnt;
            }
            if ((fs[3] & 0x100) && fs[2] >= 4) fallen.set(std::size_t(a.id));
            // (round 23, slot 5; the user) the flight
            // pose is kept from the landing frame itself (the game's standing
            // pose came first for 4 frames, at the feet, below the flight art).
            if (fs[3] & 0x100) {
                // (chapter 4's flashback of the scene: the game sets the landed
                // Pigmask standing - anim 7 - where it lies in the real scene,
                // on a spot only the margins show) kept in its flight's last pose
                auto& s = show[std::size_t(a.id)];
                if (!s.active && anim != fs[6]) {
                    RomFrame f;
                    unsigned nx = 0;
                    if (!rom_frame(a, unsigned(fs[6]), unsigned(fs[7]), &nx, &f, (fs[6] & 8) != 0)) {
                        // where the flight art was last shown (fs[8] set, fs[9],
                        // fs[10] its top-left, world px): the displayed OAM of the
                        // landing frame still shows the flight frame, with the
                        // flight's offsets the landing zeroes (round 23: the held
                        // pose jumped ~12 px from the last flight frame)
                        if (!fs[8]) {
                            int x0 = 1 << 20, y0 = 1 << 20;
                            for (const auto& p : pieces)
                                if (p.kind == 0 && p.owner == a.id) { x0 = std::min(x0, p.x); y0 = std::min(y0, p.y); }
                            if (x0 < (1 << 20)) { fs[8] = 1; fs[9] = x0 - delta_x + cam_x - shake_x; fs[10] = y0 - delta_y + cam_y - shake_y; }
                        }
                        s.active = true; s.pose = true; s.no_shadow = true;
                        s.anim = unsigned(fs[6]); s.counter = unsigned(fs[7]);
                        if (fs[8]) {
                            s.anchor = true;
                            s.dx = fs[9] - cam_x + shake_x + delta_x;
                            s.dy = fs[10] - cam_y + shake_y + delta_y;
                        }
                    }
                }
            }
        }
        // (round 22, slot 1; the user) The child (0x073) rides on the Draco's back, drawn in front of
        // it (priority 1 against 2). Landing from its jump the game gives both
        // priority 3 for 2 frames: the hardware then puts the lower OAM entry
        // in front, the child's (0-1 against the Draco's 2-3), but the margins
        // broke the tie by the actors' rank (Draco 4, child 7): above the
        // native picture the child's top half went behind the Draco's back
        // while the native rows showed it whole. At equal priority a child
        // piece of a lower OAM entry gets an order in front of the Draco's.
        // MOTHER3_WS_DRACO_CHILD=0: off.
        {
            static const bool child_on = [] { const char* e = std::getenv("MOTHER3_WS_DRACO_CHILD"); return !(e && *e == '0'); }();
            int dprio = 4, dorder = 127, doam = 128;
            for (const auto& p : pieces)
                if (p.kind == 0 && p.owner >= 0 && p.owner < 25 && p.oam >= 0 &&
                    m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) == 0x20D) {
                    dprio = std::min(dprio, p.priority);
                    dorder = std::min(dorder, p.order);
                    doam = std::min(doam, p.oam);
                }
            if (draco && child_on && dprio < 4 && dorder > 0) {
                for (auto& p : pieces) {
                    if (p.kind == 0 && p.owner >= 0 && p.owner < 25 && p.oam >= 0 && p.oam < doam &&
                        p.priority == dprio && p.order > dorder &&
                        m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) == 0x073)
                        p.order = dorder - 1;
                }
            }
        }
        if (fallen.any()) {
            std::vector<Piece> keep;
            keep.reserve(pieces.size());
            for (const auto& p : pieces) {
                if (p.kind == 2 && p.owner >= 0 && p.owner < 25 && fallen.test(std::size_t(p.owner))) {
                    if (p.oam >= 0 && !suppress_oam_.test(std::size_t(p.oam))) {
                        suppress_oam_.set(std::size_t(p.oam));
                        ++stats_.suppressed;
                    }
                    continue;
                }
                keep.push_back(p);
            }
            pieces.swap(keep);
        }
        // (round 23, slot 1; the user) The Draco throws
        // Fassad (0x011) from the clearing down-right at 2.5 x 1.25 px a frame;
        // the game stops him at 472,552, out of the native picture, so the
        // margin showed him lying on the treetops. From 16 px into the throw his
        // pieces take OBJ priority 3 (the trees are BG2, priority 2; the ground
        // BG3, priority 3: he passes behind the trees, over the ground), in the
        // native picture too; where the game stops him he flies on, his sideways
        // speed fading (7/8 a frame) and falling faster (+3/16 px a frame up to
        // 4 px), until he is below the output, and is no longer drawn while he
        // stays on that spot. MOTHER3_WS_DRACO=0: off.
        {
            auto& fl = fly_;
            int fid = -1;
            for (int i = 0; i < actor_count; ++i)
                if (draco && !actors[i].virt && m.u16(actors[i].o + 0x88) == 0x011) fid = actors[i].id;
            if (fid < 0 || fl.room != int(room) || (fl.id >= 0 && fl.id != fid)) {
                fl = Fly{};
                fl.room = int(room);
            }
            if (fid >= 0) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(fid);
                const int x16 = m.s16(o), y16 = m.s16(o + 2);
                const auto& fs = fallen_[std::size_t(fid)];
                const bool thrown = (fs[3] & 0x100) != 0;
                if (!repeat) {
                    const int sx = x16 - fl.x16, sy = y16 - fl.y16;
                    if (fl.id < 0) { fl.id = fid; fl.x16 = x16; fl.y16 = y16; }
                    if (!thrown) {
                        fl.on = fl.flying = fl.gone = false; fl.ox16 = fl.oy16 = 0;
                        fl.sx16 = x16; fl.sy16 = y16;
                    } else if (sx || sy) {
                        if (fl.flying || fl.gone) { fl.flying = fl.gone = false; fl.ox16 = fl.oy16 = 0; }   // moved again
                        fl.on = true;
                        fl.vx16 = sx; fl.vy16 = sy;
                    } else if (fl.on && !fl.gone) {
                        if (!fl.flying) {
                            fl.flying = true;
                            std::fprintf(stderr, "[mother3:obj] fly obj%d flies on from %d,%d (step %d,%d /16) frame=%u\n", fid,
                                         x16 >> 4, y16 >> 4, fl.vx16, fl.vy16, unsigned(frame_counter));
                        }
                        fl.ox16 += fl.vx16; fl.oy16 += fl.vy16;
                        fl.vx16 = fl.vx16 * 7 / 8;
                        fl.vy16 = std::min(fl.vy16 + 3, 64);
                    }
                    fl.x16 = x16; fl.y16 = y16;
                }
                if (fl.on) {
                    const bool behind = std::abs(x16 - fl.sx16) + std::abs(y16 - fl.sy16) >= 16 * 16;
                    const int ox = fl.ox16 >> 4, oy = fl.oy16 >> 4;
                    std::vector<Piece> keep;
                    keep.reserve(pieces.size());
                    int top = 1 << 20;
                    for (auto p : pieces) {
                        if (p.owner == fid && p.kind <= 2) {
                            if (p.oam >= 0 && !suppress_oam_.test(std::size_t(p.oam))) {
                                suppress_oam_.set(std::size_t(p.oam));
                                ++stats_.suppressed;
                            }
                            if (p.kind == 2 && fl.flying) continue;   // no shadow once off the game's way
                            if (fl.gone) continue;
                            p.x += ox; p.y += oy;
                            if (behind) p.priority = 3;
                            p.native = true; p.presented = true;
                            if (p.kind <= 1) top = std::min(top, p.y);
                        }
                        keep.push_back(p);
                    }
                    pieces.swap(keep);
                    if (fl.flying && !fl.gone && top >= top_ + height_ && !repeat) {
                        fl.gone = true;
                        std::fprintf(stderr, "[mother3:obj] fly obj%d out of the output (offset %d,%d) frame=%u\n", fid, ox, oy,
                                     unsigned(frame_counter));
                    }
                }
            }
        }
    }
    // (round 23, slot 2; the user) Room 88, end of
    // chapter 3: Kumatora (0x012) and Salsa (0x00B) walk straight down column
    // x 328 at 2 px a frame out of the bottom, through the Pigmasks' tank parked
    // at 312..375 x 485.. (kStayPinned; its top shows over the bottom bar). From y 456
    // on their way a copy walks it instead at their pace: down to y 478, right to
    // x 384, then down under the bar and out of the output (to y 576), drawn in the native picture too; the actor is not drawn
    // from then on while it stays on that column. MOTHER3_WS_DETOUR=0: off.
    {
        static const bool detour_on = [] { const char* e = std::getenv("MOTHER3_WS_DETOUR"); return !(e && *e == '0'); }();
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[i];
            auto& dr = detour_[std::size_t(a.id)];
            const unsigned spr = m.u16(a.o + 0x88);
            if (dr.on && (dr.room != int(room) || dr.sprite != spr)) dr = Detour{};
            if (a.virt || !detour_on) continue;
            const int ax = m.s16(a.o) >> 4, ay = m.s16(a.o + 2) >> 4;
            const unsigned anim = m.u8(a.o + 0x8B);
            if (!dr.on) {
                for (int r = 0; r < int(std::size(kDetours)); ++r) {
                    const auto& rt = kDetours[r];
                    if (rt.room != room || rt.sprite != spr || ax != rt.x || ay < rt.y || ay > rt.y + 16 || !(anim & 8)) continue;
                    dr = Detour{};
                    dr.on = true; dr.room = int(room); dr.sprite = spr; dr.route = r; dr.leg = 0;
                    dr.qx16 = m.s16(a.o); dr.qy16 = m.s16(a.o + 2);
                    dr.base = anim & ~7u; dr.anim = anim; dr.counter = m.u16(a.o + 0x92);
                    std::fprintf(stderr, "[mother3:obj] detour obj%d starts at %d,%d frame=%u\n", a.id, ax, ay, unsigned(frame_counter));
                    break;
                }
            }
            if (!dr.on) continue;
            const auto& rt = kDetours[dr.route];
            // released when the game puts the actor elsewhere (off its column, or back above the start)
            if (ax != rt.x || ay < rt.y - 4) {
                if (!(m.u8(a.o + 0xBC) & 1) && ax == rt.x) { /* hidden on its way: keep */ }
                else { dr = Detour{}; continue; }
            }
            if (!repeat && !dr.done) {
                if (dr.leg < rt.points) {
                    const int tx = rt.pt[dr.leg][0] * 16, ty = rt.pt[dr.leg][1] * 16;
                    const int sx = std::clamp(tx - dr.qx16, -int(rt.v16), int(rt.v16));
                    const int sy = std::clamp(ty - dr.qy16, -int(rt.v16), int(rt.v16));
                    dr.qx16 += sx; dr.qy16 += sy;
                    if (sx || sy) dr.anim = dr.base | facing(sx, sy);
                    if (dr.qx16 == tx && dr.qy16 == ty) ++dr.leg;
                } else {
                    dr.done = true;
                    std::fprintf(stderr, "[mother3:obj] detour obj%d out at %d,%d frame=%u\n", a.id, dr.qx16 >> 4, dr.qy16 >> 4,
                                 unsigned(frame_counter));
                }
            }
            tracks_[std::size_t(a.id)] = Track{};   // no continuity on it meanwhile
            auto& s = show[std::size_t(a.id)];
            s = Show{};
            s.active = true; s.route = true;
        }
    }
    // (round 38, slot 3) kPutEscorts (see the table): from the scene's first
    // frame a copy walks from the actor's spot at its pace, down (or up) to the
    // leader's row, and once the put actor walks past it, along under it on its
    // column (never ahead of it), in the native picture too. Its walk cycle runs
    // in the guest's phase (predicted from the frame the guest's cull test will
    // first pass, then read; a tick more or less a frame until it agrees). It
    // hands over on the frame the actor's entries show it on the copy's pixel,
    // pose and tick. The actor's OAM shows its RAM of the frame before: the copy
    // follows that. MOTHER3_WS_PUT_ESCORT=0: off.
    {
        static const bool escort_on = [] { const char* e = std::getenv("MOTHER3_WS_PUT_ESCORT"); return !(e && *e == '0'); }();
        constexpr int lag = 1;      // the actor's OAM shows its RAM of the frame before
        constexpr int tick_d = 0;   // the copy's tick = the guest's shown tick
        auto& es = escort_;
        const bool in_scene = m.u8(kGame) == 1;
        const std::uint32_t rscript = m.u32(kRoomScript);
        const unsigned rline = m.u16(kGame + 0x845C);
        auto find_actor = [&](int id) -> const Actor* {
            for (int i = 0; i < actor_count; ++i)
                if (actors[i].id == id && !actors[i].virt) return &actors[i];
            return nullptr;
        };
        if (!in_scene) es.latched = false;
        if (es.on) {
            const auto& pe = kPutEscorts[es.entry];
            const Actor* a = find_actor(es.id);
            const char* why = nullptr;
            if (!a || int(room) != pe.room || m.u16(a->o + 0x88) != pe.sprite) why = "gone";
            else if (!in_scene || rscript != pe.script || rline != pe.line) why = "scene over";
            else if (es.age > 600) why = "too long";
            else if (es.put && !repeat &&
                     (std::abs(m.s16(a->o) - es.px16) > 16 * 16 || std::abs(m.s16(a->o + 2) - es.py16) > 16 * 16))
                why = "put elsewhere";
            if (why) {
                std::fprintf(stderr, "[mother3:obj] escort obj%d dropped (%s) at %d,%d frame=%u\n", es.id, why, es.qx16 >> 4,
                             es.qy16 >> 4, unsigned(frame_counter));
                if (es.id >= 0) tracks_[std::size_t(es.id)] = Track{};
                es = Escort{};
                es.latched = in_scene;
            }
        }
        if (!es.on && !es.latched && escort_on && in_scene && !repeat) {
            for (int e = 0; e < int(std::size(kPutEscorts)) && !es.on; ++e) {
                const auto& pe = kPutEscorts[e];
                if (int(room) != pe.room || rscript != pe.script || rline != pe.line) continue;
                for (int i = 0; i < actor_count; ++i) {
                    const auto& a = actors[i];
                    if (a.virt || a.id < 0 || a.id >= 25 || m.u16(a.o + 0x88) != pe.sprite) continue;
                    const int ax16 = m.s16(a.o), ay16 = m.s16(a.o + 2);
                    if (std::abs(ax16 - pe.home_x * 16) > 16 || std::abs(ay16 - pe.home_y * 16) > 16) continue;
                    if (body[std::size_t(a.id)].seen) continue;
                    const auto& t = tracks_[std::size_t(a.id)];
                    es = Escort{};
                    es.on = true; es.room = int(room); es.entry = e; es.id = a.id;
                    if (t.valid && t.mode == Track::kConverge) {
                        // (it was walking back to its spot: on from where it was drawn)
                        es.qx16 = t.qx16; es.qy16 = t.qy16; es.anim = t.q_anim; es.counter = t.q_counter;
                    } else {
                        es.qx16 = ax16; es.qy16 = ay16; es.anim = m.u8(a.o + 0x8B); es.counter = 0;
                    }
                    // it sets off (or turns round): its walk starts in the guest's phase
                    es.fresh = true;
                    es.px16 = ax16; es.py16 = ay16;
                    es.pc8 = m.u8(a.o + 0xC8); es.pcounter = m.u16(a.o + 0x92); es.panim = m.u8(a.o + 0x8B);
                    std::fprintf(stderr, "[mother3:obj] escort obj%d starts at %d,%d (%s, row %d) frame=%u\n", a.id,
                                 es.qx16 >> 4, es.qy16 >> 4, (t.valid && t.mode == Track::kConverge) ? "its walk back" : "its spot", m.s16(kObjects + 2) >> 4,
                                 unsigned(frame_counter));
                    break;
                }
            }
        }
        if (es.on) {
            const auto& pe = kPutEscorts[es.entry];
            const Actor* a = find_actor(es.id);
            const int cyc = int(pe.cycle);
            bool hand = false;
            if (!repeat) {
                const int ax16 = m.s16(a->o), ay16 = m.s16(a->o + 2);
                const unsigned rc8 = m.u8(a->o + 0xC8), rctr = m.u16(a->o + 0x92), ranim = m.u8(a->o + 0x8B);
                ++es.age;
                if (!es.put && (std::abs(ax16 - pe.home_x * 16) > 16 || std::abs(ay16 - pe.home_y * 16) > 16)) {
                    es.put = true;
                    std::fprintf(stderr, "[mother3:obj] escort obj%d: the actor is put on %d,%d (copy at %d,%d) frame=%u\n", es.id,
                                 ax16 >> 4, ay16 >> 4, es.qx16 >> 4, es.qy16 >> 4, unsigned(frame_counter));
                }
                if (es.put) ++es.put_age;
                // what the actor's entries show on this frame
                const int sx16 = lag ? es.px16 : ax16, sy16 = lag ? es.py16 : ay16;
                const unsigned sc8 = lag ? es.pc8 : rc8, sctr = lag ? es.pcounter : rctr, sanim = lag ? es.panim : ranim;
                const bool shown_put = es.put && es.put_age > lag;
                const int ty = shown_put ? sy16 : m.s16(kObjects + 2);   // the leader's row until then
                int sx = 0;
                if (shown_put) {
                    // once the actor has walked onto (or past) the copy's column the
                    // copy keeps to its column exactly (the guest's own steps)
                    const int dx = sx16 - es.qx16;
                    if (!es.lock && dx * pe.walk_sx >= 0 && std::abs(dx) <= 2 * int(pe.v16)) es.lock = true;
                    sx = es.lock ? dx : pe.walk_sx < 0 ? std::clamp(dx, -int(pe.v16), 0) : std::clamp(dx, 0, int(pe.v16));
                }
                const int sy = std::clamp(ty - es.qy16, -int(pe.v16), int(pe.v16));
                es.qx16 += sx; es.qy16 += sy;
                const bool moving = sx || sy;
                // its facing from where it heads (a frame the guest's step
                // skips must not turn it)
                if (moving) es.anim = 8u | (es.lock ? facing(int(pe.walk_sx) * 16, sy) : facing(sx, sy));
                // on the leader's row before the actor shows on its way: it
                // stands there facing the way it came (not frozen mid-step), and
                // sets off again in the guest's phase
                if (!moving && !shown_put) { es.anim &= 7u; es.fresh = true; }
                // The tick the actor's entries show (or will show) on this frame:
                // read once it is drawn; before, from the frame its cull test
                // first passes (its RAM counter is 1 there, 0 while culled).
                const int w = m.u16(a->o + 0x14), h = m.u16(a->o + 0x16);
                int want = 0;
                if (!(sc8 & 0x80)) {
                    want = int(sctr) + tick_d;
                } else {
                    const int step = int(pe.walk_sx) * int(pe.v16);
                    int k0 = 0, x16 = ax16, y16 = ay16;   // frames until the put (0 once put), from where
                    if (!es.put) {
                        k0 = std::max(0, int(pe.put_lag) - es.age + 1);
                        x16 = m.s16(kObjects) + pe.put_dx16;
                        y16 = m.s16(kObjects + 2);
                    }
                    int k = 0;
                    while (k < 600 && !guest_cull_visible((x16 + k * step) >> 4, y16 >> 4, w, h, cam_x, cam_y)) ++k;
                    k += k0;
                    want = 1 - k - lag + tick_d;   // its RAM counter is 1 on frame now + k
                }
                want = ((want % cyc) + cyc) % cyc;
                if (es.fresh) {
                    es.counter = unsigned(want);
                    es.fresh = false;
                } else if (moving && !anim_frozen) {
                    const int diff = ((want - int(es.counter) - 1) % cyc + cyc) % cyc;
                    const int ticks = diff == 0 ? 1 : diff <= cyc / 2 ? 2 : 0;
                    es.counter = unsigned((int(es.counter) + ticks) % cyc);
                }
                if (debug)
                    std::fprintf(stderr, "[mother3:obj] escort obj%d at %d.%02d,%d.%02d anim %u tick %u (want %d) shown %d.%02d,%d c8 %02x frame=%u\n",
                                 es.id, es.qx16 >> 4, (es.qx16 & 15) * 100 / 16, es.qy16 >> 4, (es.qy16 & 15) * 100 / 16, es.anim,
                                 es.counter, want, sx16 >> 4, (sx16 & 15) * 100 / 16, sy16 >> 4, sc8, unsigned(frame_counter));
                hand = shown_put && !(sc8 & 0x80) && es.qy16 == sy16 && (es.qx16 >> 4) == (sx16 >> 4) && es.anim == sanim &&
                       int(es.counter) == ((int(sctr) + tick_d) % cyc + cyc) % cyc;
                es.px16 = ax16; es.py16 = ay16; es.pc8 = rc8; es.pcounter = rctr; es.panim = ranim;
            }
            if (hand) {
                std::fprintf(stderr, "[mother3:obj] escort obj%d hands over at %d,%d (anim %u tick %u) frame=%u\n", es.id,
                             es.qx16 >> 4, es.qy16 >> 4, es.anim, es.counter, unsigned(frame_counter));
                tracks_[std::size_t(es.id)] = Track{};
                es = Escort{};
                es.latched = true;
            } else {
                tracks_[std::size_t(es.id)] = Track{};   // owned: no continuity or guard copy meanwhile
                guards_[std::size_t(es.id)] = Guard{};
                auto& s = show[std::size_t(es.id)];
                s = Show{};
                s.active = true; s.escort = true;
            }
        }
    }
    // (round 25, slot 2; the user) A walker only
    // the margins show that stops: its walk pose is kept one more frame. The
    // game stands an actor for one frame before it hides it at the end of a
    // walk (room 37's man at 744,367), and the guard's exit copy then walks on:
    // the one standing frame between two walking ones was a hop. When it stays,
    // its stop shows one frame later. MOTHER3_WS_STOP_HOLD=0: off.
    {
        static const bool stop_hold = [] { const char* e = std::getenv("MOTHER3_WS_STOP_HOLD"); return !(e && *e == '0'); }();
        for (int i = 0; i < actor_count && !repeat; ++i) {
            const auto& a = actors[i];
            if (a.virt || a.id < 0 || a.id >= 25) continue;
            auto& lw = last_walk_[std::size_t(a.id)];
            auto& s = show[std::size_t(a.id)];
            const int x16 = m.s16(a.o), y16 = m.s16(a.o + 2);
            const unsigned anim = m.u8(a.o + 0x8B);
            if (s.active) { lw.ok = false; continue; }
            if (anim & 8) {
                lw.ok = true; lw.held = false; lw.anim = static_cast<std::uint8_t>(anim);
                lw.counter = anim_[std::size_t(a.id)].counter; lw.x16 = x16; lw.y16 = y16;
                lw.frame = std::uint32_t(frame_counter);
                continue;
            }
            // (the game's last step can land on the frame it stands: the man went
            // 744.5 -> 744.0 at f2015; a walk step away still counts)
            // (not the party, slots 0-4: Boney's stop at the right margin of room
            // 41 was held in a walk frame that jumped 4 px)
            if (stop_hold && script && a.id >= 5 && lw.ok && !lw.held && lw.frame + 1 == std::uint32_t(frame_counter) &&
                (lw.anim & 7u) == anim && std::abs(x16 - lw.x16) <= kGuardWalkStep16 &&
                std::abs(y16 - lw.y16) <= kGuardWalkStep16 && body[std::size_t(a.id)].any &&
                !body[std::size_t(a.id)].seen) {
                s = Show{};
                s.active = true; s.pose = true; s.anim = lw.anim;
                s.counter = lw.counter;   // lw.counter is already the next tick to draw
                lw.held = true; lw.counter = static_cast<std::uint16_t>(s.counter + 1u);
                lw.frame = std::uint32_t(frame_counter);
            } else {
                lw.ok = false;
            }
        }
    }
    // Replace the real pieces of presented actors by their presented copy.
    {
        bool any = false;
        for (const auto& s : show) any = any || s.active;
        if (any) {
            std::vector<Piece> keep;
            keep.reserve(pieces.size());
            for (const auto& p : pieces) {
                if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && show[std::size_t(p.owner)].active) {
                    if (p.oam >= 0 && !suppress_oam_.test(std::size_t(p.oam))) {
                        suppress_oam_.set(std::size_t(p.oam));
                        ++stats_.suppressed;
                    }
                    continue;
                }
                keep.push_back(p);
            }
            pieces.swap(keep);
            // An effect sprite the game draws on a presented actor (sweat
            // drops, a dust puff: OBJ bound to no actor, gift box or HUD,
            // palette < 12, overlapping the actor's real body box) stays at
            // the real spot; when it is natively unseen too (only outside the
            // native rect or under covered rows, behind BG0), it is left out
            // with the actor instead of hanging where the actor stopped.
            for (int k = 0; k < 128; ++k) {
                if (world_oam_.test(std::size_t(k)) || suppress_oam_.test(std::size_t(k))) continue;
                const auto* e = m.oam + k * 8;
                const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || ((a0 >> 10) & 3) >= 2 || (a0 >> 14) >= 3) continue;
                if ((a2 >> 12) >= 12) continue;
                const int w = kW[a0 >> 14][a1 >> 14], h = kH[a0 >> 14][a1 >> 14], prio = int((a2 >> 10) & 3);
                for (int id = 0; id < 25; ++id) {
                    if (!show[std::size_t(id)].active) continue;
                    const auto& b = body[std::size_t(id)];
                    const int x = unwrap(int(a1 & 511), (b.x0 + b.x1) / 2, 512), y = unwrap(int(a0 & 255), (b.y0 + b.y1) / 2, 256);
                    if (x + w <= b.x0 - 8 || x >= b.x1 + 8 || y + h <= b.y0 - 8 || y >= b.y1 + 8) continue;
                    if (box_seen(x, y, x + w, y + h, prio)) break;
                    suppress_oam_.set(std::size_t(k));
                    ++stats_.suppressed;
                    break;
                }
            }
            for (int i = 0; i < actor_count; ++i) {
                const auto& a = actors[i];
                auto& t = tracks_[std::size_t(a.id)];
                auto& s = show[std::size_t(a.id)];
                if (!s.active) continue;
                if (s.route) {
                    // (round 23, slot 2) kDetours: the copy on its own way, in
                    // the native picture too; nothing once it is out.
                    auto& dr = detour_[std::size_t(a.id)];
                    if (dr.done) { ++stats_.hidden; continue; }
                    RomFrame f;
                    unsigned next = dr.counter;
                    if (const char* why = rom_frame(a, dr.anim, dr.counter, &next, &f, (dr.anim & 8) != 0)) {
                        if (debug)
                            std::fprintf(stderr, "[mother3:obj] detour obj%d copy not drawn: anim %u (%s) frame=%u\n", a.id,
                                         dr.anim, why, unsigned(frame_counter));
                        ++stats_.hidden;
                        continue;
                    }
                    if (next == dr.counter && !anim_frozen) next = dr.counter + 1u;
                    if (!repeat) dr.counter = next;
                    ActorPriority prio = a.prio;
                    ActorPriority replica;
                    if (guest_priority(m, a.o, dr.qx16, dr.qy16, &replica, true)) prio = replica;
                    int gx = ((dr.qx16 + m.s16(a.o + 4)) >> 4) - cam_x + shake_x;
                    int gy = ((dr.qy16 + m.s16(a.o + 6) + m.s16(a.o + 0xB6)) >> 4) - cam_y + shake_y;
                    const int shadow_dy = a.shadow_y - a.sy;
                    wrap_room(gx, gy);
                    const std::size_t first = pieces.size();
                    push_rom(i, f, gx + delta_x, gy + delta_y, prio, pieces);
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].order = copy_order(i, dr.qy16);
                    copy_drawn(i, dr.qx16, dr.qy16);
                    push_shadow(i, gx + delta_x, gy + shadow_dy + delta_y, prio, false);
                    for (std::size_t k = first; k < pieces.size(); ++k) { pieces[k].presented = true; pieces[k].native = true; }
                    continue;
                }
                if (s.escort) {
                    // (round 38, slot 3) kPutEscorts: the copy on its walk, in the
                    // native picture too (its tick is stepped with its walk).
                    const auto& es = escort_;
                    RomFrame f;
                    unsigned next = es.counter;
                    if (const char* why = rom_frame(a, es.anim, es.counter, &next, &f, (es.anim & 8) != 0)) {
                        if (debug)
                            std::fprintf(stderr, "[mother3:obj] escort obj%d copy not drawn: anim %u (%s) frame=%u\n", a.id,
                                         es.anim, why, unsigned(frame_counter));
                        ++stats_.hidden;
                        continue;
                    }
                    ActorPriority prio = a.prio;
                    ActorPriority replica;
                    if (guest_priority(m, a.o, es.qx16, es.qy16, &replica, true)) prio = replica;
                    int gx = ((es.qx16 + m.s16(a.o + 4)) >> 4) - cam_x + shake_x;
                    int gy = ((es.qy16 + m.s16(a.o + 6) + m.s16(a.o + 0xB6)) >> 4) - cam_y + shake_y;
                    const int shadow_dy = a.shadow_y - a.sy;
                    wrap_room(gx, gy);
                    const std::size_t first = pieces.size();
                    push_rom(i, f, gx + delta_x, gy + delta_y, prio, pieces);
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].order = copy_order(i, es.qy16);
                    copy_drawn(i, es.qx16, es.qy16);
                    push_shadow(i, gx + delta_x, gy + shadow_dy + delta_y, prio, false);
                    for (std::size_t k = first; k < pieces.size(); ++k) { pieces[k].presented = true; pieces[k].native = true; }
                    continue;
                }
                if (s.restage) {
                    // (round 28, slot 6) kRestageWalks: the walker, in the margins
                    // only (its way never reaches the natively shown rows).
                    auto& rs = restage_[std::size_t(a.id)];
                    RomFrame f;
                    unsigned next = rs.counter;
                    if (const char* why = rom_frame(a, rs.anim, rs.counter, &next, &f, (rs.anim & 8) != 0)) {
                        if (debug)
                            std::fprintf(stderr, "[mother3:obj] restage obj%d walker not drawn: anim %u (%s) frame=%u\n", a.id,
                                         rs.anim, why, unsigned(frame_counter));
                        ++stats_.hidden;
                        continue;
                    }
                    if (next == rs.counter && !anim_frozen && (rs.anim & 8)) next = rs.counter + 1u;
                    if (!repeat) rs.counter = next;
                    ActorPriority prio = a.prio;
                    ActorPriority replica;
                    if (guest_priority(m, a.o, rs.qx16, rs.qy16, &replica, true)) prio = replica;
                    int gx = ((rs.qx16 + m.s16(a.o + 4)) >> 4) - cam_x + shake_x;
                    int gy = ((rs.qy16 + m.s16(a.o + 6) + m.s16(a.o + 0xB6)) >> 4) - cam_y + shake_y;
                    const int shadow_dy = a.shadow_y - a.sy;
                    wrap_room(gx, gy);
                    const std::size_t first = pieces.size();
                    push_rom(i, f, gx + delta_x, gy + delta_y, prio, pieces);
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].order = copy_order(i, rs.qy16);
                    copy_drawn(i, rs.qx16, rs.qy16);
                    push_shadow(i, gx + delta_x, gy + shadow_dy + delta_y, prio, false);
                    // (round 28b: the user lets them arrive after the native picture
                    // shows their spot: the walker is drawn there too, the actor's
                    // hardware entries left out meanwhile)
                    for (std::size_t k = first; k < pieces.size(); ++k) { pieces[k].presented = true; pieces[k].native = true; }
                    continue;
                }
                if (s.stand) {
                    // (round 21, slot 4) the stand-in: its own walk on the
                    // actor's way, in the native picture too.
                    StandIn* const sp = stand_in_of(a.id);
                    if (!sp) { ++stats_.hidden; continue; }
                    auto& si = *sp;
                    RomFrame f;
                    unsigned next = si.counter;
                    const auto& srt = kStandIns[si.route];
                    const bool walking = si.leg < srt.points || (srt.lead && si.wait <= kStandInStepWait);
                    const unsigned anim = walking ? (srt.walk_anim != 0xFF ? srt.walk_anim : si.anim)
                                                  : (srt.stand_anim != 0xFF ? srt.stand_anim : (si.anim & 7u));
                    if (rom_frame(a, anim, si.counter, &next, &f, (anim & 8) != 0)) {
                        ++stats_.hidden;
                        continue;
                    }
                    if (next == si.counter && !anim_frozen && walking) next = si.counter + 1u;
                    // (hurry) more ticks per frame while it is faster than its pace
                    for (int k = 1; k < si.xticks && walking && !anim_frozen; ++k) {
                        RomFrame skip;
                        unsigned after = next;
                        if (rom_frame(a, anim, next, &after, &skip, true)) break;
                        if (after == next) after = next + 1u;
                        next = after;
                    }
                    if (!repeat) si.counter = next;
                    ActorPriority prio = a.prio;
                    ActorPriority replica;
                    if (guest_priority(m, a.o, si.qx16, si.qy16, &replica, true)) prio = replica;
                    int gx = ((si.qx16 + m.s16(a.o + 4)) >> 4) - cam_x + shake_x;
                    int gy = ((si.qy16 + m.s16(a.o + 6) + m.s16(a.o + 0xB6)) >> 4) - cam_y + shake_y;
                    const int shadow_dy = a.shadow_y - a.sy;
                    wrap_room(gx, gy);
                    const std::size_t first = pieces.size();
                    push_rom(i, f, gx + delta_x, gy + delta_y, prio, pieces);
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].order = copy_order(i, si.qy16);
                    copy_drawn(i, si.qx16, si.qy16);
                    push_shadow(i, gx + delta_x, gy + shadow_dy + delta_y, prio, false);
                    for (std::size_t k = first; k < pieces.size(); ++k) {
                        pieces[k].presented = true; pieces[k].native = true;
                        pieces[k].edge = srt.left_edge;
                        pieces[k].edge_ox = shake_x + delta_x - cam_x; pieces[k].edge_oy = shake_y + delta_y - cam_y;
                    }
                    continue;
                }
                if (s.pose) {
                    RomFrame f;
                    unsigned next = s.counter;
                    if (rom_frame(a, s.anim, s.counter, &next, &f, (s.anim & 8) != 0)) {
                        ++stats_.hidden;
                        continue;
                    }
                    const std::size_t first = pieces.size();
                    push_rom(i, f, a.sx + delta_x, a.sy + delta_y, a.prio, pieces);
                    if (s.anchor && pieces.size() > first) {
                        // (round 23) the held flight pose at its last shown place
                        int x0 = 1 << 20, y0 = 1 << 20;
                        for (std::size_t k = first; k < pieces.size(); ++k) { x0 = std::min(x0, pieces[k].x); y0 = std::min(y0, pieces[k].y); }
                        for (std::size_t k = first; k < pieces.size(); ++k) { pieces[k].x += s.dx - x0; pieces[k].y += s.dy - y0; }
                    }
                    if (!s.no_shadow) push_shadow(i, a.sx + delta_x, a.shadow_y + delta_y, a.prio, false);
                    for (std::size_t k = first; k < pieces.size(); ++k) {
                        pieces[k].presented = true;
                        if (s.native) pieces[k].native = true;
                    }
                    continue;
                }
                if (s.guard) {
                    // Continuity guard copy: its own walk, the map priority
                    // under its feet.
                    auto& g = guards_[std::size_t(a.id)];
                    if (g.kind == Guard::kHold || (g.kind == Guard::kTravel && !g.vis)) {   // held out of view
                        ++stats_.hidden;
                        continue;
                    }
                    RomFrame f;
                    unsigned next = g.counter;
                    if (const char* why = rom_frame(a, g.anim, g.counter, &next, &f, (g.anim & 8) != 0)) {
                        if (debug)
                            std::fprintf(stderr, "[mother3:obj] guard obj%d copy not drawn: anim %u (%s)\n", a.id,
                                         unsigned(g.anim), why);
                        ++stats_.hidden;
                        continue;
                    }
                    if (next == g.counter && !anim_frozen) next = g.counter + 1u;
                    if (g.stood > 0 && (g.anim & 8)) next = g.counter;   // held stride (see "stood")
                    // (round 19) steered toward the guest's walk cycle (phase_k): one
                    // tick ahead or held on every third frame, so the actor the guest
                    // animates later goes on from the same place in the cycle
                    if (g.kind == Guard::kTravel && g.phase_k >= 0 && (g.anim & 8) && !g.stood && !anim_frozen &&
                        frame_counter % 3 == 0) {
                        AnimSeq sq;
                        if (anim_seq(m, m.u16(a.o + 0x88), anim_bank(m, a.o, g.anim), g.anim, &sq) && sq.total >= 2) {
                            const unsigned T = sq.total;
                            const unsigned target = (unsigned(g.phase_base) + T * 64u - unsigned(g.phase_k) % T) % T;
                            const unsigned d = (target + T - g.counter % T) % T;
                            if (debug)
                                std::fprintf(stderr, "[mother3:obj] steer copy obj%d k %d target %u cur %u d %u frame=%u\n", a.id,
                                             g.phase_k, target, g.counter % T, d, unsigned(frame_counter));
                            if (d) next = d <= T / 2 ? next + 1u : g.counter;
                        }
                    }
                    g.counter = static_cast<std::uint16_t>(next);
                    ActorPriority prio = a.prio;
                    ActorPriority replica;
                    if (guest_priority(m, a.o, g.qx16, g.qy16, &replica, true)) prio = replica;
                    // The copy's own screen place, wrapped on its own: in a
                    // looping room the actor's (a.sx) may wrap differently
                    // (room 69: Lucas put to x 1655, his walk-out copy at 288
                    // was drawn a room width away, round 16).
                    int gx = ((g.qx16 + m.s16(a.o + 4)) >> 4) - cam_x + shake_x;
                    int gy = ((g.qy16 + m.s16(a.o + 6) + m.s16(a.o + 0xB6)) >> 4) - cam_y + shake_y;
                    const int shadow_dy = a.shadow_y - a.sy;
                    wrap_room(gx, gy);
                    const std::size_t first = pieces.size();
                    push_rom(i, f, gx + delta_x, gy + delta_y, prio, pieces);
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].order = copy_order(i, g.qy16);
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].presented = true;
                    copy_drawn(i, g.qx16, g.qy16);
                    const std::size_t shadow_first = pieces.size();
                    push_shadow(i, gx + delta_x, gy + shadow_dy + delta_y, prio, false);
                    for (std::size_t k = shadow_first; k < pieces.size(); ++k) pieces[k].presented = true;
                    if ((g.kind == Guard::kTravel && g.native_walk) || (g.kind == Guard::kExit && g.native_exit))
                        for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].native = true;
                    if (g.kind == Guard::kExit)
                        if (const FrontEdge* fe = front_edge(room, m.u16(a.o + 0x88)))
                            for (std::size_t k = first; k < pieces.size(); ++k) {
                                pieces[k].front = fe; pieces[k].front_ox = -cam_x; pieces[k].front_oy = -cam_y;
                            }
                    ++stats_.guarded;
                    continue;
                }
                // An exit copy that has left the output stays out of it (even
                // if the camera turns back) until it is released.
                if (t.mode == Track::kExit && t.hidden) { ++stats_.hidden; continue; }
                RomFrame f;
                unsigned next = t.q_counter;
                const char* why = rom_frame(a, t.q_anim, t.q_counter, &next, &f, (t.q_anim & 8) != 0);
                if (why) {   // the presented animation cannot be drawn: keep it out of the margins
                    t.hidden = true;
                    ++stats_.hidden;
                    continue;
                }
                // (round 25, slot 8) a walker slower than 1 px per frame changes
                // its pose on the frames it steps, as the game does: a pose change
                // on a frame between two steps bobbed the copy up 1 px for that
                // frame once a cycle (Bronson). Such a change waits one frame and
                // the tick is made up the frame after. MOTHER3_WS_EXIT_POSE_STEP=0: off.
                {
                    static const bool pose_step = env_on("MOTHER3_WS_EXIT_POSE_STEP");
                    const int px = t.qx16 >> 4, py = t.qy16 >> 4;
                    const bool slow = std::max(std::abs(t.ovx), std::abs(t.ovy)) < 16 && t.xmult <= 1;
                    const bool stepped = px != t.pose_px || py != t.pose_py;
                    if (pose_step && t.mode == Track::kExit && slow && !anim_frozen && !repeat) {
                        if (!stepped && t.pose_frame && f.frame != t.pose_frame) {
                            RomFrame f0;
                            unsigned n0 = t.pose_counter;
                            if (!rom_frame(a, t.q_anim, t.pose_counter, &n0, &f0, (t.q_anim & 8) != 0)) {
                                f = f0;          // the frame before's pose once more
                                t.pose_owe = 1;  // its tick is made up on the next step
                            }
                        } else if (t.pose_owe && stepped) {
                            unsigned extra = next;
                            RomFrame skip;
                            if (!rom_frame(a, t.q_anim, next, &extra, &skip, (t.q_anim & 8) != 0) && extra != next) next = extra;
                            t.pose_owe = 0;
                        }
                    }
                    if (!repeat) {
                        t.pose_px = px; t.pose_py = py;
                        if (f.frame != t.pose_frame) t.pose_counter = static_cast<std::uint16_t>(t.q_counter);
                        t.pose_frame = f.frame;
                    }
                }
                // An exit copy keeps its run's animation going: at the run's
                // own speed when the actor's animation is stopped now (slot1:
                // Boney's copy stood in one pose while it slid on), and
                // stepped xmult times per frame while it dashes off.
                if (t.mode == Track::kExit && dash_on && !anim_frozen) {
                    if (next == t.q_counter && t.run_aspeed > 0 && t.run_aspeed <= 4) next = t.q_counter + unsigned(t.run_aspeed);
                    for (unsigned k = 1; k < t.xmult; ++k) {
                        RomFrame skip;
                        unsigned after = next;
                        if (rom_frame(a, t.q_anim, next, &after, &skip, (t.q_anim & 8) != 0)) break;
                        if (after == next && t.run_aspeed > 0 && t.run_aspeed <= 4) after = next + unsigned(t.run_aspeed);
                        next = after;
                    }
                }
                t.q_counter = static_cast<std::uint16_t>(next);
                // Priority of the map cell under the copy's feet, as the guest
                // would store it there. An exit copy follows the map even when
                // the script fixed the actor's priority (sub_0802F2CC, +0xC7
                // bit0): the fixed value belongs to the scripted walk, which
                // ended where the copy took over, and the guest never draws the
                // actor on the copy's path (user bug K3, slot3: a Pigmask the
                // script runs left with a fixed priority 2 stayed in front of
                // the tree its copy walks behind, unlike the moose and the other
                // Pigmask). A converge copy hands back to the real actor, so it
                // keeps a fixed priority.
                ActorPriority prio = a.prio;
                ActorPriority replica;
                if (guest_priority(m, a.o, t.qx16, t.qy16, &replica, t.mode == Track::kExit)) prio = replica;
                // (round 36) an exit copy of a rider: capped like its leaving pixels (ride_cap)
                if (t.mode == Track::kExit) {
                    const unsigned c = unsigned(ride_cap[std::size_t(a.id)]);
                    prio.b8 = std::min(prio.b8, c); prio.b9 = std::min(prio.b9, c); prio.ba = std::min(prio.ba, c);
                }
                const std::size_t first = pieces.size();
                push_rom(i, f, a.sx + delta_x + s.dx, a.sy + delta_y + s.dy, prio, pieces);
                for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].presented = true;
                copy_drawn(i, t.qx16, t.qy16);
                bool inside = false;
                // (round 20) none of it on the output rows the letterbox bars
                // leave visible (behind a bar): for keep-gone (section 1)
                bool on_rows = false;
                int bar = 0;
                {
                    int ct = 0, cb = 0;
                    while (ct < 160 && cover.rows.test(std::size_t(ct))) ++ct;
                    while (cb < 160 && cover.rows.test(std::size_t(159 - cb))) ++cb;
                    if (ct && cb && ct + cb < 160 && ct <= 40) bar = ct;
                }
                for (std::size_t k = first; k < pieces.size(); ++k) {
                    const auto& p = pieces[k];
                    inside = inside || in_output(p.x, p.y, p.x + kW[p.shape][p.size], p.y + kH[p.shape][p.size]);
                    on_rows = on_rows || (p.y + kH[p.shape][p.size] > top_ + bar && p.y < top_ + height_ - bar &&
                                          p.x + kW[p.shape][p.size] > left_ && p.x < left_ + width_);
                }
                t.behind_bar = t.mode == Track::kExit && inside && !on_rows;
                if (!inside) {
                    pieces.resize(first);
                    if (!t.hidden && t.mode != Track::kEnter)
                        std::fprintf(stderr, "[mother3:obj] continuity obj%d left the output frame=%u\n", a.id,
                                     unsigned(frame_counter));
                    t.hidden = true;
                    ++stats_.hidden;
                    continue;
                }
                if (t.hidden && t.mode == Track::kEnter)
                    std::fprintf(stderr, "[mother3:obj] continuity obj%d entrance: walks into the output frame=%u\n", a.id,
                                 unsigned(frame_counter));
                t.hidden = false;
                const std::size_t shadow_first = pieces.size();
                push_shadow(i, a.sx + delta_x + s.dx, a.shadow_y + delta_y + s.dy, prio, false);
                for (std::size_t k = shadow_first; k < pieces.size(); ++k) pieces[k].presented = true;
                // (round 21, slot 2) a door exit whose actor the game already
                // cleared (the ghost): nothing of it is in the native picture, so
                // the copy is drawn there too when the player walks the camera
                // onto it (MOTHER3_WS_DOOR_NATIVE=0: off).
                {
                    static const bool door_native = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_NATIVE"); return !(e && *e == '0'); }();
                    if (door_native && t.mode == Track::kExit && ghost_ids_.test(std::size_t(a.id)) &&
                        door_exit(room, m.u16(a.o + 0x88), t.qx16, t.qy16))
                        for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].native = true;
                }
                // (round 25, slot 8) a kGoneForGood native exit copy whose actor
                // the game hid: drawn in the native picture too, so the bottom
                // bar lifting at the scene's end does not wipe it row by row
                if (t.mode == Track::kExit && a.vanish && gone_native(room, m.u16(a.o + 0x88)))
                    for (std::size_t k = first; k < pieces.size(); ++k) pieces[k].native = true;
                // (round 33, slot 5) an edge exit: the game put the actor away, the
                // native picture no longer has it, so the copy's part still inside
                // the native rect is drawn there too (no cut at the edge)
                if (t.mode != Track::kExit) t.edge_exit = false;
                if (t.mode == Track::kExit && t.edge_exit)
                    for (std::size_t k = first; k < pieces.size(); ++k) { pieces[k].native = true; pieces[k].fade_hold = true; }
                // (round 51; the user) a walk over that sets
                // off on the old spot across the native edge (wp_leave): the same.
                // Room 17: Jackie walks left and the script puts him at 408,808
                // while half of him is still inside the native edge; the walk went
                // on with that half missing for 16 frames. MOTHER3_WS_LEAVE_NATIVE=0: old.
                static const bool leave_native = [] { const char* e = std::getenv("MOTHER3_WS_LEAVE_NATIVE"); return !(e && *e == '0'); }();
                if (leave_native && t.mode == Track::kConverge && t.wp_leave)
                    for (std::size_t k = first; k < pieces.size(); ++k) { pieces[k].native = true; pieces[k].fade_hold = true; }
                if (t.mode == Track::kExit) ++stats_.continued;
                else if (t.mode == Track::kEnter) ++stats_.entering;
                else ++stats_.converging;
            }
        }
        for (int i = 0; i < actor_count; ++i) {
            auto& t = tracks_[std::size_t(actors[i].id)];
            if (t.mode != Track::kNone) t.shown = !t.hidden;
        }
    }

    // ---- effect sprites on a visible actor (round 6, user report F1)
    // An emote balloon the game draws over a visible actor's head is an OBJ
    // entry bound to no actor (its tiles are not in the actor's VRAM slot):
    // slot8, room 8, the tall man's "..." balloon, 16x16 tile 0x30C palette 2
    // at OAM y 222, 34 px above the native top (his hat pieces at -14/-6).
    // Hardware OBJ is clipped to the native rect, so the rows above the
    // picture never showed it until the camera brought it inside. Such an
    // entry (normal mode, not affine, palette < 12, not bound, not left out)
    // is placed against the visible actor whose body it sits on: Y and X are
    // unwrapped around that body (the actor's real position decides, no wrap
    // guess); it must overlap the body's columns (+-8 px) and lie in the
    // upper half of the body or at most 48 px above it. It is then drawn
    // outside the native rect like the actor's own pieces (in front of it:
    // the guest emits it before the body). Entries near no visible actor
    // stay clipped, so a parked sprite never shows. MOTHER3_WS_OBJ_EFFECTS=0
    // turns this off.
    static const bool effects_on = env_on("MOTHER3_WS_OBJ_EFFECTS");
    if (effects_on) {
        for (int k = 0; k < 128; ++k) {
            if (world_oam_.test(std::size_t(k)) || suppress_oam_.test(std::size_t(k))) continue;
            const auto* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || ((a0 >> 10) & 3) >= 2 || (a0 >> 14) >= 3) continue;
            if ((a2 >> 12) >= 12) continue;
            // (round 25, slot 9) the pause dropdown's money ("PD", its digits)
            // is HUD (HudView), never an actor's balloon: while the strip
            // slides in or out it sits wholly above the picture and was drawn
            // on the head of an actor at the picture's top (room 75's statue),
            // in the top margin.
            if (hud_dropdown_money_obj(m, k)) continue;
            const int w = kW[a0 >> 14][a1 >> 14], h = kH[a0 >> 14][a1 >> 14];
            for (int i = 0; i < actor_count; ++i) {
                const auto& a = actors[i];
                if (a.culled || a.unbound || show[std::size_t(a.id)].active) continue;
                const auto& b = body[std::size_t(a.id)];
                if (!b.any) continue;
                const int x = unwrap(int(a1 & 511), (b.x0 + b.x1) / 2, 512);
                const int y = unwrap(int(a0 & 255), (b.y0 + b.y1) / 2, 256);
                if (x + w <= b.x0 - 8 || x >= b.x1 + 8) continue;
                if (y < b.y0 - 48 || y + h > (b.y0 + b.y1) / 2) continue;
                if (x >= 0 && x + w <= 240 && y >= 0 && y + h <= 160) break;   // all native: hardware
                // Kept whole on the output (user request: the balloon always
                // visible): one that sticks out above the output's top edge
                // by at most 32 rows is drawn against that edge instead, as
                // long as it stays above the native picture (natively nothing
                // of it shows there, so nothing doubles).
                int draw_y = y;
                if (y < top_ && top_ - y <= 32 && top_ + h <= 0) draw_y = top_;
                Piece p;
                p.shape = int(a0 >> 14); p.size = int(a1 >> 14);
                p.hflip = (a1 & 0x1000) != 0; p.vflip = (a1 & 0x2000) != 0;
                p.priority = int((a2 >> 10) & 3); p.palette = int(a2 >> 12);
                p.order = std::max(0, rank[i] - 1); p.tile = a2 & 0x3FF;
                p.kind = 4; p.owner = a.id; p.oam = k;
                p.x = x; p.y = draw_y;
                pieces.push_back(p);
                ++stats_.effects;
                if (debug) std::fprintf(stderr, "[mother3:obj] effect oam%d on obj%d at %d,%d (drawn at y %d) %dx%d tile=%#x\n",
                                        k, a.id, x, y, draw_y, w, h, p.tile);
                break;
            }
        }
    }

    // Stay copies (Stay in the header): drawn where the actor stood from its
    // last look, its animation stepped like the guest's (sub_080318A4 /
    // sub_08032B34, as rom_frame), its palette as it was, with its shadow.
    for (int id = 0; id < 25; ++id) {
        auto& st = stays_[std::size_t(id)];
        if (!st.on) continue;
        const Look& L = st.look;
        AnimSeq s;
        if (!anim_seq(m, L.sprite, L.bank, L.anim, &s) || (!s.count && L.bank == 0)) continue;
        unsigned counter = st.counter;
        if (s.total && counter >= s.total) counter = L.hold ? s.total - 1 : 0;
        const std::uint32_t frame = frame_ptr(m, s.frames, anim_frame_index(m, s, counter));
        const std::uint32_t sheet = L.bank == 0 ? L.sheet0 : blob_entry(m, kSheetBanks[L.bank], L.sprite);
        if (!repeat && !anim_frozen && !L.paused) {
            int c = int(counter);
            const int speed = L.speed;
            if (speed > 0 && speed <= 4) c += speed;
            else if (speed > 4) c = c < 6 - speed ? int(s.total) - 1 : c + speed - 6;
            else if (speed == -1 && !(frame_counter & 1)) c += 1;
            else if (speed == -2 && !(frame_counter & 3)) c += 1;
            else if ((speed == -3 && !(frame_counter & 1)) || (speed == -4 && !(frame_counter & 3)))
                c = (c == 0 ? int(s.total) : c) - 1;
            st.counter = static_cast<std::uint16_t>(std::max(0, c));
        }
        if (!frame || !m.bytes(frame, 2) || !in_rom(sheet)) continue;
        // A pinned stay (kept through the scene, round 22) follows what the
        // game does to the sprite colours meanwhile: the chapter's closing text
        // dims the world sprites' palettes (banks 0-7, to about half), the end
        // fades them to black (the tank stayed lit through both). Its own bank
        // may have been given to another sprite, so the dimming is read from
        // the banks of its kind (0-7 or 8-15): the median over them of their
        // brightness now against when the stay was kept (st.obj_ref), applied
        // to its kept colours as one factor (its hue kept: a per-channel map
        // learnt from other sprites turned the white tank olive).
        // MOTHER3_WS_PIN_DEBUG=1 logs the factor.
        const std::uint16_t* use_pal = L.pal.data();
        if (st.pinned && m.pal) {
            static const bool pin_debug = [] { const char* e = std::getenv("MOTHER3_WS_PIN_DEBUG"); return e && *e == '1'; }();
            const int b0 = (L.palnum & 15) < 8 ? 0 : 8;
            std::array<int, 8> per_mille{};
            int n = 0;
            for (int b = b0; b < b0 + 8; ++b) {
                long so = 0, sl = 0;
                for (int k = 1; k < 16; ++k) {
                    const int i = b * 16 + k;
                    const unsigned o = st.obj_ref[std::size_t(i)];
                    const unsigned l = m.pal[0x200 + 2 * i] | (m.pal[0x201 + 2 * i] << 8);
                    for (int c = 0; c < 15; c += 5) { so += (o >> c) & 31; sl += (l >> c) & 31; }
                }
                if (so < 60) continue;   // a nearly black bank says nothing
                per_mille[std::size_t(n++)] = int(std::min(1000L, sl * 1000 / so));
            }
            int f = 1000;
            if (n) {
                std::sort(per_mille.begin(), per_mille.begin() + n);
                f = per_mille[std::size_t(n / 2)];
            }
            if (pin_debug && !repeat && frame_counter % 16 == 0)
                std::fprintf(stderr, "[mother3:obj] pin obj%d banks %d-%d factor %d/1000 (%d banks) frame=%u\n", id, b0, b0 + 7, f,
                             n, unsigned(frame_counter));
            if (f < 990) {
                for (int k = 0; k < 16; ++k) {
                    const std::uint16_t v = L.pal[std::size_t(k)];
                    std::uint16_t out = static_cast<std::uint16_t>(v & 0x8000u);
                    for (int c = 0; c < 15; c += 5)
                        out = static_cast<std::uint16_t>(out | (((((v >> c) & 31) * f + 500) / 1000) << c));
                    st.live_pal[std::size_t(k)] = out;
                }
                use_pal = st.live_pal.data();
            }
        }
        int gx = ((st.qx16 + L.ox16) >> 4) - cam_x + shake_x;
        int gy = ((st.qy16 + L.oy16) >> 4) - cam_y + shake_y;
        wrap_room(gx, gy);
        const unsigned count = std::min<unsigned>(m.u16(frame), 4);
        for (unsigned k = 0; k < count; ++k) {
            const std::uint32_t q = frame + 2 + 4 * k;
            const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
            const unsigned hw = m.u16(q + 2);
            Piece p;
            p.shape = int(hw >> 14); p.size = int((hw >> 12) & 3);
            if (p.shape >= 3) continue;
            p.hflip = (hw & 0x400) != 0; p.vflip = (hw & 0x800) != 0;
            p.x = gx + delta_x + dx; p.y = gy + delta_y + dy;
            p.priority = int((dy >= prio_split ? L.ba : L.b9) & 3);
            p.palette = 0; p.own_pal = use_pal;
            p.order = L.order;
            p.kind = 1; p.owner = id;
            p.from_rom = true;
            p.rom = sheet + (hw & 0x3FF) * 32;
            p.presented = true;
            p.native = st.pinned;
            const int w = kW[p.shape][p.size], h = kH[p.shape][p.size];
            if (!m.bytes(p.rom, std::size_t(w) * h / 2)) continue;
            pieces.push_back(p);
        }
        if (L.shadow) {
            const std::uint32_t tmpl = m.u32(kSomeBlend + (L.shadow_mode == 1 ? 0x121A8 : 0x121AC));
            const unsigned scount = m.bytes(tmpl, 2) ? std::min<unsigned>(m.u16(tmpl), 4) : 0;
            for (unsigned k = 0; k < scount; ++k) {
                const std::uint32_t q = tmpl + 2 + 6 * k;
                if (!m.bytes(q, 6)) break;
                Piece p;
                p.shape = int(m.u8(q + 1) >> 6);
                const unsigned b3 = m.u8(q + 3);
                p.size = int(b3 >> 6);
                if (p.shape >= 3) continue;
                p.hflip = (b3 & 0x10) != 0; p.vflip = (b3 & 0x20) != 0;
                p.x = gx + delta_x + static_cast<std::int8_t>(m.u8(q + 2));
                p.y = gy + L.shadow_dy + delta_y + static_cast<std::int8_t>(m.u8(q));
                p.priority = int(L.b8 & 3);
                p.palette = 0; p.order = 127;
                p.kind = 2; p.owner = id;
                p.tile = (m.u16(q + 4) & 0x3FF) + 0x3C0;
                p.presented = true;
                pieces.push_back(p);
            }
        }
    }
    // Hand-over frame pieces (late-native, above): the actor's own copy unless
    // a continuity copy presents it or it is parked (never in the margins).
    for (const auto& p : late_native) {
        bool keep = !show[std::size_t(p.owner)].active;
        for (int i = 0; i < actor_count && keep; ++i)
            if (actors[i].id == p.owner && actors[i].parked) keep = false;
        if (keep) pieces.push_back(p);
    }
    // Actors with no hardware entry on screen this frame: culled ones (unless
    // their entries are still displayed: the frame they walk out, RAM leads
    // the OAM by a frame) and visible ones whose entries are not on screen
    // yet. Nothing else draws them on the native rows BG0 covers (letterbox /
    // dialogue box), which the HUD layout shows as world: their pieces fill
    // those rows too (round 16: the falling kids of r033/r035 were cut flat at
    // the native top while their bodies hung under the moved top bar).
    std::array<bool, 25> no_hw{};
    for (int i = 0; i < actor_count; ++i) {
        const auto& a = actors[i];
        if (a.virt || (!a.culled && !a.unbound)) continue;
        bool hw = false;
        for (int k = 0; k < 128 && a.culled && !hw; ++k) {
            const auto* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200) continue;
            const unsigned t = a2 & 0x3FF;
            hw = t >= a.tile0 && t < a.tile0 + std::max(1u, a.tiles) && (a2 >> 12) == a.palette;
        }
        no_hw[std::size_t(a.id)] = !hw;
    }
    // (round 27, slot 2; the user) A culled actor whose own cull box lies well
    // inside the native camera is not culled for its place: the game hides it
    // (chapter 5's flashbacks, rooms 301/320: party obj1 0x064 / obj3 0x089 on
    // 262,200, under the cutscene's bottom box). Its pieces must not fill the
    // covered rows (BANDFILL below): it showed cut flat at native row 124.
    // 16 px in on both axes, so an actor walking in is never caught on its
    // hand-over frame. MOTHER3_WS_HIDDEN_FILL=0: off.
    std::array<bool, 25> hidden_on_cam{};
    {
        static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_HIDDEN_FILL"); return !(e && *e == '0'); }();
        for (int i = 0; i < actor_count && on && !(room_flags & 0x30); ++i) {
            const auto& a = actors[i];
            if (a.virt || !a.culled || !no_hw[std::size_t(a.id)]) continue;
            if (special_cull_may_hide(m, a.o, cam_x, cam_y, false)) continue;
            const int x = m.s16(a.o) >> 4, y = m.s16(a.o + 2) >> 4;
            const int hw = int(m.u16(a.o + 0x14)) / 2, h = int(m.u16(a.o + 0x16));
            constexpr int kIn = 16;
            hidden_on_cam[std::size_t(a.id)] = x + hw >= cam_x + kIn && x - hw <= cam_x + 240 - kIn &&
                                               y >= cam_y + kIn && y - h <= cam_y + 160 - kIn;
        }
    }

    // ---- (round 23, slot 5; the user)
    // Double-buffered OBJ tiles: the Pigmasks' tank (room 88, chapter 4's
    // flashback; two 64x32 entries) is drawn from two tile blocks the game
    // swaps every few frames, the OAM entries exchanging their tile numbers.
    // At this view's frame-start read on the frame of a swap the OAM names the
    // new blocks while the game is still copying the graphics between them
    // (measured: the block the top half moves to still holds the old bottom
    // half, the top half's own block already the next bottom half); the native
    // rows, drawn later in the frame, are right, but the margin part of the
    // tank showed its other half for one frame every 12. When an actor's OAM
    // pieces keep their places and only permute their tile numbers, a piece
    // whose tiles hold what another piece showed on the frame before (the copy
    // not done yet; new graphics, as the tail lights' blinking, are drawn as
    // they are) is drawn this frame from a copy of what it showed.
    // MOTHER3_WS_TILE_SWAP=0: off.
    {
        static const bool swap_on = [] { const char* e = std::getenv("MOTHER3_WS_TILE_SWAP"); return !(e && *e == '0'); }();
        auto tile_bytes = [&](const Piece& p, unsigned tile, std::vector<std::uint8_t>* out) {
            const int n = (piece_w(p) / 8) * (piece_h(p) / 8);
            out->assign(std::size_t(n) * 32, 0);
            for (int t = 0; t < n; ++t) {
                const unsigned off = 0x10000 + ((tile + unsigned(t)) & 1023) * 32;
                if (off + 32 > 0x18000) break;
                std::memcpy(out->data() + std::size_t(t) * 32, m.vram + off, 32);
            }
        };
        // ---- (round 27, slot 1; the user) A new frame record that moves the pieces to other places:
        // the train of room 45 (one actor, four 64x32 entries) changes its
        // record every few frames, the OAM naming the same four tile blocks in a
        // new layout; at this view's frame-start read the OAM is the new one but
        // the blocks still hold the old record's graphics (the game refills them
        // later in the frame, before the native rows are drawn), so the margin
        // part showed a car's body where its roof goes for one frame (measured:
        // f301, t96 moved from the bottom-left to the top-right with the old
        // bytes). When every piece of the actor is a piece of its current frame
        // record (+0x1C, sheet +0x20; tile offset, shape, size and one common
        // lead), the layout changed and some block does not hold the record's
        // graphics yet (old ones, or half copied in the real window), the
        // pieces are drawn from the record's ROM tiles; only for a sprite whose
        // record sheet held exactly its VRAM tiles on a steady frame (so the
        // sheet is its tile source). MOTHER3_WS_RELAYOUT=0: off.
        static const bool relayout_on = [] { const char* e = std::getenv("MOTHER3_WS_RELAYOUT"); return !(e && *e == '0'); }();
        auto relayout = [&](int id, const std::vector<std::size_t>& mine, const std::vector<SwapRec>* prev,
                            const std::vector<SwapRec>* now) -> bool {
            const Actor* ap = nullptr;
            for (int i = 0; i < actor_count; ++i)
                if (actors[i].id == id && !actors[i].culled && !actors[i].virt) ap = &actors[i];
            if (!ap || mine.empty()) return false;
            const Actor& a = *ap;
            const std::uint32_t frame = m.u32(a.o + 0x1C), sheet = m.u32(a.o + 0x20);
            if (!in_rom(frame) || !in_rom(sheet) || !m.bytes(frame, 2)) return false;
            const unsigned count = std::min<unsigned>(m.u16(frame), 4);
            std::vector<std::uint32_t> src(mine.size(), 0);
            bool have_lead = false;
            int lx = 0, ly = 0;
            for (std::size_t j = 0; j < mine.size(); ++j) {
                const Piece& p = pieces[mine[j]];
                unsigned tile = a.tile0;
                for (unsigned n = 0; n < count; ++n) {
                    const std::uint32_t q = frame + 2 + 4 * n;
                    if (!m.bytes(q, 4)) return false;
                    const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
                    const unsigned hw = m.u16(q + 2), shape = hw >> 14, size = (hw >> 12) & 3;
                    if (shape >= 3) continue;
                    if (tile == p.tile && int(shape) == p.shape && int(size) == p.size) {
                        const int ex = p.x - (a.sx + dx), ey = p.y - (a.sy + dy);
                        if (!have_lead) { have_lead = true; lx = ex; ly = ey; }
                        if (ex == lx && ey == ly && m.bytes(sheet + (hw & 0x3FF) * 32, std::size_t(kW[shape][size]) * kH[shape][size] / 2))
                            src[j] = sheet + (hw & 0x3FF) * 32;
                        break;
                    }
                    tile += unsigned(kW[shape][size] / 8 * (kH[shape][size] / 8));
                }
                if (!src[j]) return false;
            }
            if (std::abs(lx) > 16 || std::abs(ly) > 16) return false;
            const std::uint16_t spr1 = static_cast<std::uint16_t>(m.u16(a.o + 0x88) + 1);
            if (prev && now) {
                // the layout changed: not one common shift of every block, or a flip
                bool moved = false, have = false;
                int sx = 0, sy = 0;
                for (std::size_t j = 0; j < mine.size() && !moved; ++j) {
                    const Piece& p = pieces[mine[j]];
                    const SwapRec* r = nullptr;
                    for (const auto& l : *prev) if (l.tile == p.tile && l.shape == p.shape && l.size == p.size) r = &l;
                    if (!r) return false;
                    if (r->hflip != p.hflip || r->vflip != p.vflip) moved = true;
                    if (!have) { have = true; sx = p.x - r->x; sy = p.y - r->y; }
                    else if (p.x - r->x != sx || p.y - r->y != sy) moved = true;
                }
                // Blocks already refilled with the record's graphics, and the
                // others (still the old graphics, or half copied: the real
                // window's frame-start read can fall inside the copy).
                int differ = 0;
                for (std::size_t j = 0; j < mine.size(); ++j) {
                    const auto& cur = (*now)[j].bytes;
                    const auto* rb = m.bytes(src[j], cur.size());
                    if (!rb) return false;
                    if (std::memcmp(rb, cur.data(), cur.size()) != 0) ++differ;
                }
                if (!moved) {
                    // a steady frame: the sheet is this sprite's tile source when
                    // every block holds exactly the record's ROM tiles
                    if (!differ) relayout_ok_[std::size_t(id)] = spr1;
                    return false;
                }
                if (!differ || relayout_ok_[std::size_t(id)] != spr1) return false;
            }
            for (std::size_t j = 0; j < mine.size(); ++j) {
                pieces[mine[j]].from_rom = true;
                pieces[mine[j]].rom = src[j];
            }
            if (debug)
                std::fprintf(stderr, "[mother3:obj] relayout obj%d: %zu pieces from the record %#x frame=%u\n", id, mine.size(),
                             unsigned(frame), unsigned(frame_counter));
            return true;
        };
        if (swap_on && !repeat) {
            for (int id = 0; id < 25; ++id) {
                std::vector<std::size_t> mine;
                for (std::size_t k = 0; k < pieces.size(); ++k) {
                    const auto& p = pieces[k];
                    if (p.kind == 0 && p.owner == id && p.oam >= 0 && !p.from_rom && !p.affine) mine.push_back(k);
                }
                auto& last = swap_last_[std::size_t(id)];
                std::vector<SwapRec> next;
                const bool fresh = swap_frame_ + 1u == frame_counter;
                bool swap = false;
                if (fresh && mine.size() >= 2 && mine.size() == last.size()) {
                    bool same_places = true, permuted = false;
                    std::vector<unsigned> now_t, last_t;
                    for (std::size_t j = 0; j < mine.size() && same_places; ++j) {
                        const auto& p = pieces[mine[j]];
                        const SwapRec* r = nullptr;
                        for (const auto& l : last)
                            if (l.x == p.x && l.y == p.y && l.shape == p.shape && l.size == p.size && l.hflip == p.hflip && l.vflip == p.vflip) r = &l;
                        if (!r) { same_places = false; break; }
                        if (r->tile != p.tile) permuted = true;
                        now_t.push_back(p.tile); last_t.push_back(r->tile);
                    }
                    std::sort(now_t.begin(), now_t.end()); std::sort(last_t.begin(), last_t.end());
                    swap = same_places && permuted && now_t == last_t;
                }
                for (std::size_t k : mine) {
                    auto& p = pieces[k];
                    SwapRec rec{p.x, p.y, p.shape, p.size, p.hflip, p.vflip, p.tile, {}};
                    tile_bytes(p, p.tile, &rec.bytes);
                    if (swap) {
                        for (const auto& l : last) {
                            if (l.x != p.x || l.y != p.y || l.shape != p.shape || l.size != p.size) continue;
                            // only when the block still holds what another
                            // piece showed (the copy not done yet), not new
                            // graphics (the tank's tail lights animate)
                            bool stale = false;
                            for (const auto& o : last)
                                if (&o != &l && o.bytes == rec.bytes) stale = true;
                            if (stale && l.bytes != rec.bytes && l.bytes.size() == rec.bytes.size()) {
                                rec.bytes = l.bytes;   // what it showed: drawn from the copy
                                rec.held = true;
                                if (debug)
                                    std::fprintf(stderr, "[mother3:obj] tile swap obj%d at %d,%d: OAM tile %#x not filled yet, held frame=%u\n",
                                                 id, p.x, p.y, p.tile, unsigned(frame_counter));
                            }
                            break;
                        }
                    }
                    next.push_back(std::move(rec));
                }
                // (not only on consecutive frames: the impact's lag frames skip a count)
                relayout_[std::size_t(id)] = relayout_on && !swap && !last.empty() && relayout(id, mine, &last, &next);
                last = std::move(next);
                // the pieces drawn from a copy point into the records just kept
                // (unchanged until this view's next frame)
                for (std::size_t j = 0; j < mine.size(); ++j)
                    if (last[j].held) pieces[mine[j]].own_tiles = last[j].bytes.data();
            }
            swap_frame_ = frame_counter;
        } else if (swap_on) {
            // a repeated frame: the same copies
            for (auto& p : pieces) {
                if (p.kind != 0 || p.owner < 0 || p.owner >= 25 || p.oam < 0) continue;
                for (const auto& l : swap_last_[std::size_t(p.owner)])
                    if (l.held && l.x == p.x && l.y == p.y && l.tile == p.tile && l.shape == p.shape && l.size == p.size)
                        p.own_tiles = l.bytes.data();
            }
            for (int id = 0; id < 25; ++id) {
                if (!relayout_[std::size_t(id)]) continue;
                std::vector<std::size_t> mine;
                for (std::size_t k = 0; k < pieces.size(); ++k) {
                    const auto& p = pieces[k];
                    if (p.kind == 0 && p.owner == id && p.oam >= 0 && !p.from_rom && !p.affine) mine.push_back(k);
                }
                relayout(id, mine, nullptr, nullptr);
            }
        }
    }
    // (round 31, slot 6; the user) Room 67's ride ends in a room fade-out (gGame.mode 7)
    // whose first frame deletes the cable car's actors and leaves the OAM
    // empty: the car vanished from the output at once (natively the
    // letterbox's bottom bar hides all but its roof, which vanishes too).
    // The hardware actor pieces of the last frame before that are kept (their
    // tile bytes copied, the live palettes: they fade with the room) and drawn
    // whole, native rows too, until the fade ends. MOTHER3_WS_FADE_FREEZE=0: off.
    {
        struct FadeSnap { Piece p; std::vector<std::uint8_t> bytes; };
        static std::vector<FadeSnap> snap;
        static std::uint32_t snap_frame = 0;
        static const bool freeze_on = [] { const char* e = std::getenv("MOTHER3_WS_FADE_FREEZE"); return !(e && *e == '0'); }();
        const unsigned froom = m.u16(kCurRoom);
        bool oam_obj = false;
        for (int k = 0; k < 128 && !oam_obj; ++k) {
            const unsigned a0 = m.oam[k * 8] | (m.oam[k * 8 + 1] << 8);
            oam_obj = (a0 & 0x300) != 0x200;
        }
        static const bool freeze_dbg = [] { const char* e = std::getenv("MOTHER3_WS_FREEZE_DEBUG"); return e && *e == '1'; }();
        if (freeze_dbg && froom == 67)
            std::fprintf(stderr, "[mother3:freeze] f=%u snapf=%u oam %d snap %zu pieces %zu mode %u\n", unsigned(frame_counter),
                         unsigned(snap_frame), oam_obj ? 1 : 0, snap.size(), pieces.size(), unsigned(m.u8(kGame)));
        // (round 31b) Per actor: the script deletes the car's hanger (obj6) a
        // few frames before the cabin (obj5) and the fade. An actor of the room
        // whose slot the game cleared (sprite 0) on the frame after it was drawn
        // keeps its last pieces (OAM ones with their tile bytes copied, ROM
        // ones as they were) until the room ends. While its stale entries still
        // show, the hardware draws its native rows: the copy fills the margins.
        (void)snap; (void)snap_frame; (void)oam_obj;
        static std::array<std::vector<FadeSnap>, 25> keep;
        static std::array<std::vector<int>, 25> keep_oam;   // the OAM entry each kept piece came from (-1 ROM)
        static std::array<std::uint32_t, 25> keep_frame{};
        // The hardware entries no actor owns (the hanger over the cable): kept
        // as the OAM last showed them once the OAM is empty.
        static std::vector<FadeSnap> loose;
        static std::uint32_t loose_frame = 0;
        if (freeze_on && froom == 67 && m.oam && m.vram) {
            if (oam_obj) {
                loose.clear();
                for (int k = 0; k < 128; ++k) {
                    const auto* e = m.oam + k * 8;
                    const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                    if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a0 >> 14) >= 3 || ((a0 >> 10) & 3) >= 2) continue;
                    bool owned = false;
                    for (const auto& p : pieces) owned |= p.oam == k;
                    if (owned) continue;
                    FadeSnap s;
                    Piece& p = s.p;
                    p.shape = int(a0 >> 14); p.size = int(a1 >> 14);
                    p.hflip = (a1 & 0x1000) != 0; p.vflip = (a1 & 0x2000) != 0;
                    p.priority = int((a2 >> 10) & 3); p.palette = int(a2 >> 12);
                    p.tile = a2 & 0x3FF; p.kind = 0; p.owner = -1; p.oam = -1; p.native = true; p.fade_hold = true;
                    p.order = std::min(k, 120);
                    p.x = int(a1 & 511); if (p.x >= 256) p.x -= 512;
                    p.y = int(a0 & 255); if (p.y >= 160) p.y -= 256;
                    const int n = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                    s.bytes.assign(std::size_t(n) * 32, 0);
                    for (int t = 0; t < n; ++t) {
                        const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                        if (off + 32 > 0x18000) break;
                        std::memcpy(s.bytes.data() + std::size_t(t) * 32, m.vram + off, 32);
                    }
                    loose.push_back(std::move(s));
                }
                loose_frame = frame_counter;
            } else if (!loose.empty() && (frame_counter == loose_frame + 1u || frame_counter == loose_frame)) {
                for (const auto& s : loose) {
                    Piece p = s.p;
                    p.own_tiles = s.bytes.data();
                    pieces.push_back(p);
                }
                loose_frame = frame_counter;
            } else {
                loose.clear();
            }
        } else {
            loose.clear();
        }
        if (!freeze_on || froom != 67) {
            for (auto& v : keep) v.clear();
        } else {
            std::array<bool, 25> has{};
            for (const auto& p : pieces)
                if ((p.kind == 0 || p.kind == 1) && p.owner >= 0 && p.owner < 25) has[std::size_t(p.owner)] = true;
            for (int id = 0; id < 25; ++id) {
                auto& kv = keep[std::size_t(id)];
                auto& ko = keep_oam[std::size_t(id)];
                // (hidden, not deleted: obj5/obj6 keep sprite 1df on the frame
                // they stop being drawn) the same sprite as kept, or none
                static std::array<std::uint16_t, 25> keep_sprite{};
                const std::uint16_t spr_now = m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88);
                static std::array<int, 25> keep_x{}, keep_y{};
                const int ax = m.s16(kObjects + kObjectStride * std::uint32_t(id)) >> 4;
                const int ay = m.s16(kObjects + kObjectStride * std::uint32_t(id) + 2) >> 4;
                // (and where it was drawn: an actor that walks or flies out of
                // the output is not held)
                const bool deleted = (spr_now == 0 || spr_now == keep_sprite[std::size_t(id)]) &&
                                     std::abs(ax - keep_x[std::size_t(id)]) <= 4 && std::abs(ay - keep_y[std::size_t(id)]) <= 4;
                if (has[std::size_t(id)]) { keep_sprite[std::size_t(id)] = spr_now; keep_x[std::size_t(id)] = ax; keep_y[std::size_t(id)] = ay; }
                if (freeze_dbg && !has[std::size_t(id)] && !kv.empty())
                    std::fprintf(stderr, "[mother3:freeze] obj%d gone: sprite %03x f=%u kept_f=%u\n", id,
                                 unsigned(m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88)), unsigned(frame_counter),
                                 unsigned(keep_frame[std::size_t(id)]));
                if (has[std::size_t(id)]) {
                    kv.clear(); ko.clear();
                    for (const auto& p : pieces) {
                        if (p.owner != id || p.affine) continue;
                        if (p.kind == 1 && p.from_rom) {
                            // (margins only: the native rows take the hardware
                            // copies, with the hardware's priorities: the cable
                            // passes in front of the hanger's back)
                            FadeSnap s; s.p = p; s.p.native = false; s.p.fade_hold = false;
                            kv.push_back(std::move(s)); ko.push_back(-1);
                            continue;
                        }
                        if (p.kind != 0 || p.oam < 0 || p.from_rom || !m.vram) continue;
                        FadeSnap s; s.p = p; s.p.oam = -1; s.p.native = true; s.p.fade_hold = true;
                        const int n = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                        s.bytes.assign(std::size_t(n) * 32, 0);
                        for (int t = 0; t < n; ++t) {
                            const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                            if (off + 32 > 0x18000) break;
                            std::memcpy(s.bytes.data() + std::size_t(t) * 32, m.vram + off, 32);
                        }
                        kv.push_back(std::move(s)); ko.push_back(p.oam);
                    }
                    keep_frame[std::size_t(id)] = frame_counter;
                } else if (!kv.empty() && deleted &&
                           (frame_counter == keep_frame[std::size_t(id)] + 1u || frame_counter == keep_frame[std::size_t(id)])) {
                    for (std::size_t i = 0; i < kv.size(); ++i) {
                        Piece p = kv[i].p;
                        if (!kv[i].bytes.empty()) p.own_tiles = kv[i].bytes.data();
                        bool stale = false;
                        if (ko[i] >= 0 && m.oam) {
                            const auto* e = m.oam + ko[i] * 8;
                            const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
                            stale = (a0 & 0x300) != 0x200 && (a2 & 0x3FF) == p.tile;
                        }
                        p.native = kv[i].p.native && !stale;
                        pieces.push_back(p);
                    }
                    if (debug && frame_counter != keep_frame[std::size_t(id)])
                        std::fprintf(stderr, "[mother3:obj] obj%d deleted: %zu pieces kept frame=%u\n", id, kv.size(),
                                     unsigned(frame_counter));
                    keep_frame[std::size_t(id)] = frame_counter;
                } else {
                    kv.clear(); ko.clear();
                }
            }
        }
    }
    // (round 32, slot 1; the user) Room 79: the Masked Man
    // (sprite 090) flies up (anim 114) out of the picture; the script then
    // puts him at 120,24, which the margins showed (a stay copy kept him
    // there). Once a listed flyer's feet are above the output's top edge it is
    // gone for the rest of the room: no piece of it, no hardware entry.
    // MOTHER3_WS_FLY_AWAY=0: off.
    {
        struct FlyAway { std::uint16_t room, sprite, anim; };
        static constexpr FlyAway kFlyAway[] = {{79, 0x090, 114}};
        struct ExitPiece { Piece p; int wx16, wy16, vx16, vy16; };   // world 1/16 px of its top-left, its step
        static std::vector<ExitPiece> exit_pcs;
        static std::vector<std::vector<std::uint8_t>> exit_bytes;
        static unsigned exit_room = 0xFFFF;
        // Copy the actor's pieces (and their tiles) into the exit, moving on
        // at (vx16, vy16) 1/16 world px per frame.
        auto exit_copy = [&](int id, int vx16, int vy16) {
            for (const auto& p : pieces) {
                if (p.owner != id || p.kind > 1 || p.affine) continue;
                Piece q = p; q.oam = -1; q.owner = -1; q.native = true; q.fade_hold = true;
                std::vector<std::uint8_t> bytes;
                if (p.kind == 0 && !p.from_rom && m.vram) {
                    const int n = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                    bytes.assign(std::size_t(n) * 32, 0);
                    for (int t = 0; t < n; ++t) {
                        const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                        if (off + 32 > 0x18000) break;
                        std::memcpy(bytes.data() + std::size_t(t) * 32, m.vram + off, 32);
                    }
                }
                exit_pcs.push_back({q, (p.x - delta_x + cam_x) * 16, (p.y - delta_y + cam_y) * 16, vx16, vy16});
                exit_bytes.push_back(std::move(bytes));
            }
        };
        // (round 33, slot 3; the user, and a bird before it the same) A scared bird (sprite
        // 0EE) flies off (anim 29); the game freezes an actor once it is off
        // the GBA screen (+0xC8 bit 7), so the bird stopped in mid-air in the
        // top margin (room 7: at 139,793, flapping in place). Stopped in
        // flight off the GBA screen, it flies on at its last step until it
        // is out of the output, then it is gone for the room.
        struct FlyStop { std::uint16_t sprite, anim; };
        static constexpr FlyStop kFlyStop[] = {{0x0EE, 29}};
        static std::array<int, 25> fs_x16{}, fs_y16{}, fs_vx16{}, fs_vy16{};
        static std::array<std::uint32_t, 25> fs_f{};
        static std::array<std::uint16_t, 25> fs_room{};
        static std::bitset<25> gone;
        static unsigned gone_room = 0xFFFF;
        static const bool fly_on = [] { const char* e = std::getenv("MOTHER3_WS_FLY_AWAY"); return !(e && *e == '0'); }();
        const unsigned froom = m.u16(kCurRoom);
        if (froom != gone_room) { gone.reset(); gone_room = froom; }
        for (int i = 0; fly_on && i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.virt || a.id < 0 || a.id >= 25) continue;
            const std::uint16_t spr = m.u16(a.o + 0x88);
            bool listed = false;
            for (const auto& f : kFlyAway)
                if (f.room == froom && f.sprite == spr) {
                    listed = true;
                    // (flying, the sprite hangs far above its feet: judged by
                    // its pieces, all of them above the output's top edge)
                    // (the output's visible top: under the cutscene's top bar,
                    // as the guard pass counts it)
                    int ctop = 0, cbot = 0;
                    while (ctop < 160 && cover.rows.test(std::size_t(ctop))) ++ctop;
                    while (cbot < 160 && cover.rows.test(std::size_t(159 - cbot))) ++cbot;
                    if (!ctop || !cbot || ctop + cbot >= 160 || ctop > 40) ctop = 0;
                    const int vis_top = top_ + ctop;
                    bool any = false, inside = false;
                    for (const auto& p : pieces) {
                        if (p.owner != a.id || p.kind > 1) continue;
                        any = true;
                        // (the camera follows him up: he lingered with his feet
                        // a few rows under the bar; at most 10 rows left is out)
                        inside |= p.y + piece_h(p) > vis_top + 10;
                    }
                    // (or it was drawn flying the frame before and has no piece
                    // now: wholly out of the output, nothing of it is drawn)
                    static std::bitset<25> fly_drawn;
                    const bool was_drawn = fly_drawn.test(std::size_t(a.id));
                    {
                        static const bool fdbg = [] { const char* e = std::getenv("MOTHER3_WS_FLY_DEBUG"); return e && *e == '1'; }();
                        if (fdbg) {
                            int ymin = 9999, ybot = -9999;
                            for (const auto& p : pieces)
                                if (p.owner == a.id && p.kind <= 1) { ymin = std::min(ymin, p.y); ybot = std::max(ybot, p.y + piece_h(p)); }
                            std::fprintf(stderr, "[mother3:fly] obj%d anim %u any %d inside %d y %d..%d vis_top %d sy %d f=%u\n", a.id,
                                         unsigned(a.anim), any ? 1 : 0, inside ? 1 : 0, ymin, ybot, vis_top, a.sy, unsigned(frame_counter));
                        }
                    }
                    fly_drawn.set(std::size_t(a.id), a.anim == f.anim && any && inside);
                    // its rise per frame (world px), from its pieces' top
                    static std::array<int, 25> prev_top{};
                    static std::array<std::uint32_t, 25> prev_top_f{};
                    static std::array<int, 25> rise{};
                    if (a.anim == f.anim && any) {
                        int top_w = 1 << 20;
                        for (const auto& p : pieces)
                            if (p.owner == a.id && p.kind <= 1) top_w = std::min(top_w, p.y - delta_y + cam_y);
                        if (prev_top_f[std::size_t(a.id)] + 1u == frame_counter)
                            rise[std::size_t(a.id)] = std::clamp(prev_top[std::size_t(a.id)] - top_w, 1, 12);
                        prev_top[std::size_t(a.id)] = top_w; prev_top_f[std::size_t(a.id)] = frame_counter;
                    }
                    if (a.anim == f.anim && ((any && !inside) || (!any && was_drawn)) && !gone.test(std::size_t(a.id))) {
                        gone.set(std::size_t(a.id));
                        // (the user) cut while a few rows still showed, he
                        // seemed to stop under the bar and vanish: his last look goes on
                        // rising at his pace until it is wholly behind the bar.
                        if (exit_room != froom) { exit_pcs.clear(); exit_bytes.clear(); }
                        const int exit_rise = rise[std::size_t(a.id)] > 0 ? rise[std::size_t(a.id)] : 4;
                        exit_copy(a.id, 0, -exit_rise * 16);
                        exit_room = froom;
                        std::fprintf(stderr, "[mother3:obj] obj%d flew out of the output: gone (rising out at %d px/frame) frame=%u\n",
                                     a.id, exit_rise, unsigned(frame_counter));
                    }
                }
            (void)listed;
            // The scared birds (kFlyStop above).
            for (const auto& f : kFlyStop) {
                if (f.sprite != spr || gone.test(std::size_t(a.id))) continue;
                const std::size_t k = std::size_t(a.id);
                const int x16 = m.s16(a.o), y16 = m.s16(a.o + 2);
                const bool fresh = fs_room[k] == froom && fs_f[k] + 1u == frame_counter;
                const int dx = fresh ? x16 - fs_x16[k] : 0, dy = fresh ? y16 - fs_y16[k] : 0;
                const bool flying = a.anim == f.anim;
                const bool off_gba = (m.u8(a.o + 0xC8) & 0x80) != 0;
                if (flying && (dx || dy) && std::max(std::abs(dx), std::abs(dy)) <= 12 * 16) {
                    fs_vx16[k] = dx; fs_vy16[k] = dy;
                } else if (flying && fresh && !dx && !dy && off_gba && (fs_vx16[k] || fs_vy16[k])) {
                    bool any = false;
                    for (const auto& p : pieces) any |= p.owner == a.id && p.kind <= 1;
                    gone.set(k);
                    if (any) {
                        if (exit_room != froom) { exit_pcs.clear(); exit_bytes.clear(); }
                        exit_copy(a.id, fs_vx16[k], fs_vy16[k]);
                        exit_room = froom;
                    }
                    std::fprintf(stderr, "[mother3:obj] obj%d stopped in flight off the GBA screen: flies on at %d,%d/16 px per frame, "
                                 "then gone frame=%u\n", a.id, fs_vx16[k], fs_vy16[k], unsigned(frame_counter));
                }
                if (!flying) { fs_vx16[k] = 0; fs_vy16[k] = 0; }
                fs_x16[k] = x16; fs_y16[k] = y16; fs_f[k] = frame_counter; fs_room[k] = static_cast<std::uint16_t>(froom);
            }
        }
        fly_gone_ = gone; fly_gone_room_ = froom;
        // (by the mark, not the actor list: hidden by its script, the actor is
        // no longer listed while its stay copy is drawn)
        // (round 33; the user) The frame the script parks the gone flyer (room 79: at
        // 120,24) it is off the actor list, but its two hardware entries
        // (tiles 0E0/0E8, palette 6) were still drawn, owned by no piece: his
        // feet under the top bar for a frame. The tiles and palettes of a gone
        // actor's own entries are remembered for the room; an entry drawing
        // them that no live piece owns is hidden too.
        static std::array<std::vector<std::uint32_t>, 25> gone_tiles;   // tile | palette << 16
        static unsigned gone_tiles_room = 0xFFFF;
        if (gone_tiles_room != froom) { for (auto& v : gone_tiles) v.clear(); gone_tiles_room = froom; }
        if (fly_on && gone.any()) {
            for (const auto& p : pieces)
                if (p.kind == 0 && p.oam >= 0 && p.owner >= 0 && p.owner < 25 && gone.test(std::size_t(p.owner))) {
                    auto& v = gone_tiles[std::size_t(p.owner)];
                    const std::uint32_t key = p.tile | (std::uint32_t(p.palette) << 16);
                    if (v.size() < 32 && std::find(v.begin(), v.end(), key) == v.end()) v.push_back(key);
                }
            for (const auto& p : pieces)
                if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && gone.test(std::size_t(p.owner)) && p.oam >= 0)
                    suppress_oam_.set(std::size_t(p.oam));
            if (m.oam) {
                std::bitset<128> owned;
                for (const auto& p : pieces)
                    if (p.oam >= 0 && p.oam < 128 && !(p.owner >= 0 && p.owner < 25 && gone.test(std::size_t(p.owner))))
                        owned.set(std::size_t(p.oam));
                for (int k = 0; k < 128; ++k) {
                    if (owned.test(std::size_t(k)) || suppress_oam_.test(std::size_t(k))) continue;
                    const auto* e = m.oam + k * 8;
                    const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
                    if ((a0 & 0x300) == 0x200) continue;   // disabled
                    const std::uint32_t key = (a2 & 0x3FF) | (std::uint32_t(a2 >> 12) << 16);
                    for (int id = 0; id < 25; ++id)
                        if (gone.test(std::size_t(id)) &&
                            std::find(gone_tiles[std::size_t(id)].begin(), gone_tiles[std::size_t(id)].end(), key) != gone_tiles[std::size_t(id)].end()) {
                            suppress_oam_.set(std::size_t(k));
                            break;
                        }
                }
            }
            pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                             return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && gone.test(std::size_t(p.owner));
                         }), pieces.end());
        }
        // (round 33, slot 6; the user) Room
        // 333: the two monkeys (sprites 012, 013) run off left (anim 26) once
        // spoken to; the game freezes them hidden past the native edge and the
        // margins walked copies of them on to the output's edge. Once one has
        // run inside the native picture, nothing of it is drawn outside it for
        // the rest of the room: the native edge takes it away, as on the GBA.
        // MOTHER3_WS_NATIVE_GONE=0: off.
        {
            struct NativeGone { std::uint16_t room, sprite, anim; };
            // (round 34: room 333's monkeys moved to the hop-out below)
            static constexpr NativeGone kNativeGone[] = {{0xFFFF, 0, 0}};
            static std::bitset<25> ng_on;
            static unsigned ng_room = 0xFFFF;
            static const bool ng_enabled = [] { const char* e = std::getenv("MOTHER3_WS_NATIVE_GONE"); return !(e && *e == '0'); }();
            if (ng_room != froom) { ng_on.reset(); ng_room = froom; }
            for (int i = 0; ng_enabled && i < actor_count; ++i) {
                const auto& a = actors[i];
                if (a.virt || a.id < 0 || a.id >= 25 || ng_on.test(std::size_t(a.id))) continue;
                const std::uint16_t spr = m.u16(a.o + 0x88);
                for (const auto& e : kNativeGone) {
                    if (e.room != froom || e.sprite != spr || m.u8(a.o + 0x8B) != e.anim) continue;
                    bool inside = false;
                    for (const auto& p : pieces)
                        if (p.owner == a.id && p.kind <= 1 && p.oam >= 0)
                            inside |= p.x + piece_w(p) > 0 && p.x < 240 && p.y + piece_h(p) > 0 && p.y < 160;
                    if (inside) {
                        ng_on.set(std::size_t(a.id));
                        std::fprintf(stderr, "[mother3:obj] obj%d runs off in the native picture: never drawn outside it "
                                     "for the rest of the room frame=%u\n", a.id, unsigned(frame_counter));
                    }
                }
            }
            // (round 33, slot 7; the user) Room 349: the
            // masks (sprite 0F7) the monkeys throw up and that fall back onto
            // them. Off the GBA screen (+0xC8 bit 7) the game freezes their
            // flight animation, whose frames carry the arc: the margins drew
            // the frozen frame 105 px low (a mask rising out of the letterbox
            // line, a falling one gone for 5-8 frames, then back higher). While
            // the game draws them (above the picture too) they are right; while
            // it culls them, nothing of them is drawn.
            {
                // (and room 348, the corridor: the Chimera 0x109 and the monkeys
                // 0x012/0x013 parked behind its right end wall, x 920-928, in
                // the dark void past the map's end: only the Chimera's chick
                // and a 1 px sliver of a monkey, drawn above the wall, floated
                // there; they come out from behind the wall in the native
                // picture)
                struct CulledGone { std::uint16_t room, sprite; std::int16_t x0, x1; };
                static constexpr CulledGone kCulledGone[] = {
                    {349, 0x0F7, 0, 4095},
                    {348, 0x109, 900, 4095}, {348, 0x012, 900, 4095}, {348, 0x013, 900, 4095},
                };
                std::bitset<25> cg;
                // (parked there: standing; walking out from behind the wall it is
                // drawn as the game has it, coming out of the wall bit by bit)
                static std::array<int, 25> cg_x{}, cg_y{};
                static std::array<std::uint32_t, 25> cg_f{};
                for (int i = 0; ng_enabled && i < actor_count; ++i) {
                    const auto& a = actors[i];
                    if (a.virt || a.id < 0 || a.id >= 25) continue;
                    const std::size_t k = std::size_t(a.id);
                    const int px16 = m.s16(a.o), py16 = m.s16(a.o + 2);
                    const bool still = cg_f[k] + 1u != std::uint32_t(frame_counter) || (px16 == cg_x[k] && py16 == cg_y[k]);
                    cg_x[k] = px16; cg_y[k] = py16; cg_f[k] = std::uint32_t(frame_counter);
                    if (!(m.u8(a.o + 0xC8) & 0x80)) continue;
                    const std::uint16_t spr = m.u16(a.o + 0x88);
                    const int ax = px16 >> 4;
                    for (const auto& e : kCulledGone)
                        if (e.room == froom && e.sprite == spr && ax >= e.x0 && ax <= e.x1 && (still || e.room == 349))
                            cg.set(k);
                }
                if (cg.any())
                    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                     return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && cg.test(std::size_t(p.owner));
                                 }), pieces.end());
            }
            if (ng_on.any())
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                 if (p.kind > 2 || p.owner < 0 || p.owner >= 25 || !ng_on.test(std::size_t(p.owner))) return false;
                                 // (a dropped hardware entry across the edge keeps its native
                                 // part: the GBA's own clip)
                                 return !(p.x >= 0 && p.x + piece_w(p) <= 240 && p.y >= 0 && p.y + piece_h(p) <= 160);
                             }), pieces.end());
        }
        // (round 34, slot 6; the user) Room 333: the two monkeys (012, 013)
        // flee left hopping (anim 26) along the back wall; the game hides them at
        // 232,112, just past the native picture, and walking left later showed
        // the old copies strolling through the room. Hidden after their run, each
        // hops on (its own hop, at the pace it ran) and is cut at the room's left
        // edge (world x 104), where it is gone for the room; nothing else of them
        // is drawn meanwhile. MOTHER3_WS_HOP_OUT=0: off.
        // (round 34; the user) a ROM copy's depth among the sprites: by its own
        // feet, as the guest ranks an actor standing there (copy_order)
        auto copy_rank = [&](int id, int y16) {
            for (int i = 0; i < actor_count; ++i)
                if (actors[i].id == id && !actors[i].virt) return copy_order(i, y16);
            return 100;
        };
        {
            struct HopOut { std::uint16_t room, sprite, anim; std::int16_t edge_x; };
            static constexpr HopOut kHopOut[] = {{333, 0x012, 26, 104}, {333, 0x013, 26, 104}};
            struct Hop {
                int state = 0;   // 0 watching, 1 hopping, 2 gone
                int x16 = 0, y16 = 0, vx16 = 0;
                std::uint16_t counter = 0;
                std::array<int, 16> hx{};
                int hn = 0;
                std::uint32_t seen_f = 0;
                int last_x16 = 0, last_y16 = 0;
                // (round 36) its hop arc (+0xAE height, +0xB0 tick of +0xB2), as the
                // culled-actor path runs it on (hop_lift): wraps = hops seen restart
                int ae = 0, wraps = 0;
                unsigned hb2 = 0, last_b0 = 0, hop_t = 0;
            };
            static std::array<Hop, 25> hop;
            static unsigned hop_room = 0xFFFF;
            static const bool hop_on = [] { const char* e = std::getenv("MOTHER3_WS_HOP_OUT"); return !(e && *e == '0'); }();
            // (round 36, slot 6) and on a state load (guest frame counter not
            // contiguous): reloading slot 6 in room 333 after the hop-out kept both
            // monkeys "gone": missing at the right wall and invisible, native too.
            if (hop_room != froom || !contiguous) { hop.fill(Hop{}); hop_room = froom; }
            std::bitset<25> hop_drop;
            for (int id = 0; hop_on && id < 25; ++id) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                const std::uint16_t spr = m.u16(o + 0x88);
                const HopOut* e = nullptr;
                for (const auto& h : kHopOut)
                    if (h.room == froom && h.sprite == spr) e = &h;
                if (!e) continue;
                Hop& h = hop[std::size_t(id)];
                const bool drawn = (m.u8(o + 0xBC) & 3) == 3;
                const int x16 = m.s16(o), y16 = m.s16(o + 2);
                if (h.state == 0) {
                    if (repeat) {
                        // (a second pass on the same game frame: nothing new to watch)
                    } else if (drawn && m.u8(o + 0x8B) == e->anim) {
                        // its run: the last 16 positions (the pace it hops at)
                        h.hx[std::size_t(h.hn % 16)] = x16; ++h.hn;
                        h.seen_f = std::uint32_t(frame_counter);
                        h.last_x16 = x16; h.last_y16 = y16;
                        const int ae = m.s16(o + 0xAE);
                        const unsigned b0 = m.u16(o + 0xB0), b2 = m.u16(o + 0xB2);
                        if (ae > 0 && b0 < b2) {
                            if (h.hb2 && b0 < h.last_b0) ++h.wraps;
                            h.ae = ae; h.hb2 = b2; h.last_b0 = b0;
                        }
                    } else if (!drawn && h.hn >= 8 && std::uint32_t(frame_counter) - h.seen_f <= 2) {
                        const int n = std::min(h.hn, 16);
                        const int newest = h.hx[std::size_t((h.hn - 1) % 16)], oldest = h.hx[std::size_t((h.hn - n) % 16)];
                        h.vx16 = (newest - oldest) / std::max(1, n - 1);
                        if (h.vx16 < 0) {
                            h.state = 1;
                            h.x16 = h.last_x16; h.y16 = h.last_y16;
                            h.counter = static_cast<std::uint16_t>(m.u16(o + 0x92));
                            // the arc goes on from the tick the culled copy has reached
                            // (one step per guest frame since it was last drawn)
                            // (that path: t = b0 + frames since the frame after the last drawn one)
                            h.hop_t = h.last_b0 + unsigned(std::max<std::int32_t>(
                                          0, std::int32_t(std::uint32_t(frame_counter) - h.seen_f) - 1));
                            std::fprintf(stderr, "[mother3:obj] obj%d hops out from %d,%d at %d/16 px per frame frame=%u\n", id,
                                         h.x16 >> 4, h.y16 >> 4, h.vx16, unsigned(frame_counter));
                        }
                    }
                    if (h.state == 0) continue;
                }
                hop_drop.set(std::size_t(id));
                if (h.state == 2) continue;
                // the hop: its own frames from ROM, on its line
                const unsigned hop_counter0 = h.counter;
                if (!repeat && !anim_frozen) h.x16 += h.vx16;
                Actor tmp{};
                tmp.id = id; tmp.o = o; tmp.palette = m.u8(o + 0x8A) & 15;
                RomFrame f;
                unsigned next = h.counter;
                // (round 36, slot 6; the user) the copy
                // drew on the floor line with no arc and the stored priority: at the
                // hand-over from the culled copy (mid-hop, 11 px up, the map's
                // priority) the monkey dropped 11 px and came out from behind the
                // cage's post. It runs the hop arc on (cycling when the run's hops
                // restarted) and takes the map's priority where it is.
                int lift = 0;
                if (h.ae > 0 && h.hb2 > 0) {
                    unsigned t = h.hop_t;
                    if (h.wraps > 0) t %= h.hb2;
                    if (t < h.hb2) lift = hop_lift(m, h.ae, t, h.hb2);
                    if (!repeat && !anim_frozen) ++h.hop_t;
                }
                ActorPriority hp = stored_priority(m, o);
                {
                    ActorPriority r;
                    if (guest_priority(m, o, h.x16, h.y16, &r, true)) hp = r;
                }
                const int sx = (h.x16 >> 4) - cam_x + shake_x + delta_x, sy = (h.y16 >> 4) - cam_y + shake_y + delta_y - lift;
                const int clip = e->edge_x - cam_x + shake_x + delta_x;
                bool any = false;
                if (!rom_frame(tmp, e->anim, h.counter, &next, &f, true)) {
                    const unsigned count = std::min<unsigned>(m.u16(f.frame), 4);
                    for (unsigned k = 0; k < count; ++k) {
                        const std::uint32_t q = f.frame + 2 + 4 * k;
                        const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
                        const unsigned hw = m.u16(q + 2);
                        Piece p;
                        p.shape = int(hw >> 14); p.size = int((hw >> 12) & 3);
                        if (p.shape >= 3) continue;
                        p.hflip = (hw & 0x400) != 0; p.vflip = (hw & 0x800) != 0;
                        p.x = sx + dx; p.y = sy + dy;
                        p.priority = int((dy >= prio_split ? hp.ba : hp.b9) & 3);
                        p.palette = int(tmp.palette);
                        p.order = copy_rank(id, h.y16);
                        p.kind = 1; p.owner = -1; p.oam = -1;
                        p.from_rom = true;
                        p.rom = f.sheet + (hw & 0x3FF) * 32;
                        p.native = true; p.presented = true; p.fade_hold = true;
                        p.clip_x0 = clip;
                        if (!m.bytes(p.rom, std::size_t(kW[p.shape][p.size]) * kH[p.shape][p.size] / 2)) continue;
                        if (p.x + piece_w(p) > clip) { pieces.push_back(p); any = true; }
                    }
                }
                if (next == h.counter) next = h.counter + 1u;
                h.counter = static_cast<std::uint16_t>((repeat || anim_frozen) ? hop_counter0 : next);
                if (!any) {
                    h.state = 2;
                    std::fprintf(stderr, "[mother3:obj] obj%d hopped out through the room's edge: gone frame=%u\n", id,
                                 unsigned(frame_counter));
                }
            }
            if (hop_drop.any()) {
                for (const auto& p : pieces)
                    if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && hop_drop.test(std::size_t(p.owner)) && p.oam >= 0)
                        suppress_oam_.set(std::size_t(p.oam));
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                 return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && hop_drop.test(std::size_t(p.owner));
                             }), pieces.end());
            }
        }
        // (round 34, slot 7; the user)
        // Room 348's end: the party walks left; Duster, Boney and the monkeys go
        // down at x 488 onto the lift below (y 320), but the game stops Lucas at
        // 488,288 (off the GBA screen), and the exit copy walked him on left out
        // of the output. Stopped there, his copy turns down and walks onto the
        // lift at his pace, then stands there as the others do (the map's
        // priority there, as theirs). MOTHER3_WS_TURN_TO=0: off.
        {
            struct TurnTo { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1, tx, ty; std::uint8_t pace16, end_anim; };
            // (end_anim 0xFF: gone on arrival, as the others are once on the lift)
            static constexpr TurnTo kTurnTo[] = {{348, 0x004, 480, 284, 496, 292, 488, 320, 16, 0xFF}};
            struct Turn { int state = 0, still = 0, x16 = 0, y16 = 0; std::uint16_t counter = 0; int px16 = 0, py16 = 0; };
            static std::array<Turn, 25> turn;
            static unsigned turn_room = 0xFFFF;
            static const bool turn_on = [] { const char* e = std::getenv("MOTHER3_WS_TURN_TO"); return !(e && *e == '0'); }();
            if (turn_room != froom) { turn.fill(Turn{}); turn_room = froom; }
            std::bitset<25> turn_drop;
            for (int id = 0; turn_on && id < 25; ++id) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                const std::uint16_t spr = m.u16(o + 0x88);
                const TurnTo* e = nullptr;
                for (const auto& t : kTurnTo)
                    if (t.room == froom && t.sprite == spr) e = &t;
                if (!e) continue;
                Turn& t = turn[std::size_t(id)];
                const int x16 = m.s16(o), y16 = m.s16(o + 2);
                if (t.state == 0) {
                    const bool in_box = (x16 >> 4) >= e->x0 && (x16 >> 4) <= e->x1 && (y16 >> 4) >= e->y0 && (y16 >> 4) <= e->y1;
                    t.still = (in_box && x16 == t.px16 && y16 == t.py16) ? t.still + 1 : 0;
                    t.px16 = x16; t.py16 = y16;
                    if (t.still >= 3 && (m.u8(o + 0xC8) & 0x80) && (m.u8(o + 0xBC) & 3) == 3) {
                        t.state = 1; t.x16 = x16; t.y16 = y16; t.counter = 0;
                        std::fprintf(stderr, "[mother3:obj] obj%d stopped at %d,%d: turns to %d,%d as the others frame=%u\n", id,
                                     x16 >> 4, y16 >> 4, e->tx, e->ty, unsigned(frame_counter));
                    }
                    if (t.state == 0) continue;
                }
                turn_drop.set(std::size_t(id));
                const int tx16 = e->tx * 16, ty16 = e->ty * 16;
                const int ddx = std::clamp(tx16 - t.x16, -int(e->pace16), int(e->pace16));
                const int ddy = std::clamp(ty16 - t.y16, -int(e->pace16), int(e->pace16));
                if (!repeat && !anim_frozen) { t.x16 += ddx; t.y16 += ddy; }
                const bool walking = ddx || ddy;
                if (!walking && e->end_anim == 0xFF) continue;   // on the lift: gone
                const unsigned anim = walking ? (8u | facing(ddx, ddy)) : e->end_anim;
                Actor tmp{};
                tmp.id = id; tmp.o = o; tmp.palette = m.u8(o + 0x8A) & 15;
                RomFrame f;
                unsigned next = t.counter;
                ActorPriority pr{};
                pr.b9 = m.u8(o + 0xB9); pr.ba = m.u8(o + 0xBA);
                guest_priority(m, o, t.x16, t.y16, &pr, true);
                const int sx = (t.x16 >> 4) - cam_x + shake_x + delta_x, sy = (t.y16 >> 4) - cam_y + shake_y + delta_y;
                if (!rom_frame(tmp, anim, walking ? t.counter : 0u, &next, &f, true)) {
                    const unsigned count = std::min<unsigned>(m.u16(f.frame), 4);
                    for (unsigned k = 0; k < count; ++k) {
                        const std::uint32_t q = f.frame + 2 + 4 * k;
                        const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
                        const unsigned hw = m.u16(q + 2);
                        Piece p;
                        p.shape = int(hw >> 14); p.size = int((hw >> 12) & 3);
                        if (p.shape >= 3) continue;
                        p.hflip = (hw & 0x400) != 0; p.vflip = (hw & 0x800) != 0;
                        p.x = sx + dx; p.y = sy + dy;
                        p.priority = int((dy >= prio_split ? pr.ba : pr.b9) & 3);
                        p.palette = int(tmp.palette);
                        p.order = copy_rank(id, t.y16);
                        p.kind = 1; p.owner = -1; p.oam = -1;
                        p.from_rom = true;
                        p.rom = f.sheet + (hw & 0x3FF) * 32;
                        p.presented = true;
                        if (!m.bytes(p.rom, std::size_t(kW[p.shape][p.size]) * kH[p.shape][p.size] / 2)) continue;
                        pieces.push_back(p);
                    }
                }
                if (walking && !repeat && !anim_frozen) {
                    if (next == t.counter) next = t.counter + 1u;
                    t.counter = static_cast<std::uint16_t>(next);
                }
            }
            if (turn_drop.any()) {
                for (const auto& p : pieces)
                    if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && turn_drop.test(std::size_t(p.owner)) && p.oam >= 0)
                        suppress_oam_.set(std::size_t(p.oam));
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                 return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && turn_drop.test(std::size_t(p.owner));
                             }), pieces.end());
            }
        }
        // (round 34, slot 8; the user) Room 174: the script walks Doria (075) up out of the GBA
        // picture and leaves Kumatora (00C) standing at the top, then puts each
        // on the stairs' top (168,456), off the GBA screen, and climbs her down.
        // The margins showed the jump (Doria's exit copy also walked on up and
        // slid back 46 px in 10 frames; Kumatora's travel copy was 65 px short).
        // Now a copy walks from where the actor is to the stairs' top at her own
        // pace: Doria from the frame the GBA picture last shows her, Kumatora
        // from Doria's arrival below (she then waits there facing the stairs).
        // If the put comes first, the copy still walks there at that pace and
        // then plays the actor's own frames from the put on, late, drawn
        // instead of her, catching up only while she stands. MOTHER3_WS_PATH_TO=0: off.
        {
            struct PathTo {
                std::uint16_t room, sprite;
                std::int16_t x0, y0, x1, y1;   // the actor's own box to start from
                bool on_walk;                  // ...walking (else standing)
                std::uint16_t after;           // or 0: another sprite standing in its box first
                std::int16_t ax0, ay0, ax1, ay1;
                std::int16_t tx, ty;           // the put spot
                std::uint8_t pace16, wait_anim;
                // (round 37) a corner on the way (0,0: none), and heir: no put
                // of its own; the other actor of this sprite standing on tx,ty
                // (shown by the game meanwhile) is not drawn until the copy
                // gets there, then the game draws it (hand-over)
                std::int16_t wx = 0, wy = 0;
                bool heir = false;
                std::uint32_t script = 0;      // heir: only in this room script (gGame+0x8498),
                std::int16_t line = -1;        // ... on this event line (gGame+0x845C), in a scene
                bool shadow = false;           // (round 37) the copy has the actor's shadow
            };
            static constexpr PathTo kPathTo[] = {
                {174, 0x075, 230, 456, 246, 463, true, 0, 0, 0, 0, 0, 168, 456, 8, 4},
                {174, 0x00C, 266, 449, 278, 461, false, 0x075, 146, 524, 154, 532, 168, 456, 8, 4},
                // (round 37, user slot 1)
                // Room 98, script line 6: Mr. Saturn (0x297) walks down the log and
                // left at 0.5 px per frame, stops at 360,527 (left of the native
                // picture, under its bottom bar) and is hidden there while the
                // gameplay Saturn (same sprite) is shown at 376,559, 16 px right
                // and 32 px down, off the native picture. The copy walks on
                // down-right to 376,543 and down to 376,559 at his pace, then hands
                // over to the gameplay one.
                {98, 0x297, 358, 525, 362, 529, false, 0, 0, 0, 0, 0, 376, 559, 8, 0, 376, 543, true, 0x0922DA58, 1, true},
            };
            struct RecPiece { Piece p; std::vector<std::uint8_t> bytes; int rx = 0, ry = 0; };
            struct RecFrame { int x16 = 0, y16 = 0; std::vector<RecPiece> pcs; };
            struct PathSt {
                int state = 0;   // 0 watching, 1 walking there, 2 waiting there, 3 playing late, 4 done
                int n1 = 0, heir = -1;   // (round 37) frames to the corner; the heir's slot
                int x16 = 0, y16 = 0, sx16 = 0, sy16 = 0, k = 0, n = 0;
                std::uint16_t counter = 0;
                bool late = false;
                int done_age = 0;
                std::deque<RecFrame> q;
                RecFrame last;
            };
            static std::array<PathSt, 25> pst;
            static unsigned path_room = 0xFFFF;
            static const bool path_on = [] { const char* e = std::getenv("MOTHER3_WS_PATH_TO"); return !(e && *e == '0'); }();
            if (path_room != froom) { for (auto& s : pst) s = PathSt{}; path_room = froom; path_block_.reset(); }
            std::bitset<25> path_drop;
            auto still_in = [&](std::uint16_t sprite, int x0, int y0, int x1, int y1) {
                for (int j = 0; j < 25; ++j) {
                    const std::uint32_t oj = kObjects + kObjectStride * std::uint32_t(j);
                    if (m.u16(oj + 0x88) != sprite) continue;
                    const int jx = m.s16(oj) >> 4, jy = m.s16(oj + 2) >> 4;
                    if (jx >= x0 && jx <= x1 && jy >= y0 && jy <= y1 && !(m.u8(oj + 0x8B) & 8)) return true;
                }
                return false;
            };
            for (int id = 0; path_on && id < 25; ++id) {
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                const std::uint16_t spr = m.u16(o + 0x88);
                const PathTo* e = nullptr;
                for (const auto& pt : kPathTo)
                    if (pt.room == froom && pt.sprite == spr) e = &pt;
                PathSt& s = pst[std::size_t(id)];
                if (!e) { if (s.state) { s = PathSt{}; path_block_.reset(std::size_t(id)); } continue; }
                const int x16 = m.s16(o), y16 = m.s16(o + 2);
                const unsigned anim = m.u8(o + 0x8B);
                const bool step = !repeat && !anim_frozen;
                if (s.state == 4) {
                    if (step && ++s.done_age > 60) {
                        path_block_.reset(std::size_t(id));
                        if (s.heir >= 0) path_block_.reset(std::size_t(s.heir));
                    }
                    continue;
                }
                const int tx16 = e->tx * 16, ty16 = e->ty * 16;
                const bool put = !e->heir && std::abs(x16 - tx16) <= 2 * 16 && y16 >= ty16 - 2 * 16 && y16 <= ty16 + 6 * 16;
                const int wx16 = e->wx * 16, wy16 = e->wy * 16;
                const bool corner = e->wx || e->wy;
                if (s.state == 0) {
                    if (repeat) continue;
                    if (e->heir && (m.u8(kGame) != 1 || m.u32(kRoomScript) != e->script || int(m.u16(kGame + 0x845C)) != e->line))
                        continue;
                    const bool in_box = (x16 >> 4) >= e->x0 && (x16 >> 4) <= e->x1 && (y16 >> 4) >= e->y0 && (y16 >> 4) <= e->y1;
                    const bool go = in_box && (e->on_walk ? (anim & 8) != 0
                                                          : !(anim & 8) && (!e->after || still_in(e->after, e->ax0, e->ay0, e->ax1, e->ay1)));
                    // (an heir entry also from the frame the game hides it there)
                    const unsigned bc3 = m.u8(o + 0xBC) & 3u;
                    if (!go || !(bc3 == 3 || (e->heir && bc3 == 2))) continue;
                    s.state = 1; s.sx16 = s.x16 = x16; s.sy16 = s.y16 = y16; s.k = 0; s.counter = 0;
                    if (corner) {
                        s.n1 = (std::max(std::abs(wx16 - x16), std::abs(wy16 - y16)) + e->pace16 - 1) / e->pace16;
                        s.n = s.n1 + (std::max(std::abs(tx16 - wx16), std::abs(ty16 - wy16)) + e->pace16 - 1) / e->pace16;
                    } else {
                        s.n1 = 0;
                        s.n = (std::max(std::abs(tx16 - x16), std::abs(ty16 - y16)) + e->pace16 - 1) / e->pace16;
                    }
                    tracks_[std::size_t(id)] = Track{};
                    guards_[std::size_t(id)] = Guard{};
                    std::fprintf(stderr, "[mother3:obj] obj%d walks to its put spot: %d,%d -> %d,%d (%d frames at %d/16)%s frame=%u\n",
                                 id, x16 >> 4, y16 >> 4, e->tx, e->ty, s.n, int(e->pace16),
                                 e->heir ? ", then hands over" : "", unsigned(frame_counter));
                }
                path_block_.set(std::size_t(id));
                path_drop.set(std::size_t(id));
                // (round 37) the heir: the other actor of this sprite on the put
                // spot is not drawn (nor guarded) until the copy gets there
                if (e->heir) {
                    for (int j = 0; j < 25; ++j) {
                        if (j == id) continue;
                        const std::uint32_t oj = kObjects + kObjectStride * std::uint32_t(j);
                        if (m.u16(oj + 0x88) != e->sprite) continue;
                        if (std::abs((m.s16(oj) >> 4) - e->tx) > 2 || std::abs((m.s16(oj + 2) >> 4) - e->ty) > 2) continue;
                        if (s.heir != j)
                            std::fprintf(stderr, "[mother3:obj] obj%d's heir obj%d at %d,%d: not drawn until the copy gets there frame=%u\n",
                                         id, j, m.s16(oj) >> 4, m.s16(oj + 2) >> 4, unsigned(frame_counter));
                        s.heir = j;
                        path_drop.set(std::size_t(j));
                        path_block_.set(std::size_t(j));
                    }
                }
                const int scx = -cam_x + shake_x + delta_x, scy = -cam_y + shake_y + delta_y;
                // its own pieces this frame, on its spot (the put frame's OAM may
                // still show the old look where it was: no frame of its own yet)
                const int ax0 = (x16 >> 4) + scx, ay0 = (y16 >> 4) + scy;
                auto own_piece = [&](const Piece& p) {
                    return p.owner == id && !p.affine && p.kind <= 1 && p.x - ax0 >= -40 && p.x - ax0 <= 32 &&
                           p.y - ay0 >= -56 && p.y - ay0 <= 16;
                };
                bool has_own = false;
                for (const auto& p : pieces) if (own_piece(p)) { has_own = true; break; }
                // the actor's own frame from its put on (pieces and tiles)
                if (step && has_own && (put || s.late || s.state == 3) && s.state != 2) {
                    if (!s.late && s.state == 1)
                        std::fprintf(stderr, "[mother3:obj] obj%d put on its spot before its copy got there: it follows late frame=%u\n",
                                     id, unsigned(frame_counter));
                    s.late = true;
                    RecFrame fr;
                    fr.x16 = x16; fr.y16 = y16;
                    const int ax = (x16 >> 4) + scx, ay = (y16 >> 4) + scy;
                    for (const auto& p : pieces) {
                        if (!own_piece(p)) continue;
                        RecPiece r; r.p = p; r.rx = p.x - ax; r.ry = p.y - ay;
                        r.p.oam = -1; r.p.owner = -1; r.p.native = true; r.p.presented = true;
                        if (p.kind == 0 && !p.from_rom && m.vram) {
                            const int nt = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                            r.bytes.assign(std::size_t(nt) * 32, 0);
                            for (int t = 0; t < nt; ++t) {
                                const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                                if (off + 32 > 0x18000) break;
                                std::memcpy(r.bytes.data() + std::size_t(t) * 32, m.vram + off, 32);
                            }
                        }
                        fr.pcs.push_back(std::move(r));
                    }
                    s.q.push_back(std::move(fr));
                }
                if (s.state == 2 && put && has_own) {
                    // on time: the actor is put where its copy waits
                    std::fprintf(stderr, "[mother3:obj] obj%d put where its copy waited: handed over frame=%u\n", id,
                                 unsigned(frame_counter));
                    s.state = 4; s.done_age = 0;
                    path_drop.reset(std::size_t(id));
                    continue;
                }
                if (s.state == 3) {
                    // late: its own frames in order; a stand is passed over (the delay closes)
                    if (step) {
                        auto same = [&](std::size_t i, std::size_t j) { return s.q[i].x16 == s.q[j].x16 && s.q[i].y16 == s.q[j].y16; };
                        while (s.q.size() > 7) {
                            bool st = true;
                            for (std::size_t j = 1; j < 7 && st; ++j) st = same(0, j);
                            if (!st) break;
                            s.q.pop_front();
                        }
                        // every frame left is a stand where the actor now stands: caught up
                        bool all_still = s.q.size() >= 2;
                        for (std::size_t j = 1; j < s.q.size() && all_still; ++j) all_still = same(0, j);
                        if (all_still) { s.last = std::move(s.q.back()); s.q.clear(); }
                        else if (!s.q.empty()) { s.last = std::move(s.q.front()); s.q.pop_front(); }
                    }
                    const int late_rank = copy_rank(id, s.last.y16);
                    for (const auto& r : s.last.pcs) {
                        Piece p = r.p;
                        p.order = late_rank;
                        p.x = (s.last.x16 >> 4) + scx + r.rx; p.y = (s.last.y16 >> 4) + scy + r.ry;
                        if (!r.bytes.empty()) p.own_tiles = r.bytes.data();
                        pieces.push_back(p);
                    }
                    // own_tiles point into s.last until this view's next frame
                    if (step && s.q.empty()) {
                        std::fprintf(stderr, "[mother3:obj] obj%d late copy caught up at %d,%d: handed over frame=%u\n", id,
                                     s.last.x16 >> 4, s.last.y16 >> 4, unsigned(frame_counter));
                        s.state = 4; s.done_age = 0;
                    }
                    continue;
                }
                // walking there (state 1) or waiting there (state 2), from ROM
                if (s.state == 1 && step) {
                    ++s.k;
                    const int k = std::min(s.k, s.n);
                    // along the straight line, the longer axis at its pace
                    // (round 37: two legs with a corner on the way)
                    if (corner && k <= s.n1) {
                        s.x16 = s.sx16 + (wx16 - s.sx16) * k / std::max(1, s.n1);
                        s.y16 = s.sy16 + (wy16 - s.sy16) * k / std::max(1, s.n1);
                    } else if (corner) {
                        s.x16 = wx16 + (tx16 - wx16) * (k - s.n1) / std::max(1, s.n - s.n1);
                        s.y16 = wy16 + (ty16 - wy16) * (k - s.n1) / std::max(1, s.n - s.n1);
                    } else {
                        s.x16 = s.sx16 + (tx16 - s.sx16) * k / std::max(1, s.n);
                        s.y16 = s.sy16 + (ty16 - s.sy16) * k / std::max(1, s.n);
                    }
                }
                const bool walking = s.state == 1;
                const bool leg1 = corner && s.k <= s.n1;
                const unsigned want = !walking ? unsigned(e->wait_anim)
                                      : leg1   ? (8u | facing(wx16 - s.sx16, wy16 - s.sy16))
                                      : corner ? (8u | facing(tx16 - wx16, ty16 - wy16))
                                               : (8u | facing(tx16 - s.sx16, ty16 - s.sy16));
                Actor tmp{};
                tmp.id = id; tmp.o = o; tmp.palette = m.u8(o + 0x8A) & 15;
                RomFrame f;
                unsigned next = s.counter;
                ActorPriority pr{};
                pr.b9 = m.u8(o + 0xB9); pr.ba = m.u8(o + 0xBA);
                guest_priority(m, o, s.x16, s.y16, &pr, true);
                const int sx = (s.x16 >> 4) + scx, sy = (s.y16 >> 4) + scy;
                if (!rom_frame(tmp, want, walking ? s.counter : 0u, &next, &f, true)) {
                    const unsigned count = std::min<unsigned>(m.u16(f.frame), 4);
                    for (unsigned kk = 0; kk < count; ++kk) {
                        const std::uint32_t q = f.frame + 2 + 4 * kk;
                        const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
                        const unsigned hw = m.u16(q + 2);
                        Piece p;
                        p.shape = int(hw >> 14); p.size = int((hw >> 12) & 3);
                        if (p.shape >= 3) continue;
                        p.hflip = (hw & 0x400) != 0; p.vflip = (hw & 0x800) != 0;
                        p.x = sx + dx; p.y = sy + dy;
                        p.priority = int((dy >= prio_split ? pr.ba : pr.b9) & 3);
                        p.palette = int(tmp.palette);
                        p.order = copy_rank(id, s.y16);
                        p.kind = 1; p.owner = -1; p.oam = -1;
                        p.from_rom = true;
                        p.rom = f.sheet + (hw & 0x3FF) * 32;
                        p.native = true; p.presented = true;
                        if (!m.bytes(p.rom, std::size_t(kW[p.shape][p.size]) * kH[p.shape][p.size] / 2)) continue;
                        pieces.push_back(p);
                    }
                }
                // (round 37) its shadow (sub_08032824's template, tiles resident at 0x3C0+), as the guest draws it
                if (e->shadow) {
                    const unsigned c7 = m.u8(o + 0xC7), smode = (m.u8(o + 0xC9) >> 1) & 3;
                    const std::uint32_t tmpl = m.u32(kSomeBlend + (smode == 1 ? 0x121A8 : 0x121AC));
                    if (!((c7 & 2) || smode == 3 || (m.u8(m.u32(o + 0x18)) & 0x80)) && m.bytes(tmpl, 2)) {
                        const unsigned scount = std::min<unsigned>(m.u16(tmpl), 4);
                        for (unsigned kk = 0; kk < scount; ++kk) {
                            const std::uint32_t q = tmpl + 2 + 6 * kk;
                            if (!m.bytes(q, 6)) break;
                            Piece p;
                            p.shape = int(m.u8(q + 1) >> 6);
                            const unsigned b3 = m.u8(q + 3);
                            p.size = int(b3 >> 6);
                            if (p.shape >= 3) continue;
                            p.hflip = (b3 & 0x10) != 0; p.vflip = (b3 & 0x20) != 0;
                            p.x = sx + static_cast<std::int8_t>(m.u8(q + 2));
                            p.y = sy + m.u8(o + 0xB4) + static_cast<std::int8_t>(m.u8(q));
                            p.priority = int(pr.b8 & 3);
                            p.palette = 0; p.order = 127;
                            p.kind = 2; p.owner = -1; p.oam = -1;
                            p.tile = (m.u16(q + 4) & 0x3FF) + 0x3C0;
                            p.native = true; p.presented = true;
                            pieces.push_back(p);
                        }
                    }
                }
                if (walking && step) {
                    if (next == s.counter) next = s.counter + 1u;
                    s.counter = static_cast<std::uint16_t>(next);
                    if (s.k >= s.n && e->heir) {
                        // (round 37) on the heir's spot: the game draws the heir from the next frame
                        s.state = 4; s.done_age = 0;
                        std::fprintf(stderr, "[mother3:obj] obj%d copy on the spot: handed over to obj%d frame=%u\n", id, s.heir,
                                     unsigned(frame_counter));
                    } else if (s.k >= s.n) {
                        s.state = s.late ? 3 : 2;
                        std::fprintf(stderr, "[mother3:obj] obj%d copy on its put spot%s frame=%u\n", id,
                                     s.late ? ": plays the actor's frames late" : ": waits there", unsigned(frame_counter));
                    }
                }
            }
            if (path_drop.any()) {
                for (const auto& p : pieces)
                    if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && path_drop.test(std::size_t(p.owner)) && p.oam >= 0)
                        suppress_oam_.set(std::size_t(p.oam));
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                 return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && path_drop.test(std::size_t(p.owner));
                             }), pieces.end());
            }
        }
        // (round 38, user slot 7) Room 228, chapter 8's first scene (event line 3): the party walks
        // right along y 216 above the limousine and stops off the GBA screen at
        // x 392..440 (Boney, Kumatora, Lucas, Duster; the output's right edge is
        // world x 440 there), Kumatora says she has to go the long way round, and
        // one frame after the box closes the script puts Lucas, Kumatora, Duster
        // and Boney, 32 frames apart, on 399,300 below the limo (output x 343, in
        // the right margin) and walks each left at 0.5 px a frame to the door
        // (272,300), up to 272,284, hidden there. The limo's front end is beyond
        // the output's edge: the way round is off the output. The margins showed
        // each member pop in on the put spot, or (the box closed quickly: the put
        // came before the continuity's exit copy had left) walk down over the
        // limo's front, the 96-px converge threshold deciding which.
        // Now each member's copy walks on right out of the output from where it
        // stops (its walk cycle running), and comes back below from beyond the
        // output's edge walking left at its own pace, in put order, entries at
        // least 32 frames apart; it stands in line on 399,300 (+16 px per member
        // not yet put before it) until its put, where the game draws it from then
        // on. Put before its copy gets there (the line closed early), it follows
        // late: from the put on the actor's own frames are recorded, and the copy,
        // once on the put spot, plays them in order (its own walk cycle while the
        // actor walks on the same way), boards late and vanishes in the door.
        // The chauffeur (0x278) beside the door then waits: his first step off
        // 248,296 and what follows are played late, from 10 frames after the last
        // copy boarded, and the delay closes on his 86-frame stand at 376,248.
        // MOTHER3_WS_LIMO_WALKAROUND=0: off (the continuity as before);
        // MOTHER3_WS_LIMO_CHAUFFEUR_WAIT=0: the chauffeur on the game's time.
        {
            static const bool wa_on = [] { const char* e = std::getenv("MOTHER3_WS_LIMO_WALKAROUND"); return !(e && *e == '0'); }();
            static const bool chf_on = [] { const char* e = std::getenv("MOTHER3_WS_LIMO_CHAUFFEUR_WAIT"); return !(e && *e == '0'); }();
            static const bool wa_trace = [] { const char* e = std::getenv("MOTHER3_WS_LIMO_TRACE"); return e && *e == '1'; }();
            static constexpr std::uint16_t kWaSprite[4] = {0x004, 0x00C, 0x00F, 0x009};   // put order
            constexpr std::uint16_t kWaChauffeur = 0x278;
            constexpr int kWaTopY = 216, kWaBotY = 300, kWaPutX = 399, kWaGap = 16, kWaStagger = 32, kWaPace16 = 8;
            struct WaPiece { Piece p; std::vector<std::uint8_t> bytes; int rx = 0, ry = 0; };
            struct WaFrame { int x16 = 0, y16 = 0; unsigned anim = 0; std::vector<WaPiece> pcs; };
            struct WaSt {
                // 0 watching, 1 top exit (chauffeur: held), 2 off the output (chauffeur: late),
                // 3 in below / in line, 4 late, 5 handed over, 6 finished
                int state = 0;
                int id = -1;
                int x16 = 0, y16 = 0;
                std::uint16_t counter = 0, run_counter = 0;
                bool run_valid = false, walking = false, put = false, own_walk = true;
                int entered = -1, done_tick = -1, age = 0;
                std::deque<WaFrame> q;
                WaFrame last;
            };
            static std::array<WaSt, 5> wa;   // [4]: the chauffeur
            static unsigned wa_room = 0xFFFF;
            static int wa_tick = 0;
            auto wa_release = [&](WaSt& s) {
                if (s.id >= 0 && s.state) path_block_.reset(std::size_t(s.id));
                s = WaSt{};
            };
            if (wa_room != froom || !contiguous) {
                for (auto& s : wa) wa_release(s);
                wa_room = froom;
            }
            const bool step = !repeat && !anim_frozen;
            if (step) ++wa_tick;
            const bool scene = wa_on && froom == 228 && m.u16(kGame + 0x845C) == 3;
            const int scx = -cam_x + shake_x + delta_x, scy = -cam_y + shake_y + delta_y;
            const int out_r = left_ + width_;   // the output's right edge, native-relative (left_ <= 0)
            std::bitset<25> wa_drop;
            auto wobj = [&](int id) { return kObjects + kObjectStride * std::uint32_t(id); };
            auto find_sprite = [&](std::uint16_t spr) {
                for (int j = 0; j < 25; ++j)
                    if (m.u16(wobj(j) + 0x88) == spr && (m.u8(wobj(j) + 0xBC) & 3)) return j;
                return -1;
            };
            // a ROM frame of the actor's sprite on x16,y16 (and its shadow, as the
            // guest draws it); the leftmost native-relative px of its pieces
            // (below the limo: the priority the script fixes at the put, CMD 0x63 1:
            // 1/1/1, in front of the limo's BG1; above it the map rule, 3: behind)
            auto draw_rom = [&](int id, unsigned anim, bool walking, std::uint16_t& counter, int x16, int y16, bool advance,
                                bool add, bool below = false, int prio = -1) {
                const std::uint32_t o = wobj(id);
                Actor tmp{};
                tmp.id = id; tmp.o = o; tmp.palette = m.u8(o + 0x8A) & 15;
                RomFrame f;
                unsigned next = counter;
                ActorPriority pr{};
                pr.b9 = m.u8(o + 0xB9); pr.ba = m.u8(o + 0xBA);
                if (prio >= 0) pr = ActorPriority{unsigned(prio), unsigned(prio), unsigned(prio)};   // (round 38, room 261's loop entrance)
                else if (below) pr = (m.u8(o + 0xC7) & 1) ? stored_priority(m, o) : ActorPriority{1, 1, 1};
                else guest_priority(m, o, x16, y16, &pr, true);
                const int sx = (x16 >> 4) + scx, sy = (y16 >> 4) + scy;
                int minx = 1 << 30;
                if (!rom_frame(tmp, anim, walking ? counter : 0u, &next, &f, true)) {
                    const unsigned count = std::min<unsigned>(m.u16(f.frame), 4);
                    for (unsigned kk = 0; kk < count; ++kk) {
                        const std::uint32_t q = f.frame + 2 + 4 * kk;
                        const int dy = static_cast<std::int8_t>(m.u8(q)), dx = static_cast<std::int8_t>(m.u8(q + 1));
                        const unsigned hw = m.u16(q + 2);
                        Piece p;
                        p.shape = int(hw >> 14); p.size = int((hw >> 12) & 3);
                        if (p.shape >= 3) continue;
                        p.hflip = (hw & 0x400) != 0; p.vflip = (hw & 0x800) != 0;
                        p.x = sx + dx; p.y = sy + dy;
                        p.priority = int((dy >= prio_split ? pr.ba : pr.b9) & 3);
                        p.palette = int(tmp.palette);
                        p.order = copy_rank(id, y16);
                        p.kind = 1; p.owner = -1; p.oam = -1;
                        p.from_rom = true;
                        p.rom = f.sheet + (hw & 0x3FF) * 32;
                        p.native = true; p.presented = true;
                        if (!m.bytes(p.rom, std::size_t(kW[p.shape][p.size]) * kH[p.shape][p.size] / 2)) continue;
                        minx = std::min(minx, p.x);
                        if (add) pieces.push_back(p);
                    }
                }
                if (add) {
                    const unsigned c7 = m.u8(o + 0xC7), smode = (m.u8(o + 0xC9) >> 1) & 3;
                    const std::uint32_t tmpl = m.u32(kSomeBlend + (smode == 1 ? 0x121A8 : 0x121AC));
                    if (!((c7 & 2) || smode == 3 || (m.u8(m.u32(o + 0x18)) & 0x80)) && m.bytes(tmpl, 2)) {
                        const unsigned scount = std::min<unsigned>(m.u16(tmpl), 4);
                        for (unsigned kk = 0; kk < scount; ++kk) {
                            const std::uint32_t q = tmpl + 2 + 6 * kk;
                            if (!m.bytes(q, 6)) break;
                            Piece p;
                            p.shape = int(m.u8(q + 1) >> 6);
                            const unsigned b3 = m.u8(q + 3);
                            p.size = int(b3 >> 6);
                            if (p.shape >= 3) continue;
                            p.hflip = (b3 & 0x10) != 0; p.vflip = (b3 & 0x20) != 0;
                            p.x = sx + static_cast<std::int8_t>(m.u8(q + 2));
                            p.y = sy + m.u8(o + 0xB4) + static_cast<std::int8_t>(m.u8(q));
                            p.priority = int(pr.b8 & 3);
                            p.palette = 0; p.order = 127;
                            p.kind = 2; p.owner = -1; p.oam = -1;
                            p.tile = (m.u16(q + 4) & 0x3FF) + 0x3C0;
                            p.native = true; p.presented = true;
                            pieces.push_back(p);
                        }
                    }
                }
                if (wa_trace && add)
                    std::fprintf(stderr, "[mother3:limo] obj%d rom anim %02X tick %u at %d,%d%s frame=%u\n", id, anim,
                                 walking ? unsigned(counter) : 0u, x16, y16, below ? " below" : "", unsigned(frame_counter));
                if (advance && walking) {
                    if (next == counter) next = counter + 1u;
                    counter = static_cast<std::uint16_t>(next);
                }
                return minx;
            };
            // the actor's own frame this frame (pieces, tiles; its shadow too)
            auto record = [&](int id, WaFrame* fr) {
                const std::uint32_t o = wobj(id);
                fr->x16 = m.s16(o); fr->y16 = m.s16(o + 2); fr->anim = m.u8(o + 0x8B);
                fr->pcs.clear();
                const int ax = (fr->x16 >> 4) + scx, ay = (fr->y16 >> 4) + scy;
                for (const auto& p : pieces) {
                    if (p.owner != id || p.affine || p.kind > 2 || p.x - ax < -40 || p.x - ax > 32 || p.y - ay < -56 || p.y - ay > 16)
                        continue;
                    WaPiece r; r.p = p; r.rx = p.x - ax; r.ry = p.y - ay;
                    r.p.oam = -1; r.p.owner = -1; r.p.native = true; r.p.presented = true;
                    if (p.kind == 0 && !p.from_rom && m.vram) {
                        const int nt = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                        r.bytes.assign(std::size_t(nt) * 32, 0);
                        for (int t = 0; t < nt; ++t) {
                            const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                            if (off + 32 > 0x18000) break;
                            std::memcpy(r.bytes.data() + std::size_t(t) * 32, m.vram + off, 32);
                        }
                    }
                    fr->pcs.push_back(std::move(r));
                }
                return !fr->pcs.empty();
            };
            auto draw_rec = [&](int id, const WaFrame& fr) {
                if (wa_trace)
                    std::fprintf(stderr, "[mother3:limo] obj%d rec anim %02X at %d,%d (%zu pieces) frame=%u\n", id, fr.anim, fr.x16,
                                 fr.y16, fr.pcs.size(), unsigned(frame_counter));
                const int rank = copy_rank(id, fr.y16);
                for (const auto& r : fr.pcs) {
                    Piece p = r.p;
                    if (p.kind != 2) p.order = rank;
                    p.x = (fr.x16 >> 4) + scx + r.rx; p.y = (fr.y16 >> 4) + scy + r.ry;
                    if (!r.bytes.empty()) p.own_tiles = r.bytes.data();
                    pieces.push_back(p);
                }
            };
            // late: the recorded frames in order, a stand passed over (the delay closes)
            auto play = [&](WaSt& s) {
                auto same = [&](std::size_t i, std::size_t j) {
                    return s.q[i].x16 == s.q[j].x16 && s.q[i].y16 == s.q[j].y16 && s.q[i].anim == s.q[j].anim;
                };
                while (s.q.size() > 7) {
                    bool st = true;
                    for (std::size_t j = 1; j < 7 && st; ++j) st = same(0, j);
                    if (!st) break;
                    s.q.pop_front();
                }
                bool all_still = s.q.size() >= 2;
                for (std::size_t j = 1; j < s.q.size() && all_still; ++j) all_still = same(0, j);
                if (all_still) { s.last = std::move(s.q.back()); s.q.clear(); }
                else if (!s.q.empty()) { s.last = std::move(s.q.front()); s.q.pop_front(); }
            };
            for (int k = 0; k < 4; ++k) {
                WaSt& s = wa[std::size_t(k)];
                int puts_done = 0;
                for (int j = 0; j < k; ++j) puts_done += wa[std::size_t(j)].put ? 1 : 0;
                const int id = s.id >= 0 ? s.id : find_sprite(kWaSprite[k]);
                if (id < 0) { if (s.state) wa_release(s); continue; }
                const std::uint32_t o = wobj(id);
                if (m.u16(o + 0x88) != kWaSprite[k]) { wa_release(s); continue; }
                const int ax16 = m.s16(o), ay16 = m.s16(o + 2);
                const unsigned aanim = m.u8(o + 0x8B);
                if (wa_trace && scene)
                    std::fprintf(stderr, "[mother3:limo] obj%d guest anim %02X at %d,%d bc %u state %d frame=%u\n", id, aanim, ax16, ay16,
                                 unsigned(m.u8(o + 0xBC) & 3), s.state, unsigned(frame_counter));
                if (s.state == 6) continue;
                if (s.state == 5) {
                    if (step && ++s.age > 60) { path_block_.reset(std::size_t(id)); s.state = 6; }
                    continue;
                }
                if (s.state == 0) {
                    if (!scene || !step || m.u8(kGame) != 1) continue;
                    // its walk right off the GBA screen (the counter its walk cycle is on)
                    if ((ay16 >> 4) == kWaTopY && aanim == 0x0E) {
                        s.run_counter = anim_[std::size_t(id)].counter; s.run_valid = true;
                        continue;
                    }
                    const bool stop = (ay16 >> 4) == kWaTopY && (ax16 >> 4) >= 386 && (ax16 >> 4) <= 448 && !(aanim & 8) &&
                                      (m.u8(o + 0xC8) & 0x80) && s.run_valid;
                    s.run_valid = false;
                    if (!stop) continue;
                    // (this frame's step below brings it onto the stop spot)
                    s.state = 1; s.id = id; s.x16 = ax16 - kWaPace16; s.y16 = ay16; s.counter = s.run_counter; s.walking = true; s.age = 0;
                    tracks_[std::size_t(id)] = Track{};
                    guards_[std::size_t(id)] = Guard{};
                    std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d stops at %d,%d: walks on out of the output frame=%u\n",
                                 id, ax16 >> 4, ay16 >> 4, unsigned(frame_counter));
                }
                path_block_.set(std::size_t(id));
                wa_drop.set(std::size_t(id));
                // (a copy in line waits as long as the line stays open; once put, the
                // late replay is ~100 frames behind at most)
                if (step && s.put && ++s.age > 1200) {
                    std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d dropped (too long) frame=%u\n", id, unsigned(frame_counter));
                    wa_release(s);
                    s.state = 6; s.id = id;   // (inert until the room changes)
                    continue;
                }
                // the put below the limo
                const bool at_put = (ay16 >> 4) >= kWaBotY - 4 && (ay16 >> 4) <= kWaBotY + 4 && (ax16 >> 4) >= 380 && (ax16 >> 4) <= 402 &&
                                    (m.u8(o + 0xBC) & 3) == 3;
                if (!s.put && step && at_put) {
                    s.put = true;
                    if (s.state == 3 && std::abs(s.x16 - ax16) <= 24 && std::abs(s.y16 - ay16) <= 16) {
                        std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d put where its copy is (%d,%d): handed over frame=%u\n",
                                     id, s.x16 >> 4, s.y16 >> 4, unsigned(frame_counter));
                        s.state = 5; s.age = 0; s.done_tick = wa_tick;
                        wa_drop.reset(std::size_t(id));
                        continue;
                    }
                    std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d put at %d,%d before its copy (state %d at %d,%d): it follows late frame=%u\n",
                                 id, ax16 >> 4, ay16 >> 4, s.state, s.x16 >> 4, s.y16 >> 4, unsigned(frame_counter));
                }
                if (s.put && step) {
                    WaFrame fr;
                    if (record(id, &fr)) s.q.push_back(std::move(fr));
                }
                if (s.state == 1) {
                    if (step) s.x16 += kWaPace16;
                    const int minx = draw_rom(id, 0x0E, true, s.counter, s.x16, s.y16, step, true);
                    if (minx >= out_r) {
                        s.state = 2;
                        std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d out of the output at %d,%d frame=%u\n", id,
                                     s.x16 >> 4, s.y16 >> 4, unsigned(frame_counter));
                    }
                    continue;
                }
                if (s.state == 2) {
                    const WaSt& before = wa[std::size_t(std::max(k - 1, 0))];
                    const bool ready = k == 0 || before.state == 0 || (before.entered >= 0 && wa_tick - before.entered >= kWaStagger);
                    if (!ready || !step) continue;
                    // in below from just beyond the output's edge
                    const int ref16 = kWaPutX * 16;
                    const int minx = draw_rom(id, 0x0A, true, s.counter, ref16, kWaBotY * 16, false, false);
                    const int min_dx = minx < (1 << 29) ? minx - (kWaPutX + scx) : -16;
                    s.x16 = (out_r - scx - min_dx) * 16;
                    s.y16 = kWaBotY * 16;
                    s.state = 3; s.entered = wa_tick; s.walking = true;
                    std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d comes back in below from %d,%d frame=%u\n", id,
                                 s.x16 >> 4, s.y16 >> 4, unsigned(frame_counter));
                }
                if (s.state == 3) {
                    const int target16 = (kWaPutX + (s.put ? 0 : kWaGap * (k - puts_done))) * 16;
                    if (step) {
                        s.walking = s.x16 > target16;
                        if (s.walking) s.x16 = std::max(target16, s.x16 - kWaPace16);
                    }
                    if (s.x16 <= target16 && s.put) {
                        s.state = 4;
                        // (the put frame stands: the copy walks on into the walk)
                        int lead = 0;
                        while (s.q.size() > 1 && s.q.front().anim != 0x0A && s.q[1].anim == 0x0A && lead < 2) { s.q.pop_front(); ++lead; }
                        std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d copy on the put spot: plays the actor's frames %zu late (%d standing put frames passed) frame=%u\n",
                                     id, s.q.size(), lead, unsigned(frame_counter));
                    } else {
                        draw_rom(id, s.walking ? 0x0Au : 0x02u, s.walking, s.counter, s.x16, s.y16, step, true, true);
                        continue;
                    }
                }
                if (s.state == 4) {
                    if (step) play(s);
                    if (s.own_walk && s.last.anim == 0x0A && !s.last.pcs.empty())
                        draw_rom(id, 0x0A, true, s.counter, s.last.x16, s.last.y16, step, true, true);
                    else {
                        s.own_walk = false;
                        draw_rec(id, s.last);
                    }
                    if (step && s.q.empty()) {
                        std::fprintf(stderr, "[mother3:obj] limo walk-around obj%d late copy done at %d,%d frame=%u\n", id,
                                     s.last.x16 >> 4, s.last.y16 >> 4, unsigned(frame_counter));
                        s.state = 5; s.age = 0; s.done_tick = wa_tick;
                    }
                }
            }
            // the chauffeur
            {
                WaSt& c = wa[4];
                bool active = false;
                int last_done = -1;
                for (int k = 0; k < 4; ++k) {
                    const auto& s = wa[std::size_t(k)];
                    if (s.state >= 1 && s.state <= 4) active = true;
                    if (s.state >= 5) last_done = std::max(last_done, s.done_tick);
                }
                const int id = c.id >= 0 ? c.id : find_sprite(kWaChauffeur);
                if (id >= 0 && m.u16(wobj(id) + 0x88) != kWaChauffeur) wa_release(c);
                else if (id >= 0 && chf_on && c.state != 6) {
                    const std::uint32_t o = wobj(id);
                    const int ax = m.s16(o) >> 4, ay = m.s16(o + 2) >> 4;
                    const unsigned aanim = m.u8(o + 0x8B);
                    if (wa_trace && scene)
                        std::fprintf(stderr, "[mother3:limo] obj%d guest anim %02X at %d,%d bc %u state %d frame=%u\n", id, aanim,
                                     int(m.s16(o)), int(m.s16(o + 2)), unsigned(m.u8(o + 0xBC) & 3), c.state, unsigned(frame_counter));
                    if (c.state == 0) {
                        if (scene && step && active && ax >= 244 && ax <= 252 && ay >= 292 && ay <= 300) {
                            if (!(aanim & 8)) {
                                WaFrame fr;
                                if (record(id, &fr)) c.last = std::move(fr);
                            } else if (!c.last.pcs.empty()) {
                                c.state = 1; c.id = id; c.age = 0;
                                tracks_[std::size_t(id)] = Track{};
                                guards_[std::size_t(id)] = Guard{};
                                std::fprintf(stderr, "[mother3:obj] limo walk-around: the chauffeur obj%d waits for the late copies frame=%u\n",
                                             id, unsigned(frame_counter));
                            }
                        } else if (step && !active) {
                            c.last = WaFrame{};
                        }
                    }
                    if (c.state == 5) {
                        if (step && ++c.age > 60) { path_block_.reset(std::size_t(id)); c.state = 6; }
                    } else if (c.state == 1 || c.state == 2) {
                        path_block_.set(std::size_t(id));
                        wa_drop.set(std::size_t(id));
                        if (step) {
                            ++c.age;
                            WaFrame fr;
                            if (record(id, &fr)) c.q.push_back(std::move(fr));
                        }
                        if (c.state == 1 && step && (!active && last_done >= 0 && wa_tick - last_done >= 10)) {
                            c.state = 2;
                            std::fprintf(stderr, "[mother3:obj] limo walk-around: the chauffeur obj%d sets off %zu frames late frame=%u\n",
                                         id, c.q.size(), unsigned(frame_counter));
                        }
                        if (c.state == 1 && step && c.age > 600) c.state = 2;   // (never held for long)
                        if (c.state == 2 && step) play(c);
                        draw_rec(id, c.last);
                        if (c.state == 2 && step && c.q.empty()) {
                            std::fprintf(stderr, "[mother3:obj] limo walk-around: the chauffeur obj%d caught up at %d,%d frame=%u\n",
                                         id, c.last.x16 >> 4, c.last.y16 >> 4, unsigned(frame_counter));
                            c.state = 5; c.age = 0;
                            wa_drop.reset(std::size_t(id));
                        }
                    }
                }
            }
            // (round 38b, slot 7; user) The late copies boarded
            // through a closed door: the game closes the limo's door (BG1 ring
            // cells rows 8-11, columns 16-19, a map animation) right after the
            // last guest member boards, 60-118 frames before the last copy gets
            // there. The open door's 16 cells (entries, 4bpp tiles, BG palette
            // rows) are kept from the first put on, and while a copy still walks
            // below or boards (state 3/4) and the ring shows other cells (the
            // closed door), the open door is drawn over BG1 at its priority,
            // behind every sprite: it closes when the last copy is in.
            // MOTHER3_WS_LIMO_DOOR=0: off.
            {
                static const bool door_on = [] { const char* e = std::getenv("MOTHER3_WS_LIMO_DOOR"); return !(e && *e == '0'); }();
                constexpr int kDoorR0 = 8, kDoorC0 = 16, kDoorN = 4;
                struct DoorCell { std::uint16_t e = 0; std::array<std::uint8_t, 32> t{}; std::array<std::uint16_t, 16> pal{}; };
                static std::array<DoorCell, kDoorN * kDoorN> door;
                static bool door_ok = false;
                static unsigned door_room = 0xFFFF;
                if (door_room != froom || !contiguous) { door_ok = false; door_room = froom; }
                const unsigned cnt = m.io16(0x0A);   // BG1CNT
                const std::uint32_t sb = ((cnt >> 8) & 31u) * 0x800u, cb = ((cnt >> 2) & 3u) * 0x4000u;
                auto ring = [&](int r, int c) {
                    const std::uint32_t at = sb + std::uint32_t(r * 32 + c) * 2u;
                    return std::uint16_t(m.vram[at] | (m.vram[at + 1] << 8));
                };
                bool any_put = false, boarding = false;
                for (int k = 0; k < 4; ++k) {
                    any_put |= wa[std::size_t(k)].put;
                    boarding |= wa[std::size_t(k)].state == 3 || wa[std::size_t(k)].state == 4;
                }
                if (door_on && scene && m.vram && m.pal && !(cnt & 0x80)) {
                    if (!door_ok && any_put) {
                        for (int r = 0; r < kDoorN; ++r)
                            for (int c = 0; c < kDoorN; ++c) {
                                DoorCell& d = door[std::size_t(r * kDoorN + c)];
                                d.e = ring(kDoorR0 + r, kDoorC0 + c);
                                const std::uint32_t ta = cb + (d.e & 0x3FFu) * 32u;
                                if (ta + 32 <= 0x10000) std::memcpy(d.t.data(), m.vram + ta, 32);
                                for (int i = 0; i < 16; ++i) {
                                    const unsigned s = ((d.e >> 12) & 15u) * 16u + unsigned(i);
                                    d.pal[std::size_t(i)] = std::uint16_t(m.pal[s * 2] | (m.pal[s * 2 + 1] << 8));
                                }
                            }
                        door_ok = true;
                        std::fprintf(stderr, "[mother3:obj] limo door kept open (first put) frame=%u\n", unsigned(frame_counter));
                    }
                    bool closed = false;
                    for (int r = 0; r < kDoorN && door_ok && !closed; ++r)
                        for (int c = 0; c < kDoorN && !closed; ++c)
                            closed = ring(kDoorR0 + r, kDoorC0 + c) != door[std::size_t(r * kDoorN + c)].e;
                    if (door_ok && closed && boarding) {
                        const int hofs = int(m.io16(0x14) & 0x1FF), vofs = int(m.io16(0x16) & 0x1FF);
                        for (int r = 0; r < kDoorN; ++r)
                            for (int c = 0; c < kDoorN; ++c) {
                                const DoorCell& d = door[std::size_t(r * kDoorN + c)];
                                Piece q;
                                q.shape = 0; q.size = 0;
                                int x = (((kDoorC0 + c) * 8 - hofs) % 256 + 256) % 256, y = (((kDoorR0 + r) * 8 - vofs) % 256 + 256) % 256;
                                if (x >= 248) x -= 256;
                                if (y >= 248) y -= 256;
                                q.x = x; q.y = y;
                                q.hflip = (d.e & 0x400) != 0; q.vflip = (d.e & 0x800) != 0;
                                q.priority = int(cnt & 3); q.palette = 0; q.order = 127;
                                q.kind = 0; q.owner = -1; q.oam = -1; q.from_rom = false;
                                q.own_tiles = d.t.data(); q.own_pal = d.pal.data();
                                q.native = true; q.presented = true; q.fade_hold = true;
                                pieces.push_back(q);
                            }
                    }
                }
            }
            // (round 39, slot 6; the user) Room 809: the script walks Flint (0x001) right
            // at 0.5 px a frame and hides him at 264,344, inside the margin; the
            // continuity copy ran on right over the void. Now a path copy:
            // diagonally down-right to the stairs' top (310,377) and down the
            // stairs (down-right) out of the output, at his pace, his own walk
            // anims per leg. MOTHER3_WS_EXIT_PATH=0: off.
            {
                static const bool ep_on = [] { const char* e = std::getenv("MOTHER3_WS_EXIT_PATH"); return !(e && *e == '0'); }();
                struct ExitPath { std::uint16_t room, sprite; std::int16_t hx, hy; std::int16_t pts[3][2]; int n; int pace16; };
                static constexpr ExitPath kExitPaths[] = {
                    {809, 0x001, 264, 344, {{282, 372}, {318, 378}, {420, 480}}, 3, 8},
                };
                struct EpSt { int state = 0, id = -1, leg = 0; int x16 = 0, y16 = 0; std::uint16_t counter = 0; };
                static EpSt ep;
                static unsigned ep_room = 0xFFFF;
                if (ep_room != froom || !contiguous) {
                    if (ep.state == 1 && ep.id >= 0) path_block_.reset(std::size_t(ep.id));
                    ep = EpSt{}; ep_room = froom;
                }
                for (const auto& e : kExitPaths) {
                    if (!ep_on || e.room != froom || ep.state == 2) continue;
                    if (ep.state == 0) {
                        if (!step) continue;
                        for (int j = 0; j < 25 && !ep.state; ++j) {
                            const std::uint32_t o = wobj(j);
                            if (m.u16(o + 0x88) != e.sprite || (m.u8(o + 0xBC) & 3) == 3) continue;
                            const int x = m.s16(o) >> 4, y = m.s16(o + 2) >> 4;
                            if (std::abs(x - e.hx) > 2 || std::abs(y - e.hy) > 2) continue;
                            ep.state = 1; ep.id = j; ep.leg = 0; ep.x16 = m.s16(o); ep.y16 = m.s16(o + 2);
                            ep.counter = anim_[std::size_t(j)].counter;
                            tracks_[std::size_t(j)] = Track{};
                            guards_[std::size_t(j)] = Guard{};
                            std::fprintf(stderr, "[mother3:obj] exit path obj%d hidden at %d,%d: walks to the stairs frame=%u\n", j, x, y,
                                         unsigned(frame_counter));
                        }
                    }
                    if (ep.state != 1) continue;
                    path_block_.set(std::size_t(ep.id));
                    wa_drop.set(std::size_t(ep.id));
                    const int tx16 = e.pts[ep.leg][0] * 16, ty16 = e.pts[ep.leg][1] * 16;
                    const int dx = tx16 - ep.x16, dy = ty16 - ep.y16;
                    const unsigned dir = dx > 0 ? (dy > 0 ? 7u : dy < 0 ? 5u : 6u) : dx < 0 ? (dy > 0 ? 1u : dy < 0 ? 3u : 2u) : (dy > 0 ? 0u : 4u);
                    if (step) {
                        ep.x16 += std::clamp(dx, -e.pace16, e.pace16);
                        ep.y16 += std::clamp(dy, -e.pace16, e.pace16);
                        if (ep.x16 == tx16 && ep.y16 == ty16 && ++ep.leg >= e.n) ep.state = 2;
                    }
                    const int minx = draw_rom(ep.id, 0x08u | dir, true, ep.counter, ep.x16, ep.y16, step, true);
                    if (ep.state == 2 || (minx >= out_r && step)) {
                        ep.state = 2;
                        path_block_.reset(std::size_t(ep.id));
                        std::fprintf(stderr, "[mother3:obj] exit path obj%d done at %d,%d frame=%u\n", ep.id, ep.x16 >> 4, ep.y16 >> 4,
                                     unsigned(frame_counter));
                    }
                }
            }
            // (round 39b, slot 5; the user) Room 804: the falling floor piece is world
            // x 226..287, y 376..423; the script stands Flint (0x001) at 240,424 (his
            // feet 1 px past its front edge), pushes him to 432 and the piece falls
            // with him half off it. His place is 240,404, 20 px straight up (between
            // Kumatora 232,416 and Lucas 248,400, behind her and in front of him; 248,418 stacked him on Lucas, 264,400 on Boney): arriving there walking,
            // his copy walks on to it at his pace (his walk anim); already standing
            // there at the room's start (a state load), he is drawn there at once.
            // From then on he is drawn at 248,418 through the push (no slide) and
            // falls with the piece (y - 14 from 432 on). MOTHER3_WS_FLINT_SPOT=0: off.
            {
                static const bool fs_on = [] { const char* e = std::getenv("MOTHER3_WS_FLINT_SPOT"); return !(e && *e == '0'); }();
                static int fs_age = 0;
                static int fs_px = 0, fs_py = 0;   // his place last frame
                FlintSpot& F = g_flint_spot;
                if (F.room != froom || !contiguous) { F = FlintSpot{}; F.room = froom; fs_age = 0; fs_px = fs_py = -9999; }
                if (step) ++fs_age;
                for (int j = 0; fs_on && froom == 804 && j < 25; ++j) {
                    const std::uint32_t o = wobj(j);
                    if (m.u16(o + 0x88) != 0x001 || (m.u8(o + 0xBC) & 3) != 3) continue;
                    const int x = m.s16(o) >> 4, y = m.s16(o + 2) >> 4;
                    const bool on_spot = x >= 238 && x <= 242 && y >= 420 && y <= 470;
                    const bool moved = fs_px != -9999 && (x != fs_px || y != fs_py);
                    if (step) { fs_px = x; fs_py = y; }
                    if (!on_spot) { F.placed = F.walking = false; F.ox16 = F.oy16 = 0; break; }
                    const int tx16 = (240 - 240) * 16, ty16 = (404 - 424) * 16;
                    if (!F.placed && !F.walking) {
                        if (fs_age <= 8 || !moved) { F.placed = true; F.ox16 = tx16; F.oy16 = ty16; }
                        else { F.walking = true; F.ox16 = F.oy16 = 0; F.counter = anim_[std::size_t(j)].counter; }
                    }
                    if (F.walking) {
                        if (step) {
                            F.ox16 += std::clamp(tx16 - F.ox16, -8, 8);
                            F.oy16 += std::clamp(ty16 - F.oy16, -8, 8);
                        }
                        const int ddx = tx16 - F.ox16, ddy = ty16 - F.oy16;
                        const unsigned dir = ddx > 0 ? (ddy < 0 ? 5u : 6u) : (ddy < 0 ? 4u : 6u);
                        path_block_.set(std::size_t(j));
                        wa_drop.set(std::size_t(j));
                        draw_rom(j, 0x08u | dir, true, F.counter, m.s16(o) + F.ox16, m.s16(o + 2) + F.oy16, step, true);
                        if (!ddx && !ddy) { F.walking = false; F.placed = true; path_block_.reset(std::size_t(j)); }
                    }
                    break;
                }
            }
            // (round 39, slot 4; the user) Room 804: the script puts walkers in the
            // output's bottom margin (y 510-534, the edge at ~558) walking up at
            // their own pace; a copy from the edge at that pace never meets them,
            // so the guard showed them where they were (a pop-in). Now a late
            // walk-in: from the put on the actor's own frames are recorded and
            // it is not drawn; a copy walks in from beyond the output's edge at
            // the actor's pace (its walk cycle from the ROM), then plays the
            // recorded frames late (a stand passed over closes the delay) and
            // hands over when caught up. A put that does not move within 4
            // frames is shown as it is. MOTHER3_WS_LATE_WALKIN=0: off.
            {
                static const bool lw_on = [] { const char* e = std::getenv("MOTHER3_WS_LATE_WALKIN"); return !(e && *e == '0'); }();
                // (round 39, slot 7) room 810:
                // Flint's hat (0x002) flies in from the right margin at ~2 px a frame
                struct LateRoom { std::uint16_t room, sprite; };   // sprite 0: any
                // (round 40; the user) the end of
                // the world, room 51: the ostrich (0x178) is put 6 px left of the
                // native picture, in the margin, and runs right
                static constexpr LateRoom kLateRooms[] = {{804, 0}, {810, 0x002}, {51, 0x178}};
                bool lroom = false;
                std::uint16_t lsprite = 0;
                for (auto r : kLateRooms) if (r.room == froom) { lroom = true; lsprite = r.sprite; }
                struct LwSt { WaSt w; int ux = 0, uy = 0, pace16 = 8, learn = 0; unsigned anim = 0; bool shown = false; };
                static std::array<LwSt, 25> lw;
                static unsigned lw_room = 0xFFFF;
                static int lw_age = 0;   // frames in this room (no put event in its first 8: already there)
                if (step) ++lw_age;
                if (lw_room != froom || !contiguous) {
                    lw_age = 0;
                    for (int j = 0; j < 25; ++j)
                        if (lw[std::size_t(j)].w.state >= 1 && lw[std::size_t(j)].w.state <= 4) path_block_.reset(std::size_t(j));
                    lw = {};
                    lw_room = froom;
                }
                const int ob0 = top_ + height_;
                for (int id = 5; lw_on && lroom && id < 25; ++id) {
                    LwSt& L = lw[std::size_t(id)];
                    WaSt& s = L.w;
                    const std::uint32_t o = wobj(id);
                    if (lsprite && m.u16(o + 0x88) != lsprite && s.state == 0) continue;
                    const bool shown = m.u16(o + 0x88) != 0 && (m.u8(o + 0xBC) & 3) == 3;
                    const bool was = L.shown;
                    L.shown = shown;
                    if (s.state == 9) { if (!shown) s.state = 0; continue; }
                    const int ax16 = m.s16(o), ay16 = m.s16(o + 2);
                    if (s.state == 0) {
                        if (!step || !shown || was || m.u8(kGame) != 1 || lw_age <= 8) continue;
                        const int sx = (ax16 >> 4) + scx, sy = (ay16 >> 4) + scy;
                        // (natively seen: the native rect minus the rows a letterbox covers)
                        const bool native_spot = box_seen(sx - 8, sy - 24, sx + 8, sy, 2);
                        const bool in_out = sx >= left_ && sx < left_ + width_ && sy >= top_ && sy < ob0 + 8;
                        if (native_spot || !in_out) continue;
                        s = WaSt{}; s.state = 1; s.id = id; s.x16 = ax16; s.y16 = ay16;
                        L.learn = 0; L.anim = m.u8(o + 0x8B);
                        tracks_[std::size_t(id)] = Track{};
                        guards_[std::size_t(id)] = Guard{};
                        std::fprintf(stderr, "[mother3:obj] late walk-in obj%d put at %d,%d in the margins: learning frame=%u\n", id,
                                     ax16 >> 4, ay16 >> 4, unsigned(frame_counter));
                    }
                    if (!shown && s.state <= 3) {
                        std::fprintf(stderr, "[mother3:obj] late walk-in obj%d hidden by the game: dropped frame=%u\n", id,
                                     unsigned(frame_counter));
                        path_block_.reset(std::size_t(id));
                        s = WaSt{}; s.state = 9;
                        continue;
                    }
                    path_block_.set(std::size_t(id));
                    if (step && s.state >= 1 && s.state <= 3) {
                        WaFrame fr;
                        if (record(id, &fr)) s.q.push_back(std::move(fr));
                    }
                    if (s.state == 1) {
                        wa_drop.set(std::size_t(id));
                        if (!step) continue;
                        ++L.learn;
                        const int dx = ax16 - s.x16, dy = ay16 - s.y16;
                        // (round 39, slot 8) a put that stands in the margins stays hidden until it
                        // moves (the user's "escondido ate andar"), unless the native
                        // picture shows its spot; at most 900 frames
                        bool hold_still = false;
                        if (!dx && !dy && L.learn > 4 && L.learn < 900) {
                            const int sx = (ax16 >> 4) + scx, sy = (ay16 >> 4) + scy;
                            hold_still = !box_seen(sx - 8, sy - 24, sx + 8, sy, 2);
                        }
                        if (hold_still) continue;
                        if (!dx && !dy) {
                            if (L.learn > 4) {
                                std::fprintf(stderr, "[mother3:obj] late walk-in obj%d stands: shown as it is frame=%u\n", id,
                                             unsigned(frame_counter));
                                path_block_.reset(std::size_t(id));
                                wa_drop.reset(std::size_t(id));
                                s = WaSt{}; s.state = 9;
                            }
                            continue;
                        }
                        // frames since it last stood (a held put stood for many)
                        int nd = 1;
                        for (std::size_t qi = s.q.size(); qi >= 2; --qi) {
                            const auto& a = s.q[qi - 1];
                            const auto& b = s.q[qi - 2];
                            if (a.x16 == b.x16 && a.y16 == b.y16) break;
                            nd = int(s.q.size() - qi) + 1;
                        }
                        L.ux = std::abs(dx) >= std::abs(dy) ? (dx > 0 ? 1 : -1) : 0;
                        L.uy = std::abs(dx) >= std::abs(dy) ? 0 : (dy > 0 ? 1 : -1);
                        // a first step over 1 px is its pace; else 0.5 px a frame until the
                        // walk's own average is known (state 2)
                        const int d1 = std::max(std::abs(dx), std::abs(dy)) / std::max(1, std::min(nd, L.learn));
                        L.pace16 = d1 > 16 ? std::min(d1, 48) : 8;
                        L.learn = int(s.q.size()) - 1 - nd;   // (from here: the q index its walk starts at)
                        L.anim = m.u8(o + 0x8B);
                        // start: back along the walk until the body is beyond the output's edge
                        int bx0 = 1 << 20, by0 = 1 << 20, bx1 = -(1 << 20), by1 = -(1 << 20);
                        for (const auto& r : s.q.front().pcs) {
                            bx0 = std::min(bx0, r.rx); by0 = std::min(by0, r.ry);
                            bx1 = std::max(bx1, r.rx + piece_w(r.p)); by1 = std::max(by1, r.ry + piece_h(r.p));
                        }
                        if (bx0 > bx1) { bx0 = -8; by0 = -32; bx1 = 8; by1 = 0; }
                        const int fx = (s.q.front().x16 >> 4) + scx, fy = (s.q.front().y16 >> 4) + scy;
                        int k = 0;
                        for (; k < 400; ++k) {
                            const int cx = fx - L.ux * k, cy = fy - L.uy * k;
                            if (cx + bx1 <= left_ || cx + bx0 >= left_ + width_ || cy + by1 <= top_ || cy + by0 >= ob0) break;
                        }
                        s.x16 = s.q.front().x16 - L.ux * k * 16; s.y16 = s.q.front().y16 - L.uy * k * 16;
                        s.state = 2; s.walking = true; s.counter = 0;
                        std::fprintf(stderr, "[mother3:obj] late walk-in obj%d walks (step %d,%d at %d/16): copy from %d,%d (%d px back; "
                                     "at %d,%d box %d,%d..%d,%d out %d,%d %dx%d) frame=%u\n",
                                     id, L.ux, L.uy, L.pace16, s.x16 >> 4, s.y16 >> 4, k, fx, fy, bx0, by0, bx1, by1, left_, top_,
                                     width_, height_, unsigned(frame_counter));
                    }
                    if (s.state == 2) {
                        wa_drop.set(std::size_t(id));
                        const WaFrame& f0 = s.q.front();
                        const int rx = f0.x16 - s.x16, ry = f0.y16 - s.y16;
                        // its pace: the walk so far (whole px over frames), at least 0.5 px a frame
                        {
                            const int w0 = std::clamp(L.learn, 0, int(s.q.size()) - 1);
                            const int nfr = int(s.q.size()) - 1 - w0;
                            if (step && nfr >= 8) {
                                const auto& fw = s.q[std::size_t(w0)];
                                const int walked = std::max(std::abs(s.q.back().x16 - fw.x16), std::abs(s.q.back().y16 - fw.y16));
                                L.pace16 = std::clamp(walked / nfr, 4, 48);
                            }
                        }
                        if (step) {
                            s.x16 += std::clamp(rx, -L.pace16, L.pace16);
                            s.y16 += std::clamp(ry, -L.pace16, L.pace16);
                        }
                        if (std::abs(f0.x16 - s.x16) <= 0 && std::abs(f0.y16 - s.y16) <= 0) {
                            s.state = 3; s.own_walk = true;
                            std::fprintf(stderr, "[mother3:obj] late walk-in obj%d copy on the put spot: plays %zu frames late frame=%u\n",
                                         id, s.q.size(), unsigned(frame_counter));
                        } else {
                            if (L.anim & 8) {
                                draw_rom(id, L.anim, true, s.counter, s.x16, s.y16, step, true);
                            } else {
                                // not a walk: the actor's own recorded poses, in order, at the copy's place
                                if (step) ++s.age;
                                WaFrame pose = s.q[std::min(std::size_t(std::max(s.age, 0)), s.q.size() - 1)];
                                pose.x16 = s.x16; pose.y16 = s.y16;
                                draw_rec(id, pose);
                            }
                            continue;
                        }
                    }
                    if (s.state == 3) {
                        wa_drop.set(std::size_t(id));
                        if (step) play(s);
                        if (s.own_walk && (s.last.anim & 8) && !s.last.pcs.empty())
                            draw_rom(id, s.last.anim, true, s.counter, s.last.x16, s.last.y16, step, true);
                        else {
                            s.own_walk = false;
                            draw_rec(id, s.last);
                        }
                        if (step && s.q.empty()) {
                            std::fprintf(stderr, "[mother3:obj] late walk-in obj%d caught up at %d,%d: handed over frame=%u\n", id,
                                         s.last.x16 >> 4, s.last.y16 >> 4, unsigned(frame_counter));
                            s.state = 4; s.age = 0;
                        }
                        continue;
                    }
                    if (s.state == 4) {
                        if (step && ++s.age > 60) { path_block_.reset(std::size_t(id)); s.state = 9; }
                    }
                }
            }
            // (round 38, user slot 8)
            // Room 261, the landing pad: the limo is the room's BG2 (priority 2)
            // and at rest from ~f3655. The script keeps the chauffeur (0x278)
            // hidden at 344,175 and shows him there walking left at 1 px a frame
            // (the native picture's right edge, camera 64), stops him at 184 to
            // look up, walks him right to 216 and starts the dialogue. The guard
            // plan sent a travel copy in from the output's right edge.
            // Now a loop entrance: once the camera's pan left has the native
            // picture's right edge left of the car's front (sprite camera x <= 84;
            // fallback: the show itself), a copy gets out of the car at 332,146
            // (fully behind the car body) and walks at his own pace (16/16) up
            // to 332,120 (his hat, head and torso rise above the hood), right to
            // 370,120 (his legs come out past the rounded front), down to 370,175
            // (the grey strip right of the nose) and left to 344,175, OBJ
            // priority 3 (behind the BG2 car) on the first two legs and until
            // his feet pass the wheels' bottom, 2 (the game's own) from there.
            // From the show on the actor's own frames are recorded; at the spot
            // the copy plays them late in order (his own walk cycle on walking
            // frames, the game's pieces on stands and turns), a stand passed over
            // after 6 frames (the delay closes), and hands over when caught up.
            // The game's own sprite is not drawn meanwhile. MOTHER3_WS_LOOP_IN=0:
            // off (the guard's travel-in from the edge, as before).
            {
                static const bool loop_on = [] { const char* e = std::getenv("MOTHER3_WS_LOOP_IN"); return !(e && *e == '0'); }();
                constexpr std::uint16_t kLpRoom = 261, kLpSprite = 0x278;
                constexpr int kLpWaitX = 344, kLpWaitY = 175, kLpSpawnX = 332, kLpSpawnY = 146, kLpEarlyCam = 84, kLpPace16 = 16;
                constexpr int kLpBehindY = 159;   // the wheels' bottom row
                static constexpr std::int16_t kLpPt[4][2] = {{332, 120}, {370, 120}, {370, 175}, {344, 175}};
                static constexpr std::uint8_t kLpAnim[4] = {0x0C, 0x0E, 0x08, 0x0A};   // up, right, down, left
                struct LoopSt {
                    int state = 0;   // 0 watching, 1 armed (hidden at the wait spot), 2 the loop, 3 late, 4 handed over, 5 finished
                    int id = -1, leg = 0, age = 0, lag = 0;
                    bool rec = false, walk_prev = true, wide = false;
                    WaSt w;          // x16/y16/counter, the recorded frames (q) and the frame drawn (last)
                };
                static LoopSt ls;
                static unsigned ls_room = 0xFFFF;
                auto ls_release = [&](int to_state) {
                    if (ls.id >= 0 && ls.state >= 1 && ls.state <= 4) path_block_.reset(std::size_t(ls.id));
                    const int id = ls.id;
                    ls = LoopSt{};
                    ls.state = to_state;
                    if (to_state) ls.id = id;
                };
                if (ls_room != froom || !contiguous) { ls_release(0); ls_room = froom; }
                const int lid = !loop_on || froom != kLpRoom || ls.state == 5 ? -1 : ls.id >= 0 ? ls.id : find_sprite(kLpSprite);
                if (lid >= 0 && m.u16(wobj(lid) + 0x88) != kLpSprite) {
                    if (ls.state) ls_release(0);
                } else if (lid >= 0) {
                    const int id = lid;
                    const std::uint32_t o = wobj(id);
                    const int ax16 = m.s16(o), ay16 = m.s16(o + 2);
                    const unsigned bc3 = m.u8(o + 0xBC) & 3u;
                    const bool at_wait = bc3 == 2 && std::abs(ax16 - kLpWaitX * 16) <= 32 && std::abs(ay16 - kLpWaitY * 16) <= 32;
                    if (ls.state == 0 && step && at_wait && m.u8(kGame) == 1) {
                        ls.state = 1; ls.id = id;
                        tracks_[std::size_t(id)] = Track{};
                        guards_[std::size_t(id)] = Guard{};
                        std::fprintf(stderr, "[mother3:obj] obj%d loop entrance armed: hidden at %d,%d frame=%u\n", id, ax16 >> 4,
                                     ay16 >> 4, unsigned(frame_counter));
                    }
                    const bool near_wait = std::abs(ax16 - kLpWaitX * 16) <= 64 && std::abs(ay16 - kLpWaitY * 16) <= 64;
                    if (ls.state == 1 && !at_wait && (bc3 != 3 || !near_wait)) {
                        std::fprintf(stderr, "[mother3:obj] obj%d loop entrance dropped: moved off the wait spot frame=%u\n", id,
                                     unsigned(frame_counter));
                        ls_release(0);
                    } else if (ls.state >= 2 && bc3 == 0) {
                        std::fprintf(stderr, "[mother3:obj] obj%d loop entrance dropped: the actor is gone frame=%u\n", id,
                                     unsigned(frame_counter));
                        ls_release(5);
                    } else if (ls.state == 4) {
                        if (step && ++ls.age > 60) {
                            path_block_.reset(std::size_t(id));
                            ls.state = 5;
                        }
                    } else if (ls.state >= 1) {
                        // (the early start once the pan left is seen: the camera stood wider first)
                        if (ls.state == 1 && cam_x > kLpEarlyCam) ls.wide = true;
                        if (ls.state == 1 && step && m.u8(kGame) == 1 && ((ls.wide && cam_x <= kLpEarlyCam) || bc3 == 3)) {
                            ls.state = 2; ls.leg = 0; ls.age = 0;
                            ls.w.x16 = kLpSpawnX * 16; ls.w.y16 = kLpSpawnY * 16; ls.w.counter = 0;
                            std::fprintf(stderr, "[mother3:obj] obj%d loop entrance starts (%s, camera %d) at %d,%d frame=%u\n", id,
                                         bc3 == 3 ? "shown" : "early", cam_x, kLpSpawnX, kLpSpawnY, unsigned(frame_counter));
                        }
                        path_block_.set(std::size_t(id));
                        wa_drop.set(std::size_t(id));
                        if (step && ls.state >= 2) ++ls.age;
                        // the actor's own frames from the show on
                        if (step && ls.state >= 2 && (ls.rec || bc3 == 3)) {
                            ls.rec = true;
                            WaFrame fr;
                            record(id, &fr);
                            ls.w.q.push_back(std::move(fr));
                        }
                        if (ls.state == 2) {
                            if (step && ls.leg < 4) {
                                const int tx16 = kLpPt[ls.leg][0] * 16, ty16 = kLpPt[ls.leg][1] * 16;
                                ls.w.x16 += std::clamp(tx16 - ls.w.x16, -kLpPace16, kLpPace16);
                                ls.w.y16 += std::clamp(ty16 - ls.w.y16, -kLpPace16, kLpPace16);
                                if (ls.w.x16 == tx16 && ls.w.y16 == ty16) {
                                    std::fprintf(stderr, "[mother3:obj] obj%d loop entrance leg %d done at %d,%d frame=%u\n", id, ls.leg,
                                                 tx16 >> 4, ty16 >> 4, unsigned(frame_counter));
                                    if (++ls.leg == 4) ls.lag = int(ls.w.q.size());
                                }
                            }
                            if (ls.leg < 4) {
                                const bool behind = ls.leg < 2 || (ls.leg == 2 && ls.w.y16 <= kLpBehindY * 16);
                                draw_rom(id, kLpAnim[ls.leg], true, ls.w.counter, ls.w.x16, ls.w.y16, step, true, false, behind ? 3 : 2);
                            } else {
                                // on the spot the game showed him on: the late frames follow
                                // (still walking this frame; a stand facing left while none yet)
                                const bool any = !ls.w.q.empty();
                                draw_rom(id, any ? 0x0Au : 0x02u, any, ls.w.counter, ls.w.x16, ls.w.y16, step, true, false, 2);
                                if (step && any) {
                                    ls.state = 3;
                                    std::fprintf(stderr, "[mother3:obj] obj%d loop entrance joins the game's walk %zu frames late frame=%u\n",
                                                 id, ls.w.q.size(), unsigned(frame_counter));
                                }
                            }
                        } else if (ls.state == 3) {
                            if (step) play(ls.w);
                            const WaFrame& L = ls.w.last;
                            if (step && ls.w.q.empty()) {
                                // caught up: L is this frame's own; the game draws it from now on
                                std::fprintf(stderr, "[mother3:obj] obj%d loop entrance handed over at %d,%d frame=%u\n", id, L.x16 >> 4,
                                             L.y16 >> 4, unsigned(frame_counter));
                                ls.state = 4; ls.age = 0;
                                wa_drop.reset(std::size_t(id));
                            } else if (step && ls.age > 1800) {
                                std::fprintf(stderr, "[mother3:obj] obj%d loop entrance dropped (too long) frame=%u\n", id,
                                             unsigned(frame_counter));
                                ls.state = 4; ls.age = 0;
                                wa_drop.reset(std::size_t(id));
                            } else {
                                const int pr2 = (m.u8(o + 0xC7) & 1) ? int(m.u8(o + 0xBA) & 3) : 2;
                                if (L.anim & 8) {
                                    // walking: his own walk cycle (a walk after a stand from its first pose)
                                    if (!ls.walk_prev && step) ls.w.counter = 0;
                                    draw_rom(id, L.anim, true, ls.w.counter, L.x16, L.y16, step, true, false, pr2);
                                    ls.walk_prev = true;
                                } else {
                                    if (!L.pcs.empty()) draw_rec(id, L);
                                    else { std::uint16_t c0 = 0; draw_rom(id, L.anim, false, c0, L.x16, L.y16, false, true, false, pr2); }
                                    ls.walk_prev = false;
                                }
                            }
                        }
                    }
                }
            }
            if (wa_drop.any()) {
                for (const auto& p : pieces)
                    if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && wa_drop.test(std::size_t(p.owner)) && p.oam >= 0)
                        suppress_oam_.set(std::size_t(p.oam));
                // (round 40, the ending's ostrich, room 51) a dropped actor's
                // hardware shadow is not always bound to it (a run of 2 px a
                // frame left it 5 px off the template): it showed alone, ahead
                // of the copy. Shadow entries (tiles 0x3C0+, palette 0) by its
                // feet go too.
                std::bitset<128> shadow_drop;
                for (int id = 0; id < 25; ++id) {
                    if (!wa_drop.test(std::size_t(id))) continue;
                    const std::uint32_t ob = kObjects + kObjectStride * std::uint32_t(id);
                    const int fx = (m.s16(ob) >> 4) - cam_x, fy = (m.s16(ob + 2) >> 4) - cam_y;
                    for (int k = 0; k < 128; ++k) {
                        const std::uint8_t* e = m.oam + k * 8;
                        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                        if ((a0 & 0x300) == 0x200 || (a2 & 0x3FF) < 0x3C0 || (a2 >> 12) != 0) continue;
                        const int hx = unwrap(int(a1 & 511), fx, 512), hy = unwrap(int(a0 & 255), fy, 256);
                        if (std::abs(hx + 8 - fx) <= 16 && std::abs(hy - fy) <= 12) { suppress_oam_.set(std::size_t(k)); shadow_drop.set(std::size_t(k)); }
                    }
                }
                // (and a margin piece some pass made of such an entry: its 4 px
                // beside the native edge showed for a frame)
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                 return p.oam >= 0 && p.oam < 128 && shadow_drop.test(std::size_t(p.oam));   // (any kind: bound to obj8 as kind 4)
                             }), pieces.end());
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                 return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && wa_drop.test(std::size_t(p.owner));
                             }), pieces.end());
            }
        }
        // (round 35, the port's own room: petals of the tree blowing
        // this way) Room 61:
        // petals leave the pink tree's crown and drift right, wobbling and
        // tumbling, until they are past the room. 8x8 pieces of our own tiles in
        // the tree's own colours (BG palette bank 8). MOTHER3_WS_PETALS=0: off.
        {
            struct Petal { int x16 = 0, y16 = 0, vx16 = 0, phase = 0, age = 0; bool on = false; };
            static std::array<Petal, 8> petals;
            static unsigned petal_room = 0xFFFF;
            static int petal_wait = 0;
            static std::uint32_t petal_rng = 0x1234567u;
            static const bool petals_on = [] { const char* e = std::getenv("MOTHER3_WS_PETALS"); return !(e && *e == '0'); }();
            // 3 tumbling poses, 4bpp: 0 clear, 1 dark rim, 7..10 pinks of bank 8
            static const char* kPose[3][8] = {
                {"........", "........", "...11...", "..1a91..", "..1981..", "...11...", "........", "........"},
                {"........", ".....1..", "....1a1.", "...1981.", "..1971..", "..11....", "........", "........"},
                {"........", "........", "........", "..1111..", "..1a991.", "...111..", "........", "........"},
            };
            static std::array<std::array<std::uint8_t, 32>, 3> pose_tiles{};
            static bool built = false;
            if (!built) {
                built = true;
                for (int f = 0; f < 3; ++f)
                    for (int y = 0; y < 8; ++y)
                        for (int x = 0; x < 8; ++x) {
                            const char ch = kPose[f][y][x];
                            const unsigned v = ch == '.' ? 0u : ch == 'a' ? 10u : unsigned(ch - '0');
                            std::uint8_t& b = pose_tiles[std::size_t(f)][std::size_t(y * 4 + x / 2)];
                            b = static_cast<std::uint8_t>((x & 1) ? (b & 0x0F) | (v << 4) : (b & 0xF0) | v);
                        }
            }
            static std::array<std::uint16_t, 16> petal_pal{};
            if (petal_room != froom) { petals.fill(Petal{}); petal_room = froom; petal_wait = 30; }
            // The room's two talk-only objects (the tree spot and the man behind
            // the tree: ROM records with the sign sprite 497) are never seen: the
            // game's own entries for them are left out of the picture.
            if (froom == 61) {
                std::bitset<25> unseen;
                for (int id = 5; id < 25; ++id)
                    if (m.u16(kObjects + kObjectStride * std::uint32_t(id) + 0x88) == 497) unseen.set(std::size_t(id));
                if (unseen.any()) {
                    for (const auto& p : pieces)
                        if (p.owner >= 0 && p.owner < 25 && unseen.test(std::size_t(p.owner)) && p.oam >= 0)
                            suppress_oam_.set(std::size_t(p.oam));
                    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                     return p.owner >= 0 && p.owner < 25 && unseen.test(std::size_t(p.owner));
                                 }), pieces.end());
                }
            }
            if (petals_on && froom == 61 && m.pal) {
                for (int k = 0; k < 16; ++k)
                    petal_pal[std::size_t(k)] = static_cast<std::uint16_t>(m.pal[8 * 32 + 2 * k] | (m.pal[8 * 32 + 2 * k + 1] << 8));
                auto rnd = [&](int n) { petal_rng = petal_rng * 1103515245u + 12345u; return int((petal_rng >> 16) % unsigned(n)); };
                if (!repeat && !anim_frozen) {
                    if (--petal_wait <= 0) {
                        for (auto& p : petals) {
                            if (p.on) continue;
                            // the crown: world 224..287 x 160..207 (cells 14..17 x 10..12)
                            p = Petal{};
                            p.on = true;
                            p.x16 = (232 + rnd(48)) * 16; p.y16 = (166 + rnd(30)) * 16;
                            p.vx16 = 5 + rnd(5);   // 0.3..0.56 px per frame
                            p.phase = rnd(360);
                            break;
                        }
                        petal_wait = 36 + rnd(50);
                    }
                    for (auto& p : petals) {
                        if (!p.on) continue;
                        ++p.age;
                        p.x16 += p.vx16;
                        // a slow sway with a little fall, a gust now and then
                        const double t = (p.phase + p.age * 3) * 3.14159265 / 180.0;
                        p.y16 += int(std::lround(std::sin(t) * 6.0)) + 1;
                        if ((p.x16 >> 4) > 420 || p.age > 900) p.on = false;
                    }
                }
                for (const auto& p : petals) {
                    if (!p.on) continue;
                    Piece q;
                    q.shape = 0; q.size = 0;
                    q.x = (p.x16 >> 4) - cam_x + shake_x + delta_x - 4;
                    q.y = (p.y16 >> 4) - cam_y + shake_y + delta_y - 4;
                    q.priority = 1; q.palette = 8; q.order = 0;
                    q.kind = 0; q.owner = -1; q.oam = -1; q.from_rom = false;
                    q.own_tiles = pose_tiles[std::size_t((p.age / 10 + p.phase) % 3)].data();
                    q.own_pal = petal_pal.data();
                    q.hflip = ((p.age / 30) & 1) != 0;
                    q.native = true; q.presented = true;
                    pieces.push_back(q);
                }
            }
        }
        // (round 37, user slot 2) Room 24: the Masked Man's lightning (OBJ palette 10) has its
        // top piece (64x32) at native row 16, right under the native top
        // letterbox box (rows 0..15), which hid where it came from; the bar is
        // at the output's top now and the bolt's tip showed mid-picture. Each
        // frame, the bolt is drawn on from that piece's top row up to the
        // visible top: same colour and width, its own lean, then zigzagging,
        // in our own tiles (32x32 pieces, a 128x64 canvas over the piece).
        // MOTHER3_WS_BOLT_UP=0: off.
        {
            struct BoltUp { std::uint16_t room; std::uint8_t pal, shape, size; std::int16_t y; };
            // y: the letterbox row its first bolt starts under (room 24), or the
            // lowest top a bolt piece starts at (room 708: the final scene, no
            // letterbox; the Masked Man's bolts start at native rows 0..24)
            static constexpr BoltUp kBoltUps[] = {{24, 10, 1, 3, 16}, {708, 8, 1, 3, 24}};
            static const bool bolt_on = [] { const char* e = std::getenv("MOTHER3_WS_BOLT_UP"); return !(e && *e == '0'); }();
            constexpr int kCW = 192, kCH = 64;   // (round 40: 192 wide, a bolt leaning 1 px a row over 44 rows left the old 128)
            static std::array<std::uint8_t, kCW / 8 * kCH / 8 * 32> bolt_tiles{};
            int ctop = 0;
            while (ctop < 160 && cover.rows.test(std::size_t(ctop))) ++ctop;
            const int vis_top = top_ + ctop;
            const BoltUp* be = nullptr;
            for (const auto& b : kBoltUps) if (b.room == froom) be = &b;
            // (round 40; the user) the bolts after the first come without the letterbox, their top
            // piece reaching over the native top (OAM y -23..-9): any bolt whose top
            // piece touches the visible top (the letterbox's row 16, or row 0) is
            // drawn on up to the output's top; its own rows above the native top
            // are drawn in the margin too. MOTHER3_WS_BOLT_ALL=0: only the first.
            static const bool bolt_all = [] { const char* e = std::getenv("MOTHER3_WS_BOLT_ALL"); return !(e && *e == '0'); }();
            if (bolt_on && be && m.oam && m.vram && (bolt_all ? vis_top < ctop || ctop == 0 : (ctop == be->y && vis_top < be->y))) {
                for (int i = 0; i < 128; ++i) {
                    const std::uint8_t* e = m.oam + i * 8;
                    const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                    int by = int(a0 & 255);
                    if (by >= 160) by -= 256;
                    if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a2 >> 12) != be->pal || (a0 >> 14) != be->shape ||
                        (a1 >> 14) != be->size || (a1 & 0x3000) || (bolt_all ? by > std::max(ctop, be->room == 708 ? int(be->y) : ctop) : by != be->y))
                        continue;
                    const int sx = int(a1 & 511) >= 240 ? int(a1 & 511) - 512 : int(a1 & 511);
                    const unsigned t0 = a2 & 0x3FF;
                    const int pw = kW[be->shape][be->size], ph = kH[be->shape][be->size];
                    auto px = [&](int x, int y) -> unsigned {   // the piece's own pixel (1D tiles)
                        const unsigned t = (t0 + unsigned((y / 8) * (pw / 8) + x / 8)) & 1023u;
                        const std::uint8_t b = m.vram[0x10000 + t * 32 + (y & 7) * 4 + (x & 7) / 2];
                        return (x & 1) ? b >> 4 : b & 15u;
                    };
                    // its top row: span, colour; its lean over the top rows
                    int x0 = -1, x1 = -1;
                    std::array<int, 16> count{};
                    for (int x = 0; x < pw; ++x)
                        if (const unsigned v = px(x, 0)) { if (x0 < 0) x0 = x; x1 = x; ++count[v]; }
                    if (x0 < 0) continue;
                    unsigned colour = 1;
                    for (unsigned v = 1; v < 16; ++v) if (count[v] > count[colour]) colour = v;
                    double sum_r = 0, sum_c = 0, sum_rc = 0, sum_rr = 0; int nr = 0;
                    for (int r = 0; r < std::min(6, ph); ++r) {
                        int a = -1, b = -1;
                        for (int x = 0; x < pw; ++x) if (px(x, r)) { if (a < 0) a = x; b = x; }
                        if (a < 0 || std::abs((a + b) - (x0 + x1)) > 24) continue;
                        const double c = (a + b) * 0.5;
                        sum_r += r; sum_c += c; sum_rc += r * c; sum_rr += r * r; ++nr;
                    }
                    double lean = 0;   // px right per row going up
                    if (nr >= 3) {
                        const double d = nr * sum_rr - sum_r * sum_r;
                        if (d > 0) lean = -(nr * sum_rc - sum_r * sum_c) / d;
                    }
                    lean = std::clamp(lean, -1.0, 1.0);
                    const double w0 = x1 - x0 + 1, c0 = (x0 + x1) * 0.5;
                    // canvas: x from the piece's x - 32, rows up to 64 above its top
                    const int cx0 = sx - 64, cy0 = by - kCH;
                    bolt_tiles.fill(0);
                    // its own rows above the native top (the hardware draws the
                    // native rows only): the piece itself in the margin
                    if (by < 0) {
                        Piece q;
                        q.shape = be->shape; q.size = be->size;
                        q.x = sx; q.y = by;
                        q.priority = int((a2 >> 10) & 3); q.palette = be->pal; q.order = 0;
                        q.kind = 0; q.owner = -1; q.oam = -1; q.from_rom = false; q.tile = t0;
                        pieces.push_back(q);
                    }
                    for (int up = 1; up <= kCH; ++up) {
                        const int y = by - up;
                        if (y < vis_top) break;
                        // straight on for 8 rows, then a zigzag (period 24, 5 px) about its lean
                        const int zt = std::max(0, up - 8) % 24;
                        const double zig = up <= 8 ? 0.0 : (zt < 6 ? zt : zt < 18 ? 12 - zt : zt - 24) * (5.0 / 6.0);
                        const double c = c0 + lean * up + zig;
                        const double w = std::max(3.0, w0 - up / 10.0);
                        const int a = int(std::lround(c - (w - 1) * 0.5)), b = a + int(std::lround(w)) - 1;
                        for (int x = a; x <= b; ++x) {
                            const int cx = x + sx - cx0, cy = y - cy0;
                            if (cx < 0 || cx >= kCW || cy < 0 || cy >= kCH) continue;
                            const int tile = (cy / 32) * (kCW / 32) * 16 + (cx / 32) * 16 + ((cy & 31) / 8) * 4 + (cx & 31) / 8;
                            std::uint8_t& by = bolt_tiles[std::size_t(tile * 32 + (cy & 7) * 4 + (cx & 7) / 2)];
                            by = static_cast<std::uint8_t>((cx & 1) ? (by & 0x0F) | (colour << 4) : (by & 0xF0) | colour);
                        }
                    }
                    for (int py = 0; py < kCH / 32; ++py)
                        for (int pxi = 0; pxi < kCW / 32; ++pxi) {
                            Piece q;
                            q.shape = 0; q.size = 2;
                            q.x = cx0 + pxi * 32; q.y = cy0 + py * 32;
                            q.priority = int((a2 >> 10) & 3); q.palette = be->pal; q.order = 0;
                            q.kind = 0; q.owner = -1; q.oam = -1; q.from_rom = false;
                            q.own_tiles = bolt_tiles.data() + std::size_t((py * (kCW / 32) + pxi) * 16 * 32);
                            q.native = true; q.presented = true;
                            pieces.push_back(q);
                        }
                    break;   // one bolt
                }
            }
        }
        // The rising exit: drawn until every piece is above the visible top.
        if (!exit_pcs.empty()) {
            if (exit_room != froom) {
                exit_pcs.clear(); exit_bytes.clear();
            } else {
                int ctop = 0, cbot = 0;
                while (ctop < 160 && cover.rows.test(std::size_t(ctop))) ++ctop;
                while (cbot < 160 && cover.rows.test(std::size_t(159 - cbot))) ++cbot;
                if (!ctop || !cbot || ctop + cbot >= 160 || ctop > 40) ctop = 0;
                const int vis_top = top_ + ctop;
                int cbot2 = cbot;
                if (!ctop) cbot2 = 0;
                const int vis_bot = top_ + height_ - cbot2;
                bool shown = false;
                for (std::size_t i = 0; i < exit_pcs.size(); ++i) {
                    auto& e = exit_pcs[i];
                    e.wx16 += e.vx16; e.wy16 += e.vy16;
                    Piece p = e.p;
                    p.x = (e.wx16 >> 4) - cam_x + delta_x;
                    p.y = (e.wy16 >> 4) - cam_y + delta_y;
                    if (!exit_bytes[i].empty()) p.own_tiles = exit_bytes[i].data();
                    if (p.y + piece_h(p) > vis_top && p.y < vis_bot && p.x + piece_w(p) > left_ && p.x < left_ + width_) {
                        pieces.push_back(p); shown = true;
                    }
                }
                if (!shown) { exit_pcs.clear(); exit_bytes.clear(); }
            }
        }
    }
    // (round 32, slot 2; the user) The
    // walk-in chase: room 206's Mr. Saturns (0x05D) are put one by one on
    // 152,487, 4 px inside the native left edge (on the GBA they come out of
    // it), and walk up-right at 0.5 px per frame to the tower. The widescreen
    // margins showed each pop up there; its pop-in guard gave up ("a copy at
    // its own pace would not meet it"). Their stand-in sets off from under the
    // bottom letterbox bar, back along the first step's diagonal, and follows
    // the actor's own path at up to twice its pace (easing to its pace as it
    // closes in), drawn with the actor's own pieces (its walk), in the native
    // picture too, while the actor itself is not drawn; it hands over the frame
    // it reaches the actor. Room, sprite, put box (world px), the way back from
    // the put spot (per axis). MOTHER3_WS_WALKIN_CHASE=0: off.
    {
        // (round 33) on_walk: the chase starts at the actor's first step from
        // standing on the box (not a put), and while it stands there unchased
        // nothing of it is drawn; own16: its pace (1/16 px per frame); mult4:
        // the copy's top pace, in quarters of its own.
        struct WalkInChase {
            std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; std::int8_t bx, by;
            bool on_walk = false; std::uint8_t own16 = 8, mult4 = 8;
            // early16 (round 33): an on_walk actor's copy sets off the first frame
            // it stands drawable on the box, at this pace in its walk animation,
            // to be about on its spot by its first step (started at that step it
            // was 35-70 px behind the native picture's actor for 100+ frames)
            std::uint8_t early16 = 0;
            // early_px: an early copy starts this far back along its way (where
            // its own pace has it on the spot by its first step), not at the
            // output's edge; rom: the copy is drawn from ROM (a put entrance
            // whose actor another guard may present)
            std::int16_t early_px = 0;
            bool rom = false;
        };
        // (the user) Lucas
        // (0x004) and Boney (0x009) are put on 280,365 on the Saturn tower, 21
        // px above the bottom bar, and climb it at 0.5 px per frame: they climb
        // up from under the bar.
        // (round 33, user slot 7) room
        // 349, the lab: the disguised Duster (0x095) is parked at 288,208, 16 px
        // left of the picture, from the room's fade-in and walks right at 0.5 px
        // per frame ~115 frames later; the Chimera (0x109) is shown at 280,223,
        // 24 px left of it, stands ~95 frames facing front, then stalks right at
        // 0.25 px per frame. The margins showed both standing there from nowhere;
        // the planner sees their walks too late for a travel copy (it jumped
        // 23-60 px when the native picture showed them). Hidden while they stand
        // there, they walk in from the output's left edge.
        static constexpr WalkInChase kWalkInChase[] = {
            {206, 0x05D, 144, 480, 160, 496, -1, 1},
            {206, 0x004, 272, 360, 288, 370, 0, 1},
            {206, 0x009, 272, 360, 288, 370, 0, 1},
            // Every copy here at its actor's own pace (the user; mult4 4 = never faster): early, or
            // following its actor's way delayed and meeting it when it stops.
            // Duster stands there ~116 frames from the room's fade-in: his copy
            // starts 58 px back (0.5 px per frame x 116), in the dark fade-in.
            {349, 0x095, 280, 200, 296, 216, -1, 0, true, 8, 4, 8, 58},     // Duster, disguised
            // the Chimera shown ~97 frames before its first step, 24 px of its
            // own pace: from the edge the moment it is shown, delayed after.
            {349, 0x109, 272, 215, 288, 231, -1, 0, true, 4, 4, 4},         // the Chimera
            // Boney put on 280,224 at the end of the party's entrance (the
            // planner knows it only 68 frames ahead): from the edge at the put,
            // delayed after
            {349, 0x0F2, 272, 220, 288, 228, -1, 0, false, 8, 4, 0, 0, true},
            // back after walking out left (gone), parked culled in the left
            // margin, then walking right at 2 px per frame: the pop-in guard's
            // copy, learnt late and at their pace, was 40-50 px behind and
            // jumped at the hand-over (room 349: Dr. Andonuts's can at
            // 256,199; room 348's end: Boney at 528,280)
            {349, 0x219, 250, 195, 262, 203, -1, 0, true, 32, 4},
            {348, 0x009, 520, 276, 536, 284, -1, 0, true, 32, 4},
        };
        struct Chase {
            bool on = false;
            unsigned room = 0xFFFF;
            std::vector<std::pair<int, int>> path;   // world px * 16: the way in, then the actor's own positions
            int lead = 0;                            // copy's distance along path (1/16 px, Chebyshev)
            std::uint32_t start = 0;
            int own16 = 8, mult4 = 8;
            int early16 = 0;          // > 0: walking in ahead of the actor's first step
            unsigned walk_anim = 0;   // its walk animation then, and the copy's counter
            std::uint16_t counter = 0;
            bool rom = false;         // on_walk: the copy is drawn from ROM (the actor's
                                      // pieces may be another guard's copy)
            int still = 0;            // frames the actor has not moved
        };
        static std::array<int, 25> chase_stood{};   // frames an on_walk actor stood unchased on its box
        static std::array<std::uint16_t, 25> chased_room{};   // on_walk chases done (room + 1): never again here
        static std::array<std::bitset<8>, 25> chased_entry{};
        static std::array<Chase, 25> chase;
        static std::array<int, 25> px16{}, py16{};
        static std::array<std::uint32_t, 25> pf{};
        static const bool chase_on = [] { const char* e = std::getenv("MOTHER3_WS_WALKIN_CHASE"); return !(e && *e == '0'); }();
        const unsigned croom = m.u16(kCurRoom);
        int ctop = 0, cbot = 0;
        while (ctop < 160 && cover.rows.test(std::size_t(ctop))) ++ctop;
        while (cbot < 160 && cover.rows.test(std::size_t(159 - cbot))) ++cbot;
        if (!ctop || !cbot || ctop + cbot >= 160 || ctop > 40) cbot = 0;
        // (the output's bottom bar is at most 16 rows; the native cover can
        // reach higher, room 206's climb: 36 rows)
        const int vis_bot = top_ + height_ - std::min(cbot, 16);
        auto seg_len = [](const std::pair<int, int>& a, const std::pair<int, int>& b) {
            return std::max(std::abs(b.first - a.first), std::abs(b.second - a.second));
        };
        std::bitset<25> chase_hide;   // on_walk actors standing on their box, unchased: not drawn
        for (int i = 0; chase_on && i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.id < 0 || a.id >= 25) continue;
            // (an on_walk actor may be listed virtual: room 349's can, back after
            // its exit copy left the output, is held as a vanished actor)
            if (a.virt) {
                bool ow = false;
                for (const auto& w : kWalkInChase)
                    ow |= w.on_walk && w.room == m.u16(kCurRoom) && w.sprite == m.u16(a.o + 0x88);
                if (!ow) continue;
            }
            const std::size_t id = std::size_t(a.id);
            const int x16 = m.s16(a.o), y16 = m.s16(a.o + 2);
            const bool had_prev = pf[id] + 1u == frame_counter;
            const int ox16 = px16[id], oy16 = py16[id];
            Chase& c = chase[id];
            if (c.on && (c.room != croom || frame_counter - c.start > 900)) c.on = false;
            const unsigned spr = m.u16(a.o + 0x88);
            {
                static const bool sdbg = [] { const char* e = std::getenv("MOTHER3_WS_CHASE_DEBUG"); return e && *e == '2'; }();
                if (sdbg && spr == 0x219)
                    std::fprintf(stderr, "[mother3:chase] obj%d spr %03x at %d,%d on %d prev %d virt %d room %u f=%u\n", a.id, spr,
                                 x16 >> 4, y16 >> 4, c.on ? 1 : 0, had_prev ? 1 : 0, a.virt ? 1 : 0, croom, unsigned(frame_counter));
            }
            if (!c.on && had_prev) {
                for (std::size_t e = 0; e < std::size(kWalkInChase); ++e) {
                    const auto& w = kWalkInChase[e];
                    const int x = x16 >> 4, y = y16 >> 4;
                    if (w.room != croom || w.sprite != spr || x < w.x0 || x > w.x1 || y < w.y0 || y > w.y1) continue;
                    const int moved16 = std::max(std::abs(x16 - ox16), std::abs(y16 - oy16));
                    if (w.on_walk) {
                        if (chased_room[id] != croom + 1) { chased_room[id] = std::uint16_t(croom + 1); chased_entry[id].reset(); }
                        if (chased_entry[id].test(e)) continue;   // its walk-in is done
                        if ((!moved16 || moved16 > 4 * 16) && !w.early16) {   // standing there (or put there): not drawn yet
                            chase_hide.set(id);
                            ++chase_stood[id];
                            continue;
                        }
                        // (a walker passing over the box is no walk-in: it must
                        // have stood there first)
                        {
                            static const bool sdbg = [] { const char* e = std::getenv("MOTHER3_WS_CHASE_DEBUG"); return e && *e == '1'; }();
                            if (sdbg)
                                std::fprintf(stderr, "[mother3:chase] obj%d moves on its box after %d still frames frame=%u\n", a.id,
                                             chase_stood[id], unsigned(frame_counter));
                        }
                        if (!w.early16 && chase_stood[id] < 8) { chase_stood[id] = 0; continue; }
                        chase_stood[id] = 0;
                        chased_entry[id].set(e);
                    } else if (moved16 < 32 * 16) {
                        // put here this frame (from far away: its hidden parking spot,
                        // or where it stood)
                        continue;
                    }
                    // its box now (screen px), from its feet (its pieces may be
                    // the pop-in guard's, parked below the picture this frame)
                    int r0 = (x16 >> 4) - cam_x + delta_x - 8, r2 = r0 + 18;
                    const int r3 = (y16 >> 4) - cam_y + delta_y + 2;
                    // (its pieces' top when they are on it: Boney is 35 px tall)
                    int r1 = r3 - 28;
                    for (const auto& p : pieces)
                        if (p.owner == a.id && p.kind <= 1 && p.y >= r3 - 72 && p.y < r1 && p.x + piece_w(p) > r0 && p.x < r2)
                            r1 = p.y;
                    // (round 33) and its pieces' sides when it walks in sideways
                    // (the Chimera is ~50 px wide: its feet box left half of it
                    // in the output)
                    if (w.on_walk)
                        for (const auto& p : pieces)
                            if (p.owner == a.id && p.kind <= 1 && p.y >= r3 - 72 && p.y < r3 && std::abs(p.x - r0) < 64) {
                                r0 = std::min(r0, p.x); r2 = std::max(r2, p.x + piece_w(p));
                            }
                    // back along its way until the box is under the bottom bar
                    // or beyond the output's edge
                    int k = 0;
                    for (; k < 256; ++k) {
                        const int dx = w.bx * k, dy = w.by * k;
                        if (r1 + dy >= vis_bot || r3 + dy <= top_ || r2 + dx <= left_ || r0 + dx >= left_ + width_) break;
                    }
                    k += 2;
                    c = Chase{};
                    c.on = true; c.room = croom; c.start = frame_counter;
                    c.own16 = w.own16; c.mult4 = w.mult4;
                    c.rom = w.on_walk || w.rom;
                    if (c.rom) c.walk_anim = 8u | facing(-w.bx, -w.by);
                    if (w.early16 && (!moved16 || moved16 > 4 * 16)) {
                        c.early16 = w.early16;
                        if (w.early_px > 0) k = w.early_px;   // where its own pace has it on time
                    }
                    c.path.push_back({x16 + w.bx * k * 16, y16 + w.by * k * 16});
                    c.path.push_back({x16, y16});
                    c.lead = 0;
                    std::fprintf(stderr, "[mother3:obj] obj%d walk-in chase: from %d,%d (%d px back), put on %d,%d frame=%u\n", a.id,
                                 c.path[0].first >> 4, c.path[0].second >> 4, k, x, y, unsigned(frame_counter));
                    break;
                }
            }
            if (!c.on) continue;
            if (c.path.back() != std::make_pair(x16, y16)) {
                // (a jump is not a walk: hand over)
                if (seg_len(c.path.back(), {x16, y16}) > 4 * 16) { c.on = false; continue; }
                c.path.push_back({x16, y16});
                c.early16 = 0;   // the actor walks now: the copy catches up as below
                c.still = 0;
            } else {
                ++c.still;
            }
            // the actor's distance along the path, and the copy's step
            int total = 0;
            for (std::size_t s = 1; s < c.path.size(); ++s) total += seg_len(c.path[s - 1], c.path[s]);
            const int gap = total - c.lead;
            const int own = c.own16;   // its pace (0.5 px per frame for room 206's)
            int step = own + std::min(own * (c.mult4 - 4) / 4, std::max(std::max(1, own / 4), gap / 12));
            if (c.early16) step = c.early16;
            // (round 34, slot 7; the user) the actor stands doing an action (an animation past
            // the 16 stand/walk ones: room 349's Chimera roars, anim 112): the
            // copy stops where it is and does it with it, at once
            const unsigned act_anim = m.u8(a.o + 0x8B);
            const bool action = c.rom && !c.early16 && c.still >= 2 && act_anim >= 16;
            if (action) step = 0;
            c.lead += step;
            if (c.lead >= total) {
                c.on = false;
                std::fprintf(stderr, "[mother3:obj] obj%d walk-in chase: reached it, hands over after %u frames frame=%u\n", a.id,
                             unsigned(frame_counter - c.start), unsigned(frame_counter));
                continue;
            }
            // the copy's point
            int rem = c.lead, qx = c.path[0].first, qy = c.path[0].second;
            for (std::size_t s = 1; s < c.path.size(); ++s) {
                const int L = seg_len(c.path[s - 1], c.path[s]);
                if (rem <= L) {
                    const int t16 = L ? rem : 0;
                    qx = c.path[s - 1].first + (L ? (c.path[s].first - c.path[s - 1].first) * t16 / L : 0);
                    qy = c.path[s - 1].second + (L ? (c.path[s].second - c.path[s - 1].second) * t16 / L : 0);
                    break;
                }
                rem -= L;
                qx = c.path[s].first; qy = c.path[s].second;
            }
            const int ddx = (qx >> 4) - (x16 >> 4), ddy = (qy >> 4) - (y16 >> 4);
            // (round 33) walking in ahead of its first step: the actor stands (its
            // own pieces are its standing pose), so the copy is drawn from ROM in
            // its walk animation, and the actor itself not at all
            if (c.early16 || c.rom) {
                for (const auto& p : pieces)
                    if (p.kind <= 2 && p.owner == a.id && p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                pieces.erase(std::remove_if(pieces.begin(), pieces.end(),
                                            [&](const Piece& p) { return p.kind <= 2 && p.owner == a.id; }),
                             pieces.end());
                RomFrame f;
                unsigned next = c.counter;
                // (its own walk once it walks; ahead of its first step, the walk
                // toward its spot)
                unsigned anim = m.u8(a.o + 0x8B);
                unsigned counter = c.counter;
                if (action) { counter = m.u16(a.o + 0x92); next = counter; }   // its own action, its own counter
                else if (c.early16 || !(anim & 8)) anim = c.walk_anim;
                if (!rom_frame(a, anim, counter, &next, &f, !action)) {
                    const std::size_t e0 = pieces.size();
                    push_rom(i, f, a.sx + delta_x + ddx, a.sy + delta_y + ddy, a.prio, pieces);
                    const int chase_rank = copy_order(i, qy);   // (round 34) its depth where the copy stands
                    for (std::size_t j = e0; j < pieces.size(); ++j) {
                        Piece& p = pieces[j];
                        p.order = chase_rank;
                        p.oam = -1; p.native = true; p.presented = true; p.fade_hold = true; p.owner = -1;
                    }
                }
                if (!action) {
                    if (next == c.counter) next = c.counter + 1u;   // (its walk runs while the actor's is stopped)
                    c.counter = static_cast<std::uint16_t>(next);
                }
                continue;
            }
            // the actor's own pieces, moved onto the copy
            const std::size_t n0 = pieces.size();
            // (its hardware entries no piece is bound to, in its palette and
            // around its feet: room 206's Boney climbing, whose body showed
            // where the game put him while only his shadow moved)
            if (m.oam) {
                const unsigned bank = m.u8(a.o + 0x8A) & 15;
                const int fx = (x16 >> 4) - cam_x + delta_x, fy = (y16 >> 4) - cam_y + delta_y;
                for (int k = 0; k < 128; ++k) {
                    const auto* e = m.oam + k * 8;
                    const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                    if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a0 >> 14) >= 3 || ((a0 >> 10) & 3) >= 2) continue;
                    if ((a2 >> 12) != bank || suppress_oam_.test(std::size_t(k))) continue;
                    bool owned = false;
                    for (std::size_t j = 0; j < n0 && !owned; ++j) owned = pieces[j].oam == k;
                    if (owned) continue;
                    Piece p;
                    p.shape = int(a0 >> 14); p.size = int(a1 >> 14);
                    p.hflip = (a1 & 0x1000) != 0; p.vflip = (a1 & 0x2000) != 0;
                    p.priority = int((a2 >> 10) & 3); p.palette = int(a2 >> 12);
                    p.tile = a2 & 0x3FF; p.kind = 0; p.order = std::min(k, 120);
                    p.x = int(a1 & 511); if (p.x >= 256) p.x -= 512;
                    p.y = int(a0 & 255); if (p.y >= 160) p.y -= 256;
                    const int pw = piece_w(p), ph = piece_h(p);
                    if (p.x + pw <= fx - 16 || p.x >= fx + 16 || p.y + ph <= fy - 40 || p.y >= fy + 8) continue;
                    suppress_oam_.set(std::size_t(k));
                    p.x += ddx; p.y += ddy;
                    p.oam = -1; p.native = true; p.presented = true; p.fade_hold = true; p.owner = -1;
                    pieces.push_back(p);
                }
            }
            static const bool cdbg = [] { const char* e = std::getenv("MOTHER3_WS_CHASE_DEBUG"); return e && *e == '1'; }();
            if (cdbg) {
                std::fprintf(stderr, "[mother3:chase] obj%d at %d,%d copy %d,%d d %d,%d pieces:", a.id, x16 >> 4, y16 >> 4, qx >> 4,
                             qy >> 4, ddx, ddy);
                for (std::size_t j = 0; j < pieces.size(); ++j) {
                    const Piece& p = pieces[j];
                    if (p.owner == a.id || (j >= n0))
                        std::fprintf(stderr, " [k%d o%d oam%d %d,%d %dx%d pal%d]", p.kind, p.owner, p.oam, p.x, p.y, piece_w(p),
                                     piece_h(p), p.palette);
                }
                std::fprintf(stderr, " f=%u\n", unsigned(frame_counter));
                if (m.oam && a.id == 2)
                    for (int k = 0; k < 128; ++k) {
                        const auto* e = m.oam + k * 8;
                        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                        if ((a0 & 0x300) == 0x200) continue;
                        std::fprintf(stderr, "[mother3:chase]   OAM %d x %d y %d pal %u tile %03x prio %u\n", k, a1 & 511, a0 & 255,
                                     a2 >> 12, a2 & 0x3FF, (a2 >> 10) & 3);
                    }
            }
            for (std::size_t j = 0; j < n0; ++j) {
                Piece& p = pieces[j];
                if (p.owner != a.id || p.kind > 2) continue;
                if (p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                p.x += ddx; p.y += ddy;
                // (drawn even wholly inside the native rect: the climbers)
                p.oam = -1; p.native = true; p.presented = true; p.fade_hold = true; p.owner = -1;
            }
        }
        if (chase_hide.any()) {
            for (const auto& p : pieces)
                if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && chase_hide.test(std::size_t(p.owner)) && p.oam >= 0)
                    suppress_oam_.set(std::size_t(p.oam));
            pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                             return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && chase_hide.test(std::size_t(p.owner));
                         }), pieces.end());
        }
        // (round 33) an on_walk actor standing on its box but not in the actor
        // list (room 349's can, parked after its exit): its still frames count
        // from RAM, so its first step there is a walk-in
        if (chase_on) {
            std::bitset<25> listed_now;
            for (int i = 0; i < actor_count; ++i)
                if (actors[i].id >= 0 && actors[i].id < 25) listed_now.set(std::size_t(actors[i].id));
            for (int id = 0; id < 25; ++id) {
                if (listed_now.test(std::size_t(id)) || chase[std::size_t(id)].on) continue;
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
                const int x = m.s16(o) >> 4, y = m.s16(o + 2) >> 4;
                const unsigned spr = m.u16(o + 0x88);
                bool on_box = false;
                for (const auto& w : kWalkInChase)
                    on_box |= w.on_walk && !w.early16 && w.room == croom && w.sprite == spr && x >= w.x0 && x <= w.x1 &&
                              y >= w.y0 && y <= w.y1;
                const bool still = pf[std::size_t(id)] + 1u == frame_counter && m.s16(o) == px16[std::size_t(id)] &&
                                   m.s16(o + 2) == py16[std::size_t(id)];
                if (on_box && still) ++chase_stood[std::size_t(id)];
            }
        }
        // every slot's position this frame, listed or not (a hidden actor
        // parked at 8,15 is not in the actor list)
        for (int id = 0; id < 25; ++id) {
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
            px16[std::size_t(id)] = m.s16(o); py16[std::size_t(id)] = m.s16(o + 2); pf[std::size_t(id)] = frame_counter;
        }
    }
    // (round 36, user slot 1) Fly-throughs. Room
    // 91, chapter 8's hilltop: the script shows a pig pod (sprite 0x0C6, slots
    // 9 and 10, named by locals 18/19), puts it just right of the GBA screen
    // (cmd 0x5B, feet 360,424 / 360,408 / 360,328: culled, its box 2 px inside
    // the output's right edge) and in the same guest frame flies it left in a
    // straight line (cmd 0x56(ref, 16, y, frames): to 24,y+8 in 192 / 240 / 160
    // frames, 1.75 / 1.4 / 2.1 px a frame), where the game leaves it, 56 px left
    // of the GBA screen. The margins showed each pod pop in at the put spot (the
    // pop-in guard: "would not meet it before the native picture shows it") and
    // stand in the left margin after its flight. The put comes right after the
    // party's turning loops (CALLF 0x1766): no scan reads it in time to set a
    // copy off early, so the copy follows its pod's own flight delayed, drawn
    // instead of it, in the GBA picture too (the user's rule: start earlier or
    // follow delayed, never faster): from beyond the output's edge on its first
    // step's line, `lag` frames behind, replaying the pod's recorded feet. Where
    // the pod stops off the GBA screen (or is put elsewhere: slot 9 flies twice)
    // the copy flies on at its last step until it is beyond the output's edge;
    // the pod stays out of view while it stands there unseen. No guard or
    // continuity of their own meanwhile (path_block_). Room, sprite, put box
    // (world px). Not a regression (rounds 17-35 identical). MOTHER3_WS_FLY_THROUGH=0: off.
    {
        struct FlyThrough { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; };
        static constexpr FlyThrough kFlyThroughs[] = {
            {91, 0x0C6, 340, 300, 372, 440},   // the pig pods' three puts
        };
        struct Flight {
            int id = -1;
            std::uint16_t sprite = 0;
            bool attached = true;        // recording its actor (which is not drawn)
            bool learnt = false;         // first step and lag known
            bool gone = false;
            bool end_seen = false;       // its way ends where the GBA screen shows the actor
            bool last_culled = true;
            bool have_prio = false;
            ActorPriority prio;          // the actor's own while the GBA screen draws it
            int lag = 0;                 // guest frames the copy is behind its actor
            int t = 0;                   // guest frames since the put
            int still = 0;
            int vx16 = 0, vy16 = 0;      // first step: the way in
            int ex16 = 0, ey16 = 0;      // last step: the way out
            bool have_e = false;
            int box[4] = {0, 0, 0, 0};   // its frame around the feet origin (native px)
            std::uint16_t counter = 0;   // the copy's animation counter
            std::vector<std::pair<int, int>> rec;   // its actor's feet each guest frame since the put (1/16 px)
        };
        static std::vector<Flight> flights;
        static std::array<bool, 25> parked{};
        static std::array<int, 25> park_x16{}, park_y16{}, ft_lx16{}, ft_ly16{};
        static std::array<std::uint32_t, 25> ft_lf{};
        static unsigned ft_room = 0xFFFF;
        static const bool ft_env = env_on("MOTHER3_WS_FLY_THROUGH");
        const bool ft_on = ft_env && (width_ > 240 || height_ > 160);
        const unsigned froom = m.u16(kCurRoom);
        if (froom != ft_room || !contiguous || !ft_on) {
            for (const auto& f : flights)
                if (f.attached) path_block_.reset(std::size_t(f.id));
            for (int id = 0; id < 25; ++id)
                if (parked[std::size_t(id)]) path_block_.reset(std::size_t(id));
            flights.clear();
            parked.fill(false);
            ft_lf.fill(0u);
            ft_room = froom;
        }
        auto ft_origin = [&](const Actor& a, int qx16, int qy16, int* gx, int* gy) {
            int x = ((qx16 + m.s16(a.o + 4)) >> 4) - cam_x + shake_x;
            int y = ((qy16 + m.s16(a.o + 6) + m.s16(a.o + 0xB6)) >> 4) - cam_y + shake_y;
            wrap_room(x, y);
            *gx = x + delta_x; *gy = y + delta_y;
        };
        auto ft_outside = [&](int gx, int gy, const int* r) {
            return gx + r[2] <= left_ || gx + r[0] >= left_ + width_ || gy + r[3] <= top_ || gy + r[1] >= top_ + height_;
        };
        auto ft_native = [&](int gx, int gy, const int* r) {
            return gx + r[2] > 0 && gx + r[0] < 240 && gy + r[3] > 0 && gy + r[1] < 160;
        };
        // The hook reads RAM a guest frame early/late now and then (the first
        // build learnt obj9's step as -56,16 = twice its own, and its copy flew in
        // at twice the pod's speed): (0,2v) = a late read, (2v,0) = an early read,
        // a lone 2v = a frame not read. Repaired in the record; the step is the
        // median of the first three.
        auto ft_2v = [](const Flight& f, int dx, int dy) {
            return (f.vx16 || f.vy16) && std::abs(dx - 2 * f.vx16) <= 2 && std::abs(dy - 2 * f.vy16) <= 2;
        };
        auto ft_repair = [&](Flight& f, std::size_t q) {   // q = index of the newest sample, q >= 2
            auto dl = [&](std::size_t i) {
                return std::make_pair(f.rec[i].first - f.rec[i - 1].first, f.rec[i].second - f.rec[i - 1].second);
            };
            auto mid = [&](std::size_t a2, std::size_t b2) {
                return std::make_pair((f.rec[a2].first + f.rec[b2].first) / 2, (f.rec[a2].second + f.rec[b2].second) / 2);
            };
            const auto d1 = dl(q - 1), d2 = dl(q);
            const bool z1 = !d1.first && !d1.second, z2 = !d2.first && !d2.second;
            if (z1 && ft_2v(f, d2.first, d2.second)) f.rec[q - 1] = mid(q - 2, q);
            else if (ft_2v(f, d1.first, d1.second) && z2) f.rec[q - 1] = mid(q - 2, q - 1);
            else if (ft_2v(f, d1.first, d1.second)) { f.rec.insert(f.rec.begin() + std::ptrdiff_t(q - 1), mid(q - 2, q - 1)); ++f.t; }
        };
        if (ft_on && !repeat) {
            if (!anim_frozen)
                for (auto& f : flights)
                    if (!f.gone && !f.attached) ++f.t;
            for (int i = 0; i < actor_count; ++i) {
                const auto& a = actors[i];
                if (a.virt || a.id < 0 || a.id >= 25) continue;
                const std::size_t id = std::size_t(a.id);
                const int x16 = m.s16(a.o), y16 = m.s16(a.o + 2);
                const std::uint16_t spr = m.u16(a.o + 0x88);
                const bool culled = (m.u8(a.o + 0xC8) & 0x80) != 0;
                const std::uint32_t gap = frame_counter - ft_lf[id];
                const bool fresh = ft_lf[id] != 0u && (gap == 1u || gap == 2u);
                const bool put = fresh && std::max(std::abs(x16 - ft_lx16[id]), std::abs(y16 - ft_ly16[id])) > 32 * 16;
                ft_lx16[id] = x16; ft_ly16[id] = y16; ft_lf[id] = frame_counter;
                if (anim_frozen) continue;
                Flight* fl = nullptr;
                for (auto& f : flights)
                    if (f.attached && f.id == a.id) fl = &f;
                if (fl && (put || !fresh || spr != fl->sprite)) {
                    fl->attached = false;
                    ++fl->t;
                    fl->end_seen = !fl->last_culled;
                    path_block_.reset(id);
                    std::fprintf(stderr, "[mother3:obj] fly-through obj%d put elsewhere: its copy flies on from %d,%d frame=%u\n",
                                 a.id, fl->rec.back().first >> 4, fl->rec.back().second >> 4, unsigned(frame_counter));
                    fl = nullptr;
                }
                if (fl) {
                    if (gap == 2u) {   // a guest frame this view did not see: its middle
                        const auto b = fl->rec.back();
                        fl->rec.push_back({(b.first + x16) / 2, (b.second + y16) / 2});
                        ++fl->t;
                    }
                    const bool moved = fl->rec.back() != std::make_pair(x16, y16);
                    fl->rec.push_back({x16, y16});
                    ++fl->t;
                    fl->still = moved ? 0 : fl->still + 1;
                    fl->last_culled = culled;
                    if (!culled) { fl->prio = a.prio; fl->have_prio = true; }
                    if (fl->learnt && fl->rec.size() >= 3) ft_repair(*fl, fl->rec.size() - 1);
                    if (!fl->learnt && fl->rec.size() >= 4) {
                        int sx[3], sy[3];
                        for (int q = 0; q < 3; ++q) {
                            sx[q] = fl->rec[std::size_t(q + 1)].first - fl->rec[std::size_t(q)].first;
                            sy[q] = fl->rec[std::size_t(q + 1)].second - fl->rec[std::size_t(q)].second;
                        }
                        std::sort(sx, sx + 3); std::sort(sy, sy + 3);
                        fl->vx16 = sx[1]; fl->vy16 = sy[1];   // the median of the first three steps
                        for (std::size_t q = 2; q < fl->rec.size(); ++q) ft_repair(*fl, q);
                        std::vector<Piece> tmp;
                        RomFrame rf;
                        unsigned nx = fl->counter;
                        if ((fl->vx16 || fl->vy16) && !rom_frame(a, m.u8(a.o + 0x8B), fl->counter, &nx, &rf, true))
                            push_rom(i, rf, 0, 0, a.prio, tmp);
                        int j = 0;
                        bool ok = !tmp.empty();
                        if (ok) {
                            int* r = fl->box;
                            r[0] = r[1] = 1 << 20; r[2] = r[3] = -(1 << 20);
                            for (const auto& p : tmp) {
                                r[0] = std::min(r[0], p.x); r[1] = std::min(r[1], p.y);
                                r[2] = std::max(r[2], p.x + piece_w(p)); r[3] = std::max(r[3], p.y + piece_h(p));
                            }
                            // back along the first step until wholly beyond the output's
                            // edge (never through the GBA screen)
                            for (; j < 1024; ++j) {
                                int gx = 0, gy = 0;
                                ft_origin(a, fl->rec[0].first - fl->vx16 * j, fl->rec[0].second - fl->vy16 * j, &gx, &gy);
                                if (ft_outside(gx, gy, r)) break;
                                if (ft_native(gx, gy, r)) { ok = false; break; }
                            }
                            ok = ok && j < 1024;
                        }
                        if (!ok) {
                            fl->gone = true; fl->attached = false;
                            path_block_.reset(id);
                            std::fprintf(stderr, "[mother3:obj] fly-through obj%d first step %d,%d/16: no way in from beyond the output's "
                                         "edge, left to the game frame=%u\n", a.id, fl->vx16, fl->vy16, unsigned(frame_counter));
                        } else {
                            fl->lag = j + fl->t;   // k = t - lag = -j now: its first drawn frame is wholly beyond the edge
                            fl->learnt = true;
                            std::fprintf(stderr, "[mother3:obj] fly-through obj%d first step %d,%d/16: its copy follows %d frames behind, "
                                         "from %d,%d frame=%u\n", a.id, fl->vx16, fl->vy16, fl->lag,
                                         (fl->rec[0].first - fl->vx16 * j) >> 4, (fl->rec[0].second - fl->vy16 * j) >> 4,
                                         unsigned(frame_counter));
                        }
                    }
                    if (fl->attached && fl->still >= 2) {
                        // stopped: the copy plays its way up to here (no stand), then flies on
                        while (fl->rec.size() >= 2 && fl->rec.back() == fl->rec[fl->rec.size() - 2]) fl->rec.pop_back();
                        fl->attached = false;
                        fl->end_seen = !culled;
                        parked[id] = true; park_x16[id] = x16; park_y16[id] = y16;   // (path_block_ stays set)
                        std::fprintf(stderr, "[mother3:obj] fly-through obj%d stopped at %d,%d%s: kept out of view there frame=%u\n",
                                     a.id, x16 >> 4, y16 >> 4, culled ? " off the GBA screen" : "", unsigned(frame_counter));
                    }
                } else if (put) {
                    for (const auto& e : kFlyThroughs) {
                        if (e.room != froom || e.sprite != spr || !culled || (x16 >> 4) < e.x0 || (x16 >> 4) > e.x1 ||
                            (y16 >> 4) < e.y0 || (y16 >> 4) > e.y1)
                            continue;
                        Flight f;
                        f.id = a.id; f.sprite = spr;
                        f.counter = m.u16(a.o + 0x92);
                        f.rec.push_back({x16, y16});
                        flights.push_back(std::move(f));
                        parked[id] = false;
                        path_block_.set(id);
                        tracks_[id] = Track{};
                        guards_[id] = Guard{};
                        std::fprintf(stderr, "[mother3:obj] fly-through obj%d put at %d,%d: not drawn, its copy comes from beyond the "
                                     "output's edge frame=%u\n", a.id, x16 >> 4, y16 >> 4, unsigned(frame_counter));
                        break;
                    }
                }
                // parked: released when it moves, or when the GBA screen draws it there once its copy is done
                if (parked[id]) {
                    bool drawing = false, owned = false;
                    for (const auto& f : flights) {
                        drawing = drawing || (!f.gone && f.id == a.id);
                        owned = owned || (f.attached && f.id == a.id);
                    }
                    if (x16 != park_x16[id] || y16 != park_y16[id] || (!culled && !drawing)) {
                        parked[id] = false;
                        if (!owned) path_block_.reset(id);
                    }
                }
            }
        }
        std::bitset<25> ft_hide;
        for (const auto& f : flights)
            if (f.attached) ft_hide.set(std::size_t(f.id));
        for (int id = 0; id < 25; ++id)
            if (parked[std::size_t(id)]) ft_hide.set(std::size_t(id));
        if (ft_on && ft_hide.any()) {
            for (const auto& p : pieces)
                if (p.kind <= 2 && p.owner >= 0 && p.owner < 25 && ft_hide.test(std::size_t(p.owner)) && p.oam >= 0)
                    suppress_oam_.set(std::size_t(p.oam));
            pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                             return p.kind <= 2 && p.owner >= 0 && p.owner < 25 && ft_hide.test(std::size_t(p.owner));
                         }), pieces.end());
            // its hardware entries no piece is bound to (the put frame's OAM trails RAM
            // by a frame: "not in OAM yet"): its own tiles in its palette
            for (int i = 0; m.oam && i < actor_count; ++i) {
                const auto& a = actors[i];
                if (a.virt || a.id < 0 || a.id >= 25 || !ft_hide.test(std::size_t(a.id)) || !a.tiles) continue;
                for (int k = 0; k < 128; ++k) {
                    const auto* e = m.oam + k * 8;
                    const unsigned a0 = e[0] | (e[1] << 8), a2 = e[4] | (e[5] << 8);
                    if ((a0 & 0x300) == 0x200) continue;
                    const unsigned tile = a2 & 0x3FF;
                    if ((a2 >> 12) == a.palette && tile >= a.tile0 && tile < a.tile0 + a.tiles) suppress_oam_.set(std::size_t(k));
                }
            }
        }
        for (std::size_t n = 0; ft_on && n < flights.size(); ++n) {
            Flight& f = flights[n];
            if (f.gone || !f.learnt) continue;
            int i = -1;
            for (int j = 0; j < actor_count; ++j)
                if (actors[j].id == f.id && !actors[j].virt) i = j;
            if (i < 0) continue;
            const auto& a = actors[i];
            const int cnt = int(f.rec.size());
            const int k = f.t - f.lag;
            int qx16 = 0, qy16 = 0;
            bool way_out = false;
            if (k < 0) {
                qx16 = f.rec[0].first + f.vx16 * k; qy16 = f.rec[0].second + f.vy16 * k;
            } else if (k < cnt) {
                qx16 = f.rec[std::size_t(k)].first; qy16 = f.rec[std::size_t(k)].second;
            } else if (f.attached) {
                qx16 = f.rec.back().first; qy16 = f.rec.back().second;
            } else if (f.end_seen) {
                f.gone = true;   // on its actor's spot, which the GBA screen shows: the actor itself from now on
                std::fprintf(stderr, "[mother3:obj] fly-through obj%d copy on its actor: hands over frame=%u\n", f.id,
                             unsigned(frame_counter));
                continue;
            } else {
                if (!f.have_e) {
                    f.have_e = true;
                    f.ex16 = f.vx16; f.ey16 = f.vy16;
                    for (int j = cnt - 1; j > 0; --j)
                        if (f.rec[std::size_t(j)] != f.rec[std::size_t(j - 1)]) {
                            f.ex16 = f.rec[std::size_t(j)].first - f.rec[std::size_t(j - 1)].first;
                            f.ey16 = f.rec[std::size_t(j)].second - f.rec[std::size_t(j - 1)].second;
                            break;
                        }
                }
                const int d = k - (cnt - 1);
                if (d > 600) { f.gone = true; continue; }
                qx16 = f.rec.back().first + f.ex16 * d; qy16 = f.rec.back().second + f.ey16 * d;
                way_out = true;
            }
            int gx = 0, gy = 0;
            ft_origin(a, qx16, qy16, &gx, &gy);
            if (ft_outside(gx, gy, f.box)) {
                if (way_out) {
                    f.gone = true;
                    std::fprintf(stderr, "[mother3:obj] fly-through obj%d copy flew out of the output at %d,%d frame=%u\n", f.id,
                                 qx16 >> 4, qy16 >> 4, unsigned(frame_counter));
                }
                continue;
            }
            RomFrame rf;
            unsigned nx = f.counter;
            if (rom_frame(a, m.u8(a.o + 0x8B), f.counter, &nx, &rf, true)) continue;
            if (!repeat) f.counter = static_cast<std::uint16_t>(nx);
            const std::size_t e0 = pieces.size();
            push_rom(i, rf, gx, gy, f.have_prio ? f.prio : a.prio, pieces);
            // in front of every world sprite, as the GBA draws the pods (they fly: the
            // user; a depth rank from the copy's feet put it behind the Needle
            // and the party)
            const int ord = 0;
            for (std::size_t j = e0; j < pieces.size(); ++j) {
                Piece& p = pieces[j];
                p.order = ord; p.oam = -1; p.owner = -1;
                p.native = true; p.presented = true; p.fade_hold = true;
            }
        }
        if (!repeat)
            flights.erase(std::remove_if(flights.begin(), flights.end(), [](const Flight& f) { return f.gone; }), flights.end());

        // (round 36, user slot 1, the landing) Fly-ins. Later in the same scene
        // the script puts slot 10's pod again, partly inside the GBA screen, and
        // lands it beside the party: delay(128) at 0x092253F4, then in one guest
        // frame show(ref, 0), put(ref, 384, 480) (feet 392,488) and 0x56(ref,
        // 240, 512, 144) (to 248,520 in 144 frames: 1 px a frame left, 0.22
        // down). The margins showed it pop in at the put spot (output x about
        // 310..372). A copy following it delayed would land late beside the
        // party, so this one starts early: the look-ahead (script_plans, its 0x56
        // line move) knows the put's frame and spot and the line from the
        // delays before it on (exact from 0x092253DC, about 170 frames ahead),
        // and a ROM copy flies that line backwards in time at the pod's own pace
        // (the game's own steps, P + d*k/N) and animation, so that it is on the
        // put spot the hook frame before the put and the game's pod takes over
        // one step on, on the put's own frame (its OAM entry is there that frame,
        // measured; a late one is bridged by the copy on its spot, at most 4
        // frames), and is drawn as before from then on. The copy is drawn only
        // while its box is in the output: it comes in from beyond the output's edge when the plan is
        // seen early enough, else (the user's rule for that case) it
        // appears on its line as far back as its pace still meets the put. In
        // front of the world sprites like the other pod copies. Room, sprite,
        // put box (world px). MOTHER3_WS_FLY_IN=0: off.
        {
            struct FlyIn { std::uint16_t room, sprite; std::int16_t x0, y0, x1, y1; };
            static constexpr FlyIn kFlyIns[] = {
                {91, 0x0C6, 380, 476, 404, 500},   // the landing pod's put (392,488)
            };
            struct InPlan {
                bool on = false;
                bool put_seen = false;     // the game has put it (this hook frame's RAM)
                bool was_out = false;      // its copy has been wholly beyond the output's edge
                bool shown = false;        // its copy has been drawn
                std::uint32_t f1 = 0;      // hook frame whose RAM first shows it put (one step taken)
                int px16 = 0, py16 = 0;    // the put spot
                int dx16 = 0, dy16 = 0;    // the line: destination - put spot
                int n = 0;                 // its frames
                int c0 = 0;                // its animation counter while it waits culled (the put frame draws it)
                // the scans' put frames (the hook reads the logic thread a guest frame
                // early now and then: the estimate flips by one): the most frequent
                // wins until the copy is drawn, then it is kept (the put itself sets it)
                std::array<std::pair<std::uint32_t, int>, 4> votes{};
            };
            static std::array<InPlan, 25> inplan{};
            static unsigned fi_room = 0xFFFF;
            static const bool fi_env = env_on("MOTHER3_WS_FLY_IN");
            const bool fi_on = fi_env && (width_ > 240 || height_ > 160);
            if (froom != fi_room || !contiguous || !fi_on) {
                inplan.fill(InPlan{});
                fi_room = froom;
            }
            auto fi_div = [](int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); };   // floor, b > 0
            if (fi_on && plans_fresh && !repeat) {
                for (int ref = 5; ref < 25; ++ref) {
                    const PlanCue& q = plans[std::size_t(ref)];
                    InPlan& ip = inplan[std::size_t(ref)];
                    if (ip.put_seen || !q.put || !q.put_exact || !q.line || !q.line_exact || !q.line_put ||
                        q.wait_line != q.wait_put || q.lframes <= 0)
                        continue;
                    const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(ref);
                    const std::uint16_t spr = m.u16(o + 0x88);
                    bool listed = false;
                    for (const auto& e : kFlyIns)
                        listed = listed || (e.room == froom && e.sprite == spr && q.px >= e.x0 && q.px <= e.x1 &&
                                            q.py >= e.y0 && q.py <= e.y1);
                    if (!listed) continue;
                    // (the hook reads the thread a guest frame ahead of the actors: the
                    // put's first step shows wait + 1 hooks on, as script_walk_cues measured)
                    const std::uint32_t f1 = frame_counter + std::uint32_t(q.wait_put) + 1u;
                    if (!ip.on) {
                        // only while the game does not draw it (culled where it waits)
                        if (!(m.u8(o + 0xC8) & 0x80)) continue;
                        ip = InPlan{};
                        ip.on = true;
                        ip.f1 = f1;
                        ip.votes[0] = {f1, 1};
                        ip.c0 = m.u16(o + 0x92);
                        std::fprintf(stderr, "[mother3:obj] fly-in obj%d planned: put at %d,%d at frame %u, then a line to %d,%d in "
                                     "%d frames: its copy flies that line ahead of it frame=%u\n", ref, q.px, q.py, unsigned(f1),
                                     q.lx, q.ly, q.lframes, unsigned(frame_counter));
                    } else if (f1 + 1u < ip.f1 || f1 > ip.f1 + 1u) {
                        // a new plan (not the hook's one-frame flip)
                        std::fprintf(stderr, "[mother3:obj] fly-in obj%d put frame %u -> %u frame=%u\n", ref, unsigned(ip.f1),
                                     unsigned(f1), unsigned(frame_counter));
                        ip.f1 = f1;
                        ip.votes.fill({});
                        ip.votes[0] = {f1, 1};
                    } else {
                        std::size_t v = 0;
                        while (v < ip.votes.size() && ip.votes[v].second && ip.votes[v].first != f1) ++v;
                        if (v < ip.votes.size()) { ip.votes[v].first = f1; ++ip.votes[v].second; }
                        if (!ip.shown) {
                            std::size_t best = 0;
                            for (std::size_t u = 1; u < ip.votes.size(); ++u)
                                if (ip.votes[u].second > ip.votes[best].second) best = u;
                            ip.f1 = ip.votes[best].first;
                        }
                    }
                    ip.px16 = q.px * 16; ip.py16 = q.py * 16;
                    ip.dx16 = (q.lx - q.px) * 16; ip.dy16 = (q.ly - q.py) * 16;
                    ip.n = q.lframes;
                }
            }
            for (int ref = 5; fi_on && ref < 25; ++ref) {
                InPlan& ip = inplan[std::size_t(ref)];
                if (!ip.on) continue;
                const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(ref);
                const int x16 = m.s16(o), y16 = m.s16(o + 2);
                // the game's k-th step from the put spot
                auto step_x = [&](int k) { return ip.px16 + fi_div(ip.dx16 * k, ip.n); };
                auto step_y = [&](int k) { return ip.py16 + fi_div(ip.dy16 * k, ip.n); };
                // k: hook frames since the put's (the frame whose RAM, and normally OAM,
                // shows its first step); the copy is where the pod is or would be on
                // this hook, the game's step k + 1, with the pose of counter c0 + k
                int k = int(frame_counter - ip.f1);
                if (!ip.put_seen && std::abs(x16 - step_x(1)) <= 2 * 16 && std::abs(y16 - step_y(1)) <= 2 * 16) {
                    if (!repeat) {
                        ip.put_seen = true;
                        if (k != 0)
                            std::fprintf(stderr, "[mother3:obj] fly-in obj%d put %d frames %s than planned frame=%u\n", ref,
                                         std::abs(k), k < 0 ? "earlier" : "later", unsigned(frame_counter));
                        ip.f1 = frame_counter;
                    }
                    k = 0;
                }
                if (ip.put_seen) {
                    // the game's pod from the frame its own hardware entry shows it (the
                    // put frame's, measured); until then (an OAM a frame late, at most 4
                    // frames) the copy goes on exactly where it is
                    bool own = false;
                    for (const auto& p : pieces)
                        own = own || (p.kind == 0 && p.owner == ref && p.oam >= 0);
                    if (own || k > 4) {
                        if (!repeat) {
                            std::fprintf(stderr, "[mother3:obj] fly-in obj%d %s: the game's pod from now on frame=%u\n", ref,
                                         own ? "in the OAM" : "not in the OAM 4 frames after its put", unsigned(frame_counter));
                            ip = InPlan{};
                        }
                        continue;
                    }
                } else if (k >= 0) {
                    // not put yet: waits on the put spot (a few frames), then dropped
                    if (k > 8) {
                        if (!repeat) {
                            std::fprintf(stderr, "[mother3:obj] fly-in obj%d not put by its frame: copy dropped frame=%u\n", ref,
                                         unsigned(frame_counter));
                            ip = InPlan{};
                        }
                        continue;
                    }
                    k = -1;
                }
                int i = -1;
                for (int j = 0; j < actor_count; ++j)
                    if (actors[j].id == ref && !actors[j].virt) i = j;
                if (i < 0) continue;
                const auto& a = actors[i];
                // put, but not in the OAM yet: anything of it this frame gives way to the copy
                if (ip.put_seen) {
                    for (const auto& p : pieces)
                        if (p.kind <= 2 && p.owner == ref && p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                     return p.kind <= 2 && p.owner == ref;
                                 }), pieces.end());
                }
                const int qx16 = step_x(k + 1), qy16 = step_y(k + 1);
                int gx = 0, gy = 0;
                ft_origin(a, qx16, qy16, &gx, &gy);
                // its pose: the counter its own draws would use (the put frame's draw
                // uses the counter it waited with, c0)
                const unsigned anim = m.u8(a.o + 0x8B);
                unsigned counter = unsigned(ip.c0);
                AnimSeq s;
                const int sp = static_cast<std::int8_t>(m.u8(a.o + 0x8E));
                if (sp >= 1 && sp <= 4 && anim_seq(m, m.u16(a.o + 0x88), anim_bank(m, a.o, anim), anim, &s) && s.total) {
                    const int t = int(s.total);
                    counter = unsigned((((ip.c0 + k * sp) % t) + t) % t);
                }
                RomFrame rf;
                unsigned nx = counter;
                if (rom_frame(a, anim, counter, &nx, &rf, true)) continue;
                const std::size_t e0 = pieces.size();
                push_rom(i, rf, gx, gy, a.prio, pieces);
                if (pieces.size() == e0) continue;
                int r[4] = {1 << 20, 1 << 20, -(1 << 20), -(1 << 20)};
                for (std::size_t j = e0; j < pieces.size(); ++j) {
                    const Piece& p = pieces[j];
                    r[0] = std::min(r[0], p.x - gx); r[1] = std::min(r[1], p.y - gy);
                    r[2] = std::max(r[2], p.x - gx + piece_w(p)); r[3] = std::max(r[3], p.y - gy + piece_h(p));
                }
                if (ft_outside(gx, gy, r)) {
                    pieces.resize(e0);
                    if (!repeat) ip.was_out = true;
                    continue;
                }
                if (!ip.shown && !repeat) {
                    ip.shown = true;
                    std::fprintf(stderr, "[mother3:obj] fly-in obj%d copy %s at %d,%d, %d frames before the put frame=%u\n", ref,
                                 ip.was_out ? "comes in from beyond the output's edge"
                                            : "appears on its line as far back as its pace still meets the put (seen late)",
                                 qx16 >> 4, qy16 >> 4, -k, unsigned(frame_counter));
                }
                for (std::size_t j = e0; j < pieces.size(); ++j) {
                    Piece& p = pieces[j];
                    p.order = 0; p.oam = -1; p.owner = -1;   // in front of the world sprites, as the other pod copies
                    p.native = true; p.presented = true; p.fade_hold = true;
                }
            }
        }
    }
    // (round 31c, slot 4) kHideUntilWalk from the room's first frames: the
    // guard pass that hides a listed actor standing on its spot does not run
    // during the room's fade-in (gGame.mode 6), and room 194's Lucas showed his
    // head over the bottom bar for ~30 frames after the wipe. A listed actor
    // standing still (or on its first frame here), with no hardware entry and
    // no guard copy, is left out. MOTHER3_WS_HIDE_WALK=0: off as before.
    {
        static std::array<int, 25> lx{}, ly{};
        static std::array<std::uint32_t, 25> lf{};
        const unsigned hroom = m.u16(kCurRoom);
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.virt || a.id < 0 || a.id >= 25) continue;
            const int x16 = m.s16(a.o), y16 = m.s16(a.o + 2);
            const std::size_t id = std::size_t(a.id);
            const bool still = !(lf[id] + 1u == frame_counter) || (lx[id] == x16 && ly[id] == y16);
            lx[id] = x16; ly[id] = y16; lf[id] = frame_counter;
            {
                static const bool hdbg = [] { const char* e = std::getenv("MOTHER3_WS_HIDE_DEBUG"); return e && *e == '1'; }();
                if (hdbg && hide_until_walk(hroom, m.u16(a.o + 0x88), x16 >> 4, y16 >> 4))
                    std::fprintf(stderr, "[mother3:hide] obj%d still %d guard %d walked %d f=%u\n", a.id, still ? 1 : 0,
                                 int(guards_[id].kind), hide_walked_.test(id) ? 1 : 0, unsigned(frame_counter));
            }
            if (!still || guards_[id].kind != Guard::kNone || hide_walked_.test(id)) continue;
            if (!hide_until_walk(hroom, m.u16(a.o + 0x88), x16 >> 4, y16 >> 4)) continue;
            // seen natively: a hardware piece on a native row the letterbox's
            // box does not cover (rows under the box show only in the margins'
            // layout: room 194's Lucas, f90)
            bool seen = false;
            for (const auto& p : pieces) {
                if (p.owner != a.id || p.kind != 0 || p.oam < 0) continue;
                const int h = piece_h(p), w = piece_w(p);
                if (p.x + w <= 0 || p.x >= 240) continue;
                // (every listed spot is under the bottom box, native rows
                // 124-159: only a row above it counts as seen)
                seen = std::max(0, p.y) < 124 && p.y + h > 0;
            }
            {
                static const bool hdbg2 = [] { const char* e = std::getenv("MOTHER3_WS_HIDE_DEBUG"); return e && *e == '1'; }();
                if (hdbg2) {
                    int n = 0;
                    for (const auto& p : pieces) n += p.owner == a.id && p.kind <= 2;
                    std::fprintf(stderr, "[mother3:hide] obj%d seen %d pieces %d sy %d\n", a.id, seen ? 1 : 0, n, a.sy);
                }
            }
            if (seen) continue;
            for (const auto& p : pieces)
                if (p.owner == a.id && p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
            pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                             return p.kind <= 2 && p.owner == a.id;
                         }), pieces.end());
        }
    }
    // (round 36, slot 2; the user) Room 326, the
    // mermaids and the O2 machine: the room's load scene puts the octopus taxi
    // (obj5 0x0AA 264,527) with the party on it (obj0 0x004 264,487, obj1 0x00C
    // 256,495, obj2 0x00F 272,495, obj3 0x009 264,503) under the bottom
    // letterbox box (native rows 124-159) and the bottom margin; the HUD layout
    // showed them standing there through the whole dialogue (f264-695). After
    // the last line closes the script runs delay 16 (0x092ADAF8), a CALLF (8),
    // delay 64 (0x092ADB08), a CALLF (24) and moves the octopus up at 0.5 px a
    // frame (0x092AC3AC), the riders 2/4/6/8 frames after it: its first step is
    // delay+98 frames after 0x092ADAF8, delay+25 after 0x092ADB08. While a
    // member stands on its spot before its step: nothing of it until the lead
    // is known, then its own pieces (its pose, its animation: the riders do not
    // walk) drawn 8/16 px a frame lower per frame left, so the group rises from
    // under the output's bottom bar and is on its spot on its step, where the
    // actor goes on. Not a regression (round 28's r39z the same). MOTHER3_WS_RIDE_IN=0: off.
    {
        struct RideIn { std::uint8_t slot; std::uint16_t sprite; std::int16_t x, y; std::uint8_t after; };
        static constexpr RideIn kRideIn[] = {
            {5, 0x0AA, 264, 527, 0},   // the octopus taxi
            {0, 0x004, 264, 487, 2},   // Lucas
            {1, 0x00C, 256, 495, 4},   // Kumatora
            {2, 0x00F, 272, 495, 6},   // Duster
            {3, 0x009, 264, 503, 8},   // Boney
        };
        static const bool ride_in_on = env_on("MOTHER3_WS_RIDE_IN");
        static bool armed = false;
        static int anchor_lead = -1;
        static std::uint32_t anchor_frame = 0, last_frame = 0;
        const bool cont = frame_counter - last_frame <= 2u;
        last_frame = frame_counter;
        auto on_spot = [&](const RideIn& r) {
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(r.slot);
            return m.u16(o + 0x88) == r.sprite && m.s16(o) == r.x * 16 && m.s16(o + 2) == r.y * 16;
        };
        int on = 0;
        for (const auto& r : kRideIn) on += on_spot(r) ? 1 : 0;
        const unsigned rroom = m.u16(kCurRoom);
        if (!ride_in_on || rroom != 326 || !cont || !on) { armed = false; anchor_lead = -1; }
        const std::uint32_t lpc = m.u32(kLogicPc);
        const bool logic = (m.u8(kLogicState) & 7) == 5;
        // armed by the arrival scene's own commands, all five on their spots
        if (ride_in_on && rroom == 326 && cont && !armed && logic && lpc >= 0x092ADA58u && lpc <= 0x092ADB08u &&
            on == int(std::size(kRideIn)))
            armed = true;
        if (armed) {
            if (logic && (lpc == 0x092ADAF8u || lpc == 0x092ADB08u)) {
                anchor_lead = int(m.u16(kLogicDelay)) + (lpc == 0x092ADAF8u ? 98 : 25);
                anchor_frame = frame_counter;
            }
            const int left = anchor_lead >= 0 ? anchor_lead - int(frame_counter - anchor_frame) : -1;
            for (const auto& r : kRideIn) {
                if (!on_spot(r)) continue;          // walking: the game's own
                const int id = r.slot;
                const int li = left >= 0 ? left + int(r.after) : (anchor_lead >= 0 ? std::max(0, left + int(r.after)) : -1);
                // (its step due, li 0..1: still drawn here, on its spot -- left to the
                // hardware it stood under the box rows, which the layout shows as
                // world: the riders blinked out for 2-6 frames one by one, the user)
                // its effect sprites the native picture does not show (bubbles in the box rows)
                const auto& b = body[std::size_t(id)];
                if (b.any && m.oam)
                    for (int k = 0; k < 128; ++k) {
                        if (world_oam_.test(std::size_t(k)) || suppress_oam_.test(std::size_t(k))) continue;
                        const auto* e = m.oam + k * 8;
                        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                        if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || ((a0 >> 10) & 3) >= 2 || (a0 >> 14) >= 3) continue;
                        if ((a2 >> 12) >= 12) continue;
                        const int w = kW[a0 >> 14][a1 >> 14], h = kH[a0 >> 14][a1 >> 14];
                        const int x = unwrap(int(a1 & 511), (b.x0 + b.x1) / 2, 512);
                        const int y = unwrap(int(a0 & 255), (b.y0 + b.y1) / 2, 256);
                        if (x + w <= b.x0 - 8 || x >= b.x1 + 8 || y + h <= b.y0 - 8 || y >= b.y1 + 8) continue;
                        if (box_seen(x, y, x + w, y + h, int((a2 >> 10) & 3))) continue;
                        suppress_oam_.set(std::size_t(k));
                    }
                if (li < 0) {   // lead not known yet: nothing of it
                    for (const auto& p : pieces)
                        if (p.owner == id && p.kind <= 2 && p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                    pieces.erase(std::remove_if(pieces.begin(), pieces.end(),
                                                [&](const Piece& p) { return p.kind <= 2 && p.owner == id; }),
                                 pieces.end());
                    continue;
                }
                // li frames before its step, 8/16 px a frame lower (its hardware entries show
                // its RAM a frame late, so li ticks, not li - 1: 1 px every 2 frames through the step)
                const int dy = ((r.y * 16 + 8 * li) >> 4) - r.y;
                for (auto& p : pieces) {
                    if (p.owner != id || p.kind > 2) continue;
                    if (p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                    p.oam = -1;
                    p.y += dy;
                    p.presented = true;   // drawn on the box rows (world under the HUD) and in the margin
                }
            }
        }
    }
    // (round 31b, slot 8; the user) Room 79's mole cricket: obj10 is its mat with the cricket on
    // it (sprite 080, one 16x16 piece) at 264,655; the scene puts it beside
    // Lucas as sprite 093 and, after its shop, it walks up out of the native
    // picture to 329,713 and is put back on the mat (080) at once; event flag
    // 950 is set then. Before flag 950 the mat is drawn without the cricket
    // (its own border and fill, the cricket's pixels filled in); on the put
    // back a copy of the cricket (its walk frames as last drawn) walks on to
    // the mat at its pace, the mat empty until it arrives.
    // MOTHER3_WS_MOLE_MAT=0: as the game shows it.
    {
        struct Rec { Piece p; std::vector<std::uint8_t> bytes; int rx = 0, ry = 0; };
        static std::vector<std::vector<Rec>> walk_frames;   // ring of the cricket's last drawn frames
        static std::size_t walk_next = 0;
        static std::uint32_t last93_frame = 0;
        static int last93_x16 = 0, last93_y16 = 0;
        static bool walk_on = false;
        static int walk_x16 = 0, walk_y16 = 0, walk_tx16 = 0, walk_ty16 = 0, walk_k = 0;
        static const bool mat_on = env_on("MOTHER3_WS_MOLE_MAT");
        static std::array<std::uint8_t, 128> empty_mat{};
        static bool mat_built = false;
        if (!mat_built) {
            mat_built = true;
            static const char* rows[16] = {
                "0000000000000000", "0000000000000000", "0000000000000000", "0000000000000000",
                "0111111111111100", "1334343434343310", "1433333333333410", "1333333333333310",
                "1433333333333410", "1333333333333310", "1433333333333410", "1333333333333310",
                "1433333333333410", "1333333333333310", "1343434343434310", "0111111111111100"};
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    const unsigned v = unsigned(rows[y][x] - '0');
                    const int t = (y / 8) * 2 + x / 8;
                    std::uint8_t& b = empty_mat[std::size_t(t * 32 + (y & 7) * 4 + (x & 7) / 2)];
                    b = static_cast<std::uint8_t>((x & 1) ? (b & 0x0F) | (v << 4) : (b & 0xF0) | v);
                }
        }
        const unsigned mroom = m.u16(kCurRoom);
        int i10 = -1;
        for (int i = 0; i < actor_count; ++i) if (actors[i].id == 10 && !actors[i].virt) i10 = i;
        if (!mat_on || mroom != 79 || i10 < 0) {
            walk_on = false; walk_frames.clear(); walk_next = 0;
        } else {
            const auto& a = actors[std::size_t(i10)];
            const std::uint16_t spr = m.u16(a.o + 0x88);
            const int wx16 = m.s16(a.o), wy16 = m.s16(a.o + 2);
            // world (1/16 px) -> native px: the actor's own place and its pieces' origin
            const int ox = a.sx + delta_x - (wx16 >> 4), oy = a.sy + delta_y - (wy16 >> 4);
            const bool met = (m.u8(kEventFlags + 950 / 8) >> (950 % 8)) & 1;
            if (spr == 0x93) {
                std::vector<Rec> fr;
                for (const auto& p : pieces) {
                    if (p.owner != 10 || p.affine || (p.kind != 0 && p.kind != 1)) continue;
                    Rec r; r.p = p; r.rx = p.x - (a.sx + delta_x); r.ry = p.y - (a.sy + delta_y);
                    r.p.oam = -1; r.p.native = true; r.p.fade_hold = true;
                    if (p.kind == 0 && !p.from_rom && m.vram) {
                        const int n = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                        r.bytes.assign(std::size_t(n) * 32, 0);
                        for (int t = 0; t < n; ++t) {
                            const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                            if (off + 32 > 0x18000) break;
                            std::memcpy(r.bytes.data() + std::size_t(t) * 32, m.vram + off, 32);
                        }
                    }
                    fr.push_back(std::move(r));
                }
                if (!fr.empty() && (wx16 != last93_x16 || wy16 != last93_y16)) {
                    if (walk_frames.size() < 16) walk_frames.push_back(std::move(fr));
                    else walk_frames[walk_next % 16] = std::move(fr);
                    ++walk_next;
                }
                last93_frame = frame_counter; last93_x16 = wx16; last93_y16 = wy16;
            } else if (spr == 0x80 && !walk_on && last93_frame && frame_counter == last93_frame + 1u && !walk_frames.empty() &&
                       std::max(std::abs(wx16 - last93_x16), std::abs(wy16 - last93_y16)) > 16 * 16) {
                walk_on = true; walk_k = 0;
                walk_x16 = last93_x16; walk_y16 = last93_y16; walk_tx16 = wx16; walk_ty16 = wy16;
                std::fprintf(stderr, "[mother3:obj] mole cricket walks back to its mat: %d,%d -> %d,%d frame=%u\n",
                             walk_x16 >> 4, walk_y16 >> 4, wx16 >> 4, wy16 >> 4, unsigned(frame_counter));
            }
            // The mat stays where it lies while the cricket is elsewhere (the
            // scene and the shop: obj10 is then sprite 093 beside Lucas).
            static bool mat_known = false;
            static Piece mat_piece;
            static int mat_x16 = 0, mat_y16 = 0, mat_rx = 0, mat_ry = 0;
            static std::array<std::uint16_t, 16> mat_pal{};
            if (spr == 0x80) {
                for (const auto& p : pieces) {
                    if (p.owner != 10 || p.affine || (p.kind != 0 && p.kind != 1)) continue;
                    mat_piece = p; mat_known = true;
                    mat_x16 = wx16; mat_y16 = wy16;
                    mat_rx = p.x - (a.sx + delta_x); mat_ry = p.y - (a.sy + delta_y);
                    if (m.pal)
                        for (int k = 0; k < 16; ++k)
                            mat_pal[std::size_t(k)] = static_cast<std::uint16_t>(m.pal[0x200 + p.palette * 32 + 2 * k] |
                                                                                 (m.pal[0x201 + p.palette * 32 + 2 * k] << 8));
                    break;
                }
            } else if (mat_known && spr == 0x93) {
                Piece p = mat_piece;
                p.oam = -1; p.from_rom = false; p.own_tiles = empty_mat.data();
                p.native = true; p.fade_hold = true; p.owner = -1;
                p.x = (mat_x16 >> 4) + ox + mat_rx; p.y = (mat_y16 >> 4) + oy + mat_ry;
                // its colours: the bank's own while it still holds them
                bool same = m.pal != nullptr;
                for (int k = 1; k < 16 && same; ++k)
                    same = static_cast<std::uint16_t>(m.pal[0x200 + p.palette * 32 + 2 * k] |
                                                      (m.pal[0x201 + p.palette * 32 + 2 * k] << 8)) == mat_pal[std::size_t(k)];
                if (!same) p.own_pal = mat_pal.data();
                pieces.push_back(p);
            }
            // (round 31d; the user) The
            // scene puts the cricket (093) at 333,833, under the bottom box on
            // the GBA, at once: a copy walks up from under the output's bottom
            // edge to that spot at its pace (its walk up, anim 12), the cricket
            // itself left out until the copy is there.
            static bool enter_on = false;
            static int enter_y16 = 0, enter_k = 0;
            static std::uint16_t last_spr = 0;
            static std::uint32_t last_spr_frame = 0;
            if (spr == 0x93 && !met && last_spr == 0x80 && frame_counter == last_spr_frame + 1u && !enter_on) {
                const int bottom_world = (top_ + height_) - oy;   // world y of the output's bottom edge
                if ((wy16 >> 4) < bottom_world + 8) {
                    enter_on = true; enter_k = 0;
                    enter_y16 = (bottom_world + 12) * 16;
                    std::fprintf(stderr, "[mother3:obj] mole cricket walks in from the bottom edge to %d,%d frame=%u\n",
                                 wx16 >> 4, wy16 >> 4, unsigned(frame_counter));
                }
            }
            last_spr = spr; last_spr_frame = frame_counter;
            if (enter_on) {
                if (spr != 0x93) {
                    enter_on = false;
                } else {
                    enter_y16 = std::max(wy16, enter_y16 - 32);
                    for (const auto& p : pieces)
                        if (p.owner == 10 && p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const Piece& p) {
                                     return p.kind <= 2 && p.owner == 10;
                                 }), pieces.end());
                    RomFrame wf;
                    unsigned nx = 0;
                    if (!rom_frame(a, 12, unsigned(enter_k), &nx, &wf, true)) {
                        std::vector<Piece> cp;
                        push_rom(i10, wf, (wx16 >> 4) + ox, (enter_y16 >> 4) + oy, a.prio, cp);
                        for (auto& p : cp) { p.native = true; p.fade_hold = true; pieces.push_back(p); }
                    }
                    enter_k = int(nx);
                    if (enter_y16 == wy16) enter_on = false;
                }
            }
            if (spr == 0x80 && (!met || walk_on)) {
                for (auto& p : pieces) {
                    if (p.owner != 10 || p.affine || (p.kind != 0 && p.kind != 1)) continue;
                    if (p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                    p.oam = -1; p.from_rom = false; p.own_tiles = empty_mat.data();
                    p.native = true; p.fade_hold = true;
                }
            }
            if (walk_on) {
                if (spr != 0x80) {
                    walk_on = false;
                } else {
                    // its pace while it walked up (2 px a frame), straight on
                    const int sp = 32;
                    walk_x16 += std::clamp(walk_tx16 - walk_x16, -sp, sp);
                    walk_y16 += std::clamp(walk_ty16 - walk_y16, -sp, sp);
                    // (the frames in the order they were drawn: the ring's oldest first)
                    const std::size_t nfr = walk_frames.size();
                    const std::size_t idx = nfr < 16 ? std::size_t(walk_k) % nfr : (walk_next + std::size_t(walk_k)) % 16;
                    const auto& fr = walk_frames[idx];
                    ++walk_k;
                    const int fx = (walk_x16 >> 4) + ox, fy = (walk_y16 >> 4) + oy;
                    for (const auto& r : fr) {
                        Piece p = r.p;
                        p.x = fx + r.rx; p.y = fy + r.ry;
                        if (!r.bytes.empty()) p.own_tiles = r.bytes.data();
                        pieces.push_back(p);
                    }
                    if (walk_x16 == walk_tx16 && walk_y16 == walk_ty16) walk_on = false;
                }
            }
        }
    }
    {
        static const int dbg_id = [] { const char* e = std::getenv("M3DBG_ID"); return e ? std::atoi(e) : -1; }();
        static const int dbg_px = [] { const char* e = std::getenv("M3DBG_PX"); return e ? std::atoi(e) : -9999; }();
        static const int dbg_py = [] { const char* e = std::getenv("M3DBG_PY"); return e ? std::atoi(e) : -9999; }();
        for (const auto& p : pieces)
            if ((dbg_id >= 0 && p.owner == dbg_id) ||
                (dbg_px > -9999 && dbg_px >= p.x && dbg_px < p.x + kW[p.shape][p.size] && dbg_py >= p.y && dbg_py < p.y + kH[p.shape][p.size]))
                std::fprintf(stderr, "[dbg] piece obj%d x %d y %d prio %d oam %d kind %d pres %d nat %d sup %d frame=%u\n", p.owner, p.x, p.y,
                             p.priority, p.oam, p.kind, p.presented ? 1 : 0, p.native ? 1 : 0,
                             p.oam >= 0 && suppress_oam_.test(std::size_t(p.oam)) ? 1 : 0, unsigned(frame_counter));
    }
    // ---- rasterise outside the native rectangle only
    // (round 21: and kNativeWalkIn pieces, MOTHER3_WS_NATIVE_PIECES=0: off)
    static const bool native_ok = [] { const char* e = std::getenv("MOTHER3_WS_NATIVE_PIECES"); return !(e && *e == '0'); }();
    // (round 29; the user) While the airship comes out of the output's top edge
    // (FieldView::ship_entry_offset), the ladder hung in the native rows where
    // the game put it while only its margin rows were lifted with the hull: on
    // the entrance's first frame the hull was still under the top bar and the
    // ladder hung from nothing (film f4279). The whole ladder now goes with the
    // hull: drawn as a native piece lifted by the same offset, its hardware
    // entries left out, until the hull meets its place. MOTHER3_WS_LADDER_LIFT=0:
    // margin rows only (round 28).
    {
        static const bool whole = [] { const char* e = std::getenv("MOTHER3_WS_LADDER_LIFT"); return !(e && *e == '0'); }();
        if (whole && native_ok && field.ship_entry_offset() > 0 && room == 429)
            for (auto& p : pieces) {
                if (p.kind > 1 || p.owner < 0 || p.owner >= 25 ||
                    m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) != 0x1DC)
                    continue;
                p.native = true; p.presented = true; p.lift_whole = true;
                if (p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
            }
    }
    {
        // MOTHER3_WS_PIECE_DEBUG=<sprite hex>: every piece of that sprite's actors.
        static const unsigned dbg_spr = [] { const char* e = std::getenv("MOTHER3_WS_PIECE_DEBUG"); return e ? unsigned(std::strtoul(e, nullptr, 16)) : 0u; }();
        static const unsigned dbg_spr2 = [] { const char* e = std::getenv("MOTHER3_WS_PIECE_DEBUG2"); return e ? unsigned(std::strtoul(e, nullptr, 16)) : 0u; }();
        if (dbg_spr && !repeat)
            for (const auto& p : pieces)
                if (p.kind <= 1 && p.owner >= 0 && p.owner < 25 &&
                    (m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) == dbg_spr || m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) == dbg_spr2))
                    std::fprintf(stderr, "[mother3:piece] obj%d kind %d rom %d src %#x tile %#x x %d y %d sh %d sz %d pal %d pres %d oam %d prio %d order %d frame=%u\n",
                                 p.owner, p.kind, p.from_rom ? 1 : 0, unsigned(p.rom), p.tile, p.x, p.y, p.shape, p.size, p.palette,
                                 p.presented ? 1 : 0, p.oam, p.priority, p.order, unsigned(frame_counter));
    }
    // (round 51; the user) Depth of a
    // copy: by its own feet against the feet of whoever it overlaps, each where
    // it is drawn (the guest's rule, sub_08032958). A continuity copy had the
    // rank of its actor's real place: room 17, Bateau walks off to the left on
    // row 880 while the script has him parked at 152,704, so he passed behind
    // the frog on row 863. A guard copy or stand-in is ranked by its own feet
    // (copy_order) but over the others' real places: two copies side by side
    // could tie (room 17, Lighter and Fuel walking in). Only a copy whose order
    // is wrong against an overlapping sprite of the same priority changes: it
    // takes its neighbour's order and the place in the list right after (behind)
    // or before (in front of) it, as the first one drawn wins. Copies between
    // others that are copies too are settled over a few passes, the actors the
    // game draws first. MOTHER3_WS_TRACK_DEPTH=0: the ranks.
    std::array<int, 25> index_of{};
    index_of.fill(-1);
    for (int i = 0; i < actor_count; ++i)
        if (actors[i].id >= 0 && actors[i].id < 25) index_of[std::size_t(actors[i].id)] = i;
    // Actor j drawn in front of actor i, both by the feet they are drawn with.
    // Two that walk side by side step on different frames, so their feet are a
    // row apart on some frames and level on others: such a pair keeps the order
    // it had the frame before. Two on one spot (a party that comes in or parts
    // from its gathering point) have the order the game draws them in, by their
    // real places: by the row or two one of them was ahead they swapped, and
    // swapped back as the game drew them (room 210, Kumatora and Wess).
    struct PairDepth { int frame = -1000, flip = -1000; bool front = false; };
    static std::array<std::array<PairDepth, 25>, 25> pair_depth{};   // [lower id][higher id]: the lower one in front
    auto drawn_in_front = [&](int j, int i) {
        const auto &ai = actors[i], &aj = actors[j];
        int ki = drawn_key[std::size_t(i)], kj = drawn_key[std::size_t(j)];
        if (ai.id < 5 && aj.id < 5 && !ai.virt && !aj.virt) {   // MOTHER3_WS_PARTY_DEPTH's rule for the party
            const int yi = (m.s16(ai.o + 2) >> 4) + ki - ai.key, yj = (m.s16(aj.o + 2) >> 4) + kj - aj.key;
            if (yi != yj && std::abs(yi - yj) <= 24) { ki = yi; kj = yj; }
        }
        const bool stacked = std::abs(drawn_x[std::size_t(i)] - drawn_x[std::size_t(j)]) <= 6 && std::abs(ki - kj) <= 4;
        if (stacked) { ki = ai.key; kj = aj.key; }
        bool front = kj != ki ? kj > ki : j < i;
        const int now = int(frame_counter), lo = std::min(ai.id, aj.id), hi = std::max(ai.id, aj.id);
        if (lo < 0 || hi >= 25 || lo == hi) return front;
        auto& pd = pair_depth[std::size_t(lo)][std::size_t(hi)];
        const bool known = now - pd.frame >= 0 && now - pd.frame <= 2, j_low = aj.id == lo;
        if (known && !stacked && std::abs(kj - ki) <= 1) front = pd.front == j_low;
        if (known && pd.front != (front == j_low)) {
            static const int level = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
            if (level >= 2 && now - pd.flip < 12)
                std::fprintf(stderr, "[mother3:audit2] copy depth flips obj%d obj%d (keys %d/%d) room=%u frame=%d\n", aj.id, ai.id, kj, ki,
                             unsigned(m.u16(kCurRoom)), now);
            pd.flip = now;
        }
        pd.frame = now; pd.front = front == j_low;
        return front;
    };
    auto overlap_px = [](const Piece& a, const Piece& b) {
        const int x = std::min(a.x + piece_w(a), b.x + piece_w(b)) - std::max(a.x, b.x);
        const int y = std::min(a.y + piece_h(a), b.y + piece_h(b)) - std::max(a.y, b.y);
        return x > 0 && y > 0 ? x * y : 0;
    };
    {
        static const bool on = env_on("MOTHER3_WS_TRACK_DEPTH");
        bool again = on && drawn_copy.any();
        for (int pass = 0; again && pass < 4; ++pass) {
            again = false;
            for (int i = 0; i < actor_count; ++i) {
                if (!drawn_copy.test(std::size_t(i))) continue;
                const int id = actors[i].id;
                auto mine = [&](const Piece& p) { return p.owner == id && p.kind == 1 && p.presented; };
                using Key = std::pair<int, int>;   // order, place in the list
                Key front{-1, -1}, behind{1000, 0}, real_front = front, real_behind = behind;
                bool wrong = false;
                for (std::size_t k = 0; k < pieces.size(); ++k) {
                    const auto& p = pieces[k];
                    if (!mine(p)) continue;
                    for (std::size_t q = 0; q < pieces.size(); ++q) {
                        const auto& o = pieces[q];
                        if (o.kind > 1 || o.owner < 0 || o.owner >= 25 || o.owner == id || p.priority != o.priority) continue;
                        const int j = index_of[std::size_t(o.owner)];
                        if (j < 0 || !overlap_px(p, o)) continue;
                        const bool f = drawn_in_front(j, i);
                        const Key ko{o.order, int(q)}, kp{p.order, int(k)};
                        if (f) front = std::max(front, ko); else behind = std::min(behind, ko);
                        if (!drawn_copy.test(std::size_t(j))) {
                            if (f) real_front = std::max(real_front, ko); else real_behind = std::min(real_behind, ko);
                        }
                        wrong = wrong || (f ? kp < ko : ko < kp);
                    }
                }
                if (!wrong) continue;
                if (!(front < behind)) { front = real_front; behind = real_behind; }
                if (!(front < behind) || (front.first < 0 && behind.first >= 1000)) continue;
                const bool after = front.first >= 0;
                const Key at = after ? front : behind;
                std::vector<Piece> body, rest;
                for (const auto& p : pieces) if (mine(p)) body.push_back(p);
                for (auto& p : body) p.order = at.first;
                rest.reserve(pieces.size());
                for (std::size_t k = 0; k < pieces.size(); ++k) {
                    const bool here = int(k) == at.second;
                    if (here && !after) rest.insert(rest.end(), body.begin(), body.end());
                    if (!mine(pieces[k])) rest.push_back(pieces[k]);
                    if (here && after) rest.insert(rest.end(), body.begin(), body.end());
                }
                pieces.swap(rest);
                again = true;
            }
        }
    }
    // (round 51) A copy on its way in reaches over the native picture's edge while
    // the game does not draw its actor there yet: only the part outside showed, and
    // Fassad (chapter 3's opening, room 29) lost his body for 25 frames, two boots
    // walking. It is drawn whole, as a leaving copy is (native_exit), as long as it
    // is within a body's width of that edge. MOTHER3_WS_SEAM_WHOLE=0: old.
    {
        static const bool seam_whole = env_on("MOTHER3_WS_SEAM_WHOLE");
        constexpr int kSeamReach = 32;
        for (int i = 0; seam_whole && i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.id < 0 || a.id >= 25) continue;
            const auto& gs = guards_[std::size_t(a.id)];
            const bool coming = gs.kind == Guard::kTravel && gs.hidden;
            // (handed over: the game's sprite shows a frame or two later)
            const bool tail = !coming && unsigned(frame_counter) <= seam_until_[std::size_t(a.id)] &&
                              seam_until_[std::size_t(a.id)] - unsigned(frame_counter) <= 3;
            if (!coming && !tail) continue;
            int x0 = 1000, y0 = 1000, x1 = -1000, y1 = -1000;
            bool there = false;   // the game's own sprite of it
            for (const auto& p : pieces) {
                if (p.owner != a.id) continue;
                there = there || (p.kind == 0 && p.oam >= 0 && !p.presented);
                if (p.kind != 1 || !(p.presented || tail)) continue;
                x0 = std::min(x0, p.x); y0 = std::min(y0, p.y); x1 = std::max(x1, p.x + piece_w(p)); y1 = std::max(y1, p.y + piece_h(p));
            }
            if (there || x1 <= 0 || x0 >= 240 || y1 <= 0 || y0 >= 160) continue;
            if (x0 >= kSeamReach && x1 <= 240 - kSeamReach && y0 >= kSeamReach && y1 <= 160 - kSeamReach) continue;
            for (auto& p : pieces)
                if (p.owner == a.id && (p.presented || (tail && p.kind != 0))) p.native = true;
            if (coming) seam_until_[std::size_t(a.id)] = unsigned(frame_counter) + 3;
        }
    }
    // Audits (MOTHER3_WS_ACTOR_AUDIT=2): a copy drawn in front of a sprite it
    // stands behind (or the other way round), and a copy that loses its part
    // inside the native picture while the game does not draw the actor there.
    {
        static const int level = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
        static std::array<unsigned, 25> said_depth{}, said_cut{};
        for (int i = 0; level >= 2 && !repeat && i < actor_count; ++i) {
            const auto& a = actors[i];
            if (a.id < 0 || a.id >= 25) continue;
            int in_px = 0, out_px = 0, at_x = 1000, at_y = 1000;
            for (std::size_t k = 0; k < pieces.size(); ++k) {
                const auto& p = pieces[k];
                if (p.owner != a.id || p.kind != 1 || !p.presented) continue;
                for (std::size_t q = 0; q < pieces.size(); ++q) {
                    const auto& o = pieces[q];
                    if (o.kind > 1 || o.owner < 0 || o.owner >= 25 || o.owner == a.id || index_of[std::size_t(o.owner)] < 0) continue;
                    if (o.priority != p.priority || overlap_px(p, o) < 24) continue;
                    const bool f = drawn_in_front(index_of[std::size_t(o.owner)], i);
                    const bool drawn = o.order != p.order ? o.order < p.order : q < k;
                    if (f == drawn || unsigned(frame_counter) - said_depth[std::size_t(a.id)] < 30) continue;
                    said_depth[std::size_t(a.id)] = unsigned(frame_counter);
                    std::fprintf(stderr, "[mother3:audit2] copy depth obj%d drawn %s obj%d (keys %d/%d, orders %d/%d, track %d) at %d,%d room=%u frame=%u\n",
                                 a.id, drawn ? "behind" : "in front of", o.owner, drawn_key[std::size_t(i)],
                                 drawn_key[std::size_t(index_of[std::size_t(o.owner)])], p.order, o.order,
                                 int(tracks_[std::size_t(a.id)].mode), p.x - left_, p.y - top_, unsigned(m.u16(kCurRoom)),
                                 unsigned(frame_counter));
                }
                if (p.native) continue;
                for (int y = std::max(p.y, 0); y < std::min(p.y + piece_h(p), 160); ++y)
                    if (!cover.rows.test(std::size_t(y))) in_px += std::max(0, std::min(p.x + piece_w(p), 240) - std::max(p.x, 0));
                out_px += piece_w(p) * piece_h(p);
                at_x = std::min(at_x, p.x); at_y = std::min(at_y, p.y);
            }
            bool there = false;   // the game's own sprite of it
            for (const auto& p : pieces) there = there || (p.owner == a.id && p.kind == 0 && p.oam >= 0 && !p.presented);
            if (in_px >= 40 && out_px - in_px >= 40 && !there && unsigned(frame_counter) - said_cut[std::size_t(a.id)] >= 30) {
                said_cut[std::size_t(a.id)] = unsigned(frame_counter);
                std::fprintf(stderr, "[mother3:audit2] copy cut at the native seam obj%d spr %03x track %d guard %d in %d of %d at %d,%d room=%u frame=%u\n",
                             a.id, unsigned(m.u16(a.o + 0x88)), int(tracks_[std::size_t(a.id)].mode), int(guards_[std::size_t(a.id)].kind),
                             in_px, out_px, at_x - left_, at_y - top_, unsigned(m.u16(kCurRoom)), unsigned(frame_counter));
            }
        }
    }
    const auto* obj_pal = m.pal + 0x200;
    std::uint32_t drawn_mask[4] = {0, 0, 0, 0};   // per kind, bit = owner
    // Per actor: box of the body pixels written in the margins this frame
    // (output-relative native coordinates; the presentation audit below).
    // (round 25, slot 3; the user) A copy's pixels in
    // the native picture are composed against the hardware OBJ, whose key is
    // the OAM index; the copy's order is a rank among actors (0, 1, 2...), so
    // Lucas's stand-in (rank 0, in front) lost to Boney's OAM entries (index
    // > 0 there, but compared to 0..). The copy takes the OAM index just after
    // the entries of the actors ranked in front of it (else just before those
    // of the actors behind it). MOTHER3_WS_NATIVE_ORDER=0: the rank as before.
    {
        static const bool native_order_on = env_on("MOTHER3_WS_NATIVE_ORDER"), track_depth = env_on("MOTHER3_WS_TRACK_DEPTH");
        std::array<int, 25> oam_lo{}, oam_hi{}, rank_id{};
        oam_lo.fill(1000); oam_hi.fill(-1); rank_id.fill(-1);
        for (int i = 0; i < actor_count; ++i) rank_id[std::size_t(actors[i].id)] = rank[i];
        for (const auto& p : pieces)
            if (p.kind == 0 && p.oam >= 0 && p.owner >= 0 && p.owner < 25) {
                oam_lo[std::size_t(p.owner)] = std::min(oam_lo[std::size_t(p.owner)], p.oam);
                oam_hi[std::size_t(p.owner)] = std::max(oam_hi[std::size_t(p.owner)], p.oam);
            }
        for (auto& p : pieces) {
            if (!native_order_on || !p.native || p.kind != 1 || p.owner < 0 || p.owner >= 25) continue;
            int front_max = -1, behind_min = 1000;
            for (int j = 0; j < 25; ++j) {
                if (j == p.owner || oam_hi[std::size_t(j)] < 0 || rank_id[std::size_t(j)] < 0) continue;
                const int pi = index_of[std::size_t(p.owner)], pj = index_of[std::size_t(j)];
                const bool front = track_depth && pi >= 0 && pj >= 0 && drawn_copy.test(std::size_t(pi))
                                       ? drawn_in_front(pj, pi) : rank_id[std::size_t(j)] < p.order;
                if (front) front_max = std::max(front_max, oam_hi[std::size_t(j)]);
                else behind_min = std::min(behind_min, oam_lo[std::size_t(j)]);
            }
            if (front_max >= 0) p.native_order = std::min(127, front_max + 1);
            else if (behind_min < 1000) p.native_order = std::max(0, behind_min - 1);
        }
    }
    // (round 39, slot 5; the user) Room 804: Porky's cage hangs from the top: its body (64x64, OAM y
    // 211) wraps onto native rows 0..19, the chain above it (32x64 pieces at
    // OAM y 147, ending at 211) belongs above the picture's top, but the
    // hardware draws it on rows 147..210: natively under the letterbox's bottom
    // bar, here between the people at the bottom. A piece stacked right on top
    // of a wrapping piece (its bottom = that piece's raw top, same palette,
    // overlapping columns) is above the top too: placed there and its hardware
    // entry left out; repeated up the stack. MOTHER3_WS_WRAP_STACK=0: off.
    {
        static const bool stack_on = [] { const char* e = std::getenv("MOTHER3_WS_WRAP_STACK"); return !(e && *e == '0'); }();
        bool changed = stack_on && m.oam;
        std::vector<char> above(pieces.size(), 0);
        // seeds: a piece wrapping onto the top rows, or (round 39e) one at the
        // very top whose stack continues above the screen in raw rows 160..255
        // (the cage at raw y 0..63 with its chain ending exactly at 256: fully
        // in 160..255, not wrapping, so it was drawn in the bottom margin)
        std::vector<char> seed_top(pieces.size(), 0);
        for (std::size_t j = 0; changed && j < pieces.size(); ++j) {
            const auto& b = pieces[j];
            if (b.kind != 0 || b.oam < 0 || b.affine) continue;
            const int rb = m.oam[b.oam * 8];
            if (rb >= 160 && rb + piece_h(b) > 256) above[j] = 1;
            else if (rb < 64 && rb + piece_h(b) <= 160) seed_top[j] = 1;
        }
        for (int pass = 0; changed && pass < 4; ++pass) {
            changed = false;
            for (std::size_t i = 0; i < pieces.size(); ++i) {
                auto& a = pieces[i];
                if (above[i] || a.kind != 0 || a.oam < 0 || a.affine) continue;
                const int ra = m.oam[a.oam * 8], ha = piece_h(a);
                if (ra + ha > 256 || ra < 96) continue;
                for (std::size_t j = 0; j < pieces.size(); ++j) {
                    if ((!above[j] && !seed_top[j]) || j == i) continue;
                    const auto& b = pieces[j];
                    const int rb = m.oam[b.oam * 8];
                    // right on top of it, modulo the 256-row OAM space
                    if ((ra + ha) % 256 != rb || a.palette != b.palette) continue;
                    if (seed_top[j] && ra < 160) continue;   // (a top seed only takes a piece above the screen)
                    if (a.x + piece_w(a) <= b.x || b.x + piece_w(b) <= a.x) continue;
                    a.y = ra - 256;
                    suppress_oam_.set(std::size_t(a.oam));
                    above[i] = 1; changed = true;
                    break;
                }
            }
        }
    }
    // (round 39, slot 5; the user) Room 806, the falling platform: the script stands Flint (0x001)
    // on its left rim (native x ~90), half over the shaft's wall; the falling
    // platform's walls then cut him. He is drawn kDrawShift px further in (his
    // hardware entries left out, his pieces drawn at the shifted place).
    // MOTHER3_WS_DRAW_SHIFT=0: off.
    {
        static const bool shift_on = [] { const char* e = std::getenv("MOTHER3_WS_DRAW_SHIFT"); return !(e && *e == '0'); }();
        // (correction, the user) Room 804: Flint stands at 240,424..432
        // with his head on the bottom edge of the red platform that falls, his
        // body below it; he falls with it to y 460. Drawn 16 px up there (from
        // the scene's start: no step). Room 806 is left as the game draws it.
        struct DrawShift { std::uint16_t room, sprite; std::int16_t x0, x1, y0, y1; int dx, dy; };
        static constexpr DrawShift kDrawShift[] = {{804, 0x001, 238, 242, 420, 470, 0, -20}};
        for (const auto& ds : kDrawShift) {
            if (!shift_on || unsigned(m.u16(kCurRoom)) != ds.room) continue;
            for (int j = 0; j < 25; ++j) {
                const std::uint32_t oj = kObjects + kObjectStride * std::uint32_t(j);
                if (m.u16(oj + 0x88) != ds.sprite) continue;
                const int jx = m.s16(oj) >> 4, jy = m.s16(oj + 2) >> 4;
                if (jx < ds.x0 || jx > ds.x1 || jy < ds.y0 || jy > ds.y1) continue;
                // (round 39b) placed on his spot (g_flint_spot, walkaround block):
                // drawn at 248,418 through the game's push, then falling with the piece
                if (!g_flint_spot.placed || g_flint_spot.room != ds.room) continue;
                // (round 39e; the user) the whole group, Flint included, is
                // moved down 8 px before the fall: a constant offset follows them
                const int dyv = ds.dy;
                // the hardware entries themselves are presented shifted (the engine
                // composes them like any OBJ: the falling floor's front edge hides
                // him as it hides the others); margin copies of them move too
                // (round 39c) sorted with the sprites of his new row: behind every
                // actor standing in front of it (a larger y), whatever the OAM order
                // the game gave him for his own place
                int front_max = -1;
                const int disp_y = jy + dyv, disp_x = jx + ds.dx;
                for (const auto& q : pieces) {
                    if (q.owner < 0 || q.owner >= 25 || q.owner == j || q.oam < 0 || q.kind != 0) continue;
                    const std::uint32_t qo = kObjects + kObjectStride * std::uint32_t(q.owner);
                    const int qx = m.s16(qo) >> 4, qy = m.s16(qo + 2) >> 4;
                    // only the neighbours he overlaps (the others keep their order)
                    if (std::abs(qx - disp_x) > 20 || std::abs(qy - disp_y) > 32) continue;
                    if (qy > disp_y) front_max = std::max(front_max, q.oam);
                }
                for (auto& p : pieces) {
                    if (p.owner != j || p.affine) continue;
                    if (p.oam >= 0) {
                        oam_shift_.set(std::size_t(p.oam));
                        oam_dx_[std::size_t(p.oam)] = std::int8_t(ds.dx);
                        oam_dy_[std::size_t(p.oam)] = std::int8_t(dyv);
                        if (front_max >= p.oam) oam_order_[std::size_t(p.oam)] = std::int16_t(std::min(127, front_max + 1));
                    }
                    p.x += ds.dx; p.y += dyv;
                }
            }
        }
    }
    // (round 39f; the user) Room 804: Alec (0x058)
    // stands at 232,455 below the native picture (under the letterbox natively);
    // a villager right behind him (smaller y) is raised to OBJ priority 1 by the
    // script and then covers him wholly in the bottom margin. Alec is sorted in
    // front of any actor he overlaps that stands behind him: his margin pieces
    // take that priority and an order before its pieces, his hardware entries
    // the same (engine order provider). MOTHER3_WS_DEPTH_FIX_804=0: off.
    {
        static const bool df_on = [] { const char* e = std::getenv("MOTHER3_WS_DEPTH_FIX_804"); return !(e && *e == '0'); }();
        int aid = -1;
        for (int j = 0; df_on && m.u16(kCurRoom) == 804 && j < 25; ++j)
            if (m.u16(kObjects + kObjectStride * std::uint32_t(j) + 0x88) == 0x058 &&
                (m.u8(kObjects + kObjectStride * std::uint32_t(j) + 0xBC) & 3) == 3) aid = j;
        if (aid >= 0) {
            const std::uint32_t ao = kObjects + kObjectStride * std::uint32_t(aid);
            const int ay = m.s16(ao + 2) >> 4;
            int bx0 = 1 << 20, by0 = 1 << 20, bx1 = -(1 << 20), by1 = -(1 << 20);
            for (const auto& p : pieces)
                if (p.owner == aid && p.kind == 0) {
                    bx0 = std::min(bx0, p.x); by0 = std::min(by0, p.y);
                    bx1 = std::max(bx1, p.x + piece_w(p)); by1 = std::max(by1, p.y + piece_h(p));
                }
            int want_prio = 4, min_order = 1 << 20, min_oam = 128;
            for (const auto& q : pieces) {
                if (q.owner < 0 || q.owner >= 25 || q.owner == aid || q.kind != 0) continue;
                const int qy = m.s16(kObjects + kObjectStride * std::uint32_t(q.owner) + 2) >> 4;
                if (qy >= ay) continue;   // only those behind him
                if (q.x >= bx1 || q.x + piece_w(q) <= bx0 || q.y >= by1 || q.y + piece_h(q) <= by0) continue;
                want_prio = std::min(want_prio, q.priority);
                min_order = std::min(min_order, q.order);
                if (q.oam >= 0) min_oam = std::min(min_oam, q.oam);
            }
            if (want_prio < 4)
                for (auto& p : pieces) {
                    if (p.owner != aid || p.priority <= want_prio) continue;
                    p.priority = want_prio;
                    p.order = std::max(0, std::min(p.order, min_order - 1));
                    if (p.oam >= 0 && !oam_shift_.test(std::size_t(p.oam))) {
                        oam_shift_.set(std::size_t(p.oam));
                        oam_dx_[std::size_t(p.oam)] = 0; oam_dy_[std::size_t(p.oam)] = 0;
                        oam_order_[std::size_t(p.oam)] = std::int16_t(((want_prio + 1) << 8) | std::max(0, std::min(p.oam, min_oam - 1)));
                    }
                }
        }
    }
    // (round 40; the user) Room 700, the mole game:
    // while the camera looks at the stage, the game parks the followers (they
    // vanish) and puts Lucas 8 px forward, then walks him, ~18 frames before the
    // host's dialogue box opens. Natively that happens below the picture; the
    // bottom margin showed it. The party's last picture before that (pieces,
    // tiles, colours, world place) is shown instead, and the party's own pieces
    // are left out, until the dialogue box is open (it covers those rows), so
    // the change happens behind the box. Once per room visit.
    // MOTHER3_WS_PARTY_HOLD_700=0: off.
    {
        static const bool ph_on = [] { const char* e = std::getenv("MOTHER3_WS_PARTY_HOLD_700"); return !(e && *e == '0'); }();
        struct HoldPiece { Piece p; int wx = 0, wy = 0; std::vector<std::uint8_t> tiles; std::array<std::uint16_t, 16> pal{}; };
        static std::vector<HoldPiece> last, held;
        static int last_members = 0, hold_state = 0, hold_age = 0;   // 0 watching, 1 holding, 2 done
        static unsigned ph_room = 0xFFFF;
        const unsigned rnow = unsigned(m.u16(kCurRoom));
        if (ph_room != rnow) { ph_room = rnow; last.clear(); held.clear(); last_members = 0; hold_state = 0; hold_age = 0; }
        if (ph_on && rnow == 700 && hold_state < 2) {
            // (the box: the HUD laid the dialogue box out on the last frame)
            const int cov = 0; const Cover cv{};
            const bool box_open = hud_box_;
            // each member's top-left in the world now; a member put more than 24 px
            // away in one frame (the followers go to 9,9) or gone ends the picture
            std::array<int, 5> mx{}, my{};
            std::bitset<5> seen;
            for (auto& v : mx) v = 1 << 20;
            for (auto& v : my) v = 1 << 20;
            for (const auto& p : pieces)
                if (p.owner >= 0 && p.owner < 5 && p.kind <= 1) {
                    seen.set(std::size_t(p.owner));
                    mx[std::size_t(p.owner)] = std::min(mx[std::size_t(p.owner)], p.x + cam_x);
                    my[std::size_t(p.owner)] = std::min(my[std::size_t(p.owner)], p.y + cam_y);
                }
            static std::array<int, 5> lmx{}, lmy{};
            static std::bitset<5> lseen;
            bool jumped = false;
            for (int i = 0; i < 5; ++i)
                if (lseen.test(std::size_t(i)) &&
                    (!seen.test(std::size_t(i)) || std::abs(mx[std::size_t(i)] - lmx[std::size_t(i)]) > 24 ||
                     std::abs(my[std::size_t(i)] - lmy[std::size_t(i)]) > 24))
                    jumped = true;
            const int members = jumped ? 0 : int(seen.count());
            auto party_outside = [&](const std::vector<HoldPiece>& v) {
                // (diagnostic only: in the mole game the party stands under the native
                // picture's bottom rows, natively unseen - checked at 240x160)
                for (const auto& h : v)
                    if (h.p.kind <= 1 && h.p.oam >= 0) return false;
                return !v.empty();
            };
            if (std::getenv("M3DBG_HOLD"))
                std::fprintf(stderr, "[dbg] hold members %d last %d box %d msg %u prio %d outside %d state %d rep %d frame=%u\n", members,
                             last_members, box_open ? 1 : 0, unsigned(m.u8(0x0201AB40)), cv.prio, party_outside(last) ? 1 : 0, hold_state, repeat ? 1 : 0,
                             unsigned(frame_counter));
            if (hold_state == 0) {
                if (!repeat && !box_open && last_members >= 2 && members < last_members) {
                    held = last; hold_state = 1; hold_age = 0;
                    std::fprintf(stderr, "[mother3:obj] room 700: party parked below the picture before the box: last picture "
                                 "held (%d pieces) frame=%u\n", int(held.size()), unsigned(frame_counter));
                } else if (!repeat) {
                    last.clear();
                    for (const auto& p : pieces) {
                        if (p.owner < 0 || p.owner >= 5 || p.kind > 2 || p.affine) continue;
                        HoldPiece h; h.p = p; h.wx = p.x + cam_x; h.wy = p.y + cam_y;
                        const int nt = (kW[p.shape][p.size] / 8) * (kH[p.shape][p.size] / 8);
                        if (!p.own_tiles && !p.from_rom) {
                            h.tiles.assign(std::size_t(nt) * 32, 0);
                            for (int t = 0; t < nt; ++t) {
                                const unsigned off = 0x10000 + ((p.tile + unsigned(t)) & 1023) * 32;
                                if (off + 32 <= 0x18000) std::memcpy(h.tiles.data() + std::size_t(t) * 32, m.vram + off, 32);
                            }
                        } else if (p.own_tiles) {
                            h.tiles.assign(p.own_tiles, p.own_tiles + std::size_t(nt) * 32);
                        }
                        for (int i = 0; i < 16; ++i)
                            h.pal[std::size_t(i)] = p.own_pal ? p.own_pal[i]
                                                              : std::uint16_t(m.pal[0x200 + p.palette * 32 + i * 2] |
                                                                              (m.pal[0x200 + p.palette * 32 + i * 2 + 1] << 8));
                        last.push_back(std::move(h));
                    }
                    last_members = members;
                    lmx = mx; lmy = my; lseen = seen;
                }
            }
            if (hold_state == 1) {
                if (!repeat) ++hold_age;
                // (the HUD's box is known one frame late: the game's message flag,
                // 0x0201AB40 bit 0, is up two frames before the box shows; on its
                // second frame the box is on screen. Released there, the copy's
                // hair no longer showed above the box for one frame.)
                static int msg_frames = 0;
                if (hold_age <= 1) msg_frames = 0;
                msg_frames = (m.u8(0x0201AB40) & 1) ? msg_frames + 1 : 0;   // (repeat passes count: frame 3010 ran twice)
                if (box_open || msg_frames >= 2 || hold_age > 240) {
                    hold_state = 2; held.clear();
                    std::fprintf(stderr, "[mother3:obj] room 700: dialogue box open: party hold released frame=%u\n",
                                 unsigned(frame_counter));
                } else {
                    std::vector<Piece> keep;
                    keep.reserve(pieces.size());
                    for (const auto& p : pieces) {
                        if (p.owner >= 0 && p.owner < 5 && p.kind <= 2) {
                            if (p.oam >= 0) suppress_oam_.set(std::size_t(p.oam));
                            continue;
                        }
                        keep.push_back(p);
                    }
                    pieces.swap(keep);
                    for (const auto& h : held) {
                        Piece q = h.p;
                        q.x = h.wx - cam_x; q.y = h.wy - cam_y;
                        q.oam = -1;
                        // (Lucas's head was in the native rows, drawn by the hardware:
                        // the copy is drawn there too, OBJ-ordered by the engine)
                        q.native = true; q.presented = true; q.fade_hold = true;
                        if (!h.tiles.empty()) { q.own_tiles = h.tiles.data(); q.from_rom = false; }
                        q.own_pal = h.pal.data();
                        pieces.push_back(q);
                    }
                }
            }
        }
    }
    // (round 39g; the user) Room 804: Porky's cage
    // (OBJ palette 7: the 64x64 body and the chain above it) rises at 0.5 px a
    // frame; the game removes it while its bottom is still 4 px inside the
    // native top, and the top margin showed ~32 px of it vanish. Its last frame
    // (pieces, tiles, colours, world y) is kept and goes on rising at that pace,
    // in the world (the camera moves on), until it is above the output's top.
    // MOTHER3_WS_CAGE_RISE=0: off.
    {
        static const bool cr_on = [] { const char* e = std::getenv("MOTHER3_WS_CAGE_RISE"); return !(e && *e == '0'); }();
        struct CagePiece { int x, wy16, shape, size; bool hf, vf; int prio; std::vector<std::uint8_t> tiles; std::array<std::uint16_t, 16> pal{}; };
        static std::vector<CagePiece> cage, cage_prev;
        static int cage_prev_wy16 = 0, cage_dy16 = 0, cage_rise = 0;   // rise: 0 off, 1 flying on
        static unsigned cage_room = 0xFFFF;
        const bool in804 = cr_on && m.u16(kCurRoom) == 804 && m.oam && m.vram && m.pal;
        if (cage_room != unsigned(m.u16(kCurRoom))) { cage.clear(); cage_prev.clear(); cage_rise = 0; cage_room = m.u16(kCurRoom); }
        if (in804 && !repeat) {
            std::vector<CagePiece> now;
            int min_wy16 = 1 << 30;
            for (int k = 0; k < 128; ++k) {
                const std::uint8_t* e = m.oam + k * 8;
                const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
                if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a2 >> 12) != 7 || (a0 >> 14) >= 3) continue;
                CagePiece c;
                c.shape = int(a0 >> 14); c.size = int(a1 >> 14);
                const int w = kW[c.shape][c.size], h = kH[c.shape][c.size];
                // the cage hangs from above: a piece at raw y >= 96 is above the top
                // (the body wraps; the chain stacked on it, raw 132, is wholly above)
                int y = int(a0 & 255); if (y >= 96) y -= 256;
                (void)h;
                int x = int(a1 & 511); if (x >= 256) x -= 512;
                c.x = x; c.wy16 = (y + cam_y) * 16; c.hf = (a1 & 0x1000) != 0; c.vf = (a1 & 0x2000) != 0; c.prio = int((a2 >> 10) & 3);
                const int nt = (w / 8) * (h / 8);
                c.tiles.assign(std::size_t(nt) * 32, 0);
                for (int t = 0; t < nt; ++t) {
                    const unsigned off = 0x10000 + (((a2 & 0x3FF) + unsigned(t)) & 1023) * 32;
                    if (off + 32 <= 0x18000) std::memcpy(c.tiles.data() + std::size_t(t) * 32, m.vram + off, 32);
                }
                for (int i = 0; i < 16; ++i) c.pal[std::size_t(i)] = std::uint16_t(m.pal[0x200 + 7 * 32 + i * 2] | (m.pal[0x200 + 7 * 32 + i * 2 + 1] << 8));
                min_wy16 = std::min(min_wy16, c.wy16);
                now.push_back(std::move(c));
            }
            static std::deque<int> hist;   // its top's world y over the last frames
            // (round 39h) its entries still in OAM while no piece binds them (the
            // owner gone a frame early, f299): its margin part drawn from them
            if (!now.empty()) {
                hist.push_back(min_wy16);
                while (hist.size() > 32) hist.pop_front();
                cage_dy16 = hist.size() >= 8 ? (hist.back() - hist.front()) : 0;   // < 0: rising
                cage_prev = now; cage_prev_wy16 = min_wy16; cage_rise = 0;
                bool bound_any = false;
                for (const auto& p : pieces)
                    if (p.oam >= 0 && p.palette == 7 && p.kind == 0) { bound_any = true; break; }
                if (!bound_any)
                    for (const auto& c : cage_prev) {   // (static storage: alive through the raster)
                        Piece q;
                        q.shape = c.shape; q.size = c.size; q.x = c.x; q.y = (c.wy16 >> 4) - cam_y;
                        q.hflip = c.hf; q.vflip = c.vf; q.priority = c.prio; q.palette = 7; q.order = 127;
                        q.kind = 0; q.owner = -1; q.oam = -1; q.from_rom = false;
                        q.own_tiles = c.tiles.data(); q.own_pal = c.pal.data();
                        pieces.push_back(q);
                    }
            } else if (!cage_prev.empty() && cage_rise == 0 && cage_dy16 < 0) {
                cage = cage_prev; cage_rise = 1;
                std::fprintf(stderr, "[mother3:obj] cage removed while still in the output: rises on frame=%u\n", unsigned(frame_counter));
            }
            if (!now.empty() || cage_rise == 0) { if (now.empty()) cage_prev.clear(); }
        }
        if (in804 && cage_rise == 1) {
            if (!repeat) for (auto& c : cage) c.wy16 -= 8;   // 0.5 px a frame
            bool any = false;
            for (const auto& c : cage) {
                const int h = kH[c.shape][c.size];
                const int y = (c.wy16 >> 4) - cam_y;
                if (y + h <= top_) continue;
                any = true;
                Piece q;
                q.shape = c.shape; q.size = c.size; q.x = c.x; q.y = y;
                q.hflip = c.hf; q.vflip = c.vf; q.priority = c.prio; q.palette = 7; q.order = 127;
                q.kind = 0; q.owner = -1; q.oam = -1; q.from_rom = false;
                q.own_tiles = c.tiles.data(); q.own_pal = c.pal.data();
                q.native = true; q.presented = true; q.fade_hold = true;
                pieces.push_back(q);
            }
            if (!any) { cage_rise = 2; cage.clear(); }
        }
    }
    // (round 44, room 386: the wind-up tank running off to the right trembled by
    // 1 px in the margin for ~20 frames) The game moves an actor only on frames
    // it starts unculled: one running along the picture's edge is culled and
    // not culled in turns and takes a double step every other frame. Against a
    // camera that moves every frame the margin showed it hopping 1 px back and
    // forth. While it is wholly outside the native picture its double step is
    // drawn as two single ones (half of it held back on the frame it is taken:
    // never ahead of its place, exact when it stops).
    // MOTHER3_WS_CULL_STEP=0: off.
    {
        static const bool cs_on = [] { const char* e = std::getenv("MOTHER3_WS_CULL_STEP"); return !(e && *e == '0'); }();
        for (int id = 0; cs_on && id < 25; ++id) {
            auto& c = cull_step_[std::size_t(id)];
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
            if (!repeat) {
                const int x = m.s16(o), y = m.s16(o + 2);
                const bool culled = (m.u8(o + 0xC8) & 0x80) != 0;
                const bool next = c.at + 1u == frame_counter && c.room == int(m.u16(kCurRoom));
                if (!next) c = CullStep{};
                // [0] this frame, [1] the one before, ...
                for (int k = 3; k > 0; --k) { c.x[k] = c.x[k - 1]; c.y[k] = c.y[k - 1]; c.culled[k] = c.culled[k - 1]; }
                c.x[0] = x; c.y[0] = y; c.culled[0] = culled;
                c.n = std::min(c.n + 1, 4);
                c.at = frame_counter; c.room = int(m.u16(kCurRoom));
                c.dx = c.dy = 0;
                const int sx = c.x[0] - c.x[1], sy = c.y[0] - c.y[1];
                if (c.n == 4 && (sx || sy) && std::abs(sx) <= 64 && std::abs(sy) <= 64 && c.culled[0] != c.culled[1] &&
                    c.culled[1] != c.culled[2] && c.culled[2] != c.culled[3] && c.x[1] == c.x[2] && c.y[1] == c.y[2] &&
                    c.x[2] - c.x[3] == sx && c.y[2] - c.y[3] == sy) {
                    c.dx = ((x - sx / 2) >> 4) - (x >> 4);
                    c.dy = ((y - sy / 2) >> 4) - (y >> 4);
                }
            }
            if (!c.dx && !c.dy) continue;
            bool outside = true;
            for (const auto& p : pieces)
                if (p.owner == id && p.kind <= 2 &&
                    (p.presented || p.native || (p.x < 240 && p.x + piece_w(p) > 0 && p.y < 160 && p.y + piece_h(p) > 0)))
                    outside = false;
            for (auto& p : pieces)
                if (outside && p.owner == id && p.kind <= 2) { p.x += c.dx; p.y += c.dy; }
        }
    }
    // (round 25, kFrontEdges) every margin piece of such a prop, the game's
    // own too (the train standing behind the station before it pulls out)
    // The outline is the station's BG2 picture: its world origin on screen is
    // taken from BG2's scroll as displayed (the camera reads a frame ahead
    // while it pans: the outline flickered on the pan's step frames).
    {
        int wox = cam_x, woy = cam_y;
        if (m.io) {
            auto near_wrap = [](int reg, int cam) {
                int d = ((reg - cam) % 512 + 512) % 512;
                if (d >= 256) d -= 512;
                return std::abs(d) <= 4 ? cam + d : cam;
            };
            wox = near_wrap(int(m.io16(0x18) & 0x1FF), cam_x);
            woy = near_wrap(int(m.io16(0x1A) & 0x1FF), cam_y);
        }
        for (auto& p : pieces) {
            if (p.kind > 1 || p.owner < 0 || p.owner >= 25) continue;
            if (const FrontEdge* fe = front_edge(m.u16(kCurRoom), m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88))) {
                p.front = fe; p.front_ox = -wox; p.front_oy = -woy;
            }
        }
    }
    // (round 39i; the user)
    // Room 804, f300: the game lays the platform piece that will fall (OBJ
    // palette 0, 64x64, tile 664, priority 2) over the floor; its top row is
    // the floor's own seam line on BG2 (priority 2), and the sprite wins the
    // tie, so a stretch of that line vanished at once. The piece is the floor's
    // front lip that hides the party falling into the hole (it must stay at its
    // layer and order), and it is flat floor colour: it is drawn 1 px lower, so
    // the seam line above it shows again (its bottom row lands on floor of the
    // same colour). MOTHER3_WS_FLOOR_PIECE_804=0: off.
    if (m.oam) {
        static const bool fp_on = [] { const char* e = std::getenv("MOTHER3_WS_FLOOR_PIECE_804"); return !(e && *e == '0'); }();
        static int fp_wy = 1 << 30;
        static unsigned fp_room = 0xFFFF;
        if (fp_room != unsigned(m.u16(kCurRoom))) { fp_room = m.u16(kCurRoom); fp_wy = 1 << 30; }
        for (int k = 0; fp_on && m.u16(kCurRoom) == 804 && k < 128; ++k) {
            const std::uint8_t* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a0 >> 14) != 0 || (a1 >> 14) != 3 ||
                (a2 & 0x3FF) != 664 || (a2 >> 12) != 0 || ((a2 >> 10) & 3) != 2)
                continue;
            int y = int(a0 & 255); if (y >= 160 && y + 64 > 256) y -= 256;
            const int wy = y + cam_y;
            if (fp_wy == (1 << 30)) fp_wy = wy;
            if (std::abs(wy - fp_wy) > 1) continue;   // (the camera's sub-pixel lag: 1 px)
            oam_shift_.set(std::size_t(k));
            oam_dx_[std::size_t(k)] = 0; oam_dy_[std::size_t(k)] = 1;
            oam_order_[std::size_t(k)] = -1;
            for (auto& p : pieces) if (p.oam == k) p.y += 1;
        }
    }
    // (round 39h; the user) Room 804, f299: the cage's owner is gone but OAM still holds its
    // entries for one more frame (no piece binds them), so the wrap-stack pass
    // above never saw the chain and the hardware drew it mid-screen. The same
    // stack test on the raw OAM: an entry stacked right on top of a wrapping
    // entry of its palette (raw y + h = that entry's raw y, modulo 256) is above
    // the screen: left out. MOTHER3_WS_WRAP_STACK=0: off.
    if (m.oam) {
        static const bool stack_raw = [] { const char* e = std::getenv("MOTHER3_WS_WRAP_STACK"); return !(e && *e == '0'); }();
        struct E { int x, y, w, h, pal; bool wraps; };
        std::array<E, 128> ent{};
        std::array<char, 128> ok{}, up{};
        for (int k = 0; stack_raw && k < 128; ++k) {
            const std::uint8_t* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a0 >> 14) >= 3) continue;
            E& q = ent[std::size_t(k)];
            q.w = kW[a0 >> 14][a1 >> 14]; q.h = kH[a0 >> 14][a1 >> 14];
            q.x = int(a1 & 511); if (q.x >= 256) q.x -= 512;
            q.y = int(a0 & 255); q.pal = int(a2 >> 12);
            q.wraps = q.y >= 160 && q.y + q.h > 256;
            ok[std::size_t(k)] = 1;
            up[std::size_t(k)] = q.wraps ? 1 : 0;
        }
        for (int pass = 0; stack_raw && pass < 4; ++pass) {
            bool more = false;
            for (int i = 0; i < 128; ++i) {
                if (!ok[std::size_t(i)] || up[std::size_t(i)]) continue;
                const E& a = ent[std::size_t(i)];
                if (a.y < 96 || a.y + a.h > 256) continue;
                for (int j = 0; j < 128; ++j) {
                    if (!ok[std::size_t(j)] || !up[std::size_t(j)] || j == i) continue;
                    const E& b = ent[std::size_t(j)];
                    if ((a.y + a.h) % 256 != b.y || a.pal != b.pal || a.x + a.w <= b.x || b.x + b.w <= a.x) continue;
                    up[std::size_t(i)] = 2; more = true;
                    suppress_oam_.set(std::size_t(i));
                    break;
                }
            }
            if (!more) break;
        }
    }
    seal_suppressed(m.oam);   // (round 39h) the entries left out, by their attributes too
    if (std::getenv("M3DBG_CAGE") && m.oam) {
        for (int k = 0; k < 128; ++k) {
            const std::uint8_t* e = m.oam + k * 8;
            const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
            if ((a0 & 0x300) == 0x200 || (a2 >> 12) != 7) continue;
            int py = -9999;
            for (const auto& p : pieces) if (p.oam == k) py = p.y;
            std::fprintf(stderr, "[dbg] cage oam%d raw y %u x %u sup %d piece y %d frame=%u\n", k, a0 & 255, a1 & 511,
                         suppress_oam_.test(std::size_t(k)) ? 1 : 0, py, unsigned(frame_counter));
        }
    }
    struct OBox { int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20); };
    std::array<OBox, 25> obox{};
    for (const auto& p : pieces) {
        const int w = piece_w(p), h = piece_h(p);
        if (p.x >= left_ + width_ || p.x + w <= left_ || p.y >= top_ + height_ || p.y + h <= top_) continue;
        // Native pixels are never drawn, except on rows BG0 covers above the
        // piece, for a continuity copy or an actor with no hardware entry on
        // screen (no_hw): the engine uses those only for the world under HUD
        // pixels that the HUD layout erases (g_ws_obj_margin_under_hud).
        static const bool fill_on = std::getenv("MOTHER3_WS_BANDFILL") == nullptr || *std::getenv("MOTHER3_WS_BANDFILL") != '0';
        const bool fill = p.presented || (fill_on && p.kind <= 2 && p.oam < 0 && p.owner >= 0 && p.owner < 25 &&
                                          no_hw[std::size_t(p.owner)] && !hidden_on_cam[std::size_t(p.owner)]);
        auto under_hud = [&](int y) { return fill && cover.rows.test(std::size_t(y)) && p.priority > cover.prio; };
        static const bool castle_sink = [] { const char* e = std::getenv("MOTHER3_WS_CASTLE_SINK"); return !(e && *e == '0'); }();
        if (p.x >= 0 && p.x + w <= 240 && p.y >= 0 && p.y + h <= 160 && !fill && !(p.fade_hold && p.native)) continue; // fully native
        int written = 0;
        // (round 28, slot 6) the airship's ladder (room 429, sprite 0x1DC) is
        // lifted with the hull above the native picture while the ship comes
        // out of the output's top edge (FieldView::ship_entry_offset): margin
        // rows y < 0 show the piece's row y + lift (native rows are the game's).
        const int lift = p.kind <= 1 && p.owner >= 0 && p.owner < 25 && field.ship_entry_offset() > 0 &&
                                 m.u16(kCurRoom) == 429 &&
                                 m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) == 0x1DC
                             ? field.ship_entry_offset() : 0;
        for (int yy = p.y - lift; yy < p.y + h; ++yy) {
            const int py = yy - p.y + (yy < 0 || p.lift_whole ? lift : 0);
            if (py < 0 || py >= h) continue;
            const int y = yy;
            if (y < top_ || y >= top_ + height_) continue;
            // (round 40; the user) Room 445: Osohe Castle
            // (sprite 0x21A) sinks below the native picture, natively under the
            // cutscene's bottom bar; the margin drew it there, on the bar. Not
            // below the native picture. MOTHER3_WS_CASTLE_SINK=0: as before.
            if (y >= 160 && castle_sink && p.kind <= 1 && p.owner >= 0 && p.owner < 25 && m.u16(kCurRoom) == 445 &&
                m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) == 0x21A)
                continue;
            const int ty = p.vflip ? h - 1 - py : py;
            const int first_x = p.first_x(y);
            for (int px = 0; px < w; ++px) {
                const int x = p.x + px;
                if (x < left_ || x >= left_ + width_ || x < first_x) continue;
                // (kNativeWalkIn pieces: also native pixels, flagged with
                // order bit 7 so the engine composes them like a hardware OBJ)
                // (round 25, slot 8) a native piece keeps order bit 7 on cover
                // rows too: the engine composes it like a hardware OBJ (BG0 above
                // it hides it) and makes it the world under a HUD-captured row.
                // Unflagged, it was dropped on rows whose bar had already lifted
                // in the rendered frame but not in the hook's cover reading (the
                // bald man's head, f326). MOTHER3_WS_NATIVE_COVER=0: old.
                static const bool native_cover = [] { const char* e = std::getenv("MOTHER3_WS_NATIVE_COVER"); return !(e && *e == '0'); }();
                const bool in_nat = x >= 0 && x < 240 && y >= 0 && y < 160 &&
                                    (!under_hud(y) || (native_cover && p.native && native_ok));
                if (in_nat && !(p.native && native_ok)) continue;   // native: see above
                unsigned index;
                if (p.affine) {
                    index = piece_index(m, p, px, py);
                } else {
                    const int tx = p.hflip ? w - 1 - px : px;
                    const unsigned t = unsigned((ty / 8) * (w / 8) + tx / 8);
                    unsigned byte;
                    if (p.own_tiles) {
                        byte = p.own_tiles[t * 32 + (ty & 7) * 4 + (tx & 7) / 2];
                    } else if (p.from_rom) {
                        const auto* b = m.bytes(p.rom + t * 32 + (ty & 7) * 4 + (tx & 7) / 2, 1);
                        if (!b) continue;
                        byte = *b;
                    } else {
                        const unsigned off = 0x10000 + ((p.tile + t) & 1023) * 32 + (ty & 7) * 4 + (tx & 7) / 2;
                        if (off >= 0x18000) continue;
                        byte = m.vram[off];
                    }
                    index = (byte >> ((tx & 1) * 4)) & 15;
                }
                if (!index) continue;
                auto& dest = pixels_[std::size_t(y - top_) * width_ + (x - left_)];
                int pprio = p.priority;
                if (p.front && x - p.front_ox >= front_split(*p.front, y - p.front_oy)) pprio = p.front_prio;
                const int porder = in_nat && p.native_order >= 0 ? p.native_order : p.order;
                if (!(dest.color & 0x8000) && dest.priority * 256 + (dest.order & 127) <= pprio * 256 + (porder & 127)) continue;
                unsigned color = p.own_pal ? p.own_pal[index] & 0x7FFFu
                                           : (obj_pal[p.palette * 32 + index * 2] | (obj_pal[p.palette * 32 + index * 2 + 1] << 8)) & 0x7FFF;
                if (fade) color = adjust_fade(color, fade_effect, evy);
                if (dest.color & 0x8000) ++stats_.pixels;
                dest = {static_cast<std::uint16_t>(color), static_cast<std::uint8_t>(pprio),
                        static_cast<std::uint8_t>((porder & 127) | (in_nat ? 0x80 : 0))};
                ++written;
                if (p.kind <= 1 && p.owner >= 0 && p.owner < 25) {
                    auto& b = obox[std::size_t(p.owner)];
                    b.x0 = std::min(b.x0, x); b.x1 = std::max(b.x1, x + 1);
                    b.y0 = std::min(b.y0, y); b.y1 = std::max(b.y1, y + 1);
                }
            }
        }
        if (written && p.owner >= 0 && p.owner < 32) drawn_mask[p.kind & 3] |= 1u << p.owner;
    }
    // (round 44) kept for an OAM that arrives after this pass (late_pieces);
    // a frame with an opened door or masked rooms keeps what was drawn.
    // MOTHER3_WS_LATE_PIECES=0: off.
    {
        static const bool late_on = [] { const char* e = std::getenv("MOTHER3_WS_LATE_PIECES"); return !(e && *e == '0'); }();
        static const bool fill_on = std::getenv("MOTHER3_WS_BANDFILL") == nullptr || *std::getenv("MOTHER3_WS_BANDFILL") != '0';
        static const bool castle_sink = [] { const char* e = std::getenv("MOTHER3_WS_CASTLE_SINK"); return !(e && *e == '0'); }();
        static const bool native_cover = [] { const char* e = std::getenv("MOTHER3_WS_NATIVE_COVER"); return !(e && *e == '0'); }();
        auto& L = g_late;
        if (late_on && !door_open_.on && !field.any_sub_room_masked()) {
            L.view = this; L.m = m; L.pending = false; L.usable = true;
            L.cover = cover.rows; L.cover_prio = cover.prio;
            L.native_ok = native_ok; L.native_cover = native_cover;
            L.bg = main.active && !shake_x && !shake_y ? field.main_layer_bg() : -1;
            if (L.bg >= 0) {
                L.hofs = int(m.io16(0x10u + 4u * unsigned(L.bg)) & 0x1FFu);
                L.vofs = int(m.io16(0x12u + 4u * unsigned(L.bg)) & 0x1FFu);
            }
            if (L.items.size() < pieces.size()) L.items.resize(pieces.size());
            L.count = pieces.size();
            for (std::size_t i = 0; i < pieces.size(); ++i) {
                auto& it = L.items[i];
                const Piece& p = pieces[i];
                it.p = p;
                it.gone = false;
                const bool owned = p.owner >= 0 && p.owner < 25;
                const unsigned spr = owned ? m.u16(kObjects + kObjectStride * std::uint32_t(p.owner) + 0x88) : 0u;
                it.fill = p.presented || (fill_on && p.kind <= 2 && p.oam < 0 && owned && no_hw[std::size_t(p.owner)] &&
                                          !hidden_on_cam[std::size_t(p.owner)]);
                it.sink = castle_sink && p.kind <= 1 && owned && m.u16(kCurRoom) == 445 && spr == 0x21A;
                it.lift = p.kind <= 1 && owned && field.ship_entry_offset() > 0 && m.u16(kCurRoom) == 429 && spr == 0x1DC
                              ? field.ship_entry_offset() : 0;
                if (p.own_tiles)
                    it.tiles.assign(p.own_tiles, p.own_tiles + std::size_t(kW[p.shape][p.size]) * kH[p.shape][p.size] / 2);
                if (p.own_pal) std::copy(p.own_pal, p.own_pal + 16, it.pal.begin());
            }
        }
    }
    // (round 21, slot 2) The door a door exit opens, dark: the empty pixels of
    // its rect, under the copy (drawn above) at the copy's priority. In the
    // native picture too (order bit 7, like the copy) when the player walks
    // the camera onto it; with MOTHER3_WS_DOOR_NATIVE=0 it is all or nothing
    // in the margins (it closes once the native picture reaches it). Ends
    // close_tail frames after the copy went in, at once if the exit ended any
    // other way, on a room change, and after 240 frames.
    if (door_open_.on && !repeat) {
        if (door_open_.room != int(room) || ++door_open_.age > 240) door_open_.on = false;
        else if (door_open_.tail > 0) { if (--door_open_.tail == 0) door_open_.on = false; }
        else if (door_open_.tail < 0 && !door_open_.running) door_open_.on = false;
        if (!door_open_.on)
            std::fprintf(stderr, "[mother3:obj] door closes frame=%u\n", unsigned(frame_counter));
    }
    if (door_open_.on && door_open_.room == int(room)) {
        // On the room map's own origin (the door is BG tiles): the sprite
        // camera trails the BG one by a pixel on some frames while the camera
        // pans, and the left column of the dark door blinked (the user saw it
        // in the GIF walking east).
        const bool bg_anchor = main.active;
        const int ox = bg_anchor ? main.base_x : cam_x - shake_x, oy = bg_anchor ? main.base_y : cam_y - shake_y;
        const int nx0 = door_open_.x0 - ox, ny0 = door_open_.y0 - oy;
        const int nx1 = door_open_.x1 - ox, ny1 = door_open_.y1 - oy;
        static const bool door_native = [] { const char* e = std::getenv("MOTHER3_WS_DOOR_NATIVE"); return !(e && *e == '0'); }();
        if (!(door_native && native_ok) && box_native(nx0, ny0, nx1 + 1, ny1 + 1)) {
            door_open_.on = false;
            std::fprintf(stderr, "[mother3:obj] door closes (native picture) frame=%u\n", unsigned(frame_counter));
        } else {
            int prio = 2;
            bool have = false;
            for (const auto& p : pieces)
                if (p.owner == door_open_.id && p.kind <= 1) { prio = have ? std::min(prio, p.priority) : p.priority; have = true; }
            const unsigned dark = fade ? adjust_fade(0x1084u, fade_effect, evy) : 0x1084u;
            for (int y = std::max(ny0, top_); y <= std::min(ny1, top_ + height_ - 1); ++y)
                for (int x = std::max(nx0, left_); x <= std::min(nx1, left_ + width_ - 1); ++x) {
                    auto& d = pixels_[std::size_t(y - top_) * width_ + (x - left_)];
                    const bool nat = x >= 0 && x < 240 && y >= 0 && y < 160;
                    if (d.color & 0x8000) {
                        d = {static_cast<std::uint16_t>(dark), static_cast<std::uint8_t>(prio),
                             static_cast<std::uint8_t>(nat ? 127 | 0x80 : 127)};
                        ++stats_.pixels;
                    }
                }
        }
    }
    auto bits = [](std::uint32_t v) { int n = 0; for (; v; v &= v - 1) ++n; return n; };
    stats_.culled_drawn = bits(drawn_mask[1]);
    stats_.shadows_drawn = bits(drawn_mask[2]);
    stats_.boxes_drawn = bits(drawn_mask[3]);
    // Audit (MOTHER3_WS_ACTOR_AUDIT=1, sweeps only): an actor drawn in the
    // margins that is gone the next frame while it stood well inside the
    // output (a vanish in mid-margin), and one drawn in the margins well
    // inside the output that was not drawn the frame before (a pop-in).
    static const bool audit = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e && *e == '1'; }();
    if (audit) {
        struct Seen { bool drawn = false, listed = false, culled = false; int sx = 0, sy = 0; std::uint32_t frame = 0; unsigned bc = 0; };
        static std::array<Seen, 32> prev{};
        static std::uint32_t prev_frame = 0;
        static unsigned prev_room = 0xFFFF;
        const unsigned room_now = m.u16(0x0200C3AC);
        const bool same_room = room_now == prev_room;
        prev_room = room_now;
        const bool script = m.u8(kGame) == 1;
        std::array<Seen, 32> now{};
        for (int i = 0; i < actor_count; ++i) {
            const auto& a = actors[std::size_t(i)];
            if (a.id < 0 || a.id >= 32) continue;
            auto& s = now[std::size_t(a.id)];
            s.sx = a.sx; s.sy = a.sy; s.bc = m.u8(a.o + 0xBC);
            s.listed = true;
            s.culled = a.culled;
            s.drawn = ((drawn_mask[1] >> a.id) & 1u) != 0;
        }
        // Inside the output by more than `in` px on every side, outside the native rect.
        auto deep_margin = [&](int sx, int sy, int in) {
            const bool out_ok = sx >= left_ + in && sx < left_ + width_ - in && sy >= top_ + in && sy < top_ + height_ - in;
            const bool native = sx >= -8 && sx < 248 && sy >= -8 && sy < 176;
            return out_ok && !native;
        };
        if (frame_counter == prev_frame + 1 && same_room && !fade) {
            for (int id = 0; id < 32; ++id) {
                const auto& p = prev[std::size_t(id)];
                const auto& n = now[std::size_t(id)];
                // Still listed and natively visible now (walked into the native
                // picture): not a vanish.
                if (p.drawn && !n.drawn && deep_margin(p.sx, p.sy, 24) && !(n.listed && !n.culled))
                    std::fprintf(stderr, "[mother3:audit] vanish obj%d at %d,%d bc=%02x->%02x script=%d room=%u frame=%u\n",
                                 id, p.sx, p.sy, p.bc, n.bc, script ? 1 : 0, unsigned(m.u16(0x0200C3AC)),
                                 unsigned(frame_counter));
                // Not natively visible the frame before (coming out of the
                // native picture is not a pop-in).
                if (!p.drawn && n.drawn && deep_margin(n.sx, n.sy, 24) && !(p.listed && !p.culled))
                    std::fprintf(stderr, "[mother3:audit] popin obj%d at %d,%d bc=%02x->%02x script=%d room=%u frame=%u\n",
                                 id, n.sx, n.sy, p.bc, n.bc, script ? 1 : 0, unsigned(m.u16(0x0200C3AC)),
                                 unsigned(frame_counter));
            }
        }
        prev = now;
        prev_frame = frame_counter;
    }
    // Presentation audit (MOTHER3_WS_ACTOR_AUDIT=2, sweeps only; round 16):
    // what the OUTPUT shows of each actor: natively seen (its real pieces) or
    // drawn in the margins (its own pieces or a continuity copy). Flags an
    // actor that appears or disappears inside the output, away from its edges,
    // while natively unseen (a pop-in / vanish in the margins), and one that
    // moves more than 12 px in a guest frame while natively unseen on both
    // frames (a teleport in the margins). The round-10..14 audit above only
    // looked at a 40-px strip of each side margin and missed most of these.
    static const int audit_level = [] {
        const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT");
        return e ? std::atoi(e) : 0;
    }();
    if (audit_level >= 2) {
        struct P { bool pres = false, seen = false, mixed = false; int x0 = 0, y0 = 0, x1 = 0, y1 = 0; unsigned sprite = 0, bc = 0; int rx = 0, ry = 0; };
        static std::array<P, 25> prev2{};
        static std::uint32_t prev2_frame = 0;
        static unsigned prev2_room = 0xFFFF;
        static int prev2_cx = 0, prev2_cy = 0;
        std::array<P, 25> now2{};
        // Rows behind the letterbox / dialogue bars at the output edges (as the guard).
        int ctop = 0, cbot = 0;
        while (ctop < 160 && cover.rows.test(std::size_t(ctop))) ++ctop;
        while (cbot < 160 && cover.rows.test(std::size_t(159 - cbot))) ++cbot;
        if (!ctop || !cbot || ctop + cbot >= 160 || ctop > 40) ctop = 0;
        for (int id = 0; id < 25; ++id) {
            auto& n = now2[std::size_t(id)];
            const auto& ob = obox[std::size_t(id)];
            const auto& b = body[std::size_t(id)];
            n.seen = b.seen;
            int x0 = ob.x0, y0 = std::max(ob.y0, top_ + ctop), x1 = ob.x1, y1 = std::min(ob.y1, top_ + height_ - ctop);
            // Its native part: natively seen, or under the letterbox's box
            // rows, which the HUD layout shows as world (hardware pixels).
            // (A presented actor's hardware entries are left out: only its copy shows.)
            // (Only an actor the guest draws: a hidden one listed for a copy has no hardware entries.)
            const bool guest_drawn = (m.u8(kObjects + kObjectStride * std::uint32_t(id) + 0xBC) & 3) == 3;
            if (b.any && (b.seen || ctop) && guest_drawn && !show[std::size_t(id)].active && b.x1 > 0 && b.x0 < 240 &&
                b.y1 > 0 && b.y0 < 160) {
                const int ny0 = std::max({b.y0, 0, top_ + ctop}), ny1 = std::min({b.y1, 160, top_ + height_ - ctop});
                if (ny0 < ny1) {
                    x0 = std::min(x0, std::max(b.x0, 0)); y0 = std::min(y0, ny0);
                    x1 = std::max(x1, std::min(b.x1, 240)); y1 = std::max(y1, ny1);
                }
            }
            n.pres = x0 < x1 && y0 < y1;
            n.x0 = x0 + cam_x; n.y0 = y0 + cam_y; n.x1 = x1 + cam_x; n.y1 = y1 + cam_y;   // world px
            const std::uint32_t o = kObjects + kObjectStride * std::uint32_t(id);
            n.sprite = m.u16(o + 0x88);
            n.bc = m.u8(o + 0xBC);
            n.rx = m.s16(o); n.ry = m.s16(o + 2);
            // A stay copy of the slot's former actor drawn beside the actor the
            // game gave the slot to (room 79's sign): one box of two actors.
            n.mixed = stays_[std::size_t(id)].on && stays_[std::size_t(id)].sprite != n.sprite;
        }
        const unsigned room_now = m.u16(kCurRoom);
        // (A room's first 8 frames fade in while its script places the actors: not measured.)
        static int room_frames = 0;
        room_frames = room_now == prev2_room && frame_counter == prev2_frame + 1 ? room_frames + 1 : 0;
        const bool steady = frame_counter == prev2_frame + 1 && room_now == prev2_room && !fade && room_frames >= 8 &&
                            m.u8(kGame) != 6 && m.u8(kGame) != 7 &&
                            std::abs(cam_x - prev2_cx) <= 8 && std::abs(cam_y - prev2_cy) <= 8;
        // Inside the visible output (minus the letterbox bars) by 4 px on
        // every side (cam: the frame's sprite camera).
        auto inside = [&](const P& q, int cx, int cy) {
            return q.x0 - cx >= left_ + 4 && q.x1 - cx <= left_ + width_ - 4 && q.y0 - cy >= top_ + ctop + 4 &&
                   q.y1 - cy <= top_ + height_ - ctop - 4;
        };
        if (steady) {
            const int script = m.u8(kGame) == 1 ? 1 : 0;
            for (int id = 0; id < 25; ++id) {
                const auto& p = prev2[std::size_t(id)];
                const auto& n = now2[std::size_t(id)];
                const char* ev = nullptr;
                const P* q = &n;
                // Shown in RAM on the same spot on both frames: the guest's own
                // blink or an animation frame without pixels, not a pop.
                if ((p.bc & 3) == 3 && (n.bc & 3) == 3 && p.rx == n.rx && p.ry == n.ry && p.pres != n.pres) continue;
                if (p.mixed || n.mixed) continue;
                if (n.pres && !p.pres && !n.seen && inside(n, cam_x, cam_y)) ev = "popin";
                else if (p.pres && !n.pres && !p.seen && !n.seen && inside(p, prev2_cx, prev2_cy)) { ev = "vanish"; q = &p; }
                else if (p.pres && n.pres && !p.seen && !n.seen &&
                         (std::abs((n.x0 + n.x1) - (p.x0 + p.x1)) > 24 || std::abs((n.y0 + n.y1) - (p.y0 + p.y1)) > 24))
                    ev = "jump";
                if (!ev) continue;
                std::fprintf(stderr,
                             "[mother3:audit2] %s obj%d spr %03x box %d,%d-%d,%d prev %d,%d-%d,%d bc %02x->%02x "
                             "cam %d,%d script=%d room=%u frame=%u\n",
                             ev, id, q->sprite, n.x0, n.y0, n.x1, n.y1, p.x0, p.y0, p.x1, p.y1, p.bc, n.bc, cam_x,
                             cam_y, script, room_now, unsigned(frame_counter));
            }
        }
        prev2 = now2;
        prev2_frame = frame_counter;
        prev2_room = room_now;
        prev2_cx = cam_x; prev2_cy = cam_y;
    }
    ready_ = true;
    return true;
}

void ObjectView::clear_sub_rooms(const FieldView& field) {
    if (!ready_ || pixels_.empty() || !field.any_sub_room_masked()) return;
    for (int r = 0; r < height_; ++r) {
        for (int j = 0; j < width_; ++j) {
            auto& p = pixels_[std::size_t(r) * width_ + j];
            if (p.color & 0x8000) continue;   // nothing drawn here
            if (field.sub_room_masked(left_ + j, top_ + r)) p = gba::WsMarginObjPixel{};
        }
    }
}

void ObjectView::late_pieces(const std::array<std::int16_t, 128>& from, const std::uint8_t* was, const std::uint8_t* now) {
    auto& L = g_late;
    if (!ready_ || L.view != this || !L.usable || !was || !now) return;
    auto near0 = [](int d, int mod) { d = ((d % mod) + mod) % mod; return d >= mod / 2 ? d - mod : d; };
    // the camera's step the same commit brought
    int cx = 0, cy = 0;
    if (L.bg >= 0) {
        const int h = int(L.m.io16(0x10u + 4u * unsigned(L.bg)) & 0x1FFu), v = int(L.m.io16(0x12u + 4u * unsigned(L.bg)) & 0x1FFu);
        cx = -near0(h - L.hofs, 512); cy = -near0(v - L.vofs, 512);
        L.hofs = h; L.vofs = v;
        if (std::abs(cx) > 16 || std::abs(cy) > 16) { L.usable = false; return; }   // a cut: nothing to carry over
    }
    std::array<std::int16_t, 128> to;
    to.fill(-1);
    for (std::size_t i = 0; i < 128; ++i) if (from[i] >= 0) to[std::size_t(from[i])] = std::int16_t(i);
    struct Attr { unsigned a0, a1, a2; };
    auto attr = [](const std::uint8_t* oam, int k) {
        const auto* e = oam + k * 8;
        return Attr{unsigned(e[0] | (e[1] << 8)), unsigned(e[2] | (e[3] << 8)), unsigned(e[4] | (e[5] << 8))};
    };
    std::array<bool, 25> have{};
    std::array<int, 25> ox{}, oy{};
    std::vector<char> done(L.count, 0);
    bool changed = false;
    for (std::size_t i = 0; i < L.count; ++i) {
        Piece& p = L.items[i].p;
        if (p.oam < 0 || p.oam >= 128) continue;
        const Attr o = attr(was, p.oam);
        const int k = to[std::size_t(p.oam)];
        // (a copy presented elsewhere only names the entry it replaces)
        const bool follows = near0(p.x - int(o.a1 & 511), 512) == 0 && near0(p.y - int(o.a0 & 255), 256) == 0;
        if (!follows || p.presented || p.native) { if (k >= 0) p.oam = k; continue; }
        if (k < 0) continue;
        const Attr n = attr(now, k);
        const int dx = near0(int(n.a1 & 511) - int(o.a1 & 511), 512), dy = near0(int(n.a0 & 255) - int(o.a0 & 255), 256);
        const bool same_tile = (n.a2 & 0x3FF) == (o.a2 & 0x3FF);
        if (dx || dy || o.a2 != n.a2 || ((o.a0 ^ n.a0) & 0xFF00) || ((o.a1 ^ n.a1) & 0xFE00)) changed = true;
        p.x += dx; p.y += dy; p.oam = k;
        p.shape = int(n.a0 >> 14) < 3 ? int(n.a0 >> 14) : p.shape; p.size = int(n.a1 >> 14);
        if (p.priority == int((o.a2 >> 10) & 3)) p.priority = int((n.a2 >> 10) & 3);
        if (p.palette == int(o.a2 >> 12)) p.palette = int(n.a2 >> 12);
        p.tile = n.a2 & 0x3FF;
        p.from_rom = false; p.own_tiles = nullptr;   // the tiles the native rows show
        p.affine = (n.a0 & 0x100) != 0;
        if (p.affine) {
            const auto* g = now + ((n.a1 >> 9) & 31) * 32;
            auto s16 = [&](int off) { return int(static_cast<std::int16_t>(g[off] | (g[off + 1] << 8))); };
            p.dbl = (n.a0 & 0x200) != 0; p.hflip = p.vflip = false;
            p.pa = s16(0x06); p.pb = s16(0x0E); p.pc = s16(0x16); p.pd = s16(0x1E);
        } else {
            p.dbl = false; p.hflip = (n.a1 & 0x1000) != 0; p.vflip = (n.a1 & 0x2000) != 0;
        }
        done[i] = 1;
        if (same_tile && p.kind == 0 && p.owner >= 0 && p.owner < 25 && !have[std::size_t(p.owner)] && std::abs(dx) <= 16 && std::abs(dy) <= 16) {
            have[std::size_t(p.owner)] = true; ox[std::size_t(p.owner)] = dx; oy[std::size_t(p.owner)] = dy;
        }
    }
    for (std::size_t i = 0; i < L.count; ++i) {
        if (done[i]) continue;
        Piece& p = L.items[i].p;
        const bool with_actor = !p.presented && !p.native && p.kind <= 2 && p.owner >= 0 && p.owner < 25 && have[std::size_t(p.owner)];
        const int dx = with_actor ? ox[std::size_t(p.owner)] : cx, dy = with_actor ? oy[std::size_t(p.owner)] : cy;
        if (dx || dy) changed = true;
        p.x += dx; p.y += dy;
        if (p.front) { p.front_ox += cx; p.front_oy += cy; }
        if (p.clip_x0 > -(1 << 19)) p.clip_x0 += cx;
        if (p.edge) { p.edge_ox += cx; p.edge_oy += cy; }
    }
    // A pose of another number of pieces (a hen turning: one 16x16 piece, then
    // its comb and its body; the body was missing for that frame). An actor's
    // pieces take its tiles one after the other: a new entry whose tiles follow
    // on from a matched piece's (or lead up to them), touching it, with its
    // palette and priority, is the rest of that actor; an old piece without an
    // entry whose tiles a matched piece of the same actor now covers is gone.
    auto tiles_of = [](const Piece& p) { return unsigned(kW[p.shape][p.size] * kH[p.shape][p.size] / 64); };
    auto box_touch = [](const Piece& a, const Piece& b) {
        return a.x <= b.x + piece_w(b) && b.x <= a.x + piece_w(a) && a.y <= b.y + piece_h(b) && b.y <= a.y + piece_h(a);
    };
    for (std::size_t i = 0; i < L.count; ++i) {
        const Piece& p = L.items[i].p;
        if (done[i] || p.oam < 0 || p.oam >= 128 || p.presented || p.native || p.from_rom || p.own_tiles || p.owner < 0) continue;
        if (to[std::size_t(p.oam)] >= 0) continue;
        for (std::size_t j = 0; j < L.count; ++j) {
            const Piece& q = L.items[j].p;
            if (!done[j] || q.owner != p.owner || q.kind != p.kind) continue;
            if (p.tile < q.tile + tiles_of(q) && q.tile < p.tile + tiles_of(p)) { L.items[i].gone = changed = true; break; }
        }
    }
    std::array<bool, 128> taken{};
    for (std::size_t i = 0; i < L.count; ++i) if (done[i]) taken[std::size_t(L.items[i].p.oam)] = true;
    for (bool again = true; again;) {
        again = false;
        for (int k = 0; k < 128; ++k) {
            if (taken[std::size_t(k)] || from[std::size_t(k)] >= 0) continue;
            const Attr n = attr(now, k);
            if ((n.a0 & 0x300) == 0x200 || (n.a0 & 0x100) || (n.a0 >> 14) >= 3) continue;
            for (std::size_t j = 0; j < L.count; ++j) {
                const Piece& q = L.items[j].p;
                if (!done[j] || q.kind != 0 || q.owner < 0 || q.affine || std::abs(q.oam - k) != 1) continue;
                const Attr w = attr(now, q.oam);
                if ((w.a2 >> 10) != (n.a2 >> 10)) continue;
                LateItem add = L.items[j];
                Piece& r = add.p;
                r.shape = int(n.a0 >> 14); r.size = int(n.a1 >> 14);
                r.tile = n.a2 & 0x3FF; r.oam = k;
                r.hflip = (n.a1 & 0x1000) != 0; r.vflip = (n.a1 & 0x2000) != 0;
                r.x = q.x + near0(int(n.a1 & 511) - int(w.a1 & 511), 512);
                r.y = q.y + near0(int(n.a0 & 255) - int(w.a0 & 255), 256);
                if (r.tile != q.tile + tiles_of(q) && q.tile != r.tile + tiles_of(r)) continue;
                if (!box_touch(r, q)) continue;
                if (L.items.size() <= L.count) L.items.resize(L.count + 1);
                L.items[L.count++] = std::move(add);
                done.push_back(1);
                taken[std::size_t(k)] = again = changed = true;
                break;
            }
        }
    }
    if (changed) L.pending = true;
}

// One margin row of a frame whose OAM arrived late, as prepare() draws it.
void ObjectView::late_row(int y) const {
    const auto& L = g_late;
    const ViewMemory& m = L.m;
    auto* line = pixels_.data() + std::size_t(y - top_) * width_;
    std::fill(line, line + width_, gba::WsMarginObjPixel{});
    const unsigned bldcnt = m.io16(0x50), effect = (bldcnt >> 6) & 3, evy = std::min(16u, m.io16(0x54) & 31u);
    const bool fade = (effect == 2 || effect == 3) && (bldcnt & 0x10) && evy;
    const auto* obj_pal = m.pal + 0x200;
    for (std::size_t i = 0; i < L.count; ++i) {
        const LateItem& it = L.items[i];
        if (it.gone) continue;
        const Piece& p = it.p;
        const int w = piece_w(p), h = piece_h(p);
        const int py = y - p.y + (y < 0 || p.lift_whole ? it.lift : 0);
        if (py < 0 || py >= h || p.x >= left_ + width_ || p.x + w <= left_ || (it.sink && y >= 160)) continue;
        const bool under_hud = y >= 0 && y < 160 && it.fill && L.cover.test(std::size_t(y)) && p.priority > L.cover_prio;
        const int ty = p.vflip ? h - 1 - py : py;
        const int first_x = p.first_x(y);
        for (int px = 0; px < w; ++px) {
            const int x = p.x + px;
            if (x < left_ || x >= left_ + width_ || x < first_x) continue;
            const bool in_nat = x >= 0 && x < 240 && y >= 0 && y < 160 && (!under_hud || (L.native_cover && p.native && L.native_ok));
            if (in_nat && !(p.native && L.native_ok)) continue;
            unsigned index;
            if (p.own_tiles && !p.affine) {
                const int tx = p.hflip ? w - 1 - px : px;
                const std::size_t at = std::size_t((ty / 8) * (w / 8) + tx / 8) * 32 + std::size_t((ty & 7) * 4 + (tx & 7) / 2);
                if (at >= it.tiles.size()) continue;
                index = (it.tiles[at] >> ((tx & 1) * 4)) & 15;
            } else {
                index = piece_index(m, p, px, py);
            }
            if (!index) continue;
            auto& dest = line[x - left_];
            int pprio = p.priority;
            if (p.front && x - p.front_ox >= front_split(*p.front, y - p.front_oy)) pprio = p.front_prio;
            const int porder = in_nat && p.native_order >= 0 ? p.native_order : p.order;
            if (!(dest.color & 0x8000) && dest.priority * 256 + (dest.order & 127) <= pprio * 256 + (porder & 127)) continue;
            unsigned color = p.own_pal ? it.pal[index] & 0x7FFFu
                                       : (obj_pal[p.palette * 32 + index * 2] | (obj_pal[p.palette * 32 + index * 2 + 1] << 8)) & 0x7FFFu;
            if (fade) color = adjust_fade(color, effect, evy);
            dest = {static_cast<std::uint16_t>(color), static_cast<std::uint8_t>(pprio),
                    static_cast<std::uint8_t>((porder & 127) | (in_nat ? 0x80 : 0))};
        }
    }
}

const gba::WsMarginObjPixel* ObjectView::row(int y, int* left, int* width) const {
    if (!ready_ || y < top_ || y >= top_ + height_ || !left || !width || pixels_.empty()) return nullptr;
    if (g_late.pending && g_late.view == this) late_row(y);
    *left = left_; *width = width_;
    return pixels_.data() + std::size_t(y - top_) * width_;
}

bool object_rom_anim(const ViewMemory& m, std::uint32_t object, unsigned sprite, unsigned anim, RomAnim* out) {
    const unsigned bank = anim_bank(m, object, anim);
    AnimSeq s;
    if (!anim_seq(m, sprite, bank, anim, &s) || !s.count || !s.total) return false;
    out->frames = s.frames; out->seq = s.seq; out->count = s.count; out->total = s.total;
    out->sheet = bank == 0 ? m.u32(object + 0x24) : blob_entry(m, kSheetBanks[bank], sprite);
    return in_rom(out->sheet);
}
std::uint32_t object_rom_frame(const ViewMemory& m, const RomAnim& a, unsigned counter) {
    AnimSeq s;
    s.frames = a.frames; s.seq = a.seq; s.count = a.count; s.total = a.total;
    if (!s.count || !s.total) return 0;
    return frame_ptr(m, s.frames, anim_frame_index(m, s, counter % s.total));
}

} // namespace mother3
