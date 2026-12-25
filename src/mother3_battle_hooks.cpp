// MOTHER 3 battle descriptions on by default (widescreen battle layout).
//
// The battle's item / skill list (GoodsMenu), PSI menu and the third list
// menu built like them each keep a "description shown" bit (bit 0 of one
// byte) that SELECT toggles; while it is set the game draws the highlighted
// entry's description box at the bottom of the screen (BG1 rows 16-19 + BG0
// text, an item icon, the "SELECT" sprite above the box). Natively that box
// covers the party HP boxes, so it is off by default. With the widescreen
// battle layout (view taller than 160) BattleView puts the box above the
// moved HP boxes, so the game's own description state is kept on instead:
//
//   getter (every redraw asks it): returns "shown" and stores it into the
//     game's bit (the state in RAM is the state on screen; a save state taken
//     here shows the description when loaded anywhere). The PSI menu's
//     category column (state 1: Ataque / Cura / Auxilio, no PSI highlighted,
//     an empty box natively) answers "not shown".
//   toggle (SELECT): answers "not toggled" (the menu neither redraws nor
//     plays the toggle sound) unless the stored bit differs from that answer
//     (a state saved with the list open by a build without the seams): then
//     it stores it and answers "toggled", so the menu redraws with it.
//
// Every call declines (the original body runs, byte-identical guest
// behaviour) unless battle_descriptions_auto() holds for the frame: view
// taller than 160 with the battle layout on and MOTHER3_WS_BATTLE_DESC not 0
// (set by the frame-start hook, mother3_view_glue.cpp). Each seam also checks
// the object's vtable. Seams: [[mod_function_hook]] in
// variants/mother3ptbr/game.toml (byte-checked against the PT-BR ROM, the JP
// code). docs/WIDESCREEN_MOTHER3.md, "Battle descriptions".

#include "mother3_battle_view.h"
#include "mod_function_hooks.h"
#include "runtime_arm.h"

#include <cctype>
#include <cstdint>
#include <cstring>

namespace mother3 {
namespace {

constexpr const char* kHookId = "mother3.battle-descriptions";

struct Seam {
    std::uint32_t addr;     // THUMB entry
    std::uint32_t vtable;   // the menu object's vtable (+0x1C)
    std::uint32_t flag;     // byte holding the description bit (bit 0)
    std::uint32_t state;    // u32 menu state
    bool getter;            // true: the getter, false: the SELECT toggle
    int no_entry_state;     // state in which no entry is highlighted (-1: none)
};
constexpr Seam kSeams[] = {
    // GoodsMenu (items, Duster's tools): getter sub_0807DE1C, toggle sub_0807E04C (vtable +0x90).
    {0x0807DE1Cu, 0x09F827A8u, 0x44u, 0x40u, true, -1},
    {0x0807E04Cu, 0x09F827A8u, 0x44u, 0x40u, false, -1},
    // PsiMenu: getter sub_0808BF48, toggle sub_0808C190 (vtable +0xA8); state 1 = category column.
    {0x0808BF48u, 0x09F85B28u, 0x5Cu, 0x58u, true, 1},
    {0x0808C190u, 0x09F85B28u, 0x5Cu, 0x58u, false, 1},
    // The third list menu (vtable 0x09F85C30): getter sub_0808D544, toggle sub_0808D6C4 (vtable +0x90).
    {0x0808D544u, 0x09F85C30u, 0x38u, 0x34u, true, -1},
    {0x0808D6C4u, 0x09F85C30u, 0x38u, 0x34u, false, -1},
};

int description_seam(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu) return 0;
    const Seam* s = nullptr;
    for (const Seam& k : kSeams)
        if (k.addr == addr) { s = &k; break; }
    if (!s) return 0;
    const std::uint32_t obj = cpu->R[0];
    if (obj < 0x02000000u || obj > 0x02040000u - 0x60u || bus_read_u32(obj + 0x1Cu) != s->vtable) return 0;
    // Every redraw of the list asks the getter: BattleView holds the list's
    // last complete picture while the game redraws its texts over several
    // frames (host presentation only; noted whether or not the call is
    // answered below).
    if (s->getter) note_battle_list_redraw(obj, s->vtable, s->state);
    if (!battle_descriptions_auto()) return 0;
    note_battle_description_seam();
    const bool shown = s->no_entry_state < 0 ||
                       bus_read_u32(obj + s->state) != std::uint32_t(s->no_entry_state);
    const std::uint8_t b = bus_read_u8(obj + s->flag);
    const std::uint8_t want = std::uint8_t((b & ~1u) | (shown ? 1u : 0u));
    std::uint32_t result;
    if (s->getter) {
        result = shown ? 1u : 0u;
    } else {
        // SELECT changes the state only where it is not what the policy
        // wants yet (a state saved by an older build with the list open and
        // the bit clear): it then sets it, and the menu redraws as after its
        // own toggle. Otherwise: nothing to toggle, no redraw, no sound.
        result = want != b ? 1u : 0u;
    }
    if (want != b) bus_write_u8(obj + s->flag, want);
    // Return to the guest caller (bx lr).
    cpu->R[0] = result;
    const std::uint32_t lr = cpu->R[14];
    cpu->R[15] = lr & ~1u;
    if (lr & 1u) cpu->cpsr |= CPSR_T_BIT;
    else cpu->cpsr &= ~CPSR_T_BIT;
    return 1;
}

struct Register {
    Register() {
        for (const Seam& s : kSeams)
            gba_mod_register_function_entry_plugin(kHookId, s.addr, 1, description_seam);
    }
} register_seams;

} // namespace

void enable_battle_description_seams() {
    // Registration alone never changes guest behaviour; the callbacks decline
    // every call unless battle_descriptions_auto() holds.
    gba_mod_set_function_hook_enabled(kHookId, 1);
    // The PT-BR variant's game.toml declares the seams (its generated code
    // calls them): live from the start, so a state loaded with a list open
    // already lays its description out without the "SELECT" sprite. Other
    // variants only after a seam answered (never without the declaration).
#if defined(GBARECOMP_BUILTIN_SHA1)
    static const char kPtbr[] = "330c62deaf9d285ce316e13a65feb784cec9030f";
    const char* sha = GBARECOMP_BUILTIN_SHA1;
    bool ptbr = sha && std::strlen(sha) == sizeof(kPtbr) - 1;
    for (std::size_t i = 0; ptbr && kPtbr[i]; ++i)
        ptbr = std::tolower(static_cast<unsigned char>(sha[i])) == kPtbr[i];
    if (ptbr) note_battle_description_seam();
#endif
}

} // namespace mother3
