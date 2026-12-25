#include "single_instance.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include "win_paths.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace gbarecomp {

#if defined(_WIN32)

bool claim_save_for_this_process(const std::string& save_path, int wait_ms) {
    if (save_path.empty()) return true;
    std::error_code ec;
    std::filesystem::path p = std::filesystem::weakly_canonical(save_path, ec);
    if (ec) p = std::filesystem::absolute(save_path, ec);
    std::wstring key = p.wstring();
    if (!key.empty()) CharLowerBuffW(&key[0], static_cast<DWORD>(key.size()));
    std::uint64_t h = 1469598103934665603ull;   // FNV-1a: an object name has no '\' and a length limit
    for (const wchar_t c : key) h = (h ^ static_cast<std::uint64_t>(c)) * 1099511628211ull;
    wchar_t name[64];
    std::swprintf(name, 64, L"Global\\gbarecomp-save-%016llx", static_cast<unsigned long long>(h));
    // Never closed: the system releases it when the process ends, however it ends.
    HANDLE m = CreateMutexW(nullptr, FALSE, name);
    if (!m) return GetLastError() != ERROR_ACCESS_DENIED;   // another user's copy holds it / no such object: play on
    const DWORD r = WaitForSingleObject(m, static_cast<DWORD>(wait_ms < 0 ? 0 : wait_ms));
    if (r != WAIT_TIMEOUT) return true;   // ours, or left behind by a copy that crashed
    CloseHandle(m);
    return false;
}

namespace {
struct Find { std::wstring exe; DWORD self; HWND found; };

BOOL CALLBACK find_window(HWND w, LPARAM l) {
    Find& f = *reinterpret_cast<Find*>(l);
    if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid || pid == f.self) return TRUE;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return TRUE;
    wchar_t path[4096];
    DWORD n = 4096;
    const bool same = QueryFullProcessImageNameW(p, 0, path, &n) && _wcsicmp(path, f.exe.c_str()) == 0;
    CloseHandle(p);
    if (!same) return TRUE;
    f.found = w;
    return FALSE;
}
}  // namespace

bool show_other_instance() {
    wchar_t exe[4096];
    const DWORD n = GetModuleFileNameW(nullptr, exe, 4096);
    if (!n || n >= 4096) return false;
    Find f{std::wstring(exe, n), GetCurrentProcessId(), nullptr};
    EnumWindows(find_window, reinterpret_cast<LPARAM>(&f));
    if (!f.found) return false;
    if (IsIconic(f.found)) ShowWindow(f.found, SW_RESTORE);
    return SetForegroundWindow(f.found) != 0;
}

void host_message(const std::string& title, const std::string& text, bool error) {
    MessageBoxW(nullptr, wide_from_utf8(text).c_str(), wide_from_utf8(title).c_str(),
                MB_OK | MB_SETFOREGROUND | (error ? MB_ICONERROR : MB_ICONWARNING));
}

bool host_ask_retry(const std::string& title, const std::string& text) {
    return MessageBoxW(nullptr, wide_from_utf8(text).c_str(), wide_from_utf8(title).c_str(),
                       MB_RETRYCANCEL | MB_SETFOREGROUND | MB_ICONERROR) == IDRETRY;
}

#else

bool claim_save_for_this_process(const std::string&, int) { return true; }
bool show_other_instance() { return false; }
void host_message(const std::string&, const std::string&, bool) {}
bool host_ask_retry(const std::string&, const std::string&) { return false; }

#endif

}  // namespace gbarecomp