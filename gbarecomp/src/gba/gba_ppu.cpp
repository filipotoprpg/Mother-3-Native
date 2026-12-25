// gba_ppu.cpp — see gba_ppu.h.

#include "gba_ppu.h"
#include "foreign_presentation_internal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "snapshot.h"

namespace gba {

// Widescreen margin tilemap provider (Step C). When set (by the runtime-side
// sidecar) and the wide path samples a margin column (hardware x outside
// 0..239), the BG text-tilemap entry is sourced from this hook (the true
// extended world) instead of the wrapped 256px ring. Returns nonzero + fills
// *out_entry when data is available. nullptr (default) = vanilla wide behavior.
// Layering-clean: the PPU only calls a nullable pointer; the sidecar owns it.
extern "C" int (*g_ws_tilemap_provider)(int bg, int hw_x, int screen_y,
                                        uint16_t* out_entry) = nullptr;
extern "C" int (*g_ws_tilemap_run_provider)(int bg, int hw_x, int screen_y,
                                            uint16_t* out_entry, int* out_run) = nullptr;
extern "C" const uint8_t* g_ws_host_tiles = nullptr;
extern "C" uint32_t g_ws_host_tile_count = 0;
extern "C" int (*g_ws_bg_x_provider)(int bg, int output_x, int screen_y,
                                     int* out_hw_x) = nullptr;
extern "C" unsigned g_ws_bg_x_provider_layers = 0xFu;
extern "C" int (*g_ws_bg_xy_provider)(int, int, int, int*, int*) = nullptr;
extern "C" unsigned g_ws_bg_xy_provider_layers = 0xFu;
extern "C" int g_ws_affine_filter_enabled = 0;
extern "C" int (*g_ws_affine_filter_provider)(int, int) = nullptr;
extern "C" int g_ws_authored_margin_layers = 0;
extern "C" unsigned g_ws_margin_only_layers = 0;
// Stale native BG columns/rows sampled through the tilemap provider (see
// gba_ppu.h). nullptr = never asked.
extern "C" int (*g_ws_native_stale_provider)(int, int, int*, int*) = nullptr;
// Uniform native picture under the pillarbox fills the output (see gba_ppu.h).
extern "C" int g_ws_uniform_native_fill = 0;
extern "C" int g_ws_keep_last_picture = 0;
// Late frame commit repair (see gba_ppu.h). nullptr = never asked.
extern "C" int (*g_ws_late_commit_provider)(const WsVisibleDma*, int) = nullptr;
// Margins refreshed after a recomposed late commit (see gba_ppu.h).
extern "C" int (*g_ws_margin_refresh_provider)(void) = nullptr;
// A whole OAM copy during a visible line (see gba_ppu.h). nullptr = never asked.
extern "C" int (*g_ws_late_oam_provider)(const std::uint8_t*, WsHudFrame*) = nullptr;

// Widescreen pillarbox (Step C policy): when nonzero, the wide path renders the
// margin columns (outside the central 240) as solid black instead of extended
// world — used for non-overworld screens (menus, battles, transitions) so they
// are letterboxed rather than garbled. Set per-frame by the runtime policy.
extern "C" int g_ws_pillarbox = 0;
extern "C" int g_ws_pillarbox_left = 0;
extern "C" int g_ws_pillarbox_right = 0;
extern "C" int (*g_ws_obj_x_provider)(int, int*) = nullptr;
extern "C" int (*g_ws_obj_attr_x_provider)(int, std::uint16_t,
                                            std::uint16_t, std::uint16_t,
                                            int*) = nullptr;
extern "C" int (*g_ws_obj_attr_y_provider)(int, std::uint16_t,
                                            std::uint16_t, std::uint16_t,
                                            int*) = nullptr;
extern "C" int (*g_ws_obj_order_provider)(int) = nullptr;
// Opt-in OBJ margin policy: clip OBJ pixels to the native 240px viewport in
// expanded rendering. Games routinely park sprites just past the visible edge
// (signed 9-bit OAM X, or Y-wrapped); without this clip those parked sprites
// become visible inside widescreen margins. Default off preserves each
// established per-game behavior. g_ws_obj_attr_x_provider/g_ws_obj_x_provider
// still run first, so a game can re-place known-safe HUD sprites and clip the
// rest.
extern "C" int g_ws_obj_native_clip = 0;
extern "C" const WsMarginObjPixel* (*g_ws_obj_margin_provider)(int, int*, int*) = nullptr;
// Margin OBJ pixels inside the native viewport feed the world under HUD
// pixels of a HUD capture (see gba_ppu.h). 0 = ignored there, as before.
extern "C" int g_ws_obj_margin_under_hud = 0;
extern "C" int g_ws_obj_margin_native = 0;
// Per-frame native placement (see gba_ppu.h). nullptr = default split.
extern "C" int (*g_ws_view_origin_provider)(int, int, int, int, int*, int*) = nullptr;
// Composition context for output-anchored hooks (see gba_ppu.h).
extern "C" WsComposeOrigin g_ws_compose_origin = {};
// HUD layout provider (see gba_ppu.h). nullptr = no HUD moves.
extern "C" int (*g_ws_hud_provider)(const WsComposeOrigin*, int, WsHudFrame*) = nullptr;
extern "C" int (*g_ws_hud_hold_provider)(int) = nullptr;
extern "C" void (*g_ws_hud_backdrop_provider)(std::uint8_t*, std::size_t, int, int, int, int) = nullptr;
extern "C" void (*g_ws_frame_latched_provider)(const std::uint8_t*, std::size_t, int, int) = nullptr;
extern "C" void (*g_ws_frame_post_provider)(std::uint8_t*, std::size_t, int, int, int, int) = nullptr;
extern "C" int (*g_ws_hud_overlay_provider)(int, int, std::uint16_t*) = nullptr;
// Per-row window control / scroll override (see gba_ppu.h). nullptr = none.
extern "C" int (*g_ws_line_override_provider)(int, int, WsLineOverride*) = nullptr;
// Window continuation (see gba_ppu.h). Off by default; no hint.
extern "C" int g_ws_window_continuation = 0;
extern "C" int (*g_ws_window_disc_hint_provider)(int, WsWindowDisc*) = nullptr;
extern "C" int (*g_ws_window_line_provider)(int, uint16_t, uint16_t*, int) = nullptr;
extern "C" int (*g_ws_window_display_provider)(int, const uint16_t*, uint16_t*, int, int*) = nullptr;
extern "C" int g_ws_window_rows_continuation = 0;
extern "C" int g_ws_window_rows_stretch = 0;

namespace {

// These pointers have no C linkage and are deliberately not declared by the
// public PPU header. Only the engine-internal seam below can publish them.
const std::uint16_t* g_foreign_background = nullptr;
const GbaForeignObjFocusTransform* g_foreign_obj_focus = nullptr;
const GbaForeignScreenOverlay* g_foreign_screen_overlay = nullptr;

}  // namespace

namespace foreign_presentation_internal {

void set_background(const std::uint16_t* pixels) { g_foreign_background = pixels; }
const std::uint16_t* background() { return g_foreign_background; }
void set_obj_focus(const GbaForeignObjFocusTransform* focus) {
    g_foreign_obj_focus = focus;
}
const GbaForeignObjFocusTransform* obj_focus() { return g_foreign_obj_focus; }
void set_screen_overlay(const GbaForeignScreenOverlay* overlay) {
    g_foreign_screen_overlay = overlay;
}
const GbaForeignScreenOverlay* screen_overlay() { return g_foreign_screen_overlay; }
void clear() {
    g_foreign_background = nullptr;
    g_foreign_obj_focus = nullptr;
    g_foreign_screen_overlay = nullptr;
}

}  // namespace foreign_presentation_internal

GbaPpu::GbaPpu()  = default;
GbaPpu::~GbaPpu() = default;

void GbaPpu::serialize(gbarecomp::debug::SnapshotWriter& w) const {
    w.u32(scanline_);
    w.u32(dot_in_scanline_);
    w.u32(cycle_in_dot_);
    w.u16(vcount_);
    w.u64(frame_count_);
    w.boolean(has_latched_fb_);
    // Snapshot layout remains the fixed native 240x160 payload. At native width
    // retain the historical byte-for-byte path. A wide latch is row-major at
    // render_width(), so its first kFramebufferBytes are NOT the native image;
    // explicitly crop the authentic center instead. This also makes a wide save
    // useful when loaded later in faithful mode.
    if (!view_expanded()) {
        w.bytes(latched_fb_.data(), kFramebufferBytes);
    } else {
        // The native picture sits at the latched frame's own origin (the
        // per-frame placement may have moved it off the default split).
        // A latch with HUD moves composed into it keeps its authentic native
        // crop aside (host HUD layout is presentation, not frame content).
        if (latched_hud_ && latched_native_.size() == kFramebufferBytes) {
            w.bytes(latched_native_.data(), kFramebufferBytes);
            return;
        }
        std::array<uint8_t, kFramebufferBytes> center{};
        constexpr std::size_t kNativeStride = kScreenWidth * 3u;
        const std::size_t wide_stride = render_width() * 3u;
        const std::size_t center_x = latched_left_ * 3u;
        for (std::size_t y = 0; y < kScreenHeight; ++y) {
            std::memcpy(center.data() + y * kNativeStride,
                        latched_fb_.data() + (y + latched_top_) * wide_stride + center_x,
                        kNativeStride);
        }
        w.bytes(center.data(), center.size());
    }
}

void GbaPpu::deserialize(gbarecomp::debug::SnapshotReader& r) {
    // Foreign presentation is intentionally not save-state data.  A selected
    // trusted mod must explicitly republish a newly valid buffer after load.
    foreign_presentation_internal::clear();
    scanline_        = r.u32();
    dot_in_scanline_ = r.u32();
    cycle_in_dot_    = r.u32();
    vcount_          = r.u16();
    frame_count_     = r.u64();
    const bool serialized_latch = r.boolean();
    if (!view_expanded()) {
        // Historical native-width restore path, deliberately unchanged.
        skip_next_ = skip_frame_ = false;
    has_latched_fb_ = serialized_latch;
        r.bytes(latched_fb_.data(), kFramebufferBytes);
        // Seed the scanline compositor with the restored frame: a state saved
        // mid-frame resumes rendering at scanline_, so rows at and below it
        // are not re-rendered until the frame after next. Without the seed
        // those rows of the first latched frame would be stale garbage.
        std::memcpy(work_fb_.data(), latched_fb_.data(), kFramebufferBytes);
    } else {
        // The fixed-size payload has no authored wide margins. Consume it to
        // preserve snapshot framing, then invalidate only the presentation
        // latch; the next present renders a fresh wide frame from restored GBA
        // state. Device timing/frame counters above remain fully restored.
        std::array<uint8_t, kFramebufferBytes> native_latch{};
        r.bytes(native_latch.data(), native_latch.size());
        has_latched_fb_ = false;
        // Seed the compositor's authentic center from the restored native
        // frame (margins stay whatever the pillarbox policy paints), so rows
        // the resumed mid-frame render never revisits before the next latch
        // show the restored image instead of stale pre-load pixels.
        constexpr std::size_t kNativeStride = kScreenWidth * 3u;
        const std::size_t wide_stride = render_width() * 3u;
        const std::size_t center_x = frame_left_ * 3u;
        // The payload has no margins, and rows the resumed frame does not
        // revisit before its latch would otherwise keep the PRE-load margins
        // (another room's pixels for one frame). Fail them closed to policy
        // black; the next full frame authors them again.
        std::memset(work_fb_.data(), 0, wide_stride * render_height());
        for (std::size_t y = 0; y < kScreenHeight; ++y) {
            std::memcpy(work_fb_.data() + (y + frame_top_) * wide_stride + center_x,
                        native_latch.data() + y * kNativeStride,
                        kNativeStride);
        }
        // The seed sits at the pre-load origin. The restored state may want
        // another placement (a game's per-frame origin follows its camera),
        // so the resumed composition asks again before its next scanline and
        // moves this seed if the answer differs (render_scanline).
        origin_repull_ = true;
    start_frame_ = hold_frame_ = ~0ull;
        // The resumed frame has no scanline 0 before its latch: latch it with
        // a full render() instead (GbaPpu::resumed_after_load).
        resumed_after_load_ = true;
        // A host may re-present immediately after load, before a game-owned
        // state-epoch hook has invalidated/rebuilt its margin caches. Fail those
        // unauthored margins closed for that interim render; the game's normal
        // publish policy reauthorizes them once restored-state data is ready.
        g_ws_pillarbox = g_ws_authored_margin_layers ? 0 : 1;
        g_ws_pillarbox_left = 0;
        g_ws_pillarbox_right = 0;
    }
    // The snapshot format predates the PPU's internal affine reference
    // accumulator. Reconstruct it from live BGxX/Y on the next scanline.
    affine_line_ = {};
    // HUD captures describe the pre-load frame: a resumed (mid-)frame
    // composes no HUD moves until its next scanline 0.
    hud_line_.active = false;
    hud_full_.active = false;
    hud_shown_.active = false;
    latched_hud_ = false;
    // Border fill: the colours painted before the load are not this frame's.
    clear_border_fill();
    // Window continuation: the preview and disc history describe the
    // pre-load frames.
    win_preview_fresh_ = false;
    win_cont_.active = false;
    disc_hist_n_[0] = disc_hist_n_[1] = 0;
    disc_rate_[0] = disc_rate_[1] = 0.0f;
    hint_agreed_[0] = hint_agreed_[1] = -1;
    hint_latch_for_ = ~0ull;
}

void GbaPpu::reset() {
    foreign_presentation_internal::clear();
    scanline_ = 0;
    dot_in_scanline_ = 0;
    cycle_in_dot_ = 0;
    vcount_ = 0;
    frame_count_ = 0;
    has_latched_fb_ = false;
    affine_line_ = {};
    std::memset(latched_fb_.data(), 0xFF, latched_fb_.size());
    std::memset(work_fb_.data(), 0xFF, work_fb_.size());
    frame_left_ = latched_left_ = rendered_left_ = extra_left_;
    frame_top_ = latched_top_ = rendered_top_ = extra_top_;
    origin_repull_ = false;
    resumed_after_load_ = false;
    hud_line_.active = false;
    hud_full_.active = false;
    hud_shown_.active = false;
    latched_hud_ = false;
    clear_border_fill();
    win_preview_fresh_ = false;
    win_cont_.active = false;
    disc_hist_n_[0] = disc_hist_n_[1] = 0;
    disc_rate_[0] = disc_rate_[1] = 0.0f;
    hint_agreed_[0] = hint_agreed_[1] = -1;
    hint_latch_for_ = ~0ull;
}

void GbaPpu::set_view_margins(uint32_t left, uint32_t right,
                              uint32_t top, uint32_t bottom) {
    // Geometry alone cannot authorize vertical content. The compositor also
    // requires authored providers; otherwise those rows stay black.
    const uint32_t next_left = left > kMaxExtraX ? kMaxExtraX : left;
    const uint32_t next_right = right > kMaxExtraX ? kMaxExtraX : right;
    const uint32_t next_top = top > kMaxExtraY ? kMaxExtraY : top;
    const uint32_t next_bottom = bottom > kMaxExtraY ? kMaxExtraY : bottom;
    if (next_left != extra_left_ || next_right != extra_right_ ||
        next_top != extra_top_ || next_bottom != extra_bottom_) {
        // A latched frame is laid out at the old stride. Force one fresh
        // render after a live resize rather than interpreting it at the new
        // dimensions. Timing state and guest memory remain untouched.
        has_latched_fb_ = false;
        // A new surface starts from its default split; the next composed
        // frame asks the per-frame placement provider again.
        frame_left_ = latched_left_ = rendered_left_ = next_left;
        frame_top_ = latched_top_ = rendered_top_ = next_top;
        origin_repull_ = false;
        // HUD captures of frames in progress were laid out for the old
        // surface. hud_shown_ (the frame on screen) is native-sized and kept:
        // the re-present at the new size lays it out again.
        hud_line_.active = false;
        hud_full_.active = false;
        latched_hud_ = false;
    }
    extra_left_ = next_left;
    extra_right_ = next_right;
    extra_top_ = next_top;
    extra_bottom_ = next_bottom;
}

// Per-frame native placement: the default split unless the game's provider
// answers. The answer is clamped so the native rect always lies inside the
// fixed surface (left + 240 <= render_width(), top + 160 <= render_height()).
void GbaPpu::resolve_view_origin(uint32_t* left, uint32_t* top) const {
    *left = extra_left_;
    *top = extra_top_;
    if (!view_expanded() || !g_ws_view_origin_provider) return;
    const int extra_x = static_cast<int>(extra_left_ + extra_right_);
    const int extra_y = static_cast<int>(extra_top_ + extra_bottom_);
    int l = static_cast<int>(extra_left_), t = static_cast<int>(extra_top_);
    if (!g_ws_view_origin_provider(static_cast<int>(extra_left_), static_cast<int>(extra_top_),
                                   extra_x, extra_y, &l, &t)) return;
    *left = static_cast<uint32_t>(l < 0 ? 0 : (l > extra_x ? extra_x : l));
    *top = static_cast<uint32_t>(t < 0 ? 0 : (t > extra_y ? extra_y : t));
}

GbaPpu::TickEvents GbaPpu::tick(uint32_t cycles, uint16_t vcount_compare) {
    // Advance by whole stretches of dots: nothing happens between two
    // boundaries (HBlank start, end of the line). The cycle_in_dot_
    // accumulator lets sub-dot ticks (less than 4 cycles) stash residue for
    // the next call.
    TickEvents ev{};
    cycle_in_dot_ += cycles;
    uint32_t dots = cycle_in_dot_ / kCyclesPerDot;
    cycle_in_dot_ %= kCyclesPerDot;
    while (dots != 0) {
        const bool was_visible = (dot_in_scanline_ < kDotsVisible);
        const uint32_t boundary = was_visible ? kDotsVisible : kDotsPerScanline;
        const uint32_t step = std::min<uint32_t>(dots, boundary - dot_in_scanline_);
        dot_in_scanline_ += step;
        dots -= step;
        if (was_visible && dot_in_scanline_ == kDotsVisible) {
            ev.hblank_started = true;
        }
        if (dot_in_scanline_ >= kDotsPerScanline) {
            dot_in_scanline_ = 0;
            bool was_in_visible_window = (scanline_ < kLinesVisible);
            ++scanline_;
            if (scanline_ >= kLinesTotal) {
                scanline_ = 0;
                ++frame_count_;
                ev.frame_completed = true;
            }
            vcount_ = static_cast<uint16_t>(scanline_);
            if (was_in_visible_window && scanline_ == kLinesVisible) {
                ev.vblank_started = true;
            }
            if (vcount_ == vcount_compare) {
                ev.vcount_matched = true;
            }
        }
    }
    return ev;
}

uint32_t GbaPpu::cycles_until_next_event() const {
    uint32_t target_dot = (dot_in_scanline_ < kDotsVisible)
        ? kDotsVisible
        : kDotsPerScanline;
    uint32_t cycles = (target_dot - dot_in_scanline_) * kCyclesPerDot;
    if (cycles > cycle_in_dot_) cycles -= cycle_in_dot_;
    else cycles = 1;
    return cycles ? cycles : 1;
}

// ─────────────────────────────────────────────────────────────────────
// Renderer (Phase 2.4)
// ─────────────────────────────────────────────────────────────────────
//
// Scope: enough to draw the GBA BIOS boot intro. The BIOS intro uses
// DISPCNT = 0x1002 (BG mode 2, OBJ enabled, all BGs disabled), so we
// only need OBJ (sprite) compositing for this milestone.
//
// References: GBATEK § "GBA OBJs - OAM", § "GBA Palettes",
//             § "GBA VRAM Character Data".

namespace {

// Sprite shape × size → (width, height) in pixels.
//   shape: 0=square, 1=horizontal, 2=vertical
//   size:  0..3
constexpr int kSpriteWH[3][4][2] = {
    // square
    {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
    // horizontal
    {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
    // vertical
    {{8, 16}, {8, 32}, {16, 32}, {32, 64}},
};

// Keep the descriptor bounded to the visible native PPU domain. This limits
// the trusted presentation input without imposing game-specific coordinates.
bool valid_foreign_obj_focus(const GbaForeignObjFocusTransform* focus) {
    return focus &&
           focus->abi_version == GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION &&
           focus->source_radius_x <= GbaPpu::kScreenWidth &&
           focus->source_radius_y <= GbaPpu::kScreenHeight &&
           (focus->source_obj_scale_q8_8 == 0 ||
            (focus->source_obj_scale_q8_8 >=
                 GBA_FOREIGN_OBJ_FOCUS_SCALE_MIN_Q8_8 &&
             focus->source_obj_scale_q8_8 <=
                 GBA_FOREIGN_OBJ_FOCUS_SCALE_MAX_Q8_8 &&
             (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0)) &&
           focus->reserved == 0 &&
           focus->hud_bg_layer_mask <= 0x0fu &&
           focus->hud_bg_map_rect_count <= GBA_FOREIGN_OBJ_FOCUS_MAX_HUD_BG_MAP_RECTS &&
           focus->hud_bg_reserved == 0 &&
           ((focus->hud_bg_map_rect_count == 0 &&
             focus->hud_bg_layer_mask == 0 &&
             focus->hud_bg_map_tile_x == 0 && focus->hud_bg_map_tile_y == 0 &&
             focus->hud_bg_map_tile_width == 0 &&
             focus->hud_bg_map_tile_height == 0 &&
             focus->hud_bg_output_x == 0 && focus->hud_bg_output_y == 0 &&
             focus->hud_bg_output_width == 0 &&
             focus->hud_bg_output_height == 0) ||
            (focus->hud_bg_map_rect_count == 1 &&
             focus->hud_bg_layer_mask != 0 &&
             focus->hud_bg_map_tile_width != 0 &&
             focus->hud_bg_map_tile_height != 0 &&
             focus->hud_bg_map_tile_x < 64 && focus->hud_bg_map_tile_y < 64 &&
             static_cast<unsigned>(focus->hud_bg_map_tile_x) +
                     focus->hud_bg_map_tile_width <= 64 &&
             static_cast<unsigned>(focus->hud_bg_map_tile_y) +
                     focus->hud_bg_map_tile_height <= 64 &&
             focus->hud_bg_output_width != 0 &&
             focus->hud_bg_output_height != 0 &&
             focus->hud_bg_output_x < GbaPpu::kScreenWidth &&
             focus->hud_bg_output_y < GbaPpu::kScreenHeight &&
             static_cast<unsigned>(focus->hud_bg_output_x) +
                     focus->hud_bg_output_width <= GbaPpu::kScreenWidth &&
             static_cast<unsigned>(focus->hud_bg_output_y) +
                     focus->hud_bg_output_height <= GbaPpu::kScreenHeight)) &&
           (focus->flags & ~(GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED |
                             GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY |
                             GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE |
                             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_LARGE_NEARBY |
                             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NEARBY_NONMATCHING |
                             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM)) == 0 &&
           ((focus->flags &
             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM) == 0 ||
            (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0) &&
           ((focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) == 0 ||
            (focus->source_obj_tile_count != 0 &&
             focus->source_obj_tile_base < 1024u &&
             static_cast<unsigned>(focus->source_obj_tile_base) +
                 static_cast<unsigned>(focus->source_obj_tile_count) <= 1024u &&
             (focus->source_aux_obj_tile_count == 0 ||
              (focus->source_aux_obj_tile_base < 1024u &&
               static_cast<unsigned>(focus->source_aux_obj_tile_base) +
                   static_cast<unsigned>(focus->source_aux_obj_tile_count) <= 1024u))));
}

// Keep the portal/effect input small enough to be independently reviewable
// and to bound all per-scanline pointer arithmetic. Pointer lifetime remains
// owned by the trusted publishing plugin, just as it does for the existing
// foreign background/focus descriptors.
bool valid_foreign_screen_overlay(const GbaForeignScreenOverlay* overlay) {
    return overlay &&
           overlay->abi_version == GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION &&
           overlay->pixels && overlay->alpha_q4 &&
           overlay->width != 0 && overlay->height != 0 &&
           overlay->width <= GBA_FOREIGN_SCREEN_OVERLAY_MAX_WIDTH &&
           overlay->height <= GBA_FOREIGN_SCREEN_OVERLAY_MAX_HEIGHT &&
           overlay->stride >= overlay->width &&
           overlay->stride <= GBA_FOREIGN_SCREEN_OVERLAY_MAX_WIDTH &&
           overlay->reserved16 == 0 && overlay->reserved32 == 0;
}

bool focus_contains(const GbaForeignObjFocusTransform& focus, int x, int y) {
    const int min_x = static_cast<int>(focus.source_link_feet_x) -
                      static_cast<int>(focus.source_radius_x);
    const int max_x = static_cast<int>(focus.source_link_feet_x) +
                      static_cast<int>(focus.source_radius_x);
    const int min_y = static_cast<int>(focus.source_link_feet_y) -
                      static_cast<int>(focus.source_radius_y);
    const int max_y = static_cast<int>(focus.source_link_feet_y) +
                      static_cast<int>(focus.source_radius_y);
    return x >= min_x && x <= max_x && y >= min_y && y <= max_y;
}

bool foreign_hud_bg_map_contains(const GbaForeignObjFocusTransform* focus,
                                 uint32_t layer, uint32_t tile_x,
                                 uint32_t tile_y, uint32_t output_x,
                                 uint32_t output_y) {
    return valid_foreign_obj_focus(focus) &&
           focus->hud_bg_map_rect_count != 0 && layer < 4 &&
           (focus->hud_bg_layer_mask & (1u << layer)) != 0 &&
           tile_x >= focus->hud_bg_map_tile_x &&
           tile_y >= focus->hud_bg_map_tile_y &&
           tile_x < static_cast<uint32_t>(focus->hud_bg_map_tile_x) +
                        focus->hud_bg_map_tile_width &&
           tile_y < static_cast<uint32_t>(focus->hud_bg_map_tile_y) +
                        focus->hud_bg_map_tile_height &&
           output_x >= focus->hud_bg_output_x &&
           output_y >= focus->hud_bg_output_y &&
           output_x < static_cast<uint32_t>(focus->hud_bg_output_x) +
                          focus->hud_bg_output_width &&
           output_y < static_cast<uint32_t>(focus->hud_bg_output_y) +
                          focus->hud_bg_output_height;
}

// Presentation-only translation. It reads a trusted immutable descriptor and
// operates on decoded local coordinates; guest OAM and memory stay untouched.
enum class ForeignObjFocusAction { kKeep, kTranslate, kSuppress };

struct ForeignObjFocusResult {
    ForeignObjFocusAction action = ForeignObjFocusAction::kKeep;
    int scale_q8_8 = GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8;
};

int round_scaled_offset(int offset, int scale_q8_8) {
    const int scaled = offset * scale_q8_8;
    return scaled >= 0 ?
        (scaled + GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8 / 2) /
            GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8 :
        -((-scaled + GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8 / 2) /
          GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8);
}

int scaled_extent(int extent, int scale_q8_8) {
    const int scaled = (extent * scale_q8_8 +
                        static_cast<int>(GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8) / 2) /
                       static_cast<int>(GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8);
    return std::max(1, scaled);
}

int nearest_source_pixel(int destination_pixel, int source_extent,
                         int destination_extent) {
    // Map pixel centers, rather than tile origins, so a nearest-neighbor
    // downscale retains both edges of an 8x8 source tile.
    return ((destination_pixel * 2 + 1) * source_extent) /
           (destination_extent * 2);
}

ForeignObjFocusResult apply_foreign_obj_focus(int* sx, int* sy, int width,
                                              int height, uint32_t tile_num,
                                              bool scale_non_affine,
                                              uint32_t oam_index) {
    const GbaForeignObjFocusTransform* focus =
        foreign_presentation_internal::obj_focus();
    if (!sx || !sy || width <= 0 || height <= 0 ||
        !valid_foreign_obj_focus(focus)) {
        return {};
    }
    const bool origin_matches = focus_contains(*focus, *sx, *sy);
    const bool center_matches =
        focus_contains(*focus, *sx + width / 2, *sy + height / 2);
    const bool in_main_range =
        tile_num >= focus->source_obj_tile_base &&
        tile_num < static_cast<uint32_t>(focus->source_obj_tile_base) +
                       focus->source_obj_tile_count;
    const bool in_aux_range = focus->source_aux_obj_tile_count != 0 &&
        tile_num >= focus->source_aux_obj_tile_base &&
        tile_num < static_cast<uint32_t>(focus->source_aux_obj_tile_base) +
                       focus->source_aux_obj_tile_count;
    const bool tile_matches =
        (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) == 0 ||
        in_main_range || in_aux_range;
    if (!tile_matches) {
        if ((focus->flags &
             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM) != 0) {
            // The plugin's exact bit is derived from current gHUD metadata and
            // this OAM entry, so a playfield OBJ cannot survive by sharing a
            // broad native priority class with a heart or button glyph.
            const bool is_hud = oam_index < 64u
                ? (focus->hud_oam_mask_lo & (UINT64_C(1) << oam_index)) != 0
                : (focus->hud_oam_mask_hi & (UINT64_C(1) << (oam_index - 64u))) != 0;
            if (is_hud) return {};
            return {ForeignObjFocusAction::kSuppress};
        }
        const bool nearby = origin_matches || center_matches;
        const bool suppress_any =
            (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NEARBY_NONMATCHING) != 0;
        const bool suppress_large =
            (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_LARGE_NEARBY) != 0 &&
            (width >= 32 || height >= 32);
        if (nearby && (suppress_any || suppress_large)) {
            return {ForeignObjFocusAction::kSuppress};
        }
        return {};
    }
    if (!origin_matches &&
        ((focus->flags & GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY) != 0 ||
         !center_matches)) {
        return {};
    }
    // Scaling needs the same explicit, bounded source allocation that selects
    // Link's composite body/shadow. A geometry-only focus may translate but
    // cannot accidentally resample a nearby guest OBJ.
    const bool has_bounded_source_tiles =
        (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0;
    const int scale_q8_8 =
        scale_non_affine && has_bounded_source_tiles &&
            focus->source_obj_scale_q8_8 != 0 ?
        focus->source_obj_scale_q8_8 : GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8;
    *sx = static_cast<int>(focus->destination_link_feet_x) +
        round_scaled_offset(*sx - static_cast<int>(focus->source_link_feet_x),
                            scale_q8_8);
    *sy = static_cast<int>(focus->destination_link_feet_y) +
        round_scaled_offset(*sy - static_cast<int>(focus->source_link_feet_y),
                            scale_q8_8);
    return {ForeignObjFocusAction::kTranslate, scale_q8_8};
}

// Convert 16-bit GBA color (0BBBBBGGGGGRRRRR) to 24-bit RGB888.
inline void to_rgb888(uint16_t c, uint8_t* out) {
    // 5 → 8 bit expansion: ((v << 3) | (v >> 2)) gives full-range 0..255.
    uint8_t r = (c >>  0) & 0x1F;
    uint8_t g = (c >>  5) & 0x1F;
    uint8_t b = (c >> 10) & 0x1F;
    out[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
    out[1] = static_cast<uint8_t>((g << 3) | (g >> 2));
    out[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
}

inline uint16_t blend_alpha_gba555(uint16_t top,
                                   uint16_t bottom,
                                   uint32_t eva,
                                   uint32_t evb) {
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    const uint32_t tr = top & 31u;
    const uint32_t tg = ((top >> 4) & 62u) | (top >> 15);
    const uint32_t tb = (top >> 10) & 31u;
    const uint32_t br = bottom & 31u;
    const uint32_t bg = ((bottom >> 4) & 62u) | (bottom >> 15);
    const uint32_t bb = (bottom >> 10) & 31u;

    // The GBA blends in its native color domain, rounds to nearest (+8 before
    // the 4-bit division), and carries a sixth green precision bit in palette
    // bit 15. Only after blending is green reduced to the displayed 5 bits.
    // Doing this on already-expanded RGB888 values produces subtly wrong colors.
    const uint32_t r = std::min(31u, (tr * eva + br * evb + 8u) >> 4);
    const uint32_t g6 = std::min(63u, (tg * eva + bg * evb + 8u) >> 4);
    const uint32_t b = std::min(31u, (tb * eva + bb * evb + 8u) >> 4);
    return static_cast<uint16_t>((b << 10) | ((g6 >> 1) << 5) | r);
}

inline uint16_t brighten_gba555(uint16_t color, uint32_t evy) {
    if (evy > 16) evy = 16;
    uint32_t r = color & 31u;
    uint32_t g6 = ((color >> 4) & 62u) | (color >> 15);
    uint32_t b = (color >> 10) & 31u;
    r += ((31u - r) * evy + 8u) >> 4;
    g6 += ((63u - g6) * evy + 8u) >> 4;
    b += ((31u - b) * evy + 8u) >> 4;
    return static_cast<uint16_t>((b << 10) | ((g6 >> 1) << 5) | r);
}

inline uint16_t darken_gba555(uint16_t color, uint32_t evy) {
    if (evy > 16) evy = 16;
    uint32_t r = color & 31u;
    uint32_t g6 = ((color >> 4) & 62u) | (color >> 15);
    uint32_t b = (color >> 10) & 31u;
    // Hardware rounds the subtractive term with +7 rather than +8.
    r -= (r * evy + 7u) >> 4;
    g6 -= (g6 * evy + 7u) >> 4;
    b -= (b * evy + 7u) >> 4;
    return static_cast<uint16_t>((b << 10) | ((g6 >> 1) << 5) | r);
}

inline uint16_t load_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

}  // namespace

// Read a signed 16-bit Q8.8 affine parameter from IO.
static inline int32_t read_s16(const uint8_t* io, uint32_t off) {
    int16_t v = static_cast<int16_t>(
        io[off] | (io[off + 1] << 8));
    return static_cast<int32_t>(v);
}

// Read a signed 28-bit Q19.8 reference coord from IO (BGxX/BGxY).
// Bits 27..0 are the value; the field is sign-extended from bit 27.
static inline int32_t read_s28_ref(const uint8_t* io, uint32_t off) {
    uint32_t v = static_cast<uint32_t>(io[off]) |
                 (static_cast<uint32_t>(io[off + 1]) <<  8) |
                 (static_cast<uint32_t>(io[off + 2]) << 16) |
                 (static_cast<uint32_t>(io[off + 3]) << 24);
    v &= 0x0FFFFFFFu;
    if (v & 0x08000000u) v |= 0xF0000000u;
    return static_cast<int32_t>(v);
}

static inline void write_s28_ref(uint8_t* io, uint32_t off, int32_t value) {
    const uint32_t v = static_cast<uint32_t>(value) & 0x0FFFFFFFu;
    io[off + 0] = static_cast<uint8_t>(v);
    io[off + 1] = static_cast<uint8_t>(v >> 8);
    io[off + 2] = static_cast<uint8_t>(v >> 16);
    io[off + 3] = static_cast<uint8_t>(v >> 24);
}

namespace {

bool obj_texel_opaque(const uint8_t* vram,
                      uint32_t obj_tile_base,
                      bool obj_1d_mapping,
                      uint32_t tile_num,
                      int tiles_w,
                      bool color256,
                      int tex_x,
                      int tex_y) {
    int tile_x_in_sprite = tex_x >> 3;
    int tile_y_in_sprite = tex_y >> 3;
    int px_in_tile       = tex_x & 7;
    int py_in_tile       = tex_y & 7;

    uint32_t this_tile;
    if (obj_1d_mapping) {
        this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                (color256 ? 2u : 1u);
    } else {
        this_tile = tile_num + (tile_y_in_sprite * 32u) +
                    tile_x_in_sprite * (color256 ? 2u : 1u);
    }
    uint32_t tile_off = obj_tile_base + this_tile * 32u;
    if (color256) {
        uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
        if (off + 1 > 96u * 1024u) return false;
        return vram[off] != 0;
    }
    uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
    if (off + 1 > 96u * 1024u) return false;
    uint8_t b = vram[off];
    uint8_t pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
    return pal_index != 0;
}

void mark_obj_window_scanline(bool* mask,
                              uint32_t y,
                              uint16_t dispcnt,
                              const uint8_t* vram,
                              const uint8_t* oam,
                              uint32_t kScreenWidth,
                              uint32_t kScreenHeight) {
    if (y >= kScreenHeight) return;
    if ((dispcnt & 0x8000u) == 0) return;

    uint32_t bg_mode = dispcnt & 0x07u;
    constexpr uint32_t obj_tile_base = 0x10000u;
    bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;

    for (int idx = 127; idx >= 0; --idx) {
        const uint8_t* entry = oam + idx * 8;
        uint16_t attr0 = load_u16_le(&entry[0]);
        uint16_t attr1 = load_u16_le(&entry[2]);
        uint16_t attr2 = load_u16_le(&entry[4]);

        bool rot_scale = (attr0 & 0x0100u) != 0;
        bool disable_or_double = (attr0 & 0x0200u) != 0;
        if (!rot_scale && disable_or_double) continue;
        uint32_t obj_mode = (attr0 >> 10) & 0x3u;
        if (obj_mode != 2) continue;

        uint32_t shape = (attr0 >> 14) & 0x3u;
        if (shape >= 3) continue;
        uint32_t size  = (attr1 >> 14) & 0x3u;
        int sw = kSpriteWH[shape][size][0];
        int sh = kSpriteWH[shape][size][1];

        int sy = static_cast<int>(attr0 & 0xFFu);
        int sx = static_cast<int>(attr1 & 0x1FFu);
        if (sy >= 160) sy -= 256;
        if (sx & 0x100) sx -= 0x200;

        bool color256 = (attr0 & 0x2000u) != 0;
        uint32_t tile_num = attr2 & 0x3FFu;
        // Bitmap BGs consume the lower half of OBJ VRAM. Hardware preserves
        // the normal tile-number origin and ignores tiles 0..511 rather than
        // rebasing tile 0 to 0x14000.
        if (bg_mode >= 3 && tile_num < 512u) continue;
        int tiles_w = sw / 8;
        int tiles_h = sh / 8;

        if (rot_scale) {
            int bw = disable_or_double ? sw * 2 : sw;
            int bh = disable_or_double ? sh * 2 : sh;
            int j = static_cast<int>(y) - sy;
            if (j < 0 || j >= bh) continue;

            int affine_group = (attr1 >> 9) & 0x1Fu;
            const uint8_t* ag = oam + affine_group * 0x20u;
            int32_t pa = read_s16(ag, 0x06);
            int32_t pb = read_s16(ag, 0x0E);
            int32_t pc = read_s16(ag, 0x16);
            int32_t pd = read_s16(ag, 0x1E);

            int half_bw = bw >> 1;
            int half_bh = bh >> 1;
            int half_sw = sw >> 1;
            int half_sh = sh >> 1;
            int dy = j - half_bh;
            for (int i = 0; i < bw; ++i) {
                int screen_x = sx + i;
                if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                int dx = i - half_bw;
                int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                if (tex_x < 0 || tex_x >= sw) continue;
                if (tex_y < 0 || tex_y >= sh) continue;
                if (obj_texel_opaque(vram, obj_tile_base, obj_1d_mapping,
                                     tile_num, tiles_w, color256,
                                     tex_x, tex_y)) {
                    mask[screen_x] = true;
                }
            }
            continue;
        }

        int line = static_cast<int>(y) - sy;
        if (line < 0 || line >= sh) continue;
        bool hflip = (attr1 & 0x1000u) != 0;
        bool vflip = (attr1 & 0x2000u) != 0;
        int ty = line >> 3;
        int py = line & 7;
        int src_ty = vflip ? (tiles_h - 1 - ty) : ty;
        int src_py = vflip ? (7 - py) : py;
        for (int tx = 0; tx < tiles_w; ++tx) {
            int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
            for (int px = 0; px < 8; ++px) {
                int screen_x = sx + tx * 8 + px;
                if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                int src_px = hflip ? (7 - px) : px;
                int tex_x = src_tx * 8 + src_px;
                int tex_y = src_ty * 8 + src_py;
                if (obj_texel_opaque(vram, obj_tile_base, obj_1d_mapping,
                                     tile_num, tiles_w, color256,
                                     tex_x, tex_y)) {
                    mask[screen_x] = true;
                }
            }
        }
    }
}

void render_scanline_internal(uint8_t* rgb,
                              uint32_t y,
                              uint16_t dispcnt,
                              const uint8_t* io,
                              const uint8_t* vram,
                              const uint8_t* oam,
                              const uint8_t* pal,
                              uint32_t kScreenWidth,
                              uint32_t kScreenHeight) {
    if (y >= kScreenHeight) return;

    uint8_t* row = rgb + y * kScreenWidth * 3;
    if (dispcnt & 0x0080u) {
        std::memset(row, 0xFF, kScreenWidth * 3);
        return;
    }

    struct PixelCandidate {
        uint8_t rgb[3] = {0, 0, 0};
        uint16_t color = 0;
        int key = 0x7FFFFFFF;
        uint8_t layer = 5;
        bool target1 = false;
        bool target2 = false;
        bool valid = false;
    };

    // ── Windows (GBATEK "LCD I/O Windows") ──────────────────────────────
    // window_control(x) returns the 6-bit per-pixel mask (BG0-3, OBJ, and bit5
    // = color-special-effect enable) chosen by region, priority WIN0 > WIN1 >
    // OBJ-window > outside. WIN0/WIN1 are COORDINATE windows: WINnH gives
    // [X1,X2), WINnV gives [Y1,Y2). The per-scanline WIN0H the game rewrites
    // each line is what carves the circular IRIS used by room transitions — it
    // blanks everything outside the circle to the backdrop, hiding the room's
    // VRAM/palette reload (MC-HP-003). With no window enabled, every layer is on.
    const bool win0_en   = (dispcnt & 0x2000u) != 0;
    const bool win1_en   = (dispcnt & 0x4000u) != 0;
    const bool objwin_en = (dispcnt & 0x8000u) != 0;
    const bool any_window = win0_en || win1_en || objwin_en;
    uint16_t winin  = static_cast<uint16_t>(io[0x48] | (io[0x49] << 8));
    uint16_t winout = static_cast<uint16_t>(io[0x4A] | (io[0x4B] << 8));
    // y within WINnV [Y1,Y2)? GBATEK: Y2>height or Y1>Y2 → Y2=height.
    auto win_v_row = [&](uint32_t vreg) -> bool {
        uint32_t v  = static_cast<uint32_t>(io[vreg] | (io[vreg + 1] << 8));
        uint32_t y1 = (v >> 8) & 0xFFu, y2 = v & 0xFFu;
        if (y2 > kScreenHeight || y1 > y2) y2 = kScreenHeight;
        return y >= y1 && y < y2;
    };
    // x within WINnH [X1,X2)? GBATEK: X2>width or X1>X2 → X2=width.
    auto win_h_in = [&](uint32_t hreg, uint32_t x) -> bool {
        uint32_t h  = static_cast<uint32_t>(io[hreg] | (io[hreg + 1] << 8));
        uint32_t x1 = (h >> 8) & 0xFFu, x2 = h & 0xFFu;
        if (x2 > kScreenWidth || x1 > x2) x2 = kScreenWidth;
        return x >= x1 && x < x2;
    };
    const bool win0_row = win0_en && win_v_row(0x44);
    const bool win1_row = win1_en && win_v_row(0x46);
    bool obj_window_storage[GbaPpu::kScreenWidth] = {};
    bool* obj_window_mask = nullptr;
    if (objwin_en) {
        mark_obj_window_scanline(obj_window_storage, y, dispcnt, vram, oam,
                                 kScreenWidth, kScreenHeight);
        obj_window_mask = obj_window_storage;
    }
    auto window_control = [&](uint32_t x) -> uint16_t {
        if (!any_window) return 0x3Fu;
        if (win0_row && win_h_in(0x40, x)) return winin & 0x3Fu;
        if (win1_row && win_h_in(0x42, x)) return (winin >> 8) & 0x3Fu;
        if (obj_window_mask && obj_window_mask[x])
            return static_cast<uint16_t>((winout >> 8) & 0x3Fu);
        return static_cast<uint16_t>(winout & 0x3Fu);
    };
    auto layer_enabled = [&](uint32_t x, uint32_t layer_bit) -> bool {
        return (window_control(x) & (1u << layer_bit)) != 0;
    };
    auto blend_enabled = [&](uint32_t x) -> bool {
        return (window_control(x) & (1u << 5)) != 0;
    };

    uint16_t bldcnt = static_cast<uint16_t>(io[0x50] | (io[0x51] << 8));
    uint16_t bldalpha = static_cast<uint16_t>(io[0x52] | (io[0x53] << 8));
    uint32_t first_targets = bldcnt & 0x3Fu;
    uint32_t second_targets = (bldcnt >> 8) & 0x3Fu;
    uint32_t effect = (bldcnt >> 6) & 0x3u;

    PixelCandidate top[GbaPpu::kScreenWidth];
    PixelCandidate second[GbaPpu::kScreenWidth];
    // This is deliberately a per-layer candidate, not a copy of `top`: a
    // room BG with higher priority may cover the HUD's BG0 cells. Capturing
    // only the explicitly declared source map cells keeps that room terrain
    // out of the foreign frame.
    PixelCandidate foreign_hud_bg[GbaPpu::kScreenWidth] = {};
    const GbaForeignObjFocusTransform* foreign_focus =
        foreign_presentation_internal::obj_focus();
    const uint16_t backdrop_color = load_u16_le(&pal[0]);
    uint8_t backdrop_rgb[3];
    to_rgb888(backdrop_color, backdrop_rgb);
    for (uint32_t x = 0; x < kScreenWidth; ++x) {
        top[x].rgb[0] = backdrop_rgb[0];
        top[x].rgb[1] = backdrop_rgb[1];
        top[x].rgb[2] = backdrop_rgb[2];
        top[x].color = backdrop_color;
        top[x].key = 0x70000000;
        top[x].layer = 5;
        top[x].target1 = blend_enabled(x) && ((first_targets & (1u << 5)) != 0);
        top[x].target2 = (second_targets & (1u << 5)) != 0;
        top[x].valid = true;
    }
    auto submit = [&](uint32_t x,
                      uint16_t color,
                      int key,
                      uint8_t layer,
                      bool target1,
                      bool target2) {
        PixelCandidate cand;
        cand.color = color;
        to_rgb888(color, cand.rgb);
        cand.key = key;
        cand.layer = layer;
        cand.target1 = target1;
        cand.target2 = target2;
        cand.valid = true;
        if (key < top[x].key) {
            second[x] = top[x];
            top[x] = cand;
        } else if (key < second[x].key) {
            second[x] = cand;
        }
    };

    uint32_t bg_mode = dispcnt & 0x07u;
    auto render_regular_bg = [&](uint32_t layer,
                                 uint32_t cnt_off,
                                 uint32_t scroll_off) {
        if ((dispcnt & (0x0100u << layer)) == 0) return;

        uint16_t bgcnt = static_cast<uint16_t>(
            io[cnt_off] | (io[cnt_off + 1] << 8));
        uint32_t char_base = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool color256 = (bgcnt & 0x0080u) != 0;
        uint32_t size_code = (bgcnt >> 14) & 0x3u;
        uint32_t bg_priority = bgcnt & 0x3u;
        uint32_t hofs = static_cast<uint16_t>(
            io[scroll_off] | (io[scroll_off + 1] << 8)) & 0x01FFu;
        uint32_t vofs = static_cast<uint16_t>(
            io[scroll_off + 2] | (io[scroll_off + 3] << 8)) & 0x01FFu;

        uint32_t width_tiles = (size_code & 1u) ? 64u : 32u;
        uint32_t height_tiles = (size_code & 2u) ? 64u : 32u;
        uint32_t width_px = width_tiles * 8u;
        uint32_t height_px = height_tiles * 8u;
        uint32_t block_cols = width_tiles / 32u;

        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            if (!layer_enabled(x, layer)) continue;
            uint32_t tex_x = (x + hofs) & (width_px - 1u);
            uint32_t tex_y = (y + vofs) & (height_px - 1u);
            uint32_t tile_x = tex_x >> 3;
            uint32_t tile_y = tex_y >> 3;
            uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
            uint32_t map_off = screen_base + block * 0x800u +
                ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u;
            if (map_off + 1 >= 96u * 1024u) continue;

            uint16_t entry = load_u16_le(&vram[map_off]);
            uint32_t tile_num = entry & 0x03FFu;
            bool hflip = (entry & 0x0400u) != 0;
            bool vflip = (entry & 0x0800u) != 0;
            uint32_t palette_bank = (entry >> 12) & 0x0Fu;
            uint32_t px = tex_x & 7u;
            uint32_t py = tex_y & 7u;
            if (hflip) px = 7u - px;
            if (vflip) py = 7u - py;

            uint8_t pal_idx = 0;
            if (color256) {
                uint32_t tile_addr = char_base + tile_num * 64u + py * 8u + px;
                if (tile_addr >= 96u * 1024u) continue;
                pal_idx = vram[tile_addr];
            } else {
                uint32_t tile_addr = char_base + tile_num * 32u +
                    py * 4u + (px >> 1);
                if (tile_addr >= 96u * 1024u) continue;
                uint8_t packed = vram[tile_addr];
                pal_idx = (px & 1u) ? (packed >> 4) : (packed & 0x0Fu);
                pal_idx = static_cast<uint8_t>(
                    pal_idx | static_cast<uint8_t>(palette_bank << 4));
            }
            if ((pal_idx & (color256 ? 0xFFu : 0x0Fu)) == 0) continue;

            const uint16_t color = load_u16_le(&pal[pal_idx * 2]);
            if (foreign_hud_bg_map_contains(foreign_focus, layer, tile_x,
                                            tile_y, x, y)) {
                PixelCandidate& hud = foreign_hud_bg[x];
                hud.color = color;
                to_rgb888(color, hud.rgb);
                hud.key = static_cast<int>(bg_priority * 256u + 128u + layer);
                hud.layer = static_cast<uint8_t>(layer);
                hud.target1 = blend_enabled(x) &&
                    ((first_targets & (1u << layer)) != 0);
                hud.target2 = (second_targets & (1u << layer)) != 0;
                hud.valid = true;
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256u + 128u + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };

    auto render_affine_bg = [&](uint32_t layer,
                                uint32_t cnt_off,
                                uint32_t param_off) {
        if ((dispcnt & (0x0100u << layer)) == 0) return;

        uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] |
                                               (io[cnt_off + 1] << 8));
        uint32_t char_base   = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool wrap            = (bgcnt & 0x2000u) != 0;
        uint32_t size_code   = (bgcnt >> 14) & 0x3u;
        int bg_pixels = 128 << size_code;
        int bg_tiles  = bg_pixels / 8;
        int bg_priority = static_cast<int>(bgcnt & 0x3u);

        int32_t pa = read_s16(io, param_off + 0x00);
        int32_t pb = read_s16(io, param_off + 0x02);
        int32_t pc = read_s16(io, param_off + 0x04);
        int32_t pd = read_s16(io, param_off + 0x06);
        int32_t refx = read_s28_ref(io, param_off + 0x08);
        int32_t refy = read_s28_ref(io, param_off + 0x0C);
        int32_t xt = refx + static_cast<int32_t>(y) * pb;
        int32_t yt = refy + static_cast<int32_t>(y) * pd;
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            int32_t tex_x = xt >> 8;
            int32_t tex_y = yt >> 8;
            xt += pa;
            yt += pc;
            if (!layer_enabled(x, layer)) continue;
            if (wrap) {
                tex_x &= (bg_pixels - 1);
                tex_y &= (bg_pixels - 1);
            } else if (tex_x < 0 || tex_x >= bg_pixels ||
                       tex_y < 0 || tex_y >= bg_pixels) {
                continue;
            }
            uint32_t map_off = screen_base + (tex_y >> 3) * bg_tiles + (tex_x >> 3);
            if (map_off >= 96u * 1024u) continue;
            uint8_t tile_index = vram[map_off];
            uint32_t tile_addr = char_base + tile_index * 64u +
                                 (tex_y & 7) * 8 + (tex_x & 7);
            if (tile_addr >= 96u * 1024u) continue;
            uint8_t pal_idx = vram[tile_addr];
            if (pal_idx == 0) continue;
            const uint16_t color = load_u16_le(&pal[pal_idx * 2]);
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };

    // ── Bitmap BG modes 3/4/5 (GBATEK "LCD VRAM Bitmap BG Modes") ───────
    // All three present a single framebuffer through BG2's affine transform,
    // so the sampling loop mirrors render_affine_bg above:
    //   Mode 3  240x160, 16bpp BGR555 direct colour, one frame at 0x00000.
    //   Mode 4  240x160, 8bpp palette indices; frame 0 at 0x00000 and
    //           frame 1 at 0x0A000, selected by DISPCNT bit 4.
    //   Mode 5  160x128, 16bpp direct colour, same two frame bases.
    //
    // Transparency: mode 4 is palette-indexed, so index 0 is transparent
    // exactly like the tiled layers. Modes 3/5 are direct colour and have no
    // transparent index, so every in-bounds texel is opaque. Texels outside
    // the bitmap stay transparent and show the backdrop — that is what
    // letterboxes mode 5's 160x128 image inside the 240x160 screen.
    //
    // BG2CNT bit13 (display-area overflow / wraparound) is defined for the
    // TILED affine BGs; a bitmap is not a power-of-two tile map, so an
    // out-of-range texel here is transparent rather than wrapped.
    auto render_bitmap_bg = [&]() {
        if ((dispcnt & 0x0400u) == 0) return;   // DISPCNT bit10 = BG2 enable
        constexpr uint32_t layer = 2;
        uint16_t bgcnt = static_cast<uint16_t>(io[0x0C] | (io[0x0D] << 8));
        int bg_priority = static_cast<int>(bgcnt & 0x3u);

        const bool     direct = (bg_mode != 4);
        const int      bmp_w  = (bg_mode == 5) ? 160 : 240;
        const int      bmp_h  = (bg_mode == 5) ? 128 : 160;
        const uint32_t bpp    = direct ? 2u : 1u;
        const uint32_t frame_base =
            (bg_mode != 3 && (dispcnt & 0x0010u) != 0) ? 0xA000u : 0x0000u;

        int32_t pa   = read_s16(io, 0x20);
        int32_t pb   = read_s16(io, 0x22);
        int32_t pc   = read_s16(io, 0x24);
        int32_t pd   = read_s16(io, 0x26);
        int32_t refx = read_s28_ref(io, 0x28);
        int32_t refy = read_s28_ref(io, 0x2C);
        int32_t xt = refx + static_cast<int32_t>(y) * pb;
        int32_t yt = refy + static_cast<int32_t>(y) * pd;
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            int32_t tex_x = xt >> 8;
            int32_t tex_y = yt >> 8;
            xt += pa;
            yt += pc;
            if (!layer_enabled(x, layer)) continue;
            if (tex_x < 0 || tex_x >= bmp_w || tex_y < 0 || tex_y >= bmp_h)
                continue;
            const uint32_t off = frame_base +
                (static_cast<uint32_t>(tex_y) * static_cast<uint32_t>(bmp_w) +
                 static_cast<uint32_t>(tex_x)) * bpp;
            if (off + bpp > 96u * 1024u) continue;
            uint16_t color;
            if (direct) {
                color = load_u16_le(&vram[off]);
            } else {
                uint8_t pal_idx = vram[off];
                if (pal_idx == 0) continue;
                color = load_u16_le(&pal[pal_idx * 2]);
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };

    if (bg_mode == 0) {
        render_regular_bg(3, 0x0E, 0x1C);
        render_regular_bg(2, 0x0C, 0x18);
        render_regular_bg(1, 0x0A, 0x14);
        render_regular_bg(0, 0x08, 0x10);
    } else if (bg_mode == 1) {
        render_affine_bg(2, 0x0C, 0x20);
        render_regular_bg(1, 0x0A, 0x14);
        render_regular_bg(0, 0x08, 0x10);
    } else if (bg_mode == 2) {
        render_affine_bg(3, 0x0E, 0x30);
        render_affine_bg(2, 0x0C, 0x20);
    } else if (bg_mode <= 5) {
        // Modes 6/7 are prohibited (GBATEK); leave them backdrop-only.
        render_bitmap_bg();
    }

    // A bounded host-owned overlay is intentionally a native-world-only
    // presentation layer. It is composed after every guest BG candidate has
    // resolved but before the normal guest OBJ pass, so Link/HUD objects remain
    // in front without any guest OAM/VRAM writes. It retains the synthetic
    // BG2 identity for native WIN0/WIN1/OBJ-window and color-effect routing,
    // so room-authored masks and fades still apply. A full foreign background
    // is authoritative and therefore suppresses this overlay automatically.
    if (foreign_presentation_internal::background() == nullptr) {
        if (const auto* overlay = foreign_presentation_internal::screen_overlay();
            valid_foreign_screen_overlay(overlay)) {
            const int left = overlay->x;
            const int top_y = overlay->y;
            for (unsigned oy = 0; oy < overlay->height; ++oy) {
                const int screen_y = top_y + static_cast<int>(oy);
                if (screen_y != static_cast<int>(y)) continue;
                for (unsigned ox = 0; ox < overlay->width; ++ox) {
                    const int screen_x = left + static_cast<int>(ox);
                    if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth))
                        continue;
                    const unsigned x = static_cast<unsigned>(screen_x);
                    // This is a native presentation layer, not a window
                    // bypass. Honor the current BG2 mask at the output pixel.
                    if (!layer_enabled(x, 2)) continue;
                    const std::size_t source =
                        static_cast<std::size_t>(oy) * overlay->stride + ox;
                    const std::uint8_t alpha = overlay->alpha_q4[source];
                    // A mutable/corrupt descriptor must fail closed at the
                    // texel boundary as well as at publish time.
                    if (alpha == 0 || alpha > 16) continue;
                    const PixelCandidate old_top = top[x];
                    PixelCandidate cand;
                    cand.color = blend_alpha_gba555(overlay->pixels[source],
                                                     old_top.color, alpha,
                                                     16u - alpha);
                    to_rgb888(cand.color, cand.rgb);
                    // Same synthetic BG2 identity as a full foreign frame;
                    // regular guest OBJ keys are always in front of 0x10000.
                    cand.key = 0x10000;
                    cand.layer = 2;
                    cand.target1 = blend_enabled(x) &&
                        ((first_targets & (1u << 2)) != 0);
                    cand.target2 = (second_targets & (1u << 2)) != 0;
                    cand.valid = true;
                    top[x] = cand;
                    second[x] = old_top;
                }
            }
        }
    }

    // The foreign background is consumed as immutable data, never through a
    // mod callback.  It replaces all native guest BG/backdrop candidates at
    // the last safe point before OBJ composition.  A deliberately back-most
    // key keeps every guest OBJ visible while preserving authentic OBJ order,
    // OBJ-window masking, and the normal BLDCNT effects pipeline.  Treat it
    // as BG2 for color-effect target bits so authored fades still apply.
    // Unlike a guest BG2, a committed foreign frame is intentionally opaque
    // to native BG/window state: keeping a room-authored window mask here
    // leaked screen-fixed house/door tiles over later foreign rooms. Guest
    // OBJ composition (including the focused Link OBJ) still happens below.
    if (const uint16_t* foreign = foreign_presentation_internal::background()) {
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            if (foreign_hud_bg[x].valid) {
                top[x] = foreign_hud_bg[x];
                second[x] = PixelCandidate{};
                continue;
            }
            PixelCandidate cand;
            cand.color = foreign[y * GbaPpu::kScreenWidth + x];
            to_rgb888(cand.color, cand.rgb);
            cand.key = 0x10000;
            cand.layer = 2;
            cand.target1 = blend_enabled(x) &&
                ((first_targets & (1u << 2)) != 0);
            cand.target2 = (second_targets & (1u << 2)) != 0;
            cand.valid = true;
            top[x] = cand;
            second[x] = PixelCandidate{};
        }
    }

    if (dispcnt & 0x1000u) {
        constexpr uint32_t obj_tile_base = 0x10000u;
        bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;
        const uint8_t* obj_pal = pal + 0x200;
        for (int idx = 127; idx >= 0; --idx) {
            const uint8_t* entry = oam + idx * 8;
            uint16_t attr0 = load_u16_le(&entry[0]);
            uint16_t attr1 = load_u16_le(&entry[2]);
            uint16_t attr2 = load_u16_le(&entry[4]);
            bool rot_scale = (attr0 & 0x0100u) != 0;
            bool disable_or_double = (attr0 & 0x0200u) != 0;
            if (!rot_scale && disable_or_double) continue;
            uint32_t obj_mode = (attr0 >> 10) & 0x3u;
            if (obj_mode == 2 || obj_mode == 3) continue;
            uint32_t shape = (attr0 >> 14) & 0x3u;
            if (shape >= 3) continue;
            uint32_t size  = (attr1 >> 14) & 0x3u;
            int sw = kSpriteWH[shape][size][0];
            int sh = kSpriteWH[shape][size][1];
            int sy = static_cast<int>(attr0 & 0xFFu);
            int sx = static_cast<int>(attr1 & 0x1FFu);
            if (sy >= 160) sy -= 256;
            if (sx & 0x100) sx -= 0x200;
            bool color256 = (attr0 & 0x2000u) != 0;
            uint32_t tile_num = attr2 & 0x3FFu;
            if (bg_mode >= 3 && tile_num < 512u) continue;
            uint32_t palette_bank = (attr2 >> 12) & 0xFu;
            int tiles_w = sw / 8;
            int tiles_h = sh / 8;
            int priority = static_cast<int>((attr2 >> 10) & 0x3u);
            // Composite key (lower = front). Per-priority stride 256 with OBJ in
            // [p*256, p*256+127] (tie-break by OAM idx) and BG in [p*256+128,
            // p*256+131] (tie-break by layer) yields the exact GBA order
            // OBJ0<BG0<OBJ1<BG1<OBJ2<BG2<OBJ3<BG3: an OBJ is in front of a same-
            // priority BG, but a BG of priority p sits in front of any OBJ of
            // priority p+1 (this is what lets the player walk BEHIND roof/tree
            // tops). The stride MUST exceed 128 so OBJ idx (0..127) can't bleed
            // into the next priority's BG band.
            int key = priority * 256 + idx;
            bool obj_target2 = (second_targets & (1u << 4)) != 0;
            auto emit_obj = [&](int tex_x, int tex_y, int screen_x) {
                if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) return;
                if (!layer_enabled(static_cast<uint32_t>(screen_x), 4)) return;
                int tile_x_in_sprite = tex_x >> 3;
                int tile_y_in_sprite = tex_y >> 3;
                int px_in_tile = tex_x & 7;
                int py_in_tile = tex_y & 7;
                uint32_t this_tile;
                if (obj_1d_mapping) {
                    this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                            (color256 ? 2u : 1u);
                } else {
                    this_tile = tile_num + (tile_y_in_sprite * 32u) +
                                tile_x_in_sprite * (color256 ? 2u : 1u);
                }
                uint32_t tile_off = obj_tile_base + this_tile * 32u;
                uint8_t pal_index;
                if (color256) {
                    uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
                    if (off + 1 > 96u * 1024u) return;
                    pal_index = vram[off];
                    if (pal_index == 0) return;
                } else {
                    uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
                    if (off + 1 > 96u * 1024u) return;
                    uint8_t b = vram[off];
                    pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
                    if (pal_index == 0) return;
                    pal_index = static_cast<uint8_t>(pal_index | (palette_bank << 4));
                }
                const uint16_t color = load_u16_le(&obj_pal[pal_index * 2]);
                uint32_t ux = static_cast<uint32_t>(screen_x);
                bool t1 = blend_enabled(ux) &&
                    obj_mode == 1;
                submit(ux, color, key, 4, t1, obj_target2);
            };
            if (rot_scale) {
                int bw = disable_or_double ? sw * 2 : sw;
                int bh = disable_or_double ? sh * 2 : sh;
                if (apply_foreign_obj_focus(&sx, &sy, bw, bh, tile_num,
                                            false, static_cast<uint32_t>(idx)).action ==
                    ForeignObjFocusAction::kSuppress) continue;
                int j = static_cast<int>(y) - sy;
                if (j < 0 || j >= bh) continue;
                int affine_group = (attr1 >> 9) & 0x1Fu;
                const uint8_t* ag = oam + affine_group * 0x20u;
                int32_t pa = read_s16(ag, 0x06);
                int32_t pb = read_s16(ag, 0x0E);
                int32_t pc = read_s16(ag, 0x16);
                int32_t pd = read_s16(ag, 0x1E);
                int half_bw = bw >> 1;
                int half_bh = bh >> 1;
                int half_sw = sw >> 1;
                int half_sh = sh >> 1;
                int dy = j - half_bh;
                for (int i = 0; i < bw; ++i) {
                    int dx = i - half_bw;
                    int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                    int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                    if (tex_x < 0 || tex_x >= sw) continue;
                    if (tex_y < 0 || tex_y >= sh) continue;
                    emit_obj(tex_x, tex_y, sx + i);
                }
                continue;
            }
            const ForeignObjFocusResult focus_result =
                apply_foreign_obj_focus(&sx, &sy, sw, sh, tile_num, true,
                                        static_cast<uint32_t>(idx));
            if (focus_result.action == ForeignObjFocusAction::kSuppress) continue;
            const int draw_w = scaled_extent(sw, focus_result.scale_q8_8);
            const int draw_h = scaled_extent(sh, focus_result.scale_q8_8);
            int line = static_cast<int>(y) - sy;
            if (line < 0 || line >= draw_h) continue;
            bool hflip = (attr1 & 0x1000u) != 0;
            bool vflip = (attr1 & 0x2000u) != 0;
            const int source_y = nearest_source_pixel(line, sh, draw_h);
            int ty = source_y >> 3;
            int py = source_y & 7;
            int src_ty = vflip ? (tiles_h - 1 - ty) : ty;
            int src_py = vflip ? (7 - py) : py;
            for (int dx = 0; dx < draw_w; ++dx) {
                const int source_x = nearest_source_pixel(dx, sw, draw_w);
                const int tx = source_x >> 3;
                int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
                const int px = source_x & 7;
                int src_px = hflip ? (7 - px) : px;
                emit_obj(src_tx * 8 + src_px, src_ty * 8 + src_py, sx + dx);
            }
        }
    }

    // BLDY brightness coefficient (clamped to 16/16 = full).
    uint32_t bldy = static_cast<uint32_t>(io[0x54] | (io[0x55] << 8)) & 0x1Fu;
    if (bldy > 16u) bldy = 16u;
    for (uint32_t x = 0; x < kScreenWidth; ++x) {
        uint8_t* dst = row + x * 3;
        // Alpha blend top (1st target) with the layer below (2nd target). Per
        // GBATEK this occurs when effect==1 OR top is a semi-transparent OBJ
        // (mode 1 forces alpha regardless of BLDCNT). NOT gated on EVA!=0:
        // EVA=0/EVB=16 is a valid blend (1st target fully fades into the 2nd) —
        // the Oak-intro character fade endpoint that previously snapped back to
        // opaque, leaving body/feet (BG2 + semi-transparent OBJ) out of sync.
        if ((effect == 1 || top[x].layer == 4) &&
            top[x].target1 && second[x].valid && second[x].target2 &&
            !(top[x].layer == 4 && second[x].layer == 4)) {
            const uint16_t blended = blend_alpha_gba555(
                top[x].color, second[x].color,
                bldalpha & 0x1Fu, (bldalpha >> 8) & 0x1Fu);
            to_rgb888(blended, dst);
        } else if ((effect == 2u || effect == 3u) && bldy != 0u && top[x].target1) {
            // Brightness, like alpha, operates on native GBA channels before
            // RGB888 expansion and observes palette bit 15 as green precision.
            const uint16_t adjusted = effect == 2u
                ? brighten_gba555(top[x].color, bldy)
                : darken_gba555(top[x].color, bldy);
            to_rgb888(adjusted, dst);
        } else {
            dst[0] = top[x].rgb[0];
            dst[1] = top[x].rgb[1];
            dst[2] = top[x].rgb[2];
        }
    }
    return;
}

// ── Window continuation helpers (GbaPpu::prepare_window_continuation) ───────
// One native line of a coordinate window, by the hardware rules the
// compositors apply (win_h_in / win_v_row): X2 > 240 or X1 > X2 reads as
// X2 = 240, likewise Y2 > 160 or Y1 > Y2 as Y2 = 160.
struct WinLineSpan { int a = 0, b = 0; bool on = false; };
WinLineSpan window_line_span(uint16_t h, uint16_t v, int y) {
    WinLineSpan s;
    int x1 = (h >> 8) & 0xFF, x2 = h & 0xFF;
    if (x2 > 240 || x1 > x2) x2 = 240;
    int y1 = (v >> 8) & 0xFF, y2 = v & 0xFF;
    if (y2 > 160 || y1 > y2) y2 = 160;
    s.a = x1;
    s.b = x2;
    s.on = y >= y1 && y < y2 && x2 > x1;
    return s;
}

// Radial tolerance of a span end against the disc. A midpoint (Bresenham)
// circle stays within 0.6 px of its least-squares disc (MOTHER 3's iris,
// r 27..142: worst 0.58 px); its pole lines are flat, so a horizontal
// tolerance would not do.
constexpr float kWinDiscTolerance = 1.25f;

// Least-squares circle (Kasa fit, x^2 + y^2 = D x + E y + F) through the span
// ends of lines 1..159 that the native edges do not clip, plus the top and the
// bottom of the shape when they lie within those lines. Pixel (x, y) covers
// [x,x+1) x [y,y+1): a span [a,b) of line y has its ends at (a, y+0.5) and
// (b, y+0.5).
bool fit_window_disc(const WinLineSpan* s, WsWindowDisc* out) {
    constexpr int kH = static_cast<int>(GbaPpu::kScreenHeight);
    double px[2 * kH + 2], py[2 * kH + 2];
    int n = 0, rows = 0, first = -1, last = -1;
    for (int y = 1; y < kH; ++y) {
        if (!s[y].on) continue;
        if (first < 0) first = y;
        last = y;
        bool used = false;
        if (s[y].a > 0) { px[n] = s[y].a; py[n] = y + 0.5; ++n; used = true; }
        if (s[y].b < 240) { px[n] = s[y].b; py[n] = y + 0.5; ++n; used = true; }
        if (used) ++rows;
    }
    if (first < 0) return false;
    if (first > 1) { px[n] = 0.5 * (s[first].a + s[first].b); py[n] = first; ++n; }
    if (last < kH - 1) { px[n] = 0.5 * (s[last].a + s[last].b); py[n] = last + 1.0; ++n; }
    if (n < 6 || rows < 3) return false;
    double mx = 0.0, my = 0.0;
    for (int i = 0; i < n; ++i) { mx += px[i]; my += py[i]; }
    mx /= n;
    my /= n;
    double m[3][4] = {};
    for (int i = 0; i < n; ++i) {
        const double x = px[i] - mx, y = py[i] - my;
        const double v[3] = {x, y, 1.0};
        const double z = x * x + y * y;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) m[r][c] += v[r] * v[c];
            m[r][3] += v[r] * z;
        }
    }
    for (int c = 0; c < 3; ++c) {
        int p = c;
        for (int r = c + 1; r < 3; ++r)
            if (std::fabs(m[r][c]) > std::fabs(m[p][c])) p = r;
        if (std::fabs(m[p][c]) < 1e-9) return false;
        if (p != c)
            for (int k = 0; k < 4; ++k) std::swap(m[c][k], m[p][k]);
        for (int r = 0; r < 3; ++r) {
            if (r == c) continue;
            const double f = m[r][c] / m[c][c];
            for (int k = c; k < 4; ++k) m[r][k] -= f * m[c][k];
        }
    }
    const double D = m[0][3] / m[0][0], E = m[1][3] / m[1][1], F = m[2][3] / m[2][2];
    const double cx = D * 0.5, cy = E * 0.5;
    const double r2 = F + cx * cx + cy * cy;
    if (!(r2 > 1.0) || !std::isfinite(r2)) return false;
    out->cx = static_cast<float>(cx + mx);
    out->cy = static_cast<float>(cy + my);
    out->r = static_cast<float>(std::sqrt(r2));
    return std::fabs(out->cx) < 4096.0f && std::fabs(out->cy) < 4096.0f && out->r < 4096.0f;
}

// Every line 1..159 agrees with the disc: each span end the native edges do
// not clip lies on the circle (radially within kWinDiscTolerance) on its side
// of the centre, a clipped end lies inside the disc, and an empty line keeps
// clear of it.
bool window_disc_matches(const WinLineSpan* s, const WsWindowDisc& d) {
    constexpr int kH = static_cast<int>(GbaPpu::kScreenHeight);
    const float tol = kWinDiscTolerance;
    for (int y = 1; y < kH; ++y) {
        const float dy = static_cast<float>(y) + 0.5f - d.cy;
        if (!s[y].on) {
            const float nx = d.cx < 0.0f ? 0.0f : (d.cx > 240.0f ? 240.0f : d.cx);
            if (std::hypot(nx - d.cx, dy) < d.r - tol) return false;
            continue;
        }
        const float a = static_cast<float>(s[y].a), b = static_cast<float>(s[y].b);
        if (s[y].a > 0) {
            if (a - d.cx > tol || std::fabs(std::hypot(a - d.cx, dy) - d.r) > tol) return false;
        } else if (std::hypot(0.0f - d.cx, dy) > d.r + tol) {
            return false;
        }
        if (s[y].b < 240) {
            if (d.cx - b > tol || std::fabs(std::hypot(b - d.cx, dy) - d.r) > tol) return false;
        } else if (std::hypot(240.0f - d.cx, dy) > d.r + tol) {
            return false;
        }
    }
    return true;
}

// The disc covers lines 1..159 entirely (what a "full" frame shows).
bool window_disc_contains_native(const WsWindowDisc& d) {
    if (!std::isfinite(d.cx) || !std::isfinite(d.cy) || !std::isfinite(d.r) ||
        !(d.r > 0.0f) || d.r > 8192.0f)
        return false;
    const float xs[2] = {0.0f, 240.0f}, ys[2] = {1.0f, 160.0f};
    for (float x : xs)
        for (float y : ys)
            if (std::hypot(x - d.cx, y - d.cy) > d.r + kWinDiscTolerance) return false;
    return true;
}

// A "full" frame shows every native line entirely inside the window: the disc
// used for it reaches past the native corners however a hint or an
// extrapolation rounds.
WsWindowDisc cover_native(WsWindowDisc d) {
    float need = 0.0f;
    const float xs[2] = {0.0f, 240.0f}, ys[2] = {0.0f, 160.0f};
    for (float x : xs)
        for (float y : ys) need = std::max(need, std::hypot(x - d.cx, y - d.cy));
    d.r = std::max(d.r, need + 0.5f);
    return d;
}

// The disc a hinted "full" frame shows over the whole output. The hint stops at
// r_full; on a wide output whose far corners lie beyond it, the margins kept a
// dark crescent there until the window switched off (or got one in a single
// frame when it switched on): MOTHER 3 round 25 slot 6, native at x 30, far
// corner 258 px from the centre, last opening disc 234. Between the native
// corners (rn) and r_full the radius is eased onto [rn, ro] (ro: the farthest
// output corner) with slope 1 at rn, so the handover to the measured disc keeps
// its pace; the whole output is covered from r_full on. Output rect in native
// coordinates [x0,x1) x [y0,y1). GBARECOMP_WS_REACH_OUTPUT=0: off.
WsWindowDisc reach_output(WsWindowDisc d, float x0, float y0, float x1, float y1) {
    static const bool on = [] { const char* e = std::getenv("GBARECOMP_WS_REACH_OUTPUT"); return !(e && *e == '0'); }();
    if (!on || !(d.r_full > 0.0f) || !std::isfinite(d.r) || !std::isfinite(d.r_full)) return d;
    auto farthest = [&](float ax, float ay, float bx, float by) {
        const float xs[2] = {ax, bx}, ys[2] = {ay, by};
        float mx = 0.0f;
        for (float x : xs)
            for (float y : ys) mx = std::max(mx, std::hypot(x - d.cx, y - d.cy));
        return mx;
    };
    const float rn = farthest(0.0f, 0.0f, 240.0f, 160.0f);
    const float ro = farthest(x0, y0, x1, y1) + 0.5f;
    const float span = d.r_full - rn;
    if (!(ro > d.r_full) || !(span > 1.0f) || !(d.r > rn)) return d;
    const float u = std::min(d.r, d.r_full) - rn, t = u / span;
    d.r = rn + u + (ro - d.r_full) * t * t + std::max(0.0f, d.r - d.r_full);
    return d;
}

// A window shape the continuation does not know (legacy rules).
constexpr uint8_t kWinOtherShape = 0xFF;

// Classifies one coordinate window from the WINnH value of every native line
// (rows[0..159]) and its WINnV (gba_ppu.h, "Window continuation"): empty,
// interior, disc (*disc set), full, or kWinOtherShape. Line 0 is not used.
uint8_t classify_window_lines(const uint16_t* rows, uint16_t v, WsWindowDisc* disc) {
    constexpr int kH = static_cast<int>(GbaPpu::kScreenHeight);
    constexpr int kW = static_cast<int>(GbaPpu::kScreenWidth);
    WinLineSpan s[kH];
    bool any = false, full = true, touches = false;
    for (int y = 0; y < kH; ++y) {
        s[y] = window_line_span(rows[y], v, y);
        if (y == 0) continue;  // line 0: whatever the register held
        if (s[y].on) {
            any = true;
            touches |= s[y].a == 0 || s[y].b == kW;
        }
        full &= s[y].on && s[y].a == 0 && s[y].b == kW;
    }
    if (!any) return GbaPpu::kWinEmpty;
    if (full) return GbaPpu::kWinFull;
    if (!touches && !s[1].on && !s[kH - 1].on) return GbaPpu::kWinInterior;
    if (fit_window_disc(s, disc) && window_disc_matches(s, *disc)) return GbaPpu::kWinDisc;
    return kWinOtherShape;
}

// A disc whose centre is known (the previous frame's disc): the radius is the
// mean distance of the span ends the native edges do not clip, and every line
// must agree with it (window_disc_matches). For the frames where a growing
// disc leaves the native picture (or a shrinking one enters it): it clips only
// one or two native lines then, too few for fit_window_disc (the bottom line of
// MOTHER 3's iris, under the native letterbox, room 212), and the rows fallback
// opened the whole margin for that frame between two disc frames.
bool fit_window_lines_centred(const uint16_t* rows, uint16_t v, float cx, float cy, WsWindowDisc* out) {
    constexpr int kH = static_cast<int>(GbaPpu::kScreenHeight);
    constexpr int kW = static_cast<int>(GbaPpu::kScreenWidth);
    if (!out || !std::isfinite(cx) || !std::isfinite(cy)) return false;
    WinLineSpan s[kH];
    double px[2 * kH], py[2 * kH];
    int n = 0;
    for (int y = 0; y < kH; ++y) {
        s[y] = window_line_span(rows[y], v, y);
        if (y == 0 || !s[y].on) continue;
        if (s[y].a > 0) { px[n] = s[y].a; py[n] = y + 0.5; ++n; }
        if (s[y].b < kW) { px[n] = s[y].b; py[n] = y + 0.5; ++n; }
    }
    if (n == 0) return false;
    // The known centre is the previous frame's disc or the game's hint, which
    // can sit a fraction of a pixel off the circle the table draws (MOTHER 3
    // room 318: hint y 149.5, drawn 148.9): the centre within 1.5 px of it
    // whose mean radius leaves the smallest worst radial error (ties, e.g. a
    // single clipped line: the nearest centre).
    WsWindowDisc best;
    float best_err = 1e9f;
    for (int i = -6; i <= 6; ++i)
        for (int j = -6; j <= 6; ++j) {
            const double x0 = cx + 0.25 * i, y0 = cy + 0.25 * j;
            double sum = 0.0;
            for (int k = 0; k < n; ++k) sum += std::hypot(px[k] - x0, py[k] - y0);
            const double r = sum / n;
            double err = 0.0;
            for (int k = 0; k < n; ++k) err = std::max(err, std::fabs(std::hypot(px[k] - x0, py[k] - y0) - r));
            err += 0.2 * std::hypot(0.25 * i, 0.25 * j);
            if (err < best_err) {
                best_err = static_cast<float>(err);
                best.cx = static_cast<float>(x0);
                best.cy = static_cast<float>(y0);
                best.r = static_cast<float>(r);
            }
        }
    if (!(best.r > 1.0f) || best.r > 4096.0f || !window_disc_matches(s, best)) return false;
    *out = best;
    return true;
}

// ── Wide (view-expanded) scanline compositor ────────────────────────────────
// Renders output scanline `y` into an `out_w`-pixel row, where output column x
// maps to hardware column hx = x - ox (ox = left margin). This path is ONLY
// entered when view-area expansion is active; the faithful build always takes
// render_scanline_internal above, so OFF-mode stays byte-identical by construc-
// tion. For central hx in [0,240) the per-pixel logic is the same as vanilla;
// margin columns extend the BG scroll / affine extrapolation / OBJ sampling into
// the surrounding map. WIN0/WIN1 register tests are NOT widened — a margin hx
// falls outside [X1,X2) so it naturally resolves to WINOUT (the conservative
// policy for columns the game never authored). OAM X keeps its 9-bit signed
// decode and is tested against the expanded viewport, so wrapped-negative sprites
// (left) and x>=240 sprites (right) both appear in the margins. Signed `y`
// addresses authored vertical rows, where raw OAM/affine/bitmap extrapolation
// is prohibited; only validated game providers may contribute content.
// HUD layout context of one composed row (GbaPpu HUD capture; see gba_ppu.h
// WsHudFrame). bg_mask/obj_hud classify candidates; the capture pointers
// (native rows only, else null) receive this row of the HUD capture.
struct HudLineCtx {
    unsigned bg_mask = 0;
    unsigned uncover_bg = 0;    // WsHudFrame::uncover_bg
    bool window_clip = false;   // WsHudFrame::flags & kWsHudWindowClip
    const uint8_t* obj_hud = nullptr;
    uint8_t* color = nullptr;   // 240*3: final RGB of HUD pixels
    uint8_t* world = nullptr;   // 240*3: world-only RGB under HUD pixels
    uint8_t* is_hud = nullptr;  // 240: 1 HUD pixel, 2 HUD OBJ pixel under a world BG (uncover_bg)
    uint8_t* obj = nullptr;     // 240: OAM index + 1 of HUD OBJ pixels (0: HUD BG)
    uint8_t* flags = nullptr;   // this row's line flags
    // HUD under HUD (uncover_bg bit 5, HudCapture::under_*): null = off.
    uint8_t* under_obj_color = nullptr;  // 240*3
    uint8_t* under_obj = nullptr;        // 240
    uint8_t* under_bg_color = nullptr;   // 240*3
    uint8_t* under_flags = nullptr;      // 240
    // WsHudFrame::overlay_bg: the effect layer (never composed here) and, on
    // native rows, where its pixels and this row's blend registers go.
    unsigned overlay_bg = 0;
    uint32_t* overlay = nullptr;         // 240 (HudCapture::overlay)
    uint16_t* overlay_bldcnt = nullptr;
    uint16_t* overlay_bldalpha = nullptr;
};

#include "gba_ppu_fast_row.inc"

// The row itself; `fast`: BG mode 0 rows go through compose_row_fast once the
// windows are worked out, every other case is composed pixel by pixel below.
// Returns whether the fast code composed it. `per_pixel` (the check's
// reference): the margin provider is asked for every pixel, no answer reused.
bool render_scanline_ref(uint8_t* rgb, int y, uint16_t dispcnt,
                         const uint8_t* io, const uint8_t* vram,
                         const uint8_t* oam, const uint8_t* pal,
                         uint32_t out_w, uint32_t ox, uint32_t oy,
                         const HudLineCtx* hud,
                         const GbaPpu::WindowContinuation* wcont,
                         bool full_render, bool fast, bool per_pixel = false) {
    constexpr uint32_t kVanW = GbaPpu::kScreenWidth;   // 240
    constexpr uint32_t kVanH = GbaPpu::kScreenHeight;  // 160
    const bool native_row = y >= 0 && y < static_cast<int>(kVanH);
    uint8_t* row = rgb + (y + static_cast<int>(oy)) * out_w * 3;
    // HUD capture of this native row (null: no HUD layout this frame).
    const bool capture = hud && native_row && hud->is_hud && hud->color &&
                         hud->world && hud->flags;
    const unsigned hud_bg_mask = hud ? (hud->bg_mask & 0xFu) : 0u;
    const uint8_t* hud_obj = hud ? hud->obj_hud : nullptr;
    if (capture) { std::memset(hud->is_hud, 0, kVanW); *hud->flags = 0; }
    if (!native_row && (!g_ws_authored_margin_layers || !g_ws_tilemap_provider || g_ws_pillarbox)) {
        std::memset(row, 0, out_w * 3); return false;
    }
    if (dispcnt & 0x0080u) { std::memset(row, 0xFF, out_w * 3); return false; }
    // Per-row override (g_ws_line_override_provider): window control of every
    // column and/or the scroll of some regular BGs on this row.
    WsLineOverride line_override{};
    const bool line_override_on = g_ws_line_override_provider &&
        g_ws_line_override_provider(y, full_render ? 1 : 0, &line_override) != 0;

    // BGR555 only: the RGB888 of the one candidate that is output is made at
    // the end (it was converted on every submit, also for the many that lose).
    struct PixelCandidate {
        int key = 0x7FFFFFFF;
        uint16_t color = 0;
        uint8_t layer = 5;
        bool target1 = false;
        bool target2 = false;
        bool valid = false;
        bool hud = false;   // from a HUD layer / HUD OBJ (HudLineCtx)
    };
    // Best two non-HUD candidates per native column (HUD capture only): the
    // world pixel under a HUD pixel is composed like the final pixel would be
    // without the HUD, alpha blend with the next world layer included. Plain
    // storage: initialised below only when capturing.
    struct WorldCandidate { uint16_t color; int key; bool target1; bool target2; uint8_t layer; bool valid; };
    WorldCandidate world[GbaPpu::kScreenWidth];
    WorldCandidate world2[GbaPpu::kScreenWidth];
    // HUD under HUD (uncover_bg bit 5): the frontmost two HUD OBJ candidates
    // (two OAM entries) and the frontmost HUD BG candidate per native column.
    struct UnderCandidate { uint16_t color; int key; bool target1; bool valid; };
    UnderCandidate hud_obj1[GbaPpu::kScreenWidth];
    UnderCandidate hud_obj2[GbaPpu::kScreenWidth];
    UnderCandidate hud_bg1[GbaPpu::kScreenWidth];
    bool hud_line_pixels = false;
    uint8_t hud_line_flags = 0;

    const bool win0_en   = (dispcnt & 0x2000u) != 0;
    const bool win1_en   = (dispcnt & 0x4000u) != 0;
    const bool objwin_en = (dispcnt & 0x8000u) != 0;
    const bool any_window = win0_en || win1_en || objwin_en;
    uint16_t winin  = static_cast<uint16_t>(io[0x48] | (io[0x49] << 8));
    uint16_t winout = static_cast<uint16_t>(io[0x4A] | (io[0x4B] << 8));
    auto win_v_row = [&](uint32_t vreg, int sample_y) -> bool {
        uint32_t v  = static_cast<uint32_t>(io[vreg] | (io[vreg + 1] << 8));
        uint32_t y1 = (v >> 8) & 0xFFu, y2 = v & 0xFFu;
        if (y2 > kVanH || y1 > y2) y2 = kVanH;
        return sample_y >= static_cast<int>(y1) && sample_y < static_cast<int>(y2);
    };
    auto win_h_val = [&](uint32_t h, int hx) -> bool {
        int x1 = static_cast<int>((h >> 8) & 0xFFu), x2 = static_cast<int>(h & 0xFFu);
        if (x2 > static_cast<int>(kVanW) || x1 > x2) x2 = static_cast<int>(kVanW);
        return hx >= x1 && hx < x2;
    };
    auto win_h_in = [&](uint32_t hreg, int hx) -> bool {
        return win_h_val(static_cast<uint32_t>(io[hreg] | (io[hreg + 1] << 8)), hx);
    };
    // WIN0H / WIN1H this row is composed with: the registers, except on a held
    // line 0 (row0_hold below).
    uint16_t win_h[2] = {static_cast<uint16_t>(io[0x40] | (io[0x41] << 8)),
                         static_cast<uint16_t>(io[0x42] | (io[0x43] << 8))};
    const bool win0_row = win0_en && win_v_row(0x44, y);
    const bool win1_row = win1_en && win_v_row(0x46, y);
    // OBJ-window stencil is built in vanilla 240-space; margin columns (hx
    // outside [0,240)) get no OBJ-window (WINOUT), consistent with WIN0/1.
    bool obj_window_storage[GbaPpu::kScreenWidth] = {};
    bool* obj_window_mask = nullptr;
    if (objwin_en && native_row) {
        mark_obj_window_scanline(obj_window_storage, y, dispcnt, vram, oam,
                                 kVanW, kVanH);
        obj_window_mask = obj_window_storage;
    }
    auto window_control_at_hx = [&](int hx) -> uint16_t {
        if (!any_window) return 0x3Fu;
        if (win0_row && win_h_val(win_h[0], hx)) return winin & 0x3Fu;
        if (win1_row && win_h_val(win_h[1], hx)) return (winin >> 8) & 0x3Fu;
        if (obj_window_mask && hx >= 0 && hx < static_cast<int>(kVanW) &&
            obj_window_mask[hx])
            return static_cast<uint16_t>((winout >> 8) & 0x3Fu);
        return static_cast<uint16_t>(winout & 0x3Fu);
    };
    auto window_control_at_xy = [&](int hx, int sy) -> uint16_t {
        if (sy == y) return window_control_at_hx(hx);
        if (!any_window) return 0x3Fu;
        if (win0_en && win_v_row(0x44, sy) && win_h_in(0x40, hx)) return winin & 0x3Fu;
        if (win1_en && win_v_row(0x46, sy) && win_h_in(0x42, hx)) return (winin >> 8) & 0x3Fu;
        // Do not invent an OBJ-window stencil for a different scanline.
        return objwin_en ? 0u : static_cast<uint16_t>(winout & 0x3Fu);
    };
    // Window continuation (GbaPpu::prepare_window_continuation): every pixel
    // outside the native picture takes the control the hardware would give a
    // pixel there. On this output row, native-relative columns [lo, hi) of a
    // continued window are inside it; on a native row only on a side that the
    // row's own hardware span reaches (so the margins never open beside an
    // edge pixel the window left outside).
    const bool cont = wcont && wcont->active;
    // Line 0 of a disc frame. An HBlank-DMA window table reaches lines
    // 1..159; line 0 keeps the register the previous frame's last HBlank
    // left (its line-159 span, of a larger/smaller circle). On the GBA that is
    // the top edge of the screen; in a widened picture the extra rows above it
    // follow the fitted disc, so the stale span showed as a 1-px line a few px
    // wider than the circle on both sides of it (MOTHER 3 round 20, slot 5:
    // every closing iris, 3-7 px per side). Such a line 0 is composed with
    // the disc on every column, the native ones included, only when every
    // enabled window of the frame is a measured disc (not full/hinted, no OBJ
    // window). GBARECOMP_WS_ROW0_DISC=0: hardware line 0.
    static const bool row0_disc_on = [] { const char* e = std::getenv("GBARECOMP_WS_ROW0_DISC"); return !(e && *e == '0'); }();
    bool row0_disc = cont && row0_disc_on && y == 0 && !objwin_en && !full_render;
    if (row0_disc) {
        int discs = 0;
        for (int w = 0; w < 2; ++w) {
            if (wcont->kind[w] == GbaPpu::kWinOff) continue;
            if (wcont->kind[w] != GbaPpu::kWinDisc || !wcont->has_disc[w]) row0_disc = false;
            ++discs;
        }
        if (!discs) row0_disc = false;
    }
    // Line 0 of a frame whose enabled windows are each empty or full on lines
    // 1..159 (the same stale line 0): composed with line 1's span from the
    // preview, the native columns included. The GBA shows that stale span only
    // at its top edge (often under a letterbox bar); the widened output
    // uncovers it mid-picture (MOTHER 3 round 22, slot 2: the slide wipe's
    // last frame left [235,240) on line 0, a 5 px dash at the native picture's
    // top right for one frame at every wipe's end). Without an HBlank DMA on
    // WINnH, rows[w][1] == rows[w][0]: no change. An interior window (a disc
    // that no longer reaches lines 1 and 159) has an empty line 1 by
    // definition and is held the same way (MOTHER 3 round 25, slot 6: the
    // first interior frame of a closing iris kept the previous frame's
    // line-159 span on line 0, a 30 px dash of the room above the disc).
    // GBARECOMP_WS_ROW0_DISC=0: hardware line 0; GBARECOMP_WS_ROW0_INTERIOR=0:
    // interior windows not held.
    static const bool row0_interior_on = [] { const char* e = std::getenv("GBARECOMP_WS_ROW0_INTERIOR"); return !(e && *e == '0'); }();
    bool row0_hold = cont && row0_disc_on && y == 0 && !objwin_en && !full_render && !row0_disc;
    if (row0_hold)
        for (int w = 0; w < 2; ++w) {
            const uint8_t k = wcont->kind[w];
            if (k != GbaPpu::kWinOff && k != GbaPpu::kWinEmpty && k != GbaPpu::kWinFull &&
                !(row0_interior_on && k == GbaPpu::kWinInterior)) row0_hold = false;
        }
    if (row0_hold)
        for (int w = 0; w < 2; ++w)
            if (wcont->kind[w] != GbaPpu::kWinOff) win_h[w] = wcont->rows[w][1];
    // Lines the game gave a drawn value for (g_ws_window_display_provider):
    // composed with it, the native columns included (a raster artifact the
    // GBA hides under its letterbox bar, uncovered by the widened layout).
    if (cont && y >= 1 && y < static_cast<int>(kVanH))
        for (int w = 0; w < 2; ++w)
            if (wcont->kind[w] != GbaPpu::kWinOff && wcont->has_disp[w] && !wcont->disp_shape[w]) win_h[w] = wcont->disp[w][y];
    // ... and from the given line on, the frame's window controls as at line 0
    // (a raster split's later WININ / WINOUT write the GBA shows only under
    // its cover: MOTHER 3's WINOUT 0x11 at line 131 under an iris let the
    // sprites' feet show in the black below the circle, round 25)
    // (a shape-only display: the margins only, the native columns keep the write)
    uint16_t cont_winin = winin, cont_winout = winout;
    if (cont && wcont->ctl_from >= 0 && y >= wcont->ctl_from) {
        cont_winin = wcont->winin;
        cont_winout = wcont->winout;
        if (!native_row || !(wcont->disp_shape[0] || wcont->disp_shape[1])) {
            winin = cont_winin;
            winout = cont_winout;
        }
    }
    const bool cont_native = native_row && !row0_disc;
    int cont_lo[2] = {0, 0}, cont_hi[2] = {0, 0};
    bool cont_left[2] = {true, true}, cont_right[2] = {true, true};
    if (cont) {
        for (int w = 0; w < 2; ++w) {
            if (wcont->kind[w] == GbaPpu::kWinOff) continue;
            if (wcont->has_disc[w]) {
                const WsWindowDisc& d = wcont->disc[w];
                const float dy = static_cast<float>(y) + 0.5f - d.cy;
                const float q = d.r * d.r - dy * dy;
                if (q > 0.0f) {
                    // Pixel hx is inside when its centre hx + 0.5 is.
                    const float half = std::sqrt(q);
                    cont_lo[w] = static_cast<int>(std::ceil(d.cx - half - 0.5f));
                    cont_hi[w] = static_cast<int>(std::ceil(d.cx + half - 0.5f));
                }
            } else if (wcont->kind[w] == GbaPpu::kWinFull) {
                cont_lo[w] = -0x10000;
                cont_hi[w] = 0x10000;
            } else if (wcont->kind[w] == GbaPpu::kWinRows) {
                // Row by row: a native row's margins follow its own span at the
                // edge (side flags below); an extra row continues native row 1
                // (above, from the preview) or 159 (below: composed right after
                // line 159, the live registers).
                if (native_row) {
                    cont_lo[w] = -0x10000;
                    cont_hi[w] = 0x10000;
                } else {
                    const uint32_t hreg = 0x40u + 2u * static_cast<uint32_t>(w);
                    const WinLineSpan s = y < 0
                        ? window_line_span(wcont->rows[w][1], wcont->win_v[w], 1)
                        : window_line_span(wcont->has_disp[w] ? wcont->disp[w][kVanH - 1]
                                                              : static_cast<uint16_t>(io[hreg] | (io[hreg + 1] << 8)),
                                           static_cast<uint16_t>(io[hreg + 4] | (io[hreg + 5] << 8)),
                                           static_cast<int>(kVanH) - 1);
                    if (s.on) {
                        cont_lo[w] = s.a == 0 ? -0x10000 : s.a;
                        cont_hi[w] = s.b == static_cast<int>(kVanW) ? 0x10000 : s.b;
                    }
                }
            }
            if (cont_native) {
                const uint32_t hreg = 0x40u + 2u * static_cast<uint32_t>(w);
                const WinLineSpan s = window_line_span(
                    wcont->has_disp[w] && y >= 1 ? wcont->disp[w][y] : win_h[w],
                    static_cast<uint16_t>(io[hreg + 4] | (io[hreg + 5] << 8)), y);
                cont_left[w] = s.on && s.a == 0;
                cont_right[w] = s.on && s.b == static_cast<int>(kVanW);
            }
        }
    }
    auto cont_control = [&](int hx) -> uint16_t {
        for (int w = 0; w < 2; ++w) {  // WIN0 has priority over WIN1
            if (wcont->kind[w] == GbaPpu::kWinOff) continue;
            const bool side = !cont_native || (hx < 0 ? cont_left[w] : cont_right[w]);
            if (side && hx >= cont_lo[w] && hx < cont_hi[w])
                return static_cast<uint16_t>((cont_winin >> (8 * w)) & 0x3Fu);
        }
        return static_cast<uint16_t>(cont_winout & 0x3Fu);
    };
    // A guest-authored window has no defined continuation beyond the native
    // 240-pixel scanline. Extend it into the margins only when every authentic
    // pixel selects the same window control. Sampling just an edge and the
    // center misses narrow apertures (including OBJ-window stencils) that lie
    // between those probes and can leak scenery around transitions.
    uint16_t uniform_window_control = window_control_at_hx(0);
    bool window_control_is_uniform = true;
    // The native columns' controls as spans (WINOUT, OBJ window, WIN1, WIN0
    // from back to front): the same answers as window_control_at_hx per column.
    alignas(16) uint8_t native_controls[kVanW];
    const bool native_spans = any_window && !per_pixel;
    if (native_spans) {
        std::memset(native_controls, winout & 0x3F, kVanW);
        if (obj_window_mask)
            for (uint32_t hx = 0; hx < kVanW; ++hx)
                if (obj_window_mask[hx]) native_controls[hx] = static_cast<uint8_t>((winout >> 8) & 0x3Fu);
        for (int w = 1; w >= 0; --w) {
            if (!(w ? win1_row : win0_row)) continue;
            const int x1 = win_h[w] >> 8;
            int x2 = win_h[w] & 0xFF;
            if (x2 > static_cast<int>(kVanW) || x1 > x2) x2 = static_cast<int>(kVanW);
            if (x1 < x2) std::memset(native_controls + x1, (winin >> (8 * w)) & 0x3F, static_cast<std::size_t>(x2 - x1));
        }
        if (g_ws_tilemap_provider)
            window_control_is_uniform = std::memcmp(native_controls, native_controls + 1, kVanW - 1) == 0;
    } else if (g_ws_tilemap_provider && any_window) {
        for (int hx = 1; hx < static_cast<int>(kVanW); ++hx) {
            if (window_control_at_hx(hx) != uniform_window_control) {
                window_control_is_uniform = false;
                break;
            }
        }
    }
    const bool black_nonuniform_window_margins =
        g_ws_tilemap_provider && any_window && !window_control_is_uniform &&
        !g_ws_authored_margin_layers && !cont;
    // A stretched wipe (WindowContinuation::stretch): output column x reads
    // native column x * 240 / out_w of this row's span (native rows: this
    // line's span; extra rows: native row 1 above / 159 below).
    WinLineSpan stretch_span[2] = {};
    const bool stretch = cont && wcont->stretch && out_w > 0;
    if (stretch)
        for (int w = 0; w < 2; ++w) {
            if (wcont->kind[w] == GbaPpu::kWinOff) continue;
            const uint32_t hreg = 0x40u + 2u * static_cast<uint32_t>(w);
            const uint16_t vreg = static_cast<uint16_t>(io[hreg + 4] | (io[hreg + 5] << 8));
            (void)vreg;
            if (native_row) {
                // (the frame's shape too: the wipe's last frame switches the
                // registers to the next state at line 153)
                const uint16_t h = wcont->has_disp[w] ? wcont->disp[w][y] : wcont->rows[w][y];
                stretch_span[w] = window_line_span(y == 0 ? wcont->rows[w][1] : h, wcont->win_v[w], y == 0 ? 1 : y);
            } else if (y < 0) {
                stretch_span[w] = window_line_span(wcont->rows[w][1], wcont->win_v[w], 1);
            } else {
                // (the frame's own row 159, not the registers after it: on the
                // wipe's last frame those already hold the next state, and a
                // band of the new picture showed under the closed curtain)
                stretch_span[w] = window_line_span(wcont->has_disp[w] ? wcont->disp[w][kVanH - 1] : wcont->rows[w][kVanH - 1],
                                                   wcont->win_v[w], static_cast<int>(kVanH) - 1);
            }
            if (wcont->kind[w] == GbaPpu::kWinFull) { stretch_span[w].on = true; stretch_span[w].a = 0; stretch_span[w].b = static_cast<int>(kVanW); }
            if (wcont->kind[w] == GbaPpu::kWinEmpty) stretch_span[w].on = false;
        }
    auto window_control = [&](uint32_t x) -> uint16_t {
        int hx = static_cast<int>(x) - static_cast<int>(ox);
        if (stretch) {
            if (wcont->hold_ctl >= 0) return static_cast<uint16_t>(wcont->hold_ctl);
            const int xe = static_cast<int>((static_cast<uint64_t>(x) * kVanW) / out_w);
            for (int w = 0; w < 2; ++w) {
                if (wcont->kind[w] == GbaPpu::kWinOff) continue;
                const WinLineSpan& s = stretch_span[w];
                if (s.on && xe >= s.a && xe < s.b) return static_cast<uint16_t>((wcont->winin >> (8 * w)) & 0x3Fu);
            }
            return static_cast<uint16_t>(wcont->winout & 0x3Fu);
        }
        if (cont && (!cont_native || hx < 0 || hx >= static_cast<int>(kVanW)))
            return cont_control(hx);
        if (g_ws_tilemap_provider &&
            (hx < 0 || hx >= static_cast<int>(kVanW))) {
            // Minish's room provider treats expanded columns as lying outside
            // every native WIN0/WIN1 rectangle, so WINOUT controls the world
            // there. Other providers retain the established fail-closed rule.
            if (g_ws_authored_margin_layers)
                return window_control_at_hx(hx);
            return window_control_is_uniform ? uniform_window_control : 0u;
        }
        return window_control_at_hx(hx);
    };
    // Every later compositor stage asks the same window questions for the
    // same output column. Resolve them once per scanline instead of repeating
    // WIN0/WIN1/OBJ-window branches for the backdrop, every BG, and every OBJ
    // pixel. The fixed-size stack array covers the renderer's clamped width.
    // (16 bytes of padding on both sides: see gba_ppu_fast_row.inc)
    alignas(16) uint8_t window_controls_store[GbaPpu::kMaxRenderWidth + 32];
    uint8_t* const window_controls = window_controls_store + 16;
    if (line_override_on && line_override.control_set) {
        std::memset(window_controls, line_override.control & 0x3Fu, out_w);
        if (line_override.split_set) {
            const int split = std::clamp<int>(line_override.split_x, 0, static_cast<int>(out_w));
            std::memset(window_controls, line_override.control_left & 0x3Fu, static_cast<std::size_t>(split));
        }
    } else if (!any_window && !cont) {
        // No window on this row: window_control() answers 0x3F for every
        // column (native, authored margin and uniform fallback alike).
        std::memset(window_controls, 0x3F, out_w);
    } else if (!stretch && !per_pixel && (native_spans || !any_window) && !(cont && !cont_native)) {
        // Native columns from the spans, the margins one by one.
        const uint32_t n0 = std::min(ox, out_w), n1 = std::min(ox + kVanW, out_w);
        for (uint32_t x = 0; x < n0; ++x) window_controls[x] = static_cast<uint8_t>(window_control(x) & 0x3Fu);
        if (any_window) std::memcpy(window_controls + n0, native_controls, n1 - n0);
        else std::memset(window_controls + n0, 0x3F, n1 - n0);
        for (uint32_t x = n1; x < out_w; ++x) window_controls[x] = static_cast<uint8_t>(window_control(x) & 0x3Fu);
    } else {
        for (uint32_t x = 0; x < out_w; ++x)
            window_controls[x] = static_cast<uint8_t>(window_control(x) & 0x3Fu);
    }
    auto layer_enabled = [&](uint32_t x, uint32_t layer_bit) -> bool {
        return (window_controls[x] & (1u << layer_bit)) != 0;
    };
    // Authored margin layers ignore the native windows, except where the
    // margins' control is decided for them: a continued window (wcont) or a
    // split row override (a wipe's edge across the output).
    const bool margins_follow_control =
        cont || (line_override_on && line_override.control_set && line_override.split_set);
    auto blend_enabled = [&](uint32_t x) -> bool {
        return (window_controls[x] & (1u << 5)) != 0;
    };

    uint16_t bldcnt = static_cast<uint16_t>(io[0x50] | (io[0x51] << 8));
    uint16_t bldalpha = static_cast<uint16_t>(io[0x52] | (io[0x53] << 8));
    uint32_t first_targets = bldcnt & 0x3Fu;
    uint32_t second_targets = (bldcnt >> 8) & 0x3Fu;
    uint32_t effect = (bldcnt >> 6) & 0x3u;

#if defined(__SSE2__)
    if (fast && (dispcnt & 0x07u) == 0 && !g_ws_bg_x_provider &&
        !valid_foreign_obj_focus(foreign_presentation_internal::obj_focus()) &&
        !(foreign_presentation_internal::background() == nullptr &&
          valid_foreign_screen_overlay(foreign_presentation_internal::screen_overlay()))) {
        FastRow in{};
        in.row = row; in.y = y; in.dispcnt = dispcnt;
        in.io = io; in.vram = vram; in.oam = oam; in.pal = pal;
        in.out_w = out_w; in.ox = ox;
        in.hud = hud; in.capture = capture; in.native_row = native_row; in.any_window = any_window;
        in.margins_follow_control = margins_follow_control;
        in.black_margins = black_nonuniform_window_margins;
        in.hud_bg_mask = hud_bg_mask; in.hud_obj = hud_obj;
        in.window_controls = window_controls;
        in.uniform_ctl = -1;
        if (line_override_on && line_override.control_set) {
            if (!line_override.split_set) in.uniform_ctl = line_override.control & 0x3F;
        } else if (!any_window && !cont) {
            in.uniform_ctl = 0x3F;
        }
        in.line_override = line_override_on ? &line_override : nullptr;
        compose_row_fast(in, window_control_at_xy);
        return true;
    }
#else
    (void)fast;
#endif

    // Storage for the row's candidates: only the out_w columns in use are
    // initialised below (a plain array would default-construct all
    // kMaxRenderWidth of both, every scanline).
    union CandidateRow {
        PixelCandidate c[GbaPpu::kMaxRenderWidth];
        CandidateRow() {}
    };
    CandidateRow top_row, second_row;
    PixelCandidate* const top = top_row.c;
    PixelCandidate* const second = second_row.c;
    const uint16_t backdrop_color = load_u16_le(&pal[0]);
    for (uint32_t x = 0; x < out_w; ++x) {
        top[x] = PixelCandidate{};
        second[x] = PixelCandidate{};
        top[x].color = backdrop_color;
        top[x].key = 0x70000000;
        top[x].layer = 5;
        top[x].target1 = blend_enabled(x) && ((first_targets & (1u << 5)) != 0);
        top[x].target2 = (second_targets & (1u << 5)) != 0;
        top[x].valid = true;
    }
    if (capture) {
        for (uint32_t hx = 0; hx < kVanW; ++hx) {
            const uint32_t x = hx + ox;
            world[hx].color = backdrop_color;
            world[hx].key = 0x70000000;
            world[hx].target1 = x < out_w && top[x].target1;
            world[hx].target2 = (second_targets & (1u << 5)) != 0;
            world[hx].layer = 5;
            world[hx].valid = true;
            world2[hx] = {0, 0x7FFFFFFF, false, false, 5, false};
        }
    }
    const bool track_under = capture && hud->under_flags && hud->under_obj && hud->under_obj_color &&
                             hud->under_bg_color && (hud->uncover_bg & kWsUncoverHudUnderHud);
    if (track_under) {
        std::memset(hud->under_flags, 0, kVanW);
        for (uint32_t hx = 0; hx < kVanW; ++hx)
            hud_obj1[hx] = hud_obj2[hx] = hud_bg1[hx] = UnderCandidate{0, 0x7FFFFFFF, false, false};
    }
    auto submit = [&](uint32_t x, uint16_t color, int key, uint8_t layer,
                      bool target1, bool target2, bool hud_cand = false) {
        PixelCandidate cand;
        cand.color = color;
        cand.key = key;
        cand.layer = layer;
        cand.target1 = target1;
        cand.target2 = target2;
        cand.valid = true;
        cand.hud = hud_cand;
        if (key < top[x].key) { second[x] = top[x]; top[x] = cand; }
        else if (key < second[x].key) { second[x] = cand; }
        if (capture && !hud_cand) {
            const uint32_t hx = x - ox;  // unsigned: margins wrap out of range
            if (hx < kVanW) {
                const WorldCandidate c{color, key, target1, target2, layer, true};
                if (key < world[hx].key) { world2[hx] = world[hx]; world[hx] = c; }
                else if (key < world2[hx].key) world2[hx] = c;
            }
        } else if (track_under) {
            const uint32_t hx = x - ox;
            if (hx < kVanW) {
                const UnderCandidate c{color, key, target1, true};
                if (layer == 4) {
                    if (key < hud_obj1[hx].key) { hud_obj2[hx] = hud_obj1[hx]; hud_obj1[hx] = c; }
                    else if (key < hud_obj2[hx].key) hud_obj2[hx] = c;
                } else if (key < hud_bg1[hx].key) {
                    hud_bg1[hx] = c;
                }
            }
        }
    };

    uint32_t bg_mode = dispcnt & 0x07u;
    auto render_regular_bg = [&](uint32_t layer, uint32_t cnt_off,
                                 uint32_t scroll_off) {
        // g_ws_margin_only_layers: a layer off in DISPCNT that is still drawn
        // outside the native picture (never inside it).
        const bool margin_only = (dispcnt & (0x0100u << layer)) == 0 &&
                                 ((g_ws_margin_only_layers >> layer) & 1u) != 0;
        if ((dispcnt & (0x0100u << layer)) == 0 && !margin_only) return;
        uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] | (io[cnt_off + 1] << 8));
        uint32_t char_base = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool color256 = (bgcnt & 0x0080u) != 0;
        uint32_t size_code = (bgcnt >> 14) & 0x3u;
        uint32_t bg_priority = bgcnt & 0x3u;
        uint32_t hofs = static_cast<uint16_t>(
            io[scroll_off] | (io[scroll_off + 1] << 8)) & 0x01FFu;
        uint32_t vofs = static_cast<uint16_t>(
            io[scroll_off + 2] | (io[scroll_off + 3] << 8)) & 0x01FFu;
        if (line_override_on && ((line_override.scroll_mask >> layer) & 1u)) {
            hofs = line_override.hofs[layer] & 0x01FFu;
            vofs = line_override.vofs[layer] & 0x01FFu;
        }
        uint32_t width_tiles = (size_code & 1u) ? 64u : 32u;
        uint32_t height_tiles = (size_code & 2u) ? 64u : 32u;
        uint32_t width_px = width_tiles * 8u;
        uint32_t height_px = height_tiles * 8u;
        uint32_t block_cols = width_tiles / 32u;
        // The HUD layout's effect layer (WsHudFrame::overlay_bg): never
        // composed; a native row hands its pixels (hardware sampling, native
        // columns, window gate included) and blend registers to the capture.
        if (hud && ((hud->overlay_bg >> layer) & 1u)) {
            if (!native_row || margin_only || !hud->overlay || !hud->overlay_bldcnt || !hud->overlay_bldalpha) return;
            *hud->overlay_bldcnt = bldcnt;
            *hud->overlay_bldalpha = bldalpha;
            for (uint32_t hx = 0; hx < kVanW; ++hx) {
                hud->overlay[hx] = 0;
                const uint32_t x = hx + ox;
                if (x >= out_w || !layer_enabled(x, layer)) continue;
                const uint32_t tex_x = (hx + hofs) & (width_px - 1u);
                const uint32_t tex_y = (static_cast<uint32_t>(y) + vofs) & (height_px - 1u);
                const uint32_t tile_x = tex_x >> 3, tile_y = tex_y >> 3;
                const uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
                const uint32_t map_off = screen_base + block * 0x800u + ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u;
                if (map_off + 1 >= 96u * 1024u) continue;
                const uint16_t entry = load_u16_le(&vram[map_off]);
                uint32_t px = tex_x & 7u, py = tex_y & 7u;
                if (entry & 0x0400u) px = 7u - px;
                if (entry & 0x0800u) py = 7u - py;
                const uint32_t tile_num = entry & 0x03FFu;
                uint32_t pal_idx;
                if (color256) {
                    const uint32_t a = char_base + tile_num * 64u + py * 8u + px;
                    if (a >= 96u * 1024u) continue;
                    pal_idx = vram[a];
                    if (!pal_idx) continue;
                } else {
                    const uint32_t a = char_base + tile_num * 32u + py * 4u + (px >> 1);
                    if (a >= 96u * 1024u) continue;
                    pal_idx = (px & 1u) ? (vram[a] >> 4) : (vram[a] & 0x0Fu);
                    if (!pal_idx) continue;
                    pal_idx |= ((entry >> 12) & 0x0Fu) << 4;
                }
                hud->overlay[hx] = 0x10000u | load_u16_le(&pal[pal_idx * 2]);
            }
            return;
        }
        // A HUD layer (HudLineCtx::bg_mask) is sampled only inside the native
        // picture, exactly as the hardware shows it: no margin/extra-row
        // continuation and no presentation remap. The HUD layout moves its
        // pixels afterwards (GbaPpu::compose_hud).
        const bool hud_layer = ((hud_bg_mask >> layer) & 1u) != 0;
        if (hud_layer && !native_row) return;
        if (margin_only && hud_layer) return;
        // Native columns of this row whose hardware content the game left
        // stale (g_ws_native_stale_provider): sampled through the tilemap
        // provider like margin pixels; only a replacement changes them.
        int stale_left = 0, stale_right = 0;
        if (native_row && !hud_layer && g_ws_native_stale_provider && g_ws_tilemap_provider &&
            g_ws_native_stale_provider(static_cast<int>(layer), y, &stale_left, &stale_right)) {
            stale_left = std::clamp(stale_left, 0, static_cast<int>(kVanW));
            stale_right = std::clamp(stale_right, 0, static_cast<int>(kVanW));
        } else {
            stale_left = stale_right = 0;
        }
        // Native columns, plain case (round 24 performance): no presentation
        // remap of this layer, no stale columns, not margin-only. Exactly the
        // per-pixel path below for hx 0..239 (sample = hardware column, no
        // provider), one tilemap entry and tile row per 8-px tile instead of
        // per pixel. GBARECOMP_WS_TILE_FAST=0: the per-pixel path for all.
        static const bool tile_fast_on = [] {
            const char* e = std::getenv("GBARECOMP_WS_TILE_FAST");
            return !(e && e[0] == '0');
        }();
        const bool native_fast = tile_fast_on && native_row && !margin_only && !stale_left && !stale_right &&
            (hud_layer || !(g_ws_bg_xy_provider && (g_ws_bg_xy_provider_layers & (1u << layer)))) &&
            (hud_layer || !(g_ws_bg_x_provider && (g_ws_bg_x_provider_layers & (1u << layer))));
        if (native_fast) {
            const uint32_t tex_y = (static_cast<uint32_t>(y) + vofs) & (height_px - 1u);
            const uint32_t tile_y = tex_y >> 3;
            const int key = static_cast<int>(bg_priority * 256u + 128u + layer);
            const bool first = (first_targets & (1u << layer)) != 0;
            const bool second_t = (second_targets & (1u << layer)) != 0;
            uint32_t hx = 0;
            while (hx < kVanW) {
                const uint32_t tex_x = (hx + hofs) & (width_px - 1u);
                const uint32_t tile_x = tex_x >> 3;
                const uint32_t px0 = tex_x & 7u;
                const uint32_t n = std::min<uint32_t>(8u - px0, kVanW - hx);
                const uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
                const uint32_t map_off = screen_base + block * 0x800u +
                    ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u;
                if (map_off + 1 >= 96u * 1024u) { hx += n; continue; }
                const uint16_t entry = load_u16_le(&vram[map_off]);
                const uint32_t tile_num = entry & 0x03FFu;
                const bool hflip = (entry & 0x0400u) != 0;
                uint32_t py = tex_y & 7u;
                if (entry & 0x0800u) py = 7u - py;
                const uint32_t bank = ((entry >> 12) & 0x0Fu) << 4;
                for (uint32_t i = 0; i < n; ++i) {
                    const uint32_t x = hx + i + ox;
                    if (x >= out_w || !layer_enabled(x, layer)) continue;
                    uint32_t px = px0 + i;
                    if (hflip) px = 7u - px;
                    uint8_t pal_idx;
                    if (color256) {
                        const uint32_t a = char_base + tile_num * 64u + py * 8u + px;
                        if (a >= 96u * 1024u) continue;
                        pal_idx = vram[a];
                        if (!pal_idx) continue;
                    } else {
                        const uint32_t a = char_base + tile_num * 32u + py * 4u + (px >> 1);
                        if (a >= 96u * 1024u) continue;
                        const uint8_t packed = vram[a];
                        const uint8_t nib = (px & 1u) ? (packed >> 4) : (packed & 0x0Fu);
                        if (!nib) continue;
                        pal_idx = static_cast<uint8_t>(nib | bank);
                    }
                    submit(x, load_u16_le(&pal[pal_idx * 2]), key, static_cast<uint8_t>(layer),
                           blend_enabled(x) && first, second_t, hud_layer);
                }
                hx += n;
            }
        }
        // g_ws_tilemap_run_provider: the last margin answer and the columns
        // [run_lo, run_hi) of row run_y it stands for (this layer and row only).
        int run_y = std::numeric_limits<int>::min(), run_lo = 0, run_hi = 0, run_action = 0;
        uint16_t run_ext = 0;
        for (uint32_t x = 0; x < out_w; ++x) {
            int hx = static_cast<int>(x) - static_cast<int>(ox);
            if (native_fast && hx >= 0 && hx < static_cast<int>(kVanW)) continue;   // done above
            if (hud_layer && (hx < 0 || hx >= static_cast<int>(kVanW))) continue;
            if (margin_only && native_row && hx >= 0 && hx < static_cast<int>(kVanW)) continue;
            // A continued window (wcont) decides the margins like the
            // hardware would: its control applies to authored layers too.
            const bool authored_margin = g_ws_authored_margin_layers && !margins_follow_control &&
                (!native_row || hx < 0 || hx >= static_cast<int>(kVanW));
            // Minish supplies room-map entries for margins independently of
            // the native 240px WIN0/WIN1 HUD/dialog masks. Ignore only their
            // regular-BG layer gate there; unsupported UI BGs still fail in
            // the provider below, so they cannot repeat.
            int sample_hx = hx;
            int sample_y = y;
            bool remapped = false;
            bool xy_remapped = false;
            if (!hud_layer && g_ws_bg_xy_provider && (g_ws_bg_xy_provider_layers & (1u << layer))) {
                int provided_x = hx, provided_y = y;
                const int action = g_ws_bg_xy_provider(layer, hx, y, &provided_x, &provided_y);
                if (action < 0) continue;
                if (action > 0) {
                    sample_hx = provided_x; sample_y = provided_y;
                    remapped = xy_remapped = true;
                }
            }
            if (!layer_enabled(x, layer) && !authored_margin && !xy_remapped) continue;
            if (!hud_layer && g_ws_bg_x_provider &&
                (g_ws_bg_x_provider_layers & (1u << layer)) && !remapped) {
                int provided_hx = hx;
                const int action = g_ws_bg_x_provider(
                    static_cast<int>(layer), static_cast<int>(x),
                    static_cast<int>(y), &provided_hx);
                if (action < 0) continue;
                if (action > 0) { sample_hx = provided_hx; remapped = true; }
            }
            // A remapped margin sample continues an authentic viewport
            // column, so gate it by that column's own window control instead
            // of the margin's WINOUT fallback. Otherwise reflected
            // continuations vanish exactly when a guest window covers the
            // scenery they mirror (e.g. battle arenas whose WINOUT drops the
            // world layer behind HUD windows). Non-remapped margins keep the
            // established WINOUT/fail-closed behavior.
            if (remapped && (xy_remapped || hx < 0 || hx >= static_cast<int>(kVanW)) &&
                sample_hx >= 0 && sample_hx < static_cast<int>(kVanW) &&
                (window_control_at_xy(sample_hx, sample_y) & (1u << layer)) == 0)
                continue;
            uint32_t tex_x = static_cast<uint32_t>(
                                 sample_hx + static_cast<int>(hofs)) &
                             (width_px - 1u);
            uint32_t tex_y = (sample_y + vofs) & (height_px - 1u);
            uint32_t tile_x = tex_x >> 3;
            uint32_t tile_y = tex_y >> 3;
            uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
            uint32_t map_off = screen_base + block * 0x800u +
                ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u;
            if (map_off + 1 >= 96u * 1024u) continue;
            uint16_t entry = load_u16_le(&vram[map_off]);
            bool host_tile = false;   // kWsTilemapHostTile: pixels from g_ws_host_tiles
            // Widescreen margin (hardware column outside 0..239): the 256px ring
            // entry here is the wrapped/aliased seam. If the sidecar can supply
            // the true off-screen world tile, use it; if it's armed but has no
            // data, leave the pixel transparent (no seam) rather than draw the
            // wrap. With no sidecar, keep vanilla wide behavior.
            if (sample_hx < 0 || sample_hx >= 240 || sample_y < 0 || sample_y >= 160) {
                if (g_ws_tilemap_provider) {
                    uint16_t ext = 0;
                    int action;
                    if (!g_ws_tilemap_run_provider || per_pixel) {
                        action = g_ws_tilemap_provider(
                            static_cast<int>(layer), sample_hx,
                            sample_y, &ext);
                    } else if (sample_y == run_y && sample_hx >= run_lo && sample_hx < run_hi) {
                        action = run_action;
                        ext = run_ext;
                    } else {
                        int run = 1;
                        action = g_ws_tilemap_run_provider(
                            static_cast<int>(layer), sample_hx,
                            sample_y, &ext, &run);
                        run_y = sample_y;
                        run_lo = sample_hx;
                        run_hi = sample_hx + std::max(1, run);
                        run_action = action;
                        run_ext = ext;
                    }
                    if (action == kWsTilemapReplace) {
                        entry = ext;
                    } else if (action == kWsTilemapHostTile && !color256 && g_ws_host_tiles &&
                               (ext & 0x03FFu) < g_ws_host_tile_count) {
                        entry = ext;
                        host_tile = true;
                    } else if (action != kWsTilemapKeepWrapped) {
                        continue;
                    }
                }
            } else if ((stale_left || stale_right) && !remapped &&
                       (sample_hx < stale_left ||
                        sample_hx >= static_cast<int>(kVanW) - stale_right)) {
                uint16_t ext;
                const int action = g_ws_tilemap_provider(static_cast<int>(layer), sample_hx, sample_y, &ext);
                if (action == kWsTilemapReplace) {
                    entry = ext;
                } else if (action == kWsTilemapHostTile && !color256 && g_ws_host_tiles &&
                           (ext & 0x03FFu) < g_ws_host_tile_count) {
                    // a host tile for a stale native column too (the margins'
                    // own answer, so the picture continues them without a seam)
                    entry = ext;
                    host_tile = true;
                }
            }
            uint32_t tile_num = entry & 0x03FFu;
            bool hflip = (entry & 0x0400u) != 0;
            bool vflip = (entry & 0x0800u) != 0;
            uint32_t palette_bank = (entry >> 12) & 0x0Fu;
            uint32_t px = tex_x & 7u;
            uint32_t py = tex_y & 7u;
            if (hflip) px = 7u - px;
            if (vflip) py = 7u - py;
            uint8_t pal_idx = 0;
            if (host_tile) {
                const uint8_t packed = g_ws_host_tiles[tile_num * 32u + py * 4u + (px >> 1)];
                pal_idx = (px & 1u) ? (packed >> 4) : (packed & 0x0Fu);
                pal_idx = static_cast<uint8_t>(pal_idx | static_cast<uint8_t>(palette_bank << 4));
            } else if (color256) {
                uint32_t tile_addr = char_base + tile_num * 64u + py * 8u + px;
                if (tile_addr >= 96u * 1024u) continue;
                pal_idx = vram[tile_addr];
            } else {
                uint32_t tile_addr = char_base + tile_num * 32u + py * 4u + (px >> 1);
                if (tile_addr >= 96u * 1024u) continue;
                uint8_t packed = vram[tile_addr];
                pal_idx = (px & 1u) ? (packed >> 4) : (packed & 0x0Fu);
                pal_idx = static_cast<uint8_t>(
                    pal_idx | static_cast<uint8_t>(palette_bank << 4));
            }
            if ((pal_idx & (color256 ? 0xFFu : 0x0Fu)) == 0) continue;
            const uint16_t color = load_u16_le(&pal[pal_idx * 2]);
            const bool sample_blend = xy_remapped
                ? (window_control_at_xy(sample_hx, sample_y) & 0x20) != 0
                : blend_enabled(x);
            submit(x, color,
                   static_cast<int>(bg_priority * 256u + 128u + layer),
                   static_cast<uint8_t>(layer),
                   sample_blend && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0, hud_layer);
        }
    };
    auto render_affine_bg = [&](uint32_t layer, uint32_t cnt_off,
                                uint32_t param_off) {
        if (!native_row) return;
        if ((dispcnt & (0x0100u << layer)) == 0) return;
        uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] | (io[cnt_off + 1] << 8));
        uint32_t char_base   = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool wrap            = (bgcnt & 0x2000u) != 0;
        uint32_t size_code   = (bgcnt >> 14) & 0x3u;
        int bg_pixels = 128 << size_code;
        int bg_tiles  = bg_pixels / 8;
        int bg_priority = static_cast<int>(bgcnt & 0x3u);
        int32_t pa = read_s16(io, param_off + 0x00);
        int32_t pb = read_s16(io, param_off + 0x02);
        int32_t pc = read_s16(io, param_off + 0x04);
        int32_t pd = read_s16(io, param_off + 0x06);
        int32_t refx = read_s28_ref(io, param_off + 0x08);
        int32_t refy = read_s28_ref(io, param_off + 0x0C);
        // Extrapolate from the scanline reference using the signed logical x:
        // output column 0 is hardware x = -ox, so pre-advance by (-ox)*PA/PC.
        int32_t xt = refx + static_cast<int32_t>(y) * pb +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pa;
        int32_t yt = refy + static_cast<int32_t>(y) * pd +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pc;
        const bool filter =
            g_ws_affine_filter_enabled &&
            g_ws_affine_filter_provider &&
            g_ws_affine_filter_provider(
                static_cast<int>(layer), static_cast<int>(y));
        auto sample_color = [&](int32_t tex_x, int32_t tex_y,
                                uint16_t* out_color) -> bool {
            if (wrap) {
                tex_x &= (bg_pixels - 1);
                tex_y &= (bg_pixels - 1);
            } else if (tex_x < 0 || tex_x >= bg_pixels ||
                       tex_y < 0 || tex_y >= bg_pixels) {
                return false;
            }
            const uint32_t map_off =
                screen_base + (tex_y >> 3) * bg_tiles + (tex_x >> 3);
            if (map_off >= 96u * 1024u) return false;
            const uint8_t tile_index = vram[map_off];
            const uint32_t tile_addr =
                char_base + tile_index * 64u +
                (tex_y & 7) * 8 + (tex_x & 7);
            if (tile_addr >= 96u * 1024u) return false;
            const uint8_t pal_idx = vram[tile_addr];
            if (pal_idx == 0) return false;
            *out_color = load_u16_le(&pal[pal_idx * 2]);
            return true;
        };
        for (uint32_t x = 0; x < out_w; ++x) {
            const int32_t sample_x = xt;
            const int32_t sample_y = yt;
            xt += pa;
            yt += pc;
            if (!layer_enabled(x, layer)) continue;
            const int32_t tex_x = sample_x >> 8;
            const int32_t tex_y = sample_y >> 8;
            uint16_t color = 0;
            if (!filter) {
                if (!sample_color(tex_x, tex_y, &color)) continue;
            } else {
                uint16_t c00 = 0, c10 = 0, c01 = 0, c11 = 0;
                if (!sample_color(tex_x, tex_y, &c00)) continue;
                if (sample_color(tex_x + 1, tex_y, &c10) &&
                    sample_color(tex_x, tex_y + 1, &c01) &&
                    sample_color(tex_x + 1, tex_y + 1, &c11)) {
                    const uint32_t fx =
                        static_cast<uint32_t>(sample_x) & 0xFFu;
                    const uint32_t fy =
                        static_cast<uint32_t>(sample_y) & 0xFFu;
                    const uint32_t ix = 256u - fx;
                    const uint32_t iy = 256u - fy;
                    const uint32_t w00 = ix * iy;
                    const uint32_t w10 = fx * iy;
                    const uint32_t w01 = ix * fy;
                    const uint32_t w11 = fx * fy;
                    auto blend_channel = [&](unsigned shift) {
                        const uint32_t sum =
                            ((c00 >> shift) & 31u) * w00 +
                            ((c10 >> shift) & 31u) * w10 +
                            ((c01 >> shift) & 31u) * w01 +
                            ((c11 >> shift) & 31u) * w11;
                        return (sum + 0x8000u) >> 16;
                    };
                    color = static_cast<uint16_t>(
                        blend_channel(0) |
                        (blend_channel(5) << 5) |
                        (blend_channel(10) << 10));
                } else {
                    color = c00;
                }
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };
    // Bitmap BG modes 3/4/5 — see the commentary on render_bitmap_bg in
    // render_scanline_internal above for the format/transparency rules.
    // A bitmap has a fixed width (240, or 160 in mode 5), so there is no
    // extra image data to reveal in the expanded margins: the affine
    // pre-advance by -ox places the bitmap exactly where it belongs and the
    // margins fall outside its bounds, staying backdrop.
    auto render_bitmap_bg = [&]() {
        if (!native_row) return;
        if ((dispcnt & 0x0400u) == 0) return;   // DISPCNT bit10 = BG2 enable
        constexpr uint32_t layer = 2;
        uint16_t bgcnt = static_cast<uint16_t>(io[0x0C] | (io[0x0D] << 8));
        int bg_priority = static_cast<int>(bgcnt & 0x3u);

        const bool     direct = (bg_mode != 4);
        const int      bmp_w  = (bg_mode == 5) ? 160 : 240;
        const int      bmp_h  = (bg_mode == 5) ? 128 : 160;
        const uint32_t bpp    = direct ? 2u : 1u;
        const uint32_t frame_base =
            (bg_mode != 3 && (dispcnt & 0x0010u) != 0) ? 0xA000u : 0x0000u;

        int32_t pa   = read_s16(io, 0x20);
        int32_t pb   = read_s16(io, 0x22);
        int32_t pc   = read_s16(io, 0x24);
        int32_t pd   = read_s16(io, 0x26);
        int32_t refx = read_s28_ref(io, 0x28);
        int32_t refy = read_s28_ref(io, 0x2C);
        int32_t xt = refx + static_cast<int32_t>(y) * pb +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pa;
        int32_t yt = refy + static_cast<int32_t>(y) * pd +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pc;
        for (uint32_t x = 0; x < out_w; ++x) {
            int32_t tex_x = xt >> 8;
            int32_t tex_y = yt >> 8;
            xt += pa;
            yt += pc;
            if (!layer_enabled(x, layer)) continue;
            if (tex_x < 0 || tex_x >= bmp_w || tex_y < 0 || tex_y >= bmp_h)
                continue;
            const uint32_t off = frame_base +
                (static_cast<uint32_t>(tex_y) * static_cast<uint32_t>(bmp_w) +
                 static_cast<uint32_t>(tex_x)) * bpp;
            if (off + bpp > 96u * 1024u) continue;
            uint16_t color;
            if (direct) {
                color = load_u16_le(&vram[off]);
            } else {
                uint8_t pal_idx = vram[off];
                if (pal_idx == 0) continue;
                color = load_u16_le(&pal[pal_idx * 2]);
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };
    if (bg_mode == 0) {
        render_regular_bg(3, 0x0E, 0x1C);
        render_regular_bg(2, 0x0C, 0x18);
        render_regular_bg(1, 0x0A, 0x14);
        render_regular_bg(0, 0x08, 0x10);
    } else if (bg_mode == 1) {
        render_affine_bg(2, 0x0C, 0x20);
        render_regular_bg(1, 0x0A, 0x14);
        render_regular_bg(0, 0x08, 0x10);
    } else if (bg_mode == 2) {
        render_affine_bg(3, 0x0E, 0x30);
        render_affine_bg(2, 0x0C, 0x20);
    } else if (bg_mode <= 5) {
        // Modes 6/7 are prohibited (GBATEK); leave them backdrop-only.
        render_bitmap_bg();
    }

    // Keep the bounded native-screen overlay in the centered hardware
    // viewport when adaptive view expansion is active. It deliberately does
    // not extend into either margin: its coordinates are still the canonical
    // 240x160 GBA screen domain. As in the faithful path, it is synthetic BG2
    // for window/effect handling, is below guest OBJ, and disappears whenever
    // a full foreign background has been published.
    if (foreign_presentation_internal::background() == nullptr) {
        if (const auto* overlay = foreign_presentation_internal::screen_overlay();
            valid_foreign_screen_overlay(overlay)) {
            const int left = static_cast<int>(ox) + overlay->x;
            const int top_y = overlay->y;
            for (unsigned oy = 0; oy < overlay->height; ++oy) {
                const int screen_y = top_y + static_cast<int>(oy);
                if (screen_y != static_cast<int>(y)) continue;
                for (unsigned ix = 0; ix < overlay->width; ++ix) {
                    const int screen_x = left + static_cast<int>(ix);
                    if (screen_x < 0 || screen_x >= static_cast<int>(out_w))
                        continue;
                    const unsigned x = static_cast<unsigned>(screen_x);
                    if (!layer_enabled(x, 2)) continue;
                    const std::size_t source =
                        static_cast<std::size_t>(oy) * overlay->stride + ix;
                    const std::uint8_t alpha = overlay->alpha_q4[source];
                    if (alpha == 0 || alpha > 16) continue;
                    const PixelCandidate old_top = top[x];
                    PixelCandidate cand;
                    cand.color = blend_alpha_gba555(overlay->pixels[source],
                                                     old_top.color, alpha,
                                                     16u - alpha);
                    cand.key = 0x10000;
                    cand.layer = 2;
                    cand.target1 = blend_enabled(x) &&
                        ((first_targets & (1u << 2)) != 0);
                    cand.target2 = (second_targets & (1u << 2)) != 0;
                    cand.valid = true;
                    top[x] = cand;
                    second[x] = old_top;
                }
            }
        }
    }

    if (native_row && (dispcnt & 0x1000u)) {
        constexpr uint32_t obj_tile_base = 0x10000u;
        bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;
        const uint8_t* obj_pal = pal + 0x200;
        for (int idx = 127; idx >= 0; --idx) {
            const uint8_t* entry = oam + idx * 8;
            uint16_t attr0 = load_u16_le(&entry[0]);
            uint16_t attr1 = load_u16_le(&entry[2]);
            uint16_t attr2 = load_u16_le(&entry[4]);
            bool rot_scale = (attr0 & 0x0100u) != 0;
            bool disable_or_double = (attr0 & 0x0200u) != 0;
            if (!rot_scale && disable_or_double) continue;
            uint32_t obj_mode = (attr0 >> 10) & 0x3u;
            if (obj_mode == 2 || obj_mode == 3) continue;
            uint32_t shape = (attr0 >> 14) & 0x3u;
            if (shape >= 3) continue;
            uint32_t size  = (attr1 >> 14) & 0x3u;
            int sw = kSpriteWH[shape][size][0];
            int sh = kSpriteWH[shape][size][1];
            int sy = static_cast<int>(attr0 & 0xFFu);
            // OAM X is normally signed 9-bit. An opted-in game may reinterpret
            // values that its widened guest writer emitted beyond hardware X.
            const int raw_sx = static_cast<int>(attr1 & 0x1FFu);
            int sx = raw_sx;
            if (sy >= 160) sy -= 256;
            if (g_ws_obj_attr_y_provider) {
                int placed_y = sy;
                if (g_ws_obj_attr_y_provider(idx, attr0, attr1, attr2, &placed_y)) sy = placed_y;
            }
            // Set when the game placed this sprite relative to the OUTPUT
            // (kWsObjOutputAnchored): the native-column clip does not apply.
            bool output_anchored = false;
            auto resolve_sx = [&] {
                int provided_sx = sx;
                int placed = g_ws_obj_attr_x_provider
                    ? g_ws_obj_attr_x_provider(idx, attr0, attr1, attr2, &provided_sx)
                    : 0;
                if (placed) {
                    sx = provided_sx;
                    output_anchored = placed == kWsObjOutputAnchored;
                } else if (g_ws_obj_x_provider &&
                    g_ws_obj_x_provider(raw_sx, &provided_sx)) {
                    sx = provided_sx;
                } else if (sx & 0x100) {
                    sx -= 0x200;
                }
            };
            const bool obj_focus_active =
                valid_foreign_obj_focus(foreign_presentation_internal::obj_focus());
            bool color256 = (attr0 & 0x2000u) != 0;
            uint32_t tile_num = attr2 & 0x3FFu;
            if (bg_mode >= 3 && tile_num < 512u) continue;
            uint32_t palette_bank = (attr2 >> 12) & 0xFu;
            int tiles_w = sw / 8;
            int tiles_h = sh / 8;
            int priority = static_cast<int>((attr2 >> 10) & 0x3u);
            // Composite key (lower = front). Per-priority stride 256 with OBJ in
            // [p*256, p*256+127] (tie-break by OAM idx) and BG in [p*256+128,
            // p*256+131] (tie-break by layer) yields the exact GBA order
            // OBJ0<BG0<OBJ1<BG1<OBJ2<BG2<OBJ3<BG3: an OBJ is in front of a same-
            // priority BG, but a BG of priority p sits in front of any OBJ of
            // priority p+1 (this is what lets the player walk BEHIND roof/tree
            // tops). The stride MUST exceed 128 so OBJ idx (0..127) can't bleed
            // into the next priority's BG band.
            int key = priority * 256 + idx;
            if (g_ws_obj_order_provider) {
                const int ord = g_ws_obj_order_provider(idx);
                if (ord >= 0 && ord < 128) key = priority * 256 + ord;
                // (ord >> 8) - 1 = a priority to sort with (1..4 -> 0..3), ord & 127 its order
                else if (ord >= 0x100 && ord < 0x500) key = ((ord >> 8) - 1) * 256 + (ord & 127);
            }
            bool obj_target2 = (second_targets & (1u << 4)) != 0;
            const bool obj_is_hud = hud_obj && hud_obj[idx];
            auto emit_obj = [&](int tex_x, int tex_y, int screen_x) {
                if (screen_x < 0 || screen_x >= static_cast<int>(out_w)) return;
                // Opt-in policy: hardware-faithful OBJ placement only within
                // the native viewport; margin columns never show sprites the
                // guest believed were off-screen.
                if (g_ws_obj_native_clip && !output_anchored &&
                    (screen_x < static_cast<int>(ox) ||
                     screen_x >= static_cast<int>(ox) + static_cast<int>(kVanW)))
                    return;
                if (!layer_enabled(static_cast<uint32_t>(screen_x), 4)) return;
                int tile_x_in_sprite = tex_x >> 3;
                int tile_y_in_sprite = tex_y >> 3;
                int px_in_tile = tex_x & 7;
                int py_in_tile = tex_y & 7;
                uint32_t this_tile;
                if (obj_1d_mapping) {
                    this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                            (color256 ? 2u : 1u);
                } else {
                    this_tile = tile_num + (tile_y_in_sprite * 32u) +
                                tile_x_in_sprite * (color256 ? 2u : 1u);
                }
                uint32_t tile_off = obj_tile_base + this_tile * 32u;
                uint8_t pal_index;
                if (color256) {
                    uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
                    if (off + 1 > 96u * 1024u) return;
                    pal_index = vram[off];
                    if (pal_index == 0) return;
                } else {
                    uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
                    if (off + 1 > 96u * 1024u) return;
                    uint8_t b = vram[off];
                    pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
                    if (pal_index == 0) return;
                    pal_index = static_cast<uint8_t>(pal_index | (palette_bank << 4));
                }
                const uint16_t color = load_u16_le(&obj_pal[pal_index * 2]);
                uint32_t ux = static_cast<uint32_t>(screen_x);
                bool t1 = blend_enabled(ux) && obj_mode == 1;
                submit(ux, color, key, 4, t1, obj_target2, obj_is_hud);
            };
            if (rot_scale) {
                int bw = disable_or_double ? sw * 2 : sw;
                int bh = disable_or_double ? sh * 2 : sh;
                // Preserve the existing callback timing exactly while focus
                // is inactive. When active, resolve the game-owned widened X
                // first, then apply pure data-only focus before clipping.
                if (obj_focus_active) {
                    resolve_sx();
                    if (apply_foreign_obj_focus(&sx, &sy, bw, bh, tile_num,
                                                false, static_cast<uint32_t>(idx)).action ==
                        ForeignObjFocusAction::kSuppress) continue;
                }
                int j = static_cast<int>(y) - sy;
                if (j < 0 || j >= bh) continue;
                if (!obj_focus_active) resolve_sx();
                int affine_group = (attr1 >> 9) & 0x1Fu;
                const uint8_t* ag = oam + affine_group * 0x20u;
                int32_t pa = read_s16(ag, 0x06);
                int32_t pb = read_s16(ag, 0x0E);
                int32_t pc = read_s16(ag, 0x16);
                int32_t pd = read_s16(ag, 0x1E);
                int half_bw = bw >> 1;
                int half_bh = bh >> 1;
                int half_sw = sw >> 1;
                int half_sh = sh >> 1;
                int dy = j - half_bh;
                for (int i = 0; i < bw; ++i) {
                    int dx = i - half_bw;
                    int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                    int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                    if (tex_x < 0 || tex_x >= sw) continue;
                    if (tex_y < 0 || tex_y >= sh) continue;
                    emit_obj(tex_x, tex_y, sx + i + static_cast<int>(ox));
                }
                continue;
            }
            ForeignObjFocusResult focus_result;
            if (obj_focus_active) {
                resolve_sx();
                focus_result =
                    apply_foreign_obj_focus(&sx, &sy, sw, sh, tile_num, true,
                                            static_cast<uint32_t>(idx));
                if (focus_result.action == ForeignObjFocusAction::kSuppress) continue;
            }
            const int draw_w = scaled_extent(sw, focus_result.scale_q8_8);
            const int draw_h = scaled_extent(sh, focus_result.scale_q8_8);
            int line = static_cast<int>(y) - sy;
            if (line < 0 || line >= draw_h) continue;
            if (!obj_focus_active) resolve_sx();
            bool hflip = (attr1 & 0x1000u) != 0;
            bool vflip = (attr1 & 0x2000u) != 0;
            const int source_y = nearest_source_pixel(line, sh, draw_h);
            int ty = source_y >> 3;
            int py = source_y & 7;
            int src_ty = vflip ? (tiles_h - 1 - ty) : ty;
            int src_py = vflip ? (7 - py) : py;
            for (int dx = 0; dx < draw_w; ++dx) {
                const int source_x = nearest_source_pixel(dx, sw, draw_w);
                const int tx = source_x >> 3;
                int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
                const int px = source_x & 7;
                int src_px = hflip ? (7 - px) : px;
                emit_obj(src_tx * 8 + src_px, src_ty * 8 + src_py,
                         sx + dx + static_cast<int>(ox));
            }
        }
    }

    uint32_t bldy = static_cast<uint32_t>(io[0x54] | (io[0x55] << 8)) & 0x1Fu;
    if (bldy > 16u) bldy = 16u;
    if ((dispcnt & 0x1000u) && g_ws_obj_margin_provider && !g_ws_pillarbox) {
        int left = 0, width = 0;
        const auto* pixels = g_ws_obj_margin_provider(static_cast<int>(y), &left, &width);
        if (pixels && width > 0 && width <= static_cast<int>(GbaPpu::kMaxRenderWidth) &&
            left >= -static_cast<int>(GbaPpu::kMaxRenderWidth) &&
            left <= static_cast<int>(GbaPpu::kMaxRenderWidth)) {
            for (int i = 0; i < width; ++i) {
                const int hx = left + i, x = hx + static_cast<int>(ox);
                if (native_row && hx >= 0 && hx < 240) {
                    // Inside the native picture: never composed; on a HUD
                    // capture (opt-in) a candidate for the world under HUD
                    // pixels only, ordered like an OBJ (never a first target).
                    const auto& pixel = pixels[i];
                    // Opt-in (g_ws_obj_margin_native): a provider pixel whose
                    // order carries bit 7 is composed like a hardware OBJ of
                    // key priority*256 + (order & 127): behind BGs of a lower
                    // priority number, dropped where the window disables OBJ.
                    // The provider has applied any fade itself (no first
                    // target). An unflagged pixel is never composed here.
                    if (g_ws_obj_margin_native && (pixel.order & 0x80) && !(pixel.color & 0x8000) && pixel.priority <= 3 &&
                        x >= 0 && x < static_cast<int>(out_w) && layer_enabled(static_cast<uint32_t>(x), 4)) {
                        submit(static_cast<uint32_t>(x), pixel.color, pixel.priority * 256 + (pixel.order & 127), 4,
                               false, (second_targets & (1u << 4)) != 0);
                        continue;
                    }
                    if (!capture || !g_ws_obj_margin_under_hud || (pixel.color & 0x8000) || pixel.priority > 3)
                        continue;
                    const int key = pixel.priority * 256 + (pixel.order & 127);
                    const WorldCandidate c{pixel.color, key, false, (second_targets & (1u << 4)) != 0, 4, true};
                    if (key < world[hx].key) { world2[hx] = world[hx]; world[hx] = c; }
                    else if (key < world2[hx].key) world2[hx] = c;
                    continue;
                }
                if (x < 0 || x >= static_cast<int>(out_w)) continue;
                const auto& pixel = pixels[i];
                // Authored world margins are independent of native HUD/window
                // rectangles, just like the regular-BG providers above. A
                // game's WINOUT often disables OBJ beyond the stock screen.
                // A continued window (wcont) applies here too.
                if ((pixel.color & 0x8000) || pixel.priority > 3 ||
                    (!layer_enabled(x, 4) && (!g_ws_authored_margin_layers || margins_follow_control))) continue;
                submit(x, pixel.color, pixel.priority * 256 + (pixel.order & 127), 4,
                       false, (second_targets & (1u << 4)) != 0);
            }
        }
    }
    for (uint32_t x = 0; x < out_w; ++x) {
        uint8_t* dst = row + x * 3;
        // OBJ-only presentations (notably the real GBA BIOS logo) author the
        // whole backdrop through palette entry 0. There is no regular-BG
        // alias to protect in the margins, so preserve that authentic color
        // instead of replacing it with policy black; OBJ remains centered.
        const bool palette_backdrop_only = (dispcnt & 0x0F00u) == 0u;
        // Pillarbox policy: black out the margin columns on non-overworld
        // screens so menus/battles are letterboxed, not garbled.
        const bool left_margin = x < ox;
        const bool right_margin = x >= ox + 240u;
        if ((black_nonuniform_window_margins &&
             (left_margin || right_margin)) ||
            (!palette_backdrop_only &&
             ((g_ws_pillarbox && (left_margin || right_margin)) ||
              (g_ws_pillarbox_left && left_margin) ||
              (g_ws_pillarbox_right && right_margin)))) {
            dst[0] = dst[1] = dst[2] = 0;
            continue;
        }
        // Alpha blend top (1st target) with the layer below (2nd target). Per
        // GBATEK this occurs when effect==1 OR top is a semi-transparent OBJ
        // (mode 1 forces alpha regardless of BLDCNT). NOT gated on EVA!=0:
        // EVA=0/EVB=16 is a valid blend (1st target fully fades into the 2nd) —
        // the Oak-intro character fade endpoint that previously snapped back to
        // opaque, leaving body/feet (BG2 + semi-transparent OBJ) out of sync.
        bool alpha_blended = false;
        if ((effect == 1 || top[x].layer == 4) &&
            top[x].target1 && second[x].valid && second[x].target2 &&
            !(top[x].layer == 4 && second[x].layer == 4)) {
            const uint16_t blended = blend_alpha_gba555(
                top[x].color, second[x].color,
                bldalpha & 0x1Fu, (bldalpha >> 8) & 0x1Fu);
            to_rgb888(blended, dst);
            alpha_blended = true;
        } else if ((effect == 2u || effect == 3u) && bldy != 0u && top[x].target1) {
            const uint16_t adjusted = effect == 2u
                ? brighten_gba555(top[x].color, bldy)
                : darken_gba555(top[x].color, bldy);
            to_rgb888(adjusted, dst);
        } else {
            to_rgb888(top[x].color, dst);   // a candidate keeps its BGR555 colour only
        }
        if (capture) {
            const uint32_t hx = x - ox;  // unsigned: margins wrap out of range
            if (hx < kVanW) {
                if (top[x].hud) {
                    hud_line_pixels = true;
                    hud->is_hud[hx] = 1;
                    // Which OAM entry won the pixel (hardware OBJ keys are
                    // priority * 256 + index; BG keys have bit 7 set).
                    if (hud->obj)
                        hud->obj[hx] = top[x].layer == 4 && (top[x].key & 0xFF) < 128
                            ? static_cast<uint8_t>((top[x].key & 0xFF) + 1) : 0;
                    std::memcpy(hud->color + hx * 3, dst, 3);
                    // The world under the HUD pixel, composed exactly like the
                    // final pixel above (alpha blend with the next world
                    // layer, else the brightness effect). Only a HUD pixel
                    // that itself blends cannot be reproduced: fail closed
                    // (flag 2).
                    const WorldCandidate& w = world[hx];
                    const WorldCandidate& w2 = world2[hx];
                    uint16_t wc = w.color;
                    if ((effect == 1 || w.layer == 4) && w.target1 && w2.valid && w2.target2 &&
                        !(w.layer == 4 && w2.layer == 4))
                        wc = blend_alpha_gba555(w.color, w2.color, bldalpha & 0x1Fu, (bldalpha >> 8) & 0x1Fu);
                    else if ((effect == 2u || effect == 3u) && bldy != 0u && w.target1)
                        wc = effect == 2u ? brighten_gba555(wc, bldy) : darken_gba555(wc, bldy);
                    to_rgb888(wc, hud->world + hx * 3);
                    if (alpha_blended)
                        hud_line_flags |= 2u;
                    if (track_under) {
                        // HUD under HUD: the frontmost HUD OBJ of another
                        // entry, and under a HUD OBJ the frontmost HUD BG.
                        const bool top_obj = top[x].layer == 4;
                        const UnderCandidate* uo = nullptr;
                        if (hud_obj1[hx].valid && !(top_obj && hud_obj1[hx].key == top[x].key)) uo = &hud_obj1[hx];
                        else if (hud_obj2[hx].valid && !(top_obj && hud_obj2[hx].key == top[x].key)) uo = &hud_obj2[hx];
                        uint8_t fl = 0;
                        if (uo && !uo->target1) {
                            fl |= 1u;
                            hud->under_obj[hx] = static_cast<uint8_t>((uo->key & 0xFF) + 1);
                            to_rgb888(uo->color, hud->under_obj_color + hx * 3);
                        }
                        const UnderCandidate& ub = hud_bg1[hx];
                        if (top_obj && ub.valid && !ub.target1) {
                            fl |= 2u;
                            to_rgb888(ub.color, hud->under_bg_color + hx * 3);
                            if ((fl & 1u) && uo->key < ub.key) fl |= 4u;
                        }
                        hud->under_flags[hx] = fl;
                    }
                } else if (alpha_blended && second[x].hud) {
                    hud_line_flags |= 2u;
                } else if (hud->uncover_bg && second[x].valid && second[x].hud && !second[x].target1 &&
                           ((second[x].layer == 4 && top[x].layer < 4 &&
                             ((hud->uncover_bg >> top[x].layer) & 1u)) ||
                            (top[x].layer == 4 && (hud->uncover_bg & 0x10u) && second[x].layer <= 4))) {
                    // A HUD OBJ pixel right under a world BG of uncover_bg,
                    // or (bit 4) a HUD OBJ / HUD BG pixel right under a world
                    // OBJ: its own colour (no blend: not a first target), the
                    // composed pixel as the world of its native place.
                    hud->is_hud[hx] = 2;
                    if (hud->obj)
                        hud->obj[hx] = (second[x].key & 0xFF) < 128
                            ? static_cast<uint8_t>((second[x].key & 0xFF) + 1) : 0;
                    to_rgb888(second[x].color, hud->color + hx * 3);
                    std::memcpy(hud->world + hx * 3, dst, 3);
                }
            }
        }
    }
    if (capture) {
        if (hud_line_pixels) {
            // A window fails the layout only where it can hide a HUD layer on
            // this line: a native column whose window control disables a HUD
            // BG, or OBJ while a HUD OBJ exists. Windows that keep every HUD
            // layer on (the HUD is then exactly what was captured) do not,
            // nor any window when the layout takes the HUD as clipped
            // (kWsHudWindowClip: a hidden HUD pixel is simply not HUD).
            if (any_window && !hud->window_clip) {
                unsigned hud_layers = hud_bg_mask;
                if (hud_obj)
                    for (int i = 0; i < 128; ++i)
                        if (hud_obj[i]) { hud_layers |= 0x10u; break; }
                for (uint32_t hx = 0; hx < kVanW; ++hx) {
                    const uint32_t x = hx + ox;
                    if (x < out_w && (window_controls[x] & hud_layers) != hud_layers) {
                        hud_line_flags |= 1u;
                        break;
                    }
                }
            }
            if (bg_mode != 0) hud_line_flags |= 4u;
        }
        *hud->flags = hud_line_flags;
    }
    return false;
}

// GBARECOMP_COMPOSE=check: every row composed by both, from the same buffers,
// and compared with everything the HUD capture keeps of it.
void render_scanline_check(uint8_t* rgb, int y, uint16_t dispcnt,
                           const uint8_t* io, const uint8_t* vram,
                           const uint8_t* oam, const uint8_t* pal,
                           uint32_t out_w, uint32_t ox, uint32_t oy,
                           const HudLineCtx* hud,
                           const GbaPpu::WindowContinuation* wcont, bool full_render) {
    struct Part { uint8_t* p; std::size_t n; const char* name; };
    std::vector<Part> parts;
    const auto add = [&](void* p, std::size_t n, const char* name) { if (p) parts.push_back({static_cast<uint8_t*>(p), n, name}); };
    add(rgb + (y + static_cast<int>(oy)) * out_w * 3, out_w * 3u, "row");
    if (hud && y >= 0 && y < static_cast<int>(GbaPpu::kScreenHeight)) {
        constexpr std::size_t w = GbaPpu::kScreenWidth;
        add(hud->color, w * 3, "hud.color"); add(hud->world, w * 3, "hud.world");
        add(hud->is_hud, w, "hud.is_hud"); add(hud->obj, w, "hud.obj"); add(hud->flags, 1, "hud.flags");
        add(hud->under_obj_color, w * 3, "hud.under_obj_color"); add(hud->under_obj, w, "hud.under_obj");
        add(hud->under_bg_color, w * 3, "hud.under_bg_color"); add(hud->under_flags, w, "hud.under_flags");
        add(hud->overlay, w * 4, "hud.overlay"); add(hud->overlay_bldcnt, 2, "hud.overlay_bldcnt");
        add(hud->overlay_bldalpha, 2, "hud.overlay_bldalpha");
    }
    std::vector<std::vector<uint8_t>> before, ref;
    for (const Part& q : parts) before.emplace_back(q.p, q.p + q.n);
    render_scanline_ref(rgb, y, dispcnt, io, vram, oam, pal, out_w, ox, oy, hud, wcont, full_render, false, true);
    for (const Part& q : parts) ref.emplace_back(q.p, q.p + q.n);
    for (std::size_t i = 0; i < parts.size(); ++i) std::memcpy(parts[i].p, before[i].data(), parts[i].n);
    const bool done = render_scanline_ref(rgb, y, dispcnt, io, vram, oam, pal, out_w, ox, oy, hud, wcont, full_render, true);
    static uint64_t rows = 0, fast_rows = 0, bad = 0;
    ++rows;
    fast_rows += done;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (std::memcmp(parts[i].p, ref[i].data(), parts[i].n) == 0) continue;
        std::size_t at = 0;
        while (parts[i].p[at] == ref[i][at]) ++at;
        if (++bad <= 200)
            std::fprintf(stderr, "[ppu:compose] DIFF y=%d %s byte=%zu ref=%02X fast=%02X dispcnt=%04X out_w=%u ox=%u full=%d bldcnt=%02X%02X\n",
                         y, parts[i].name, at, ref[i][at], parts[i].p[at], dispcnt, out_w, ox, full_render ? 1 : 0, io[0x51], io[0x50]);
        std::memcpy(parts[i].p, ref[i].data(), parts[i].n);
    }
    if (rows % 20000 == 0)
        std::fprintf(stderr, "[ppu:compose] check rows=%llu fast=%llu different=%llu\n",
                     static_cast<unsigned long long>(rows), static_cast<unsigned long long>(fast_rows),
                     static_cast<unsigned long long>(bad));
}

void render_scanline_wide(uint8_t* rgb, int y, uint16_t dispcnt,
                          const uint8_t* io, const uint8_t* vram,
                          const uint8_t* oam, const uint8_t* pal,
                          uint32_t out_w, uint32_t ox, uint32_t oy = 0,
                          const HudLineCtx* hud = nullptr,
                          const GbaPpu::WindowContinuation* wcont = nullptr,
                          bool full_render = false) {
    enum { kRef, kFast, kCheck };
    static const int mode = [] {
        const char* e = std::getenv("GBARECOMP_COMPOSE");
        return !e ? kFast : std::strcmp(e, "ref") == 0 ? kRef : std::strcmp(e, "check") == 0 ? kCheck : kFast;
    }();
    if (mode == kCheck)
        render_scanline_check(rgb, y, dispcnt, io, vram, oam, pal, out_w, ox, oy, hud, wcont, full_render);
    else
        render_scanline_ref(rgb, y, dispcnt, io, vram, oam, pal, out_w, ox, oy, hud, wcont, full_render, mode == kFast);
}

// HUD under HUD planes of native row `at` (pixel index of its first column)
// for a row context, when the capture's layout asks for them
// (resolve_hud_frame sized them).
template <class Capture>
void hud_under_rows(Capture& c, std::size_t at, HudLineCtx* ctx) {
    // The effect layer's row (WsHudFrame::overlay_bg; resolve_hud_frame sized it).
    if (c.frame.overlay_bg &&
        c.overlay.size() == static_cast<std::size_t>(GbaPpu::kScreenWidth) * GbaPpu::kScreenHeight) {
        const std::size_t y = at / GbaPpu::kScreenWidth;
        ctx->overlay = c.overlay.data() + at;
        ctx->overlay_bldcnt = &c.overlay_bldcnt[y];
        ctx->overlay_bldalpha = &c.overlay_bldalpha[y];
    }
    if (!(c.frame.uncover_bg & kWsUncoverHudUnderHud) ||
        c.under_flags.size() != static_cast<std::size_t>(GbaPpu::kScreenWidth) * GbaPpu::kScreenHeight)
        return;
    ctx->under_obj_color = c.under_obj_color.data() + at * 3u;
    ctx->under_obj = c.under_obj.data() + at;
    ctx->under_bg_color = c.under_bg_color.data() + at * 3u;
    ctx->under_flags = c.under_flags.data() + at;
}

}  // namespace

static bool hud_world_fill_row(const WsHudFrame& f, int out_y);

void GbaPpu::render(uint8_t* rgb,
                    uint16_t dispcnt,
                    const uint8_t* io,
                    const uint8_t* vram,
                    const uint8_t* oam,
                    const uint8_t* pal) const {
    if (!view_expanded()) {
        // Faithful path — literally unchanged from before view expansion existed.
        for (uint32_t y = 0; y < kScreenHeight; ++y) {
            render_scanline_internal(rgb, y, dispcnt, io, vram, oam, pal,
                                     kScreenWidth, kScreenHeight);
        }
        return;
    }
    const uint32_t ow = render_width();
    // Full re-renders (re-present after a state load, pause or view change)
    // resolve the per-frame placement themselves: the provider sees the state
    // being rendered, e.g. a just-restored one.
    uint32_t ox = extra_left_, oy = extra_top_;
    resolve_view_origin(&ox, &oy);
    rendered_left_ = ox;
    rendered_top_ = oy;
    g_ws_compose_origin = {static_cast<int>(ox), static_cast<int>(oy),
                           static_cast<int>(extra_left_), static_cast<int>(extra_top_),
                           static_cast<int>(ow), static_cast<int>(render_height())};
    // HUD layout for this composition (own capture: see HudCapture).
    WsHudFrame shown_layout{};
    const int hud_mode = resolve_full_render_hud(&shown_layout);
    const bool hud_on = hud_mode != 0;
    if (hud_mode == 1) capture_hud_overscan(hud_full_, dispcnt, vram, oam, pal);
    const int rows_above = static_cast<int>(oy);
    const int rows_below = static_cast<int>(render_height()) - static_cast<int>(kScreenHeight) - rows_above;
    const WsHudFrame& hud_layout = hud_mode == 2 ? shown_layout : hud_full_.frame;
    // kWsHudLineIo (hud_mode 1 only): native rows covered by a listed
    // mid-frame write are composed from a copy of the IO page with it applied.
    const int line_io_count = hud_mode == 1 && (hud_full_.frame.flags & kWsHudLineIo)
        ? std::min<int>(hud_full_.frame.line_io_count, kWsHudMaxLineIo) : 0;
    std::array<uint8_t, 0x60> line_io_page{};
    // Window continuation of the window this render shows (one register
    // value on every line).
    WindowContinuation full_cont;
    const WindowContinuation* wcont =
        full_render_window_continuation(dispcnt, io, &full_cont) ? &full_cont : nullptr;
    for (int y = -rows_above; y < static_cast<int>(kScreenHeight) + rows_below; ++y) {
        if (!hud_on) {
            render_scanline_wide(rgb, y, dispcnt, io, vram, oam, pal, ow, ox, oy, nullptr, wcont, true);
            continue;
        }
        const bool native_row = y >= 0 && y < static_cast<int>(kScreenHeight);
        if (!native_row && hud_world_fill_row(hud_layout, y + rows_above)) continue;
        const uint8_t* row_io = io;
        if (native_row && line_io_count) {
            bool patched = false;
            for (int k = 0; k < line_io_count; ++k) {
                const WsHudLineIo& p = hud_full_.frame.line_io[k];
                if (y < p.y0 || y >= p.y1 || p.offset >= 0x60 || (p.offset & 1)) continue;
                if (!patched) { std::memcpy(line_io_page.data(), io, line_io_page.size()); patched = true; }
                line_io_page[p.offset] = static_cast<uint8_t>(p.value & 0xFF);
                line_io_page[p.offset + 1] = static_cast<uint8_t>(p.value >> 8);
            }
            if (patched) row_io = line_io_page.data();
        }
        HudLineCtx ctx;
        ctx.bg_mask = hud_full_.frame.bg_mask;
        ctx.uncover_bg = hud_full_.frame.uncover_bg;
        ctx.window_clip = (hud_full_.frame.flags & kWsHudWindowClip) != 0;
        ctx.obj_hud = hud_full_.frame.obj_hud;
        ctx.overlay_bg = hud_full_.frame.overlay_bg & 0xFu;
        if (y >= 0 && y < static_cast<int>(kScreenHeight)) {
            const std::size_t at = static_cast<std::size_t>(y) * kScreenWidth;
            ctx.color = hud_full_.color.data() + at * 3u;
            ctx.world = hud_full_.world.data() + at * 3u;
            ctx.is_hud = hud_full_.is_hud.data() + at;
            ctx.obj = hud_full_.obj.data() + at;
            ctx.flags = &hud_full_.line_flags[static_cast<std::size_t>(y)];
            hud_under_rows(hud_full_, at, &ctx);
        }
        render_scanline_wide(rgb, y, dispcnt, row_io, vram, oam, pal, ow, ox, oy, &ctx, wcont, true);
    }
    // The authentic native crop before any HUD move (latch_framebuffer keeps
    // it for serialize(), like a scanline-composed latch).
    rendered_hud_ = hud_on;
    // g_ws_uniform_native_fill decides on the same authentic crop.
    const bool uniform_check = g_ws_uniform_native_fill && g_ws_pillarbox;
    if (hud_on || uniform_check) {
        rendered_native_.resize(kFramebufferBytes);
        constexpr std::size_t kNativeStride = kScreenWidth * 3u;
        const std::size_t stride = static_cast<std::size_t>(ow) * 3u;
        for (std::size_t sy = 0; sy < kScreenHeight; ++sy)
            std::memcpy(rendered_native_.data() + sy * kNativeStride,
                        rgb + (sy + oy) * stride + static_cast<std::size_t>(ox) * 3u, kNativeStride);
    }
    if (hud_mode == 1)
        compose_hud(hud_full_, hud_full_.frame, rgb, ox, oy);
    else if (hud_mode == 2)
        compose_hud(hud_shown_, shown_layout, rgb, ox, oy, &hud_full_);
    // g_ws_uniform_native_fill: the authentic native picture (before any HUD
    // move) decides; the whole output is painted after the moves. The border
    // fill only on frames without a HUD layout (it paints the margins).
    if (uniform_check && !fill_uniform_native(rgb, rendered_native_.data(), kScreenWidth * 3u)) {
        if (!hud_on) fill_border_native(rgb, rendered_native_.data(), kScreenWidth * 3u, ox, oy);
        else clear_border_fill();
    }
    if (view_expanded() && g_ws_frame_post_provider)
        g_ws_frame_post_provider(rgb, static_cast<std::size_t>(ow) * 3u, static_cast<int>(ow),
                                 static_cast<int>(render_height()), static_cast<int>(ox), static_cast<int>(oy));
}

void GbaPpu::clear_border_fill() const {
    for (auto& c : border_fill_) c = -1;
    border_hold_ = 0;
}

bool GbaPpu::fill_border_native(uint8_t* rgb, const uint8_t* native, std::size_t native_stride, int left,
                                int top) const {
    const int w = static_cast<int>(render_width()), h = static_cast<int>(render_height());
    constexpr int kW = static_cast<int>(kScreenWidth), kH = static_cast<int>(kScreenHeight);
    if (!view_expanded() || !rgb || !native || left < 0 || top < 0 || left + kW > w || top + kH > h) {
        clear_border_fill();
        return false;
    }
    auto px = [&](int x, int y) {
        const uint8_t* p = native + static_cast<std::size_t>(y) * native_stride + static_cast<std::size_t>(x) * 3u;
        return static_cast<int32_t>(p[0] | (p[1] << 8) | (p[2] << 16));
    };
    // Edges: 0 top (row 0), 1 bottom (row 159), 2 left (column 0), 3 right
    // (column 239), each over its whole length (the corners count for both).
    auto at = [&](int e, int i) {
        return e == 0 ? px(i, 0) : e == 1 ? px(i, kH - 1) : e == 2 ? px(0, i) : px(kW - 1, i);
    };
    auto count = [&](int e, int32_t c) {
        const int len = e < 2 ? kW : kH;
        int n = 0;
        for (int i = 0; i < len; ++i) n += at(e, i) == c;
        return n;
    };
    // Banded edge: one run of a colour, two, or three whose middle run is the
    // longest (bands at the ends, e.g. the flash before the title: column 0
    // is black, white, black, the black rows a letterbox). Every edge banded:
    // each margin pixel continues the native edge pixel nearest to it, so a
    // band keeps its exact height across the output.
    auto banded = [&](int e) {
        const int len = e < 2 ? kW : kH;
        int runs = 1, run_len[3] = {1, 0, 0};
        for (int i = 1; i < len; ++i) {
            if (at(e, i) == at(e, i - 1)) { ++run_len[runs - 1]; continue; }
            if (++runs > 3) return false;
            run_len[runs - 1] = 1;
        }
        return runs < 3 || (run_len[1] >= run_len[0] && run_len[1] >= run_len[2]);
    };
    int32_t paint[4][kW];
    bool all = true;
    for (int e = 0; e < 4 && all; ++e) all = banded(e);
    const bool had = border_fill_[0] >= 0;
    int32_t col[4] = {-1, -1, -1, -1};
    if (all) {
        for (int e = 0; e < 4; ++e) {
            const int len = e < 2 ? kW : kH;
            for (int i = 0; i < len; ++i) paint[e][i] = at(e, i);
            col[e] = at(e, len / 2);
        }
    } else {
        // Else each edge must be (nearly) one colour, painted flat: >= 97%
        // (85% for the colour that edge was painted with on the frame before:
        // a cursor or a sprite crossing the edge does not drop it to black
        // bars for a frame).
        all = true;
        for (int e = 0; e < 4 && all; ++e) {
            const int len = e < 2 ? kW : kH;
            if (had && count(e, border_fill_[e]) * 100 >= len * 85) {
                col[e] = border_fill_[e];
            } else {
                for (int32_t c : {at(e, 0), at(e, len / 2), at(e, len - 1)})
                    if (count(e, c) * 100 >= len * 97) { col[e] = c; break; }
            }
            all = col[e] >= 0;
            for (int i = 0; i < len; ++i) paint[e][i] = col[e];
        }
    }
    // Edges torn for a frame or two (a palette or scene load landing mid
    // frame: the top rows already in the next screen's colours) keep the
    // edges painted before instead of dropping to black bars for a frame.
    if (all) {
        border_hold_ = 0;
    } else if (had && border_hold_ < kBorderHold) {
        ++border_hold_;
        std::memcpy(paint, border_edge_, sizeof paint);   // the hold counts against them
        for (int e = 0; e < 4; ++e) col[e] = border_fill_[e];
        all = true;
    }
    const bool changed = !all ? had : (col[0] != border_fill_[0] || col[1] != border_fill_[1] ||
                                       col[2] != border_fill_[2] || col[3] != border_fill_[3]);
    if (changed && border_logged_ < 64) {
        ++border_logged_;
        if (all)
            std::fprintf(stderr, "[gbarecomp:ws] border fill on top %06x bottom %06x left %06x right %06x frame=%llu "
                         "native_at=%d,%d\n", static_cast<unsigned>(col[0]), static_cast<unsigned>(col[1]),
                         static_cast<unsigned>(col[2]), static_cast<unsigned>(col[3]),
                         static_cast<unsigned long long>(frame_count_), left, top);
        else
            std::fprintf(stderr, "[gbarecomp:ws] border fill off frame=%llu native_at=%d,%d\n",
                         static_cast<unsigned long long>(frame_count_), left, top);
    }
    if (!all) {
        clear_border_fill();
        return false;
    }
    for (int e = 0; e < 4; ++e) border_fill_[e] = col[e];
    std::memcpy(border_edge_, paint, sizeof paint);
    paint_outside_native(rgb, paint, left, top);
    return true;
}

// Each pixel outside the native picture takes the painted edge colour of the
// native pixel nearest to it: rows above / below continue the top / bottom
// edge column by column (the corners its end pixels), the side margins of the
// native rows continue the left / right edge row by row.
void GbaPpu::paint_outside_native(uint8_t* rgb, const int32_t (*edge)[kScreenWidth], int left, int top) const {
    const int w = static_cast<int>(render_width()), h = static_cast<int>(render_height());
    constexpr int kW = static_cast<int>(kScreenWidth), kH = static_cast<int>(kScreenHeight);
    auto put = [](uint8_t* p, int32_t c) { p[0] = c & 0xFF; p[1] = (c >> 8) & 0xFF; p[2] = (c >> 16) & 0xFF; };
    for (int y = 0; y < h; ++y) {
        uint8_t* row = rgb + static_cast<std::size_t>(y) * w * 3u;
        if (y < top || y >= top + kH) {
            const int32_t* e = edge[y < top ? 0 : 1];
            for (int x = 0; x < w; ++x) put(row + x * 3, e[std::clamp(x - left, 0, kW - 1)]);
            continue;
        }
        const int ny = y - top;
        for (int x = 0; x < left; ++x) put(row + x * 3, edge[2][ny]);
        for (int x = left + kW; x < w; ++x) put(row + x * 3, edge[3][ny]);
    }
}

// g_ws_uniform_native_fill (see gba_ppu.h): `native` is the frame's authentic
// 240x160 picture. When every pixel of it is the same colour, the whole
// output (margins, extra rows, the HUD layout's moves of that same colour) is
// painted in it. Returns true when it painted.
bool GbaPpu::fill_uniform_native(uint8_t* rgb, const uint8_t* native, std::size_t native_stride) const {
    if (!view_expanded() || !rgb || !native) return false;
    const uint8_t r = native[0], g = native[1], b = native[2];
    for (std::size_t y = 0; y < kScreenHeight; ++y) {
        const uint8_t* row = native + y * native_stride;
        for (std::size_t x = 0; x < kScreenWidth; ++x)
            if (row[x * 3] != r || row[x * 3 + 1] != g || row[x * 3 + 2] != b) return false;
    }
    const std::size_t pixels = render_bytes() / 3u;
    for (std::size_t i = 0; i < pixels; ++i) {
        rgb[i * 3] = r; rgb[i * 3 + 1] = g; rgb[i * 3 + 2] = b;
    }
    ++uniform_filled_;
    // The border fill continues with this colour (and holds it over a torn frame).
    for (auto& c : border_fill_) c = static_cast<int32_t>(r | (g << 8) | (b << 16));
    for (auto& e : border_edge_)
        for (auto& c : e) c = static_cast<int32_t>(r | (g << 8) | (b << 16));
    border_hold_ = 0;
    if (uniform_logged_ < 8) {
        ++uniform_logged_;
        std::fprintf(stderr, "[gbarecomp:ws] uniform native picture %02x%02x%02x fills the output frame=%llu\n",
                     r, g, b, static_cast<unsigned long long>(frame_count_));
    }
    return true;
}

// True when a world or composed fill of `f` paints output row `out_y`
// unconditionally: an extra row (outside the native picture) that such a fill
// covers is not composed at all (compose_hud paints it, also when it fails
// closed).
static bool hud_world_fill_row(const WsHudFrame& f, int out_y) {
    constexpr int kW = static_cast<int>(GbaPpu::kScreenWidth);
    constexpr int kH = static_cast<int>(GbaPpu::kScreenHeight);
    for (int i = 0; i < f.fill_count && i < kWsHudMaxFills; ++i) {
        const WsHudFill& b = f.fills[i];
        if ((b.mode != kWsHudFillWorld && b.mode != kWsHudFillComposed) ||
            b.src_x < 0 || b.src_x >= kW)
            continue;
        if (b.step == 0) {
            if (b.src_y0 >= 0 && b.src_y0 < kH && out_y >= b.dst_y0 &&
                out_y < b.dst_y0 + b.dst_count)
                return true;
        } else if (b.step == 1 || b.step == -1) {
            const int sy = b.src_y0 + (out_y - b.dst_y0) * b.step;
            if (sy >= b.src_y0 && sy < b.src_y1 && sy >= 0 && sy < kH) return true;
        }
    }
    return false;
}

// HUD layout of a full render(). 1: the provider's layout for the state being
// rendered (hud_full_). A layout that needs the frame's per-line registers
// cannot come from one set of registers; if the frame on screen was laid out
// (hud_shown_), the provider lays THAT capture out for this geometry
// (full_render 2) and the result is 2: hud_full_ then only marks this
// render's own HUD pixels, which are all erased before hud_shown_ is drawn.
// 0: no layout (no provider, declined, or nothing kept to re-lay out).
int GbaPpu::resolve_full_render_hud(WsHudFrame* shown_layout) const {
    hud_full_.active = false;
    if (!view_expanded() || !g_ws_hud_provider) return 0;
    WsHudFrame f{};
    if (!g_ws_hud_provider(&g_ws_compose_origin, 1, &f)) return 0;
    if (!(f.flags & kWsHudNeedsLineRegisters))
        return resolve_hud_frame(hud_full_, f) ? 1 : 0;
    if (!hud_shown_.active) {
        // Nothing kept to re-lay out (after a state load): a layout that lists
        // the frame's mid-frame register writes is reproduced by this render
        // (render() applies them per native row).
        if ((f.flags & kWsHudLineIo) && f.line_io_count > 0 && f.line_io_count <= kWsHudMaxLineIo)
            return resolve_hud_frame(hud_full_, f) ? 1 : 0;
        return 0;
    }
    WsHudFrame s = hud_shown_.frame;
    if (!g_ws_hud_provider(&g_ws_compose_origin, 2, &s)) return 0;
    if (s.region_count > kWsHudMaxRegions || s.fill_count > kWsHudMaxFills) return 0;
    if (!resolve_hud_frame(hud_full_, f)) return 0;
    *shown_layout = s;
    return 2;
}

// HUD layout (see gba_ppu.h WsHudFrame / g_ws_hud_provider). Starts the
// capture of one composition laid out by `f` (the provider's answer); false =
// no HUD moves for this frame.
bool GbaPpu::resolve_hud_frame(HudCapture& hud, const WsHudFrame& f) const {
    hud.active = false;
    if (f.region_count > kWsHudMaxRegions || f.fill_count > kWsHudMaxFills) return false;
    constexpr std::size_t kPixels = static_cast<std::size_t>(kScreenWidth) * kScreenHeight;
    if (hud.is_hud.size() != kPixels) {
        hud.color.assign(kPixels * 3u, 0);
        hud.world.assign(kPixels * 3u, 0);
        hud.is_hud.assign(kPixels, 0);
        hud.obj.assign(kPixels, 0);
    } else {
        std::memset(hud.is_hud.data(), 0, kPixels);
    }
    if (f.uncover_bg & kWsUncoverHudUnderHud) {
        if (hud.under_flags.size() != kPixels) {
            hud.under_obj_color.assign(kPixels * 3u, 0);
            hud.under_obj.assign(kPixels, 0);
            hud.under_bg_color.assign(kPixels * 3u, 0);
            hud.under_flags.assign(kPixels, 0);
        } else {
            std::memset(hud.under_flags.data(), 0, kPixels);
        }
    }
    if (f.overlay_bg) {
        // Rows whose layer is off (or never composed) stay transparent.
        hud.overlay.assign(kPixels, 0u);
        hud.overlay_bldcnt.fill(0);
        hud.overlay_bldalpha.fill(0);
    }
    hud.line_flags.fill(0);
    hud.frame = f;
    hud.over_rows = 0;
    hud.active = true;
    return true;
}

// WsHudFrame::obj_overscan: the HUD OBJ pixels of the native-relative rows
// -n..-1 (natively above the screen: never composed), front to back like the
// hardware (priority, then OAM index). Regular sprites only (an affine HUD
// sprite stays cut), placed like the compositor places them (OAM X through the
// game's X providers, native columns only).
void GbaPpu::capture_hud_overscan(HudCapture& hud, uint16_t dispcnt, const uint8_t* vram,
                                  const uint8_t* oam, const uint8_t* pal) const {
    hud.over_rows = 0;
    hud.over_cols = 0;
    hud.over_bot_rows = 0;
    const int n = std::min<int>(hud.frame.obj_overscan, kWsHudMaxObjOverscan);
    const int m = std::min<int>(hud.frame.obj_overscan_left, kWsHudMaxObjOverscan);
    const int nb = std::min<int>(hud.frame.obj_overscan_bottom, kWsHudMaxObjOverscan);
    if (!hud.active || (n <= 0 && m <= 0 && nb <= 0) || !(dispcnt & 0x1000u) || !vram || !oam || !pal) return;
    constexpr int kW = static_cast<int>(kScreenWidth);
    constexpr int kH = static_cast<int>(kScreenHeight);
    const bool one_d = (dispcnt & 0x0040u) != 0;
    const unsigned bg_mode = dispcnt & 7u;
    const uint8_t* obj_pal = pal + 0x200;
    std::array<int, kScreenWidth> keys;
    // One native row y, native columns [x0, x0 + count): the frontmost HUD
    // OBJ pixel of each (row_obj = OAM index + 1, row_rgb its colour).
    auto scan_row = [&](int y, int x0, int count, uint8_t* row_obj, uint8_t* row_rgb) {
        keys.fill(0x7FFFFFFF);
        for (int idx = 0; idx < 128; ++idx) {
            if (!hud.frame.obj_hud[idx]) continue;
            const uint8_t* e = oam + idx * 8;
            const uint16_t a0 = load_u16_le(&e[0]), a1 = load_u16_le(&e[2]), a2 = load_u16_le(&e[4]);
            if (a0 & 0x0300u) continue;                      // affine or hidden
            const uint32_t mode = (a0 >> 10) & 3u, shape = (a0 >> 14) & 3u, size = (a1 >> 14) & 3u;
            if (mode >= 2 || shape >= 3) continue;
            const int sw = kSpriteWH[shape][size][0], sh = kSpriteWH[shape][size][1];
            int sy = static_cast<int>(a0 & 0xFFu);
            if (sy >= 160) sy -= 256;
            const int line = y - sy;
            if (line < 0 || line >= sh) continue;
            const uint32_t tile_num = a2 & 0x3FFu;
            if (bg_mode >= 3 && tile_num < 512u) continue;
            int sx = static_cast<int>(a1 & 0x1FFu);
            int placed_x = sx;
            if (g_ws_obj_attr_x_provider && g_ws_obj_attr_x_provider(idx, a0, a1, a2, &placed_x)) sx = placed_x;
            else if (g_ws_obj_x_provider && g_ws_obj_x_provider(sx, &placed_x)) sx = placed_x;
            else if (sx & 0x100) sx -= 0x200;
            const bool c256 = (a0 & 0x2000u) != 0, hflip = (a1 & 0x1000u) != 0, vflip = (a1 & 0x2000u) != 0;
            const int key = static_cast<int>((a2 >> 10) & 3u) * 256 + idx;
            const int ly = vflip ? sh - 1 - line : line;
            for (int i = 0; i < sw; ++i) {
                const int hx = sx + i - x0;
                if (hx < 0 || hx >= count || key >= keys[static_cast<std::size_t>(hx)]) continue;
                const int lx = hflip ? sw - 1 - i : i;
                const uint32_t tile = one_d
                    ? tile_num + static_cast<uint32_t>((ly >> 3) * (sw >> 3) + (lx >> 3)) * (c256 ? 2u : 1u)
                    : tile_num + static_cast<uint32_t>(ly >> 3) * 32u + static_cast<uint32_t>(lx >> 3) * (c256 ? 2u : 1u);
                const uint32_t base = 0x10000u + tile * 32u;
                uint32_t pi;
                if (c256) {
                    const uint32_t off = base + static_cast<uint32_t>(ly & 7) * 8u + static_cast<uint32_t>(lx & 7);
                    if (off >= 96u * 1024u) continue;
                    pi = vram[off];
                } else {
                    const uint32_t off = base + static_cast<uint32_t>(ly & 7) * 4u + static_cast<uint32_t>(lx & 7) / 2u;
                    if (off >= 96u * 1024u) continue;
                    pi = (lx & 1) ? (vram[off] >> 4) : (vram[off] & 0x0Fu);
                    if (pi) pi |= ((a2 >> 12) & 0xFu) << 4;
                }
                if (!pi) continue;
                keys[static_cast<std::size_t>(hx)] = key;
                row_obj[hx] = static_cast<uint8_t>(idx + 1);
                to_rgb888(load_u16_le(&obj_pal[pi * 2]), row_rgb + hx * 3);
            }
        }
    };
    if (n > 0) {
        const std::size_t cells = static_cast<std::size_t>(kW) * kWsHudMaxObjOverscan;
        if (hud.over_obj.size() != cells) {
            hud.over_obj.assign(cells, 0);
            hud.over_color.assign(cells * 3u, 0);
        } else {
            std::memset(hud.over_obj.data(), 0, cells);
        }
        hud.over_rows = n;
        for (int r = 0; r < n; ++r)
            scan_row(r - n, 0, kW, hud.over_obj.data() + static_cast<std::size_t>(r) * kW,
                     hud.over_color.data() + static_cast<std::size_t>(r) * kW * 3u);
    }
    if (m > 0) {
        const std::size_t cells = static_cast<std::size_t>(kWsHudMaxObjOverscan) * kH;
        if (hud.over_left_obj.size() != cells) {
            hud.over_left_obj.assign(cells, 0);
            hud.over_left_color.assign(cells * 3u, 0);
        } else {
            std::memset(hud.over_left_obj.data(), 0, cells);
        }
        hud.over_cols = m;
        for (int y = 0; y < kH; ++y)
            scan_row(y, -m, m, hud.over_left_obj.data() + static_cast<std::size_t>(y) * m,
                     hud.over_left_color.data() + static_cast<std::size_t>(y) * m * 3u);
    }
    if (nb > 0) {
        const std::size_t cells = static_cast<std::size_t>(kW) * kWsHudMaxObjOverscan;
        if (hud.over_bot_obj.size() != cells) {
            hud.over_bot_obj.assign(cells, 0);
            hud.over_bot_color.assign(cells * 3u, 0);
        } else {
            std::memset(hud.over_bot_obj.data(), 0, cells);
        }
        hud.over_bot_rows = nb;
        for (int r = 0; r < nb; ++r)
            scan_row(kH + r, 0, kW, hud.over_bot_obj.data() + static_cast<std::size_t>(r) * kW,
                     hud.over_bot_color.data() + static_cast<std::size_t>(r) * kW * 3u);
    }
}

// Moves the captured HUD pixels of one composed frame inside `rgb` (output
// surface, stride render_width()*3), whose native (0,0) sits at (left, top),
// by the layout `f`:
//  1. erase: HUD pixels outside every region, or in a region that moves, show
//     the world captured under them at their native place;
//  2. fills (colours sampled before any is painted): kWsHudFillHud paints the
//     output row (full width) of each sampled native row whose sample pixel
//     is HUD with that pixel's colour; kWsHudFillWorld always paints, with
//     the world colour at the sample; kWsHudFillComposed always paints, with
//     the sample's composed colour;
//  3. regions in order: HUD pixels of the region are drawn at native+(dx,dy)
//     (a region that does not move is redrawn only on output rows a fill or
//     an earlier region touched: its pixels are otherwise still in place).
// erase_all (a full render that re-lays out the kept capture of the frame on
// screen, hud = hud_shown_): step 1 erases every HUD pixel of erase_all, the
// render's own, and step 3 draws every region of `hud`.
// Fails closed (returns false, frame left native-relative) when any line was
// flagged (window / blend involving HUD / non-mode-0); world fills still paint
// their rows outside the native picture, which the compositor skipped.
bool GbaPpu::compose_hud(const HudCapture& hud, const WsHudFrame& f, uint8_t* rgb,
                         uint32_t left, uint32_t top,
                         const HudCapture* erase_all) const {
    if (!hud.active || (erase_all && !erase_all->active)) return false;
    constexpr int kW = static_cast<int>(kScreenWidth);
    constexpr int kH = static_cast<int>(kScreenHeight);
    const int W = static_cast<int>(render_width());
    const int H = static_cast<int>(render_height());
    const std::size_t stride = static_cast<std::size_t>(W) * 3u;
    const int L = static_cast<int>(left), T = static_cast<int>(top);
    // 7. (last) the effect layer (WsHudFrame::overlay_bg of the capture) over
    // the whole output in screen space: native pixel (X - L, Y - T) reflected
    // into the native picture, alpha-blended per its row's registers.
    auto draw_overlay = [&]() {
        if (!hud.frame.overlay_bg || hud.overlay.size() != static_cast<std::size_t>(kW) * kH) return;
        unsigned bit = 0;
        while (bit < 4 && !((hud.frame.overlay_bg >> bit) & 1u)) ++bit;
        if (bit >= 4) return;
        auto reflect = [](int v, int n) {
            int m = v % (2 * n);
            if (m < 0) m += 2 * n;
            return m < n ? m : 2 * n - 1 - m;
        };
        for (int oy = 0; oy < H; ++oy) {
            const int ny = reflect(oy - T, kH);
            const uint16_t bldcnt = hud.overlay_bldcnt[static_cast<std::size_t>(ny)];
            const uint16_t bldalpha = hud.overlay_bldalpha[static_cast<std::size_t>(ny)];
            const bool blend = ((bldcnt >> 6) & 3u) == 1u && ((bldcnt >> bit) & 1u);
            const uint32_t* src = hud.overlay.data() + static_cast<std::size_t>(ny) * kW;
            uint8_t* d = rgb + static_cast<std::size_t>(oy) * stride;
            const int y = oy - T;
            const bool native_row = y >= 0 && y < kH;
            for (int ox = 0; ox < W; ++ox, d += 3) {
                const int x = ox - L;
                uint32_t v = 0;
                bool known = false;
                if ((!native_row || x < 0 || x >= kW) && g_ws_hud_overlay_provider) {
                    uint16_t pc = 0;
                    const int r = g_ws_hud_overlay_provider(x, y, &pc);
                    if (r >= 0) { known = true; v = r > 0 ? 0x10000u | pc : 0u; }
                }
                if (!known) v = src[reflect(x, kW)];
                if (!(v & 0x10000u)) continue;
                const uint16_t c = static_cast<uint16_t>(v);
                uint16_t out = c;
                if (blend) {
                    const uint16_t under = static_cast<uint16_t>((d[0] >> 3) | ((d[1] >> 3) << 5) | ((d[2] >> 3) << 10));
                    out = blend_alpha_gba555(c, under, bldalpha & 0x1Fu, (bldalpha >> 8) & 0x1Fu);
                }
                to_rgb888(out, d);
            }
        }
    };
    // Fills. Every colour is sampled first: world/composed fills read the
    // composed picture, which an earlier fill may paint over. failed: only
    // the unconditional (world/composed) fills, only on output rows outside
    // the native picture (the compositor skipped those rows:
    // hud_world_fill_row), and with the world colour (what composing them
    // would have shown: HUD layers are never sampled there).
    std::array<bool, kMaxRenderHeight> touched{};
    // GBARECOMP_WS_CLIP_BAND=0: a window-hidden sample column leaves its band
    // unpainted, as before.
    static const bool clip_band_on = [] { const char* e = std::getenv("GBARECOMP_WS_CLIP_BAND"); return !(e && *e == '0'); }();
    const bool clip_band = clip_band_on && (f.flags & kWsHudWindowClip) != 0;
    auto paint_fills = [&](bool failed) {
        struct Sample { int16_t sy; uint8_t rgb[3]; };
        Sample fill_samples[kWsHudMaxFills][kScreenHeight];
        int fill_samples_n[kWsHudMaxFills] = {};
        for (int i = 0; i < f.fill_count && i < kWsHudMaxFills; ++i) {
            const WsHudFill& b = f.fills[i];
            if (b.src_x < 0 || b.src_x >= kW || b.step < -1 || b.step > 1) continue;
            const bool unconditional = b.mode == kWsHudFillWorld || b.mode == kWsHudFillComposed;
            if (failed && !unconditional) continue;
            Sample* samples = fill_samples[i];
            int n = 0;
            const int sy1 = b.step == 0 ? b.src_y0 + 1 : b.src_y1;
            for (int sy = b.src_y0; sy < sy1; ++sy) {
                if (sy < 0 || sy >= kH) continue;
                const std::size_t at = static_cast<std::size_t>(sy) * kW + static_cast<std::size_t>(b.src_x);
                const uint8_t* composed = rgb + static_cast<std::size_t>(T + sy) * stride +
                                          static_cast<std::size_t>(L + b.src_x) * 3u;
                const uint8_t* c = nullptr;
                // A covered HUD OBJ pixel (is_hud 2, uncover_bg) is world here.
                if (b.mode == kWsHudFillWorld || (failed && unconditional)) {
                    c = hud.is_hud[at] == 1 ? hud.world.data() + at * 3u : composed;
                } else if (b.mode == kWsHudFillComposed) {
                    c = hud.is_hud[at] == 1 ? hud.color.data() + at * 3u : composed;
                } else if (hud.is_hud[at] == 1) {
                    c = hud.color.data() + at * 3u;
                } else if (clip_band) {
                    // A transition window over the UI (kWsHudWindowClip) hid the
                    // sample column: the same row's nearest HUD pixel (the bar
                    // the window still shows elsewhere on it). Before, the band
                    // was not painted and the margins of the output's bar rows
                    // showed the world inside the continued window (MOTHER 3
                    // round 26, slot 7: an iris centred at the native left edge,
                    // a grey notch in the letterbox left of the picture).
                    const std::size_t row = static_cast<std::size_t>(sy) * kW;
                    for (int d = 1; d < kW && !c; ++d) {
                        const int xs[2] = {b.src_x - d, b.src_x + d};
                        for (int xi : xs)
                            // HUD BG pixels only (the bar), never a HUD OBJ
                            if (xi >= 0 && xi < kW && hud.is_hud[row + static_cast<std::size_t>(xi)] == 1 &&
                                hud.obj[row + static_cast<std::size_t>(xi)] == 0) {
                                c = hud.color.data() + (row + static_cast<std::size_t>(xi)) * 3u;
                                break;
                            }
                    }
                }
                if (!c) continue;
                samples[n].sy = static_cast<int16_t>(sy);
                std::memcpy(samples[n].rgb, c, 3);
                ++n;
            }
            fill_samples_n[i] = n;
        }
        for (int i = 0; i < f.fill_count && i < kWsHudMaxFills; ++i) {
            const WsHudFill& b = f.fills[i];
            const Sample* samples = fill_samples[i];
            const int n = fill_samples_n[i];
            for (int k = 0; k < n; ++k) {
                const Sample& s = samples[k];
                const int oy0 = b.step == 0 ? b.dst_y0 : b.dst_y0 + b.step * (s.sy - b.src_y0);
                const int count = b.step == 0 ? b.dst_count : 1;
                for (int j = 0; j < count; ++j) {
                    const int oy = oy0 + j;
                    if (oy < 0 || oy >= H) continue;
                    if (failed && oy >= T && oy < T + kH) continue;
                    uint8_t* d = rgb + static_cast<std::size_t>(oy) * stride;
                    for (int x = 0; x < W; ++x, d += 3) { d[0] = s.rgb[0]; d[1] = s.rgb[1]; d[2] = s.rgb[2]; }
                    touched[static_cast<std::size_t>(oy)] = true;
                }
            }
        }
    };
    unsigned causes = 0;
    for (uint8_t c : hud.line_flags) causes |= c;
    if (erase_all)
        for (uint8_t c : erase_all->line_flags) causes |= c;
    if (causes) {
        ++hud_skipped_;
        if ((causes & ~hud_skip_logged_) || (hud_skipped_ & 1023u) == 0) {
            hud_skip_logged_ |= causes;
            std::fprintf(stderr,
                "[gbarecomp:ppu] HUD layout skipped (%s%s%s) frames_skipped=%llu\n",
                (causes & 1u) ? "window " : "", (causes & 2u) ? "blend " : "",
                (causes & 4u) ? "bg-mode" : "",
                static_cast<unsigned long long>(hud_skipped_));
        }
        paint_fills(true);
        draw_overlay();
        return false;
    }
    const int nregions = f.region_count;
    auto region_of = [&](int x, int y) -> int {
        for (int r = 0; r < nregions; ++r) {
            const WsHudRegion& g = f.regions[r];
            if (x >= g.x0 && x < g.x1 && y >= g.y0 && y < g.y1) return r;
        }
        return -1;
    };
    // kWsHudBackdrop: the game paints the whole output below; nothing native
    // stays, so every region is drawn.
    const bool backdrop = (f.flags & kWsHudBackdrop) && g_ws_hud_backdrop_provider;
    bool moved[kWsHudMaxRegions] = {};
    for (int r = 0; r < nregions; ++r)
        moved[r] = backdrop || erase_all || f.regions[r].dx != L || f.regions[r].dy != T;
    auto put = [&](int ox, int oy, const uint8_t* src) {
        if (ox < 0 || ox >= W || oy < 0 || oy >= H) return;
        uint8_t* d = rgb + static_cast<std::size_t>(oy) * stride + static_cast<std::size_t>(ox) * 3u;
        d[0] = src[0]; d[1] = src[1]; d[2] = src[2];
    };
    // Region of every HUD pixel of `hud`: the region that contains it, or,
    // for a pixel of an OAM entry placed whole (WsHudFrame::obj_region of
    // the capture's own answer: a re-layout keeps it), that entry's region.
    // Rows spanned per region bound step 3.
    constexpr std::size_t kPixels = static_cast<std::size_t>(kW) * kH;
    hud_region_.resize(kPixels);
    int ry0[kWsHudMaxRegions], ry1[kWsHudMaxRegions];
    for (int r = 0; r < kWsHudMaxRegions; ++r) { ry0[r] = kH; ry1[r] = 0; }
    const bool by_obj = hud.obj.size() == kPixels;
    const uint8_t* obj_region = hud.frame.obj_region;
    for (int y = 0; y < kH; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * kW;
        for (int x = 0; x < kW; ++x) {
            if (!hud.is_hud[row + x]) continue;
            int r = -2;
            if (by_obj) {
                const uint8_t o = hud.obj[row + x];
                if (o && obj_region[o - 1] && obj_region[o - 1] <= nregions) r = obj_region[o - 1] - 1;
            }
            if (r == -2) r = region_of(x, y);
            hud_region_[row + x] = static_cast<int8_t>(r);
            if (r >= 0) {
                if (y < ry0[r]) ry0[r] = y;
                if (y + 1 > ry1[r]) ry1[r] = y + 1;
            }
        }
    }
    // 1. erase (kWsHudBackdrop: the game's backdrop over the whole output)
    if (backdrop) g_ws_hud_backdrop_provider(rgb, stride, W, H, L, T);
    const HudCapture& er = erase_all ? *erase_all : hud;
    for (int y = 0; y < kH && !backdrop; ++y) {
        const uint8_t* is_hud = er.is_hud.data() + static_cast<std::size_t>(y) * kW;
        for (int x = 0; x < kW; ++x) {
            if (!is_hud[x]) continue;
            if (!erase_all) {
                const int r = hud_region_[static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)];
                if (r >= 0 && !moved[r]) continue;
            }
            put(L + x, T + y,
                er.world.data() + (static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 3u);
        }
    }
    // 2. fills
    paint_fills(false);
    // 2b. HUD under HUD (uncover_bg bit 5 of the capture's own layout): a HUD
    // OBJ / BG pixel captured under a HUD pixel is drawn where its own region
    // (an OBJ's obj_region, else the region containing it) puts it, when that
    // region is not the top pixel's; back to front, before the regions, which
    // then draw over it (an unmoved region redraws the rows it touched).
    if ((hud.frame.uncover_bg & kWsUncoverHudUnderHud) && hud.under_flags.size() == kPixels) {
        for (int y = 0; y < kH; ++y) {
            const std::size_t row = static_cast<std::size_t>(y) * kW;
            for (int x = 0; x < kW; ++x) {
                const std::size_t at = row + static_cast<std::size_t>(x);
                const uint8_t fl = hud.under_flags[at];
                if (!fl || !hud.is_hud[at]) continue;
                const int top_r = hud_region_[at];
                auto draw = [&](int r, const uint8_t* c) {
                    if (r < 0 || r == top_r) return;
                    const WsHudRegion& g = f.regions[r];
                    const int ox = x + g.dx, oy = y + g.dy;
                    if (oy < 0 || oy >= H) return;
                    put(ox, oy, c);
                    touched[static_cast<std::size_t>(oy)] = true;
                };
                int ro = -1, rb = -1;
                if (fl & 1u) {
                    const uint8_t o = hud.under_obj[at];
                    ro = -2;
                    if (by_obj && o && obj_region[o - 1] && obj_region[o - 1] <= nregions) ro = obj_region[o - 1] - 1;
                    if (ro == -2) ro = region_of(x, y);
                }
                if (fl & 2u) rb = region_of(x, y);
                const uint8_t* co = hud.under_obj_color.data() + at * 3u;
                const uint8_t* cb = hud.under_bg_color.data() + at * 3u;
                if (fl & 4u) { if (fl & 2u) draw(rb, cb); if (fl & 1u) draw(ro, co); }
                else { if (fl & 1u) draw(ro, co); if (fl & 2u) draw(rb, cb); }
            }
        }
    }
    // 3. regions, in order
    for (int r = 0; r < nregions; ++r) {
        const WsHudRegion& g = f.regions[r];
        // Covered HUD OBJ pixels (is_hud 2) only where the region displaces
        // them: in place the world BG above them stays.
        const bool displaced = g.dx != L || g.dy != T;
        for (int y = ry0[r]; y < ry1[r]; ++y) {
            const int oy = y + g.dy;
            if (oy < 0 || oy >= H) continue;
            if (!moved[r] && !touched[static_cast<std::size_t>(oy)]) continue;
            const std::size_t row = static_cast<std::size_t>(y) * kW;
            const uint8_t* is_hud = hud.is_hud.data() + row;
            bool drew = false;
            for (int x = 0; x < kW; ++x) {
                if (!is_hud[x] || (is_hud[x] == 2 && !displaced) ||
                    hud_region_[row + static_cast<std::size_t>(x)] != r) continue;
                put(x + g.dx, oy, hud.color.data() + (row + static_cast<std::size_t>(x)) * 3u);
                drew = true;
            }
            if (drew && moved[r]) touched[static_cast<std::size_t>(oy)] = true;
        }
    }
    // 4. HUD OBJ above the native picture (WsHudFrame::obj_overscan of the
    // capture): where a region that moves puts them.
    for (int ry = 0; ry < hud.over_rows; ++ry) {
        const int y = ry - hud.over_rows;
        const uint8_t* row_obj = hud.over_obj.data() + static_cast<std::size_t>(ry) * kW;
        const uint8_t* row_rgb = hud.over_color.data() + static_cast<std::size_t>(ry) * kW * 3u;
        for (int x = 0; x < kW; ++x) {
            const uint8_t o = row_obj[x];
            if (!o) continue;
            int r = -1;
            if (obj_region[o - 1] && obj_region[o - 1] <= nregions) r = obj_region[o - 1] - 1;
            else r = region_of(x, y);
            if (r < 0) continue;
            const WsHudRegion& g = f.regions[r];
            if (g.dx == L && g.dy == T) continue;   // not moved: stays above the screen
            put(x + g.dx, y + g.dy, row_rgb + x * 3);
        }
    }
    // 5. HUD OBJ left of the native picture (WsHudFrame::obj_overscan_left of
    // the capture): where their region puts them, moved or not (a region at
    // the default place puts them in the left margin).
    for (int y = 0; y < static_cast<int>(kScreenHeight) && hud.over_cols > 0; ++y) {
        const int m = hud.over_cols;
        const uint8_t* row_obj = hud.over_left_obj.data() + static_cast<std::size_t>(y) * m;
        const uint8_t* row_rgb = hud.over_left_color.data() + static_cast<std::size_t>(y) * m * 3u;
        for (int c = 0; c < m; ++c) {
            const uint8_t o = row_obj[c];
            if (!o) continue;
            int r = -1;
            if (obj_region[o - 1] && obj_region[o - 1] <= nregions) r = obj_region[o - 1] - 1;
            else r = region_of(0, y);
            if (r < 0) continue;
            const WsHudRegion& g = f.regions[r];
            put(c - m + g.dx, y + g.dy, row_rgb + c * 3);
        }
    }
    // 6. HUD OBJ below the native picture (WsHudFrame::obj_overscan_bottom of
    // the capture): where their region puts them, moved or not.
    for (int ry = 0; ry < hud.over_bot_rows; ++ry) {
        const int y = kH + ry;
        const uint8_t* row_obj = hud.over_bot_obj.data() + static_cast<std::size_t>(ry) * kW;
        const uint8_t* row_rgb = hud.over_bot_color.data() + static_cast<std::size_t>(ry) * kW * 3u;
        for (int x = 0; x < kW; ++x) {
            const uint8_t o = row_obj[x];
            if (!o) continue;
            int r = -1;
            if (obj_region[o - 1] && obj_region[o - 1] <= nregions) r = obj_region[o - 1] - 1;
            else r = region_of(x, kH - 1);
            if (r < 0) continue;
            const WsHudRegion& g = f.regions[r];
            put(x + g.dx, y + g.dy, row_rgb + x * 3);
        }
    }
    draw_overlay();
    ++hud_composed_;
    return true;
}

#if 0
    (void)oam;  // referenced below
    // Start with backdrop (palette entry 0) for every pixel. Backdrop
    // is the BG palette index 0, at PAL[0..1].
    uint16_t backdrop = load_u16_le(&pal[0]);
    uint8_t bd_rgb[3];
    to_rgb888(backdrop, bd_rgb);
    for (uint32_t y = 0; y < kScreenHeight; ++y) {
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            uint8_t* p = rgb + (y * kScreenWidth + x) * 3;
            p[0] = bd_rgb[0]; p[1] = bd_rgb[1]; p[2] = bd_rgb[2];
        }
    }

    // Forced blank (DISPCNT bit 7): output all-white per hardware.
    if (dispcnt & 0x0080u) {
        std::memset(rgb, 0xFF, kFramebufferBytes);
        return;
    }

    // Render background layers BEFORE OBJ so sprites composite on top.
    // Phase 2.5 scope: BG3 affine for BG mode 2 (GBA BIOS Nintendo
    // logo intro uses this). Other BG configurations land later.
    uint32_t bg_mode = dispcnt & 0x07u;
    bool bg3_enabled = (dispcnt & 0x0800u) != 0;
    if (bg3_enabled && (bg_mode == 1 || bg_mode == 2)) {
        // BG3 controls: BG3CNT at 0x0E, params at 0x30..0x3F.
        render_affine_bg(rgb, io, vram, pal,
                         0x0E, 0x30,
                         kScreenWidth, kScreenHeight);
    }

    // OBJ disabled?
    bool obj_enabled = (dispcnt & 0x1000u) != 0;
    if (!obj_enabled) return;

    // OBJ tile data starts at VRAM 0x10000 in tile modes (0/1/2) and
    // at VRAM 0x14000 in bitmap modes (3/4/5).
    uint32_t obj_tile_base = (bg_mode >= 3) ? 0x14000u : 0x10000u;
    bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;

    // OBJ palette starts at PAL[0x200..0x3FF].
    const uint8_t* obj_pal = pal + 0x200;

    // Walk 128 OAM entries in priority-table order. For Phase 2.4 we
    // ignore priority bits and just back-to-front-draw so higher
    // OAM indices appear on top — close enough for the BIOS intro.
    for (int idx = 127; idx >= 0; --idx) {
        const uint8_t* entry = oam + idx * 8;
        uint16_t attr0 = load_u16_le(&entry[0]);
        uint16_t attr1 = load_u16_le(&entry[2]);
        uint16_t attr2 = load_u16_le(&entry[4]);

        bool rot_scale = (attr0 & 0x0100u) != 0;
        bool disable_or_double = (attr0 & 0x0200u) != 0;
        // For non-affine sprites bit 9 is the disable bit; for affine
        // sprites it's the double-size flag (handled in the affine
        // pass). Skip disabled non-affine sprites so the BIOS intro
        // screen blanks correctly once the BIOS clears the wordmark
        // by setting these bits.
        if (!rot_scale && disable_or_double) continue;

        // OBJ Mode (attr0 bits 10-11) per GBATEK § "GBA OBJs — OAM
        // Attribute 0":
        //   0 = Normal  (visible pixel)
        //   1 = Semi-Transparent (alpha-blend with BLDALPHA)
        //   2 = OBJ Window (the sprite's opaque pixels define a
        //       window region; sprite itself is NOT drawn)
        //   3 = Prohibited
        // Without this check the BIOS intro's OBJ-Window stencil
        // sprites leak into the visible frame as garbage pink pixels.
        uint32_t obj_mode = (attr0 >> 10) & 0x3u;
        if (obj_mode == 2) continue;            // window stencil — invisible
        if (obj_mode == 3) continue;            // prohibited
        // Semi-transparent (mode 1) renders as normal for now; proper
        // alpha blending lands when we wire BLDCNT / BLDALPHA.

        uint32_t shape = (attr0 >> 14) & 0x3u;
        if (shape >= 3) continue;
        uint32_t size  = (attr1 >> 14) & 0x3u;
        int sw = kSpriteWH[shape][size][0];
        int sh = kSpriteWH[shape][size][1];

        int sy = static_cast<int>(attr0 & 0xFFu);
        int sx = static_cast<int>(attr1 & 0x1FFu);
        // Y wraps at 256 (GBATEK).
        if (sy >= 160) sy -= 256;
        // X is 9 bits signed.
        if (sx & 0x100) sx -= 0x200;

        bool color256 = (attr0 & 0x2000u) != 0;
        uint32_t tile_num = attr2 & 0x3FFu;
        uint32_t palette_bank = (attr2 >> 12) & 0xFu;

        // For 1D mapping each row of tiles is contiguous in VRAM.
        // For 2D mapping each row of OBJ tiles is 32 tiles wide.
        int tiles_w = sw / 8;
        int tiles_h = sh / 8;

        // Texel sampler shared by affine + non-affine paths. Returns
        // false on transparent / out-of-VRAM, otherwise writes the
        // RGB888 pixel at (screen_x, screen_y).
        auto sample_and_emit = [&](int tex_x, int tex_y,
                                   int screen_x, int screen_y) {
            int tile_x_in_sprite = tex_x >> 3;
            int tile_y_in_sprite = tex_y >> 3;
            int px_in_tile       = tex_x & 7;
            int py_in_tile       = tex_y & 7;

            uint32_t this_tile;
            if (obj_1d_mapping) {
                this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                            (color256 ? 2u : 1u);
            } else {
                this_tile = tile_num + (tile_y_in_sprite * 32u) +
                            tile_x_in_sprite * (color256 ? 2u : 1u);
            }
            uint32_t tile_off = obj_tile_base + this_tile * 32u;

            uint8_t pal_index;
            if (color256) {
                uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
                if (off + 1 > 96u * 1024u) return;
                pal_index = vram[off];
                if (pal_index == 0) return;  // transparent
            } else {
                uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
                if (off + 1 > 96u * 1024u) return;
                uint8_t b = vram[off];
                pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
                if (pal_index == 0) return;  // transparent
                pal_index = static_cast<uint8_t>(pal_index | (palette_bank << 4));
            }

            uint16_t color = load_u16_le(&obj_pal[pal_index * 2]);
            uint8_t* dst = rgb + (screen_y * kScreenWidth + screen_x) * 3;
            to_rgb888(color, dst);
        };

        if (rot_scale) {
            // Affine sprite. Bounding box is 2x the sprite size when
            // the double-size flag is set, otherwise = sprite size.
            int bw = disable_or_double ? sw * 2 : sw;
            int bh = disable_or_double ? sh * 2 : sh;

            int affine_group = (attr1 >> 9) & 0x1Fu;
            const uint8_t* ag = oam + affine_group * 0x20u;
            // PA/PB/PC/PD live at offsets 0x06, 0x0E, 0x16, 0x1E within
            // the 32-byte affine block (the other bytes belong to OBJ
            // attr0/1/2 entries that share the same 8-byte slots).
            int32_t pa = read_s16(ag, 0x06);
            int32_t pb = read_s16(ag, 0x0E);
            int32_t pc = read_s16(ag, 0x16);
            int32_t pd = read_s16(ag, 0x1E);

            int half_bw = bw >> 1;
            int half_bh = bh >> 1;
            int half_sw = sw >> 1;
            int half_sh = sh >> 1;

            for (int j = 0; j < bh; ++j) {
                int screen_y = sy + j;
                if (screen_y < 0 || screen_y >= static_cast<int>(kScreenHeight)) continue;
                int dy = j - half_bh;
                for (int i = 0; i < bw; ++i) {
                    int screen_x = sx + i;
                    if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                    int dx = i - half_bw;

                    // (tex_x, tex_y) = matrix * (dx, dy) + sprite_center.
                    int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                    int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                    if (tex_x < 0 || tex_x >= sw) continue;
                    if (tex_y < 0 || tex_y >= sh) continue;

                    sample_and_emit(tex_x, tex_y, screen_x, screen_y);
                }
            }
            continue;
        }

        // Non-affine sprite from here on.
        bool hflip = (attr1 & 0x1000u) != 0;
        bool vflip = (attr1 & 0x2000u) != 0;

        for (int ty = 0; ty < tiles_h; ++ty) {
            for (int tx = 0; tx < tiles_w; ++tx) {
                // Compute the source tile index, taking flips into
                // account (flipping the tile *layout* on top of
                // per-pixel flip).
                int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
                int src_ty = vflip ? (tiles_h - 1 - ty) : ty;

                uint32_t this_tile;
                if (obj_1d_mapping) {
                    this_tile = tile_num + (src_ty * tiles_w + src_tx) *
                                                (color256 ? 2 : 1);
                } else {
                    // 2D mapping: the OBJ tile area is always 32
                    // *slots* wide regardless of color depth. Each
                    // 4bpp tile occupies 1 slot; each 8bpp tile
                    // occupies 2 horizontally-adjacent slots.
                    // Row stride in slot units is always 32.
                    this_tile = tile_num + (src_ty * 32u) +
                                src_tx * (color256 ? 2u : 1u);
                }
                // OBJ tile numbers are in 32-byte *slot* units
                // regardless of color depth. An 8bpp visible tile
                // (64 bytes) occupies 2 consecutive slots.
                uint32_t tile_off = obj_tile_base + this_tile * 32u;

                // Per-pixel emit.
                for (int py = 0; py < 8; ++py) {
                    int screen_y = sy + ty * 8 + py;
                    if (screen_y < 0 || screen_y >= static_cast<int>(kScreenHeight)) continue;
                    int src_py = vflip ? (7 - py) : py;
                    for (int px = 0; px < 8; ++px) {
                        int screen_x = sx + tx * 8 + px;
                        if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                        int src_px = hflip ? (7 - px) : px;

                        uint8_t pal_index;
                        if (color256) {
                            // 1 byte per pixel.
                            uint32_t off = tile_off + src_py * 8 + src_px;
                            if (off + 1 > 96 * 1024) continue;
                            pal_index = vram[off];
                        } else {
                            // 4bpp: 4 bytes per row, low nibble = even
                            // pixel, high nibble = odd pixel.
                            uint32_t off = tile_off + src_py * 4 + (src_px / 2);
                            if (off + 1 > 96 * 1024) continue;
                            uint8_t b = vram[off];
                            pal_index = (src_px & 1) ? (b >> 4) : (b & 0x0F);
                            if (pal_index == 0) continue;  // transparent
                            pal_index |= (palette_bank << 4);
                        }
                        if (color256 && pal_index == 0) continue;

                        uint16_t color = load_u16_le(&obj_pal[pal_index * 2]);
                        uint8_t* dst = rgb +
                            (screen_y * kScreenWidth + screen_x) * 3;
                        to_rgb888(color, dst);
                    }
                }
            }
        }
    }
}

#endif

void GbaPpu::render_scanline(uint32_t y,
                             uint16_t dispcnt,
                             const uint8_t* io,
                             const uint8_t* vram,
                             const uint8_t* oam,
                             const uint8_t* pal) {
    if (y == 0) {
        static const uint64_t test = [] {
            const char* e = std::getenv("GBARECOMP_SKIP_DRAW_TEST");
            const long long n = e ? std::atoll(e) : 0;
            return static_cast<uint64_t>(n > 1 ? n : 0);
        }();
        skip_frame_ = has_latched_fb_ && (skip_next_ || (test && frame_count_ % test != 0));
    }
    // (every state the rest of this function keeps between lines starts over
    // at scanline 0 of the next composed frame)
    if (skip_frame_) {
        late_oam_ = false;
        return;
    }
    // BG2/BG3 affine coordinates are backed by hidden current-reference
    // registers. With constant PB/PD, ref + y*delta is equivalent. Mario Kart
    // HBlank-DMAs PA/PB/PC/PD/X/Y for every road scanline, however: each X/Y
    // write reloads the hidden reference and must be used directly rather than
    // multiplied by the absolute screen Y. Track the hardware accumulator and
    // rewrite a local IO image so the established compositor receives the
    // effective reference for this line through its ref + y*delta interface.
    std::array<uint8_t, 0x60> affine_io{};
    std::memcpy(affine_io.data(), io, affine_io.size());
    for (unsigned index = 0; index < affine_line_.size(); ++index) {
        AffineLineState& state = affine_line_[index];
        const uint32_t base = index == 0 ? 0x20u : 0x30u;
        const int32_t external_x = read_s28_ref(io, base + 0x08u);
        const int32_t external_y = read_s28_ref(io, base + 0x0Cu);
        if (y == 0 || !state.valid_x || state.reload_x) {
            state.x = external_x;
            state.valid_x = true;
        }
        if (y == 0 || !state.valid_y || state.reload_y) {
            state.y = external_y;
            state.valid_y = true;
        }
        state.reload_x = false;
        state.reload_y = false;

        const int32_t pb = read_s16(io, base + 0x02u);
        const int32_t pd = read_s16(io, base + 0x06u);
        write_s28_ref(affine_io.data(), base + 0x08u,
                      state.x - static_cast<int32_t>(y) * pb);
        write_s28_ref(affine_io.data(), base + 0x0Cu,
                      state.y - static_cast<int32_t>(y) * pd);
        state.x += pb;
        state.y += pd;
    }

    if (!view_expanded()) {
        render_scanline_internal(work_fb_.data(), y, dispcnt,
                                 affine_io.data(), vram, oam, pal,
                                 kScreenWidth, kScreenHeight);
        return;
    }
    // A late frame commit that turns BG layers on between the frame's start
    // and the composition of line 0: the frame's layout was decided at the
    // start without them, while line 0 already has them, so the repair for a
    // commit further down (late_commit_added_layers) does not see it. Same
    // rule: the layers appear on the next frame. (MOTHER 3, about 1 in 300
    // talks: the dialogue window's bars stood one frame at their native rows,
    // black bands in the middle of the wide picture; rooms 71, 346 and 358.)
    // GBARECOMP_WS_LATE_LAYER=0: shown, as before.
    if (y == 0 && g_ws_late_commit_provider && start_frame_ == frame_count_) {
        static const bool hold = [] { const char* e = std::getenv("GBARECOMP_WS_LATE_LAYER"); return !(e && *e == '0'); }();
        const uint16_t added = static_cast<uint16_t>(dispcnt & ~start_dispcnt_ & 0x0F00u);
        if (hold && added && !((dispcnt ^ start_dispcnt_) & ~0x0F00u)) {
            hold_frame_ = frame_count_;
            hold_layers_ = added;
            if (late_commit_logged_ < 16) {
                ++late_commit_logged_;
                std::fprintf(stderr, "[gbarecomp:ws] late commit frame=%llu before line 0 layers %03x left out\n",
                             static_cast<unsigned long long>(frame_count_), added >> 8);
            }
        }
    }
    if (hold_frame_ == frame_count_) dispcnt = static_cast<uint16_t>(dispcnt & ~hold_layers_);
    // Per-frame native placement: resolved once per composed frame, at
    // scanline 0 (the frame-start hook has just run, so a game's provider
    // answers for this frame), and every row of the frame uses it. After a
    // wide state load the resumed frame asks again at its first scanline and
    // moves the restored seed if the placement changed, so rows the resumed
    // frame never revisits stay aligned with the rest.
    if (y == 0 || origin_repull_) {
        uint32_t left = extra_left_, top = extra_top_;
        resolve_view_origin(&left, &top);
        if (origin_repull_ && y != 0 && (left != frame_left_ || top != frame_top_)) {
            const std::size_t stride = render_width() * 3u;
            constexpr std::size_t kNativeStride = kScreenWidth * 3u;
            std::array<uint8_t, kFramebufferBytes> seed{};
            for (std::size_t sy = 0; sy < kScreenHeight; ++sy)
                std::memcpy(seed.data() + sy * kNativeStride,
                            work_fb_.data() + (sy + frame_top_) * stride + frame_left_ * 3u,
                            kNativeStride);
            std::memset(work_fb_.data(), 0, stride * render_height());
            for (std::size_t sy = 0; sy < kScreenHeight; ++sy)
                std::memcpy(work_fb_.data() + (sy + top) * stride + left * 3u,
                            seed.data() + sy * kNativeStride, kNativeStride);
        }
        frame_left_ = left;
        frame_top_ = top;
        origin_repull_ = false;
    }
    // Every scanline: a full render() (re-present) may have run in between.
    g_ws_compose_origin = {static_cast<int>(frame_left_), static_cast<int>(frame_top_),
                           static_cast<int>(extra_left_), static_cast<int>(extra_top_),
                           static_cast<int>(render_width()), static_cast<int>(render_height())};
    // HUD layout of this frame: asked once, at scanline 0, with the origin
    // just resolved (a frame resumed mid-way after a load has none).
    if (y == 0) {
        resumed_after_load_ = false;
        hud_line_.active = false;
        WsHudFrame f{};
        if (view_expanded() && g_ws_hud_provider &&
            g_ws_hud_provider(&g_ws_compose_origin, 0, &f) &&
            resolve_hud_frame(hud_line_, f))
            capture_hud_overscan(hud_line_, dispcnt, vram, oam, pal);
        // Window continuation of this frame (the preview was handed over at
        // frame start).
        prepare_window_continuation(dispcnt, io);
    }
    if (late_oam_) {
        late_oam_ = false;
        if (view_expanded() && g_ws_late_oam_provider && y < kScreenHeight)
            g_ws_late_oam_provider(oam, hud_line_.active ? &hud_line_.frame : nullptr);
    }
    // Windows switched on while the frame is being drawn (MOTHER 3's blinds:
    // the register commit ends at line 80 of their first frame): from that
    // line on the margins follow each line's own window, row by row. Before,
    // the room showed beside the first lines of the box for that frame.
    // GBARECOMP_WS_LATE_WINDOW=0: off.
    if (y == 0) win_off_at_start_ = !(dispcnt & 0xE000u);
    if (win_off_at_start_ && y > 0 && y < kScreenHeight && (dispcnt & 0x6000u) && !(dispcnt & 0x8000u)) {
        static const bool on = [] { const char* e = std::getenv("GBARECOMP_WS_LATE_WINDOW"); return !(e && *e == '0'); }();
        win_off_at_start_ = false;
        if (on && view_expanded() && g_ws_window_continuation && g_ws_window_rows_continuation && !win_cont_.active) {
            WindowContinuation c;
            for (int w = 0; w < 2; ++w) {
                if (!(dispcnt & (0x2000u << w))) continue;
                c.kind[w] = kWinRows;
                c.rows[w].fill(static_cast<uint16_t>(io[0x40 + 2 * w] | (io[0x41 + 2 * w] << 8)));
                c.win_v[w] = static_cast<uint16_t>(io[0x44 + 2 * w] | (io[0x45 + 2 * w] << 8));
            }
            c.dispcnt_win = static_cast<uint16_t>(dispcnt & 0xE000u);
            c.winin = static_cast<uint16_t>(io[0x48] | (io[0x49] << 8));
            c.winout = static_cast<uint16_t>(io[0x4A] | (io[0x4B] << 8));
            c.active = true;
            win_cont_ = c;
        }
    }
    // A line whose window registers differ from the preview drops the frame
    // back to the legacy margin rules from that line on.
    // (a stretched wipe keeps its frame's shape to the end: its last frame
    // switches the window to the next state at line 153, rows the GBA hides
    // under its letterbox bar and the widened layout uncovered)
    // A closing disc whose last frame empties the window mid-frame (WINnH
    // 0000 from some line on, same controls: MOTHER 3 room 702, line 77 under
    // a 4-px disc) is adopted instead of dropped: the margins (outside the
    // tiny disc) stay what WINOUT shows; dropped, they showed the room for a
    // frame. GBARECOMP_WS_EMPTY_ADOPT=0: dropped as before.
    if (win_cont_.active && !win_cont_.stretch && y < kScreenHeight && !window_line_matches(y, dispcnt, io)) {
        static const bool empty_adopt = [] { const char* e = std::getenv("GBARECOMP_WS_EMPTY_ADOPT"); return !(e && *e == '0'); }();
        auto io16l = [&](uint32_t off) { return static_cast<uint16_t>(io[off] | (io[off + 1] << 8)); };
        bool adopt = empty_adopt && (dispcnt & 0xE000u) == win_cont_.dispcnt_win && io16l(0x48) == win_cont_.winin &&
                     io16l(0x4A) == win_cont_.winout;
        for (int w = 0; w < 2 && adopt; ++w) {
            if (win_cont_.kind[w] == kWinOff) continue;
            const uint16_t live = io16l(0x40u + 2u * w);
            const bool small_disc = win_cont_.has_disc[w] && win_cont_.disc[w].r <= 16.0f;
            adopt = (live >> 8) == (live & 0xFFu) && (win_cont_.kind[w] == kWinEmpty || win_cont_.kind[w] == kWinInterior || small_disc) &&
                    io16l(0x44u + 2u * w) == win_cont_.win_v[w];
        }
        if (adopt) {
            for (int w = 0; w < 2; ++w)
                if (win_cont_.kind[w] != kWinOff)
                    for (uint32_t yy = y; yy < kScreenHeight; ++yy) win_cont_.rows[w][yy] = io16l(0x40u + 2u * w);
        } else if (window_step_adopted(y, dispcnt, io)) {
            adopt = true;
        } else {
        win_cont_.active = false;
        ++win_cont_dropped_;
        }
        if (!adopt && win_cont_drop_logged_ < 16) {
            ++win_cont_drop_logged_;
            std::fprintf(stderr,
                "[gbarecomp:ws] window continuation dropped at line %u frame=%llu "
                "(dispcnt %04x win0h %04x/%04x win1h %04x/%04x)\n",
                y, static_cast<unsigned long long>(frame_count_), dispcnt,
                static_cast<unsigned>(io[0x40] | (io[0x41] << 8)), win_cont_.rows[0][y],
                static_cast<unsigned>(io[0x42] | (io[0x43] << 8)), win_cont_.rows[1][y]);
        }
    }
    const WindowContinuation* wcont = win_cont_.active ? &win_cont_ : nullptr;
    HudLineCtx hud_ctx;
    const HudLineCtx* hud = nullptr;
    if (hud_line_.active) {
        hud_ctx.bg_mask = hud_line_.frame.bg_mask;
        hud_ctx.uncover_bg = hud_line_.frame.uncover_bg;
        hud_ctx.window_clip = (hud_line_.frame.flags & kWsHudWindowClip) != 0;
        hud_ctx.obj_hud = hud_line_.frame.obj_hud;
        hud_ctx.overlay_bg = hud_line_.frame.overlay_bg & 0xFu;
        hud = &hud_ctx;
    }
    // Host-authored extra rows use this frame's published state once: the
    // rows above the native picture at scanline 0, the rows below it right
    // after scanline 159, so each band sees the registers/palette of the
    // native row it borders (a palette fade written mid-frame no longer leaves
    // the bottom band one fade step behind the bottom native rows). They never
    // run emulated scanline timing or affine updates.
    const int rows_above = static_cast<int>(frame_top_);
    const int rows_below = static_cast<int>(render_height()) - static_cast<int>(kScreenHeight) - rows_above;
    // Extra rows a world fill of this frame's HUD layout paints are skipped
    // (hud_world_fill_row).
    if (y == 0 && rows_above) {
        for (int sy = -rows_above; sy < 0; ++sy) {
            if (hud && hud_world_fill_row(hud_line_.frame, sy + rows_above)) continue;
            render_scanline_wide(work_fb_.data(), sy, dispcnt, io, vram, oam, pal,
                                 render_width(), frame_left_, frame_top_, hud, wcont);
        }
    }
    HudLineCtx row_ctx = hud_ctx;
    if (hud && y < kScreenHeight) {
        const std::size_t at = static_cast<std::size_t>(y) * kScreenWidth;
        row_ctx.color = hud_line_.color.data() + at * 3u;
        row_ctx.world = hud_line_.world.data() + at * 3u;
        row_ctx.is_hud = hud_line_.is_hud.data() + at;
        row_ctx.obj = hud_line_.obj.data() + at;
        row_ctx.flags = &hud_line_.line_flags[y];
        hud_under_rows(hud_line_, at, &row_ctx);
    }
    // Late frame commit repair: the registers each native row is composed with.
    if (g_ws_late_commit_provider && y < kScreenHeight) {
        if (line_io_.size() != kScreenHeight * 0x60u) line_io_.assign(kScreenHeight * 0x60u, 0);
        if (y == 0 || line_io_frame_ != frame_count_) { line_io_frame_ = frame_count_; line_io_rows_ = 0; }
        if (y == line_io_rows_) {
            std::memcpy(line_io_.data() + y * 0x60u, affine_io.data(), 0x60u);
            line_dispcnt_[y] = dispcnt;
            line_io_rows_ = y + 1;
        }
    }
    render_scanline_wide(work_fb_.data(), y, dispcnt, affine_io.data(),
                         vram, oam, pal, render_width(), frame_left_, frame_top_,
                         hud ? &row_ctx : nullptr, wcont);
    if (y == 0) frame_pillarboxed_ = false;
    if (y < kScreenHeight && g_ws_pillarbox) frame_pillarboxed_ = true;
    if (y == kScreenHeight - 1 && rows_below) {
        for (int sy = static_cast<int>(kScreenHeight);
             sy < static_cast<int>(kScreenHeight) + rows_below; ++sy) {
            if (hud && hud_world_fill_row(hud_line_.frame, sy + rows_above)) continue;
            render_scanline_wide(work_fb_.data(), sy, dispcnt, io, vram, oam, pal,
                                 render_width(), frame_left_, frame_top_, hud, wcont);
        }
    }
}

// ── Window continuation ─────────────────────────────────────────────────────
bool GbaPpu::window_continuation_wanted() const {
    return view_expanded() && g_ws_window_continuation != 0;
}

void GbaPpu::set_window_preview(int win, const uint16_t* rows, bool valid) {
    if (win < 0 || win > 1) return;
    win_preview_valid_[win] = valid && rows;
    if (win_preview_valid_[win])
        std::memcpy(win_preview_[win].data(), rows, sizeof(uint16_t) * kScreenHeight);
    win_disp_valid_[win] = false;
    win_disp_shape_[win] = false;
    win_disp_ctl_from_[win] = -1;
    win_preview_fresh_ = true;
}

void GbaPpu::latch_window_hint() {
    static const bool on = [] { const char* e = std::getenv("GBARECOMP_WS_HINT_LATCH"); return !(e && *e == '0'); }();
    if (!on) return;
    hint_latch_for_ = frame_count_ + 1;   // VBlank of frame F: for frame F+1
    for (int w = 0; w < 2; ++w)
        hint_latch_ok_[w] = g_ws_window_disc_hint_provider && g_ws_window_disc_hint_provider(w, &hint_latch_[w]) != 0;
}

bool GbaPpu::window_hint(int w, WsWindowDisc* out) const {
    if (!g_ws_window_disc_hint_provider || !out) return false;
    if (hint_latch_for_ == frame_count_) {
        if (hint_latch_ok_[w]) *out = hint_latch_[w];
        return hint_latch_ok_[w];
    }
    return g_ws_window_disc_hint_provider(w, out) != 0;   // no VBlank sample (state load)
}

void GbaPpu::set_window_display(int win, const uint16_t* disp, int ctl_from, bool shape_only) {
    if (win < 0 || win > 1) return;
    win_disp_valid_[win] = disp && win_preview_valid_[win];
    win_disp_shape_[win] = win_disp_valid_[win] && shape_only;
    win_disp_ctl_from_[win] = win_disp_valid_[win] ? ctl_from : -1;
    if (win_disp_valid_[win])
        std::memcpy(win_disp_[win].data(), disp, sizeof(uint16_t) * kScreenHeight);
}

bool GbaPpu::full_render_window_continuation(uint16_t dispcnt, const uint8_t* io,
                                             WindowContinuation* out) const {
    if (!out || !view_expanded() || !g_ws_window_continuation) return false;
    if (!(dispcnt & 0x6000u) || (dispcnt & 0x8000u)) return false;
    auto io16 = [&](uint32_t off) {
        return static_cast<uint16_t>(io[off] | (io[off + 1] << 8));
    };
    WindowContinuation c;
    for (int w = 0; w < 2; ++w) {
        if (!(dispcnt & (0x2000u << w))) continue;
        c.rows[w].fill(io16(0x40u + 2u * w));
        c.win_v[w] = io16(0x44u + 2u * w);
        c.kind[w] = classify_window_lines(c.rows[w].data(), c.win_v[w], &c.disc[w]);
        if (c.kind[w] == kWinOtherShape) {
            if (!g_ws_window_rows_continuation) return false;
            c.kind[w] = kWinRows;
        }
        c.has_disc[w] = c.kind[w] == kWinDisc;
        WsWindowDisc hint;
        static const bool hint_cover = [] { const char* e = std::getenv("GBARECOMP_WS_HINT_COVER"); return !(e && *e == '0'); }();
        if (c.kind[w] == kWinFull && hint_agreed_[w] != 0 && window_hint(w, &hint) &&
            (window_disc_contains_native(hint) ||
             (hint_cover && std::isfinite(hint.r) && hint.cx >= 0.0f && hint.cx < static_cast<float>(kScreenWidth) &&
              hint.cy >= 0.0f && hint.cy < static_cast<float>(kScreenHeight) && hint.r >= 80.0f))) {
            const float ox0 = -static_cast<float>(frame_left_), oy0 = -static_cast<float>(frame_top_);
            c.disc[w] = cover_native(reach_output(hint, ox0, oy0, ox0 + static_cast<float>(render_width()),
                                                  oy0 + static_cast<float>(render_height())));
            c.has_disc[w] = true;
        }
    }
    c.dispcnt_win = static_cast<uint16_t>(dispcnt & 0xE000u);
    c.winin = io16(0x48);
    c.winout = io16(0x4A);
    c.active = true;
    *out = c;
    return true;
}

bool GbaPpu::window_line_matches(uint32_t y, uint16_t dispcnt, const uint8_t* io) const {
    const WindowContinuation& c = win_cont_;
    auto io16 = [&](uint32_t off) {
        return static_cast<uint16_t>(io[off] | (io[off + 1] << 8));
    };
    // A mid-frame WININ / WINOUT write changes only the control inside /
    // outside the same window shapes, from its line on, as on the GBA: the
    // continuation composes every row with the live registers (cont_control),
    // so it goes on with them. Before, the frame dropped to the legacy margin
    // rules from that line (MOTHER 3 round 25, slot 1: the field's VCount chain
    // writes WINOUT 0x11 at line 131 under an iris; the margins below it showed
    // the room). GBARECOMP_WS_WINCTL_ADOPT=0: drop as before.
    static const bool winctl_adopt = [] { const char* e = std::getenv("GBARECOMP_WS_WINCTL_ADOPT"); return !(e && *e == '0'); }();
    if ((dispcnt & 0xE000u) != c.dispcnt_win ||
        (!winctl_adopt && (io16(0x48) != c.winin || io16(0x4A) != c.winout)))
        return false;
    for (int w = 0; w < 2; ++w) {
        if (c.kind[w] == kWinOff) continue;
        if (io16(0x40u + 2u * w) != c.rows[w][y] || io16(0x44u + 2u * w) != c.win_v[w])
            return false;
    }
    return true;
}

// The window's table took its next step while the frame was being drawn (the
// game's fade task ran late: MOTHER 3 room 304, a window box one step larger
// from line 46 on). Same windows and controls, only WINnH differs from the
// preview: this line's margins follow its own span, as on every "rows" line,
// and a disc that moved by at most a step stays. Before, the frame dropped to
// the legacy margin rules there and the margins showed the room for a frame.
// GBARECOMP_WS_STEP_ADOPT=0: dropped as before.
bool GbaPpu::window_step_adopted(uint32_t y, uint16_t dispcnt, const uint8_t* io) {
    static const bool on = [] { const char* e = std::getenv("GBARECOMP_WS_STEP_ADOPT"); return !(e && *e == '0'); }();
    WindowContinuation& c = win_cont_;
    if (!on || !g_ws_window_rows_continuation || (dispcnt & 0xE000u) != c.dispcnt_win) return false;
    constexpr int kStep = 12;   // px a disc's span end moves in one step
    auto io16 = [&](uint32_t off) { return static_cast<uint16_t>(io[off] | (io[off + 1] << 8)); };
    uint8_t kind[2] = {c.kind[0], c.kind[1]};
    for (int w = 0; w < 2; ++w) {
        if (c.kind[w] == kWinOff) continue;
        if (io16(0x44u + 2u * w) != c.win_v[w]) return false;
        const WinLineSpan live = window_line_span(io16(0x40u + 2u * w), c.win_v[w], static_cast<int>(y));
        if (c.has_disc[w]) {
            const WinLineSpan was = window_line_span(c.rows[w][y], c.win_v[w], static_cast<int>(y));
            if (live.on && was.on ? std::abs(live.a - was.a) > kStep || std::abs(live.b - was.b) > kStep
                                  : (live.on ? live.b - live.a : was.on ? was.b - was.a : 0) > 8 * kStep)
                return false;
        } else if ((kind[w] == kWinEmpty || kind[w] == kWinInterior) && live.on &&
                   (live.a == 0 || live.b == static_cast<int>(kScreenWidth))) {
            kind[w] = kWinRows;
        }
    }
    for (int w = 0; w < 2; ++w) {
        if (c.kind[w] == kWinOff) continue;
        c.kind[w] = kind[w];
        c.rows[w][y] = io16(0x40u + 2u * w);
    }
    return true;
}

// Called at line 0 of the scanline compositor: classifies each enabled
// coordinate window from the preview (gba_ppu.h, "Window continuation").
void GbaPpu::prepare_window_continuation(uint16_t dispcnt, const uint8_t* io) {
    WindowContinuation& c = win_cont_;
    c.active = false;
    const bool fresh = win_preview_fresh_;
    win_preview_fresh_ = false;
    auto forget = [&](int w) {
        disc_hist_n_[w] = 0;
        disc_rate_[w] = 0.0f;
        hint_agreed_[w] = -1;
    };
    if (win_cont_trace_ < 0) {
        const char* e = std::getenv("GBARECOMP_WS_WINDOW_TRACE");
        win_cont_trace_ = e && *e && *e != '0' ? 1 : 0;
    }
    if (!view_expanded() || !g_ws_window_continuation) {
        forget(0);
        forget(1);
        return;
    }
    auto io16 = [&](uint32_t off) {
        return static_cast<uint16_t>(io[off] | (io[off + 1] << 8));
    };
    const char* why = nullptr;
    if (!(dispcnt & 0x6000u)) why = "off";
    else if (dispcnt & 0x8000u) why = "obj-window";
    else if (!fresh) why = "no-preview";
    uint8_t kind[2] = {kWinOff, kWinOff};
    bool has_disc[2] = {false, false};
    WsWindowDisc disc[2] = {};
    const char* source[2] = {"", ""};
    WsWindowDisc hint[2] = {};
    bool hinted[2] = {false, false};
    for (int w = 0; w < 2 && !why; ++w) {
        if (!(dispcnt & (0x2000u << w))) continue;
        if (!win_preview_valid_[w]) { why = "dma"; break; }
        // The shape is the drawn one (g_ws_window_display_provider) when given.
        const uint16_t* shape = win_disp_valid_[w] ? win_disp_[w].data() : win_preview_[w].data();
        kind[w] = classify_window_lines(shape, io16(0x44u + 2u * w), &disc[w]);
        hinted[w] = window_hint(w, &hint[w]);
        bool centred = false;
        auto near_hint = [&](const WsWindowDisc& d) {
            return hinted[w] && std::fabs(hint[w].cx - d.cx) <= 4.0f && std::fabs(hint[w].cy - d.cy) <= 4.0f;
        };
        const bool prev_ok = disc_hist_n_[w] >= 1 && disc_hist_[w][disc_hist_n_[w] - 1].frame + 1 == frame_count_;
        const bool hint_follows = prev_ok && near_hint(disc_hist_[w][disc_hist_n_[w] - 1].disc);
        if (kind[w] == kWinOtherShape && prev_ok) {
            // The frame right after a disc frame: the same disc may clip too
            // few native lines to fit (fit_window_lines_centred). Its centre is
            // the game's hint near the previous disc, else the previous disc's.
            const WsWindowDisc& prev = disc_hist_[w][disc_hist_n_[w] - 1].disc;
            const WsWindowDisc anchor = hint_follows ? hint[w] : prev;
            if (fit_window_lines_centred(shape, io16(0x44u + 2u * w), anchor.cx, anchor.cy,
                                         &disc[w])) {
                kind[w] = kWinDisc;
                centred = true;
            }
        } else if (kind[w] == kWinDisc && (hint_follows || near_hint(disc[w])) &&
                   (std::fabs(hint[w].cx - disc[w].cx) > 1.0f || std::fabs(hint[w].cy - disc[w].cy) > 1.0f)) {
            // A short arc (the disc leaving or entering the native picture)
            // fits loosely: the free fit's centre can be several px off the
            // game's (room 318: 103.8,140.7 against 96,149.5 between two
            // frames centred on the game's), and the arc jumped for that
            // frame. When the game's centre fits the spans too, it is kept.
            WsWindowDisc d;
            if (fit_window_lines_centred(shape, io16(0x44u + 2u * w), hint[w].cx, hint[w].cy, &d)) {
                disc[w] = d;
                centred = true;
            }
        }
        if (kind[w] == kWinOtherShape) {
            if (!g_ws_window_rows_continuation) { why = "shape"; break; }
            kind[w] = kWinRows;   // continued row by row (field fades)
        }
        if (kind[w] == kWinDisc && centred) {
            has_disc[w] = true;
            source[w] = "centred";
        } else if (kind[w] == kWinDisc) {
            has_disc[w] = true;
            source[w] = "measured";
            if (hinted[w]) {
                const float dr = std::fabs(hint[w].r - disc[w].r);
                hint_agreed_[w] = std::fabs(hint[w].cx - disc[w].cx) <= 2.0f &&
                                  std::fabs(hint[w].cy - disc[w].cy) <= 2.0f &&
                                  dr <= std::max(4.0f, 0.06f * disc[w].r) ? 1 : 0;
            }
        }
        if (kind[w] != kWinFull) continue;
        // Full: the native picture is inside the window on every line, so
        // the spans cannot tell how far the disc reaches.
        // A full frame whose hint does not yet reach every native corner (an
        // opening disc whose RAM radius lags the window by a step: MOTHER 3
        // room 702, r 144/148 against a 152.7 corner distance) took the whole
        // margins for two frames (a flash before the disc went on). A hint
        // centred in the native picture and at least as large as its half
        // height is taken, grown to cover the picture (full: it does).
        // GBARECOMP_WS_HINT_COVER=0: off.
        static const bool hint_cover = [] { const char* e = std::getenv("GBARECOMP_WS_HINT_COVER"); return !(e && *e == '0'); }();
        const bool hint_near = hinted[w] && hint_cover && std::isfinite(hint[w].r) && hint[w].cx >= 0.0f &&
                               hint[w].cx < static_cast<float>(kScreenWidth) && hint[w].cy >= 0.0f &&
                               hint[w].cy < static_cast<float>(kScreenHeight) && hint[w].r >= 80.0f;
        if (hinted[w] && hint_agreed_[w] != 0 && (window_disc_contains_native(hint[w]) || hint_near)) {
            const float ox0 = -static_cast<float>(frame_left_), oy0 = -static_cast<float>(frame_top_);
            disc[w] = cover_native(reach_output(hint[w], ox0, oy0, ox0 + static_cast<float>(render_width()),
                                                oy0 + static_cast<float>(render_height())));
            has_disc[w] = true;
            source[w] = "hint";
            continue;
        }
        // Closing iris: the hint (the game's RAM radius) is one lerp step ahead
        // of the table on screen, so on the last full frame it is already inside
        // the native corners (MOTHER 3 door 34, fade (3,3): hint 136 while the
        // table still shows ~144; the margins showed the whole room for one
        // frame). Right after a hinted full frame (same centre, a smaller disc,
        // at most halved) this frame is still full: its disc is the smallest
        // one that covers the native picture. A full frame without such a frame
        // before it still ignores a hint that does not contain the picture (the
        // same RAM field can be a slide wipe's x: hint (0,1.5,4)).
        if (hinted[w] && hint_agreed_[w] != 0 && disc_hist_n_[w] >= 1) {
            const DiscSample& last = disc_hist_[w][disc_hist_n_[w] - 1];
            if (!last.measured && last.frame + 1 == frame_count_ && std::isfinite(hint[w].r) &&
                hint[w].r < last.disc.r && 2.0f * hint[w].r >= last.disc.r &&
                std::fabs(hint[w].cx - last.disc.cx) <= 2.0f && std::fabs(hint[w].cy - last.disc.cy) <= 2.0f) {
                disc[w] = cover_native(hint[w]);
                has_disc[w] = true;
                source[w] = "hint";
                continue;
            }
        }
        // Growing disc of the frames just before: keep growing it at the rate
        // measured while the native picture still showed it.
        const int n = disc_hist_n_[w];
        if (n >= 1 && disc_rate_[w] > 0.05f &&
            disc_hist_[w][n - 1].frame + 1 == frame_count_) {
            WsWindowDisc d = disc_hist_[w][n - 1].disc;
            d.r += disc_rate_[w];
            disc[w] = cover_native(d);
            has_disc[w] = true;
            source[w] = "extrapolated";
        }
    }
    if (!why) {
        c.active = true;
        c.ctl_from = -1;
        for (int w = 0; w < 2; ++w) {
            c.kind[w] = kind[w];
            c.has_disc[w] = has_disc[w];
            c.disc[w] = disc[w];
            c.rows[w] = win_preview_[w];
            c.has_disp[w] = win_disp_valid_[w];
            c.disp_shape[w] = c.has_disp[w] && win_disp_shape_[w];
            if (c.has_disp[w]) c.disp[w] = win_disp_[w];
            if (c.kind[w] != kWinOff && win_disp_valid_[w] && win_disp_ctl_from_[w] >= 0)
                c.ctl_from = c.ctl_from < 0 ? win_disp_ctl_from_[w] : std::min(c.ctl_from, win_disp_ctl_from_[w]);
            c.win_v[w] = io16(0x44u + 2u * w);
        }
        c.dispcnt_win = static_cast<uint16_t>(dispcnt & 0xE000u);
        c.winin = io16(0x48);
        c.winout = io16(0x4A);
        // A wipe: every enabled window "rows" (or empty / full) and every
        // native row's span empty, full or anchored at exactly one edge.
        // A wipe's closed (empty) or open (full) frame right after a stretched
        // frame stays stretched: the closed frame switches the registers to
        // the next state at line 153, and dropping the continuation there let
        // the next room's picture show in a band under the closed curtain.
        const bool was_stretch = c.stretch && stretch_frame_ + 1 == frame_count_;
        c.stretch = false;
        // (the wipe's swap frame is not a field frame to the game layer: it
        // carries on from the stretched frame before it)
        if ((g_ws_window_rows_stretch && g_ws_window_rows_continuation) || was_stretch) {
            bool any_rows = false, ok = true;
            for (int w = 0; w < 2 && ok; ++w) {
                if (c.kind[w] == kWinOff || c.kind[w] == kWinEmpty || c.kind[w] == kWinFull) continue;
                if (c.kind[w] != kWinRows) { ok = false; break; }
                any_rows = true;
                const uint16_t* shape = c.has_disp[w] ? c.disp[w].data() : c.rows[w].data();
                for (int y = 1; y < static_cast<int>(kScreenHeight) && ok; ++y) {
                    const WinLineSpan s = window_line_span(shape[y], c.win_v[w], y);
                    if (s.on && s.a > 0 && s.b < static_cast<int>(kScreenWidth)) ok = false;
                }
            }
            const bool glue = g_ws_window_rows_stretch && g_ws_window_rows_continuation;
            c.stretch = ok && (glue ? (any_rows || was_stretch) : (!any_rows && was_stretch));
        }
        c.hold_ctl = -1;
        if (c.stretch) {
            // Whole-output control of an all empty / full frame.
            int uniform = static_cast<int>(c.winout & 0x3Fu);
            for (int w = 0; w < 2; ++w) {
                if (c.kind[w] == kWinRows) { uniform = -1; break; }
                if (c.kind[w] == kWinFull) { uniform = static_cast<int>((c.winin >> (8 * w)) & 0x3Fu); break; }
            }
            const bool swapped = (c.winin & 0x3Fu) == (stretch_winout_ & 0x3Fu) &&
                                 (c.winout & 0x3Fu) == (stretch_winin_ & 0x3Fu) &&
                                 (c.winin & 0x3Fu) != (c.winout & 0x3Fu);
            if (was_stretch && uniform >= 0 && stretch_uniform_ >= 0 && uniform != stretch_uniform_ && swapped)
                c.hold_ctl = stretch_uniform_;
            stretch_uniform_ = c.hold_ctl >= 0 ? c.hold_ctl : uniform;
            stretch_winin_ = c.winin;
            stretch_winout_ = c.winout;
            stretch_frame_ = frame_count_;
        }
        ++win_cont_frames_;
    }
    // Disc history (the "full" extrapolation); anything else restarts it.
    // The hint agreement lasts while the window shows something.
    for (int w = 0; w < 2; ++w) {
        if (!c.active || !has_disc[w]) {
            disc_hist_n_[w] = 0;
            disc_rate_[w] = 0.0f;
            if (!c.active || kind[w] == kWinOff || kind[w] == kWinEmpty) hint_agreed_[w] = -1;
            continue;
        }
        if (disc_hist_n_[w] == kDiscHistory) {
            for (int i = 1; i < kDiscHistory; ++i) disc_hist_[w][i - 1] = disc_hist_[w][i];
            --disc_hist_n_[w];
        }
        disc_hist_[w][disc_hist_n_[w]++] = {frame_count_, disc[w], kind[w] == kWinDisc};
        if (kind[w] != kWinDisc) continue;
        // Growth per frame over the measured discs kept (at least 4 frames
        // apart; the game may grow it every other frame).
        disc_rate_[w] = 0.0f;
        const DiscSample& m1 = disc_hist_[w][disc_hist_n_[w] - 1];
        for (int i = 0; i < disc_hist_n_[w] - 1; ++i) {
            const DiscSample& m0 = disc_hist_[w][i];
            if (!m0.measured || m1.frame < m0.frame + 4) continue;
            disc_rate_[w] = (m1.disc.r - m0.disc.r) / static_cast<float>(m1.frame - m0.frame);
            break;
        }
    }
    // Log when the classification changes (every frame with
    // GBARECOMP_WS_WINDOW_TRACE=1).
    const uint32_t key = c.active
        ? (1u | kind[0] << 4 | kind[1] << 8 | (has_disc[0] ? 1u : 0u) << 12 |
           (has_disc[1] ? 1u : 0u) << 13 | (source[0][0] == 'h' ? 1u : 0u) << 14 |
           (source[1][0] == 'h' ? 1u : 0u) << 15)
        : !why || !std::strcmp(why, "off") ? 0u
        : 2u | static_cast<uint32_t>(static_cast<unsigned char>(why[0])) << 8;
    if (key != win_cont_log_key_ || (win_cont_trace_ && key != 0u)) {
        win_cont_log_key_ = key;
        static const char* const kNames[] = {"off", "empty", "interior", "disc", "full", "rows"};
        auto name = [&](uint8_t k) { return k < 6 ? kNames[k] : "other"; };
        if (!c.active) {
            std::fprintf(stderr, "[gbarecomp:ws] window continuation off (%s) frame=%llu\n",
                         why ? why : "?", static_cast<unsigned long long>(frame_count_));
        } else {
            char text[2][128];
            for (int w = 0; w < 2; ++w) {
                if (has_disc[w])
                    std::snprintf(text[w], sizeof text[w], "%s(%s cx=%.2f cy=%.2f r=%.2f)",
                                  name(kind[w]), source[w], disc[w].cx, disc[w].cy, disc[w].r);
                else
                    std::snprintf(text[w], sizeof text[w], "%s", name(kind[w]));
                if (hinted[w] && kind[w] != kWinOff) {
                    const std::size_t len = std::strlen(text[w]);
                    std::snprintf(text[w] + len, sizeof text[w] - len, " hint=%.2f,%.2f,%.2f%s",
                                  hint[w].cx, hint[w].cy, hint[w].r,
                                  hint_agreed_[w] == 0 ? " (disagreed)" : "");
                }
            }
            std::fprintf(stderr, "[gbarecomp:ws] window continuation win0=%s win1=%s%s frame=%llu hold=%d\n",
                         text[0], text[1], c.stretch ? " stretch" : "",
                         static_cast<unsigned long long>(frame_count_), c.hold_ctl);
        }
    }
}

void GbaPpu::note_affine_reference_write(unsigned bg, bool y_axis) {
    if (bg < 2 || bg > 3) return;
    AffineLineState& state = affine_line_[bg - 2];
    if (y_axis) state.reload_y = true;
    else state.reload_x = true;
}

// ── Late frame commit repair (g_ws_late_commit_provider) ──────────────────
void GbaPpu::note_bg0_vofs(uint16_t v) {
    std::fprintf(stderr, "[gbarecomp:ws] vofs frame=%llu line=%u cyc=%u v=%x\n", static_cast<unsigned long long>(frame_count_),
                 scanline_, dot_in_scanline_ * kCyclesPerDot + cycle_in_dot_, v);
}
void GbaPpu::note_visible_dma(uint32_t dest, uint32_t bytes) {
    if (!g_ws_late_commit_provider || scanline_ >= kScreenHeight) return;
    if (visible_dma_frame_ != frame_count_) {
        visible_dma_frame_ = frame_count_;
        visible_dma_n_ = 0;
    }
    if (visible_dma_n_ < static_cast<int>(visible_dma_.size()))
        visible_dma_[visible_dma_n_++] = {static_cast<uint16_t>(scanline_), dest, bytes};
    if (dest == 0x07000000u && bytes >= 0x400u) late_oam_ = true;
}

// The frame's layout (the HUD layout, the window continuation, the layer set
// the margins were composed with) was decided with the registers rows 0..k-1
// were drawn with. The repair may only bring in what does not change that
// layout: the scroll of world layers and the memory. Refused when the commit
// also changes DISPCNT (layers, windows), a BGxCNT, the window registers,
// MOSAIC, BLDCNT or the scroll of a HUD layer: recomposing rows 0..k-1 with
// row k's layer set under the old layout would draw, for example, a cutscene
// letterbox bar that BG0 turned on at row k in the middle of the output,
// where the layout of the frame never moves it to the edge.
bool GbaPpu::late_commit_layout_kept(int k) const {
    if (line_dispcnt_[0] != line_dispcnt_[k]) return false;
    const uint8_t* r0 = line_io_.data();
    const uint8_t* rk = line_io_.data() + static_cast<std::size_t>(k) * 0x60u;
    auto same = [&](uint32_t off, uint32_t n) { return std::memcmp(r0 + off, rk + off, n) == 0; };
    if (!same(0x08u, 8u) || !same(0x40u, 0x0Eu) || !same(0x50u, 2u)) return false;
    if (hud_line_.active) {
        for (uint32_t bg = 0; bg < 4; ++bg)
            if ((hud_line_.frame.bg_mask >> bg & 1u) && !same(0x10u + 4u * bg, 4u)) return false;
    }
    return true;
}

// A late commit whose only layout change turns BG layers ON (DISPCNT bits 8-11
// set at row k, clear at row 0; nothing else in DISPCNT changes): the BG
// enable bits it adds, else 0. MOTHER 3 opens a dialogue window or a cutscene
// letterbox that way (BG0 on at the commit line, room 36): the frame's layout
// was decided at row 0 without the layer (no HUD layout, no margin class for
// it), so the rows drawn after the commit showed it only through the margin
// fallbacks (the bottom letterbox bar repeated across both margins as a
// subtitle strip, one frame before the dialogue layout moves the bars to the
// output edges: a full-width black band for one frame).
uint16_t GbaPpu::late_commit_added_layers(int k) const {
    if (line_io_frame_ != frame_count_ || line_io_rows_ < kScreenHeight) return 0;
    const uint16_t d0 = line_dispcnt_[0], dk = line_dispcnt_[k];
    const uint16_t added = static_cast<uint16_t>(dk & ~d0 & 0x0F00u);
    if (!added || ((d0 ^ dk) & ~0x0F00u)) return 0;
    return added;
}

// Recomposes every native row that shows a layer the late commit added (and
// the rows below the native picture) with that layer left out: the layer
// appears on the next frame, with the layout of a frame that has it from row
// 0. Each row keeps its own recorded registers otherwise.
void GbaPpu::recompose_without_layers(uint16_t added, const uint8_t* vram, const uint8_t* oam,
                                      const uint8_t* pal) {
    const WindowContinuation* wcont = win_cont_.active ? &win_cont_ : nullptr;
    HudLineCtx hud_ctx;
    const HudLineCtx* hud = nullptr;
    if (hud_line_.active) {
        hud_ctx.bg_mask = hud_line_.frame.bg_mask;
        hud_ctx.uncover_bg = hud_line_.frame.uncover_bg;
        hud_ctx.window_clip = (hud_line_.frame.flags & kWsHudWindowClip) != 0;
        hud_ctx.obj_hud = hud_line_.frame.obj_hud;
        hud_ctx.overlay_bg = hud_line_.frame.overlay_bg & 0xFu;
        hud = &hud_ctx;
    }
    g_ws_compose_origin = {static_cast<int>(frame_left_), static_cast<int>(frame_top_),
                           static_cast<int>(extra_left_), static_cast<int>(extra_top_),
                           static_cast<int>(render_width()), static_cast<int>(render_height())};
    for (int y = 0; y < static_cast<int>(kScreenHeight); ++y) {
        if (!(line_dispcnt_[y] & added)) continue;
        const uint8_t* io = line_io_.data() + static_cast<std::size_t>(y) * 0x60u;
        const uint16_t dispcnt = static_cast<uint16_t>(line_dispcnt_[y] & ~added);
        HudLineCtx row_ctx = hud_ctx;
        if (hud) {
            const std::size_t at = static_cast<std::size_t>(y) * kScreenWidth;
            row_ctx.color = hud_line_.color.data() + at * 3u;
            row_ctx.world = hud_line_.world.data() + at * 3u;
            row_ctx.is_hud = hud_line_.is_hud.data() + at;
            row_ctx.obj = hud_line_.obj.data() + at;
            row_ctx.flags = &hud_line_.line_flags[y];
            hud_under_rows(hud_line_, at, &row_ctx);
        }
        render_scanline_wide(work_fb_.data(), y, dispcnt, io, vram, oam, pal,
                             render_width(), frame_left_, frame_top_,
                             hud ? &row_ctx : nullptr, wcont);
    }
    // The rows below the native picture: composed after row 159 with its
    // registers (render_scanline).
    const int last = static_cast<int>(kScreenHeight) - 1;
    const int rows_above = static_cast<int>(frame_top_);
    const int rows_below = static_cast<int>(render_height()) - static_cast<int>(kScreenHeight) - rows_above;
    if (rows_below > 0 && (line_dispcnt_[last] & added)) {
        const uint8_t* io = line_io_.data() + static_cast<std::size_t>(last) * 0x60u;
        const uint16_t dispcnt = static_cast<uint16_t>(line_dispcnt_[last] & ~added);
        for (int sy = static_cast<int>(kScreenHeight);
             sy < static_cast<int>(kScreenHeight) + rows_below; ++sy) {
            if (hud && hud_world_fill_row(hud_line_.frame, sy + rows_above)) continue;
            render_scanline_wide(work_fb_.data(), sy, dispcnt, io, vram, oam, pal,
                                 render_width(), frame_left_, frame_top_, hud, wcont);
        }
    }
    ++late_commit_repairs_;
}

void GbaPpu::repair_late_commit(const uint8_t* vram, const uint8_t* oam, const uint8_t* pal) {
    if (!g_ws_late_commit_provider || !view_expanded()) return;
    const int n = visible_dma_frame_ == frame_count_ ? visible_dma_n_ : 0;
    // GBARECOMP_WS_LATE_LOG=1 (diagnostics, off by default): a BG layer that
    // came on or went off after line 0 of this frame, with the DMAs seen.
    static const bool late_log = [] { const char* e = std::getenv("GBARECOMP_WS_LATE_LOG"); return e && *e == '1'; }();
    if (late_log && line_io_frame_ == frame_count_ && line_io_rows_ >= kScreenHeight) {
        for (int y = 1; y < static_cast<int>(kScreenHeight); ++y) {
            if (!((line_dispcnt_[y] ^ line_dispcnt_[0]) & 0x0F00u)) continue;
            std::fprintf(stderr, "[gbarecomp:ws] late-bg frame=%llu line=%d dispcnt %04x->%04x hud=%d dmas=",
                         static_cast<unsigned long long>(frame_count_), y, line_dispcnt_[0], line_dispcnt_[y],
                         hud_line_.active ? 1 : 0);
            for (int i = 0; i < n; ++i)
                std::fprintf(stderr, "%u:%08x+%x ", visible_dma_[i].line, visible_dma_[i].dest, visible_dma_[i].bytes);
            std::fprintf(stderr, "\n");
            break;
        }
        late_commit_logged_ = 0;
        if (line_dispcnt_[80] & 0x0100u) {   // BG0VOFS and DISPSTAT where they change
            std::fprintf(stderr, "[gbarecomp:ws] bg0 lines frame=%llu", static_cast<unsigned long long>(frame_count_));
            int last = -1;
            for (int y = 0; y < static_cast<int>(kScreenHeight); ++y) {
                const uint8_t* li = line_io_.data() + static_cast<std::size_t>(y) * 0x60u;
                const int v = li[0x12] | (li[0x13] << 8);
                if (v != last) std::fprintf(stderr, " %d:%x/%02x%02x", y, v, li[5], li[4]);
                last = v;
            }
            std::fprintf(stderr, "\n");
        }
    }
    const int k = g_ws_late_commit_provider(visible_dma_.data(), n);
    if (k <= 0) return;
    const char* why = nullptr;
    if (k >= static_cast<int>(kScreenHeight)) why = "range";
    else if (line_io_frame_ != frame_count_ || line_io_rows_ <= static_cast<uint32_t>(k)) why = "rows";
    else if (hblank_dma_frame_ == frame_count_ + 1u) why = "hblank-dma";
    else if (line_dispcnt_[k] & 0x0087u) why = "mode";  // BG mode != 0 or forced blank
    else if (!late_commit_layout_kept(k)) why = "layout";
    // A commit that only turns BG layers on keeps the frame without them.
    const uint16_t added = why && !std::strcmp(why, "layout") ? late_commit_added_layers(k) : 0u;
    if (late_commit_logged_ < 16) {
        ++late_commit_logged_;
        if (added)
            std::fprintf(stderr, "[gbarecomp:ws] late commit frame=%llu rows=0..%d layers %03x left out\n",
                         static_cast<unsigned long long>(frame_count_), k - 1, added >> 8);
        else
            std::fprintf(stderr, "[gbarecomp:ws] late commit frame=%llu rows=0..%d %s%s\n",
                         static_cast<unsigned long long>(frame_count_), k - 1,
                         why ? "refused: " : "recomposed", why ? why : "");
    }
    if (added) {
        recompose_without_layers(added, vram, oam, pal);
        return;
    }
    if (why) return;
    const uint8_t* io = line_io_.data() + static_cast<std::size_t>(k) * 0x60u;
    const uint16_t dispcnt = line_dispcnt_[k];
    const WindowContinuation* wcont = win_cont_.active ? &win_cont_ : nullptr;
    HudLineCtx hud_ctx;
    const HudLineCtx* hud = nullptr;
    if (hud_line_.active) {
        hud_ctx.bg_mask = hud_line_.frame.bg_mask;
        hud_ctx.uncover_bg = hud_line_.frame.uncover_bg;
        hud_ctx.window_clip = (hud_line_.frame.flags & kWsHudWindowClip) != 0;
        hud_ctx.obj_hud = hud_line_.frame.obj_hud;
        hud_ctx.overlay_bg = hud_line_.frame.overlay_bg & 0xFu;
        hud = &hud_ctx;
    }
    g_ws_compose_origin = {static_cast<int>(frame_left_), static_cast<int>(frame_top_),
                           static_cast<int>(extra_left_), static_cast<int>(extra_top_),
                           static_cast<int>(render_width()), static_cast<int>(render_height())};
    // The game's margin state may change with what the commit wrote (asked
    // before any row is recomposed, so the rows below see it too).
    const bool refresh = g_ws_margin_refresh_provider && line_io_rows_ >= kScreenHeight &&
                         g_ws_margin_refresh_provider() != 0;
    // Rows above the native picture (composed at scanline 0 with the stale
    // registers), then the native rows the commit had not reached.
    const int rows_above = static_cast<int>(frame_top_);
    for (int sy = -rows_above; sy < 0; ++sy) {
        if (hud && hud_world_fill_row(hud_line_.frame, sy + rows_above)) continue;
        render_scanline_wide(work_fb_.data(), sy, dispcnt, io, vram, oam, pal,
                             render_width(), frame_left_, frame_top_, hud, wcont);
    }
    for (int y = 0; y < k; ++y) {
        HudLineCtx row_ctx = hud_ctx;
        if (hud) {
            const std::size_t at = static_cast<std::size_t>(y) * kScreenWidth;
            row_ctx.color = hud_line_.color.data() + at * 3u;
            row_ctx.world = hud_line_.world.data() + at * 3u;
            row_ctx.is_hud = hud_line_.is_hud.data() + at;
            row_ctx.obj = hud_line_.obj.data() + at;
            row_ctx.flags = &hud_line_.line_flags[y];
            hud_under_rows(hud_line_, at, &row_ctx);
        }
        render_scanline_wide(work_fb_.data(), y, dispcnt, io, vram, oam, pal,
                             render_width(), frame_left_, frame_top_,
                             hud ? &row_ctx : nullptr, wcont);
    }
    if (refresh) {
        // The margins of rows k..159 (each with its own registers; its native
        // pixels kept as drawn) and the rows below the native picture.
        const std::size_t row_bytes = static_cast<std::size_t>(render_width()) * 3u;
        std::array<uint8_t, kScreenWidth * 3> native{};
        for (int y = k; y < static_cast<int>(kScreenHeight); ++y) {
            uint8_t* row = work_fb_.data() + static_cast<std::size_t>(y + static_cast<int>(frame_top_)) * row_bytes +
                           static_cast<std::size_t>(frame_left_) * 3u;
            std::memcpy(native.data(), row, native.size());
            render_scanline_wide(work_fb_.data(), y, line_dispcnt_[y],
                                 line_io_.data() + static_cast<std::size_t>(y) * 0x60u, vram, oam, pal,
                                 render_width(), frame_left_, frame_top_, hud, wcont);
            std::memcpy(row, native.data(), native.size());
        }
        const int last = static_cast<int>(kScreenHeight) - 1;
        const int rows_below = static_cast<int>(render_height()) - static_cast<int>(kScreenHeight) - rows_above;
        for (int sy = static_cast<int>(kScreenHeight);
             sy < static_cast<int>(kScreenHeight) + rows_below; ++sy) {
            if (hud && hud_world_fill_row(hud_line_.frame, sy + rows_above)) continue;
            render_scanline_wide(work_fb_.data(), sy, line_dispcnt_[last],
                                 line_io_.data() + static_cast<std::size_t>(last) * 0x60u, vram, oam, pal,
                                 render_width(), frame_left_, frame_top_, hud, wcont);
        }
    }
    ++late_commit_repairs_;
}

void GbaPpu::latch_framebuffer(uint16_t dispcnt,
                               const uint8_t* io,
                               const uint8_t* vram,
                               const uint8_t* oam,
                               const uint8_t* pal) {
    render(work_fb_.data(), dispcnt, io, vram, oam, pal);
    // work_fb_ now holds a frame composed at render()'s placement (with its
    // own HUD layout); the scanline compositor's capture no longer applies.
    frame_left_ = rendered_left_;
    frame_top_ = rendered_top_;
    resumed_after_load_ = false;
    hud_line_.active = false;
    // render() already applied g_ws_uniform_native_fill to work_fb_.
    frame_pillarboxed_ = false;
    mark_framebuffer_latched();
    // A HUD layout composed by render(): serialize() writes the authentic
    // native crop, not the laid-out picture.
    if (view_expanded() && rendered_hud_ && rendered_native_.size() == kFramebufferBytes) {
        latched_native_ = rendered_native_;
        latched_hud_ = true;
    }
}

void GbaPpu::note_skipped_frame() {
    if (!view_expanded() || !g_ws_hud_hold_provider) return;
    const bool can_hold = hud_shown_.active && hud_shown_.width == render_width() &&
                          hud_shown_.height == render_height();
    g_ws_hud_hold_provider(can_hold ? 1 : 0);
}

// See g_ws_keep_last_picture. Called with latched_fb_ still holding the frame
// on screen and work_fb_ the frame just composed (before any HUD move).
bool GbaPpu::keep_last_picture() {
    const std::size_t bytes = render_bytes(), stride = render_width() * 3u;
    constexpr std::size_t kNativeStride = kScreenWidth * 3u;
    constexpr std::size_t kPixels = static_cast<std::size_t>(kScreenWidth) * kScreenHeight;
    constexpr int kHudFrames = 4;
    // The world of a native picture: its HUD pixels replaced by what is under them.
    auto uncover = [&](std::vector<uint8_t>& rgb, const HudCapture& hud) {
        if (!hud.active || hud.is_hud.size() != kPixels || hud.world.size() != kPixels * 3u) return;
        for (std::size_t at = 0; at < kPixels; ++at)
            if (hud.is_hud[at] == 1) std::memcpy(rgb.data() + at * 3u, hud.world.data() + at * 3u, 3);
    };
    if (!kept_on_) {
        if (!latched_open_ || !has_latched_fb_) return false;
        kept_out_.assign(latched_fb_.begin(), latched_fb_.begin() + static_cast<std::ptrdiff_t>(bytes));
        kept_left_ = latched_left_;
        kept_top_ = latched_top_;
        kept_hud_ = 0;
        kept_had_hud_ = latched_hud_;
        kept_native_.resize(kFramebufferBytes);
        if (latched_hud_ && latched_native_.size() == kFramebufferBytes) {
            kept_native_ = latched_native_;
            uncover(kept_native_, hud_shown_);
        } else {
            for (std::size_t y = 0; y < kScreenHeight; ++y)
                std::memcpy(kept_native_.data() + y * kNativeStride,
                            latched_fb_.data() + (y + latched_top_) * stride + latched_left_ * 3u, kNativeStride);
        }
    }
    if (kept_out_.size() != bytes) return false;
    if ((kept_had_hud_ || hud_line_.active) && ++kept_hud_ > kHudFrames) return false;
    std::vector<uint8_t> native(kFramebufferBytes), world;
    for (std::size_t y = 0; y < kScreenHeight; ++y)
        std::memcpy(native.data() + y * kNativeStride,
                    work_fb_.data() + (y + frame_top_) * stride + frame_left_ * 3u, kNativeStride);
    world = native;
    uncover(world, hud_line_);
    // A picture of one colour now (the end of a fade: black): nothing of the
    // old one is left to keep, the margins take the colour.
    if (!std::memcmp(world.data(), world.data() + 3, world.size() - 3u)) return false;
    int changed = 0;
    constexpr int kLimit = static_cast<int>(kPixels / 8u);
    for (std::size_t at = 0; at < kPixels * 3u && changed <= kLimit; at += 3u)
        changed += std::memcmp(kept_native_.data() + at, world.data() + at, 3) != 0;
    if (changed > kLimit) return false;
    std::memcpy(latched_fb_.data(), kept_out_.data(), bytes);
    for (std::size_t y = 0; y < kScreenHeight; ++y) {
        const uint8_t* a = kept_native_.data() + y * kNativeStride;
        const uint8_t* b = world.data() + y * kNativeStride;
        uint8_t* out = latched_fb_.data() + (y + kept_top_) * stride + kept_left_ * 3u;
        if (!std::memcmp(a, b, kNativeStride)) continue;
        // (a native pixel the layout moved or covered is not on screen here)
        for (std::size_t x = 0; x < kNativeStride; x += 3u)
            if (!std::memcmp(out + x, a + x, 3)) std::memcpy(out + x, b + x, 3);
    }
    latched_native_.swap(native);
    latched_left_ = kept_left_;
    latched_top_ = kept_top_;
    latched_hud_ = true;   // serialize() writes latched_native_
    if (!kept_on_ && kept_logged_++ < 64)
        std::fprintf(stderr, "[gbarecomp:ws] picture kept frame=%llu changed=%d native_at=%u,%u\n",
                     static_cast<unsigned long long>(frame_count_), changed, latched_left_, latched_top_);
    kept_on_ = true;
    hud_line_.active = false;   // hud_shown_ is still the frame on screen
    return true;
}

void GbaPpu::mark_framebuffer_latched() {
    if (view_expanded() && g_ws_keep_last_picture && frame_pillarboxed_ && keep_last_picture()) {
        frame_pillarboxed_ = false;
        has_latched_fb_ = true;
        audit_latched_frame();
        if (g_ws_frame_latched_provider)
            g_ws_frame_latched_provider(latched_fb_.data(), static_cast<std::size_t>(render_width()) * 3u,
                                        static_cast<int>(render_width()), static_cast<int>(render_height()));
        return;
    }
    kept_on_ = false;
    latched_open_ = view_expanded() && !frame_pillarboxed_;
    std::memcpy(latched_fb_.data(), work_fb_.data(), render_bytes());
    latched_left_ = frame_left_;
    latched_top_ = frame_top_;
    latched_hud_ = false;
    // HUD layout of the frame just completed: composed into the latch only,
    // so work_fb_ (the compositor's target, rewritten row by row next frame)
    // stays the plain composition. The authentic native crop is kept aside
    // for serialize().
    // g_ws_hud_hold_provider: the kept capture of the frame on screen is shown
    // again (same placement and output size only), over this frame's world.
    bool held = false;
    if (view_expanded() && g_ws_hud_hold_provider) {
        const bool can_hold = hud_line_.active && hud_shown_.active &&
            hud_shown_.left == frame_left_ && hud_shown_.top == frame_top_ &&
            hud_shown_.width == render_width() && hud_shown_.height == render_height();
        held = g_ws_hud_hold_provider(can_hold ? 1 : 0) != 0 && can_hold;
    }
    if (view_expanded() && hud_line_.active) {
        latched_native_.resize(kFramebufferBytes);
        constexpr std::size_t kNativeStride = kScreenWidth * 3u;
        const std::size_t wide_stride = render_width() * 3u;
        for (std::size_t y = 0; y < kScreenHeight; ++y)
            std::memcpy(latched_native_.data() + y * kNativeStride,
                        latched_fb_.data() + (y + latched_top_) * wide_stride + latched_left_ * 3u,
                        kNativeStride);
        if (held) {
            latched_hud_ = compose_hud(hud_shown_, hud_shown_.frame, latched_fb_.data(),
                                       frame_left_, frame_top_, &hud_line_);
            if (!latched_hud_) held = false;
        }
        if (!held)
            latched_hud_ = compose_hud(hud_line_, hud_line_.frame, latched_fb_.data(),
                                       frame_left_, frame_top_);
    }
    // GBARECOMP_WS_LATE_LOG=1 (diagnostics, off by default): BG0 is on in this
    // frame's native picture and no HUD layout placed it.
    static const bool place_log = [] { const char* e = std::getenv("GBARECOMP_WS_LATE_LOG"); return e && *e == '1'; }();
    if (place_log && view_expanded() && !latched_hud_ && line_io_rows_ >= kScreenHeight && !(line_dispcnt_[80] & 7u) &&
        (line_dispcnt_[80] & 0x0100u)) {
        unsigned causes = 0;
        for (uint8_t c : hud_line_.line_flags) causes |= c;
        std::fprintf(stderr, "[gbarecomp:ws] bg0 unplaced frame=%llu layout=%d causes=%u bldcnt=%02x%02x vofs=%x/%x\n",
                     static_cast<unsigned long long>(frame_count_), hud_line_.active ? 1 : 0, hud_line_.active ? causes : 0u,
                     line_io_[80 * 0x60u + 0x51u], line_io_[80 * 0x60u + 0x50u], line_io_[0x12u], line_io_[80 * 0x60u + 0x12u]);
    }
    // g_ws_uniform_native_fill: a pillarboxed frame whose native picture (the
    // plain composition in work_fb_, before any HUD move) is one colour.
    // Else a border ring of one colour paints the margins (no HUD layout).
    if (view_expanded() && g_ws_uniform_native_fill && frame_pillarboxed_) {
        const uint8_t* native = work_fb_.data() + (latched_top_ * render_width() + latched_left_) * 3u;
        if (!fill_uniform_native(latched_fb_.data(), native, render_width() * 3u)) {
            if (!latched_hud_)
                fill_border_native(latched_fb_.data(), native, render_width() * 3u, static_cast<int>(latched_left_),
                                   static_cast<int>(latched_top_));
            else
                clear_border_fill();
        }
    } else if (view_expanded() && !g_ws_pillarbox) {
        clear_border_fill();   // margins open: the next pillarboxed frame decides afresh
    }
    frame_pillarboxed_ = false;
    if (view_expanded() && g_ws_frame_post_provider)
        g_ws_frame_post_provider(latched_fb_.data(), static_cast<std::size_t>(render_width()) * 3u,
                                 static_cast<int>(render_width()), static_cast<int>(render_height()),
                                 static_cast<int>(latched_left_), static_cast<int>(latched_top_));
    // Keep the capture of the frame now on screen (native-sized, independent
    // of the output geometry) so a re-present after a view change can lay it
    // out again; the compositor's next frame starts from the other buffers.
    if (held) {
        hud_line_.active = false;   // the kept capture is still the frame on screen
    } else if (latched_hud_) {
        std::swap(hud_line_, hud_shown_);
        hud_shown_.active = true;
        hud_shown_.left = frame_left_;
        hud_shown_.top = frame_top_;
        hud_shown_.width = render_width();
        hud_shown_.height = render_height();
        hud_line_.active = false;
    } else {
        hud_shown_.active = false;
    }
    has_latched_fb_ = true;
    if (view_expanded()) audit_latched_frame();
    if (view_expanded() && g_ws_frame_latched_provider)
        g_ws_frame_latched_provider(latched_fb_.data(), static_cast<std::size_t>(render_width()) * 3u,
                                    static_cast<int>(render_width()), static_cast<int>(render_height()));
}

// GBARECOMP_WS_AUDIT=1 (sweeps, debugging; default off): per latched expanded
// frame, 16x16 blocks of the output are hashed and compared with the two
// previous frames. A block that changed and changed back (A-B-A) is a blink;
// blinks in blocks wholly outside the native picture while no block inside it
// blinks are logged (`margin-blink`). Margins that are black while the native
// picture is not, up to its own edges, are logged when that starts and ends
// (`black-margins`).
void GbaPpu::audit_latched_frame() {
    // GBARECOMP_WS_BLIP=N (diagnostics, off by default): pixels that changed
    // for one to three frames and went back to what they were, logged when
    // there are at least N of them (`blip`, with the first frame that shows
    // them, how many frames, the count and the box they span).
    static const long blip_min = [] { const char* e = std::getenv("GBARECOMP_WS_BLIP"); return e ? std::atol(e) : 0L; }();
    if (blip_min > 0) {
        static std::array<std::vector<std::uint8_t>, 5> ring;
        static std::array<std::uint32_t, 5> dims{};
        static std::uint64_t seq = 0;
        const std::size_t bytes = render_bytes();
        auto& cur = ring[seq % 5];
        cur.assign(latched_fb_.data(), latched_fb_.data() + bytes);
        dims[seq % 5] = render_width() << 16 | render_height();
        for (std::uint64_t len = 1; len <= 3 && seq > len; ++len) {
            const auto& a = ring[(seq - len - 1) % 5];
            bool same = dims[(seq - len - 1) % 5] == dims[seq % 5];
            for (std::uint64_t j = 1; j <= len; ++j) same = same && dims[(seq - j) % 5] == dims[seq % 5];
            if (!same) continue;
            long count = 0;
            int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
            const int bw = static_cast<int>(render_width());
            for (std::size_t p = 0; p + 2 < bytes; p += 3) {
                auto eq = [&](const std::vector<std::uint8_t>& v) { return v[p] == a[p] && v[p + 1] == a[p + 1] && v[p + 2] == a[p + 2]; };
                if (!eq(cur)) continue;
                bool all = true;
                for (std::uint64_t j = 1; j <= len && all; ++j) all = !eq(ring[(seq - j) % 5]);
                if (!all) continue;
                ++count;
                const int px = static_cast<int>(p / 3) % bw, py = static_cast<int>(p / 3) / bw;
                x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
            }
            if (count >= blip_min)
                std::fprintf(stderr, "[gbarecomp:ws] blip frame=%llu len=%d px=%ld x=%d-%d y=%d-%d\n",
                             static_cast<unsigned long long>(frame_count_ - len), static_cast<int>(len), count, x0, x1, y0, y1);
        }
        // `black-flash` / `black-gap`: solid blocks (a box, a bar) that were
        // black, or not black, for 1 to 15 frames only.
        {
            static std::vector<std::uint8_t> was;
            static std::vector<std::uint32_t> since;
            static std::uint32_t fdims = 0;
            const std::size_t n = bytes / 3;
            const bool fresh = was.size() != n || fdims != dims[seq % 5];
            if (fresh) { was.assign(n, 2); since.assign(n, 0); fdims = dims[seq % 5]; }
            struct Box { long count = 0; int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1; } box[2][16];
            const int bw = static_cast<int>(render_width());
            const std::uint32_t now = static_cast<std::uint32_t>(seq) + 1000u;
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint8_t* q = cur.data() + i * 3;
                const std::uint8_t b = (q[0] | q[1] | q[2]) == 0;
                if (b == was[i]) continue;
                const std::uint32_t d = now - since[i];
                if (was[i] < 2 && d <= 15u) {
                    Box& k = box[was[i]][d];
                    const int px = static_cast<int>(i) % bw, py = static_cast<int>(i) / bw;
                    ++k.count;
                    k.x0 = std::min(k.x0, px); k.x1 = std::max(k.x1, px); k.y0 = std::min(k.y0, py); k.y1 = std::max(k.y1, py);
                }
                was[i] = b;
                since[i] = now;
            }
            for (int c = 0; c < 2; ++c)
                for (int d = 1; d <= 15; ++d) {
                    const Box& k = box[c][d];
                    if (k.count < 600 || k.count * 10 < 6L * (k.x1 - k.x0 + 1) * (k.y1 - k.y0 + 1)) continue;
                    std::fprintf(stderr, "[gbarecomp:ws] black-%s frame=%llu len=%d px=%ld x=%d-%d y=%d-%d\n", c ? "flash" : "gap",
                                 static_cast<unsigned long long>(frame_count_ - d), d, k.count, k.x0, k.x1, k.y0, k.y1);
                }
        }
        ++seq;
    }
    static const bool on = [] { const char* e = std::getenv("GBARECOMP_WS_AUDIT"); return e && *e == '1'; }();
    if (!on) return;
    const int w = static_cast<int>(render_width()), h = static_cast<int>(render_height());
    const int nl = latched_left_, nt = latched_top_;
    const int bw = (w + 15) / 16, bh = (h + 15) / 16;
    static std::vector<std::uint32_t> h0, h1;
    static int pw = 0, ph = 0, pl0 = -1, pt0 = -1, pl1 = -1, pt1 = -1;
    static bool black_on = false;
    std::vector<std::uint32_t> hn(std::size_t(bw) * bh, 0);
    const std::uint8_t* fb = latched_fb_.data();
    long margin_px = 0, margin_black = 0, native_px = 0, native_black = 0, edge_px = 0, edge_black = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = fb + std::size_t(y) * w * 3;
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + x * 3;
            auto& hv = hn[std::size_t(y / 16) * bw + x / 16];
            hv = (hv ^ (p[0] | (p[1] << 8) | (p[2] << 16))) * 0x01000193u;
            const bool native = x >= nl && x < nl + 240 && y >= nt && y < nt + 160;
            const bool black = !(p[0] | p[1] | p[2]);
            if (native) {
                ++native_px; native_black += black;
                if (x < nl + 8 || x >= nl + 232 || y < nt + 8 || y >= nt + 152) { ++edge_px; edge_black += black; }
            } else { ++margin_px; margin_black += black; }
        }
    }
    const bool black_now = margin_px > 0 && margin_black * 100 >= margin_px * 99 && native_black * 2 < native_px &&
                           edge_black * 2 < edge_px;   // (a picture black at its own edges, an iris, goes on black)
    if (black_now != black_on) {
        std::fprintf(stderr, "[gbarecomp:audit] black-margins %s frame=%llu native_at=%d,%d\n", black_now ? "start" : "end",
                     static_cast<unsigned long long>(frame_count_), nl, nt);
        black_on = black_now;
    }
    if (pw == w && ph == h && h0.size() == hn.size() && h1.size() == hn.size() && pl0 == nl && pl1 == nl &&
        pt0 == nt && pt1 == nt) {
        int bm = 0, bn = 0, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
        for (int by = 0; by < bh; ++by)
            for (int bx = 0; bx < bw; ++bx) {
                const std::size_t i = std::size_t(by) * bw + bx;
                if (!(h1[i] != h0[i] && h1[i] != hn[i] && h0[i] == hn[i])) continue;
                const int X0 = bx * 16, Y0 = by * 16, X1 = std::min(w, X0 + 16), Y1 = std::min(h, Y0 + 16);
                const bool outside = X1 <= nl || X0 >= nl + 240 || Y1 <= nt || Y0 >= nt + 160;
                const bool inside = X0 >= nl && X1 <= nl + 240 && Y0 >= nt && Y1 <= nt + 160;
                if (outside) {
                    ++bm;
                    x0 = std::min(x0, X0); y0 = std::min(y0, Y0); x1 = std::max(x1, X1); y1 = std::max(y1, Y1);
                } else if (inside) {
                    ++bn;
                }
            }
        if (bm >= 2 && bn == 0)
            std::fprintf(stderr, "[gbarecomp:audit] margin-blink frame=%llu blocks=%d box=%d,%d,%d,%d native_at=%d,%d\n",
                         static_cast<unsigned long long>(frame_count_ - 1), bm, x0, y0, x1, y1, nl, nt);
    }
    h0 = std::move(h1);
    h1 = std::move(hn);
    pw = w; ph = h;
    pl0 = pl1; pt0 = pt1; pl1 = nl; pt1 = nt;
}

}  // namespace gba
