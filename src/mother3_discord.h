// mother3_discord.h -- Discord Rich Presence for MOTHER 3 (PT-BR).
//
// A background thread reads the game state every 2 s and sends it to the
// local Discord client through its IPC pipe (\\.\pipe\discord-ipc-N, no SDK):
//   field / menus : "Capítulo N" / the room's place name (the game's own map
//                   name table, PT-BR), elapsed time since the game started
//   battle        : "Capítulo N" / "Batalhando contra <enemy>" (the game's
//                   enemy names)
//   title screens : "Tela Título"; the death screen: "Fim de Jogo".
// Read-only: it never writes guest memory. Windows only (a no-op elsewhere).
// Settings: config.ini [Enhancements] discord_presence (0/1, the menu item
// Melhorias > Opções do jogo > Discord Rich Presence) and discord_client_id
// (the Discord application whose name and "mother3" art asset are shown).
#pragma once

#include <string>

namespace mother3::discord {

// Starts the presence thread once (reads the client id from config.ini).
void start(const std::string& config_path);
bool enabled();
void set_enabled(bool on);

}  // namespace mother3::discord

namespace mother3 {
// The death screen ("Tentar novamente?") is laid out this frame
// (GameOverView, mother3_view_glue.cpp).
bool gameover_screen_active();
}  // namespace mother3
