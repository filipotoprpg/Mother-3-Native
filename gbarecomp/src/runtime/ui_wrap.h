// ui_wrap.h -- line breaks for texts without spaces between the words. ImGui
// breaks a line at spaces only, so a Japanese sentence was cut wherever it met
// Latin letters ("60" alone in a line) or in the middle of a number. Texts
// without such characters come back as they are and ImGui wraps them.
#pragma once

#include "imgui.h"
#include "imgui_internal.h"

#include <cstring>
#include <string>

namespace gbarecomp {

inline std::string ui_wrap(const char* text, float width) {
    std::string out = text ? text : "";
    const auto wide = [](unsigned c) { return c >= 0x2E80 && c <= 0xFFEF; };
    const auto in = [](unsigned c, const char* set) {
        char u[8];
        ImTextCharToUtf8(u, c);
        return std::strstr(set, u) != nullptr;
    };
    bool any = false;
    for (const char *p = out.c_str(), *e = p + out.size(); p < e && !any;) {
        unsigned c = 0;
        p += ImTextCharFromUtf8(&c, p, e);
        any = wide(c);
    }
    if (!any || width <= 0.0f) return out;
    const std::string src = std::move(out);
    out.clear();
    const char* e = src.c_str() + src.size();
    const char* line = src.c_str();    // where the line starts
    const char* cut = nullptr;         // the last place it may end
    unsigned before = 0;
    for (const char* p = line; p < e;) {
        unsigned c = 0;
        const char* next = p + ImTextCharFromUtf8(&c, p, e);
        if (c == '\n') {
            out.append(line, next);
            line = p = next;
            cut = nullptr;
            before = 0;
            continue;
        }
        // Between two characters when one of them is Japanese, never before
        // closing marks and small kana nor after opening marks.
        if (before && (wide(before) || wide(c) || before == ' ') && c != ' ' &&
            !in(c, "、。，．・：；？！）」』】〉》…ー々ぁぃぅぇぉっゃゅょァィゥェォッャュョ,.:;?!)]%") &&
            !in(before, "（「『【〈《(["))
            cut = p;
        if (cut && cut > line && c != ' ' && ImGui::CalcTextSize(line, next).x > width) {
            const char* end = cut;
            while (end > line && end[-1] == ' ') --end;
            out.append(line, end);
            out += '\n';
            line = cut;
            cut = nullptr;
        }
        before = c;
        p = next;
    }
    out.append(line, e);
    return out;
}

// A text inside PushTextWrapPos().
inline void ui_text(const char* text, ImGuiCol color = ImGuiCol_Text) {
    const ImGuiWindow* w = ImGui::GetCurrentWindow();
    float right = w->DC.TextWrapPos;
    if (right == 0.0f) right = w->WorkRect.Max.x - w->Pos.x;
    const std::string s = right > 0.0f ? ui_wrap(text, right - ImGui::GetCursorPosX()) : std::string(text ? text : "");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(color));
    ImGui::TextUnformatted(s.c_str());
    ImGui::PopStyleColor();
}

}  // namespace gbarecomp
