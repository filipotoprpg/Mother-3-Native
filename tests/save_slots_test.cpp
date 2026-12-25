// mother3_save_tests: host unit tests (no ROM) for the 99-slot store:
// sector/header checksums, header composition, binding resolution, the slot
// file payload, index.mods, and SlotStore file handling (back-up, .bak
// fallback, .corrupt quarantine, .tmp leftovers, AUTO async writer, health).
#include "mother3_save_format.h"
#include "mother3_save_store.h"
#include "mod_state.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace mother3::save;
namespace fs = std::filesystem;

namespace {
int g_fail = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "mother3_save_tests: FAIL %s\n", what);
        ++g_fail;
    }
}

Sector game_sector(std::uint8_t fill) {
    Sector s{};
    s.fill(fill);
    s[0] = 2; s[1] = 0; s[2] = 'M'; s[3] = '3';
    s[4] = s[5] = 0; s[6] = s[7] = 0;
    const std::uint16_t c = std::uint16_t(~sum16(s.data(), kSector));
    s[4] = std::uint8_t(c); s[5] = std::uint8_t(c >> 8);
    return s;
}

Entry entry_with(std::uint8_t tag, bool valid) {
    Entry e{};
    for (std::size_t i = 0; i < e.size(); ++i) e[i] = std::uint8_t(tag + i);
    e[kEntryValidOffset] = valid ? 1 : 0;
    return e;
}

SlotRecord record(int slot, std::uint8_t fill) {
    SlotRecord r;
    r.slot = slot;
    r.time = 1234;
    r.rom_sha1 = "330c62deaf9d285ce316e13a65feb784cec9030f";
    r.entry = entry_with(fill, true);
    for (auto& s : r.sectors) s = game_sector(fill);
    return r;
}

std::vector<std::uint8_t> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void test_checksums() {
    const Sector s = game_sector(0x5A);
    check(sector_valid(s.data()), "game sector valid");
    Sector t = s;
    t[100] ^= 1;
    check(!sector_valid(t.data()), "corrupt sector invalid");
    Sector h{};
    h.fill(0);
    h[0] = 2; h[2] = 'M'; h[3] = '3';
    fix_header_checksum(h.data());
    check(header_valid(h.data()), "fixed header valid");
    int k = -1, c = -1, b = -1;
    check(slot_sector(13, &k, &c, &b) && k == 1 && c == 1 && b == 0, "sector 13 = native 1 copy 1 block 0");
    check(!slot_sector(3, &k, &c, &b) && !slot_sector(16, &k, &c, &b), "non-slot sectors");
    check(native_sector(1, 0, 2) == 12, "native_sector");
}

void test_compose() {
    Sector chipH{};
    chipH.fill(0);
    chipH[0] = 2; chipH[2] = 'M'; chipH[3] = '3';
    chipH[4] = 1;
    const Entry e0 = entry_with(0x10, true), e1 = entry_with(0x40, false);
    std::uint8_t g[kGlobalBytes];
    for (std::size_t i = 0; i < kGlobalBytes; ++i) g[i] = std::uint8_t(0xA0 + i);
    fix_header_checksum(chipH.data());
    const Sector h = compose_header(chipH.data(), e0.data(), e1.data(), 0, g);
    check(header_valid(h.data()), "composed header valid (sum 0xFFFF)");
    check(h[4] == 0 && h[5] == 0, "+4 written");
    check(std::memcmp(h.data() + 8, e0.data(), kEntryBytes) == 0, "entry 0");
    check(std::memcmp(h.data() + 8 + kEntryBytes, e1.data(), kEntryBytes) == 0, "entry 1");
    check(std::memcmp(h.data() + kGlobalOffset, g, kGlobalBytes) == 0, "global block");
    Sector junk{};
    junk.fill(0xFF);
    const Sector h2 = compose_header(junk.data(), e0.data(), e1.data(), 1, g);
    check(header_valid(h2.data()) && h2[0x200] == 0, "invalid base -> fresh zeroed header");
}

void test_binding() {
    const Entry d37 = entry_with(0x37, true);
    Entry ram = d37;
    Binding b = resolve_binding(1, 0, ram.data(), nullptr);
    check(b.resolved && b.slot == 2, "no tag -> identity");
    b = resolve_binding(0, 0, entry_with(0x99, true).data(), nullptr);
    check(b.resolved && b.slot == 1, "no tag, stale content -> identity (native)");
    b = resolve_binding(1, 37, ram.data(), d37.data());
    check(b.resolved && b.slot == 37, "tag + content match");
    ram[0x10] ^= 1;
    b = resolve_binding(1, 37, ram.data(), d37.data());
    check(!b.resolved && b.slot == 37, "tag + content mismatch -> unresolved (reads serve 37)");
    b = resolve_binding(1, 2, ram.data(), d37.data());
    check(b.resolved && b.slot == 2, "tag = identity with stale content -> identity");
    b = resolve_binding(0, 200, ram.data(), nullptr);
    check(b.resolved && b.slot == 1, "out-of-range tag ignored");
}

void test_payload() {
    const SlotRecord r = record(37, 0x21);
    const auto p = encode_slot(r);
    check(p.size() == kSlotPayloadBytes && p.size() == 0x60A8, "payload size 0x60A8");
    SlotRecord q;
    std::string err;
    check(decode_slot(p, 37, &q, &err), "decode");
    check(q.slot == 37 && q.time == 1234 && q.entry == r.entry && q.sectors == r.sectors &&
              q.rom_sha1 == r.rom_sha1, "round trip");
    check(p[0x40] == 1, "flags bit0 = entry valid");
    check(!decode_slot(p, 38, &q, &err), "slot mismatch rejected");
    auto bad = p;
    bad[0] = 'X';
    check(!decode_slot(bad, 37, &q, &err), "bad magic rejected");
    bad = p;
    bad.pop_back();
    check(!decode_slot(bad, 37, &q, &err), "short payload rejected");
    check(count_valid_sectors(r) == 6, "6 valid sectors");
    IndexRecord ix{99, 77, 37}, iy;
    check(decode_index(encode_index(ix), &iy) && iy.last_written == 99 && iy.last_written_time == 77 &&
              iy.last_manual == 37, "index round trip");
    check(slot_key(3) == "slot03" && slot_key(98) == "slot98" && slot_key(99) == "auto", "keys");
}

void test_store() {
    const fs::path root = fs::temp_directory_path() / "m3_save_store_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const fs::path sav = root / "mother3_ptbr.sav";
    {
        std::ofstream f(sav, std::ios::binary);
        std::vector<char> chip(0x10000, char(0xAB));
        f.write(chip.data(), std::streamsize(chip.size()));
    }
    const fs::path dir = root / "mother3_ptbr.slots";
    {
        SlotStore st;
        check(st.open(sav, "sha", 1), "open");
        check(fs::exists(root / "mother3_ptbr.sav.pre-slots.bak"), "pre-slots back-up made");
        check(slurp(root / "mother3_ptbr.sav.pre-slots.bak") == slurp(sav), "back-up == .sav");
        check(st.index().last_manual == 2, "index seeded from chip +4");
        check(st.record(7) == nullptr && !entry_valid(st.entry(7).data()), "07 empty");
        std::string why;
        check(st.healthy(&why), "healthy");
        std::string err;
        check(st.write(record(7, 0x11), &err), "write 07");
        check(st.write(record(7, 0x12), &err), "overwrite 07");
        check(fs::exists(dir / "slot07.bak") && fs::exists(dir / "slot07.mods"), "07 + .bak");
        st.write_auto(record(99, 0x33));
        st.flush();
        check(fs::exists(dir / "auto.mods"), "AUTO written by the writer thread");
        st.index().last_written = 99;
        check(st.save_index(), "index saved");
    }
    // .tmp leftover (a crash mid-write) is ignored.
    {
        std::ofstream f(dir / "slot07.tmp", std::ios::binary);
        f << "garbage";
    }
    {
        SlotStore st;
        st.open(sav, "sha", 0);
        check(st.record(7) && st.record(7)->entry == entry_with(0x12, true), "07 reloaded (newest)");
        check(st.record(99) && st.record(99)->entry == entry_with(0x33, true), "AUTO reloaded");
        check(st.index().last_written == 99, "index reloaded");
        check(slurp(root / "mother3_ptbr.sav.pre-slots.bak") == slurp(sav), "back-up never overwritten");
    }
    // Corrupt primary -> .bak.
    {
        auto bytes = slurp(dir / "slot07.mods");
        bytes[bytes.size() / 2] ^= 0xFF;
        std::ofstream f(dir / "slot07.mods", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    {
        SlotStore st;
        st.open(sav, "sha", 0);
        check(st.record(7) && st.record(7)->entry == entry_with(0x11, true), "corrupt primary -> .bak");
    }
    // Both corrupt -> empty, files quarantined (never overwritten).
    for (const char* n : {"slot07.mods", "slot07.bak"}) {
        auto bytes = slurp(dir / n);
        bytes[bytes.size() / 3] ^= 0xFF;
        std::ofstream f(dir / n, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    {
        SlotStore st;
        st.open(sav, "sha", 0);
        check(st.record(7) == nullptr, "both corrupt -> empty");
        int corrupt = 0;
        for (const auto& e : fs::directory_iterator(dir))
            if (e.path().extension() == ".corrupt") ++corrupt;
        check(corrupt == 2, "both files quarantined as .corrupt");
        check(!fs::exists(dir / "slot07.mods") && !fs::exists(dir / "slot07.bak"), "names freed");
    }
    // Unhealthy store: the slot directory path is a file.
    {
        const fs::path root2 = root / "blocked";
        fs::create_directories(root2);
        const fs::path sav2 = root2 / "game.sav";
        { std::ofstream f(sav2, std::ios::binary); f << "x"; }
        { std::ofstream f(root2 / "game.slots", std::ios::binary); f << "not a directory"; }
        SlotStore st;
        st.open(sav2, "sha", 0);
        std::string why;
        check(!st.healthy(&why), "blocked slot directory -> unhealthy");
        std::string err;
        check(!st.write(record(5, 1), &err), "write fails on a blocked directory");
    }
    fs::remove_all(root, ec);
}

// slot_writable (C2 preflight): a slot file held open without delete sharing
// (sync / antivirus / backup tools) or a read-only .bak makes the write fail
// in write_mod_state_slot; the preflight must see it first.
void test_slot_writable() {
    const fs::path root = fs::temp_directory_path() / "m3_save_writable_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const fs::path sav = root / "g.sav";
    { std::ofstream f(sav, std::ios::binary); f << "x"; }
    const fs::path dir = root / "g.slots";
    SlotStore st;
    st.open(sav, "sha", 0);
    std::string why, user, err;
    check(st.slot_writable(9, &why, &user), "empty slot writable");
    check(st.write(record(9, 1), &err) && st.write(record(9, 2), &err), "09 written twice (.bak exists)");
    check(st.slot_writable(9, &why, &user), "09 writable");
#ifdef _WIN32
    HANDLE h = CreateFileW((dir / "slot09.mods").wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(h != INVALID_HANDLE_VALUE, "lock opened");
    check(!st.slot_writable(9, &why, &user) && !user.empty(), "locked primary -> not writable");
    check(!st.write(record(9, 3), &err), "the write itself fails while locked (preflight agrees)");
    CloseHandle(h);
    check(st.slot_writable(9, &why, &user), "writable again after the lock");
    // (the failed write above removed slot09.bak before its rename failed:
    // write_mod_state_slot's order; the preflight is what keeps it.)
    check(st.write(record(9, 5), &err) && fs::exists(dir / "slot09.bak"), "09 rewritten, .bak back");
    const std::wstring bak = (dir / "slot09.bak").wstring();
    SetFileAttributesW(bak.c_str(), FILE_ATTRIBUTE_READONLY);
    check(!st.slot_writable(9, &why, &user), "read-only .bak -> not writable");
    check(!st.write(record(9, 4), &err), "the write itself fails with a read-only .bak");
    SetFileAttributesW(bak.c_str(), FILE_ATTRIBUTE_NORMAL);
    check(st.slot_writable(9, &why, &user), "writable after the attribute is cleared");
#endif
    check(st.slot_writable(1, &why, &user) && st.slot_writable(2, &why, &user), "01/02 are the chip's");
    fs::remove_all(root, ec);
}

int count_ext(const fs::path& dir, const char* ext) {
    int n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == ext) ++n;
    return n;
}

// Verify round 2: a slot file the store cannot read (in use, another format,
// unreadable and not movable) is kept in place and never overwritten; a
// locked one is read again later; a failed AUTO write is reported by poll().
void test_unavailable() {
    const fs::path root = fs::temp_directory_path() / "m3_save_unavail_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const fs::path sav = root / "g.sav";
    { std::ofstream f(sav, std::ios::binary); f << "x"; }
    const fs::path dir = root / "g.slots";
    std::string err, why, user;
    {
        SlotStore st;
        st.open(sav, "sha", 0);
        check(st.write(record(5, 0x55), &err), "05 written");
        check(st.write(record(13, 0x13), &err) && st.write(record(13, 0x14), &err), "13 written twice");
    }
    // Another format: identity v2 (11) and a newer payload version (12).
    check(gbarecomp::debug::write_mod_state_slot(dir, "slot11", "mother3-saveslots-v2", encode_slot(record(11, 1)),
                                                 &err),
          "foreign identity file made");
    {
        auto p = encode_slot(record(12, 2));
        p[8] = 2;
        check(gbarecomp::debug::write_mod_state_slot(dir, "slot12", SlotStore::identity(), p, &err),
              "newer version file made");
    }
    const auto f11 = slurp(dir / "slot11.mods"), f12 = slurp(dir / "slot12.mods");
    // Corrupt 13 (both files) while another program holds them without
    // delete sharing: unreadable and not movable.
    for (const char* n : {"slot13.mods", "slot13.bak"}) {
        auto bytes = slurp(dir / n);
        bytes[bytes.size() / 3] ^= 0xFF;
        std::ofstream f(dir / n, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
#ifdef _WIN32
    HANDLE lock5 = CreateFileW((dir / "slot05.mods").wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    check(lock5 != INVALID_HANDLE_VALUE, "05 locked (no sharing)");
    HANDLE lock13 = CreateFileW((dir / "slot13.mods").wstring().c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
    check(lock13 != INVALID_HANDLE_VALUE, "13 held (no delete sharing)");
#endif
    {
        SlotStore st;
        st.open(sav, "sha", 0);
#ifdef _WIN32
        check(st.unavailable(5) == SlotStore::Unavail::Locked && !st.record(5), "locked 05: unavailable");
        check(!st.slot_writable(5, &why, &user) && !user.empty(), "locked 05: not writable");
        check(!st.write(record(5, 0x66), &err), "locked 05: write refused");
        check(st.unavailable(13) == SlotStore::Unavail::Locked, "unreadable 13 that cannot be moved: unavailable");
        check(fs::exists(dir / "slot13.mods"), "13 kept in place");
        check(!st.write(record(13, 0x77), &err), "13: write refused");
        CloseHandle(lock5);
        CloseHandle(lock13);
        const auto again = st.retry_unavailable(false);
        check(st.record(5) && st.record(5)->entry == entry_with(0x55, true), "05 read after the lock went");
        check(st.unavailable(5) == SlotStore::Unavail::None && st.slot_writable(5, &why, &user), "05 writable now");
        check(st.unavailable(13) == SlotStore::Unavail::None && !fs::exists(dir / "slot13.mods") &&
                  count_ext(dir, ".corrupt") == 2,
              "13 moved aside once it could be");
        check(again.size() == 2, "retry reports 05 and 13");
#endif
        check(st.unavailable(11) == SlotStore::Unavail::Foreign && !st.record(11), "identity v2: foreign");
        check(st.unavailable(12) == SlotStore::Unavail::Foreign && !st.record(12), "payload v2: foreign");
        check(!st.write(record(11, 9), &err) && !st.write(record(12, 9), &err), "foreign slots: writes refused");
        check(!st.slot_writable(11, &why, &user) && !user.empty(), "foreign 11: not writable");
        st.retry_unavailable(false);
        check(st.unavailable(11) == SlotStore::Unavail::Foreign, "retry without foreign_too keeps 11 as is");
        check(slurp(dir / "slot11.mods") == f11 && slurp(dir / "slot12.mods") == f12, "foreign files untouched");
        check(fs::exists(dir / "slot11.bak") == false, "no .bak made for 11");
        check(st.any_unavailable(), "any_unavailable");
    }
    // AUTO: a failed write is reported once by poll(); an unavailable AUTO
    // is never queued.
    {
        SlotStore st;
        st.open(sav, "sha", 0);
        check(st.write_auto(record(99, 1)), "AUTO queued");
        st.flush();
        std::string fail;
        check(!st.poll(&fail), "AUTO written: nothing to report");
        check(st.write_auto(record(99, 2)), "AUTO queued again");
        st.flush();
#ifdef _WIN32
        HANDLE h = CreateFileW((dir / "auto.mods").wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(h != INVALID_HANDLE_VALUE, "auto.mods held");
        check(st.write_auto(record(99, 3)), "AUTO queued while held");
        st.flush();
        check(st.poll(&fail) && !fail.empty(), "failed AUTO write reported");
        check(!st.poll(&fail), "reported once");
        check(st.record(99) && st.record(99)->entry == entry_with(2, true), "AUTO in memory = the file's");
        CloseHandle(h);
#endif
    }
    {
        auto p = encode_slot(record(99, 4));
        p[8] = 3;
        check(gbarecomp::debug::write_mod_state_slot(dir, "auto", SlotStore::identity(), p, &err), "newer AUTO made");
        SlotStore st;
        st.open(sav, "sha", 0);
        check(st.unavailable(99) == SlotStore::Unavail::Foreign, "newer AUTO: foreign");
        check(!st.write_auto(record(99, 5)), "newer AUTO: never queued");
    }
    fs::remove_all(root, ec);
}
}  // namespace

int main() {
    test_checksums();
    test_compose();
    test_binding();
    test_payload();
    test_store();
    test_slot_writable();
    test_unavailable();
    if (g_fail) {
        std::fprintf(stderr, "mother3_save_tests: %d failure(s)\n", g_fail);
        return 1;
    }
    std::printf("mother3_save_tests: ok\n");
    return 0;
}
