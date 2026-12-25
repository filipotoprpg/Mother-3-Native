// Port options of round 24 (Melhorias > Opções do jogo), persisted by the
// engine in config.ini [Enhancements] (see src/main.cpp kGameItems).
#pragma once

namespace mother3::options {

// "Mapa rápido": holding R in the field shows the area map over the game
// (src/mother3_quick_map.cpp). Default on. MOTHER3_QUICK_MAP=0/1 overrides.
bool quick_map();
void set_quick_map(bool on);

// "Diário de batalha: frente e costas": a monster registered in the battle
// memory shows both its front and its back sprite. Default off (the game's
// own rule: each side only once met that way). MOTHER3_MEMORY_BOTH=0/1 overrides.
bool memory_both_sides();
void set_memory_both_sides(bool on);

}  // namespace mother3::options
