// mother3_save_store.h -- the host files of the 99-slot store (design 1.1,
// 1.2, 1.6, 3.4). Slots 01/02 live in the battery save (the chip); 03..98
// and AUTO (99) are one file each in <stem>.slots\ next to it, written with
// gbarecomp::debug::write_mod_state_slot (CRC32 envelope, .tmp, flush to
// disk, previous kept as .bak, rename; reads fall back to .bak). No guest
// access here: mother3_save_slots.cpp owns the game side.
#pragma once

#include "mother3_save_format.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mother3::save {

class SlotStore {
public:
    SlotStore() = default;
    ~SlotStore();
    SlotStore(const SlotStore&) = delete;
    SlotStore& operator=(const SlotStore&) = delete;

    // Opens (and creates on first write) <stem>.slots next to `battery_save`,
    // makes the one-time <battery_save>.pre-slots.bak, loads every slot file
    // and index.mods. `chip_plus4` seeds index.last_manual when there is no
    // index yet. Returns false only when the battery path is empty.
    bool open(const std::filesystem::path& battery_save, const std::string& rom_sha1,
              int chip_plus4);
    // Each record read from its file, before anyone sees it (the file stays as it is).
    void (*on_read)(SlotRecord&) = nullptr;
    bool is_open() const { return open_; }
    const std::filesystem::path& directory() const { return dir_; }
    const std::filesystem::path& battery_path() const { return battery_; }

    // Slot 3..99: the record in memory (null = empty / unreadable).
    const SlotRecord* record(int slot) const;
    // Entry of a slot as the list shows it: the record's, or all zero (valid
    // bit clear) for an empty slot.
    Entry entry(int slot) const;

    // A slot whose file exists but could not be read (verify round 2): it
    // shows as empty, but its file is kept in place and every write into it
    // is refused. Locked = could not be opened (in use by another program),
    // or unreadable and could not be moved aside; Foreign = another format
    // of the store (identity mismatch or a newer payload version: another
    // build can still read it).
    enum class Unavail : std::uint8_t { None, Locked, Foreign };
    Unavail unavailable(int slot) const {
        return (slot >= 3 && slot <= kSlotCount) ? unavailable_[slot] : Unavail::None;
    }
    bool any_unavailable() const;
    // Reads the unavailable slots again (Foreign ones only when asked).
    // Returns the slots whose state changed to readable or plainly empty.
    std::vector<int> retry_unavailable(bool foreign_too);

    // A manual slot write (03..98, or an AUTO erase): synchronous, durable
    // when it returns true. On failure the previous file and the record in
    // memory are kept. Refused for an unavailable slot.
    bool write(const SlotRecord& r, std::string* error);
    // AUTO: the record replaces the one in memory at once and is written by a
    // background thread (latest wins), followed by index.mods (index() as it
    // is now: the caller updates it first). A failed write restores the
    // previous record in memory at the next poll(), logs, and keeps the
    // previous file. Returns false (nothing queued) when AUTO is unavailable.
    bool write_auto(const SlotRecord& r);
    // Game thread, once per frame or operation: applies finished async
    // writes. Returns true once per failed AUTO write (its error in
    // `auto_failure`), when the record in memory went back to the file's.
    bool poll(std::string* auto_failure = nullptr);
    // Waits for a pending AUTO write (exit, Reiniciar).
    void flush();

    // Preflight for a manual write: the directory can be created and written
    // and the disk has room. Cheap enough to run per save.
    bool healthy(std::string* why) const;
    // Preflight for one slot's files: the write replaces <slot>.mods after
    // moving it to <slot>.bak, so both must be free to rename/delete (not
    // held open without delete sharing by another program, not read-only).
    // On failure `why` names the file; `user_why` (optional) is a short
    // PT-BR reason for a notice.
    bool slot_writable(int slot, std::string* why, std::string* user_why = nullptr) const;
    // The same for saves 01 and 02: the battery save file and its folder.
    bool battery_writable(std::string* why, std::string* user_why = nullptr) const;

    IndexRecord& index() { return index_; }
    bool save_index();

    // Writes `bytes` (the live chip) to <battery>.erased-<unixtime>.bak before
    // the game wipes the chip.
    bool backup_chip_before_wipe(const std::vector<std::uint8_t>& bytes);

    // Test hook: the identity string of slot files.
    static const char* identity() { return "mother3-saveslots-v1"; }

private:
    void load_all();
    bool load_one(int slot);   // true: read (or no file)
    void quarantine(int slot, const char* why);
    void writer_main();

    bool open_ = false;
    std::filesystem::path battery_;
    std::filesystem::path dir_;
    std::string rom_sha1_;
    std::array<std::unique_ptr<SlotRecord>, kSlotCount + 1> records_{};
    std::array<Unavail, kSlotCount + 1> unavailable_{};
    IndexRecord index_{};

    // async AUTO writer
    std::mutex m_;
    std::condition_variable cv_;
    std::thread writer_;
    bool stop_ = false;
    std::unique_ptr<SlotRecord> pending_;      // next record to write
    IndexRecord pending_index_{};              // index written after it
    std::unique_ptr<SlotRecord> fallback_;     // last record known on disk
    bool busy_ = false;
    int failed_ = 0;                           // failures not yet seen by poll()
    std::string last_auto_error_;              // the last failure's error
    std::uint64_t written_ok_ = 0;
};

std::uint64_t unix_now();

}  // namespace mother3::save
