// save_seams.h -- small, generic battery-save seams a game can read.
//
// Game code has no other way to learn where the runtime keeps the battery
// save, nor that the machine was replaced under it (Reiniciar jogo, or a test
// tool's image). These accessors are host-side only and change no guest
// behaviour. The runtime feeds them (runtime.cpp); tests feed them directly.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gba { class GbaSave; }

namespace gbarecomp {

// The battery save file the runtime reads at start and flushes to: game.toml
// [save].path, --save / --save-path, else <rom> with the extension .sav.
// Empty until run_game has resolved it (or when the cartridge has no save).
std::string runtime_save_path();
void runtime_set_save_path(const std::string& path);   // runtime-internal

// The battery save path the runtime derives when none is configured:
// `explicit_path` when non-empty, else `rom` with its extension replaced by
// ".sav" (empty when both are empty).
std::string derive_battery_save_path(const std::string& explicit_path,
                                     const std::string& rom);

// Bumped every time the emulated machine is replaced: Reiniciar jogo, and the
// test tools' image loads. A game that keeps host-side bookkeeping about guest
// state compares it with the value it last saw. Starts at 0; never decreases.
std::uint64_t runtime_restore_generation();
void runtime_note_restore();                            // runtime-internal

// Machine-state capture guard (opt-in). A game that keeps host-side state
// across a guest frame boundary (for example a chained guest call that spans
// a lag frame) installs a guard; while it returns a reason (non-null), a
// capture taken now would restore into a machine whose host half is gone, and
// the test tools' savestate_save is refused with the reason. Null guard (the
// default): captures are never blocked.
using StateCaptureGuard = const char* (*)();
void runtime_set_state_capture_guard(StateCaptureGuard guard);
// The guard's reason, or nullptr when a capture is safe now.
const char* runtime_state_capture_blocked();

// Host notices from game code (opt-in): short user-facing messages (a toast
// in the windowed UI; "notice: <text>" on stdout otherwise). Thread-safe;
// the runtime drains the queue on its host pump. At most 16 are queued.
void runtime_post_notice(const std::string& text, float seconds = 4.0f);
struct RuntimeNotice {
    std::string text;
    float seconds = 4.0f;
};
// Moves every queued notice into `out` (runtime-internal; tests).
std::size_t runtime_take_notices(std::vector<RuntimeNotice>* out);

// Runs `load` (a machine restore). When `keep_live_chip` is true and the load
// succeeds, the battery chip's stored bytes and dirty flag are put back as
// they were before it (only the chip's command state follows the restored
// machine), so the restore can neither roll back nor later rewrite the
// battery save. Reiniciar jogo and the test tools always keep the live chip.
// Returns load's result.
bool run_restore_keeping_battery(gba::GbaSave& chip, bool keep_live_chip,
                                 const std::function<bool()>& load);

}  // namespace gbarecomp
