#include "win_paths.h"

#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace gbarecomp {

#if defined(_WIN32)

std::string utf8_from_wide(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring wide_from_utf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

namespace {
bool ascii(const std::wstring& w) {
    for (const wchar_t c : w)
        if (c >= 0x80) return false;
    return true;
}
}  // namespace

std::string narrow_path(const std::wstring& path) {
    if (ascii(path) || GetACP() == CP_UTF8) return utf8_from_wide(path);
    const DWORD n = GetShortPathNameW(path.c_str(), nullptr, 0);
    if (n) {
        std::wstring s(n, L'\0');
        const DWORD got = GetShortPathNameW(path.c_str(), &s[0], n);
        if (got && got < n) {
            s.resize(got);
            if (ascii(s)) return utf8_from_wide(s);
        }
    }
    return utf8_from_wide(path);   // no short names on this disk: std::filesystem still finds it
}

std::string path_from_text(const std::string& s) {
    UINT cp = CP_UTF8;
    if (!s.empty() &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), static_cast<int>(s.size()), nullptr, 0) == 0) {
        // GetACP is this process's code page; the system's is in the locale.
        DWORD system_cp = 0;
        if (GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                           reinterpret_cast<LPWSTR>(&system_cp), sizeof(system_cp) / sizeof(wchar_t)) &&
            system_cp)
            cp = system_cp;
    }
    const int n = MultiByteToWideChar(cp, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return s;
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return narrow_path(w);
}

void normalize_windows_args(int* argc, char*** argv) {
    if (GetACP() == CP_UTF8) return;   // argv is UTF-8 already
    int n = 0;
    LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w) return;
    static std::vector<std::string> text;
    static std::vector<char*> list;
    bool plain = true;
    for (int i = 0; i < n; ++i) {
        std::wstring a = w[i];
        if (i == 0) {
            wchar_t exe[4096];
            const DWORD len = GetModuleFileNameW(nullptr, exe, 4096);
            if (len && len < 4096) a.assign(exe, len);
        }
        plain = plain && ascii(a);
        text.push_back(narrow_path(a));
    }
    LocalFree(w);
    if (plain || n == 0) return;
    for (std::string& s : text) list.push_back(&s[0]);
    list.push_back(nullptr);
    *argc = n;
    *argv = list.data();
}

#else

void normalize_windows_args(int*, char***) {}

#endif

}  // namespace gbarecomp