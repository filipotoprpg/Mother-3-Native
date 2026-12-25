// mother3_debug_menu.cpp -- the "Depuração" menu (see mother3_debug_menu.h).
//
// Guest memory, PT-BR ROM (same code as JP), measured round 18 with TCP
// writes between frames (scripts and logs: (dev notes)):
// - gEngineMode u8 0x02004848: 0..7 field, 8 battle (and the death screen),
//   9 menus. gGame 0x02005C00: +0 mode (0 = field control), +0x8494 bit 0 an
//   event pending, +0x67AC the room (0x0200C3AC).
// - gGame+8 (0x02005C08): the game's own debug flags (handleDebugPage1):
//   bit 0 collision, bit 2 encounters; retail field value 0x2F. Not in gSave.
// - gSave 0x02004860: party[5] char ids at +0, money: pocket +0x08, bank +0x0C.
// - gCharStats 0x02004110 + 0x6C*id: +0x12 level u8, +0x14 xp u32, +0x18 HP
//   s32, +0x1C PP s16, +0x20 max HP s32, +0x24 max PP s16, +0x28..+0x2C
//   offense, defense, IQ, speed, kindness u8, +0x3C inventory[16] item ids.
// - Field HP/PP meters 0x0200DE08 / 0x0200DE44, 12 bytes per party slot (gSave
//   party order): digits[3], timers[3], u16 start +6, target +8, shown +10.
//   CharStats HP follows the shown value each frame: a value sticks only when
//   the meter is written too.
// - Battle: Battle* at 0x02002014 (0 outside battle); +0x54 MonsterInfo
//   (Vector<Monster*> size +0x74, data +0x78), +0x4C PartyInfo (Vector<Player*>
//   size +0x60, data +0x64). Unit: HP u32 +0x2C, max HP u32 +0x30, PP s16
//   +0x34, max PP s16 +0x36. Monster signature: +0xFC == 0x080D0D28 + 0x90 *
//   u16(+0xFA). Player: +0xFC CharStats*; HP meter +0x104 and PP meter +0x138
//   (+0x20 current 16.16, +0x24 previous, +0x28 target).
// - Warp: a script injected as the main logic thread (runline.py's method):
//   push door; cmd 0x3D; push -1; push -1; cmd 0x82; cmd 0x08; end. Door 1377
//   is the game's debug room (893). Scratch 0x0203FE00..3F: zero in every
//   natural state checked; checked before use and restored after.
// - ROM: room names u16 offsets 0x08D1EEC0 + 2*room, strings 0x08D1F690; doors
//   0x09169C1C (table base + r32(+4), 8-byte records, +4 room); item names
//   0x09F8C400 (22 u16 each); character names 0x08D28F2C (9 u16 each); XP
//   table 0x080CD928 (16 records of u32 ch, u32 delta[99]).
#include "mother3_debug_menu.h"

#include "mother3_rom_sprite.h"
#include "mother3_save_slots.h"

#include "gba_bus.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "save_seams.h"
#include "test_tools.h"

#if defined(GBARECOMP_RUNTIME_UI)
#include "imgui.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mother3::debugmenu {
namespace {

constexpr const char* kPtbrSha1 = "330c62deaf9d285ce316e13a65feb784cec9030f";
constexpr std::uint32_t kEngineMode = 0x02004848, kGame = 0x02005C00, kFlags = kGame + 8;
constexpr std::uint32_t kRoom = 0x0200C3AC, kSave = 0x02004860, kCharStats = 0x02004110, kCharStride = 0x6C;
constexpr std::uint32_t kHpMeters = 0x0200DE08, kPpMeters = 0x0200DE44, kBattle = 0x02002014;
constexpr std::uint32_t kMonsterData = 0x080D0D28, kScratch = 0x0203FE00;
constexpr std::uint32_t kRoomNames = 0x08D1EEC0, kRoomStrings = 0x08D1F690, kDoors = 0x09169C1C;
constexpr std::uint32_t kItemNames = 0x09F8C400, kCharNames = 0x08D28F2C, kExpTable = 0x080CD928;
constexpr int kDebugRoomDoor = 1377;
constexpr int kMaxChar = 16;

bool in_ewram(std::uint32_t a, std::uint32_t n = 4) { return a >= 0x02000000u && a + n <= 0x02040000u; }

struct Options {
    std::atomic<bool> ohko{false}, god{false}, pp{false}, nobattle{false}, noclip{false};
};
Options g_opt;
bool g_enabled = false;
std::atomic<bool> g_unlocked{false};   // the button code was entered
// The menu's title, empty until unlock() writes its first letter (one byte: the
// overlay reads it on its own thread).
char g_title[32] = "\0" "epuração";

// Requests from the UI (or the env), run by the tick.
enum class Req { Refill, WarpDoor, WarpRoom, SetStat, XpToLevel, Money, GiveItem, PartySet, Battle };
enum Stat { kLevel, kHp, kMaxHp, kPp, kMaxPp, kOffense, kDefense, kIq, kSpeed, kKindness, kStatCount };
struct Request {
    Req kind = Req::Refill;
    int a = 0, b = 0, c = 0, d = 0;
};

struct CharSnap {
    int id = 0;
    int v[kStatCount] = {};
    std::uint32_t xp = 0;
    int items = 0;   // filled inventory slots
};
struct Snapshot {
    bool valid = false;
    bool in_battle = false;
    bool field_ready = false;
    bool warping = false;
    bool party_busy = false;     // a party change running
    bool party_locked = false;   // a special way of moving (gGame+0x829B): no party change
    int room = 0;
    int party_n = 0;
    CharSnap party[5];
    std::uint32_t pocket = 0, bank = 0;
    int sprite_of[kMaxChar + 1] = {};   // each character's field sprite now (CharStats +1)
};

// Field sprites for the editor's squares, decoded from the ROM by the tick
// (mother3_rom_sprite.h): frame 0 (standing, facing down) in the sprite's
// field palette. Read by the UI under g_sprite_mu.
struct SpriteImg {
    romsprite::Frame frame;
    std::uint16_t pal[16] = {};
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;   // the ink's box in the frame
};
std::mutex g_sprite_mu;
std::map<int, std::shared_ptr<const SpriteImg>> g_sprites;   // null: not decodable

std::mutex g_mu;
std::vector<Request> g_queue;
Snapshot g_snap;
// Requests from the env (tests): queued again whenever the machine is
// replaced (a state load), so they act on the state the test loads.
std::vector<Request> g_env_requests;
std::uint64_t g_env_gen = ~std::uint64_t(0);

// Names from the ROM, built once by the tick; read-only afterwards.
struct Names {
    std::vector<std::string> items;                 // 256
    std::vector<std::pair<int, std::string>> rooms; // (first door, "NNN  Nome")
    std::string chars[kMaxChar + 1];
};
Names g_names;
std::atomic<bool> g_names_built{false};

// ---- guest access (tick thread only) ----------------------------------------
unsigned r8(std::uint32_t a) { return bus_read_u8(a); }
unsigned r16(std::uint32_t a) { return bus_read_u16(a); }
std::uint32_t r32(std::uint32_t a) { return bus_read_u32(a); }
void w8(std::uint32_t a, unsigned v) { if (in_ewram(a, 1)) bus_write_u8(a, std::uint8_t(v)); }
void w16(std::uint32_t a, unsigned v) { if (in_ewram(a, 2)) bus_write_u16(a, std::uint16_t(v)); }
void w32(std::uint32_t a, std::uint32_t v) { if (in_ewram(a, 4)) bus_write_u32(a, v); }

bool field_ready() {
    // (the debug flags byte is 0 until the field engine sets it up: not at boot)
    return r8(kGame) == 0 && !(r8(kGame + 0x8494) & 1) && r8(kEngineMode) <= 7 && r8(kFlags) != 0 &&
           r8(kSave) != 0;
}

void put_utf8(std::string& s, unsigned cp) {
    if (cp < 0x80) s += char(cp);
    else { s += char(0xC0 | (cp >> 6)); s += char(0x80 | (cp & 0x3F)); }
}

// One game string (u16 characters) as UTF-8 (mother3_discord.cpp's rules).
std::string decode(const std::uint8_t* rom, std::size_t size, std::uint32_t addr, int max_chars) {
    std::string s;
    const std::uint32_t off = addr - 0x08000000u;
    for (int k = 0; k < max_chars; ++k) {
        const std::size_t o = std::size_t(off) + 2u * unsigned(k);
        if (o + 1 >= size) break;
        const unsigned c = rom[o] | (rom[o + 1] << 8);
        if (c == 0xFFFF) break;
        if (c == 0xFF01) { s += " - "; continue; }
        if (c == 0x40 || c == 0x00) { s += ' '; continue; }
        if (c < 0x5F) { s += char(c + 0x20); continue; }
        if (c == 0x63) put_utf8(s, 0xC1);
        else if (c == 0x99) put_utf8(s, 0xFA);
        else if (c >= 0x80 && c <= 0x9F) put_utf8(s, c + 0x60);
    }
    // (an area without a spot name ends in the separator: "Monte Oriander - ")
    for (bool trimmed = true; trimmed;) {
        trimmed = false;
        while (!s.empty() && s.back() == ' ') { s.pop_back(); trimmed = true; }
        if (s.size() >= 2 && s.compare(s.size() - 2, 2, " -") == 0) { s.resize(s.size() - 2); trimmed = true; }
    }
    return s;
}

void build_names() {
    if (g_names_built.load(std::memory_order_acquire)) return;
    auto* bus = gbarecomp::active_bus();
    if (!bus || !bus->rom_ptr()) return;
    const std::uint8_t* rom = bus->rom_ptr();
    const std::size_t size = bus->rom_size();
    auto rr16 = [&](std::uint32_t a) -> unsigned {
        const std::size_t o = a - 0x08000000u;
        return o + 1 < size ? rom[o] | (rom[o + 1] << 8) : 0xFFFFu;
    };
    auto rr32 = [&](std::uint32_t a) -> std::uint32_t { return rr16(a) | (std::uint32_t(rr16(a + 2)) << 16); };
    g_names.items.clear();
    // (each table starts with a 4-byte header: u16 characters per name, ...)
    for (int i = 0; i < 256; ++i) g_names.items.push_back(decode(rom, size, kItemNames + 4u + 44u * unsigned(i), 22));
    for (int c = 1; c <= kMaxChar; ++c) g_names.chars[c] = decode(rom, size, kCharNames + 4u + 18u * unsigned(c), 9);
    // The first door of every room a door leads to (553 rooms).
    const std::uint32_t t = kDoors + rr32(kDoors + 4);
    const std::uint32_t n = (rr32(kDoors + 8) - rr32(kDoors + 4)) / 8u;
    std::vector<int> first(1000, -1);
    for (std::uint32_t i = 0; i < n && i < 4096; ++i) {
        const unsigned room = rr16(t + 8u * i + 4);
        if (room < first.size() && first[room] < 0) first[room] = int(i);
    }
    g_names.rooms.clear();
    for (int r = 1; r < int(first.size()); ++r) {   // (room 0: no place of the game)
        if (first[std::size_t(r)] < 0) continue;
        const unsigned off = rr16(kRoomNames + 2u * unsigned(r));
        std::string name = off < 0x4000 ? decode(rom, size, kRoomStrings + off, 60) : std::string();
        char label[160];
        std::snprintf(label, sizeof(label), "%03d  %s", r, name.empty() ? "(sem nome)" : name.c_str());
        g_names.rooms.emplace_back(first[std::size_t(r)], label);
    }
    g_names_built.store(true, std::memory_order_release);
}

// Party slot (gSave order) of a character, -1 when not in the party.
int party_slot(int c) {
    for (int k = 0; k < 5; ++k)
        if (int(r8(kSave + unsigned(k))) == c) return k;
    return -1;
}

// HP / PP in the field: CharStats and the slot's meter (else the meter rolls
// the value back within a frame).
void write_meter(std::uint32_t meter, int v) {
    v = std::clamp(v, 0, 999);
    w8(meter + 0, unsigned(v / 100 % 10));
    w8(meter + 1, unsigned(v / 10 % 10));
    w8(meter + 2, unsigned(v % 10));
    w8(meter + 3, 0); w8(meter + 4, 0); w8(meter + 5, 0);
    w16(meter + 6, unsigned(v)); w16(meter + 8, unsigned(v)); w16(meter + 10, unsigned(v));
}
void set_hp(int c, int v) {
    const std::uint32_t base = kCharStats + kCharStride * unsigned(c);
    w32(base + 0x18, std::uint32_t(v));
    const int k = party_slot(c);
    if (k >= 0) write_meter(kHpMeters + 12u * unsigned(k), v);
}
void set_pp(int c, int v) {
    const std::uint32_t base = kCharStats + kCharStride * unsigned(c);
    w16(base + 0x1C, unsigned(v));
    const int k = party_slot(c);
    if (k >= 0) write_meter(kPpMeters + 12u * unsigned(k), v);
}

// Field: keep HP / PP at max for living party members (god / pp), or once
// (refill). An unconscious member stays as it is.
void field_refill(bool hp, bool pp) {
    for (int k = 0; k < 5; ++k) {
        const int c = int(r8(kSave + unsigned(k)));
        if (c <= 0 || c > kMaxChar) continue;
        const std::uint32_t base = kCharStats + kCharStride * unsigned(c);
        const int cur = int(r32(base + 0x18)), mx = int(r32(base + 0x20));
        if (cur <= 0 || mx <= 0 || mx > 999) continue;
        const std::uint32_t hm = kHpMeters + 12u * unsigned(k), pm = kPpMeters + 12u * unsigned(k);
        if (hp && (cur != mx || int(r16(hm + 8)) != mx || int(r16(hm + 10)) != mx)) set_hp(c, mx);
        const int pcur = std::int16_t(r16(base + 0x1C)), pmx = std::int16_t(r16(base + 0x24));
        if (pp && pmx > 0 && pmx <= 999 && (pcur != pmx || int(r16(pm + 8)) != pmx || int(r16(pm + 10)) != pmx))
            set_pp(c, pmx);
    }
}

// Battle units, each pointer checked by its signature.
template <typename F>
void each_unit(std::uint32_t info, std::uint32_t size_off, F&& f) {
    if (!in_ewram(info, 0x80)) return;
    const std::uint32_t n = r32(info + size_off), data = r32(info + size_off + 4);
    if (n > 8 || !in_ewram(data, 4 * 8)) return;
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t u = r32(data + 4 * k);
        if (in_ewram(u, 0x170)) f(u);
    }
}
void set_meter16(std::uint32_t meter, int v) {
    const std::uint32_t x = std::uint32_t(v) << 16;
    w32(meter + 0x20, x); w32(meter + 0x24, x); w32(meter + 0x28, x);
}
bool meter_plausible(std::uint32_t meter) {
    return (r32(meter + 0x20) >> 16) <= 999 && (r32(meter + 0x28) >> 16) <= 999;
}
void battle_tick(bool refill) {
    const std::uint32_t b = r32(kBattle);
    if (!in_ewram(b, 0x60)) return;
    if (g_opt.ohko.load()) {
        each_unit(r32(b + 0x54), 0x74, [](std::uint32_t m) {
            if (r32(m + 0xFC) != kMonsterData + 0x90u * r16(m + 0xFA)) return;
            if (r32(m + 0x2C) > 1) w32(m + 0x2C, 1);
        });
    }
    const bool god = g_opt.god.load() || refill, pp = g_opt.pp.load() || refill;
    if (!god && !pp) return;
    each_unit(r32(b + 0x4C), 0x60, [&](std::uint32_t p) {
        const std::uint32_t cs = r32(p + 0xFC);
        if (cs < kCharStats + kCharStride || cs > kCharStats + kCharStride * kMaxChar || (cs - kCharStats) % kCharStride) return;
        const std::uint32_t hpm = p + 0x104, ppm = p + 0x138;
        if (!meter_plausible(hpm)) return;
        const std::uint32_t hp = r32(p + 0x2C), mx = r32(p + 0x30);
        const std::uint32_t cur = r32(hpm + 0x20) >> 16;
        if (mx == 0 || mx > 999 || (hp == 0 && cur == 0)) return;   // an unconscious member stays so
        if (god && (hp != mx || cur != mx || (r32(hpm + 0x28) >> 16) != mx)) {
            w32(p + 0x2C, mx);
            set_meter16(hpm, int(mx));
        }
        const int pcur = std::int16_t(r16(p + 0x34)), pmx = std::int16_t(r16(p + 0x36));
        if (pp && pmx > 0 && pmx <= 999 && meter_plausible(ppm) &&
            (pcur != pmx || int(r32(ppm + 0x20) >> 16) != pmx || int(r32(ppm + 0x28) >> 16) != pmx)) {
            w16(p + 0x34, unsigned(pmx));
            set_meter16(ppm, pmx);
        }
    });
}

// gGame+8: collision (bit 0) and encounters (bit 2). Written only while an
// option is on, and once more to put the game's value back after one was.
bool g_flags_touched = false;
void flags_tick() {
    const unsigned b = r8(kFlags);
    if (b == 0) return;   // not initialised yet
    const bool nc = g_opt.noclip.load(), nb = g_opt.nobattle.load();
    const unsigned want = (b & ~0x05u) | (nc ? 0u : 1u) | (nb ? 0u : 4u);
    if (want != b && (nc || nb || g_flags_touched)) w8(kFlags, want);
    g_flags_touched = nc || nb;
}

// Teleport: a script run as the main logic thread at field control.
struct Warp {
    int stage = 0;          // 0 idle, 1 waiting for field control, 2 running
    bool by_room = false;
    int door = 0, room = 0, x = 0, y = 0;
    int timer = 0;
    unsigned room_before = 0;
    std::uint8_t saved[64] = {};
    std::uint64_t gen = 0;
    std::string label;
};
Warp g_warp;

std::uint32_t push_word(int v) { return (std::uint32_t(v) & 0xFFFFFFu) << 8 | 1u; }
std::uint32_t cmd_word(unsigned c) { return (c << 16) | 4u; }

void warp_tick() {
    if (g_warp.stage == 1) {
        if (++g_warp.timer > 60 * 60) {
            gbarecomp::runtime_post_notice("Teletransporte cancelado (o jogo não voltou ao mapa)", 3.0f);
            g_warp.stage = 0;
            return;
        }
        if (!field_ready()) return;
        for (unsigned i = 0; i < 64; ++i) g_warp.saved[i] = std::uint8_t(r8(kScratch + i));
        bool zero = true;
        for (unsigned i = 0; i < 64; ++i) zero = zero && g_warp.saved[i] == 0;
        if (!zero) {
            gbarecomp::runtime_post_notice("Teletransporte indisponível aqui", 3.0f);
            g_warp.stage = 0;
            return;
        }
        std::vector<std::uint32_t> words;
        if (g_warp.by_room) {
            words = {push_word(g_warp.room), push_word(g_warp.x), push_word(g_warp.y), push_word(-1), cmd_word(0x3C)};
        } else {
            words = {push_word(g_warp.door), cmd_word(0x3D)};
        }
        words.insert(words.end(), {push_word(-1), push_word(-1), cmd_word(0x82), cmd_word(0x08), 9u, 9u, 9u, 9u});
        if (words.size() > 16) { g_warp.stage = 0; return; }
        for (std::size_t i = 0; i < words.size(); ++i) w32(kScratch + 4u * unsigned(i), words[i]);
        g_warp.room_before = r16(kRoom);
        w32(kGame + 0x84B8, kScratch);
        w16(kGame + 0x9476, 0); w16(kGame + 0x9478, 0); w16(kGame + 0x947A, 0);
        w32(kGame + 0x84BC, 0);
        w16(kGame + 0x947C, 0xFFFF); w16(kGame + 0x947E, 0xFFFF);
        w8(kGame + 0x9480, r8(kGame + 0x9480) & 0x8F);
        w8(kGame, 1);
        w8(kGame + 0x8494, 0xC1);
        w16(kGame + 0x845A, 5);
        w32(kGame + 0x8484, 1);
        g_warp.stage = 2;
        g_warp.timer = 0;
        g_warp.gen = gbarecomp::runtime_restore_generation();
        std::fprintf(stderr, "[m3-debug] teleport: %s\n", g_warp.label.c_str());
        return;
    }
    if (g_warp.stage == 2) {
        if (gbarecomp::runtime_restore_generation() != g_warp.gen) { g_warp.stage = 0; return; }   // a state was loaded
        ++g_warp.timer;
        const bool arrived = r16(kRoom) != g_warp.room_before || (g_warp.by_room && int(r16(kRoom)) == g_warp.room);
        if ((arrived && field_ready()) || g_warp.timer > 600) {
            for (unsigned i = 0; i < 64; ++i) w8(kScratch + i, g_warp.saved[i]);
            if (g_warp.timer > 600) gbarecomp::runtime_post_notice("O teletransporte falhou", 3.0f);
            else gbarecomp::runtime_post_notice("Teletransporte concluído: " + g_warp.label, 2.5f);
            std::fprintf(stderr, "[m3-debug] teleport %s: room %u after %d frames\n", g_warp.timer > 600 ? "failed" : "done",
                         r16(kRoom), g_warp.timer);
            g_warp.stage = 0;
        }
    }
}

// (round 34; the user) The party: the game's own
// script commands 0x1E party_add(id) / 0x1F party_remove(id) (script.cpp;
// sub_080296E4 / sub_08029B18 keep gSave.party, the mirror list, the counts,
// the field objects, meters, PSI flags and sprite VRAM together), run as an
// injected script like the warp, at most 6 per script (64-byte scratch),
// ended by END at field control. remove packs the list; add appends; the last
// member is never removed.
struct PartyJob {
    int stage = 0;   // 0 idle, 1 waiting for field control, 2 a script running
    std::vector<std::vector<std::uint32_t>> scripts;
    std::size_t next = 0;
    int timer = 0, wait = 0;
    std::uint8_t saved[64] = {};
    std::uint64_t gen = 0;
    std::vector<int> target;
    bool battle = false;   // (tests) a battle script: waits for the field again however long it lasts
};
PartyJob g_party;

bool fighter_id(int c) { return (c >= 1 && c <= 6) || c == 13; }

// The add / remove steps that turn list p into list d (false = remove).
std::vector<std::pair<bool, int>> party_ops(std::vector<int> p, const std::vector<int>& d) {
    std::vector<std::pair<bool, int>> ops;
    auto has = [](const std::vector<int>& v, int id) { return std::find(v.begin(), v.end(), id) != v.end(); };
    auto rem = [&](int id) {
        ops.push_back({false, id});
        p.erase(std::find(p.begin(), p.end(), id));
    };
    auto add = [&](int id) {
        if (has(p, id) || p.size() >= 5) return;
        ops.push_back({true, id});
        p.push_back(id);
    };
    if (d.empty()) return ops;
    // members that go: from the last (one always stays: the new leader comes first)
    {
        const std::vector<int> before = p;
        for (auto it = before.rbegin(); it != before.rend(); ++it) {
            if (has(d, *it)) continue;
            if (p.size() == 1) add(d[0]);
            rem(*it);
        }
    }
    // the leader
    if (p.empty() || p[0] != d[0]) {
        if (has(p, d[0])) {
            while (p[0] != d[0]) rem(p[0]);
        } else {
            const std::vector<int> before = p;
            add(d[0]);
            for (int id : before) rem(id);
        }
    }
    // the rest in order
    std::size_t k = 0;
    while (k < p.size() && k < d.size() && p[k] == d[k]) ++k;
    while (p.size() > k) rem(p.back());
    for (std::size_t i = k; i < d.size(); ++i) add(d[i]);
    if (p != d) ops.clear();   // (not reachable that way: nothing done)
    return ops;
}

void party_inject(const std::vector<std::uint32_t>& words) {
    for (std::size_t i = 0; i < words.size(); ++i) w32(kScratch + 4u * unsigned(i), words[i]);
    w32(kGame + 0x84B8, kScratch);
    w16(kGame + 0x9476, 0); w16(kGame + 0x9478, 0); w16(kGame + 0x947A, 0);
    w32(kGame + 0x84BC, 0);
    w16(kGame + 0x947C, 0xFFFF); w16(kGame + 0x947E, 0xFFFF);
    w8(kGame + 0x9480, r8(kGame + 0x9480) & 0x8F);
    w8(kGame, 1);
    w8(kGame + 0x8494, 0xC1);
    w16(kGame + 0x845A, 5);
    w32(kGame + 0x8484, 1);
}

std::vector<int> current_party() {
    std::vector<int> p;
    for (int k = 0; k < 5; ++k) {
        const int c = int(r8(kSave + unsigned(k)));
        if (c > 0 && c <= 15) p.push_back(c);
    }
    return p;
}

void party_tick() {
    if (g_party.stage == 1) {
        if (++g_party.timer > 60 * 60) {
            gbarecomp::runtime_post_notice("Troca de grupo cancelada (o jogo não voltou ao mapa)", 3.0f);
            g_party.stage = 0;
            return;
        }
        if (!field_ready() || g_warp.stage != 0 || r8(kGame + 0x829B) != 0) return;
        for (unsigned i = 0; i < 64; ++i) g_party.saved[i] = std::uint8_t(r8(kScratch + i));
        bool zero = true;
        for (unsigned i = 0; i < 64; ++i) zero = zero && g_party.saved[i] == 0;
        if (!zero) {
            gbarecomp::runtime_post_notice("Troca de grupo indisponível aqui", 3.0f);
            g_party.stage = 0;
            return;
        }
        party_inject(g_party.scripts[g_party.next]);
        g_party.stage = 2;
        g_party.wait = 0;
        g_party.gen = gbarecomp::runtime_restore_generation();
        return;
    }
    if (g_party.stage == 2) {
        if (gbarecomp::runtime_restore_generation() != g_party.gen) { g_party.stage = 0; return; }   // a state was loaded
        ++g_party.wait;
        const bool back = g_party.wait >= 3 && field_ready();
        if (!back && g_party.wait <= (g_party.battle ? 60 * 600 : 600)) return;
        if (g_party.battle) {
            for (unsigned i = 0; i < 64; ++i) w8(kScratch + i, g_party.saved[i]);
            std::fprintf(stderr, "[m3-debug] test battle: %s after %d frames\n", back ? "back on the map" : "no return",
                         g_party.wait);
            g_party.stage = 0;
            return;
        }
        for (unsigned i = 0; i < 64; ++i) w8(kScratch + i, g_party.saved[i]);
        if (!back) {
            gbarecomp::runtime_post_notice("A troca de grupo falhou", 3.0f);
            std::fprintf(stderr, "[m3-debug] party change: script %zu did not return to the map\n", g_party.next);
            g_party.stage = 0;
            return;
        }
        if (++g_party.next < g_party.scripts.size()) {
            g_party.stage = 1;
            g_party.timer = 0;
            return;
        }
        const std::vector<int> now = current_party();
        const bool ok = now == g_party.target;
        std::string names;
        std::fprintf(stderr, "[m3-debug] party change %s:", ok ? "done" : "FAILED");
        for (int c : now) std::fprintf(stderr, " %d", c);
        std::fprintf(stderr, " (after %zu scripts)\n", g_party.scripts.size());
        gbarecomp::runtime_post_notice(ok ? "Grupo alterado" : "O grupo não ficou como pedido", 2.5f);
        g_party.stage = 0;
    }
}

std::uint32_t xp_for_level(int c, int level) {
    for (unsigned rec = 0; rec < 16; ++rec) {
        const std::uint32_t a = kExpTable + 400u * rec;
        if (int(r32(a)) != c) continue;
        std::uint32_t sum = 0;
        for (int i = 0; i < std::min(level, 99); ++i) sum += r32(a + 4 + 4u * unsigned(i));
        return sum;
    }
    return 0;
}

// One request; false = keep it for a later frame.
bool run_request(const Request& q, bool& refill_battle) {
    const unsigned eng = r8(kEngineMode);
    switch (q.kind) {
    case Req::Refill:
        if (eng == 8) { refill_battle = true; gbarecomp::runtime_post_notice("HP e PP recuperados", 2.0f); return true; }
        if (eng > 7) return false;
        field_refill(true, true);
        gbarecomp::runtime_post_notice("HP e PP recuperados", 2.0f);
        return true;
    case Req::WarpDoor:
    case Req::WarpRoom:
        if (g_warp.stage != 0) return true;   // one at a time
        g_warp = Warp{};
        g_warp.stage = 1;
        g_warp.by_room = q.kind == Req::WarpRoom;
        g_warp.door = q.a; g_warp.room = q.a; g_warp.x = q.b; g_warp.y = q.c;
        if (q.kind == Req::WarpDoor) {
            g_warp.label = q.a == kDebugRoomDoor ? std::string("Sala de testes") : std::string();
            if (g_warp.label.empty() && g_names_built.load())
                for (const auto& r : g_names.rooms)
                    if (r.first == q.a) { g_warp.label = r.second; break; }
        } else {
            g_warp.label = "sala " + std::to_string(q.a);
        }
        if (g_warp.label.empty()) g_warp.label = "porta " + std::to_string(q.a);
        gbarecomp::runtime_post_notice("Teletransportando: " + g_warp.label, 2.0f);
        return true;
    case Req::SetStat: {
        if (eng > 7) return false;
        const int c = q.a;
        if (c <= 0 || c > kMaxChar) return true;
        const std::uint32_t base = kCharStats + kCharStride * unsigned(c);
        const int v = q.c;
        switch (q.b) {
        case kLevel: w8(base + 0x12, unsigned(std::clamp(v, 1, 99))); break;
        case kHp: set_hp(c, std::clamp(v, 0, int(r32(base + 0x20)))); break;
        case kMaxHp: {
            const int mx = std::clamp(v, 1, 999);
            w32(base + 0x20, std::uint32_t(mx));
            if (int(r32(base + 0x18)) > mx) set_hp(c, mx);
            break;
        }
        case kPp: set_pp(c, std::clamp(v, 0, int(std::int16_t(r16(base + 0x24))))); break;
        case kMaxPp: {
            const int mx = std::clamp(v, 0, 999);
            w16(base + 0x24, unsigned(mx));
            if (int(std::int16_t(r16(base + 0x1C))) > mx) set_pp(c, mx);
            break;
        }
        default:
            if (q.b >= kOffense && q.b <= kKindness) w8(base + 0x28 + unsigned(q.b - kOffense), unsigned(std::clamp(v, 0, 255)));
            break;
        }
        return true;
    }
    case Req::XpToLevel: {
        if (eng > 7) return false;
        const int c = q.a;
        if (c <= 0 || c > kMaxChar) return true;
        const std::uint32_t base = kCharStats + kCharStride * unsigned(c);
        const std::uint32_t xp = xp_for_level(c, q.b);
        if (xp > r32(base + 0x14)) {
            w32(base + 0x14, xp);
            gbarecomp::runtime_post_notice("XP aplicada: o personagem sobe de nível na próxima vitória", 3.0f);
        }
        return true;
    }
    case Req::Money:
        if (eng > 7) return false;
        w32(kSave + 0x08, std::uint32_t(std::clamp(q.a, 0, 999999)));
        w32(kSave + 0x0C, std::uint32_t(std::clamp(q.b, 0, 999999)));
        gbarecomp::runtime_post_notice("Dinheiro alterado", 2.0f);
        return true;
    case Req::GiveItem: {
        if (eng > 7) return false;
        const int c = q.a, item = q.b;
        if (c <= 0 || c > kMaxChar || item <= 0 || item > 255) return true;
        const std::uint32_t inv = kCharStats + kCharStride * unsigned(c) + 0x3C;
        for (unsigned i = 0; i < 16; ++i) {
            if (r8(inv + i) == 0) {
                w8(inv + i, unsigned(item));
                std::string name = g_names_built.load() ? g_names.items[std::size_t(item)] : std::string();
                gbarecomp::runtime_post_notice("Item entregue: " + name, 2.0f);
                return true;
            }
        }
        gbarecomp::runtime_post_notice("Inventário cheio", 2.5f);
        return true;
    }
    case Req::Battle: {
        // (tests only: MOTHER3_DBG_BATTLE=group) cmd 0x8C init_battle(group)
        if (g_party.stage != 0) return true;
        g_party = PartyJob{};
        g_party.battle = true;
        g_party.scripts.push_back({push_word(q.a), cmd_word(0x8C), 9u, 9u, 9u, 9u});
        g_party.stage = 1;
        std::fprintf(stderr, "[m3-debug] test battle: group %d\n", q.a);
        return true;
    }
    case Req::PartySet: {
        if (g_party.stage != 0) return true;   // one at a time
        std::vector<int> d;
        for (int k = 0; k < 5; ++k) {
            const int c = k < 4 ? (q.a >> (8 * k)) & 0xFF : q.b & 0xFF;
            if (c >= 1 && c <= 13 && std::find(d.begin(), d.end(), c) == d.end()) d.push_back(c);
            else if (c != 0) return true;
        }
        if (d.empty() || std::none_of(d.begin(), d.end(), fighter_id)) return true;
        const auto ops = party_ops(current_party(), d);
        if (ops.empty()) {
            if (current_party() != d) gbarecomp::runtime_post_notice("Não foi possível montar esse grupo", 3.0f);
            return true;
        }
        g_party = PartyJob{};
        g_party.target = d;
        for (std::size_t i = 0; i < ops.size(); i += 6) {
            std::vector<std::uint32_t> words;
            for (std::size_t j = i; j < ops.size() && j < i + 6; ++j) {
                words.push_back(push_word(ops[j].second));
                words.push_back(cmd_word(ops[j].first ? 0x1Eu : 0x1Fu));
            }
            words.insert(words.end(), {9u, 9u, 9u, 9u});
            g_party.scripts.push_back(std::move(words));
        }
        g_party.stage = 1;
        std::fprintf(stderr, "[m3-debug] party change: %zu steps in %zu scripts\n", ops.size(), g_party.scripts.size());
        return true;
    }
    }
    return true;
}

Snapshot take_snapshot() {
    Snapshot s;
    s.valid = true;
    const unsigned eng = r8(kEngineMode);
    s.in_battle = eng == 8;
    s.field_ready = field_ready();
    s.warping = g_warp.stage != 0;
    s.party_busy = g_party.stage != 0;
    s.party_locked = r8(kGame + 0x829B) != 0;
    s.room = int(r16(kRoom));
    for (int k = 0; k < 5; ++k) {
        const int c = int(r8(kSave + unsigned(k)));
        if (c <= 0 || c > kMaxChar) continue;
        CharSnap& cs = s.party[s.party_n++];
        const std::uint32_t base = kCharStats + kCharStride * unsigned(c);
        cs.id = c;
        cs.v[kLevel] = int(r8(base + 0x12));
        cs.xp = r32(base + 0x14);
        cs.v[kHp] = int(r32(base + 0x18));
        cs.v[kMaxHp] = int(r32(base + 0x20));
        cs.v[kPp] = std::int16_t(r16(base + 0x1C));
        cs.v[kMaxPp] = std::int16_t(r16(base + 0x24));
        for (int i = 0; i < 5; ++i) cs.v[kOffense + i] = int(r8(base + 0x28 + unsigned(i)));
        for (unsigned i = 0; i < 16; ++i) cs.items += r8(base + 0x3C + i) != 0;
    }
    s.pocket = r32(kSave + 0x08);
    s.bank = r32(kSave + 0x0C);
    // (round 36) Each character's field sprite as the game uses it now (it
    // follows the story: child / teen / pajama Lucas...). A character whose
    // stats are still empty shows its usual sprite.
    static const int kUsualSprite[14] = {0, 1, 4, 15, 12, 9, 18, 14, 32, 116, 180, 88, 17, 6};
    for (int c = 1; c <= kMaxChar; ++c) {
        int spr = int(r8(kCharStats + kCharStride * unsigned(c) + 1));
        if (spr == 0 && c < 14) spr = kUsualSprite[c];
        s.sprite_of[c] = spr;
    }
    std::lock_guard<std::mutex> lock(g_mu);
    g_snap = s;
    return s;
}

// Decodes the snapshot's sprites not decoded yet (each once).
void decode_sprites(const Snapshot& s) {
    std::vector<std::pair<int, int>> todo;   // (sprite, character)
    {
        std::lock_guard<std::mutex> lock(g_sprite_mu);
        for (int c = 1; c <= kMaxChar; ++c) {
            const int id = s.sprite_of[c];
            if (id > 0 && !g_sprites.count(id)) todo.emplace_back(id, c);
        }
    }
    if (todo.empty()) return;
    auto* bus = gbarecomp::active_bus();
    if (!bus || !bus->rom_ptr()) return;
    for (const auto& [id, c] : todo) {
        {
            std::lock_guard<std::mutex> lock(g_sprite_mu);
            if (g_sprites.count(id)) continue;   // (two characters with one sprite)
        }
        std::shared_ptr<SpriteImg> img = std::make_shared<SpriteImg>();
        std::vector<romsprite::Frame> frames;
        bool ok = romsprite::decode_frames(bus->rom_ptr(), bus->rom_size(), unsigned(id), 1, &frames) == 1 &&
                  romsprite::field_palette(bus->rom_ptr(), bus->rom_size(), unsigned(id), img->pal);
        if (ok) {
            img->frame = std::move(frames[0]);
            const romsprite::Frame& f = img->frame;
            img->x0 = f.w; img->y0 = f.h; img->x1 = 0; img->y1 = 0;
            for (int y = 0; y < f.h; ++y)
                for (int x = 0; x < f.w; ++x)
                    if (f.at(x, y)) {
                        img->x0 = std::min(img->x0, x); img->y0 = std::min(img->y0, y);
                        img->x1 = std::max(img->x1, x + 1); img->y1 = std::max(img->y1, y + 1);
                    }
            ok = img->x1 > img->x0 && img->y1 > img->y0;
        }
        if (!ok) std::fprintf(stderr, "[m3-debug] sprite %d (character %d) not decoded\n", id, c);
        std::lock_guard<std::mutex> lock(g_sprite_mu);
        g_sprites[id] = ok ? std::shared_ptr<const SpriteImg>(std::move(img)) : nullptr;
    }
}

void push_request(const Request& q) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_queue.size() < 64) g_queue.push_back(q);
}

bool any_option() {
    return g_opt.ohko.load() || g_opt.god.load() || g_opt.pp.load() || g_opt.nobattle.load() || g_opt.noclip.load();
}

}  // namespace

const char* unlock() {
    if (!g_enabled) return "";
    g_unlocked = true;
    g_title[0] = 'D';
    return "Menu Depuração liberado";
}

void enable(const char* rom_sha1) {
    if (!rom_sha1) return;
    std::string sha(rom_sha1);
    for (char& ch : sha) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (sha != kPtbrSha1) return;
    g_enabled = true;
#if GBARECOMP_TEST_TOOLS
    // Tests: the menu, options on from the start, a warp, a refill.
    if (const char* e = std::getenv("MOTHER3_DEBUG_MENU"); e && *e == '1') unlock();
    if (const char* e = std::getenv("MOTHER3_DBG"); e && *e) {
        const std::string s = std::string(",") + e + ",";
        g_opt.ohko = s.find(",ohko,") != std::string::npos;
        g_opt.god = s.find(",god,") != std::string::npos;
        g_opt.pp = s.find(",pp,") != std::string::npos;
        g_opt.nobattle = s.find(",nobattle,") != std::string::npos;
        g_opt.noclip = s.find(",noclip,") != std::string::npos;
        std::fprintf(stderr, "[m3-debug] options from MOTHER3_DBG: %s\n", e);
    }
    if (const char* e = std::getenv("MOTHER3_DBG_WARP"); e && *e) {
        Request q;
        int a = 0, b = 0, c = 0;
        if (std::sscanf(e, "door:%d", &a) == 1) { q.kind = Req::WarpDoor; q.a = a; g_env_requests.push_back(q); }
        else if (std::sscanf(e, "room:%d:%d:%d", &a, &b, &c) == 3) { q.kind = Req::WarpRoom; q.a = a; q.b = b; q.c = c; g_env_requests.push_back(q); }
    }
    if (const char* e = std::getenv("MOTHER3_DBG_REFILL"); e && *e == '1') g_env_requests.push_back(Request{Req::Refill});
    if (const char* e = std::getenv("MOTHER3_DBG_BATTLE"); e && *e) {   // (tests) start battle group N
        Request q{Req::Battle};
        q.a = std::atoi(e);
        g_env_requests.push_back(q);
    }
    if (const char* e = std::getenv("MOTHER3_DBG_PARTY"); e && *e) {   // "2/4/3" (or 2,4,3): the party to make (tests)
        Request q{Req::PartySet};
        std::string list(e);
        for (char& ch : list) if (ch == '/' || ch == ':') ch = ',';
        int ids[5] = {}, n = std::sscanf(list.c_str(), "%d,%d,%d,%d,%d", &ids[0], &ids[1], &ids[2], &ids[3], &ids[4]);
        for (int k = 0; k < n && k < 4; ++k) q.a |= (ids[k] & 0xFF) << (8 * k);
        if (n == 5) q.b = ids[4] & 0xFF;
        g_env_requests.push_back(q);
    }
    if (any_option() || !g_env_requests.empty()) unlock();
#endif
}

bool enabled() { return g_enabled; }
bool active() { return g_enabled && any_option(); }

void frame_tick() {
    if (!g_enabled || !g_unlocked.load(std::memory_order_relaxed)) return;
    auto* bus = gbarecomp::active_bus();
    if (!bus || !bus->ewram_ptr()) return;
    build_names();
    saveslots::set_autosave_suspended(any_option());
    if (!g_env_requests.empty() && gbarecomp::runtime_restore_generation() != g_env_gen) {
        g_env_gen = gbarecomp::runtime_restore_generation();
        g_warp.stage = 0;   // (a warp of the replaced machine)
        g_party.stage = 0;
        std::lock_guard<std::mutex> lock(g_mu);
        g_queue.insert(g_queue.end(), g_env_requests.begin(), g_env_requests.end());
    }
    std::vector<Request> queue;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        queue.swap(g_queue);
    }
    bool refill_battle = false;
    std::vector<Request> keep;
    for (const Request& q : queue)
        if (!run_request(q, refill_battle)) keep.push_back(q);
    if (!keep.empty()) {
        std::lock_guard<std::mutex> lock(g_mu);
        g_queue.insert(g_queue.begin(), keep.begin(), keep.end());
    }
    warp_tick();
    party_tick();
    const unsigned eng = r8(kEngineMode);
    if (eng == 8) {
        battle_tick(refill_battle);
    } else if (eng <= 7) {
        flags_tick();
        if (g_opt.god.load() || g_opt.pp.load()) field_refill(g_opt.god.load(), g_opt.pp.load());
    }
    decode_sprites(take_snapshot());
}

#if defined(GBARECOMP_RUNTIME_UI)
namespace {

void help(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void toggle(const char* label, std::atomic<bool>& opt, const char* tip) {
    const bool on = opt.load();
    if (ImGui::MenuItem(label, nullptr, on)) opt = !on;
    help(tip);
}

bool g_editor_open = false;
int g_editor_char = 0;     // party index shown in the editor
char g_room_filter[48] = "";
char g_item_filter[48] = "";
int g_give_char = 0;       // party index
int g_money[2] = {-1, -1};

bool contains_ci(const std::string& hay, const char* needle) {
    if (!needle || !*needle) return true;
    std::string h = hay, n = needle;
    for (char& ch : h) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    for (char& ch : n) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return h.find(n) != std::string::npos;
}

Snapshot snapshot() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_snap;
}

const char* char_name(int c) {
    if (c > 0 && c <= kMaxChar && g_names_built.load(std::memory_order_acquire) && !g_names.chars[c].empty())
        return g_names.chars[c].c_str();
    return "?";
}

// A list row "number  name", the numbers right-aligned in one column (the
// menu font's digits are not all one width, so "%3d" does not line up).
bool numbered_row(int number, bool zero_pad, const char* name, ImGuiSelectableFlags flags) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool hit = ImGui::Selectable("##row", false, flags);
    char num[12];
    std::snprintf(num, sizeof(num), zero_pad ? "%03d" : "%d", number);
    float digit_w = 0.0f;
    for (const char* d : {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"})
        digit_w = std::max(digit_w, ImGui::CalcTextSize(d).x);
    const float col_w = 3.0f * digit_w;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);
    dl->AddText(ImVec2(p.x + col_w - ImGui::CalcTextSize(num).x, p.y), col, num);
    dl->AddText(ImVec2(p.x + col_w + std::round(ImGui::GetFontSize() * 0.5f), p.y), col, name);
    return hit;
}

std::shared_ptr<const SpriteImg> find_sprite(int id) {
    std::lock_guard<std::mutex> lock(g_sprite_mu);
    const auto it = g_sprites.find(id);
    return it == g_sprites.end() ? nullptr : it->second;
}

// (round 36, the user's sketch) A black square with the character's own field
// sprite standing on its floor, centred in an area_w-wide space; `number` > 0
// in its top-left corner. Each sprite pixel is a k x k block (no texture: one
// rectangle per run of one colour).
void sprite_square(int sprite, float side, int number, float area_w) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(area_w, side));
    const ImVec2 p0(std::floor(at.x + (area_w - side) * 0.5f), std::floor(at.y));
    const ImVec2 p1(p0.x + side, p0.y + side);
    dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 255));
    dl->AddRect(p0, p1, ImGui::GetColorU32(ImGuiCol_Border));
    const float u = std::max(1.0f, std::round(ImGui::GetFontSize() / 11.0f));
    if (number > 0) {
        char t[4];
        std::snprintf(t, sizeof(t), "%d", number);
        dl->AddText(ImVec2(p0.x + 2.0f * u, p0.y + u), ImGui::GetColorU32(ImGuiCol_TextDisabled), t);
    }
    const std::shared_ptr<const SpriteImg> img = sprite > 0 ? find_sprite(sprite) : nullptr;
    if (!img) return;
    const romsprite::Frame& f = img->frame;
    const int iw = img->x1 - img->x0, ih = img->y1 - img->y0;
    float k = std::floor(side / 32.0f);
    while (k > 1.0f && (float(iw) * k > side - 4.0f * u || float(ih) * k > side - 4.0f * u)) k -= 1.0f;
    k = std::max(1.0f, k);
    const float x0 = p0.x + std::floor((side - float(iw) * k) * 0.5f);
    const float floor_y = p1.y - std::floor((side - 29.0f * k) * 0.5f);   // (the tallest stands 29 px)
    const float y0 = std::max(p0.y + u, floor_y - float(ih) * k);
    auto col = [&](unsigned ci) {
        const unsigned c = img->pal[ci & 15];
        const unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        return IM_COL32((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2), 255);
    };
    for (int y = img->y0; y < img->y1; ++y)
        for (int x = img->x0; x < img->x1;) {
            const unsigned ci = f.at(x, y);
            if (!ci) { ++x; continue; }
            int e = x + 1;
            while (e < img->x1 && f.at(e, y) == ci) ++e;
            dl->AddRectFilled(ImVec2(x0 + float(x - img->x0) * k, y0 + float(y - img->y0) * k),
                              ImVec2(x0 + float(e - img->x0) * k, y0 + float(y - img->y0 + 1) * k), col(ci));
            x = e;
        }
}

}  // namespace

const char* menu_title() { return g_title; }

void draw_menu() {
    const Snapshot s = snapshot();
    const float scale = ImGui::GetFontSize() / 13.0f;
    // (round 36) The lists stay inside the window with a big menu font: the
    // bar, the filter box and the popup's padding above and below them.
    const float list_max_h = std::max(ImGui::GetFontSize() * 6.0f,
                                      ImGui::GetIO().DisplaySize.y - 3.0f * ImGui::GetFrameHeightWithSpacing() -
                                          4.0f * ImGui::GetStyle().WindowPadding.y);
    const char* field_only = "Só no mapa, fora de cenas e batalhas.";

    ImGui::SeparatorText("Batalha");
    toggle("Dano infinito", g_opt.ohko,
           "Os inimigos caem com um golpe (o HP deles fica em 1). Lutas que o jogo não deixa vencer continuam assim.");
    toggle("Invencível", g_opt.god,
           "O grupo não perde HP: volta ao máximo logo depois de cada golpe, na batalha e no mapa. Quem já desmaiou "
           "continua desmaiado.");
    toggle("PP infinito", g_opt.pp, "O PP do grupo fica sempre no máximo, na batalha e no mapa.");
    toggle("Sem batalhas", g_opt.nobattle,
           "Encostar em inimigos não começa luta. Pode pular lutas de chefe: desligue perto de chefes.");

    ImGui::SeparatorText("Mapa");
    toggle("Atravessar paredes", g_opt.noclip, "O personagem anda através de paredes e objetos. Desligue para voltar ao normal.");
    const bool can_warp = g_names_built.load(std::memory_order_acquire) && !s.warping;
    if (ImGui::BeginMenu("Teletransportar para a sala", can_warp)) {
        ImGui::SetNextItemWidth(260.0f * scale);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::InputTextWithHint("##room_filter", "Filtrar (número ou nome)", g_room_filter, sizeof(g_room_filter));
        ImGui::BeginChild("##rooms", ImVec2(360.0f * scale, std::min(320.0f * scale, list_max_h)), ImGuiChildFlags_None);
        for (const auto& r : g_names.rooms) {
            if (!contains_ci(r.second, g_room_filter)) continue;
            ImGui::PushID(r.first);
            // (r.second: "NNN  Nome")
            const bool hit = numbered_row(std::atoi(r.second.c_str()), true,
                                          r.second.size() > 5 ? r.second.c_str() + 5 : "", 0);
            ImGui::PopID();
            if (hit) {
                push_request(Request{Req::WarpDoor, r.first});
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndChild();
        ImGui::EndMenu();
    } else {
        help("Vai para a sala escolhida pela primeira porta que leva a ela. Espera o jogo voltar ao mapa (fora de "
             "cenas e batalhas). O lugar fica salvo se o jogo salvar depois.");
    }
    if (ImGui::MenuItem("Ir para a sala de testes do jogo", nullptr, false, !s.warping))
        push_request(Request{Req::WarpDoor, kDebugRoomDoor});
    help("A sala de testes que os criadores do jogo deixaram. Os personagens dela abrem a seleção de "
         "eventos de cada capítulo.");

    ImGui::SeparatorText("Grupo e itens");
    if (ImGui::MenuItem("Recuperar HP e PP de todos")) push_request(Request{Req::Refill});
    help("Enche HP e PP de quem está no grupo, no mapa ou na batalha. Não revive quem desmaiou.");
    if (ImGui::MenuItem("Editar personagens", nullptr, false, s.party_n > 0)) g_editor_open = true;
    help("Quem está no grupo, e nível, HP, PP e atributos de cada um. O que você mudar fica no save.");
    if (ImGui::BeginMenu("Dinheiro (PD)", !s.in_battle)) {
        if (g_money[0] < 0) { g_money[0] = int(s.pocket); g_money[1] = int(s.bank); }
        ImGui::SetNextItemWidth(160.0f * scale);
        ImGui::InputInt("Carteira", &g_money[0], 100, 1000);
        ImGui::SetNextItemWidth(160.0f * scale);
        ImGui::InputInt("Banco", &g_money[1], 100, 1000);
        g_money[0] = std::clamp(g_money[0], 0, 999999);
        g_money[1] = std::clamp(g_money[1], 0, 999999);
        if (ImGui::Button("Aplicar")) push_request(Request{Req::Money, g_money[0], g_money[1]});
        ImGui::SameLine();
        if (ImGui::Button("Ler do jogo")) { g_money[0] = int(s.pocket); g_money[1] = int(s.bank); }
        ImGui::EndMenu();
    } else {
        g_money[0] = g_money[1] = -1;
        help(field_only);
    }
    if (ImGui::BeginMenu("Dar item", s.party_n > 0 && !s.in_battle && g_names_built.load(std::memory_order_acquire))) {
        g_give_char = std::clamp(g_give_char, 0, std::max(0, s.party_n - 1));
        for (int i = 0; i < s.party_n; ++i) {
            if (i) ImGui::SameLine();
            char lab[64];
            std::snprintf(lab, sizeof(lab), "%s (%d/16)", char_name(s.party[i].id), s.party[i].items);
            if (ImGui::RadioButton(lab, g_give_char == i)) g_give_char = i;
        }
        ImGui::SetNextItemWidth(260.0f * scale);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::InputTextWithHint("##item_filter", "Filtrar itens", g_item_filter, sizeof(g_item_filter));
        ImGui::BeginChild("##items", ImVec2(320.0f * scale, std::min(300.0f * scale, list_max_h - ImGui::GetFrameHeightWithSpacing())),
                          ImGuiChildFlags_None);
        for (int i = 1; i < int(g_names.items.size()); ++i) {
            const std::string& n = g_names.items[std::size_t(i)];
            if (n.empty() || !contains_ci(n, g_item_filter)) continue;
            ImGui::PushID(i);
            const bool hit = numbered_row(i, false, n.c_str(), ImGuiSelectableFlags_NoAutoClosePopups);
            ImGui::PopID();
            if (hit && s.party_n > 0) push_request(Request{Req::GiveItem, s.party[g_give_char].id, i});
        }
        ImGui::EndChild();
        ImGui::EndMenu();
    } else {
        help("Coloca o item no primeiro espaço vazio do personagem escolhido. Só no mapa.");
    }

    ImGui::SeparatorText("Geral");
    if (ImGui::MenuItem("Desligar todas as opções", nullptr, false, any_option())) {
        g_opt.ohko = g_opt.god = g_opt.pp = g_opt.nobattle = g_opt.noclip = false;
    }
    help("Volta tudo ao normal. Nenhuma opção de depuração fica ligada depois que o jogo é fechado.");
}

void draw_windows() {
    if (!g_editor_open) return;
    const Snapshot s = snapshot();
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    // (round 36, the user's sketch) Sizes from the font: a 48-font-pixel-unit
    // square (96 px with the 22-px menu font), five columns as wide as the
    // longest name in a combo.
    const float u = std::max(1.0f, std::round(ImGui::GetFontSize() / 11.0f));
    // (with the 1x menu font the user chose, the sprites stay 2x: a 64-px square)
    const float side = u >= 2.0f ? 48.0f * u : 64.0f;
    float name_w = ImGui::CalcTextSize("(vazio)").x;
    for (int c = 1; c <= 13; ++c) name_w = std::max(name_w, ImGui::CalcTextSize(char_name(c)).x);
    const float col_w = std::ceil(std::max(side, name_w + ImGui::GetFrameHeight() + 2.0f * style.FramePadding.x));
    const float gap = std::round(style.ItemSpacing.x * 1.5f);
    const float total_w = 5.0f * col_w + 4.0f * gap;
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::Begin("Editar personagens", &g_editor_open,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + total_w);
    // The party itself: how many and who (round 34). A square per slot with
    // that character's sprite, its combo under it (round 36).
    {
        static int sel[5] = {};
        static bool loaded = false;
        auto read_party = [&] {
            for (int k = 0; k < 5; ++k) sel[k] = k < s.party_n ? s.party[k].id : 0;
            loaded = true;
        };
        if (ImGui::IsWindowAppearing() || !loaded) read_party();
        ImGui::SeparatorText("Grupo");
        for (int k = 0; k < 5; ++k) {
            if (k) ImGui::SameLine(0.0f, gap);
            ImGui::BeginGroup();
            ImGui::PushID(100 + k);
            sprite_square(sel[k] > 0 && sel[k] <= kMaxChar ? s.sprite_of[sel[k]] : 0, side, k + 1, col_w);
            ImGui::SetNextItemWidth(col_w);
            const char* cur = sel[k] ? char_name(sel[k]) : "(vazio)";
            if (ImGui::BeginCombo("##slot", cur)) {
                if (k > 0 && ImGui::Selectable("(vazio)", sel[k] == 0)) {
                    for (int j = k; j < 5; ++j) sel[j] = 0;   // (empties only at the end)
                }
                for (int c = 1; c <= 13; ++c) {
                    bool used = false;
                    for (int j = 0; j < 5; ++j) used = used || (j != k && sel[j] == c);
                    char lab[64];
                    std::snprintf(lab, sizeof(lab), "%s%s", char_name(c), fighter_id(c) ? "" : "  (acompanha, não luta)");
                    if (ImGui::Selectable(lab, sel[k] == c, used ? ImGuiSelectableFlags_Disabled : 0)) {
                        sel[k] = c;
                        for (int j = 0; j < k; ++j)
                            if (sel[j] == 0) { sel[j] = c; sel[k] = 0; break; }   // (no gap before it)
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopID();
            ImGui::EndGroup();
        }
        std::vector<int> want, now;
        for (int k = 0; k < 5; ++k) if (sel[k]) want.push_back(sel[k]);
        for (int i = 0; i < s.party_n; ++i) now.push_back(s.party[i].id);
        const bool has_fighter = std::any_of(want.begin(), want.end(), fighter_id);
        const bool can = s.field_ready && !s.warping && !s.in_battle && !s.party_busy && !s.party_locked &&
                         !want.empty() && has_fighter && want != now;
        // Two wide buttons under the squares.
        const float bw = std::floor((total_w - style.ItemSpacing.x) * 0.5f);
        ImGui::BeginDisabled(!can);
        if (ImGui::Button("Aplicar grupo", ImVec2(bw, 0.0f))) {
            Request q{Req::PartySet};
            for (int k = 0; k < 4; ++k) q.a |= (sel[k] & 0xFF) << (8 * k);
            q.b = sel[4] & 0xFF;
            push_request(q);
        }
        ImGui::EndDisabled();
        help("Troca quem está no grupo usando os comandos do próprio jogo. Só no mapa, fora de cenas e batalhas. "
             "Um grupo diferente do da história pode atrapalhar cenas que esperam certos personagens.");
        ImGui::SameLine();
        if (ImGui::Button("Ler do jogo##party", ImVec2(total_w - bw - style.ItemSpacing.x, 0.0f))) read_party();
        if (s.party_busy) ImGui::TextDisabled("Trocando o grupo...");
        else if (!has_fighter && !want.empty()) ImGui::TextDisabled("O grupo precisa de alguém que lute.");
        else if (s.party_locked) ImGui::TextDisabled("Aqui o grupo não pode ser trocado.");
        ImGui::Spacing();
    }
    // (the user's word for the section)
    ImGui::SeparatorText("Stats");
    if (s.party_n == 0) {
        ImGui::TextDisabled("Ninguém no grupo agora.");
    } else if (ImGui::BeginTabBar("##party")) {
        static const char* kLabels[kStatCount] = {"Nível", "HP", "HP máximo", "PP", "PP máximo",
                                                   "Ataque", "Defesa", "QI", "Velocidade", "Gentileza"};
        float label_w = 0.0f;
        for (int k = kHp; k < kStatCount; ++k) label_w = std::max(label_w, ImGui::CalcTextSize(kLabels[k]).x);
        label_w = std::ceil(label_w + 2.0f * style.ItemSpacing.x);
        for (int i = 0; i < s.party_n; ++i) {
            const CharSnap& c = s.party[i];
            if (!ImGui::BeginTabItem(char_name(c.id))) continue;
            g_editor_char = i;
            const bool editable = !s.in_battle;
            if (!editable) ImGui::TextDisabled("Durante a batalha não é possível editar os personagens.");
            // The character's square, name, and the level typed in a box.
            sprite_square(c.id > 0 && c.id <= kMaxChar ? s.sprite_of[c.id] : 0, side, 0, side);
            ImGui::SameLine(0.0f, gap);
            ImGui::BeginGroup();
            ImGui::Dummy(ImVec2(0.0f, u * 2.0f));
            ImGui::TextUnformatted(char_name(c.id));
            ImGui::Dummy(ImVec2(0.0f, u));
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Nv");
            ImGui::SameLine();
            {
                // (the box keeps what is typed while it is active; the level
                // changes when the box is left or Enter is pressed, so "43"
                // never writes 4 first; Esc restores the level)
                static int nv = 0;
                static int nv_char = -1;
                static bool nv_active = false;
                // (a level sent while the game is paused shows until the
                // game applies it, instead of the old one)
                static int nv_pending = -1, nv_pending_base = -1;
                if (nv_char != c.id || c.v[kLevel] == nv_pending || c.v[kLevel] != nv_pending_base)
                    nv_pending = nv_pending_base = -1;
                if (!nv_active || nv_char != c.id) nv = nv_pending >= 0 ? nv_pending : c.v[kLevel];
                ImGui::BeginDisabled(!editable);
                ImGui::SetNextItemWidth(std::ceil(ImGui::CalcTextSize("000").x + 2.0f * style.FramePadding.x));
                ImGui::InputInt("##nv", &nv, 0, 0);
                nv_active = ImGui::IsItemActive();
                nv_char = c.id;
                if (ImGui::IsItemDeactivatedAfterEdit() && editable) {
                    const int lv = std::clamp(nv, 1, 99);
                    if (lv != (nv_pending >= 0 ? nv_pending : c.v[kLevel])) {
                        push_request(Request{Req::SetStat, c.id, kLevel, lv});
                        nv_pending = lv;
                        nv_pending_base = c.v[kLevel];
                    }
                    nv = lv;
                }
                help("Digite o nível (1 a 99) e aperte Enter.");
                ImGui::EndDisabled();
            }
            ImGui::SameLine(0.0f, gap);
            ImGui::TextDisabled("XP %u", unsigned(c.xp));
            ImGui::EndGroup();
            ImGui::Spacing();
            // The other stats: label on the left, slider on the right.
            ImGui::BeginDisabled(!editable);
            for (int k = kHp; k < kStatCount; ++k) {
                int v = c.v[k];
                int lo = 0, hi = 255;
                if (k == kHp) hi = std::max(1, c.v[kMaxHp]);
                else if (k == kMaxHp) { lo = 1; hi = 999; }
                else if (k == kPp) hi = std::max(0, c.v[kMaxPp]);
                else if (k == kMaxPp) hi = 999;
                ImGui::PushID(k);
                // (no PP at all: Flint, Boney... nothing to edit)
                const bool no_range = hi <= lo;
                ImGui::BeginDisabled(no_range);
                const float x_start = ImGui::GetCursorPosX();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(kLabels[k]);
                ImGui::SameLine(x_start + label_w);
                ImGui::SetNextItemWidth(total_w - label_w);
                if (ImGui::SliderInt("##v", &v, lo, no_range ? lo + 1 : hi, "%d", ImGuiSliderFlags_AlwaysClamp) &&
                    !no_range && v != c.v[k])
                    push_request(Request{Req::SetStat, c.id, k, v});
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndDisabled();
            ImGui::Spacing();
            static int target = 0;
            if (target <= c.v[kLevel] || target > 99) target = std::min(99, c.v[kLevel] + 1);
            ImGui::BeginDisabled(!editable);
            ImGui::SetNextItemWidth(std::ceil(ImGui::CalcTextSize("000").x + 2.0f * style.FramePadding.x +
                                              2.0f * (ImGui::GetFrameHeight() + style.ItemInnerSpacing.x)));
            ImGui::InputInt("##target", &target, 1, 5);
            target = std::clamp(target, 2, 99);
            ImGui::SameLine();
            if (ImGui::Button("XP até esse nível")) push_request(Request{Req::XpToLevel, c.id, target});
            help("Dá a XP necessária para o nível escolhido. O personagem sobe de nível na próxima vitória, "
                 "com os ganhos normais de atributos.");
            ImGui::EndDisabled();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::Spacing();
    ImGui::TextDisabled("Tudo o que você mudar aqui fica no save quando o jogo salvar.");
    ImGui::PopTextWrapPos();
    ImGui::End();
}

bool windows_open() { return g_editor_open; }

const char* status_text() { return active() ? "Depuração ativa" : ""; }
#endif  // GBARECOMP_RUNTIME_UI

}  // namespace mother3::debugmenu
