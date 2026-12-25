// mother3_menu_text_hooks.cpp -- the Battle Memory list redrawn in one frame.
//
// The pause menus draw their BG texts through one engine (text base T =
// 0x0201AEF8, gSomeBlend+0x4ED0). A redraw queues its strings; at VBlank the
// batch is latched; the next frame lays the glyphs out and the translation
// patch's scheduler (state S = 0x02013040: u8 period +2, u8 phase +3, u8
// budget per phase from +0x10) renders at most 40 glyph cells per frame into
// a 40-slot staging pool (T+0x550, 0xCC bytes a slot: u32 VRAM destination,
// 0x60 + 0x60 bytes of tile rows) that the VBlank handler DMAs to VRAM
// (sub_0803E908), uploading the BG1 map buffer with it. Eight enemy names
// (115-130 cells) thus take 3-4 frames after the latch, and the screen shows
// the list half drawn: scrolling the Battle Memory "made the text disappear"
// (user, round 15). Raising the budget is impossible (the pool holds 40).
//
// While the Battle Memory is open (gEngineMode 9, menu 7), the per-frame text
// step sub_080487D4 runs as usual (layout, phase 0), then this chain renders
// the batch's remaining phases in the same frame with the game's own code:
// for each, the slots the last phase filled are copied to VRAM exactly as the
// VBlank flush would (two 0x60-byte rows per slot, at dst and dst + 0x400),
// the phase advances and sub_08048CE4 / sub_08048EF8 render it and write its
// map entries; after the last one the pool is flushed and the map buffer
// uploaded (sub_0803EC28, as the VBlank does). The phase is left on the last
// one, so the VBlank and the following frame end the batch exactly as after
// a native last phase. The guest CPU runs faster in this menu
// (battle_memory_overclock), so the chain ends inside VBlank and the whole
// new list is on the frame that shows the new cursor position.
//
// Chain: the hooked call is redirected to the same entry with LR = the
// return pad sub_08047748 (an empty function only menu 9's redraw table
// names, never called while menu 7 is open); the pad's hook continues the
// chain and finally returns to the hooked call's caller. A state load or a
// stack mismatch drops the chain (the pad then just returns). Seams:
// [[mod_function_hook]] in variants/mother3ptbr/game.toml.
// MOTHER3_BM_TEXT=0 turns it off (the native 3-4 frame redraw).
//
// Round 21 (the user): the chain runs
// in every pause menu 0-15 (menu_overclock speeds them all up). Measured
// before: switching character in Goods to a 16-item list (6 phases) left the
// list empty for 13 frames; Status/Equip pages were half drawn for 2 frames.
//  * Outside the Battle Memory the chain runs at MOTHER3_MENU_TEXT_TURBO
//    (64x) for its own length, so a 6-phase batch ends inside VBlank (at 16x a
//    phase costs ~14 lines; six would run into the next frame's top rows,
//    which the PPU renders per line: a torn list). The Battle Memory keeps its
//    approved 16x chain unchanged.
//  * Before each further phase the lines left until the next frame starts
//    are checked (VCOUNT, wrap-aware); fewer than 20: the chain stops, in the
//    native mid-batch state (the VBlank flush and the native scheduler finish
//    it), never tearing.
//  * The map buffer goes up only in the menus where it was measured to be
//    BG1's map (Goods, Equip, Status, Skills, Battle Memory) and only when
//    BG1CNT points at it; elsewhere the native end-of-batch upload does it
//    in the same VBlank (the phase is left on the last one).
//  * A native call of the pad nested inside the chained body runs its bx lr
//    and the chain goes on; any other mismatch returns to the hooked call's
//    caller instead of a stale LR.
// MOTHER3_MENU_TEXT=0: off outside the Battle Memory.

#include "mod_function_hooks.h"
#include "runtime_arm.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace mother3 {
namespace {

constexpr const char* kHookId = "mother3.menu-text";
constexpr std::uint32_t kFnText = 0x080487D4u;       // per-frame menu text step
constexpr std::uint32_t kFnRender = 0x08048CE4u;     // render T+0x76D6 cells into the pool
constexpr std::uint32_t kFnMap = 0x08048EF8u;        // their map entries into the BG1 map buffer
constexpr std::uint32_t kFnMapUpload = 0x0803EC28u;  // (src, dst, w, h): map buffer -> VRAM
constexpr std::uint32_t kFnPad = 0x08047748u;        // bx lr: the chain's return pad
constexpr std::uint32_t kT = 0x0201AEF8u;
constexpr std::uint32_t kPool = kT + 0x550u, kSlotSize = 0xCCu, kPoolSlots = 40u;
constexpr std::uint32_t kBudget = kT + 0x76D6u, kSlots = kT + 0x76D7u;
constexpr std::uint32_t kLatched = kT + 0x76DAu;     // u16: strings of the latched batch
constexpr std::uint32_t kS = 0x02013040u;            // the patch's scheduler
constexpr std::uint32_t kEngineMode = 0x02004848u, kCurrentMenu = 0x0201A288u;
constexpr std::uint32_t kMapBuffer = 0x02016878u, kMapVram = 0x0600E800u;

constexpr std::uint32_t kVcount = 0x04000006u, kBg1Cnt = 0x0400000Au;

enum class Step { Idle, PassThrough, AfterText, AfterRender, AfterMap, AfterUpload };
struct Chain {
    Step step = Step::Idle;
    std::uint32_t lr = 0, sp = 0;
    unsigned long long epoch = 0;
    int phases = 0;
    unsigned cm = 0;
    std::uint32_t saved_oc = 1;
    bool turbo = false;
} g;

bool enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MOTHER3_BM_TEXT");
        return !(e && *e == '0');
    }();
    return on;
}

bool menu_text_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MOTHER3_MENU_TEXT");
        return !(e && *e == '0');
    }();
    return on;
}

std::uint32_t clock_factor() {
    static const std::uint32_t f = [] {
        const char* e = std::getenv("MOTHER3_MENU_TEXT_CLOCK");
        const int v = e && *e ? std::atoi(e) : 64;
        return static_cast<std::uint32_t>(v < 16 ? 16 : v > 64 ? 64 : v);
    }();
    return f;
}

// Menus whose list/page map is the 30x20 buffer at kMapBuffer, BG1's map at
// kMapVram (measured round 15b / 21): Goods, Equip, Status, Skills, Battle Memory.
bool map_upload_ok(unsigned cm) {
    static constexpr bool kMeasured[0x10] = {true, true, false, true, true, false, false, true,
                                             false, false, false, false, false, false, false, false};
    if (cm >= 0x10 || !kMeasured[cm]) return false;
    return 0x06000000u + ((bus_read_u16(kBg1Cnt) >> 8) & 31u) * 0x800u == kMapVram;
}

void restore_overclock() {
    if (g.turbo) g_runtime_overclock = g.saved_oc;
    g.turbo = false;
}

void call(ArmCpuState* cpu, std::uint32_t fn, Step next) {
    cpu->R[14] = kFnPad | 1u;
    cpu->R[15] = fn;
    cpu->cpsr |= CPSR_T_BIT;
    g.step = next;
}

int finish(ArmCpuState* cpu) {
    restore_overclock();
    cpu->R[14] = g.lr;
    cpu->R[15] = g.lr & ~1u;
    if (g.lr & 1u) cpu->cpsr |= CPSR_T_BIT;
    else cpu->cpsr &= ~CPSR_T_BIT;
    g.step = Step::Idle;
    return 1;
}

// The VBlank flush of the slots the last phase filled (sub_0803E908's loop).
void flush_pool() {
    unsigned n = bus_read_u8(kSlots);
    if (n > kPoolSlots) n = kPoolSlots;
    for (unsigned k = 0; k < n; ++k) {
        const std::uint32_t slot = kPool + k * kSlotSize;
        const std::uint32_t dst = bus_read_u32(slot);
        if (dst < 0x06000000u || dst + 0x400u + 0x60u > 0x06018000u || (dst & 3u)) continue;
        for (std::uint32_t i = 0; i < 0x60u; i += 4) {
            bus_write_u32(dst + i, bus_read_u32(slot + 8u + i));
            bus_write_u32(dst + 0x400u + i, bus_read_u32(slot + 0x68u + i));
        }
    }
    bus_write_u8(kSlots, 0);
}

// After the text step or a phase's map entries: the next phase, or the end.
int next_phase(ArmCpuState* cpu) {
    const int period = bus_read_u8(kS + 2u), phase = bus_read_u8(kS + 3u);
    if (bus_read_u16(kLatched) != 0 && period > 1 && phase + 1 < period && period <= 16 && g.phases > 0 && g.cm != 7) {
        // Lines left before the next frame's line 0 (the PPU renders per
        // line: VRAM written later tears that frame). Too few: stop here,
        // in the native mid-batch state.
        const unsigned vc = bus_read_u16(kVcount) & 0xFFu;
        const unsigned left = vc >= 160 ? (228u - vc) : 0u;
        if (left < 20) {
            static int cuts = 0;
            if (cuts++ < 16)
                std::fprintf(stderr, "[mother3:menu-text] chain cut (menu %u, vcount %u, phase %d/%d)\n", g.cm, vc, phase + 1,
                             period);
            return finish(cpu);
        }
    }
    if (bus_read_u16(kLatched) != 0 && period > 1 && phase + 1 < period && period <= 16) {
        flush_pool();
        bus_write_u8(kS + 3u, std::uint8_t(phase + 1));
        bus_write_u8(kBudget, bus_read_u8(kS + 0x10u + std::uint32_t(phase + 1)));
        ++g.phases;
        cpu->R[0] = kT;
        call(cpu, kFnRender, Step::AfterRender);
        return 1;
    }
    if (g.phases > 0) {
        // The batch is complete: its last phase to VRAM, with the map.
        flush_pool();
        // The map buffer goes up with it: a scroll asks for that (T+0x76DD
        // bit 0) and the VBlank repeats it; when the menu opens the engine
        // uploads the buffer itself two frames later (measured), so the
        // list would sit empty on the new screen until then.
        if (bus_read_u16(kLatched) != 0 && (g.cm == 7 || map_upload_ok(g.cm))) {
            cpu->R[0] = kMapBuffer;
            cpu->R[1] = kMapVram;
            cpu->R[2] = 30;
            cpu->R[3] = 20;
            call(cpu, kFnMapUpload, Step::AfterUpload);
            return 1;
        }
    }
    return finish(cpu);
}

int on_text(ArmCpuState* cpu) {
    if (g.step == Step::PassThrough && g.epoch == g_runtime_state_epoch) {
        g.step = Step::AfterText;   // the original body runs, then returns to the pad
        return 0;
    }
    restore_overclock();
    g.step = Step::Idle;
    // Only with the menu's CPU speed-up (menu_overclock): at hardware speed
    // the chain would run past the next VBlank, whose flush would then step
    // the phase under it.
    if (g_runtime_overclock < 8u || bus_read_u8(kEngineMode) != 9) return 0;
    const unsigned cm = bus_read_u8(kCurrentMenu);
    if (cm == 7 ? !enabled() : (cm >= 0x10 || !menu_text_enabled())) return 0;
    g.lr = cpu->R[14];
    g.sp = cpu->R[13];
    g.epoch = g_runtime_state_epoch;
    g.phases = 0;
    g.cm = cm;
    if (cm != 7) {
        g.saved_oc = g_runtime_overclock;
        g_runtime_overclock = clock_factor();
        g.turbo = true;
    }
    static std::uint32_t logged_menus = 0;
    if (!(logged_menus & (1u << (cm & 31)))) {
        logged_menus |= 1u << (cm & 31);
        std::fprintf(stderr, "[mother3:menu-text] chain on in menu %u (vcount %u)\n", cm, unsigned(bus_read_u16(kVcount) & 0xFFu));
    }
    call(cpu, kFnText, Step::PassThrough);
    return 1;
}

int on_pad(ArmCpuState* cpu) {
    if (g.step == Step::Idle) return 0;
    if (g.epoch != g_runtime_state_epoch) {   // a state load replaced the CPU state
        restore_overclock();
        g.step = Step::Idle;
        return 0;
    }
    // A native call of the pad nested inside the chained body (deeper stack):
    // its own bx lr runs, the chain goes on.
    if (cpu->R[13] < g.sp) return 0;
    if (cpu->R[13] != g.sp || g.step == Step::PassThrough) {
        static int logged = 0;
        if (logged++ < 8)
            std::fprintf(stderr, "[mother3:menu-text] chain dropped (step %d, sp %08X != %08X)\n", int(g.step),
                         unsigned(cpu->R[13]), unsigned(g.sp));
        if (cpu->R[13] == g.sp) return finish(cpu);   // back to the hooked call's caller, not a stale LR
        restore_overclock();
        g.step = Step::Idle;
        return 0;
    }
    switch (g.step) {
    case Step::AfterText:
    case Step::AfterMap:
        return next_phase(cpu);
    case Step::AfterRender:
        cpu->R[0] = kT;
        call(cpu, kFnMap, Step::AfterMap);
        return 1;
    case Step::AfterUpload:
        return finish(cpu);
    default:
        g.step = Step::Idle;
        return 0;
    }
}

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu) return 0;
    if (addr == kFnText) return on_text(cpu);
    if (addr == kFnPad) return on_pad(cpu);
    return 0;
}

struct Register {
    Register() {
        gba_mod_register_function_entry_plugin(kHookId, kFnText, 1, hook);
        gba_mod_register_function_entry_plugin(kHookId, kFnPad, 1, hook);
        gba_mod_set_function_hook_enabled(kHookId, 1);
    }
} register_hooks;

} // namespace
} // namespace mother3
