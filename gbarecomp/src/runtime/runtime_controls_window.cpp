// runtime_controls_window.cpp — see runtime_controls_window.h. [controls]

#include "runtime_controls_window.h"

#if defined(GBARECOMP_RUNTIME_UI) && defined(GBARECOMP_HAVE_SDL2)

#include "host_window.h"
#include "input_bindings.h"

#include "imgui.h"
#include "imgui_internal.h"  // SetFocusID: nav cursor on the first slot
#include "ui_text.h"
#include "ui_wrap.h"

#include <SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

namespace gbarecomp {
namespace {

double now_s() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Display order (the GBA buttons as the player thinks of them, then the
// host hotkeys).
constexpr int kOrder[] = {
    kActA, kActB, kActL, kActR, kActStart, kActSelect,
    kActUp, kActDown, kActLeft, kActRight,
    kActToggleMenu, kActPause, kActResetGame,
    kActFullscreen, kActShowFps,
};

bool is_direction(int a) {
    return a == kActUp || a == kActDown || a == kActLeft || a == kActRight;
}

bool is_left_stick_code(int code) {
    if (code < kPadAxisBase) return false;
    const int axis = (code - kPadAxisBase) / 2;
    return axis == SDL_CONTROLLER_AXIS_LEFTX || axis == SDL_CONTROLLER_AXIS_LEFTY;
}

bool action_visible(int a) {
    // Fixed GBA buttons (InputPresentation::fixed_gba) are not rebindable and
    // have no row.
    return !input_action_fixed(a);
}

// Actions a binding can collide with: every visible row plus the fixed
// buttons, which stay bound although they have no row.
bool action_bound_live(int a) {
    return action_visible(a) || input_action_fixed(a);
}

// Name of a colliding action in a conflict text.
std::string conflict_name(int a) {
    std::string n = input_action_label(a);
    if (input_action_fixed(a))
        n += tr_fill(" (botão {0} fixo)", {input_action_button_name(a)});
    return n;
}

// "Também usado em: ..." for a keyboard slot, or "" when it is unique.
std::string key_conflict(const InputBindingSet& set, int a, int slot) {
    const KeyBinding& k = set.key[a][slot];
    if (!k.bound()) return {};
    std::string list;
    const bool ga = input_action_is_gba(a);
    for (int b = 0; b < kActCount; ++b) {
        if (b == a || !action_bound_live(b)) continue;
        for (int t = 0; t < kBindSlots; ++t) {
            const KeyBinding& o = set.key[b][t];
            if (!o.bound() || o.scancode != k.scancode) continue;
            const bool gb = input_action_is_gba(b);
            bool clash;
            if (ga && gb) {
                clash = true;
            } else if (ga != gb) {
                // A modifier hotkey masks the game button while its
                // modifiers are held (host_window pump), so only a plain
                // hotkey on a game key really collides.
                clash = (ga ? o : k).mods == 0;
            } else {
                clash = o.mods == k.mods;
            }
            if (!clash) continue;
            if (!list.empty()) list += ", ";
            list += conflict_name(b);
            break;
        }
    }
    std::string out;
    if (!list.empty()) out = tr_fill("Também usado em: {0}.", {list});
    return out;
}

std::string pad_conflict(const HostWindow& win, const InputBindingSet& set, int a, int slot) {
    // Compare the physical buttons: the positional "top face" code collides
    // with the label code it resolves to on the connected pad.
    const int style = win.controller_style();
    const int code = pad_resolve(set.pad[a][slot], style);
    if (code == kPadNone) return {};
    std::string list;
    for (int b = 0; b < kActCount; ++b) {
        if (b == a || !action_bound_live(b)) continue;
        for (int t = 0; t < kBindSlots; ++t) {
            if (pad_resolve(set.pad[b][t], style) != code) continue;
            if (!list.empty()) list += ", ";
            list += conflict_name(b);
            break;
        }
    }
    std::string out;
    if (!list.empty()) out = tr_fill("Também usado em: {0}.", {list});
    if (set.analog_move && is_left_stick_code(code) && !is_direction(a)) {
        if (!out.empty()) out += "\n";
        out += tr("O analógico esquerdo também move o personagem "
               "(\"Mover com o analógico esquerdo\" está ligado).");
    }
    return out;
}

void tooltip(const char* text) {
    if (!text || !*text) return;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
        ui_text(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

const char* style_name(int style) {
    switch (style) {
        case kPadStyleNintendo: return tr("padrão Nintendo");
        case kPadStylePlayStation: return tr("padrão PlayStation");
        case kPadStyleXbox: return tr("padrão Xbox");
        default: return tr("genérico");
    }
}

}  // namespace

void RuntimeControlsWindow::close(HostWindow& win) {
    if (capturing_) win.cancel_binding_capture();
    capturing_ = false;
    open_ = false;
}

void RuntimeControlsWindow::apply(HostWindow& win, const char* what) {
    win.save_input_bindings();
    if (what && *what) {
        status_ = what;
        status_until_ = now_s() + 3.0;
    }
}

void RuntimeControlsWindow::start_capture(HostWindow& win, int action, int slot, bool pad) {
    cap_action_ = action;
    cap_slot_ = slot;
    cap_pad_ = pad;
    // Started from the keyboard/controller (nav activation, not a click):
    // show the nav cursor on the slot again once the prompt is over.
    cap_from_nav_ = GImGui->NavActivateId != 0;
    capturing_ = true;
    open_capture_popup_ = true;
    win.begin_binding_capture(pad, !input_action_is_gba(action));
}

void RuntimeControlsWindow::draw(HostWindow& win) {
    if (!open_) return;
    const float s = win.ui_scale();
    const ImVec2 display = ImGui::GetIO().DisplaySize;

    // A finished capture: assign, clear or nothing (cancelled).
    if (capturing_) {
        KeyBinding key;
        int pad = kPadNone;
        const int r = win.take_binding_capture(&key, &pad);
        if (r || !win.binding_capture_active()) {
            capturing_ = false;
            restore_nav_cursor_ = cap_from_nav_;
            if (r == 1 || r == 3) {
                InputBindingSet set = win.input_bindings();
                const char* slot_name = cap_slot_ == 0 ? "main" : "alternative";
                if (cap_pad_) set.pad[cap_action_][cap_slot_] = r == 1 ? pad : kPadNone;
                else {
                    if (input_action_is_gba(cap_action_)) key.mods = 0;
                    set.key[cap_action_][cap_slot_] = r == 1 ? key : KeyBinding{};
                }
                win.set_input_bindings(set);
                std::fprintf(stderr, "[controls] %s %s %s = %s\n",
                             input_action_ini_key(cap_action_),
                             cap_pad_ ? "controller" : "keyboard", slot_name,
                             cap_pad_ ? pad_binding_token(set.pad[cap_action_][cap_slot_]).c_str()
                                      : key_binding_token(set.key[cap_action_][cap_slot_]).c_str());
                apply(win, r == 1 ? tr("Atribuição salva.") : tr("Campo limpo."));
            }
        }
    }

    const ImVec2 size(std::min(display.x - 24.0f * s, 800.0f * s),
                      std::min(display.y - 24.0f * s, 660.0f * s));
    ImGui::SetNextWindowSize(size, ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (just_opened_) {
        ImGui::SetNextWindowFocus();
        just_opened_ = false;
    }
    // ImGui hides the nav cursor while navigation is off (during a capture
    // and until the bound key/button is released); bring it back on the slot
    // as soon as navigation is on again, so the D-pad continues from there.
    if (restore_nav_cursor_ && !capturing_ &&
        (ImGui::GetIO().ConfigFlags &
         (ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad))) {
        ImGui::SetNavCursorVisible(true);
        restore_nav_cursor_ = false;
    }
    bool keep = true;
    if (ImGui::Begin(tr("Configurar controles"), &keep,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        // Tighter rows than the bar's style, so the default 720x480 window
        // shows more of the table.
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * s, 4.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, 3.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f * s, 1.0f * s));
        // Small windows: the stick panel collapses to a single row.
        const bool compact = ImGui::GetWindowHeight() < 600.0f * s;
        const bool pad_connected = win.controller_connected();
        const int style = win.controller_style();
        if (pad_connected) {
            ImGui::Text(tr("Controle: %s"), win.controller_name().c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", style_name(style));
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), tr("Nenhum controle conectado"));
            ImGui::SameLine();
            ImGui::TextDisabled(tr("Conecte um controle para atribuir botões."));
        }
        // Controller L/R (shoulders) switch tabs; the D-pad stays on the rows.
        if (!capturing_ && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad)) {
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) tab_request_ = 0;
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) tab_request_ = 1;
        }
        if (ImGui::BeginTabBar("##controls_tabs")) {
            const int req = tab_request_;
            tab_request_ = -1;
            if (ImGui::BeginTabItem(tr("Teclado"), nullptr,
                                    req == 0 ? ImGuiTabItemFlags_SetSelected : 0)) {
                if (tab_ != 0) focus_first_frames_ = 2;
                tab_ = 0;
                draw_table(win, false, style);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(tr("Controle"), nullptr,
                                    req == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
                if (tab_ != 1) focus_first_frames_ = 2;
                tab_ = 1;
                draw_analog(win, compact);
                draw_table(win, true, style);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        // Capture prompt (modal: dims the window; the mouse can cancel).
        if (open_capture_popup_) {
            ImGui::OpenPopup(tr("Nova atribuição"));
            open_capture_popup_ = false;
        }
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal(tr("Nova atribuição"), nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize |
                                       ImGuiWindowFlags_NoSavedSettings)) {
            if (!capturing_) {
                ImGui::CloseCurrentPopup();
            } else {
                ImGui::Text("%s  \xE2\x80\x94  %s (%s)", input_action_label(cap_action_),
                            cap_pad_ ? tr("Controle") : tr("Teclado"),
                            cap_slot_ == 0 ? tr("principal") : tr("alternativa"));
                ImGui::Spacing();
                ImGui::TextColored(ImVec4(1.0f, 0.86f, 0.40f, 1.0f), "%s",
                                   cap_pad_ ? tr("Pressione um botão do controle")
                                            : tr("Pressione uma tecla"));
                if (!cap_pad_ && !input_action_is_gba(cap_action_))
                    ImGui::TextDisabled(tr("Pode combinar com Ctrl, Alt ou Shift."));
                if (cap_pad_)
                    ImGui::TextDisabled(tr("Botões, direcional, gatilhos e direções dos "
                                        "analógicos valem."));
                ImGui::Spacing();
                const double left = std::ceil(win.binding_capture_seconds_left());
                if (cap_pad_) {
                    // Every controller button is assignable here, so only the
                    // keyboard, the mouse or the timeout end the prompt.
                    ImGui::TextDisabled(tr("Teclado: Esc cancela, Delete limpa  "
                                        "\xE2\x80\xA2  cancela automaticamente em %.0f s"), left);
                } else {
                    ImGui::TextDisabled(tr("Esc cancela  \xE2\x80\xA2  Delete limpa  "
                                        "\xE2\x80\xA2  cancela automaticamente em %.0f s"), left);
                    ImGui::TextDisabled(tr("Qualquer botão do controle também cancela."));
                }
                if (ImGui::Button(tr("Cancelar"))) win.cancel_binding_capture();
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar(3);
    }
    ImGui::End();
    if (!keep) close(win);
}

void RuntimeControlsWindow::draw_analog(HostWindow& win, bool compact) {
    const float s = win.ui_scale();
    InputBindingSet set = win.input_bindings();
    if (ImGui::Checkbox(tr("Mover com o analógico esquerdo"), &set.analog_move)) {
        win.set_input_bindings(set);
        apply(win, set.analog_move ? tr("Analógico esquerdo ligado.") : tr("Analógico esquerdo desligado."));
    }
    tooltip(tr("O analógico esquerdo move o personagem em 8 direções, junto com o "
            "direcional (os dois funcionam ao mesmo tempo)."));
    ImGui::SameLine();
    ImGui::SetNextItemWidth((compact ? 120.0f : 180.0f) * s);
    float dz = set.analog_deadzone * 100.0f;
    ImGui::BeginDisabled(!set.analog_move);
    if (ImGui::SliderFloat(tr("Zona morta"), &dz, 5.0f, 60.0f, "%.0f%%",
                           ImGuiSliderFlags_AlwaysClamp)) {
        set.analog_deadzone = std::round(dz) / 100.0f;
        win.set_input_bindings(set);   // live; saved when the slider is let go
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) apply(win, tr("Zona morta salva."));
    ImGui::EndDisabled();
    tooltip(tr("Quanto o analógico precisa ser inclinado antes de mover o "
            "personagem. Aumente se ele andar sozinho."));

    // Live stick readout: outer ring, deadzone ring, stick position, and the
    // direction the game would receive.
    float x = 0.0f, y = 0.0f;
    uint16_t dirs = 0;
    win.controller_left_stick(&x, &y, &dirs);
    std::string dir_text;
    auto add = [&](const char* t) {
        if (!dir_text.empty()) dir_text += " + ";
        dir_text += t;
    };
    if (dirs & (1u << kActUp)) add(tr("Cima"));
    if (dirs & (1u << kActDown)) add(tr("Baixo"));
    if (dirs & (1u << kActLeft)) add(tr("Esquerda"));
    if (dirs & (1u << kActRight)) add(tr("Direita"));
    const std::string dir_line =
        tr_fill("Direção: {0}", {dir_text.empty() ? std::string(tr("nenhuma")) : dir_text});
    // Right stick (round 19): the camera peek, its dead zone and its ring.
    if (ImGui::Checkbox(tr("Mover a câmera com o analógico direito"), &set.rstick_camera)) {
        win.set_input_bindings(set);
        apply(win, set.rstick_camera ? tr("Câmera do analógico direito ligada.")
                                     : tr("Câmera do analógico direito desligada."));
    }
    tooltip(tr("Segure o analógico direito para olhar um pouco em volta do personagem "
            "enquanto explora o mapa; ao soltar, a câmera volta."));
    ImGui::SameLine();
    ImGui::SetNextItemWidth((compact ? 120.0f : 180.0f) * s);
    float rdz = set.rstick_deadzone * 100.0f;
    ImGui::BeginDisabled(!set.rstick_camera);
    if (ImGui::SliderFloat(tr("Zona morta##rstick"), &rdz, 5.0f, 60.0f, "%.0f%%",
                           ImGuiSliderFlags_AlwaysClamp)) {
        set.rstick_deadzone = std::round(rdz) / 100.0f;
        win.set_input_bindings(set);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) apply(win, tr("Zona morta salva."));
    ImGui::EndDisabled();
    tooltip(tr("Quanto o analógico direito precisa ser inclinado antes de mover a câmera."));
    // Live readouts, both sticks side by side on their own row (round 19, the
    // user: the frame-high rings were tiny): outer ring, dead-zone ring, the
    // stick, and what the game does with it (no raw x/y).
    {
        float rx = 0.0f, ry = 0.0f;
        win.controller_right_stick(&rx, &ry);
        const bool moving = set.rstick_camera && std::sqrt(rx * rx + ry * ry) >= set.rstick_deadzone;
        const float r = (compact ? 22.0f : 30.0f) * s;
        const float pad = 3.0f * s;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        auto ring = [&](float sx, float sy, float dz, bool active, const char* title, const char* line) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const ImVec2 c(p.x + r + pad, p.y + r + pad);
            dl->AddCircleFilled(c, r, IM_COL32(0, 0, 0, 60), 40);
            dl->AddCircle(c, r, IM_COL32(255, 255, 255, 110), 40, 2.0f * s);
            dl->AddCircle(c, r * dz, IM_COL32(255, 200, 80, 150), 32, 1.5f * s);
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), IM_COL32(255, 255, 255, 30), 1.0f);
            dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), IM_COL32(255, 255, 255, 30), 1.0f);
            dl->AddCircleFilled(ImVec2(c.x + sx * r, c.y + sy * r), 5.0f * s,
                                active ? IM_COL32(110, 200, 255, 255) : IM_COL32(210, 210, 210, 220));
            ImGui::Dummy(ImVec2(2.0f * r + 2.0f * pad, 2.0f * r + 2.0f * pad));
            ImGui::SameLine();
            ImGui::BeginGroup();
            ImGui::Dummy(ImVec2(0.0f, r - ImGui::GetTextLineHeight()));
            ImGui::TextUnformatted(title);
            ImGui::TextDisabled("%s", line);
            ImGui::EndGroup();
        };
        // (the right ring at a fixed column: the widest direction text does not
        // push it sideways)
        const float x0 = ImGui::GetCursorPosX();
        const float col = 2.0f * r + 2.0f * pad + ImGui::GetStyle().ItemSpacing.x +
                          ImGui::CalcTextSize(tr("Direção: Esquerda + Baixo")).x + 32.0f * s;
        ring(x, y, set.analog_deadzone, dirs != 0, tr("Analógico esquerdo"), dir_line.c_str());
        ImGui::SameLine(x0 + col);
        ring(rx, ry, set.rstick_deadzone, moving, tr("Analógico direito"),
             !set.rstick_camera ? tr("Câmera: desligada") : moving ? tr("Câmera: movendo") : tr("Câmera: parada"));
    }
    ImGui::Separator();
}

void RuntimeControlsWindow::draw_table(HostWindow& win, bool pad, int style) {
    const float s = win.ui_scale();
    const InputBindingSet set = win.input_bindings();
    const bool pad_connected = win.controller_connected();

    // Controller A/B/Y and the shoulders by label (X/O/triangle and L1/R1 on
    // a PlayStation pad).
    const std::string pa = pad_binding_display(SDL_CONTROLLER_BUTTON_A, style);
    const std::string pb = pad_binding_display(SDL_CONTROLLER_BUTTON_B, style);
    const std::string py = pad_binding_display(SDL_CONTROLLER_BUTTON_Y, style);
    const std::string tabs =
        pad_binding_display(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, style) + "/" +
        pad_binding_display(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, style);
    std::string hint;
    if (pad) {
        hint = tr_fill("{0}: atribuir  \xE2\x80\xA2  {1}: limpar  \xE2\x80\xA2  {2}: trocar de aba  "
                       "\xE2\x80\xA2  {3}: fechar.", {pa, py, tabs, pb});
    } else {
        hint = tr("Clique em um campo e pressione a nova tecla. Para limpar, use Delete ou o "
               "botão direito do mouse.");
    }
    // Fixed GBA buttons have no row: say where they are.
    for (int a = 0; a < kActGbaCount; ++a) {
        if (!input_action_fixed(a)) continue;
        const std::string where = pad ? input_action_pad_summary(set, a, style)
                                      : input_action_key_summary(set, a);
        hint += tr_fill(where.empty() ? " O botão {0} é fixo."
                        : pad         ? " O botão {0} é fixo no {1}."
                                      : " O botão {0} é fixo na tecla {1}.",
                        {input_action_button_name(a), where});
    }
    // Footer height as measured last frame (buttons, status/conflict line and
    // the wrapped hint); a first estimate before that.
    const float line = ImGui::GetTextLineHeightWithSpacing();
    const ImGuiStyle& st = ImGui::GetStyle();
    float footer = footer_h_[pad ? 1 : 0];
    if (footer <= 0.0f) {
        const float hint_h = ImGui::CalcTextSize(hint.c_str(), nullptr, false,
                                                 ImGui::GetContentRegionAvail().x).y;
        footer = ImGui::GetFrameHeightWithSpacing() + hint_h + st.ItemSpacing.y;
    }
    const float table_h = std::max(ImGui::GetContentRegionAvail().y - footer, 4.0f * line);
    int conflicts = 0;
    std::string focused_conflict;   // what the nav-focused slot collides with
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable(pad ? "##pad_table" : "##key_table", 3, flags,
                          ImVec2(0.0f, table_h))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        const InputPresentation& pres = input_presentation();
        ImGui::TableSetupColumn(pres.name_column_title && *pres.name_column_title
                                    ? pres.name_column_title : tr("Ação"),
                                ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableSetupColumn(tr("Principal"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn(tr("Alternativa"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        // Plain-text header row: TableHeadersRow() would make the headers
        // navigation targets, which only gets in the way of the D-pad.
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        for (int c = 0; c < 3; ++c) {
            ImGui::TableSetColumnIndex(c);
            ImGui::TextUnformatted(ImGui::TableGetColumnName(c));
        }
        bool hotkeys_header = false;
        bool gba_header = false;
        bool first_slot = true;
        for (const int a : kOrder) {
            if (!action_visible(a)) continue;
            const bool gba = input_action_is_gba(a);
            if ((gba && !gba_header) || (!gba && !hotkeys_header)) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextColored(ImVec4(0.55f, 0.75f, 1.0f, 1.0f), "%s",
                                   gba ? (pres.gba_section_title && *pres.gba_section_title
                                              ? pres.gba_section_title : tr("Botões do GBA"))
                                       : tr("Atalhos"));
                (gba ? gba_header : hotkeys_header) = true;
            }
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(input_action_label(a));
            for (int slot = 0; slot < kBindSlots; ++slot) {
                ImGui::TableSetColumnIndex(1 + slot);
                ImGui::PushID(a * 8 + slot + (pad ? 4 : 0));
                const std::string name = pad ? pad_binding_display(set.pad[a][slot], style)
                                             : key_binding_display(set.key[a][slot]);
                const std::string conflict = pad ? pad_conflict(win, set, a, slot)
                                                 : key_conflict(set, a, slot);
                if (!conflict.empty()) {
                    ++conflicts;
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.16f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.70f, 0.24f, 0.20f, 1.0f));
                }
                // "###": the ID ignores the visible name, so the nav cursor
                // stays on the slot when its binding is cleared or replaced.
                const std::string label =
                    (name.empty() ? std::string("\xE2\x80\x94") : name) + "###slot";
                const bool disabled = pad && !pad_connected;
                ImGui::BeginDisabled(disabled);
                if (ImGui::Button(label.c_str(), ImVec2(-1.0f, 0.0f)) && !capturing_)
                    start_capture(win, a, slot, pad);
                ImGui::EndDisabled();
                // Keyboard/controller users land on the first slot when the
                // window (or a tab) opens. (SetKeyboardFocusHere() would also
                // activate the button, i.e. start a capture.)
                if (first_slot && focus_first_frames_ > 0 && !capturing_) {
                    if (--focus_first_frames_ == 0) {
                        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                        ImGui::SetNavCursorVisible(true);
                    }
                }
                first_slot = false;
                if (!conflict.empty()) ImGui::PopStyleColor(2);
                const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
                if (hovered && !conflict.empty()) tooltip(conflict.c_str());
                const bool focused = ImGui::IsItemFocused();
                if (focused && !conflict.empty() && GImGui->NavCursorVisible)
                    focused_conflict = conflict;
                const bool clear_mouse = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
                // Controller Y (by label) clears. The menu bar owns
                // GamepadFaceUp every frame (RuntimeMenuBar::draw), so ImGui's
                // own nav never treats Y as "activate", which would start a
                // new assignment instead.
                const bool clear_key = focused &&
                                       (ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
                                        ImGui::IsKeyPressed(ImGuiKey_Backspace, false) ||
                                        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false));
                if ((clear_mouse || clear_key) && !capturing_ && !name.empty()) {
                    InputBindingSet next = win.input_bindings();
                    if (pad) next.pad[a][slot] = kPadNone;
                    else next.key[a][slot] = KeyBinding{};
                    win.set_input_bindings(next);
                    std::fprintf(stderr, "[controls] %s %s slot %d cleared\n",
                                 input_action_ini_key(a), pad ? "controller" : "keyboard",
                                 slot + 1);
                    apply(win, tr("Campo limpo."));
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    const float footer_top = ImGui::GetCursorPosY();
    if (ImGui::Button(pad ? tr("Restaurar padrões do controle") : tr("Restaurar padrões do teclado"))) {
        InputBindingSet next = win.input_bindings();
        if (pad) input_bindings_reset_pad(next);
        else input_bindings_reset_keyboard(next);
        win.set_input_bindings(next);
        std::fprintf(stderr, "[controls] %s defaults restored\n", pad ? "controller" : "keyboard");
        apply(win, pad ? tr("Padrões do controle restaurados.") : tr("Padrões do teclado restaurados."));
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Fechar"))) close(win);
    const ImVec4 orange(1.0f, 0.62f, 0.35f, 1.0f);
    if (!status_.empty() && now_s() < status_until_) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.55f, 1.0f), "%s", status_.c_str());
    } else if (conflicts > 0) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(orange, conflicts == 1
                               ? tr("%d campo em conflito (selecione ou passe o mouse para ver)")
                               : tr("%d campos em conflito (selecione ou passe o mouse para ver)"), conflicts);
    }
    ImGui::PushTextWrapPos(0.0f);
    // The nav-focused slot's conflict, readable without a mouse.
    if (!focused_conflict.empty())
        ImGui::TextColored(orange, tr("Campo selecionado: %s"), focused_conflict.c_str());
    ui_text(hint.c_str(), ImGuiCol_TextDisabled);
    ImGui::PopTextWrapPos();
    footer_h_[pad ? 1 : 0] = ImGui::GetCursorPosY() - footer_top;
    (void)s;
}

}  // namespace gbarecomp

#endif  // GBARECOMP_RUNTIME_UI && GBARECOMP_HAVE_SDL2
