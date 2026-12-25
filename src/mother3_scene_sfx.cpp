// mother3_scene_sfx.cpp -- a sound effect the widescreen presentation asks for
// (round 20): ObjectView finishes a margin-only walk that the game does not
// have (slot 2, room 121: Fassad's copy goes into the hotel's second door) and
// the user asked for the door's sound there. The request is played from the
// guest: nullsub_3 (0x08005350, a bare `bx lr`, the last call of the
// overworld frame step sub_08004FB4, already a declared hook seam) becomes a
// tail call of play_sound(id) (0x0800399C, as the save list's "not possible"
// buzz in mother3_save_slots.cpp), which returns to nullsub_3's caller.
// MOTHER3_WS_SCENE_SFX=0: no sound.
#include "mother3_scene_sfx.h"
#include "mod_function_hooks.h"
#include "runtime.h"
#include "runtime_arm.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace mother3 {
namespace {
constexpr const char* kHookId = "mother3.scene-sfx";
constexpr std::uint32_t kFnNullsub3 = 0x08005350u;
constexpr std::uint32_t kFnPlaySound = 0x0800399Cu;
std::atomic<int> g_pending{0};

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu || addr != kFnNullsub3) return 0;
    const int id = g_pending.exchange(0);
    if (id <= 0) return 0;
    cpu->R[0] = std::uint32_t(id);
    cpu->R[15] = kFnPlaySound;   // LR stays nullsub_3's caller
    cpu->cpsr |= CPSR_T_BIT;
    std::fprintf(stderr, "[mother3:sfx] scene sound %#x\n", id);
    return 1;
}

struct Register {
    Register() {
        const char* e = std::getenv("MOTHER3_WS_SCENE_SFX");
        if (e && *e == '0') return;
        gba_mod_register_function_entry_plugin(kHookId, kFnNullsub3, 1, hook);
        gba_mod_set_function_hook_enabled(kHookId, 1);
    }
} register_hooks;
}  // namespace

void scene_sfx_request(int id) { g_pending.store(id); }
}  // namespace mother3
