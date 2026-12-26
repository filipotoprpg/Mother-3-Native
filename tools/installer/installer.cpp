// installer.cpp -- "Instalar MOTHER 3.exe": one file, no dependency, no admin.
//
// Asks for two files only, the player's own: the Japanese ROM and the GBA BIOS.
// Everything else travels inside (payload.xz, tools/installer/pack.py): the
// game, its DLLs, the images, the settings, and the Portuguese and English
// patches (UPS), which are applied to the ROM here: the installed game has the
// three languages. Neither the ROM nor the BIOS is inside.
//
// "Language" in the bar is the language of this window and of the game it
// installs: an earlier installation's, or that of Windows, until it is chosen.
//
// The folder it makes is the game's own layout. Everything is prepared in a
// hidden folder beside it and moved into place only when complete and checked,
// so a failed or cancelled run leaves an earlier installation as it was. A
// second run over an installation updates the game and keeps the saves
// (*.sav, *.slots) and the player's settings.
//
// Options (tests and unattended use): --rom F --bios F --dir D fill the
// fields; --lang pt|en|ja; --no-shortcut; --shortcut-dir D puts the shortcut there; --dpi N;
// --quiet installs without a window (exit code 0 = ok, the message goes to
// stderr).
//
// --update --exe F --wait PID is the game's own "Atualizar"
// (src/mother3_update.cpp): waits for that process to end, updates the
// installation F belongs to with the ROM and the BIOS already in it, and opens
// the game again. Without them it asks for the two files as usual.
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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "resource.h"

using Bytes = std::vector<std::uint8_t>;
using std::wstring;

namespace {

enum Language { kPt, kEn, kJa, kLanguages };
struct Rom { const wchar_t* path; const char *sha1, *key; const wchar_t* name; };   // key, name: as the game has them (src/mother3_language.cpp)
constexpr Rom kRoms[kLanguages] = {
    {L"variants\\mother3ptbr\\roms\\mother3_ptbr.gba", "330c62deaf9d285ce316e13a65feb784cec9030f", "pt", L"Português"},   // + the PT-BR patch
    {L"variants\\mother3en\\roms\\mother3_en.gba", "306fb8874533b0fd0796208faa8bed2db4ae77fb", "en", L"English"},          // + the English patch, v1.3
    {L"variants\\mother3\\roms\\mother3_jpn.gba", "4f0f493e12c2a8c61b2d809af03f7abf87a85776", "ja", L"日本語"},           // Mother 3 (Japan)
};
constexpr const char* kBios = "300c20df6731a33952ded8c436f7f186d25d3492";     // GBA BIOS
constexpr std::size_t kRomSize = 32u << 20, kBiosSize = 16384;
constexpr const wchar_t* kExe = L"MOTHER 3.exe";
constexpr const wchar_t* kBiosPath = L"gbarecomp\\bios\\gba_bios.bin";

// ---- the texts ---------------------------------------------------------------

struct T { const wchar_t *pt = L"", *en = L"", *ja = L""; };
std::atomic<int> language{kPt};
const wchar_t* tr(const T& t) { return language == kPt ? t.pt : language == kEn ? t.en : t.ja; }

// {0} and {1} in a text.
wstring fill(const T& t, std::initializer_list<wstring> with) {
    wstring s = tr(t);
    int i = 0;
    for (const wstring& w : with) {
        const wstring mark = L"{" + std::to_wstring(i++) + L"}";
        if (const std::size_t at = s.find(mark); at != wstring::npos) s.replace(at, mark.size(), w);
    }
    return s;
}

constexpr T kIncomplete{L"O instalador está incompleto. Baixe ou copie o arquivo de novo.", L"The installer is incomplete. Download or copy the file again.",
                        L"インストーラーが不完全です。もう一度ダウンロードするか、コピーしてください。"};
constexpr T kDamaged{L"O instalador está danificado. Baixe ou copie o arquivo de novo.", L"The installer is damaged. Download or copy the file again.",
                     L"インストーラーが壊れています。もう一度ダウンロードするか、コピーしてください。"};
constexpr T kNoMemory{L"Faltou memória. Feche outros programas e tente de novo.", L"Not enough memory. Close other programs and try again.",
                      L"メモリが足りません。ほかのプログラムを終了して、もう一度お試しください。"};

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

bool updating = false;   // --update

struct Failure { wstring text; };
struct Cancelled {};

[[noreturn]] void fail(const T& t, std::initializer_list<wstring> with = {}) { throw Failure{fill(t, with)}; }

[[noreturn]] void fail_write(const wstring& file, DWORD err) {
    if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL)
        fail(updating ? T{L"Acabou o espaço no disco. Libere espaço e tente de novo.", L"The disk is full. Free up some space and try again.",
                          L"ディスクの空き容量がなくなりました。空き容量を増やして、もう一度お試しください。"}
                      : T{L"Acabou o espaço no disco. Libere espaço ou escolha outra pasta.", L"The disk is full. Free up some space or choose another folder.",
                          L"ディスクの空き容量がなくなりました。空き容量を増やすか、別のフォルダを選んでください。"});
    if (err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE || err == ERROR_LOCK_VIOLATION)
        fail(T{L"O arquivo \"{0}\" está em uso. Feche o jogo e tente de novo.", L"The file \"{0}\" is in use. Close the game and try again.",
               L"ファイル「{0}」は使用中です。ゲームを終了して、もう一度お試しください。"}, {leaf(file)});
    if (err == ERROR_ACCESS_DENIED || err == ERROR_WRITE_PROTECT)
        fail(updating ? T{L"O Windows não deixou gravar \"{0}\". Se o jogo estiver aberto, feche-o e tente de novo.",
                          L"Windows did not allow \"{0}\" to be written. If the game is open, close it and try again.",
                          L"「{0}」を書き込めませんでした。ゲームが開いている場合は、終了してもう一度お試しください。"}
                      : T{L"O Windows não deixou gravar \"{0}\". Se o jogo estiver aberto, feche-o. Se não, escolha outra pasta.",
                          L"Windows did not allow \"{0}\" to be written. If the game is open, close it. If not, choose another folder.",
                          L"「{0}」を書き込めませんでした。ゲームが開いている場合は終了してください。開いていない場合は、別のフォルダを選んでください。"}, {leaf(file)});
    fail(T{L"Não foi possível gravar \"{0}\" (erro {1} do Windows).", L"Could not write \"{0}\" (Windows error {1}).",
           L"「{0}」を書き込めませんでした（Windowsエラー {1}）。"}, {leaf(file), std::to_wstring(err)});
}

// ---- the package inside this program -----------------------------------------
// payload.xz: "M3P1", u32 count, then per file: u8 kind, u16 path length, path
// (UTF-8), u64 size, 20 bytes of SHA-1; then the files' bytes in that order.
// kind 0: a file of the game; 1: settings, kept if the player already has
// them; 2: a UPS patch ("pt.ups", "en.ups"), never written to disk.

struct Entry { int kind; wstring path; std::uint64_t size; std::string sha; };

struct Unpacker {
    lzma_stream s = LZMA_STREAM_INIT;
    bool done = false;
    std::size_t total = 0;
    Unpacker() {
        HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PAYLOAD), RT_RCDATA);
        HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
        if (!g || lzma_stream_decoder(&s, 256u << 20, 0) != LZMA_OK) fail(kIncomplete);
        s.next_in = static_cast<const std::uint8_t*>(LockResource(g));
        s.avail_in = total = SizeofResource(nullptr, r);
    }
    ~Unpacker() { lzma_end(&s); }
    void read(void* to, std::size_t n) {
        s.next_out = static_cast<std::uint8_t*>(to);
        s.avail_out = n;
        while (s.avail_out) {
            if (done) fail(kIncomplete);
            const lzma_ret r = lzma_code(&s, s.avail_in ? LZMA_RUN : LZMA_FINISH);
            if (r == LZMA_STREAM_END) done = true;
            else if (r == LZMA_MEM_ERROR || r == LZMA_MEMLIMIT_ERROR) fail(kNoMemory);
            else if (r != LZMA_OK) fail(kDamaged);
        }
    }
    double part() const { return total ? 1.0 - double(s.avail_in) / double(total) : 1.0; }
    std::vector<Entry> index() {
        char magic[4];
        std::uint32_t n = 0;
        read(magic, 4);
        read(&n, 4);
        if (std::memcmp(magic, "M3P1", 4) != 0 || n > 1000) fail(kDamaged);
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

// UPS (byuu): the patch XORs the runs that differ. Applied to the patched ROM
// it gives the original back (the three ROMs have the same size).
Bytes apply_ups(const Bytes& src, const Bytes& ups) {
    std::size_t p = 4;
    const std::size_t end = ups.size() >= 16 ? ups.size() - 12 : 0;
    auto bad = [] { fail(kDamaged); };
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
    wstring path, name;   // name + note: what the field shows under its title
    T note;
    Bytes data;
    bool ok = false, bad = false;
    wstring said() const { return name + tr(note); }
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
        k->note = exists(path) ? T{L"Não foi possível ler esse arquivo.", L"This file could not be read.", L"このファイルを読み込めませんでした。"}
                               : T{L"Esse arquivo não existe.", L"This file does not exist.", L"このファイルは存在しません。"};
        return;
    }
    if (packed_archive(d)) {
        k->note = rom ? T{L"Está compactado. Extraia e escolha o arquivo .gba.", L"Compressed file. Extract it and choose the .gba file.",
                          L"圧縮されています。展開後の .gba を選んでください。"}
                      : T{L"Está compactado. Extraia e escolha o arquivo .bin.", L"Compressed file. Extract it and choose the .bin file.",
                          L"圧縮されています。展開後の .bin を選んでください。"};
        return;
    }
    const std::string h = sha1(d.data(), d.size());
    if (rom) {
        for (const Rom& r : kRoms) k->ok = k->ok || h == r.sha1;
        if (k->ok) {
            k->name = leaf(path);
            if (h == kRoms[kPt].sha1) k->note = T{L" (já está em português)", L" (already in Portuguese)", L"（ポルトガル語版）"};
            if (h == kRoms[kEn].sha1) k->note = T{L" (já está em inglês)", L" (already in English)", L"（英語版）"};
        } else if (d.size() >= 0xB0 && !std::memcmp(d.data() + 0xAC, "A3UJ", 4)) {
            k->note = T{L"ROM modificada ou incompleta. Use a japonesa original.", L"Modified or incomplete ROM. Use the original Japanese one.",
                        L"このROMは改造されているか、不完全です。"};
        } else {
            k->note = T{L"Esse arquivo não é a ROM japonesa do MOTHER 3.", L"This file is not the Japanese MOTHER 3 ROM.",
                        L"このファイルは MOTHER 3 のROMではありません。"};
        }
    } else if (h == kBios) {
        k->ok = true;
        k->name = leaf(path);
    } else {
        k->note = d.size() == kBiosSize ? T{L"Essa não é a BIOS original do Game Boy Advance.", L"This is not the original Game Boy Advance BIOS.",
                                            L"正規のゲームボーイアドバンスBIOSではありません。"}
                                        : T{L"Esse arquivo não é a BIOS do Game Boy Advance.", L"This file is not the Game Boy Advance BIOS.",
                                            L"ゲームボーイアドバンスのBIOSではありません。"};
    }
    if (k->ok) {
        k->bad = false;
        k->data = std::move(d);
    }
}

// ---- installing ----------------------------------------------------------------

constexpr T kPreparing{L"Preparando", L"Preparing", L"準備しています"}, kCopying{L"Copiando o jogo", L"Copying the game", L"ゲームをコピーしています"},
    kPatching{L"Preparando os idiomas", L"Preparing the languages", L"各言語を準備しています"},
    kChecking{L"Conferindo os arquivos", L"Checking the files", L"ファイルを確認しています"}, kFinishing{L"Finalizando", L"Finishing", L"仕上げています"},
    kReady{L"Pronto", L"Done", L"完了"};

struct Job {
    wstring dir, shortcut_dir;   // shortcut_dir empty: the desktop
    wstring exe = kExe;          // (an update keeps the name the player gave the program)
    HANDLE game = nullptr;       // an update: the running game, waited for before anything is replaced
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

// The game's language in its settings (config.ini), as the game writes it.
std::string setting_of(const Bytes& d) {
    std::string s(d.begin(), d.end()), section;
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t e = std::min(s.find('\n', i), s.size());
        std::string line = s.substr(i, e - i);
        line.erase(std::remove_if(line.begin(), line.end(), [](unsigned char c) { return c <= ' '; }), line.end());
        if (!line.empty() && line[0] == '[') section = line;
        if (section == "[Enhancements]" && line.rfind("language=", 0) == 0) return line.substr(9);
        i = e + 1;
    }
    return {};
}

int language_in(const wstring& dir) {   // -1: no installation there; Portuguese was the only one before there was a choice
    Bytes d;
    if (!exists(dir + L"\\" + kRoms[kPt].path) || !read_file(dir + L"\\config.ini", &d, 1u << 20)) return -1;
    const std::string v = setting_of(d);
    for (int i = 0; i < kLanguages; ++i)
        if (v == kRoms[i].key) return i;
    return kPt;
}

void set_language(Job& j, const wstring& tmp) {
    const wstring p = j.dir + L"\\config.ini";
    Bytes d;
    if (!read_file(p, &d, 1u << 20) || setting_of(d) == kRoms[language].key) return;
    std::string s(d.begin(), d.end()), out, section;
    const std::string nl = s.find("\r\n") != std::string::npos ? "\r\n" : "\n", mine = std::string("language = ") + kRoms[language].key + nl;
    bool put = false;
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t e = std::min(s.find('\n', i), s.size() - 1) + 1;
        const std::string line = s.substr(i, e - i);
        const std::size_t at = line.find_first_not_of(" \t");
        i = e;
        if (section == "[Enhancements]" && at != std::string::npos && line.compare(at, 8, "language") == 0 &&
            line.find_first_not_of(" \t", at + 8) == line.find('=')) continue;   // (the old one)
        out += line;
        if (at != std::string::npos && line[at] == '[') {
            section = line.substr(at, line.find(']') + 1 - at);
            if (section == "[Enhancements]" && !put) {
                if (out.back() != '\n') out += nl;
                out += mine;
                put = true;
            }
        }
    }
    if (!put) out += (out.empty() || out.back() == '\n' ? "" : nl) + "[Enhancements]" + nl + mine;
    write_bytes(j, tmp + L"\\language.ini", reinterpret_cast<const std::uint8_t*>(out.data()), out.size());
    MoveFileExW(longp(tmp + L"\\language.ini").c_str(), longp(p).c_str(), MOVEFILE_REPLACE_EXISTING);
}

// Throws Failure or Cancelled. Nothing in j.dir changes before the last step.
void install(Job& j, const Pick& rom, const Pick& bios) {
    const wstring dir = j.dir, tmp = dir + L"\\.instalando";
    const bool had_dir = is_dir(dir);
    if (!make_dirs(dir)) fail(T{L"Não foi possível criar a pasta \"{0}\". Escolha outra.", L"The folder \"{0}\" could not be created. Choose another one.",
                                L"フォルダ「{0}」を作成できませんでした。別のフォルダを選んでください。"}, {dir});
    remove_tree(tmp);
    struct Clean {
        wstring tmp, dir; bool had;
        ~Clean() { remove_tree(tmp); if (!had) RemoveDirectoryW(longp(dir).c_str()); }   // (only when empty)
    } clean{tmp, dir, had_dir};

    j.progress(0.0, tr(kPreparing));
    Unpacker u;
    std::vector<Entry> files = u.index();
    std::uint64_t need = kLanguages * std::uint64_t(kRomSize) + kBiosSize + (8u << 20);
    for (const Entry& e : files) need += e.kind == 2 ? 0 : e.size;
    ULARGE_INTEGER room{};
    if (GetDiskFreeSpaceExW(dir.c_str(), &room, nullptr, nullptr) && room.QuadPart < need)
        fail(updating ? T{L"São precisos {0} MB livres no disco, e só há {1} MB. Libere espaço e tente de novo.",
                          L"{0} MB of free disk space are needed, and there are only {1} MB. Free up some space and try again.",
                          L"ディスクに {0} MB の空き容量が必要ですが、{1} MB しかありません。空き容量を増やして、もう一度お試しください。"}
                      : T{L"São precisos {0} MB livres no disco, e só há {1} MB. Libere espaço ou escolha outra pasta.",
                          L"{0} MB of free disk space are needed, and there are only {1} MB. Free up some space or choose another folder.",
                          L"ディスクに {0} MB の空き容量が必要ですが、{1} MB しかありません。空き容量を増やすか、別のフォルダを選んでください。"},
             {std::to_wstring((need >> 20) + 1), std::to_wstring(room.QuadPart >> 20)});
    if (!make_dirs(tmp)) fail(T{L"O Windows não deixou gravar em \"{0}\". Escolha outra pasta.", L"Windows did not allow writing to \"{0}\". Choose another folder.",
                                L"「{0}」に書き込めませんでした。別のフォルダを選んでください。"}, {dir});
    SetFileAttributesW(longp(tmp).c_str(), FILE_ATTRIBUTE_HIDDEN);

    // 1. the package
    Bytes ups[2];   // kPt, kEn
    for (const Entry& e : files) {
        if (e.path.find(L"..") != wstring::npos || e.path.find(L':') != wstring::npos) fail(kDamaged);
        if (e.kind == 2) {
            Bytes& p = ups[e.path == L"en.ups" ? kEn : kPt];
            p.resize(std::size_t(e.size));
            u.read(p.data(), p.size());
            continue;
        }
        std::uint64_t left = e.size;
        write_file(j, tmp + L"\\" + e.path, [&](std::uint8_t* b, std::size_t* n) {
            *n = std::size_t(std::min<std::uint64_t>(*n, left));
            u.read(b, *n);
            left -= *n;
            j.progress(0.50 * u.part(), tr(kCopying));
            return left > 0;
        });
    }

    // 2. the ROM of each language, the BIOS, and where they are (rom.cfg: the
    // Portuguese one, which the saves are beside in the three)
    j.progress(0.52, tr(kPatching));
    const std::string given = sha1(rom.data.data(), rom.data.size());
    Bytes original;
    for (const int l : {kPt, kEn})
        if (given == kRoms[l].sha1) original = apply_ups(rom.data, ups[l]);   // (an installation from before the three)
    const Bytes& jp = original.empty() ? rom.data : original;
    for (const int l : {kJa, kPt, kEn}) {
        const Bytes made = l == kJa ? Bytes() : apply_ups(jp, ups[l]);
        const Bytes& game = l == kJa ? jp : made;
        if (game.size() != kRomSize || sha1(game.data(), game.size()) != kRoms[l].sha1)
            fail(T{L"A tradução não pôde ser aplicada a essa ROM.", L"The translation could not be applied to this ROM.", L"このROMに翻訳を適用できませんでした。"});
        write_bytes(j, tmp + L"\\" + kRoms[l].path, game.data(), game.size());
        files.push_back({0, kRoms[l].path, kRomSize, kRoms[l].sha1});
        j.progress(l == kJa ? 0.60 : l == kPt ? 0.68 : 0.75, tr(kPatching));
    }
    write_bytes(j, tmp + L"\\" + kBiosPath, bios.data.data(), bios.data.size());
    files.push_back({0, kBiosPath, kBiosSize, kBios});
    for (const auto& c : {std::make_pair(L"rom.cfg", kRoms[kPt].path), std::make_pair(L"bios.cfg", kBiosPath)}) {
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
            fail(T{L"O arquivo \"{0}\" foi gravado com erro. O disco pode estar com problema, ou um antivírus o bloqueou.",
                   L"The file \"{0}\" was not written correctly. The disk may have a problem, or an antivirus blocked it.",
                   L"ファイル「{0}」が正しく書き込まれませんでした。ディスクに問題があるか、ウイルス対策ソフトにブロックされた可能性があります。"}, {leaf(e.path)});
        seen += e.size;
        j.progress(0.75 + 0.22 * double(seen) / double(all), tr(kChecking));
    }

    // 4. into place (a rename each, on the same disk); the game first: when it
    // is running, that is the one that fails, before anything else changed.
    for (int i = 0; j.game && i < 300 && WaitForSingleObject(j.game, 100) == WAIT_TIMEOUT; ++i)
        if (j.cancel) throw Cancelled{};
    if (j.cancel) throw Cancelled{};
    j.progress(0.98, tr(kFinishing));
    std::stable_sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return (a.path == kExe) > (b.path == kExe); });
    for (const Entry& e : files) {
        if (e.kind == 2) continue;
        const wstring to = dir + L"\\" + (e.path == kExe ? j.exe : e.path);
        if (e.kind == 1 && exists(to)) continue;   // the player's own settings stay
        if (!make_dirs(parent(to))) fail_write(parent(to), GetLastError());
        if (!MoveFileExW(longp(tmp + L"\\" + e.path).c_str(), longp(to).c_str(), MOVEFILE_REPLACE_EXISTING)) fail_write(to, GetLastError());
    }
    clean.had = true;
    if (!updating) set_language(j, tmp);
    if (j.shortcut) put_shortcut(j);
    j.progress(1.0, tr(kReady));
}

wstring default_dir() {
    // A short folder at the root of the system disk; the player's own folder
    // when that root is closed to this account.
    wchar_t drive[8] = L"C:";
    GetEnvironmentVariableW(L"SystemDrive", drive, 8);
    const wstring old = wstring(drive) + L"\\Jogos", a = language == kPt || exists(old + L"\\MOTHER 3\\" + kExe) ? old : wstring(drive) + L"\\Games";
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
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p)) && p) r = wstring(p) + L"\\" + leaf(a) + L"\\MOTHER 3";
    CoTaskMemFree(p);
    return r;
}

// ---- the window ------------------------------------------------------------------
// The look of the port's menu (gbarecomp/src/runtime/runtime_menu_bar.cpp): its
// letters, colours, corners and the bar that is also the title bar, over the
// black of the title screen. Sizes are the port's at 100%.

namespace gp = Gdiplus;
constexpr float kBarH = 30.0f, kLineH = 22.0f, kWinButton = 57.0f;
constexpr int kW = 720, kH = 560;
constexpr UINT WM_APP_PROGRESS = WM_APP + 1, WM_APP_DONE = WM_APP + 2;

enum Page { kChoose, kWorking, kDone, kFailed };
enum Id { kNone, kPickRom, kPickBios, kChangeDir, kShortcut, kInstall, kPlay, kOpenDir, kBack, kLanguage, kFirstLanguage, kMinimize = kFirstLanguage + kLanguages, kClose };

struct Rgb { float r, g, b, a; };
constexpr Rgb kInk{1, 1, 1, 1}, kSoft{.62f, .62f, .66f, 1}, kTitle{.5f, .5f, .5f, 1}, kWarn{1, .75f, .3f, 1},
    kBarBg{.07f, .07f, .09f, 1}, kPanel{.09f, .09f, .11f, 1}, kEdge{1, 1, 1, .10f}, kFrame{.18f, .18f, .22f, 1},
    kHot{.28f, .48f, .82f, .80f}, kPress{.30f, .52f, .90f, 1}, kMain{.24f, .40f, .68f, 1}, kMainHot{.28f, .48f, .82f, 1},
    kCheckInk{.45f, .70f, 1, 1}, kCloseHot{.78f, .17f, .17f, 1}, kClosePress{.62f, .12f, .12f, 1};

struct Box {
    float x, y, w, h;
    bool has(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

struct Glyph { std::uint16_t cp; std::int8_t left; std::uint8_t width, height; std::int8_t top; std::uint8_t advance, pad; std::uint16_t rows[16]; };
static_assert(sizeof(Glyph) == 40, "font.py writes this record");

struct Ui {
    HWND wnd = nullptr;
    float k = 1.0f;   // screen pixels per layout pixel
    Page page = kChoose;
    Pick rom, bios;
    wstring dir;
    bool dir_given = false;   // chosen, not the default one
    bool shortcut = true, close_after = false, menu = false;   // menu: "Language" is open
    Id hot = kNone, down = kNone, focus = kNone;
    bool show_focus = false;
    UINT dpi = 0;   // --dpi
    std::unique_ptr<gp::Image> logo;
    const Glyph* font = nullptr;
    std::size_t glyphs = 0;
    Job job;
    std::thread worker;
    std::atomic<int> permille{0};
    std::atomic<const wchar_t*> step{L""};
    wstring error;
} g;

const Glyph* glyph(wchar_t ch) {
    const Glyph* e = g.font + g.glyphs;
    const Glyph* i = std::lower_bound(g.font, e, ch, [](const Glyph& a, wchar_t c) { return a.cp < c; });
    return i != e && i->cp == ch ? i : nullptr;
}

// The picture, drawn here pixel by pixel: the letters are made of whole
// pixels, and every one covers its exact area at any Windows scale.
struct Canvas {
    int w = 0, h = 0;
    float k = 1.0f;
    std::vector<std::uint32_t> px;

    void dot(int x, int y, const Rgb& c, float cover) {
        const float a = c.a * cover;
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0.0f) return;
        std::uint32_t& p = px[std::size_t(y) * std::size_t(w) + std::size_t(x)];
        const auto mix = [&](int at, float v) {
            const float o = float(p >> at & 255u);
            return std::uint32_t(o + (v * 255.0f - o) * a + 0.5f) << at;
        };
        p = mix(16, c.r) | mix(8, c.g) | mix(0, c.b);
    }
    float snap(float v) const { return std::floor(v * k + 0.5f); }

    // dist(x, y): signed distance to the shape's edge in screen pixels.
    template <class F> void shape(float x0, float y0, float x1, float y1, const Rgb& c, F dist) {
        for (int y = int(std::floor(y0)) - 1; y <= int(y1) + 1; ++y)
            for (int x = int(std::floor(x0)) - 1; x <= int(x1) + 1; ++x)
                dot(x, y, c, std::clamp(0.5f - dist(float(x) + 0.5f, float(y) + 0.5f), 0.0f, 1.0f));
    }
    static float round_box(float x, float y, float x0, float y0, float x1, float y1, float r) {
        const float dx = std::fabs(x - (x0 + x1) * 0.5f) - (x1 - x0) * 0.5f + r, dy = std::fabs(y - (y0 + y1) * 0.5f) - (y1 - y0) * 0.5f + r;
        return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - r;
    }
    void fill(const Box& b, const Rgb& c, float radius = 0.0f) {
        const float x0 = snap(b.x), y0 = snap(b.y), x1 = snap(b.x + b.w), y1 = snap(b.y + b.h), r = radius * k;
        shape(x0, y0, x1, y1, c, [=](float x, float y) { return round_box(x, y, x0, y0, x1, y1, r); });
    }
    void frame(const Box& b, const Rgb& c, float radius = 0.0f) {
        const float x0 = snap(b.x), y0 = snap(b.y), x1 = snap(b.x + b.w), y1 = snap(b.y + b.h), r = radius * k, t = std::max(1.0f, std::floor(k));
        shape(x0, y0, x1, y1, c, [=](float x, float y) {
            const float d = round_box(x, y, x0, y0, x1, y1, r);
            return std::max(d, -d - t);
        });
    }
    // A stroke with square ends, both longer by `more`.
    static float stroke(float x, float y, float ax, float ay, float bx, float by, float t, float more) {
        const float len = std::hypot(bx - ax, by - ay), ux = (bx - ax) / len, uy = (by - ay) / len;
        const float along = (x - ax) * ux + (y - ay) * uy, across = (x - ax) * uy - (y - ay) * ux;
        return std::max(std::fabs(across) - t * 0.5f, std::fabs(along - len * 0.5f) - len * 0.5f - more);
    }
    void check(float x, float y, const Rgb& c, float size = 19.0f) {   // (ImGui's own mark)
        const float t = size / 5.0f * k, sz = size * 0.9f * k, third = sz / 3.0f;
        const float bx = x * k + t * 0.25f + third, by = y * k + t * 0.25f + sz - third * 0.5f, j = t * 0.5f * 0.7071f;   // j: the corner, square
        shape(bx - third - t, by - 2 * third - t, bx + 2 * third + t, by + t, c, [=](float u, float v) {
            return std::min(stroke(u, v, bx - third, by - third, bx + j, by + j, t, 0.0f), stroke(u, v, bx - j, by + j, bx + 2 * third, by - 2 * third, t, 0.0f));
        });
    }

    // Letters: 1.5 screen pixels per font pixel, the size of the port's menu.
    // A character the game's letters lack (a folder named in another alphabet)
    // comes from Windows' font. `y`: top of the line (22 pixels at 1.5). Returns
    // the width.
    float text(float x, float y, const wstring& s, const Rgb& c, float size = 1.5f, bool draw = true) {
        const float s1 = size * k, start = std::floor(x * k + 0.5f), base = std::floor((y + 11.0f * size) * k + 0.5f);
        float pen = start;
        for (std::size_t i = 0; i < s.size();) {
            if (const Glyph* q = glyph(s[i])) {
                if (draw) letter(*q, pen + float(q->left) * s1, base - float(q->top) * s1, s1, c);
                pen += float(q->advance) * s1;
                ++i;
                continue;
            }
            std::size_t e = i;
            while (e < s.size() && !glyph(s[e])) ++e;
            pen += foreign(s.substr(i, e - i), pen, base, 10.7f * s1, c, draw);
            i = e;
        }
        return (pen - start) / k;
    }
    float width(const wstring& s, float size = 1.5f) { return text(0, 0, s, kInk, size, false); }
    void centered(const Box& b, float y, const wstring& s, const Rgb& c, float size = 1.5f) { text(b.x + (b.w - width(s, size)) * 0.5f, y, s, c, size); }
    void letter(const Glyph& q, float x0, float y0, float s, const Rgb& c) {
        const auto over = [s](float a0, int i, float o) { return std::max(0.0f, std::min(a0 + 1.0f, o + float(i + 1) * s) - std::max(a0, o + float(i) * s)); };
        for (int y = int(std::floor(y0)); float(y) < y0 + float(q.height) * s; ++y)
            for (int x = int(std::floor(x0)); float(x) < x0 + float(q.width) * s; ++x) {
                float a = 0.0f;
                for (int j = std::max(0, int((float(y) - y0) / s)); j < q.height && y0 + float(j) * s < float(y + 1); ++j)
                    for (int i = std::max(0, int((float(x) - x0) / s)); i < q.width && x0 + float(i) * s < float(x + 1); ++i)
                        if (q.rows[j] & (0x8000u >> i)) a += over(float(y), j, y0) * over(float(x), i, x0);
                dot(x, y, c, std::min(a, 1.0f));
            }
    }
    float foreign(const wstring& s, float x, float base, float size, const Rgb& c, bool draw) {
        std::uint32_t none = 0;
        gp::Bitmap bmp(draw ? w : 1, draw ? h : 1, draw ? w * 4 : 4, PixelFormat32bppRGB, reinterpret_cast<BYTE*>(draw ? px.data() : &none));
        gp::Graphics to(&bmp);
        gp::FontFamily fam(L"Segoe UI");
        const gp::FontFamily* f = fam.IsAvailable() ? &fam : gp::FontFamily::GenericSansSerif();
        gp::Font font(f, size, gp::FontStyleRegular, gp::UnitPixel);
        gp::StringFormat fmt(gp::StringFormat::GenericTypographic());
        fmt.SetFormatFlags(fmt.GetFormatFlags() | gp::StringFormatFlagsMeasureTrailingSpaces | gp::StringFormatFlagsNoWrap);
        gp::RectF r;
        to.MeasureString(s.c_str(), int(s.size()), &font, gp::PointF(0, 0), &fmt, &r);
        if (draw) {
            to.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
            const auto v = [](float q) { return BYTE(q * 255.0f + 0.5f); };
            gp::SolidBrush b(gp::Color(v(c.a), v(c.r), v(c.g), v(c.b)));
            to.DrawString(s.c_str(), int(s.size()), &font, gp::PointF(x, base - size * float(f->GetCellAscent(0)) / float(f->GetEmHeight(0))), &fmt, &b);
            to.Flush(gp::FlushIntentionSync);
        }
        return r.Width + k;
    }

    // "C:\Jogos\...\MOTHER 3": the start and the end, what fits of them.
    wstring shorten(const wstring& s, float room) {
        if (width(s) <= room) return s;
        const std::size_t head = s.size() > 3 && s[1] == L':' ? 3 : 0;
        for (std::size_t n = head + 1; n < s.size(); ++n) {
            const wstring t = s.substr(0, head) + L"..." + s.substr(n);
            if ((!head || s[n] == L'\\') && width(t) <= room) return t;
        }
        for (std::size_t n = head + 1; n < s.size(); ++n)
            if (const wstring t = s.substr(0, head) + L"..." + s.substr(n); width(t) <= room) return t;
        return L"...";
    }
    std::vector<wstring> wrap(const wstring& s, float room) {
        // (Japanese has no spaces: a line ends anywhere but before one of `stay`,
        // and a name in Latin letters stays whole; after a full stop when there is one)
        static const wstring stay = L"。、」）・ーっゃゅょッャュョァィゥェォ";
        const auto wide = [](wchar_t c) { return c >= 0x3000; };
        const bool ja = std::any_of(s.begin(), s.end(), wide);
        std::vector<wstring> out(1);
        const auto next = [&] {
            const std::size_t dot = ja ? out.back().rfind(L'。') : wstring::npos;
            wstring rest = dot == wstring::npos || dot < out.back().size() / 2 ? wstring() : out.back().substr(dot + 1);
            out.back().resize(out.back().size() - rest.size());
            out.push_back(std::move(rest));
        };
        for (std::size_t i = 0; i < s.size();) {
            std::size_t e = ja ? i + 1 : s.find(L' ', i);
            if (ja && !wide(s[i])) while (e < s.size() && !wide(s[e])) ++e;
            if (!ja) e = e == wstring::npos ? s.size() : e + 1;
            const wstring word = s.substr(i, e - i);
            if (!out.back().empty() && width(out.back() + word) > room && stay.find(word[0]) == wstring::npos) next();
            for (const wchar_t ch : word) {   // (a path longer than the line is cut)
                if (width(out.back() + ch) > room && stay.find(ch) == wstring::npos) next();
                out.back() += ch;
            }
            i = e;
        }
        return out;
    }
    void picture(gp::Image* from, float x, float y, float pw) {
        if (!from || !from->GetWidth()) return;
        gp::Bitmap bmp(w, h, w * 4, PixelFormat32bppRGB, reinterpret_cast<BYTE*>(px.data()));
        gp::Graphics to(&bmp);
        to.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
        to.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
        to.DrawImage(from, gp::RectF(x * k, y * k, pw * k, pw * k * float(from->GetHeight()) / float(from->GetWidth())));
        to.Flush(gp::FlushIntentionSync);
    }
} cv;

// ---- the pages -----------------------------------------------------------------------

struct Hit { Id id; Box r; };

constexpr Box kAll{60.0f, 0.0f, 600.0f, float(kH)};   // the column everything is in
Box card(int i) { return {kAll.x, 220.0f + 72.0f * float(i), kAll.w, 64.0f}; }

constexpr T kShortcutText{L"Criar atalho na área de trabalho", L"Create a desktop shortcut", L"デスクトップにショートカットを作成"},
    kInstallTitle{L"Instalar MOTHER 3", L"Install MOTHER 3", L"MOTHER 3 のインストール"}, kUpdateTitle{L"Atualizar MOTHER 3", L"Update MOTHER 3", L"MOTHER 3 の更新"};
const Box kMenu{6.0f, kBarH, 150.0f, 12.0f + 26.0f * float(kLanguages)};
Box menu_line(int i) { return {kMenu.x + 1.0f, kMenu.y + 6.0f + 26.0f * float(i), kMenu.w - 2.0f, 26.0f}; }

std::vector<Hit> hits() {
    std::vector<Hit> v;
    if (g.page == kChoose) v.push_back({kLanguage, {6.0f, 0.0f, cv.width(L"Language") + 16.0f, kBarH}});
    if (g.page == kChoose && g.menu) {   // (the open menu: only its lines answer)
        for (int i = 0; i < kLanguages; ++i) v.push_back({Id(kFirstLanguage + i), menu_line(i)});
    } else if (g.page == kChoose) {
        for (int i = 0; i < 3; ++i) {
            const Box c = card(i);
            v.push_back({i == 0 ? kPickRom : i == 1 ? kPickBios : kChangeDir, {c.x + c.w - 124.0f, c.y + 17.0f, 110.0f, kBarH}});
        }
        v.push_back({kShortcut, {kAll.x, 441.0f, cv.width(tr(kShortcutText)) + 32.0f, kLineH}});
        v.push_back({kInstall, {230.0f, 478.0f, 260.0f, 38.0f}});
    } else if (g.page == kDone) {
        v.push_back({kPlay, {150.0f, 400.0f, 200.0f, 38.0f}});
        v.push_back({kOpenDir, {370.0f, 400.0f, 200.0f, 38.0f}});
    } else if (g.page == kFailed && updating) {
        v.push_back({kInstall, {150.0f, 400.0f, 200.0f, 38.0f}});
        v.push_back({kPlay, {370.0f, 400.0f, 200.0f, 38.0f}});
    } else if (g.page == kFailed) {
        v.push_back({kBack, {260.0f, 400.0f, 200.0f, 38.0f}});
    }
    v.push_back({kMinimize, {float(kW) - 2 * kWinButton, 0, kWinButton, kBarH}});
    v.push_back({kClose, {float(kW) - kWinButton, 0, kWinButton, kBarH}});
    return v;
}

bool enabled(Id id) { return id != kInstall || (g.rom.ok && g.bios.ok); }

void draw() {
    const auto lit = [](Id id) { return enabled(id) && (g.hot == id || (g.show_focus && g.hot == kNone && g.focus == id)); };
    const auto pressed = [](Id id) { return g.down == id && g.hot == id; };
    const bool menu = g.menu && g.page == kChoose;
    g.menu = false;   // (the page under the open menu has all its places)
    std::vector<Hit> v = hits();
    g.menu = menu;
    if (menu)
        for (const Hit& h : hits()) if (h.id >= kFirstLanguage && h.id < kMinimize) v.push_back(h);
    const auto place = [&](Id id) {
        const auto h = std::find_if(v.begin(), v.end(), [id](const Hit& q) { return q.id == id; });
        return h == v.end() ? Box{0, 0, 0, 0} : h->r;
    };
    const auto button = [&](Id id, const wstring& label, bool main) {
        const Box r = place(id);
        const bool on = enabled(id);
        cv.fill(r, !on ? kFrame : pressed(id) ? kPress : lit(id) ? kMainHot : main ? kMain : kFrame, 3.0f);
        cv.centered(r, r.y + (r.h - kLineH) * 0.5f, label, on ? kInk : kTitle);
    };

    // the bar: the game's name and the window's buttons
    cv.fill({0, 0, float(kW), kBarH}, kBarBg);
    cv.centered({0, 0, float(kW), kBarH}, 4.0f, tr(updating ? kUpdateTitle : kInstallTitle), kTitle);
    for (const Id id : {kMinimize, kClose}) {
        const Box b = place(id);
        if (g.hot == id) cv.fill(b, id == kClose ? (pressed(id) ? kClosePress : kCloseHot) : pressed(id) ? kPress : kHot);
        const float cx = cv.snap(b.x + b.w * 0.5f) + 0.5f, cy = cv.snap(b.y + b.h * 0.5f) + 0.5f, q = std::floor(6.0f * cv.k), t = std::max(1.0f, std::floor(cv.k));
        cv.shape(cx - q, cy - q, cx + q, cy + q, kInk, [=](float x, float y) {
            if (id == kMinimize) return Canvas::stroke(x, y, cx - q, cy, cx + q, cy, t, 0.5f);
            return std::min(Canvas::stroke(x, y, cx - q, cy - q, cx + q, cy + q, t, 0.0f), Canvas::stroke(x, y, cx - q, cy + q, cx + q, cy - q, t, 0.0f));
        });
    }
    cv.picture(g.logo.get(), 145.0f, 52.0f, 430.0f);

    if (g.page == kChoose) {
        cv.centered(kAll, 182.0f, tr({L"Escolha os dois arquivos para instalar o jogo.", L"Choose the two files to install the game.",
                                      L"ゲームのインストールに必要な2つのファイルを選んでください。"}), kSoft);
        for (int i = 0; i < 3; ++i) {
            const Box c = card(i);
            const Pick& p = i ? g.bios : g.rom;
            const bool ok = i < 2 && p.ok, bad = i < 2 && p.bad;
            cv.fill(c, kPanel, 4.0f);
            cv.frame(c, kEdge, 4.0f);
            cv.text(c.x + 14.0f, c.y + 9.0f, tr(i == 0 ? T{L"ROM japonesa do MOTHER 3", L"Japanese MOTHER 3 ROM", L"日本版 MOTHER 3 のROM"}
                                                : i == 1 ? T{L"BIOS do Game Boy Advance", L"Game Boy Advance BIOS", L"ゲームボーイアドバンスのBIOS"}
                                                         : T{L"Pasta do jogo", L"Game folder", L"ゲームのフォルダ"}), kInk);
            const wstring note = i == 2 ? g.dir : !p.said().empty() ? p.said()
                                 : tr(i ? T{L"Arquivo gba_bios.bin, de 16 KB", L"The gba_bios.bin file, 16 KB", L"gba_bios.bin ファイル（16 KB）"}
                                        : T{L"Arquivo .gba original, de 32 MB", L"The original .gba file, 32 MB", L"改造していない .gba ファイル（32 MB）"});
            cv.text(c.x + 14.0f, c.y + 33.0f, cv.shorten(note, c.w - 180.0f), bad ? kWarn : kSoft);
            if (ok) cv.check(c.x + c.w - 156.0f, c.y + 23.0f, kInk);
            button(i == 0 ? kPickRom : i == 1 ? kPickBios : kChangeDir, tr(i == 2 ? T{L"Alterar", L"Change", L"変更"} : ok ? T{L"Trocar", L"Change", L"変更"} : T{L"Escolher", L"Choose", L"選択"}), false);
        }
        const Box sc = place(kShortcut), box{sc.x, sc.y, kLineH, kLineH};
        cv.fill(box, pressed(kShortcut) ? kPress : lit(kShortcut) ? kMainHot : kFrame, 3.0f);
        if (g.shortcut) cv.check(box.x + 3.5f, box.y + 3.5f, lit(kShortcut) ? kInk : kCheckInk, 15.0f);
        cv.text(sc.x + 32.0f, sc.y, tr(kShortcutText), kInk);
        button(kInstall, tr({L"Instalar", L"Install", L"インストール"}), true);
        cv.centered(kAll, 528.0f, tr({L"Tradução para o português: equipe EarthBound Brasil", L"English translation: The MOTHER 3 Fan Translation Team", L""}), kTitle);
    } else if (g.page == kWorking) {
        const float f = float(g.permille) / 1000.0f;
        cv.centered(kAll, 250.0f, tr(updating ? T{L"Atualizando o MOTHER 3", L"Updating MOTHER 3", L"MOTHER 3 を更新しています"}
                                          : T{L"Instalando o MOTHER 3", L"Installing MOTHER 3", L"MOTHER 3 をインストールしています"}), kInk, 2.0f);
        const Box bar{110.0f, 306.0f, 500.0f, 22.0f};
        cv.fill(bar, kFrame, 3.0f);
        if (f > 0.0f) cv.fill({bar.x, bar.y, std::max(6.0f, bar.w * f), bar.h}, kMainHot, 3.0f);
        cv.text(bar.x, 336.0f, g.step.load(), kSoft);
        const wstring pc = std::to_wstring(int(f * 100.0f)) + L"%";
        cv.text(bar.x + bar.w - cv.width(pc), 336.0f, pc, kInk);
    } else if (g.page == kDone) {
        cv.check(335.0f, 206.0f, kInk, 50.0f);
        cv.centered(kAll, 276.0f, tr({L"MOTHER 3 instalado", L"MOTHER 3 installed", L"インストールが完了しました"}), kInk, 2.0f);
        cv.centered(kAll, 318.0f, cv.shorten(g.dir, 560.0f), kSoft);
        cv.centered(kAll, 344.0f, tr({L"Seus jogos salvos ficam nessa mesma pasta.", L"Your saved games are kept in this same folder.",
                                      L"セーブデータも同じフォルダに保存されます。"}), kSoft);
        button(kPlay, tr({L"Jogar", L"Play", L"ゲームをはじめる"}), true);
        button(kOpenDir, tr({L"Abrir a pasta", L"Open the folder", L"フォルダを開く"}), false);
    } else {
        cv.centered(kAll, 236.0f, tr(updating ? T{L"Não foi possível atualizar", L"Could not update", L"更新できませんでした"}
                                          : T{L"Não foi possível instalar", L"Could not install", L"インストールできませんでした"}), kInk, 2.0f);
        float y = 284.0f;
        for (const wstring& l : cv.wrap(g.error, 520.0f)) {
            cv.centered(kAll, y, l, kWarn);
            y += kLineH + 4.0f;
        }
        if (updating) {
            button(kInstall, tr({L"Tentar de novo", L"Try again", L"もう一度試す"}), true);
            button(kPlay, tr({L"Abrir o jogo", L"Open the game", L"ゲームを開く"}), false);
        } else {
            button(kBack, tr({L"Voltar", L"Back", L"戻る"}), true);
        }
    }
    if (g.page == kChoose) {   // "Language" in the three, as in the game's own menu
        const Box b = place(kLanguage);
        if (menu || lit(kLanguage)) cv.fill({b.x, 2.0f, b.w, kBarH - 4.0f}, pressed(kLanguage) ? kPress : kHot, 3.0f);
        cv.text(b.x + 8.0f, 4.0f, L"Language", kInk);
    }
    if (menu) {
        cv.fill(kMenu, kPanel, 4.0f);
        cv.frame(kMenu, Rgb{.24f, .24f, .28f, 1}, 4.0f);
        for (int i = 0; i < kLanguages; ++i) {
            const Id id = Id(kFirstLanguage + i);
            const Box b = place(id);
            if (lit(id)) cv.fill({b.x + 5.0f, b.y, b.w - 10.0f, b.h}, pressed(id) ? kPress : kHot, 3.0f);
            cv.text(b.x + 12.0f, b.y + 2.0f, kRoms[i].name, kInk);
            if (i == language) cv.check(b.x + b.w - 28.0f, b.y + 5.0f, kCheckInk, 15.0f);
        }
    }
    cv.frame({0, 0, float(kW), float(kH)}, Rgb{.24f, .24f, .28f, 1});
}

void repaint() { InvalidateRect(g.wnd, nullptr, FALSE); }

wstring pick_file(bool rom) {
    IFileOpenDialog* d = nullptr;
    wstring out;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, reinterpret_cast<void**>(&d)))) return out;
    const wchar_t* all = tr({L"Todos os arquivos", L"All files", L"すべてのファイル"});
    const COMDLG_FILTERSPEC r[] = {{tr({L"ROM de Game Boy Advance (*.gba)", L"Game Boy Advance ROM (*.gba)", L"ゲームボーイアドバンスのROM (*.gba)"}), L"*.gba"}, {all, L"*.*"}};
    const COMDLG_FILTERSPEC b[] = {{tr({L"BIOS do Game Boy Advance (*.bin)", L"Game Boy Advance BIOS (*.bin)", L"ゲームボーイアドバンスのBIOS (*.bin)"}), L"*.bin"}, {all, L"*.*"}};
    d->SetFileTypes(2, rom ? r : b);
    d->SetTitle(tr(rom ? T{L"Escolha a ROM japonesa do MOTHER 3", L"Choose the Japanese MOTHER 3 ROM", L"日本版 MOTHER 3 のROMを選んでください"}
                       : T{L"Escolha a BIOS do Game Boy Advance", L"Choose the Game Boy Advance BIOS", L"ゲームボーイアドバンスのBIOSを選んでください"}));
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
    d->SetTitle(tr({L"Escolha onde a pasta do jogo vai ficar", L"Choose where the game's folder will go", L"ゲームのフォルダを置く場所を選んでください"}));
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
    g.step = tr(kPreparing);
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
            g.error = tr(kNoMemory);
            r = 1;
        }
        CoUninitialize();
        PostMessageW(g.wnd, WM_APP_DONE, r, 0);
    });
    repaint();
}

wstring full_path(const wstring& p) {
    wchar_t full[4096];
    return GetFullPathNameW(p.c_str(), 4096, full, nullptr) ? trim_slash(full) : p;
}

void choose_language(int l) {
    language = l;
    if (!g.dir_given) g.dir = full_path(default_dir());
    if (g.wnd) SetWindowTextW(g.wnd, tr(updating ? kUpdateTitle : kInstallTitle));
}

void act(Id id) {
    if (!enabled(id)) return;
    if (id >= kFirstLanguage && id < kMinimize) choose_language(id - kFirstLanguage);
    g.menu = id == kLanguage && !g.menu;
    switch (id) {
        case kPickRom:
        case kPickBios: {
            const wstring p = pick_file(id == kPickRom);
            if (!p.empty()) take(id == kPickRom, p);
            break;
        }
        case kChangeDir: {
            const wstring p = pick_dir();
            if (!p.empty()) { g.dir = game_dir_in(p); g.dir_given = true; }
            break;
        }
        case kShortcut: g.shortcut = !g.shortcut; break;
        case kInstall: start_install(); break;
        case kPlay: {
            const wstring exe = g.dir + L"\\" + g.job.exe;
            ShellExecuteW(g.wnd, L"open", exe.c_str(), nullptr, g.dir.c_str(), SW_SHOWNORMAL);
            DestroyWindow(g.wnd);
            return;
        }
        case kOpenDir: ShellExecuteW(g.wnd, L"open", g.dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case kBack: g.page = kChoose; break;
        case kMinimize: ShowWindow(g.wnd, SW_MINIMIZE); break;
        case kClose: PostMessageW(g.wnd, WM_CLOSE, 0, 0); return;
        default: break;
    }
    repaint();
}

Id at(LPARAM lp) {
    const float x = float(GET_X_LPARAM(lp)) / g.k, y = float(GET_Y_LPARAM(lp)) / g.k;
    for (const Hit& h : hits())
        if (h.r.has(x, y)) return h.id;
    return kNone;
}

bool shown(Id id) {
    const std::vector<Hit> v = hits();
    return std::any_of(v.begin(), v.end(), [id](const Hit& h) { return h.id == id; });
}

void move_focus(int step) {
    std::vector<Id> v;
    for (const Hit& h : hits())
        if (enabled(h.id) && h.id < kMinimize) v.push_back(h.id);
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
    cv.w = r.right;
    cv.h = r.bottom;
    cv.k = g.k;
    cv.px.assign(std::size_t(r.right) * std::size_t(r.bottom), 0);
    draw();
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = r.right;
    bi.bmiHeader.biHeight = -r.bottom;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    SetDIBitsToDevice(to, 0, 0, DWORD(r.right), DWORD(r.bottom), 0, 0, 0, UINT(r.bottom), cv.px.data(), &bi, DIB_RGB_COLORS);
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
        case WM_NCHITTEST: {   // the bar moves the window
            POINT q{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(w, &q);
            return float(q.y) < kBarH * g.k && at(MAKELPARAM(q.x, q.y)) == kNone ? HTCAPTION : HTCLIENT;
        }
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
            else if (g.menu && id == kNone) { g.menu = false; repaint(); }
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_TAB) move_focus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
            else if (wp == VK_DOWN || wp == VK_RIGHT) move_focus(1);
            else if (wp == VK_UP || wp == VK_LEFT) move_focus(-1);
            else if ((wp == VK_RETURN || wp == VK_SPACE) && !(lp & (1 << 30))) {
                if (g.focus != kNone && shown(g.focus)) act(g.focus);
                else if (wp == VK_RETURN) act(g.page == kChoose || (g.page == kFailed && updating) ? kInstall : g.page == kDone ? kPlay : g.page == kFailed ? kBack : kNone);
            } else if (wp == VK_ESCAPE && g.menu) { g.menu = false; repaint(); }
            else if (wp == VK_ESCAPE) SendMessageW(w, WM_CLOSE, 0, 0);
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
            else if (updating && g.page == kDone) act(kPlay);   // the game comes back by itself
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

// The ROM or the BIOS of the installation in g.dir: where the installer puts
// it, or where the file the game reads its place from says.
wstring installed(const wchar_t* cfg, const wchar_t* path) {
    const wstring p = g.dir + L"\\" + path;
    if (exists(p)) return p;
    Bytes d;
    if (!read_file(g.dir + L"\\" + cfg, &d, 1u << 16)) return p;
    std::string s(d.begin(), d.end());
    s = s.substr(0, s.find_first_of("\r\n"));
    wstring w(s.size() + 1, L'\0');
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), &w[0], int(w.size()));
    if (!n) n = MultiByteToWideChar(CP_ACP, 0, s.data(), int(s.size()), &w[0], int(w.size()));
    w.resize(std::size_t(std::max(0, n)));
    return exists(w) ? w : p;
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
    const Blob l = resource(IDR_LOGO), f = resource(IDR_FONT);
    g.font = static_cast<const Glyph*>(f.p);
    g.glyphs = f.n / sizeof(Glyph);
    if (IStream* st = l.p ? SHCreateMemStream(static_cast<const BYTE*>(l.p), l.n) : nullptr) {
        g.logo.reset(gp::Image::FromStream(st));
        st->Release();
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wc.lpszClassName = L"Mother3Instalador";
    RegisterClassExW(&wc);
    HWND w = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, tr(updating ? kUpdateTitle : kInstallTitle), WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX,
                             0, 0, kW, kH, nullptr, nullptr, inst, nullptr);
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
    if (updating) start_install();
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
    int lang = -1;
    wstring rom, bios;
    for (int i = 1; a && i < n; ++i) {
        const wstring s = a[i];
        const auto value = [&]() -> wstring { return i + 1 < n ? a[++i] : L""; };
        if (s == L"--rom") rom = value();
        else if (s == L"--bios") bios = value();
        else if (s == L"--dir") g.dir = trim_slash(value());
        else if (s == L"--lang") {
            const std::string v = utf8(value());
            for (int l = 0; l < kLanguages; ++l)
                if (v == kRoms[l].key) lang = l;
        }
        else if (s == L"--no-shortcut") g.shortcut = false;
        else if (s == L"--shortcut-dir") g.job.shortcut_dir = trim_slash(value());
        else if (s == L"--dpi") g.dpi = UINT(std::max(0, _wtoi(value().c_str())));
        else if (s == L"--quiet") quiet = true;
        else if (s == L"--update") updating = true;
        else if (s == L"--wait") g.job.game = OpenProcess(SYNCHRONIZE, FALSE, DWORD(_wtoi(value().c_str())));   // (null: already closed)
        else if (s == L"--exe") {
            const wstring exe = value();
            g.job.exe = leaf(exe);
            g.dir = trim_slash(parent(exe));
        }
    }
    LocalFree(a);
    // The language: asked for, an installation's own, Windows'.
    g.dir_given = !g.dir.empty();
    const LANGID win = PRIMARYLANGID(GetUserDefaultUILanguage());
    const int windows = win == LANG_PORTUGUESE ? kPt : win == LANG_JAPANESE ? kJa : kEn;
    language = lang >= 0 ? lang : windows;
    if (!g.dir_given) g.dir = default_dir();
    g.dir = full_path(g.dir);
    if (lang < 0) lang = language_in(g.dir);
    if (lang >= 0) language = lang;
    if (updating) {
        g.shortcut = false;
        if (rom.empty()) rom = installed(L"rom.cfg", kRoms[kPt].path);
        if (bios.empty()) bios = installed(L"bios.cfg", kBiosPath);
    }
    if (!rom.empty()) check(&g.rom, true, rom);
    if (!bios.empty()) check(&g.bios, false, bios);
    if (updating && !(g.rom.ok && g.bios.ok)) updating = false;   // asks for them
    if (!quiet) return run_window(inst);
    wstring msg;
    constexpr T kNotGiven{L"não informada", L"not given", L"指定されていません"};
    if (!g.rom.ok) msg = L"ROM: " + (g.rom.said().empty() ? tr(kNotGiven) : g.rom.said());
    else if (!g.bios.ok) msg = L"BIOS: " + (g.bios.said().empty() ? tr(kNotGiven) : g.bios.said());
    else {
        g.job.dir = g.dir;
        g.job.shortcut = g.shortcut;
        try {
            install(g.job, g.rom, g.bios);
        } catch (const Failure& f) {
            msg = f.text;
        } catch (const std::bad_alloc&) {
            msg = tr(kNoMemory);
        }
    }
    if (!msg.empty()) std::fprintf(stderr, "%s\n", utf8(msg).c_str());
    return msg.empty() ? 0 : 1;
}
