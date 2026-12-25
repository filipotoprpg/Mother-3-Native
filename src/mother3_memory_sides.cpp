// mother3_memory_sides.cpp -- Melhorias > "Diário de batalha: frente e costas"
// (round 24; the user).
//
// The battle memory draws a monster with sub_0805CE74 (decomp src/common.c:
// 1022-1262): it builds the shown side's tiles, decompresses (sub_0805D140,
// called only from 0x0805CFC8), then tests the save's seen bit of that side -
// enemy_seen_front[] at gSave+0x74A (0x02004FAA), enemy_seen_back[] at +0x76A
// (0x02004FCA), bit id&7 of byte id>>3 - and when it is clear fills the 16
// colours with 0 (the black silhouette); otherwise it copies the real palette
// (sub_0805D154, called only from 0x0805D040). The side word is u16
// 0x02005092 (gUnknown_02005090 +2: 0 front, 1 back; +0 the enemy id) and
// only the values 0 and 1 take the two silhouette tests (`cmp r0,#0` /
// `cmp r1,#1`); any other value takes the colour path.
//
// With the option on, for a registered enemy (either side seen) whose shown
// side is unseen, the entry of sub_0805D140 (after the tiles were built for the
// real side) sets the side word to side|2, so the colour path runs; the entry
// of sub_0805D154 puts side&1 back. The original side lives in guest RAM, not in
// host state, so a machine image taken between the two calls restores
// consistently; the save's seen bits are never written. Both hooks decline
// (the original bodies run). The R toggle (sub_0804EE64) flips 0<->1 by
// `side==0 ? 1 : 0` and a cursor move writes 0, so a stray 2/3 heals itself.
// The option is read when a sprite is loaded (cursor move, R, re-entry).
#include "mother3_options.h"
#include "mod_function_hooks.h"
#include "runtime_arm.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace mother3 {
namespace {
constexpr const char* kHookId = "mother3.memory-sides";
constexpr std::uint32_t kFnDecompress = 0x0805D140u;   // sub_0805D140 (LZ77)
constexpr std::uint32_t kFnPalette = 0x0805D154u;      // sub_0805D154 (palette copy)
constexpr std::uint32_t kRetDecompress = 0x0805CFCDu;  // its only call, in sub_0805CE74
constexpr std::uint32_t kRetPalette = 0x0805D045u;     // its only call, in sub_0805CE74
constexpr std::uint32_t kSpriteId = 0x02005090u;       // gUnknown_02005090 +0: enemy id
constexpr std::uint32_t kSpriteSide = 0x02005092u;     // +2: 0 front, 1 back
constexpr std::uint32_t kSeenFront = 0x02004FAAu;      // gSave + 0x74A
constexpr std::uint32_t kSeenBack = 0x02004FCAu;       // gSave + 0x76A
std::atomic<int> g_logged{0};

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu) return 0;
    if (addr == kFnDecompress) {
        if (cpu->R[14] != kRetDecompress || !options::memory_both_sides()) return 0;
        const unsigned id = bus_read_u16(kSpriteId), side = bus_read_u16(kSpriteSide);
        if (id >= 256u || side > 1u) return 0;
        const unsigned m = 1u << (id & 7u);
        const bool f = (bus_read_u8(kSeenFront + (id >> 3)) & m) != 0;
        const bool b = (bus_read_u8(kSeenBack + (id >> 3)) & m) != 0;
        if ((f || b) && !(side ? b : f)) {
            bus_write_u16(kSpriteSide, std::uint16_t(side | 2u));
            if (g_logged.fetch_add(1) < 8)
                std::fprintf(stderr, "[mother3:memory-sides] id %u side %u shown in colour (seen %d/%d)\n", id, side,
                             f ? 1 : 0, b ? 1 : 0);
        }
        return 0;
    }
    if (addr == kFnPalette) {
        // whatever the option says now: a flip between the two calls cannot strand 2/3
        if (cpu->R[14] != kRetPalette) return 0;
        const unsigned side = bus_read_u16(kSpriteSide);
        if (side == 2u || side == 3u) bus_write_u16(kSpriteSide, std::uint16_t(side & 1u));
        return 0;
    }
    return 0;
}

struct Register {
    Register() {
        const int a = gba_mod_register_function_entry_plugin(kHookId, kFnDecompress, 1, hook);
        const int b = gba_mod_register_function_entry_plugin(kHookId, kFnPalette, 1, hook);
        if (!a || !b) std::fprintf(stderr, "[mother3:memory-sides] hook registration failed (%d/%d)\n", a, b);
        gba_mod_set_function_hook_enabled(kHookId, 1);
    }
} register_hooks;
}  // namespace
}  // namespace mother3
