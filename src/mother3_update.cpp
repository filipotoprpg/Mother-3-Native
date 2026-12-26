// mother3_update.cpp -- Ajuda > "Verificar atualizações" (see mother3_update.h).
#include "mother3_update.h"

#include "ui_text.h"

#include "test_tools.h"
#include "win_paths.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#endif

#if defined(GBARECOMP_RUNTIME_UI)
#include "imgui.h"
#include "imgui_internal.h"
#include "ui_wrap.h"
#endif

#ifndef MOTHER3_VERSION
#define MOTHER3_VERSION "0.0.0"
#endif

namespace mother3::update {
namespace {

constexpr const char* kLatest = "https://api.github.com/repos/filipotoprpg/Mother-3-Native/releases/latest";
constexpr const char* kAssets = "https://github.com/";   // every file of a release is under it
constexpr const wchar_t* kFolder = L".atualizacao";
constexpr const wchar_t* kFile = L"Instalar-MOTHER-3.exe";
constexpr std::uint64_t kMaxSize = 512ull << 20;

constexpr const char* kNoNetwork = "Não foi possível conectar ao GitHub. Verifique a internet e tente de novo.";
constexpr const char* kBadAnswer = "O GitHub não respondeu como esperado. Tente de novo mais tarde.";
constexpr const char* kTooMany = "O GitHub recebeu consultas demais desta conexão. Tente de novo mais tarde.";
constexpr const char* kNoWrite = "O Windows não deixou gravar na pasta do jogo.";
constexpr const char* kDamaged = "O arquivo baixado veio incompleto ou alterado. Tente de novo.";
constexpr const char* kNoStart = "O Windows não deixou abrir o instalador da atualização.";

enum class Page { kClosed, kChecking, kLatest, kOffer, kDownloading, kFailed, kQuit };

struct Release { std::string version, url, sha256; std::uint64_t size = 0; };

struct State {
    std::mutex m;
    Page page = Page::kClosed;
    Release found;
    const char* error = "";
    bool failed_download = false;   // "Tentar de novo" repeats the download, not the question
    std::atomic<std::uint64_t> got{0};
    std::atomic<unsigned> run{0};   // a number per check / download; an older thread sees it change and stops
};
// Never destroyed: a thread may still be in a network call when the game closes.
State& g = *new State;

std::string current() {
#if GBARECOMP_TEST_TOOLS
    if (const char* e = std::getenv("MOTHER3_UPDATE_VERSION"); e && *e) return e;
#endif
    return MOTHER3_VERSION;
}

// "v1.2.3" / "1.2.3" -> {1, 2, 3}; empty when it is not a version.
std::vector<int> numbers(const std::string& s) {
    std::vector<int> v;
    std::size_t i = !s.empty() && (s[0] == 'v' || s[0] == 'V') ? 1 : 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && v.size() < 4) {
        int n = 0;
        for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) n = std::min(n * 10 + (s[i] - '0'), 99999);
        v.push_back(n);
        if (i < s.size() && s[i] == '.') ++i; else break;
    }
    if (i != s.size()) return {};
    v.resize(v.empty() ? 0 : 4, 0);
    return v;
}

// ---- GitHub's answer -------------------------------------------------------------
// A plain JSON reader: calls `leaf(path, value)` for every string and number,
// path like "tag_name" or "assets[0].size". False: not valid JSON.
struct Json {
    const char* p;
    const char* end;
    std::function<void(const std::string&, const std::string&)> leaf;

    void blank() { while (p < end && std::strchr(" \t\r\n", *p) && *p) ++p; }
    bool take(char c) { blank(); if (p < end && *p == c) { ++p; return true; } return false; }
    bool text(std::string* out) {
        if (!take('"')) return false;
        out->clear();
        while (p < end && *p != '"') {
            if (*p != '\\') { *out += *p++; continue; }
            if (++p >= end) return false;
            const char c = *p++;
            if (c == 'u') { if (end - p < 4) return false; p += 4; *out += '?'; }   // (never in what is read here)
            else *out += c == 'n' || c == 'r' || c == 't' || c == 'b' || c == 'f' ? ' ' : c;
        }
        return p < end && *p++ == '"';
    }
    bool value(const std::string& path, int depth) {
        blank();
        if (p >= end || depth > 32) return false;
        std::string s;
        if (*p == '"') { if (!text(&s)) return false; leaf(path, s); return true; }
        if (take('{')) {
            if (take('}')) return true;
            do {
                if (!text(&s) || !take(':') || !value(path.empty() ? s : path + "." + s, depth + 1)) return false;
            } while (take(','));
            return take('}');
        }
        if (take('[')) {
            if (take(']')) return true;
            int n = 0;
            do {
                if (!value(path + "[" + std::to_string(n++) + "]", depth + 1)) return false;
            } while (take(','));
            return take(']');
        }
        while (p < end && !std::strchr(",]} \t\r\n", *p)) s += *p++;
        if (s.empty()) return false;
        leaf(path, s);
        return true;
    }
};

bool ends_with(const std::string& s, const std::string& e) { return s.size() >= e.size() && s.compare(s.size() - e.size(), e.size(), e) == 0; }

bool parse_release(const std::string& body, const std::string& assets, Release* out) {
    std::string tag;
    std::vector<std::pair<std::string, Release>> files;   // name, file
    Json j{body.data(), body.data() + body.size(), [&](const std::string& path, const std::string& v) {
        if (path == "tag_name") tag = v;
        if (path.rfind("assets[", 0) != 0) return;
        const std::size_t n = std::size_t(std::atoi(path.c_str() + 7)), dot = path.find("].");
        if (dot == std::string::npos || n > 100) return;
        if (files.size() <= n) files.resize(n + 1);
        const std::string key = path.substr(dot + 2);
        if (key == "name") files[n].first = v;
        else if (key == "size") files[n].second.size = std::strtoull(v.c_str(), nullptr, 10);
        else if (key == "digest" && v.rfind("sha256:", 0) == 0) files[n].second.sha256 = v.substr(7);
        else if (key == "browser_download_url") files[n].second.url = v;
    }};
    if (!j.value("", 0) || numbers(tag).empty()) return false;
    for (const auto& f : files) {
        if (!ends_with(f.first, ".exe") || f.second.url.rfind(assets, 0) != 0 || !f.second.size || f.second.size > kMaxSize) continue;
        *out = f.second;
        break;
    }
    out->version = tag[0] == 'v' || tag[0] == 'V' ? tag.substr(1) : tag;
    return true;
}

#if defined(_WIN32)
// ---- network -----------------------------------------------------------------------

struct Net { HINTERNET h = nullptr; ~Net() { if (h) WinHttpCloseHandle(h); } };

// GET `url`; `size`: the length the server states (0: unknown). `sink` gets the
// body and returns false to stop. nullptr: ok; else what to tell the player.
const char* get(const std::string& url, const std::function<bool(const std::uint8_t*, std::size_t)>& sink) {
    const std::wstring w = gbarecomp::wide_from_utf8(url);
    URL_COMPONENTS c{};
    c.dwStructSize = sizeof c;
    c.dwHostNameLength = c.dwUrlPathLength = c.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &c)) return kBadAnswer;
    const std::wstring host(c.lpszHostName, c.dwHostNameLength);
    const std::wstring path = std::wstring(c.lpszUrlPath, c.dwUrlPathLength) + std::wstring(c.lpszExtraInfo, c.dwExtraInfoLength);
    Net s, con, r;
    s.h = WinHttpOpen(L"Mother-3-Native", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s.h) s.h = WinHttpOpen(L"Mother-3-Native", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s.h) return kNoNetwork;
    WinHttpSetTimeouts(s.h, 10000, 10000, 15000, 30000);
    con.h = WinHttpConnect(s.h, host.c_str(), c.nPort, 0);
    // (redirects are followed, never from https to http: WinHTTP's own default)
    r.h = con.h ? WinHttpOpenRequest(con.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     WINHTTP_FLAG_REFRESH | (c.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)) : nullptr;
    DWORD code = 0, len = sizeof code;
    if (!r.h || !WinHttpSendRequest(r.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(r.h, nullptr) ||
        !WinHttpQueryHeaders(r.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX))
        return kNoNetwork;
    if (code == 403 || code == 429) return kTooMany;
    if (code != 200) return kBadAnswer;
    std::vector<std::uint8_t> buf(64u << 10);
    for (;;) {
        DWORD n = 0;
        if (!WinHttpReadData(r.h, buf.data(), DWORD(buf.size()), &n)) return kNoNetwork;
        if (!n || !sink(buf.data(), n)) return nullptr;
    }
}

struct Sha256 {
    BCRYPT_ALG_HANDLE a = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    Sha256() { if (!BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0); }
    ~Sha256() { if (h) BCryptDestroyHash(h); if (a) BCryptCloseAlgorithmProvider(a, 0); }
    void add(const std::uint8_t* p, std::size_t n) { if (h) BCryptHashData(h, const_cast<PUCHAR>(p), ULONG(n), 0); }
    std::string hex() {
        std::uint8_t d[32] = {};
        if (!h || BCryptFinishHash(h, d, sizeof d, 0)) return {};
        std::string s;
        char b[3];
        for (const std::uint8_t x : d) { std::snprintf(b, sizeof b, "%02x", x); s += b; }
        return s;
    }
};

// ---- the game's folder ----------------------------------------------------------------

std::wstring game_exe() {
    std::wstring p(32768, L'\0');
    p.resize(GetModuleFileNameW(nullptr, &p[0], DWORD(p.size())));
    return p;
}

std::wstring game_folder() {
    const std::wstring p = game_exe();
    return p.substr(0, p.find_last_of(L'\\'));
}

// True when nothing of an earlier update is left.
bool clean() {
    const std::wstring d = game_folder() + L"\\" + kFolder;
    if (GetFileAttributesW(d.c_str()) == INVALID_FILE_ATTRIBUTES) return true;
    DeleteFileW((d + L"\\" + kFile).c_str());
    return RemoveDirectoryW(d.c_str()) != 0;   // (only when empty)
}

// ---- the two jobs ------------------------------------------------------------------------

// Shows `page` if the player did not close the window meanwhile.
bool finish(unsigned run, Page page, const char* error = "") {
    std::lock_guard<std::mutex> l(g.m);
    if (g.run.load() != run) return false;
    g.failed_download = g.page == Page::kDownloading;
    g.page = page;
    g.error = error;
    if (*error) std::fprintf(stderr, "[mother3:update] %s\n", error);
    return true;
}

void check(unsigned run) {
    std::string url = kLatest, assets = kAssets, body;
#if GBARECOMP_TEST_TOOLS
    if (const char* e = std::getenv("MOTHER3_UPDATE_SERVER"); e && *e) { url = std::string(e) + "/latest"; assets = e; }
#endif
    const char* err = get(url, [&](const std::uint8_t* p, std::size_t n) {
        body.append(reinterpret_cast<const char*>(p), n);
        return g.run.load() == run && body.size() < (4u << 20);
    });
    Release rel;
    if (!err && !parse_release(body, assets, &rel)) err = kBadAnswer;
    const bool newer = !err && numbers(rel.version) > numbers(current());
    if (newer && rel.url.empty()) err = kBadAnswer;
    std::fprintf(stderr, "[mother3:update] this is %s, the latest is %s\n", current().c_str(), rel.version.c_str());
    {
        std::lock_guard<std::mutex> l(g.m);
        if (g.run.load() != run) return;
        g.found = rel;
    }
    finish(run, err ? Page::kFailed : newer ? Page::kOffer : Page::kLatest, err ? err : "");
}

const char* fetch(unsigned run, const Release& rel, const std::wstring& file) {
    struct File { HANDLE h; ~File() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
    File f{CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (f.h == INVALID_HANDLE_VALUE) return kNoWrite;
    Sha256 sha;
    std::uint64_t got = 0;
    bool wrote = true;
    if (const char* e = get(rel.url, [&](const std::uint8_t* p, std::size_t n) {
            DWORD put = 0;
            wrote = WriteFile(f.h, p, DWORD(n), &put, nullptr) && put == n;
            sha.add(p, n);
            g.got = got += n;
            return wrote && got <= rel.size && g.run.load() == run;
        })) return e;
    if (!wrote) return GetLastError() == ERROR_DISK_FULL ? gbarecomp::tr("Acabou o espaço no disco. Libere espaço e tente de novo.") : kNoWrite;
    if (got != rel.size) return kDamaged;
    std::string want = rel.sha256;
    std::transform(want.begin(), want.end(), want.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (!want.empty() && sha.hex() != want) return kDamaged;
    return nullptr;
}

void download(unsigned run, const Release& rel) {
    static std::mutex& one = *new std::mutex;   // a cancelled one may still be ending
    std::lock_guard<std::mutex> l(one);
    if (g.run.load() != run) return;
    const std::wstring dir = game_folder(), sub = dir + L"\\" + kFolder, file = sub + L"\\" + kFile;
    const char* err = CreateDirectoryW(sub.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS ? nullptr : kNoWrite;
    if (!err) {
        SetFileAttributesW(sub.c_str(), FILE_ATTRIBUTE_HIDDEN);
        err = fetch(run, rel, file);
    }
    if (g.run.load() != run) { clean(); return; }   // cancelled
    if (!err) {
        std::wstring cmd = L"\"" + file + L"\" --update --wait " + std::to_wstring(GetCurrentProcessId()) + L" --exe \"" + game_exe() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(file.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
            AllowSetForegroundWindow(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            std::fprintf(stderr, "[mother3:update] installer %s started\n", rel.version.c_str());
            finish(run, Page::kQuit);
            return;
        }
        err = kNoStart;
    }
    clean();
    finish(run, Page::kFailed, err);
}
#else
void check(unsigned) {}
void download(unsigned, const Release&) {}
#endif

void begin_check() {
    std::lock_guard<std::mutex> l(g.m);
    g.page = Page::kChecking;
    std::thread(check, ++g.run).detach();
}

void begin_download() {
    std::lock_guard<std::mutex> l(g.m);
    g.page = Page::kDownloading;
    g.got = 0;
    std::thread(download, ++g.run, g.found).detach();
}

void close() {   // also stops a check or a download
    std::lock_guard<std::mutex> l(g.m);
    if (g.page == Page::kQuit) return;
    ++g.run;
    g.page = Page::kClosed;
}

}  // namespace

const char* version_line() {
    static const std::string s = gbarecomp::tr_fill("Versão {0}", {MOTHER3_VERSION});
    return s.c_str();
}

void start() {
#if defined(_WIN32)
    if (GetFileAttributesW((game_folder() + L"\\" + kFolder).c_str()) == INVALID_FILE_ATTRIBUTES) return;
    // The installer that has just opened the game may still be closing.
    std::thread([] {
        for (int i = 0; i < 40 && g.run.load() == 0 && !clean(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }).detach();
#endif
}

#if defined(GBARECOMP_RUNTIME_UI)
void draw_help_item() {
#if defined(_WIN32)
    if (ImGui::MenuItem(gbarecomp::tr("Verificar atualizações"))) begin_check();
#endif
}

bool window_open() {
    std::lock_guard<std::mutex> l(g.m);
    return g.page != Page::kClosed;
}

bool window_back() {
    if (!window_open()) return false;
    close();
    return true;
}

bool quit_requested() {
    std::lock_guard<std::mutex> l(g.m);
    return g.page == Page::kQuit;
}

void draw_window() {
    Page page;
    Release rel;
    const char* error;
    bool again;
    {
        std::lock_guard<std::mutex> l(g.m);
        page = g.page; rel = g.found; error = g.error; again = g.failed_download;
    }
    static Page last = Page::kClosed;
    static int focus = 0;
    if (page != last) { last = page; focus = 2; }
    if (page == Page::kClosed) return;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float em = ImGui::GetFontSize(), width = std::min(em * 24.0f, display.x - em * 3.0f);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(1.0f);
    bool open = true;
    if (ImGui::Begin(gbarecomp::tr("Atualização"), &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Dummy(ImVec2(width, 0.0f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
        // The first button of a page takes the keyboard's and the controller's cursor.
        const auto main_button = [&](const char* label) {
            const bool hit = ImGui::Button(label);
            if (focus > 0 && --focus == 0) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            return hit;
        };
        switch (page) {
            case Page::kChecking:
                ImGui::TextUnformatted(gbarecomp::tr("Procurando atualizações..."));
                ImGui::Spacing();
                if (main_button(gbarecomp::tr("Cancelar"))) open = false;
                break;
            case Page::kLatest:
                ImGui::TextUnformatted(gbarecomp::tr("Não há atualizações."));
                ImGui::Text(gbarecomp::tr("Esta é a versão mais recente: %s"), current().c_str());
                ImGui::Spacing();
                if (main_button(gbarecomp::tr("Fechar"))) open = false;
                break;
            case Page::kOffer:
                ImGui::Text(gbarecomp::tr("Há uma nova versão: %s"), rel.version.c_str());
                gbarecomp::ui_text(gbarecomp::tr("O jogo vai fechar, atualizar e abrir de novo. O progresso não salvo será perdido."));
                ImGui::Spacing();
                if (main_button(gbarecomp::tr("Atualizar"))) begin_download();
                ImGui::SameLine();
                if (ImGui::Button(gbarecomp::tr("Agora não"))) open = false;
                break;
            case Page::kDownloading:
            case Page::kQuit: {
                const std::uint64_t got = page == Page::kQuit ? rel.size : g.got.load();
                char size[64];
                std::snprintf(size, sizeof size, gbarecomp::tr("%.1f de %.1f MB"), double(got) / 1048576.0, double(rel.size) / 1048576.0);
                for (char* c = size; *c; ++c) if (*c == '.') *c = *gbarecomp::tr(",");
                ImGui::Text(gbarecomp::tr("Baixando a versão %s"), rel.version.c_str());
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.28f, 0.48f, 0.82f, 1.0f));
                ImGui::ProgressBar(rel.size ? float(double(got) / double(rel.size)) : 0.0f, ImVec2(width, 0.0f), size);
                ImGui::PopStyleColor();
                ImGui::Spacing();
                if (page == Page::kDownloading && main_button(gbarecomp::tr("Cancelar"))) open = false;
                break;
            }
            case Page::kFailed:
                gbarecomp::ui_text(gbarecomp::tr(error));
                ImGui::Spacing();
                if (main_button(gbarecomp::tr("Tentar de novo"))) { if (again) begin_download(); else begin_check(); }
                ImGui::SameLine();
                if (ImGui::Button(gbarecomp::tr("Fechar"))) open = false;
                break;
            case Page::kClosed: break;
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    if (!open) close();
}
#endif  // GBARECOMP_RUNTIME_UI

}  // namespace mother3::update
