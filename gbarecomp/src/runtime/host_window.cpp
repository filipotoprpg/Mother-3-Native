// host_window.cpp — SDL2-backed window. Stubs out when SDL2 isn't found.

#include "host_window.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "color_lut.h"
#include "hd_screens.h"
#include "presentation_layout.h"

namespace gbarecomp {
float g_host_right_stick_x = 0.0f;
float g_host_right_stick_y = 0.0f;
}
#if defined(GBARECOMP_RUNTIME_UI)
#include "recomp_runtime_ui.h"
#endif

#if defined(GBARECOMP_HAVE_SDL2)

#include <SDL.h>

#if defined(GBARECOMP_RUNTIME_UI)
#include "imgui.h"
#include "imgui_internal.h"  // ClosePopupsExceptModals ([menu-bar])
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"

#if !SDL_VERSION_ATLEAST(2, 0, 17)
#error "The recomp-ui SDL_Renderer2 runtime adapter requires SDL 2.0.17 or newer"
#endif
#endif

// Shared ecosystem clock-domain bridge (callback-driven DRC). Replaces the
// SDL_QueueAudio push path, which silence-filled on queue underrun (~3.4/s
// measured on Minish Cap) and hard-flushed on overflow — the same output-side
// crackle fixed on NES. IMPL is defined in exactly this one translation unit.
#define RECOMP_AUDIO_DRC_IMPL
#include "recomp_audio_drc.h"
#include "ui_text.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#if defined(GBARECOMP_HAVE_SDL2)
#include <SDL_syswm.h>
#endif
#endif

namespace gbarecomp {

namespace {

// System hotkey ids (config.ini [KeyMap] rows this host implements). Reset,
// PauseDimmed and ToggleRenderer are intentionally absent — gbarecomp has no
// in-process reset, no attract-dim, and one renderer; the launcher's GBA
// hotkey catalog omits them to match.
enum HostHotkey {
    HK_FULLSCREEN = 0, HK_PAUSE,
    HK_WINDOW_BIGGER, HK_WINDOW_SMALLER,
    HK_VOLUME_UP, HK_VOLUME_DOWN, HK_DISPLAY_PERF,
    HK_SOLAR_BRIGHTER, HK_SOLAR_DIMMER, HK_SOLAR_LIVE,
    HK_COUNT
};

struct HotkeyBind {
    SDL_Keycode key = SDLK_UNKNOWN;   // SDLK_UNKNOWN = unbound
    Uint16      mods = 0;             // required KMOD_CTRL/ALT/SHIFT bits
};

// Audio-latency knobs (env overrides). Out-of-range or unparsable values fall
// back to the default, so a typo never produces a broken audio device.
double env_audio_double(const char* name, double def, double lo, double hi) {
    const char* e = std::getenv(name);
    if (!e || !*e) return def;
    char* end = nullptr;
    const double v = std::strtod(e, &end);
    if (end == e || !(v >= lo && v <= hi)) return def;
    return v;
}

// [controls] Is controller binding `code` (input_bindings.h) held? Buttons
// by state; stick directions past half deflection; triggers past half travel.
constexpr int kPadAxisPressThreshold = 16384;

int pad_style_of(SDL_GameController* c);

bool pad_code_down(SDL_GameController* controller, int code) {
    if (!controller || code == kPadNone) return false;
    if (code == kPadFaceNorth) code = pad_resolve(code, pad_style_of(controller));
    if (code >= 0 && code < SDL_CONTROLLER_BUTTON_MAX)
        return SDL_GameControllerGetButton(
                   controller, static_cast<SDL_GameControllerButton>(code)) != 0;
    if (code >= kPadAxisBase) {
        const int enc = code - kPadAxisBase;
        const int axis = enc / 2;
        if (axis >= SDL_CONTROLLER_AXIS_MAX) return false;
        const int v = SDL_GameControllerGetAxis(
            controller, static_cast<SDL_GameControllerAxis>(axis));
        return (enc & 1) ? v >= kPadAxisPressThreshold : v <= -kPadAxisPressThreshold;
    }
    return false;
}

// [controls] 8-way digital directions from an analog stick. Radial deadzone
// (released at 85% of it, so a stick resting on the edge does not chatter),
// eight equal 45-degree sectors centred on the cardinals/diagonals, and 7
// degrees of hysteresis around the previous sector so a stick held near a
// sector boundary does not flicker between e.g. Up and Up+Right.
// Returns KEYINPUT direction bits (4 Right, 5 Left, 6 Up, 7 Down) set = held.
uint16_t analog_dirs_from(float x, float y, float deadzone, int prev_sector,
                          int* sector_out) {
    x = std::clamp(x, -1.0f, 1.0f);
    y = std::clamp(y, -1.0f, 1.0f);
    const float mag = std::sqrt(x * x + y * y);
    const float threshold = prev_sector >= 0 ? deadzone * 0.85f : deadzone;
    if (mag < threshold) {
        if (sector_out) *sector_out = -1;
        return 0;
    }
    float angle = std::atan2(-y, x) * (180.0f / 3.14159265f);  // 0 = right, 90 = up
    if (angle < 0.0f) angle += 360.0f;
    int sector = static_cast<int>(std::floor((angle + 22.5f) / 45.0f)) % 8;
    if (prev_sector >= 0 && prev_sector != sector) {
        float d = std::fabs(angle - prev_sector * 45.0f);
        if (d > 180.0f) d = 360.0f - d;
        if (d <= 22.5f + 7.0f) sector = prev_sector;
    }
    if (sector_out) *sector_out = sector;
    static constexpr uint16_t kBits[8] = {
        1u << 4,                // right
        (1u << 4) | (1u << 6),  // up-right
        1u << 6,                // up
        (1u << 5) | (1u << 6),  // up-left
        1u << 5,                // left
        (1u << 5) | (1u << 7),  // down-left
        1u << 7,                // down
        (1u << 4) | (1u << 7),  // down-right
    };
    return kBits[sector];
}

float stick_axis(SDL_GameController* c, SDL_GameControllerAxis axis) {
    if (!c) return 0.0f;
    return static_cast<float>(SDL_GameControllerGetAxis(c, axis)) / 32767.0f;
}

unsigned held_mod_bits(Uint16 sdl_mods) {
    unsigned m = 0;
    if (sdl_mods & KMOD_CTRL) m |= kModCtrl;
    if (sdl_mods & KMOD_SHIFT) m |= kModShift;
    if (sdl_mods & KMOD_ALT) m |= kModAlt;
    return m;
}

bool is_modifier_scancode(SDL_Scancode sc) {
    return sc == SDL_SCANCODE_LCTRL || sc == SDL_SCANCODE_RCTRL ||
           sc == SDL_SCANCODE_LSHIFT || sc == SDL_SCANCODE_RSHIFT ||
           sc == SDL_SCANCODE_LALT || sc == SDL_SCANCODE_RALT ||
           sc == SDL_SCANCODE_LGUI || sc == SDL_SCANCODE_RGUI;
}

int pad_style_of(SDL_GameController* c) {
    if (!c) return kPadStyleGeneric;
    switch (SDL_GameControllerGetType(c)) {
        case SDL_CONTROLLER_TYPE_XBOX360:
        case SDL_CONTROLLER_TYPE_XBOXONE:
            return kPadStyleXbox;
        case SDL_CONTROLLER_TYPE_PS3:
        case SDL_CONTROLLER_TYPE_PS4:
        case SDL_CONTROLLER_TYPE_PS5:
            return kPadStylePlayStation;
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
            return kPadStyleNintendo;
        default:
            return kPadStyleGeneric;
    }
}

// ── MC-WS-002 present-cadence ring ───────────────────────────────────────
// Opt-in ring recording EVERY SDL_RenderPresent from window open: wall time
// blocked inside the call, entry-to-entry gap, and the DWM composition refresh
// counter (cRefresh) at exit -- the scanout-side ruler delivered-content
// framedumps cannot see. GBARECOMP_PRESENT_CADENCE=1 enables the ring,
// periodic stderr summaries, and a full CSV dump at close
// (GBARECOMP_PRESENT_CADENCE_DUMP=path overrides ./_present_cadence.csv).
// Interpretation (tools/analyze_present_cadence.py automates this):
//   block_us ≈ 0 on every present → vsync is NOT blocking (tear-prone);
//   rdelta 1,1,1… at ~16.74 ms gaps on a high-Hz VRR panel → VRR engaged;
//   rdelta 2/3 alternation on 164 Hz → 59.73→164 pulldown (cadence judder);
//   rdelta 0 rows → two presents inside one refresh (frame replaced).
struct PresentSample {
    uint64_t qpc = 0;          // SDL performance counter at present entry
    uint64_t dwm_refresh = 0;  // DWM cRefresh after present (0 = unavailable)
    uint32_t block_us = 0;     // wall time inside SDL_RenderPresent
    uint32_t gap_us = 0;       // entry-to-entry gap from the previous present
    uint8_t  fullscreen = 0;   // window was fullscreen for this present
};

constexpr int kCadenceRingSize     = 16384;  // ~4.5 min at 60 presents/s
constexpr int kCadenceSummaryEvery = 360;    // ~6 s between stderr summaries

struct PresentCadence {
    std::vector<PresentSample> ring;
    uint64_t total = 0;        // lifetime presents (ring keeps the last N)
    uint64_t qpc_freq = 0;
    uint64_t last_qpc = 0;     // previous present entry (0 = none yet)
    bool verbose = false;
    std::string dump_path;
#if defined(_WIN32)
    HRESULT (WINAPI* dwm_gcti)(HWND, DWM_TIMING_INFO*) = nullptr;
#endif

    void init() {
        const char* e = std::getenv("GBARECOMP_PRESENT_CADENCE");
        verbose = e && *e && *e != '0';
        if (!verbose) return;
        ring.resize(kCadenceRingSize);
        qpc_freq = SDL_GetPerformanceFrequency();
        const char* d = std::getenv("GBARECOMP_PRESENT_CADENCE_DUMP");
        dump_path = (d && *d) ? d : "_present_cadence.csv";
#if defined(_WIN32)
        if (HMODULE m = LoadLibraryA("dwmapi.dll")) {
            dwm_gcti = reinterpret_cast<HRESULT (WINAPI*)(HWND, DWM_TIMING_INFO*)>(
                reinterpret_cast<void*>(
                    GetProcAddress(m, "DwmGetCompositionTimingInfo")));
        }
#endif
    }

    bool active() const { return verbose; }

    // Query the DWM composition clock: refresh counter now, and
    // (optionally) the compositor's nominal refresh rate in Hz.
    uint64_t dwm_refresh_now(double* rate_hz) {
#if defined(_WIN32)
        if (dwm_gcti) {
            DWM_TIMING_INFO ti{};
            ti.cbSize = sizeof(ti);
            if (SUCCEEDED(dwm_gcti(nullptr, &ti))) {
                if (rate_hz)
                    *rate_hz = ti.rateRefresh.uiDenominator
                        ? static_cast<double>(ti.rateRefresh.uiNumerator) /
                              static_cast<double>(ti.rateRefresh.uiDenominator)
                        : 0.0;
                return ti.cRefresh;
            }
        }
#endif
        if (rate_hz) *rate_hz = 0.0;
        return 0;
    }

    uint32_t to_us(uint64_t qpc_delta) const {
        if (!qpc_freq) return 0;
        const uint64_t us = qpc_delta * 1000000ull / qpc_freq;
        return us > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
    }

    void record(uint64_t qpc0, uint64_t qpc1, bool fullscreen) {
        if (!verbose) return;
        PresentSample s;
        s.qpc = qpc0;
        s.block_us = to_us(qpc1 - qpc0);
        s.gap_us = last_qpc ? to_us(qpc0 - last_qpc) : 0;
        last_qpc = qpc0;
        s.dwm_refresh = dwm_refresh_now(nullptr);
        s.fullscreen = fullscreen ? 1 : 0;
        ring[total % kCadenceRingSize] = s;
        ++total;
        if (verbose && (total % kCadenceSummaryEvery) == 0) summarize();
    }

    void summarize() {
        const int n = static_cast<int>(
            std::min<uint64_t>(total, kCadenceSummaryEvery));
        if (n < 2) return;
        std::vector<uint32_t> gaps, blocks;
        gaps.reserve(n);
        blocks.reserve(n);
        int hist[7] = {};  // rdelta 0..4, [5]=5+, [6]=n/a
        uint64_t prev_refresh = 0;
        bool have_prev = false;
        uint64_t gap_sum = 0;
        int fs = 0;
        for (int i = n; i >= 1; --i) {
            const PresentSample& s = ring[(total - i) % kCadenceRingSize];
            blocks.push_back(s.block_us);
            if (s.gap_us) { gaps.push_back(s.gap_us); gap_sum += s.gap_us; }
            fs += s.fullscreen;
            if (s.dwm_refresh == 0) {
                ++hist[6];
                have_prev = false;
            } else {
                if (have_prev) {
                    const uint64_t d = s.dwm_refresh - prev_refresh;
                    ++hist[d >= 5 ? 5 : static_cast<int>(d)];
                }
                prev_refresh = s.dwm_refresh;
                have_prev = true;
            }
        }
        auto pct = [](std::vector<uint32_t>& v, double p) -> uint32_t {
            if (v.empty()) return 0;
            const size_t k = static_cast<size_t>(p * (v.size() - 1));
            std::nth_element(v.begin(), v.begin() + k, v.end());
            return v[k];
        };
        const uint32_t bmax = blocks.empty()
            ? 0 : *std::max_element(blocks.begin(), blocks.end());
        const uint32_t b95 = pct(blocks, 0.95);
        const uint32_t b50 = pct(blocks, 0.50);
        const uint32_t g50 = pct(gaps, 0.50);
        double rate_hz = 0.0;
        dwm_refresh_now(&rate_hz);
        const double fps = gap_sum
            ? static_cast<double>(gaps.size()) * 1e6 / static_cast<double>(gap_sum)
            : 0.0;
        std::fprintf(stderr,
            "[present-cadence] n=%llu fps=%.2f block_us p50=%u p95=%u max=%u "
            "gap_us p50=%u rdel{0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d na:%d} "
            "dwm_hz=%.2f fs=%d/%d\n",
            static_cast<unsigned long long>(total), fps, b50, b95, bmax, g50,
            hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6],
            rate_hz, fs, n);
        std::fflush(stderr);
    }

    // Full-ring CSV dump (verbose only) — the queryable record of the run.
    void dump() {
        if (!verbose || total == 0) return;
        std::FILE* f = std::fopen(dump_path.c_str(), "w");
        if (!f) {
            std::fprintf(stderr, "[present-cadence] cannot write %s\n",
                         dump_path.c_str());
            return;
        }
        std::fprintf(f, "idx,t_ms,gap_us,block_us,dwm_refresh,rdelta,fullscreen\n");
        const uint64_t n = std::min<uint64_t>(total, kCadenceRingSize);
        const uint64_t first_qpc = ring[(total - n) % kCadenceRingSize].qpc;
        uint64_t prev_refresh = 0;
        bool have_prev = false;
        for (uint64_t i = 0; i < n; ++i) {
            const PresentSample& s = ring[(total - n + i) % kCadenceRingSize];
            long long rdelta = -1;
            if (s.dwm_refresh) {
                if (have_prev)
                    rdelta = static_cast<long long>(s.dwm_refresh - prev_refresh);
                prev_refresh = s.dwm_refresh;
                have_prev = true;
            }
            std::fprintf(f, "%llu,%.3f,%u,%u,%llu,%lld,%u\n",
                static_cast<unsigned long long>(total - n + i),
                qpc_freq ? static_cast<double>(s.qpc - first_qpc) * 1000.0 /
                               static_cast<double>(qpc_freq)
                         : 0.0,
                s.gap_us, s.block_us,
                static_cast<unsigned long long>(s.dwm_refresh), rdelta,
                static_cast<unsigned>(s.fullscreen));
        }
        std::fclose(f);
        std::fprintf(stderr, "[present-cadence] dumped %llu presents -> %s\n",
                     static_cast<unsigned long long>(n), dump_path.c_str());
        std::fflush(stderr);
    }
};

// One-line display-mode report (index, geometry, nominal Hz) so cadence data
// can be interpreted against the panel the window actually sits on.
void log_display_mode(SDL_Window* win, const char* tag) {
    if (!win) return;
    const int di = SDL_GetWindowDisplayIndex(win);
    SDL_DisplayMode dm{};
    if (di >= 0 && SDL_GetCurrentDisplayMode(di, &dm) == 0) {
        std::fprintf(stderr, "host_window: %s display=%d mode=%dx%d@%dHz\n",
                     tag, di, dm.w, dm.h, dm.refresh_rate);
        std::fflush(stderr);
    }
}

struct Backend {
    SDL_Window*   window   = nullptr;
    SDL_Renderer* renderer = nullptr;
    uint64_t      present_wait_qpc = 0;   // inside SDL_RenderPresent since the last take_present_wait_ns
    SDL_Texture*  texture  = nullptr;
    SDL_Texture*  sharp_texture = nullptr;
    int           sharp_texture_w = 0;
    int           sharp_texture_h = 0;
    bool          sharp_target_failed = false;
    SDL_AudioDeviceID audio_dev = 0;
    SDL_GameController* controller = nullptr;
    SDL_JoystickID      controller_id = -1;
    bool                controller_gyro = false;
    // [controls] The other connected controllers, opened so that a button
    // press on one can make it the active controller (pad_auto_switch) and
    // so the menu can list and pick them. Their input never reaches the game.
    std::vector<SDL_GameController*> extra_pads;
    bool                pad_auto_switch = true;
    // [video] Whole-pixel scaling only (black borders around the picture) and
    // the present-time screen effect (0 none, 1 CRT scanlines, 2 LCD grid).
    bool                integer_scaling = false;
    int                 screen_effect = 0;
    // [controls] ImGui scrolls the focused window with the left stick; off
    // while the controls window is open (its live stick readout is tested by
    // moving the stick, which must not scroll the list).
    bool                imgui_stick_scroll = true;
    SDL_Sensor*         device_gyro = nullptr;
    bool                device_gyro_motion_logged = false;
    struct TouchPoint {
        SDL_FingerID id = 0;
        float x = 0.0f;
        float y = 0.0f;
        float start_x = 0.0f;
        float start_y = 0.0f;
        Uint32 started_at = 0;
        uint16_t buttons = 0;
        bool active = false;
        bool long_press_candidate = false;
    };
    std::array<TouchPoint, 10> touches{};
    bool touch_controls = false;
    // Callback-driven clock-domain bridge (replaces SDL queue push).
    rab_bridge    bridge{};
    bool          bridge_ready = false;
    SDL_mutex*    audio_mtx = nullptr;
    bool          audio_on = true;         // set_audio_enabled: an output opened later follows it
    Uint32        audio_retry_ms = 0;      // last look for an output while there is none
    Uint32        audio_retry_wait = 2000; // until the next one: doubled up to 30 s, 0 when one appears
    // Latency ceiling: when a producer burst (boot, post-hitch catch-up)
    // leaves the bridge far above target, skip straight back to target
    // instead of letting the 0.5%-max servo take tens of seconds.
    double        audio_max_ms = 0.0;      // 0 = disabled
    unsigned long long audio_latency_snaps = 0;
    // Diagnostic/direct path: let SDL own format conversion and queue the
    // engine's verified 65536 Hz mono stream without passing it through RAB.
    bool          audio_direct = false;
    bool          audio_direct_started = false;
    int           audio_direct_rate = 65536;
    uint64_t      audio_direct_pushes = 0;
    uint64_t      audio_direct_samples = 0;
    uint64_t      audio_direct_underruns = 0;
    uint64_t      audio_direct_probe_samples = 0;
    uint64_t      audio_direct_probe_nonzero = 0;
    long double   audio_direct_probe_square_sum = 0.0;
    int           audio_direct_probe_peak = 0;
    Uint32        audio_direct_min_bytes = UINT32_MAX;
    Uint32        audio_direct_max_bytes = 0;
    // Present-time screen-color simulation. Built once from
    // GBARECOMP_SCREEN; default Raw = exact passthrough (no copy, no
    // grading), so default behavior is byte-identical to upstream.
    std::unique_ptr<runtime::ColorLut> color_lut;
    std::vector<uint8_t> graded_fb;  // scratch RGB888 (base_w*base_h*3)
#if defined(GBARECOMP_RUNTIME_UI)
    RecompRuntimeUi* runtime_ui = nullptr;
    ImGuiContext* runtime_imgui_context = nullptr;
    bool runtime_imgui_ready = false;
    // A stationary long press opens the runtime menu. Its eventual FINGERUP
    // must not become a click on whichever menu row appeared under the finger.
    int runtime_ui_suppressed_touch_releases = 0;
    Uint32 runtime_ui_suppress_touch_until = 0;
    // [menu-bar] overlay state. The bar is drawn by the runtime's callback;
    // HostWindow owns visibility, the toggle key and input arbitration.
    void (*overlay_draw)(void*) = nullptr;
    void* overlay_ctx = nullptr;
    bool overlay_frames = false;     // build frames while hidden (toasts)
    bool bar_pinned = false;         // toggle key / menu
    bool bar_auto = false;           // revealed by the mouse at the top edge
    bool bar_focus_request = false;
    bool bar_close_popups = false;   // close menus left open when hidden
    float bar_height_px = 0.0f;      // last drawn bar height (window pixels)
    // [window] The bar as the title bar (round 19): on unless
    // GBARECOMP_TITLEBAR=0; title_h is the band reserved above the picture,
    // drag_x0/x1 the bar's free span (last frame, window pixels); fs_drag_*
    // a press on it in fullscreen, turned into a window move once it moves.
    bool titlebar_on = true;
    int title_h = 0;
    int band_in_window = 0;          // title band the window's height holds
    float drag_x0 = 0.0f, drag_x1 = 0.0f;
    bool fs_drag_armed = false;
    int fs_drag_x = 0, fs_drag_y = 0;
    bool win_drag = false;           // the window follows the cursor (bar held)
    int win_drag_dx = 0, win_drag_dy = 0;   // cursor - window position
    // [window] Idle cursor: hidden after a short stretch without mouse
    // movement or clicks, shown again on the next one (the user: "faz com que
    // o cursor fique invisivel na tela caso eu nao esteja mexendo nele").
    Uint32 mouse_seen_ms = 0;
    bool cursor_hidden = false;
    int cursor_hide_x = 0, cursor_hide_y = 0;   // global position when hidden
    bool imgui_want_kb = false;
    bool imgui_want_mouse = false;
    bool imgui_popup_open = false;
    bool imgui_built_last = false;   // the previous present built an ImGui frame
    float ui_scale = 1.0f;
    // A pixel UI font shown at a fractional multiple of its grid (font->Scale
    // != 1): its atlas texture is sampled nearest so its pixels stay sharp.
    bool ui_font_nearest = false;
    // Game buttons (KEYINPUT bit set = blocked) that were held while the
    // overlay or the settings modal owned input. They stay
    // released for the guest until physically released, so the key/pad
    // button that activated a menu item (e.g. Enter = Start, pad A) never
    // reaches the game when the overlay hands input back.
    uint16_t input_block_mask = 0;
    // [controls] An overlay window owns input (controls/help windows).
    bool overlay_modal = false;
    bool overlay_close_request = false;
#endif
    // Zoom-in crop of the logical surface at present time (0 = none).
    int crop_w = 0;
    int crop_h = 0;
    // Logical size multiplied by the integer window scale.
    int ref_w = 240;
    int ref_h = 160;
    bool ref_explicit = false;       // set_window_reference_size was used
    // Client size the host itself last gave the window (0: unknown). A
    // window still at that size was not resized by the player, so a new
    // surface may resize it again (window_client_size).
    int auto_w = 0;
    int auto_h = 0;
    int screen_kind = 0;             // runtime::ScreenKind as int
    bool vsync = false;
    bool muted = false;
    // Always-on presents/second measurement for the overlay readout.
    Uint32 fpsm_start = 0;
    int fpsm_count = 0;
    float fpsm_value = 0.0f;
    int base_w = 240;   // logical surface width  (240 faithful, wider if expanded)
    int base_h = 160;   // logical surface height (160; vertical expansion deferred)
    bool expanded_view = false;  // native games retain the historical SDL path
    bool resize_driven_view = false;
    bool freely_resizable_window = false;
    bool linear_filter = false;
    bool sharp_filter = false;

    // ---- rebindable input (see HostWindow::load_input_config) --------------
    // [controls] GBA buttons + host hotkeys, two keyboard and two controller
    // slots each (input_bindings.h). Seeded from the built-in defaults,
    // overridden by keybinds.ini (+ legacy [KeyMap]/[Launcher] seeds).
    InputBindingSet bindings;
    std::string  keybinds_path;
    // The button code listened for (set_button_code), the last presses and
    // the buttons held at the previous pump.
    std::vector<uint8_t> code;
    std::vector<uint8_t> code_seen;
    uint16_t     code_held = 0;
    Uint32       code_last_ms = 0;
    // Axis-direction bindings of edge-triggered actions fire on the
    // threshold crossing; last level per action/slot.
    bool         pad_axis_prev[kActCount][kBindSlots] = {};
    int          analog_sector = -1;    // 8-way stick hysteresis (-1 = centred)
    // Binding capture (controls window).
    int          capture_mode = 0;      // 0 off, 1 keyboard, 2 controller
    bool         capture_allow_mods = false;
    int          capture_result = 0;    // see take_binding_capture
    KeyBinding   capture_key;
    int          capture_pad = kPadNone;
    int          capture_pending_mod = 0;   // modifier pressed alone (hotkeys)
    Uint32       capture_deadline = 0;
    bool         capture_wait_release = false;  // keep nav off until all up
    bool         capture_axis_armed[SDL_CONTROLLER_AXIS_MAX] = {};
    // Test hook (GBARECOMP_TEST_VIRTUAL_PAD): an SDL virtual controller
    // driven by a command file, to verify controller paths without hardware.
    SDL_Joystick* test_pad = nullptr;
    int          test_pad_style = -1;   // forced PadStyle for the test pad
    std::string  test_pad_cmd_path;
    long long    test_pad_cmd_offset = 0;
    Uint32       test_pad_next_poll = 0;
    std::vector<std::pair<Uint32, int>> test_pad_releases;  // (time, button)
    HotkeyBind   hotkeys[HK_COUNT];     // legacy [KeyMap] bindings
    int          scale = 3;            // current integer window scale
    int          fullscreen = 0;        // 0 windowed, 1 borderless, 2 exclusive
    int          volume = 100;          // 0..100 gain on pushed samples
    std::vector<int16_t> volume_buf;    // scratch for gain != 100
    // FPS readout (DisplayPerf hotkey): presents/sec in the title bar.
    bool         fps_readout = false;
    std::string  title;                 // base window title (readout restores it)
    Uint32       fps_window_start = 0;
    int          fps_presents = 0;
    // MC-WS-002: opt-in per-present timing/scanout ring (see above).
    PresentCadence cadence;
    // [hd] HD screen overlay (hd_screens.h; owned by the runtime).
    HdScreenSet* hd_set = nullptr;
    const HdScreenPresent* hd_state = nullptr;
    const bool* hd_enabled = nullptr;
    std::vector<SDL_Texture*> hd_tex;     // per catalog index, uploaded once
    std::vector<uint32_t> hd_corner;      // image top-left pixel (letterbox colour)
    std::vector<uint8_t> hd_failed;
    int hd_last_screen = -1;              // log screen changes once
    // [hd] Capture/debug: next present is saved here (empty = none).
    std::string capture_path;
    // Test aid: GBARECOMP_UI_SCRIPT="N:bar;N:pos:X:Y;N:down;N:up;N:hide;N:shot"
    // acts on the overlay at the N-th present (pins the menu bar, moves /
    // presses / releases the left mouse button in window pixels, unpins it,
    // saves that present's window, menus included, as
    // GBARECOMP_CAPTURE_DIR/ui_<N>.bmp), so a run with a hidden window
    // (GBARECOMP_WINDOW_HIDDEN=1) can show the menus. Unset: nothing.
    // Also N:type:TEXT (characters typed), N:enter (Enter pressed and
    // released) and N:wheel:D (mouse wheel, D notches; negative = down).
    struct UiStep {
        std::uint64_t frame = 0;
        int kind = 0;   // 0 bar, 1 pos, 2 down, 3 up, 4 hide, 5 shot, 6 type, 7 enter, 8 wheel
        float x = 0, y = 0;
        std::string text;
    };
    std::vector<UiStep> ui_script;
    std::size_t ui_script_i = 0;
    std::uint64_t ui_present_n = 0;
    std::vector<UiStep> ui_pending;
};

void parse_ui_script(Backend* b) {
    const char* e = std::getenv("GBARECOMP_UI_SCRIPT");
    if (!e || !*e) return;
    std::string s = e;
    std::size_t pos = 0;
    while (pos < s.size()) {
        const std::size_t semi = s.find(';', pos);
        const std::string item = s.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
        unsigned long long n = 0;
        float x = 0, y = 0;
        char word[16] = {};
        Backend::UiStep st;
        int consumed = 0;
        if (std::sscanf(item.c_str(), "%llu:pos:%f:%f", &n, &x, &y) == 3) {
            st.frame = n; st.kind = 1; st.x = x; st.y = y; b->ui_script.push_back(st);
        } else if (std::sscanf(item.c_str(), "%llu:wheel:%f", &n, &y) == 2) {
            st.frame = n; st.kind = 8; st.y = y; b->ui_script.push_back(st);
        } else if (std::sscanf(item.c_str(), "%llu:type:%n", &n, &consumed) >= 1 && consumed > 0) {
            st.frame = n; st.kind = 6; st.text = item.substr(static_cast<std::size_t>(consumed));
            b->ui_script.push_back(st);
        } else if (std::sscanf(item.c_str(), "%llu:%15s", &n, word) == 2) {
            st.frame = n;
            const std::string w = word;
            st.kind = w == "bar" ? 0 : w == "down" ? 2 : w == "up" ? 3 : w == "hide" ? 4 : w == "shot" ? 5
                    : w == "enter" ? 7 : -1;
            if (st.kind >= 0) b->ui_script.push_back(st);
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    std::fprintf(stderr, "host_window: UI script with %zu step(s)\n", b->ui_script.size());
}

void destroy_sharp_texture(Backend* b) {
    if (!b) return;
    if (b->sharp_texture) SDL_DestroyTexture(b->sharp_texture);
    b->sharp_texture = nullptr;
    b->sharp_texture_w = 0;
    b->sharp_texture_h = 0;
}

bool ensure_sharp_texture(Backend* b, int factor) {
    if (!b || !b->renderer || factor < 2) return false;
    const int width = b->base_w * factor;
    const int height = b->base_h * factor;
    if (b->sharp_texture &&
        b->sharp_texture_w == width &&
        b->sharp_texture_h == height) {
        return true;
    }

    SDL_RendererInfo info{};
    if (SDL_GetRendererInfo(b->renderer, &info) == 0 &&
        ((info.max_texture_width > 0 && width > info.max_texture_width) ||
         (info.max_texture_height > 0 && height > info.max_texture_height))) {
        if (!b->sharp_target_failed) {
            std::fprintf(stderr,
                         "host_window: sharp scaler target %dx%d exceeds "
                         "renderer limit %dx%d; using nearest fallback\n",
                         width, height, info.max_texture_width,
                         info.max_texture_height);
            b->sharp_target_failed = true;
        }
        destroy_sharp_texture(b);
        return false;
    }

    destroy_sharp_texture(b);
    b->sharp_texture = SDL_CreateTexture(
        b->renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET,
        width, height);
    if (!b->sharp_texture) {
        if (!b->sharp_target_failed) {
            std::fprintf(stderr,
                         "host_window: sharp scaler target creation failed: "
                         "%s; using nearest fallback\n",
                         SDL_GetError());
            b->sharp_target_failed = true;
        }
        return false;
    }
    b->sharp_texture_w = width;
    b->sharp_texture_h = height;
    b->sharp_target_failed = false;
    SDL_SetTextureBlendMode(b->sharp_texture, SDL_BLENDMODE_NONE);
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(b->sharp_texture, SDL_ScaleModeLinear);
#endif
    return true;
}

// [controls] ImGui navigates with exactly the controller the bindings read
// (defined with the ImGui glue below; no-op without the runtime UI).
void sync_imgui_gamepad(Backend* b, SDL_GameController* pad);

void close_game_controller(Backend* b) {
    if (!b || !b->controller) return;
    sync_imgui_gamepad(b, nullptr);
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (b->controller_gyro)
        SDL_GameControllerSetSensorEnabled(
            b->controller, SDL_SENSOR_GYRO, SDL_FALSE);
#endif
    SDL_GameControllerClose(b->controller);
    b->controller = nullptr;
    b->controller_id = -1;
    b->controller_gyro = false;
}

bool open_game_controller(Backend* b, int device_index) {
    if (!b || b->controller || device_index < 0 ||
        !SDL_IsGameController(device_index))
        return false;

    SDL_GameController* controller = SDL_GameControllerOpen(device_index);
    if (!controller) return false;
    b->controller = controller;
    SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
    b->controller_id = joystick ? SDL_JoystickInstanceID(joystick) : -1;
    sync_imgui_gamepad(b, controller);
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (SDL_GameControllerHasSensor(controller, SDL_SENSOR_GYRO) &&
        SDL_GameControllerSetSensorEnabled(
            controller, SDL_SENSOR_GYRO, SDL_TRUE) == 0) {
        b->controller_gyro = true;
    }
#endif
    std::fprintf(stderr,
                 "host_window: controller=%s id=%d gyro=%s\n",
                 SDL_GameControllerName(controller)
                     ? SDL_GameControllerName(controller) : "unknown",
                 static_cast<int>(b->controller_id),
                 b->controller_gyro ? "enabled" : "unavailable");
    std::fflush(stderr);
    return true;
}

void open_first_game_controller(Backend* b) {
    if (!b || b->controller) return;
    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (open_game_controller(b, i)) return;
    }
}

SDL_JoystickID pad_instance(SDL_GameController* pad) {
    SDL_Joystick* js = pad ? SDL_GameControllerGetJoystick(pad) : nullptr;
    return js ? SDL_JoystickInstanceID(js) : -1;
}

// [controls] Opens a connected controller that is not the active one (kept
// in extra_pads). No-op when it is already open.
void open_extra_pad(Backend* b, int device_index) {
    if (!b || device_index < 0 || !SDL_IsGameController(device_index)) return;
    const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device_index);
    if (id == b->controller_id) return;
    for (SDL_GameController* p : b->extra_pads)
        if (pad_instance(p) == id) return;
    if (SDL_GameController* p = SDL_GameControllerOpen(device_index)) b->extra_pads.push_back(p);
}

void open_all_extra_pads(Backend* b) {
    if (!b) return;
    for (int i = 0; i < SDL_NumJoysticks(); ++i) open_extra_pad(b, i);
}

void close_extra_pads(Backend* b) {
    if (!b) return;
    for (SDL_GameController* p : b->extra_pads) SDL_GameControllerClose(p);
    b->extra_pads.clear();
}

// [controls] Makes an opened extra controller the active one (the bindings
// read it, ImGui navigates with it); the previous one becomes an extra.
bool make_pad_active(Backend* b, SDL_JoystickID id) {
    if (!b || id < 0 || id == b->controller_id) return false;
    auto it = std::find_if(b->extra_pads.begin(), b->extra_pads.end(),
                           [&](SDL_GameController* p) { return pad_instance(p) == id; });
    if (it == b->extra_pads.end()) return false;
    SDL_GameController* next = *it;
    b->extra_pads.erase(it);
    if (b->controller) {
#if SDL_VERSION_ATLEAST(2, 0, 14)
        if (b->controller_gyro)
            SDL_GameControllerSetSensorEnabled(b->controller, SDL_SENSOR_GYRO, SDL_FALSE);
#endif
        b->extra_pads.push_back(b->controller);
    }
    b->controller = next;
    b->controller_id = id;
    b->controller_gyro = false;
    sync_imgui_gamepad(b, next);
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (SDL_GameControllerHasSensor(next, SDL_SENSOR_GYRO) &&
        SDL_GameControllerSetSensorEnabled(next, SDL_SENSOR_GYRO, SDL_TRUE) == 0)
        b->controller_gyro = true;
#endif
    std::memset(b->pad_axis_prev, 0, sizeof(b->pad_axis_prev));
    b->analog_sector = -1;
    std::fprintf(stderr, "host_window: active controller=%s id=%d\n",
                 SDL_GameControllerName(next) ? SDL_GameControllerName(next) : "unknown",
                 static_cast<int>(id));
    std::fflush(stderr);
    return true;
}

void open_device_gyro(Backend* b) {
    if (!b || b->device_gyro) return;
#if SDL_VERSION_ATLEAST(2, 0, 9)
    for (int i = 0; i < SDL_NumSensors(); ++i) {
        if (SDL_SensorGetDeviceType(i) != SDL_SENSOR_GYRO) continue;
        b->device_gyro = SDL_SensorOpen(i);
        if (b->device_gyro) {
            std::fprintf(stderr, "host_window: device gyro=%s\n",
                         SDL_SensorGetName(b->device_gyro)
                             ? SDL_SensorGetName(b->device_gyro) : "available");
            std::fflush(stderr);
        }
        break;
    }
#endif
}

// ---- [controls] test hook: SDL virtual controller ---------------------------
// GBARECOMP_TEST_VIRTUAL_PAD=1|nintendo|xbox|ps attaches an SDL virtual game
// controller (Switch Pro / Xbox One / DualShock 4 VID:PID) and binds it as
// THE controller, so controller paths can be verified without hardware. It is
// driven by lines appended to the file named by
// GBARECOMP_TEST_VIRTUAL_PAD_CMD (polled every ~30 ms):
//   down <button> | up <button> | tap <button> [ms=120]
//   axis <axis> <value>   sticks -32768..32767, triggers 0..32767
//   stick <x> <y>         left stick, -1..1 (y down = positive)
//   release               everything back to rest
// Names are SDL's (a b x y back guide start leftstick rightstick
// leftshoulder rightshoulder dpup dpdown dpleft dpright misc1 ...; leftx
// lefty rightx righty lefttrigger righttrigger). Test builds/runs only:
// nothing happens unless the variable is set.
void attach_test_virtual_pad(Backend* b) {
    const char* env = std::getenv("GBARECOMP_TEST_VIRTUAL_PAD");
    if (!b || !env || !*env || *env == '0') return;
#if SDL_VERSION_ATLEAST(2, 24, 0)
    std::string kind;
    for (const char* p = env; *p; ++p)
        kind += static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    Uint16 vid = 0x057e, pid = 0x2009;  // Nintendo Switch Pro Controller
    int style = kPadStyleNintendo;
    static const char* name = "gbarecomp test pad";
    if (kind == "xbox") { vid = 0x045e; pid = 0x02ea; style = kPadStyleXbox; }
    else if (kind == "ps") { vid = 0x054c; pid = 0x09cc; style = kPadStylePlayStation; }
    SDL_VirtualJoystickDesc desc;
    SDL_zero(desc);
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    desc.vendor_id = vid;
    desc.product_id = pid;
    desc.button_mask = (1u << SDL_CONTROLLER_BUTTON_MAX) - 1u;
    desc.axis_mask = (1u << SDL_CONTROLLER_AXIS_MAX) - 1u;
    desc.name = name;
    const int index = SDL_JoystickAttachVirtualEx(&desc);
    if (index < 0) {
        std::fprintf(stderr, "[test-pad] SDL_JoystickAttachVirtualEx failed: %s\n",
                     SDL_GetError());
        return;
    }
    if (!SDL_IsGameController(index)) {
        // Explicit mapping in SDL's button/axis order (virtual button i =
        // controller button i), for SDL builds without automatic virtual
        // mappings.
        char guid[64];
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(index), guid, sizeof(guid));
        std::string map = std::string(guid) + "," + name + ",";
        for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; ++i)
            map += std::string(SDL_GameControllerGetStringForButton(
                       static_cast<SDL_GameControllerButton>(i))) +
                   ":b" + std::to_string(i) + ",";
        for (int i = 0; i < SDL_CONTROLLER_AXIS_MAX; ++i)
            map += std::string(SDL_GameControllerGetStringForAxis(
                       static_cast<SDL_GameControllerAxis>(i))) +
                   ":a" + std::to_string(i) + ",";
        SDL_GameControllerAddMapping(map.c_str());
    }
    b->test_pad = SDL_JoystickOpen(index);
    if (b->test_pad) {
        // Raw trigger axes span -32768..32767 -> 0..32767: rest at -32768.
        SDL_JoystickSetVirtualAxis(b->test_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT, -32768);
        SDL_JoystickSetVirtualAxis(b->test_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, -32768);
    }
    b->test_pad_style = style;
    if (const char* cmd = std::getenv("GBARECOMP_TEST_VIRTUAL_PAD_CMD"))
        b->test_pad_cmd_path = cmd;
    const bool opened = open_game_controller(b, index);
    std::fprintf(stderr,
                 "[test-pad] attached index=%d kind=%s gamecontroller=%d opened=%d "
                 "type=%d cmd=%s\n",
                 index, kind.c_str(), SDL_IsGameController(index) ? 1 : 0,
                 opened ? 1 : 0,
                 b->controller ? static_cast<int>(SDL_GameControllerGetType(b->controller)) : -1,
                 b->test_pad_cmd_path.empty() ? "(none)" : b->test_pad_cmd_path.c_str());
    std::fflush(stderr);
#else
    std::fprintf(stderr, "[test-pad] needs SDL >= 2.24\n");
#endif
}

void test_pad_poll(Backend* b) {
#if SDL_VERSION_ATLEAST(2, 24, 0)
    if (!b || !b->test_pad) return;
    const Uint32 now = SDL_GetTicks();
    for (auto it = b->test_pad_releases.begin(); it != b->test_pad_releases.end();) {
        if (SDL_TICKS_PASSED(now, it->first)) {
            SDL_JoystickSetVirtualButton(b->test_pad, it->second, 0);
            std::fprintf(stderr, "[test-pad] release %s\n",
                         SDL_GameControllerGetStringForButton(
                             static_cast<SDL_GameControllerButton>(it->second)));
            it = b->test_pad_releases.erase(it);
        } else {
            ++it;
        }
    }
    if (b->test_pad_cmd_path.empty() || !SDL_TICKS_PASSED(now, b->test_pad_next_poll))
        return;
    b->test_pad_next_poll = now + 30;
    std::ifstream f(b->test_pad_cmd_path, std::ios::binary);
    if (!f) return;
    f.seekg(0, std::ios::end);
    const long long size = static_cast<long long>(f.tellg());
    if (size < b->test_pad_cmd_offset) b->test_pad_cmd_offset = 0;  // truncated
    if (size <= b->test_pad_cmd_offset) return;
    f.seekg(b->test_pad_cmd_offset);
    std::string chunk(static_cast<std::size_t>(size - b->test_pad_cmd_offset), '\0');
    f.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const auto last_nl = chunk.rfind('\n');
    if (last_nl == std::string::npos) return;  // wait for a complete line
    chunk.resize(last_nl + 1);
    b->test_pad_cmd_offset += static_cast<long long>(chunk.size());
    std::istringstream lines(chunk);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream in(line);
        std::string op, name;
        in >> op;
        if (op.empty() || op[0] == '#') continue;
        auto button = [&](const std::string& n) {
            return static_cast<int>(SDL_GameControllerGetButtonFromString(n.c_str()));
        };
        if (op == "down" || op == "up" || op == "tap") {
            in >> name;
            const int btn = button(name);
            if (btn < 0) {
                std::fprintf(stderr, "[test-pad] unknown button '%s'\n", name.c_str());
                continue;
            }
            int ms = 120;
            if (op == "tap") in >> ms;
            SDL_JoystickSetVirtualButton(b->test_pad, btn, op == "up" ? 0 : 1);
            if (op == "tap") b->test_pad_releases.emplace_back(now + std::max(16, ms), btn);
        } else if (op == "axis") {
            int value = 0;
            in >> name >> value;
            const SDL_GameControllerAxis axis =
                SDL_GameControllerGetAxisFromString(name.c_str());
            if (axis == SDL_CONTROLLER_AXIS_INVALID) {
                std::fprintf(stderr, "[test-pad] unknown axis '%s'\n", name.c_str());
                continue;
            }
            if (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ||
                axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)
                value = std::clamp(value, 0, 32767) * 2 - 32768;
            SDL_JoystickSetVirtualAxis(b->test_pad, axis,
                                       static_cast<Sint16>(std::clamp(value, -32768, 32767)));
        } else if (op == "stick") {
            float x = 0.0f, y = 0.0f;
            in >> x >> y;
            SDL_JoystickSetVirtualAxis(b->test_pad, SDL_CONTROLLER_AXIS_LEFTX,
                static_cast<Sint16>(std::clamp(x, -1.0f, 1.0f) * 32767.0f));
            SDL_JoystickSetVirtualAxis(b->test_pad, SDL_CONTROLLER_AXIS_LEFTY,
                static_cast<Sint16>(std::clamp(y, -1.0f, 1.0f) * 32767.0f));
        } else if (op == "release") {
            for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; ++i)
                SDL_JoystickSetVirtualButton(b->test_pad, i, 0);
            for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; ++a)
                SDL_JoystickSetVirtualAxis(
                    b->test_pad, a,
                    a == SDL_CONTROLLER_AXIS_TRIGGERLEFT ||
                            a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT
                        ? -32768 : 0);
            b->test_pad_releases.clear();
        } else {
            std::fprintf(stderr, "[test-pad] unknown command '%s'\n", line.c_str());
            continue;
        }
        std::fprintf(stderr, "[test-pad] cmd: %s\n", line.c_str());
    }
    std::fflush(stderr);
#else
    (void)b;
#endif
}

// Normalized landscape touch layout. It deliberately leaves the center of the
// screen empty so a stationary long press there can open runtime settings.
uint16_t touch_buttons_at(float x, float y) {
    auto in_circle = [x, y](float cx, float cy, float r) {
        const float dx = x - cx;
        const float dy = y - cy;
        return dx * dx + dy * dy <= r * r;
    };

    uint16_t buttons = 0;
#if defined(__ANDROID__)
    if (x < 0.27f && y > 0.39f) {
        const float dx = x - 0.12f;
        const float dy = y - 0.69f;
        if (std::abs(dx) > std::abs(dy)) {
            if (dx > 0.028f) buttons |= 1u << 4;  // Right
            if (dx < -0.028f) buttons |= 1u << 5; // Left
        } else {
            if (dy < -0.028f) buttons |= 1u << 6; // Up
            if (dy > 0.028f) buttons |= 1u << 7;  // Down
        }
    }
    if (in_circle(0.90f, 0.62f, 0.085f)) buttons |= 1u << 0; // A
    if (in_circle(0.83f, 0.78f, 0.085f)) buttons |= 1u << 1; // B
    if (x >= 0.39f && x <= 0.48f && y >= 0.88f) buttons |= 1u << 2; // Select
    if (x >= 0.52f && x <= 0.61f && y >= 0.88f) buttons |= 1u << 3; // Start
    if (x <= 0.22f && y <= 0.17f) buttons |= 1u << 9; // L
    if (x >= 0.78f && y <= 0.17f) buttons |= 1u << 8; // R
#else
    if (x < 0.31f && y > 0.37f) {
        const float dx = x - 0.17f;
        const float dy = y - 0.70f;
        if (std::abs(dx) > std::abs(dy)) {
            if (dx > 0.035f) buttons |= 1u << 4;  // Right
            if (dx < -0.035f) buttons |= 1u << 5; // Left
        } else {
            if (dy < -0.035f) buttons |= 1u << 6; // Up
            if (dy > 0.035f) buttons |= 1u << 7;  // Down
        }
    }
    if (in_circle(0.87f, 0.62f, 0.095f)) buttons |= 1u << 0; // A
    if (in_circle(0.74f, 0.76f, 0.095f)) buttons |= 1u << 1; // B
    if (x >= 0.39f && x <= 0.48f && y >= 0.84f) buttons |= 1u << 2; // Select
    if (x >= 0.52f && x <= 0.61f && y >= 0.84f) buttons |= 1u << 3; // Start
    if (x <= 0.24f && y <= 0.16f) buttons |= 1u << 9; // L
    if (x >= 0.76f && y <= 0.16f) buttons |= 1u << 8; // R
#endif
    return buttons;
}

Backend::TouchPoint* find_touch(Backend* b, SDL_FingerID id) {
    if (!b) return nullptr;
    for (auto& touch : b->touches)
        if (touch.active && touch.id == id) return &touch;
    return nullptr;
}

Backend::TouchPoint* allocate_touch(Backend* b, SDL_FingerID id) {
    if (!b) return nullptr;
    if (auto* existing = find_touch(b, id)) return existing;
    for (auto& touch : b->touches) {
        if (!touch.active) {
            touch = {};
            touch.active = true;
            touch.id = id;
            return &touch;
        }
    }
    return nullptr;
}

uint16_t active_touch_buttons(const Backend* b) {
    uint16_t buttons = 0;
    if (!b) return buttons;
    for (const auto& touch : b->touches)
        if (touch.active) buttons |= touch.buttons;
    return buttons;
}

void clear_touches(Backend* b) {
    if (!b) return;
    for (auto& touch : b->touches) touch = {};
}

void fill_circle(SDL_Renderer* renderer, int cx, int cy, int radius) {
    for (int y = -radius; y <= radius; ++y) {
        const int half = static_cast<int>(
            std::sqrt(static_cast<float>(radius * radius - y * y)));
        SDL_RenderDrawLine(renderer, cx - half, cy + y, cx + half, cy + y);
    }
}

void render_touch_controls(Backend* b) {
    if (!b || !b->touch_controls || !b->renderer) return;
#if defined(GBARECOMP_RUNTIME_UI)
    if (b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui)) return;
#endif
    int w = b->base_w;
    int h = b->base_h;
#if defined(__ANDROID__)
    if (SDL_GetRendererOutputSize(b->renderer, &w, &h) != 0 ||
        w <= 0 || h <= 0) {
        SDL_GetWindowSize(b->window, &w, &h);
    }
#endif
    const uint16_t held = active_touch_buttons(b);
    SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_BLEND);

    auto color_for = [b, held](int bit) {
        if (held & (1u << bit))
            SDL_SetRenderDrawColor(b->renderer, 255, 214, 74, 220);
        else if (bit == 0)
            SDL_SetRenderDrawColor(b->renderer, 255, 92, 98, 148);
        else if (bit == 1)
            SDL_SetRenderDrawColor(b->renderer, 83, 196, 255, 148);
        else
            SDL_SetRenderDrawColor(b->renderer, 224, 234, 246, 92);
    };
#if defined(__ANDROID__)
    const int dpad_x = static_cast<int>(w * 0.12f);
    const int dpad_y = static_cast<int>(h * 0.69f);
    const int arm = std::max(42, static_cast<int>(h * 0.105f));
    const int thick = std::max(30, static_cast<int>(h * 0.050f));
    SDL_SetRenderDrawColor(b->renderer, 224, 234, 246, 82);
    SDL_Rect vertical{dpad_x - thick / 2, dpad_y - arm,
                      thick, arm * 2};
    SDL_Rect horizontal{dpad_x - arm, dpad_y - thick / 2,
                        arm * 2, thick};
    SDL_RenderFillRect(b->renderer, &vertical);
    SDL_RenderFillRect(b->renderer, &horizontal);

    const int button_r = std::max(34, static_cast<int>(h * 0.060f));
    color_for(0);
    fill_circle(b->renderer, static_cast<int>(w * 0.90f),
                static_cast<int>(h * 0.62f), button_r);
    color_for(1);
    fill_circle(b->renderer, static_cast<int>(w * 0.83f),
                static_cast<int>(h * 0.78f), button_r);

    SDL_SetRenderDrawColor(b->renderer, 224, 234, 246, 70);
    const int shoulder_w = static_cast<int>(w * 0.17f);
    const int shoulder_h = std::max(28, static_cast<int>(h * 0.052f));
    const int shoulder_pad = std::max(16, static_cast<int>(w * 0.015f));
    SDL_Rect left_shoulder{shoulder_pad, static_cast<int>(h * 0.055f),
                           shoulder_w, shoulder_h};
    SDL_Rect right_shoulder{w - shoulder_pad - shoulder_w,
                            static_cast<int>(h * 0.055f),
                            shoulder_w, shoulder_h};
    SDL_RenderFillRect(b->renderer, &left_shoulder);
    SDL_RenderFillRect(b->renderer, &right_shoulder);

    const int pill_w = std::max(58, static_cast<int>(w * 0.055f));
    const int pill_h = std::max(12, static_cast<int>(h * 0.018f));
    SDL_Rect select{static_cast<int>(w * 0.435f) - pill_w / 2,
                    static_cast<int>(h * 0.925f), pill_w, pill_h};
    SDL_Rect start{static_cast<int>(w * 0.565f) - pill_w / 2,
                   static_cast<int>(h * 0.925f), pill_w, pill_h};
    SDL_RenderFillRect(b->renderer, &select);
    SDL_RenderFillRect(b->renderer, &start);
#else
    const int dpad_x = static_cast<int>(w * 0.17f);
    const int dpad_y = static_cast<int>(h * 0.70f);
    const int arm = std::max(8, h / 11);
    const int thick = std::max(6, h / 17);
    SDL_SetRenderDrawColor(b->renderer, 235, 245, 255, 70);
    SDL_Rect vertical{dpad_x - thick / 2, dpad_y - arm,
                      thick, arm * 2};
    SDL_Rect horizontal{dpad_x - arm, dpad_y - thick / 2,
                        arm * 2, thick};
    SDL_RenderFillRect(b->renderer, &vertical);
    SDL_RenderFillRect(b->renderer, &horizontal);

    const int button_r = std::max(7, h / 18);
    color_for(0);
    fill_circle(b->renderer, static_cast<int>(w * 0.87f),
                static_cast<int>(h * 0.62f), button_r);
    color_for(1);
    fill_circle(b->renderer, static_cast<int>(w * 0.74f),
                static_cast<int>(h * 0.76f), button_r);

    SDL_SetRenderDrawColor(b->renderer, 235, 245, 255, 70);
    SDL_Rect left_shoulder{0, 0, static_cast<int>(w * 0.24f),
                           std::max(5, h / 14)};
    SDL_Rect right_shoulder{static_cast<int>(w * 0.76f), 0,
                            static_cast<int>(w * 0.24f),
                            std::max(5, h / 14)};
    SDL_RenderFillRect(b->renderer, &left_shoulder);
    SDL_RenderFillRect(b->renderer, &right_shoulder);
    SDL_Rect select{static_cast<int>(w * 0.40f), static_cast<int>(h * 0.87f),
                    static_cast<int>(w * 0.07f), std::max(3, h / 32)};
    SDL_Rect start{static_cast<int>(w * 0.53f), static_cast<int>(h * 0.87f),
                   static_cast<int>(w * 0.07f), std::max(3, h / 32)};
    SDL_RenderFillRect(b->renderer, &select);
    SDL_RenderFillRect(b->renderer, &start);
#endif

    for (const auto& touch : b->touches) {
        if (!touch.active || !touch.long_press_candidate) continue;
        const Uint32 elapsed = SDL_GetTicks() - touch.started_at;
        const float progress =
            std::min(1.0f, static_cast<float>(elapsed) / 650.0f);
        SDL_SetRenderDrawColor(b->renderer, 80, 210, 255, 190);
        SDL_Rect bar{static_cast<int>(w * 0.30f), std::max(2, h / 30),
                     static_cast<int>(w * 0.40f * progress),
                     std::max(2, h / 45)};
        SDL_RenderFillRect(b->renderer, &bar);
    }
    SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(b->renderer, 7, 11, 20, 255);
}

// GBA KEYINPUT bit order: 0=A 1=B 2=Sel 3=Sta 4=Right 5=Left 6=Up 7=Down 8=R 9=L.
// [controls] The keyboard/controller defaults now live in input_bindings.cpp
// (same recomp-ui keyboard defaults: A=X, B=Z, L=C, R=V, Start=Return,
// Select=RShift, D-pad=arrows).

// config.ini [KeyMap] key names, in HostHotkey order. [controls] Fullscreen,
// Pause and DisplayPerf are owned by the binding set (these names only
// seed it); the remaining rows are still matched here. No built-in defaults:
// those that had one moved to input_bindings.cpp.
const char* const kHotkeyNames[HK_COUNT] = {
    "Fullscreen", "Pause",
    "WindowBigger", "WindowSmaller",
    "VolumeUp", "VolumeDown", "DisplayPerf",
    "SolarBrighter", "SolarDimmer", "SolarLive",
};

bool hotkey_owned_by_bindings(int h) {
    return h == HK_FULLSCREEN || h == HK_PAUSE || h == HK_DISPLAY_PERF;
}

// Parse a [KeyMap] value ("Ctrl+R", "Alt+Return", "F", "" = unbound) into a
// HotkeyBind. Mirrors the format recomp-ui's hotkey editor writes
// (SDL keycode name with Ctrl+/Alt+/Shift+ prefixes).
HotkeyBind parse_hotkey(const char* value) {
    HotkeyBind hb;
    if (!value || !*value) return hb;
    std::string v = value;
    Uint16 mods = 0;
    for (;;) {
        if (v.rfind("Ctrl+", 0) == 0)       { mods |= KMOD_CTRL;  v.erase(0, 5); }
        else if (v.rfind("Alt+", 0) == 0)   { mods |= KMOD_ALT;   v.erase(0, 4); }
        else if (v.rfind("Shift+", 0) == 0) { mods |= KMOD_SHIFT; v.erase(0, 6); }
        else break;
    }
    SDL_Keycode k = SDL_GetKeyFromName(v.c_str());
    if (k == SDLK_UNKNOWN) return hb;   // unparseable = unbound
    hb.key = k;
    hb.mods = mods;
    return hb;
}

// True when `hb` is bound and its required modifiers are (all) held. Ctrl/
// Alt/Shift not required by the binding must NOT be held — so "P" and
// "Shift+P" stay distinct bindings.
bool hotkey_mods_ok(const HotkeyBind& hb, Uint16 state_mods) {
    auto want = [&](Uint16 m) { return (hb.mods & m) != 0; };
    auto held = [&](Uint16 m) { return (state_mods & m) != 0; };
    return want(KMOD_CTRL) == held(KMOD_CTRL) &&
           want(KMOD_ALT) == held(KMOD_ALT) &&
           want(KMOD_SHIFT) == held(KMOD_SHIFT);
}

// Minimal INI section scan shared by keybinds.ini and config.ini [KeyMap]:
// calls fn(key, value) for each assignment inside `section`.
template <typename Fn>
void ini_scan_section(const char* path, const char* section, Fn fn) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) return;
    char line[512];
    bool in_section = false;
    while (std::fgets(line, sizeof(line), f)) {
        char* s = line;
        while (*s == ' ' || *s == '\t') ++s;
        size_t n = std::strlen(s);
        while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t'))
            s[--n] = '\0';
        if (!*s || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char* close = std::strchr(s, ']');
            if (close) *close = '\0';
            in_section = SDL_strcasecmp(s + 1, section) == 0;
            continue;
        }
        if (!in_section) continue;
        char* eq = std::strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = s;
        char* val = eq + 1;
        size_t kl = std::strlen(key);
        while (kl && (key[kl-1] == ' ' || key[kl-1] == '\t')) key[--kl] = '\0';
        while (*val == ' ' || *val == '\t') ++val;
        char* hash = std::strchr(val, '#');
        if (hash) *hash = '\0';
        size_t vl = std::strlen(val);
        while (vl && (val[vl-1] == ' ' || val[vl-1] == '\t')) val[--vl] = '\0';
        fn(key, val);
    }
    std::fclose(f);
}

// Resolve the screen model: the per-game [video].screen from game.toml
// (`toml_screen`) is the default; GBARECOMP_SCREEN overrides it at launch.
// Unset/unrecognized → Raw (passthrough). Tokens: raw|unlit|frontlit|
// backlit|classic.
runtime::ColorSettings resolve_color_settings(const char* toml_screen) {
    runtime::ColorSettings s;
    runtime::ScreenKind k;
    if (toml_screen && runtime::screen_kind_from_name(toml_screen, k)) s.screen = k;
    if (const char* env = std::getenv("GBARECOMP_SCREEN")) {
        if (runtime::screen_kind_from_name(env, k)) s.screen = k;
    }
    return s;
}

// SDL audio pull callback: render exactly `len` bytes of device-rate mono S16
// from the bridge ring. The bridge emits faded silence (not raw zeros) before
// prime / on underrun, so a momentarily-starved producer no longer clicks.
void gba_audio_callback(void* userdata, Uint8* stream, int len) {
    auto* b = static_cast<Backend*>(userdata);
    int frames = len / static_cast<int>(sizeof(int16_t)); // mono
    if (b && b->bridge_ready) {
        SDL_LockMutex(b->audio_mtx);
        rab_pull(&b->bridge, reinterpret_cast<int16_t*>(stream), frames);
        SDL_UnlockMutex(b->audio_mtx);
    } else {
        SDL_memset(stream, 0, len);
    }
}

#if defined(GBARECOMP_RUNTIME_UI)
void sync_imgui_gamepad(Backend* b, SDL_GameController* pad) {
    if (!b || !b->runtime_imgui_ready) return;
    ImGui::SetCurrentContext(b->runtime_imgui_context);
    // Manual mode: the backend reads only this handle and never opens or
    // closes controllers itself (its AutoFirst default would pick SDL's
    // first device, which need not be the bound one).
    if (pad) ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_Manual, &pad, 1);
    else ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_Manual, nullptr, 0);
}
#else
void sync_imgui_gamepad(Backend*, SDL_GameController*) {}
#endif

#if defined(GBARECOMP_RUNTIME_UI)
bool runtime_imgui_init(Backend* b) {
    IMGUI_CHECKVERSION();
    b->runtime_imgui_context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    ImGui::StyleColorsDark();
#if defined(__ANDROID__)
    io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
    io.FontGlobalScale = 1.75f;
    ImGui::GetStyle().ScaleAllSizes(1.75f);
    ImGui::GetStyle().TouchExtraPadding = ImVec2(5.0f, 5.0f);
#endif

    if (!ImGui_ImplSDL2_InitForSDLRenderer(b->window, b->renderer)) {
        std::fprintf(stderr,
                     "host_window: ImGui SDL2 platform initialization failed\n");
        ImGui::DestroyContext();
        b->runtime_imgui_context = nullptr;
        return false;
    }
    if (!ImGui_ImplSDLRenderer2_Init(b->renderer)) {
        std::fprintf(stderr,
                     "host_window: ImGui SDL_Renderer2 initialization failed\n");
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        b->runtime_imgui_context = nullptr;
        return false;
    }
    b->runtime_imgui_ready = true;
    return true;
}

void runtime_imgui_shutdown(Backend* b) {
    if (!b->runtime_imgui_ready) return;
    ImGui::SetCurrentContext(b->runtime_imgui_context);
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    b->runtime_imgui_context = nullptr;
    b->runtime_imgui_ready = false;
}

bool runtime_modal_open(const Backend* b) {
    return b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui);
}

// [window] The bar is the title bar of a windowed window (round 19, the user:
// "essas 2 barras ... da pra ela ser 1 so, e deixar sempre visivel no modo
// janela"): no system caption, the bar always shown (mouse-driven like a
// revealed bar: it never takes the game's keyboard or controller).
bool titlebar_active(const Backend* b) {
    return b->titlebar_on && b->overlay_draw && b->fullscreen == 0;
}

bool bar_shown_now(const Backend* b) {
    return b->overlay_draw && (b->bar_pinned || b->bar_auto || titlebar_active(b));
}

// The window's height holds the title band once (band_in_window): a windowed,
// not maximized window grows or shrinks by a change of it, so the picture
// keeps its size (the first bar frame, a fullscreen -> windowed switch).
void sync_title_band(Backend* b) {
#if !defined(__ANDROID__)
    if (!b || !b->window || b->fullscreen != 0) return;
    if (SDL_GetWindowFlags(b->window) & SDL_WINDOW_MAXIMIZED) return;
    const int want = titlebar_active(b) ? b->title_h : 0;
    if (want == b->band_in_window) return;
    int cw = 0, ch = 0;
    SDL_GetWindowSize(b->window, &cw, &ch);
    const int grow = want - b->band_in_window;
    SDL_SetWindowSize(b->window, cw, std::max(1, ch + grow));
    if (cw == b->auto_w && ch == b->auto_h) b->auto_h = ch + grow;
    b->band_in_window = want;
#else
    (void)b;
#endif
}

// Window frame for the current mode: no system caption while the bar is the
// title bar.
void apply_window_frame(Backend* b) {
#if !defined(__ANDROID__)
    if (!b || !b->window || b->fullscreen != 0) return;
    SDL_SetWindowBordered(b->window, titlebar_active(b) ? SDL_FALSE : SDL_TRUE);
#else
    (void)b;
#endif
}

// Hit test of the borderless window: its edges resize it, the bar's free span
// moves it (Windows then also maximizes on a double click and snaps).
SDL_HitTestResult title_hit_test(SDL_Window* win, const SDL_Point* p, void* data) {
    const auto* b = static_cast<const Backend*>(data);
    if (!b || !titlebar_active(b) || !p) return SDL_HITTEST_NORMAL;
    int w = 0, h = 0;
    SDL_GetWindowSize(win, &w, &h);
    const Uint32 flags = SDL_GetWindowFlags(win);
    if ((flags & SDL_WINDOW_RESIZABLE) && !(flags & SDL_WINDOW_MAXIMIZED)) {
        const int e = std::max(4, static_cast<int>(5.0f * b->ui_scale));
        const bool l = p->x < e, r = p->x >= w - e, t = p->y < e, d = p->y >= h - e;
        if (t && l) return SDL_HITTEST_RESIZE_TOPLEFT;
        if (t && r) return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (d && l) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (d && r) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (t) return SDL_HITTEST_RESIZE_TOP;
        if (d) return SDL_HITTEST_RESIZE_BOTTOM;
        if (l) return SDL_HITTEST_RESIZE_LEFT;
        if (r) return SDL_HITTEST_RESIZE_RIGHT;
    }
    // (the bar's free span is client: the port moves the window itself, so
    // the game keeps running while it is dragged; the system's move loop
    // held the whole frame loop)
    return SDL_HITTEST_NORMAL;
}

// ImGui owns the game controls: an open menu, nav focus on the bar, or a
// focused overlay window. Valid for the last built frame. Mouse hover alone
// (e.g. a bar revealed by the cursor at the top edge) does not count: mouse
// events are still swallowed while ImGui wants the mouse (see pump()), but the
// game keeps receiving keyboard/pad input, since it is not paused then.
// [controls] A bar pinned by the toggle binding (or the menus) is menu mode:
// it owns the keyboard and controller even when ImGui momentarily has no nav
// focus (e.g. right after controller B closed a submenu), so a press meant
// for the menus never reaches the game.
bool overlay_captures(const Backend* b) {
    return b->overlay_draw &&
           (b->imgui_popup_open || b->imgui_want_kb || b->overlay_modal ||
            b->bar_pinned || b->capture_mode != 0);
}

// [controls] The toggle-menu action (F10 / Esc / controller Guide by
// default): open the bar pinned with keyboard/gamepad focus on "Jogo", or —
// when the bar or an overlay window is open — close all of it.
void toggle_menu(Backend* b, const char* source) {
    if (!b->overlay_draw) return;
    // A menu opened with the mouse on a mouse-revealed bar counts as open
    // too (it pauses the game), so the toggle closes it instead of pinning.
    const bool anything_open = b->bar_pinned || b->overlay_modal ||
                               (bar_shown_now(b) && b->imgui_popup_open);
    if (anything_open) {
        b->bar_pinned = false;
        b->bar_auto = false;
        b->bar_focus_request = false;
        b->bar_close_popups = true;
        b->overlay_close_request = true;
    } else {
        b->bar_pinned = true;
        b->bar_auto = false;
        b->bar_focus_request = true;
    }
    std::fprintf(stderr, "[menu-bar] %s (%s)\n", anything_open ? "hidden" : "shown",
                 source);
}

#endif  // GBARECOMP_RUNTIME_UI (the capture helpers below are UI-independent)

// [controls] Binding capture: route one key/controller input to the controls
// window. Returns true when the event is consumed (never reaches ImGui or the
// game). Releases still reach ImGui so its key state stays accurate.
void finish_capture(Backend* b, int result) {
    b->capture_mode = 0;
    b->capture_result = result;
    b->capture_pending_mod = 0;
    b->capture_wait_release = true;
    std::fprintf(stderr, "[controls] capture %s key=%s pad=%s\n",
                 result == 1 ? "captured" : result == 2 ? "cancelled" : "cleared",
                 key_binding_token(b->capture_key).c_str(),
                 pad_binding_token(b->capture_pad).c_str());
}

bool capture_event(Backend* b, const SDL_Event& e) {
    switch (e.type) {
        case SDL_KEYDOWN: {
            if (e.key.repeat) return true;
            const SDL_Scancode sc = e.key.keysym.scancode;
            if (sc == SDL_SCANCODE_ESCAPE) { finish_capture(b, 2); return true; }
            if (sc == SDL_SCANCODE_BACKSPACE || sc == SDL_SCANCODE_DELETE) {
                b->capture_key = KeyBinding{};
                b->capture_pad = kPadNone;
                finish_capture(b, 3);
                return true;
            }
            if (b->capture_mode != 1) return true;   // controller capture
            if (is_modifier_scancode(sc)) {
                if (sc == SDL_SCANCODE_LGUI || sc == SDL_SCANCODE_RGUI) return true;
                if (!b->capture_allow_mods) {
                    b->capture_key = KeyBinding{sc, 0};
                    finish_capture(b, 1);
                } else {
                    // A hotkey may be a modifier alone (bound on release) or
                    // a modifier combination (bound on the next key).
                    b->capture_pending_mod = sc;
                }
                return true;
            }
            b->capture_key = KeyBinding{
                sc, b->capture_allow_mods ? held_mod_bits(e.key.keysym.mod) : 0u};
            finish_capture(b, 1);
            return true;
        }
        case SDL_KEYUP:
            if (b->capture_mode == 1 && b->capture_pending_mod &&
                e.key.keysym.scancode == b->capture_pending_mod) {
                KeyBinding k{b->capture_pending_mod, 0};
                k.mods = held_mod_bits(SDL_GetModState());
                // Its own bit is implied (see key_mods_match).
                KeyBinding self = k;
                self.mods = 0;
                if (key_mods_match(self, k.mods)) k.mods = 0;
                b->capture_key = k;
                finish_capture(b, 1);
            }
            return false;
        case SDL_TEXTINPUT:
        case SDL_TEXTEDITING:
            return true;
        case SDL_CONTROLLERBUTTONDOWN:
            if (b->capture_mode == 2 && b->controller &&
                e.cbutton.which == b->controller_id) {
                b->capture_pad = e.cbutton.button;
                finish_capture(b, 1);
            } else if (b->capture_mode == 1) {
                // A keyboard capture started from the controller (A on a
                // Teclado slot): any controller button backs out of it, since
                // ImGui navigation (and so the Cancelar button) is off.
                finish_capture(b, 2);
            }
            return true;
        case SDL_CONTROLLERBUTTONUP:
            return true;
        case SDL_CONTROLLERAXISMOTION: {
            if (b->capture_mode != 2 || !b->controller ||
                e.caxis.which != b->controller_id)
                return true;
            const int axis = e.caxis.axis;
            if (axis < 0 || axis >= SDL_CONTROLLER_AXIS_MAX) return true;
            const int v = e.caxis.value;
            const bool trigger = axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ||
                                 axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
            if (!b->capture_axis_armed[axis]) {
                // An axis already deflected when capture began must return
                // to rest first (a resting trigger or a drifting stick).
                if (std::abs(v) < 9830) b->capture_axis_armed[axis] = true;
                return true;
            }
            if (trigger ? v >= 19660 : std::abs(v) >= 19660) {
                b->capture_pad = pad_axis_code(axis, trigger || v > 0);
                finish_capture(b, 1);
            }
            return true;
        }
        default:
            return false;
    }
}

bool all_inputs_released(const Backend* b) {
    int n = 0;
    const Uint8* ks = SDL_GetKeyboardState(&n);
    for (int i = 0; i < n; ++i)
        if (ks[i]) return false;
    if (b->controller && SDL_GameControllerGetAttached(b->controller)) {
        for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; ++i)
            if (SDL_GameControllerGetButton(b->controller,
                                            static_cast<SDL_GameControllerButton>(i)))
                return false;
        for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; ++a)
            if (std::abs(SDL_GameControllerGetAxis(
                    b->controller, static_cast<SDL_GameControllerAxis>(a))) >= 9830)
                return false;
    }
    return true;
}

#if defined(GBARECOMP_RUNTIME_UI)
void runtime_imgui_render(Backend* b) {
    if (!b->runtime_imgui_ready) return;
    const bool modal_open = runtime_modal_open(b);
    const bool bar_shown = bar_shown_now(b);
    const bool overlay = b->overlay_draw &&
                         (bar_shown || b->overlay_frames || b->overlay_modal);
    if (!modal_open && !overlay) {
        // Nothing to draw: keep the historical zero-cost present path and
        // drop any stale capture from the last overlay frame.
        b->imgui_want_kb = false;
        b->imgui_want_mouse = false;
        b->imgui_popup_open = false;
        b->imgui_built_last = false;
        return;
    }
    ImGui::SetCurrentContext(b->runtime_imgui_context);
    {
        ImGuiIO& io = ImGui::GetIO();
        if (!b->imgui_built_last) {
            // [menu-bar] First ImGui frame after an idle stretch: drop the
            // game key presses ImGui queued meanwhile (pump() forwards every
            // SDL event), so they are not replayed into the menus as
            // navigation, and release any key ImGui still thinks is held.
            io.ClearEventsQueue();
            io.ClearInputKeys();
            if (SDL_GetMouseFocus() == b->window) {
                int mx = 0, my = 0;
                SDL_GetMouseState(&mx, &my);
                io.AddMousePosEvent(static_cast<float>(mx), static_cast<float>(my));
            }
        }
        // Keyboard/gamepad navigation belongs to a bar opened with the toggle
        // binding (or an open overlay window) only. A bar revealed by the
        // mouse stays mouse-driven, so it never takes the keyboard from the
        // running game. [controls] Off while a binding is being captured and
        // until every key/button is released afterwards, so the press that
        // was bound (e.g. pad A or D-pad) is not also read as navigation.
        constexpr ImGuiConfigFlags kNav =
            ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        const bool nav = ((bar_shown && b->bar_pinned) || b->overlay_modal) &&
                         !modal_open && b->capture_mode == 0 &&
                         !b->capture_wait_release;
        if (nav) io.ConfigFlags |= kNav;
        else io.ConfigFlags &= ~kNav;
        // [window] An idle-hidden cursor stays hidden while an overlay (a
        // notice) is drawn: ImGui would otherwise show it every frame.
        if (b->cursor_hidden) io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        else io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    }
    b->imgui_built_last = true;

    // Native GBA presentation uses a 240x160 SDL logical size. ImGui must see
    // and render into the full drawable, then the exact game state must be
    // restored before the next frame.
    int logical_w = 0;
    int logical_h = 0;
    SDL_Rect viewport{};
    SDL_RenderGetLogicalSize(b->renderer, &logical_w, &logical_h);
    SDL_RenderGetViewport(b->renderer, &viewport);
    SDL_RenderSetLogicalSize(b->renderer, 0, 0);
    SDL_RenderSetViewport(b->renderer, nullptr);

    ImGui_ImplSDLRenderer2_NewFrame();
    if (b->ui_font_nearest && ImGui::GetIO().Fonts->TexID)
        SDL_SetTextureScaleMode(reinterpret_cast<SDL_Texture*>(static_cast<intptr_t>(ImGui::GetIO().Fonts->TexID)),
                                SDL_ScaleModeNearest);
    ImGui_ImplSDL2_NewFrame();
    if (!b->imgui_stick_scroll) {
        // [controls] The left stick reaches ImGui as released (the backend
        // queued its axes this frame; D-pad navigation is untouched).
        ImGuiContext& g = *GImGui;
        for (ImGuiInputEvent& ev : g.InputEventsQueue)
            if (ev.Type == ImGuiInputEventType_Key && ev.Key.Key >= ImGuiKey_GamepadLStickLeft &&
                ev.Key.Key <= ImGuiKey_GamepadLStickDown) {
                ev.Key.Down = false;
                ev.Key.AnalogValue = 0.0f;
            }
        for (int k = ImGuiKey_GamepadLStickLeft; k <= ImGuiKey_GamepadLStickDown; ++k)
            if (ImGui::GetKeyData(static_cast<ImGuiKey>(k))->Down)
                ImGui::GetIO().AddKeyAnalogEvent(static_cast<ImGuiKey>(k), false, 0.0f);
    }
    if (!b->ui_pending.empty()) {   // test aid (GBARECOMP_UI_SCRIPT)
        ImGuiIO& io = ImGui::GetIO();
        for (const auto& st : b->ui_pending) {
            if (st.kind == 1) io.AddMousePosEvent(st.x, st.y);
            else if (st.kind == 2) io.AddMouseButtonEvent(0, true);
            else if (st.kind == 3) io.AddMouseButtonEvent(0, false);
            else if (st.kind == 6) io.AddInputCharactersUTF8(st.text.c_str());
            else if (st.kind == 7) { io.AddKeyEvent(ImGuiKey_Enter, true); io.AddKeyEvent(ImGuiKey_Enter, false); }
            else if (st.kind == 8) io.AddMouseWheelEvent(0.0f, st.y);
        }
        b->ui_pending.clear();
    }
    ImGui::NewFrame();
    if (b->bar_close_popups) {
        // A bar hidden with a menu open must not reopen it next time, and
        // must not keep keyboard/nav focus (which would make it capture the
        // game's keys the next time the mouse reveals it).
        ImGui::ClosePopupsExceptModals();
        if (!runtime_modal_open(b)) ImGui::SetWindowFocus(nullptr);
        b->bar_close_popups = false;
    }
    if (overlay) b->overlay_draw(b->overlay_ctx);
    if (modal_open) recomp_runtime_ui_render_imgui(b->runtime_ui);
    // [window] The always-shown title bar is mouse-driven: once its menus are
    // closed it keeps no focus, so the game gets its keyboard back at once.
    // (not while a press is in progress: that cancelled the window buttons'
    // clicks, which fire on release)
    if (titlebar_active(b) && !b->bar_pinned && !b->overlay_modal && !modal_open &&
        GImGui->ActiveId == 0 && !ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        GImGui->NavWindow && (GImGui->NavWindow->Flags & ImGuiWindowFlags_MenuBar))
        ImGui::SetWindowFocus(nullptr);
    ImGui::Render();
    ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), b->renderer);
    {
        const ImGuiIO& io = ImGui::GetIO();
        b->imgui_want_kb = overlay && (io.WantCaptureKeyboard || io.WantTextInput);
        b->imgui_want_mouse = overlay && io.WantCaptureMouse;
        b->imgui_popup_open = overlay &&
            ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId |
                                       ImGuiPopupFlags_AnyPopupLevel);
        b->bar_height_px = bar_shown ? ImGui::GetFrameHeight() : 0.0f;
        // [window] The title bar's band follows the bar's height; a window
        // at its own size grows by it, so the picture keeps its size.
        if (bar_shown) b->title_h = static_cast<int>(std::ceil(ImGui::GetFrameHeight()));
        sync_title_band(b);
    }

    // Restoring the logical size makes SDL recompute the letterboxed viewport
    // for the CURRENT window size. Re-applying the viewport saved above would
    // pin a stale rectangle after a resize/fullscreen switch (the image then
    // sits in the old corner for as long as the overlay draws every frame).
    (void)viewport;
    SDL_RenderSetLogicalSize(b->renderer, logical_w, logical_h);
    if (logical_w == 0 || logical_h == 0) SDL_RenderSetViewport(b->renderer, nullptr);
}

// Legacy recomp-ui settings modal input. [controls] The runner no longer
// creates the modal (ui is null, so this returns at once), and nothing here
// opens it any more: Esc and the controller Guide button are the menu bar's
// toggle-menu binding. Kept only so a host that still installs a modal can
// navigate and close it.
bool runtime_ui_event(RecompRuntimeUi* ui, const SDL_Event& e) {
    if (!ui) return false;
    if (!recomp_runtime_ui_is_open(ui)) return false;
    // A focused text field owns the keyboard. ImGui already saw this event
    // (ImGui_ImplSDL2_ProcessEvent runs first in pump()), so the field is
    // receiving the keystrokes; mapping them to navigation as well would move
    // the selection out from under the caret and letters would double as menu
    // input. Still swallow them so the guest never sees the player typing.
    //
    // Guarded because TEXT items post-date some recomp-ui pins: calling this
    // unconditionally would fail to link against an older submodule, which is
    // the same trap the gyro fields already avoid in launcher_seam.h.
#if defined(RECOMP_RUNTIME_UI_HAS_TEXT)
    if (recomp_runtime_ui_wants_text_input(ui)) return true;
#endif
    if (e.type != SDL_KEYDOWN && e.type != SDL_KEYUP &&
        e.type != SDL_CONTROLLERBUTTONDOWN && e.type != SDL_CONTROLLERBUTTONUP)
        return false;
    RecompRuntimeUiInput input;
    bool mapped = true;
    const int pressed = e.type == SDL_KEYDOWN || e.type == SDL_CONTROLLERBUTTONDOWN;
    const int repeat = e.type == SDL_KEYDOWN ? e.key.repeat : 0;
    if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
        switch (e.key.keysym.scancode) {
            case SDL_SCANCODE_ESCAPE: input = RECOMP_RUNTIME_UI_INPUT_BACK; break;
            case SDL_SCANCODE_UP: input = RECOMP_RUNTIME_UI_INPUT_UP; break;
            case SDL_SCANCODE_DOWN: input = RECOMP_RUNTIME_UI_INPUT_DOWN; break;
            case SDL_SCANCODE_LEFT: input = RECOMP_RUNTIME_UI_INPUT_LEFT; break;
            case SDL_SCANCODE_RIGHT: input = RECOMP_RUNTIME_UI_INPUT_RIGHT; break;
            case SDL_SCANCODE_RETURN:
            case SDL_SCANCODE_SPACE: input = RECOMP_RUNTIME_UI_INPUT_ACCEPT; break;
            default: mapped = false; break;
        }
    } else {
        switch (e.cbutton.button) {
            case SDL_CONTROLLER_BUTTON_GUIDE:
                if (pressed) recomp_runtime_ui_close(ui);
                return true;
            case SDL_CONTROLLER_BUTTON_DPAD_UP: input = RECOMP_RUNTIME_UI_INPUT_UP; break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN: input = RECOMP_RUNTIME_UI_INPUT_DOWN; break;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT: input = RECOMP_RUNTIME_UI_INPUT_LEFT; break;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: input = RECOMP_RUNTIME_UI_INPUT_RIGHT; break;
            case SDL_CONTROLLER_BUTTON_A: input = RECOMP_RUNTIME_UI_INPUT_ACCEPT; break;
            case SDL_CONTROLLER_BUTTON_B: input = RECOMP_RUNTIME_UI_INPUT_BACK; break;
            default: mapped = false; break;
        }
    }
    if (mapped && recomp_runtime_ui_is_open(ui))
        recomp_runtime_ui_handle_input(ui, input, pressed, repeat);
    return recomp_runtime_ui_is_open(ui) || mapped;
}
#endif

// The faithful 240x160 path presents through SDL's logical size; expanded and
// resize-driven views compute their destination explicitly in present() and
// need the logical size cleared. open() chose once; live geometry changes
// (native <-> wide) must re-select it, otherwise a wide destination rectangle
// is interpreted in 240x160 logical units (native -> wide) or the native copy
// stretches to the whole window (wide -> native).
void apply_presentation_mode(Backend* b) {
#if !defined(__ANDROID__)
    if (!b || !b->renderer) return;
    if (b->expanded_view || b->resize_driven_view) {
        SDL_RenderSetLogicalSize(b->renderer, 0, 0);
        SDL_RenderSetViewport(b->renderer, nullptr);
    } else {
        SDL_RenderSetLogicalSize(b->renderer, b->base_w, b->base_h);
    }
#else
    (void)b;
#endif
}

// [hd] Upload screen `index` once its pixels are decoded (nullptr until then,
// or when the image could not be used).
SDL_Texture* hd_texture(Backend* b, int index) {
    if (!b->hd_set || index < 0 || index >= b->hd_set->count()) return nullptr;
    const std::size_t n = static_cast<std::size_t>(b->hd_set->count());
    if (b->hd_tex.size() != n) {
        b->hd_tex.assign(n, nullptr);
        b->hd_corner.assign(n, 0);
        b->hd_failed.assign(n, 0);
    }
    if (b->hd_tex[index]) return b->hd_tex[index];
    if (b->hd_failed[index]) return nullptr;
    HdScreenImage* im = b->hd_set->image(index);
    if (!im || !im->usable) { b->hd_failed[index] = 1; return nullptr; }
    if (!im->decoded.load(std::memory_order_acquire)) return nullptr;  // still decoding
    if (!im->rgba) { b->hd_failed[index] = 1; return nullptr; }
    SDL_Texture* t = SDL_CreateTexture(b->renderer, SDL_PIXELFORMAT_ABGR8888,
                                       SDL_TEXTUREACCESS_STATIC, im->width, im->height);
    if (!t || SDL_UpdateTexture(t, nullptr, im->rgba, im->width * 4) != 0) {
        std::fprintf(stderr, "[gbarecomp:hd] %s: texture %dx%d failed: %s\n",
                     im->id.c_str(), im->width, im->height, SDL_GetError());
        if (t) SDL_DestroyTexture(t);
        b->hd_failed[index] = 1;
        return nullptr;
    }
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);   // HD source: smooth scaling
#endif
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    const unsigned char* p = im->rgba + (static_cast<std::size_t>(im->ry) * im->width + im->rx) * 4;
    b->hd_corner[index] = (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
    b->hd_tex[index] = t;
    b->hd_set->release_pixels(index);
    return t;
}

void destroy_hd_textures(Backend* b) {
    for (SDL_Texture*& t : b->hd_tex) {
        if (t) SDL_DestroyTexture(t);
        t = nullptr;
    }
}

void fill_rgb(SDL_Renderer* r, const SDL_FRect& rect, uint32_t rgb, float alpha) {
    if (alpha <= 0.0f || rect.w <= 0.0f || rect.h <= 0.0f) return;
    const int a = static_cast<int>(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
    if (a <= 0) return;
    SDL_SetRenderDrawBlendMode(r, a >= 255 ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255,
                           static_cast<Uint8>(a));
    SDL_RenderFillRectF(r, &rect);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

// [hd] The HD screen of this frame, at window resolution over the game
// picture. `picture` is where the logical surface (or its zoom-in `crop`) was
// drawn, in renderer output pixels with no logical size active.
//   Full screens: the image (or its manifest region) is letterboxed into the
//   picture; the bars take the image's top-left colour so a 16:9 picture at
//   another aspect reads as one screen.
//   Anchored screens: the region replaces a rectangle of the native picture;
//   that rectangle is first filled with the game's backing colour, then the
//   region is fitted inside it, centred.
// [video] "Efeito de tela" over the game picture: dark lines between the
// source rows (1, CRT scanlines) or between rows and columns (2, LCD grid),
// only when a source pixel is at least 2 window pixels tall.
void render_screen_effect(Backend* b, const SDL_Rect& dst, int logical_w, int logical_h) {
    if (!b || b->screen_effect <= 0 || logical_w <= 0 || logical_h <= 0) return;
    const float py = static_cast<float>(dst.h) / static_cast<float>(logical_h);
    const float px = static_cast<float>(dst.w) / static_cast<float>(logical_w);
    if (py < 2.0f) return;
    std::vector<SDL_Rect> rects;
    rects.reserve(static_cast<std::size_t>(logical_h + (b->screen_effect == 2 ? logical_w : 0)));
    const int th = std::max(1, static_cast<int>(py * (b->screen_effect == 2 ? 0.25f : 0.4f)));
    for (int r = 0; r < logical_h; ++r) {
        const int y1 = dst.y + static_cast<int>(std::lround((r + 1) * py));
        rects.push_back(SDL_Rect{dst.x, y1 - th, dst.w, th});
    }
    if (b->screen_effect == 2 && px >= 2.0f) {
        const int tw = std::max(1, static_cast<int>(px * 0.25f));
        for (int c = 0; c < logical_w; ++c) {
            const int x1 = dst.x + static_cast<int>(std::lround((c + 1) * px));
            rects.push_back(SDL_Rect{x1 - tw, dst.y, tw, dst.h});
        }
    }
    SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(b->renderer, 0, 0, 0, b->screen_effect == 2 ? 60 : 85);
    SDL_RenderFillRects(b->renderer, rects.data(), static_cast<int>(rects.size()));
    SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_NONE);
}

// The native fade is then laid over the whole area (p' = p + (c - p) * fade).
void render_hd_screen(Backend* b, const SDL_Rect& picture, const SDL_Rect* crop,
                      const uint8_t* surface) {
    if (!b->hd_set || !b->hd_state || !b->hd_state->active ||
        (b->hd_enabled && !*b->hd_enabled) || picture.w <= 0 || picture.h <= 0)
        return;
    const HdScreenFrame& f = b->hd_state->frame;
    SDL_Texture* tex = hd_texture(b, f.screen);
    if (!tex) return;
    HdScreenImage* im = b->hd_set->image(f.screen);
    const SDL_Rect src{im->rx, im->ry, im->rw, im->rh};
    SDL_FRect area{};
    uint32_t backing = 0;
    if (!im->anchored) {
        area = SDL_FRect{float(picture.x), float(picture.y), float(picture.w), float(picture.h)};
        backing = b->hd_corner[f.screen];
    } else {
        // Native rectangle -> logical surface -> window.
        const float sx0 = crop ? float(crop->x) : 0.0f;
        const float sy0 = crop ? float(crop->y) : 0.0f;
        const float sw = crop ? float(crop->w) : float(b->base_w);
        const float sh = crop ? float(crop->h) : float(b->base_h);
        const float kx = picture.w / sw, ky = picture.h / sh;
        const int nl = b->hd_state->native_left, nt = b->hd_state->native_top;
        // Window pixel edge of a surface coordinate, with the nearest-sampling
        // rule of the game texture's copy (a pixel belongs to the surface
        // pixel its centre falls in; ties go to the next one), so fills meet
        // the native pixels exactly at fractional scales (2.5x at 960x540).
        auto ex = [&](float s) { return std::floor(picture.x + (s - sx0) * kx + 0.5f); };
        auto ey = [&](float s) { return std::floor(picture.y + (s - sy0) * ky + 0.5f); };
        area.x = ex(nl + f.anchor_x);
        area.y = ey(nt + f.anchor_y);
        area.w = ex(nl + f.anchor_x + f.anchor_w) - area.x;
        area.h = ey(nt + f.anchor_y + f.anchor_h) - area.y;
        backing = f.backing_rgb;
        if (f.extend_edges && surface && b->base_w > 240 && nl >= 0 && nt >= 0 &&
            nl + 240 <= b->base_w && nt + 160 <= b->base_h) {
            // Each native row's edge pixels across the side margins (rows
            // with the same colours merged into one rectangle per side).
            const float pr = float(picture.x + picture.w);
            const float lx0 = std::max(float(picture.x), ex(0.0f));
            const float lx1 = std::min(pr, ex(float(nl)));
            const float rx0 = std::max(float(picture.x), ex(float(nl + 240)));
            const float rx1 = std::min(pr, ex(float(b->base_w)));
            auto px = [&](int x, int y) {
                const uint8_t* p = surface + (static_cast<std::size_t>(y) * b->base_w + x) * 3;
                return (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
            };
            int run = 0;
            for (int y = 1; y <= 160; ++y) {
                const bool same = y < 160 && px(nl, nt + y) == px(nl, nt + run) &&
                                  px(nl + 239, nt + y) == px(nl + 239, nt + run);
                if (same) continue;
                const float y0 = std::max(float(picture.y), ey(float(nt + run)));
                const float y1 = std::min(float(picture.y + picture.h), ey(float(nt + y)));
                if (y1 > y0 && lx1 > lx0) fill_rgb(b->renderer, SDL_FRect{lx0, y0, lx1 - lx0, y1 - y0},
                                        px(nl, nt + run), 1.0f);
                if (y1 > y0 && rx1 > rx0) fill_rgb(b->renderer, SDL_FRect{rx0, y0, rx1 - rx0, y1 - y0},
                                        px(nl + 239, nt + run), 1.0f);
                run = y;
            }
        }
    }
    if (area.w <= 0.0f || area.h <= 0.0f) return;
    const float s = std::min(area.w / src.w, area.h / src.h);
    const SDL_FRect dst{area.x + (area.w - src.w * s) * 0.5f,
                        area.y + (area.h - src.h * s) * 0.5f, src.w * s, src.h * s};
    fill_rgb(b->renderer, area, backing, 1.0f);
    SDL_RenderCopyF(b->renderer, tex, &src, &dst);
    // A white fade over a black backing is matched to the picture presented
    // beside the anchored area (its left neighbour pixel, a grey of the native
    // fade's own step): the frame state the fade was read from can be one
    // palette step ahead of the picture it is laid over, and the area showed
    // as a square a step darker than the screen around it.
    float fade = f.fade;
    if (im->anchored && surface && f.fade > 0.0f && f.fade_rgb == 0xFFFFFFu && backing == 0) {
        const int nl = b->hd_state->native_left, nt = b->hd_state->native_top;
        const int sx = nl + int(std::floor(f.anchor_x)) - 1, sy = nt + int(std::floor(f.anchor_y));
        if (sx >= 0 && sy >= 0 && sx < b->base_w && sy < b->base_h) {
            const uint8_t* p = surface + (static_cast<std::size_t>(sy) * b->base_w + sx) * 3;
            if (p[0] == p[1] && p[1] == p[2]) fade = float(p[0]) / 255.0f;
        }
    }
    fill_rgb(b->renderer, area, f.fade_rgb, fade);
    if (f.screen != b->hd_last_screen) {
        std::fprintf(stderr, "[gbarecomp:hd] showing %s at %.0f,%.0f %.0fx%.0f (picture %dx%d)\n",
                     im->id.c_str(), dst.x, dst.y, dst.w, dst.h, picture.w, picture.h);
        b->hd_last_screen = f.screen;
    }
}

// [hd] Capture/debug: the composed back buffer as a 24-bit BMP.
void save_window_capture(Backend* b) {
    if (b->capture_path.empty()) return;
    const std::string path = b->capture_path;
    b->capture_path.clear();
    int w = 0, h = 0;
    if (SDL_GetRendererOutputSize(b->renderer, &w, &h) != 0 || w <= 0 || h <= 0) return;
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 24, SDL_PIXELFORMAT_BGR24);
    if (!s) return;
    int lw = 0, lh = 0;
    SDL_RenderGetLogicalSize(b->renderer, &lw, &lh);
    if (lw || lh) {
        SDL_RenderSetLogicalSize(b->renderer, 0, 0);
        SDL_RenderSetViewport(b->renderer, nullptr);
    }
    if (SDL_RenderReadPixels(b->renderer, nullptr, SDL_PIXELFORMAT_BGR24, s->pixels, s->pitch) == 0)
        SDL_SaveBMP(s, path.c_str());
    else
        std::fprintf(stderr, "[gbarecomp:hd] capture failed: %s\n", SDL_GetError());
    if (lw || lh) SDL_RenderSetLogicalSize(b->renderer, lw, lh);
    SDL_FreeSurface(s);
}

// [controls] Largest integer scale <= `want` whose window (client ref*scale
// plus the frame) fits the usable area of the window's display. Windows
// clamps an oversized window to the screen instead (e.g. a 1920x1057 client
// for a 1920x1280 request on a 1080p panel), cropping a non-integer picture.
// [window] Window pixels reserved above the picture for the title bar.
int title_band(const Backend* b) {
#if defined(GBARECOMP_RUNTIME_UI)
    return b && titlebar_active(b) ? b->title_h : 0;
#else
    (void)b;
    return 0;
#endif
}

int fitting_window_scale(Backend* b, int ref_w, int ref_h, int want) {
#if defined(__ANDROID__)
    (void)b; (void)ref_w; (void)ref_h;
    return want;
#else
    if (!b || !b->window || want <= 1 || ref_w < 1 || ref_h < 1) return want;
    const int di = SDL_GetWindowDisplayIndex(b->window);
    SDL_Rect usable{};
    if (di < 0 || SDL_GetDisplayUsableBounds(di, &usable) != 0 || usable.w <= 0 ||
        usable.h <= 0)
        return want;
    int top = 0, left = 0, bottom = 0, right = 0;
    if (SDL_GetWindowBordersSize(b->window, &top, &left, &bottom, &right) != 0) {
        top = 31;  // typical Windows 10 caption + frame
        left = right = bottom = 8;
    }
    top += title_band(b);
    int s = want;
    while (s > 1 && (ref_w * s + left + right > usable.w ||
                     ref_h * s + top + bottom > usable.h))
        --s;
    if (s != want)
        std::fprintf(stderr,
                     "host_window: scale %dx (%dx%d) does not fit the display's "
                     "usable %dx%d; using %dx\n",
                     want, ref_w * want, ref_h * want, usable.w, usable.h, s);
    return s;
#endif
}

// [view] Client size for the player's window scale: reference x scale. A
// zoomed-out surface is larger than its reference (zooming out must not grow
// the window by itself), and reference x scale is then not a whole multiple
// of it: a 384x216 surface (16:9, zoom 0.74) in the 852x480 window of its
// 284x160 reference at 3x was drawn at 2.22x with a leftover row of the clear
// colour. Such a window becomes the whole multiple of the SURFACE whose height
// is closest to reference x scale (ties: the larger), e.g. 768x432 (2x).
void window_client_size(Backend* b, int* w, int* h) {
    const int s = fitting_window_scale(b, b->ref_w, b->ref_h, b->scale);
    *w = b->ref_w * s;
    *h = b->ref_h * s + title_band(b);
    if (b->resize_driven_view || !b->ref_explicit || b->base_w < 1 || b->base_h < 1 ||
        (b->base_w <= b->ref_w && b->base_h <= b->ref_h))
        return;
    const int target = b->ref_h * s;
    int k = std::max(1, target / b->base_h);
    if (std::abs((k + 1) * b->base_h - target) <= std::abs(k * b->base_h - target)) ++k;
    k = fitting_window_scale(b, b->base_w, b->base_h, k);
    *w = b->base_w * k;
    *h = b->base_h * k + title_band(b);
}

void set_window_client(Backend* b, int w, int h) {
#if defined(__ANDROID__)
    (void)b; (void)w; (void)h;
#else
    SDL_SetWindowSize(b->window, w, h);
    SDL_SetWindowPosition(b->window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    b->auto_w = w;
    b->auto_h = h;
#if defined(GBARECOMP_RUNTIME_UI)
    b->band_in_window = title_band(b);   // (window_client_size counted it)
#endif
#endif
}

// Centred zoom-in crop of the logical surface, or nullptr for the whole one.
const SDL_Rect* view_crop_rect(const Backend* b, SDL_Rect* out) {
    if (b->crop_w <= 0 || b->crop_h <= 0 ||
        (b->crop_w >= b->base_w && b->crop_h >= b->base_h))
        return nullptr;
    const int w = std::min(b->crop_w, b->base_w);
    const int h = std::min(b->crop_h, b->base_h);
    *out = SDL_Rect{(b->base_w - w) / 2, (b->base_h - h) / 2, w, h};
    return out;
}

}  // namespace

HostWindow::HostWindow() = default;

HostWindow::~HostWindow() {
    close();
}

bool HostWindow::is_available() { return true; }

namespace {
// Opens the sound output (at start, and again by service_audio_device when an
// output appears later). b->audio_dev stays 0 when there is none.
void open_audio_device(Backend* b) {
    if (const char* late = std::getenv("GBARECOMP_TEST_AUDIO_LATE_MS");   // test aid: no output before then
        late && SDL_GetTicks() < static_cast<Uint32>(std::atoi(late))) return;
    // Open the audio device at 65536 Hz mono 16-bit signed. The
    // running BIOS sets SOUNDBIAS resolution=1 which raises the
    // mixer's effective sample rate from 32768 to 65536; opening
    // the device at 32768 (the power-on default) caused SDL to play
    // back at half speed, hit the 250 ms queue cap, and flush —
    // audible as muffled / watery chime artifacts. SDL2 resamples
    // internally if the host hardware doesn't natively support
    // 65536, so this rate is portable. Failure is non-fatal —
    // silent video still works.
    SDL_AudioSpec want{};
    want.freq     = 65536;
    want.format   = AUDIO_S16SYS;
    want.channels = 1;
    // Callback quantum. Every sample in it is latency, so keep it small: 512
    // frames is ~10.7 ms at a 48 kHz device (was 1024, ~21 ms). Rhythm-timed
    // input (e.g. MOTHER 3 battle combos) is judged on the guest clock, so any
    // output delay makes the audible beat trail the judgment window.
    // Override: GBARECOMP_AUDIO_SAMPLES (128..4096; powers of two).
    want.samples  = static_cast<Uint16>(env_audio_double(
        "GBARECOMP_AUDIO_SAMPLES", 512.0, 128.0, 4096.0));
    const char* direct_audio_env = std::getenv("GBARECOMP_AUDIO_DIRECT");
    b->audio_direct =
        direct_audio_env && *direct_audio_env && *direct_audio_env != '0';
    want.callback = b->audio_direct ? nullptr : gba_audio_callback;
    want.userdata = b->audio_direct ? nullptr : b;
    SDL_AudioSpec got{};
    // In direct mode, disallow application-visible format changes so SDL
    // converts the exact 65536 Hz mono stream to the physical device itself.
    // Bridge mode instead opens at the native rate and performs that clock
    // conversion in RAB.
    const char* audio_device_env = std::getenv("GBARECOMP_AUDIO_DEVICE");
    const char* audio_device_name =
        audio_device_env && *audio_device_env ? audio_device_env : nullptr;
    b->audio_dev = SDL_OpenAudioDevice(audio_device_name, /*iscapture=*/0,
                                       &want, &got,
                                       b->audio_direct
                                           ? 0
                                           : SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (b->audio_dev != 0) {
        if (b->audio_direct) {
            b->audio_direct_rate = got.freq;
            std::fprintf(stderr,
                         "host_window: audio=direct-queue driver=%s "
                         "device=%s format=%dHz mono S16 quantum=%u\n",
                         SDL_GetCurrentAudioDriver()
                             ? SDL_GetCurrentAudioDriver() : "(unknown)",
                         audio_device_name ? audio_device_name : "(default)",
                         got.freq, static_cast<unsigned>(got.samples));
            if (const char* probe = std::getenv("GBARECOMP_AUDIO_PROBE");
                probe && *probe && *probe != '0') {
                const int devices = SDL_GetNumAudioDevices(0);
                for (int i = 0; i < devices; ++i) {
                    std::fprintf(stderr,
                                 "host_window: audio_device[%d]=%s\n", i,
                                 SDL_GetAudioDeviceName(i, 0));
                }
            }
            std::fflush(stderr);
            // SDL devices start paused. push_audio_samples starts playback
            // after roughly four video frames have been queued.
        } else {
            if (!b->audio_mtx) b->audio_mtx = SDL_CreateMutex();
            b->bridge = rab_bridge{};
            rab_config cfg;
            rab_config_defaults(&cfg);
            cfg.channels    = 1;
            cfg.source_rate = 65536.0;                 // engine's standardized GBA mixer rate
            cfg.host_rate   = static_cast<double>(got.freq);
            // Low-latency cushion. The producer pushes one ~16.7 ms block per
            // guest frame, so the fill saw-tooths about +/-8 ms around target;
            // 32 ms keeps ~13 ms of margin over a 512-frame pull plus frame
            // jitter. Was 60 ms target + 250 ms boot pre-roll, and the servo's
            // 0.5% max correction takes most of a minute to drain a pre-roll,
            // so early play ran with far more delay than the target implied.
            // Stall concealment (stretch_enable) still covers brief hitches.
            // Overrides: GBARECOMP_AUDIO_TARGET_MS (12..250),
            //            GBARECOMP_AUDIO_PREROLL_MS (0..500; 0 = prime at target).
            // Old behaviour: TARGET_MS=60 PREROLL_MS=250 SAMPLES=1024.
            cfg.target_ms   = env_audio_double("GBARECOMP_AUDIO_TARGET_MS",
                                               32.0, 12.0, 250.0);
            cfg.preroll_ms  = env_audio_double("GBARECOMP_AUDIO_PREROLL_MS",
                                               0.0, 0.0, 500.0);
            std::fprintf(stderr,
                         "host_window: audio=bridge host=%dHz quantum=%u "
                         "(%.1fms) target=%.0fms preroll=%.0fms\n",
                         got.freq, static_cast<unsigned>(got.samples),
                         got.freq > 0 ? got.samples * 1000.0 / got.freq : 0.0,
                         cfg.target_ms, cfg.preroll_ms);
            std::fflush(stderr);
            if (rab_init(&b->bridge, &cfg) == 0) b->bridge_ready = true;
            // Ceiling defaults to target + 40 ms. The fill saw-tooths by about
            // one guest frame (~17 ms) in normal play, so anything under
            // target + 30 would trip constantly; smaller values are raised.
            // GBARECOMP_AUDIO_MAX_MS=0 disables the ceiling (old behaviour).
            b->audio_max_ms = env_audio_double("GBARECOMP_AUDIO_MAX_MS",
                                               cfg.target_ms + 40.0, 0.0,
                                               1000.0);
            if (b->audio_max_ms > 0.0 &&
                b->audio_max_ms < cfg.target_ms + 30.0)
                b->audio_max_ms = cfg.target_ms + 30.0;
            std::fprintf(stderr, "host_window: audio latency ceiling=%.0fms%s\n",
                         b->audio_max_ms,
                         b->audio_max_ms > 0.0 ? "" : " (disabled)");
            std::fflush(stderr);
            SDL_PauseAudioDevice(b->audio_dev, b->audio_on ? 0 : 1);   // start the callback
        }
    }
}

void close_audio_device(Backend* b) {
    if (b->audio_dev) SDL_CloseAudioDevice(b->audio_dev);   // stops the callback first
    b->audio_dev = 0;
    if (b->bridge_ready) rab_free(&b->bridge);
    b->bridge_ready = false;
    b->audio_direct_started = false;
}

// (round 44) The game started with no sound output, or its output was taken
// away and no other one was there: play as soon as one is available (the
// user had to close and open the game again after plugging the headphones in).
// Looks at once when Windows reports a new output, else more and more rarely
// (an output that refuses to open may take a while to say so); nothing at all
// while one is open.
void service_audio_device(Backend* b) {
    if (b->audio_dev && SDL_GetAudioDeviceStatus(b->audio_dev) == SDL_AUDIO_STOPPED) {
        std::fprintf(stderr, "host_window: the sound output is gone\n");
        close_audio_device(b);
        b->audio_retry_ms = SDL_GetTicks();
        b->audio_retry_wait = 500;
    }
    if (b->audio_dev) return;
    const Uint32 now = SDL_GetTicks();
    if (now - b->audio_retry_ms < b->audio_retry_wait) return;
    b->audio_retry_ms = now;
    b->audio_retry_wait = std::clamp<Uint32>(b->audio_retry_wait * 2, 2000u, 30000u);
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) return;
    if (SDL_GetNumAudioDevices(0) == 0) return;
    open_audio_device(b);
    if (b->audio_dev) std::fprintf(stderr, "host_window: a sound output is available now\n");
}

}  // namespace

bool HostWindow::open(int scale, int base_w, int base_h, const char* title,
                      const char* screen, bool linear_filter, bool sharp_filter,
                      bool resize_driven_view,
                      bool freely_resizable_window) {
    if (open_) return true;
    if (scale < 1) scale = 1;
    if (base_w < 1) base_w = 240;
    if (base_h < 1) base_h = 160;

    if (SDL_WasInit(SDL_INIT_VIDEO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
            std::fprintf(stderr, "host_window: SDL_InitSubSystem(VIDEO) failed: %s\n",
                         SDL_GetError());
            return false;
        }
    }
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        // Non-fatal if audio fails — keep video working.
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            std::fprintf(stderr, "host_window: SDL_InitSubSystem(AUDIO) failed: %s\n",
                         SDL_GetError());
        }
    }
    const Uint32 controller_flags =
        SDL_INIT_GAMECONTROLLER | SDL_INIT_SENSOR;
    if ((SDL_WasInit(controller_flags) & controller_flags) !=
        controller_flags) {
        // HIDAPI is required for DualSense motion data on Windows. This hint
        // is the SDL default, but setting it before subsystem init makes the
        // intended driver explicit when a global SDL config changed it.
        SDL_SetHintWithPriority("SDL_JOYSTICK_HIDAPI_PS5", "1",
                                SDL_HINT_DEFAULT);
        // Bluetooth DualSense controllers start in basic-report mode.
        // Enhanced reports carry gyro/accelerometer data (and rumble), so
        // request them before initializing the controller subsystem.
        SDL_SetHintWithPriority("SDL_JOYSTICK_HIDAPI_PS5_RUMBLE", "1",
                                SDL_HINT_DEFAULT);
        if (SDL_InitSubSystem(controller_flags) != 0) {
            std::fprintf(stderr,
                         "host_window: SDL controller/sensor init failed: %s\n",
                         SDL_GetError());
        }
    }

    auto* b = new Backend{};
    b->base_w = base_w;
    b->base_h = base_h;
    b->expanded_view = base_w != 240 || base_h != 160;
    b->resize_driven_view = resize_driven_view;
    b->freely_resizable_window = freely_resizable_window;
    b->linear_filter = linear_filter && !sharp_filter;
    b->sharp_filter = sharp_filter;
    b->scale = scale;
    b->title = title ? title : "gbarecomp";
#if defined(__ANDROID__)
    b->touch_controls = true;
#else
    if (const char* touch_env = std::getenv("GBARECOMP_TOUCH_CONTROLS"))
        b->touch_controls = *touch_env && *touch_env != '0';
#endif
    // [controls] Built-in defaults until load_input_config() reads the files.
    b->bindings = input_bindings_defaults();
    // Linear vs nearest scaling is a texture-creation-time hint.
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, linear_filter ? "linear" : "nearest");
    const int win_w = base_w * scale;
    const int win_h = base_h * scale;
    // Test aid: GBARECOMP_WINDOW_HIDDEN=1 creates the window hidden (it still
    // renders, and GBARECOMP_CAPTURE_FRAMES still reads it back).
    const char* hidden_env = std::getenv("GBARECOMP_WINDOW_HIDDEN");
    const bool hidden_window = hidden_env && *hidden_env == '1';
    parse_ui_script(b);
    Uint32 window_flags = (hidden_window ? SDL_WINDOW_HIDDEN : SDL_WINDOW_SHOWN) |
        ((b->expanded_view || b->resize_driven_view ||
          b->freely_resizable_window)
             ? static_cast<Uint32>(SDL_WINDOW_RESIZABLE) : Uint32{0});
#if defined(__ANDROID__)
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    window_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_BORDERLESS;
#endif
    b->window = SDL_CreateWindow(title ? title : "gbarecomp",
                                 SDL_WINDOWPOS_CENTERED,
                                 SDL_WINDOWPOS_CENTERED,
                                 win_w, win_h,
                                 window_flags);
    if (!b->window) {
        std::fprintf(stderr, "host_window: SDL_CreateWindow failed: %s\n",
                     SDL_GetError());
        delete b;
        return false;
    }
#if defined(__ANDROID__)
    b->fullscreen = 1;
#else
    {
        // [controls] A configured scale too large for the display (e.g. 8x =
        // 1920x1280) would be clamped by the OS into a cropped window.
        const int fit = fitting_window_scale(b, base_w, base_h, scale);
        if (fit != scale) {
            b->scale = fit;
            SDL_SetWindowSize(b->window, base_w * fit, base_h * fit);
            SDL_SetWindowPosition(b->window, SDL_WINDOWPOS_CENTERED,
                                  SDL_WINDOWPOS_CENTERED);
        }
        b->auto_w = base_w * b->scale;
        b->auto_h = base_h * b->scale;
    }
#endif
    // FramePacer is the sole emulation clock at the GBA's native 59.7275 Hz.
    // Do not put a blocking monitor-VSync present in series with it by default:
    // on a 165 Hz display that consumed a measured 4 ms median / 11 ms p95 of
    // the frame budget, reducing a warm GBA workload to 47-49 FPS and forcing
    // the audio bridge to stretch continuously. DWM still composites ordinary
    // windowed presentation; users who prefer synchronized fullscreen output
    // can opt in with GBARECOMP_VSYNC=1. GBARECOMP_NO_VSYNC remains the final
    // override for existing launch scripts and A/B diagnostics.
#if defined(_WIN32)
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "direct3d11",
                            SDL_HINT_DEFAULT);
#endif
    const char* vsync_env = std::getenv("GBARECOMP_VSYNC");
    const char* no_vsync_env = std::getenv("GBARECOMP_NO_VSYNC");
    const bool vsync_requested =
        vsync_env && *vsync_env && *vsync_env != '0';
    const bool vsync_disabled =
        no_vsync_env && *no_vsync_env && *no_vsync_env != '0';
    const bool want_vsync =
        vsync_requested && !vsync_disabled;
    const Uint32 renderer_flags = SDL_RENDERER_ACCELERATED |
        (want_vsync ? static_cast<Uint32>(SDL_RENDERER_PRESENTVSYNC)
                    : Uint32{0});
    b->renderer = SDL_CreateRenderer(b->window, -1, renderer_flags);
    if (!b->renderer && want_vsync) {
        std::fprintf(stderr,
                     "host_window: synchronized renderer unavailable; "
                     "falling back to unsynchronized presentation: %s\n",
                     SDL_GetError());
        b->renderer = SDL_CreateRenderer(
            b->window, -1, SDL_RENDERER_ACCELERATED);
    }
    if (!b->renderer) {
        // Fall back to software renderer if accelerated path is
        // unavailable (headless Windows, RDP, etc.).
        b->renderer = SDL_CreateRenderer(b->window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!b->renderer) {
        std::fprintf(stderr, "host_window: SDL_CreateRenderer failed: %s\n",
                     SDL_GetError());
        SDL_DestroyWindow(b->window);
        delete b;
        return false;
    }
    {
        SDL_RendererInfo info{};
        if (SDL_GetRendererInfo(b->renderer, &info) == 0) {
            b->vsync = (info.flags & SDL_RENDERER_PRESENTVSYNC) != 0;
            std::fprintf(stderr,
                         "host_window: renderer=%s flags=0x%08x vsync=%s%s "
                         "scaler=%s\n",
                         info.name ? info.name : "unknown",
                         static_cast<unsigned>(info.flags),
                         (info.flags & SDL_RENDERER_PRESENTVSYNC) ? "yes" : "no",
                         b->resize_driven_view ? " (adaptive)" : "",
                         b->sharp_filter ? "sharp"
                         : b->linear_filter ? "linear" : "nearest");
            std::fflush(stderr);
        }
        log_display_mode(b->window, "open");
#if defined(GBARECOMP_RUNTIME_UI)
        // Overlay UI scale: display DPI where the OS reports it, otherwise a
        // resolution heuristic so a 4K panel does not get 13 px text.
        {
            const int di = SDL_GetWindowDisplayIndex(b->window);
            float ddpi = 0.0f;
            float scale = 1.0f;
            if (di >= 0 && SDL_GetDisplayDPI(di, &ddpi, nullptr, nullptr) == 0 &&
                ddpi > 0.0f)
                scale = ddpi / 96.0f;
            SDL_DisplayMode dm{};
            if (di >= 0 && SDL_GetCurrentDisplayMode(di, &dm) == 0 && dm.h > 0)
                scale = std::max(scale, dm.h / 1200.0f);
            b->ui_scale = std::clamp(scale, 1.0f, 3.0f);
        }
#endif
    }
    b->cadence.init();
#if defined(__ANDROID__)
    // Mobile presentation owns the whole drawable: a centered integer-scaled
    // game viewport plus dedicated side rails for touch controls.
    SDL_RenderSetLogicalSize(b->renderer, 0, 0);
    SDL_SetRenderDrawColor(b->renderer, 7, 11, 20, 255);
#else
    if (b->expanded_view || b->resize_driven_view) {
        // The destination viewport is computed explicitly in present() so
        // resizing maximally fills the drawable at the selected widescreen
        // aspect. Exact multiples retain integer scale; filtering follows the
        // linear_filter choice set above (historical default: nearest).
        SDL_SetRenderDrawColor(b->renderer, 0, 0, 0, 255);
    } else {
        // Non-opting games retain the historical fixed 240x160 SDL logical
        // renderer, including its window flags and copy path.
        SDL_RenderSetLogicalSize(b->renderer, base_w, base_h);
    }
#endif

    b->texture = SDL_CreateTexture(b->renderer,
                                   SDL_PIXELFORMAT_RGB888,
                                   SDL_TEXTUREACCESS_STREAMING,
                                   base_w, base_h);
    if (!b->texture) {
        std::fprintf(stderr, "host_window: SDL_CreateTexture failed: %s\n",
                     SDL_GetError());
        SDL_DestroyRenderer(b->renderer);
        SDL_DestroyWindow(b->window);
        delete b;
        return false;
    }
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(
        b->texture,
        b->linear_filter ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif

#if defined(GBARECOMP_RUNTIME_UI)
    if (!runtime_imgui_init(b)) {
        SDL_DestroyTexture(b->texture);
        SDL_DestroyRenderer(b->renderer);
        SDL_DestroyWindow(b->window);
        delete b;
        return false;
    }
#endif

    attach_test_virtual_pad(b);
    open_first_game_controller(b);
    open_all_extra_pads(b);
    open_device_gyro(b);

    open_audio_device(b);

    {
        const runtime::ColorSettings color = resolve_color_settings(screen);
        b->screen_kind = static_cast<int>(color.screen);
        b->color_lut = std::make_unique<runtime::ColorLut>(color);
    }
    if (!b->color_lut->is_passthrough())
        b->graded_fb.resize(static_cast<std::size_t>(base_w) * base_h * 3);
    b->ref_w = base_w;
    b->ref_h = base_h;

    impl_ = b;
    open_ = true;
    return true;
}

// Game-thread codegen time (overlay_loader.cpp) — forward-declared to avoid a
// heavy include. ~0 during async play; >0 means the game thread is compiling.
// (We are already inside namespace gbarecomp, so declare it unqualified.)
uint64_t overlay_game_thread_compile_ns();

void HostWindow::push_audio_samples(const int16_t* samples, std::size_t count) {
    if (!open_ || !impl_ || !samples || count == 0) return;
    auto* b = static_cast<Backend*>(impl_);
    if (b->audio_dev == 0) return;

    // Volume (launcher setting + VolumeUp/Down hotkeys): scale into scratch
    // before the bridge. 100 = passthrough, byte-identical to before.
    // Mute (menu bar) is gain 0 without forgetting the level.
    if (b->volume != 100 || b->muted) {
        b->volume_buf.resize(count);
        const int v = b->muted ? 0 : b->volume;
        for (std::size_t i = 0; i < count; ++i)
            b->volume_buf[i] = static_cast<int16_t>(
                (static_cast<int32_t>(samples[i]) * v) / 100);
        samples = b->volume_buf.data();
    }

    if (b->audio_direct) {
        const Uint32 queued_before = SDL_GetQueuedAudioSize(b->audio_dev);
        if (b->audio_direct_started && queued_before == 0) {
            ++b->audio_direct_underruns;
            // A reset, loading hitch, or other long producer stall exhausted
            // the queue. Pause and build a fresh cushion instead of repeatedly
            // restarting the device on one tiny block (audible as crackle).
            b->audio_direct_started = false;
            SDL_PauseAudioDevice(b->audio_dev, 1);
        }
        b->audio_direct_min_bytes =
            std::min(b->audio_direct_min_bytes, queued_before);

        const Uint32 bytes = static_cast<Uint32>(count * sizeof(int16_t));
        if (SDL_QueueAudio(b->audio_dev, samples, bytes) != 0) {
            static bool s_reported_queue_failure = false;
            if (!s_reported_queue_failure) {
                std::fprintf(stderr,
                             "host_window: SDL_QueueAudio failed: %s\n",
                             SDL_GetError());
                std::fflush(stderr);
                s_reported_queue_failure = true;
            }
            return;
        }
        const Uint32 queued_after = SDL_GetQueuedAudioSize(b->audio_dev);
        b->audio_direct_max_bytes =
            std::max(b->audio_direct_max_bytes, queued_after);
        ++b->audio_direct_pushes;
        b->audio_direct_samples += count;

        constexpr Uint32 kDirectPrerollBytes = 16384;  // 125 ms at 65536 Hz S16
        if (!b->audio_direct_started &&
            queued_after >= kDirectPrerollBytes) {
            b->audio_direct_started = true;
            SDL_PauseAudioDevice(b->audio_dev, 0);
        }

        static int s_direct_probe = -1;
        if (s_direct_probe < 0) {
            const char* e = std::getenv("GBARECOMP_AUDIO_PROBE");
            s_direct_probe = (e && *e && *e != '0') ? 1 : 0;
        }
        if (s_direct_probe) {
            for (std::size_t i = 0; i < count; ++i) {
                const int sample = samples[i];
                if (sample != 0) ++b->audio_direct_probe_nonzero;
                b->audio_direct_probe_peak =
                    std::max(b->audio_direct_probe_peak, std::abs(sample));
                b->audio_direct_probe_square_sum +=
                    static_cast<long double>(sample) * sample;
            }
            b->audio_direct_probe_samples += count;
        }
        if (s_direct_probe && (b->audio_direct_pushes % 120ULL) == 0ULL) {
            const double bytes_per_ms =
                static_cast<double>(b->audio_direct_rate) *
                sizeof(int16_t) / 1000.0;
            const double audio_secs =
                static_cast<double>(b->audio_direct_samples) / 65536.0;
            const double rms = b->audio_direct_probe_samples
                ? std::sqrt(static_cast<double>(
                      b->audio_direct_probe_square_sum /
                      b->audio_direct_probe_samples))
                : 0.0;
            std::fprintf(
                stderr,
                "[gba-audio-probe] direct pushes=%llu audio=%.1fs "
                "queue=%.1fms min=%.1fms max=%.1fms underrun=%llu "
                "block_nonzero=%zu/%zu rms=%.1f peak=%d\n",
                static_cast<unsigned long long>(b->audio_direct_pushes),
                audio_secs, queued_after / bytes_per_ms,
                b->audio_direct_min_bytes / bytes_per_ms,
                b->audio_direct_max_bytes / bytes_per_ms,
                static_cast<unsigned long long>(b->audio_direct_underruns),
                static_cast<std::size_t>(b->audio_direct_probe_nonzero),
                static_cast<std::size_t>(b->audio_direct_probe_samples),
                rms, b->audio_direct_probe_peak);
            std::fflush(stderr);
            b->audio_direct_probe_samples = 0;
            b->audio_direct_probe_nonzero = 0;
            b->audio_direct_probe_square_sum = 0.0;
            b->audio_direct_probe_peak = 0;
            b->audio_direct_min_bytes = queued_after;
            b->audio_direct_max_bytes = queued_after;
        }
        return;
    }
    if (!b->bridge_ready) return;

    // Producer: append mono frames into the bridge ring. The SDL callback
    // (gba_audio_callback) drains it at the device rate with band-limited
    // resampling + a P-only fill servo — no queue underrun, no hard flush.
    SDL_LockMutex(b->audio_mtx);
    rab_push(&b->bridge, samples, static_cast<int>(count)); // mono: count == frames
    if (b->audio_max_ms > 0.0 && b->bridge.primed) {
        const double fill_ms = rab_fill_ms(&b->bridge);
        if (fill_ms > b->audio_max_ms) {
            // Drop the stale backlog in one step (a single audible skip beats
            // seconds of the music trailing the game) and reset the servo so
            // it does not keep correcting for a backlog that is gone.
            const double drop_ms = fill_ms - b->bridge.cfg.target_ms;
            b->bridge.out_pos += drop_ms * b->bridge.cfg.source_rate / 1000.0;
            b->bridge.err_lp   = 0.0;
            b->bridge.corr     = 0.0;
            b->bridge.cur_step = b->bridge.cfg.source_rate / b->bridge.cfg.host_rate;
            ++b->audio_latency_snaps;
        }
    }
    SDL_UnlockMutex(b->audio_mtx);

    // ── NES-mode crackle probe (measure step) ──────────────────────────
    // GBARECOMP_AUDIO_PROBE=1 reports the BRIDGE's underrun/overflow counters
    // (the post-fix equivalent of SDL queue underruns) so a before/after is
    // directly comparable. Expect ~0 underruns once primed.
    static int s_probe = -1;
    if (s_probe < 0) { const char* e = std::getenv("GBARECOMP_AUDIO_PROBE"); s_probe = (e && *e && *e != '0') ? 1 : 0; }
    if (s_probe) {
        static unsigned long long s_pushes = 0, s_samples = 0;
        s_pushes++; s_samples += count;
        if ((s_pushes % 120ULL) == 0ULL) {
            rab_stats st; rab_get_stats(&b->bridge, &st);
            double secs = static_cast<double>(s_samples) / 65536.0;
            double stretch_ms = st.stretch_frames * 1000.0
                              / static_cast<double>(b->bridge.cfg.host_rate);
            // Game-thread codegen time: cumulative + this-window delta. The delta
            // is the smoking gun — async play holds it at 0; sync play grows it.
            static unsigned long long s_prev_cc_ns = 0;
            unsigned long long cc_ns = overlay_game_thread_compile_ns();
            double gt_ms      = cc_ns / 1e6;
            double gt_dms     = (cc_ns - s_prev_cc_ns) / 1e6;
            s_prev_cc_ns = cc_ns;
            std::fprintf(stderr,
                "[gba-audio-probe] pushes=%llu audio=%.1fs bridge_underrun=%llu(%.2f/s) "
                "stretch=%.0fms(ev=%llu) overflow_drops=%llu fill_ms=%.1f corr=%+.3f%% "
                "latency_snaps=%llu gt_compile=%.1fms(+%.1fms)\n",
                s_pushes, secs, (unsigned long long)st.underrun_events,
                secs > 0 ? st.underrun_events / secs : 0.0,
                stretch_ms, (unsigned long long)st.stretch_events,
                (unsigned long long)st.overflow_drops, rab_fill_ms(&b->bridge),
                st.last_correction * 100.0, b->audio_latency_snaps, gt_ms, gt_dms);
            std::fflush(stderr);
        }
    }
}

void HostWindow::close() {
    if (!impl_) { open_ = false; return; }
    auto* b = static_cast<Backend*>(impl_);
    b->cadence.dump();  // MC-WS-002: flush the cadence ring (verbose only)
    close_audio_device(b);
    if (b->audio_mtx) SDL_DestroyMutex(b->audio_mtx);
    close_game_controller(b);
    close_extra_pads(b);
#if SDL_VERSION_ATLEAST(2, 24, 0)
    if (b->test_pad) {
        const SDL_JoystickID id = SDL_JoystickInstanceID(b->test_pad);
        SDL_JoystickClose(b->test_pad);
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
            if (SDL_JoystickGetDeviceInstanceID(i) == id) SDL_JoystickDetachVirtual(i);
        b->test_pad = nullptr;
    }
#endif
    if (b->device_gyro) SDL_SensorClose(b->device_gyro);
#if defined(GBARECOMP_RUNTIME_UI)
    runtime_imgui_shutdown(b);
#endif
    destroy_sharp_texture(b);
    destroy_hd_textures(b);
    if (b->texture)   SDL_DestroyTexture(b->texture);
    if (b->renderer)  SDL_DestroyRenderer(b->renderer);
    if (b->window)    SDL_DestroyWindow(b->window);
    delete b;
    impl_ = nullptr;
    open_ = false;
}

void HostWindow::set_hd_screens(HdScreenSet* set, const HdScreenPresent* state,
                                const bool* enabled) {
    if (!impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    destroy_hd_textures(b);
    b->hd_tex.clear();
    b->hd_set = set;
    b->hd_state = state;
    b->hd_enabled = enabled;
    b->hd_last_screen = -1;
}

bool HostWindow::request_window_capture(const char* bmp_path) {
    if (!impl_ || !bmp_path || !*bmp_path) return false;
    static_cast<Backend*>(impl_)->capture_path = bmp_path;
    return true;
}

bool HostWindow::set_surface_size(int base_w, int base_h) {
    if (!open_ || !impl_ || base_w < 1 || base_h < 1) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (base_w == b->base_w && base_h == b->base_h) return true;

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY,
                b->linear_filter ? "linear" : "nearest");
    SDL_Texture* replacement = SDL_CreateTexture(
        b->renderer, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_STREAMING,
        base_w, base_h);
    if (!replacement) {
        std::fprintf(stderr,
                     "host_window: dynamic SDL_CreateTexture failed: %s\n",
                     SDL_GetError());
        return false;
    }
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(
        replacement,
        b->linear_filter ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif
    SDL_DestroyTexture(b->texture);
    destroy_sharp_texture(b);
    b->texture = replacement;
    b->base_w = base_w;
    b->base_h = base_h;
    b->expanded_view = base_w != 240 || base_h != 160;
    if (!b->ref_explicit) {
        b->ref_w = base_w;
        b->ref_h = base_h;
    }
    if (b->color_lut && !b->color_lut->is_passthrough())
        b->graded_fb.resize(static_cast<std::size_t>(base_w) * base_h * 3u);
    apply_presentation_mode(b);
    // A freshly native window keeps its historical fixed flags; anything
    // wider must be resizable so the player can match the new aspect.
    SDL_SetWindowResizable(
        b->window,
        b->resize_driven_view || b->expanded_view || b->freely_resizable_window
            ? SDL_TRUE : SDL_FALSE);
#if !defined(__ANDROID__)
    // [view] A new zoomed surface in a window the player did not resize:
    // keep the picture a whole multiple of the surface (window_client_size).
    if (b->ref_explicit && !b->resize_driven_view && !b->fullscreen &&
        !(SDL_GetWindowFlags(b->window) & SDL_WINDOW_MAXIMIZED)) {
        int cw = 0, ch = 0;
        SDL_GetWindowSize(b->window, &cw, &ch);
        int w = 0, h = 0;
        window_client_size(b, &w, &h);
        if (cw == b->auto_w && ch == b->auto_h && (w != cw || h != ch))
            set_window_client(b, w, h);
    }
#endif
    return true;
}

bool HostWindow::drawable_size(int* width, int* height) const {
    if (!open_ || !impl_ || !width || !height) return false;
    const auto* b = static_cast<const Backend*>(impl_);
    // Capture/debug override: GBARECOMP_FORCE_DRAWABLE="WxH" makes the
    // resize-driven view resolve as if the client window were WxH, so the
    // adaptive wide path can be exercised faithfully under the SDL dummy
    // video driver (headless, session-independent) for the MC-WS-002
    // frame-capture investigation. No effect unless set.
    static int s_fd_w = -1, s_fd_h = -1;
    if (s_fd_w == -1) {
        s_fd_w = 0;
        if (const char* e = std::getenv("GBARECOMP_FORCE_DRAWABLE")) {
            int w = 0, h = 0;
            if (std::sscanf(e, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                s_fd_w = w; s_fd_h = h;
            }
        }
    }
    if (s_fd_w > 0) { *width = s_fd_w; *height = s_fd_h; return true; }
    // The feature follows window aspect, not texture/renderer target size.
    // Some SDL backends keep RendererOutputSize pinned to the streaming
    // target while the client window is resized, so use the authoritative
    // live client extent first. HiDPI scaling is uniform and does not alter
    // the aspect ratio used by the policy.
    SDL_GetWindowSize(b->window, width, height);
    *height -= title_band(b);   // [window] the title bar's band is not picture
    if (*width > 0 && *height > 0) return true;
    return SDL_GetRendererOutputSize(b->renderer, width, height) == 0 &&
           *width > 0 && *height > 0;
}

// The frame (R, G, B bytes) into the XRGB8888 texture. Every renderer has that
// format; for an RGB24 texture SDL converted each frame itself, slower.
static void upload_frame(Backend* b, const uint8_t* rgb888) {
    void* pixels = nullptr;
    int pitch = 0;
    if (SDL_LockTexture(b->texture, nullptr, &pixels, &pitch) != 0) return;
    const int w = b->base_w, h = b->base_h;
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = rgb888 + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 3u;
        auto* d = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(pixels) + static_cast<std::ptrdiff_t>(y) * pitch);
        for (int x = 0; x + 1 < w; ++x, s += 3) {   // (reads one byte of the next pixel)
            uint32_t v;
            std::memcpy(&v, s, 4);
            d[x] = 0xFF000000u | (SDL_SwapBE32(v) >> 8);
        }
        d[w - 1] = 0xFF000000u | (static_cast<uint32_t>(s[0]) << 16) | (static_cast<uint32_t>(s[1]) << 8) | s[2];
    }
    SDL_UnlockTexture(b->texture);
}

void HostWindow::present(const uint8_t* rgb888) {
    if (!open_ || !impl_ || !rgb888) return;
    auto* b = static_cast<Backend*>(impl_);
    if (!b->ui_script.empty()) {   // test aid (GBARECOMP_UI_SCRIPT)
        ++b->ui_present_n;
        while (b->ui_script_i < b->ui_script.size() && b->ui_script[b->ui_script_i].frame <= b->ui_present_n) {
            const Backend::UiStep& st = b->ui_script[b->ui_script_i++];
            if (st.kind == 0) b->bar_pinned = true;
            else if (st.kind == 4) { b->bar_pinned = false; b->bar_close_popups = true; }
            else if (st.kind == 5) {   // shot: this present's window, menus included
                const char* d = std::getenv("GBARECOMP_CAPTURE_DIR");
                char name[64];
                std::snprintf(name, sizeof(name), "/ui_%06llu.bmp", static_cast<unsigned long long>(b->ui_present_n));
                b->capture_path = std::string(d && *d ? d : ".") + name;
            }
            else b->ui_pending.push_back(st);
        }
    }
    // Present-time color grading (opt-in). Raw is passthrough: the raw
    // PPU frame is uploaded untouched, so verify/frame-hash are unaffected.
    if (b->color_lut && !b->color_lut->is_passthrough() &&
        b->graded_fb.size() == static_cast<std::size_t>(b->base_w) * b->base_h * 3u) {
        b->color_lut->map_rgb888(rgb888, b->graded_fb.data(), b->base_w, b->base_h);
        rgb888 = b->graded_fb.data();
    }
    upload_frame(b, rgb888);
    SDL_SetRenderDrawColor(b->renderer, 7, 11, 20, 255);
    SDL_RenderClear(b->renderer);
#if defined(__ANDROID__)
    int drawable_w = 0;
    int drawable_h = 0;
    if (SDL_GetRendererOutputSize(
            b->renderer, &drawable_w, &drawable_h) != 0 ||
        drawable_w <= 0 || drawable_h <= 0) {
        SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
    }
    // Reserve roughly one fifth of the display on each side. Prefer an exact
    // integer multiple so pixel art stays crisp and symmetric.
    const int width_limited_scale =
        static_cast<int>((drawable_w * 0.62f) / b->base_w);
    const int height_limited_scale =
        static_cast<int>((drawable_h * 0.90f) / b->base_h);
    const int integer_scale =
        std::max(1, std::min(width_limited_scale, height_limited_scale));
    int game_w = b->base_w * integer_scale;
    int game_h = b->base_h * integer_scale;
    if (game_w > drawable_w || game_h > drawable_h) {
        const float scale = std::min(
            static_cast<float>(drawable_w) / b->base_w,
            static_cast<float>(drawable_h) / b->base_h);
        game_w = std::max(1, static_cast<int>(b->base_w * scale));
        game_h = std::max(1, static_cast<int>(b->base_h * scale));
    }
    const SDL_Rect destination{
        (drawable_w - game_w) / 2,
        (drawable_h - game_h) / 2,
        game_w,
        game_h};
    SDL_RenderCopy(b->renderer, b->texture, nullptr, &destination);
#else
    SDL_Rect crop_storage{};
    const SDL_Rect* crop = view_crop_rect(b, &crop_storage);
    // [window] With the title bar's band the native surface is laid out
    // explicitly too (SDL's logical size would letterbox it into the whole
    // window, under the bar).
    const bool logical_path = !b->expanded_view && !b->resize_driven_view && title_band(b) == 0;
    if (!b->expanded_view && !b->resize_driven_view) {
        int lw = 0, lh = 0;
        SDL_RenderGetLogicalSize(b->renderer, &lw, &lh);
        if (logical_path && (lw != b->base_w || lh != b->base_h)) {
            SDL_RenderSetLogicalSize(b->renderer, b->base_w, b->base_h);
        } else if (!logical_path && (lw || lh)) {
            SDL_RenderSetLogicalSize(b->renderer, 0, 0);
            SDL_RenderSetViewport(b->renderer, nullptr);
        }
    }
    if (logical_path) {
        // Historical fixed path (SDL logical size = surface). A zoom-in crop
        // only narrows the source rectangle; the destination is unchanged.
        SDL_RenderCopy(b->renderer, b->texture, crop, nullptr);
        if (b->hd_state && b->hd_state->active) {
            // [hd] Window pixels of the logical viewport, then draw with the
            // logical size off (the overlay is at window resolution).
            SDL_Rect vp{};
            float sx = 1.0f, sy = 1.0f;
            int lw = 0, lh = 0;
            SDL_RenderGetViewport(b->renderer, &vp);
            SDL_RenderGetScale(b->renderer, &sx, &sy);
            SDL_RenderGetLogicalSize(b->renderer, &lw, &lh);
            const SDL_Rect picture{int(std::lround(vp.x * sx)), int(std::lround(vp.y * sy)),
                                   int(std::lround(vp.w * sx)), int(std::lround(vp.h * sy))};
            SDL_RenderSetLogicalSize(b->renderer, 0, 0);
            SDL_RenderSetViewport(b->renderer, nullptr);
            render_hd_screen(b, picture, crop, rgb888);
            SDL_RenderSetLogicalSize(b->renderer, lw, lh);
        }
    } else {
        int drawable_w = 0;
        int drawable_h = 0;
        // Preserve the established renderer-output path for fixed-width
        // extended views (including MMZ). Resize-driven view uses the same
        // live client dimensions that selected its logical width, so the
        // texture and destination cannot disagree on backends whose renderer
        // output stays pinned to the original streaming target.
        if (b->resize_driven_view) {
            SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
        } else if (SDL_GetRendererOutputSize(
                       b->renderer, &drawable_w, &drawable_h) != 0) {
            SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
        }
        // [window] The title bar's band above the picture.
        const int band = std::min(title_band(b), std::max(0, drawable_h - 1));
        drawable_h -= band;
        // A zoom-in crop is laid out as if it were the logical surface: the
        // layout keeps the crop's exact aspect and the copy samples only it.
        const int logical_w = crop ? crop->w : b->base_w;
        const int logical_h = crop ? crop->h : b->base_h;
        // The exact-reduced-ratio layout only suits the native 240x160 surface
        // (3:2 reduces to whole units). Expanded or zoomed surfaces such as
        // 284x160 (71:40) or 569x320 (coprime) would shrink to one or a few
        // ratio units and leave large black borders, so they are fitted to
        // physical pixels like the resize-driven view.
        const bool fit_layout = b->resize_driven_view ||
                                logical_w != 240 || logical_h != 160;
        PresentationLayout layout = fit_layout
            ? compute_adaptive_presentation_layout(drawable_w, drawable_h, logical_w, logical_h)
            : compute_presentation_layout(drawable_w, drawable_h, logical_w, logical_h);
        // [video] "Escala inteira": the largest whole multiple that fits.
        if (b->integer_scaling && logical_w > 0 && logical_h > 0) {
            const int s = std::min(drawable_w / logical_w, drawable_h / logical_h);
            if (s >= 1) {
                layout.width = logical_w * s;
                layout.height = logical_h * s;
                layout.x = (drawable_w - layout.width) / 2;
                layout.y = (drawable_h - layout.height) / 2;
                layout.integer_scale = s;
            }
        }
        layout.y += band;
        if (layout.width > 0 && layout.height > 0) {
            const SDL_Rect destination = {
                layout.x, layout.y, layout.width, layout.height};
            bool sharp_presented = false;
            // The sharp prescale target is sized from the whole surface, so a
            // cropped present uses the plain copy below.
            const int sharp_factor = (b->sharp_filter && !crop)
                ? compute_sharp_prescale_factor(
                      layout, b->base_w, b->base_h)
                : 0;
            if (sharp_factor > 0 &&
                ensure_sharp_texture(b, sharp_factor) &&
                SDL_SetRenderTarget(b->renderer, b->sharp_texture) == 0) {
                const bool prescaled =
                    SDL_RenderCopy(
                        b->renderer, b->texture, nullptr, nullptr) == 0;
                const bool restored =
                    SDL_SetRenderTarget(b->renderer, nullptr) == 0;
                if (prescaled && restored) {
                    sharp_presented =
                        SDL_RenderCopy(
                            b->renderer, b->sharp_texture, nullptr,
                            &destination) == 0;
                }
            }
            if (!sharp_presented) {
                // Exact integer scales and unsupported render-target backends
                // retain the crisp nearest path.
                SDL_SetRenderTarget(b->renderer, nullptr);
                SDL_RenderCopy(
                    b->renderer, b->texture, crop, &destination);
            }
            render_screen_effect(b, destination, logical_w, logical_h);
            render_hd_screen(b, destination, crop, rgb888);
        }
    }
#endif
    render_touch_controls(b);
#if defined(GBARECOMP_RUNTIME_UI)
    runtime_imgui_render(b);
#endif
    save_window_capture(b);
    // MC-WS-002: time the present itself (vsync blocks here — or doesn't)
    // and stamp the DWM refresh counter into the cadence ring.
    if (b->cadence.active()) {
        const uint64_t cad_qpc0 = SDL_GetPerformanceCounter();
        SDL_RenderPresent(b->renderer);
        b->cadence.record(cad_qpc0, SDL_GetPerformanceCounter(), b->fullscreen);
        b->present_wait_qpc += SDL_GetPerformanceCounter() - cad_qpc0;
    } else {
        const uint64_t from = SDL_GetPerformanceCounter();
        SDL_RenderPresent(b->renderer);
        b->present_wait_qpc += SDL_GetPerformanceCounter() - from;
    }

    {
        // Overlay readout measurement (cheap; independent of the title bar).
        ++b->fpsm_count;
        const Uint32 now = SDL_GetTicks();
        if (b->fpsm_start == 0) b->fpsm_start = now;
        const Uint32 span = now - b->fpsm_start;
        if (span >= 500) {
            b->fpsm_value = static_cast<float>(b->fpsm_count * 1000.0 / span);
            b->fpsm_start = now;
            b->fpsm_count = 0;
        }
    }
    // FPS readout (DisplayPerf hotkey): presents/sec, refreshed twice a
    // second in the title bar; the base title is restored when toggled off.
    if (b->fps_readout) {
        ++b->fps_presents;
        const Uint32 now = SDL_GetTicks();
        if (b->fps_window_start == 0) b->fps_window_start = now;
        const Uint32 span = now - b->fps_window_start;
        if (span >= 500) {
            char buf[192];
            std::snprintf(buf, sizeof(buf), "%s — %.1f fps", b->title.c_str(),
                          b->fps_presents * 1000.0 / span);
            SDL_SetWindowTitle(b->window, buf);
            b->fps_window_start = now;
            b->fps_presents = 0;
        }
    }
}

void HostWindow::load_input_config(const char* dir) {
    if (!open_ || !impl_ || !dir) return;
    auto* b = static_cast<Backend*>(impl_);
    const std::string base = std::string(dir) + "/";

    // [controls] keybinds.ini: [player1] (recomp-ui generic format, scancode
    // names) + [player1_alt]/[hotkeys]/[controller]; legacy [KeyMap] seeds
    // the hotkeys it covers.
    b->keybinds_path = base + "keybinds.ini";
    input_bindings_load(b->bindings, b->keybinds_path, base + "config.ini");

    // config.ini [KeyMap] (keycode names with Ctrl+/Alt+/Shift+ prefixes):
    // the rows the binding set does not own (window size, volume, solar).
    ini_scan_section((base + "config.ini").c_str(), "KeyMap",
                     [b](const char* key, const char* val) {
        for (int h = 0; h < HK_COUNT; ++h) {
            if (SDL_strcasecmp(key, kHotkeyNames[h]) != 0) continue;
            if (!hotkey_owned_by_bindings(h)) b->hotkeys[h] = parse_hotkey(val);
            return;
        }
    });
}

const InputBindingSet& HostWindow::input_bindings() const {
    static const InputBindingSet kEmpty;
    if (!open_ || !impl_) return kEmpty;
    return static_cast<const Backend*>(impl_)->bindings;
}

void HostWindow::set_input_bindings(const InputBindingSet& set) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->bindings = set;
    input_bindings_apply_fixed(b->bindings);   // fixed GBA buttons stay on their defaults
    b->bindings.analog_deadzone = std::clamp(b->bindings.analog_deadzone, 0.05f, 0.9f);
    b->analog_sector = -1;
}

bool HostWindow::save_input_bindings() {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (b->keybinds_path.empty()) b->keybinds_path = "keybinds.ini";
    const bool ok = input_bindings_save(b->bindings, b->keybinds_path);
    std::fprintf(stderr, "[controls] saved %s (%s)\n", b->keybinds_path.c_str(),
                 ok ? "ok" : "FAILED");
    return ok;
}

void HostWindow::set_button_code(const std::uint8_t* keyinput_bits, std::size_t count) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->code.clear();
    if (keyinput_bits) b->code.assign(keyinput_bits, keyinput_bits + count);
    b->code_seen.clear();
}

bool HostWindow::controller_connected() const {
    if (!open_ || !impl_) return false;
    const auto* b = static_cast<const Backend*>(impl_);
    return b->controller && SDL_GameControllerGetAttached(b->controller);
}

std::string HostWindow::controller_name() const {
    if (!controller_connected()) return {};
    const char* n = SDL_GameControllerName(static_cast<const Backend*>(impl_)->controller);
    return n ? n : tr("Controle");
}

int HostWindow::controller_style() const {
    if (!controller_connected()) return kPadStyleGeneric;
    const auto* b = static_cast<const Backend*>(impl_);
    if (b->test_pad && b->test_pad_style >= 0) return b->test_pad_style;
    return pad_style_of(b->controller);
}

std::vector<HostWindow::ControllerEntry> HostWindow::controllers() const {
    std::vector<ControllerEntry> out;
    if (!open_ || !impl_) return out;
    const auto* b = static_cast<const Backend*>(impl_);
    auto add = [&](SDL_GameController* p, bool active) {
        if (!p) return;
        ControllerEntry e;
        e.id = pad_instance(p);
        e.name = SDL_GameControllerName(p) ? SDL_GameControllerName(p) : tr("Controle");
        e.active = active;
        out.push_back(e);
    };
    add(b->controller, true);
    for (SDL_GameController* p : b->extra_pads) add(p, false);
    return out;
}

bool HostWindow::select_controller(int id) {
    if (!open_ || !impl_) return false;
    return make_pad_active(static_cast<Backend*>(impl_), static_cast<SDL_JoystickID>(id));
}

void HostWindow::set_controller_auto_switch(bool on) {
    if (open_ && impl_) static_cast<Backend*>(impl_)->pad_auto_switch = on;
}

void HostWindow::set_integer_scaling(bool on) {
    if (open_ && impl_) static_cast<Backend*>(impl_)->integer_scaling = on;
}
void HostWindow::set_overlay_stick_scroll(bool on) {
    if (open_ && impl_) static_cast<Backend*>(impl_)->imgui_stick_scroll = on;
}
bool HostWindow::integer_scaling() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->integer_scaling;
}
void HostWindow::set_screen_effect(int effect) {
    if (open_ && impl_) static_cast<Backend*>(impl_)->screen_effect = std::clamp(effect, 0, 2);
}
int HostWindow::screen_effect() const {
    return open_ && impl_ ? static_cast<const Backend*>(impl_)->screen_effect : 0;
}

bool HostWindow::controller_auto_switch() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->pad_auto_switch;
}

void HostWindow::controller_left_stick(float* x, float* y, uint16_t* dirs) const {
    float sx = 0.0f, sy = 0.0f;
    uint16_t d = 0;
    if (controller_connected()) {
        const auto* b = static_cast<const Backend*>(impl_);
        sx = stick_axis(b->controller, SDL_CONTROLLER_AXIS_LEFTX);
        sy = stick_axis(b->controller, SDL_CONTROLLER_AXIS_LEFTY);
        if (b->bindings.analog_move)
            d = analog_dirs_from(sx, sy, b->bindings.analog_deadzone, b->analog_sector,
                                 nullptr);
    }
    if (x) *x = sx;
    if (y) *y = sy;
    if (dirs) *dirs = d;
}

void HostWindow::controller_right_stick(float* x, float* y) const {
    float sx = 0.0f, sy = 0.0f;
    if (controller_connected()) {
        const auto* b = static_cast<const Backend*>(impl_);
        sx = stick_axis(b->controller, SDL_CONTROLLER_AXIS_RIGHTX);
        sy = stick_axis(b->controller, SDL_CONTROLLER_AXIS_RIGHTY);
    }
    if (x) *x = sx;
    if (y) *y = sy;
}

void HostWindow::begin_binding_capture(bool pad, bool allow_mods) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->capture_mode = pad ? 2 : 1;
    b->capture_allow_mods = allow_mods;
    b->capture_result = 0;
    b->capture_key = KeyBinding{};
    b->capture_pad = kPadNone;
    b->capture_pending_mod = 0;
    b->capture_deadline = SDL_GetTicks() + 6000;
    for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; ++a) {
        const int v = b->controller
            ? SDL_GameControllerGetAxis(b->controller, static_cast<SDL_GameControllerAxis>(a))
            : 0;
        b->capture_axis_armed[a] = std::abs(v) < 9830;
    }
    std::fprintf(stderr, "[controls] capture begin device=%s mods=%d\n",
                 pad ? "controller" : "keyboard", allow_mods ? 1 : 0);
}

void HostWindow::cancel_binding_capture() {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (b->capture_mode) finish_capture(b, 2);
}

bool HostWindow::binding_capture_active() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->capture_mode != 0;
}

int HostWindow::take_binding_capture(KeyBinding* key, int* pad_code) {
    if (!open_ || !impl_) return 0;
    auto* b = static_cast<Backend*>(impl_);
    const int r = b->capture_result;
    if (!r) return 0;
    b->capture_result = 0;
    if (key) *key = b->capture_key;
    if (pad_code) *pad_code = b->capture_pad;
    return r;
}

float HostWindow::binding_capture_seconds_left() const {
    if (!binding_capture_active()) return 0.0f;
    const auto* b = static_cast<const Backend*>(impl_);
    const Sint32 left = static_cast<Sint32>(b->capture_deadline - SDL_GetTicks());
    return std::max(0.0f, static_cast<float>(left) / 1000.0f);
}

static void set_fullscreen_mode(Backend* b, int mode);

void HostWindow::set_fullscreen(int mode) {
    if (!open_ || !impl_) return;
    set_fullscreen_mode(static_cast<Backend*>(impl_), mode);
}

static void set_fullscreen_mode(Backend* b, int mode) {
#if defined(__ANDROID__)
    (void)mode;
    b->fullscreen = 1;
    SDL_SetWindowFullscreen(b->window, SDL_WINDOW_FULLSCREEN_DESKTOP);
    return;
#endif
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    if (b->fullscreen == mode) return;
    // 0 windowed, 1 borderless desktop, 2 exclusive fullscreen.
    Uint32 flag = mode == 2 ? SDL_WINDOW_FULLSCREEN
                : mode == 1 ? SDL_WINDOW_FULLSCREEN_DESKTOP
                            : 0;
    if (SDL_SetWindowFullscreen(b->window, flag) == 0) {
        b->fullscreen = mode;
        // Record which panel/mode the cadence data now runs on.
        log_display_mode(b->window,
                         mode == 2 ? "fullscreen-exclusive"
                         : mode == 1 ? "fullscreen-borderless"
                                     : "windowed");
#if defined(GBARECOMP_RUNTIME_UI)
        apply_window_frame(b);   // [window] windowed: the bar is the caption
        // [window] Out of fullscreen a small window grows to the largest whole
        // multiple of the picture within ~80% of the screen (the user: "a
        // janela ta vindo muito pequena por padrao").
        if (mode == 0 && !(SDL_GetWindowFlags(b->window) & SDL_WINDOW_MAXIMIZED) && b->base_w > 0 &&
            b->base_h > 0) {
            SDL_Rect u{};
            const int di = SDL_GetWindowDisplayIndex(b->window);
            if (di >= 0 && SDL_GetDisplayUsableBounds(di, &u) == 0 && u.w > 0 && u.h > 0) {
                const int band = title_band(b);
                int k = 1;
                while ((k + 1) * b->base_h + band <= u.h * 4 / 5 && (k + 1) * b->base_w <= u.w * 9 / 10) ++k;
                int cw = 0, ch = 0;
                SDL_GetWindowSize(b->window, &cw, &ch);
                if (cw < b->base_w * k && ch < b->base_h * k + band)
                    set_window_client(b, b->base_w * k, b->base_h * k + band);
            }
        }
        sync_title_band(b);
#endif
    }
}

int HostWindow::fullscreen() const {
    if (!open_ || !impl_) return 0;
    return static_cast<const Backend*>(impl_)->fullscreen;
}

void HostWindow::adjust_scale(int delta) {
    if (!open_ || !impl_) return;
#if defined(__ANDROID__)
    (void)delta;
    return;
#endif
    auto* b = static_cast<Backend*>(impl_);
    if (b->fullscreen) return;   // meaningless while fullscreen
    int s = b->scale + delta;
    if (s < 1) s = 1;
    if (s > 8) s = 8;
    // [controls] Never ask for a window the display cannot hold: Windows
    // would clamp it to the screen (a 1920x1057 client on a 1080p panel), a
    // cropped, non-integer picture. The menu then shows the scale in effect.
    s = fitting_window_scale(b, b->ref_w, b->ref_h, s);
    if (s == b->scale) return;
    b->scale = s;
    // ref_w/ref_h equal the surface size unless a zoomed view set a separate
    // reference (zooming out must not also grow the window); a zoomed surface
    // gets a whole multiple of itself (window_client_size).
    int w = 0, h = 0;
    window_client_size(b, &w, &h);
    set_window_client(b, w, h);
}

float HostWindow::measured_fps() const {
    if (!open_ || !impl_) return 0.0f;
    return static_cast<const Backend*>(impl_)->fpsm_value;
}

void HostWindow::set_view_crop(int crop_w, int crop_h) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->crop_w = std::max(0, crop_w);
    b->crop_h = std::max(0, crop_h);
}

void HostWindow::set_window_reference_size(int ref_w, int ref_h) {
    if (!open_ || !impl_ || ref_w < 1 || ref_h < 1) return;
    auto* b = static_cast<Backend*>(impl_);
    b->ref_explicit = true;
    if (ref_w == b->ref_w && ref_h == b->ref_h) return;
    b->ref_w = ref_w;
    b->ref_h = ref_h;
#if !defined(__ANDROID__)
    if (b->fullscreen) return;
    if (SDL_GetWindowFlags(b->window) & SDL_WINDOW_MAXIMIZED) return;
    // [controls] Same display-fit rule as adjust_scale; b->scale keeps the
    // player's choice, so a narrower reference later grows back to it. The
    // surface may still be the previous one here: set_surface_size sizes the
    // window again for the new surface.
    int w = 0, h = 0;
    window_client_size(b, &w, &h);
    set_window_client(b, w, h);
#endif
}

bool HostWindow::set_screen_kind(int kind) {
    if (!open_ || !impl_ || kind < 0 || kind > 4) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (kind == b->screen_kind && b->color_lut) return true;
    runtime::ColorSettings s;
    s.screen = static_cast<runtime::ScreenKind>(kind);
    b->color_lut = std::make_unique<runtime::ColorLut>(s);
    b->screen_kind = kind;
    if (b->color_lut->is_passthrough()) {
        b->graded_fb.clear();
        b->graded_fb.shrink_to_fit();
    } else {
        b->graded_fb.resize(static_cast<std::size_t>(b->base_w) * b->base_h * 3u);
    }
    return true;
}

int HostWindow::screen_kind() const {
    if (!open_ || !impl_) return 0;
    return static_cast<const Backend*>(impl_)->screen_kind;
}

bool HostWindow::vsync_supported() const {
#if SDL_VERSION_ATLEAST(2, 0, 18)
    return open_ && impl_;
#else
    return false;
#endif
}

bool HostWindow::set_vsync(bool on) {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (SDL_RenderSetVSync(b->renderer, on ? 1 : 0) != 0) {
        std::fprintf(stderr, "host_window: SDL_RenderSetVSync(%d) failed: %s\n",
                     on ? 1 : 0, SDL_GetError());
        return false;
    }
    b->vsync = on;
    std::fprintf(stderr, "host_window: vsync=%s (live)\n", on ? "yes" : "no");
    return true;
#else
    (void)b;
    (void)on;
    return false;
#endif
}

bool HostWindow::display_timing(long long* period_qpc, long long* vblank_qpc, long long* qpc_freq) const {
#if defined(_WIN32)
    using Fn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static const Fn fn = [] {
        HMODULE m = LoadLibraryA("dwmapi.dll");
        return m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, "DwmGetCompositionTimingInfo")))
                 : static_cast<Fn>(nullptr);
    }();
    static const long long freq = [] {
        LARGE_INTEGER f;
        return QueryPerformanceFrequency(&f) ? static_cast<long long>(f.QuadPart) : 0LL;
    }();
    if (!fn || freq <= 0) return false;
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (FAILED(fn(nullptr, &ti)) || ti.qpcRefreshPeriod == 0) return false;
    if (period_qpc) *period_qpc = static_cast<long long>(ti.qpcRefreshPeriod);
    if (vblank_qpc) *vblank_qpc = static_cast<long long>(ti.qpcVBlank);
    if (qpc_freq) *qpc_freq = freq;
    return true;
#else
    (void)period_qpc;
    (void)vblank_qpc;
    (void)qpc_freq;
    return false;
#endif
}

long long HostWindow::qpc_now() {
#if defined(_WIN32)
    LARGE_INTEGER c;
    return QueryPerformanceCounter(&c) ? static_cast<long long>(c.QuadPart) : 0LL;
#else
    return 0;
#endif
}

bool HostWindow::audio_rate_scalable() const {
    if (!open_ || !impl_) return true;
    // the direct-queue path (GBARECOMP_AUDIO_DIRECT) plays at a fixed rate with
    // no servo: a guest run faster would grow its queue without bound
    return !static_cast<const Backend*>(impl_)->audio_direct;
}

void HostWindow::set_audio_rate_scale(double scale) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (!b->bridge_ready || !b->audio_mtx) return;
    scale = scale < 0.985 ? 0.985 : scale > 1.015 ? 1.015 : scale;
    SDL_LockMutex(b->audio_mtx);
    b->bridge.cfg.source_rate = 65536.0 * scale;   // the bridge's nominal guest rate (audio init)
    b->bridge.cur_step = (b->bridge.cfg.source_rate / b->bridge.cfg.host_rate) * (1.0 + b->bridge.corr);
    SDL_UnlockMutex(b->audio_mtx);
}

long long HostWindow::take_present_wait_ns() {
    if (!impl_) return 0;
    auto* b = static_cast<Backend*>(impl_);
    const uint64_t q = b->present_wait_qpc;
    b->present_wait_qpc = 0;
    // Without a graphics card the present is work, not a wait.
    SDL_RendererInfo info{};
    if (!q || !b->renderer || SDL_GetRendererInfo(b->renderer, &info) != 0 || (info.flags & SDL_RENDERER_SOFTWARE)) return 0;
    return static_cast<long long>(static_cast<double>(q) * 1e9 / static_cast<double>(SDL_GetPerformanceFrequency()));
}

bool HostWindow::vsync() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->vsync;
}

void HostWindow::set_muted(bool muted) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->muted = muted;
}

bool HostWindow::muted() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->muted;
}

void HostWindow::set_volume(int pct) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    b->volume = pct;
}

int HostWindow::volume() const {
    if (!open_ || !impl_) return 100;
    return static_cast<const Backend*>(impl_)->volume;
}

int HostWindow::window_scale() const {
    if (!open_ || !impl_) return 1;
    return static_cast<const Backend*>(impl_)->scale;
}

void HostWindow::set_linear_filter(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (enabled && b->sharp_filter) {
        b->sharp_filter = false;
        destroy_sharp_texture(b);
    }
    b->linear_filter = enabled;
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_SetTextureScaleMode(b->texture,
        enabled ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif
}

bool HostWindow::linear_filter() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->linear_filter;
}

void HostWindow::set_audio_enabled(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->audio_on = enabled;
    if (b->audio_dev) SDL_PauseAudioDevice(b->audio_dev, enabled ? 0 : 1);
}

bool HostWindow::audio_enabled() const {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<const Backend*>(impl_);
    return b->audio_on;
}

void HostWindow::set_resize_driven_view(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->resize_driven_view = enabled;
    SDL_SetWindowResizable(
        b->window,
        enabled || b->expanded_view || b->freely_resizable_window
            ? SDL_TRUE : SDL_FALSE);
    apply_presentation_mode(b);
}

#if defined(GBARECOMP_RUNTIME_UI)
void HostWindow::set_runtime_ui(RecompRuntimeUi* ui) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->runtime_ui = ui;
}

void HostWindow::set_imgui_overlay(OverlayDrawFn draw, void* ctx) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->overlay_draw = draw;
    b->overlay_ctx = ctx;
#if !defined(__ANDROID__)
    // [window] The bar becomes the title bar (GBARECOMP_TITLEBAR=0: not).
    {
        const char* e = std::getenv("GBARECOMP_TITLEBAR");
        b->titlebar_on = !(e && *e == '0');
    }
    SDL_SetWindowHitTest(b->window, title_hit_test, b);
    apply_window_frame(b);
#endif
}

bool HostWindow::title_bar_active() const {
    return open_ && impl_ && titlebar_active(static_cast<const Backend*>(impl_));
}

void HostWindow::set_title_drag_span(float x0, float x1) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->drag_x0 = x0;
    b->drag_x1 = x1;
}

void HostWindow::minimize_window() {
    if (!open_ || !impl_) return;
    SDL_MinimizeWindow(static_cast<Backend*>(impl_)->window);
}

bool HostWindow::minimized() const {
    return open_ && impl_ && (SDL_GetWindowFlags(static_cast<const Backend*>(impl_)->window) & SDL_WINDOW_MINIMIZED);
}

void HostWindow::toggle_maximize_window() {
    if (!open_ || !impl_) return;
    SDL_Window* w = static_cast<Backend*>(impl_)->window;
    if (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(w);
    else SDL_MaximizeWindow(w);
}

bool HostWindow::window_maximized() const {
    return open_ && impl_ &&
           (SDL_GetWindowFlags(static_cast<const Backend*>(impl_)->window) & SDL_WINDOW_MAXIMIZED);
}

void HostWindow::request_close() {
    SDL_Event e{};
    e.type = SDL_QUIT;
    SDL_PushEvent(&e);
}

const char* HostWindow::window_title() const {
    if (!open_ || !impl_) return "";
    return SDL_GetWindowTitle(static_cast<const Backend*>(impl_)->window);
}

void HostWindow::set_overlay_needs_frames(bool on) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->overlay_frames = on;
}

void HostWindow::set_menu_bar_visible(bool visible) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->bar_pinned = visible;
    if (!visible) {
        b->bar_auto = false;
        b->bar_focus_request = false;
        b->bar_close_popups = true;
    }
}

bool HostWindow::menu_bar_visible() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->bar_pinned;
}

bool HostWindow::menu_bar_shown() const {
    return open_ && impl_ && bar_shown_now(static_cast<const Backend*>(impl_));
}

bool HostWindow::take_menu_focus_request() {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
    const bool r = b->bar_focus_request;
    b->bar_focus_request = false;
    return r;
}

bool HostWindow::overlay_capturing_input() const {
    return open_ && impl_ && overlay_captures(static_cast<const Backend*>(impl_));
}

bool HostWindow::overlay_popup_open() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->imgui_popup_open;
}

bool HostWindow::runtime_menu_open() const {
    return open_ && impl_ && runtime_modal_open(static_cast<const Backend*>(impl_));
}

void HostWindow::set_overlay_modal(bool on) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->overlay_modal = on;
}

bool HostWindow::take_overlay_close_request() {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
    const bool r = b->overlay_close_request;
    b->overlay_close_request = false;
    return r;
}

void HostWindow::toggle_menu_bar() {
    if (!open_ || !impl_) return;
    toggle_menu(static_cast<Backend*>(impl_), "menu");
}

float HostWindow::ui_scale() const {
    if (!open_ || !impl_) return 1.0f;
    return static_cast<const Backend*>(impl_)->ui_scale;
}

const char* HostWindow::menu_toggle_key_name() { return "F10"; }

namespace {

// [controls] PlayStation face-button symbols. The UI font (LatoLatin) covers
// Latin-1 only, and a system font that has these code points cannot be
// relied on, so the two shapes are drawn procedurally into the font atlas as
// custom glyphs of the UI font, sized from its own cap height. Cross and
// Circle are shown as the letters X and O (input_bindings.cpp).
constexpr ImWchar kGlyphTriangle = 0x25B3;   // WHITE UP-POINTING TRIANGLE
constexpr ImWchar kGlyphSquare = 0x25A2;     // WHITE SQUARE WITH ROUNDED CORNERS

float segment_distance(float px, float py, float ax, float ay, float bx, float by) {
    const float vx = bx - ax, vy = by - ay;
    const float wx = px - ax, wy = py - ay;
    const float len2 = vx * vx + vy * vy;
    const float t = len2 > 0.0f ? std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
    const float dx = wx - t * vx, dy = wy - t * vy;
    return std::sqrt(dx * dx + dy * dy);
}

// Anti-aliased outline (4x4 supersampling) of `cp` into the w x h custom rect
// at (rx, ry) of the RGBA32 atlas. The stroke stays inside the rect.
void raster_symbol(unsigned int* pixels, int tex_w, int rx, int ry, int w, int h,
                   ImWchar cp, float stroke) {
    const float hs = stroke * 0.5f;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int hits = 0;
            for (int sy = 0; sy < 4; ++sy) {
                for (int sx = 0; sx < 4; ++sx) {
                    const float px = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f;
                    const float py = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f;
                    float d;
                    if (cp == kGlyphTriangle) {
                        const float ax = static_cast<float>(w) * 0.5f, ay = hs;
                        const float bx = hs, by = static_cast<float>(h) - hs;
                        const float cx = static_cast<float>(w) - hs, cy = by;
                        d = std::min({segment_distance(px, py, ax, ay, bx, by),
                                      segment_distance(px, py, bx, by, cx, cy),
                                      segment_distance(px, py, cx, cy, ax, ay)});
                    } else {
                        // Rounded square outline: |signed distance| to the
                        // rounded rect inset by half the stroke.
                        const float hw = static_cast<float>(w) * 0.5f - hs;
                        const float hh = static_cast<float>(h) * 0.5f - hs;
                        const float r = std::min(hw, hh) * 0.38f;
                        const float qx = std::fabs(px - static_cast<float>(w) * 0.5f) - (hw - r);
                        const float qy = std::fabs(py - static_cast<float>(h) * 0.5f) - (hh - r);
                        const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
                        const float sd = std::sqrt(ox * ox + oy * oy) +
                                         std::min(std::max(qx, qy), 0.0f) - r;
                        d = std::fabs(sd);
                    }
                    if (d <= hs) ++hits;
                }
            }
            const unsigned a = static_cast<unsigned>((hits * 255 + 8) / 16);
            pixels[(ry + y) * tex_w + rx + x] = IM_COL32(255, 255, 255, a);
        }
    }
}

// Pixel fonts: the symbol on the font's own grid (one font pixel stroke, no
// anti-aliasing), each font pixel a mult x mult block.
void raster_symbol_pixel(unsigned int* pixels, int tex_w, int rx, int ry, int w, int h,
                         ImWchar cp, int mult) {
    const int fw = w / mult, fh = h / mult;
    std::vector<unsigned> small(static_cast<std::size_t>(fw * fh), 0);
    if (fw > 0 && fh > 0) {
        // (a 16x supersampled shape on the small grid, kept where it covers
        // at least half of a font pixel)
        std::vector<unsigned int> tmp(static_cast<std::size_t>(fw * fh), 0);
        raster_symbol(tmp.data(), fw, 0, 0, fw, fh, cp, 1.0f);
        for (std::size_t i = 0; i < tmp.size(); ++i) small[i] = (tmp[i] >> 24) >= 100 ? 255u : 0u;
    }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int sx = x / mult, sy = y / mult;
            const unsigned a = (sx < fw && sy < fh) ? small[static_cast<std::size_t>(sy * fw + sx)] : 0u;
            pixels[(ry + y) * tex_w + rx + x] = IM_COL32(255, 255, 255, a);
        }
}

// Adds U+25B3 and U+25A2 to `font` and builds the atlas with them drawn in.
// Returns false when the atlas could not be built (the symbols then show as
// ImGui's fallback character; nothing else changes). pixel_mult > 0: a pixel
// font with that many screen pixels per font pixel (sizes in whole font
// pixels, drawn without anti-aliasing).
bool add_symbol_glyphs(ImFontAtlas* atlas, ImFont* font, int pixel_mult = 0) {
    if (!atlas || !font) return false;
    // First build: the font's own metrics (cap height from 'H').
    if (!atlas->Build()) return false;
    const ImFontGlyph* cap = font->FindGlyphNoFallback(static_cast<ImWchar>('H'));
    const float size = font->FontSize;
    float top = cap ? cap->Y0 : font->Ascent - size * 0.6f;
    float base = cap ? cap->Y1 : font->Ascent;
    int top_i = static_cast<int>(std::lround(top));
    int h = std::max(5, static_cast<int>(std::lround(base)) - top_i);
    float stroke = std::max(1.15f, static_cast<float>(h) * 0.13f);
    int tri_w = std::max(5, static_cast<int>(std::lround(static_cast<float>(h) * 1.16f)));
    int sq_w = h;
    float side = std::max(1.0f, std::round(size * 0.06f));
    if (pixel_mult > 0) {
        const int m = pixel_mult;
        // cap height in font pixels ('H' may carry an empty row of rounding
        // above its top)
        const int fh = std::max(5, h / m);
        top_i = static_cast<int>(std::lround(base)) - fh * m;
        h = fh * m;
        tri_w = (fh + 1) * m;
        sq_w = h;
        side = static_cast<float>(m);
        stroke = static_cast<float>(m);
    }
    const int tri = atlas->AddCustomRectFontGlyph(
        font, kGlyphTriangle, tri_w, h, static_cast<float>(tri_w) + 2.0f * side,
        ImVec2(side, static_cast<float>(top_i)));
    const int sq = atlas->AddCustomRectFontGlyph(
        font, kGlyphSquare, sq_w, h, static_cast<float>(sq_w) + 2.0f * side,
        ImVec2(side, static_cast<float>(top_i)));
    // Second build packs the two rects (and registers their glyphs).
    if (!atlas->Build()) return false;
    unsigned char* rgba = nullptr;
    int tex_w = 0, tex_h = 0;
    atlas->GetTexDataAsRGBA32(&rgba, &tex_w, &tex_h);
    if (!rgba) return false;
    auto* pixels = reinterpret_cast<unsigned int*>(rgba);
    for (const int id : {tri, sq}) {
        const ImFontAtlasCustomRect* r = atlas->GetCustomRectByIndex(id);
        if (!r || !r->IsPacked()) return false;
        if (pixel_mult > 0)
            raster_symbol_pixel(pixels, tex_w, r->X, r->Y, r->Width, r->Height,
                                static_cast<ImWchar>(r->GlyphID), pixel_mult);
        else
            raster_symbol(pixels, tex_w, r->X, r->Y, r->Width, r->Height,
                          static_cast<ImWchar>(r->GlyphID), stroke);
    }
    std::fprintf(stderr, "host_window: ui symbols U+25B3/U+25A2 %dx%d/%dx%d stroke=%.2f "
                 "top=%d atlas=%dx%d\n", tri_w, h, sq_w, h, static_cast<double>(stroke),
                 top_i, tex_w, tex_h);
    return true;
}

}  // namespace

bool HostWindow::load_ui_font(const char* ttf_path, float pixel_size) {
    if (!open_ || !impl_ || !ttf_path || !*ttf_path) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (!b->runtime_imgui_ready) return false;
    ImGui::SetCurrentContext(b->runtime_imgui_context);
    ImGuiIO& io = ImGui::GetIO();
    // (ImFileOpen: UTF-8 paths on Windows too, as ImGui itself opens it)
    ImFileHandle probe = ImFileOpen(ttf_path, "rb");
    if (!probe) {
        // ImGui's built-in font (as before), still with the PlayStation
        // symbols.
        ImFont* fallback = io.Fonts->AddFontDefault();
        io.FontDefault = fallback;
        add_symbol_glyphs(io.Fonts, fallback);
        ImGui_ImplSDLRenderer2_DestroyDeviceObjects();
        return false;
    }
    ImFileClose(probe);
    // Basic Latin + Latin-1 (á é í ó ú â ê ô ã õ ç ...) plus the general
    // punctuation block (dashes, ellipsis, bullets) and arrows.
    static const ImWchar kRanges[] = {
        0x0020, 0x00FF,
        0x2010, 0x2027,
        0x2190, 0x2193,
        0,
    };
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;
    const float px = std::max(8.0f, pixel_size * b->ui_scale);
    b->ui_font_nearest = false;
    ImFont* font = io.Fonts->AddFontFromFileTTF(ttf_path, px, &cfg, kRanges);
    if (!font) return false;
    io.FontDefault = font;
    // PlayStation button symbols, drawn into the atlas (see above).
    if (!add_symbol_glyphs(io.Fonts, font))
        std::fprintf(stderr, "host_window: ui symbols unavailable (atlas build failed)\n");
    // The SDL_Renderer backend uploads the atlas lazily; drop the old one so
    // the next NewFrame uploads the atlas built above.
    ImGui_ImplSDLRenderer2_DestroyDeviceObjects();
    std::fprintf(stderr, "host_window: ui font=%s px=%.1f scale=%.2f\n", ttf_path, px, b->ui_scale);
    return true;
}

bool HostWindow::load_ui_pixel_font(int pixel_em, UiPixelGlyphFn glyph, const std::string& characters, float scale) {
    if (!open_ || !impl_ || pixel_em <= 0 || !glyph) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (!b->runtime_imgui_ready) return false;
    UiPixelGlyph cap, space;
    if (!glyph('H', &cap) || !glyph(' ', &space)) return false;   // (not this game's font)
    ImGui::SetCurrentContext(b->runtime_imgui_context);
    ImGuiIO& io = ImGui::GetIO();
    // screen pixels per font pixel: 1.5 per UI scale step (the user: 2x
    // read too big, 1x too small at 1080p; a game may ask for another), or
    // GBARECOMP_UI_FONT_SCALE (1, 1.5, 2, ...)
    float want = scale * std::max(1.0f, std::round(b->ui_scale));
    if (const char* e = std::getenv("GBARECOMP_UI_FONT_SCALE"); e && std::atof(e) > 0.0)
        want = std::clamp(static_cast<float>(std::atof(e)), 1.0f, 4.0f);
    const int mult = std::max(1, static_cast<int>(std::floor(want + 1e-3f)));   // on the atlas
    const float frac = want / static_cast<float>(mult);   // shown at mult * frac
    const float px = static_cast<float>(mult * pixel_em);
    // The baseline. At one screen pixel per font pixel (1080p, shown at 1.5) the
    // caps start one pixel below the line's top, which centres them in the row.
    const float base = static_cast<float>(mult * cap.top + (mult == 1 ? 1 : 0));
    b->ui_font_nearest = false;
    auto reject = [&](const char* why) {
        std::fprintf(stderr, "host_window: game font rejected (%s)\n", why);
        io.Fonts->Clear();
        io.FontDefault = nullptr;
        ImGui_ImplSDLRenderer2_DestroyDeviceObjects();
        return false;
    };
    // The font object: ImGui's built-in one, of which only the blank space is
    // taken; every other glyph is drawn below from the game's bitmaps.
    static const ImWchar kSpaceOnly[] = {0x0020, 0x0020, 0};
    ImFontConfig cfg;
    cfg.SizePixels = px;
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;
    cfg.GlyphRanges = kSpaceOnly;
    ImFont* font = io.Fonts->AddFontDefault(&cfg);
    if (!font) return reject("no base font");
    io.FontDefault = font;
    struct Pending { int rect; int edge; UiPixelGlyph g; };
    std::vector<Pending> pending;
    auto add = [&](unsigned cp) {
        UiPixelGlyph g;
        if (!glyph(cp, &g)) return;
        if (g.width < 1 || g.width > 16 || g.height < 1 || g.height > 16 || g.advance < 0) return;
        // ASCII: one empty screen pixel above and to the right, so the linear
        // sampling of a fractional size softens those edges as well.
        const int edge = cp < 0x80 ? 1 : 0;
        const int rect = io.Fonts->AddCustomRectFontGlyph(
            font, static_cast<ImWchar>(cp), g.width * mult + edge, g.height * mult + edge,
            static_cast<float>(g.advance * mult),
            ImVec2(static_cast<float>(g.left * mult), base - static_cast<float>(g.top * mult + edge)));
        if (rect >= 0) pending.push_back({rect, edge, g});
    };
    for (unsigned cp = 0x21; cp <= 0x7E; ++cp) add(cp);
    for (unsigned cp = 0xA0; cp <= 0xFF; ++cp) add(cp);
    add(0x2014);   // em dash
    add(0x2022);   // bullet
    {
        std::vector<unsigned> more;
        for (const char *p = characters.c_str(), *end = p + characters.size(); p < end;) {
            unsigned cp = 0;
            p += ImTextCharFromUtf8(&cp, p, end);
            if (cp > 0xFF && cp != 0x2014 && cp != 0x2022 && cp <= 0xFFFF) more.push_back(cp);
        }
        std::sort(more.begin(), more.end());
        more.erase(std::unique(more.begin(), more.end()), more.end());
        for (const unsigned cp : more) add(cp);
        std::fprintf(stderr, "host_window: %zu further characters asked for\n", more.size());
    }
    // PlayStation button symbols, drawn into the atlas (see above). Its last
    // Build() also packs the glyphs.
    if (!add_symbol_glyphs(io.Fonts, font, mult)) return reject("atlas build failed");
    unsigned char* rgba = nullptr;
    int tex_w = 0, tex_h = 0;
    io.Fonts->GetTexDataAsRGBA32(&rgba, &tex_w, &tex_h);
    if (!rgba) return reject("no atlas texture");
    auto* pixels = reinterpret_cast<unsigned int*>(rgba);
    for (const Pending& p : pending) {
        const ImFontAtlasCustomRect* r = io.Fonts->GetCustomRectByIndex(p.rect);
        if (!r || !r->IsPacked()) return reject("glyph not packed");
        for (int y = 0; y < r->Height; ++y)
            for (int x = 0; x < r->Width; ++x) {
                const int gx = x / mult, gy = (y - p.edge) / mult;
                const bool on = y >= p.edge && gx < p.g.width && gy < p.g.height &&
                                (p.g.rows[gy] & (0x8000u >> gx)) != 0;
                pixels[(r->Y + y) * tex_w + r->X + x] = IM_COL32(255, 255, 255, on ? 255 : 0);
            }
    }
    // The menus' own characters must all be there (else another font).
    static const ImWchar kNeeded[] = {'0', '9', ':', '.', ',', '%', '+', '-', '>', '(', ')', '/', '?',
                                      0xE0, 0xE1, 0xE2, 0xE3, 0xE7, 0xE9, 0xEA, 0xED,
                                      0xF3, 0xF4, 0xF5, 0xFA, 0xC1, 0x2014, 0x2022};
    auto missing = [&](ImWchar cp) {
        if (font->FindGlyphNoFallback(cp)) return false;
        std::fprintf(stderr, "host_window: game font has no glyph for U+%04X\n", static_cast<unsigned>(cp));
        return true;
    };
    for (ImWchar cp = 'A'; cp <= 'Z'; ++cp)
        if (missing(cp) || missing(static_cast<ImWchar>(cp + 32))) return reject("incomplete");
    for (const ImWchar cp : kNeeded)
        if (missing(cp)) return reject("incomplete");
    font->Ascent = static_cast<float>(mult * cap.top + 1);
    font->Descent = font->Ascent - px;
    for (ImFontGlyph& g : font->Glyphs)
        if (g.Codepoint == ' ') g.AdvanceX = static_cast<float>(space.advance * mult);
    if (frac != 1.0f) {
        // Only the LETTERS at mult * frac screen pixels per font pixel: the
        // line keeps the next whole grid's height (1.5 -> 2: 22 px at 1080p),
        // so rows, frames, bars and windows keep their size (the user: "eu
        // pedi pra diminuir a fonte e nao o menu inteiro"). Each glyph quad is
        // scaled and centred in the line; advances scale, so text is narrower.
        const int layout_mult = std::max(mult, static_cast<int>(std::lround(static_cast<float>(mult) * frac)));
        const float line = static_cast<float>(layout_mult * pixel_em);
        const float dy = std::round((line - px * frac) * 0.5f);
        for (ImFontGlyph& g : font->Glyphs) {
            g.X0 *= frac; g.X1 *= frac;
            g.Y0 = g.Y0 * frac + dy; g.Y1 = g.Y1 * frac + dy;
            g.AdvanceX *= frac;
        }
        font->Ascent = std::round(font->Ascent * frac + dy);
        font->Descent = font->Ascent - line;
        font->FontSize = line;
        // its atlas sampled linearly (even strokes, softened edges: read better
        // than nearest's uneven 1/2-px strokes) unless GBARECOMP_UI_FONT_SHARP=1
        const char* sh = std::getenv("GBARECOMP_UI_FONT_SHARP");
        b->ui_font_nearest = sh && *sh == '1';
    }
    font->BuildLookupTable();
    ImGui_ImplSDLRenderer2_DestroyDeviceObjects();
    std::fprintf(stderr, "host_window: ui font=the game's px=%.0f scale=%.2f pixel_em=%d x%d (shown x%.2f) "
                 "ascent=%.0f glyphs=%zu\n", static_cast<double>(px), b->ui_scale, pixel_em, mult,
                 static_cast<double>(mult * frac), static_cast<double>(font->Ascent), pending.size());
    return true;
}
#endif

void HostWindow::set_fps_readout(bool on) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (b->fps_readout == on) return;
    b->fps_readout = on;
    b->fps_window_start = 0;
    b->fps_presents = 0;
    if (!on) SDL_SetWindowTitle(b->window, b->title.c_str());
}

bool HostWindow::fps_readout() const {
    if (!open_ || !impl_) return false;
    return static_cast<const Backend*>(impl_)->fps_readout;
}

void HostWindow::service_events() {
    if (!open_ || !impl_) return;
    SDL_PumpEvents();
}

// The button code: presses in order, at most two seconds apart; any other
// button in between breaks it. `held` are the GBA buttons physically down
// (controller, keyboard or stick), before the menu takes them from the game,
// so the code works while playing and with the menu open.
static bool button_code_step(Backend* b, uint16_t held) {
    const uint16_t pressed = static_cast<uint16_t>(held & ~b->code_held);
    b->code_held = held;
    if (b->code.empty() || !pressed) return false;
    if (b->capture_mode || b->capture_wait_release) {   // choosing a key or button
        b->code_seen.clear();
        return false;
    }
    const Uint32 now = SDL_GetTicks();
    if (now - b->code_last_ms > 2000) b->code_seen.clear();
    b->code_last_ms = now;
    for (int bit = 0; bit < kActGbaCount; ++bit)
        if (pressed & (1u << bit)) b->code_seen.push_back(static_cast<uint8_t>(bit));
    while (b->code_seen.size() > b->code.size()) b->code_seen.erase(b->code_seen.begin());
    if (b->code_seen != b->code) return false;
    b->code_seen.clear();
    return true;
}

HostWindow::Events HostWindow::pump() {
    Events ev{};
    if (!open_) { ev.quit = true; return ev; }
    auto* b = static_cast<Backend*>(impl_);

    // [controls] Test hook: apply queued virtual-controller commands before
    // polling, so the events they generate arrive in this pump.
    test_pad_poll(b);

    // [controls] Edge-triggered binding actions -> Events.
    auto fire = [&](int action) {
        switch (action) {
            case kActToggleMenu:
#if defined(GBARECOMP_RUNTIME_UI)
                toggle_menu(b, "atalho");
#endif
                break;
            case kActPause:      ev.toggle_pause = true; break;
            case kActFullscreen: ev.toggle_fullscreen = true; break;
            case kActShowFps:    ev.toggle_fps = true; break;
            case kActResetGame:  ev.reset_game = true; break;
            default: break;  // GBA buttons are levels
        }
    };
    auto key_event_matches = [](const KeyBinding& k, const SDL_KeyboardEvent& ke) {
        return k.bound() && k.scancode == ke.keysym.scancode &&
               key_mods_match(k, held_mod_bits(ke.keysym.mod));
    };

    // Right stick for presentation (g_host_right_stick_*): radial dead zone
    // 25%, rescaled so the edge of the dead zone reads 0.
    {
        float rx = 0.0f, ry = 0.0f;
        bool bound = false;
        for (int a = 0; a < kActCount && !bound; ++a)
            for (const int code : b->bindings.pad[a]) {
                const int ax = code >= kPadAxisBase ? (code - kPadAxisBase) / 2 : -1;
                if (ax == SDL_CONTROLLER_AXIS_RIGHTX || ax == SDL_CONTROLLER_AXIS_RIGHTY) bound = true;
            }
        if (b->controller && SDL_GameControllerGetAttached(b->controller) && !bound && b->bindings.rstick_camera
#if defined(GBARECOMP_RUNTIME_UI)
            && !overlay_captures(b)
#endif
        ) {
            rx = SDL_GameControllerGetAxis(b->controller, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f;
            ry = SDL_GameControllerGetAxis(b->controller, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
            const float mag = std::sqrt(rx * rx + ry * ry);
            const float dzr = std::clamp(b->bindings.rstick_deadzone, 0.05f, 0.9f);
            if (mag < dzr) {
                rx = ry = 0.0f;
            } else {
                const float k = std::min(1.0f, (mag - dzr) / (1.0f - dzr)) / mag;
                rx *= k;
                ry *= k;
            }
        }
        g_host_right_stick_x = rx;
        g_host_right_stick_y = ry;
    }
#if defined(GBARECOMP_RUNTIME_UI) && !defined(__ANDROID__)
    // [window] A held title bar: the window follows the cursor (global, so it
    // keeps up outside the window) until the button is released.
    if (b->win_drag) {
        int gx = 0, gy = 0;
        const Uint32 held = SDL_GetGlobalMouseState(&gx, &gy);
        if (!(held & SDL_BUTTON_LMASK) || b->fullscreen != 0) {
            b->win_drag = false;
        } else {
            int wx = 0, wy = 0;
            SDL_GetWindowPosition(b->window, &wx, &wy);
            if (wx != gx - b->win_drag_dx || wy != gy - b->win_drag_dy)
                SDL_SetWindowPosition(b->window, gx - b->win_drag_dx, gy - b->win_drag_dy);
        }
    }
#endif
    {
        // [window] Idle cursor. Hidden after GBARECOMP_CURSOR_HIDE_MS (default
        // 2000, 0 = never) without mouse activity, unless the menu bar, an
        // overlay window or a menu needs the pointer or a window move is held.
        static const Uint32 hide_ms = [] {
            const char* e = std::getenv("GBARECOMP_CURSOR_HIDE_MS");
            return e && *e ? static_cast<Uint32>(std::strtoul(e, nullptr, 10)) : 2000u;
        }();
        const Uint32 now = SDL_GetTicks();
        bool needs_pointer = b->win_drag || b->fs_drag_armed || b->capture_mode != 0;
#if defined(GBARECOMP_RUNTIME_UI)
        // The windowed title bar is always drawn: it alone does not keep the
        // pointer; a bar the mouse revealed or the toggle opened does, and so
        // does an open menu, overlay window or runtime modal.
        needs_pointer = needs_pointer ||
                        (b->overlay_draw && (b->bar_pinned || b->bar_auto)) ||
                        b->overlay_modal || b->imgui_popup_open || runtime_modal_open(b);
#endif
        if (needs_pointer) b->mouse_seen_ms = now;
        if (!b->cursor_hidden && hide_ms && !needs_pointer &&
            now - b->mouse_seen_ms >= hide_ms) {
            SDL_GetGlobalMouseState(&b->cursor_hide_x, &b->cursor_hide_y);
            SDL_ShowCursor(SDL_DISABLE);
            b->cursor_hidden = true;
            std::fprintf(stderr, "[window] cursor hidden (idle %u ms)\n", unsigned(now - b->mouse_seen_ms));
        } else if (b->cursor_hidden && needs_pointer) {
            SDL_ShowCursor(SDL_ENABLE);
            b->cursor_hidden = false;
            std::fprintf(stderr, "[window] cursor shown (pointer needed)\n");
        }
    }
    service_audio_device(b);
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_AUDIODEVICEADDED && !e.adevice.iscapture) b->audio_retry_wait = 0;
        if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN ||
            e.type == SDL_MOUSEBUTTONUP || e.type == SDL_MOUSEWHEEL) {
            // A motion that does not really move the pointer (Windows may send
            // one when the cursor is hidden) does not wake it.
            bool real = true;
            if (e.type == SDL_MOUSEMOTION && b->cursor_hidden) {
                int gx = 0, gy = 0;
                SDL_GetGlobalMouseState(&gx, &gy);
                real = gx != b->cursor_hide_x || gy != b->cursor_hide_y;
            }
            if (real) {
                b->mouse_seen_ms = SDL_GetTicks();
                if (b->cursor_hidden) {
                    SDL_ShowCursor(SDL_ENABLE);
                    b->cursor_hidden = false;
                    std::fprintf(stderr, "[window] cursor shown (mouse moved)\n");
                }
            }
        }
        // [controls] A button on another connected controller makes it the
        // active one (Controles > "Trocar para o controle que apertar um
        // botão"); that press only switches. Not while a binding is captured.
        if (e.type == SDL_CONTROLLERBUTTONDOWN && e.cbutton.which != b->controller_id &&
            b->pad_auto_switch && b->capture_mode == 0 && make_pad_active(b, e.cbutton.which))
            continue;
#if defined(GBARECOMP_RUNTIME_UI)
        const bool finger_event =
            e.type == SDL_FINGERDOWN || e.type == SDL_FINGERMOTION ||
            e.type == SDL_FINGERUP;
        const bool mouse_event =
            e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN ||
            e.type == SDL_MOUSEBUTTONUP;
        const Uint32 event_now = SDL_GetTicks();
        const bool suppress_opening_touch =
            b->runtime_ui_suppressed_touch_releases > 0 ||
            (b->runtime_ui_suppress_touch_until != 0 &&
             !SDL_TICKS_PASSED(event_now,
                               b->runtime_ui_suppress_touch_until));
        if (finger_event && suppress_opening_touch) {
            if (e.type == SDL_FINGERDOWN) {
                ++b->runtime_ui_suppressed_touch_releases;
            } else if (e.type == SDL_FINGERUP) {
                --b->runtime_ui_suppressed_touch_releases;
                if (b->runtime_ui_suppressed_touch_releases <= 0) {
                    b->runtime_ui_suppressed_touch_releases = 0;
                    // SDL may follow FINGERUP with a synthetic mouse release.
                    b->runtime_ui_suppress_touch_until = event_now + 250;
                }
            }
            continue;
        }
        if (mouse_event && suppress_opening_touch) continue;
#endif
        // [controls] A binding capture owns the keyboard and the controller:
        // the pressed key/button is recorded, never navigated or played.
        if (b->capture_mode && capture_event(b, e)) continue;
#if defined(GBARECOMP_RUNTIME_UI)
        // [menu-bar] Toggle binding and mouse reveal. [controls] The toggle is
        // the rebindable "Abrir/fechar barra de menu" action (default F10 and
        // Esc, controller Guide/Home). It works even with a menu open and is
        // swallowed so it never reaches ImGui or the game.
        if (b->overlay_draw && !runtime_modal_open(b)) {
            if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
                bool toggle_key = false;
                for (const auto& k : b->bindings.key[kActToggleMenu])
                    if (k.bound() && k.scancode == e.key.keysym.scancode &&
                        (e.type == SDL_KEYUP || key_event_matches(k, e.key)))
                        toggle_key = true;
                if (toggle_key) {
                    if (e.type == SDL_KEYDOWN && e.key.repeat == 0)
                        toggle_menu(b, SDL_GetScancodeName(e.key.keysym.scancode));
                    continue;
                }
            } else if ((e.type == SDL_CONTROLLERBUTTONDOWN ||
                        e.type == SDL_CONTROLLERBUTTONUP) &&
                       b->controller && e.cbutton.which == b->controller_id) {
                bool toggle_pad = false;
                for (const int code : b->bindings.pad[kActToggleMenu])
                    if (pad_resolve(code, pad_style_of(b->controller)) ==
                        e.cbutton.button) toggle_pad = true;
                if (toggle_pad) {
                    if (e.type == SDL_CONTROLLERBUTTONDOWN)
                        toggle_menu(b, SDL_GameControllerGetStringForButton(
                            static_cast<SDL_GameControllerButton>(e.cbutton.button)));
                    continue;
                }
            }
            // [window] Fullscreen: a press on the bar's free span that then
            // moves turns the window windowed under the cursor and hands the
            // move to the system (the user: "caso eu clique e arraste essa
            // barra ... ele ja vira automaticamente modo janela").
            // [window] Windowed: a press on the free span moves the window
            // (the port moves it every frame: the game runs meanwhile); a
            // double click maximizes / restores.
            if (b->fullscreen == 0 && titlebar_active(b) && e.type == SDL_MOUSEBUTTONDOWN &&
                e.button.button == SDL_BUTTON_LEFT && !b->imgui_popup_open) {
                int mx = 0, my = 0;
                SDL_GetMouseState(&mx, &my);
                if (my < b->title_h && static_cast<float>(mx) >= b->drag_x0 &&
                    static_cast<float>(mx) < b->drag_x1) {
                    if (e.button.clicks >= 2) {
                        if (SDL_GetWindowFlags(b->window) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(b->window);
                        else SDL_MaximizeWindow(b->window);
                        b->win_drag = false;
                    } else {
                        int gx = 0, gy = 0, wx = 0, wy = 0;
                        SDL_GetGlobalMouseState(&gx, &gy);
                        if (SDL_GetWindowFlags(b->window) & SDL_WINDOW_MAXIMIZED) {
                            // restored under the cursor, at the same place along the bar
                            int mw = 0, mh = 0;
                            SDL_GetWindowSize(b->window, &mw, &mh);
                            const float frac = mw > 0 ? static_cast<float>(mx) / mw : 0.5f;
                            SDL_RestoreWindow(b->window);
                            int w = 0, h = 0;
                            SDL_GetWindowSize(b->window, &w, &h);
                            b->win_drag_dx = static_cast<int>(frac * w);
                            b->win_drag_dy = my;
                        } else {
                            SDL_GetWindowPosition(b->window, &wx, &wy);
                            b->win_drag_dx = gx - wx;
                            b->win_drag_dy = gy - wy;
                        }
                        b->win_drag = true;
                    }
                    continue;
                }
            }
            if (b->fullscreen != 0 && b->titlebar_on) {
                int mx = 0, my = 0;
                const Uint32 held = SDL_GetMouseState(&mx, &my);
                if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT &&
                    bar_shown_now(b) && !b->imgui_popup_open &&
                    static_cast<float>(my) < b->bar_height_px &&
                    static_cast<float>(mx) >= b->drag_x0 && static_cast<float>(mx) < b->drag_x1) {
                    b->fs_drag_armed = true;
                    b->fs_drag_x = mx;
                    b->fs_drag_y = my;
                } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT) {
                    b->fs_drag_armed = false;
                } else if (e.type == SDL_MOUSEMOTION && b->fs_drag_armed &&
                           (held & SDL_BUTTON_LMASK) &&
                           std::abs(mx - b->fs_drag_x) + std::abs(my - b->fs_drag_y) >= 6) {
                    b->fs_drag_armed = false;
                    int fw = 0, fh = 0;
                    SDL_GetWindowSize(b->window, &fw, &fh);
                    const float frac = fw > 0 ? static_cast<float>(b->fs_drag_x) / fw : 0.5f;
                    int gx = 0, gy = 0;
                    SDL_GetGlobalMouseState(&gx, &gy);
                    set_fullscreen_mode(b, 0);
                    int w = 0, h = 0;
                    SDL_GetWindowSize(b->window, &w, &h);
                    b->win_drag_dx = static_cast<int>(frac * w);
                    b->win_drag_dy = std::max(1, b->title_h) / 2;
                    SDL_SetWindowPosition(b->window, gx - b->win_drag_dx, gy - b->win_drag_dy);
                    b->win_drag = true;   // followed every frame (pump)
                    std::fprintf(stderr, "[window] fullscreen bar dragged: windowed %dx%d\n", w, h);
                    continue;
                }
            }
            if (e.type == SDL_MOUSEMOTION) {
                int mx = 0, my = 0;
                SDL_GetMouseState(&mx, &my);
                const float edge = 3.0f * b->ui_scale;
                if (static_cast<float>(my) <= edge) {
                    b->bar_auto = true;
                } else if (b->bar_auto && !b->bar_pinned && !b->imgui_popup_open &&
                           static_cast<float>(my) >
                               b->bar_height_px + 24.0f * b->ui_scale) {
                    b->bar_auto = false;
                }
            } else if (e.type == SDL_WINDOWEVENT &&
                       e.window.event == SDL_WINDOWEVENT_LEAVE &&
                       b->bar_auto && !b->imgui_popup_open) {
                b->bar_auto = false;
            }
        }
        if (b->runtime_imgui_ready) {
            ImGui::SetCurrentContext(b->runtime_imgui_context);
            SDL_Event imgui_event = e;
            if (imgui_event.type == SDL_MOUSEMOTION) {
                // With an SDL logical size (faithful 240x160 path) SDL rewrites
                // event coordinates into logical units, but ImGui draws in
                // window pixels with the logical size cleared. Feed it the
                // real window position instead.
                int lw = 0, lh = 0;
                SDL_RenderGetLogicalSize(b->renderer, &lw, &lh);
                if (lw > 0 && lh > 0) {
                    int mx = 0, my = 0;
                    SDL_GetMouseState(&mx, &my);
                    imgui_event.motion.x = mx;
                    imgui_event.motion.y = my;
                }
            }
            ImGui_ImplSDL2_ProcessEvent(&imgui_event);
        }
        // The overlay owns keyboard/controller input while a menu is open,
        // the bar has keyboard/gamepad focus, or an overlay window (controls,
        // help) is open; the mouse while it hovers the overlay.
        if ((bar_shown_now(b) || b->overlay_modal) && !runtime_modal_open(b)) {
            const bool key_event = e.type == SDL_KEYDOWN || e.type == SDL_KEYUP ||
                                   e.type == SDL_TEXTINPUT;
            const bool pad_event = e.type == SDL_CONTROLLERBUTTONDOWN ||
                                   e.type == SDL_CONTROLLERBUTTONUP ||
                                   e.type == SDL_CONTROLLERAXISMOTION;
            if ((key_event || pad_event) &&
                (b->imgui_popup_open || b->imgui_want_kb || b->overlay_modal ||
                 b->bar_pinned))
                continue;
            if (mouse_event && b->imgui_want_mouse) continue;
        }
        if (runtime_ui_event(b->runtime_ui, e)) continue;
#endif
        if (e.type == SDL_QUIT) {
            ev.quit = true;
        } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
            if (!b->controller) {
                open_game_controller(b, e.cdevice.which);
                std::memset(b->pad_axis_prev, 0, sizeof(b->pad_axis_prev));
            } else {
                open_extra_pad(b, e.cdevice.which);   // [controls] listed, switchable
            }
        } else if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
            if (b->controller &&
                e.cdevice.which == b->controller_id) {
                close_game_controller(b);
                // [controls] Another connected controller takes over.
                if (!b->extra_pads.empty()) {
                    const SDL_JoystickID next = pad_instance(b->extra_pads.front());
                    make_pad_active(b, next);
                } else {
                    open_first_game_controller(b);
                }
                std::memset(b->pad_axis_prev, 0, sizeof(b->pad_axis_prev));
                b->analog_sector = -1;
            } else {
                for (auto it = b->extra_pads.begin(); it != b->extra_pads.end(); ++it) {
                    if (pad_instance(*it) == e.cdevice.which) {
                        SDL_GameControllerClose(*it);
                        b->extra_pads.erase(it);
                        break;
                    }
                }
            }
        } else if (e.type == SDL_WINDOWEVENT &&
                   e.window.event == SDL_WINDOWEVENT_CLOSE) {
            ev.quit = true;
        } else if (e.type == SDL_FINGERDOWN ||
                   e.type == SDL_FINGERMOTION ||
                   e.type == SDL_FINGERUP) {
            if (!b->touch_controls) continue;
#if defined(GBARECOMP_RUNTIME_UI)
            if (b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui)) {
                if (e.type == SDL_FINGERUP) {
                    if (auto* touch = find_touch(b, e.tfinger.fingerId))
                        *touch = {};
                }
                continue;
            }
#endif
            if (e.type == SDL_FINGERDOWN) {
                if (auto* touch = allocate_touch(b, e.tfinger.fingerId)) {
                    touch->x = touch->start_x = e.tfinger.x;
                    touch->y = touch->start_y = e.tfinger.y;
                    touch->started_at = SDL_GetTicks();
                    touch->buttons = touch_buttons_at(touch->x, touch->y);
                    touch->long_press_candidate = touch->buttons == 0;
                }
            } else if (auto* touch = find_touch(b, e.tfinger.fingerId)) {
                touch->x = e.tfinger.x;
                touch->y = e.tfinger.y;
                touch->buttons = touch_buttons_at(touch->x, touch->y);
                const float dx = touch->x - touch->start_x;
                const float dy = touch->y - touch->start_y;
                if (touch->buttons != 0 || dx * dx + dy * dy > 0.000625f)
                    touch->long_press_candidate = false;
                if (e.type == SDL_FINGERUP) *touch = {};
            }
        } else if (e.type == SDL_KEYDOWN && e.key.repeat == 0) {
            // Edge-triggered hotkeys (ignore key-repeat).
            SDL_Keycode sym = e.key.keysym.sym;
            Uint16 mods = e.key.keysym.mod;
#if defined(GBARECOMP_RUNTIME_UI)
            const bool esc_quits = !b->overlay_draw;
#else
            const bool esc_quits = true;
#endif
            if (sym == SDLK_ESCAPE && esc_quits) {
                // Only builds/runs without the menu bar: there Esc still
                // quits, as it always did. With the bar, Esc is the
                // toggle-menu binding (handled above).
                ev.quit = true;
            }
            // [controls] Rebindable hotkeys (keybinds.ini [hotkeys]).
            for (int a = kActGbaCount; a < kActCount; ++a) {
                for (const auto& k : b->bindings.key[a])
                    if (key_event_matches(k, e.key)) { fire(a); break; }
            }
            // Legacy config.ini [KeyMap] rows the binding set does not own.
            for (int h = 0; h < HK_COUNT; ++h) {
                const HotkeyBind& hb = b->hotkeys[h];
                if (hotkey_owned_by_bindings(h) || hb.key == SDLK_UNKNOWN ||
                    hb.key != sym || !hotkey_mods_ok(hb, mods))
                    continue;
                switch (h) {
                    case HK_WINDOW_BIGGER:  ev.window_bigger = true;     break;
                    case HK_WINDOW_SMALLER: ev.window_smaller = true;    break;
                    case HK_VOLUME_UP:      ev.volume_up = true;         break;
                    case HK_VOLUME_DOWN:    ev.volume_down = true;       break;
                    case HK_SOLAR_BRIGHTER: ev.solar_brighter = true;    break;
                    case HK_SOLAR_DIMMER:   ev.solar_dimmer = true;      break;
                    case HK_SOLAR_LIVE:     ev.solar_live = true;        break;
                    default: break;
                }
            }
        } else if (e.type == SDL_CONTROLLERBUTTONDOWN && b->controller &&
                   e.cbutton.which == b->controller_id) {
            // [controls] Controller hotkeys bound to buttons (axis
            // directions are edge-detected after the loop).
            for (int a = kActGbaCount; a < kActCount; ++a) {
                if (a == kActToggleMenu) continue;
                for (const int code : b->bindings.pad[a])
                    if (pad_resolve(code, pad_style_of(b->controller)) ==
                        e.cbutton.button) { fire(a); break; }
            }
        }
    }

#if defined(GBARECOMP_RUNTIME_UI)
    // [controls] A stationary long press opens the menu bar (the settings
    // modal it used to open no longer exists).
    if (b->touch_controls && b->overlay_draw && !b->bar_pinned &&
        !b->overlay_modal) {
        const Uint32 now = SDL_GetTicks();
        for (auto& touch : b->touches) {
            if (!touch.active || !touch.long_press_candidate ||
                now - touch.started_at < 650) {
                continue;
            }
            int active_fingers = 0;
            for (const auto& active_touch : b->touches)
                if (active_touch.active) ++active_fingers;
            toggle_menu(b, "toque longo");
            b->runtime_ui_suppressed_touch_releases =
                std::max(1, active_fingers);
            b->runtime_ui_suppress_touch_until = 0;
            if (b->runtime_imgui_ready) {
                ImGui::SetCurrentContext(b->runtime_imgui_context);
                ImGui::GetIO().ClearInputMouse();
            }
            clear_touches(b);
            break;
        }
    }
#endif

    // [controls] Capture timeout, and the release wait that keeps menu
    // navigation off until the bound key/button is let go.
    if (b->capture_mode && SDL_TICKS_PASSED(SDL_GetTicks(), b->capture_deadline))
        finish_capture(b, 2);
    if (b->capture_wait_release && !b->capture_mode && all_inputs_released(b))
        b->capture_wait_release = false;

    // Build the GBA KEYINPUT value from the binding set: two keyboard slots
    // and two controller slots per button, plus the analog stick. Keyboard
    // and controller are additive so either can be used at any time.
    const Uint8* ks = SDL_GetKeyboardState(nullptr);
    const unsigned held_mods = held_mod_bits(SDL_GetModState());
    const bool pad_ok = b->controller && SDL_GameControllerGetAttached(b->controller);
    auto key_down = [&](const KeyBinding& k) {
        return k.bound() && k.scancode < SDL_NUM_SCANCODES && ks[k.scancode];
    };
    // A GBA key that is also the key of a modifier hotkey being pressed right
    // now (default: Start = Enter and Tela cheia = Alt+Enter) stays released
    // in-game, so the hotkey does not also press the game button.
    auto masked_by_hotkey = [&](int scancode) {
        for (int a = kActGbaCount; a < kActCount; ++a)
            for (const auto& hk : b->bindings.key[a])
                if (hk.bound() && hk.mods && hk.scancode == scancode &&
                    key_mods_match(hk, held_mods))
                    return true;
        return false;
    };
    uint16_t keys = 0x03FFu;  // all released
    for (int a = 0; a < kActGbaCount; ++a) {
        bool down = false;
        for (const auto& k : b->bindings.key[a])
            if (key_down(k) && !masked_by_hotkey(k.scancode)) down = true;
        if (pad_ok)
            for (const int code : b->bindings.pad[a])
                if (pad_code_down(b->controller, code)) down = true;
        if (down) keys &= static_cast<uint16_t>(~(1u << a));
    }
    if (pad_ok && b->bindings.analog_move) {
        int sector = -1;
        const uint16_t dirs = analog_dirs_from(
            stick_axis(b->controller, SDL_CONTROLLER_AXIS_LEFTX),
            stick_axis(b->controller, SDL_CONTROLLER_AXIS_LEFTY),
            b->bindings.analog_deadzone, b->analog_sector, &sector);
        b->analog_sector = sector;
        keys &= static_cast<uint16_t>(~dirs);
    } else {
        b->analog_sector = -1;
    }
    if (b->touch_controls) {
        const uint16_t touch_buttons = active_touch_buttons(b);
        keys &= static_cast<uint16_t>(~touch_buttons);
    }
    ev.keyinput = keys;
    ev.button_code = button_code_step(b, static_cast<uint16_t>(~keys & 0x03FFu));
    bool ui_owns_input = false;
#if defined(GBARECOMP_RUNTIME_UI)
    // [menu-bar] Release every game button while the overlay (or the settings
    // modal) owns input, and keep each button that was held during that time
    // released until it is physically let go: the Enter/pad-A press that
    // activates "Voltar ao jogo" hides the bar on the same press, and must
    // not arrive in the game as Start/A afterwards.
    ui_owns_input =
        (b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui)) ||
        overlay_captures(b);
    {
        const uint16_t held = static_cast<uint16_t>(~keys & 0x03FFu);
        if (ui_owns_input) {
            b->input_block_mask = static_cast<uint16_t>(b->input_block_mask | held);
            ev.keyinput = 0x03FFu;
        } else {
            b->input_block_mask = static_cast<uint16_t>(b->input_block_mask & held);
            ev.keyinput = static_cast<uint16_t>(keys | b->input_block_mask);
        }
    }
#endif

    int mouse_x = 0;
    int mouse_y = 0;
    const Uint32 mouse_buttons = SDL_GetRelativeMouseState(&mouse_x, &mouse_y);
    ev.mouse_gyro_active =
        !b->touch_controls && (mouse_buttons & SDL_BUTTON_LMASK) != 0;
    ev.gyro_delta_x = ev.mouse_gyro_active ? mouse_x : 0;
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (b->device_gyro) {
#if defined(__ANDROID__)
        // SDL normally updates sensors from SDL_PumpEvents(), but Android's
        // native sensor queue can remain unread after an Activity transition
        // even though SDL_SensorOpen() succeeded and SensorService registered
        // the client. Poll the sensor backend at the point of use so the value
        // below cannot depend on unrelated window/touch event traffic.
        SDL_SensorUpdate();
#endif
        float rate[3] = {};
        if (SDL_SensorGetData(b->device_gyro, rate, 3) == 0) {
            constexpr float kDeviceDriftDeadzone = 0.025f;
            ev.gyro_rate_z =
                std::abs(rate[2]) >= kDeviceDriftDeadzone ? rate[2] : 0.0f;
            if (ev.gyro_rate_z != 0.0f &&
                !b->device_gyro_motion_logged) {
                std::fprintf(stderr,
                             "host_window: device gyro input active "
                             "z=%.3f rad/s\n",
                             static_cast<double>(ev.gyro_rate_z));
                std::fflush(stderr);
                b->device_gyro_motion_logged = true;
            }
        }
    }
    if (b->controller && b->controller_gyro) {
        float rate[3] = {};
        if (SDL_GameControllerGetSensorData(
                b->controller, SDL_SENSOR_GYRO, rate, 3) == 0) {
            // SDL reports radians/second. Z is rotation around the controller
            // face normal: the steering-wheel-like twist WarioWare expects.
            constexpr float kDriftDeadzone = 0.035f;
            ev.gyro_rate_z =
                std::abs(rate[2]) >= kDriftDeadzone ? rate[2] : 0.0f;
        }
    }
#endif

    // [controls] Edge actions bound to an axis direction or trigger fire on
    // the threshold crossing (button bindings are event-driven above). The
    // toggle-menu action works even while the overlay owns input; nothing
    // fires during a capture or before its release.
    {
        const bool capturing = b->capture_mode != 0 || b->capture_wait_release;
        for (int a = kActGbaCount; a < kActCount; ++a) {
            for (int s = 0; s < kBindSlots; ++s) {
                const int code = b->bindings.pad[a][s];
                const bool down = pad_ok && code >= kPadAxisBase &&
                                  pad_code_down(b->controller, code);
                if (down && !b->pad_axis_prev[a][s] && !capturing &&
                    (!ui_owns_input || a == kActToggleMenu))
                    fire(a);
                b->pad_axis_prev[a][s] = down;
            }
        }
    }
    return ev;
}

}  // namespace gbarecomp

#else  // !GBARECOMP_HAVE_SDL2 — stub backend

namespace gbarecomp {

HostWindow::HostWindow()  = default;
HostWindow::~HostWindow() = default;

bool HostWindow::is_available() { return false; }

bool HostWindow::open(int /*scale*/, int /*base_w*/, int /*base_h*/,
                      const char* /*title*/, const char* /*screen*/,
                      bool /*linear_filter*/, bool /*sharp_filter*/,
                      bool /*resize_driven_view*/,
                      bool /*freely_resizable_window*/) {
    std::fprintf(stderr,
                 "host_window: built without SDL2; --window unavailable\n");
    return false;
}

void HostWindow::close() { open_ = false; }

void HostWindow::set_hd_screens(HdScreenSet* /*set*/, const HdScreenPresent* /*state*/,
                                const bool* /*enabled*/) {}
bool HostWindow::request_window_capture(const char* /*bmp_path*/) { return false; }

bool HostWindow::set_surface_size(int /*base_w*/, int /*base_h*/) {
    return false;
}

bool HostWindow::drawable_size(int* /*width*/, int* /*height*/) const {
    return false;
}

void HostWindow::present(const uint8_t* /*rgb888*/) {}
std::vector<HostWindow::ControllerEntry> HostWindow::controllers() const { return {}; }
bool HostWindow::select_controller(int /*id*/) { return false; }
void HostWindow::set_controller_auto_switch(bool /*on*/) {}
bool HostWindow::controller_auto_switch() const { return false; }
void HostWindow::set_integer_scaling(bool /*on*/) {}
void HostWindow::set_overlay_stick_scroll(bool /*on*/) {}
bool HostWindow::integer_scaling() const { return false; }
void HostWindow::set_screen_effect(int /*effect*/) {}
int HostWindow::screen_effect() const { return 0; }

void HostWindow::load_input_config(const char* /*dir*/) {}
const InputBindingSet& HostWindow::input_bindings() const {
    static const InputBindingSet kEmpty;
    return kEmpty;
}
void HostWindow::set_input_bindings(const InputBindingSet& /*set*/) {}
bool HostWindow::save_input_bindings() { return false; }
void HostWindow::set_button_code(const std::uint8_t* /*keyinput_bits*/, std::size_t /*count*/) {}
bool HostWindow::controller_connected() const { return false; }
std::string HostWindow::controller_name() const { return {}; }
int HostWindow::controller_style() const { return 0; }
void HostWindow::controller_left_stick(float* x, float* y, uint16_t* dirs) const {
    if (x) *x = 0.0f;
    if (y) *y = 0.0f;
    if (dirs) *dirs = 0;
}
void HostWindow::controller_right_stick(float* x, float* y) const {
    if (x) *x = 0.0f;
    if (y) *y = 0.0f;
}
void HostWindow::begin_binding_capture(bool /*pad*/, bool /*allow_mods*/) {}
void HostWindow::cancel_binding_capture() {}
bool HostWindow::binding_capture_active() const { return false; }
int HostWindow::take_binding_capture(KeyBinding* /*key*/, int* /*pad_code*/) { return 0; }
float HostWindow::binding_capture_seconds_left() const { return 0.0f; }
void HostWindow::set_fullscreen(int /*mode*/) {}
int  HostWindow::fullscreen() const { return 0; }
void HostWindow::adjust_scale(int /*delta*/) {}
void HostWindow::set_volume(int /*pct*/) {}
int  HostWindow::volume() const { return 100; }
int  HostWindow::window_scale() const { return 1; }
void HostWindow::set_linear_filter(bool /*enabled*/) {}
bool HostWindow::linear_filter() const { return false; }
void HostWindow::set_audio_enabled(bool /*enabled*/) {}
bool HostWindow::audio_enabled() const { return false; }
void HostWindow::set_resize_driven_view(bool /*enabled*/) {}
#if defined(GBARECOMP_RUNTIME_UI)
void HostWindow::set_runtime_ui(RecompRuntimeUi* /*ui*/) {}
void HostWindow::set_imgui_overlay(OverlayDrawFn /*draw*/, void* /*ctx*/) {}
void HostWindow::set_overlay_needs_frames(bool /*on*/) {}
void HostWindow::set_menu_bar_visible(bool /*visible*/) {}
bool HostWindow::menu_bar_visible() const { return false; }
bool HostWindow::menu_bar_shown() const { return false; }
bool HostWindow::title_bar_active() const { return false; }
void HostWindow::set_title_drag_span(float /*x0*/, float /*x1*/) {}
bool HostWindow::minimized() const { return false; }
void HostWindow::minimize_window() {}
void HostWindow::toggle_maximize_window() {}
bool HostWindow::window_maximized() const { return false; }
void HostWindow::request_close() {}
const char* HostWindow::window_title() const { return ""; }
bool HostWindow::take_menu_focus_request() { return false; }
bool HostWindow::overlay_capturing_input() const { return false; }
bool HostWindow::overlay_popup_open() const { return false; }
bool HostWindow::runtime_menu_open() const { return false; }
void HostWindow::set_overlay_modal(bool /*on*/) {}
bool HostWindow::take_overlay_close_request() { return false; }
void HostWindow::toggle_menu_bar() {}
bool HostWindow::load_ui_font(const char* /*ttf_path*/, float /*pixel_size*/) { return false; }
bool HostWindow::load_ui_pixel_font(int /*pixel_em*/, UiPixelGlyphFn /*glyph*/) { return false; }
float HostWindow::ui_scale() const { return 1.0f; }
const char* HostWindow::menu_toggle_key_name() { return "F10"; }
#endif
float HostWindow::measured_fps() const { return 0.0f; }
void HostWindow::set_view_crop(int /*crop_w*/, int /*crop_h*/) {}
void HostWindow::set_window_reference_size(int /*ref_w*/, int /*ref_h*/) {}
bool HostWindow::set_screen_kind(int /*kind*/) { return false; }
int  HostWindow::screen_kind() const { return 0; }
bool HostWindow::set_vsync(bool /*on*/) { return false; }
bool HostWindow::vsync() const { return false; }
long long HostWindow::take_present_wait_ns() { return 0; }
bool HostWindow::vsync_supported() const { return false; }
void HostWindow::set_muted(bool /*muted*/) {}
bool HostWindow::muted() const { return false; }
void HostWindow::set_fps_readout(bool /*on*/) {}
bool HostWindow::fps_readout() const { return false; }

void HostWindow::push_audio_samples(const int16_t* /*samples*/,
                                    std::size_t /*count*/) {}
bool HostWindow::display_timing(long long*, long long*, long long*) const { return false; }
long long HostWindow::qpc_now() { return 0; }
void HostWindow::set_audio_rate_scale(double) {}
bool HostWindow::audio_rate_scalable() const { return true; }

void HostWindow::service_events() {}

HostWindow::Events HostWindow::pump() {
    Events ev{};
    ev.quit = true;
    return ev;
}

}  // namespace gbarecomp

#endif  // GBARECOMP_HAVE_SDL2
