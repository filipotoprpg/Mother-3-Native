// runtime_menu_bar.h — Ship-of-Harkinian-style Dear ImGui main menu bar drawn
// over the running game (HostWindow overlay, GBARECOMP_RUNTIME_UI builds).
//
// The bar never steps the guest and never changes view geometry from inside
// present(): every action is recorded through the runner's existing request
// paths (restart, host pause flag, runtime_request_view) and
// consumed by the runner at its safe points. Settings persist to config.ini:
// the launcher-owned [Launcher] keys the pre-boot path replays as CLI args
// (scale, fullscreen, volume, linear_filter, screen) are updated in place, and
// the bar's own keys live in [Enhancements], which the launcher seam preserves. Only keys
// the player changed through the bar in this session are written.
//
// Player-facing strings are Brazilian Portuguese (UTF-8).

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "runtime_controls_window.h"

namespace gbarecomp {

class HostWindow;
struct UiPixelGlyph;   // host_window.h

struct MenuBarViewInfo {
    std::uint32_t width = 240;        // logical surface the PPU renders
    std::uint32_t height = 160;
    std::uint32_t crop_width = 0;     // zoom-in crop (0 = none)
    std::uint32_t crop_height = 0;
    std::uint32_t max_width = 240;    // game ceilings in effect
    std::uint32_t max_height = 160;
    bool clamped = false;             // the last request hit a ceiling
};

struct MenuBarHooks {
    const char* game_title = "";
    std::string config_path;          // <exe dir>/config.ini
    std::string font_path;            // <exe dir>/assets/fonts/LatoLatin-Regular.ttf
    // RunOptions::ui_font_*: a pixel font of the game's own glyphs
    // (HostWindow::load_ui_pixel_font). font_path stays the fallback.
    int font_pixel_em = 0;
    bool (*font_pixel_glyph)(unsigned codepoint, UiPixelGlyph* out) = nullptr;
    std::string (*font_characters)() = nullptr;
    float font_pixel_scale = 1.5f;
    std::function<void()> request_quit;
    // Jogo > Reiniciar jogo, after the player confirmed: the runner restarts
    // the game at its next safe point (power-on state; the battery save is
    // kept). Null: the item is not offered.
    std::function<void()> request_reset;
    std::function<void(MenuBarViewInfo*)> view_info;
    bool* host_paused = nullptr;                  // runner's pause flag
    // Mode the Alt+Return toggle returns to; kept in sync with the menu.
    int* fullscreen_on_mode = nullptr;
    // Non-null only when the game exposes motion controls
    // (RunOptions::launcher_expose_gyro); multiplier 0.25..4.0.
    float* gyro_sensitivity = nullptr;
    // Game-contributed settings (RunOptions::ui_extra_items, recomp-ui
    // RecompRuntimeUiItem array) and their callbacks.
    const void* extra_items = nullptr;
    std::size_t extra_item_count = 0;
    int (*extra_get)(const char* key, int* value_out) = nullptr;
    int (*extra_set)(const char* key, int value) = nullptr;
    int (*extra_action)(const char* key) = nullptr;
    int (*extra_enabled)(const char* key) = nullptr;
    // RunOptions::ui_extra_persist_keys: parallel to extra_items; a BOOL item
    // with a non-empty entry is loaded from and saved to [Enhancements] under
    // that key. Null: the game persists its items itself.
    const char* const* extra_persist_keys = nullptr;
    // RunOptions::ui_game_menu_*: a game-drawn top-level menu, the game's own
    // windows and a status text for the right side of the bar. Null: none.
    const char* game_menu_title = nullptr;
    void (*game_audio_draw)() = nullptr;   // extra items in the Áudio menu
    void (*game_menu_draw)() = nullptr;
    void (*game_windows_draw)() = nullptr;
    bool (*game_windows_open)() = nullptr;
    const char* (*game_status)() = nullptr;
    void (*game_help_draw)() = nullptr;      // extra items in the Ajuda menu
    bool (*game_windows_back)() = nullptr;   // B, the menu key: close a game window
    bool (*game_quit_requested)() = nullptr;
    const char* about_line = nullptr;        // Ajuda > Sobre
    const char* game_last_menu_title = nullptr;   // RunOptions::ui_game_last_menu_*
    void (*game_last_menu_draw)() = nullptr;
    // RunOptions::button_code: Ajuda > Sobre shows it under this label.
    const std::uint8_t* button_code = nullptr;
    std::size_t button_code_length = 0;
    const char* button_code_label = nullptr;
    // [hd] Optional HD screen overlay (hd_screens.h): a Vídeo toggle,
    // persisted as [Enhancements] <hd_screens_key> (default on). Null: no item.
    // The item is greyed out when no image was found in hd_screens_folder.
    bool* hd_screens_enabled = nullptr;
    int hd_screens_images = 0;
    std::string hd_screens_label;
    std::string hd_screens_help;
    std::string hd_screens_key;
    std::string hd_screens_folder;
};

class RuntimeMenuBar {
public:
    RuntimeMenuBar() = default;
    RuntimeMenuBar(const RuntimeMenuBar&) = delete;
    RuntimeMenuBar& operator=(const RuntimeMenuBar&) = delete;

    // Registers the overlay on `window` (already open) and loads the font.
    void attach(HostWindow& window, MenuBarHooks hooks);
    // Reads config.ini [Enhancements] and applies it live (call once, after
    // the [Launcher]-derived settings were applied by the runner).
    void load_settings();
    // Called from the runner's input pump: debounced settings write and the
    // "does the overlay need frames while hidden" decision.
    void poll();
    // Write pending settings now (runner exit).
    void flush_settings();
    // The runner should hold the guest (menu open + "pause while open").
    bool wants_pause() const;
    // Short notification near the bottom of the window.
    void toast(const std::string& text, float seconds = 2.5f);
    // Show the "Reiniciar o jogo?" confirmation (Jogo > Reiniciar jogo, or
    // the Reiniciar jogo binding). Works with the bar hidden; holds the game
    // while it is open.
    void ask_reset();

private:
    static void draw_thunk(void* self);
    void draw();
    void draw_menus();
    void draw_toasts();
    void draw_fps();
    void draw_pause_banner();
    void draw_help_windows();
    void draw_reset_confirm();
    void draw_video_view_items();   // aspect/zoom section of the Vídeo menu
    void draw_game_extras();
    bool game_extras_sectioned() const;
    // The game's own windows are open (RunOptions::ui_game_windows_open).
    bool game_windows_open() const { return hooks_.game_windows_open && hooks_.game_windows_open(); }
    // [controls] "Pressione F10 ou Esc (ou Home no controle) para abrir o
    // menu", from the live toggle-menu bindings.
    std::string open_hint() const;
    // Shortcut column text for an action ("" when unbound).
    std::string shortcut(int action) const;
    // Ajuda > Sobre: the button code, one box per button.
    void draw_button_code(float wrap_w) const;
    // Settings keys the player changed through the bar this session. Only
    // these are written back, so a session that did not start from
    // [Launcher] (e.g. --rom boots skip the pre-boot replay)
    // never overwrites the player's saved values with this run's defaults.
    enum SettingKey : unsigned {
        kKeyScale = 1u << 0,
        kKeyFullscreen = 1u << 1,
        kKeyVolume = 1u << 2,
        kKeyLinear = 1u << 3,
        kKeyScreen = 1u << 4,
        kKeyAspect = 1u << 6,
        kKeyZoom = 1u << 7,
        kKeyPauseOnMenu = 1u << 8,
        kKeyMute = 1u << 9,
        kKeyShowFps = 1u << 10,
        kKeyVsync = 1u << 11,
        kKeyHdScreens = 1u << 12,
        kKeyGameExtras = 1u << 13,   // persisted BOOL game items
        kKeyInteger = 1u << 14,      // [video] whole-pixel scaling
        kKeyEffect = 1u << 15,       // [video] screen effect
        kKeyPadAuto = 1u << 16,      // [controls] switch to the controller that presses a button
        kKeyPadName = 1u << 17,      // [controls] the controller picked in the menu
        kKeySmooth = 1u << 18,       // [Enhancements] smooth_motion (display-locked pacing)
    };
    std::string preferred_pad_;      // [controls] its name (config.ini controller)
    // The persisted BOOL game items (extra_persist_keys) as game/ini key pairs.
    std::vector<std::pair<const char*, const char*>> persisted_extras() const;
    void mark_dirty(unsigned keys);
    void save_settings();
    void apply_view();

    HostWindow* win_ = nullptr;
    MenuBarHooks hooks_;
    bool attached_ = false;

    // [Enhancements]
    int aspect_ = 0;            // ViewAspectMode
    float zoom_ = 1.0f;
    bool pause_on_menu_ = true;

    // Transient UI state.
    bool show_shortcuts_ = false;
    bool show_about_ = false;
    bool reset_confirm_request_ = false;   // open the confirmation next frame
    bool reset_confirm_open_ = false;      // the confirmation is showing
    bool reset_confirm_cancel_ = false;    // close it (toggle-menu binding)
    bool reset_confirm_nav_ = false;       // asked from keyboard/controller
    int reset_focus_frames_ = 0;           // put the nav cursor on "Sim"
    RuntimeControlsWindow controls_;   // [controls] Configurar controles
    int focus_frames_ = 0;
    int focus_target_ = -1;     // top-level menu index to put the nav cursor on
    int last_open_menu_ = -1;   // top-level menu index last seen open
    int more_section_ = -1;     // the menu open inside "Mais" (small windows)
    bool windows_were_open_ = false;
    bool dirty_ = false;
    double dirty_since_ = 0.0;
    unsigned changed_keys_ = 0;  // SettingKey bits changed this session
    double boot_time_ = 0.0;
    struct Toast {
        std::string text;
        double until = 0.0;
        double duration = 0.0;
    };
    Toast toasts_[4];
};

}  // namespace gbarecomp
