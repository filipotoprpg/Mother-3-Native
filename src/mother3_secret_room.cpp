// An extra room (ROM data + hooks).
#include "mother3_secret_room.h"

#include "gba_bus.h"
#include "mod_function_hooks.h"
#include "mother3_language.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "save_seams.h"

#include <algorithm>
#include <chrono>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace mother3::secretroom {
namespace {

struct SecretPatch {
    std::uint32_t addr;
    const std::uint8_t* before;   // nullptr: must be free space (all 0xFF)
    const std::uint8_t* after;
    std::uint32_t n;
    const char* what;
};
#include "mother3_secret_room_data.inc"

// One table per ROM of the game (its languages): the same room, each with its
// own texts, free space and names; and where its item descriptions are.
struct Version {
    const SecretPatch* patches;
    std::size_t count;
    const std::uint16_t* egg;          // the egg's description
    std::size_t egg_bytes;
    std::uint32_t offsets, data, len;  // the description table and its texts
};
const Version& version() {
    static const Version v[lang::kLanguages] = {
        {kSecretPatches_pt, std::size(kSecretPatches_pt), kEggText_pt, sizeof(kEggText_pt), 0x08CFE2A8u, 0x08CFE4A8u, 0x6570u},
        {kSecretPatches_en, std::size(kSecretPatches_en), kEggText_en, sizeof(kEggText_en), 0x08CFE2A8u, 0x08CFE4A8u, 0x6374u},
        {kSecretPatches_ja, std::size(kSecretPatches_ja), kEggText_ja, sizeof(kEggText_ja), 0x08D23494u, 0x08D23694u, 0x3C74u},
    };
    return v[lang::current()];
}
constexpr const char* kHookId = "mother3.secret-room";
constexpr std::uint32_t kTransition = 0x08004660u;   // sub_08004660(fade): the transition executor
constexpr std::uint32_t kActionHealHp = 0x08079870u; // Action::action_f8 (HealHP)
constexpr std::uint32_t kFieldItemEffect = 0x080687DCu;   // sub_080687DC(out, user, &action, target)
constexpr std::uint32_t kCameraSet = 0x0801A218u;         // sub_0801A218(vec): camera of every layer
constexpr std::uint32_t kCamTarget = 0x0200C3B8u;         // gGame+0x67B8: followed character (0 leader, -1 nobody)
constexpr std::uint32_t kLayers = 0x0200B4B0u, kLayerStride = 0x38u;
constexpr std::uint32_t kEggFlagByte = 0x02004B9Eu;       // event flag 0x7F0 (bit 0): the egg was given
constexpr unsigned kEggFlagBit = 0x01u;
constexpr std::uint32_t kGame = 0x02005C00u, kSave = 0x02004860u, kCharStats = 0x02004110u, kCharStride = 0x6Cu;
constexpr std::uint32_t kObjects = 0x0200C3C8u, kObjStride = 0xD0u, kRoomVar = 0x0200C3ACu;
constexpr std::uint32_t kEngineMode = 0x02004848u, kScratch = 0x0203FE00u;
constexpr std::uint32_t kGoodsOvo = 0x080EA85Cu, kGoodsOvoAction = 0x080EA89Cu, kGoodsInfo = 0x080E5108u;
constexpr unsigned kSpritePajama = 153;
constexpr unsigned kMusicSlot = 0x78;   // unused music slot given to room 61 (gMapMusicTable)
constexpr unsigned kSong = 73;          // the room's song (original; song table entry 73 patched)
// arrival in the secret room: bottom of the corridor, facing up, level 0 (y 344: his whole sprite above
// the bottom edge of the still 384x216 view, world y 138..353)
constexpr unsigned kArriveX = 256, kArriveY = 344, kArriveFace = 4, kArriveLevel = 0;
constexpr unsigned kItemOvo = 207;

bool g_enabled = false;
bool g_patched = false;         // the ROM patches went in
std::atomic<int> g_force{-1};   // -1 normal, 0 never, 1 always
int g_passes = 0;               // door passes since the last visit (the chance grows)
std::uint32_t g_rng = 0x2545F491u;
// the output view of the last frame (the camera hook runs inside guest code)
std::atomic<int> g_view_w{240}, g_view_h{160}, g_extra_left{0}, g_extra_top{0};
int g_pan_log_x = -1, g_pan_log_y = -1;   // last still-camera pan logged (one line per target)

struct Saved {
    bool valid = false;
    std::uint8_t party[5] = {}, mirror[5] = {}, counts[2] = {}, flag = 0, sprite = 4;
    std::array<std::array<std::uint8_t, 0xD0>, 5> objs{};
    std::uint16_t room = 0, x = 0, y = 0, src = 0;
    std::uint8_t face = 0, level = 0;
} g_saved;

// The party saved on entry is also kept in guest RAM (a region the game never
// uses: kPartyBlob), so a save state taken inside the room carries it: leaving
// restores the party of the visit that state belongs to, in any process.
// Layout: +0 magic, +4 FNV-1a of +8..end, +8 scalars (party 5, mirror 5,
// counts 2, flag, sprite, face, level), +0x18 room/x/y/src (u16), +0x20 the
// follower records 1..4 (0xD0 each). Zeroed again once the party is back.
// Region ((dev notes)): EWRAM symbols end at
// 0x02036028 (sbrk heap from there, unused: heap_end 0 in every state); the
// PT-BR patch uses 0x02038000.. (text buffer, highest seen 0x02038B01),
// 0x0203FC00..0x0203FDB0 and 0x0203FFA0..; the port's injector 0x0203FE00..
// 0x0203FE5F. 0x0203F400..0x0203F7FF: zero in all 17,830 states scanned and
// untouched (marker test) through story scenes, battles, menus, doors; EWRAM
// is cleared at boot/reset and is not part of a battery save.
constexpr std::uint32_t kPartyBlob = 0x0203F400u;
static_assert(0x20 + 4 * 0xD0 <= 0x400, "the party copy fits 0x0203F400..0x0203F7FF");
constexpr std::uint32_t kBlobMagic = 0x4D335352u, kBlobSize = 0x20 + 4 * 0xD0;
std::uint32_t fnv(const std::uint8_t* p, std::size_t n) {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

unsigned r8(std::uint32_t a) { return bus_read_u8(a); }
unsigned r16(std::uint32_t a) { return bus_read_u16(a); }
std::uint32_t r32(std::uint32_t a) { return bus_read_u32(a); }
void w8(std::uint32_t a, unsigned v) { bus_write_u8(a, std::uint8_t(v)); }
void w16(std::uint32_t a, unsigned v) { bus_write_u16(a, std::uint16_t(v)); }
void w32(std::uint32_t a, std::uint32_t v) { bus_write_u32(a, v); }
void rd(std::uint32_t a, std::uint8_t* p, std::size_t n) { for (std::size_t i = 0; i < n; ++i) p[i] = std::uint8_t(r8(a + std::uint32_t(i))); }
void wr(std::uint32_t a, const std::uint8_t* p, std::size_t n) { for (std::size_t i = 0; i < n; ++i) w8(a + std::uint32_t(i), p[i]); }

unsigned next_rand() {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}
int chance_percent() {
    if (g_force.load() == 1) return 100;
    if (g_force.load() == 0) return 0;
    return std::min(100, 7 + 5 * g_passes);
}

// The room's still camera when the whole room fits (view height >= 200: the
// "Recomendado" 384x216 and "Distante" 480x270 zooms), framed as the user
// asked: centred across (the corridor at x 256 in the middle), the tree's top
// about 12 px under the top edge, the corridor running off the bottom. The
// native frame sits at its default place in the view (extra_left/top), so the
// game camera is the view's top-left plus that offset. The default zoom
// (284x160) keeps following Lucas.
bool want_fixed() { return g_view_h.load() >= 200; }
void fixed_camera(int& x, int& y) {
    const int w = g_view_w.load(), h = g_view_h.load();
    const int left = 256 - w / 2, top = std::min(138, 267 - h / 2);
    x = std::clamp(left + g_extra_left.load(), 0, 512 - 240);   // room 61: 512x512
    y = std::clamp(top + g_extra_top.load(), 0, 512 - 160);
}

// sub_0801A218 entry (R0 = &{s16 x, s16 y}, already clamped): room entry, the
// menu/battle return and cmd 0x41/0x42 all set the camera here, before the
// full redraw (behind the black screen on entry). In the secret room with a
// still camera: the fixed spot, and the camera follows nobody. Declining keeps
// the memory writes, so the native body sets every layer from the edited vec.
int camera_set_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kCameraSet || !thumb || !cpu || !g_enabled || !g_patched) return 0;
    if (r16(kRoomVar) != kRoom || !want_fixed()) return 0;
    const std::uint32_t v = cpu->R[0];
    if (((v >> 24) != 2 && (v >> 24) != 3) || (v & 1)) return 0;   // EWRAM/IWRAM (the stack), halfword-aligned
    int x = 0, y = 0;
    fixed_camera(x, y);
    w16(v, unsigned(x));
    w16(v + 2, unsigned(y));
    w16(kCamTarget, 0xFFFF);
    // a pan of ours still running (a menu opened during it) would carry on from its old start
    for (unsigned l = 0; l < 3; ++l) {
        const std::uint32_t b = kLayers + kLayerStride * l;
        w8(b + 0x35, r8(b + 0x35) & ~0x08u);
    }
    return 0;
}

// The egg taken with an older build (r44i set no flag): Ovo held by anyone or
// kept by the item guy (gSave+0x110: a count per item). Closes the room for
// such saves too (an egg already eaten leaves no trace).
bool egg_held() {
    for (unsigned id = 1; id < 16; ++id)
        for (unsigned s = 0; s < 16; ++s)
            if (r8(kCharStats + kCharStride * id + 0x3C + s) == kItemOvo) return true;
    return r8(kSave + 0x110 + kItemOvo) != 0;
}
void set_egg_flag(const char* why) {
    if (r8(kEggFlagByte) & kEggFlagBit) return;
    w8(kEggFlagByte, r8(kEggFlagByte) | kEggFlagBit);
    std::fprintf(stderr, "[mother3:secret] egg flag 0x7F0 set (%s): the room never again in this save\n", why);
}

// The party down to child Lucas in pajamas (behind the fade of a transition).
void enter_party() {
    Saved& s = g_saved;
    rd(kSave, s.party, 5);
    rd(kGame + 0x8294, s.mirror, 5);
    rd(kGame + 0x8299, s.counts, 2);
    s.flag = std::uint8_t(r8(kSave + 0x2BC));
    s.sprite = std::uint8_t(r8(kCharStats + kCharStride * 2 + 1));
    for (unsigned i = 0; i < 5; ++i) rd(kObjects + kObjStride * i, s.objs[i].data(), kObjStride);
    const std::uint8_t solo[5] = {2, 0, 0, 0, 0};
    wr(kSave, solo, 5);
    wr(kGame + 0x8294, solo, 5);
    w8(kGame + 0x8299, 1); w8(kGame + 0x829A, 1);
    w8(kSave + 0x2BC, s.flag & ~8u);
    w8(kCharStats + kCharStride * 2 + 1, kSpritePajama);
    w16(kObjects + 0x88, kSpritePajama);
    std::array<std::uint8_t, 0xD0> empty = s.objs[4];   // the empty party slot
    for (unsigned i = 1; i < 5; ++i) {
        std::array<std::uint8_t, 0xD0> rec = empty;
        std::memcpy(rec.data() + 0x40, s.objs[i].data() + 0x40, 4);   // its own trail pointer
        wr(kObjects + kObjStride * i, rec.data(), kObjStride);
    }
    s.valid = true;
}

void blob_write(const Saved& s) {
    if (!kPartyBlob) return;
    std::array<std::uint8_t, kBlobSize> b{};
    std::uint8_t* p = b.data() + 8;
    std::memcpy(p, s.party, 5); std::memcpy(p + 5, s.mirror, 5); std::memcpy(p + 10, s.counts, 2);
    p[12] = s.flag; p[13] = s.sprite; p[14] = s.face; p[15] = s.level;
    const std::uint16_t w[4] = {s.room, s.x, s.y, s.src};
    std::memcpy(b.data() + 0x18, w, 8);
    for (unsigned i = 1; i < 5; ++i) std::memcpy(b.data() + 0x20 + 0xD0 * (i - 1), s.objs[i].data(), 0xD0);
    const std::uint32_t magic = kBlobMagic, sum = fnv(b.data() + 8, kBlobSize - 8);
    std::memcpy(b.data(), &magic, 4); std::memcpy(b.data() + 4, &sum, 4);
    wr(kPartyBlob, b.data(), kBlobSize);
}
bool blob_read(Saved& s) {
    if (!kPartyBlob || r32(kPartyBlob) != kBlobMagic) return false;
    std::array<std::uint8_t, kBlobSize> b{};
    rd(kPartyBlob, b.data(), kBlobSize);
    std::uint32_t sum = 0;
    std::memcpy(&sum, b.data() + 4, 4);
    if (sum != fnv(b.data() + 8, kBlobSize - 8)) return false;
    const std::uint8_t* p = b.data() + 8;
    std::memcpy(s.party, p, 5); std::memcpy(s.mirror, p + 5, 5); std::memcpy(s.counts, p + 10, 2);
    s.flag = p[12]; s.sprite = p[13]; s.face = p[14]; s.level = p[15];
    std::uint16_t w[4] = {};
    std::memcpy(w, b.data() + 0x18, 8);
    s.room = w[0]; s.x = w[1]; s.y = w[2]; s.src = w[3];
    for (unsigned i = 1; i < 5; ++i) std::memcpy(s.objs[i].data(), b.data() + 0x20 + 0xD0 * (i - 1), 0xD0);
    s.valid = true;
    return true;
}
void blob_clear() {
    if (!kPartyBlob) return;
    for (std::uint32_t i = 0; i < kBlobSize; i += 4) w32(kPartyBlob + i, 0);
}

void leave_party() {
    Saved& s = g_saved;
    if (!s.valid) return;
    wr(kSave, s.party, 5);
    wr(kGame + 0x8294, s.mirror, 5);
    wr(kGame + 0x8299, s.counts, 2);
    w8(kSave + 0x2BC, s.flag);
    w8(kCharStats + kCharStride * 2 + 1, s.sprite);
    for (unsigned i = 1; i < 5; ++i) {
        std::array<std::uint8_t, 0xD0> rec = s.objs[i];
        rd(kObjects + kObjStride * i + 0x40, rec.data() + 0x40, 4);
        wr(kObjects + kObjStride * i, rec.data(), kObjStride);
    }
    w16(kObjects + 0x88, s.sprite);
}

// sub_08004660 entry: every room transition (arg 1 = with a fade: walk-in doors).
int transition_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kTransition || !thumb || !cpu || !g_enabled) return 0;
    if ((cpu->R[0] & 0xFFFFu) != 1 || r8(kGame + 0x5958) != 1) return 0;
    const unsigned src = r16(kGame + 0x5980), dst = r16(kGame + 0x5978);
    const int hs = std::int16_t(r16(kGame + 0x5982));
    if (src == kRoom && r16(kRoomVar) == kRoom) {
        // leaving through the secret room's own door: where the player was going (the guest copy
        // first: it belongs to this machine state, also one loaded from a save state)
        if (Saved guest; blob_read(guest)) g_saved = guest;
        blob_clear();
        if (g_saved.valid) {
            w16(kGame + 0x5978, g_saved.room);
            w16(kGame + 0x597C, g_saved.x); w16(kGame + 0x597E, g_saved.y);
            w8(kGame + 0x595A, g_saved.face); w8(kGame + 0x5959, g_saved.level);
            w16(kGame + 0x5980, g_saved.src);
            leave_party();
            std::fprintf(stderr, "[mother3:secret] left the secret room for room %u (%u,%u)\n", g_saved.room, g_saved.x,
                         g_saved.y);
        } else {
            // (a state loaded inside the room) room 180 just left of the door
            w16(kGame + 0x5978, 180); w16(kGame + 0x597C, 750); w16(kGame + 0x597E, 398);
            w8(kGame + 0x595A, 2); w8(kGame + 0x5959, 0); w16(kGame + 0x5980, 179);
            std::fprintf(stderr, "[mother3:secret] left the secret room (no saved party: kept as it is)\n");
        }
        g_saved.valid = false;
        return 0;
    }
    if (hs != 0 || !((src == 180 && dst == 179) || (src == 179 && dst == 180))) return 0;
    if (r8(kSave) != 2 || r8(kGame + 0x829B) != 0) return 0;   // Lucas leads, no special way of moving
    if (!(r8(kEggFlagByte) & kEggFlagBit) && egg_held()) set_egg_flag("Ovo held: taken with an older build");
    if (r8(kEggFlagByte) & kEggFlagBit) return 0;                // the egg was taken: never again in this save
    const int chance = chance_percent();
    const bool hit = chance > 0 && int(next_rand() % 100u) < chance;
    std::fprintf(stderr, "[mother3:secret] door %u -> %u: chance %d%% -> %s\n", src, dst, chance, hit ? "SECRET ROOM" : "no");
    if (!hit) { ++g_passes; return 0; }
    g_passes = 0;
    Saved& s = g_saved;
    s.room = std::uint16_t(dst);
    s.x = std::uint16_t(r16(kGame + 0x597C)); s.y = std::uint16_t(r16(kGame + 0x597E));
    s.face = std::uint8_t(r8(kGame + 0x595A)); s.level = std::uint8_t(r8(kGame + 0x5959));
    s.src = std::uint16_t(src);
    enter_party();
    blob_write(s);
    w16(kGame + 0x5978, kRoom);
    w16(kGame + 0x597C, kArriveX); w16(kGame + 0x597E, kArriveY);
    w8(kGame + 0x595A, kArriveFace); w8(kGame + 0x5959, kArriveLevel);
    // its music: the slot room 61 plays (low byte: player 0's song, high: player 1 none)
    w16(kSave + 0x482 + 2 * kMusicSlot, kSong);
    return 0;
}

// The egg in battle: the native body heals HP (HealHP, all allies, 999); PP here.
int heal_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kActionHealHp || !thumb || !cpu || !g_enabled) return 0;
    const std::uint32_t action = cpu->R[0], unit = cpu->R[1];
    if (action < 0x02000000u || action > 0x0203FF00u || unit < 0x02000000u || unit > 0x0203FE00u) return 0;
    if (r32(action + 0x48) != kGoodsOvo) return 0;
    const std::uint32_t vt = r32(unit + 0x1C);
    if (vt < 0x08000000u || vt >= 0x0A000000u || r32(vt + 0x12C) != 0x0807BC19u) return 0;   // a party Player
    const int max_pp = std::int16_t(r16(unit + 0x36));
    if (max_pp <= 0) return 0;
    w16(unit + 0x34, unsigned(max_pp));
    const std::uint32_t meter = unit + 0x138;
    w32(meter + 0x24, r32(meter + 0x20));
    w32(meter + 0x28, std::uint32_t(max_pp) << 16);
    return 0;
}

// The egg from the menu: the whole party to full HP and PP (effective maxima).
int field_item_hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (addr != kFieldItemEffect || !thumb || !cpu || !g_enabled) return 0;
    if (cpu->R[2] != kGoodsOvoAction) return 0;
    const std::uint32_t target = cpu->R[3];
    for (unsigned i = 0; i < 5; ++i) {
        const unsigned id = r8(kSave + i);
        if (!id || id > 15) continue;
        const std::uint32_t cs = kCharStats + kCharStride * id;
        if (std::int32_t(r32(cs + 0x18)) <= 0) continue;   // fainted: not revived
        std::int32_t mhp = std::int32_t(r32(cs + 0x20));
        int mpp = std::int16_t(r16(cs + 0x24));
        if (cs != target) {   // the menu put the effective maxima in the target only
            for (unsigned k = 0; k < 4; ++k) {
                const unsigned e = r8(cs + 0x34 + k);
                if (!e) continue;
                mhp += std::int32_t(r32(kGoodsInfo + 0x6C * e + 0x10));
                mpp += std::int16_t(r16(kGoodsInfo + 0x6C * e + 0x14));
            }
        }
        mhp = std::clamp(mhp, 1, 999); mpp = std::clamp(mpp, 0, 999);
        w32(cs + 0x18, std::uint32_t(mhp));
        w16(cs + 0x1C, unsigned(mpp));
    }
    return 0;
}

struct Register {
    Register() {
        gba_mod_register_function_entry_plugin(kHookId, kTransition, 1, transition_hook);
        gba_mod_register_function_entry_plugin(kHookId, kActionHealHp, 1, heal_hook);
        gba_mod_register_function_entry_plugin(kHookId, kFieldItemEffect, 1, field_item_hook);
        gba_mod_register_function_entry_plugin(kHookId, kCameraSet, 1, camera_set_hook);
    }
} register_hook;

// ---- a script run as the main logic thread at field control (the debug
// menu's injector): used to redraw room 180 when a state from before the
// patch still shows the tree.
bool field_ready() {
    return r8(kGame) == 0 && !(r8(kGame + 0x8494) & 1) && r8(kEngineMode) <= 7 && r8(kGame + 8) != 0 && r8(kSave) != 0;
}
struct Inject { int stage = 0, wait = 0; std::uint8_t saved[64] = {}; std::uint8_t ev = 0; } g_inject;
bool inject(const std::uint32_t* words, std::size_t n) {
    if (g_inject.stage || n > 16 || !field_ready()) return false;
    for (unsigned i = 0; i < 64; ++i) g_inject.saved[i] = std::uint8_t(r8(kScratch + i));
    for (unsigned i = 0; i < 64; ++i) if (g_inject.saved[i]) return false;
    for (std::size_t i = 0; i < n; ++i) w32(kScratch + 4u * unsigned(i), words[i]);
    g_inject.ev = std::uint8_t(r8(kGame + 0x8494));
    w32(kGame + 0x84B8, kScratch);
    w16(kGame + 0x9476, 0); w16(kGame + 0x9478, 0); w16(kGame + 0x947A, 0);
    w32(kGame + 0x84BC, 0);
    w16(kGame + 0x947C, 0xFFFF); w16(kGame + 0x947E, 0xFFFF);
    w8(kGame + 0x9480, r8(kGame + 0x9480) & 0x8F);
    w8(kGame, 1);
    w8(kGame + 0x8494, 0xC1);
    w16(kGame + 0x845A, 5);
    w32(kGame + 0x8484, 1);
    g_inject.stage = 1; g_inject.wait = 0;
    return true;
}
void inject_tick() {
    if (g_inject.stage != 1) return;
    if (++g_inject.wait >= 3 && field_ready()) {
        for (unsigned i = 0; i < 64; ++i) w8(kScratch + i, g_inject.saved[i]);
        // (the injector's 0xC1 leaves bits 6-7 set after a room reload: as before)
        w8(kGame + 0x8494, (r8(kGame + 0x8494) & 0x3Fu) | (g_inject.ev & 0xC0u));
        g_inject.stage = 0;
    } else if (g_inject.wait > 600) {
        for (unsigned i = 0; i < 64; ++i) w8(kScratch + i, g_inject.saved[i]);
        g_inject.stage = 0;
    }
}
constexpr std::uint32_t push_word(int v) { return (std::uint32_t(v) & 0xFFFFFFu) << 8 | 1u; }
constexpr std::uint32_t cmd_word(unsigned c) { return (c << 16) | 4u; }

// A state saved before the patch still holds room 180's old map and objects
// (tree, no sign): the room is loaded again where the leader stands, once
// (the warp's own script: change_room + music, as the debug menu does).
void old_state_tree() {
    if (r16(kRoomVar) != 180 || !field_ready() || !g_patched) return;
    const std::uint32_t L2 = 0x02006868u;   // room 180: layer 2, 48x32 cells
    if (r16(L2 + 2 * (23 * 48 + 41)) != 0x2101) return;   // already the patched map
    static std::uint64_t tried_gen = ~std::uint64_t(0);
    if (tried_gen == gbarecomp::runtime_restore_generation()) return;
    // through door 878 (the way back from room 179: room 180 at 750,398, the
    // door's own level and facing; cmd 0x3C placed the leader 8 px lower,
    // behind the bushes' crowns)
    const std::uint32_t reload[] = {push_word(878), cmd_word(0x3D), push_word(-1), push_word(-1), cmd_word(0x82),
                                    cmd_word(0x08), 9u, 9u, 9u, 9u};
    if (inject(reload, std::size(reload))) {
        tried_gen = gbarecomp::runtime_restore_generation();
        std::fprintf(stderr, "[mother3:secret] room 180 from an older state: loaded again by its east door (no tree, the sign)\n");
    }
}

}  // namespace

void enable(const char* sha1) {
    g_enabled = lang::game(sha1);
    // (tests) always: every pass; never: no pass (the room data still in); 0: all off
    if (const char* e = std::getenv("MOTHER3_SECRET_ROOM"); e && *e)
        g_force = (std::strcmp(e, "always") == 0 || *e == '1') ? 1
                  : (*e == '0' || std::strcmp(e, "never") == 0) ? 0 : -1;
    if (g_enabled) gba_mod_set_function_hook_enabled(kHookId, 1);
    // a new draw sequence each launch (the clock); xorshift needs it non-zero
    g_rng = std::uint32_t(std::chrono::steady_clock::now().time_since_epoch().count()) | 1u;
}

void apply_rom(std::uint8_t* rom, std::size_t size) {
    if (!rom || size < 0x02000000u) return;
    static const bool on = [] { const char* e = std::getenv("MOTHER3_SECRET_ROOM"); return !(e && *e == '0'); }();
    if (!on) return;
    // every patch checks its bytes first: all or nothing
    const Version& v = version();
    for (std::size_t k = 0; k < v.count; ++k) {
        const SecretPatch& p = v.patches[k];
        const std::size_t off = p.addr - 0x08000000u;
        if (off + p.n > size) return;
        for (std::uint32_t i = 0; i < p.n; ++i) {
            const std::uint8_t want = p.before ? p.before[i] : 0xFF;
            if (rom[off + i] != want) {
                std::fprintf(stderr, "[mother3:secret] ROM differs at %08X (%s): secret room left out\n", p.addr + i, p.what);
                return;
            }
        }
    }
    for (std::size_t k = 0; k < v.count; ++k) std::memcpy(rom + (v.patches[k].addr - 0x08000000u), v.patches[k].after, v.patches[k].n);
    g_patched = true;
    // Ovo's description: the description table moved to free space with one more string
    // (256 u16 offsets, then the texts; found through misctext blob 0x08D1EE78 entries 3/4:
    // u32 offsets relative to the blob)
    const std::uint32_t kOffs = v.offsets, kData = v.data, kDataLen = v.len;
    constexpr std::uint32_t kNewOffs = 0x09FC8000u, kNewData = 0x09FC8200u, kBlob = 0x08D1EE78u;
    auto at = [&](std::uint32_t a) { return rom + (a - 0x08000000u); };
    auto rd32 = [&](std::uint32_t a) { std::uint32_t v; std::memcpy(&v, at(a), 4); return v; };
    const std::size_t need = 0x200 + kDataLen + v.egg_bytes;
    bool free_ok = rd32(kBlob + 0x10) == kOffs - kBlob && rd32(kBlob + 0x14) == kData - kBlob;
    for (std::size_t i = 0; i < need && free_ok; ++i) free_ok = at(kNewOffs)[i] == 0xFF;
    if (free_ok) {
        std::memcpy(at(kNewOffs), at(kOffs), 0x200);
        std::memcpy(at(kNewData), at(kData), kDataLen);
        const std::uint16_t off207 = std::uint16_t(kDataLen);
        std::memcpy(at(kNewOffs + 2 * 207), &off207, 2);
        std::memcpy(at(kNewData + kDataLen), v.egg, v.egg_bytes);
        const std::uint32_t o3 = kNewOffs - kBlob, o4 = kNewData - kBlob;
        std::memcpy(at(kBlob + 0x10), &o3, 4);
        std::memcpy(at(kBlob + 0x14), &o4, 4);
    }
    std::fprintf(stderr, "[mother3:secret] ROM patched: room 180 tree, secret room (room %u), item Ovo%s\n", kRoom,
                 free_ok ? " (+ description)" : "");
}

bool in_room() { return g_enabled && r16(kRoomVar) == kRoom; }

namespace {
// (Room 61's two objects, the tree spot and the man, are never drawn: the
// object view leaves them out. After the egg their script lines read flag
// 0x7F0 and say the "after" lines; nothing to do here.)

int layer_cam(unsigned layer, unsigned off) { return std::int16_t(r16(kLayers + kLayerStride * layer + off)) >> 4; }
// the layers the camera update runs for (sub_08017F90): 0 only with gGame+0xF bit 0, 1 unless gGame+0x11 bit 3, 2 always
bool layer_active(unsigned l) {
    if (l == 0) return (r8(kGame + 0xF) & 1) != 0;
    if (l == 1) return (r8(kGame + 0x11) & 8) == 0;
    return true;
}
bool panning() {
    for (unsigned l = 0; l < 3; ++l)
        if (layer_active(l) && (r8(kLayers + kLayerStride * l + 0x35) & 0x08)) return true;
    return false;
}
// The game's own camera pan (what sub_08018988 writes for cmd 0x40): every
// active layer from where it is to (x, y), at most 12 px a frame so the
// per-frame row/column redraw keeps up (verified: the tilemaps end identical
// to a full redraw). A smooth move instead of a jump with a full redraw.
void start_pan(int x, int y) {
    int far = 0;
    for (unsigned l = 0; l < 3; ++l) {
        if (!layer_active(l)) continue;
        far = std::max({far, std::abs(layer_cam(l, 4) - x), std::abs(layer_cam(l, 6) - y)});
    }
    const int frames = std::max(1, (far + 11) / 12);
    for (unsigned l = 0; l < 3; ++l) {
        if (!layer_active(l)) continue;
        const std::uint32_t b = kLayers + kLayerStride * l;
        w16(b + 0x24, r16(b + 4)); w16(b + 0x26, r16(b + 6));   // from
        w16(b + 0x20, unsigned(x) << 4); w16(b + 0x22, unsigned(y) << 4);   // to
        w16(b + 0x18, unsigned(frames)); w16(b + 0x30, 0);
        w8(b + 0x35, r8(b + 0x35) | 0x08u);
    }
}

// Each frame in the secret room (field only). Still view: the camera follows
// nobody (the pause-menu return sets the leader back; its camera hook already
// put the spot back) and, when it is not at the still spot (the view changed
// size inside the room, or a state saved at another zoom or by an older
// build), it pans there. Smaller view with the still camera left over (the
// zoom went down inside the room, or a state saved at a larger zoom): the
// leader is followed again after a pan to a camera centred on him. The
// guest's own camera target says which case it is, so a state load needs no
// host bookkeeping.
void fixed_camera_tick() {
    if (!g_patched || r16(kRoomVar) != kRoom) return;
    if (r8(kEngineMode) > 7 || !field_ready() || panning()) return;   // menus, battle, scripts, a pan running
    const bool still = std::int16_t(r16(kCamTarget)) == -1;
    if (want_fixed()) {
        if (!still) w16(kCamTarget, 0xFFFF);
        int x = 0, y = 0;
        fixed_camera(x, y);
        bool off = false;
        for (unsigned l = 1; l <= 2; ++l) off = off || layer_cam(l, 4) != x || layer_cam(l, 6) != y;
        if (!off) return;
        start_pan(x, y);
        if (x != g_pan_log_x || y != g_pan_log_y) {
            g_pan_log_x = x; g_pan_log_y = y;
            std::fprintf(stderr, "[mother3:secret] still camera: pan to %d,%d (view %dx%d)\n", x, y, g_view_w.load(),
                         g_view_h.load());
        }
    } else if (still) {
        const int lx = std::int16_t(r16(kObjects + 0)) >> 4, ly = std::int16_t(r16(kObjects + 2)) >> 4;
        const int x = std::clamp(lx - 120, 0, 512 - 240), y = std::clamp(ly - 96, 0, 512 - 160);
        start_pan(x, y);
        w16(kCamTarget, 0);   // (the pan's frames skip the follow step; following resumes after it)
        g_pan_log_x = g_pan_log_y = -1;
        std::fprintf(stderr, "[mother3:secret] camera follows Lucas again (view %dx%d): pan to %d,%d\n",
                     g_view_w.load(), g_view_h.load(), x, y);
    }
}

// (No in-room check for an older build's egg: leaving restores the teen
// sprite while the room is still 61, so "teen Lucas in here" also means "on
// the way out". An egg from an older build is caught at the next door by
// egg_held().)
}  // namespace

void frame_tick(int view_w, int view_h, int extra_left, int extra_top) {
    if (!g_enabled) return;
    g_view_w = view_w; g_view_h = view_h; g_extra_left = extra_left; g_extra_top = extra_top;
    inject_tick();
    old_state_tree();
    fixed_camera_tick();
}

}  // namespace mother3::secretroom
