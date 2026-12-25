#include "mother3_save_format.h"

#include <cstdio>
#include <cstring>

namespace mother3::save {
namespace {

constexpr char kSlotMagic[8] = {'M', '3', 'S', 'L', 'O', 'T', 0, 0};
constexpr char kIndexMagic[8] = {'M', '3', 'I', 'D', 'X', 0, 0, 0};

void put32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = std::uint8_t(v >> (8 * i));
}
void put64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = std::uint8_t(v >> (8 * i));
}
std::uint32_t get32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 |
           std::uint32_t(p[3]) << 24;
}
std::uint64_t get64(const std::uint8_t* p) {
    return std::uint64_t(get32(p)) | std::uint64_t(get32(p + 4)) << 32;
}

}  // namespace

std::uint16_t sum16(const std::uint8_t* p, std::size_t bytes) {
    std::uint32_t s = 0;
    for (std::size_t i = 0; i + 1 < bytes; i += 2) s += std::uint32_t(p[i]) | std::uint32_t(p[i + 1]) << 8;
    return std::uint16_t(s);
}

bool sector_valid(const std::uint8_t* s) {
    return s[0] == 2 && s[1] == 0 && s[2] == 'M' && s[3] == '3' && sum16(s, kSector) == 0xFFFF;
}

bool header_valid(const std::uint8_t* s) { return sector_valid(s); }

bool slot_sector(unsigned sector, int* k, int* copy, int* block) {
    if (sector < 4 || sector >= 16) return false;
    const unsigned r = sector - 4;
    if (k) *k = int(r / 6);
    if (copy) *copy = int((r % 6) / 3);
    if (block) *block = int(r % 3);
    return true;
}

void fix_header_checksum(std::uint8_t* s) {
    s[kChecksumOffset] = 0;
    s[kChecksumOffset + 1] = 0;
    const std::uint16_t c = std::uint16_t(~sum16(s, kSector));
    s[kChecksumOffset] = std::uint8_t(c);
    s[kChecksumOffset + 1] = std::uint8_t(c >> 8);
}

Sector compose_header(const std::uint8_t* base, const std::uint8_t* e0, const std::uint8_t* e1,
                      std::uint16_t plus4, const std::uint8_t* global) {
    Sector h{};
    if (base && header_valid(base)) {
        std::memcpy(h.data(), base, kSector);
    } else {
        h.fill(0);
        h[0] = 2;
        h[2] = 'M';
        h[3] = '3';
    }
    h[4] = std::uint8_t(plus4);
    h[5] = std::uint8_t(plus4 >> 8);
    if (e0) std::memcpy(h.data() + kEntryOffset, e0, kEntryBytes);
    if (e1) std::memcpy(h.data() + kEntryOffset + kEntryBytes, e1, kEntryBytes);
    if (global) std::memcpy(h.data() + kGlobalOffset, global, kGlobalBytes);
    fix_header_checksum(h.data());
    return h;
}

Binding resolve_binding(int k, std::uint8_t tag, const std::uint8_t* ram_entry,
                        const std::uint8_t* dir_of_tag) {
    Binding b;
    if (tag == 0 || tag > kSlotCount) {
        b.slot = k + 1;
        b.resolved = true;
        return b;
    }
    b.slot = tag;
    if (dir_of_tag && ram_entry && std::memcmp(ram_entry, dir_of_tag, kEntryBytes) == 0) {
        b.resolved = true;
    } else if (tag == k + 1) {
        b.resolved = true;   // identity with stale content: what the native game does
    } else {
        b.resolved = false;
    }
    return b;
}

std::vector<std::uint8_t> encode_slot(const SlotRecord& r) {
    std::vector<std::uint8_t> p(kSlotPayloadBytes, 0);
    std::memcpy(p.data(), kSlotMagic, 8);
    put32(&p[0x08], 1);
    put32(&p[0x0C], std::uint32_t(r.slot));
    put64(&p[0x10], r.time);
    for (std::size_t i = 0; i < 40 && i < r.rom_sha1.size(); ++i) p[0x18 + i] = std::uint8_t(r.rom_sha1[i]);
    put32(&p[0x40], entry_valid(r.entry.data()) ? 1u : 0u);
    std::memcpy(&p[0x44], r.entry.data(), kEntryBytes);
    for (int i = 0; i < 6; ++i) std::memcpy(&p[0xA8 + i * kSector], r.sectors[i].data(), kSector);
    return p;
}

bool decode_slot(const std::vector<std::uint8_t>& p, int expected_slot, SlotRecord* out,
                 std::string* error) {
    auto fail = [&](const char* why) {
        if (error) *error = why;
        return false;
    };
    // Magic and version first: a later build may change the size, and its
    // files must be recognised as such (kept, never moved aside).
    if (p.size() < 0x10) return fail("slot payload: too short");
    if (std::memcmp(p.data(), kSlotMagic, 8) != 0) return fail("slot payload: bad magic");
    const std::uint32_t version = get32(&p[0x08]);
    if (version > 1 && version < 0x10000u) return fail("slot payload: newer version");
    if (version != 1) return fail("slot payload: unknown version");
    if (p.size() != kSlotPayloadBytes) return fail("slot payload: wrong size");
    const int slot = int(get32(&p[0x0C]));
    if (slot < 3 || slot > kSlotCount) return fail("slot payload: slot number out of range");
    if (expected_slot > 0 && slot != expected_slot) return fail("slot payload: slot number mismatch");
    if (!out) return true;
    out->slot = slot;
    out->time = get64(&p[0x10]);
    out->rom_sha1.assign(reinterpret_cast<const char*>(&p[0x18]),
                         strnlen(reinterpret_cast<const char*>(&p[0x18]), 40));
    std::memcpy(out->entry.data(), &p[0x44], kEntryBytes);
    for (int i = 0; i < 6; ++i) std::memcpy(out->sectors[i].data(), &p[0xA8 + i * kSector], kSector);
    return true;
}

int count_valid_sectors(const SlotRecord& r) {
    int n = 0;
    for (const auto& s : r.sectors) n += sector_valid(s.data()) ? 1 : 0;
    return n;
}

std::vector<std::uint8_t> encode_index(const IndexRecord& r) {
    std::vector<std::uint8_t> p(0x20, 0);
    std::memcpy(p.data(), kIndexMagic, 8);
    put32(&p[0x08], 1);
    put32(&p[0x0C], std::uint32_t(r.last_written));
    put64(&p[0x10], r.last_written_time);
    put32(&p[0x18], std::uint32_t(r.last_manual));
    return p;
}

bool decode_index(const std::vector<std::uint8_t>& p, IndexRecord* out) {
    if (p.size() != 0x20 || std::memcmp(p.data(), kIndexMagic, 8) != 0 || get32(&p[8]) != 1)
        return false;
    IndexRecord r;
    r.last_written = int(get32(&p[0x0C]));
    r.last_written_time = get64(&p[0x10]);
    r.last_manual = int(get32(&p[0x18]));
    if (r.last_written < 0 || r.last_written > kSlotCount) r.last_written = 0;
    if (r.last_manual < 0 || r.last_manual > kLastManualSlot) r.last_manual = 0;
    if (out) *out = r;
    return true;
}

std::string slot_key(int slot) {
    if (slot == kAutoSlot) return "auto";
    char b[16];
    std::snprintf(b, sizeof b, "slot%02d", slot);
    return b;
}

}  // namespace mother3::save
