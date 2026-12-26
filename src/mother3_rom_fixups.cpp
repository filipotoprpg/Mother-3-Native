// MOTHER 3 PT-BR: data fix-ups of the verified cartridge image
// (RunOptions::rom_fixups). Each fix checks the exact bytes it replaces, so
// any other ROM (the JP one, another patch) is left as it is.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mother3_challenges.h"
#include "mother3_secret_room.h"

namespace mother3 {
namespace {

// The translation's 16-bit strings: character - 32 per u16 (little-endian),
// accents as their own codes (0x93 'ó', 0x94 'ô'), entries padded with 0xFFFF.
struct Fix {
    std::uint32_t addr;          // GBA address of the first u16 replaced
    std::uint16_t before[8];     // its exact contents
    std::uint16_t after[8];      // the fixed contents
    int n;                       // u16 count
    const char* what;
};

// (round 31, the user's slot 2) The speaker names' table (16-bit, 20-character
// entries) at 0x08D25D38 says "Jônia" in the entry after "Fumaça", the name
// the talk window shows for Aeolia (speaker 5 in room 253: "Ai, nossa! Ai,
// ai, minha nossa!", "O Dragão Negro selado pelas sete Agulhas...",
// "Adeuzinhooo!"). The other copy of the same table (25-character entries,
// 0x09D0306C) has "Eólia" there; Ionia's own entry (after "Caribu") is
// "Jônia" in both.
constexpr Fix kFixes[] = {
    {0x08D25D38, {0x2A, 0x94, 0x4E, 0x49, 0x41}, {0x25, 0x93, 0x4C, 0x49, 0x41}, 5,
     "speaker name after 'Fumaca': Jonia -> Eolia"},
};

// (round 44) Typing mistakes of the translation in the 8-bit texts (character
// - 32 per byte, 0x40 space, 0xFF end; F0/F1 .. FF control codes). A fix
// replaces `at` .. `at + before` by bytes of the same total length, so no
// table of offsets in the block changes unless `table` says so.
//
//   "todas essas cosias"        -> "coisas"
//   "Castelo Ososhe"            -> "Osohe": one letter less, the entry's own
//                                  end byte is doubled in its place
//   "a Quimera Surema"          -> "Suprema": one letter more, and one dot
//                                  less in the row of 12 dots after it
//   "Quer saber porque?"        -> "por que?": one byte more; the block has one
//                                  byte of padding at its end, the entries
//                                  after it move by one and so do their offsets
bool same(const std::uint8_t* rom, std::uint32_t off, const char* text, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i)
        if (rom[off + i] != static_cast<std::uint8_t>(text[i])) return false;
    return true;
}

void fixed(const char* what, std::uint32_t off) {
    std::fprintf(stderr, "[mother3:rom] fixed %s at %08X\n", what, 0x08000000u + off);
}

void text_fixups(std::uint8_t* rom, std::size_t size) {
    if (size < 0x1415640u) return;
    if (same(rom, 0x13BA9D9, "\x43\x4F\x53\x49\x41\x53", 6)) {   // cosias
        rom[0x13BA9D9 + 2] = 0x49;
        rom[0x13BA9D9 + 3] = 0x53;
        fixed("text 'cosias' -> 'coisas'", 0x13BA9D9);
    }
    // Ososhe .. the end of the entry, 0x140D4B4 + 0x28C (exclusive)
    constexpr std::uint32_t kOsohe = 0x140D6F6, kOsoheEnd = 0x140D4B4 + 0x28C;
    if (same(rom, kOsohe, "\x2F\x53\x4F\x53\x48\x45", 6) && rom[kOsoheEnd - 1] == 0xFF && rom[kOsoheEnd - 2] != 0xFF) {
        std::memmove(rom + kOsohe + 3, rom + kOsohe + 4, kOsoheEnd - (kOsohe + 4));
        fixed("text 'Ososhe' -> 'Osohe'", kOsohe);
    }
    constexpr std::uint32_t kSuprema = 0x13DFE16;
    if (same(rom, kSuprema, "\x33\x55\x52\x45\x4D\x41", 6)) {
        // The row of dots that gives its last one.
        std::uint32_t dot = 0;
        for (std::uint32_t i = kSuprema + 6; i < 0x13DFEB2 && !dot; ++i)
            if (same(rom, i, "\x0E\x0E\x0E\x0E\x0E\x0E\x0E\x0E\x0E\x0E\x0E\x0E", 12)) dot = i + 11;
        if (dot) {
            std::memmove(rom + kSuprema + 3, rom + kSuprema + 2, dot - (kSuprema + 2));
            rom[kSuprema + 2] = 0x50;   // p
            fixed("text 'Surema' -> 'Suprema'", kSuprema);
        }
    }
    constexpr std::uint32_t kPorque = 0x14148D8, kBase = 0x14145F0, kEntries = 42, kPad = 0x1415639;
    if (same(rom, kPorque, "\x50\x4F\x52\x51\x55\x8A", 6) && rom[kPad] == 0 && rom[kPad - 1] == 0xFF) {
        const std::uint32_t table = kBase - 2 * kEntries;
        std::memmove(rom + kPorque + 4, rom + kPorque + 3, kPad - (kPorque + 3));
        rom[kPorque + 3] = 0x40;   // space
        for (std::uint32_t i = 0; i < kEntries; ++i) {
            const std::uint32_t at = table + 2 * i, v = rom[at] | (rom[at + 1] << 8);
            if (kBase + v <= kPorque) continue;
            rom[at] = static_cast<std::uint8_t>(v + 1);
            rom[at + 1] = static_cast<std::uint8_t>((v + 1) >> 8);
        }
        fixed("text 'porque' -> 'por que'", kPorque);
    }
}

}  // namespace

void rom_fixups(std::uint8_t* rom, std::size_t size) {
    challenges::set_rom(rom, size);
    static const bool on = [] { const char* e = std::getenv("MOTHER3_ROM_FIXUPS"); return !(e && *e == '0'); }();
    if (!on || !rom) return;
    for (const auto& f : kFixes) {
        const std::size_t off = f.addr - 0x08000000u;
        if (off + std::size_t(f.n) * 2 > size) continue;
        bool match = true;
        for (int i = 0; i < f.n && match; ++i)
            match = (rom[off + 2 * i] | (rom[off + 2 * i + 1] << 8)) == f.before[i];
        if (!match) continue;
        for (int i = 0; i < f.n; ++i) {
            rom[off + 2 * i] = static_cast<std::uint8_t>(f.after[i] & 0xFF);
            rom[off + 2 * i + 1] = static_cast<std::uint8_t>(f.after[i] >> 8);
        }
        std::fprintf(stderr, "[mother3:rom] fixed %s at %08X\n", f.what, f.addr);
    }
    text_fixups(rom, size);
    // (round 35) the extra room's maps and item
    secretroom::apply_rom(rom, size);
}

}  // namespace mother3
