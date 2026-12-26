// main.cpp — FRLG multi-variant entry point (FireRed / LeafGreen).
//
// One source file backs every variant; the build picks the game via
// compile-defs set in CMakeLists.txt (add_gba_variant):
//
//   GBARECOMP_BUILTIN_NAME      e.g. "Pokemon FireRed (USA)"
//   GBARECOMP_BUILTIN_SHA1      expected ROM sha1 (hash gate)
//   GBARECOMP_DEFAULT_GAME_CONFIG  variants/<name>/game.toml
//   GBARECOMP_DEFAULT_DEBUG_PORT / GBARECOMP_WINDOW_TITLE  (read by runtime)
//
// Every gbarecomp game binary takes BOTH a BIOS and a ROM at launch
// (see ../gbarecomp/PRINCIPLES.md "BIOS is sacred"). The CLI accepts:
//
//   <Variant>Recomp [--bios <path>] [--rom <path>] [game.toml]
//
// All three are optional on the command line; missing values are pulled
// from game.toml. Hashes are verified before any code runs.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "runtime.h"
#include "runtime_arm.h"
#include "ui_text.h"
#include "win_paths.h"
#include "mother3_extended_view.h"
namespace mother3 { void rom_fixups(std::uint8_t* rom, std::size_t size); }   // mother3_rom_fixups.cpp
#include "mother3_hd_boot.h"
#include "mother3_language.h"
#include "mother3_save_names.h"
#include "mother3_save_slots.h"
#include "mother3_save_view.h"
#include "mother3_discord.h"
#include "mother3_debug_menu.h"
#include "mother3_update.h"
#include "mother3_ui_font.h"
#include "mother3_audio_mix.h"
#include "mother3_challenges.h"
#include "mother3_secret_room.h"
#include "mother3_options.h"
#include "mother3_quick_map.h"
#include "mother3_scroll_view.h"
#include "ini_section.h"
#include <cstdlib>
#include <filesystem>
#if defined(GBARECOMP_RUNTIME_UI)
#include "recomp_runtime_ui.h"   // RecompRuntimeUiItem (Melhorias > Opções do jogo)
#endif
// Emerald leftovers (flash RAM dispatch + extended view) only link when the
// Emerald sources/generated symbols are in the build. They are hard-wired to
// Emerald ROM addresses and are meaningless for MOTHER 3, so they are off
// unless MOTHER3RECOMP_EMERALD_GLUE is defined.
#if defined(MOTHER3RECOMP_EMERALD_GLUE)
#include "emerald_extended_view.h"

extern "C" void gf_ReadFlash1(void);
extern "C" void gf_ReadFlash_Core(void);
#endif

#ifndef GBARECOMP_BUILTIN_NAME
#define GBARECOMP_BUILTIN_NAME "GBA cartridge"
#endif
#ifndef GBARECOMP_BUILTIN_SHA1
#define GBARECOMP_BUILTIN_SHA1 ""
#endif
#ifndef GBARECOMP_WINDOW_TITLE
#define GBARECOMP_WINDOW_TITLE "gbarecomp"
#endif
#ifndef GBARECOMP_BUILTIN_CRC32
#define GBARECOMP_BUILTIN_CRC32 0
#endif
#ifndef GBARECOMP_BUILTIN_REGION
#define GBARECOMP_BUILTIN_REGION ""
#endif
#ifndef GBARECOMP_BOXART
#define GBARECOMP_BOXART ""
#endif

#if defined(GBAGAME_RECOMP_UI)
#include "game_launcher_boot.h"
#endif

namespace {

#if defined(MOTHER3RECOMP_EMERALD_GLUE)
bool ram_matches_rom(uint32_t ram_pc, uint32_t rom_pc, uint32_t size) {
    for (uint32_t offset = 0; offset < size; ++offset) {
        if (bus_read_u8(ram_pc + offset) != bus_read_u8(rom_pc + offset)) {
            return false;
        }
    }
    return true;
}

// Emerald copies two position-independent flash routines from ROM to moving
// stack slots. Fixed RAM dispatch aliases would be unsafe because those slots
// are reused. Canonicalize only byte-for-byte matches against the hash-gated
// ROM routines; ReadFlash1 additionally has a stable live callback pointer.
int emerald_ram_dispatch(uint32_t pc, int thumb) {
    constexpr uint32_t kReadFlash1Rom = 0x082E1A6Cu;
    constexpr uint32_t kReadFlash1Callback = 0x03007844u;
    constexpr uint32_t kReadFlashCoreRom = 0x082E1AB0u;
    constexpr uint32_t kReadFlashCoreSize = 0x22u;

    if (!thumb) return 0;
    if (bus_read_u32(kReadFlash1Callback) == (pc | 1u) &&
        ram_matches_rom(pc, kReadFlash1Rom, 4u)) {
        gf_ReadFlash1();
        return 1;
    }
    if (ram_matches_rom(pc, kReadFlashCoreRom, kReadFlashCoreSize)) {
        gf_ReadFlash_Core();
        return 1;
    }
    return 0;
}
#else  // !MOTHER3RECOMP_EMERALD_GLUE
#if defined(MOTHER3_OVERLAY_SLOTS)
}  // namespace
void mother3_register_overlay_slots();   // src/mother3_overlay_slots.cpp
namespace {
#endif
extern "C" int runtime_has_static_entry(uint32_t pc, int thumb);
extern "C" void runtime_dispatch(uint32_t target_pc);

// MOTHER 3's save library (libc.s, the AGB flash driver) copies three
// position-independent THUMB routines onto the stack and runs them there:
// sub_080911D8 copies sub_080911D4 (ReadFlash1: ldrb r0,[r0]; bx lr) and
// stores its address+1 in gUnknown_02015E14; sub_0809123C copies
// sub_08091218 (ReadFlash_Core, 0x24 bytes); sub_08091308 / sub_080913A0 copy
// sub_080912D8 (VerifyFlash_Core, 0x30 bytes). The stack slot moves with the
// caller's depth (0x03006D44 / 0x03006D80 at power-on, 17 places over the
// game), so no fixed RAM entry can describe them and the power-on bridged
// both through the interpreter (coverage NOT_STATIC since round 1; game.toml
// notes them). Like Emerald's flash glue above: a RAM PC whose bytes equal one
// of these ROM routines byte for byte runs that routine's static
// recompilation (no literal pool, relative branches only: identical
// behaviour, and the cycle model charges no code-fetch wait states). Any
// mismatch falls through to normal dispatch. MOTHER3_RAM_FLASH_DISPATCH=0: off.
bool ram_matches_rom(uint32_t ram_pc, uint32_t rom_pc, uint32_t size) {
    for (uint32_t offset = 0; offset < size; ++offset) {
        if (bus_read_u8(ram_pc + offset) != bus_read_u8(rom_pc + offset)) {
            return false;
        }
    }
    return true;
}

int mother3_ram_dispatch(uint32_t pc, int thumb) {
    struct Routine { uint32_t rom; uint32_t size; uint32_t callback; uint32_t first; };
    // first: the routine's first word (a one-read filter: this runs for every
    // RAM dispatch, the IRQ core and SoundMainRAM included)
    static constexpr Routine kRoutines[] = {
        {0x080911D4u, 0x04u, 0x02015E14u, 0x47707800u},   // ReadFlash1 (and its live callback pointer)
        {0x08091218u, 0x24u, 0u, 0x1C04B510u},            // ReadFlash_Core
        {0x080912D8u, 0x30u, 0u, 0x1C05B530u},            // VerifyFlash_Core
    };
    // Not here: the HBlank slot 0x03004B14 (sub_08005900 DMA-copies 0x100 bytes
    // of one of five ROM handlers); sub_0803D474 is 0x128 bytes long, so its
    // RAM copy reads the last literals from the next slot (0x03004C14) and is
    // not equivalent to its ROM recompilation.
    if (!thumb) return 0;
    // two halfword reads: a THUMB copy is only halfword aligned (a misaligned
    // word read would rotate)
    const uint32_t first = bus_read_u16(pc) | (uint32_t(bus_read_u16(pc + 2u)) << 16);
    for (const Routine& r : kRoutines) {
        if (first != r.first) continue;
        if (r.callback && bus_read_u32(r.callback) != (pc | 1u)) continue;
        if (!runtime_has_static_entry(r.rom, 1)) continue;
        if (!ram_matches_rom(pc, r.rom, r.size)) continue;
        runtime_dispatch(r.rom);   // THUMB already set: the ROM routine's recompilation
        return 1;
    }
    return 0;
}
#endif  // MOTHER3RECOMP_EMERALD_GLUE

// The GBA buttons named by what they do in MOTHER 3 (controls window, help),
// KEYINPUT order: A, B, Select, Start, Right, Left, Up, Down, R, L.
// keybinds.ini keys stay a, b, select, ...
constexpr const char* kMother3ButtonLabels[10] = {
    "Confirmar",                       // A
    "Cancelar / Correr",               // B (held: run)
    "Ver vida do grupo",               // Select: the party's HP box
    "Abrir menu do jogo",              // Start
    "Direita", "Esquerda", "Cima", "Baixo",
    "Mapa / Trocar personagem",        // R: map in the field, next character in menus
    "Confirmar / Trocar personagem",   // L (fixed): like A in the field,
                                       // previous character in menus
};

// ---- Salvamento automático (99 save slots + AUTO, src/mother3_save_slots.cpp)
// One BOOL item under Melhorias > Opções do jogo, persisted by the engine as
// config.ini [Enhancements] autosave (RunOptions::ui_extra_persist_keys).
// The game also reads that key at start (headless runs have no menu bar);
// MOTHER3_AUTOSAVE=0/1 overrides both (tests).
constexpr const char* kAutosaveKey = "mother3.autosave";
// Discord Rich Presence (src/mother3_discord.cpp), config.ini [Enhancements]
// discord_presence; MOTHER3_DISCORD=0/1 overrides it (tests).
constexpr const char* kDiscordKey = "mother3.discord";
// Round 24 (src/mother3_options.cpp): config.ini [Enhancements] quick_map
// (default on), memory_both_sides (default off).
constexpr const char* kQuickMapKey = "mother3.quick_map";
constexpr const char* kMemoryBothKey = "mother3.memory_both_sides";
// Round 33 (src/mother3_audio_mix.cpp): config.ini [Enhancements] smooth_music
// (default on), no_menu_music (default off).
constexpr const char* kSmoothMusicKey = "mother3.smooth_music";
constexpr const char* kNoMenuMusicKey = "mother3.no_menu_music";
// Round 34 (src/mother3_challenges.cpp): config.ini [Enhancements] level1_run,
// hard_mode (both default off).
constexpr const char* kLevel1Key = "mother3.level1_run";
constexpr const char* kHardModeKey = "mother3.hard_mode";
#if defined(GBARECOMP_RUNTIME_UI)
// (round 34) the order and the sections the user asked for; kGamePersistKeys
// below goes by position: keep both in the same order.
const RecompRuntimeUiItem kGameItems[] = {
    {kDiscordKey, "Opções gerais", "Mostrar atividade no Discord",
     "Mostra no seu perfil do Discord o capítulo, o lugar (ou a batalha) e há quanto tempo você está jogando.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kAutosaveKey, "Qualidade de vida", "Salvamento automático",
     "Salva no espaço AUTO sempre que você entra em uma nova área.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kQuickMapKey, "Qualidade de vida", "Mapa rápido",
     "Segure R durante a exploração para ver o mapa no meio da tela, por cima do jogo. Desligado, o R abre o mapa na tela própria, como no original.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kSmoothMusicKey, "Outros", "Melhor Transição de Música",
     "Quando a música de uma área dá lugar à versão dela de outra área (por exemplo, a do Vale Saturno e a da caverna ao lado), a nova continua do ponto em que a outra estava, em vez de recomeçar.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kNoMenuMusicKey, "Outros", "Remover Música dos Menus",
     "Os menus de itens, de estado e os demais do menu principal deixam de tocar a música própria, e a música da área continua tocando. Lojas e outros menus não mudam.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kMemoryBothKey, "Outros", "Desenhos Diário de Batalha",
     "Mostra os dois lados de cada monstro já registrado no diário de batalha, sem precisar encontrá-lo de frente e de costas.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kLevel1Key, "Desafios", "Jogatina nível 1",
     "Os personagens que lutam ficam no nível 1 durante todo o jogo e não ganham experiência. Ao ligar, quem estiver acima do nível 1 volta para o nível 1 (em qualquer jogo carregado). Desligar não devolve os níveis anteriores.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {kHardModeKey, "Desafios", "Modo difícil",
     "O modo difícil do próprio jogo, que normalmente só é ativado ao dar o nome HARD MODE no início: os inimigos têm o dobro de HP e muito mais velocidade. Vale a partir da próxima batalha.",
     RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
};
#endif
const char* const kGamePersistKeys[] = {"discord_presence", "autosave", "quick_map", "smooth_music", "no_menu_music",
                                        "memory_both_sides", "level1_run", "hard_mode"};

int game_ui_get(const char* key, int* value) {
    if (key && std::strcmp(key, kLevel1Key) == 0) {
        *value = mother3::challenges::level1_run() ? 1 : 0;
        return 1;
    }
    if (key && std::strcmp(key, kHardModeKey) == 0) {
        *value = mother3::challenges::hard_mode() ? 1 : 0;
        return 1;
    }
    if (key && std::strcmp(key, kSmoothMusicKey) == 0) {
        *value = mother3::audiomix::smooth_music() ? 1 : 0;
        return 1;
    }
    if (key && std::strcmp(key, kNoMenuMusicKey) == 0) {
        *value = mother3::audiomix::no_menu_music() ? 1 : 0;
        return 1;
    }
    if (key && std::strcmp(key, kQuickMapKey) == 0) {
        *value = mother3::options::quick_map() ? 1 : 0;
        return 1;
    }
    if (key && std::strcmp(key, kMemoryBothKey) == 0) {
        *value = mother3::options::memory_both_sides() ? 1 : 0;
        return 1;
    }
    if (key && std::strcmp(key, kDiscordKey) == 0) {
        *value = mother3::discord::enabled() ? 1 : 0;
        return 1;
    }
    if (!key || std::strcmp(key, kAutosaveKey) != 0) return 0;
    *value = mother3::saveslots::autosave_enabled() ? 1 : 0;
    return 1;
}
int game_ui_set(const char* key, int value) {
    if (key && std::strcmp(key, kLevel1Key) == 0) {
        mother3::challenges::set_level1_run(value != 0);
        return 1;
    }
    if (key && std::strcmp(key, kHardModeKey) == 0) {
        mother3::challenges::set_hard_mode(value != 0);
        return 1;
    }
    if (key && std::strcmp(key, kSmoothMusicKey) == 0) {
        mother3::audiomix::set_smooth_music(value != 0);
        return 1;
    }
    if (key && std::strcmp(key, kNoMenuMusicKey) == 0) {
        mother3::audiomix::set_no_menu_music(value != 0);
        return 1;
    }
    if (key && std::strcmp(key, kQuickMapKey) == 0) {
        mother3::options::set_quick_map(value != 0);
        return 1;
    }
    if (key && std::strcmp(key, kMemoryBothKey) == 0) {
        mother3::options::set_memory_both_sides(value != 0);
        return 1;
    }
    if (key && std::strcmp(key, kDiscordKey) == 0) {
        mother3::discord::set_enabled(value != 0);
        return 1;
    }
    if (!key || std::strcmp(key, kAutosaveKey) != 0) return 0;
    mother3::saveslots::set_autosave_enabled(value != 0);
    return 1;
}

void init_save_slots(const char* argv0, gbarecomp::RunOptions& opts) {
    const char* const sha1 = mother3::lang::rom_sha1();
    mother3::saveslots::enable(sha1);
    std::filesystem::path cfg = "config.ini";
    if (argv0 && *argv0) {
        std::filesystem::path p(argv0);
        if (p.has_parent_path()) cfg = p.parent_path() / "config.ini";
    }
    static const gbarecomp::PersistedBool persisted[] = {{kAutosaveKey, "autosave"},
                                                        {kDiscordKey, "discord_presence"},
                                                        {kQuickMapKey, "quick_map"},
                                                        {kMemoryBothKey, "memory_both_sides"},
                                                        {kSmoothMusicKey, "smooth_music"},
                                                        {kNoMenuMusicKey, "no_menu_music"},
                                                        {kLevel1Key, "level1_run"},
                                                        {kHardModeKey, "hard_mode"}};
    mother3::challenges::enable(sha1);
    mother3::secretroom::enable(sha1);
    gbarecomp::ini_apply_persisted_bools(cfg.string(), "Enhancements", persisted,
                                         sizeof(persisted) / sizeof(persisted[0]), game_ui_set);
    if (const char* e = std::getenv("MOTHER3_AUTOSAVE"); e && *e)
        mother3::saveslots::set_autosave_enabled(*e != '0');
    if (const char* e = std::getenv("MOTHER3_DISCORD"); e && *e)
        mother3::discord::set_enabled(*e != '0');
    mother3::discord::start(cfg.string());
    // "Depuração" menu (src/mother3_debug_menu.cpp): hidden and everything OFF
    // at each launch; the button code below shows it.
    mother3::debugmenu::enable(sha1);
    // Music / sound-effect volumes (src/mother3_audio_mix.cpp), Áudio menu.
    mother3::audiomix::enable(sha1, cfg.string().c_str());
    // The game's own letters in the menus, from the ROM (src/mother3_ui_font.cpp).
    mother3::uifont::enable(sha1);
#if defined(GBARECOMP_RUNTIME_UI)
    if (mother3::uifont::enabled()) {
        opts.ui_font_pixel_em = mother3::uifont::pixel_em();
        opts.ui_font_pixel_glyph = mother3::uifont::pixel_glyph;
        opts.ui_font_characters = mother3::uifont::characters;
    }
    opts.ui_game_audio_draw = mother3::audiomix::draw_audio_items;
    // Ajuda > Verificar atualizações (its window comes after the debug menu's).
    opts.ui_game_help_draw = mother3::update::draw_help_item;
    opts.ui_game_windows_draw = [] {
        mother3::debugmenu::draw_windows();
        mother3::update::draw_window();
        mother3::lang::draw_window();
    };
    opts.ui_game_windows_open = [] {
        return mother3::debugmenu::windows_open() || mother3::update::window_open() || mother3::lang::window_open();
    };
    opts.ui_game_windows_back = [] { return mother3::lang::window_back() || mother3::update::window_back(); };
    opts.ui_game_quit_requested = [] { return mother3::update::quit_requested() || mother3::lang::quit_requested(); };
    if (mother3::lang::installed_rom()) {
        opts.ui_game_last_menu_title = "Language";
        opts.ui_game_last_menu_draw = mother3::lang::draw_menu;
    }
    opts.ui_about_line = mother3::update::version_line();
    opts.ui_extra_items = kGameItems;
    opts.ui_extra_item_count = sizeof(kGameItems) / sizeof(kGameItems[0]);
    opts.ui_extra_persist_keys = kGamePersistKeys;
    opts.ui_get = game_ui_get;
    opts.ui_set = game_ui_set;
    if (mother3::debugmenu::enabled()) {
        opts.ui_game_menu_title = mother3::debugmenu::menu_title();
        opts.ui_game_menu_draw = mother3::debugmenu::draw_menu;
        opts.ui_game_status = mother3::debugmenu::status_text;
        // Up Up Down Down Left Right Left Right B A (KEYINPUT bits), on the
        // controller or the keyboard: Ajuda > Sobre tells it.
        static const std::uint8_t kDebugMenuCode[] = {6, 6, 7, 7, 5, 4, 5, 4, 1, 0};
        opts.button_code = kDebugMenuCode;
        opts.button_code_length = sizeof(kDebugMenuCode);
        opts.button_code_label = gbarecomp::tr("Código do menu Depuração:");
        opts.on_button_code = mother3::debugmenu::unlock;
    }
#endif
}

void print_usage() {
    std::printf(
        "%s [--bios <path>] [--rom <path>] [game.toml]\n"
        "\n"
        "Both BIOS and ROM are required (either via flags or via the\n"
        "[bios] / [rom] sections of game.toml). The runtime refuses\n"
        "to start unless both hash-verify.\n"
        "\n"
        "Default BIOS path: ../gbarecomp/bios/gba_bios.bin\n"
        "Default game config: " GBARECOMP_DEFAULT_GAME_CONFIG " (relative to CWD)\n",
        GBARECOMP_WINDOW_TITLE);
}

}  // namespace

int main(int argc, char** argv) {
    gbarecomp::normalize_windows_args(&argc, &argv);   // folders with any letters in their names (win_paths.h)
    mother3::lang::start(GBARECOMP_BUILTIN_SHA1, GBARECOMP_BUILTIN_CRC32);
    const char* const rom_sha1 = mother3::lang::rom_sha1();
    mother3::update::start();
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 ||
            std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        }
    }

#if defined(MOTHER3RECOMP_EMERALD_GLUE)
    g_runtime_ram_dispatch_hook = &emerald_ram_dispatch;
#else
    {
        const char* e = std::getenv("MOTHER3_RAM_FLASH_DISPATCH");
        if (!(e && e[0] == '0')) g_runtime_ram_dispatch_hook = &mother3_ram_dispatch;
    }
#endif
#if defined(MOTHER3_OVERLAY_SLOTS)
    mother3_register_overlay_slots();   // src/mother3_overlay_slots.cpp (PT-BR)
#endif

    // Built-in defaults so a standalone <Variant>Recomp.exe ships without
    // a sibling game.toml. The asset picker still validates against these
    // values; CLI / TOML can override.
    gbarecomp::RunOptions opts;
    opts.builtin_game_name = GBARECOMP_BUILTIN_NAME;
    opts.builtin_rom_sha1 = rom_sha1;
    // Where the installer (tools/installer) puts the two files, from the exe.
    opts.installed_bios = "gbarecomp/bios/gba_bios.bin";
    opts.installed_rom = mother3::lang::installed_rom();
    opts.rom_cache_filename = mother3::lang::rom_cache();
    opts.game_config = mother3::lang::game_config();
    bool own_rom = false;   // a named ROM keeps its own save beside it
    for (int i = 1; i < argc; ++i) own_rom = own_rom || std::strcmp(argv[i], "--rom") == 0;
    if (!own_rom) opts.battery_save = mother3::lang::battery_save();
    opts.ui_translate = mother3::lang::tr;
    // CRC32 of the pinned ROM (same dump the SHA-1 gates on); the
    // launcher's GAME card uses it for its "ROM verified" check.
    opts.builtin_rom_crc32 = mother3::lang::rom_crc32();
#if defined(MOTHER3RECOMP_EMERALD_GLUE)
    opts.mod_game_id       = "pokemon-emerald-us";
    opts.mod_owns_adaptive_view = true;
    opts.max_view_width = emerald::kMaxViewWidth;
    opts.max_resize_view_width = emerald::kMaxViewWidth;
    opts.max_resize_view_height = emerald::kMaxViewHeight;
    opts.resize_driven_view = true;
    opts.extended_view_init = emerald::install_extended_view;
    opts.extended_view_frame = emerald::update_extended_view;
#endif
    opts.freely_resizable_window = true;
    opts.launcher_expose_widescreen = false;
    opts.launcher_expose_adaptive_view = false;
    // MOTHER 3 field widescreen (src/mother3_*_view.cpp, docs/WIDESCREEN_MOTHER3.md).
    // Hash-gated to the JP / PT-BR ROMs. Host-side only: margins are authored
    // from guest RAM/VRAM/ROM; guest logic and memory are never changed.
    // Non-field screens (menus, battles, transitions) stay 240x160 + pillarbox.
    if (mother3::select_rom(rom_sha1)) {
        opts.max_view_width = mother3::kMaxViewWidth;           // up to 32:9 (569)
        opts.max_resize_view_width = mother3::kMaxViewWidth;
        opts.max_resize_view_height = 160;   // portrait growth not validated live yet
        opts.resize_driven_view = true;
        opts.extended_view_init = mother3::install_extended_view;
        opts.extended_view_frame = mother3::update_extended_view;
        opts.rom_fixups = mother3::rom_fixups;       // PT-BR data fixes (mother3_rom_fixups.cpp)
        opts.save_fixups = mother3::savenames::battery;   // the names' letters (mother3_save_names.h)
        opts.launcher_expose_widescreen = true;      // in-game "16:9"
        opts.launcher_expose_adaptive_view = true;   // in-game "Adaptive"
        // Zoom-out (RunOptions::max_view_height): the field/object layers
        // author extra rows above and below the native 160.
        opts.max_view_height = mother3::kMaxViewHeight;
    }
#if !defined(MOTHER3RECOMP_EMERALD_GLUE)
    // Controls window (docs/CONTROLS.md): the buttons by their MOTHER 3
    // purpose. L is fixed on its defaults (keyboard C, controller L shoulder)
    // and still sends GBA L: in the field the game treats it like A, in the
    // menus it switches to the previous character (R the next). Remapping it
    // to A would break that, so it has no row and keybinds.ini cannot move it.
    opts.gba_button_labels = kMother3ButtonLabels;
    opts.controls_gba_section_title = gbarecomp::tr("Botões");
    opts.controls_name_column_title = gbarecomp::tr("Ação");
    opts.fixed_gba_buttons = 1u << 9;   // L
#endif
    // 99 save slots + AUTO and the rest of the menus: variants/port_hooks.toml
    // declares the seams.
    init_save_slots(argc > 0 ? argv[0] : nullptr, opts);
    // PT-BR boot screens in HD (src/mother3_hd_boot.cpp, docs/HD_BOOT_SCREENS.md):
    // the player's own PNGs from <exe dir>/assets/hd/boot, shown at window
    // resolution over the recognised native screens with their native fades.
    // Presentation only; null for other ROMs.
    opts.hd_screens = mother3::hd_boot_catalog(rom_sha1);
    // PT-BR save / file screen (src/mother3_save_view.cpp, SAVE_DESIGN.md 2):
    // the game's save list recomposed on the presented picture (bars, header,
    // three rows, numbers, the frog). Presentation only; null for other ROMs
    // and with MOTHER3_SAVE_VIEW=0.
    opts.present_filter = mother3::save_view_filter(rom_sha1);
    // Round 24: the quick map ("Mapa rápido", holding R) drawn after it.
    opts.present_filter = mother3::quick_map_chain(opts.present_filter, rom_sha1);
    // Round 24: the scrolling text screens' rows above the text layer and cinema bars.
    opts.present_filter = mother3::scroll_view_chain(opts.present_filter, rom_sha1);
    opts.launcher_region   = (sizeof(GBARECOMP_BUILTIN_REGION) > 1)
                                 ? GBARECOMP_BUILTIN_REGION
                                 : nullptr;
    opts.launcher_boxart = (sizeof(GBARECOMP_BOXART) > 1)
                               ? GBARECOMP_BOXART
                               : nullptr;
    opts.launcher_game_config = GBARECOMP_DEFAULT_GAME_CONFIG;  // prefill ROM/BIOS

#if defined(GBAGAME_RECOMP_UI)
    std::vector<std::string> args(argv, argv + argc);
    game_settings_preboot(args, opts);   // the settings saved in config.ini
    std::vector<char*> av;
    av.reserve(args.size());
    for (auto& s : args) av.push_back(s.data());
    const int rc = gbarecomp::run_game(static_cast<int>(av.size()), av.data(), opts);
#else
    const int rc = gbarecomp::run_game(argc, argv, opts);
#endif
    mother3::lang::reopen_if_asked();
    return rc;
}
