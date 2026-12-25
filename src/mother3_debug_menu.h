// mother3_debug_menu.h -- "Depuração": the PT-BR port's debug menu in the
// in-game menu bar (round 18). Hidden at every launch: the button code
// (main.cpp, told in Ajuda > Sobre) shows it until the game is closed.
//
// Battle: dano infinito, invencível, PP infinito, sem batalhas. Map:
// atravessar paredes, teleport to a room by its first door, the game's own
// debug room (893). Party: refill HP/PP, a character editor, money, give an
// item. Everything defaults to OFF at each launch and nothing here is saved in
// config.ini.
//
// Guest memory is written only by frame_tick() (start of each emulated frame,
// from update_extended_view), and only for an option that is ON or for a
// one-shot action. The UI callbacks run on the overlay's thread; they only
// queue requests and read a snapshot the tick takes.
//
// Headless tests (GBARECOMP_TEST_TOOLS builds only): MOTHER3_DEBUG_MENU=1 (the
// menu shown from the start), MOTHER3_DBG=ohko,god,pp,nobattle,noclip (options on from the
// start), MOTHER3_DBG_WARP=door:N | room:R:X:Y, MOTHER3_DBG_REFILL=1.
#pragma once

namespace mother3::debugmenu {

// PT-BR ROM only (no-op otherwise).
void enable(const char* rom_sha1);
bool enabled();
// Shows the menu until the game is closed (RunOptions::on_button_code). The
// notice for the player.
const char* unlock();
// Any option ON (autosave is suspended while one is).
bool active();
// Start of every emulated frame (update_extended_view).
void frame_tick();

#if defined(GBARECOMP_RUNTIME_UI)
// RunOptions::ui_game_menu_* callbacks.
const char* menu_title();   // a live text: "" while the menu is hidden
void draw_menu();
void draw_windows();
bool windows_open();
const char* status_text();
#endif

}  // namespace mother3::debugmenu
