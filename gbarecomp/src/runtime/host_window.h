// host_window.h — minimal host window + input surface.
//
// Soft-dependency on SDL2. When the build can find SDL2 the cpp
// uses it; otherwise the same symbols compile as no-op stubs so
// headless builds (CI, BIOS smoke without --window) still link.
//
// The window owns a logical-size streaming texture matching the active GBA
// framebuffer pixel format (RGB888). Expanded views opt into a resizable,
// aspect-correct viewport; the faithful 240x160 path retains the historical
// fixed SDL presentation. pump() drains the OS event queue, returns a quit flag
// and a packed GBA KEYINPUT value (active-low, 1 = released).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "input_bindings.h"

struct RecompRuntimeUi;

namespace gbarecomp {

class HdScreenSet;
struct HdScreenPresent;

// The active controller's right stick (-1..1 each axis, dead zone applied),
// updated by HostWindow::pump (0 without a controller, while the menus own the
// controller, or while a binding uses the right stick). Games read it for
// presentation only (MOTHER 3: the right-stick camera peek).
extern float g_host_right_stick_x;
extern float g_host_right_stick_y;

// One 1bpp glyph on a pixel font's grid, supplied by a game for its UI font
// (HostWindow::load_ui_pixel_font). For ' ' only the advance counts.
struct UiPixelGlyph {
    std::uint16_t rows[16] = {};   // MSB = leftmost pixel
    int width = 0, height = 0;     // in font pixels (1..16)
    int left = 0;                  // the leftmost pixel is `left` font pixels after the pen
    int top = 0;                   // rows[0] is `top` font pixels above the baseline
    int advance = 0;               // in font pixels
};
using UiPixelGlyphFn = bool (*)(unsigned codepoint, UiPixelGlyph* out);

class HostWindow {
public:
    HostWindow();
    ~HostWindow();

    HostWindow(const HostWindow&) = delete;
    HostWindow& operator=(const HostWindow&) = delete;

    // True if this build was compiled against a real windowing
    // backend. When false, open() always fails.
    static bool is_available();

    // Open a window. `scale` is the integer scale factor applied to
    // the logical surface, whose size is `base_w` x `base_h` (240x160 for the
    // faithful view, wider when view-area expansion is active). Returns false on
    // failure (also when is_available() is false).
    // `screen` is the per-game color model from [video].screen in game.toml
    // (raw|unlit|frontlit|backlit|classic), or nullptr for none. The
    // GBARECOMP_SCREEN env var, when set, overrides it.
    // `linear_filter` selects ordinary linear scaling. `sharp_filter` uses a
    // GPU integer prescale followed by a small fractional linear pass and
    // takes precedence when both are requested.
    bool open(int scale = 3, int base_w = 240, int base_h = 160,
              const char* title = "gbarecomp", const char* screen = nullptr,
              bool linear_filter = false, bool sharp_filter = false,
              bool resize_driven_view = false,
              bool freely_resizable_window = false);
    void close();
    bool is_open() const { return open_; }

    // Resize the logical streaming surface without changing the host window.
    // Used only by the explicit resize-driven view policy; fixed-width callers
    // never invoke it. drawable_size() reports the live client-window extent
    // (and therefore follows drag-resize and borderless desktop fullscreen).
    bool set_surface_size(int base_w, int base_h);
    bool drawable_size(int* width, int* height) const;

    // Load player keybinds + system hotkeys from `dir` (the exe directory):
    //   * keybinds.ini — [controls] the full binding set (input_bindings.h):
    //     [player1] stays recomp-ui's generic format (SDL scancode names) for
    //     keyboard slot 1 of the GBA buttons; [player1_alt], [hotkeys] and
    //     [controller] hold the second slots, host hotkeys and controller.
    //     Absent file => built-in defaults (A=X B=Z L=C R=V Start=Return
    //     Select=RShift + arrows; controller by label, X = Start).
    //   * config.ini [KeyMap] — legacy hotkey bindings (SDL keycode names
    //     with Ctrl+/Alt+/Shift+ prefixes). Fullscreen/Pause/
    //     DisplayPerf seed the binding set when [hotkeys] lacks them;
    //     WindowBigger, WindowSmaller, VolumeUp, VolumeDown and the solar
    //     keys are still read from here.
    // Never called => built-in defaults for both. Safe to call when the
    // files don't exist.
    void load_input_config(const char* dir);

    // ---- [controls] live binding set --------------------------------------
    const InputBindingSet& input_bindings() const;
    // Applies immediately (next pump()).
    void set_input_bindings(const InputBindingSet& set);
    // Writes keybinds.ini (the file load_input_config read). False on error.
    bool save_input_bindings();
    // A sequence of GBA buttons to listen for (RunOptions::button_code);
    // Events::button_code is set on the pump its last button is pressed in.
    void set_button_code(const std::uint8_t* keyinput_bits, std::size_t count);
    // First connected game controller (the one bindings read).
    bool controller_connected() const;
    std::string controller_name() const;
    int controller_style() const;   // PadStyle
    // [controls] Every connected game controller (instance id, name, whether
    // it is the active one the bindings read), and picking the active one.
    struct ControllerEntry {
        int id = -1;
        std::string name;
        bool active = false;
    };
    std::vector<ControllerEntry> controllers() const;
    bool select_controller(int id);
    // A button pressed on another connected controller makes it the active
    // one (default on).
    void set_controller_auto_switch(bool on);
    bool controller_auto_switch() const;
    // Left stick, normalized -1..1 (0,0 when no controller), and the 8-way
    // directions (KEYINPUT bits 4..7 set = held) the analog option derives.
    void controller_left_stick(float* x, float* y, uint16_t* dirs) const;
    void controller_right_stick(float* x, float* y) const;   // raw, -1..1
    // Binding capture for the controls window: the next key (pad=false) or
    // controller button/axis (pad=true) is recorded instead of reaching the
    // game or the menus. Esc cancels, Backspace/Delete clears, 6 s timeout.
    // allow_mods records Ctrl/Alt/Shift with the key (hotkeys).
    void begin_binding_capture(bool pad, bool allow_mods);
    void cancel_binding_capture();
    bool binding_capture_active() const;
    // 0 nothing new, 1 captured (key/pad filled), 2 cancelled, 3 cleared.
    // Reading consumes the result.
    int take_binding_capture(KeyBinding* key, int* pad_code);
    // Seconds left before the capture times out.
    float binding_capture_seconds_left() const;

    // Live window/audio controls (hotkey + launcher-driven). All no-ops when
    // the window isn't open or this build has no SDL2.
    // Tri-state fullscreen mode: 0 windowed, 1 borderless
    // (SDL_WINDOW_FULLSCREEN_DESKTOP), 2 exclusive (SDL_WINDOW_FULLSCREEN).
    // Out-of-range values clamp to 0..2. fullscreen() reports the current mode.
    void set_fullscreen(int mode);
    int  fullscreen() const;
    void adjust_scale(int delta);       // integer window scale, clamped 1..8
    void set_volume(int pct);           // 0..100, applied to pushed samples
    int  volume() const;
    int  window_scale() const;
    void set_linear_filter(bool enabled);
    bool linear_filter() const;
    void set_audio_enabled(bool enabled);
    bool audio_enabled() const;
    void set_resize_driven_view(bool enabled);
#if defined(GBARECOMP_RUNTIME_UI)
    // Attach the capability-only shared model. HostWindow presents it through
    // Dear ImGui's SDL_Renderer2 backend over the existing game renderer.
    void set_runtime_ui(RecompRuntimeUi* ui);
#endif
    void set_fps_readout(bool on);      // presents-per-second in the title bar
    bool fps_readout() const;
    // Presents per second over the last ~0.5 s (always measured, independent
    // of the title-bar readout). 0 until the first window has elapsed.
    float measured_fps() const;

    // ---- Live presentation extras (used by the menu bar) -------------------
    // Zoom-in crop: present only the centred crop_w x crop_h of the logical
    // surface, scaled to the same destination. 0/0 (or a crop not smaller
    // than the surface) presents the whole surface, the historical path.
    void set_view_crop(int crop_w, int crop_h);
    // Logical size the integer window scale multiplies (window = ref * scale).
    // Defaults to the surface size given to open(). Setting it while windowed
    // resizes the window to the new reference at the current scale.
    void set_window_reference_size(int ref_w, int ref_h);
    // Present-time colour model: 0 raw, 1 unlit, 2 frontlit, 3 backlit,
    // 4 classic (color_lut.h ScreenKind order). Rebuilds the LUT live.
    bool set_screen_kind(int kind);
    int  screen_kind() const;
    // [hd] Opt-in HD screen overlay (hd_screens.h). `set` holds the player's
    // images, `state` the current frame's request (written by the runtime's
    // frame-start policy) and `enabled` the player's setting; all three are
    // owned by the runtime and outlive the window. present() draws the image
    // at window resolution over the game picture and under the menu bar.
    // Never called (the default): nothing is drawn.
    void set_hd_screens(HdScreenSet* set, const HdScreenPresent* state,
                        const bool* enabled);
    // [hd] Capture/debug: save the next presented window image (everything
    // but the menu bar) as a 24-bit BMP. Returns false when unsupported.
    bool request_window_capture(const char* bmp_path);
    // SDL_RenderSetVSync (SDL >= 2.0.18). Returns false when unsupported.
    bool set_vsync(bool on);
    bool vsync() const;
    // Time blocked inside the display's present since the last call (0 with
    // the software renderer: there the present is work).
    long long take_present_wait_ns();
    bool vsync_supported() const;
    // "Movimento suave" ([Enhancements] smooth_motion, default on): the
    // runtime locks the frame pacer to a ~60 Hz display's vblank while VSync
    // is on (runtime.cpp, SmoothPacing). Only the setting lives here.
    void set_smooth_motion(bool on) { smooth_motion_ = on; }
    bool smooth_motion() const { return smooth_motion_; }
    // The compositor's display timing (Windows DWM): refresh period, last
    // vblank and the clock frequency, all in QueryPerformanceCounter ticks.
    // False when unavailable (other OS, no DWM, error).
    bool display_timing(long long* period_qpc, long long* vblank_qpc, long long* qpc_freq) const;
    // QueryPerformanceCounter now (0 where unavailable).
    static long long qpc_now();
    // The audio bridge's nominal guest rate times `scale` (1.0 = the
    // standard 65536 Hz): a guest run faster or slower than the GBA's
    // 59.7275 Hz produces samples at that factor.
    void set_audio_rate_scale(double scale);
    // False when the audio path cannot follow a re-rated guest (direct queue).
    bool audio_rate_scalable() const;
    // Mute without losing the volume level.
    void set_muted(bool muted);
    bool muted() const;
    // [video] Whole-pixel scaling only, and the screen effect drawn over the
    // picture (0 none, 1 CRT scanlines, 2 LCD grid).
    void set_integer_scaling(bool on);
    bool integer_scaling() const;
    // [controls] Whether the left stick scrolls the focused overlay window
    // (ImGui's gamepad scroll); the controls window turns it off while open.
    void set_overlay_stick_scroll(bool on);
    void set_screen_effect(int effect);
    int screen_effect() const;

#if defined(GBARECOMP_RUNTIME_UI)
    // ---- [menu-bar] Dear ImGui overlay (Ship-of-Harkinian-style bar) -------
    // `draw` runs inside present() between ImGui::NewFrame() and Render(),
    // over the game image, on the runner thread. It must only record requests
    // (geometry changes go through runtime_request_view, save/load through
    // the runtime's pending slots); it never steps the guest.
    using OverlayDrawFn = void (*)(void* ctx);
    void set_imgui_overlay(OverlayDrawFn draw, void* ctx);
    // Build ImGui frames even while the bar is hidden (toasts, FPS, banners).
    void set_overlay_needs_frames(bool on);
    // Pinned visibility (toggle key / menu). Shown = pinned || mouse-revealed.
    void set_menu_bar_visible(bool visible);
    bool menu_bar_visible() const;
    bool menu_bar_shown() const;
    // Set when the bar was pinned from the keyboard: the overlay should move
    // keyboard/gamepad focus onto the bar. Reading clears it.
    bool take_menu_focus_request();
    // [window] The menu bar is the window's title bar (round 19): a windowed
    // window has no system caption; the bar is always shown above the game
    // picture, its free part moves the window, and it carries the window
    // buttons. GBARECOMP_TITLEBAR=0 keeps the system caption.
    bool title_bar_active() const;
    // The bar's free span (window x, from .. to) this frame: dragging there
    // moves the window (a borderless fullscreen window turns windowed first).
    void set_title_drag_span(float x0, float x1);
    void minimize_window();
    bool minimized() const;
    void toggle_maximize_window();
    bool window_maximized() const;
    void request_close();
    const char* window_title() const;
    // True while ImGui owns keyboard/mouse (an open menu, a focused overlay
    // window). Game buttons are released while this holds.
    bool overlay_capturing_input() const;
    // True when any overlay popup/menu is open (last built frame).
    bool overlay_popup_open() const;
    // The legacy recomp-ui settings modal is open (never, since [controls]:
    // the runner no longer creates it; Esc toggles the menu bar instead).
    bool runtime_menu_open() const;
    // [controls] An overlay window (controls, help) is open: it owns all
    // keyboard/controller input (game buttons released) and ImGui
    // keyboard/gamepad navigation is enabled even with the bar hidden.
    void set_overlay_modal(bool on);
    // Set by the toggle-menu action when it closed the overlay: the overlay
    // should close its windows too. Reading clears it.
    bool take_overlay_close_request();
    // Open (pinned + focus "Jogo") or close everything, exactly like the
    // toggle-menu binding.
    void toggle_menu_bar();
    // Load the overlay's TTF font (Latin-1 + general punctuation) at
    // `pixel_size` * the display DPI scale, plus the PlayStation button
    // symbols U+25B3 / U+25A2 drawn into the atlas as custom glyphs (also on
    // ImGui's built-in font when the TTF is missing). Call after open().
    bool load_ui_font(const char* ttf_path, float pixel_size);
    // The same menus in a pixel font of the game's own: `glyph` gives every
    // character (ASCII, U+00A0..U+00FF, U+2014, U+2022) as a 1bpp bitmap on a
    // grid of `pixel_em` font pixels per em. No font file and no installed
    // font is involved. When a character the menus need is missing, the atlas
    // is cleared and false is returned (load another font then).
    // `characters` (UTF-8): more of them to load; `scale`: screen pixels per
    // font pixel at 1080p.
    bool load_ui_pixel_font(int pixel_em, UiPixelGlyphFn glyph, const std::string& characters = {},
                            float scale = 1.5f);
    float ui_scale() const;
    // Name of the bar's default toggle key, "F10". The live bindings are in
    // input_bindings() (kActToggleMenu).
    static const char* menu_toggle_key_name();
#endif
    // Upload one base_w x base_h RGB888 frame (the dimensions passed to open())
    // and present.
    void present(const uint8_t* rgb888);

    // Push `count` int16_t mono samples (32.768 kHz) into the audio
    // output queue. Backend converts to the host device's format.
    // No-op if audio init failed or this build has no SDL2.
    void push_audio_samples(const int16_t* samples, std::size_t count);

    // Service the native window-system queue without consuming input events.
    // Long guest frames use this to remain responsive between presentations.
    void service_events();

    struct Events {
        bool     quit = false;
        // GBA KEYINPUT layout. Active-low: 1 = released, 0 = pressed.
        // Bits: 0=A 1=B 2=Sel 3=Sta 4=Right 5=Left 6=Up 7=Down 8=R 9=L.
        uint16_t keyinput = 0x03FF;
        // The button code (set_button_code) was just completed.
        bool     button_code = false;
        // Optional, edge-triggered solar controls from config.ini [KeyMap].
        // They have no built-in bindings; recomp-ui exposes them only for
        // cartridges that declare a solar sensor.
        bool     solar_brighter = false;
        bool     solar_dimmer = false;
        bool     solar_live = false;
        // Edge-triggered system hotkeys (config.ini [KeyMap] bindings; see
        // load_input_config). The caller owns the semantics: fullscreen and
        // window scale route back into this window, pause gates stepping in
        // the run loop, volume adjusts pushed-sample gain, FPS toggles the
        // title-bar readout.
        bool     toggle_fullscreen = false;
        bool     toggle_pause = false;
        bool     window_bigger = false;
        bool     window_smaller = false;
        bool     volume_up = false;
        bool     volume_down = false;
        bool     toggle_fps = false;
        // Edge-triggered "Reiniciar jogo" binding (unbound by default). The
        // runner asks for confirmation through the menu bar when it has one.
        bool     reset_game = false;
        // Horizontal mouse velocity while the left button is held. The runtime
        // maps this host-neutral delta onto cartridge gyroscope sample units.
        int      gyro_delta_x = 0;
        bool     mouse_gyro_active = false;
        // Controller angular velocity around its face-normal axis, in rad/s.
        // A DualSense supplies this through SDL's standard gyro sensor API.
        float    gyro_rate_z = 0.0f;
    };
    Events pump();

private:
    bool open_ = false;
    void* impl_ = nullptr;  // backend-specific opaque
    bool smooth_motion_ = true;
};

}  // namespace gbarecomp
