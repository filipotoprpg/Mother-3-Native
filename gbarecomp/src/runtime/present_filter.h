// present_filter.h — opt-in, game-authored pass over the PRESENTED picture.
//
// Generalises the HD-screens precedent (hd_screens.h: "presentation only ...
// the native 240x160 framebuffer is unchanged") to a pixel pass written by the
// game binary: a game can draw a screen of its own over (or inside) the native
// picture, at any view size including plain 240x160, without the expanded
// providers. Typical use: a menu the guest renders natively, recomposed by the
// host from the guest's own pixels.
//
// Contract:
//  * The filter receives a COPY of the frame about to be presented. The
//    latched/canonical framebuffer, frame hashes, verify, framedumps and the
//    plain TCP `screenshot` never see its output.
//  * No filter (nullptr) => the original buffer is presented, no copy made.
//  * A filter that returns false (declines) => the original buffer is
//    presented, whatever it wrote into the copy.
//  * Calls are serialised (a windowed loop and the TCP server may both
//    present), so a filter may keep state without its own lock.
#pragma once

#include <cstdint>
#include <vector>

#include "runtime.h"

namespace gbarecomp {

// Returns the buffer to present: `fb` itself when `fn` is null or declines,
// else `scratch->data()` holding the filtered copy. `fb` is never written.
const std::uint8_t* apply_present_filter(PresentFilterFn fn, const std::uint8_t* fb,
                                         std::uint32_t width, std::uint32_t height,
                                         const PresentFilterInfo& info,
                                         std::vector<std::uint8_t>* scratch);

}  // namespace gbarecomp
