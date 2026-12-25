// runtime_controls_window.h — [controls] "Configurar controles" Dear ImGui
// window opened from the menu bar (Controles > Configurar controles...).
//
// Edits HostWindow's live binding set (input_bindings.h): two keyboard and
// two controller slots for every GBA button and host hotkey, the analog-stick
// movement option and its deadzone. Every change applies immediately and is
// written to keybinds.ini. Mouse-, keyboard- and gamepad-navigable; slots are
// assigned through HostWindow's binding capture (the next key/button pressed),
// so the press being bound never reaches the menus or the game.
//
// Player-facing strings are Brazilian Portuguese (UTF-8).

#pragma once

#include <string>

namespace gbarecomp {

class HostWindow;

class RuntimeControlsWindow {
public:
    // from_pad: opened with the controller (the bar was navigated with the
    // pad), so the window starts on the "Controle" tab.
    void open(bool from_pad = false) {
        open_ = true;
        just_opened_ = true;
        focus_first_frames_ = 2;
        if (from_pad) tab_request_ = 1;
    }
    void close(HostWindow& win);
    bool is_open() const { return open_; }
    // Inside the overlay's ImGui frame.
    void draw(HostWindow& win);

private:
    void draw_table(HostWindow& win, bool pad, int style);
    void draw_analog(HostWindow& win, bool compact);
    void apply(HostWindow& win, const char* what);
    void start_capture(HostWindow& win, int action, int slot, bool pad);

    bool open_ = false;
    bool just_opened_ = false;
    int focus_first_frames_ = 0;   // put the nav cursor on the first slot
    int tab_ = 0;                  // 0 Teclado, 1 Controle
    int tab_request_ = -1;         // L/R shoulder tab switch
    bool capturing_ = false;
    bool open_capture_popup_ = false;
    int cap_action_ = -1;
    int cap_slot_ = 0;
    bool cap_pad_ = false;
    bool cap_from_nav_ = false;         // capture started by keyboard/pad nav
    bool restore_nav_cursor_ = false;   // show the nav cursor again after it
    std::string status_;
    double status_until_ = 0.0;
    float footer_h_[2] = {0.0f, 0.0f};   // measured footer height per tab
};

}  // namespace gbarecomp
