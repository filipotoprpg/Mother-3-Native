// mother3_save_format.h -- MOTHER 3 flash save format helpers (pure, no guest
// access, no files): sector checksums, the system-block header, the slot file
// payload of the 99-slot store, and the binding rule that maps the game's two
// native save indices onto virtual slots. docs/SAVE_SLOTS.md,
// (dev notes) sections 1.2-1.5.
//
// Flash map (flash512, 16 sectors of 0x1000): sectors 0/1 = header copies,
// 2/3 unused, native index k copy c block b = sector 4 + 6k + 3c + b.
// Every sector the game writes starts with u16 2, 'M', '3' and is valid when
// the sum of its 2048 little-endian u16 words is 0xFFFF.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mother3::save {

constexpr std::size_t kSector = 0x1000;
constexpr std::size_t kEntryBytes = 0x64;      // header directory entry
constexpr std::size_t kHeaderBytes = 0xF4;     // header bytes the game stores
constexpr std::size_t kEntryOffset = 0x08;     // entry k at +8 + 0x64k
constexpr std::size_t kGlobalOffset = 0xD0;    // 0x20-byte global block
constexpr std::size_t kGlobalBytes = 0x20;
constexpr std::size_t kChecksumOffset = 0xF0;
constexpr std::size_t kEntryValidOffset = 0x60; // bit 0
constexpr std::size_t kEntryColourOffset = 0x21;
constexpr int kAutoSlot = 99;
constexpr int kLastManualSlot = 98;
constexpr int kSlotCount = 99;

using Entry = std::array<std::uint8_t, kEntryBytes>;
using Sector = std::array<std::uint8_t, kSector>;

std::uint16_t sum16(const std::uint8_t* p, std::size_t bytes);
// A slot/header sector as the game checks it (sum 0xFFFF) plus the magic.
bool sector_valid(const std::uint8_t* sector);
// The header sector check of sub_08051A08 (sum, version 2, 'M3').
bool header_valid(const std::uint8_t* sector);

// Native sector -> (native index, copy, block); false for sectors < 4 or >= 16.
bool slot_sector(unsigned sector, int* k, int* copy, int* block);
inline unsigned native_sector(int k, int copy, int block) {
    return 4u + 6u * unsigned(k) + 3u * unsigned(copy) + unsigned(block);
}

inline bool entry_valid(const std::uint8_t* e) { return (e[kEntryValidOffset] & 1u) != 0; }

// Recomputes the header checksum of a full header sector in place:
// u16 at +0xF0 such that the sector's sum16 is 0xFFFF.
void fix_header_checksum(std::uint8_t* sector);

// Header sector with entries e0/e1, "last used" +4 and the global block
// replaced in `base` (a full sector: version/magic and trailing bytes are
// kept, a base that is not a valid header gets version 2 / 'M3'); the
// checksum is recomputed.
Sector compose_header(const std::uint8_t* base, const std::uint8_t* e0, const std::uint8_t* e1,
                      std::uint16_t plus4, const std::uint8_t* global);

// ---- binding (design 1.3) ------------------------------------------------
// tag 0 (or > 99): the native index is identity (k+1), whatever its content
// (a state from an older build, the native game). Tag t: t when the RAM entry
// equals directory[t]; identity when t == k+1; otherwise unresolved (a write
// is refused, a read serves t).
struct Binding {
    int slot = 0;          // 1..99
    bool resolved = false;
};
Binding resolve_binding(int k, std::uint8_t tag, const std::uint8_t* ram_entry,
                        const std::uint8_t* directory_entry_of_tag);

// ---- slot file payload v1 (design 1.2) -------------------------------------
struct SlotRecord {
    int slot = 0;
    std::uint64_t time = 0;
    std::string rom_sha1;
    Entry entry{};
    std::array<Sector, 6> sectors{};   // copy 0 blocks 0..2, copy 1 blocks 0..2
};
constexpr std::size_t kSlotPayloadBytes = 0xA8 + 6 * kSector;
std::vector<std::uint8_t> encode_slot(const SlotRecord& r);
// Validates magic, version, sizes and (when expected_slot > 0) the slot
// number. The sectors' own checksums are not required (the game re-checks
// them on load and falls back to copy 1); count_valid_sectors reports them.
bool decode_slot(const std::vector<std::uint8_t>& payload, int expected_slot, SlotRecord* out,
                 std::string* error);
int count_valid_sectors(const SlotRecord& r);

// ---- index.mods -------------------------------------------------------------
struct IndexRecord {
    int last_written = 0;          // 1..99, 0 = none
    std::uint64_t last_written_time = 0;
    int last_manual = 0;           // 1..98, 0 = none
};
std::vector<std::uint8_t> encode_index(const IndexRecord& r);
bool decode_index(const std::vector<std::uint8_t>& payload, IndexRecord* out);

std::string slot_key(int slot);   // "slot03".."slot98", "auto"

}  // namespace mother3::save
