// ui_text.h -- the interface's texts in the player's language. They are written
// in the sources in Brazilian Portuguese; a game that offers other languages
// gives RunOptions::ui_translate, which answers the same text in the current
// one. Without it tr() returns the text itself. Window and popup names that go
// through tr() are ImGui ids too: the language never changes while running.
#pragma once

#include <initializer_list>
#include <string>

namespace gbarecomp {

using UiTranslateFn = const char* (*)(const char* text);
inline UiTranslateFn g_ui_translate = nullptr;

inline const char* tr(const char* text) {
    if (!g_ui_translate || !text) return text;
    const char* t = g_ui_translate(text);
    return t ? t : text;
}

// The same for a text with pieces in it: {0}, {1}... are the arguments, in
// the order each language needs them.
inline std::string tr_fill(const char* text, std::initializer_list<std::string> args) {
    std::string out;
    for (const char* p = tr(text); p && *p; ++p) {
        if (p[0] == '{' && p[1] >= '0' && p[1] <= '9' && p[2] == '}') {
            const std::size_t i = static_cast<std::size_t>(p[1] - '0');
            if (i < args.size()) out += args.begin()[i];
            p += 2;
        } else {
            out += *p;
        }
    }
    return out;
}

}  // namespace gbarecomp