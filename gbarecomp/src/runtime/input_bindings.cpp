// input_bindings.cpp — see input_bindings.h. [controls]

#include "input_bindings.h"
#include "ui_text.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <utility>
#include <vector>

#if defined(GBARECOMP_HAVE_SDL2)
#include <SDL.h>
#endif

namespace gbarecomp {

namespace {

struct ActionInfo {
    const char* ini_key;
    const char* label;
};

// Indexed by InputAction. Names only, no parenthesised descriptions: how an
// action is used (fixed) is shown next to it where it matters.
constexpr ActionInfo kActions[kActCount] = {
    {"a", "Botão A"},
    {"b", "Botão B"},
    {"select", "Select"},
    {"start", "Start"},
    {"right", "Direita"},
    {"left", "Esquerda"},
    {"up", "Cima"},
    {"down", "Baixo"},
    {"r", "Botão R"},
    {"l", "Botão L"},
    {"toggle_menu", "Abrir/fechar barra de menu"},
    {"pause", "Pausar/continuar"},
    {"fullscreen", "Tela cheia"},
    {"show_fps", "Mostrar FPS"},
    {"reset_game", "Reiniciar jogo"},
};

// The GBA buttons' own names (KEYINPUT order).
constexpr const char* kButtonNames[kActGbaCount] = {
    "A", "B", "Select", "Start", "Direita", "Esquerda", "Cima", "Baixo", "R", "L",
};

InputPresentation g_presentation;

// Comment lines input_bindings_save writes above its own sections. Matched
// exactly on the next save and dropped before they are written again.
constexpr const char* kGeneratedComments[] = {
    "# Segunda tecla de cada botão do GBA (Controles > Configurar controles).",
    "# Atalhos do teclado (duas teclas por ação: <ação> e <ação>_2).",
    "# Modificadores: Ctrl+, Alt+, Shift+ (ex.: Shift+P).",
    "# Controle (nomes de botão do SDL: a b x y back guide start leftstick",
    "# rightstick leftshoulder rightshoulder dpup dpdown dpleft dpright misc1",
    "# touchpad; eixos: leftx- leftx+ lefty- lefty+ rightx- rightx+ righty-",
    "# righty+ lefttrigger righttrigger). A/B/X/Y seguem as letras impressas",
    "# no controle (Nintendo: X = botão de cima).",
};

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> read_lines(const std::string& path, bool* exists) {
    std::vector<std::string> lines;
    std::ifstream f(path, std::ios::binary);
    if (exists) *exists = static_cast<bool>(f);
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

bool header_name(const std::string& line, std::string* name) {
    const std::string t = trim(line);
    if (t.size() < 2 || t.front() != '[') return false;
    const auto close = t.find(']');
    if (close == std::string::npos) return false;
    if (name) *name = t.substr(1, close - 1);
    return true;
}

// Section -> lowercase key -> value ("#" starts a comment, as in the
// launcher's reader).
using IniSection = std::map<std::string, std::string>;
IniSection ini_section(const std::vector<std::string>& lines, const char* section) {
    IniSection out;
    bool in = false;
    const std::string want = lower(section);
    for (const auto& line : lines) {
        std::string name;
        if (header_name(line, &name)) {
            in = lower(name) == want;
            continue;
        }
        if (!in) continue;
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string val = t.substr(eq + 1);
        // Inline comments: a '#' that follows whitespace. (A bare "#" value
        // is not a key name SDL knows, so nothing legitimate is lost.)
        for (std::size_t i = 1; i < val.size(); ++i) {
            if (val[i] == '#' && (val[i - 1] == ' ' || val[i - 1] == '\t')) {
                val.resize(i);
                break;
            }
        }
        out[lower(trim(t.substr(0, eq)))] = trim(val);
    }
    return out;
}

const std::string* find(const IniSection& s, const std::string& key) {
    auto it = s.find(key);
    return it == s.end() ? nullptr : &it->second;
}

#if defined(GBARECOMP_HAVE_SDL2)
unsigned own_mod_bit(int scancode) {
    switch (scancode) {
        case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return kModCtrl;
        case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return kModShift;
        case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return kModAlt;
        default: return 0;
    }
}

// SDL_GetScancodeFromName plus the lowercase aliases recomp-ui's keybinds.c
// accepts, so a file either side writes round-trips identically.
int scancode_from_name(const std::string& name) {
    if (name.empty()) return 0;
    SDL_Scancode sc = SDL_GetScancodeFromName(name.c_str());
    if (sc != SDL_SCANCODE_UNKNOWN) return sc;
    const std::string b = lower(name);
    if (b == "enter" || b == "return") return SDL_SCANCODE_RETURN;
    if (b == "tab") return SDL_SCANCODE_TAB;
    if (b == "space") return SDL_SCANCODE_SPACE;
    if (b == "lshift") return SDL_SCANCODE_LSHIFT;
    if (b == "rshift") return SDL_SCANCODE_RSHIFT;
    if (b == "lctrl") return SDL_SCANCODE_LCTRL;
    if (b == "rctrl") return SDL_SCANCODE_RCTRL;
    if (b == "lalt") return SDL_SCANCODE_LALT;
    if (b == "ralt") return SDL_SCANCODE_RALT;
    if (b == "backslash") return SDL_SCANCODE_BACKSLASH;
    if (b == "escape" || b == "esc") return SDL_SCANCODE_ESCAPE;
    if (b == "backspace") return SDL_SCANCODE_BACKSPACE;
    return 0;
}

// [KeyMap] value ("Alt+Return", "F", "" = unbound): SDL keycode names.
KeyBinding parse_keymap_value(const std::string& value) {
    KeyBinding k;
    std::string v = trim(value);
    unsigned mods = 0;
    for (;;) {
        if (v.rfind("Ctrl+", 0) == 0) { mods |= kModCtrl; v.erase(0, 5); }
        else if (v.rfind("Alt+", 0) == 0) { mods |= kModAlt; v.erase(0, 4); }
        else if (v.rfind("Shift+", 0) == 0) { mods |= kModShift; v.erase(0, 6); }
        else break;
    }
    if (v.empty()) return k;
    const SDL_Keycode key = SDL_GetKeyFromName(v.c_str());
    if (key == SDLK_UNKNOWN) return k;
    const SDL_Scancode sc = SDL_GetScancodeFromKey(key);
    if (sc == SDL_SCANCODE_UNKNOWN) return k;
    k.scancode = sc;
    k.mods = mods;
    return k;
}
#endif

}  // namespace

InputBindingSet::InputBindingSet() {
    for (auto& row : key) for (auto& k : row) k = KeyBinding{};
    for (auto& row : pad) for (int& p : row) p = kPadNone;
}

const char* input_action_ini_key(int action) {
    return action >= 0 && action < kActCount ? kActions[action].ini_key : "";
}

const char* input_action_label(int action) {
    if (action >= 0 && action < kActGbaCount && g_presentation.gba_labels[action] &&
        g_presentation.gba_labels[action][0])
        return tr(g_presentation.gba_labels[action]);
    return action >= 0 && action < kActCount ? tr(kActions[action].label) : "";
}

const char* input_action_button_name(int action) {
    return action >= 0 && action < kActGbaCount ? tr(kButtonNames[action]) : "";
}

bool input_action_is_gba(int action) { return action >= 0 && action < kActGbaCount; }

void input_set_presentation(const InputPresentation& p) { g_presentation = p; }

const InputPresentation& input_presentation() { return g_presentation; }

bool input_action_fixed(int action) {
    return action >= 0 && action < kActGbaCount &&
           (g_presentation.fixed_gba & (1u << action)) != 0;
}

bool input_bindings_apply_fixed(InputBindingSet& set) {
    if (!g_presentation.fixed_gba) return false;
    const InputBindingSet d = input_bindings_defaults();
    bool changed = false;
    for (int a = 0; a < kActGbaCount; ++a) {
        if (!input_action_fixed(a)) continue;
        for (int s = 0; s < kBindSlots; ++s) {
            const KeyBinding k = s == 0 ? d.key[a][0] : KeyBinding{};
            const int p = s == 0 ? d.pad[a][0] : kPadNone;
            if (!(set.key[a][s] == k) || set.pad[a][s] != p) changed = true;
            set.key[a][s] = k;
            set.pad[a][s] = p;
        }
    }
    return changed;
}

#if defined(GBARECOMP_HAVE_SDL2)

void input_bindings_reset_keyboard(InputBindingSet& s) {
    for (auto& row : s.key) for (auto& k : row) k = KeyBinding{};
    auto set = [&](int a, int slot, int sc, unsigned mods = 0) {
        s.key[a][slot] = KeyBinding{sc, mods};
    };
    set(kActA, 0, SDL_SCANCODE_X);
    set(kActB, 0, SDL_SCANCODE_Z);
    set(kActSelect, 0, SDL_SCANCODE_RSHIFT);
    set(kActStart, 0, SDL_SCANCODE_RETURN);
    set(kActRight, 0, SDL_SCANCODE_RIGHT);
    set(kActLeft, 0, SDL_SCANCODE_LEFT);
    set(kActUp, 0, SDL_SCANCODE_UP);
    set(kActDown, 0, SDL_SCANCODE_DOWN);
    set(kActR, 0, SDL_SCANCODE_V);
    set(kActL, 0, SDL_SCANCODE_C);
    set(kActToggleMenu, 0, SDL_SCANCODE_F10);
    set(kActToggleMenu, 1, SDL_SCANCODE_ESCAPE);
    set(kActPause, 0, SDL_SCANCODE_P, kModShift);
    set(kActFullscreen, 0, SDL_SCANCODE_RETURN, kModAlt);
    set(kActFullscreen, 1, SDL_SCANCODE_F11);
    set(kActShowFps, 0, SDL_SCANCODE_F);
}

void input_bindings_reset_pad(InputBindingSet& s) {
    for (auto& row : s.pad) for (int& p : row) p = kPadNone;
    s.pad[kActA][0] = SDL_CONTROLLER_BUTTON_A;
    s.pad[kActB][0] = SDL_CONTROLLER_BUTTON_B;
    s.pad[kActSelect][0] = SDL_CONTROLLER_BUTTON_BACK;
    s.pad[kActStart][0] = SDL_CONTROLLER_BUTTON_START;
    // The TOP face button opens MOTHER 3's menu (the game's Start), the
    // "pause" button the player reaches for: Nintendo X, Xbox Y, PlayStation
    // Triangle. Positional, so it follows the pad that is connected.
    s.pad[kActStart][1] = kPadFaceNorth;
    s.pad[kActRight][0] = SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
    s.pad[kActLeft][0] = SDL_CONTROLLER_BUTTON_DPAD_LEFT;
    s.pad[kActUp][0] = SDL_CONTROLLER_BUTTON_DPAD_UP;
    s.pad[kActDown][0] = SDL_CONTROLLER_BUTTON_DPAD_DOWN;
    s.pad[kActR][0] = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    s.pad[kActL][0] = SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    s.pad[kActToggleMenu][0] = SDL_CONTROLLER_BUTTON_GUIDE;
    s.analog_move = true;
    s.analog_deadzone = 0.25f;
}

InputBindingSet input_bindings_defaults() {
    InputBindingSet s;
    input_bindings_reset_keyboard(s);
    input_bindings_reset_pad(s);
    return s;
}

std::string key_binding_token(const KeyBinding& k) {
    if (!k.bound()) return "None";
    std::string out;
    if (k.mods & kModCtrl) out += "Ctrl+";
    if (k.mods & kModAlt) out += "Alt+";
    if (k.mods & kModShift) out += "Shift+";
    const char* n = SDL_GetScancodeName(static_cast<SDL_Scancode>(k.scancode));
    if (!n || !*n) return "None";
    return out + n;
}

KeyBinding key_binding_parse(const char* text, bool allow_mods) {
    KeyBinding k;
    if (!text) return k;
    std::string v = trim(text);
    unsigned mods = 0;
    if (allow_mods) {
        for (;;) {
            const std::string lv = lower(v);
            // Never strip a bare modifier name ("Shift" alone is not a prefix).
            if (lv.rfind("ctrl+", 0) == 0 && v.size() > 5) { mods |= kModCtrl; v.erase(0, 5); }
            else if (lv.rfind("alt+", 0) == 0 && v.size() > 4) { mods |= kModAlt; v.erase(0, 4); }
            else if (lv.rfind("shift+", 0) == 0 && v.size() > 6) { mods |= kModShift; v.erase(0, 6); }
            else break;
        }
    }
    if (v.empty() || lower(v) == "none") return k;
    const int sc = scancode_from_name(v);
    if (!sc) return k;
    k.scancode = sc;
    k.mods = mods;
    return k;
}

namespace {
constexpr const char* kAxisTokens[SDL_CONTROLLER_AXIS_MAX][2] = {
    {"leftx-", "leftx+"},   {"lefty-", "lefty+"},
    {"rightx-", "rightx+"}, {"righty-", "righty+"},
    {"lefttrigger-", "lefttrigger"}, {"righttrigger-", "righttrigger"},
};
}  // namespace

int pad_resolve(int code, int style) {
    if (code == kPadFaceNorth)
        return style == kPadStyleNintendo ? SDL_CONTROLLER_BUTTON_X
                                          : SDL_CONTROLLER_BUTTON_Y;
    return code;
}

std::string pad_binding_token(int code) {
    if (code == kPadFaceNorth) return "facenorth";
    if (code >= 0 && code < SDL_CONTROLLER_BUTTON_MAX) {
        const char* n = SDL_GameControllerGetStringForButton(
            static_cast<SDL_GameControllerButton>(code));
        return n ? n : "None";
    }
    if (code >= kPadAxisBase) {
        const int enc = code - kPadAxisBase;
        const int axis = enc / 2;
        if (axis < SDL_CONTROLLER_AXIS_MAX) return kAxisTokens[axis][enc & 1];
    }
    return "None";
}

int pad_binding_parse(const char* text) {
    if (!text) return kPadNone;
    const std::string v = lower(trim(text));
    if (v.empty() || v == "none") return kPadNone;
    if (v == "facenorth" || v == "top") return kPadFaceNorth;
    for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; ++a)
        for (int d = 0; d < 2; ++d)
            if (v == kAxisTokens[a][d]) return pad_axis_code(a, d == 1);
    const SDL_GameControllerButton b = SDL_GameControllerGetButtonFromString(v.c_str());
    if (b != SDL_CONTROLLER_BUTTON_INVALID) return static_cast<int>(b);
    return kPadNone;
}

std::string key_binding_display(const KeyBinding& k) {
    if (!k.bound()) return "";
    std::string out;
    if (k.mods & kModCtrl) out += "Ctrl+";
    if (k.mods & kModAlt) out += "Alt+";
    if (k.mods & kModShift) out += "Shift+";
    switch (k.scancode) {
        case SDL_SCANCODE_RETURN: return out + "Enter";
        case SDL_SCANCODE_ESCAPE: return out + "Esc";
        case SDL_SCANCODE_SPACE: return out + tr("Espaço");
        case SDL_SCANCODE_LSHIFT: return out + tr("Shift esquerdo");
        case SDL_SCANCODE_RSHIFT: return out + tr("Shift direito");
        case SDL_SCANCODE_LCTRL: return out + tr("Ctrl esquerdo");
        case SDL_SCANCODE_RCTRL: return out + tr("Ctrl direito");
        case SDL_SCANCODE_LALT: return out + tr("Alt esquerdo");
        case SDL_SCANCODE_RALT: return out + tr("Alt direito");
        case SDL_SCANCODE_UP: return out + tr("Seta para cima");
        case SDL_SCANCODE_DOWN: return out + tr("Seta para baixo");
        case SDL_SCANCODE_LEFT: return out + tr("Seta para a esquerda");
        case SDL_SCANCODE_RIGHT: return out + tr("Seta para a direita");
        default: break;
    }
    // The label printed on the key in the active keyboard layout (ABNT2: the
    // key SDL names ";" after US QWERTY prints Ç; "[" is the ´ key). Only
    // Latin-1 characters (the UI font's range); the ini keeps the portable
    // scancode names (key_binding_token).
    {
        const SDL_Keycode kc =
            SDL_GetKeyFromScancode(static_cast<SDL_Scancode>(k.scancode));
        if (kc > 0x20 && kc != 0x7F && kc <= 0xFF && !(kc & SDLK_SCANCODE_MASK)) {
            // Lone accent marks are tiny glyphs: name them (ABNT2 dead keys).
            switch (kc) {
                case 0xB4: return out + tr("Acento agudo");
                case 0xA8: return out + tr("Trema");
                case 0x60: return out + tr("Crase");
                case 0x7E: return out + tr("Til");
                case 0x5E: return out + tr("Circunflexo");
                default: break;
            }
            unsigned cp = static_cast<unsigned>(kc);
            if (cp >= 'a' && cp <= 'z') cp -= 0x20;
            else if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) cp -= 0x20;   // ç -> Ç
            char buf[4] = {};
            if (cp < 0x80) {
                buf[0] = static_cast<char>(cp);
            } else {
                buf[0] = static_cast<char>(0xC0 | (cp >> 6));
                buf[1] = static_cast<char>(0x80 | (cp & 0x3F));
            }
            return out + buf;
        }
    }
    const char* n = SDL_GetScancodeName(static_cast<SDL_Scancode>(k.scancode));
    if (!n || !*n) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), tr("Tecla %d"), k.scancode);
        return out + buf;
    }
    std::string name = n;
    if (name.rfind("Keypad ", 0) == 0) name = "Num " + name.substr(7);
    return out + name;
}

// Short player-facing names, no parenthesised descriptions. PlayStation face
// buttons use their symbols: Cross "X", Circle "O", Square U+25A2 and
// Triangle U+25B3 (not in the Latin-1 UI font: HostWindow::load_ui_font
// draws those two into the font atlas).
std::string pad_binding_display(int code, int style) {
    if (code == kPadNone) return "";
    // The positional top face button shows the name of the button it is on
    // the connected pad (Nintendo X, Xbox Y, PlayStation triangle).
    if (code == kPadFaceNorth)
        return pad_binding_display(pad_resolve(code, style), style);
    const bool nin = style == kPadStyleNintendo;
    const bool ps = style == kPadStylePlayStation;
    const bool xb = style == kPadStyleXbox;
    if (code >= kPadAxisBase) {
        const int enc = code - kPadAxisBase;
        const int axis = enc / 2;
        const bool pos = (enc & 1) != 0;
        switch (axis) {
            case SDL_CONTROLLER_AXIS_LEFTX:
                return pos ? tr("Analógico esq. para a direita") : tr("Analógico esq. para a esquerda");
            case SDL_CONTROLLER_AXIS_LEFTY:
                return pos ? tr("Analógico esq. para baixo") : tr("Analógico esq. para cima");
            case SDL_CONTROLLER_AXIS_RIGHTX:
                return pos ? tr("Analógico dir. para a direita") : tr("Analógico dir. para a esquerda");
            case SDL_CONTROLLER_AXIS_RIGHTY:
                return pos ? tr("Analógico dir. para baixo") : tr("Analógico dir. para cima");
            case SDL_CONTROLLER_AXIS_TRIGGERLEFT:
                return nin ? "ZL" : ps ? "L2" : "LT";
            case SDL_CONTROLLER_AXIS_TRIGGERRIGHT:
                return nin ? "ZR" : ps ? "R2" : "RT";
            default: return tr("Eixo ?");
        }
    }
    switch (code) {
        case SDL_CONTROLLER_BUTTON_A: return ps ? "X" : "A";
        case SDL_CONTROLLER_BUTTON_B: return ps ? "O" : "B";
        case SDL_CONTROLLER_BUTTON_X: return ps ? "\xE2\x96\xA2" : "X";   // U+25A2
        case SDL_CONTROLLER_BUTTON_Y: return ps ? "\xE2\x96\xB3" : "Y";   // U+25B3
        case SDL_CONTROLLER_BUTTON_BACK:
            return nin ? "-" : ps ? "Share/Create" : xb ? "View" : "Back";
        case SDL_CONTROLLER_BUTTON_GUIDE:
            return nin ? "Home" : ps ? tr("Botão PS") : xb ? tr("Botão Xbox") : "Guide";
        case SDL_CONTROLLER_BUTTON_START:
            return nin ? "+" : ps ? "Options" : xb ? "Menu" : "Start";
        case SDL_CONTROLLER_BUTTON_LEFTSTICK: return xb ? "LS" : "L3";
        case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return xb ? "RS" : "R3";
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return nin ? "L" : ps ? "L1" : "LB";
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return nin ? "R" : ps ? "R1" : "RB";
        case SDL_CONTROLLER_BUTTON_DPAD_UP: return tr("Direcional para cima");
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return tr("Direcional para baixo");
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return tr("Direcional para a esquerda");
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return tr("Direcional para a direita");
        case SDL_CONTROLLER_BUTTON_MISC1:
            return nin ? tr("Captura") : ps ? tr("Microfone") : xb ? tr("Compartilhar") : "Misc";
        case SDL_CONTROLLER_BUTTON_PADDLE1: return tr("Traseiro 1");
        case SDL_CONTROLLER_BUTTON_PADDLE2: return tr("Traseiro 2");
        case SDL_CONTROLLER_BUTTON_PADDLE3: return tr("Traseiro 3");
        case SDL_CONTROLLER_BUTTON_PADDLE4: return tr("Traseiro 4");
        case SDL_CONTROLLER_BUTTON_TOUCHPAD: return "Touchpad";
        default: {
            char buf[32];
            std::snprintf(buf, sizeof(buf), tr("Botão %d"), code);
            return buf;
        }
    }
}

bool key_mods_match(const KeyBinding& k, unsigned held_mods) {
    const unsigned held = held_mods & ~own_mod_bit(k.scancode);
    return held == (k.mods & (kModCtrl | kModShift | kModAlt));
}

void input_bindings_load(InputBindingSet& set, const std::string& keybinds_path,
                         const std::string& config_path) {
    bool kb_exists = false;
    const auto kb_lines = read_lines(keybinds_path, &kb_exists);
    const auto cfg_lines = read_lines(config_path, nullptr);
    const IniSection p1 = ini_section(kb_lines, "player1");
    const IniSection p1alt = ini_section(kb_lines, "player1_alt");
    const IniSection hk = ini_section(kb_lines, "hotkeys");
    const IniSection pad = ini_section(kb_lines, "controller");
    const IniSection keymap = ini_section(cfg_lines, "KeyMap");

    for (int a = 0; a < kActGbaCount; ++a) {
        const std::string k = input_action_ini_key(a);
        // "None"/unknown names unbind, as the historical reader did.
        if (const std::string* v = find(p1, k)) set.key[a][0] = key_binding_parse(v->c_str(), false);
        if (const std::string* v = find(p1alt, k)) set.key[a][1] = key_binding_parse(v->c_str(), false);
    }

    // Legacy hotkey source: [KeyMap] (keycode names). Applied first; [hotkeys]
    // overrides it.
    struct KeymapSeed { const char* name; int action; };
    static const KeymapSeed kKeymap[] = {
        {"fullscreen", kActFullscreen}, {"pause", kActPause},
        {"displayperf", kActShowFps},
    };
    for (const auto& s : kKeymap)
        if (const std::string* v = find(keymap, s.name))
            set.key[s.action][0] = parse_keymap_value(*v);

    for (int a = kActGbaCount; a < kActCount; ++a) {
        const std::string k = input_action_ini_key(a);
        if (const std::string* v = find(hk, k)) set.key[a][0] = key_binding_parse(v->c_str(), true);
        if (const std::string* v = find(hk, k + "_2")) set.key[a][1] = key_binding_parse(v->c_str(), true);
    }
    for (int a = 0; a < kActCount; ++a) {
        const std::string k = input_action_ini_key(a);
        if (const std::string* v = find(pad, k)) set.pad[a][0] = pad_binding_parse(v->c_str());
        if (const std::string* v = find(pad, k + "_2")) set.pad[a][1] = pad_binding_parse(v->c_str());
    }
    if (const std::string* v = find(pad, "analog_move"))
        set.analog_move = std::atoi(v->c_str()) != 0 || lower(*v) == "true";
    if (const std::string* v = find(pad, "analog_deadzone")) {
        const float dz = std::strtof(v->c_str(), nullptr);
        if (std::isfinite(dz)) set.analog_deadzone = std::clamp(dz, 0.05f, 0.9f);
    }
    if (const std::string* v = find(pad, "rstick_camera"))
        set.rstick_camera = std::atoi(v->c_str()) != 0 || lower(*v) == "true";
    if (const std::string* v = find(pad, "rstick_deadzone")) {
        const float dz = std::strtof(v->c_str(), nullptr);
        if (std::isfinite(dz)) set.rstick_deadzone = std::clamp(dz, 0.05f, 0.9f);
    }
    // Fixed buttons ignore whatever an older keybinds.ini (or the launcher)
    // bound them to: the game keeps them on their defaults, and the next save
    // writes those defaults back.
    if (input_bindings_apply_fixed(set)) {
        for (int a = 0; a < kActGbaCount; ++a)
            if (input_action_fixed(a))
                std::fprintf(stderr, "[controls] %s is fixed: keybinds.ini binding ignored, "
                             "default kept\n", input_action_ini_key(a));
    }
    std::fprintf(stderr,
                 "[controls] bindings loaded from %s%s (analog_move=%d deadzone=%.2f)\n",
                 keybinds_path.c_str(), kb_exists ? "" : " (absent: defaults)",
                 set.analog_move ? 1 : 0, static_cast<double>(set.analog_deadzone));
}

bool input_bindings_save(const InputBindingSet& set, const std::string& keybinds_path) {
    bool exists = false;
    std::vector<std::string> lines = read_lines(keybinds_path, &exists);
    if (!exists || lines.empty()) {
        lines = {
            "# Controller Keybinds",
            "# Use SDL key names. \"None\" leaves a button unbound.",
        };
    }
    // The historical header promised a restart; changes now apply live.
    for (auto& l : lines) {
        if (l.find("Restart the game to apply") != std::string::npos)
            l = "# Edite os valores ou use o menu do jogo: Controles > Configurar "
                "controles (as mudanças valem na hora).";
    }

    // Drop the sections this module owns entirely; they are re-appended. The
    // comment block written above each of them is dropped too wherever it
    // sits (the one above [player1_alt] ends up inside the section before
    // it), and the blank lines that leaves behind are collapsed, so repeated
    // saves never grow the file.
    auto owned = [](const std::string& name) {
        const std::string n = lower(name);
        return n == "player1_alt" || n == "hotkeys" || n == "controller";
    };
    auto generated_comment = [](const std::string& line) {
        const std::string t = trim(line);
        for (const char* c : kGeneratedComments)
            if (t == c) return true;
        return false;
    };
    {
        std::vector<std::string> kept;
        bool skipping = false;
        for (const auto& l : lines) {
            std::string name;
            if (header_name(l, &name)) skipping = owned(name);
            if (skipping || generated_comment(l)) continue;
            if (trim(l).empty() && !kept.empty() && trim(kept.back()).empty()) continue;
            kept.push_back(l);
        }
        lines.swap(kept);
    }

    // [player1]: update the ten GBA keys in place, keep everything else.
    {
        bool done[kActGbaCount] = {};
        int begin = -1, last = -1;
        for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
            std::string name;
            if (header_name(lines[i], &name)) {
                if (begin >= 0) break;
                if (lower(name) == "player1") { begin = i; last = i; }
                continue;
            }
            if (begin < 0) continue;
            const std::string t = trim(lines[i]);
            if (t.empty()) continue;
            last = i;
            if (t[0] == '#' || t[0] == ';') continue;
            const auto eq = t.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = lower(trim(t.substr(0, eq)));
            for (int a = 0; a < kActGbaCount; ++a) {
                if (key != input_action_ini_key(a)) continue;
                char buf[96];
                std::snprintf(buf, sizeof(buf), "%-7s = %s", input_action_ini_key(a),
                              key_binding_token(KeyBinding{set.key[a][0].scancode, 0}).c_str());
                lines[i] = buf;
                done[a] = true;
            }
        }
        std::vector<std::string> extra;
        for (int a = 0; a < kActGbaCount; ++a) {
            if (done[a]) continue;
            char buf[96];
            std::snprintf(buf, sizeof(buf), "%-7s = %s", input_action_ini_key(a),
                          key_binding_token(KeyBinding{set.key[a][0].scancode, 0}).c_str());
            extra.push_back(buf);
        }
        if (begin >= 0) {
            lines.insert(lines.begin() + last + 1, extra.begin(), extra.end());
        } else {
            if (!lines.empty() && !trim(lines.back()).empty()) lines.emplace_back();
            lines.push_back("[player1]");
            lines.insert(lines.end(), extra.begin(), extra.end());
        }
    }

    while (!lines.empty() && trim(lines.back()).empty()) lines.pop_back();
    auto kv = [](const std::string& k, const std::string& v) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%-16s = %s", k.c_str(), v.c_str());
        return std::string(buf);
    };
    lines.emplace_back();
    lines.push_back(kGeneratedComments[0]);
    lines.push_back("[player1_alt]");
    for (int a = 0; a < kActGbaCount; ++a)
        lines.push_back(kv(input_action_ini_key(a),
                           key_binding_token(KeyBinding{set.key[a][1].scancode, 0})));
    lines.emplace_back();
    lines.push_back(kGeneratedComments[1]);
    lines.push_back(kGeneratedComments[2]);
    lines.push_back("[hotkeys]");
    for (int a = kActGbaCount; a < kActCount; ++a) {
        const std::string k = input_action_ini_key(a);
        lines.push_back(kv(k, key_binding_token(set.key[a][0])));
        lines.push_back(kv(k + "_2", key_binding_token(set.key[a][1])));
    }
    lines.emplace_back();
    for (int i = 3; i <= 7; ++i) lines.push_back(kGeneratedComments[i]);
    lines.push_back("[controller]");
    lines.push_back(kv("analog_move", set.analog_move ? "1" : "0"));
    {
        char dz[16];
        std::snprintf(dz, sizeof(dz), "%.2f", static_cast<double>(set.analog_deadzone));
        lines.push_back(kv("analog_deadzone", dz));
        lines.push_back(kv("rstick_camera", set.rstick_camera ? "1" : "0"));
        std::snprintf(dz, sizeof(dz), "%.2f", static_cast<double>(set.rstick_deadzone));
        lines.push_back(kv("rstick_deadzone", dz));
    }
    for (int a = 0; a < kActCount; ++a) {
        const std::string k = input_action_ini_key(a);
        lines.push_back(kv(k, pad_binding_token(set.pad[a][0])));
        lines.push_back(kv(k + "_2", pad_binding_token(set.pad[a][1])));
    }

    const std::string tmp = keybinds_path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        for (const auto& l : lines) f << l << "\n";
        if (!f) return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, keybinds_path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        std::ofstream f(keybinds_path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        for (const auto& l : lines) f << l << "\n";
    }
    return true;
}

#else  // !GBARECOMP_HAVE_SDL2: names and persistence need SDL's tables.

void input_bindings_reset_keyboard(InputBindingSet& s) {
    for (auto& row : s.key) for (auto& k : row) k = KeyBinding{};
}
void input_bindings_reset_pad(InputBindingSet& s) {
    for (auto& row : s.pad) for (int& p : row) p = kPadNone;
}
InputBindingSet input_bindings_defaults() { return InputBindingSet{}; }
std::string key_binding_token(const KeyBinding&) { return "None"; }
KeyBinding key_binding_parse(const char*, bool) { return KeyBinding{}; }
std::string pad_binding_token(int) { return "None"; }
int pad_binding_parse(const char*) { return kPadNone; }
std::string key_binding_display(const KeyBinding&) { return ""; }
std::string pad_binding_display(int, int) { return ""; }
bool key_mods_match(const KeyBinding& k, unsigned held) { return held == k.mods; }
void input_bindings_load(InputBindingSet&, const std::string&, const std::string&) {}
bool input_bindings_save(const InputBindingSet&, const std::string&) { return false; }

#endif

std::string input_action_key_summary(const InputBindingSet& set, int action,
                                     const char* sep) {
    std::string out;
    if (action < 0 || action >= kActCount) return out;
    for (int s = 0; s < kBindSlots; ++s) {
        const std::string n = key_binding_display(set.key[action][s]);
        if (n.empty()) continue;
        if (!out.empty()) out += sep;
        out += n;
    }
    return out;
}

std::string input_action_pad_summary(const InputBindingSet& set, int action,
                                     int style, const char* sep) {
    std::string out;
    if (action < 0 || action >= kActCount) return out;
    for (int s = 0; s < kBindSlots; ++s) {
        const std::string n = pad_binding_display(set.pad[action][s], style);
        if (n.empty()) continue;
        if (!out.empty()) out += sep;
        out += n;
    }
    return out;
}

}  // namespace gbarecomp
