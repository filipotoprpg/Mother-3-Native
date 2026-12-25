// mother3_save_slots.h -- MOTHER 3 99 save slots + AUTO (PT-BR build).
//
// The game keeps its own 2-slot save code. The host routes the game's two
// flash sector primitives (sub_08052208 read, sub_080522A8 program) and binds
// each of the game's two native save indices to a virtual slot 01..99: 01/02
// stay in the battery save (the chip, byte-compatible), 03..98 and AUTO (99)
// are one host file each (mother3_save_store.h). Decline-only hooks on the
// save engine's entry points (save, load, erase, copy, ending mark, global
// block, boot/rescan) give every sector access an operation context with a
// binding frozen at operation entry. AUTO is a native game save the game's own
// sub_080515DC writes, chained from the overworld frame step (nullsub_3).
//
// Design: (dev notes) (sections 1, 3); seams:
// [[mod_function_hook]] in variants/mother3ptbr/game.toml.
#pragma once

#include "mother3_save_format.h"

#include <cstdint>

namespace gbarecomp { struct ExtendedViewFrameInfo; }

namespace mother3::saveslots {

// Turns the seams on (PT-BR build; MOTHER3_SAVESLOTS=0 leaves the native game).
// Registration happens at static-init time; this only enables.
void enable(const char* rom_sha1);
bool enabled();

// Frame start (RunOptions::extended_view_frame, any view size): restore
// generation, chip re-sync, async writes, autosave arming and watchdog.
// view_height: the frame's view height (the list's band layout, for the
// worker prefetch's order).
void frame_tick(int view_height = 160);

// ---- list support (WP3/WP4) ----------------------------------------------
// The directory entry of virtual slot v (1..99); zero entry when empty.
save::Entry directory_entry(int v);
bool slot_valid(int v);
// Pages slot v into native index k (RAM entry, tag, window-colour bits).
// Refused (false) while a save operation is running.
bool page_native(int k, int v);
// The slot native index k is bound to (resolution rules, as an operation
// starting now would see it). *resolved = false: writes would be refused.
int native_binding(int k, bool* resolved = nullptr);
// Puts the identity view (01/02 in the RAM entries, no tags) back.
void restore_identity();
int last_written_slot();   // 1..99, 0 = none (index.mods)
int last_manual_slot();    // 1..98 (saved or loaded), default 1
int current_file();        // RAM byte: the file last loaded/saved, 0 = unknown

// ---- autosave (WP5) --------------------------------------------------------
void set_autosave_enabled(bool on);
bool autosave_enabled();
// The debug menu (mother3_debug_menu.cpp) suspends AUTO while one of its
// options is on, so a cheated state never lands in AUTO by itself.
void set_autosave_suspended(bool on);
std::uint64_t autosave_count();   // AUTO records handed to the writer this run

}  // namespace mother3::saveslots
