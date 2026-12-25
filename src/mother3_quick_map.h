// Quick map (round 24, Melhorias > "Mapa rápido"): holding R in the field shows
// the area map over the game. See mother3_quick_map.cpp.
#pragma once

#include "runtime.h"

namespace mother3 {

// The present filter that draws the quick map after `prev` (the save list's
// filter, may be null). Returns `prev` unchanged for another ROM than PT-BR.
gbarecomp::PresentFilterFn quick_map_chain(gbarecomp::PresentFilterFn prev, const char* builtin_sha1);

}  // namespace mother3
