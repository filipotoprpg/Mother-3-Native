// mother3_challenges.h -- "Desafios" options of the Melhorias menu (round 34).
//
// - Modo difícil: the PT-BR ROM's own Hard Mode (enemies with twice the HP and
//   four times the speed, normally only for a player named "HARD MODE") on at
//   any time. Hook: the name check at 0x08134A0E (English 0x0812A58C) answers
//   yes. Off: the name check runs as usual (naming yourself HARD MODE still
//   works). It is the translations' own code: the Japanese game has none, so
//   there the enemies' table itself carries the higher values meanwhile.
// - Jogatina nível 1: no experience from battles or scripts, every fighting
//   character (Flint, Lucas, Duster, Kumatora, Boney, Salsa, Claus) at level 1
//   for the whole game, joins included. Hooks: tellExperience 0x08060B54 (no
//   "N de experiência" text, no level-up calls), sub_0805BC8C 0x0805BC8C (no
//   XP added); the field tick puts characters above level 1 back to level 1
//   (switching it on, and a join at its story level the next field frame).
//
// Both persisted in config.ini [Enhancements] (hard_mode, level1_run).
#pragma once

#include <cstddef>
#include <cstdint>


namespace mother3::challenges {

void enable(const char* sha1);
// The cartridge's bytes in memory (from RunOptions::rom_fixups).
void set_rom(std::uint8_t* rom, std::size_t size);
bool hard_mode();
void set_hard_mode(bool on);
bool level1_run();
void set_level1_run(bool on);
// Start of each emulated frame (guest writes only while level1_run is on).
void frame_tick();

}  // namespace mother3::challenges
