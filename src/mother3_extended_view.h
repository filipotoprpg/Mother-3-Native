#pragma once

// MOTHER 3 field widescreen / zoom-out: host-side margin layers.
//
// Everything here is READ-ONLY with respect to the guest. The views read
// EWRAM/IWRAM/VRAM/OAM/PAL/IO and ROM through raw pointers (no bus access, no
// timing side effects) and publish margin data to the expanded PPU through
// the gba::g_ws_* provider globals. Guest logic, RAM, VRAM and OAM are never
// written, so gameplay stays bit-identical to the native 240x160 build.
//
// Data formats, addresses and verification method:
//   docs/WIDESCREEN_MOTHER3.md (and the research notes it cites).
// Hash-gated: only the game's own ROMs (Japanese, the PT-BR and the English
// v1.3 translations), whose overworld code/RAM layout is the same, enable it.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gbarecomp { struct ExtendedViewFrameInfo; }

namespace mother3 {

// 32:9 at 160 rows: round(160 * 32 / 9). The engine renderer caps at 576.
constexpr int kMaxViewWidth = 569;
// Extra rows for the future zoom-out mode (view taller than 160). The tables
// below are sized for the engine maximum (576x864) regardless.
constexpr int kMaxViewHeight = 320;
constexpr int kEngineMaxWidth = 576;
constexpr int kEngineMaxHeight = 864;

// Borrowed, read-only guest regions. Reads never touch the emulated bus.
struct ViewMemory {
    const std::uint8_t* ewram = nullptr;
    const std::uint8_t* iwram = nullptr;
    const std::uint8_t* rom = nullptr;
    std::size_t rom_size = 0;
    const std::uint8_t* vram = nullptr;
    const std::uint8_t* io = nullptr;
    const std::uint8_t* oam = nullptr;
    const std::uint8_t* pal = nullptr;
    const std::uint8_t* bytes(std::uint32_t address, std::size_t size) const;
    std::uint8_t u8(std::uint32_t address) const;
    std::uint16_t u16(std::uint32_t address) const;
    std::int16_t s16(std::uint32_t address) const { return static_cast<std::int16_t>(u16(address)); }
    std::uint32_t u32(std::uint32_t address) const;
    unsigned io16(unsigned offset) const {
        return io ? (io[offset] | (unsigned(io[offset + 1]) << 8)) : 0u;
    }
};

enum class ViewStatus { Native, Disabled, NonField, Unsupported, Unverified, Ready };
const char* view_status_name(ViewStatus status);

// Returns true (and enables the feature) for a supported ROM SHA-1.
bool select_rom(const char* builtin_sha1);
bool rom_selected();

// How a field BG is continued into the margins (FieldView::lock, pass 2b).
//   Room: locked to its room map (margin tables from the map).
//   Wrap: an overlay whose whole 256x256 map is resident in its screenblock
//         (e.g. the rain layer): the margins sample the hardware ring itself.
//   Drop: a translucent overlay that cannot be continued: absent from the margins.
enum class LayerMode : std::uint8_t { Off, Room, Wrap, Drop };
const char* layer_mode_name(LayerMode mode);

// Per-BG lock result, exposed for logging/validation.
struct FieldLayerInfo {
    LayerMode mode = LayerMode::Off;
    bool active = false;      // mode == Room: BG enabled and backed by a verified room map
    int base_x = 0, base_y = 0; // world px shown at native screen (0,0)
    int compared = 0, mismatched = 0, runner_up_mismatched = 0;
    int dx = 0, dy = 0;       // chosen metatile correction vs EWRAM mtX/mtY
    bool strict = true;       // no animated-cell slots active -> exact match required
    int unstreamed = 0;       // probes just beyond the game's streamed window (shake): not compared
    // Scroll registers the lock verified (HOFS/VOFS, 9 bits) and the fine
    // scroll they stand for relative to the streamed window's top-left
    // (hs/vs: native (0,0) is at window px (hs, vs); may be negative or
    // beyond 16 while the screen shakes).
    int hofs = 0, vofs = 0, hs = 0, vs = 0;
    // Wrap layer that is one "spotlight" (FieldView::lock, spot_ring): a ring
    // of one dominant entry around a compact patch (the darkness of a cave
    // with the light circle on the player). Only the patch copy nearest the
    // native picture is sampled from the ring; the other copies (256 px away)
    // are the dominant entry.
    bool spot = false;
    std::uint16_t spot_entry = 0;
    int spot_cx = 0, spot_cy = 0;   // patch centre, ring px (0..255)
    // (round 38) Wrap layer whose ring is the game's 22-row streamed window
    // (room 233's clouds): margin rows outside the window come from the map
    // (FieldView::window_rows_). win_top_px: map px row of ring row 0.
    bool window_ring = false;
    int win_top_px = 0;
};

// Room the camera (main) layer can show, in that layer's world px:
// [x0, x1) x [y0, y1). Derivation in FieldView::measure_room.
struct RoomExtent {
    bool valid = false;
    bool loop_x = false, loop_y = false;  // axis loops: no clamp on it
    bool from_bounds = false;             // false: an axis fell back to the map size
    int x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    int map_w = 0, map_h = 0;             // main-layer map size (bg_flags)
    int bounds[4] = {};                   // raw layer +0x10..+0x16 {x, y, w, h}
};

// Per-line horizontal scroll (the game's HBlank register tables), read from
// guest memory at the frame-start hook. Derivation and use: the .cpp ("Line
// scroll") and docs/WIDESCREEN_MOTHER3.md ("Wave transitions").
struct LineScroll {
    unsigned bgs = 0;   // bit bg (1..3): BG `bg` takes its HOFS from a table this frame
    // Per BG: the HOFS the game writes without the effect (layer state +8),
    // the 9-bit HOFS the table gives native line L (1..158; line 0 is the
    // frame-start register, line 159 repeats line 158), the smallest exact
    // period of lines 1..158 (0: none of at most 79 lines) and the largest
    // |HOFS - nominal| over those lines.
    std::array<int, 4> nominal{}, period{}, max_shift{};
    std::array<std::array<std::uint16_t, 160>, 4> line{};
    // HOFS that continues BG `bg`'s lines above the native picture (y < 0):
    // the periodic continuation of lines 1..period. False without a period,
    // or when a VCount interrupt due before line `period` could change the
    // HBlank handler first.
    bool continued_above(int bg, int y, int* hofs) const;
    bool above_ok = true;
};
// Smallest exact period p (1..79) of the last native lines rec[0..158]
// (at least max(2p, 16) lines ending at line 158 repeat with it; -1 entries
// never match) and the HOFS it continues to line y >= 160. Line 159 is left
// out: the tables leave it repeating line 158.
bool continue_below(const int* rec, int y, int* period, int* hofs);
bool read_line_scroll(const ViewMemory& memory, LineScroll* out);

// Screen wipe (the script's slide transition, sub_080193CC): WIN0 is the same
// span on every line, [x, 240) or [0, 240 - x), x lerped 0 -> 240 by the
// slide task (gGame+0x5960 frames, +0x5962 step, +0x5968 next x). read at the
// frame-start hook; edge = the native column of the window's moving edge,
// inside_right: WININ right of it ([x, 240)), else left of it. The margins
// continue it as a vertical edge across the whole OUTPUT at the same fraction
// of the width (docs/WIDESCREEN_MOTHER3.md "Screen wipes").
struct ScreenWipe {
    int edge = 0;
    bool inside_right = true;
    std::uint8_t winin = 0, winout = 0;
};
bool read_screen_wipe(const ViewMemory& memory, ScreenWipe* out);

// Camera clamp, one axis (host presentation only; pure function).
// cam: world coordinate the native picture starts at (verified BG origin);
// view/native: presented and native size on this axis; default_offset: the
// engine's default (centred) split; [lo, hi): room extent. Returns where the
// native picture goes in the view (0..view-native) so that the presented
// window [cam - offset, cam - offset + view) stays inside the room when the
// room is at least as large as the view, and the room is centred when it is
// smaller. clamp_axis=false (looping axis / no room): default_offset.
int clamp_native_offset(int cam, int view, int native, int default_offset,
                        int lo, int hi, bool clamp_axis);

class FieldView {
public:
    // extra_left/extra_top: columns/rows of the view left of / above the
    // native 240x160 rect, as the engine placed it (ExtendedViewFrameInfo).
    // Negative = centred (floor split), for callers without engine geometry.
    // Same as lock() followed by place().
    ViewStatus prepare(const ViewMemory& memory, int width, int height = 160,
                       int extra_left = -1, int extra_top = -1);
    // Two-phase form used by the runtime glue (camera clamp): lock() verifies
    // the camera of every field BG against VRAM and measures the room; it does
    // not depend on where the native rect is placed. place() then fills the
    // margin tables for the chosen placement of the native rect.
    // any_mode skips the gEngineMode/gGame.mode gates (VRAM verification
    // still applies). Used only by the camera-clamp probe to follow a field
    // picture that is still on screen while the game has left field mode
    // (fade-out to the pause menu / a room load). The glue authors margins
    // from it only while that field is fading (gGame.mode 0xA/7/6 under the
    // overworld engine, mother3_view_glue.cpp field_fade).
    ViewStatus lock(const ViewMemory& memory, int width, int height = 160, bool any_mode = false);
    ViewStatus place(int extra_left, int extra_top);
    // Main-layer room extent of the last Ready lock().
    const RoomExtent& room() const { return room_; }
    // Unverified camera + room of a loaded field room (EWRAM camera), for
    // placing the native picture during room fades. See the .cpp.
    static bool predict(const ViewMemory& memory, int* cam_x, int* cam_y, RoomExtent* room);
    // Tilemap provider contract (gba::g_ws_tilemap_provider). BG1-3: margin
    // tables of the last place() (outside a non-looping map: the edge filler
    // when that map edge is uniform, else nothing). BG0: full-width strip
    // continuation at any column outside the native 240.
    // run (optional): set to the number of consecutive columns hardware_x ..
    // hardware_x + *run - 1 of this row that get the very same answer (the
    // rest of the world tile, never across the native edge or the bounds);
    // left at its value (1) where that is not known.
    bool tile(int bg, int hardware_x, int screen_y, std::uint16_t* entry, int* run = nullptr) const;
    // Screen px (native-relative) inside a masked sub-room (mask_sub_rooms):
    // nothing of the world may be drawn there (the object view clears it).
    bool sub_room_masked(int screen_x, int screen_y) const;
    // Can sub_room_masked say yes anywhere this frame?
    bool any_sub_room_masked() const {
        return mask_active_ && status_ == ViewStatus::Ready && main_bg_ >= 1 && main_bg_ <= 3;
    }
    // Same, with the Wrap layers: 0 = nothing (see-through), 1 = *entry,
    // 2 = keep the hardware ring's own entry (gba::kWsTilemapKeepWrapped).
    int tile_action(int bg, int hardware_x, int screen_y, std::uint16_t* entry, int* run = nullptr) const;
    // Native columns of scanline screen_y whose BG `bg` hardware content is
    // outside the game's streamed window (gba::g_ws_native_stale_provider):
    // *left columns at the left end, *right at the right end, *left = 240 for
    // a whole row. tile() supplies their room-map entries. Room layers of a
    // Ready view only; 0 otherwise.
    int native_stale(int bg, int screen_y, int* left, int* right) const;
    // (round 23) Authored scenery beyond a map (rooms 193/194, Hinawa's
    // grave): tile_action answers 3 (gba::kWsTilemapHostTile) for its tiles of
    // this host tile bank (4bpp, 32 bytes each).
    static const std::uint8_t* host_tiles(std::uint32_t* count);
    // (round 27b) room 208's own host bank; tower_active(): its table is on.
    static const std::uint8_t* tower_host_tiles(std::uint32_t* count);
    bool tower_active() const { return tower_; }
    // (round 28) the sunflower sky's host bank (rooms 68/69); sky_active(): its table is on.
    static const std::uint8_t* sky_host_tiles(std::uint32_t* count);
    bool sky_active() const { return sky_; }
    // (round 28, slot 6) the airship's host bank (room 429); ship_active(): its table is on.
    static const std::uint8_t* ship_host_tiles(std::uint32_t* count);
    bool ship_active() const { return ship_; }
    // the airship's entrance: px its BG1 rows (and ladder) above the native
    // picture are drawn lifted this frame (0: none)
    int ship_entry_offset() const { return ship_off_; }
    // (round 38) room 228's limousine: px BG1's left margin is drawn shifted
    // left this frame (glue line_scroll_xy), 0: none
    int limo_drive_offset() const { return limo_dx_; }
    // (round 29) the entrance's hatch is still under the top bar (no hull row shown)
    bool ship_hull_hidden() const { return ship_hidden_; }
    // the output's top rows the HUD covers (the cutscene letterbox's top bar)
    void set_top_cover(int rows) { top_cover_ = rows; }
    ViewStatus status() const { return status_; }
    const FieldLayerInfo& layer(int bg) const { return layers_[bg & 3]; }
    int width() const { return width_; }
    int height() const { return height_; }
    int left() const { return left_; }
    int top() const { return top_; }
    // Main (camera) layer world origin of native (0,0), if Ready.
    int main_layer_bg() const { return main_bg_; }
    // (round 27b) room 208's pan: the native row where BG2's map ends (world y
    // 512), below which the guest repeats its last rows; -1 when not shown.
    int tower_end_native_row() const;
    const char* reason() const { return reason_; }
    // Native scanlines of the last render pass whose full-width opaque BG0
    // strip (letterbox bar, cutscene subtitle strip) was repeated into the
    // margins.
    int text_strip_rows() const { return strip_rows_; }
    // Per-line scroll tables of the last lock() (empty when none is active or
    // MOTHER3_WS_LINE_SCROLL=0).
    const LineScroll& line_scroll() const { return scroll_; }
    // Room layers the game switched off (DISPCNT) for at most kLayerOffHold
    // frames: still locked from VRAM and drawn in the margins only
    // (gba::g_ws_margin_only_layers), bit n = BG n. See lock().
    unsigned margin_only_layers() const { return status_ == ViewStatus::Ready ? margin_only_ : 0u; }
    // Forgets the layer hold's history (a state load, a frame this view did
    // not lock, a non-field frame): no layer is held on the next lock.
    void clear_hold() {
        was_room_.fill(false);
        glitch_.fill(0);
        last_room_.fill(FieldLayerInfo{});
        left_room_.fill(FieldLayerInfo{});
        off_frames_.fill(0);
        mt_ok_.fill(false);
        margin_only_ = 0;
        ready_last_ = false;
    }

    // (round 44) The field view's last verified placement of each room layer,
    // handed to the any-mode probe when a script leaves the field with its
    // picture on screen (gGame.mode 2): a layer that shows nothing natively
    // there keeps it while its EWRAM camera stands (lock()).
    void take_over(const ViewMemory& m, const FieldView& field);
private:
    static bool layer_camera(const ViewMemory& m, int bg, std::array<int, 6>* out);
    std::array<FieldLayerInfo, 4> left_room_{};
    std::array<std::array<int, 6>, 4> left_camera_{};
    static constexpr int kLayerOffHold = 2;
    mutable std::array<bool, 4> shaken_{};   // (round 51) native_stale's last answer for the layer was a shake's
    std::array<bool, 4> was_room_{};      // the layer was a Room layer when last shown
    std::array<int, 4> glitch_{};         // (round 28) frames in a row a Room layer failed its lock (kept)
    std::array<FieldLayerInfo, 4> last_room_{};   // (round 28) its last verified Room placement
    std::array<int, 4> off_frames_{};     // consecutive lock() calls with the layer off
    // Own-window lag (round 21): each layer's raw state metatile (mtX, mtY) on
    // the last game frame it was scored, that frame's counter, and the step
    // from the frame before (lock() may run more than once per game frame).
    std::array<std::array<int, 2>, 4> mt_last_{};
    std::array<std::array<int, 2>, 4> mt_lag_{};
    std::array<std::uint32_t, 4> mt_frame_{};
    std::array<bool, 4> mt_ok_{};
    unsigned margin_only_ = 0;
    bool ready_last_ = false;             // the previous lock() call verified the frame
    static RoomExtent measure_room(const ViewMemory& m, int main_bg, const FieldLayerInfo& info);
    RoomExtent room_{};
    bool strip_row(int y, std::uint16_t* left, std::uint16_t* right) const;
    // Guest memory of the last prepare(). In the runtime these are the live
    // bus/IO pointers, so BG0 strips are judged per scanline at render time.
    ViewMemory memory_{};
    static constexpr int kNoStripRow = 1 << 20;
    mutable int strip_y_ = kNoStripRow, strip_rows_ = 0;
    mutable bool strip_ok_ = false;
    mutable std::uint16_t strip_left_ = 0, strip_right_ = 0;
    // Margin tables cover the view plus kSlackTiles on every side, so a
    // mid-frame scroll write (see row_shift) still finds its tiles. A layer
    // with a per-line scroll table (LineScroll) gets its largest shift, up to
    // kMaxLineShift px, on top horizontally.
    static constexpr int kSlackTiles = 2;
    static constexpr int kMaxLineShift = 128;
    static constexpr int kColumns = kEngineMaxWidth / 8 + 2 + 2 * (kSlackTiles + kMaxLineShift / 8);  // 110
    static constexpr int kRows = kEngineMaxHeight / 8 + 2 + 2 * kSlackTiles;     // 114
    LineScroll scroll_{};
    static constexpr std::uint16_t kNoEntry = 0xFFFF;
    std::array<std::array<std::uint16_t, kColumns * kRows>, 4> tiles_{};
    // Mid-frame scroll writes (see the .cpp): the world shift of the layer
    // on the scanline being composed, relative to the lock, and the window
    // fine scroll it stands for. Cached per layer for the current registers.
    struct RowShift {
        bool valid = false;
        int y = 0;
        unsigned hofs = 0, vofs = 0, cnt = 0;
        int dx = 0, dy = 0, hs = 0, vs = 0;
    };
    mutable std::array<RowShift, 4> shift_{};
    // tile(): the shift of the row being composed, per layer.
    struct RowCache { int y = 1 << 30; int dx = 0, dy = 0; };
    mutable std::array<RowCache, 4> row_cache_{};
    // tile(): the last answer per layer (round 24 performance). The PPU asks
    // for every margin pixel in turn, left to right; the answer depends only
    // on the world tile, the row and whether the pixel is native, so the
    // next pixel of the same tile reuses it (8x fewer lookups). Valid only
    // for the very next column of the same row (any other order recomputes).
    struct TileMemo {
        int y = 1 << 30, hx = 1 << 30, wtx = 0;
        bool native = false, ok = false, host = false;
        std::uint16_t entry = 0;
    };
    mutable std::array<TileMemo, 4> tile_memo_{};
    // Per layer: map size in tiles on a non-looping axis (0 = loops), for
    // native_stale (never beyond the map: no edge fill inside the picture).
    std::array<std::array<int, 2>, 4> map_tiles_{};
    void row_shift(int bg, int screen_y, int* dx, int* dy, int* hs, int* vs) const;
    std::array<FieldLayerInfo, 4> layers_{};
    // (round 38) per BG, a window_ring layer's map entries [map tile row][ring
    // tile col] for the rows outside its streamed window (pan shift applied).
    std::array<std::array<std::array<std::uint16_t, 32>, 32>, 4> window_rows_{};
    // tile() past the memo: the entry of world tile (wtx, wty) of layer bg.
    bool past_edge(int bg, int wtx, int wty, std::uint16_t* entry) const;   // (round 51) a shake past the map's edge
    bool tile_lookup(int bg, const FieldLayerInfo& info, int wtx, int wty, bool native, std::uint16_t* entry) const;
    std::array<int, 4> first_col_{}, first_row_{};
    std::array<int, 4> table_cols_{}, table_rows_{};
    // Sub-room mask (place(), mask_sub_rooms): margin tiles of the camera
    // layer's table that belong to another room of the same map, separated
    // from everything the native picture shows by the map's void filler.
    bool mask_active_ = false;
    std::array<std::uint8_t, kColumns * kRows> masked_{};
    void mask_sub_rooms();
    // Live map-cell animation (place(), tile()): the cells of the live
    // animation slots (gGame+0x5D60), decoded from the live room map when the
    // margin pixel is composed (see the .cpp, "Animated map cells").
    struct AnimRect {
        int bg = 0, cx = 0, cy = 0, w = 0, h = 0, map_w = 0, map_h = 0;
        std::uint32_t map = 0, table = 0;
        bool loop_x = false, loop_y = false;
    };
    std::array<AnimRect, 20> anim_rects_{};
    int anim_rect_count_ = 0;
    // Per-room analysis of the camera map for the mask (mask_sub_rooms):
    // cluster of every world tile (-1 = void); parts fewer than kGap void
    // tiles apart (Chebyshev) share a cluster.
    static constexpr int kGap = 7;
    struct SubRoomMap {
        bool valid = false;
        std::uint16_t room = 0xFFFF;
        int main_bg = 0, w = 0, h = 0, labels = 0, age = 0;
        unsigned sib_mask = 0;
        std::array<std::uint32_t, 4> maps{};
        std::array<int, 4> sizes{};
        std::vector<std::int32_t> label;
    };
    SubRoomMap sub_{};
    // (round 23) Hinawa's grave (rooms 193/194, the 256-px map matched by its
    // BG2 cells): the scenery authored right of the map, x 256..511, per BG1-3
    // tile (rows 0..63, tile columns 32..63): kind (0 nothing, 1 the map's
    // column mirrored, 2 host tile) and the entry, rebuilt every place() from
    // the live map. grave_ext(m) tells whether the room shows that map.
    static bool grave_ext(const ViewMemory& m);
    bool grave_ = false;
    std::array<int, 4> void_from_{};   // (round 44) world x where a layer's filler takes over, native columns too (0: no)
    std::array<std::array<std::uint8_t, 64 * 32>, 4> grave_kind_{};
    std::array<std::array<std::uint16_t, 64 * 32>, 4> grave_entry_{};
    mutable bool host_hit_ = false;   // tile(): the entry is a host tile
    void build_grave();
public:
    // (round 26) Ropeway ride, room 67: host tiles for the forest composites.
    static constexpr int kRopeHostMax = 128;
private:
    // (round 26) Ropeway ride, room 67: BG1 forest + BG2 cable beyond the map
    // (see the .cpp). ropeway_ext(m) tells whether the room shows those maps.
    static bool ropeway_ext(const ViewMemory& m);
    bool ropeway_ = false;
    std::array<std::array<std::uint8_t, kColumns * kRows>, 4> rope_host_{};
    std::array<std::uint64_t, kRopeHostMax> rope_key_{};
    int rope_count_ = 0;
    std::array<std::int8_t, 1024> rope_cover_{};   // per BG1 tile number: 0 ?, 1 empty, 2 partial, 3 opaque
    void build_ropeway();
    // (round 51) room 29: how many tiles the ship's open door (its snout) is
    // up, 0 closed (see the .cpp); the part the map leaves out, drawn above it.
    int snout_ = 0;
    std::array<std::uint16_t, 16> snout_entry_{};   // [row * 4 + col], left half; 0: the map's own
    void build_snout();
    // (round 27) Thunder Tower pan, room 208: BG2 beyond its picture (see the .cpp).
    static bool tower_ext(const ViewMemory& m);
    bool tower_ = false;
    bool sky_ = false;   // (round 28) the sunflower sky table (lock, rooms 68/69)
    // (round 28, slot 6) the airship: its top table (lock) and entrance lift (place)
    bool ship_ = false, ship_own_ = false, ship_hidden_ = false;
    int ship_off_ = 0, ship_off0_ = 0, ship_hb0_ = 0, top_cover_ = 0;
    void ship_entry();
    // (round 38, slot 7) room 228's limousine drives in from the output's left
    // edge (place): px BG1's left margin is drawn shifted left this frame, and
    // the tyres the moving limo shows are drawn on the parked one
    int limo_dx_ = 0;
    bool limo_tyres_ = false;
    void limo_drive();
    int sky_row0_ = -1;  // ring px row of the sky picture's tile row 0x200 (place), -1 unknown
    static constexpr int kTowerCols = 18;   // world tile columns -8..-1 then 30..39
    std::array<std::uint8_t, 64 * kTowerCols> tower_kind_{};
    std::array<std::uint16_t, 64 * kTowerCols> tower_entry_{};
    void build_tower();
    std::uint16_t sub_seen_room_ = 0xFFFF;   // room of the last mask_sub_rooms call
    bool sub_bright_ = false;                // its void was seen bright: no mask until the next room
    ViewStatus status_ = ViewStatus::Native;
    int left_ = 0, top_ = 0, width_ = 240, height_ = 160, main_bg_ = 3;
    const char* reason_ = "";
};

// Glue (no mod_runtime dependency): RunOptions::extended_view_init/frame.
void install_extended_view(std::uint32_t extra_left, std::uint32_t extra_right);
void update_extended_view(const gbarecomp::ExtendedViewFrameInfo* frame);

} // namespace mother3
