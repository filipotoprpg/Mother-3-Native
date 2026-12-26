// runtime.h — STUB. Glue that game binaries link against.
//
// Owns lifecycle: ROM load + hash verify, BIOS load, CPU + bus + PPU
// init, scheduler start, debug server start, main loop. The generated
// C from gba_recompile expects this header to provide the dispatch
// entry points and host-platform helpers it calls into.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace gbarecomp {

struct HdScreenCatalog;   // hd_screens.h
struct UiPixelGlyph;      // host_window.h

// Read-only state published to an opted-in game's extended-view policy once
// per emulated frame. The shared runtime owns the wider surface; the game owns
// the decision about whether the current scene has authentic margin content.
// Keeping this view deliberately small avoids exposing mutable bus internals.
struct ExtendedViewFrameInfo {
    std::uint64_t frame_count = 0;
    std::uint32_t view_width = 240;
    std::uint32_t extra_left = 0;
    std::uint32_t extra_right = 0;
    std::uint32_t view_height = 160;
    std::uint32_t extra_top = 0;
    std::uint32_t extra_bottom = 0;
    const std::uint8_t* io = nullptr;
    std::size_t io_size = 0;
};

// Read-only description of one presented picture, handed to an opted-in
// game's present filter (RunOptions::present_filter). The buffer it filters
// is RGB888, `width x height` (the expanded view when the view is wider or
// taller than 240x160); the native 240x160 picture sits at
// (native_left, native_top) inside it.
struct PresentFilterInfo {
    // ppu frame_count() of the picture. Presenting the same picture again
    // (pause, a menu over a held frame, a second screenshot) repeats the
    // value, so a filter can advance its own animation only on a change.
    std::uint64_t frame_count = 0;
    std::uint32_t native_left = 0;
    std::uint32_t native_top = 0;
    // True when the TCP `screenshot` command asked for the presented picture
    // ("present": true) rather than the window loop presenting it.
    bool screenshot = false;
};

// A game-authored pixel pass over the PRESENTED picture (see present_filter.h).
// Returns true when it changed the buffer.
using PresentFilterFn = bool (*)(std::uint8_t* rgb, std::uint32_t width,
                                 std::uint32_t height, const PresentFilterInfo* info);

// Per-game built-in defaults baked into a game runner at compile time.
// Lets a standalone release .exe (e.g. MinishCapRecomp.exe) ship
// without a sibling game.toml — the runtime falls back to these
// values when no TOML is found and no CLI override is supplied.
//
// All fields are optional. A null pointer / 0 means "no built-in" and
// the runtime keeps whatever it would have used otherwise (BIOS
// constants from GbaBios, empty ROM hash that forces the user to
// provide --config or --rom-sha1).
struct RunOptions {
    const char*   builtin_game_name = nullptr;
    const char*   builtin_rom_sha1  = nullptr;
    std::uint32_t builtin_rom_crc32 = 0;
    // Where an installation keeps the BIOS and the ROM, relative to the
    // executable's folder (AssetSpec::beside_exe). Null: only the picker's
    // remembered path.
    const char*   installed_bios = nullptr;
    const char*   installed_rom = nullptr;
    // One executable for several ROMs of one game (its languages): the game.toml
    // of the ROM that runs instead of the build's own ("": none), the file that remembers
    // its picked path instead of rom.cfg, and a battery save the ROMs share
    // (absolute). Null: the defaults.
    const char*   game_config = nullptr;
    const char*   rom_cache_filename = nullptr;
    const char*   battery_save = nullptr;

    // Non-null opts this game into the data-only .gbamod package catalog.
    // Packages target this stable ID plus builtin_rom_sha1 and may activate
    // only trusted callbacks statically registered by the game executable.
    const char* mod_game_id = nullptr;
    // Make a view feature authoritative over legacy TOML, CLI, and environment
    // inputs, including its fixed/initial width request. Games with unrelated
    // catalogs leave this false.
    bool mod_owns_adaptive_view = false;

    // Extended horizontal view is a game-owned enhancement capability, not a
    // generic emulator toggle. Values above the native 240 are the opt-in;
    // the default therefore makes stale config/environment settings inert.
    std::uint16_t max_view_width = 240;

    // A separate extended-view policy for games whose logical width follows
    // the live host-window aspect ratio. This ceiling is deliberately not
    // max_view_width: opting into resize-driven view does not also authorize
    // fixed --view-width modes. The launcher/CLI must explicitly opt in with
    // --resize-view; an accompanying --view-width may seed the initial
    // windowed aspect, while adaptive fullscreen follows the host display.
    std::uint16_t max_resize_view_width = 240;
    // Vertical margins require game-authored scenery/OBJ providers. This
    // independent opt-in leaves every existing game's height at 160.
    std::uint16_t max_resize_view_height = 160;
    bool resize_driven_view = false;

    // Ceiling for the player-facing aspect/zoom view (runtime_request_view,
    // the menu bar's Vídeo > Proporção/Zoom and config.ini [Enhancements]). Its width
    // ceiling is max_view_width; this is the matching height ceiling. Rows
    // beyond 160 render only game-authored content (tilemap/OBJ margin
    // providers with g_ws_authored_margin_layers), so the default 160 keeps
    // zoom-out disabled. Zoom-in (a host-side crop) needs no opt-in at all.
    std::uint16_t max_view_height = 160;

    // Host-window presentation policy, independent of extended guest view.
    // When true the player may freely reshape a window while SDL keeps the
    // native game image aspect-correct with letter/pillar boxing.
    bool freely_resizable_window = false;

    // Player-facing diagnostics. The counter reports actual presents per
    // second in the native window title; games may ship it enabled while
    // retaining the shared hotkey/menu toggle.
    bool show_fps_by_default = false;

    // Optional button code (KEYINPUT bit numbers, in order: 0 A, 1 B, 2 Select,
    // 3 Start, 4 Right, 5 Left, 6 Up, 7 Down, 8 R, 9 L) the window listens for,
    // on the controller or the keyboard, while playing and with the menu open.
    // Entered, it calls on_button_code on the main loop's thread between
    // frames; the text it returns is shown as a notice (null / "": none).
    // button_code_label: when set, Ajuda > Sobre shows it with the code below.
    const std::uint8_t* button_code = nullptr;
    std::size_t button_code_length = 0;
    const char* (*on_button_code)() = nullptr;
    const char* button_code_label = nullptr;

    // Player-facing names of the GBA buttons (controls window, help, conflict
    // texts), in KEYINPUT order: A, B, Select, Start, Right, Left, Up, Down,
    // R, L (10 entries; a null entry keeps the generic name). A game names
    // them by what they do in it. keybinds.ini keys never change.
    const char* const* gba_button_labels = nullptr;
    // Controls window: title of the GBA buttons' section and of the name
    // column (null: "Botões do GBA" / "Ação").
    const char* controls_gba_section_title = nullptr;
    const char* controls_name_column_title = nullptr;
    // GBA buttons (KEYINPUT bit mask, e.g. 1 << 9 for L) the player cannot
    // rebind: no row in the controls window, always on their defaults
    // (keyboard slot 1 and controller slot 1) whatever keybinds.ini says.
    std::uint16_t fixed_gba_buttons = 0;

    // Optional game-owned content initializer. Called exactly once, after the
    // first non-native view has been authorized and applied. For a fixed view
    // that is during startup; for resize-driven view it is deferred until the
    // host aspect first expands past 240. Keeping this null at 240 preserves
    // the generated function-entry fast path too.
    void (*extended_view_init)(std::uint32_t extra_left,
                               std::uint32_t extra_right) = nullptr;

    // Optional game-owned per-frame margin policy. It runs at the start of an
    // emulated frame, before scanline 0 is composed, and again immediately
    // after a live adaptive resize. Games may use the read-only PPU registers
    // above to select shared margin providers/pillarboxing. Null leaves the
    // established renderer behavior unchanged.
    void (*extended_view_frame)(const ExtendedViewFrameInfo* frame) = nullptr;

    // Optional game-owned data fix-ups of the verified cartridge image, applied
    // once after the ROM hash checks and before the bus sees it (e.g. a wrong
    // string in a translation's table). Code bytes must not be touched: the
    // generated C is compiled from the unpatched image. Null: the ROM as is.
    void (*rom_fixups)(std::uint8_t* rom, std::size_t size) = nullptr;
    // The same for a FLASH battery save read from its file, before the chip
    // gets it: the file itself changes only when the game saves.
    void (*save_fixups)(std::uint8_t* data, std::size_t size) = nullptr;

    // Optional HD screen overlay (hd_screens.h): player-supplied pictures for
    // a few full-screen moments (boot screens, a title logo), recognised by the
    // game's per-frame policy and drawn by the window at its own resolution,
    // under the menu bar. Presentation only; null (the default) = off, and
    // nothing is loaded or drawn.
    const HdScreenCatalog* hd_screens = nullptr;

    // Optional game-authored pass over the presented picture (present_filter.h):
    // called on a COPY of the frame just before the window presents it (both
    // windowed loops) and by the test build's `screenshot` command when it asks
    // for "present": true. It never sees or changes the
    // latched/canonical framebuffer, frame hashes, verify, framedumps or a
    // plain TCP screenshot. It may read guest memory but must not write it.
    // Null (the default) presents the frame byte-identically, with no copy.
    PresentFilterFn present_filter = nullptr;

    // This cartridge carries a solar sensor. Unlike the RTC there is no ROM
    // signature to detect one from, so it has to be declared. Games that leave
    // this false are unaffected; GBARECOMP_SOLAR still forces it on for
    // experiments, and RECOMP_SOLAR_OFF forces it off regardless.
    bool has_solar_sensor = false;

    // Optional game-owned light source for the cartridge solar sensor
    // (gba_solar.h). Emulating the sensor is a runner CAPABILITY; deciding
    // where light comes from is game POLICY, so anything with I/O — a camera,
    // a weather service — belongs in the game binary behind this seam and not
    // in the engine. Returns host brightness, 0 = dark, 255 = full sun.
    //
    // Sampled once per ADC conversion on the guest's thread, so it MUST be
    // non-blocking: a network-backed provider polls on its own thread and
    // answers from cache. Null leaves the sensor dark until a configured solar
    // hotkey is pressed, which is the pre-existing behaviour.
    //
    // SolarBrighter/SolarDimmer override this while set; SolarLive releases
    // the override. All three are unbound by default.
    std::uint8_t (*solar_provider)() = nullptr;

    // ---- game-owned items appended to the in-game settings menu -------------
    // The runtime builds the common surface (display, audio) from
    // recomp-ui's standard catalog, which necessarily knows nothing about any
    // one cartridge. A game with its own player-facing settings — Boktai's
    // light source, for instance — contributes them here instead of teaching
    // the engine about them, so the only alternative to a menu entry is not an
    // undocumented keystroke.
    //
    // ui_extra_items points at an array of recomp-ui `RecompRuntimeUiItem`,
    // deliberately typed as void* so runtime.h stays parseable (and RunOptions
    // stays one layout) in builds compiled without the runtime-UI headers. The
    // array and every string it references must outlive run_game().
    //
    // Keys the engine does not recognize fall through to these callbacks, which
    // return non-zero when they handled the key. Called on the main loop's
    // thread between frames, never mid-frame.
    const void* ui_extra_items      = nullptr;
    std::size_t ui_extra_item_count = 0;
    int (*ui_get)(const char* key, int* value_out) = nullptr;
    int (*ui_set)(const char* key, int value)      = nullptr;
    int (*ui_action)(const char* key)              = nullptr;
    // Greys an item out. Unlike the three above this is a positive answer
    // (non-zero = selectable), so a game that only wants to disable a couple
    // of keys returns 1 for everything else. Null = everything enabled.
    int (*ui_enabled)(const char* key)             = nullptr;
    // Optional, parallel to ui_extra_items (ui_extra_item_count entries): a
    // non-empty entry persists that BOOL item in config.ini [Enhancements]
    // under this key (read at menu-bar start and written when toggled), like
    // the engine's own settings. Null / empty entries are not persisted.
    const char* const* ui_extra_persist_keys = nullptr;
    // Text-valued settings (recomp-ui's RECOMP_RUNTIME_UI_TEXT). ui_get_text
    // fills buf NUL-terminated; ui_set_text returns non-zero if it accepted the
    // value. A postal code or a server address is neither a number nor a fixed
    // choice, and stepping one with -/+ is unusable.
    int (*ui_get_text)(const char* key, char* buf, std::size_t buf_len) = nullptr;
    int (*ui_set_text)(const char* key, const char* value) = nullptr;

    // Optional game-drawn top-level menu of the in-game menu bar
    // (GBARECOMP_RUNTIME_UI builds; ignored elsewhere). With a title and a
    // draw callback the bar adds a menu titled ui_game_menu_title after its
    // own settings menu and calls ui_game_menu_draw between BeginMenu and
    // EndMenu (plain Dear ImGui calls on the engine's ImGui context).
    // ui_game_windows_draw runs on every overlay frame (the game's own
    // windows); while ui_game_windows_open answers true the bar treats them
    // like its own windows (modal overlay, pause while open, frames kept
    // coming). ui_game_status returns a short text for the right side of the
    // bar ("" or null = none). All of them run on the thread that draws the
    // overlay: they must not touch guest memory, only queue requests.
    const char* ui_game_menu_title = nullptr;
    // Optional extra items the game draws in the bar's Áudio menu, under the
    // engine's own volume (e.g. the game's music / sound-effect mix).
    void (*ui_game_audio_draw)() = nullptr;
    void (*ui_game_menu_draw)() = nullptr;
    void (*ui_game_windows_draw)() = nullptr;
    bool (*ui_game_windows_open)() = nullptr;
    const char* (*ui_game_status)() = nullptr;
    // ui_game_help_draw: the game's own items in the Ajuda menu. The controller's
    // B and the menu key ask ui_game_windows_back to close a game window (true:
    // it did). Once ui_game_quit_requested answers true the program ends, as
    // with Jogo > Sair. ui_about_line: one more line in Ajuda > Sobre.
    void (*ui_game_help_draw)() = nullptr;
    bool (*ui_game_windows_back)() = nullptr;
    bool (*ui_game_quit_requested)() = nullptr;
    const char* ui_about_line = nullptr;
    // One more top-level menu after Ajuda (e.g. the language).
    const char* ui_game_last_menu_title = nullptr;
    void (*ui_game_last_menu_draw)() = nullptr;
    // The interface in another language (ui_text.h): the text for one written
    // in the sources. Null: as written.
    const char* (*ui_translate)(const char* text) = nullptr;

    // Optional pixel font for the in-game menu bar (GBARECOMP_RUNTIME_UI
    // builds), made of the game's own glyphs: ui_font_pixel_em font pixels per
    // em, every glyph (ASCII, Latin-1 letters, em dash, bullet) asked from
    // ui_font_pixel_glyph on that grid. It is called while the menu bar
    // attaches (after the cartridge is mapped, before the guest runs). Not set
    // or not usable: the port's own UI font.
    int ui_font_pixel_em = 0;
    bool (*ui_font_pixel_glyph)(unsigned codepoint, UiPixelGlyph* out) = nullptr;
    // Characters (UTF-8) to load besides those, e.g. another writing system;
    // screen pixels per font pixel at 1080p.
    std::string (*ui_font_characters)() = nullptr;
    float ui_font_pixel_scale = 1.5f;

    // Requests recomp-ui's physically-small/high-density touch presentation:
    // near-full-screen panels, larger hit targets, and touch-oriented footer
    // copy. False preserves the desktop/TV presentation for existing games.
    bool ui_touch_friendly = false;

    // Game/device calibration beneath the user-facing gyro multiplier.
    // A menu value of 1.00x means this game's authored baseline; 0.75 here
    // makes that baseline 75% of the engine's raw sensor conversion while the
    // player-facing value remains centered on 1.00x.
    float gyro_sensitivity_calibration = 1.0f;

    // ---- pre-boot launcher identity (launcher_seam.h, RECOMP_LAUNCHER builds) --
    // Consumed by the recomp-ui launcher seam a game's main() runs BEFORE
    // run_game(); the runtime itself never reads these. All optional.
    const char* launcher_region = nullptr;      // display region, e.g. "USA"
    // The game's default game.toml path (GBARECOMP_DEFAULT_GAME_CONFIG). The
    // seam reads its [rom].path / [bios].path to PREFILL the launcher when no
    // rom.cfg / bios.cfg sidecar exists yet, so a first run isn't blank.
    const char* launcher_game_config = nullptr;
    // Optional launcher state/cache filenames, relative to the executable dir.
    // Multi-variant repos can use these to keep side-by-side launchers from
    // sharing one config.ini / rom.cfg in the same build output directory.
    const char* launcher_config_filename = nullptr;
    const char* launcher_keybinds_filename = nullptr;
    const char* launcher_rom_cache_filename = nullptr;
    const char* launcher_bios_cache_filename = nullptr;
    const char* launcher_save_path = nullptr;   // explicit save file (game.toml
                                                // [save].path); null => <rom>.sav
                                                // derived from the seeded ROM
    // Opt into recomp-ui's verified IPS/IPS32/BPS source-ROM patch surface.
    // Patched images are generated under the executable's mods/rom-patches
    // cache; the original ROM and patch file are never modified.
    bool launcher_enable_rom_patches = false;
    const char* launcher_rom_patch_note = nullptr;
    // Translation-specific builds can verify a stock source independently
    // from builtin_rom_sha1 (the target image the generated corpus expects).
    const char* launcher_source_rom_sha1 = nullptr;
    // Lowercase SHA-1 of the only accepted patched output for a corpus built
    // against one translation release. Null leaves data-only patches open.
    const char* launcher_required_patch_sha1 = nullptr;
    // Keep an implemented extended-view mode out of the public launcher while
    // it is still being profiled. Explicit CLI/TOML opt-ins remain available.
    // Defaults true so existing games (including MMZ) retain today's UI.
    bool launcher_expose_widescreen = true;
    // Show recomp-ui's Adaptive view toggle for this game. Runtime support
    // (resize_driven_view + max_resize_view_width) is necessary but not
    // sufficient: every title must explicitly opt into the launcher surface
    // after its live-resize presentation has been validated.
    bool launcher_expose_adaptive_view = false;
    // Show recomp-ui's controller-motion sensitivity surface. The runtime
    // remains responsible for discovering a sensor and mapping its angular
    // rate onto the cartridge peripheral.
    bool launcher_expose_gyro = false;
    // Optional renderer enhancements exposed as independent recomp-ui Video
    // toggles. Defaults are explicit per game so an older config.ini that
    // lacks the new keys inherits the title's intended shipped behavior.
    bool launcher_expose_sharp_filter = false;
    bool launcher_default_sharp_filter = false;
    bool launcher_expose_affine_filter = false;
    bool launcher_default_affine_filter = false;
    // >240 offers the launcher's 16:9 widescreen toggle, mapped to
    // --view-width <this> when enabled. 0/240 = no widescreen surface shown.
    // Games with MULTIPLE extended widths use the aspect vocabulary below
    // instead (takes precedence when set).
    std::uint16_t widescreen_view_width = 0;
    // Game-supplied aspect vocabulary for the launcher's aspect cycle
    // (EXPERIMENTAL-tagged). labels/view_widths are parallel arrays of
    // num_aspects entries; index 0 must be the native 240 view. The
    // committed index maps to --view-width <view_widths[index]>.
    // e.g. Mega Man Zero: {"3:2 (Native)","9:5 (288 px)","12:5 (384 px)",
    // "6:2 (480 px)"} / {240, 288, 384, 480}.
    const char* const*   launcher_aspect_labels = nullptr;
    const std::uint16_t* launcher_aspect_view_widths = nullptr;
    int                  launcher_num_aspects = 0;
    // Box-art image path relative to the assets dir staged next to the exe;
    // null => the launcher's default "assets/img/boxart.tga". Multi-variant
    // repos stage one file per variant (e.g. "assets/img/boxart_firered.tga").
    const char* launcher_boxart = nullptr;
};

int run_game(int argc, char** argv, const RunOptions& opts = {});

// ---- Player-facing aspect/zoom ("FOV") request ------------------------------
// aspect_mode is a gbarecomp::ViewAspectMode (view_config.h): 0 native 3:2,
// 1 16:9, 2 21:9, 3 32:9, 4 fit-window. zoom is clamped to [0.5, 2.0]; 1.0 is
// native scale, < 1 zooms out (needs RunOptions::max_view_width/height above
// 240x160 plus game margin providers), > 1 zooms in by cropping the centre at
// present time. The request is only recorded here; the windowed runner
// applies it at its next safe point (between frames, never inside present()).
// Native + 1.0 restores the historical presentation exactly. Thread: the
// windowed runner's thread (the menu bar runs there).
void runtime_request_view(int aspect_mode, float zoom);
// The last requested values (defaults 0 / 1.0).
void runtime_requested_view(int* aspect_mode, float* zoom);

}  // namespace gbarecomp
