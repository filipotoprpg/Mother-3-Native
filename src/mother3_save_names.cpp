// mother3_save_names.cpp -- see mother3_save_names.h.
//
// Where the names are (round 50: (dev notes); u16 letters, 0xFFFF
// ends and fills them):
// - header sector: entry k at +8 + 0x64k, the leader's name at +0x36, 8 letters;
// - block 0 of a save (gSave at +8, gCharStats at +0x834): Hinawa +0x68A and
//   Claus +0x69A (8 each), the favourite food +0x6AA and thing +0x6BC (9 each),
//   the player +0x6CE (16), character c +0x836 + 0x6C*c (8 each).
// Letters: Portuguese and English ASCII - 0x20 (accents 0x62..0x9B, 0x40 a
// space), Japanese the number of the character in its font.
//
// A name the game itself offers becomes the one the other version offers in the
// same place: the characters' table (0x08D28F30, 16 of 9 letters) and the naming
// screen's list (0x08D2C83A, 53 of 9 letters), which match one to one. Any other
// name keeps its letters: Latin ones become the wide ones of the Japanese font
// and back, kana are written in Latin letters.
#include "mother3_save_names.h"

#include "mother3_language.h"
#include "mother3_save_format.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <vector>

namespace mother3::savenames {
namespace {

using Name = std::vector<std::uint16_t>;

constexpr int kCharacters = 16, kOffered = 53, kEntry = 9;
constexpr std::streamoff kCharacterNames = 0xD28F30, kOfferedNames = 0xD2C83A;
constexpr int kClaus = 13, kHinawa = kCharacters + 4, kFood = kCharacters + 39, kThing = kCharacters + 46;

struct Table { bool ok = false; std::array<Name, kCharacters + kOffered> name; };

const Table& table(int language) {
    static std::array<Table, lang::kLanguages> all;
    static std::array<bool, lang::kLanguages> read{};
    Table& t = all[std::size_t(language)];
    if (read[std::size_t(language)]) return t;
    read[std::size_t(language)] = true;
    std::ifstream f(lang::rom_path(language), std::ios::binary);
    std::vector<std::uint8_t> b(std::size_t(kEntry * 2 * (kCharacters + kOffered)));
    f.seekg(kCharacterNames);
    f.read(reinterpret_cast<char*>(b.data()), kEntry * 2 * kCharacters);
    f.seekg(kOfferedNames);
    f.read(reinterpret_cast<char*>(b.data()) + kEntry * 2 * kCharacters, kEntry * 2 * kOffered);
    if (!f) return t;
    for (std::size_t i = 0; i < t.name.size(); ++i)
        for (int k = 0; k < kEntry; ++k) {
            const std::uint8_t* p = b.data() + std::size_t(2 * kEntry) * i + std::size_t(2 * k);
            const unsigned c = unsigned(p[0] | (p[1] << 8));
            if (c == 0xFFFF) break;
            t.name[i].push_back(std::uint16_t(c));
        }
    t.ok = true;
    return t;
}

constexpr unsigned kWideDigit = 0xCB, kWideUpper = 0xDC, kWideLower = 0xFC;
constexpr unsigned kHiragana = 0x11A, kKatakana = 0x178;
constexpr unsigned kLatinEnd = 0xA0;   // (Japanese names are kana, wide letters or kanji: above it)

struct Sign { char latin; std::uint8_t japanese; };
constexpr Sign kSigns[] = {{' ', 0x00}, {',', 0x03}, {'.', 0x04}, {':', 0x06}, {';', 0x07}, {'?', 0x08}, {'!', 0x09},
                           {'/', 0x1E}, {'~', 0x20}, {'\'', 0x26}, {'"', 0x28}, {'(', 0x29}, {')', 0x2A},
                           {'+', 0x3B}, {'-', 0x3C}, {'=', 0x40}, {'$', 0x4F}, {'%', 0x52}, {'#', 0x53},
                           {'&', 0x54}, {'*', 0x55}, {'@', 0x56}};

bool japanese(const Name& n) {
    return std::any_of(n.begin(), n.end(), [](unsigned c) { return c >= kLatinEnd; });
}

Name to_japanese(const Name& n) {
    // The letters under the accents, codes 0x62..0x9B.
    static constexpr char kPlain[] = "AAAAA??CEEEEIIIIN?OOOOO?UUUU??aaaaa??ceeeeiiiin?ooooo?uuuu";
    Name out;
    for (const unsigned c : n) {
        char a = c == 0x40 ? ' ' : c < 0x5F ? char(c + 0x20) : c >= 0x62 && c < 0x62 + sizeof kPlain - 1 ? kPlain[c - 0x62] : '?';
        unsigned to = 0x08;
        if (a >= '0' && a <= '9') to = kWideDigit + unsigned(a - '0');
        else if (a >= 'A' && a <= 'Z') to = kWideUpper + unsigned(a - 'A');
        else if (a >= 'a' && a <= 'z') to = kWideLower + unsigned(a - 'a');
        else for (const Sign& s : kSigns) if (s.latin == a) to = s.japanese;
        out.push_back(std::uint16_t(to));
    }
    return out;
}

Name to_latin(const Name& n) {
    // From the small "a": the order of both kana in the font.
    static const char* const kSound[] = {
        "-a", "a", "-i", "i", "-u", "u", "-e", "e", "-o", "o", "ka", "ga", "ki", "gi", "ku", "gu", "ke", "ge", "ko", "go",
        "sa", "za", "shi", "ji", "su", "zu", "se", "ze", "so", "zo", "ta", "da", "chi", "ji", "+", "tsu", "zu", "te", "de",
        "to", "do", "na", "ni", "nu", "ne", "no", "ha", "ba", "pa", "hi", "bi", "pi", "fu", "bu", "pu", "he", "be", "pe",
        "ho", "bo", "po", "ma", "mi", "mu", "me", "mo", "*a", "ya", "*u", "yu", "*o", "yo", "ra", "ri", "ru", "re", "ro",
        "wa", "wa", "i", "e", "o", "n", "vu", "ka", "ke"};
    constexpr unsigned kSounds = sizeof kSound / sizeof kSound[0];
    std::string s;
    bool twice = false;
    for (const unsigned c : n) {
        std::string x;
        if (c >= kWideDigit && c < kWideDigit + 10) x = char('0' + c - kWideDigit);
        else if (c >= kWideUpper && c < kWideUpper + 26) x = char('A' + c - kWideUpper);
        else if (c >= kWideLower && c < kWideLower + 26) x = char('a' + c - kWideLower);
        else if ((c >= kHiragana && c < kHiragana + 83) || (c >= kKatakana && c < kKatakana + kSounds)) {
            x = kSound[c >= kKatakana ? c - kKatakana : c - kHiragana];
            if (x == "+") { twice = true; continue; }
            if (x[0] == '-') {   // a small vowel takes the place of the one before it (fu + i = fi)
                if (!s.empty() && std::string("aiueo").find(s.back()) != std::string::npos) s.pop_back();
                x.erase(0, 1);
            } else if (x[0] == '*') {   // ki + small ya = kya, shi + small ya = sha
                x.erase(0, 1);
                if (s.size() > 1 && s.back() == 'i') {
                    s.pop_back();
                    if (s.back() != 'h' && s.back() != 'j') x.insert(0, 1, 'y');
                } else {
                    x.insert(0, 1, 'y');
                }
            }
            if (twice && std::string("aiueo").find(x[0]) == std::string::npos) x.insert(0, 1, x[0] == 'c' ? 't' : x[0]);
            twice = false;
        } else {
            for (const Sign& g : kSigns) if (g.japanese == c) x = g.latin;   // (the long mark and kanji: nothing)
        }
        s += x;
    }
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z' && n[0] >= kHiragana) s[0] = char(s[0] - 32);
    Name out;
    for (const char a : s) out.push_back(std::uint16_t(a == ' ' ? 0x40 : a - 0x20));
    return out;
}

// The name in the current language; `own` = its place in the tables (-1 none).
Name translate(const Name& n, int own) {
    const int to = lang::current();
    const Table& mine = table(to);
    const auto offered = [&](const Table& t, std::size_t i) { return !t.name[i].empty() && t.name[i] == n && !mine.name[i].empty(); };
    if (mine.ok) {
        if (std::find(mine.name.begin(), mine.name.end(), n) != mine.name.end()) return n;
        for (int l = 0; l < lang::kLanguages; ++l) {
            if (l == to || !table(l).ok) continue;
            const Table& t = table(l);
            if (own >= 0 && offered(t, std::size_t(own))) return mine.name[std::size_t(own)];
            for (std::size_t i = 0; i < t.name.size(); ++i)
                if (offered(t, i)) return mine.name[i];
        }
    }
    if (japanese(n) == (to == lang::kJapanese)) return n;
    Name out = to == lang::kJapanese ? to_japanese(n) : to_latin(n);
    if (out.empty()) out = own >= 0 && mine.ok ? mine.name[std::size_t(own)] : Name{std::uint16_t(to == lang::kJapanese ? 0x08 : 0x1F)};
    return out;
}

bool field(std::uint8_t* p, int letters, int own) {
    Name n;
    for (int k = 0; k < letters; ++k) {
        const unsigned c = unsigned(p[2 * k] | (p[2 * k + 1] << 8));
        if (c == 0xFFFF) break;
        n.push_back(std::uint16_t(c));
    }
    if (n.empty() || std::all_of(n.begin(), n.end(), [](unsigned c) { return c == 0; })) return false;   // no name yet
    Name to = translate(n, own);
    if (to == n) return false;
    to.resize(std::size_t(letters), 0xFFFF);
    for (int k = 0; k < letters; ++k) {
        p[2 * k] = std::uint8_t(to[std::size_t(k)]);
        p[2 * k + 1] = std::uint8_t(to[std::size_t(k)] >> 8);
    }
    return true;
}

bool entry(std::uint8_t* e) { return save::entry_valid(e) && field(e + 0x36, 8, -1); }

// Block 0 of a save. Its checksum is the u16 at +4 (the sector's sum = 0xFFFF).
bool block0(std::uint8_t* s) {
    if (!save::sector_valid(s)) return false;
    bool changed = field(s + 0x68A, 8, kHinawa);
    changed |= field(s + 0x69A, 8, kClaus);
    changed |= field(s + 0x6AA, 9, kFood);
    changed |= field(s + 0x6BC, 9, kThing);
    changed |= field(s + 0x6CE, 16, -1);
    for (int c = 1; c < kCharacters; ++c) changed |= field(s + 0x836 + 0x6C * c, 8, c);
    if (!changed) return false;
    s[4] = s[5] = 0;
    const unsigned sum = 0xFFFFu & ~unsigned(save::sum16(s, save::kSector));
    s[4] = std::uint8_t(sum);
    s[5] = std::uint8_t(sum >> 8);
    return true;
}

}  // namespace

void battery(std::uint8_t* data, std::size_t size) {
    int n = 0;
    for (std::size_t h = 0; h < 2 && (h + 1) * save::kSector <= size; ++h) {
        std::uint8_t* s = data + h * save::kSector;
        if (!save::header_valid(s)) continue;
        bool changed = false;
        for (int k = 0; k < 2; ++k) changed |= entry(s + save::kEntryOffset + save::kEntryBytes * std::size_t(k));
        if (changed) { save::fix_header_checksum(s); ++n; }
    }
    for (int k = 0; k < 2; ++k)
        for (int copy = 0; copy < 2; ++copy) {
            const std::size_t at = std::size_t(save::native_sector(k, copy, 0)) * save::kSector;
            if (at + save::kSector <= size && block0(data + at)) ++n;
        }
    if (n) std::fprintf(stderr, "[mother3:names] battery save: names of %d sector(s) in this language\n", n);
}

void record(save::SlotRecord& r) {
    bool changed = entry(r.entry.data());
    changed |= block0(r.sectors[0].data());
    changed |= block0(r.sectors[3].data());
    if (changed) std::fprintf(stderr, "[mother3:names] slot %02d: names in this language\n", r.slot);
}

}  // namespace mother3::savenames