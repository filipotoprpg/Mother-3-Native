// installer.cpp -- "Instalar MOTHER 3.exe": one file, no dependency, no admin.
//
// Asks for two files only, the player's own: the Japanese ROM and the GBA BIOS.
// Everything else travels inside (payload.xz, tools/installer/pack.py): the
// game, its DLLs, the images, the settings, and the Portuguese patch (UPS),
// which is applied to the ROM here. Neither the ROM nor the BIOS is inside.
//
// The folder it makes is the game's own layout. Everything is prepared in a
// hidden folder beside it and moved into place only when complete and checked,
// so a failed or cancelled run leaves an earlier installation as it was. A
// second run over an installation updates the game and keeps the saves
// (*.sav, *.slots) and the player's settings.
//
// Options (tests and unattended use): --rom F --bios F --dir D fill the
// fields; --no-shortcut; --shortcut-dir D puts the shortcut there; --dpi N;
// --quiet installs without a window (exit code 0 = ok, the message goes to
// stderr).
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define LZMA_API_STATIC
#include <windows.h>
#include <windowsx.h>
#include <objidl.h>
#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>
#include <lzma.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "resource.h"

using Bytes = std::vector<std::uint8_t>;
using std::wstring;

namespace {

constexpr const char* kRomJp = "4f0f493e12c2a8c61b2d809af03f7abf87a85776";    // Mother 3 (Japan)
constexpr const char* kRomPt = "330c62deaf9d285ce316e13a65feb784cec9030f";    // the same + the PT-BR patch
constexpr const char* kBios = "300c20df6731a33952ded8c436f7f186d25d3492";     // GBA BIOS
constexpr std::size_t kRomSize = 32u << 20, kBiosSize = 16384;
constexpr const wchar_t* kExe = L"MOTHER 3.exe";
constexpr const wchar_t* kRomPath = L"variants\\mother3ptbr\\roms\\mother3_ptbr.gba";
constexpr const wchar_t* kBiosPath = L"gbarecomp\\bios\\gba_bios.bin";

// ---- small helpers -----------------------------------------------------------

std::string sha1(const std::uint8_t* p, std::size_t n) {
    std::uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    auto block = [&h](const std::uint8_t* b) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = std::uint32_t(b[4 * i]) << 24 | std::uint32_t(b[4 * i + 1]) << 16 |
                   std::uint32_t(b[4 * i + 2]) << 8 | b[4 * i + 3];
        for (int i = 16; i < 80; ++i) {
            const std::uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = x << 1 | x >> 31;
        }
        std::uint32_t a = h[0], c1 = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f, k;
            if (i < 20) { f = (c1 & c) | (~c1 & d); k = 0x5A827999; }
            else if (i < 40) { f = c1 ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (c1 & c) | (c1 & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = c1 ^ c ^ d; k = 0xCA62C1D6; }
            const std::uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = d; d = c; c = c1 << 30 | c1 >> 2; c1 = a; a = t;
        }
        h[0] += a; h[1] += c1; h[2] += c; h[3] += d; h[4] += e;
    };
    std::size_t i = 0;
    for (; i + 64 <= n; i += 64) block(p + i);
    std::uint8_t tail[128] = {};
    const std::size_t rest = n - i, len = rest < 56 ? 64 : 128;
    if (rest) std::memcpy(tail, p + i, rest);
    tail[rest] = 0x80;
    const std::uint64_t bits = std::uint64_t(n) * 8;
    for (int k = 0; k < 8; ++k) tail[len - 1 - k] = std::uint8_t(bits >> (8 * k));
    block(tail);
    if (len == 128) block(tail + 64);
    char out[41];
    for (int k = 0; k < 5; ++k) std::snprintf(out + 8 * k, 9, "%08x", h[k]);
    return out;
}

std::string utf8(const wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(std::size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

wstring wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    wstring w(std::size_t(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), &w[0], n);
    return w;
}

// Paths past MAX_PATH need the \\?\ form (absolute, backslashes).
wstring longp(const wstring& p) {
    if (p.size() < 240 || p.rfind(L"\\\\", 0) == 0) return p;
    return L"\\\\?\\" + p;
}

bool is_dir(const wstring& p) {
    const DWORD a = GetFileAttributesW(longp(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
bool exists(const wstring& p) { return GetFileAttributesW(longp(p).c_str()) != INVALID_FILE_ATTRIBUTES; }

bool make_dirs(const wstring& p) {
    if (is_dir(p)) return true;
    const std::size_t s = p.find_last_of(L'\\');
    if (s != wstring::npos && s > 2 && !make_dirs(p.substr(0, s))) return false;
    return CreateDirectoryW(longp(p).c_str(), nullptr) || is_dir(p);
}

wstring parent(const wstring& p) { return p.substr(0, p.find_last_of(L'\\')); }
wstring leaf(const wstring& p) { const auto s = p.find_last_of(L"\\/"); return s == wstring::npos ? p : p.substr(s + 1); }

void remove_tree(const wstring& p) {   // (only ever called on this program's own temporary folder)
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(longp(p + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(p + L"\\" + n);
            else DeleteFileW(longp(p + L"\\" + n).c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(longp(p).c_str());
}

// Whole file; `limit` guards against picking something huge by mistake.
bool read_file(const wstring& p, Bytes* out, std::uint64_t limit) {
    HANDLE f = CreateFileW(longp(p).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(f, &sz) && std::uint64_t(sz.QuadPart) <= limit;
    if (ok) {
        out->resize(std::size_t(sz.QuadPart));
        std::size_t at = 0;
        while (ok && at < out->size()) {
            DWORD got = 0;
            ok = ReadFile(f, out->data() + at, DWORD(std::min<std::size_t>(out->size() - at, 4u << 20)), &got, nullptr) && got;
            at += got;
        }
    }
    CloseHandle(f);
    return ok;
}

struct Failure { wstring text; };
struct Cancelled {};

[[noreturn]] void fail(const wstring& t) { throw Failure{t}; }

[[noreturn]] void fail_write(const wstring& file, DWORD err) {
    if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL)
        fail(L"Acabou o espaço no disco. Libere espaço ou escolha outra pasta.");
    if (err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE || err == ERROR_LOCK_VIOLATION)
        fail(L"O arquivo \"" + leaf(file) + L"\" está em uso. Feche o jogo e tente de novo.");
    if (err == ERROR_ACCESS_DENIED || err == ERROR_WRITE_PROTECT)
        fail(L"O Windows não deixou gravar \"" + leaf(file) + L"\". Se o jogo estiver aberto, feche-o. Se não, escolha outra pasta.");
    fail(L"Não foi possível gravar \"" + leaf(file) + L"\" (erro " + std::to_wstring(err) + L" do Windows).");
}

// ---- the package inside this program -----------------------------------------
// payload.xz: "M3P1", u32 count, then per file: u8 kind, u16 path length, path
// (UTF-8), u64 size, 20 bytes of SHA-1; then the files' bytes in that order.
// kind 0: a file of the game; 1: settings, kept if the player already has
// them; 2: the UPS patch, never written to disk.

struct Entry { int kind; wstring path; std::uint64_t size; std::string sha; };

struct Unpacker {
    lzma_stream s = LZMA_STREAM_INIT;
    bool done = false;
    std::size_t total = 0;
    Unpacker() {
        HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PAYLOAD), RT_RCDATA);
        HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
        if (!g || lzma_stream_decoder(&s, 256u << 20, 0) != LZMA_OK) fail(L"O instalador está incompleto. Baixe ou copie o arquivo de novo.");
        s.next_in = static_cast<const std::uint8_t*>(LockResource(g));
        s.avail_in = total = SizeofResource(nullptr, r);
    }
    ~Unpacker() { lzma_end(&s); }
    void read(void* to, std::size_t n) {
        s.next_out = static_cast<std::uint8_t*>(to);
        s.avail_out = n;
        while (s.avail_out) {
            if (done) fail(L"O instalador está incompleto. Baixe ou copie o arquivo de novo.");
            const lzma_ret r = lzma_code(&s, s.avail_in ? LZMA_RUN : LZMA_FINISH);
            if (r == LZMA_STREAM_END) done = true;
            else if (r == LZMA_MEM_ERROR || r == LZMA_MEMLIMIT_ERROR) fail(L"Faltou memória. Feche outros programas e tente de novo.");
            else if (r != LZMA_OK) fail(L"O instalador está danificado. Baixe ou copie o arquivo de novo.");
        }
    }
    double part() const { return total ? 1.0 - double(s.avail_in) / double(total) : 1.0; }
    std::vector<Entry> index() {
        char magic[4];
        std::uint32_t n = 0;
        read(magic, 4);
        read(&n, 4);
        if (std::memcmp(magic, "M3P1", 4) != 0 || n > 1000) fail(L"O instalador está danificado. Baixe ou copie o arquivo de novo.");
        std::vector<Entry> v(n);
        for (Entry& e : v) {
            std::uint8_t kind = 0, sha[20];
            std::uint16_t len = 0;
            read(&kind, 1);
            read(&len, 2);
            std::string p(len, '\0');
            read(&p[0], len);
            read(&e.size, 8);
            read(sha, 20);
            char hex[41];
            for (int i = 0; i < 20; ++i) std::snprintf(hex + 2 * i, 3, "%02x", sha[i]);
            e.kind = kind;
            e.path = wide(p);
            std::replace(e.path.begin(), e.path.end(), L'/', L'\\');
            e.sha = hex;
        }
        return v;
    }
};

// UPS (byuu): the patch XORs the runs that differ.
Bytes apply_ups(const Bytes& src, const Bytes& ups) {
    std::size_t p = 4;
    const std::size_t end = ups.size() >= 16 ? ups.size() - 12 : 0;
    auto bad = [] { fail(L"O instalador está danificado. Baixe ou copie o arquivo de novo."); };
    if (!end || std::memcmp(ups.data(), "UPS1", 4) != 0) bad();
    auto num = [&]() -> std::uint64_t {
        std::uint64_t r = 0, s = 1;
        for (;;) {
            if (p >= end) bad();
            const std::uint8_t x = ups[p++];
            r += (x & 0x7Fu) * s;
            if (x & 0x80) return r;
            s <<= 7;
            r += s;
        }
    };
    const std::uint64_t from = num(), to = num();
    if (from != src.size() || to > (64u << 20)) bad();
    Bytes out(src.begin(), src.begin() + std::ptrdiff_t(std::min<std::uint64_t>(to, src.size())));
    out.resize(std::size_t(to), 0);
    std::uint64_t at = 0;
    while (p < end) {
        at += num();
        for (;;) {
            if (p >= end) bad();
            const std::uint8_t c = ups[p++];
            if (at < out.size()) out[std::size_t(at)] ^= c;
            ++at;
            if (!c) break;
        }
    }
    return out;
}

// ---- the two files the player gives --------------------------------------------

struct Pick {
    wstring path, note;   // note: what the field shows under its title
    Bytes data;
    bool ok = false, bad = false;
};

bool packed_archive(const Bytes& d) {
    return d.size() > 4 && (!std::memcmp(d.data(), "PK\3\4", 4) || !std::memcmp(d.data(), "Rar!", 4) ||
                            !std::memcmp(d.data(), "7z\xBC\xAF", 4));
}

void check(Pick* k, bool rom, const wstring& path) {
    *k = Pick{};
    k->path = path;
    k->bad = true;
    Bytes d;
    if (!read_file(path, &d, 512u << 20)) {
        k->note = exists(path) ? L"Não foi possível ler esse arquivo." : L"Esse arquivo não existe.";
        return;
    }
    if (packed_archive(d)) {
        k->note = rom ? L"Está compactado. Extraia e escolha o arquivo .gba." : L"Está compactado. Extraia e escolha o arquivo .bin.";
        return;
    }
    const std::string h = sha1(d.data(), d.size());
    if (rom) {
        if (h == kRomJp || h == kRomPt) {
            k->ok = true;
            k->note = leaf(path) + (h == kRomPt ? L" (já está em português)" : L"");
        } else if (d.size() >= 0xB0 && !std::memcmp(d.data() + 0xAC, "A3UJ", 4)) {
            k->note = L"ROM modificada ou incompleta. Use a japonesa original.";
        } else {
            k->note = L"Esse arquivo não é a ROM japonesa do MOTHER 3.";
        }
    } else if (h == kBios) {
        k->ok = true;
        k->note = leaf(path);
    } else {
        k->note = d.size() == kBiosSize ? L"Essa não é a BIOS original do Game Boy Advance."
                                        : L"Esse arquivo não é a BIOS do Game Boy Advance.";
    }
    if (k->ok) {
        k->bad = false;
        k->data = std::move(d);
    }
}

// ---- installing ----------------------------------------------------------------

struct Job {
    wstring dir, shortcut_dir;   // shortcut_dir empty: the desktop
    bool shortcut = true;
    std::atomic<bool> cancel{false};
    std::function<void(double, const wchar_t*)> progress = [](double, const wchar_t*) {};
};

void write_file(Job& j, const wstring& p, const std::function<bool(std::uint8_t*, std::size_t*)>& next) {
    if (!make_dirs(parent(p))) fail_write(parent(p), GetLastError());
    HANDLE f = CreateFileW(longp(p).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) fail_write(p, GetLastError());
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{f};
    static thread_local Bytes buf(1u << 20);
    for (;;) {
        if (j.cancel) throw Cancelled{};
        std::size_t n = buf.size();
        const bool more = next(buf.data(), &n);
        DWORD put = 0;
        if (n && (!WriteFile(f, buf.data(), DWORD(n), &put, nullptr) || put != n)) fail_write(p, GetLastError());
        if (!more) return;
    }
}

void write_bytes(Job& j, const wstring& p, const std::uint8_t* d, std::size_t size) {
    std::size_t at = 0;
    write_file(j, p, [&](std::uint8_t* b, std::size_t* n) {
        *n = std::min(*n, size - at);
        if (*n) std::memcpy(b, d + at, *n);
        at += *n;
        return at < size;
    });
}

wstring desktop_dir() {
    PWSTR p = nullptr;
    wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) r = p;
    CoTaskMemFree(p);
    return r;
}

bool make_shortcut(const wstring& lnk, const wstring& dir) {
    IShellLinkW* l = nullptr;
    IPersistFile* pf = nullptr;
    const wstring exe = dir + L"\\" + kExe;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&l)));
    if (ok) {
        l->SetPath(exe.c_str());
        l->SetWorkingDirectory(dir.c_str());
        l->SetIconLocation(exe.c_str(), 0);
        l->SetDescription(L"MOTHER 3");
        ok = SUCCEEDED(l->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf))) && SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
    }
    if (pf) pf->Release();
    if (l) l->Release();
    return ok;
}

// The file an existing shortcut opens ("" when there is none).
wstring shortcut_target(const wstring& lnk) {
    IShellLinkW* l = nullptr;
    IPersistFile* pf = nullptr;
    wchar_t to[MAX_PATH * 4] = L"";
    if (exists(lnk) && SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&l))) &&
        SUCCEEDED(l->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf))) && SUCCEEDED(pf->Load(lnk.c_str(), STGM_READ)))
        l->GetPath(to, int(sizeof(to) / sizeof(to[0])), nullptr, 0);
    if (pf) pf->Release();
    if (l) l->Release();
    return to;
}

// "MOTHER 3" on the desktop; a shortcut of that name that opens something
// else is the player's, and stays: this one gets the next number.
void put_shortcut(const Job& j) {
    const wstring d = j.shortcut_dir.empty() ? desktop_dir() : j.shortcut_dir, exe = j.dir + L"\\" + kExe;
    if (d.empty()) return;
    for (int n = 1; n < 10; ++n) {
        const wstring lnk = d + L"\\MOTHER 3" + (n > 1 ? L" (" + std::to_wstring(n) + L")" : L"") + L".lnk";
        const wstring old = shortcut_target(lnk);
        if (exists(lnk) && _wcsicmp(old.c_str(), exe.c_str()) != 0 && (old.empty() || exists(old))) continue;
        make_shortcut(lnk, j.dir);
        return;
    }
}

// Throws Failure or Cancelled. Nothing in j.dir changes before the last step.
void install(Job& j, const Pick& rom, const Pick& bios) {
    const wstring dir = j.dir, tmp = dir + L"\\.instalando";
    const bool had_dir = is_dir(dir);
    if (!make_dirs(dir)) fail(L"Não foi possível criar a pasta \"" + dir + L"\". Escolha outra.");
    remove_tree(tmp);
    struct Clean {
        wstring tmp, dir; bool had;
        ~Clean() { remove_tree(tmp); if (!had) RemoveDirectoryW(longp(dir).c_str()); }   // (only when empty)
    } clean{tmp, dir, had_dir};

    j.progress(0.0, L"Preparando");
    Unpacker u;
    std::vector<Entry> files = u.index();
    std::uint64_t need = kRomSize + kBiosSize + (8u << 20);
    for (const Entry& e : files) need += e.kind == 2 ? 0 : e.size;
    ULARGE_INTEGER room{};
    if (GetDiskFreeSpaceExW(dir.c_str(), &room, nullptr, nullptr) && room.QuadPart < need)
        fail(L"São precisos " + std::to_wstring((need >> 20) + 1) + L" MB livres no disco, e só há " +
             std::to_wstring(room.QuadPart >> 20) + L" MB. Libere espaço ou escolha outra pasta.");
    if (!make_dirs(tmp)) fail(L"O Windows não deixou gravar em \"" + dir + L"\". Escolha outra pasta.");
    SetFileAttributesW(longp(tmp).c_str(), FILE_ATTRIBUTE_HIDDEN);

    // 1. the package
    Bytes ups;
    for (const Entry& e : files) {
        if (e.path.find(L"..") != wstring::npos || e.path.find(L':') != wstring::npos) fail(L"O instalador está danificado. Baixe ou copie o arquivo de novo.");
        if (e.kind == 2) {
            ups.resize(std::size_t(e.size));
            u.read(ups.data(), ups.size());
            continue;
        }
        std::uint64_t left = e.size;
        write_file(j, tmp + L"\\" + e.path, [&](std::uint8_t* b, std::size_t* n) {
            *n = std::size_t(std::min<std::uint64_t>(*n, left));
            u.read(b, *n);
            left -= *n;
            j.progress(0.60 * u.part(), L"Copiando o jogo");
            return left > 0;
        });
    }

    // 2. the ROM in Portuguese, the BIOS, and where they are
    j.progress(0.62, L"Aplicando a tradução");
    const Bytes* game = &rom.data;
    Bytes patched;
    if (sha1(rom.data.data(), rom.data.size()) != kRomPt) {
        patched = apply_ups(rom.data, ups);
        game = &patched;
    }
    if (game->size() != kRomSize || sha1(game->data(), game->size()) != kRomPt)
        fail(L"A tradução não pôde ser aplicada a essa ROM.");
    j.progress(0.70, L"Aplicando a tradução");
    write_bytes(j, tmp + L"\\" + kRomPath, game->data(), game->size());
    write_bytes(j, tmp + L"\\" + kBiosPath, bios.data.data(), bios.data.size());
    files.push_back({0, kRomPath, kRomSize, kRomPt});
    files.push_back({0, kBiosPath, kBiosSize, kBios});
    for (const auto& c : {std::make_pair(L"rom.cfg", kRomPath), std::make_pair(L"bios.cfg", kBiosPath)}) {
        const std::string t = utf8(dir + L"\\" + c.second) + "\r\n";
        const auto* d = reinterpret_cast<const std::uint8_t*>(t.data());
        write_bytes(j, tmp + L"\\" + c.first, d, t.size());
        files.push_back({0, c.first, t.size(), sha1(d, t.size())});
    }

    // 3. every file read back from the disk
    std::uint64_t all = 0, seen = 0;
    for (const Entry& e : files) all += e.kind == 2 ? 0 : e.size;
    for (const Entry& e : files) {
        if (e.kind == 2) continue;
        if (j.cancel) throw Cancelled{};
        Bytes d;
        if (!read_file(tmp + L"\\" + e.path, &d, 512u << 20) || d.size() != e.size || sha1(d.data(), d.size()) != e.sha)
            fail(L"O arquivo \"" + leaf(e.path) + L"\" foi gravado com erro. O disco pode estar com problema, ou um antivírus o bloqueou.");
        seen += e.size;
        j.progress(0.75 + 0.22 * double(seen) / double(all), L"Conferindo os arquivos");
    }

    // 4. into place (a rename each, on the same disk); the game first: when it
    // is running, that is the one that fails, before anything else changed.
    if (j.cancel) throw Cancelled{};
    j.progress(0.98, L"Finalizando");
    std::stable_sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return (a.path == kExe) > (b.path == kExe); });
    for (const Entry& e : files) {
        if (e.kind == 2) continue;
        const wstring to = dir + L"\\" + e.path;
        if (e.kind == 1 && exists(to)) continue;   // the player's own settings stay
        if (!make_dirs(parent(to))) fail_write(parent(to), GetLastError());
        if (!MoveFileExW(longp(tmp + L"\\" + e.path).c_str(), longp(to).c_str(), MOVEFILE_REPLACE_EXISTING)) fail_write(to, GetLastError());
    }
    clean.had = true;
    if (j.shortcut) put_shortcut(j);
    j.progress(1.0, L"Pronto");
}

wstring default_dir() {
    // A short folder at the root of the system disk; the player's own folder
    // when that root is closed to this account.
    wchar_t drive[8] = L"C:";
    GetEnvironmentVariableW(L"SystemDrive", drive, 8);
    const wstring a = wstring(drive) + L"\\Jogos";
    bool ok = is_dir(a);
    if (ok) {
        const wstring t = a + L"\\.m3teste";
        ok = CreateDirectoryW(t.c_str(), nullptr);
        if (ok) RemoveDirectoryW(t.c_str());
    } else if (CreateDirectoryW(a.c_str(), nullptr)) {
        RemoveDirectoryW(a.c_str());
        ok = true;
    }
    if (ok) return a + L"\\MOTHER 3";
    PWSTR p = nullptr;
    wstring r = wstring(drive) + L"\\MOTHER 3";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p)) && p) r = wstring(p) + L"\\Jogos\\MOTHER 3";
    CoTaskMemFree(p);
    return r;
}

// ---- the window ------------------------------------------------------------------

namespace gp = Gdiplus;
constexpr int kW = 720, kH = 540;
constexpr UINT WM_APP_PROGRESS = WM_APP + 1, WM_APP_DONE = WM_APP + 2;

enum Page { kChoose, kWorking, kDone, kFailed };
enum Id { kNone, kPickRom, kPickBios, kChangeDir, kShortcut, kInstall, kPlay, kOpenDir, kBack };

struct Ui {
    HWND wnd = nullptr;
    float k = 1.0f;   // screen pixels per layout pixel
    Page page = kChoose;
    Pick rom, bios;
    wstring dir;
    bool shortcut = true, checking = false, close_after = false;
    Id hot = kNone, down = kNone, focus = kNone;
    bool show_focus = false;
    UINT dpi = 0;   // --dpi
    std::unique_ptr<gp::Image> logo;
    Job job;
    std::thread worker;
    std::atomic<int> permille{0};
    std::atomic<const wchar_t*> step{L""};
    wstring error;
} g;

struct Hit { Id id; gp::RectF r; };

gp::RectF card(int i) { return gp::RectF(60.0f, 200.0f + 80.0f * float(i), 600.0f, 68.0f); }

std::vector<Hit> hits() {
    std::vector<Hit> v;
    if (g.page == kChoose) {
        for (int i = 0; i < 2; ++i) {
            const gp::RectF c = card(i);
            v.push_back({i ? kPickBios : kPickRom, gp::RectF(c.X + c.Width - 126.0f, c.Y + 16.0f, 110.0f, 36.0f)});
        }
        v.push_back({kChangeDir, gp::RectF(590.0f, 366.0f, 70.0f, 26.0f)});
        v.push_back({kShortcut, gp::RectF(60.0f, 398.0f, 270.0f, 26.0f)});
        v.push_back({kInstall, gp::RectF(230.0f, 440.0f, 260.0f, 48.0f)});
    } else if (g.page == kDone) {
        v.push_back({kPlay, gp::RectF(140.0f, 400.0f, 210.0f, 48.0f)});
        v.push_back({kOpenDir, gp::RectF(370.0f, 400.0f, 210.0f, 48.0f)});
    } else if (g.page == kFailed) {
        v.push_back({kBack, gp::RectF(255.0f, 400.0f, 210.0f, 48.0f)});
    }
    return v;
}

bool enabled(Id id) { return id != kInstall || (g.rom.ok && g.bios.ok); }

void round_path(gp::GraphicsPath* p, const gp::RectF& r, float rad) {
    const float d = rad * 2.0f;
    p->AddArc(r.X, r.Y, d, d, 180, 90);
    p->AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p->AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p->AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p->CloseFigure();
}

void fill_round(gp::Graphics& c, const gp::RectF& r, float rad, gp::Color fill, gp::Color line = gp::Color(0, 0, 0, 0)) {
    gp::GraphicsPath p;
    round_path(&p, r, rad);
    gp::SolidBrush b(fill);
    c.FillPath(&b, &p);
    if (line.GetAlpha()) {
        gp::Pen pen(line, 1.0f);
        c.DrawPath(&pen, &p);
    }
}

enum Align { kLeft, kCenter };

void text(gp::Graphics& c, const wstring& s, const gp::RectF& r, float size, bool bold, gp::Color col, Align al = kLeft,
          bool path = false, bool wrap = false) {
    gp::FontFamily fam(L"Segoe UI");   // (every Windows since Vista)
    gp::Font font(fam.IsAvailable() ? &fam : gp::FontFamily::GenericSansSerif(), size, bold ? gp::FontStyleBold : gp::FontStyleRegular, gp::UnitPixel);
    gp::StringFormat fmt(gp::StringFormat::GenericTypographic());
    if (!wrap) fmt.SetFormatFlags(fmt.GetFormatFlags() | gp::StringFormatFlagsNoWrap);
    else fmt.SetFormatFlags(fmt.GetFormatFlags() & ~gp::StringFormatFlagsNoWrap);
    fmt.SetTrimming(path ? gp::StringTrimmingEllipsisPath : gp::StringTrimmingEllipsisCharacter);
    fmt.SetAlignment(al == kCenter ? gp::StringAlignmentCenter : gp::StringAlignmentNear);
    fmt.SetLineAlignment(wrap ? gp::StringAlignmentNear : gp::StringAlignmentCenter);
    gp::SolidBrush b(col);
    c.DrawString(s.c_str(), -1, &font, r, &fmt, &b);
}

const gp::Color kInk(255, 240, 240, 242), kSoft(255, 160, 164, 174), kCard(255, 24, 26, 32), kLine(255, 48, 52, 62),
    kGood(255, 98, 190, 116), kBad(255, 240, 120, 108), kWood(255, 196, 124, 58), kWoodHot(255, 214, 142, 74);

void tick(gp::Graphics& c, float x, float y, float s, gp::Color col, float w) {
    gp::Pen p(col, w);
    p.SetLineCap(gp::LineCapRound, gp::LineCapRound, gp::DashCapRound);
    p.SetLineJoin(gp::LineJoinRound);
    const gp::PointF pt[3] = {{x + s * 0.26f, y + s * 0.53f}, {x + s * 0.44f, y + s * 0.70f}, {x + s * 0.75f, y + s * 0.34f}};
    c.DrawLines(&p, pt, 3);
}

void button(gp::Graphics& c, const Hit& h, const wstring& label, bool primary) {
    const bool on = enabled(h.id), hot = g.hot == h.id && on, down = hot && g.down == h.id;
    gp::Color fill = primary ? (hot ? kWoodHot : kWood) : (hot ? gp::Color(255, 58, 63, 75) : gp::Color(255, 42, 46, 56));
    if (down) fill = primary ? gp::Color(255, 170, 104, 44) : gp::Color(255, 34, 37, 46);
    if (!on) fill = gp::Color(255, 34, 36, 43);
    fill_round(c, h.r, 8.0f, fill);
    if (g.show_focus && g.focus == h.id) {
        gp::GraphicsPath p;
        gp::RectF r = h.r;
        r.Inflate(3.0f, 3.0f);
        round_path(&p, r, 10.0f);
        gp::Pen pen(gp::Color(255, 230, 230, 235), 1.5f);
        c.DrawPath(&pen, &p);
    }
    text(c, label, h.r, primary ? 18.0f : 15.0f, primary, on ? (primary ? gp::Color(255, 255, 255, 255) : kInk) : gp::Color(255, 104, 108, 118), kCenter);
}

const Hit* find(const std::vector<Hit>& v, Id id) {
    for (const Hit& h : v)
        if (h.id == id) return &h;
    return nullptr;
}

void draw(gp::Graphics& c) {
    c.SetSmoothingMode(gp::SmoothingModeAntiAlias);
    c.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    c.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
    c.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
    c.Clear(gp::Color(255, 0, 0, 0));
    c.ScaleTransform(g.k, g.k);
    gp::LinearGradientBrush bg(gp::RectF(0, 150, float(kW), float(kH - 150)), gp::Color(255, 0, 0, 0), gp::Color(255, 16, 18, 26), gp::LinearGradientModeVertical);
    c.FillRectangle(&bg, gp::RectF(0, 151, float(kW), float(kH - 151)));
    if (g.logo) {
        const float w = 430.0f, h = w * float(g.logo->GetHeight()) / float(g.logo->GetWidth());
        c.DrawImage(g.logo.get(), gp::RectF((kW - w) * 0.5f, 32.0f, w, h));
    }
    const std::vector<Hit> v = hits();
    if (g.page == kChoose) {
        text(c, L"Escolha os dois arquivos para instalar o jogo.", gp::RectF(60, 160, 600, 24), 16.0f, false, kSoft, kCenter);
        for (int i = 0; i < 2; ++i) {
            const Pick& p = i ? g.bios : g.rom;
            const gp::RectF r = card(i);
            fill_round(c, r, 10.0f, kCard, p.ok ? gp::Color(255, 52, 92, 62) : p.bad ? gp::Color(255, 110, 58, 54) : kLine);
            const gp::RectF dot(r.X + 18.0f, r.Y + 18.0f, 32.0f, 32.0f);
            gp::SolidBrush b(p.ok ? kGood : gp::Color(255, 46, 50, 60));
            c.FillEllipse(&b, dot);
            if (p.ok) tick(c, dot.X, dot.Y, dot.Width, gp::Color(255, 14, 30, 18), 3.0f);
            else text(c, i ? L"2" : L"1", dot, 16.0f, true, kSoft, kCenter);
            text(c, i ? L"BIOS do Game Boy Advance" : L"ROM japonesa do MOTHER 3", gp::RectF(r.X + 66, r.Y + 11, 390, 24), 17.0f, true, kInk);
            wstring note = p.note;
            if (note.empty()) note = i ? L"Arquivo gba_bios.bin, de 16 KB" : L"Arquivo .gba original, de 32 MB";
            text(c, note, gp::RectF(r.X + 66, r.Y + 36, 402, 20), 14.0f, false, p.bad ? kBad : kSoft);
            button(c, v[std::size_t(i)], p.ok ? L"Trocar" : L"Escolher", false);
        }
        text(c, L"Instalar em", gp::RectF(60, 366, 84, 26), 15.0f, false, kSoft);
        text(c, g.dir, gp::RectF(146, 366, 432, 26), 15.0f, false, kInk, kLeft, true);
        const Hit* ch = find(v, kChangeDir);
        text(c, L"Alterar", ch->r, 15.0f, false, g.hot == kChangeDir ? kWoodHot : kWood, kCenter);
        const Hit* sc = find(v, kShortcut);
        const gp::RectF box(sc->r.X, sc->r.Y + 4.0f, 18.0f, 18.0f);
        fill_round(c, box, 4.0f, g.shortcut ? kWood : kCard, g.shortcut ? kWood : gp::Color(255, 90, 95, 108));
        if (g.shortcut) tick(c, box.X, box.Y, box.Width, gp::Color(255, 255, 255, 255), 2.0f);
        text(c, L"Criar atalho na área de trabalho", gp::RectF(sc->r.X + 28, sc->r.Y, 240, 26), 15.0f, false, kInk);
        for (const Hit* h : {ch, sc})
            if (g.show_focus && g.focus == h->id) {
                gp::Pen pen(gp::Color(255, 230, 230, 235), 1.5f);
                gp::GraphicsPath p;
                gp::RectF q = h->r;
                q.Inflate(3.0f, 1.0f);
                round_path(&p, q, 6.0f);
                c.DrawPath(&pen, &p);
            }
        button(c, *find(v, kInstall), L"Instalar", true);
        text(c, L"Tradução para o português: equipe EarthBound Brasil", gp::RectF(60, 504, 600, 20), 13.0f, false, gp::Color(255, 112, 116, 128), kCenter);
    } else if (g.page == kWorking) {
        const float f = float(g.permille) / 1000.0f;
        text(c, L"Instalando o MOTHER 3", gp::RectF(60, 236, 600, 32), 22.0f, true, kInk, kCenter);
        const gp::RectF bar(110.0f, 296.0f, 500.0f, 14.0f);
        fill_round(c, bar, 7.0f, gp::Color(255, 38, 41, 50));
        if (f > 0.03f) fill_round(c, gp::RectF(bar.X, bar.Y, bar.Width * f, bar.Height), 7.0f, kWood);
        text(c, g.step.load(), gp::RectF(110, 322, 400, 24), 15.0f, false, kSoft);
        wchar_t pc[16];
        std::swprintf(pc, 16, L"%d%%", int(f * 100.0f));
        gp::RectF r(560.0f, 322.0f, 50.0f, 24.0f);
        text(c, pc, r, 15.0f, false, kInk, kCenter);
    } else if (g.page == kDone) {
        gp::SolidBrush b(kGood);
        c.FillEllipse(&b, gp::RectF(330, 190, 60, 60));
        tick(c, 330, 190, 60, gp::Color(255, 14, 30, 18), 5.0f);
        text(c, L"MOTHER 3 instalado", gp::RectF(60, 268, 600, 34), 24.0f, true, kInk, kCenter);
        text(c, g.dir, gp::RectF(80, 308, 560, 24), 15.0f, false, kSoft, kCenter, true);
        text(c, L"Seus jogos salvos ficam nessa mesma pasta.", gp::RectF(60, 334, 600, 24), 15.0f, false, kSoft, kCenter);
        button(c, v[0], L"Jogar", true);
        button(c, v[1], L"Abrir a pasta", false);
    } else {
        text(c, L"Não foi possível instalar", gp::RectF(60, 220, 600, 34), 22.0f, true, kInk, kCenter);
        text(c, g.error, gp::RectF(100, 272, 520, 110), 16.0f, false, kSoft, kCenter, false, true);
        button(c, v[0], L"Voltar", true);
    }
}

void repaint() { InvalidateRect(g.wnd, nullptr, FALSE); }

wstring pick_file(bool rom) {
    IFileOpenDialog* d = nullptr;
    wstring out;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, reinterpret_cast<void**>(&d)))) return out;
    const COMDLG_FILTERSPEC r[] = {{L"ROM de Game Boy Advance (*.gba)", L"*.gba"}, {L"Todos os arquivos", L"*.*"}};
    const COMDLG_FILTERSPEC b[] = {{L"BIOS do Game Boy Advance (*.bin)", L"*.bin"}, {L"Todos os arquivos", L"*.*"}};
    d->SetFileTypes(2, rom ? r : b);
    d->SetTitle(rom ? L"Escolha a ROM japonesa do MOTHER 3" : L"Escolha a BIOS do Game Boy Advance");
    IShellItem* it = nullptr;
    PWSTR p = nullptr;
    if (SUCCEEDED(d->Show(g.wnd)) && SUCCEEDED(d->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) out = p;
    CoTaskMemFree(p);
    if (it) it->Release();
    d->Release();
    return out;
}

wstring trim_slash(wstring p) {
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    return p;
}

// The folder the player picks holds the game's folder, unless it already is
// one (or an empty folder named like it).
wstring game_dir_in(const wstring& picked) {
    const wstring p = trim_slash(picked);
    if (exists(p + L"\\" + kExe) || _wcsicmp(leaf(p).c_str(), L"MOTHER 3") == 0) return p;
    return p + (p.back() == L'\\' ? L"" : L"\\") + L"MOTHER 3";
}

wstring pick_dir() {
    IFileOpenDialog* d = nullptr;
    wstring out;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, reinterpret_cast<void**>(&d)))) return out;
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    d->SetTitle(L"Escolha onde a pasta do jogo vai ficar");
    IShellItem* it = nullptr;
    PWSTR p = nullptr;
    if (SUCCEEDED(d->Show(g.wnd)) && SUCCEEDED(d->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) out = p;
    CoTaskMemFree(p);
    if (it) it->Release();
    d->Release();
    return out;
}

void take(bool rom, const wstring& path) {
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    check(rom ? &g.rom : &g.bios, rom, path);
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    repaint();
}

void start_install() {
    if (g.worker.joinable()) g.worker.join();
    g.page = kWorking;
    g.permille = 0;
    g.step = L"Preparando";
    g.job.dir = g.dir;
    g.job.shortcut = g.shortcut;
    g.job.cancel = false;
    g.job.progress = [](double f, const wchar_t* s) {
        const int p = int(f * 1000.0);
        const bool same = p == g.permille && s == g.step.load();
        g.permille = p;
        g.step = s;
        if (!same) PostMessageW(g.wnd, WM_APP_PROGRESS, 0, 0);
    };
    g.worker = std::thread([] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        WPARAM r = 0;   // 0 ok, 1 failed, 2 cancelled
        try {
            install(g.job, g.rom, g.bios);
        } catch (const Failure& f) {
            g.error = f.text;
            r = 1;
        } catch (const Cancelled&) {
            r = 2;
        } catch (const std::bad_alloc&) {
            g.error = L"Faltou memória. Feche outros programas e tente de novo.";
            r = 1;
        }
        CoUninitialize();
        PostMessageW(g.wnd, WM_APP_DONE, r, 0);
    });
    repaint();
}

void act(Id id) {
    if (!enabled(id)) return;
    switch (id) {
        case kPickRom:
        case kPickBios: {
            const wstring p = pick_file(id == kPickRom);
            if (!p.empty()) take(id == kPickRom, p);
            break;
        }
        case kChangeDir: {
            const wstring p = pick_dir();
            if (!p.empty()) g.dir = game_dir_in(p);
            break;
        }
        case kShortcut: g.shortcut = !g.shortcut; break;
        case kInstall: start_install(); break;
        case kPlay: {
            const wstring exe = g.dir + L"\\" + kExe;
            ShellExecuteW(g.wnd, L"open", exe.c_str(), nullptr, g.dir.c_str(), SW_SHOWNORMAL);
            DestroyWindow(g.wnd);
            return;
        }
        case kOpenDir: ShellExecuteW(g.wnd, L"open", g.dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case kBack: g.page = kChoose; break;
        default: break;
    }
    repaint();
}

Id at(LPARAM lp) {
    const float x = float(GET_X_LPARAM(lp)) / g.k, y = float(GET_Y_LPARAM(lp)) / g.k;
    for (const Hit& h : hits())
        if (h.r.Contains(x, y)) return h.id;
    return kNone;
}

void move_focus(int step) {
    std::vector<Id> v;
    for (const Hit& h : hits())
        if (enabled(h.id)) v.push_back(h.id);
    if (v.empty()) return;
    const auto it = std::find(v.begin(), v.end(), g.focus);
    const int n = int(v.size()), i = it == v.end() ? (step > 0 ? 0 : n - 1) : int(it - v.begin()) + step;
    g.focus = v[std::size_t((i % n + n) % n)];
    g.show_focus = true;
    repaint();
}

void size_window(HWND w, UINT dpi, const RECT* place) {
    g.k = float(dpi) / 96.0f;
    RECT r{0, 0, LONG(kW * g.k + 0.5f), LONG(kH * g.k + 0.5f)};
    using Fn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static const Fn adjust = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32"), "AdjustWindowRectExForDpi")));
    const DWORD st = DWORD(GetWindowLongPtrW(w, GWL_STYLE));
    if (!adjust || !adjust(&r, st, FALSE, 0, dpi)) AdjustWindowRectEx(&r, st, FALSE, 0);
    const int cx = r.right - r.left, cy = r.bottom - r.top;
    if (place) {
        SetWindowPos(w, nullptr, place->left, place->top, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi);
    // (a small screen, 1366x768 at 150%: the window shrinks to fit)
    const int room_w = mi.rcWork.right - mi.rcWork.left, room_h = mi.rcWork.bottom - mi.rcWork.top;
    const int frame_w = cx - int(kW * g.k + 0.5f), frame_h = cy - int(kH * g.k + 0.5f);
    const float fit = std::min(float(room_w - frame_w) / (kW * g.k), float(room_h - frame_h) / (kH * g.k));
    if (fit < 1.0f && fit > 0.2f) g.k *= fit;
    const int w2 = int(kW * g.k + 0.5f) + frame_w, h2 = int(kH * g.k + 0.5f) + frame_h;
    SetWindowPos(w, nullptr, mi.rcWork.left + (room_w - w2) / 2, mi.rcWork.top + (room_h - h2) / 2, w2, h2, SWP_NOZORDER | SWP_NOACTIVATE);
}

void paint(HDC to) {
    RECT r;
    GetClientRect(g.wnd, &r);
    if (r.right < 1 || r.bottom < 1) return;
    gp::Bitmap bmp(r.right, r.bottom, PixelFormat32bppPARGB);
    {
        gp::Graphics c(&bmp);
        draw(c);
    }
    gp::Graphics out(to);
    out.DrawImage(&bmp, 0, 0, r.right, r.bottom);
}

LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            paint(BeginPaint(w, &ps));
            EndPaint(w, &ps);
            return 0;
        }
        case WM_PRINTCLIENT: paint(reinterpret_cast<HDC>(wp)); return 0;
        case WM_DPICHANGED: size_window(w, HIWORD(wp), reinterpret_cast<const RECT*>(lp)); repaint(); return 0;
        case WM_MOUSEMOVE: {
            const Id id = at(lp);
            if (id != g.hot) {
                g.hot = id;
                repaint();
            }
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, w, 0};
            TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE: g.hot = kNone; repaint(); return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, g.hot != kNone && enabled(g.hot) ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN:
            g.hot = g.down = at(lp);
            g.focus = g.down;
            g.show_focus = false;
            SetCapture(w);
            repaint();
            return 0;
        case WM_LBUTTONUP: {
            const Id id = at(lp), was = g.down;
            g.down = kNone;
            ReleaseCapture();
            repaint();
            if (id != kNone && id == was) act(id);
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_TAB) move_focus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
            else if (wp == VK_DOWN || wp == VK_RIGHT) move_focus(1);
            else if (wp == VK_UP || wp == VK_LEFT) move_focus(-1);
            else if ((wp == VK_RETURN || wp == VK_SPACE) && !(lp & (1 << 30))) {
                if (g.focus != kNone && find(hits(), g.focus)) act(g.focus);
                else if (wp == VK_RETURN) act(g.page == kChoose ? kInstall : g.page == kDone ? kPlay : g.page == kFailed ? kBack : kNone);
            } else if (wp == VK_ESCAPE) SendMessageW(w, WM_CLOSE, 0, 0);
            return 0;
        case WM_DROPFILES: {   // files dropped on the window: each goes to its own field
            HDROP d = reinterpret_cast<HDROP>(wp);
            const UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; g.page == kChoose && i < n && i < 8; ++i) {
                wstring p(DragQueryFileW(d, i, nullptr, 0) + 1, L'\0');
                DragQueryFileW(d, i, &p[0], UINT(p.size()));
                p.pop_back();
                WIN32_FILE_ATTRIBUTE_DATA a{};
                GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a);
                take(a.nFileSizeHigh || a.nFileSizeLow > (1u << 20), p);
            }
            DragFinish(d);
            return 0;
        }
        case WM_APP_PROGRESS: repaint(); return 0;
        case WM_APP_DONE:
            if (g.worker.joinable()) g.worker.join();
            g.page = wp == 0 ? kDone : wp == 1 ? kFailed : kChoose;
            g.focus = g.hot = kNone;
            if (g.close_after) DestroyWindow(w);
            else repaint();
            return 0;
        case WM_CLOSE:
            if (g.page == kWorking) {   // stops at the next piece; what was there before stays
                g.close_after = true;
                g.job.cancel = true;
                return 0;
            }
            DestroyWindow(w);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        default: break;
    }
    return DefWindowProcW(w, m, wp, lp);
}

struct Blob { const void* p = nullptr; DWORD n = 0; };
Blob resource(int id) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
    return h ? Blob{LockResource(h), SizeofResource(nullptr, r)} : Blob{};
}

int run_window(HINSTANCE inst) {
    ULONG_PTR token = 0;
    gp::GdiplusStartupInput in;
    if (gp::GdiplusStartup(&token, &in, nullptr) != gp::Ok) return 1;
    const Blob l = resource(IDR_LOGO);
    IStream* st = l.p ? SHCreateMemStream(static_cast<const BYTE*>(l.p), l.n) : nullptr;
    if (st) {
        g.logo.reset(gp::Image::FromStream(st));
        st->Release();
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wc.lpszClassName = L"Mother3Instalador";
    RegisterClassExW(&wc);
    HWND w = CreateWindowExW(0, wc.lpszClassName, L"Instalar MOTHER 3", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT, kW, kH, nullptr, nullptr, inst, nullptr);
    if (!w) return 1;
    g.wnd = w;
    using DpiFn = UINT(WINAPI*)(HWND);
    const auto dpi_of = reinterpret_cast<DpiFn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32"), "GetDpiForWindow")));
    UINT dpi = g.dpi ? g.dpi : dpi_of ? dpi_of(w) : 0;
    if (!dpi) {
        HDC dc = GetDC(nullptr);
        dpi = UINT(GetDeviceCaps(dc, LOGPIXELSX));
        ReleaseDC(nullptr, dc);
    }
    size_window(w, dpi, nullptr);
    DragAcceptFiles(w, TRUE);
    ShowWindow(w, SW_SHOWNORMAL);
    SetForegroundWindow(w);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g.worker.joinable()) g.worker.join();
    g.logo.reset();
    gp::GdiplusShutdown(token);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    // Only the system's own DLLs, never one lying beside a downloaded installer.
    SetDllDirectoryW(L"");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int n = 0;
    LPWSTR* a = CommandLineToArgvW(GetCommandLineW(), &n);
    bool quiet = false;
    wstring rom, bios;
    for (int i = 1; a && i < n; ++i) {
        const wstring s = a[i];
        const auto value = [&]() -> wstring { return i + 1 < n ? a[++i] : L""; };
        if (s == L"--rom") rom = value();
        else if (s == L"--bios") bios = value();
        else if (s == L"--dir") g.dir = trim_slash(value());
        else if (s == L"--no-shortcut") g.shortcut = false;
        else if (s == L"--shortcut-dir") g.job.shortcut_dir = trim_slash(value());
        else if (s == L"--dpi") g.dpi = UINT(std::max(0, _wtoi(value().c_str())));
        else if (s == L"--quiet") quiet = true;
    }
    LocalFree(a);
    if (g.dir.empty()) g.dir = default_dir();
    wchar_t full[4096];
    if (GetFullPathNameW(g.dir.c_str(), 4096, full, nullptr)) g.dir = trim_slash(full);
    if (!rom.empty()) check(&g.rom, true, rom);
    if (!bios.empty()) check(&g.bios, false, bios);
    if (!quiet) return run_window(inst);
    wstring msg;
    if (!g.rom.ok) msg = L"ROM: " + (g.rom.note.empty() ? L"não informada" : g.rom.note);
    else if (!g.bios.ok) msg = L"BIOS: " + (g.bios.note.empty() ? L"não informada" : g.bios.note);
    else {
        g.job.dir = g.dir;
        g.job.shortcut = g.shortcut;
        try {
            install(g.job, g.rom, g.bios);
        } catch (const Failure& f) {
            msg = f.text;
        } catch (const std::bad_alloc&) {
            msg = L"Faltou memória.";
        }
    }
    if (!msg.empty()) std::fprintf(stderr, "%s\n", utf8(msg).c_str());
    return msg.empty() ? 0 : 1;
}
