// mod_function_hooks.cpp -- always-on registry for trusted entry hooks.

#include "mod_function_hooks.h"
#include "runtime_arm.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace {

// A full table refuses registrations (logged below); a game with many seams
// (MOTHER 3: 35 in its round 24) needs the room.
constexpr int kMaxFunctionHooks = 64;

struct FunctionHook {
    const char* id = nullptr;
    uint32_t addr = 0;
    int thumb = 0;
    std::atomic<int> enabled{0};
    GBAModFunctionEntryCallback callback = nullptr;
};

FunctionHook g_hooks[kMaxFunctionHooks];
int g_count = 0;
std::atomic<int> g_active{0};
std::atomic<uint64_t> g_hits{0};

}  // namespace

extern "C" int gba_mod_register_function_entry_plugin(
    const char* id, uint32_t addr, int thumb, GBAModFunctionEntryCallback cb) {
    if (!id || !*id || !cb || (thumb != 0 && thumb != 1) ||
        (thumb ? (addr & 1u) != 0 : (addr & 3u) != 0)) return 0;
    for (int i = 0; i < g_count; ++i) {
        const FunctionHook& existing = g_hooks[i];
        if (std::strcmp(existing.id, id) == 0 && existing.addr == addr &&
            existing.thumb == thumb && existing.callback == cb)
            return 1;  // Idempotent registration of this exact hook.
    }
    if (g_count == kMaxFunctionHooks) {
        std::fprintf(stderr, "[mod-hooks] table full (%d): hook %s at %#x not registered\n",
                     kMaxFunctionHooks, id, unsigned(addr));
        return 0;
    }
    FunctionHook& hook = g_hooks[g_count++];
    hook.id = id;
    hook.addr = addr;
    hook.thumb = thumb;
    hook.enabled.store(0, std::memory_order_relaxed);
    hook.callback = cb;
    return 1;
}

extern "C" int gba_mod_set_function_hook_enabled(const char* id, int enabled) {
    if (!id) return 0;
    int found = 0;
    for (int i = 0; i < g_count; ++i) {
        if (std::strcmp(g_hooks[i].id, id) != 0) continue;
        found = 1;
        const int want = enabled ? 1 : 0;
        if (g_hooks[i].enabled.exchange(want, std::memory_order_acq_rel) !=
            want) {
            if (want) g_active.fetch_add(1, std::memory_order_release);
            else g_active.fetch_sub(1, std::memory_order_release);
        }
    }
    return found;
}

extern "C" void gba_mod_disable_all_function_hooks(void) {
    for (int i = 0; i < g_count; ++i)
        g_hooks[i].enabled.store(0, std::memory_order_release);
    g_active.store(0, std::memory_order_release);
}

extern "C" int gba_mod_function_hook_enabled(const char* id) {
    if (!id) return 0;
    for (int i = 0; i < g_count; ++i)
        if (std::strcmp(g_hooks[i].id, id) == 0)
            if (g_hooks[i].enabled.load(std::memory_order_acquire)) return 1;
    return 0;
}

extern "C" int gba_mod_function_entry(uint32_t addr, int thumb,
                                        ArmCpuState* cpu) {
    if (g_active.load(std::memory_order_acquire) == 0 || !cpu) return 0;
    const uint32_t pc = addr & ~1u;
    const int mode = thumb ? 1 : 0;
    for (int i = 0; i < g_count; ++i) {
        const FunctionHook& hook = g_hooks[i];
        if (!hook.enabled.load(std::memory_order_acquire) ||
            hook.addr != pc || hook.thumb != mode) continue;
        // A decline is observational: speculative callback writes cannot leak
        // into a later hook or the original guest body.
        const ArmCpuState before = *cpu;
        const bool handled = hook.callback(pc, mode, cpu) != 0;
        runtime_fast_refresh();   // the callback may have changed devices or options
        if (handled) {
            g_hits.fetch_add(1, std::memory_order_relaxed);
            // A callback that returns to its caller (R15 == LR) replaces the
            // body's `bx lr` / `pop {pc}`, which would have popped the caller's
            // call-return frame via runtime_call_should_return. Pop that frame
            // here, or every handled call leaks one entry until the 1024-deep
            // stack overflows and aborts (MOTHER 3: 9 frames per game save).
            // Only the exact top frame is popped (runtime_call_cancel_return);
            // a callback that redirects R15 elsewhere keeps the frame, and the
            // generated caller's R15 check cancels it as before. The self-heal
            // bridge restores its own snapshot afterwards, so it is unaffected.
            if (cpu->R[15] == (cpu->R[14] & ~1u))
                runtime_call_cancel_return(cpu->R[15]);
            return 1;
        }
        *cpu = before;
    }
    return 0;
}

extern "C" uint64_t gba_mod_function_hook_hits(void) {
    return g_hits.load(std::memory_order_relaxed);
}
