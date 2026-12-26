// mother3_challenges.cpp -- "Desafios" (see mother3_challenges.h).
//
// PT-BR ROM, read round 34 ((dev notes)):
// - 0x08134A0E is_hard_mode: compares gSave+0x6C6 (the player's name) with
//   "HARD MODE" at 0x0813C700; r0 = 1 on a match, r1-r4 kept. Only callers: the
//   Monster constructor / resetStats wrappers (HP x2, speed x4 capped 255),
//   applied when a battle creates its monsters.
//   (Those three places read the enemies' table 0x080D0D28, 0x90 per enemy, 256
//   enemies, the same in the three languages: +0x14 HP u32, +0x1F and +0x27
//   speed u8 in its two postures. Round 50: the Japanese ROM has no such check.)
// - gCharStats 0x02004110 + 0x6C*id: +0x12 level u8, +0x14 xp u32, +0x18 HP
//   s32, +0x1C PP s16, +0x20 max HP s32, +0x24 max PP s16, +0x28..+0x2C
//   offense, defense, IQ, speed, kindness u8.
// - gLevelStatTable 0x080CC4E8, 0x144 per character: +0x0C rows of 0x10 bytes
//   (row k = level 10k: hp u32, pp u32, off, def, iq, spd u8, kindness u32),
//   +0xBD 1 = a fighting member (ids 1-6 and 13).
// - Level L's stats (sub_0805C114): t = ((hi_L - L) << 16) / 10, value =
//   (lo * t + hi * (0x10000 - t)) >> 16, plus a random 0..(L+1)/20 (0 below
//   level 19). Level 1 = row 0 and row 1 at t = 0.9.
// - Per party slot 0x0200D818 + 0x30*slot: effective max HP s32 +0, max PP
//   +0xC, offense +0x12, defense +0x18, IQ +0x1E, speed +0x24, kindness +0x2A
//   (base + equipment): moved by the base's change.
// - Field HP/PP meters 0x0200DE08 / 0x0200DE44, 12 bytes per party slot.
#include "mother3_challenges.h"

#include "gba_bus.h"
#include "mother3_language.h"
#include "mod_function_hooks.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace mother3::challenges {
namespace {

constexpr const char* kHookId = "mother3.challenges";
constexpr std::uint32_t kIsHardMode = 0x08134A0Eu, kIsHardModeEn = 0x0812A58Cu;   // (each translation's own code)
constexpr std::uint32_t kTellExperience = 0x08060B54u;
constexpr std::uint32_t kGainXp = 0x0805BC8Cu;       // sub_0805BC8C(out8, charNo, xp)
constexpr std::uint32_t kSetLevel = 0x0805BB34u;     // sub_0805BB34(out8, charNo, level)
constexpr std::uint32_t kLevelTable = 0x080CC4E8u, kLevelStride = 0x144u;
constexpr std::uint32_t kEngineMode = 0x02004848u, kSave = 0x02004860u;
constexpr std::uint32_t kCharStats = 0x02004110u, kCharStride = 0x6Cu;
constexpr std::uint32_t kEffective = 0x0200D818u, kHpMeters = 0x0200DE08u, kPpMeters = 0x0200DE44u;

constexpr std::uint32_t kEnemies = 0x080D0D28u, kEnemyStride = 0x90u, kEnemyCount = 256;

bool g_enabled = false;
std::atomic<bool> g_hard{false}, g_lv1{false};
std::uint8_t* g_rom = nullptr;
std::size_t g_rom_size = 0;

// Japanese: the enemies' table with the translations' hard mode in it (HP x2,
// speed x4 up to 255), or as it is in the cartridge.
void hard_enemies(bool on) {
    static std::vector<std::uint8_t> plain;
    static bool applied = false;
    const std::size_t at = kEnemies - 0x08000000u, n = std::size_t(kEnemyStride) * kEnemyCount;
    if (on == applied || !g_rom || at + n > g_rom_size) return;
    std::uint8_t* t = g_rom + at;
    if (plain.empty()) plain.assign(t, t + n);
    applied = on;
    std::copy(plain.begin(), plain.end(), t);
    for (std::size_t o = 0; on && o < n; o += kEnemyStride) {
        std::uint32_t hp;
        std::memcpy(&hp, t + o + 0x14, 4);
        hp *= 2;
        std::memcpy(t + o + 0x14, &hp, 4);
        for (const std::size_t s : {std::size_t(0x1F), std::size_t(0x27)})
            t[o + s] = std::uint8_t(std::min(255, t[o + s] * 4));
    }
    std::fprintf(stderr, "[mother3:challenge] hard mode: enemies' table %s\n", on ? "raised" : "as in the cartridge");
}

bool guest_ram(std::uint32_t a, std::uint32_t n) {
    return (a >= 0x02000000u && a + n <= 0x02040000u) || (a >= 0x03000000u && a + n <= 0x03008000u);
}
int skip_call(ArmCpuState* cpu) {
    cpu->R[15] = cpu->R[14] & ~1u;
    return 1;
}
bool fighter(unsigned c) {
    return c >= 1 && c <= 15 && bus_read_u8(kLevelTable + kLevelStride * c + 0xBD) == 1;
}

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu || !g_enabled) return 0;
    if (addr == kIsHardMode || addr == kIsHardModeEn) {
        if (!g_hard.load(std::memory_order_relaxed)) return 0;   // the name check as usual
        static int told = 0;
        if (told < 8) {
            ++told;
            std::fprintf(stderr, "[mother3:challenge] hard mode: name check answered yes (caller %08X)\n",
                         unsigned(cpu->R[14] & ~1u));
        }
        cpu->R[0] = 1;
        return skip_call(cpu);
    }
    if (!g_lv1.load(std::memory_order_relaxed)) return 0;
    if (addr == kTellExperience) {   // no "N de experiência", no level-ups
        std::fprintf(stderr, "[mother3:challenge] level 1: battle experience skipped\n");
        return skip_call(cpu);
    }
    if (addr == kGainXp) {
        // sub_0805BB34 levels its character up from 0 through this: left alone
        const std::uint32_t lr = cpu->R[14] & ~1u;
        if (lr > kSetLevel && lr < kGainXp) return 0;
        const std::uint32_t out = cpu->R[0];
        if (guest_ram(out, 8))
            for (unsigned k = 0; k < 8; ++k) bus_write_u8(out + k, 0);   // nothing gained
        return skip_call(cpu);
    }
    return 0;
}

// (a join's level: the field tick puts it back to 1 the next field frame; a
// declining hook cannot change the call's arguments, its writes are undone)
struct Register {
    Register() {
        for (std::uint32_t a : {kIsHardMode, kIsHardModeEn, kTellExperience, kGainXp})
            gba_mod_register_function_entry_plugin(kHookId, a, 1, hook);
    }
} register_hook;

// Level 1's value between row 0 (level 0) and row 1 (level 10).
std::int32_t at_level1(std::int32_t lo, std::int32_t hi) {
    const std::int64_t t = (std::int64_t(9) << 16) / 10;
    return std::int32_t((std::int64_t(lo) * t + std::int64_t(hi) * (0x10000 - t)) >> 16);
}

void write_meter(std::uint32_t meter, int v) {
    v = std::clamp(v, 0, 999);
    bus_write_u8(meter + 0, std::uint8_t(v / 100 % 10));
    bus_write_u8(meter + 1, std::uint8_t(v / 10 % 10));
    bus_write_u8(meter + 2, std::uint8_t(v % 10));
    bus_write_u8(meter + 3, 0); bus_write_u8(meter + 4, 0); bus_write_u8(meter + 5, 0);
    bus_write_u16(meter + 6, std::uint16_t(v)); bus_write_u16(meter + 8, std::uint16_t(v)); bus_write_u16(meter + 10, std::uint16_t(v));
}

void to_level1(unsigned c) {
    const std::uint32_t base = kCharStats + kCharStride * c;
    const std::uint32_t row0 = kLevelTable + kLevelStride * c + 0x0C, row1 = row0 + 0x10;
    const std::int32_t hp = std::clamp(at_level1(std::int32_t(bus_read_u32(row0)), std::int32_t(bus_read_u32(row1))), 1, 999);
    const std::int32_t pp = std::clamp(at_level1(std::int32_t(bus_read_u32(row0 + 4)), std::int32_t(bus_read_u32(row1 + 4))), 0, 999);
    int st[5];
    for (int k = 0; k < 4; ++k)
        st[k] = std::clamp(at_level1(bus_read_u8(row0 + 8 + unsigned(k)), bus_read_u8(row1 + 8 + unsigned(k))), 0, 255);
    st[4] = std::clamp(at_level1(std::int32_t(bus_read_u32(row0 + 12)), std::int32_t(bus_read_u32(row1 + 12))), 0, 255);
    const unsigned old_level = bus_read_u8(base + 0x12);
    const std::int32_t old_mhp = std::int32_t(bus_read_u32(base + 0x20));
    const std::int32_t old_mpp = std::int16_t(bus_read_u16(base + 0x24));
    int old_st[5];
    for (int k = 0; k < 5; ++k) old_st[k] = bus_read_u8(base + 0x28 + unsigned(k));
    bus_write_u8(base + 0x12, 1);
    bus_write_u32(base + 0x14, 0);
    bus_write_u32(base + 0x20, std::uint32_t(hp));
    bus_write_u16(base + 0x24, std::uint16_t(pp));
    for (int k = 0; k < 5; ++k) bus_write_u8(base + 0x28 + unsigned(k), std::uint8_t(st[k]));
    const std::int32_t cur_hp = std::int32_t(bus_read_u32(base + 0x18));
    const std::int32_t cur_pp = std::int16_t(bus_read_u16(base + 0x1C));
    int slot = -1;
    for (int k = 0; k < 5; ++k)
        if (bus_read_u8(kSave + unsigned(k)) == c) slot = k;
    if (slot >= 0) {
        // the party slot's effective values move with the base (equipment kept)
        const std::uint32_t e = kEffective + 0x30u * unsigned(slot);
        bus_write_u32(e, std::uint32_t(std::clamp(std::int32_t(bus_read_u32(e)) - old_mhp + hp, 1, 999)));
        bus_write_u16(e + 0xC, std::uint16_t(std::clamp(int(std::int16_t(bus_read_u16(e + 0xC))) - old_mpp + pp, 0, 999)));
        static constexpr unsigned kOff[5] = {0x12, 0x18, 0x1E, 0x24, 0x2A};
        for (int k = 0; k < 5; ++k)
            bus_write_u16(e + kOff[k], std::uint16_t(std::clamp(int(std::int16_t(bus_read_u16(e + kOff[k]))) - old_st[k] + st[k], 0, 255)));
    }
    if (cur_hp > hp) {
        bus_write_u32(base + 0x18, std::uint32_t(hp));
        if (slot >= 0) write_meter(kHpMeters + 12u * unsigned(slot), hp);
    }
    if (cur_pp > pp) {
        bus_write_u16(base + 0x1C, std::uint16_t(pp));
        if (slot >= 0) write_meter(kPpMeters + 12u * unsigned(slot), pp);
    }
    std::fprintf(stderr, "[mother3:challenge] char %u level %u -> 1: HP %d PP %d off %d def %d iq %d spd %d kind %d\n", c,
                 old_level, hp, pp, st[0], st[1], st[2], st[3], st[4]);
}

}  // namespace

void enable(const char* sha1) {
    g_enabled = lang::game(sha1);
    if (g_enabled) gba_mod_set_function_hook_enabled(kHookId, 1);
}
void set_rom(std::uint8_t* rom, std::size_t size) { g_rom = rom; g_rom_size = size; }
bool hard_mode() {
    static const int forced = [] {
        const char* e = std::getenv("MOTHER3_HARD_MODE");
        return e && *e ? (*e != '0' ? 1 : 0) : -1;
    }();
    return forced >= 0 ? forced != 0 : g_hard.load(std::memory_order_relaxed);
}
void set_hard_mode(bool on) { g_hard.store(on, std::memory_order_relaxed); }
bool level1_run() {
    return g_lv1.load(std::memory_order_relaxed);
}
void set_level1_run(bool on) { g_lv1.store(on, std::memory_order_relaxed); }

void frame_tick() {
    if (!g_enabled) return;
    if (const char* e = std::getenv("MOTHER3_HARD_MODE"); e && *e) g_hard.store(*e != '0', std::memory_order_relaxed);
    if (lang::current() == lang::kJapanese) hard_enemies(g_hard.load(std::memory_order_relaxed));
    static const int lv1_env = [] {
        const char* e = std::getenv("MOTHER3_LEVEL1");
        return e && *e ? (*e != '0' ? 1 : 0) : -1;
    }();
    if (lv1_env >= 0) g_lv1.store(lv1_env != 0, std::memory_order_relaxed);
    if (!g_lv1.load(std::memory_order_relaxed)) return;
    // field only (battles copy the stats at their start), a game loaded
    if (bus_read_u8(kEngineMode) > 7 || bus_read_u8(kSave) == 0) return;
    for (unsigned c = 1; c <= 13; ++c) {
        if (!fighter(c)) continue;
        const std::uint32_t base = kCharStats + kCharStride * c;
        const unsigned level = bus_read_u8(base + 0x12);
        if (level == 0 || level > 99) continue;   // (not set up)
        if (level != 1) to_level1(c);
        else if (bus_read_u32(base + 0x14) != 0) bus_write_u32(base + 0x14, 0);
    }
}

}  // namespace mother3::challenges
