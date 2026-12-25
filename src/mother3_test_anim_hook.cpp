// Battle animation observer (round 40 spell sweep).
// PlayAnimation(anim, user, target) / PlayAnimationForEach: the hook records
// the last effect animation started (ids 0..4, plain hits / flashes, are not
// effects) for the battle view, and always declines (the game runs as is).
// Test aid (GBARECOMP_TEST_TOOLS builds): with MOTHER3_TEST_ANIM=<n> set, every animation plays n instead
// (the entry redirects to itself once with a pass-through flag; the second
// entry declines and the body executes with the replaced id).
#include "mother3_test_anim_hook.h"

#include "mod_function_hooks.h"
#include "runtime_arm.h"
#include "test_tools.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace mother3 {
namespace {

constexpr const char* kHookId = "mother3-battle-anim";
constexpr std::uint32_t kPlay = 0x080730FCu;
constexpr std::uint32_t kPlayEach = 0x08073150u;

int g_test = -1;
bool g_pass = false;
int g_last = 0;

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu) return 0;
    if (g_pass) {
        g_pass = false;
        return 0;
    }
    const int asked = int(cpu->R[0] & 0xFFFFu);
    if (g_test < 0 || asked == 0) {
        if (asked >= 5) g_last = asked;
        return 0;
    }
#if GBARECOMP_TEST_TOOLS
    std::fprintf(stderr, "[test-anim] %s anim %d -> %d\n", addr == kPlay ? "play" : "each", asked, g_test);
#endif
    if (g_test >= 5) g_last = g_test;
    cpu->R[0] = std::uint32_t(g_test);
    cpu->R[15] = addr;
    cpu->cpsr |= CPSR_T_BIT;
    g_pass = true;
    return 1;
}

struct Register {
    Register() {
        const char* v = GBARECOMP_TEST_ENV("MOTHER3_TEST_ANIM");
        if (v && *v) g_test = int(std::strtol(v, nullptr, 0));
        gba_mod_register_function_entry_plugin(kHookId, kPlay, 1, hook);
        gba_mod_register_function_entry_plugin(kHookId, kPlayEach, 1, hook);
        gba_mod_set_function_hook_enabled(kHookId, 1);
    }
} register_hooks;

} // namespace

int last_battle_animation() { return g_last; }

} // namespace mother3
