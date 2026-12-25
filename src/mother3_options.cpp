#include "mother3_options.h"

#include <atomic>
#include <cstdlib>

namespace mother3::options {
namespace {

std::atomic<bool> g_quick_map{true};
std::atomic<bool> g_memory_both{false};

}  // namespace

bool quick_map() {
    static const int forced = [] {
        const char* e = std::getenv("MOTHER3_QUICK_MAP");
        return e && *e ? (*e != '0' ? 1 : 0) : -1;
    }();
    return forced >= 0 ? forced != 0 : g_quick_map.load(std::memory_order_relaxed);
}
void set_quick_map(bool on) { g_quick_map.store(on, std::memory_order_relaxed); }

bool memory_both_sides() {
    static const int forced = [] {
        const char* e = std::getenv("MOTHER3_MEMORY_BOTH");
        return e && *e ? (*e != '0' ? 1 : 0) : -1;
    }();
    return forced >= 0 ? forced != 0 : g_memory_both.load(std::memory_order_relaxed);
}
void set_memory_both_sides(bool on) { g_memory_both.store(on, std::memory_order_relaxed); }

}  // namespace mother3::options
