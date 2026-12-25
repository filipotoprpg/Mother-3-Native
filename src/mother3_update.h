// mother3_update.h -- Ajuda > "Verificar atualizações".
//
// Nothing here runs by itself: only that menu item asks GitHub for the latest
// release of the port (one request; nothing about the player is sent). A newer
// one is offered; "Atualizar" downloads its installer into the game's own
// folder (.atualizacao), checks its size and SHA-256 against what GitHub
// states, starts it with --update (tools/installer) and closes the game. The
// installer waits for that, replaces the game's files (saves and settings
// stay) and opens the game again.
#pragma once

namespace mother3::update {

// At the start of the program: removes what an earlier update left behind.
void start();

// "Versão 1.0.1" (the VERSION file), for Ajuda > Sobre.
const char* version_line();

#if defined(GBARECOMP_RUNTIME_UI)
// RunOptions::ui_game_* callbacks (all on the overlay's thread).
void draw_help_item();
void draw_window();
bool window_open();
bool window_back();      // controller B, the menu key: true when it closed the window
bool quit_requested();   // the installer is running and waits for this process to end
#endif

}  // namespace mother3::update
