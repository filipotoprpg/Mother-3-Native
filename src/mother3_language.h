// mother3_language.h -- "Language": the executable holds the game in Portuguese,
// English and Japanese (tools/share_languages.py), and one of them runs. The
// choice is config.ini [Enhancements] language (pt, en, ja) and covers the ROM,
// its code, the port's own texts and the pictures of the boot screens. Changing
// it opens the game again. The three share one set of saves (mother3_names.h).
#pragma once

#include <cstdint>
#include <string>

namespace mother3::lang {

enum Id : int { kPortuguese = 0, kEnglish = 1, kJapanese = 2, kLanguages = 3 };

// Before anything else: reads the choice and picks the language's code. A
// build with one fixed ROM (the other CMake targets) keeps that ROM's language.
void start(const char* builtin_sha1, std::uint32_t builtin_crc32);

int current();
const char* rom_sha1();
std::uint32_t rom_crc32();
// From the executable's folder; the first two are null in a one-ROM build.
const char* installed_rom();
const char* rom_cache();
const char* game_config();    // null: the build's own; "": none
// Where the ROM of a language is; empty: not in this installation.
std::string rom_path(int id);
// The battery save the three languages share; null: beside the ROM.
const char* battery_save();

// True for the ROM that runs when it is one of the three.
bool game(const char* sha1);

// The port's text `pt` in the current language (mother3_strings.inc); `pt`
// itself when it has no translation.
const char* tr(const char* pt);

// Every character of the texts in the current language (the menu's font).
std::string characters();

// The "Language" menu of the bar, its question window and the restart.
void draw_menu();
void draw_window();
bool window_open();
bool window_back();
bool quit_requested();
// After the game closed: opens it again in the chosen language.
void reopen_if_asked();

}  // namespace mother3::lang