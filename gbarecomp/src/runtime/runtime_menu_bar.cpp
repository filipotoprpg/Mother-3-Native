// runtime_menu_bar.cpp — see runtime_menu_bar.h.

#include "runtime_menu_bar.h"

#if defined(GBARECOMP_RUNTIME_UI)

#include "host_window.h"
#include "ini_section.h"
#include "input_bindings.h"
#include "recomp_runtime_ui.h"   // RecompRuntimeUiItem (game-contributed items)
#include "runtime.h"
#include "ui_text.h"
#include "ui_wrap.h"
#include "view_config.h"

#include "imgui.h"
#include "imgui_internal.h"  // menu-layer nav focus for the keyboard toggle

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <utility>
#include <vector>

namespace gbarecomp {
namespace {

double now_s() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

constexpr const char* kScreenTokens[5] = {"raw", "unlit", "frontlit",
                                          "backlit", "classic"};
constexpr const char* kScreenLabels[5] = {
    "Cores puras",
    "GBA original (tela sem luz)",
    "GBA SP (luz frontal)",
    "GBA SP (luz de fundo)",
    "Clássico",
};
constexpr const char* kAspectTokens[kViewAspectCount] = {
    "original", "16:9", "21:9", "32:9", "fit"};
constexpr const char* kAspectLabels[kViewAspectCount] = {
    "Original (3:2)", "16:9", "21:9", "32:9", "Ajustar à janela"};
// (round 19, the user) a note beside each aspect: the original, the
// recommended one, a warning on the wider ones
constexpr const char* kAspectNotes[kViewAspectCount] = {
    "Original", "Recomendado", "Pode causar falhas visuais", "Pode causar falhas visuais",
    "Pode causar falhas visuais"};
// The zoom's three stops (round 19, the user: no free slider): the original
// picture, the recommended 0.74x (216 rows: 5 screen pixels per game pixel on
// a 1080p screen) and the farthest with whole pixels at 1080p, 0.5926x (270
// rows, 4 per pixel; 0.50x would be 320 rows, 3.375).
constexpr float kZoomStops[3] = {1.0f, 0.74f, 0.5926f};
constexpr const char* kZoomNames[3] = {"Original", "Recomendado", "Distante"};

// config.ini helpers: ini_section.h (shared with games and tested).
bool parse_bool(const std::string& v, bool fallback) { return ini_parse_bool(v, fallback); }

std::string fmt_float(float v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(v));
    return buf;
}

void help_marker(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
        ui_text(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

}  // namespace

void RuntimeMenuBar::attach(HostWindow& window, MenuBarHooks hooks) {
    win_ = &window;
    hooks_ = std::move(hooks);
    boot_time_ = now_s();
    bool font_ok = hooks_.font_pixel_glyph && hooks_.font_pixel_em > 0 &&
                   win_->load_ui_pixel_font(hooks_.font_pixel_em, hooks_.font_pixel_glyph,
                                             hooks_.font_characters ? hooks_.font_characters() : std::string(),
                                             hooks_.font_pixel_scale);
    if (!font_ok && !hooks_.font_path.empty())
        font_ok = win_->load_ui_font(hooks_.font_path.c_str(), 17.0f);
    if (!font_ok)
        std::fprintf(stderr, "[menu-bar] font '%s' unavailable; using ImGui's "
                     "built-in font (Latin-1)\n", hooks_.font_path.c_str());
    win_->set_imgui_overlay(&RuntimeMenuBar::draw_thunk, this);
    attached_ = true;
    toast(open_hint(), 6.0f);
    std::fprintf(stderr, "[menu-bar] attached toggle=%s pad=%s config=%s\n",
                 input_action_key_summary(win_->input_bindings(), kActToggleMenu).c_str(),
                 pad_binding_token(win_->input_bindings().pad[kActToggleMenu][0]).c_str(),
                 hooks_.config_path.c_str());
}

std::string RuntimeMenuBar::open_hint() const {
    const InputBindingSet& set = win_->input_bindings();
    const std::string keys = input_action_key_summary(set, kActToggleMenu, tr(" ou "));
    const std::string pad = win_->controller_connected()
        ? input_action_pad_summary(set, kActToggleMenu, win_->controller_style(), tr(" ou "))
        : std::string();
    if (keys.empty() && pad.empty())
        return tr("Leve o mouse ao topo da janela para abrir o menu");
    if (keys.empty()) return tr_fill("Pressione {0} no controle para abrir o menu", {pad});
    if (pad.empty()) return tr_fill("Pressione {0} para abrir o menu", {keys});
    return tr_fill("Pressione {0}, ou {1} no controle, para abrir o menu", {keys, pad});
}

std::string RuntimeMenuBar::shortcut(int action) const {
    return input_action_key_summary(win_->input_bindings(), action, " / ");
}

void RuntimeMenuBar::draw_button_code(float wrap_w) const {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float fs = ImGui::GetFontSize();
    const float side = std::floor(fs * 1.6f), gap = std::floor(fs * 0.3f);
    const float line = std::max(1.0f, std::round(fs / 13.0f));
    const ImU32 edge = ImGui::GetColorU32(ImGuiCol_TextDisabled), ink = ImGui::GetColorU32(ImGuiCol_Text);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    float x = 0.0f, y = 0.0f, right = 0.0f;
    for (std::size_t i = 0; i < hooks_.button_code_length; ++i) {
        const int a = hooks_.button_code[i];   // (an InputAction: the KEYINPUT bit)
        const bool arrow = a >= kActRight && a <= kActDown;
        const char* name = arrow ? "" : input_action_button_name(a);
        const ImVec2 ts = ImGui::CalcTextSize(name);
        const float w = std::max(side, std::ceil(ts.x) + 2.0f * gap);
        if (x > 0.0f && x + w > wrap_w) { x = 0.0f; y += side + gap; }
        const ImVec2 p0(std::floor(at.x + x), std::floor(at.y + y)), p1(p0.x + w, p0.y + side);
        dl->AddRect(p0, p1, edge, 0.0f, 0, line);
        const ImVec2 c((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
        const float r = std::floor(fs * 0.36f);
        if (!arrow) dl->AddText(ImVec2(std::round(c.x - ts.x * 0.5f), std::round(c.y - ts.y * 0.5f)), ink, name);
        else if (a == kActUp) dl->AddTriangleFilled(ImVec2(c.x - r, c.y + r * 0.7f), ImVec2(c.x, c.y - r * 0.9f), ImVec2(c.x + r, c.y + r * 0.7f), ink);
        else if (a == kActDown) dl->AddTriangleFilled(ImVec2(c.x - r, c.y - r * 0.7f), ImVec2(c.x + r, c.y - r * 0.7f), ImVec2(c.x, c.y + r * 0.9f), ink);
        else if (a == kActLeft) dl->AddTriangleFilled(ImVec2(c.x + r * 0.7f, c.y - r), ImVec2(c.x + r * 0.7f, c.y + r), ImVec2(c.x - r * 0.9f, c.y), ink);
        else dl->AddTriangleFilled(ImVec2(c.x - r * 0.7f, c.y - r), ImVec2(c.x + r * 0.9f, c.y), ImVec2(c.x - r * 0.7f, c.y + r), ink);
        x += w + gap;
        right = std::max(right, x - gap);
    }
    ImGui::Dummy(ImVec2(right, y + side));
    // Which key (and, when it is printed differently, which button) each
    // letter of the code is, from the live bindings.
    const InputBindingSet& set = win_->input_bindings();
    std::string keys, pads;
    for (int a = kActGbaCount - 1; a >= 0; --a) {
        if (a >= kActRight && a <= kActDown) continue;
        bool used = false;
        for (std::size_t i = 0; i < hooks_.button_code_length; ++i) used = used || hooks_.button_code[i] == a;
        if (!used) continue;
        const std::string name = input_action_button_name(a);
        if (const std::string k = input_action_key_summary(set, a, tr(" ou ")); !k.empty())
            keys += (keys.empty() ? "" : ", ") + name + " = " + k;
        if (!win_->controller_connected()) continue;
        if (const std::string p = input_action_pad_summary(set, a, win_->controller_style(), tr(" ou ")); !p.empty() && p != name)
            pads += (pads.empty() ? "" : ", ") + name + " = " + p;
    }
    if (!pads.empty()) ImGui::TextDisabled(tr("No seu controle: %s."), pads.c_str());
    if (!keys.empty()) ImGui::TextDisabled(tr("No teclado: setas, %s."), keys.c_str());
}

void RuntimeMenuBar::load_settings() {
    if (!attached_) return;
    const auto kv = ini_read_section(hooks_.config_path, "Enhancements");
    auto get = [&](const char* k) -> std::string {
        auto it = kv.find(k);
        return it == kv.end() ? std::string() : it->second;
    };
    const std::string aspect = get("aspect");
    for (int i = 0; i < kViewAspectCount; ++i)
        if (aspect == kAspectTokens[i]) aspect_ = i;
    if (const std::string z = get("zoom"); !z.empty()) {
        const float v = std::strtof(z.c_str(), nullptr);
        if (std::isfinite(v))
            zoom_ = std::clamp(v, static_cast<float>(kViewZoomMin),
                               static_cast<float>(kViewZoomMax));
    }
    pause_on_menu_ = parse_bool(get("pause_on_menu"), true);
    if (const std::string m = get("mute"); !m.empty()) win_->set_muted(parse_bool(m, false));
    if (const std::string f = get("show_fps"); !f.empty())
        win_->set_fps_readout(parse_bool(f, false));
    if (parse_bool(get("vsync"), false) && win_->vsync_supported())
        win_->set_vsync(true);
    win_->set_smooth_motion(parse_bool(get("smooth_motion"), true));
    if (const std::string v = get("integer_scale"); !v.empty()) win_->set_integer_scaling(parse_bool(v, false));
    if (const std::string v = get("screen_effect"); !v.empty())
        win_->set_screen_effect(v == "crt" ? 1 : v == "lcd" ? 2 : 0);
    if (const std::string v = get("controller_auto"); !v.empty())
        win_->set_controller_auto_switch(parse_bool(v, true));
    preferred_pad_ = get("controller");
    if (!preferred_pad_.empty())
        for (const auto& p : win_->controllers())
            if (!p.active && p.name == preferred_pad_) { win_->select_controller(p.id); break; }
    if (hooks_.hd_screens_enabled && !hooks_.hd_screens_key.empty()) {
        *hooks_.hd_screens_enabled = parse_bool(get(hooks_.hd_screens_key.c_str()), true);
        std::fprintf(stderr, "[menu-bar] [Enhancements] %s=%d (%d image(s) in %s)\n",
                     hooks_.hd_screens_key.c_str(), *hooks_.hd_screens_enabled ? 1 : 0,
                     hooks_.hd_screens_images, hooks_.hd_screens_folder.c_str());
    }
    // Persisted BOOL game items (RunOptions::ui_extra_persist_keys).
    if (hooks_.extra_set) {
        for (const auto& pk : persisted_extras()) {
            const std::string v = get(pk.second);
            if (v.empty()) continue;
            hooks_.extra_set(pk.first, parse_bool(v, false) ? 1 : 0);
            std::fprintf(stderr, "[menu-bar] [Enhancements] %s=%d (game item %s)\n",
                         pk.second, parse_bool(v, false) ? 1 : 0, pk.first);
        }
    }
    if (aspect_ != kViewAspectNative || zoom_ != 1.0f) apply_view();
    std::fprintf(stderr,
                 "[menu-bar] [Enhancements] aspect=%s zoom=%.2f pause_on_menu=%d "
                 "mute=%d show_fps=%d vsync=%d\n",
                 kAspectTokens[aspect_], static_cast<double>(zoom_),
                 pause_on_menu_ ? 1 : 0, win_->muted() ? 1 : 0,
                 win_->fps_readout() ? 1 : 0, win_->vsync() ? 1 : 0);
}

void RuntimeMenuBar::apply_view() {
    runtime_request_view(aspect_, zoom_);
}

void RuntimeMenuBar::mark_dirty(unsigned keys) {
    changed_keys_ |= keys;
    dirty_ = true;
    dirty_since_ = now_s();
    std::fprintf(stderr,
                 "[menu-bar] changed: scale=%d fullscreen=%d volume=%d mute=%d "
                 "linear=%d screen=%d vsync=%d fps=%d aspect=%s zoom=%.2f "
                 "pause_on_menu=%d\n",
                 win_->window_scale(), win_->fullscreen(), win_->volume(),
                 win_->muted() ? 1 : 0, win_->linear_filter() ? 1 : 0,
                 win_->screen_kind(), win_->vsync() ? 1 : 0,
                 win_->fps_readout() ? 1 : 0,
                 kAspectTokens[std::clamp(aspect_, 0, kViewAspectCount - 1)],
                 static_cast<double>(zoom_),
                 pause_on_menu_ ? 1 : 0);
}

void RuntimeMenuBar::save_settings() {
    dirty_ = false;
    if (!attached_ || hooks_.config_path.empty()) return;
    const int screen = std::clamp(win_->screen_kind(), 0, 4);
    // Only the keys changed through the bar this session (changed_keys_).
    using KV = std::vector<std::pair<std::string, std::string>>;
    const unsigned c = changed_keys_;
    KV launcher;
    std::string written;
    auto add = [&](KV& kv, unsigned bit, const char* key, std::string value) {
        if (!(c & bit)) return;
        written += written.empty() ? "" : ",";
        written += key;
        kv.emplace_back(key, std::move(value));
    };
    add(launcher, kKeyScale, "scale", std::to_string(win_->window_scale()));
    add(launcher, kKeyFullscreen, "fullscreen", std::to_string(win_->fullscreen()));
    add(launcher, kKeyVolume, "volume", std::to_string(win_->volume()));
    add(launcher, kKeyLinear, "linear_filter", win_->linear_filter() ? "1" : "0");
    add(launcher, kKeyScreen, "screen", kScreenTokens[screen]);
    KV enh;
    add(enh, kKeyAspect, "aspect",
        kAspectTokens[std::clamp(aspect_, 0, kViewAspectCount - 1)]);
    {
        char zb[32];   // 4 decimals: 0.5926 (270 rows) must not become 0.59 (271)
        std::snprintf(zb, sizeof(zb), "%.4f", static_cast<double>(zoom_));
        add(enh, kKeyZoom, "zoom", zb);
    }
    add(enh, kKeyPauseOnMenu, "pause_on_menu", pause_on_menu_ ? "1" : "0");
    add(enh, kKeyMute, "mute", win_->muted() ? "1" : "0");
    add(enh, kKeyShowFps, "show_fps", win_->fps_readout() ? "1" : "0");
    add(enh, kKeyVsync, "vsync", win_->vsync() ? "1" : "0");
    add(enh, kKeySmooth, "smooth_motion", win_->smooth_motion() ? "1" : "0");
    add(enh, kKeyInteger, "integer_scale", win_->integer_scaling() ? "1" : "0");
    {
        static const char* kFx[3] = {"none", "crt", "lcd"};
        add(enh, kKeyEffect, "screen_effect", kFx[std::clamp(win_->screen_effect(), 0, 2)]);
    }
    add(enh, kKeyPadAuto, "controller_auto", win_->controller_auto_switch() ? "1" : "0");
    add(enh, kKeyPadName, "controller", preferred_pad_);
    if (hooks_.hd_screens_enabled && !hooks_.hd_screens_key.empty())
        add(enh, kKeyHdScreens, hooks_.hd_screens_key.c_str(),
            *hooks_.hd_screens_enabled ? "1" : "0");
    if (hooks_.extra_get) {
        for (const auto& pk : persisted_extras()) {
            int v = 0;
            if (hooks_.extra_get(pk.first, &v)) add(enh, kKeyGameExtras, pk.second, v ? "1" : "0");
        }
    }
    const bool ok_launcher =
        launcher.empty() || ini_update_section(hooks_.config_path, "Launcher", launcher);
    const bool ok_enh =
        enh.empty() || ini_update_section(hooks_.config_path, "Enhancements", enh);
    std::fprintf(stderr, "[menu-bar] settings saved to %s keys=%s (%s)\n",
                 hooks_.config_path.c_str(), written.c_str(),
                 ok_launcher && ok_enh ? "ok" : "FAILED");
}

void RuntimeMenuBar::flush_settings() {
    if (dirty_) save_settings();
}

void RuntimeMenuBar::poll() {
    if (!attached_) return;
    const double t = now_s();
    bool need = win_->fps_readout() || show_shortcuts_ || show_about_ ||
                controls_.is_open() || reset_confirm_open_ || reset_confirm_request_ ||
                game_windows_open() || (hooks_.host_paused && *hooks_.host_paused);
    for (const auto& toast : toasts_)
        if (toast.until > t) need = true;
    win_->set_overlay_needs_frames(need);
    if (dirty_ && t - dirty_since_ > 0.4) save_settings();
}

bool RuntimeMenuBar::wants_pause() const {
    if (!attached_ || !pause_on_menu_) return false;
    if (show_shortcuts_ || show_about_ || controls_.is_open() || reset_confirm_open_ ||
        reset_confirm_request_ || game_windows_open())
        return true;
    return win_->menu_bar_shown() &&
           (win_->menu_bar_visible() || win_->overlay_popup_open());
}

void RuntimeMenuBar::toast(const std::string& text, float seconds) {
    const double t = now_s();
    Toast* slot = &toasts_[0];
    for (auto& toast : toasts_) {
        if (toast.until <= t) { slot = &toast; break; }
        if (toast.until < slot->until) slot = &toast;
    }
    slot->text = text;
    slot->duration = seconds;
    slot->until = t + seconds;
    if (win_) win_->set_overlay_needs_frames(true);
}

void RuntimeMenuBar::ask_reset() {
    if (!attached_ || !hooks_.request_reset || reset_confirm_open_) return;
    reset_confirm_request_ = true;
    // Opened from the keyboard/controller (menu item activated by nav, or the
    // binding): show the nav cursor on "Sim".
    reset_confirm_nav_ = !win_->menu_bar_shown() ||
                         (GImGui && GImGui->NavActivateId != 0);
    win_->set_overlay_needs_frames(true);
    std::fprintf(stderr, "[menu-bar] reset: asking for confirmation\n");
}

void RuntimeMenuBar::draw_reset_confirm() {
    const char* const kPopup = tr("Reiniciar jogo###reset_confirm");
    if (reset_confirm_request_) {
        reset_confirm_request_ = false;
        reset_confirm_cancel_ = false;
        reset_confirm_open_ = true;
        reset_focus_frames_ = 2;
        ImGui::OpenPopup(kPopup);
    }
    if (!reset_confirm_open_) return;
    const float s = win_->ui_scale();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool confirm = false;
    bool cancel = reset_confirm_cancel_;
    if (ImGui::BeginPopupModal(kPopup, nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoMove)) {
        const char* question = tr("Reiniciar o jogo? O progresso não salvo será perdido.");
        const float room = display.x - 48.0f * s;   // (round 44) two lines in a small window
        if (ImGui::CalcTextSize(question).x > room) {
            ImGui::PushTextWrapPos(room);
            ui_text(question);
            ImGui::PopTextWrapPos();
        } else {
            ImGui::TextUnformatted(question);
        }
        ImGui::Spacing();
        const float bw = std::max(ImGui::CalcTextSize(tr("Sim")).x,
                                  ImGui::CalcTextSize(tr("Não")).x) + 56.0f * s;
        const float total = bw * 2.0f + ImGui::GetStyle().ItemSpacing.x;
        const float avail = ImGui::GetContentRegionAvail().x;
        if (avail > total)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - total) * 0.5f);
        if (ImGui::Button(tr("Sim"), ImVec2(bw, 0.0f))) confirm = true;
        // Keyboard/controller: start on "Sim" (ImGui's own nav init may not
        // run when the dialog opened with the bar hidden).
        if (reset_focus_frames_ > 0 && --reset_focus_frames_ == 0) {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            if (reset_confirm_nav_) ImGui::SetNavCursorVisible(true);
        }
        ImGui::SameLine();
        if (ImGui::Button(tr("Não"), ImVec2(bw, 0.0f))) cancel = true;
        // Controller B backs out (ImGui never closes a modal by itself).
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) cancel = true;
        if (confirm || cancel) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    } else {
        cancel = true;   // closed some other way
    }
    if (!confirm && !cancel) return;
    reset_confirm_open_ = false;
    reset_confirm_cancel_ = false;
    if (confirm) {
        std::fprintf(stderr, "[menu-bar] reset: confirmed\n");
        // Back to the (restarting) game.
        win_->set_menu_bar_visible(false);
        if (hooks_.request_reset) hooks_.request_reset();
    } else {
        std::fprintf(stderr, "[menu-bar] reset: cancelled\n");
    }
}

void RuntimeMenuBar::draw_thunk(void* self) {
    static_cast<RuntimeMenuBar*>(self)->draw();
}

void RuntimeMenuBar::draw() {
    const float s = win_->ui_scale();
    // Compact dark SoH-like look, scoped to the overlay so the settings modal
    // keeps its own theme.
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, 4.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * s, 6.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * s, 8.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 4.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 3.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_MenuBarBg, ImVec4(0.07f, 0.07f, 0.09f, 0.94f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.09f, 0.09f, 0.11f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.09f, 0.09f, 0.11f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.24f, 0.40f, 0.68f, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.28f, 0.48f, 0.82f, 0.80f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.30f, 0.52f, 0.90f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.18f, 0.18f, 0.22f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.36f, 0.58f, 0.95f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(0.45f, 0.70f, 1.00f, 1.00f));
    constexpr int kColors = 10;
    constexpr int kVars = 8;

    // [controls] Controller Y (GamepadFaceUp) is ImGui's nav "input" key, a
    // second activate. Own it every frame (ownership must be taken ahead of
    // the press) so it never activates an item in the bar or the controls
    // window; the controls window reads it (owner-agnostic IsKeyPressed) to
    // clear the selected slot.
    ImGui::SetKeyOwner(ImGuiKey_GamepadFaceUp, ImHashStr("gbarecomp.menu_bar.pad_y"));

    // [controls] The toggle-menu binding closed the overlay: close its
    // windows too, so one press always returns to the game.
    if (win_->take_overlay_close_request()) {
        controls_.close(*win_);
        show_shortcuts_ = false;
        show_about_ = false;
        reset_confirm_request_ = false;
        if (reset_confirm_open_) reset_confirm_cancel_ = true;
        if (hooks_.game_windows_back) hooks_.game_windows_back();
    }
    // Controller B (ImGui's nav "cancel") backs out one level: a submenu
    // first (ImGui), then an open window, then the bar itself. A popup
    // closed by this same press (last frame still had one open) stops there.
    const bool gamepad_nav =
        (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad) != 0;
    const bool any_popup = ImGui::IsPopupOpen(
        "", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (gamepad_nav && !any_popup && !win_->overlay_popup_open() &&
        !win_->binding_capture_active() &&
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        if (controls_.is_open()) {
            controls_.close(*win_);
        } else if (show_shortcuts_ || show_about_) {
            show_shortcuts_ = false;
            show_about_ = false;
        } else if (hooks_.game_windows_back && hooks_.game_windows_back()) {
        } else if (win_->menu_bar_visible()) {
            win_->set_menu_bar_visible(false);
            std::fprintf(stderr, "[menu-bar] hidden (controller B)\n");
        }
    }

    if (win_->menu_bar_shown()) draw_menus();
    draw_help_windows();
    controls_.draw(*win_);
    // Moving the stick to try the controls window's stick readout must not
    // scroll its list (the user); the D-pad still navigates.
    win_->set_overlay_stick_scroll(!controls_.is_open());
    if (hooks_.game_windows_draw) hooks_.game_windows_draw();
    if (hooks_.game_quit_requested && hooks_.game_quit_requested() && hooks_.request_quit) hooks_.request_quit();
    draw_reset_confirm();
    draw_pause_banner();
    draw_fps();
    draw_toasts();
    const bool windows_open = controls_.is_open() || show_shortcuts_ || show_about_ ||
                              reset_confirm_open_ || game_windows_open();
    win_->set_overlay_modal(windows_open);
    // [controls] A window closed while the bar stays pinned: give the nav
    // cursor back to the menu it was opened from.
    if (windows_were_open_ && !windows_open && win_->menu_bar_visible()) {
        focus_target_ = last_open_menu_ >= 0 ? last_open_menu_ : 0;
        focus_frames_ = 3;
    }
    windows_were_open_ = windows_open;

    ImGui::PopStyleColor(kColors);
    ImGui::PopStyleVar(kVars);
}

// Vídeo menu section: aspect ratio (submenu), zoom slider, reset and the
// resulting image size. Persisted as [Enhancements] aspect / zoom.
void RuntimeMenuBar::draw_video_view_items() {
    const float s = win_->ui_scale();
    const int cur = std::clamp(aspect_, 0, kViewAspectCount - 1);
    char aspect_label[96];
    std::snprintf(aspect_label, sizeof(aspect_label), tr("Proporção: %s###aspect"),
                  tr(kAspectLabels[cur]));
    if (ImGui::BeginMenu(aspect_label)) {
        for (int a = 0; a < kViewAspectCount; ++a) {
            if (ImGui::MenuItem(tr(kAspectLabels[a]), tr(kAspectNotes[a]), aspect_ == a)) {
                aspect_ = a;
                apply_view();
                mark_dirty(kKeyAspect);
            }
        }
        ImGui::EndMenu();
    }
    help_marker(tr("Formato da imagem. Original é a tela do GBA; 16:9 mostra mais do "
                "mundo dos lados; os formatos mais largos podem causar falhas visuais."));
    // Zoom: three stops (the nearest one shows a zoom from an older config).
    int zi = 0;
    for (int i = 1; i < 3; ++i)
        if (std::fabs(zoom_ - kZoomStops[i]) < std::fabs(zoom_ - kZoomStops[zi])) zi = i;
    char zlabel[64];
    std::snprintf(zlabel, sizeof(zlabel), "%s (%.2fx)", tr(kZoomNames[zi]), static_cast<double>(kZoomStops[zi]));
    for (char* c = zlabel; *c; ++c) if (*c == '.') *c = *tr(",");   // (the decimal sign)
    ImGui::SetNextItemWidth(200.0f * s);
    int zn = zi;
    if (ImGui::SliderInt(tr("Zoom"), &zn, 0, 2, zlabel, ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput) &&
        zn != zi) {
        zoom_ = kZoomStops[zn];
        apply_view();
        mark_dirty(kKeyZoom);
    }
    help_marker(tr("Afasta a câmera para mostrar mais do mundo. Distante pode causar "
                "falhas visuais."));
    if (zi == 2) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), tr("Pode causar falhas visuais"));
    // (no resolution readouts: nothing a player acts on)
}

std::vector<std::pair<const char*, const char*>> RuntimeMenuBar::persisted_extras() const {
    std::vector<std::pair<const char*, const char*>> out;
    if (!hooks_.extra_items || !hooks_.extra_persist_keys) return out;
    const auto* items = static_cast<const RecompRuntimeUiItem*>(hooks_.extra_items);
    for (std::size_t i = 0; i < hooks_.extra_item_count; ++i) {
        const char* pk = hooks_.extra_persist_keys[i];
        if (items[i].type == RECOMP_RUNTIME_UI_BOOL && items[i].key && pk && pk[0])
            out.emplace_back(items[i].key, pk);
    }
    return out;
}

bool RuntimeMenuBar::game_extras_sectioned() const {
    if (!hooks_.extra_items) return false;
    const auto* items = static_cast<const RecompRuntimeUiItem*>(hooks_.extra_items);
    for (std::size_t i = 0; i < hooks_.extra_item_count; ++i)
        if (items[i].section && items[i].section[0]) return true;
    return false;
}

void RuntimeMenuBar::draw_game_extras() {
    if (!hooks_.extra_items || !hooks_.extra_item_count) return;
    const float s = win_->ui_scale();
    const auto* items = static_cast<const RecompRuntimeUiItem*>(hooks_.extra_items);
    // Items with a section get a heading per section (as the game menus draw
    // theirs); a game without sections keeps the one "Opções do jogo" heading.
    const bool sectioned = game_extras_sectioned();
    if (!sectioned) {
        ImGui::Separator();
        ImGui::TextDisabled(tr("Opções do jogo"));
    }
    const char* cur_section = nullptr;
    for (std::size_t i = 0; i < hooks_.extra_item_count; ++i) {
        const RecompRuntimeUiItem& it = items[i];
        if (sectioned && it.section && it.section[0] &&
            (!cur_section || std::strcmp(cur_section, it.section) != 0)) {
            ImGui::SeparatorText(tr(it.section));
            cur_section = it.section;
        }
        if (!it.key || !it.label) continue;
        const bool enabled = !hooks_.extra_enabled || hooks_.extra_enabled(it.key);
        int v = 0;
        const bool have = hooks_.extra_get && hooks_.extra_get(it.key, &v);
        ImGui::PushID(static_cast<int>(i));
        switch (it.type) {
            case RECOMP_RUNTIME_UI_BOOL:
                if (ImGui::MenuItem(tr(it.label), nullptr, have && v != 0, enabled) &&
                    hooks_.extra_set) {
                    hooks_.extra_set(it.key, v != 0 ? 0 : 1);
                    if (hooks_.extra_persist_keys && hooks_.extra_persist_keys[i] &&
                        hooks_.extra_persist_keys[i][0])
                        mark_dirty(kKeyGameExtras);
                }
                break;
            case RECOMP_RUNTIME_UI_INT: {
                ImGui::BeginDisabled(!enabled);
                ImGui::SetNextItemWidth(200.0f * s);
                if (ImGui::SliderInt(tr(it.label), &v, it.minimum, it.maximum, "%d",
                                     ImGuiSliderFlags_AlwaysClamp) &&
                    hooks_.extra_set)
                    hooks_.extra_set(it.key, v);
                ImGui::EndDisabled();
                break;
            }
            case RECOMP_RUNTIME_UI_CHOICE:
                if (ImGui::BeginMenu(tr(it.label), enabled)) {
                    for (std::size_t c = 0; c < it.choice_count; ++c) {
                        const int value = it.choice_values
                            ? it.choice_values[c]
                            : it.minimum + static_cast<int>(c);
                        if (ImGui::MenuItem(tr(it.choices[c]), nullptr, have && v == value) &&
                            hooks_.extra_set)
                            hooks_.extra_set(it.key, value);
                    }
                    ImGui::EndMenu();
                }
                break;
            case RECOMP_RUNTIME_UI_ACTION:
                if (ImGui::MenuItem(tr(it.label), nullptr, false, enabled) && hooks_.extra_action)
                    hooks_.extra_action(it.key);
                break;
            default:
                // Free-text items have no in-bar editor yet.
                ImGui::TextDisabled(tr("%s (edite em config.ini)"), tr(it.label));
                break;
        }
        if (it.description && *it.description) help_marker(tr(it.description));
        ImGui::PopID();
    }
}

void RuntimeMenuBar::draw_menus() {
    const float s = win_->ui_scale();
    if (!ImGui::BeginMainMenuBar()) return;
    if (win_->take_menu_focus_request()) {
        focus_target_ = 0;   // "Jogo"
        focus_frames_ = 3;
    }
    // [controls] A menu closed by keyboard/controller (Esc-less cancel = pad
    // B, or an item that does not open a window) hands the nav cursor back to
    // its title in the bar, so the D-pad keeps working; ImGui itself would
    // leave the bar without nav focus.
    {
        const bool any_popup = ImGui::IsPopupOpen(
            "", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        if (win_->menu_bar_visible() && !any_popup && win_->overlay_popup_open() &&
            !controls_.is_open() && !show_shortcuts_ && !show_about_ &&
            !reset_confirm_open_ && !reset_confirm_request_ &&
            GImGui->NavCursorVisible && last_open_menu_ >= 0) {
            focus_target_ = last_open_menu_;
            focus_frames_ = 3;
        }
    }
    // (round 44) A small window (1x) has no room for every menu beside the
    // window buttons, and the last ones were behind them, out of reach: the
    // menus that do not fit are inside a last one, "Mais", each one opening
    // below its own name (a popup to the side would cover the list and the
    // mouse in a window this small).
    const bool game_menu = hooks_.game_menu_title && *hooks_.game_menu_title && hooks_.game_menu_draw;
    int folded_from = 99;   // index of the first menu inside "Mais"
    {
        std::vector<const char*> titles = {tr("Jogo"), tr("Vídeo"), tr("Áudio"), tr("Controles"), tr("Melhorias")};
        if (game_menu) titles.push_back(tr(hooks_.game_menu_title));
        titles.push_back(tr("Ajuda"));
        if (hooks_.game_last_menu_title) titles.push_back(hooks_.game_last_menu_title);
        const float gap = 2.0f * ImGui::GetStyle().ItemSpacing.x;   // BeginMenu's own advance
        auto width = [&](const char* t) { return ImGui::CalcTextSize(t, nullptr, true).x + gap; };
        float room = ImGui::GetWindowWidth() - ImGui::GetCursorPosX();
        if (win_->title_bar_active())   // the buttons and a piece of bar to move the window by
            room -= 3.0f * std::floor(ImGui::GetFrameHeight() * 1.9f) + 24.0f * s;
        float used = 0.0f;
        for (const char* t : titles) used += width(t);
        if (used > room) {
            used = width(tr("Mais"));
            folded_from = 0;
            while (folded_from + 1 < static_cast<int>(titles.size()) &&
                   used + width(titles[static_cast<std::size_t>(folded_from)]) <= room)
                used += width(titles[static_cast<std::size_t>(folded_from++)]);
        }
    }
    bool more_open = false;
    int menu_index = 0;
    auto folded_menu = [&](const char* label, int idx) -> bool {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float indent = std::floor(ImGui::GetFontSize() * 1.2f);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
        ImGui::PushID(idx);
        const bool hit = ImGui::Selectable("##section", false,
                                           ImGuiSelectableFlags_NoAutoClosePopups | ImGuiSelectableFlags_SetNavIdOnHover,
                                           ImVec2(std::max(ImGui::GetContentRegionAvail().x,
                                                           indent + ImGui::CalcTextSize(label).x), 0.0f));
        ImGui::PopID();
        ImGui::PopStyleVar();
        if (hit) more_section_ = more_section_ == idx ? -1 : idx;   // one at a time
        const bool open = more_section_ == idx;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);
        ImGui::RenderArrow(dl, p, col, open ? ImGuiDir_Down : ImGuiDir_Right, 0.8f);
        dl->AddText(ImVec2(p.x + indent, p.y), col, label);
        return open;
    };
    // Top-level menu that can receive the nav cursor programmatically.
    auto top_menu = [&](const char* label) -> bool {
        const int idx = menu_index++;
        if (idx > folded_from) return more_open && folded_menu(label, idx);
        const bool more = idx == folded_from;
        const bool open = ImGui::BeginMenu(more ? tr("Mais") : label);
        if (open) {
            last_open_menu_ = idx;
        } else if (focus_frames_ > 0 && focus_target_ == idx) {
            // Re-asserted for a few frames: focusing the bar window queues
            // ImGui's own nav init for the following frame, which would
            // otherwise move the cursor to the next menu. Public
            // SetKeyboardFocusHere() cannot do this: it searches the main
            // layer, and menu-bar items live in the menu layer.
            ImGuiWindow* bar = ImGui::GetCurrentWindow();
            if (GImGui->NavWindow != bar) ImGui::FocusWindow(bar);
            // Restoring the layer would otherwise pick the last menu used.
            bar->NavLastIds[ImGuiNavLayer_Menu] = ImGui::GetItemID();
            ImGui::SetNavID(ImGui::GetItemID(), ImGuiNavLayer_Menu,
                            ImGui::GetCurrentFocusScope(),
                            ImGui::WindowRectAbsToRel(bar, GImGui->LastItemData.NavRect));
            ImGui::SetNavCursorVisible(true);
        }
        if (!more) return open;
        more_open = open;
        if (!open) more_section_ = -1;
        return open && folded_menu(label, idx);
    };
    auto end_menu = [&] {
        if (menu_index <= folded_from) ImGui::EndMenu();
        else ImGui::Separator();
    };

    // ---- Jogo -----------------------------------------------------------
    const bool jogo_open = top_menu(tr("Jogo"));
    if (jogo_open) {
        // [controls] "Voltar ao jogo" replaces the settings modal's Resume.
        if (ImGui::MenuItem(tr("Voltar ao jogo"), shortcut(kActToggleMenu).c_str()))
            win_->set_menu_bar_visible(false);
        ImGui::Separator();
        if (hooks_.host_paused) {
            const bool paused = *hooks_.host_paused;
            if (ImGui::MenuItem(paused ? tr("Continuar") : tr("Pausar"),
                                shortcut(kActPause).c_str()))
                *hooks_.host_paused = !paused;
            help_marker(tr("Mantém o jogo pausado até você escolher Continuar."));
        }
        if (ImGui::MenuItem(tr("Pausar quando o menu estiver aberto"), nullptr,
                            pause_on_menu_)) {
            pause_on_menu_ = !pause_on_menu_;
            mark_dirty(kKeyPauseOnMenu);
        }
        ImGui::Separator();
        if (hooks_.request_reset) {
            if (ImGui::MenuItem(tr("Reiniciar jogo"), shortcut(kActResetGame).c_str()))
                ask_reset();
            help_marker(tr("Volta à tela de título. O progresso não salvo será perdido."));
        }
        if (ImGui::MenuItem(tr("Sair"), "Alt+F4") && hooks_.request_quit)
            hooks_.request_quit();
        end_menu();
    }

    // ---- Vídeo ------------------------------------------------------------
    if (top_menu(tr("Vídeo"))) {
        const int fs = win_->fullscreen();
        // One switch: full screen is the borderless desktop mode (fast to
        // switch, other windows and overlays keep working).
        if (ImGui::MenuItem(tr("Tela cheia"), shortcut(kActFullscreen).c_str(), fs != 0)) {
            win_->set_fullscreen(fs != 0 ? 0 : 1);
            if (hooks_.fullscreen_on_mode) *hooks_.fullscreen_on_mode = 1;
            mark_dirty(kKeyFullscreen);
        }
        const int cur_scale = win_->window_scale();
        if (ImGui::BeginMenu(tr("Escala da janela"), fs == 0)) {
            for (int sc = 1; sc <= 8; ++sc) {
                char label[8];
                std::snprintf(label, sizeof(label), "%dx", sc);
                if (ImGui::MenuItem(label, nullptr, cur_scale == sc)) {
                    win_->adjust_scale(sc - cur_scale);
                    mark_dirty(kKeyScale);
                }
            }
            ImGui::EndMenu();
        }
        if (fs != 0) help_marker(tr("Disponível apenas no modo janela."));
        // Aspect ratio and zoom (formerly the separate Widescreen menu).
        ImGui::Separator();
        draw_video_view_items();
        ImGui::Separator();
        if (hooks_.hd_screens_enabled) {
            // [hd] HD pictures for the game's screens (greyed out when the
            // installation has none).
            const bool have = hooks_.hd_screens_images > 0;
            const bool on = *hooks_.hd_screens_enabled;
            if (ImGui::MenuItem(hooks_.hd_screens_label.c_str(), nullptr, on && have, have)) {
                *hooks_.hd_screens_enabled = !on;
                mark_dirty(kKeyHdScreens);
            }
            if (have)
                help_marker(hooks_.hd_screens_help.empty() ? hooks_.hd_screens_label.c_str()
                                                           : hooks_.hd_screens_help.c_str());
            else
                help_marker(tr("As imagens em HD não estão disponíveis nesta instalação."));
        }
        const bool linear = win_->linear_filter();
        if (ImGui::MenuItem(tr("Filtro linear"), nullptr, linear)) {
            win_->set_linear_filter(!linear);
            mark_dirty(kKeyLinear);
        }
        help_marker(tr("Suaviza a imagem ao ampliar. Desligado, os pixels ficam nítidos."));
        if (ImGui::BeginMenu(tr("Modo de cor"))) {
            const int cur = win_->screen_kind();
            for (int k = 0; k < 5; ++k) {
                if (ImGui::MenuItem(tr(kScreenLabels[k]), nullptr, cur == k)) {
                    win_->set_screen_kind(k);
                    mark_dirty(kKeyScreen);
                }
            }
            ImGui::EndMenu();
        }
        help_marker(tr("Simula as cores da tela de cada modelo de Game Boy Advance."));
        const bool integer = win_->integer_scaling();
        if (ImGui::MenuItem(tr("Escala inteira"), nullptr, integer)) {
            win_->set_integer_scaling(!integer);
            mark_dirty(kKeyInteger);
        }
        help_marker(tr("Amplia a imagem só em múltiplos inteiros, para todos os pixels "
                    "terem o mesmo tamanho. Pode deixar bordas pretas em volta."));
        {
            static const char* kEffects[3] = {"Nenhum", "Linhas de tela CRT", "Grade de tela LCD"};
            const int fx = std::clamp(win_->screen_effect(), 0, 2);
            char fx_label[96];
            std::snprintf(fx_label, sizeof(fx_label), tr("Efeito de tela: %s###screen_fx"), tr(kEffects[fx]));
            if (ImGui::BeginMenu(fx_label)) {
                for (int k = 0; k < 3; ++k) {
                    if (ImGui::MenuItem(tr(kEffects[k]), nullptr, fx == k)) {
                        win_->set_screen_effect(k);
                        mark_dirty(kKeyEffect);
                    }
                }
                ImGui::EndMenu();
            } else {
                help_marker(tr("Simula as linhas de uma TV de tubo (CRT) ou a grade de pixels "
                            "da tela do GBA (LCD). Aparece quando a imagem está ampliada "
                            "pelo menos 2 vezes."));
            }
        }
        if (win_->vsync_supported()) {
            const bool vs = win_->vsync();
            if (ImGui::MenuItem("VSync", nullptr, vs)) {
                win_->set_vsync(!vs);
                mark_dirty(kKeyVsync);
            }
            help_marker(tr("Sincroniza a imagem com o monitor e evita cortes na tela."));
            // shown on only while it can work (it rides on VSync); turning it
            // on turns VSync on too
            const bool sm = win_->smooth_motion() && win_->vsync();
            if (ImGui::MenuItem(tr("Movimento suave"), nullptr, sm)) {
                win_->set_smooth_motion(!sm);
                mark_dirty(kKeySmooth);
                if (!sm && !win_->vsync()) {
                    win_->set_vsync(true);
                    mark_dirty(kKeyVsync);
                }
            }
            help_marker(tr("Acompanha o ritmo do monitor de 60 Hz para tirar os pequenos engasgos ao andar e "
                        "correr. O jogo fica 0,5% mais rápido, imperceptível. Liga o VSync."));
        }
        ImGui::Separator();
        const bool fps = win_->fps_readout();
        if (ImGui::MenuItem(tr("Mostrar FPS"), shortcut(kActShowFps).c_str(), fps)) {
            win_->set_fps_readout(!fps);
            mark_dirty(kKeyShowFps);
        }
        end_menu();
    }

    // ---- Áudio ------------------------------------------------------------
    if (top_menu(tr("Áudio"))) {
        int vol = win_->volume();
        ImGui::SetNextItemWidth(200.0f * s);
        if (ImGui::SliderInt(tr("Volume geral"), &vol, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
            win_->set_volume(vol);
            mark_dirty(kKeyVolume);
        }
        // The game's own mix (music / sound effects), when it offers one.
        if (hooks_.game_audio_draw) hooks_.game_audio_draw();
        ImGui::Separator();
        const bool muted = win_->muted();
        if (ImGui::MenuItem(tr("Sem som"), nullptr, muted)) {
            win_->set_muted(!muted);
            mark_dirty(kKeyMute);
        }
        end_menu();
    }

    // ---- Controles ([controls]) -----------------------------------------
    if (top_menu(tr("Controles"))) {
        if (ImGui::MenuItem(tr("Configurar controles"))) {
            // Chosen with the controller (nav activation from the pad):
            // start on the "Controle" tab.
            const bool from_pad = GImGui->NavActivateId != 0 &&
                                  GImGui->NavInputSource == ImGuiInputSource_Gamepad;
            controls_.open(from_pad);
        }
        // ("Mover com o analógico esquerdo" lives in Configurar controles,
        // next to its dead zone: not repeated here.)
        // [controls] Which connected controller plays (round 19, the user
        // missed it with one controller connected: shown whenever one is).
        const auto pads = win_->controllers();
        if (!pads.empty()) {
            ImGui::Separator();
            if (ImGui::BeginMenu(tr("Controle ativo"))) {
                int n = 0;
                for (const auto& p : pads) {
                    char label[160];
                    std::snprintf(label, sizeof(label), "%d. %s###pad%d", ++n, p.name.c_str(), p.id);
                    if (ImGui::MenuItem(label, nullptr, p.active) && !p.active &&
                        win_->select_controller(p.id)) {
                        preferred_pad_ = p.name;
                        mark_dirty(kKeyPadName);
                    }
                }
                ImGui::EndMenu();
            } else {
                help_marker(tr("Escolhe qual controle é usado no jogo."));
            }
            const bool pad_auto = win_->controller_auto_switch();
            if (ImGui::MenuItem(tr("Trocar de controle automaticamente"), nullptr, pad_auto)) {
                win_->set_controller_auto_switch(!pad_auto);
                mark_dirty(kKeyPadAuto);
            }
            help_marker(tr("Apertar um botão em outro controle faz dele o controle usado no jogo."));
        }
        end_menu();
    }

    // ---- Melhorias --------------------------------------------------------
    if (top_menu(tr("Melhorias"))) {
        // A game with sections: its options first, the engine's below their
        // own heading.
        const bool sectioned = game_extras_sectioned();
        if (sectioned) {
            draw_game_extras();
            if (hooks_.gyro_sensitivity) ImGui::SeparatorText(tr("Sensor de movimento"));
        }
        if (hooks_.gyro_sensitivity) {
            // [controls] The settings modal's motion-sensitivity row.
            float g = *hooks_.gyro_sensitivity;
            ImGui::SetNextItemWidth(200.0f * s);
            if (ImGui::SliderFloat(tr("Sensibilidade do giroscópio"), &g, 0.25f, 4.0f, "%.2fx",
                                   ImGuiSliderFlags_AlwaysClamp))
                *hooks_.gyro_sensitivity = std::round(g * 4.0f) / 4.0f;
        }
        if (!sectioned) draw_game_extras();
        end_menu();
    }

    // ---- The game's own menu (RunOptions::ui_game_menu_*) -------------------
    if (game_menu && top_menu(tr(hooks_.game_menu_title))) {
        hooks_.game_menu_draw();
        end_menu();
    }

    // ---- Ajuda ------------------------------------------------------------
    if (top_menu(tr("Ajuda"))) {
        if (ImGui::MenuItem(tr("Atalhos e controles"))) show_shortcuts_ = true;
        if (hooks_.game_help_draw) hooks_.game_help_draw();
        if (ImGui::MenuItem(tr("Sobre"))) show_about_ = true;
        end_menu();
    }
    // ---- the game's own last menu -----------------------------------------
    if (hooks_.game_last_menu_title && hooks_.game_last_menu_draw && top_menu(hooks_.game_last_menu_title)) {
        hooks_.game_last_menu_draw();
        end_menu();
    }
    if (more_open) ImGui::EndMenu();

    // Right side: the state (the game's status, paused), then, while the bar
    // is the window's title bar (round 19), the window buttons. The space
    // between the menus and the buttons moves the window; the game's name
    // sits in its middle.
    {
        const float menus_end = ImGui::GetCursorPosX();
        const bool title = win_->title_bar_active();
        const float bh = ImGui::GetFrameHeight();
        const float bw = title ? std::floor(bh * 1.9f) : 0.0f;   // one window button
        const float buttons_x = ImGui::GetWindowWidth() - 3.0f * bw;
        const float right_end = title ? buttons_x : ImGui::GetWindowWidth();
        const bool paused = wants_pause() || (hooks_.host_paused && *hooks_.host_paused);
        const char* game_status = hooks_.game_status ? hooks_.game_status() : nullptr;
        std::string right = game_status && *game_status ? std::string(game_status) : std::string();
        if (paused) right += (right.empty() ? "" : "  \xE2\x80\xA2  ") + std::string(tr("Jogo pausado"));
        const float w = ImGui::CalcTextSize(right.c_str()).x;
        const float x = right_end - w - 12.0f * s;
        float status_x = right_end;
        if (!right.empty() && x > menus_end + 16.0f * s) {
            ImGui::SetCursorPosX(x);
            ImGui::TextDisabled("%s", right.c_str());
            status_x = x;
        }
        if (title) {
            const char* name = win_->window_title();
            if (name && *name) {
                const float tw = ImGui::CalcTextSize(name).x;
                float tx = std::floor((ImGui::GetWindowWidth() - tw) * 0.5f);
                tx = std::max(tx, menus_end + 16.0f * s);
                if (tx + tw + 16.0f * s <= status_x) {
                    ImGui::SetCursorPosX(tx);
                    ImGui::TextDisabled("%s", name);
                }
            }
            // Window buttons: flat, full bar height; close turns red.
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            auto wbutton = [&](const char* id, int kind, float bx) {
                ImGui::SetCursorPosX(bx);
                ImGui::SetCursorPosY(0.0f);
                if (kind == 2) {
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.78f, 0.17f, 0.17f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.62f, 0.12f, 0.12f, 1.0f));
                }
                const bool hit = ImGui::Button(id, ImVec2(bw, bh));
                if (kind == 2) ImGui::PopStyleColor(2);
                // The glyph, drawn (the UI font has no window symbols).
                const ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
                const ImVec2 c((r0.x + r1.x) * 0.5f, (r0.y + r1.y) * 0.5f);
                const float g = std::floor(bh * 0.22f);
                const ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float t = std::max(1.0f, std::floor(s));
                if (kind == 0) {
                    dl->AddLine(ImVec2(c.x - g, c.y), ImVec2(c.x + g, c.y), col, t);
                } else if (kind == 1) {
                    if (win_->window_maximized()) {
                        const float o = std::floor(g * 0.45f);
                        dl->AddRect(ImVec2(c.x - g, c.y - g + o), ImVec2(c.x + g - o, c.y + g), col, 0.0f, 0, t);
                        dl->AddLine(ImVec2(c.x - g + o, c.y - g), ImVec2(c.x + g, c.y - g), col, t);
                        dl->AddLine(ImVec2(c.x + g, c.y - g), ImVec2(c.x + g, c.y + g - o), col, t);
                    } else {
                        dl->AddRect(ImVec2(c.x - g, c.y - g), ImVec2(c.x + g, c.y + g), col, 0.0f, 0, t);
                    }
                } else {
                    dl->AddLine(ImVec2(c.x - g, c.y - g), ImVec2(c.x + g, c.y + g), col, t);
                    dl->AddLine(ImVec2(c.x - g, c.y + g), ImVec2(c.x + g, c.y - g), col, t);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", kind == 0 ? tr("Minimizar")
                                            : kind == 1 ? (win_->window_maximized() ? tr("Restaurar") : tr("Maximizar"))
                                                        : tr("Fechar"));
                return hit;
            };
            if (wbutton("##win_min", 0, buttons_x)) win_->minimize_window();
            if (wbutton("##win_max", 1, buttons_x + bw)) win_->toggle_maximize_window();
            if (wbutton("##win_close", 2, buttons_x + 2.0f * bw)) win_->request_close();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
        }
        win_->set_title_drag_span(menus_end, right_end);
    }
    if (focus_frames_ > 0) --focus_frames_;
    ImGui::EndMainMenuBar();
}

void RuntimeMenuBar::draw_help_windows() {
    const float s = win_->ui_scale();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    if (show_shortcuts_) {
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(0.0f, 0.0f), ImVec2(display.x - 24.0f * s, display.y - 24.0f * s));
        if (ImGui::Begin(tr("Atalhos e controles"), &show_shortcuts_,
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_AlwaysAutoResize)) {
            // [controls] Built from the live bindings, so it always matches
            // what Controles > Configurar controles shows.
            const InputBindingSet& set = win_->input_bindings();
            const bool pad = win_->controller_connected();
            const int style = win_->controller_style();
            static const int kRows[] = {
                kActToggleMenu, kActPause, kActResetGame,
                kActFullscreen, kActShowFps,
                kActUp, kActDown, kActLeft, kActRight,
                kActA, kActB, kActL, kActR, kActStart, kActSelect,
            };
            const char* none = "\xE2\x80\x94";
            // The rows first (measured below), then the table.
            struct Row { std::string label, note, key, pad; };
            std::vector<Row> rows;
            for (const int a : kRows) {
                // (an action with no key and no button: a row of dashes
                // teaches nothing; it comes back once something is bound)
                if (input_action_key_summary(set, a).empty() &&
                    (!pad || input_action_pad_summary(set, a, style).empty()) &&
                    !input_action_fixed(a))
                    continue;
                Row r;
                r.label = input_action_label(a);
                // Next to its name: the buttons the game keeps fixed (no
                // row in Configurar controles).
                if (input_action_fixed(a))
                    r.note = tr_fill("botão {0} fixo", {input_action_button_name(a)});
                r.key = input_action_key_summary(set, a);
                if (r.key.empty()) r.key = none;
                if (pad) {
                    r.pad = input_action_pad_summary(set, a, style);
                    if ((a == kActUp || a == kActDown || a == kActLeft || a == kActRight) &&
                        set.analog_move)
                        r.pad += r.pad.empty() ? tr("Analógico esq.") : tr(" / analógico esq.");
                    if (r.pad.empty()) r.pad = none;
                }
                rows.push_back(std::move(r));
            }
            static const char* kFixed[][2] = {
                {"Mostrar a barra com o mouse", "Topo da janela"},
            };
            for (const auto& f : kFixed) rows.push_back({tr(f[0]), "", tr(f[1]), pad ? none : ""});
            // (round 36) With a big UI font the Controle column wraps when the
            // table would be wider than the window allows.
            float pad_wrap = 0.0f;   // 0: no wrap
            float col[3] = {0.0f, 0.0f, 0.0f};   // (round 44) small window: every column wraps
            {
                const ImGuiStyle& st = ImGui::GetStyle();
                float w0 = ImGui::CalcTextSize(tr("Ação")).x, w1 = ImGui::CalcTextSize(tr("Teclado")).x,
                      w2 = ImGui::CalcTextSize(tr("Controle")).x;
                for (const Row& r : rows) {
                    float l = ImGui::CalcTextSize(r.label.c_str()).x;
                    if (!r.note.empty()) l += st.ItemSpacing.x + ImGui::CalcTextSize(r.note.c_str()).x;
                    w0 = std::max(w0, l);
                    w1 = std::max(w1, ImGui::CalcTextSize(r.key.c_str()).x);
                    w2 = std::max(w2, ImGui::CalcTextSize(r.pad.c_str()).x);
                }
                const float extras = 6.0f * st.CellPadding.x + 2.0f * st.WindowPadding.x +
                                     st.ScrollbarSize + 4.0f;
                const float avail = display.x - 24.0f * s - extras;
                if (!pad) w2 = 0.0f;
                if (w0 + w1 + w2 > avail) {
                    const float least = pad ? ImGui::GetFontSize() * 8.0f : 0.0f;
                    if (pad && avail - w0 - w1 >= least) {
                        pad_wrap = std::floor(avail - w0 - w1);
                    } else {
                        col[0] = std::floor(avail * (pad ? 0.40f : 0.60f));
                        col[1] = std::floor(avail * (pad ? 0.27f : 0.40f));
                        col[2] = std::floor(avail - col[0] - col[1]);
                    }
                }
            }
            if (ImGui::BeginTable("##keys", pad ? 3 : 2,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                      ImGuiTableFlags_SizingFixedFit)) {
                const bool wrap = col[0] > 0.0f;
                if (wrap) pad_wrap = col[2];
                const ImGuiTableColumnFlags fixed = wrap ? ImGuiTableColumnFlags_WidthFixed : 0;
                ImGui::TableSetupColumn(tr("Ação"), fixed, col[0]);
                ImGui::TableSetupColumn(tr("Teclado"), fixed, col[1]);
                if (pad)
                    ImGui::TableSetupColumn(tr("Controle"),
                                            pad_wrap > 0.0f ? ImGuiTableColumnFlags_WidthFixed : 0,
                                            pad_wrap);
                // Plain-text headers (TableHeadersRow() items take nav focus).
                ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
                for (int c = 0; c < (pad ? 3 : 2); ++c) {
                    ImGui::TableSetColumnIndex(c);
                    ImGui::TextUnformatted(ImGui::TableGetColumnName(c));
                }
                for (const Row& r : rows) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    if (wrap) ImGui::TextWrapped("%s", ui_wrap(r.label.c_str(), col[0]).c_str());
                    else ImGui::TextUnformatted(r.label.c_str());
                    if (!r.note.empty()) {
                        if (!wrap) ImGui::SameLine();
                        ImGui::TextDisabled("%s", r.note.c_str());
                    }
                    ImGui::TableSetColumnIndex(1);
                    if (wrap) ImGui::TextWrapped("%s", ui_wrap(r.key.c_str(), col[1]).c_str());
                    else ImGui::TextUnformatted(r.key.c_str());
                    if (pad) {
                        ImGui::TableSetColumnIndex(2);
                        if (pad_wrap > 0.0f) ImGui::TextWrapped("%s", ui_wrap(r.pad.c_str(), pad_wrap).c_str());
                        else ImGui::TextUnformatted(r.pad.c_str());
                    }
                }
                ImGui::EndTable();
            }
            ImGui::Spacing();
            ImGui::PushTextWrapPos(std::min(ImGui::GetFontSize() * 30.0f, display.x - 60.0f * s));
            ui_text(tr("Para trocar teclas e botões: Controles > Configurar "
                       "controles (as mudanças valem na hora). No controle, B "
                       "volta um nível e o direcional navega pelos menus."), ImGuiCol_TextDisabled);
            ImGui::PopTextWrapPos();
            if (ImGui::Button(tr("Fechar"))) show_shortcuts_ = false;
        }
        ImGui::End();
    }
    if (show_about_) {
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::Begin(tr("Sobre"), &show_about_,
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(hooks_.game_title && *hooks_.game_title
                                       ? hooks_.game_title : "gbarecomp");
            ImGui::Separator();
            ImGui::PushTextWrapPos(std::min(ImGui::GetFontSize() * 26.0f, display.x - 40.0f * s));
            ImGui::TextUnformatted(tr("Versão para PC do jogo original de Game Boy Advance."));
            if (hooks_.about_line && *hooks_.about_line) ImGui::TextUnformatted(hooks_.about_line);
            if (hooks_.button_code_label && *hooks_.button_code_label && hooks_.button_code_length) {
                ImGui::Spacing();
                ImGui::TextUnformatted(hooks_.button_code_label);
                draw_button_code(std::min(ImGui::GetFontSize() * 26.0f, display.x - 40.0f * s));
            }
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            if (ImGui::Button(tr("Fechar"))) show_about_ = false;
        }
        ImGui::End();
    }
}

namespace {
// (round 44) A small window cut the ends of long notices: the widest line a
// box in the middle of the window can have, 0 when the text fits as it is.
float notice_wrap(const char* text, float display_w, float pad, float s) {
    const float room = std::max(display_w - 2.0f * (pad + 6.0f * s), ImGui::GetFontSize() * 6.0f);
    return ImGui::CalcTextSize(text).x > room ? room : 0.0f;
}
}  // namespace

void RuntimeMenuBar::draw_pause_banner() {
    if (!hooks_.host_paused || !*hooks_.host_paused) return;
    const float s = win_->ui_scale();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const std::string keys = shortcut(kActPause);
    const std::string banner =
        keys.empty() ? std::string(tr("PAUSADO  \xE2\x80\x94  Jogo > Continuar"))
                     : tr_fill("PAUSADO  \xE2\x80\x94  {0} para continuar", {keys});
    const char* text = banner.c_str();
    const float pad = 10.0f * s;
    const float wrap = notice_wrap(text, display.x, pad, s);
    const ImVec2 ts = ImGui::CalcTextSize(text, nullptr, false, wrap > 0.0f ? wrap : -1.0f);
    const float top = (win_->menu_bar_shown() ? ImGui::GetFrameHeight() : 0.0f) + 12.0f * s;
    const ImVec2 p0((display.x - ts.x) * 0.5f - pad, top);
    const ImVec2 p1((display.x + ts.x) * 0.5f + pad, top + ts.y + pad * 1.2f);
    dl->AddRectFilled(p0, p1, IM_COL32(10, 10, 14, 220), 6.0f * s);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p0.x + pad, p0.y + pad * 0.6f),
                IM_COL32(255, 255, 255, 255), text, nullptr, wrap);
}

void RuntimeMenuBar::draw_fps() {
    if (!win_->fps_readout()) return;
    const float s = win_->ui_scale();
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.1f FPS", static_cast<double>(win_->measured_fps()));
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const ImVec2 ts = ImGui::CalcTextSize(buf);
    const float pad = 6.0f * s;
    const float top = (win_->menu_bar_shown() ? ImGui::GetFrameHeight() : 0.0f) + 6.0f * s;
    const ImVec2 p1(display.x - 6.0f * s, top + ts.y + pad);
    const ImVec2 p0(p1.x - ts.x - 2.0f * pad, top);
    dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 160), 4.0f * s);
    dl->AddText(ImVec2(p0.x + pad, p0.y + pad * 0.5f), IM_COL32(120, 255, 140, 255), buf);
}

void RuntimeMenuBar::draw_toasts() {
    const double t = now_s();
    const float s = win_->ui_scale();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    float y = display.y - 24.0f * s;
    for (const auto& toast : toasts_) {
        if (toast.until <= t || toast.text.empty()) continue;
        const double left = toast.until - t;
        const float alpha = static_cast<float>(std::clamp(left / 0.6, 0.0, 1.0));
        const float pad = 10.0f * s;
        const float wrap = notice_wrap(toast.text.c_str(), display.x, pad, s);
        const ImVec2 ts = ImGui::CalcTextSize(toast.text.c_str(), nullptr, false, wrap > 0.0f ? wrap : -1.0f);
        const ImVec2 p0((display.x - ts.x) * 0.5f - pad, y - ts.y - pad * 1.2f);
        const ImVec2 p1((display.x + ts.x) * 0.5f + pad, y);
        dl->AddRectFilled(p0, p1, IM_COL32(12, 12, 16, static_cast<int>(215 * alpha)),
                          6.0f * s);
        dl->AddRect(p0, p1, IM_COL32(255, 255, 255, static_cast<int>(40 * alpha)),
                    6.0f * s);
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p0.x + pad, p0.y + pad * 0.6f),
                    IM_COL32(255, 255, 255, static_cast<int>(255 * alpha)),
                    toast.text.c_str(), nullptr, wrap);
        y = p0.y - 6.0f * s;
    }
}

}  // namespace gbarecomp

#endif  // GBARECOMP_RUNTIME_UI
