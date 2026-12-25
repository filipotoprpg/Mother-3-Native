// mother3_audio_mix.h -- separate music and sound-effect volumes (round 18).
//
// The game's sound engine is the GBA's standard m4a: 10 music players
// (gMPlayTable, ROM 0x08120E1C). Players 0, 1 and 9 (10 tracks each) carry
// the music (field music, battle music, layers); players 2-8 the sound effects
// (measured: opening the menu sounds on player 5, A on player 6). Every
// track's output volume is computed by TrkVolPitSet (0x080903E8) from its
// volume, the player's fade/external volume (volX) and pan; a seam on it
// scales that result by the player's group volume, so the game's own fades
// keep working. At 100% / 100% the seam declines every call (the original
// runs: identical). Persisted in config.ini [Enhancements] music_volume /
// sfx_volume; env MOTHER3_MUSIC_VOLUME / MOTHER3_SFX_VOLUME override (tests).
#pragma once

#include <cstdint>

namespace mother3::audiomix {

void enable(const char* rom_sha1, const char* config_path);
// Start of every emulated frame: a changed volume makes the playing tracks
// recompute (MPT_FLG_VOLCHG).
void frame_tick();
int music_volume();   // 0..100
int sfx_volume();

// (round 33) "Transição suave de música": a song the game starts in place of
// its own variant (kVariants in the .cpp: Saturn Valley's song 116 and the
// cave's 115, the same score with more parts) goes on from where the other
// one was instead of from the start. Default on; config.ini [Enhancements]
// smooth_music; MOTHER3_SMOOTH_MUSIC=0/1 overrides.
bool smooth_music();
void set_smooth_music(bool on);
// (round 33) "Sem música nos menus": the status / goods menus (sub_080401BC,
// menu kinds 0-2) no longer fade the field music out and play "As You Wish"
// (song 83): the field music goes on. Shops, saving and naming keep theirs.
// Default off; config.ini [Enhancements] no_menu_music; MOTHER3_NO_MENU_MUSIC.
bool no_menu_music();
void set_no_menu_music(bool on);
// A song is being run ahead this frame (smooth music): the glue gives the
// guest CPU headroom (g_runtime_overclock), since the extra ticks run inside
// the VBlank handler and would otherwise cost the game a frame.
bool seeking();
// (round 34) The guest CPU speed-up still needed across the frame boundary (0:
// none): a variant positioned over more than one pass (fallback), or the
// field <-> pause-menu engine switch the sound now keeps running through (no
// menu music). The hooks raise g_runtime_overclock inside the frame themselves.
std::uint32_t turbo();

#if defined(GBARECOMP_RUNTIME_UI)
// RunOptions::ui_game_audio_draw: the two sliders under "Volume geral".
void draw_audio_items();
#endif

}  // namespace mother3::audiomix
