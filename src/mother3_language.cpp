// mother3_language.cpp -- see mother3_language.h.
#include "mother3_language.h"

#include "ini_section.h"
#include "runtime_arm.h"
#include "test_tools.h"
#include "ui_text.h"
#include "win_paths.h"

#if defined(GBARECOMP_RUNTIME_UI)
#include "imgui.h"
#include "imgui_internal.h"
#include "ui_wrap.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mother3::lang {
namespace {

namespace fs = std::filesystem;

struct Game {
    const char* key;          // config.ini
    const char* name;         // in its own language, the same in every menu
    const char* sha1;
    std::uint32_t crc32;
    const char* rom;          // from the executable's folder
    const char* cache;        // the picker's remembered path
    const char* config;       // null: the build's own
};
constexpr Game kGames[kLanguages] = {
    {"pt", "Português", "330c62deaf9d285ce316e13a65feb784cec9030f", 0x00508B53u,
     "variants/mother3ptbr/roms/mother3_ptbr.gba", "rom.cfg", nullptr},
    {"en", "English", "306fb8874533b0fd0796208faa8bed2db4ae77fb", 0x8A3BC5A8u,
     "variants/mother3en/roms/mother3_en.gba", "rom_en.cfg", "variants/mother3en/game.toml"},
    {"ja", "日本語", "4f0f493e12c2a8c61b2d809af03f7abf87a85776", 0x42AC9CB9u,
     "variants/mother3/roms/mother3_jpn.gba", "rom_ja.cfg", "variants/mother3/game.toml"},
};

int g_current = kPortuguese;
bool g_all = false;               // the build has the three
std::string g_dir, g_config, g_save, g_game;
std::atomic<int> g_ask{-1};       // the question window's language
std::atomic<bool> g_missing{false}, g_reopen{false};

bool same_sha1(const char* a, const char* b) {
    if (!a || !b) return false;
    for (; *a && *b; ++a, ++b)
        if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) return false;
    return *a == *b;
}

std::string exe_dir() {
#if defined(_WIN32)
    std::wstring p(32768, L'\0');
    p.resize(GetModuleFileNameW(nullptr, &p[0], DWORD(p.size())));
    return fs::path(p).parent_path().string();
#else
    std::error_code ec;
    const fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? "." : p.parent_path().string();
#endif
}

// Where the ROM of `id` is: in the game's folder, or where the picker once
// found it. Empty: nowhere.
std::string find_rom(int id) {
    std::error_code ec;
    const fs::path own = fs::path(g_dir) / kGames[id].rom;
    if (fs::is_regular_file(own, ec)) return own.string();
    std::ifstream f(fs::path(g_dir) / kGames[id].cache);
    std::string line;
    std::getline(f, line);
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
    if (!line.empty() && fs::is_regular_file(fs::path(line), ec)) return line;
    return {};
}

struct Text { const char *pt, *en, *ja; };
constexpr Text kTexts[] = {
#include "mother3_strings.inc"
};

}  // namespace

void start(const char* builtin_sha1, std::uint32_t builtin_crc32) {
    (void)builtin_crc32;
    for (int i = 0; i < kLanguages; ++i)
        if (same_sha1(builtin_sha1, kGames[i].sha1)) g_current = i;
#if defined(MOTHER3_ALL_LANGUAGES)
    g_all = true;
    g_dir = exe_dir();
    g_config = (fs::path(g_dir) / "config.ini").string();
    int want = kPortuguese;
    const auto kv = gbarecomp::ini_read_section(g_config, "Enhancements");
    if (const auto it = kv.find("language"); it != kv.end())
        for (int i = 0; i < kLanguages; ++i)
            if (it->second == kGames[i].key) want = i;
    // Its ROM is gone: the first language that has one.
    if (find_rom(want).empty())
        for (int i = 0; i < kLanguages; ++i)
            if (!find_rom(i).empty()) { want = i; break; }
#if GBARECOMP_TEST_TOOLS
    if (const char* e = std::getenv("MOTHER3_LANGUAGE"); e && *e)
        for (int i = 0; i < kLanguages; ++i)
            if (std::strcmp(e, kGames[i].key) == 0) want = i;
#endif
    g_current = want;
    runtime_set_dispatch_language(std::uint8_t(1u << g_current));
    // The saves stay where they have always been, beside the Portuguese ROM.
    std::string rom = find_rom(kPortuguese);
    if (rom.empty()) rom = (fs::path(g_dir) / kGames[kPortuguese].rom).string();
    g_save = fs::path(rom).replace_extension(".sav").string();
    if (const char* c = kGames[g_current].config) {
        std::error_code ec;
        const fs::path toml = fs::path(g_dir) / c;
        if (fs::is_regular_file(toml, ec)) g_game = toml.string();
    }
#endif
    gbarecomp::g_ui_translate = tr;
    std::fprintf(stderr, "[mother3:language] %s\n", kGames[g_current].key);
}

int current() { return g_current; }
std::string rom_path(int id) { return g_all ? find_rom(id) : std::string(); }
const char* rom_sha1() { return kGames[g_current].sha1; }
std::uint32_t rom_crc32() { return kGames[g_current].crc32; }
const char* installed_rom() { return g_all ? kGames[g_current].rom : nullptr; }
const char* rom_cache() { return g_all ? kGames[g_current].cache : nullptr; }
const char* game_config() { return g_all && kGames[g_current].config ? g_game.c_str() : nullptr; }
const char* battery_save() { return g_all && g_current != kPortuguese ? g_save.c_str() : nullptr; }
bool game(const char* sha1) { return same_sha1(sha1, kGames[g_current].sha1); }

std::string characters() {
    std::string all;
    for (const Game& g : kGames) all += g.name;
    if (g_current != kPortuguese)
        for (const Text& x : kTexts) all += g_current == kEnglish ? x.en : x.ja;
    return all;
}

const char* tr(const char* pt) {
    if (g_current == kPortuguese || !pt) return pt;
    static const auto* table = [] {
        auto* t = new std::unordered_map<std::string_view, const char*>;
        for (const Text& x : kTexts) t->emplace(x.pt, g_current == kEnglish ? x.en : x.ja);
        return t;
    }();
    const auto it = table->find(pt);
    if (it != table->end()) return it->second;
#if GBARECOMP_TEST_TOOLS
    static std::unordered_map<std::string, bool> told;
    if (told.emplace(pt, true).second) std::fprintf(stderr, "[mother3:language] no translation: \"%s\"\n", pt);
#endif
    return pt;
}

bool window_open() { return g_ask.load() >= 0; }
bool window_back() {
    if (!window_open()) return false;
    g_ask = -1;
    return true;
}
bool quit_requested() { return g_reopen.load(); }

#if defined(GBARECOMP_RUNTIME_UI)
void draw_menu() {
    // "Language" in the three: whoever changed it by mistake finds it again.
    if (!g_all) return;
    for (int i = 0; i < kLanguages; ++i)
        if (ImGui::MenuItem(kGames[i].name, nullptr, i == g_current) && i != g_current) {
            g_missing = find_rom(i).empty();
            g_ask = i;
        }
}

void draw_window() {
    static int last = -1, focus = 0;
    const int id = g_ask.load();
    if (id != last) { last = id; focus = 2; }
    if (id < 0) return;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float em = ImGui::GetFontSize(), width = std::min(em * 24.0f, display.x - em * 3.0f);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(1.0f);
    bool open = true;
    if (ImGui::Begin("Language", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Dummy(ImVec2(width, 0.0f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
        const auto main_button = [&](const char* label) {
            const bool hit = ImGui::Button(label);
            if (focus > 0 && --focus == 0) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            return hit;
        };
        if (g_missing) {
            ImGui::Text(tr("O jogo em %s não está nesta instalação."), kGames[id].name);
            gbarecomp::ui_text(tr("Execute o instalador do MOTHER 3 de novo para incluir os três idiomas."));
            ImGui::Spacing();
            if (main_button(tr("Fechar"))) open = false;
        } else {
            ImGui::Text(tr("Mudar para %s?"), kGames[id].name);
            gbarecomp::ui_text(tr("O jogo vai fechar e abrir de novo. O progresso não salvo será perdido."));
            ImGui::Spacing();
            if (main_button(tr("Mudar"))) {
                if (gbarecomp::ini_update_section(g_config, "Enhancements", {{"language", kGames[id].key}})) g_reopen = true;
                open = false;
            }
            ImGui::SameLine();
            if (ImGui::Button(tr("Cancelar"))) open = false;
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    if (!open) g_ask = -1;
}
#else
void draw_menu() {}
void draw_window() {}
#endif

void reopen_if_asked() {
#if defined(_WIN32)
    if (!g_reopen.load()) return;
    std::wstring exe(32768, L'\0'), cmd = GetCommandLineW();
    exe.resize(GetModuleFileNameW(nullptr, &exe[0], DWORD(exe.size())));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#endif
}

}  // namespace mother3::lang