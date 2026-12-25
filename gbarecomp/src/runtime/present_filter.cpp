// present_filter.cpp — see present_filter.h.

#include "present_filter.h"

#include <cstring>
#include <mutex>

namespace gbarecomp {

namespace {
std::mutex g_present_filter_mutex;
}

const std::uint8_t* apply_present_filter(PresentFilterFn fn, const std::uint8_t* fb,
                                         std::uint32_t width, std::uint32_t height,
                                         const PresentFilterInfo& info,
                                         std::vector<std::uint8_t>* scratch) {
    if (!fn || !fb || !scratch || width == 0 || height == 0) return fb;
    const std::size_t bytes = static_cast<std::size_t>(width) * height * 3u;
    std::lock_guard<std::mutex> lock(g_present_filter_mutex);
    if (scratch->size() != bytes) scratch->assign(bytes, 0);
    std::memcpy(scratch->data(), fb, bytes);
    if (!fn(scratch->data(), width, height, &info)) return fb;
    return scratch->data();
}

}  // namespace gbarecomp
