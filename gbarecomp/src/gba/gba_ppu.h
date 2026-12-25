// gba_ppu.h — GBA PPU minimal state.
//
// Phase 2.3 scope: enough PPU to advance VCOUNT and the DISPSTAT
// VBlank/HBlank/VCount-match flags. Real rendering (BG modes,
// sprites, blending, etc.) lands in Phase 2.4+.
//
// Cycle accounting per GBATEK § "GBA Picture Processing Unit":
//   1 dot           = 4 cycles
//   HDraw window    = 252 dots (1008 cycles) per scanline
//   HBlank window   = 56 dots  (224 cycles) per scanline
//   scanline total  = 308 dots / 1232 cycles
//   visible lines   = 160
//   VBlank lines    = 68 (scanlines 160..227)
//   frame total     = 228 scanlines = 280896 cycles
//
// VCOUNT increments at the start of each scanline. HBlank flag sets
// at dot 252 (cycle 1008 of the line), clears at start of next line.

#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstddef>
#include <vector>

namespace gbarecomp::debug { class SnapshotWriter; class SnapshotReader; }

namespace gba {

// ── HUD layout (opt-in, expanded rendering only; see g_ws_hud_provider) ──
// A game may lay its screen-space UI (HUD) out against the OUTPUT edges
// instead of leaving it inside the native 240x160 picture. The expanded
// renderer then marks, per native pixel, whether the visible candidate came
// from a HUD layer (BG bit in bg_mask) or a HUD OBJ (obj_hud), keeps the
// best non-HUD candidate under it (the world), and once the frame is
// complete moves the HUD pixels by rectangles (regions) and paints
// full-output-width colour bands (fills). The native picture itself is never
// re-rendered and guest memory is never touched: this is a pure
// re-arrangement of pixels the native frame showed.
constexpr int kWsHudMaxRegions = 8;
constexpr int kWsHudMaxFills = 4;
struct WsHudRegion {               // native source rect [x0,x1) x [y0,y1);
    std::int16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::int16_t dx = 0, dy = 0;   // output = native + (dx, dy)
};
// Fill modes. kWsHudFillHud paints an output row only where the sampled
// native pixel is HUD, with that pixel's colour (a slide is frame-exact).
// kWsHudFillWorld always paints, with the world (non-HUD) colour at the
// sample: the world captured under a HUD pixel, else the composed pixel. It
// extends a uniform background over rows whose own scanlines showed it at
// another moment of a mid-frame palette change. kWsHudFillComposed always
// paints, with the sample's composed colour (the HUD colour where it is HUD),
// for a band the game knows to be HUD on every row. Rows outside the native
// picture that a world or composed fill paints are not composed at all; when
// the layout fails closed they are painted with the world colour.
enum : std::uint8_t { kWsHudFillHud = 0, kWsHudFillWorld = 1, kWsHudFillComposed = 2 };
struct WsHudFill {                 // full-output-width colour band
    std::int16_t src_y0 = 0, src_y1 = 0;  // native rows sampled
    std::int16_t src_x = 0;               // native column sampled
    std::int16_t dst_y0 = 0;              // output row for src_y0
    // +1: row src_y0+k -> dst_y0+k ; -1: -> dst_y0-k (mirror);
    //  0: native row src_y0 -> every output row of [dst_y0, dst_y0 + dst_count)
    std::int8_t  step = 1;
    std::uint8_t mode = kWsHudFillHud;
    std::int16_t dst_count = 0;           // step 0 only
};
// A mid-frame IO write the game makes on every frame of a HUD layout (e.g. a
// raster split's scroll change), for full render() calls: native rows
// [y0, y1) are composed with the 16-bit IO register at `offset` (< 0x60, even)
// set to `value`.
constexpr int kWsHudMaxLineIo = 4;
struct WsHudLineIo {
    std::int16_t y0 = 0, y1 = 0;
    std::uint16_t offset = 0, value = 0;
};
// kWsHudWindowClip: a window that hides a HUD layer on a HUD scanline does
// not fail the layout. The HUD is then exactly what the native frame shows: a
// HUD pixel a window hides is not captured (it is not HUD there), so the
// regions move, and the fills sample, only the visible part (a cutscene
// letterbox under an iris: the bars inside the disc move to the output edges,
// the black outside it stays). Without it such a frame fails closed.
// kWsHudBackdrop: g_ws_hud_backdrop_provider paints the whole output before the
// regions are drawn (see there).
enum : std::uint8_t { kWsHudNeedsLineRegisters = 1, kWsHudLineIo = 2, kWsHudWindowClip = 4,
                      kWsHudBackdrop = 8 };
struct WsHudFrame {
    std::uint8_t bg_mask = 0;      // bit n: BGn is HUD (never sampled outside native cols/rows)
    // kWsHudNeedsLineRegisters: a full render() cannot reproduce the HUD with
    // the registers of one moment; it re-lays out the capture of the frame on
    // screen instead (full_render 2, see g_ws_hud_provider), or declines.
    // kWsHudLineIo (with kWsHudNeedsLineRegisters): line_io lists the frame's
    // mid-frame register writes; a full render() that applies them reproduces
    // the HUD, so with no kept capture (after a state load) it lays the HUD out
    // itself instead of declining.
    std::uint8_t flags = 0;
    std::uint8_t region_count = 0, fill_count = 0;
    WsHudRegion regions[kWsHudMaxRegions] = {};
    WsHudFill   fills[kWsHudMaxFills] = {};
    std::uint8_t obj_hud[128] = {};  // 1: OAM entry is HUD
    // Game-defined, kept with the capture and handed back to the provider
    // when that capture is laid out again for another geometry.
    std::uint32_t tag = 0;
    std::uint8_t line_io_count = 0;
    WsHudLineIo line_io[kWsHudMaxLineIo] = {};
    // Whole-sprite placement of HUD OBJ: 0 = each pixel by the region that
    // contains it (default); r+1 = every pixel the OAM entry won belongs to
    // region r, wherever it lies, so a sprite straddling two regions (a
    // cursor across the strip/panel boundary) moves as one piece. A re-layout
    // of a kept capture uses the capture's own answer.
    std::uint8_t obj_region[128] = {};
    // Bit n (BG0..BG3): a HUD OBJ pixel that a world pixel of BGn hides
    // natively (the BG has the higher priority; nothing else between them,
    // the OBJ pixel no alpha-blend first target) is captured as well, with
    // its own colour, and drawn where its region moves it, so a HUD sprite
    // moved out from under a world effect is whole (a party box under a
    // battle effect drawn on BG1). Its native place and a region that does
    // not move keep the native pixel; fills ignore it. 0 (default): such a
    // pixel is world, the moved sprite has a hole there. Bit 4 (OBJ): the
    // same for a HUD OBJ or HUD BG pixel right under a world OBJ pixel (a
    // world effect sprite drawn over a moved HUD sprite or box).
    // Bit 5 (kWsUncoverHudUnderHud): HUD under HUD. Under every HUD pixel the
    // frontmost HUD OBJ candidate of another OAM entry and, under a HUD OBJ
    // pixel, the frontmost HUD BG candidate are captured too (their own
    // colours: neither may be an alpha first target, nor the top pixel), and
    // drawn, before the regions, where their own region puts them (an OBJ by
    // obj_region, else by position) whenever that region differs from the top
    // pixel's: a HUD element the native picture hides under another HUD
    // element that the layout moves elsewhere (a battle box laid over the
    // party HP boxes) is whole at its new place. Where both regions are the
    // same nothing changes. 0 (default): no extra capture.
    std::uint8_t uncover_bg = 0;
    // HUD OBJ above the native picture (1..kWsHudMaxObjOverscan; 0 = off,
    // default): the rows of obj_hud entries (not affine) on native-relative
    // rows -obj_overscan..-1 (natively cut by the screen top, never composed)
    // are captured too and drawn where their region (obj_region, else the
    // region containing them) moves them, in regions that move only: a HUD
    // sprite cut by the screen top that the layout moves down is whole (a
    // list cursor on the first entry). They have no native place (nothing to
    // erase); a re-layout or a held frame draws its own capture's.
    std::uint8_t obj_overscan = 0;
    // HUD OBJ left of the native picture (1..kWsHudMaxObjOverscan; 0 = off,
    // default): the columns -obj_overscan_left..-1 of obj_hud entries (not
    // affine) on native rows 0..159 (natively cut by the screen's left edge)
    // are captured too and drawn where their region (obj_region, else the
    // region of native column 0 on that row) puts them, whether it moves or
    // not: they have no native place, so in a region at the default place they
    // land in the left margin, beside the native picture. A HUD sprite cut by
    // the screen's left edge whose surroundings continue into the margin (a
    // list cursor left of a full-menu panel) is whole.
    std::uint8_t obj_overscan_left = 0;
    // The same below the native picture (rows 160..160+obj_overscan_bottom-1,
    // natively cut by the screen's bottom edge), drawn where their region
    // (obj_region, else the region of native row 159 at that column) puts
    // them, moved or not: a scroll arrow under a list box that the layout
    // moves up is whole. A game sets it only on screens that park no sprite
    // there.
    std::uint8_t obj_overscan_bottom = 0;
    // A full-screen effect layer over the HUD (bit n: BGn, one regular BG;
    // 0 = off, default): a transition drawn on a BG above the whole picture
    // (squares that grow until they cover the screen, alpha-blended over
    // everything below). The layer is never composed with the native picture
    // (nor in the margins); each native row captures its pixels (native
    // columns, hardware sampling) and that row's blend registers, and once the
    // HUD is laid out the layer is drawn over the WHOLE output, in screen
    // space: output pixel (X, Y) shows the native pixel at (X - left, Y - top);
    // outside the native picture g_ws_hud_overlay_provider's answer, else that
    // position reflected into the native picture at its edges (so the margins
    // continue it seamlessly); alpha-blended over what the output shows there when the
    // row's BLDCNT makes it a first target (every output pixel then counts as
    // a second target), opaque otherwise. A game sets it only for a layer that
    // is above everything (priority 0, no OBJ in front of it).
    std::uint8_t overlay_bg = 0;
};
constexpr std::uint8_t kWsUncoverHudUnderHud = 0x20;
constexpr int kWsHudMaxObjOverscan = 16;

// ── Window continuation (opt-in, expanded rendering only) ──
// An iris transition draws a disc with a coordinate window: an HBlank DMA
// writes a per-scanline span table into WINnH, WININ shows the picture inside
// the disc and WINOUT (usually nothing: the backdrop) outside. A margin column
// lies outside every hardware [X1,X2) and the extra rows outside every
// [Y1,Y2), so the hardware window cannot say what the margins should show:
// the native picture opens as a circle while the margins show the whole world
// (authored margin layers ignore windows) or stay WINOUT until the window is
// switched off. With g_ws_window_continuation set, the scanline compositor
// reads the spans the frame is about to show (GbaPpu::set_window_preview, at
// frame start), classifies every enabled WIN0/WIN1 and, when it can, continues
// the window over every pixel outside the native picture; such a pixel then
// gets exactly the control (layers and colour effects) the hardware gives a
// pixel at that place, WININ inside the shape and WINOUT outside it:
//   empty     no native row inside the window       -> outside everywhere
//   interior  rows 1 and 159 empty, no row touching column 0 or 240 -> outside
//   disc      rows 1..159 fitted by one disc (every span end within 1.25 px
//             of the circle)                       -> inside that disc
//   full      every row 1..159 is [0,240): the disc of the game's hint (it
//             must contain the native picture), else one extrapolated from the
//             growth of the frames before, else inside everywhere
//   rows      any other shape, only while g_ws_window_rows_continuation: a
//             native row's margin is inside where that row's span reaches the
//             edge; extra rows continue native row 1 (above) / 159 (below)
//   other     not continued: the legacy rules, byte-identical to before
// Line 0 is not used to classify (an HBlank DMA table reaches lines 1..159;
// line 0 shows whatever the register held), and a margin pixel of a native
// row is inside only if that row's own hardware span reaches the edge on its
// side. Native columns of native rows are never affected. The frame falls
// back to the legacy rules from the first line whose window registers differ
// from the preview. Default 0: off. Present-time host state only.
struct WsWindowDisc {
    // Native-relative pixel coordinates (pixel (x, y) covers [x,x+1) x [y,y+1)).
    float cx = 0.0f, cy = 0.0f, r = 0.0f;
    // Hint only: the radius from which the game's window shows the whole
    // picture for good (its window is switched off after the last frame of an
    // opening at or above it / was switched on at it for a closing). 0
    // (default): unknown, the disc is only grown to the native corners.
    float r_full = 0.0f;
};
extern "C" int g_ws_window_continuation;
// Optional game hint for "full" frames, where every native row is entirely
// inside the window and the spans cannot measure the disc (an iris still
// growing beyond the native corners, or one that starts closing from there).
// Called at scanline 0 for window `win` (0/1). Return nonzero with the disc the
// frame shows, in the same coordinates; it is used only if it contains the
// native picture (or, on the frame right after a hinted full frame, shrank from
// it by at most half: grown to the smallest disc that contains the picture) and
// agreed with the measured disc on the last frame that had one. nullptr
// (default): no hint.
extern "C" int (*g_ws_window_disc_hint_provider)(int win, WsWindowDisc* out);
// Optional game source of the WINnH line values when the game writes them from
// an HBlank IRQ routine instead of an HBlank DMA (the device tick previews only
// armed DMAs: a CPU-written table read as the line-0 register on every line and
// the continuation dropped at the shape's first line). Called right before line
// 0 is composed with `line0` (the register then); return nonzero after filling
// rows[0..count) with the value each line will be composed with. A wrong
// prediction still drops the frame at its first mismatching line. nullptr
// (default): DMA only.
extern "C" int (*g_ws_window_line_provider)(int win, uint16_t line0, uint16_t* rows, int count);
// Set by the game (presentation only): the WINnH value each line is DRAWN with
// when it differs from the hardware prediction `rows` (the frame still drops
// at the first line whose register differs from `rows`). For lines whose
// hardware value is a raster artifact the GBA hides under a cover that the
// widened layout uncovers (a handler parked for a letterbox split: the lines
// below keep the last span, a vertical band under an iris). Fill disp[0..count)
// and return nonzero; the window's shape is classified from disp too.
// nullptr (default) / 0: drawn with the hardware values. *ctl_from (when
// set >= 0): from that line on, the frame's WININ / WINOUT as at line 0 are
// drawn instead of later writes of the same raster split (the GBA shows
// those lines under the cover; the window shape goes on there).
// Return 2: the shape only. The margins and the extra rows follow disp, the
// native columns stay as the hardware draws them (no cover: they are seen).
extern "C" int (*g_ws_window_display_provider)(int win, const uint16_t* rows, uint16_t* disp, int count, int* ctl_from);
// Set per frame by the game: window shapes the classes above do not describe
// are continued row by row (kWinRows) instead of the legacy rules. 0 (default):
// legacy.
extern "C" int g_ws_window_rows_continuation;
// Opt-in (with g_ws_window_rows_continuation): a "rows" window whose every
// native row's span is empty, full or touches exactly one native edge (a wipe
// / curtain) is stretched over the whole output width, native columns
// included, instead of continuing each row's edge state into the margins
// (which opened a whole margin the moment the first native column did).
// Default 0: off.
extern "C" int g_ws_window_rows_stretch;

// Immediate DMA seen during a visible line (g_ws_late_commit_provider).
struct WsVisibleDma {
    uint16_t line;   // VCOUNT (0..159)
    uint32_t dest;   // destination address
    uint32_t bytes;  // transfer size
};
class GbaPpu {
public:
    // Hardware constants.
    static constexpr uint32_t kDotsVisible      = 252;
    static constexpr uint32_t kDotsHBlank       = 56;
    static constexpr uint32_t kDotsPerScanline  = kDotsVisible + kDotsHBlank;  // 308
    static constexpr uint32_t kCyclesPerDot     = 4;
    static constexpr uint32_t kCyclesPerScanline =
        kDotsPerScanline * kCyclesPerDot;                                       // 1232
    static constexpr uint32_t kLinesVisible     = 160;
    static constexpr uint32_t kLinesTotal       = 228;
    static constexpr uint32_t kCyclesPerFrame   =
        kLinesTotal * kCyclesPerScanline;                                       // 280896

    GbaPpu();
    ~GbaPpu();

    // Events that fired during a tick. The caller routes these to
    // the IRQ controller (gating on the DISPSTAT enable bits the BIOS
    // sets). Keeping events as a return value rather than a callback
    // keeps the PPU pure / portable.
    struct TickEvents {
        bool vblank_started = false;  // scanline crossed from 159 → 160
        bool hblank_started = false;  // dot crossed visible → HBlank
        bool vcount_matched = false;  // scanline became == compare value
        bool frame_completed = false; // scanline wrapped 227 → 0
    };

    // Advance the PPU by `cycles` host cycles. Increments dot/scanline
    // counters and toggles VBlank/HBlank flags appropriately. The
    // caller (scheduler) accumulates the cycle budget per CPU step.
    //
    // `vcount_compare` is the value DISPSTAT[15:8] specifies; we
    // surface VCount-match in the returned events.
    TickEvents tick(uint32_t cycles, uint16_t vcount_compare = 0xFFFFu);

    // Live state for IO reads.
    uint16_t vcount() const { return static_cast<uint16_t>(vcount_); }
    bool     in_vblank() const { return scanline_ >= kLinesVisible; }
    bool     in_hblank() const { return dot_in_scanline_ >= kDotsVisible; }
    uint32_t cycles_until_next_event() const;

    // VCount-match: returns true when current VCOUNT equals the value
    // configured in DISPSTAT bits 8..15 (the IO layer holds that
    // value; we just expose vcount() for the comparison).
    // For Phase 2.3 the bus owns the comparison; this stays simple.

    // Reset to scanline 0, dot 0. Used by the runtime on cold boot.
    void reset();

    // Save-state serialization (all internal timing + latched frame).
    // No live pointers to skip. See debug/snapshot.h.
    void serialize(gbarecomp::debug::SnapshotWriter& w) const;
    void deserialize(gbarecomp::debug::SnapshotReader& r);

    // Total frames completed since reset — useful for sync points.
    uint64_t frame_count() const { return frame_count_; }

    // Render the current frame into a 240*160 RGB888 buffer.
    // Phase 2.4 scope: OBJ (sprite) rendering for non-affine
    // sprites only. BG layers and affine sprites land in 2.5+.
    static constexpr uint32_t kScreenWidth  = 240;
    static constexpr uint32_t kScreenHeight = 160;
    static constexpr std::size_t kFramebufferBytes =
        kScreenWidth * kScreenHeight * 3;

    // ── View-area expansion (opt-in enhancement; default OFF = faithful) ──
    // Generic "render extra margin columns/rows" runner capability. With every
    // margin 0 the PPU runs the LITERAL vanilla path (render_scanline_internal),
    // so OFF-mode is byte-identical to the faithful build BY CONSTRUCTION — not
    // by algebraic equivalence (per the widescreen design review). Horizontal
    // widening reuses each scanline's latched register state. Vertical margins
    // require authored providers: they run once at frame start and never
    // advance VCOUNT, HBlank DMA, or affine scanline accumulators.
    // These margins are present-time host state and are NEVER serialized into
    // the snapshot (the save format is unchanged).
    // Horizontal capacity includes 32:9 (569x160). Individual games still
    // advertise their own ceilings; native rendering remains the default.
    static constexpr uint32_t kMaxExtraX = 168;
    static constexpr uint32_t kMaxExtraY = 352;
    static constexpr uint32_t kMaxRenderWidth  = kScreenWidth  + 2u * kMaxExtraX;  // 576
    static constexpr uint32_t kMaxRenderHeight = kScreenHeight + 2u * kMaxExtraY;  // 864
    static constexpr std::size_t kMaxFramebufferBytes =
        static_cast<std::size_t>(kMaxRenderWidth) * kMaxRenderHeight * 3;

    // Set the per-side view margins (clamped to the compile-time max per axis).
    // Call once at runtime init from the runner's --widescreen wiring.
    void set_view_margins(uint32_t left, uint32_t right,
                          uint32_t top, uint32_t bottom);
    // The DEFAULT split: where the native 240x160 picture sits when no game
    // asks otherwise (centred by every runtime geometry policy).
    uint32_t view_extra_left()   const { return extra_left_; }
    uint32_t view_extra_right()  const { return extra_right_; }
    uint32_t view_extra_top()    const { return extra_top_; }
    uint32_t view_extra_bottom() const { return extra_bottom_; }

    // ── Per-frame native placement ("view origin") ──
    // set_view_margins() fixes the output surface (render_width() x
    // render_height()) and the default placement of the native picture. A
    // game may move the native 240x160 picture inside that FIXED surface frame
    // by frame through g_ws_view_origin_provider (below); MOTHER 3 uses it to
    // keep the presented world window inside the room (camera clamp) instead
    // of always centring it on the guest camera. Only the split of the margins
    // changes, never the surface size: nothing is reallocated, a latched frame
    // keeps its stride, and present paths are unaffected.
    //
    // Coordinate contract. Native (0,0) is output (origin_left, origin_top).
    // These hooks work in NATIVE-RELATIVE coordinates, so content authored
    // through them moves together with the native picture:
    //   g_ws_tilemap_provider (hw_x, screen_y), g_ws_bg_xy_provider (x, y in
    //   and source x, y out), g_ws_obj_x_provider / g_ws_obj_attr_x_provider
    //   (the X they return), g_ws_obj_margin_provider (screen_y, *left),
    //   g_ws_affine_filter_provider (screen_y), and the pillarbox flags (the
    //   margins are the columns outside the native picture).
    // EXCEPTION: g_ws_bg_x_provider receives the OUTPUT column (0 .. width-1
    // of the expanded surface, as before this API existed) and returns a
    // native-relative hardware X. With a non-default origin, convert with
    // native_x = output_x - g_ws_compose_origin.left.
    // A layer that must stay anchored to the OUTPUT (screen edges: HUD strips,
    // dialogue boxes) reads g_ws_compose_origin (below) and converts with
    // output = native + origin of the frame being composed; an OBJ placed that
    // way returns kWsObjOutputAnchored so g_ws_obj_native_clip spares it.
    //
    // The origin is resolved once per composed frame: at scanline 0 of the
    // scanline compositor (right after the frame-start hook) and at the start
    // of every full render(). Present-time host state, NEVER serialized.
    // Default (no provider, or the provider declines): the default split, so
    // games that do not opt in are byte-identical to before.
    uint32_t view_origin_left()     const { return frame_left_; }   // frame in composition
    uint32_t view_origin_top()      const { return frame_top_; }
    uint32_t latched_origin_left()  const { return latched_left_; } // latched_framebuffer()
    uint32_t latched_origin_top()   const { return latched_top_; }
    uint32_t rendered_origin_left() const { return rendered_left_; } // last render() output
    uint32_t rendered_origin_top()  const { return rendered_top_; }
    bool     view_expanded()     const {
        return (extra_left_ | extra_right_ | extra_top_ | extra_bottom_) != 0;
    }
    // Active output dimensions = vanilla + active margins (== 240/160 when OFF).
    uint32_t render_width()  const { return kScreenWidth  + extra_left_ + extra_right_; }
    uint32_t render_height() const { return kScreenHeight + extra_top_ + extra_bottom_; }
    std::size_t render_bytes() const {
        return static_cast<std::size_t>(render_width()) * render_height() * 3;
    }

    void render(uint8_t* rgb,
                uint16_t dispcnt,
                const uint8_t* io,    // 1 KB IO page for BGxCNT, BGxX/Y/PA/PB/PC/PD
                const uint8_t* vram,
                const uint8_t* oam,
                const uint8_t* pal) const;
    void render_scanline(uint32_t y,
                         uint16_t dispcnt,
                         const uint8_t* io,
                         const uint8_t* vram,
                         const uint8_t* oam,
                         const uint8_t* pal);

    // The affine reference registers have an internal scanline accumulator.
    // Any write to BG2X/Y or BG3X/Y reloads that accumulator immediately;
    // games may DMA new references every HBlank. GbaIo calls this after the
    // backing register byte/halfword is committed.
    void note_affine_reference_write(unsigned bg, bool y_axis);

    // Latch the just-finished visible frame. The BIOS mutates OAM/PAL
    // during VBlank; screenshots must therefore use the frame captured
    // at VBlank start, not whatever live memory contains later.
    void latch_framebuffer(uint16_t dispcnt,
                           const uint8_t* io,
                           const uint8_t* vram,
                           const uint8_t* oam,
                           const uint8_t* pal);
    void mark_framebuffer_latched();
    void audit_latched_frame();   // GBARECOMP_WS_AUDIT=1 (see the .cpp)
    // True while the frame in progress resumed mid-frame after a wide state
    // load (no scanline 0 since): its VBlank latch is then a full render()
    // (latch_framebuffer) instead of the partial composition, whose rows
    // above the resume line are the restored native picture with black
    // margins and no HUD layout. Never set at native width.
    bool resumed_after_load() const { return resumed_after_load_; }
    // Leave out the composition of the frames that start from now on (nobody
    // will see them: fast-forward, a host over its budget). Presentation only:
    // timing, IRQs, DMA and every guest-visible register are unchanged, and
    // the last composed frame stays latched. Decided per frame at scanline 0.
    // GBARECOMP_SKIP_DRAW_TEST=N (tests): only every N-th frame is composed.
    void request_skip_composition(bool on) { skip_next_ = on; }
    bool composition_skipped() const { return skip_frame_; }
    // VBlank start of a frame that was left out, instead of its latch: the
    // game's HUD hold still counts it (g_ws_hud_hold_provider).
    void note_skipped_frame();
    // Late frame commit repair (g_ws_late_commit_provider, expanded rendering
    // only). GbaIo reports every immediate DMA and every HBlank-timed DMA;
    // the device tick calls repair_late_commit() at VBlank start, right
    // before the latch of the frame.
    void note_visible_dma(uint32_t dest, uint32_t bytes);
    // GBARECOMP_WS_SPLIT_TRACE=1 (diagnostic): when in its scanline the game writes BG0VOFS.
    static bool vofs_trace() {
        static const bool on = [] { const char* e = std::getenv("GBARECOMP_WS_SPLIT_TRACE"); return e && *e && *e != '0'; }();
        return on;
    }
    void note_bg0_vofs(uint16_t v);
    void note_hblank_dma() { hblank_dma_frame_ = frame_count_ + 1u; }
    void repair_late_commit(const uint8_t* vram, const uint8_t* oam, const uint8_t* pal);
    bool late_commit_layout_kept(int k) const;
    // A late commit that only turns BG layers on: those layers stay out of the
    // frame (the rows that show them are recomposed without them).
    uint16_t late_commit_added_layers(int k) const;
    void recompose_without_layers(uint16_t added, const uint8_t* vram, const uint8_t* oam,
                                  const uint8_t* pal);
    uint64_t late_commit_repairs() const { return late_commit_repairs_; }
    const uint8_t* latched_framebuffer() const { return latched_fb_.data(); }
    bool has_latched_framebuffer() const { return has_latched_fb_; }

    // HUD layout diagnostics (g_ws_hud_provider). Frames whose HUD moves were
    // skipped because a HUD scanline used a window that hides a HUD layer, a blend involving a HUD
    // pixel, or a non-mode-0 BG setup (fail closed: the HUD stays where the
    // native frame put it), and frames composed with HUD moves.
    uint64_t hud_skipped_frames()  const { return hud_skipped_; }
    uint64_t hud_composed_frames() const { return hud_composed_; }

    // Window continuation (g_ws_window_continuation). The device tick hands
    // the PPU, at frame start, the WINnH value every visible line of the
    // coming frame will be composed with (rows[0] = the register, rows[1..159]
    // = what the armed HBlank DMAs will write; valid = false when a DMA
    // targets WINnH in a way that cannot be predicted). Consumed by the
    // scanline compositor at line 0 of that frame only.
    bool window_continuation_wanted() const;
    void set_window_preview(int win, const uint16_t* rows, bool valid);
    // The lines' drawn values (g_ws_window_display_provider), after the
    // preview; nullptr: drawn with the preview.
    void set_window_display(int win, const uint16_t* disp, int ctl_from = -1, bool shape_only = false);
    // Start of VBlank: samples g_ws_window_disc_hint_provider for the next
    // frame. A game that draws its window table before VBlankIntrWait and
    // advances the radius after its VBlank work holds the drawn radius there;
    // at scanline 0 the advance may or may not have run yet (MOTHER 3 iris,
    // round 25 slot 6: frozen frames and double steps in the margins).
    // GBARECOMP_WS_HINT_LATCH=0: sampled at scanline 0 as before.
    void latch_window_hint();

    // The frame starts (before the frame-start hook) with this DISPCNT.
    void note_frame_start(uint16_t dispcnt) { start_frame_ = frame_count_; start_dispcnt_ = dispcnt; }
    // Frames composed with a continued window, and frames dropped back to the
    // legacy rules mid-frame (a line's window registers differed from the
    // preview).
    uint64_t window_continued_frames() const { return win_cont_frames_; }
    uint64_t window_dropped_frames()   const { return win_cont_dropped_; }

    // Per-frame state of the window continuation (see gba_ppu.h top).
    enum : uint8_t { kWinOff = 0, kWinEmpty, kWinInterior, kWinDisc, kWinFull, kWinRows };
    struct WindowContinuation {
        bool active = false;
        uint8_t kind[2] = {kWinOff, kWinOff};
        bool has_disc[2] = {false, false};  // disc, or full with a hint/extrapolated disc
        WsWindowDisc disc[2] = {};
        // Window registers of the frame (lines must match to stay active).
        uint16_t dispcnt_win = 0, win_v[2] = {0, 0}, winin = 0, winout = 0;
        std::array<std::array<uint16_t, kScreenHeight>, 2> rows{};
        // Drawn values (g_ws_window_display_provider) when has_disp.
        bool has_disp[2] = {false, false};
        bool disp_shape[2] = {false, false};   // disp for the margins only
        std::array<std::array<uint16_t, kScreenHeight>, 2> disp{};
        int ctl_from = -1;   // lines >= this: drawn with winin / winout (line 0's)
        // Rows continuation of a wipe (g_ws_window_rows_stretch): every native
        // row's span touches one native edge; each output row then takes its
        // native row's span stretched over the whole output width (native
        // columns included), so the curtain sweeps the widened picture.
        bool stretch = false;
        // A stretched frame's whole-output control held from the frame
        // before (-1: none): a wipe that closes, then swaps WININ / WINOUT
        // with an empty window for one frame before its reveal, would flash
        // the whole next picture for that frame.
        int hold_ctl = -1;
    };

private:
    // Window continuation (see WindowContinuation).
    void prepare_window_continuation(uint16_t dispcnt, const uint8_t* io);
    bool window_line_matches(uint32_t y, uint16_t dispcnt, const uint8_t* io) const;
    bool window_step_adopted(uint32_t y, uint16_t dispcnt, const uint8_t* io);
    // A full render() shows one register value on every line: the
    // continuation of that window (no preview, no extrapolation).
    bool full_render_window_continuation(uint16_t dispcnt, const uint8_t* io,
                                         WindowContinuation* out) const;
    WindowContinuation win_cont_{};
    bool win_off_at_start_ = false;   // no window at line 0 of this frame
    std::array<std::array<uint16_t, kScreenHeight>, 2> win_preview_{};
    bool win_preview_valid_[2] = {false, false};
    std::array<std::array<uint16_t, kScreenHeight>, 2> win_disp_{};
    bool win_disp_valid_[2] = {false, false};
    bool win_disp_shape_[2] = {false, false};
    int win_disp_ctl_from_[2] = {-1, -1};
    bool win_preview_fresh_ = false;
    // Disc history per window for the "full" extrapolation: the discs of the
    // last frames (measured ones flagged) and the frame they belong to.
    struct DiscSample { uint64_t frame = 0; WsWindowDisc disc{}; bool measured = false; };
    static constexpr int kDiscHistory = 16;
    std::array<std::array<DiscSample, kDiscHistory>, 2> disc_hist_{};
    int disc_hist_n_[2] = {0, 0};
    // Radius growth per frame measured on the last "disc" frames (kept while
    // a "full" streak extrapolates).
    float disc_rate_[2] = {0.0f, 0.0f};
    // -1 unknown, 0 the hint disagreed with the last measured disc, 1 agreed.
    int hint_agreed_[2] = {-1, -1};
    // The hint sampled at the VBlank before frame hint_latch_for_ (latch_window_hint).
    bool window_hint(int w, WsWindowDisc* out) const;
    WsWindowDisc hint_latch_[2]{};
    bool hint_latch_ok_[2] = {false, false};
    uint64_t hint_latch_for_ = ~0ull;
    uint64_t win_cont_frames_ = 0;
    uint64_t stretch_frame_ = ~0ull;  // last frame whose continuation was stretched
    int stretch_uniform_ = -1;        // its whole-output control (-1: not uniform)
    uint16_t stretch_winin_ = 0, stretch_winout_ = 0;
    uint64_t win_cont_dropped_ = 0;
    uint32_t win_cont_log_key_ = 0xFFFFFFFFu;
    int win_cont_trace_ = -1;
    unsigned win_cont_drop_logged_ = 0;
    // HUD capture of one composition (native-sized, host state, never
    // serialized). hud_line_ belongs to the scanline compositor (work_fb_),
    // hud_full_ to full render() calls, so a re-present between two scanlines
    // cannot corrupt the capture of the frame in progress. hud_shown_ is the
    // capture of the latched frame (swapped out of hud_line_ when its layout
    // composed): it does not depend on the output geometry, so a re-present
    // after a view change can lay it out again (kWsHudNeedsLineRegisters).
    struct HudCapture {
        std::vector<uint8_t> color;   // 240*160*3: final RGB written for HUD pixels
        std::vector<uint8_t> world;   // 240*160*3: world-only RGB under HUD pixels
        std::vector<uint8_t> is_hud;  // 240*160
        std::vector<uint8_t> obj;     // 240*160: OAM index + 1 of a HUD OBJ pixel, 0 = HUD BG pixel
        // HUD under HUD (WsHudFrame::uncover_bg bit 5; sized on first use):
        // the frontmost HUD OBJ of another entry under a HUD pixel (colour,
        // OAM index + 1, 0 = none) and the frontmost HUD BG under a HUD OBJ
        // pixel (colour; under_flags bit 1), bit 2: that OBJ is in front of
        // that BG.
        std::vector<uint8_t> under_obj_color;  // 240*160*3
        std::vector<uint8_t> under_obj;        // 240*160
        std::vector<uint8_t> under_bg_color;   // 240*160*3
        std::vector<uint8_t> under_flags;      // 240*160
        std::array<uint8_t, kScreenHeight> line_flags{};  // 1 window, 2 blend, 4 non-mode-0
        WsHudFrame frame{};
        bool active = false;
        // hud_shown_: where the latched frame's native picture sat and the
        // output size it was laid out for (g_ws_hud_hold_provider needs the same).
        uint32_t left = 0, top = 0, width = 0, height = 0;
        // WsHudFrame::obj_overscan: HUD OBJ pixels of the rows above the
        // native picture (row r = native-relative r - over_rows): colour and
        // OAM index + 1 (0 = none), over_rows rows in use.
        std::vector<uint8_t> over_color;   // 240*kWsHudMaxObjOverscan*3
        std::vector<uint8_t> over_obj;     // 240*kWsHudMaxObjOverscan
        int over_rows = 0;
        // WsHudFrame::obj_overscan_left: the same for the columns left of the
        // native picture (row y, column c = native x c - over_cols), rows 0..159.
        std::vector<uint8_t> over_left_color;   // kWsHudMaxObjOverscan*160*3
        std::vector<uint8_t> over_left_obj;     // kWsHudMaxObjOverscan*160
        int over_cols = 0;
        // WsHudFrame::obj_overscan_bottom: rows 160.. (row r = native 160 + r).
        std::vector<uint8_t> over_bot_color;    // 240*kWsHudMaxObjOverscan*3
        std::vector<uint8_t> over_bot_obj;      // 240*kWsHudMaxObjOverscan
        int over_bot_rows = 0;
        // WsHudFrame::overlay_bg: the layer's palette value (16 bits: bit 15
        // is the blend's sixth green bit) per native pixel, 0x10000 set when
        // opaque (0: transparent), and each native row's BLDCNT / BLDALPHA.
        std::vector<uint32_t> overlay;          // 240*160
        std::array<uint16_t, kScreenHeight> overlay_bldcnt{};
        std::array<uint16_t, kScreenHeight> overlay_bldalpha{};
    };
    void capture_hud_overscan(HudCapture& hud, uint16_t dispcnt, const uint8_t* vram,
                              const uint8_t* oam, const uint8_t* pal) const;
    mutable HudCapture hud_line_;
    mutable HudCapture hud_full_;
    HudCapture hud_shown_;
    mutable uint64_t hud_skipped_ = 0;
    mutable uint64_t hud_composed_ = 0;
    mutable std::vector<int8_t> hud_region_;  // compose_hud scratch: region of each HUD pixel
    mutable unsigned hud_skip_logged_ = 0;
    // The latched frame had HUD moves composed into it: latched_native_ keeps
    // its authentic native crop for serialize() (save-state latch payload).
    bool latched_hud_ = false;
    std::vector<uint8_t> latched_native_;
    // Last full render(): it had a HUD layout, and its native crop before the
    // HUD moves (latch_framebuffer hands it to latched_native_).
    mutable bool rendered_hud_ = false;
    mutable std::vector<uint8_t> rendered_native_;
    // Full render(): 0 no HUD layout, 1 lay out hud_full_ (its own frame),
    // 2 lay out hud_shown_ with *shown_layout and erase every hud_full_ pixel.
    int resolve_full_render_hud(WsHudFrame* shown_layout) const;
    bool resolve_hud_frame(HudCapture& hud, const WsHudFrame& f) const;
    bool compose_hud(const HudCapture& hud, const WsHudFrame& f, uint8_t* rgb,
                     uint32_t left, uint32_t top,
                     const HudCapture* erase_all = nullptr) const;

    uint32_t scanline_        = 0;   // 0..227
    uint32_t dot_in_scanline_ = 0;   // 0..307 (in dots, not cycles)
    uint32_t cycle_in_dot_    = 0;   // 0..3
    uint16_t vcount_          = 0;
    uint64_t frame_count_     = 0;
    // Oversized to the compile-time max so the widened frame fits without
    // reallocation; only the first render_bytes() are used (vanilla = 115200).
    // work_fb_ is the scanline compositor's target: render_scanline() writes
    // each line here as the PPU reaches it, so mid-frame it holds a mix of the
    // frame in progress (top) and the previous frame (bottom). latched_fb_
    // only ever holds COMPLETE frames: mark_framebuffer_latched() snapshots
    // work_fb_ at VBlank start. Consumers (present, framedump, TCP screenshot)
    // read latched_fb_ at arbitrary guest-time points — handing them work_fb_
    // directly produced a horizontal one-frame-stale tear band at whatever
    // scanline the guest happened to have rendered to (the Minish Cap
    // walk-scroll "warble").
    std::vector<uint8_t> work_fb_ = std::vector<uint8_t>(kMaxFramebufferBytes);
    std::vector<uint8_t> latched_fb_ = std::vector<uint8_t>(kMaxFramebufferBytes);
    bool has_latched_fb_ = false;

    struct AffineLineState {
        int32_t x = 0;
        int32_t y = 0;
        bool valid_x = false;
        bool valid_y = false;
        bool reload_x = false;
        bool reload_y = false;
    };
    std::array<AffineLineState, 2> affine_line_{};

    // View-area margins (present-time host state; NOT serialized — see above).
    uint32_t extra_left_   = 0;
    uint32_t extra_right_  = 0;
    uint32_t extra_top_    = 0;
    uint32_t extra_bottom_ = 0;

    // Per-frame native placement (see "Per-frame native placement" above).
    // frame_*: origin of the frame the scanline compositor is writing into
    // work_fb_ (resolved at scanline 0). latched_*: origin of latched_fb_.
    // rendered_*: origin of the last full render() (mutable: render() is const).
    void resolve_view_origin(uint32_t* left, uint32_t* top) const;
    uint32_t frame_left_   = 0;
    uint32_t frame_top_    = 0;
    uint32_t latched_left_ = 0;
    uint32_t latched_top_  = 0;
    mutable uint32_t rendered_left_ = 0;
    mutable uint32_t rendered_top_  = 0;
    // Set by a wide state load: the restored native picture was seeded into
    // work_fb_ at the pre-load origin, and the resumed (possibly mid-frame)
    // composition must ask for the origin again before its next scanline.
    bool origin_repull_ = false;
    // Set by a wide state load, cleared at the next scanline 0 or latch.
    bool resumed_after_load_ = false;
    // g_ws_uniform_native_fill: a native row of the frame in progress was
    // composed with the pillarbox on (scanline compositor; reset at line 0).
    bool frame_pillarboxed_ = false;
    // g_ws_keep_last_picture: the last open frame (output, native picture and
    // its place) while pillarboxed frames still show it.
    bool keep_last_picture();
    std::vector<uint8_t> kept_out_, kept_native_;
    uint32_t kept_left_ = 0, kept_top_ = 0;
    bool kept_on_ = false;        // the frame on screen is a kept one
    int kept_hud_ = 0;            // kept frames with a HUD layout (then or now), 0 = none so far
    bool kept_had_hud_ = false;
    bool latched_open_ = false;   // the frame on screen was composed with its margins open
    uint64_t kept_logged_ = 0;
    // Frames presented in one colour by g_ws_uniform_native_fill.
    mutable uint64_t uniform_filled_ = 0;
    mutable uint64_t uniform_logged_ = 0;
    // Paints the whole output `rgb` in the native picture's colour when
    // `native` (a 240x160 crop, stride `native_stride` bytes) is one colour.
    bool fill_uniform_native(uint8_t* rgb, const uint8_t* native, std::size_t native_stride) const;
    // Paints the output outside the native picture (placed at left, top)
    // from the native picture's edges (row 0, row 159, column 0, column 239)
    // when each is banded (at most 3 runs of a colour, the middle one the
    // longest: each margin pixel continues its nearest edge pixel, so a
    // letterbox band keeps its height across the output) or else (nearly) one
    // colour (painted flat): a static screen on a plain background (a notice,
    // a splash, a title card, a flash with black bands) continues into the
    // margins instead of black bars. border_fill_ holds each edge's main
    // colour painted on the previous frame (top, bottom, left, right;
    // 0xBBGGRR, or -1 when nothing was painted).
    bool fill_border_native(uint8_t* rgb, const uint8_t* native, std::size_t native_stride, int left,
                            int top) const;
    void paint_outside_native(uint8_t* rgb, const int32_t (*edge)[kScreenWidth], int left, int top) const;
    void clear_border_fill() const;
    mutable int32_t border_fill_[4] = {-1, -1, -1, -1};
    // The edge colours painted on the previous frame (top, bottom: 240;
    // left, right: 160 used), repainted over a torn frame.
    mutable int32_t border_edge_[4][kScreenWidth] = {};
    // Frames the colour painted before is kept over a ring that is not one
    // colour (a scene or palette load torn mid frame).
    static constexpr int kBorderHold = 2;
    mutable int border_hold_ = 0;
    mutable uint64_t border_logged_ = 0;
    // Late frame commit repair: the immediate DMAs of the visible lines of the
    // frame in progress, the IO each native row was composed with, and the
    // frame (frame_count_ + 1) an HBlank-timed DMA last ran in.
    std::array<WsVisibleDma, 32> visible_dma_{};
    int visible_dma_n_ = 0;
    uint64_t visible_dma_frame_ = ~0ull;
    bool skip_next_ = false, skip_frame_ = false;   // request_skip_composition
    bool late_oam_ = false;   // a whole OAM copy ran since the last composed row (g_ws_late_oam_provider)
    // DISPCNT at the frame's start (note_frame_start) and the BG layers held
    // back this frame (render_scanline, y 0); frame ~0: none known.
    uint64_t start_frame_ = ~0ull, hold_frame_ = ~0ull;
    uint16_t start_dispcnt_ = 0, hold_layers_ = 0;
    std::vector<uint8_t> line_io_;            // 160 * 0x60, sized on first use
    std::array<uint16_t, kScreenHeight> line_dispcnt_{};
    uint64_t line_io_frame_ = ~0ull;
    uint32_t line_io_rows_ = 0;              // rows 0..n-1 of line_io_frame_ recorded
    uint64_t hblank_dma_frame_ = 0;
    uint64_t late_commit_repairs_ = 0;
    unsigned late_commit_logged_ = 0;
};

// Widescreen margin tilemap provider (Step C; see gba_ppu.cpp). Set by the
// runtime-side sidecar; nullptr = vanilla wide behavior.
// Result 0 means no authored continuation, 1 replaces the wrapped hardware
// entry through out_entry, and 2 explicitly accepts the wrapped entry for a
// deliberately tiled effect rather than room geometry.
enum WsTilemapProviderResult : int {
    kWsTilemapUnavailable = 0,
    kWsTilemapReplace = 1,
    kWsTilemapKeepWrapped = 2,
    // 3: out_entry is a regular text-BG entry (flips, palette bank) whose tile
    // number indexes g_ws_host_tiles (4bpp, 32 bytes per tile) instead of the
    // layer's VRAM character block: margin scenery authored by the host,
    // coloured through the live BG palette like any other margin tile.
    kWsTilemapHostTile = 3,
};
extern "C" int (*g_ws_tilemap_provider)(int bg, int hw_x, int screen_y,
                                        uint16_t* out_entry);
// Optional companion of g_ws_tilemap_provider for the margin pixels of a
// regular BG row (nullptr = the PPU asks g_ws_tilemap_provider for every
// pixel, as before). Same answer and entry as g_ws_tilemap_provider(bg, hw_x,
// screen_y, out_entry), plus *out_run >= 1: the number of consecutive columns
// hw_x .. hw_x + run - 1 of this scanline for which the provider guarantees
// that same answer and entry. The PPU reuses it for those columns of the same
// layer and row instead of asking again (a provider whose answer depends on
// the world tile alone answers once per 8 px instead of once per pixel).
extern "C" int (*g_ws_tilemap_run_provider)(int bg, int hw_x, int screen_y,
                                            uint16_t* out_entry, int* out_run);
// Host tile bank for kWsTilemapHostTile (4bpp text-BG tiles, 32 bytes each;
// nullptr / count 0: such answers draw nothing).
extern "C" const uint8_t* g_ws_host_tiles;
extern "C" uint32_t g_ws_host_tile_count;
// Optional, expanded rendering only (nullptr = never asked, byte-identical).
// Native pixels whose hardware BG content the game left stale: a game that
// streams only a window of its map into the 256px ring shows, when a screen
// shake pushes the scroll past that window, ring columns/rows that hold the
// far side of the window (on the GBA a line at the very screen edge; in an
// expanded view a seam inside the picture). Asked once per native scanline y
// and regular BG `bg` before that row is composed; returns nonzero with the
// number of native columns at the left (*left) and right (*right) end of the
// row whose `bg` pixels are sampled through g_ws_tilemap_provider like margin
// pixels. Only kWsTilemapReplace and kWsTilemapHostTile (a 4bpp layer, a host
// tile in range) change a pixel; any other answer keeps the hardware pixel, so
// a provider that cannot tell leaves the native picture as it is. *left = 240
// covers the whole row.
extern "C" int (*g_ws_native_stale_provider)(int bg, int screen_y, int* left, int* right);
// Optional, expanded rendering only (nullptr = never asked, byte-identical).
// Late frame commit: a game whose per-frame VBlank work (register commit,
// tilemap/tile/palette uploads) overruns VBlank finishes it during the first
// visible lines, so those lines show the previous frame's registers and VRAM
// (on the GBA a torn band at the top of the screen, often hidden under a
// letterbox bar that an expanded view moves away, plus the rows above the
// native picture, which are composed at scanline 0). Asked at VBlank start,
// before the latch, with the immediate DMAs that ran during visible lines
// 0..159 of this frame (line = VCOUNT when the transfer ran). A nonzero
// return k (1..159) recomposes native rows 0..k-1 and the rows above the
// native picture with row k's registers and the current VRAM/OAM/palette.
// The PPU refuses (and logs) frames that are not mode 0 on row k, or that ran
// an HBlank-timed DMA (per-line registers it cannot reproduce).
extern "C" int (*g_ws_late_commit_provider)(const WsVisibleDma* dmas, int count);
// Optional, expanded rendering only (nullptr = never asked). Asked right after
// a late commit was recomposed: nonzero = the game's margin state for this
// frame changed with what the commit wrote (the providers re-read it), so the
// margins of the native rows the commit did not reach (k..159) and the rows
// below the native picture are recomposed too; the native pixels of those
// rows are kept as drawn.
extern "C" int (*g_ws_margin_refresh_provider)(void);
// Optional, expanded rendering only (nullptr = never asked). A whole OAM copy
// (immediate DMA of 0x400 bytes to 0x07000000) ran during a visible line: asked
// before the next row is composed, with the new OAM and this frame's HUD layout
// (nullptr when it has none), whose obj_hud / obj_region the game may update to
// the new entries.
extern "C" int (*g_ws_late_oam_provider)(const std::uint8_t* oam, WsHudFrame* hud);
// Opt-in (default 0), expanded rendering only. A frame composed with the
// pillarbox (g_ws_pillarbox) whose native 240x160 picture is ONE colour (a
// flash or fade to white, a blank screen) is presented in that colour over
// the whole output instead of next to black bars: there is nothing in it to
// continue, and the black bars around a white screen read as a flicker. The
// authentic native crop (serialize, HUD capture) is unchanged.
// Also: such a frame whose native picture is NOT one colour but whose four
// edges (rows 0 and 159, columns 0 and 239) are each one colour (>= 97% of
// the edge; 85% to keep the colour painted on the frame before; held over 2
// torn frames) gets the extra rows painted in the top / bottom edge's colour
// and the side margins in the left / right edge's (no HUD layout composed
// that frame). The fill follows fades and flashes (the composed colours).
extern "C" int g_ws_uniform_native_fill;
// Opt-in (default 0), expanded rendering only. A pillarboxed frame whose
// native 240x160 picture is still the last open frame's (at most 1/8 of its
// pixels differ: a sprite moved, water animated) keeps that frame's output,
// with the native pixels that changed: the picture on screen has not changed,
// so its margins have not either. HUD pixels count as the world under them (a
// letterbox often starts on the very frame); with a HUD layout before or now,
// at most 4 frames are kept, so no text is held back. (A game cuts to another view by writing its
// camera a frame or two before the new picture is committed; the margins,
// authored from that camera, went black meanwhile.)
extern "C" int g_ws_keep_last_picture;
// Optional per-game presentation remap for regular BG samples in the expanded
// renderer. The callback receives the physical OUTPUT X (column of the
// expanded surface, NOT native-relative; native_x = output_x -
// g_ws_compose_origin.left) and the native scanline, and may suppress the
// sample (-1), leave the hardware X unchanged (0), or provide an authentic
// native-relative hardware X through out_hw_x (1). The native 240x160
// renderer never calls it.
extern "C" int (*g_ws_bg_x_provider)(int bg, int output_x, int screen_y,
                                     int* out_hw_x);
// Bitmask of regular BG layers that may use g_ws_bg_x_provider. Defaults to
// all layers; game adapters can narrow it to avoid per-pixel callback traffic.
extern "C" unsigned g_ws_bg_x_provider_layers;
// Optional 2D UI placement in native-relative coordinates, including signed
// margin coordinates. Same -1/0/1 actions as the X hook. Remapped samples use
// the source's window masks; the guest's tilemap and graphics stay untouched.
extern "C" int (*g_ws_bg_xy_provider)(int bg, int x, int y, int* source_x, int* source_y);
extern "C" unsigned g_ws_bg_xy_provider_layers;
// Optional enhancement for affine backgrounds in expanded rendering. The
// global switch is presentation configuration; the provider lets a game
// authorize only known-safe layers and scenes.
extern "C" int g_ws_affine_filter_enabled;
extern "C" int (*g_ws_affine_filter_provider)(int bg, int screen_y);
// Per-game policy for self-sufficient authored margin providers. Off keeps the
// established fail-closed window/savestate behavior. On lets provider-sourced
// regular BG margins continue independently beside native HUD/dialog windows.
extern "C" int g_ws_authored_margin_layers;
// Regular BGs (bit n = BG n) drawn OUTSIDE the native 240x160 picture even
// though DISPCNT has them off this frame; the native picture follows DISPCNT
// exactly (expanded rendering only; 0 = default, byte-identical). A game sets
// it for a layer it knows the guest switches off for a frame or two without
// any visible change in the native picture (the margins would blink).
extern "C" unsigned g_ws_margin_only_layers;
extern "C" int g_ws_pillarbox;  // Step C policy: black margins on non-field screens
extern "C" int g_ws_pillarbox_left;
extern "C" int g_ws_pillarbox_right;
// Optional per-game interpretation of the 9-bit OBJ X field in expanded-view
// rendering. Hardware-faithful signed decoding remains the default.
extern "C" int (*g_ws_obj_x_provider)(int raw_x, int* out_x);
// Richer per-game OBJ placement hook for screen-space UI. Called only by the
// expanded renderer and before g_ws_obj_x_provider; receives the OAM index and
// raw attributes so a game can distinguish HUD sprites from world objects.
// Return 0 to decline, nonzero to use *out_x (native-relative). Returning
// kWsObjOutputAnchored (2) also marks the sprite as anchored to the OUTPUT
// (HUD placed through g_ws_compose_origin): g_ws_obj_native_clip then clips
// it to the output surface instead of the native 240 columns.
enum WsObjXProviderResult : int {
    kWsObjDecline = 0,
    kWsObjPlaced = 1,
    kWsObjOutputAnchored = 2,
};
extern "C" int (*g_ws_obj_attr_x_provider)(int oam_index,
                                            std::uint16_t attr0,
                                            std::uint16_t attr1,
                                            std::uint16_t attr2,
                                            int* out_x);
// Optional per-game OBJ Y placement (expanded rendering only, the scanline
// compositor): receives the decoded signed Y (-96..159) and the raw
// attributes; nonzero = use *out_y instead. The sprite is then composed like
// any hardware OBJ at that row (priority against the BGs, windows, blend), so
// a game can present a sprite a few rows away from where the guest put it
// without redrawing it outside the hardware path. nullptr = never asked.
// Optional per-game OBJ composition order (expanded scanline compositor): the
// tie-break among OBJ of one priority is normally the OAM index; a nonnegative
// answer (0..127) replaces it for that entry (a sprite presented at another
// row must sort with the sprites around its new place). -1 / nullptr: index.
extern "C" int (*g_ws_obj_order_provider)(int oam_index);
extern "C" int (*g_ws_obj_attr_y_provider)(int oam_index,
                                            std::uint16_t attr0,
                                            std::uint16_t attr1,
                                            std::uint16_t attr2,
                                            int* out_y);
// Opt-in policy for expanded rendering: when nonzero, OBJ pixels are clipped
// to the native 240px viewport so sprites the guest parked just off-screen
// (signed 9-bit X idiom) never appear inside widescreen margins. The OBJ x
// providers above run first and may re-place known-safe sprites. Default 0
// keeps the established expanded-viewport OBJ test.
extern "C" int g_ws_obj_native_clip;

// Read-only, game-authored OBJ coverage for expanded margins. RGB555 bit 15
// marks a transparent pixel. Priority uses the hardware 0..3 BG/OBJ order.
// The PPU never consumes this layer inside the native 240x160 viewport.
// g_ws_authored_margin_layers makes it independent of native window masks,
// matching authored BG margins. DISPCNT, BG depth and color effects still apply.
struct WsMarginObjPixel {
    std::uint16_t color = 0x8000;
    std::uint8_t priority = 3;
    std::uint8_t order = 127;
};
extern "C" const WsMarginObjPixel* (*g_ws_obj_margin_provider)(
    int screen_y, int* hardware_left, int* width);
// Opt-in (default 0). When nonzero, g_ws_obj_margin_provider pixels INSIDE the
// native viewport are still never composed into the native picture, but on a
// HUD capture (g_ws_hud_provider) they compete, like an OBJ of their
// priority/order, for the world under each HUD pixel: what the HUD layout
// shows where it erases a HUD pixel. A game uses it for world sprites that the
// native picture hides under its HUD and that the layout uncovers (MOTHER 3:
// an actor walking under the cutscene letterbox box).
extern "C" int g_ws_obj_margin_under_hud;
// Opt-in (default 0). When nonzero, a g_ws_obj_margin_provider pixel INSIDE the
// native viewport whose order has bit 7 set is composed into the native picture
// like a hardware OBJ of key priority*256 + (order & 127) (behind BGs of a lower
// priority number, dropped where the window disables OBJ, never a first blend
// target: the provider applies any fade itself). Pixels without bit 7 keep the
// rule above. A game uses it for a sprite the native picture does not have yet
// (MOTHER 3: a scripted actor walking in through native rows before the game
// creates it on screen).
extern "C" int g_ws_obj_margin_native;

// Per-frame native placement provider (GbaPpu "Per-frame native placement").
// Lets a game move the native 240x160 picture inside the fixed expanded
// surface, e.g. a camera clamp that stops the presented world window at room
// edges. Queried once per composed frame by the expanded renderer only: at
// scanline 0 of the scanline compositor (after the frame-start hook, so a game
// decides in RunOptions::extended_view_frame and answers here) and at the
// start of every full GbaPpu::render() (re-presents after a state load, a
// pause or a view change). Arguments: the default split and the total extra
// columns/rows. Return nonzero with *left in [0, extra_x] and *top in
// [0, extra_y] to override (out-of-range values are clamped); return 0 to keep
// the default split. nullptr (default) = default split for every frame.
extern "C" int (*g_ws_view_origin_provider)(int default_left, int default_top,
                                            int extra_x, int extra_y,
                                            int* left, int* top);

// Composition context of the expanded renderer, for hooks that anchor UI to
// the OUTPUT instead of the (possibly moved) native picture. Written by the
// PPU right before it composes rows (every full render() and every scanline
// of the scanline compositor), read-only for games, valid inside the hooks of
// that composition: where the native picture of the frame being composed sits
// (left/top = output position of native (0,0)), the default split, and the
// output size. A UI element that should keep its default (centred) place
// shifts by default - origin; one anchored to a screen edge uses
// output = native + origin. Untouched (all zero) in native 240x160 rendering.
struct WsComposeOrigin {
    int left = 0, top = 0;                  // native (0,0) in the output
    int default_left = 0, default_top = 0;  // the default split
    int width = 0, height = 0;              // output surface
};
extern "C" WsComposeOrigin g_ws_compose_origin;

// HUD layout provider (see WsHudFrame above). Called once per composed frame
// by the expanded renderer only: at scanline 0 of the scanline compositor
// (after the per-frame placement is resolved and g_ws_compose_origin is set,
// full_render = 0) and at the start of every full GbaPpu::render()
// (full_render = 1). A full render paints every line with the registers of
// one moment, so a layout flagged kWsHudNeedsLineRegisters cannot come from
// it: when the latched frame on screen was laid out (its capture is kept),
// the provider is asked again with full_render = 2 and *out pre-filled with
// that capture's frame (its tag): it returns the layout of THAT frame for the
// current geometry, the engine erases the full render's own HUD pixels and
// draws the kept capture (a re-present after a view change, while paused).
// Otherwise (no kept capture: after a state load) the layout is declined,
// unless it also carries kWsHudLineIo: the full render then composes each
// native row with those mid-frame register writes applied and lays its own
// capture out (full_render 1).
// Fill *out and return nonzero to lay the HUD out; return 0 for
// none (byte-identical to a build without this hook). Region/fill offsets
// are OUTPUT coordinates: output = native + (dx, dy). The engine fails
// closed (no moves for that frame) when a HUD scanline used a window, an
// alpha blend involving a HUD pixel, or a non-mode-0 BG setup.
extern "C" int (*g_ws_hud_provider)(const WsComposeOrigin* origin, int full_render,
                                    WsHudFrame* out);

// HUD hold (opt-in, expanded rendering only; nullptr = never asked,
// byte-identical). Asked once per frame the scanline compositor latches
// (VBlank), after the frame is composed and before its HUD layout is applied;
// can_hold is 1 when the frame has a HUD layout and the kept capture of the
// frame on screen (the last latched frame laid out) was laid out for the same
// placement and output size. Return nonzero (with can_hold) to show THAT
// capture again instead of this frame's HUD: every HUD pixel of this frame is
// erased (the world captured under it) and the kept capture is drawn by its
// own layout, as a re-present does; it stays the frame on screen. A game uses
// it while its UI is redrawn over several frames (MOTHER 3: a battle list
// re-rendering its texts glyph by glyph while the picture is composed), so
// the last complete picture stays up until the new one is complete. Asked
// also when can_hold is 0, so the game sees every latched frame (its answer
// is then ignored). Guest memory is never touched.
extern "C" int (*g_ws_hud_hold_provider)(int can_hold);

// HUD backdrop (opt-in with WsHudFrame::flags kWsHudBackdrop; nullptr = the
// flag is ignored). When a frame's layout sets the flag, the HUD composer
// calls it once, after the HUD capture and before the regions are drawn, to
// paint the WHOLE output (RGB888, `stride` bytes per row, width x height; the
// native picture at (left, top)): the native world (every non-HUD pixel, the
// native place of every HUD pixel) and the margins are replaced by what it
// paints, and every region's HUD pixels are drawn over it at their places
// (regions that do not move included). A game uses it for a screen it lays
// out completely (MOTHER 3: the Battle Memory with the hovered enemy's battle
// background). Called from the composing thread; guest memory is not touched.
extern "C" void (*g_ws_hud_backdrop_provider)(std::uint8_t* rgb, std::size_t stride, int width,
                                               int height, int left, int top);

// Latched expanded frame (opt-in, nullptr = never called): called once per
// latched frame of the expanded view with the finished output (RGB888,
// `stride` bytes per row, width x height), after the HUD layout and the
// margin fills, exactly what will be presented. Read-only; the game may keep a
// copy (MOTHER 3: the last field picture of a shop, shown darkened behind the
// shop menu). Called from the composing thread; guest memory is not touched.
extern "C" void (*g_ws_frame_latched_provider)(const std::uint8_t* rgb, std::size_t stride, int width,
                                               int height);

// Finished expanded frame, writable (opt-in, nullptr = never called): called
// once per latched frame and at the end of every full render(), after the HUD
// layout and the margin fills, with the output (RGB888, `stride` bytes per
// row, width x height) and the native picture's place (left, top). The game
// may paint over it (MOTHER 3: the ending's cast and staff roll continued into
// the margins). Called from the composing thread; guest memory is not touched.
extern "C" void (*g_ws_frame_post_provider)(std::uint8_t* rgb, std::size_t stride, int width, int height,
                                            int left, int top);

// HUD effect layer outside the native picture (WsHudFrame::overlay_bg; opt-in,
// nullptr = reflection only). Asked by the HUD composer for every output pixel
// outside the native picture, at native-relative (x, y), when it draws the
// frame's effect layer: return 1 with *color (a palette value, bit 15 the
// blend's sixth green bit) for an opaque pixel, 0 for a transparent one, -1
// for "unknown" (the pixel then reflects the native picture's, the default).
// A game that knows how its effect continues beyond the screen (MOTHER 3: the
// battle transition's squares grow from the centre on a lattice) answers
// here. Called from the composing thread at the frame's latch; guest memory
// is not touched.
extern "C" int (*g_ws_hud_overlay_provider)(int x, int y, std::uint16_t* color);

// Per-row override (opt-in, expanded rendering only; nullptr = never asked,
// byte-identical). Asked once for every row the expanded compositor composes:
// y is native-relative (native rows 0..159 and the extra rows above/below the
// native picture), full_render is nonzero inside a full GbaPpu::render()
// (re-present after a state load, a pause or a view change: every row then
// sees the registers of one moment) and 0 in the scanline compositor. Return
// nonzero to apply *out to that row:
//   control_set: every column of the row takes window control `control`
//                (WININ/WINOUT bit layout: BG0-3, OBJ, colour effect) instead
//                of what the hardware windows give it;
//   scroll_mask: bit n set: regular BG n is sampled with hofs[n]/vofs[n]
//                (9-bit, like BGnHOFS/BGnVOFS) instead of the IO registers.
//   split_set:   (with control_set) output columns [0, split_x) take
//                control_left instead of `control` (a vertical edge across
//                the whole output: a screen wipe continued over the output);
//                on such a row the controls also gate the authored margin
//                layers (g_ws_authored_margin_layers), like a continued
//                window does, so the margins follow the edge.
// A game uses it for a layer whose per-scanline scroll table (HBlank DMA) and
// window do not reach rows that the expanded output shows (MOTHER 3: the
// battle background continued above and below its window band). Native
// 240x160 rendering never calls it.
struct WsLineOverride {
    std::uint8_t control_set = 0;
    std::uint8_t control = 0;
    std::uint8_t scroll_mask = 0;
    std::uint16_t hofs[4] = {};
    std::uint16_t vofs[4] = {};
    std::uint8_t split_set = 0;
    std::uint8_t control_left = 0;
    std::int16_t split_x = 0;      // output column
};
extern "C" int (*g_ws_line_override_provider)(int y, int full_render, WsLineOverride* out);

}  // namespace gba
