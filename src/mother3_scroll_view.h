// Upward-scrolling text screens (round 24): cinema bars and the text up to the
// output's edges. See mother3_scroll_view.cpp.
#pragma once

#include "mother3_extended_view.h"   // ViewMemory
#include "runtime.h"

namespace mother3 {

// The game's text scroller is up this frame (gGame.mode 3, sub_0800494C):
// the frame-start test HudView::detect uses for HudKind::Scroller.
bool scroll_screen(const ViewMemory& m);

// The glue tells the present pass, each frame, whether the HUD laid the
// frame out as HudKind::Scroller (the text layer at scroller_dy(H)).
// paged: the paged text screen (gGame.mode 5) is up: bars only.
void scroll_view_note(bool scroller, bool paged = false);
// The frame's guest memory (live bus/IO pointers), each frame start.
void scroll_view_memory(const ViewMemory& m);

// The present filter that draws the scroller's extra rows and bars after
// `prev`. Returns `prev` unchanged for another ROM than PT-BR.
gbarecomp::PresentFilterFn scroll_view_chain(gbarecomp::PresentFilterFn prev, const char* builtin_sha1);

}  // namespace mother3
