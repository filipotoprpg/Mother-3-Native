#include "mother3_save_store.h"

#include "atomic_file.h"
#include "mod_state.h"
#include "ui_text.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mother3::save {
namespace fs = std::filesystem;

std::uint64_t unix_now() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count());
}

namespace {

bool copy_file_flushed(const fs::path& from, const fs::path& to) {
    std::ifstream in(from, std::ios::binary);
    if (!in) return false;
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return gbarecomp::write_file_atomic(to, bytes.data(), bytes.size(), nullptr);
}

}  // namespace

SlotStore::~SlotStore() {
    {
        std::lock_guard<std::mutex> lk(m_);
        stop_ = true;
    }
    cv_.notify_all();
    if (writer_.joinable()) writer_.join();
}

bool SlotStore::open(const fs::path& battery_save, const std::string& rom_sha1, int chip_plus4) {
    if (battery_save.empty()) return false;
    battery_ = battery_save;
    rom_sha1_ = rom_sha1;
    fs::path stem = battery_save.stem();
    dir_ = battery_save.parent_path() / (stem.string() + ".slots");
    std::error_code ec;
    // One-time back-up of the battery save before the store ever writes.
    const fs::path bak = battery_save.string() + ".pre-slots.bak";
    if (fs::exists(battery_save, ec) && !fs::exists(bak, ec)) {
        if (copy_file_flushed(battery_save, bak))
            std::fprintf(stderr, "[m3-saves] back-up made: %s\n", bak.string().c_str());
        else
            std::fprintf(stderr, "[m3-saves] WARNING: could not make %s\n", bak.string().c_str());
    }
    load_all();
    std::vector<std::uint8_t> idx;
    std::string err;
    if (fs::is_directory(dir_, ec) &&
        gbarecomp::debug::read_mod_state_slot(dir_, "index", identity(), &idx, &err) &&
        decode_index(idx, &index_)) {
    } else {
        index_ = IndexRecord{};
        index_.last_manual = (chip_plus4 == 0 || chip_plus4 == 1) ? chip_plus4 + 1 : 1;
    }
    open_ = true;
    int present = 0;
    for (int v = 3; v <= kSlotCount; ++v) present += records_[v] ? 1 : 0;
    std::fprintf(stderr, "[m3-saves] store %s: %d slot file(s), last_written=%d last_manual=%d\n",
                 dir_.string().c_str(), present, index_.last_written, index_.last_manual);
    return true;
}

void SlotStore::load_all() {
    std::error_code ec;
    if (!fs::is_directory(dir_, ec)) return;
    for (int v = 3; v <= kSlotCount; ++v) load_one(v);
    std::lock_guard<std::mutex> lk(m_);
    if (records_[kAutoSlot]) fallback_ = std::make_unique<SlotRecord>(*records_[kAutoSlot]);
}

namespace {
// An existing file this process cannot open for reading (held open without
// read sharing by another program, no permission): its bytes say nothing.
bool exists_but_unopenable(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return false;
    std::ifstream f(p, std::ios::binary);
    return !f.is_open();
}
}  // namespace

bool SlotStore::load_one(int v) {
    records_[v].reset();
    const Unavail before = unavailable_[v];
    unavailable_[v] = Unavail::None;
    const std::string key = slot_key(v);
    std::error_code ec;
    const fs::path primary = dir_ / (key + ".mods");
    const fs::path backup = dir_ / (key + ".bak");
    const bool any = fs::exists(primary, ec) || fs::exists(backup, ec);
    if (!any) return true;
    std::vector<std::uint8_t> payload;
    std::string err;
    SlotRecord r;
    if (exists_but_unopenable(primary) || exists_but_unopenable(backup)) {
        // In use by another program (sync/backup tool, antivirus): not
        // corrupt. Keep it where it is, refuse writes, read it again later
        // (verify round 2: such a slot showed as empty and the next save
        // replaced it without the overwrite question).
        unavailable_[v] = Unavail::Locked;
        if (before != Unavail::Locked)   // retries stay quiet
            std::fprintf(stderr, "[m3-saves] SLOT FILE %s CANNOT BE OPENED (in use?): kept, writes refused "
                                 "until it can be read\n", key.c_str());
        return false;
    }
    if (!gbarecomp::debug::read_mod_state_slot(dir_, key, identity(), &payload, &err)) {
        if (err.find("identity mismatch") != std::string::npos) {
            // Another format of the store (a newer or older build): never
            // move or overwrite it; that build can still read it.
            unavailable_[v] = Unavail::Foreign;
            std::fprintf(stderr, "[m3-saves] slot file %s is in another format (%s): kept, writes refused\n",
                         key.c_str(), err.c_str());
            return false;
        }
        quarantine(v, err.c_str());
        return false;
    }
    if (!decode_slot(payload, v, &r, &err)) {
        if (err.find("newer version") != std::string::npos) {
            unavailable_[v] = Unavail::Foreign;
            std::fprintf(stderr, "[m3-saves] slot file %s was written by a newer build (%s): kept, writes "
                                 "refused\n", key.c_str(), err.c_str());
            return false;
        }
        quarantine(v, err.c_str());
        return false;
    }
    const int ok = count_valid_sectors(r);
    if (ok < 3)
        std::fprintf(stderr, "[m3-saves] slot %s: only %d/6 sectors pass the game's checksum\n",
                     key.c_str(), ok);
    if (on_read) on_read(r);
    records_[v] = std::make_unique<SlotRecord>(std::move(r));
    return true;
}

void SlotStore::quarantine(int v, const char* why) {
    // Never let a later save overwrite a file we could not read: move it (and
    // its .bak) aside under a unique name first. A file that cannot be moved
    // makes the slot unavailable (writes refused) instead.
    const std::string key = slot_key(v);
    const std::string tag = key + "." + std::to_string(unix_now());
    std::error_code ec;
    for (const char* ext : {".mods", ".bak"}) {
        const fs::path p = dir_ / (key + ext);
        if (!fs::exists(p, ec)) continue;
        fs::path to = dir_ / (tag + (std::string(ext) == ".bak" ? ".bak.corrupt" : ".corrupt"));
        for (int n = 1; fs::exists(to, ec); ++n)
            to = dir_ / (tag + "-" + std::to_string(n) + (std::string(ext) == ".bak" ? ".bak.corrupt" : ".corrupt"));
        fs::rename(p, to, ec);
        std::fprintf(stderr, "[m3-saves] SLOT FILE UNREADABLE (%s): %s moved to %s%s\n", why,
                     p.string().c_str(), to.string().c_str(), ec ? " (rename FAILED: slot kept unavailable)" : "");
        if (ec) unavailable_[v] = Unavail::Locked;
    }
}

bool SlotStore::any_unavailable() const {
    for (int v = 3; v <= kSlotCount; ++v)
        if (unavailable_[v] != Unavail::None) return true;
    return false;
}

std::vector<int> SlotStore::retry_unavailable(bool foreign_too) {
    std::vector<int> now_readable;
    if (!open_) return now_readable;
    for (int v = 3; v <= kSlotCount; ++v) {
        if (unavailable_[v] == Unavail::None) continue;
        if (unavailable_[v] == Unavail::Foreign && !foreign_too) continue;
        if (v == kAutoSlot) flush();
        if (load_one(v) && records_[v]) {
            std::fprintf(stderr, "[m3-saves] slot file %s can be read now\n", slot_key(v).c_str());
            if (v == kAutoSlot) {
                std::lock_guard<std::mutex> lk(m_);
                fallback_ = std::make_unique<SlotRecord>(*records_[v]);
            }
            now_readable.push_back(v);
        } else if (unavailable_[v] == Unavail::None) {
            now_readable.push_back(v);   // gone (moved aside or deleted): now plainly empty
        }
    }
    return now_readable;
}

const SlotRecord* SlotStore::record(int v) const {
    if (v < 3 || v > kSlotCount) return nullptr;
    return records_[v].get();
}

Entry SlotStore::entry(int v) const {
    const SlotRecord* r = record(v);
    if (r) return r->entry;
    Entry z{};
    return z;
}

namespace {

// A directory that takes new files, with some room left.
bool directory_writable(const fs::path& dir, const char* what, std::string* why) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || !fs::is_directory(dir, ec)) {
        if (why) *why = std::string(what) + " unavailable: " + dir.string();
        return false;
    }
    const fs::path probe = dir / "probe.tmp";
    {
        std::ofstream f(probe, std::ios::binary | std::ios::trunc);
        f << "probe";
        f.flush();
        if (!f) {
            if (why) *why = std::string(what) + " not writable: " + dir.string();
            fs::remove(probe, ec);
            return false;
        }
    }
    fs::remove(probe, ec);
    const auto sp = fs::space(dir, ec);
    if (!ec && sp.available < 1024u * 1024u) {
        if (why) *why = std::string("less than 1 MB free on the disk of the ") + what;
        return false;
    }
    return true;
}

// An existing file that a new one can be renamed over (true when missing).
bool file_replaceable(const fs::path& p, std::string* why, std::string* user_why) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return true;
#ifdef _WIN32
    const DWORD attr = GetFileAttributesW(p.wstring().c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) {
        if (why) *why = p.string() + " is read-only";
        if (user_why) *user_why = gbarecomp::tr("o arquivo está protegido contra gravação");
        return false;
    }
    HANDLE h = CreateFileW(p.wstring().c_str(), DELETE | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (why) *why = p.string() + " cannot be replaced (in use by another program?, error " +
                        std::to_string(err) + ")";
        if (user_why) *user_why = gbarecomp::tr("o arquivo está em uso por outro programa");
        return false;
    }
    CloseHandle(h);
#else
    (void)user_why;
    const auto perms = fs::status(p, ec).permissions();
    if (!ec && (perms & fs::perms::owner_write) == fs::perms::none) {
        if (why) *why = p.string() + " is read-only";
        return false;
    }
#endif
    return true;
}

}  // namespace

bool SlotStore::healthy(std::string* why) const {
    if (!open_) {
        if (why) *why = "store not open";
        return false;
    }
    return directory_writable(dir_, "slot directory", why);
}

bool SlotStore::battery_writable(std::string* why, std::string* user_why) const {
    if (battery_.empty()) return true;   // no file behind the chip: nothing to check
    const fs::path dir = battery_.has_parent_path() ? battery_.parent_path() : fs::path(".");
    if (!directory_writable(dir, "save directory", why)) {
        if (user_why) *user_why = gbarecomp::tr("a pasta de saves não está disponível ou o disco está cheio");
        return false;
    }
    return file_replaceable(battery_, why, user_why);
}

bool SlotStore::slot_writable(int v, std::string* why, std::string* user_why) const {
    if (v == 1 || v == 2) return battery_writable(why, user_why);
    if (v < 3 || v > kSlotCount) return true;
    const std::string key = slot_key(v);
    if (unavailable_[v] == Unavail::Foreign) {
        if (why) *why = key + ".mods is in another format of the store (another build)";
        if (user_why) *user_why = gbarecomp::tr("o arquivo é de outra versão do jogo");
        return false;
    }
    if (unavailable_[v] == Unavail::Locked) {
        if (why) *why = key + ".mods could not be read (in use by another program?)";
        if (user_why) *user_why = gbarecomp::tr("o arquivo não pôde ser lido");
        return false;
    }
    for (const char* ext : {".mods", ".bak"})
        if (!file_replaceable(dir_ / (key + ext), why, user_why)) return false;
    return true;
}

bool SlotStore::write(const SlotRecord& r, std::string* error) {
    if (r.slot < 3 || r.slot > kSlotCount) {
        if (error) *error = "slot out of range";
        return false;
    }
    if (r.slot == kAutoSlot) flush();   // never race the AUTO writer
    if (unavailable_[r.slot] != Unavail::None) {
        if (error) *error = "the slot's file could not be read: not overwritten";
        return false;
    }
    std::string err;
    if (!gbarecomp::debug::write_mod_state_slot(dir_, slot_key(r.slot), identity(), encode_slot(r),
                                                &err)) {
        if (error) *error = err;
        return false;
    }
    records_[r.slot] = std::make_unique<SlotRecord>(r);
    if (r.slot == kAutoSlot) {
        std::lock_guard<std::mutex> lk(m_);
        fallback_ = std::make_unique<SlotRecord>(r);
    }
    return true;
}

bool SlotStore::write_auto(const SlotRecord& r) {
    if (unavailable_[kAutoSlot] != Unavail::None) {
        std::fprintf(stderr, "[m3-saves] AUTO NOT WRITTEN: auto.mods could not be read (kept)\n");
        return false;
    }
    records_[kAutoSlot] = std::make_unique<SlotRecord>(r);
    {
        std::lock_guard<std::mutex> lk(m_);
        pending_ = std::make_unique<SlotRecord>(r);
        pending_index_ = index_;
        if (!writer_.joinable()) writer_ = std::thread([this] { writer_main(); });
    }
    cv_.notify_all();
    return true;
}

void SlotStore::writer_main() {
    std::unique_lock<std::mutex> lk(m_);
    for (;;) {
        cv_.wait(lk, [&] { return stop_ || pending_; });
        if (!pending_) {
            if (stop_) return;
            continue;
        }
        std::unique_ptr<SlotRecord> job = std::move(pending_);
        const IndexRecord ix = pending_index_;
        busy_ = true;
        lk.unlock();
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = gbarecomp::debug::write_mod_state_slot(dir_, slot_key(kAutoSlot), identity(),
                                                               encode_slot(*job), &err);
        if (ok) {
            std::string ierr;
            if (!gbarecomp::debug::write_mod_state_slot(dir_, "index", identity(), encode_index(ix), &ierr))
                std::fprintf(stderr, "[m3-saves] index write failed: %s\n", ierr.c_str());
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ok)
            std::fprintf(stderr, "[m3-saves] AUTO written (room %u, %.1f ms)\n",
                         unsigned(job->entry[0x0A] | job->entry[0x0B] << 8), ms);
        else
            std::fprintf(stderr, "[m3-saves] AUTO WRITE FAILED: %s (previous AUTO kept)\n", err.c_str());
        lk.lock();
        if (!ok) last_auto_error_ = err;
        busy_ = false;
        if (ok) {
            fallback_ = std::move(job);
            ++written_ok_;
        } else {
            ++failed_;
        }
        cv_.notify_all();
    }
}

bool SlotStore::poll(std::string* auto_failure) {
    std::lock_guard<std::mutex> lk(m_);
    if (failed_ && !pending_ && !busy_) {
        failed_ = 0;
        if (fallback_) records_[kAutoSlot] = std::make_unique<SlotRecord>(*fallback_);
        else records_[kAutoSlot].reset();
        std::fprintf(stderr, "[m3-saves] AUTO in memory reverted to the record on disk\n");
        if (auto_failure) *auto_failure = last_auto_error_;
        return true;
    }
    return false;
}

void SlotStore::flush() {
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait(lk, [&] { return !pending_ && !busy_; });
}

bool SlotStore::save_index() {
    flush();   // the AUTO writer also writes index.mods: never two writers on one file
    std::string err;
    if (!gbarecomp::debug::write_mod_state_slot(dir_, "index", identity(), encode_index(index_), &err)) {
        std::fprintf(stderr, "[m3-saves] index write failed: %s\n", err.c_str());
        return false;
    }
    return true;
}

bool SlotStore::backup_chip_before_wipe(const std::vector<std::uint8_t>& bytes) {
    const fs::path p = battery_.string() + ".erased-" + std::to_string(unix_now()) + ".bak";
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    f.flush();
    const bool ok = bool(f);
    std::fprintf(stderr, "[m3-saves] chip wipe requested by the game: back-up %s %s\n",
                 p.string().c_str(), ok ? "written" : "FAILED");
    return ok;
}

}  // namespace mother3::save
