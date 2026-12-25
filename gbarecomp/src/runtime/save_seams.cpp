#include "save_seams.h"

#include "gba_save.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>

namespace gbarecomp {
namespace {

std::mutex& path_mutex() {
    static std::mutex m;
    return m;
}
std::string& path_storage() {
    static std::string s;
    return s;
}
std::atomic<std::uint64_t> g_restore_generation{0};
std::atomic<StateCaptureGuard> g_capture_guard{nullptr};
std::mutex& notice_mutex() {
    static std::mutex m;
    return m;
}
std::vector<RuntimeNotice>& notice_queue() {
    static std::vector<RuntimeNotice> q;
    return q;
}
constexpr std::size_t kMaxNotices = 16;

}  // namespace

void runtime_set_state_capture_guard(StateCaptureGuard guard) {
    g_capture_guard.store(guard, std::memory_order_release);
}

const char* runtime_state_capture_blocked() {
    const StateCaptureGuard g = g_capture_guard.load(std::memory_order_acquire);
    return g ? g() : nullptr;
}

void runtime_post_notice(const std::string& text, float seconds) {
    if (text.empty()) return;
    std::lock_guard<std::mutex> lk(notice_mutex());
    auto& q = notice_queue();
    if (q.size() >= kMaxNotices) q.erase(q.begin());
    q.push_back(RuntimeNotice{text, seconds > 0.0f ? seconds : 4.0f});
}

std::size_t runtime_take_notices(std::vector<RuntimeNotice>* out) {
    std::lock_guard<std::mutex> lk(notice_mutex());
    auto& q = notice_queue();
    const std::size_t n = q.size();
    if (out) out->insert(out->end(), q.begin(), q.end());
    q.clear();
    return n;
}

std::string runtime_save_path() {
    std::lock_guard<std::mutex> lk(path_mutex());
    return path_storage();
}

void runtime_set_save_path(const std::string& path) {
    std::lock_guard<std::mutex> lk(path_mutex());
    path_storage() = path;
}

std::string derive_battery_save_path(const std::string& explicit_path,
                                     const std::string& rom) {
    if (!explicit_path.empty()) return explicit_path;
    if (rom.empty()) return {};
    std::filesystem::path p(rom);
    p.replace_extension(".sav");
    return p.string();
}

std::uint64_t runtime_restore_generation() {
    return g_restore_generation.load(std::memory_order_acquire);
}

void runtime_note_restore() {
    g_restore_generation.fetch_add(1, std::memory_order_acq_rel);
}

bool run_restore_keeping_battery(gba::GbaSave& chip, bool keep_live_chip,
                                 const std::function<bool()>& load) {
    if (!keep_live_chip) return load();
    const gba::GbaSave::Contents live = chip.contents();
    if (!load()) return false;
    if (!chip.restore_contents(live))
        std::fprintf(stderr, "[gbarecomp:runtime] state load: save chip layout changed; "
                             "kept the restored contents\n");
    return true;
}

}  // namespace gbarecomp
