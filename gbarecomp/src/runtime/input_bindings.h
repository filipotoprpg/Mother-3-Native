// input_bindings.h — [controls] rebindable player input: GBA buttons and host
// hotkeys, each with two keyboard slots and two controller slots, plus the
// analog-stick movement option. HostWindow owns the live set and evaluates it
// in pump(); the menu bar's "Configurar controles" window edits it live.
//
// Persistence (keybinds.ini next to the exe):
//   [player1]       keyboard slot 1 of the ten GBA buttons. Same keys and SDL
//                   scancode names recomp-ui's launcher writes (a, b, select,
//                   start, right, left, up, down, r, l), so an existing file
//                   keeps working and the launcher can still read it. Other
//                   keys in the section (x, y, l2, ...) are preserved.
//   [player1_alt]   keyboard slot 2 of the GBA buttons (same key names).
//   [hotkeys]       keyboard slots of the host hotkeys: <action> and
//                   <action>_2, "Shift+P"-style values (SDL scancode names
//                   with Ctrl+/Alt+/Shift+ prefixes), "None" = unbound.
//   [controller]    controller slots of every action (<action>, <action>_2),
//                   SDL GameController tokens ("a", "dpup", "leftshoulder",
//                   "leftx-", "righttrigger", ...), plus analog_move and
//                   analog_deadzone.
// Missing keys fall back to the legacy source (config.ini [KeyMap]) and then to
// the built-in defaults, so files written before this feature keep their
// meaning. Names of actions that no longer exist are ignored and dropped on the
// next save.
//
// Controller bindings follow SDL's default button-LABEL semantics: on a
// Nintendo pad SDL's X is the button printed "X" (top), on PlayStation pads
// A/B/X/Y are Cross/Circle/Square/Triangle (shown as X, O, U+25A2 and U+25B3;
// the UI font draws the two symbols, see HostWindow::load_ui_font).

#pragma once

#include <cstdint>
#include <string>

namespace gbarecomp {

enum InputAction : int {
    // GBA buttons: the index IS the KEYINPUT bit.
    kActA = 0,
    kActB,
    kActSelect,
    kActStart,
    kActRight,
    kActLeft,
    kActUp,
    kActDown,
    kActR,
    kActL,
    kActGbaCount,
    // Host hotkeys.
    kActToggleMenu = kActGbaCount,  // open/close the menu bar
    kActPause,                      // freeze the emulation (host pause)
    kActFullscreen,
    kActShowFps,
    kActResetGame,                  // asks to restart the game (unbound by default)
    kActCount
};

// Keyboard modifiers a hotkey requires (exact match; see key_mods_match).
enum : unsigned { kModCtrl = 1u, kModShift = 2u, kModAlt = 4u };

struct KeyBinding {
    int scancode = 0;   // SDL_Scancode; 0 = unbound
    unsigned mods = 0;  // kMod* bits (hotkeys only; GBA buttons ignore them)
    bool bound() const { return scancode != 0; }
    bool operator==(const KeyBinding& o) const {
        return scancode == o.scancode && mods == o.mods;
    }
};

// Controller binding codes: -1 none, 0..63 SDL_GameControllerButton,
// kPadAxisBase + axis*2 + (positive ? 1 : 0) an axis direction (triggers use
// their positive direction).
constexpr int kPadNone = -1;
// Positional face button: the TOP face button of whatever controller is
// connected (Nintendo X, Xbox Y, PlayStation Triangle). SDL reports face
// buttons by printed label, so the physical top button is BUTTON_X on
// Nintendo pads and BUTTON_Y elsewhere; pad_resolve() maps it per pad style.
constexpr int kPadFaceNorth = 48;
constexpr int kPadAxisBase = 64;
constexpr int pad_axis_code(int axis, bool positive) {
    return kPadAxisBase + axis * 2 + (positive ? 1 : 0);
}

constexpr int kBindSlots = 2;

struct InputBindingSet {
    KeyBinding key[kActCount][kBindSlots];
    int pad[kActCount][kBindSlots];
    bool analog_move = true;        // left stick moves (8-way) like the D-pad
    float analog_deadzone = 0.25f;  // radial, 0..1 of full deflection
    bool rstick_camera = true;      // the right stick moves the camera (games that use it)
    float rstick_deadzone = 0.25f;  // radial, 0..1 of full deflection
    InputBindingSet();
};

// Button-label family of a connected controller (display names only).
enum PadStyle : int {
    kPadStyleGeneric = 0,   // unknown/virtual: SDL's Xbox-like names
    kPadStyleXbox,
    kPadStylePlayStation,
    kPadStyleNintendo,
};

// Resolve a positional code (kPadFaceNorth) to the SDL button that sits in
// that position on a pad of `style`; any other code is returned unchanged.
int pad_resolve(int code, int style);

// Built-in defaults (keyboard: recomp-ui's A=X B=Z L=C R=V Start=Return
// Select=Right Shift + arrows; controller by label, plus the TOP face button
// (kPadFaceNorth: Nintendo X / Xbox Y / PlayStation Triangle) -> Start).
InputBindingSet input_bindings_defaults();
void input_bindings_reset_keyboard(InputBindingSet& set);
void input_bindings_reset_pad(InputBindingSet& set);

// Load from keybinds.ini (+ legacy config.ini sources). Absent files/keys keep
// what `set` already holds (normally the defaults).
void input_bindings_load(InputBindingSet& set, const std::string& keybinds_path,
                         const std::string& config_path);
// Rewrite the [player1] GBA keys in place and the [player1_alt], [hotkeys]
// and [controller] sections; every other line/section is preserved.
bool input_bindings_save(const InputBindingSet& set,
                         const std::string& keybinds_path);

// ---- per-game presentation (RunOptions, set once before the window opens) ---
// A game names its GBA buttons by what they do in it ("Confirmar" for A, ...)
// and may keep some of them out of the player's hands. keybinds.ini keys never
// change; only what the UI shows does.
struct InputPresentation {
    // Player-facing names of the GBA buttons in KEYINPUT order (kActA ..
    // kActL); null entries keep the generic names ("Botão A", ...).
    const char* gba_labels[kActGbaCount] = {};
    // Controls window: title of the GBA buttons' section and of the name
    // column (null: "Botões do GBA" / "Ação").
    const char* gba_section_title = nullptr;
    const char* name_column_title = nullptr;
    // GBA buttons (KEYINPUT bit mask) that are not rebindable: hidden from the
    // controls window and always bound to their defaults (keyboard slot 1 and
    // controller slot 1; both second slots empty) whatever keybinds.ini says.
    // They still send their GBA button.
    std::uint16_t fixed_gba = 0;
};
void input_set_presentation(const InputPresentation& p);
const InputPresentation& input_presentation();
// The button is one of InputPresentation::fixed_gba.
bool input_action_fixed(int action);
// Puts the fixed buttons' slots back to their defaults (no-op without any).
// Returns true when something changed.
bool input_bindings_apply_fixed(InputBindingSet& set);

// ---- names ------------------------------------------------------------------
const char* input_action_ini_key(int action);      // "a", "toggle_menu", ...
const char* input_action_label(int action);        // PT-BR, for the UI
// The GBA button's own name, whatever the game calls it ("A", "Select",
// "L", ...); "" for host actions.
const char* input_action_button_name(int action);
bool input_action_is_gba(int action);
// Player-facing (PT-BR) names.
std::string key_binding_display(const KeyBinding& k);
std::string pad_binding_display(int code, int style);
// INI tokens.
std::string key_binding_token(const KeyBinding& k);
KeyBinding key_binding_parse(const char* text, bool allow_mods);
std::string pad_binding_token(int code);
int pad_binding_parse(const char* text);
// "F10 / Esc" style summary of an action's keyboard (or controller) slots;
// empty when unbound.
std::string input_action_key_summary(const InputBindingSet& set, int action,
                                     const char* sep = " / ");
std::string input_action_pad_summary(const InputBindingSet& set, int action,
                                     int style, const char* sep = " / ");

// True when `held_mods` (kMod* bits currently down) satisfies a hotkey's
// required modifiers. A modifier key bound by itself does not require its own
// bit, and modifiers the binding does not ask for must be up, so "P" and
// "Shift+P" stay distinct.
bool key_mods_match(const KeyBinding& k, unsigned held_mods);

}  // namespace gbarecomp
