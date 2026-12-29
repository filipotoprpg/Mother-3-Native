#include "mother3_extended_view.h"
#include "mother3_intro_view.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// MOTHER 3 field BG margins (FieldView).
//
// RAM/ROM layout (JP decomp names; identical in the PT-BR ROM, verified by
// byte comparison of every overworld BG routine â€” see docs/WIDESCREEN_MOTHER3.md):
//   gGame              0x02005C00  u8 mode (+0x00), u8 flags (+0x0E bits 6-7 =
//                                   camera layer, +0x11 bits 4/5 = room loops V/H)
//   bg_flags[3]        gGame+0x1C+4i  b0: w=((b0&7)+1)*256, h=(((b0>>3)&7)+1)*256,
//                                   b0>>6==3 loops H; b1&3==3 loops V
//   room maps[3]       *(u32*)(gGame+0x5C+4i)  u16 cells, row-major, w/16 wide
//   metatile table     *(u32*)(gGame+0x4088)   12 sets x 64 records x 8 bytes
//   layer state[3]     0x0200B4B0+0x38*i   s16 mtX, mtY, posX*16, posY*16, fine,
//                                   +0xC/+0xE extra scroll offset, +0x35 bit0 on
//   animated cells     gGame+0x5D60 / +0x6170 (20 x 0x18 slots each)
//   gEngineMode        0x02004848  (0..7 = overworld engine; 2 and 6 verified live)
//   pending room load  gSomeBlend(0x02016028)+0x121B8 bit 1
// Layer i is shown on BG(i+1). BG0 is text/menus and never extends.
//
// The game keeps a fixed 32x22-tile window per layer whose top-left is
// metatile (mtX, mtY); HOFS/VOFS carry the fine scroll. Camera RAM can be
// one metatile ahead of the published VRAM window at the frame hook, so the
// window origin is searched over mtX/mtY +-1 and verified against the VRAM
// screenblock, tile by tile, across the whole native screen. Anything that
// does not verify fails closed (pillarbox).

namespace mother3 {
namespace {
constexpr std::uint32_t kGame = 0x02005C00;
constexpr std::uint32_t kEngineMode = 0x02004848;
constexpr std::uint32_t kLayerState = 0x0200B4B0;
constexpr std::uint32_t kPendingLoad = 0x02016028 + 0x121B8;
// ROM table of quadrant byte order per flip mode (both, H, V, none).
constexpr std::uint32_t kQuadrantOrder = 0x08D2D310;

bool g_rom_ok = false;
std::uint8_t g_quad[4][4] = {{3, 2, 1, 0}, {1, 0, 3, 2}, {2, 3, 0, 1}, {0, 1, 2, 3}};

// BG mosaic (MOSAIC 0x0400004C with BGCNT bit 6) is not drawn by the
// gbarecomp PPU: the native picture of a frame with an active mosaic is the
// plain layer, so a margin continued from the room map matches it exactly.
// Every field BGCNT of chapter 1 has the enable bit set, and the game pulses
// MOSAIC (0x11, 0x22, 0x33, 16 frames, every ~130 frames of walking in the
// rainy forest, slot4 room 88): failing the lock on it ("bgcnt") pillarboxed
// those frames (user report round 5: black borders while walking). Should the
// PPU ever draw mosaic, this must become (cnt & 0x40) && MOSAIC != 0 again.
bool mosaic_drawn(const ViewMemory& m, unsigned cnt) {
    constexpr bool kPpuDrawsMosaic = false;
    return kPpuDrawsMosaic && (cnt & 0x40) && m.io16(0x4C);
}

int floor_div(int value, int d) { return value >= 0 ? value / d : -((-value + d - 1) / d); }
int wrap(int value, int modulus) { return (value % modulus + modulus) % modulus; }

struct Layer {
    const ViewMemory& m;
    int index = 0;
    std::uint32_t map = 0, table = 0;
    int w_mt = 0, h_mt = 0;
    // (round 44) The part of the map the room uses: beyond it only undefined
    // cells (padding, used_extent). The whole map unless the margins say so.
    int w_use = 0, h_use = 0;
    bool loop_x = false, loop_y = false;
    // Edge fill (margin authoring only, see enable_edge_fill): per side, the
    // cell that continues beyond the map, or -1. [0] = left/top, [1] = right/bottom.
    bool edge_fill = false;
    int fill_x[2] = {-1, -1}, fill_y[2] = {-1, -1};
    // Per side, the plain filler cell (one tile in all four quadrants) that
    // most of the side's edge cells draw (>= 60%), or -1 (see cell()).
    int plain_x[2] = {-1, -1}, plain_y[2] = {-1, -1};
    // Solid edge cells continue one by one (see cell()): only for a layer
    // with its own camera (a parallax sky or backdrop). On the room's own
    // layers they drew bands of fake colour beside narrow maps (room 194 and
    // the desert, regression sweep of round 11).
    // Judged per axis: on an axis where the layer has the camera layer's
    // origin its sides are the room's sides (rooms 193/194: BG3 sky and sea,
    // 1:1 on x, parallax on y; once its VOFS left BG2's, its solid sea rows
    // popped in beside the 256-px map for 25 frames, round 12 audit).
    bool solid_x = false, solid_y = false;
    // (round 38) rows below a non-looping map repeat its last metatile row,
    // as the game's own tile streamer clamps them (clamp_bottom_room).
    bool clamp_bottom = false;

    bool load(int layer) {
        index = layer;
        map = m.u32(kGame + 0x5C + 4 * layer);
        table = m.u32(kGame + 0x4088);
        const unsigned b0 = m.u8(kGame + 0x1C + 4 * layer);
        const unsigned b1 = m.u8(kGame + 0x1C + 4 * layer + 1);
        w_mt = int(((b0 & 7) + 1) * 16);
        h_mt = int((((b0 >> 3) & 7) + 1) * 16);
        w_use = w_mt; h_use = h_mt;
        const unsigned room = m.u8(kGame + 0x11);
        loop_x = (b0 >> 6) == 3 || (room & 0x20);
        loop_y = (b1 & 3) == 3 || (room & 0x10);
        return map && m.bytes(map, std::size_t(w_mt) * h_mt * 2) && m.bytes(table, 12 * 0x200);
    }
    int map_cell(int mx, int my) const { return m.u16(map + 2u * std::uint32_t(my * w_mt + mx)); }
    // Room cell (metatile) or -1 outside a non-looping room. With edge_fill,
    // a side whose whole edge draws one metatile continues it (see below).
    // (round 40) room 447's BG3 around its map: wrapped, but the island's
    // cells (metatile rows 3-4, columns 3-12) are not repeated: those two rows
    // are one horizon cell everywhere else (column 0's), which stands in.
    bool isle447 = false;
    // (round 44) ... and the sea below it: the map draws waves down to metatile
    // row 15 (y 256) and one plain blue tile under them, which the GBA hides
    // under the letterbox; the widened picture showed it as a flat band. The
    // two last wave rows (14, 15) go on downwards, by the game's own cells.
    bool waves447 = false;
    static constexpr int kSeaEnd = 16;
    int cell(int mx, int my) const {
        if (waves447 && my >= kSeaEnd) my = kSeaEnd - 2 + (my & 1);
        if (isle447 && (mx < 0 || mx >= w_mt) && my >= 0 && my < h_mt) {
            int wx = wrap(mx, w_mt);
            // a row whose three cells at each end are one cell (the horizon
            // rows the island stands on): that cell, not the island's
            const int c0 = map_cell(0, my);
            bool edges = w_mt >= 6;
            for (int c : {1, 2, w_mt - 3, w_mt - 2, w_mt - 1}) if (edges && !same_look(map_cell(c, my), c0)) edges = false;
            if (edges) wx = 0;
            return map_cell(wx, my);
        }
        if (loop_x) mx = wrap(mx, w_mt);
        if (loop_y) my = wrap(my, h_mt);
        else if (clamp_bottom && my >= h_mt) my = h_mt - 1;   // the streamer's own clamp
        const bool out_x = mx < 0 || mx >= w_use, out_y = my < 0 || my >= h_use;
        if (!out_x && !out_y) return map_cell(mx, my);
        if (!edge_fill) return -1;
        const int v = beyond(mx, my, out_x, out_y);
        // (padding no filler continues over: as the map has it)
        return v < 0 && mx >= 0 && my >= 0 && mx < w_mt && my < h_mt ? map_cell(mx, my) : v;
    }
    int beyond(int mx, int my, bool out_x, bool out_y) const {
        int fx = out_x ? fill_x[mx >= w_use] : -1;
        int fy = out_y ? fill_y[my >= h_use] : -1;
        // A side that is not uniform still continues, row by row (column by
        // column), where its edge cell is the side's plain filler (round 11,
        // the cave of room 418: the void filler, dark grey, fills most of the
        // right edge column but the sand path reaches it, so the side was not
        // uniform and the margin beyond the map was a black bar next to the
        // grey void).
        // And an edge cell that is one solid colour (four quadrants of one
        // opaque single-colour tile: sky, void) continues by itself whatever
        // the rest of the side draws (round 11, the snow mountain, rooms
        // 188/189: the sky layer's bottom row is mostly cliff, but where it is
        // sky the sky ended 8 px below the native picture, a black block).
        if (out_x && !out_y && fx < 0) {
            const int side = mx >= w_use;
            const int edge = map_cell(side ? w_use - 1 : 0, my);
            if (plain_x[side] >= 0 && same_look(edge, plain_x[side])) fx = plain_x[side];
            else if (solid_x && solid_cell(edge)) fx = edge;
        }
        if (out_y && !out_x && fy < 0) {
            const int side = my >= h_use;
            const int edge = map_cell(mx, side ? h_use - 1 : 0);
            if (plain_y[side] >= 0 && same_look(edge, plain_y[side])) fy = plain_y[side];
            else if (solid_y && solid_cell(edge)) fy = edge;
        }
        // Beyond a corner: a uniform side continues itself past the other
        // side's end as well (its corner cell is its own filler), so one
        // uniform side is enough (round 11, the snow mountain, rooms 188/189:
        // the sky layer's right column is uniform, its bottom row is not; the
        // corner below-right was the black backdrop). Two uniform sides that
        // draw differently stay ambiguous.
        if (out_x && out_y) {
            if (fx >= 0 && fy >= 0) return same_look(fx, fy) ? fx : -1;
            return fx >= 0 ? fx : fy;
        }
        return out_x ? fx : fy;
    }
    // Tilemap entry of quadrant `quad` (0..3 = TL, TR, BL, BR) of cell value
    // v â€” sub_08010C48 decode.
    std::uint16_t decode(int v, unsigned quad) const {
        const unsigned set = (unsigned(v) >> 6) & 0xF, rec_index = unsigned(v) & 0x3F;
        if (set > 11) return 0;
        const std::uint32_t rec = table + set * 0x200 + rec_index * 8;
        const unsigned flip = (unsigned(v) >> 14) & 3; // bit0 H, bit1 V
        const int mode = flip == 3 ? 0 : flip == 1 ? 1 : flip == 2 ? 2 : 3;
        const unsigned q = g_quad[mode][quad];
        if (!(m.u32(rec) & (0x10000u << q))) return 0;
        const unsigned b = m.u8(rec + 4 + q);
        const unsigned hf = (flip & 1) ^ ((b >> 6) & 1);
        const unsigned vf = ((flip >> 1) & 1) ^ ((b >> 7) & 1);
        return static_cast<std::uint16_t>(((unsigned(v) & 0x3C0) + (b & 0x3F)) | (hf << 10) |
                                          (vf << 11) | (((unsigned(v) >> 10) & 0xF) << 12));
    }
    // Cell v draws one tile in all four quadrants and that tile is one opaque
    // colour (every pixel the same non-zero index; 4bpp, this layer's BGCNT).
    bool solid_cell(int v) const {
        if (v < 0 || !m.vram || !m.io) return false;
        const std::uint16_t e = decode(v, 0);
        for (unsigned q = 1; q < 4; ++q) if ((decode(v, q) & 0xF3FF) != (e & 0xF3FF)) return false;
        const unsigned cnt = m.io16(0x08 + 2 * (index + 1));
        if (cnt & 0x80) return false;
        const std::uint32_t at = ((cnt >> 2) & 3) * 0x4000u + (e & 0x3FFu) * 32u;
        if (at + 32 > 0x10000) return false;
        const unsigned first = m.vram[at] & 0x0F;
        if (!first) return false;
        for (std::uint32_t i = 0; i < 32; ++i)
            if ((m.vram[at + i] & 0x0F) != first || (m.vram[at + i] >> 4) != first) return false;
        return true;
    }
    // Two cells draw the same 2x2 tiles (e.g. the empty record 0 with
    // different palette bits draws tile 0 either way).
    bool same_look(int a, int b) const {
        if (a == b) return true;
        for (unsigned q = 0; q < 4; ++q) if (decode(a, q) != decode(b, q)) return false;
        return true;
    }
    // Screen-fixed continuation (margin authoring only, see
    // enable_screen_continuation): per axis, beyond a non-uniform map edge
    // the layer's own tiles are mirrored about that edge.
    bool mirror_x = false, mirror_y = false;
    // Picture room (margin authoring only, see enable_picture): source
    // windows of tile columns that continue the map beyond its sides.
    const PictureRecipe* picture = nullptr;
    // (round 28) the sunflower field's own continuations (enable_sunflower):
    // mirror_cols > 0 reflects the tile columns [0, mirror_cols) about both
    // of their edges, mirror_left reflects columns left of 0.
    int mirror_cols = 0;
    bool mirror_left = false;
    // Tilemap entry for world tile (tx, ty). Returns false outside the room.
    bool entry(int tx, int ty, std::uint16_t* out) const {
        std::uint16_t flip = 0;
        if (mirror_cols > 0 && mirror_index(&tx, mirror_cols)) flip = 0x400;
        if (mirror_left && tx < 0) { tx = -1 - tx; flip = 0x400; }
        bool from_picture = false;
        if (picture && !loop_x) {
            const auto& p = *picture;
            const int w = p.right_edge > 0 ? std::min(p.right_edge, w_mt * 2) : w_mt * 2;
            if (p.mirror) {
                // (round 38) reflected about the map's side edge, confined to
                // each row's band (ping-pong inside it), donors for unique
                // tiles (mother3_intro_view.h, PictureRecipe).
                if (tx < 0 || tx >= w) {
                    int nl = w, nr = w;
                    for (int i = 0; i < p.band_count; ++i) {
                        const auto& b = p.bands[i];
                        if (ty < b.row0 || ty > b.row1) continue;
                        if (b.n_left > 0) nl = std::min(nl, b.n_left);
                        if (b.n_right > 0) nr = std::min(nr, b.n_right);
                    }
                    const bool left = tx < 0;
                    const int n = left ? nl : nr;
                    const int k = left ? -1 - tx : tx - w;
                    const int i = k % (2 * n);
                    const bool reflected = i < n;
                    const int off = reflected ? i : 2 * n - 1 - i;
                    tx = left ? off : w - 1 - off;
                    if (reflected) flip ^= 0x400;
                    for (int d = 0; d < p.donor_count; ++d) {
                        const auto& dn = p.donors[d];
                        if (dn.col != tx || dn.row != ty) continue;
                        tx = dn.src_col; ty = dn.src_row;
                        if (dn.flip) flip ^= 0x400;
                        break;
                    }
                    from_picture = true;
                }
            } else if (tx >= w) {
                if (p.right1 < p.right0) return false;
                tx = p.right0 + (tx - w) % (p.right1 - p.right0 + 1);
            } else if (tx < 0) {
                if (p.left1 < p.left0) return false;
                tx = p.left1 - (-1 - tx) % (p.left1 - p.left0 + 1);
            }
        }
        if (mirror_x && ((tx < 0 && fill_x[0] < 0) || (tx >= w_mt * 2 && fill_x[1] < 0)))
            flip |= mirror_index(&tx, w_mt * 2) ? 0x400 : 0;
        if (mirror_y && ((ty < 0 && fill_y[0] < 0) || (ty >= h_mt * 2 && fill_y[1] < 0)))
            flip |= mirror_index(&ty, h_mt * 2) ? 0x800 : 0;
        int v = cell(floor_div(tx, 2), floor_div(ty, 2));
        if (from_picture) {
            // A cell the scene's map animation changed: its original value.
            const auto& p = *picture;
            for (int i = 0; i < p.restore_count; ++i) {
                const auto& r = p.restore[i];
                if (r.cx == floor_div(tx, 2) && r.cy == floor_div(ty, 2) && (v == r.burnt || v == r.original)) {
                    v = r.original;
                    break;
                }
            }
        }
        if (v < 0) return false;
        *out = static_cast<std::uint16_t>(decode(v, unsigned(wrap(ty, 2) * 2 + wrap(tx, 2))) ^ flip);
        return true;
    }
    // Tile index reflected about the edges of [0, n) (-1 -> 0, -2 -> 1,
    // n -> n-1, ...). Returns true when the result is a reflection (odd
    // number of mirrors), i.e. the tile must be drawn flipped on that axis.
    static bool mirror_index(int* i, int n) {
        const int k = wrap(*i, 2 * n);
        *i = k < n ? k : 2 * n - 1 - k;
        return k >= n;
    }
    // Host presentation only, for the margin tables (never for the camera
    // lock): beyond a non-looping map edge whose every cell draws the same
    // metatile (the room's filler, e.g. the dark grey around Flint's house),
    // continue that metatile instead of leaving the backdrop. Rooms smaller
    // than the view (house/upstairs at 32:9 or zoom-out) then show their own
    // filler up to the screen edge instead of a black bar with a seam. An edge
    // with any other content (paths, walls, scenery) is not extended.
    // How much of the map holds anything: the last column (row) with a defined
    // cell, rounded up to a map block (16 cells). Cells of a set past the
    // room's twelve (0x0300) draw nothing. Room 418, the cave: a 64x64 map
    // whose grey void (BG3) fills the first 32x32 cells; the margins ended in
    // a black bar where the padding starts.
    void used_extent(int* w, int* h) const {
        auto defined = [&](int mx, int my) { return ((unsigned(map_cell(mx, my)) >> 6) & 0xF) <= 11; };
        auto column = [&](int mx) { for (int my = 0; my < h_mt; ++my) if (defined(mx, my)) return true; return false; };
        auto row = [&](int my) { for (int mx = 0; mx < w_mt; ++mx) if (defined(mx, my)) return true; return false; };
        int x = w_mt, y = h_mt;
        while (x > 0 && !column(x - 1)) --x;
        while (y > 0 && !row(y - 1)) --y;
        *w = std::max(*w, (x + 15) / 16 * 16);
        *h = std::max(*h, (y + 15) / 16 * 16);
    }
    void enable_edge_fill() {
        edge_fill = true;
        auto uniform = [&](bool column, int at) -> int {
            const int n = column ? h_use : w_use;
            const int first = column ? map_cell(at, 0) : map_cell(0, at);
            for (int i = 1; i < n; ++i) {
                const int v = column ? map_cell(at, i) : map_cell(i, at);
                if (!same_look(v, first)) return -1;
            }
            return first;
        };
        if (!loop_x) { fill_x[0] = uniform(true, 0); fill_x[1] = uniform(true, w_use - 1); }
        if (!loop_y) { fill_y[0] = uniform(false, 0); fill_y[1] = uniform(false, h_use - 1); }
        auto plain = [&](bool column, int at) -> int {
            const int n = column ? h_use : w_use;
            std::array<int, 128> v{};
            if (n <= 0 || n > 128) return -1;
            for (int i = 0; i < n; ++i) v[std::size_t(i)] = column ? map_cell(at, i) : map_cell(i, at);
            std::sort(v.begin(), v.begin() + n);
            int best = -1, best_n = 0;
            for (int i = 0, run = 1; i < n; ++i, ++run) {
                if (i + 1 < n && v[std::size_t(i + 1)] == v[std::size_t(i)]) continue;
                if (run > best_n) { best_n = run; best = v[std::size_t(i)]; }
                run = 0;
            }
            if (best < 0 || best_n * 10 < n * 6) return -1;
            const std::uint16_t t0 = decode(best, 0);
            for (unsigned q = 1; q < 4; ++q) if (decode(best, q) != t0) return -1;
            return best;
        };
        if (!loop_x) { plain_x[0] = plain(true, 0); plain_x[1] = plain(true, w_use - 1); }
        if (!loop_y) { plain_y[0] = plain(false, 0); plain_y[1] = plain(false, h_use - 1); }
    }
    // Host presentation only, for the margin tables of a layer that is NOT
    // the camera layer (never for the camera lock). Scroll type per axis,
    // bg_flags of the layer (gGame+0x1C+4i): byte 0 bits 6-7 = horizontal,
    // byte 1 bits 0-1 = vertical, as sub_08017F90 passes them to
    // sub_0801856C: 0 = follows the camera move 1:1 (+ autoscroll), 1 = does
    // not follow it at all (the move is 0: fixed to the SCREEN on that axis),
    // 2 = parallax (move * signed byte 2/3 >> 4 + autoscroll), 3 = callback
    // (handled as looping, see load()).
    // On a screen-fixed axis the native picture always shows the same part of
    // the map (measured, the smoke of the burning house, rooms 341/340: BG1,
    // map 512x256, bg_flags c1 01 f6 00 = H callback/looping, V type 1; its
    // posY and VOFS stay 0 while the camera walks y 5..31, and its posX moves
    // +10/16 px per frame plus 14/16 of the camera's move). Its map rows
    // beyond the edge are therefore never authored content for any camera:
    // the top margin above native row 0 showed nothing, so every smoke cloud
    // touching the top of the screen ended in a straight cut (user bug S5a).
    // Such an edge (unless it is a uniform filler, enable_edge_fill) is
    // continued by mirroring the layer's own tiles about it: row -1 = row 0
    // flipped, -2 = row 1 flipped, ... The continuation is seamless at the
    // native edge by construction. A periodic wrap (the map's opposite edge,
    // rows 231..255 above row 0) was tried and rejected: on this map it meets
    // row 0 with straight horizontal cuts. Axes that follow the camera
    // (types 0/2) or loop (3) are unchanged.
    void enable_screen_continuation() {
        mirror_x = !loop_x && (m.u8(kGame + 0x1C + 4 * index) >> 6) == 1;
        mirror_y = !loop_y && (m.u8(kGame + 0x1C + 4 * index + 1) & 3) == 1;
    }
    // Host presentation only, for the margin tables of a layer whose lines
    // are shifted by a per-line scroll table (LineScroll): a wave pushes the
    // margin columns up to its amplitude beyond what the camera clamp keeps
    // inside the room (measured: room 1, camera x 80, the left margin starts
    // at world x 8 and the fade-in wave reaches 64 px). Beyond a non-uniform
    // horizontal map edge the layer's own tiles are mirrored about it (as for
    // a screen-fixed axis), so the wave folds back at the room edge instead
    // of showing the backdrop between its crests.
    void enable_line_scroll_mirror() {
        if (!loop_x) mirror_x = true;
    }
    // Host presentation only, for the margin tables (never for the camera
    // lock): a known 256-px-wide cutscene picture (mother3_intro_view.cpp,
    // "Picture rooms") continues beyond its left/right map edges from its
    // authored source windows instead of leaving the backdrop.
    void enable_picture(int room) {
        picture = picture_room_recipe(room, index + 1, w_mt, h_mt);
    }
};

// ---- Line scroll ---------------------------------------------------------------
// The game's per-line register tables (decomp): sub_08005900 (and
// sub_08005364) copy one of seven ARM HBlank routines (0x100 bytes, ROM
// 0x0803D0E4..0x0803D474) to IWRAM 0x03004B14, which is gIntrHandlers.hblank
// (0x020051F0 + 4); the THUMB handler sub_080054A0 reads the same tables. At
// the HBlank of line v (VCOUNT <= 157) the HOFS routines write
//   WIN0H   <- 0x030040F0[v]                    if 0x03004AF0 != 0 (sub_0803D474)
//   BGnHOFS <- (0x03004370 + 0x140*(n-1))[v]    if 0x03004AF4 + 2*(n-1) != 0, n = 1..3
// (sub_0803D1B4 / sub_080054A0 also BG1-3 VOFS from 0x03004730.. under
// 0x03004AFA..0x03004AFE, sub_080054A0 WIN1H from 0x03004230 under 0x03004AF2,
// sub_0803D32C only BG3 HOFS), so native line v+1 shows entry v, line 159
// repeats line 158 and line 0 keeps the register the frame starts with. The
// VBlank handler (sub_08005D54) copies the tables from EWRAM before line 0,
// so at the frame-start hook they hold this frame's lines.
// Measured on the flashback wave of slot5 (room 18 -> room 1): sub_08018F9C
// fills them with layer state +8 (the HOFS the game writes without the
// effect) + (sin(phase + 8 i) * amp) / 256 for BG2 and BG3: an exact period of
// 32 lines, amp 0 -> 63 over the fade-out (gGame.mode 7) and 64 -> 0 over the
// fade-in (mode 6), phase moving every frame.
constexpr std::uint32_t kIntrHblank = 0x020051F0 + 4;
constexpr std::uint32_t kHblankArm = 0x03004B14;      // IWRAM copy (sub_08005900 / sub_08005364)
constexpr std::uint32_t kHblankArmSource = 0x0803D474;  // WIN0H + BG1-3 HOFS (flags)
constexpr std::uint32_t kHblankArmHofs = 0x0803D2A4;    // BG1-3 HOFS (flags): the slot5 wave
constexpr std::uint32_t kHblankArmHofsVofs = 0x0803D1B4;  // BG1-3 HOFS + VOFS (flags)
constexpr std::uint32_t kHblankArmBg3 = 0x0803D32C;     // BG3 HOFS, unconditional
constexpr std::uint32_t kHblankThumb = 0x080054A1;    // sub_080054A0
constexpr std::uint32_t kNullsub60 = 0x08005845;      // the parked HBlank handler
constexpr std::uint32_t kHblankParked = 0x03004B0A;   // u16: parked, restore at VCount 0xB4
constexpr std::uint32_t kLineFlags = 0x03004AF0;      // u16 WIN0H, WIN1H, BG1-3 HOFS, BG1-3 VOFS
constexpr std::uint32_t kHofsTables = 0x03004370;     // 3 x 160 u16, 0x140 apart

bool line_scroll_enabled() {
    static const int on = [] {
        const char* e = std::getenv("MOTHER3_WS_LINE_SCROLL");
        return e && *e == '0' ? 0 : 1;
    }();
    return on != 0;
}

int hofs_delta(int now, int then) { return ((now - then) % 512 + 512 + 256) % 512 - 256; }

// ---- Hinawa's grave: scenery right of the map (round 23) ------------------------
// The user (round 23, slot 4).
// The grave's map is 256 x 512 px (16 x 32 cells on BG1-3: BG1 the near hill,
// BG2 the far hill with the grave and the sunflowers, BG3 sky and sea), so the
// output had nothing to show beside it. The room is declared 512 px wide
// (measure_room): the camera clamp then keeps the native picture at the left of
// the output and the margin right of the map is drawn from this table, per
// layer and 8x8 tile: the map's own column mirrored at x 256 (H flip toggled,
// read live every frame, so the cutscene variants of the sky and every palette
// change follow), nothing, or a tile authored for this extension (the far
// hill's bush band and sunflower field over the mirrored grave, the mirrored
// cliff and path cleared to meadow; drawn with the room's own palette banks
// through gba::kWsTilemapHostTile). Authoring: (dev notes),
// author3.py and encode.py, from the room's own pixels (flower heads copied
// from its sunflower cluster). The map is recognised by its BG2 cells (the
// same in rooms 193 and 194). MOTHER3_WS_GRAVE=0: off (pillarboxed as before).
#include "mother3_grave_ext_data.inc"
bool grave_enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_GRAVE"); return !(e && *e == '0'); }();
    return on;
}

// ---- Ropeway ride (room 67): forest below the slope, cable never ends (round 26) ----
// (the user, slot 4) BG3 is the sky (the camera
// layer), BG2 the cable (one diagonal y = x across its 512x512 map, fixed to
// the native picture: its end is the picture's bottom-right corner, which the
// output uncovers as the camera clamp moves the picture), BG1 the tree slope
// (one band of trees over maroon ground, period (14,12) tiles, parallax ~5x
// the sky; below its 2-tile staircase the layer is see-through, so the margins
// showed the band's cut end, maroon steps and sky pieces). This table:
//  - BG2 beyond the map takes the map tile one diagonal step back inside;
//  - BG1 is the band repeated along its period for ever (reference columns
//    16..29: sky above kRopeTop, the map's trees, maroon below kRopeBot), in
//    copies shifted by k*(-3,7) tiles (copy 0 the map's own band, lower copies
//    in front: pixel-exact with the map wherever the game shows BG1); a partly
//    see-through tree over the copy behind it is a composited host tile.
// BG1's native rows take the same table (rows 124-159, under the box on the
// GBA, are uncovered by the widened layout). Analysis and model:
// (dev notes) MOTHER3_WS_ROPEWAY=0: off (as before).
bool ropeway_enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_ROPEWAY"); return !(e && *e == '0'); }();
    return on;
}
constexpr std::uint16_t kRopewayRoom = 67;
// ---- Below the map: the streamer's clamp (round 38, user slot 8) ----
// (the user) Room 256 (New Pork City, before the chapter-8
// card): the script pans the camera to y 154, below the camera bound (96) of
// its 512x256 map. The game's tile streamer clamps the metatile row at the
// map's last one, so the native rows below world y 256 show map row 15 again
// (measured at film f2400: VRAM tile rows 30,31,30,31,... on BG2 and BG3, 0
// mismatches in 30 columns). The margins had no map there (black corners
// under the picture), and from camera y 136 the lock's true origin compared
// under 3/4 of its probes: the frame failed tile-mismatch and the whole output
// was pillarboxed through the exit wipe up to the card. In this room the
// layers repeat their last row below the map, in the lock (every probe is
// compared, 0/651 mismatched) and in the margins. Only room 256 (the clamp is
// probably engine-wide, but a shared rule changes lock outcomes near every map
// bottom: a whole-game sweep first). MOTHER3_WS_CLAMP_BOTTOM=0: off.
constexpr std::uint16_t kClampBottomRooms[] = {256};
constexpr unsigned kPaddedVoidRoom = 418;   // the void drawn past its layer's end (round 44, Layer::used_extent)
constexpr unsigned kUnmapDropRoom = 261;   // the limo takeoff (pass 2b, round 38)
bool sea_waves(const ViewMemory& m) {   // room 447 (Layer::waves447); MOTHER3_WS_SEA_WAVES=0: the flat band
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SEA_WAVES"); return !(e && *e == '0'); }();
    return on && m.u16(0x0200C3AC) == 447;
}
bool clamp_bottom_room(const ViewMemory& m) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_CLAMP_BOTTOM"); return !(e && *e == '0'); }();
    if (!on) return false;
    const unsigned room = m.u16(0x0200C3AC);
    for (const auto r : kClampBottomRooms) if (room == r) return true;
    return false;
}
// Every tile the native 240x160 screen shows of BG `bg` draws nothing (4bpp,
// all 32 bytes zero), read through its BGCNT/HOFS/VOFS (round 38, see the
// limo takeoff of room 261 in pass 2b).
bool native_layer_empty(const ViewMemory& m, int bg) {
    if (!m.vram || !m.io) return false;
    const unsigned cnt = m.io16(0x08 + 2 * bg);
    if (cnt & 0x80) return false;
    const unsigned hofs = m.io16(0x10 + 4 * bg) & 0x1FF, vofs = m.io16(0x12 + 4 * bg) & 0x1FF;
    const unsigned size = (cnt >> 14) & 3;
    const unsigned wmask = size & 1 ? 63 : 31, hmask = size & 2 ? 63 : 31;
    const std::uint32_t screen = ((cnt >> 8) & 31) * 0x800u, chars = ((cnt >> 2) & 3) * 0x4000u;
    for (unsigned ty = 0; ty <= 20; ++ty) for (unsigned tx = 0; tx <= 30; ++tx) {
        const unsigned col = ((hofs >> 3) + tx) & wmask, row = ((vofs >> 3) + ty) & hmask;
        const unsigned block = (col >> 5) + (row >> 5) * (wmask == 63 ? 2 : 1);
        const std::uint32_t at = screen + block * 0x800u + ((row & 31) * 32 + (col & 31)) * 2;
        if (at + 2 > 0x10000) return false;
        const unsigned e = m.vram[at] | (m.vram[at + 1] << 8);
        const std::uint32_t tile = chars + (e & 0x3FFu) * 32u;
        if (tile + 32 > 0x10000) return false;
        for (std::uint32_t k = 0; k < 32; ++k) if (m.vram[tile + k]) return false;
    }
    return true;
}
constexpr std::uint32_t kRopeBg1Hash = 0x684809E2u, kRopeBg2Hash = 0xCEFC4CF4u;  // FNV-1a of the 32x32-cell maps
constexpr int kRopeC0 = 16, kRopeTx = 14, kRopeTy = 12, kRopeSx = -3, kRopeSy = 7, kRopeCopies = 16;
constexpr std::uint8_t kRopeTop[14] = {36, 36, 38, 38, 38, 40, 41, 43, 43, 43, 45, 46, 46, 48};
constexpr std::uint8_t kRopeBot[14] = {43, 45, 45, 48, 48, 48, 50, 50, 50, 53, 53, 53, 55, 55};
constexpr std::uint16_t kRopeMaroon = 0x42E0;
// ---- Thunder Tower pan (room 208): BG2 beyond its picture (round 27) ----
// (the user, slot 3, image 16)
// Chapter 5 opens on a 256 x 512 painted picture (BG2: forest, ridges, river,
// cliffs, two rail bridges and the station, every tile unique; BG3 the sky)
// that the camera pans down at x 0, so the margins are world x -64..0 and
// 240..320 for the whole scene. The picture-room recipe repeated a 32-px window
// of that unique art (a hard seam every 32 px) and cut the station at x 240
// with copied cliff beside it. This table, per BG2 8x8 tile of world columns
// -8..-1 and 30..39: the station and the rail below tile row 56 are the map
// mirrored about x 240 (the station whole, the rail going on over its bridge;
// read live, palette changes follow); above, tiles synthesised from the
// picture's own pixels (image quilting with seam cuts, sources in the same
// rows, landmarks left out: tower, station, bridges, waterfall), drawn with the
// picture's own palette banks through gba::kWsTilemapHostTile. Authoring:
// (dev notes) (src.py, synth.py seed 14, encode.py). Recognised by
// the room and its BG2 cells. MOTHER3_WS_TOWER=0: off (the recipe as before).
#include "mother3_tower_ext_data.inc"
bool tower_enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_TOWER"); return !(e && *e == '0'); }();
    return on;
}
constexpr std::uint16_t kTowerRoom = 208;
constexpr std::uint32_t kTowerBg2MaskedHash = 0x6116C9BFu;   // kTowerBg2Hash's map with the lit band's cells zeroed
// (round 27b) the tower has a host tile bank of its own (tower_host_tiles; the
// glue points the PPU at it while the tower's table is on): its numbers start
// at 0, so the grave and the ropeway's room does not limit it.
constexpr int kTowerHostBase = 0;
// kTowerNatEntry rows with any replaced native tile (whole rows go through native_stale)
bool tower_nat_row(int ty) {
    static const auto rows = [] {
        std::array<bool, 64> r{};
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 30; ++x) r[std::size_t(y)] = r[std::size_t(y)] || kTowerNatEntry[y][x] != 0;
        return r;
    }();
    return ty >= 0 && ty < 64 && rows[std::size_t(ty)];
}
// ---- The sunflower field's sky (rooms 68/69, chapter 6): beyond its picture (round 28) ----
// (the user, slots 7/9)
// BG3's sky is one 256-px picture (map columns 0..31, tiles 0x240.. in order,
// fixed to the screen on x, HOFS -3/-4); the game has nothing wider. The table
// below gives, per BG3 8x8 tile of world columns -12..41 and rows -6..7 (art
// rows -48..63), a host tile drawn with the sky's palette bank 2 (fades and the
// chapter title's colour cycle follow): left of the native picture and above
// it, the user's reference picture (a wider screenshot of this scene, aligned
// at scale 2.18, quantised to the sky's colours); right of it, the right cloud
// continued with the picture's own columns 96.. (the big cloud's right slope);
// 0 = the map's own tile. Authoring: (dev notes)
// MOTHER3_WS_SKY=0: off (the mirror continuation of place()).
#include "mother3_sky_ext_data.inc"
bool sky_enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SKY"); return !(e && *e == '0'); }();
    return on;
}
// ---- The airship over the balloon (room 429, chapter 7): its top (round 28) ----
// (the user, slot 6) The ship is BG1's room map: metatile rows 0..3 (64 px)
// x tile columns 25..58, palette bank 10, tiles 0x1C0..0x2FE, the hull's
// underside only (the room's other tiles of that range are the hatch's
// animation frames and the windows' lights). Row 0 cuts the hull straight;
// above it the margins showed the edge fill of its one-colour cells (solid_y:
// BG1 has its own camera while the ship descends), grey and white columns
// with sky between them, ending in a straight line. kShipEntry gives, per BG1
// 8x8 tile of world rows -4..-1 and columns 24..59, a host tile in bank 10
// (fades follow): the hull continued from row 0 and closed by a dome 30 px
// above it (each side a half ellipse with the edge's own slope at row 0, the
// game's edge profile, the hatch shaft capped, the seams bent to the apex, the
// right highlight along the edge); 0 = sky. Recognised by the room and the
// FNV-1a of BG1's metatile row 0. Authoring: (dev notes)
// gen_ship.py. MOTHER3_WS_AIRSHIP=0: off (the edge fill as before).
#include "mother3_airship_ext_data.inc"
bool ship_enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_AIRSHIP"); return !(e && *e == '0'); }();
    return on;
}
constexpr std::uint16_t kShipRoom = 429;
bool ship_map(const ViewMemory& m) {
    const unsigned b0 = m.u8(kGame + 0x1C);
    if ((b0 & 7) != 2 || ((b0 >> 3) & 7) != 1) return false;   // BG1 48 x 32 cells
    const std::uint32_t map = m.u32(kGame + 0x5C);
    const std::uint8_t* p = map ? m.bytes(map, 48 * 2) : nullptr;
    if (!p) return false;
    std::uint32_t h = 0x811C9DC5u;
    for (int i = 0; i < 48 * 2; ++i) { h ^= p[i]; h *= 0x01000193u; }
    return h == kShipBg1Row0Hash;
}
// The host tile bank: the grave's authored tiles, then the ropeway composites.
alignas(4) std::uint8_t g_host_bank[(kGraveHostTileCount + FieldView::kRopeHostMax) * 32];
bool g_host_bank_ready = false;
} // namespace

const std::uint8_t* FieldView::host_tiles(std::uint32_t* count) {
    if (!g_host_bank_ready) {
        std::memcpy(g_host_bank, kGraveHostTiles, sizeof kGraveHostTiles);
        g_host_bank_ready = true;
    }
    if (count) *count = std::uint32_t(kGraveHostTileCount + kRopeHostMax);
    return g_host_bank;
}
const std::uint8_t* FieldView::sky_host_tiles(std::uint32_t* count) {
    if (count) *count = kSkyHostTileCount;
    return kSkyHostTiles;
}
const std::uint8_t* FieldView::ship_host_tiles(std::uint32_t* count) {
    if (count) *count = kShipHostTileCount;
    return kShipHostTiles;
}

// (round 28, slot 6; the user) The airship is BG1 with its own camera. On the frame the
// script places it (film f4278/4279: BG1 leaves the camera layer's state for
// mt 13,4, base_y 68) its hatch is at native row -5, under the 16-row
// letterbox: the GBA shows the hull ~40 frames later, coming out of the bar.
// With the bar at the output's top, the rows above the picture showed the
// hull's lowest 8 rows and the ladder at once. While the hatch is above
// native row 0, BG1's rows above the picture are drawn lifted by ship_off_ px
// (glue line_scroll_xy; ObjectView lifts the ladder, sprite 0x1DC, with it).
// On the first frame the hatch sits just above the first output row that
// shows the world (top_cover_: the HUD's top bar). The lift shrinks in
// proportion to the hatch's own way to row 0, so the hull comes out of the
// edge on the ship's own descent (it stops when the ship stops) and meets its
// place before the native picture draws it. MOTHER3_WS_AIRSHIP_ENTRY=0: off.
void FieldView::ship_entry() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_AIRSHIP_ENTRY"); return !(e && *e == '0'); }();
    const bool own = on && ship_ && main_bg_ >= 1 && main_bg_ <= 3 && layers_[1].active && layers_[main_bg_].active &&
                     layers_[1].base_y != layers_[main_bg_].base_y;
    if (!own) { ship_own_ = false; ship_off_ = 0; ship_off0_ = 0; ship_hb0_ = 0; ship_hidden_ = false; return; }
    const int hb = kShipHatchBottom - layers_[1].base_y;   // the hatch's lowest row, native-relative
    const int first = top_cover_ - top_;                   // first native-relative row the output shows
    auto anchor = [&] {
        ship_hb0_ = hb;
        ship_off0_ = hb >= first && hb < 0 ? hb - first + 1 : 0;
        if (ship_off0_ > 0)
            std::fprintf(stderr, "[mother3:view] airship enters: hatch row %d, lifted %d px (cover %d)\n", hb, ship_off0_,
                         top_cover_);
    };
    // placed; or the frame after, when VOFS caught up with the state (f4278
    // hatch row -1, f4279 row -5): anchored again
    if (!ship_own_) { ship_own_ = true; anchor(); }
    else if (ship_off0_ > 0 && hb < ship_hb0_) anchor();
    ship_off_ = ship_off0_ > 0 && hb < 0 && ship_hb0_ < 0 ? std::clamp(ship_off0_ * hb / ship_hb0_, 0, ship_off0_) : 0;
    // (round 29) the hatch still under the top bar: no hull row shown yet
    ship_hidden_ = ship_off_ > 0 && hb - ship_off_ < first;
    if (hb >= 0) ship_off0_ = 0;
}
// (round 38, user slot 7) Room 228, chapter 8's first scene (event line 3,
// script 0x092849B4..): the limousine is BG1 (layer 0, its 48x32 map holds
// nothing else) with its own camera. The script parks it 144 px right of the
// camera layer, its nose at native x -7, while the room fades in and through
// two waits (96 and 128 frames, pc 0x092849DC / 0x092849F4); then it drives
// in at 1.6 px a frame (CMD 0x4D, first step on the frame after pc 0x09284A50
// starts, steps 2,2,1,2,1). The left margin showed it parked there for ~280
// frames. Now BG1's left margin is drawn shifted left by the way it still has
// to drive at that pace: n frames before its first step it is 8n/5 px back
// (n = the 128-frame wait's counter, gGame+0x947A, + 2; 1 on the move's first
// frame; the guest's first step shows a frame after its layer state moves:
// the nose's right end at output x 59, 61, 62, then the guest's 64, 66, 67),
// clamped to the margin's width (all of it beyond the output's left
// edge: the map's last 7 columns are see-through). It comes out of the edge
// ~42 frames before the guest moves it and joins its own steps without a
// jump; the native picture never shows it before. Its tyres (cells (10,18),
// (11,18), (20,18), (21,18) = 0x2E43/44/83/84) are written by animation slots
// 0/1 six frames after the move starts: until then the margins draw the
// moving limo's tyre cells on the parked one (natively never seen without
// them). MOTHER3_WS_LIMO_DRIVE_IN=0: off.
void FieldView::limo_drive() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_LIMO_DRIVE_IN"); return !(e && *e == '0'); }();
    limo_dx_ = 0;
    limo_tyres_ = false;
    if (!on || !layers_[1].active || memory_.u16(0x0200C3AC) != 228 || memory_.u16(kGame + 0x845C) != 3) return;
    const std::uint32_t pc = memory_.u32(kGame + 0x84BC);
    if (pc < 0x09284980u || pc > 0x09284A50u) return;
    Layer l{memory_};
    if (!l.load(0) || l.w_mt != 48 || l.h_mt < 19) return;
    const int cell = l.map_cell(20, 18);
    if (cell != 0x2E81 && cell != 0x2E83) return;
    limo_tyres_ = cell == 0x2E81;
    const int ox = (memory_.s16(kLayerState + 4) >> 4) - (memory_.s16(kLayerState + 0x38 + 4) >> 4);
    if (ox != 144) return;
    int n = 0;
    if (pc < 0x092849F4u) n = 1000;
    else if (pc == 0x092849F4u) n = int(memory_.u16(kGame + 0x947A)) + 2;
    else if (pc == 0x09284A50u) n = 1;
    limo_dx_ = std::clamp(8 * n / 5, 0, left_);
}
const std::uint8_t* FieldView::tower_host_tiles(std::uint32_t* count) {
    if (count) *count = std::uint32_t(kTowerHostTileCount);
    return kTowerHostTiles;
}
static_assert(kGraveHostTileCount + FieldView::kRopeHostMax <= 1024, "host tile numbers are 10 bits");
static_assert(kTowerHostTileCount <= 1024, "host tile numbers are 10 bits");

bool FieldView::tower_ext(const ViewMemory& m) {
    if (!tower_enabled() || m.u16(0x0200C3AC) != kTowerRoom) return false;
    const unsigned b0 = m.u8(kGame + 0x1C + 4);
    if ((b0 & 7) != 0 || ((b0 >> 3) & 7) != 1) return false;   // BG2 16 x 32 cells
    const std::uint32_t map = m.u32(kGame + 0x5C + 4);
    const std::uint8_t* p = map ? m.bytes(map, 16 * 32 * 2) : nullptr;
    if (!p) return false;
    // (round 27b) the six cells of the tower's lit band (columns 9-11, rows
    // 17-18) animate until frame ~500 of the pan: hashed as zeros, or the
    // margins switched from the old recipe to these mid-pan ("muda sozinho").
    std::uint32_t h = 0x811C9DC5u;
    for (int i = 0; i < 16 * 32 * 2; ++i) {
        const int cell = i / 2, cx = cell % 16, cy = cell / 16;
        const std::uint8_t v = cx >= 9 && cx <= 11 && cy >= 17 && cy <= 18 ? 0 : p[i];
        h ^= v; h *= 0x01000193u;
    }
    return h == kTowerBg2MaskedHash;
}

int FieldView::tower_end_native_row() const {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_TOWER_BOTTOM"); return !(e && *e == '0'); }();
    if (!on || !tower_ || !layers_[2].active) return -1;
    const int r = 512 - layers_[2].base_y;
    return r >= 0 && r < 200 ? r : -1;
}

void FieldView::build_tower() {
    tower_kind_.fill(0);
    Layer l{memory_};
    if (!l.load(1) || l.w_mt != 16 || l.h_mt != 32) return;
    for (int ty = 0; ty < 64; ++ty) {
        for (int c = 0; c < kTowerCols; ++c) {
            const std::size_t i = std::size_t(ty * kTowerCols + c);
            const unsigned k = kTowerKind[ty][c];
            if (k == 1) {
                const int tx = c < 8 ? c - 8 : c + 22, mx = 59 - tx;   // column 30 + k mirrors 29 - k
                if (mx < 0 || mx > 31) continue;
                const std::uint16_t e = l.decode(l.map_cell(mx / 2, ty / 2), unsigned((ty & 1) * 2 + (mx & 1)));
                if (!e) continue;
                tower_kind_[i] = 1;
                tower_entry_[i] = static_cast<std::uint16_t>(e ^ 0x0400);
            } else if (k == 2) {
                const unsigned e = kTowerEntry[ty][c];
                tower_kind_[i] = 2;
                tower_entry_[i] = static_cast<std::uint16_t>((kTowerHostBase + (e & 0x3FFu)) | (e & 0xFC00u));   // + flips
            }
        }
    }
}

bool FieldView::ropeway_ext(const ViewMemory& m) {
    if (!ropeway_enabled() || m.u16(0x0200C3AC) != kRopewayRoom) return false;
    auto hash = [&](int layer, std::uint32_t want) {
        if (m.u8(kGame + 0x1C + 4 * layer) != 0x09) return false;
        const std::uint32_t map = m.u32(kGame + 0x5C + 4 * layer);
        const std::uint8_t* p = map ? m.bytes(map, 32 * 32 * 2) : nullptr;
        if (!p) return false;
        std::uint32_t h = 0x811C9DC5u;
        for (int i = 0; i < 32 * 32 * 2; ++i) { h ^= p[i]; h *= 0x01000193u; }
        return h == want;
    };
    return hash(0, kRopeBg1Hash) && hash(1, kRopeBg2Hash);
}

// ---- Room 29, the pig ship's door (round 51) ----
// (the user) The door is
// the ship's snout: script command 0x43 lifts it over the hull in four steps of
// 8 px, as an animated block of BG1's map, metatiles 6..9 x 20..23. The snout
// climbs out of the block, whose top row (world y 320) cut it straight: the GBA
// has that row above the picture (camera y 336) and under the letterbox. All of
// it is in the game: step s shows step 1's tile rows from its (s - 1)th on, so
// the rows that left the block are the ones the steps before showed there, and
// the arc that closes the outline (four rows, cut in step 1 already) is the
// closed snout's, 4 px higher (its row 324 is step 1's row 320, pixel for
// pixel), in the dark colour the open door's outline has. Outside the outline
// the hull stays (the windows' lower edge in steps 3 and 4). Drawn as host tiles
// above the native picture. MOTHER3_WS_SHIP_DOOR=0: off.
void FieldView::build_snout() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SHIP_DOOR"); return !(e && *e == '0'); }();
    snout_ = 0;
    if (!on || memory_.u16(0x0200C3AC) != 29 || !room_.valid || !layers_[1].active || layers_[1].mode != LayerMode::Room || !memory_.vram) return;
    constexpr int kTop = 40, kLeft = 12;            // the block, in tiles
    constexpr unsigned kFlat = 13, kOutline = 6;    // the hull's colour and the open door's outline (bank 9)
    static constexpr std::uint16_t kSnout[4][4] = {{0x91C8, 0x91DD, 0x91DE, 0x91DF},    // the closed snout's top (the arc)
                                                   {0x92DA, 0x92DB, 0x92DC, 0x92DD},    // step 1's first row
                                                   {0x92FA, 0x92FB, 0x92FC, 0x92FD},    // step 2's
                                                   {0x92E1, 0x92C9, 0x92CA, 0x92CB}};   // step 3's
    Layer l{memory_};
    if (!l.load(0) || l.w_mt != 16 || l.h_mt != 32) return;
    const int c0 = l.map_cell(kLeft / 2, kTop / 2), step = ((c0 - 0x26C0) >> 4) + 1;
    if (c0 < 0x26C0 || step > 4 || (c0 & 15)) return;
    for (int k = 1; k < 4; ++k) if (l.map_cell(kLeft / 2 + k, kTop / 2) != c0 + k) return;
    const std::uint32_t cb = ((memory_.io16(0x0A) >> 2) & 3) * 0x4000u;
    auto nib = [&](std::uint16_t e, int x, int y) -> unsigned {
        if (e & 0x400) x = 7 - x;
        if (e & 0x800) y = 7 - y;
        const std::uint32_t a = cb + (e & 0x3FFu) * 32u + unsigned(y) * 4u + unsigned(x >> 1);
        if (a >= 0x10000u) return 0;
        return (x & 1) ? memory_.vram[a] >> 4 : memory_.vram[a] & 0xF;
    };
    for (int r = 0; r < step; ++r) {
        std::uint16_t hull[4];
        for (int c = 0; c < 4; ++c) {
            const int tx = kLeft + c, ty = kTop - step + r;
            hull[c] = l.decode(l.map_cell(tx / 2, ty / 2), unsigned((ty & 1) * 2 + (tx & 1)));
            if ((hull[c] >> 12) != 9) return;   // one bank per tile
        }
        for (int y = 0; y < 8; ++y) {
            bool inside = false;
            for (int x = 0; x < 32; ++x) {
                unsigned p = kFlat;
                if (r) p = nib(kSnout[r][x >> 3], x & 7, y);
                else if (y >= 4 && nib(kSnout[0][x >> 3], x & 7, y - 4) != kFlat) p = kOutline;
                inside |= p == kOutline;
                if (!inside) p = nib(hull[x >> 3], x & 7, y);
                std::uint8_t& b = g_host_bank[std::size_t(kGraveHostTileCount + r * 4 + (x >> 3)) * 32 + std::size_t(y * 4 + ((x & 7) >> 1))];
                b = std::uint8_t(x & 1 ? (b & 0x0F) | (p << 4) : (b & 0xF0) | p);
            }
        }
        for (int c = 0; c < 4; ++c) snout_entry_[std::size_t(r * 4 + c)] = std::uint16_t((kGraveHostTileCount + r * 4 + c) | 0x9000);
    }
    snout_ = step;
}

void FieldView::build_ropeway() {
    const ViewMemory& m = memory_;
    // The composites are rebuilt on every place(), from this frame's VRAM: the
    // host bank is shared by both FieldViews (view and probe), and only the one
    // placing this frame owns the slots its table references.
    rope_count_ = 0;
    rope_cover_.fill(0);
    Layer l1{m}, l2{m};
    if (!l1.load(0) || !l2.load(1) || !m.vram) return;
    const unsigned cnt1 = m.io16(0x0A);
    if (cnt1 & 0x80) return;
    const std::uint32_t cb = ((cnt1 >> 2) & 3) * 0x4000u;
    auto nib = [&](std::uint16_t e, int x, int y) -> unsigned {
        if (e & 0x400) x = 7 - x;
        if (e & 0x800) y = 7 - y;
        const std::uint32_t a = cb + (e & 0x3FFu) * 32u + unsigned(y) * 4u + unsigned(x >> 1);
        if (a >= 0x10000u) return 0;
        return (x & 1) ? m.vram[a] >> 4 : m.vram[a] & 0xF;
    };
    auto cover = [&](std::uint16_t e) -> int {
        auto& c = rope_cover_[e & 0x3FF];
        if (!c) {
            int n = 0;
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) n += nib(e, x, y) != 0;
            c = std::int8_t(n == 0 ? 1 : n == 64 ? 3 : 2);
        }
        return c;
    };
    // the band along its period for ever, maroon below it, nothing above
    auto band = [&](int tx, int ty) -> int {
        const int n = floor_div(tx - kRopeC0, kRopeTx);
        const int x = tx - n * kRopeTx, y = ty - n * kRopeTy, c = x - kRopeC0;
        if (y < kRopeTop[c]) return 0;
        if (y > kRopeBot[c]) return kRopeMaroon;
        std::uint16_t e;
        return l1.entry(x, y, &e) ? int(e) : 0;
    };
    auto forest = [&](int tx, int ty, std::uint16_t* out, bool* host) -> bool {
        int e[kRopeCopies], top = -1;
        for (int k = 0; k < kRopeCopies; ++k) {
            e[k] = band(tx - k * kRopeSx, ty - k * kRopeSy);
            if (e[k]) top = k;
        }
        std::uint16_t src[3];
        int n = 0;
        for (int k = top; k >= 0 && n < 3; --k) {
            if (!e[k]) continue;
            const int c = cover(std::uint16_t(e[k]));
            if (c == 1) continue;
            src[n++] = std::uint16_t(e[k]);
            if (c == 3) break;
        }
        *host = false;
        if (!n) return false;
        if (n == 1) { *out = src[0]; return true; }
        for (int i = 1; i < n; ++i)
            if ((src[i] >> 12) != (src[0] >> 12)) { *out = src[0]; return true; }   // one bank per tile
        std::uint64_t key = 0;
        for (int i = 0; i < n; ++i) key |= std::uint64_t(src[i]) << (16 * i);
        int idx = -1;
        for (int i = 0; i < rope_count_; ++i)
            if (rope_key_[std::size_t(i)] == key) { idx = i; break; }
        if (idx < 0) {
            if (rope_count_ >= kRopeHostMax) { *out = src[0]; return true; }
            idx = rope_count_++;
            rope_key_[std::size_t(idx)] = key;
            std::uint8_t* t = g_host_bank + std::size_t(kGraveHostTileCount + idx) * 32;
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; x += 2) {
                unsigned p[2] = {0, 0};
                for (int j = 0; j < 2; ++j) for (int i = 0; i < n && !p[j]; ++i) p[j] = nib(src[i], x + j, y);
                t[y * 4 + x / 2] = std::uint8_t(p[0] | (p[1] << 4));
            }
        }
        *out = std::uint16_t((kGraveHostTileCount + idx) | (src[0] & 0xF000));
        *host = true;
        return true;
    };
    for (int bg = 1; bg <= 2; ++bg) {
        if (!layers_[bg].active) continue;
        for (int y = 0; y < table_rows_[bg]; ++y) for (int x = 0; x < table_cols_[bg]; ++x) {
            const int tx = first_col_[bg] + x, ty = first_row_[bg] + y;
            const std::size_t i = std::size_t(y * kColumns + x);
            std::uint16_t e = 0;
            bool h = false, ok;
            if (bg == 1) {
                ok = forest(tx, ty, &e, &h);
            } else {   // the cable: back along the diagonal into the map
                const int w = l2.w_mt * 2, hh = l2.h_mt * 2;
                int k = 0;
                if (tx >= w || ty >= hh) k = std::max(tx - (w - 1), ty - (hh - 1));
                else if (tx < 0 || ty < 0) k = std::min(tx, ty);
                ok = l2.entry(tx - k, ty - k, &e);
            }
            tiles_[bg][i] = ok ? e : kNoEntry;
            rope_host_[bg][i] = h;
        }
    }
}

bool FieldView::grave_ext(const ViewMemory& m) {
    if (!grave_enabled()) return false;
    const unsigned b0 = m.u8(kGame + 0x1C + 4);
    if ((b0 & 7) != 0 || ((b0 >> 3) & 7) != 1) return false;   // BG2 16 x 32 cells
    const std::uint32_t map = m.u32(kGame + 0x5C + 4);
    const std::uint8_t* p = map ? m.bytes(map, 16 * 32 * 2) : nullptr;
    if (!p) return false;
    std::uint32_t h = 0x811C9DC5u;
    for (int i = 0; i < 16 * 32 * 2; ++i) { h ^= p[i]; h *= 0x01000193u; }
    return h == kGraveBg2Hash;
}

void FieldView::build_grave() {
    for (int bg = 1; bg <= 3; ++bg) {
        auto& kind = grave_kind_[std::size_t(bg)];
        auto& ent = grave_entry_[std::size_t(bg)];
        kind.fill(0);
        Layer l{memory_};
        if (!l.load(bg - 1) || l.w_mt != 16 || l.h_mt != 32) continue;
        for (int ty = 0; ty < 64; ++ty) {
            for (int tx = 0; tx < 32; ++tx) {
                const std::size_t i = std::size_t(ty * 32 + tx);
                const unsigned k = kGraveKind[bg - 1][ty][tx];
                if (k == 1) {
                    const int mx = 31 - tx;   // world tile column 32 + tx mirrors 31 - tx
                    const std::uint16_t e = l.decode(l.map_cell(mx / 2, ty / 2), unsigned((ty & 1) * 2 + (mx & 1)));
                    if (!e) continue;
                    kind[i] = 1;
                    ent[i] = static_cast<std::uint16_t>(e ^ 0x0400);
                } else if (k == 2) {
                    kind[i] = 2;
                    ent[i] = kGraveEntry[bg - 1][ty][tx];
                }
            }
        }
    }
}

bool read_line_scroll(const ViewMemory& m, LineScroll* out) {
    *out = LineScroll{};
    if (!line_scroll_enabled() || !g_rom_ok || !m.io || !m.iwram || !m.ewram) return false;
    // HBlank interrupt enabled and requested (IME, IE bit 1, DISPSTAT bit 4).
    if (!(m.io16(0x208) & 1) || !(m.io16(0x200) & 2) || !(m.io16(0x04) & 0x10)) return false;
    std::uint32_t handler = m.u32(kIntrHblank);
    // Which BGs take their HOFS from a table (bit bg), and whether that
    // follows the table flags (0x03004AF4..) or is unconditional.
    unsigned table_bgs = 0;
    bool flagged = true;
    const bool vofs_tables = m.u16(kLineFlags + 10) || m.u16(kLineFlags + 12) || m.u16(kLineFlags + 14);
    // The field's VCount chain (sub_08005730) parks the handler on
    // nullsub_60 at line 0x83 and sets 0x03004B0A; at line 0xB4 sub_08005A70
    // puts the IWRAM handler back. When that interrupt is still pending at
    // the frame start (a long frame: measured on the first 42 frames of the
    // slot5 fade-in, which resume the table only around line 30), the IWRAM
    // handler is still the one this frame runs.
    bool parked = false;
    if (handler == kNullsub60 && m.u16(kHblankParked)) { handler = kHblankArm; parked = true; }
    if (handler == kHblankArm) {
        // sub_08005900 copies one of seven ARM routines (0x100 bytes) here.
        // Only the ones that write BGnHOFS from the tables qualify, and only
        // while no VOFS table is in use (a vertical wave is not continued).
        const auto* a = m.bytes(kHblankArm, 0x100);
        auto copy_of = [&](std::uint32_t source) {
            const auto* b = m.bytes(source, 0x100);
            return a && b && std::memcmp(a, b, 0x100) == 0;
        };
        if (copy_of(kHblankArmSource) || copy_of(kHblankArmHofs)) table_bgs = 0xE;
        else if (copy_of(kHblankArmHofsVofs) && !vofs_tables) table_bgs = 0xE;
        else if (copy_of(kHblankArmBg3)) { table_bgs = 0x8; flagged = false; }
        else return false;
    } else if (handler == kHblankThumb) {
        if (vofs_tables || m.u16(kLineFlags + 2)) return false;
        table_bgs = 0xE;
    } else {
        return false;
    }
    const unsigned dispcnt = m.io16(0);
    for (int bg = 1; bg <= 3; ++bg) {
        if (!(table_bgs & (1u << bg)) || !(dispcnt & (0x100u << bg))) continue;
        if (flagged && !m.u16(kLineFlags + 4 + 2 * (bg - 1))) continue;
        const auto* t = m.bytes(kHofsTables + 0x140u * std::uint32_t(bg - 1), 320);
        if (!t) continue;
        auto& line = out->line[bg];
        line[0] = static_cast<std::uint16_t>(m.io16(0x10 + 4 * bg) & 0x1FF);
        for (int v = 0; v < 158; ++v) line[v + 1] = static_cast<std::uint16_t>((t[2 * v] | (t[2 * v + 1] << 8)) & 0x1FF);
        line[159] = line[158];
        out->nominal[bg] = int(m.u16(kLayerState + 0x38u * std::uint32_t(bg - 1) + 8) & 0x1FF);
        int shift = 0;
        for (int L = 1; L <= 158; ++L) shift = std::max(shift, std::abs(hofs_delta(line[L], out->nominal[bg])));
        out->max_shift[bg] = shift;
        // Smallest exact period with at least two whole periods on lines 1..158.
        for (int p = 1; p <= 79 && !out->period[bg]; ++p) {
            bool same = true;
            for (int L = 1; L + p <= 158 && same; ++L) same = line[L] == line[L + p];
            if (same) out->period[bg] = p;
        }
        out->bgs |= 1u << bg;
    }
    // The rows above the picture continue lines 1..period, predicted from the
    // table. A VCount interrupt can swap the HBlank handler mid-frame (the
    // field's sub_08005730 chain sets it to nullsub_60 at line 0x83 and back
    // at 0xB4, so lines 132..159 of the slot5 wave keep line 131's HOFS): the
    // prediction holds only if none is due before line `period`, and not
    // while the handler is parked: the table then starts only where the
    // pending interrupt gets served (measured on the slot5 fade-in: around
    // line 30 on every parked frame; the lines above keep the frame-start
    // HOFS), so the rows above the picture stay with that register too.
    if (parked) out->above_ok = false;
    if ((m.io16(0x200) & 4) && (m.io16(0x04) & 0x20)) {
        const int lyc = int(m.io16(0x04) >> 8);
        for (int bg = 1; bg <= 3; ++bg)
            if ((out->bgs & (1u << bg)) && lyc <= out->period[bg]) out->above_ok = false;
    }
    return out->bgs != 0;
}

bool LineScroll::continued_above(int bg, int y, int* hofs) const {
    if (bg < 1 || bg > 3 || !(bgs & (1u << bg)) || !above_ok) return false;
    const int p = period[bg];
    if (!p || y >= 0) return false;
    *hofs = line[bg][1 + wrap(y - 1, p)];
    return true;
}

// The slide transition (data3a.s task table: sub_08015440 / sub_080154C0 out,
// sub_08015ED0 / sub_08015F50 in) calls sub_080193CC(x, dir) every frame:
// every line of the WIN0H table gUnknown_02029238 becomes (x << 8) | 0xF0 for
// dir 3, else 0xF0 - x, then x = lerp(0, 240, step, frames) (gGame+0x5968,
// +0x5962, +0x5960). The VBlank side copies the table to IWRAM 0x030040F0 and
// DMA0 writes it to WIN0H at every HBlank (line y shows entry y - 1), so at
// the frame start entries 0..158 are what lines 1..159 of this frame show
// (line 0 keeps the register, the previous frame's value). Measured on slot2
// (a cutscene's cut in the rain, room 17, 50 frames each way): WIN0V 0..160,
// fade-out WININ 0x3F / WINOUT 0x21 (the world inside, BG0 and black
// outside), fade-in 0x21 / 0x3F; the shown x
// trails the RAM x by one lerp step (4 vs 9 at step 3).
// Natively the black edge sweeps the 240 columns; in the wide output the
// margins kept the whole world (legacy rules for a window touching an edge),
// so the wipe ran inside the native picture only (user report round 5).
bool read_screen_wipe(const ViewMemory& m, ScreenWipe* out) {
    if (!g_rom_ok || !m.io || !m.iwram || !m.ewram || !out) return false;
    const unsigned dc = m.io16(0);
    if ((dc & 0xE000) != 0x2000 || (dc & 7) || (dc & 0x80)) return false;
    if (m.io16(0x44) != 0x00A0) return false;
    // DMA0 armed as the HBlank feed of WIN0H (CNT_H 0xA260: enable, HBlank,
    // repeat), and lines 1..159 (entries 0..158) one span; line 0 keeps the
    // last value of the previous frame (one lerp step behind), not used.
    const std::uint32_t dad = m.io[0xB4] | (m.io[0xB5] << 8) | (m.io[0xB6] << 16) | (std::uint32_t(m.io[0xB7]) << 24);
    if (dad != 0x04000040 || (m.io16(0xBA) & 0xB000) != 0xA000) return false;
    const auto* t = m.bytes(0x030040F0, 159 * 2);
    if (!t) return false;
    const std::uint16_t v = static_cast<std::uint16_t>(t[0] | (t[1] << 8));
    for (int i = 1; i < 159; ++i)
        if ((t[2 * i] | (t[2 * i + 1] << 8)) != v) return false;
    const int x1 = v >> 8, x2 = v & 0xFF;
    int shown_x = 0;
    if (x2 == 240 && x1 > 0 && x1 < 240) { out->inside_right = true; out->edge = x1; shown_x = x1; }
    else if (x1 == 0 && x2 > 0 && x2 < 240) { out->inside_right = false; out->edge = x2; shown_x = 240 - x2; }
    else return false;
    // The slide task's own state agrees: a lerp of 1..1000 frames whose next
    // x is at most one step (plus rounding) past the shown one.
    const int frames = m.u16(kGame + 0x5960), step = m.u16(kGame + 0x5962), ram_x = m.u16(kGame + 0x5968);
    if (frames < 1 || frames > 1000 || step > frames + 1) return false;
    const int lead = ram_x - shown_x;
    if (lead < 0 || lead > 240 / frames + 2) return false;
    out->winin = static_cast<std::uint8_t>(m.io16(0x48) & 0x3F);
    out->winout = static_cast<std::uint8_t>(m.io16(0x4A) & 0x3F);
    return true;
}

bool continue_below(const int* rec, int y, int* period, int* hofs) {
    if (y < 160) return false;
    int p = 0;
    for (int q = 1; q <= 79 && !p; ++q) {
        const int need = std::max(2 * q, 16);
        bool same = true;
        for (int L = 159 - need; L + q <= 158 && same; ++L) same = rec[L] >= 0 && rec[L] == rec[L + q];
        if (same) p = q;
    }
    if (!p) return false;
    *period = p;
    *hofs = rec[158 - wrap(158 - y, p)];
    return true;
}

namespace {

// Animated map cells (sub_08012EA8 / sub_08012F2C): a slot is live while its
// +0x14 bit 0 is set. A step (sub_08012FBC) stores each cell in the room map
// and, inside the streamed window, in the VRAM ring (round 12 audit; the
// margins read the live map for those cells, FieldView::tile).
bool animated_cells_active(const ViewMemory& m) {
    for (std::uint32_t base : {kGame + 0x5D60, kGame + 0x6170}) {
        if (!m.bytes(base, 20 * 0x18)) return true;
        for (int i = 0; i < 20; ++i) if (m.u8(base + i * 0x18 + 0x14) & 1) return true;
    }
    return false;
}

// A layer whose whole 256x256 map (16x16 metatiles) is resident in its 32x32
// screenblock at the ring position the game streams every cell to (tile
// (tx, ty) at entry (tx & 31, ty & 31)): the VRAM ring IS the map, so the
// hardware's own wrap (period 256 on both axes) continues it exactly, whatever
// the layer's scroll. Measured: the rain layer of rooms 1 and 2 (BG1, layer
// state +0x35 = 0x41 while it rains / 0x40 while hidden, 16x16 metatiles,
// autoscrolled vertically, never scrolled with the camera horizontally):
// 1024/1024 entries equal its map, day and night.
//
// Rotated rings (round 6). The clouds of the Nowhere Islands picture (slot 1
// intro, room 233, BG1: 16x16 metatiles, bg_flags c0 00 = horizontal callback
// scroll, looping) are streamed world-relative horizontally but
// window-relative vertically: ring row 0 holds the window's first metatile
// row (mtY), so the ring is the map rotated by -mtY metatiles (27 of 1024
// entries off at the worst frame measured, where the game had redrawn one
// cloud 32 px from its map place; a full row of probes off). Sampling the ring
// is then the map's own (looping) continuation, and it shows every cloud where
// the native picture shows it. Before, the layer was locked as a room layer
// only on the frames where an mtX candidate happened to fit its camera (posX
// -13 with mtX 14): it went room <-> drop every ~15 frames, then drop for good
// once the camera rose, so the clouds blinked and vanished in the margins.
// A rotation by the layer's own window origin (-mtX and/or -mtY metatiles) is
// accepted for a layer that loops on an axis, with up to 1/8 of the entries off
// (the redrawn clouds: up to 67 measured), and so is its unrotated ring; a layer
// that does not loop is checked as before.
// (round 38 correction) That holds horizontally only. Vertically the game
// streams a 32x22-tile window and never rewrites ring rows 22..31, and the
// "cloud redrawn 32 px from its map place" is the row stream's own phase (a
// row the pan streams lands at ring col = map col - 2*mtX): see
// window_ring_rows, which draws the margin rows outside that window from the
// map for room 233.
bool ring_resident(const Layer& layer, const std::uint8_t* vmap, bool strict, int mtx = 0, int mty = 0) {
    if (layer.w_mt != 16 || layer.h_mt != 16) return false;
    static const bool rotations = [] {   // MOTHER3_WS_RING_ROTATION=0: unrotated rings only, as before
        const char* e = std::getenv("MOTHER3_WS_RING_ROTATION");
        return !(e && *e == '0');
    }();
    const bool rotate = rotations && (layer.loop_x || layer.loop_y);
    const int rx[2] = {0, wrap(-mtx, 16)}, ry[2] = {0, wrap(-mty, 16)};
    for (int k = 0; k < 4; ++k) {
        const int ox = rx[k & 1], oy = ry[k >> 1];
        if (k && (!rotate || (k & 1 && !ox) || (k >> 1 && !oy))) continue;
        // Animated cells can differ between the ring and the map for a frame
        // (see animated_cells_active).
        const int allowed = rotate ? 1024 / 8 : strict ? 0 : 1024 / 32;
        int mismatched = 0, first = -1;
        for (int ty = 0; ty < 32 && mismatched <= allowed; ++ty) for (int tx = 0; tx < 32; ++tx) {
            std::uint16_t expected;
            if (!layer.entry(tx, ty, &expected)) return false;
            const int at = ((ty + 2 * oy) & 31) * 32 + ((tx + 2 * ox) & 31);
            const unsigned actual = vmap[at * 2] | (vmap[at * 2 + 1] << 8);
            if (actual != expected) { if (first < 0) first = ty * 32 + tx; ++mismatched; }
        }
        if (mismatched <= allowed) return true;
        if (std::getenv("MOTHER3_WS_RINGDBG"))
            std::fprintf(stderr, "[mother3:view] ring check bg%d rotation %d,%d: %d/1024 mismatched, first at row %d col %d\n",
                         layer.index + 1, ox, oy, mismatched, first / 32, first % 32);
    }
    return false;
}

// A weather texture whose map is larger than the ring (user report after
// 1ed435b, slot5, room 204: Boney runs along the cliff in the rain; the rain
// stayed inside the native picture). The rain there is BG2, a 512x256 map
// that loops on both axes (bg_flags c1 03), alpha-blended over BG1/BG3/OBJ
// (BLDCNT 0x1A44), drawn from 2 metatiles only (0x1410: one streak tile 0x5012
// in its lower-left quadrant, 0x0300: empty). It is autoscrolled (about
// +3.1/-2.2 px per frame) and its window is streamed window-relative
// horizontally (the whole ring is rewritten when the window moves, ring
// column 0 = the window's first metatile) but world-relative vertically
// (VOFS 188 at mtY 11), so neither the room lock (fine scroll outside one
// metatile) nor ring_resident (map wider than 256) takes it: it was dropped
// from the margins. Sampling the hardware ring (kWsTilemapKeepWrapped) shows,
// at every margin pixel, the layer's own texture 256 px away, moving exactly
// with the native picture (when the window moves by a metatile the ring and
// HOFS change together); for a texture of a few metatiles a 256-px period is
// not visible. Taken only for a translucent layer with its own camera that
// loops on both axes, whose map uses at most kTextureCells distinct metatiles
// and whose 1024 ring entries are all among their tiles (nothing stale or
// foreign can reach the margins); anything else is classified as before.
// A ring that is one spotlight (user report round 11: the dark cave near the
// Magypsy's house, rooms 462-464: BG1 is the darkness, a 256x256 ring of one
// dark entry with the light circle around the player, scrolled with him; the
// ring's hardware wrap showed a second light circle 256 px away, in the far
// margin). True when one entry fills >= 60% of the 1024 entries and every
// other entry lies in a compact patch, at most 16 tile columns and 16 tile
// rows (circularly); out: the dominant entry and the patch centre (ring px).
bool spot_ring(const std::uint8_t* vmap, std::uint16_t* dominant, int* cx, int* cy) {
    std::array<std::uint16_t, 1024> e{};
    for (int i = 0; i < 1024; ++i) e[std::size_t(i)] = std::uint16_t(vmap[i * 2] | (vmap[i * 2 + 1] << 8));
    std::uint16_t best = e[0];
    int best_n = 0;
    {
        std::array<std::uint16_t, 1024> s = e;
        std::sort(s.begin(), s.end());
        for (int i = 0, n = 1; i < 1024; ++i, ++n) {
            if (i + 1 < 1024 && s[std::size_t(i + 1)] == s[std::size_t(i)]) continue;
            if (n > best_n) { best_n = n; best = s[std::size_t(i)]; }
            n = 0;
        }
    }
    if (best_n * 10 < 1024 * 6 || best_n == 1024) return false;
    bool col[32] = {}, row[32] = {};
    for (int i = 0; i < 1024; ++i)
        if (e[std::size_t(i)] != best) { col[i & 31] = true; row[i >> 5] = true; }
    // The smallest circular span covering every marked index: 32 minus the
    // longest circular run of unmarked ones; its centre in tiles.
    auto span = [](const bool* used, int* centre) {
        int best_gap = 0, gap_end = 0;
        for (int start = 0; start < 32; ++start) {
            if (used[start]) continue;
            int n = 0;
            while (n < 32 && !used[(start + n) & 31]) ++n;
            if (n > best_gap) { best_gap = n; gap_end = start + n; }
        }
        const int len = 32 - best_gap;              // marked span, starts right after the gap
        *centre = ((gap_end + len / 2) & 31) * 8 + (len & 1 ? 4 : 0);
        return len;
    };
    int tx = 0, ty = 0;
    if (span(col, &tx) > 16 || span(row, &ty) > 16) return false;
    *dominant = best;
    *cx = tx;
    *cy = ty;
    return true;
}

// The tile of entry `e` (4bpp, BGCNT `cnt`) is one opaque colour: every
// pixel the same non-zero palette index (the darkness filler of a spotlight
// ring; an empty sky or rain filler is transparent and never qualifies,
// review of round 11).
bool solid_tile(const ViewMemory& m, unsigned cnt, std::uint16_t e) {
    if (cnt & 0x80) return false;
    const std::uint32_t at = ((cnt >> 2) & 3) * 0x4000u + (e & 0x3FFu) * 32u;
    if (at + 32 > 0x10000 || !m.vram) return false;
    const unsigned first = m.vram[at] & 0x0F;
    if (!first) return false;
    for (std::uint32_t i = 0; i < 32; ++i)
        if ((m.vram[at + i] & 0x0F) != first || (m.vram[at + i] >> 4) != first) return false;
    return true;
}

bool texture_ring(const Layer& layer, const std::uint8_t* vmap) {
    constexpr int kTextureCells = 4;
    static const bool enabled = [] {   // MOTHER3_WS_TEXTURE_WRAP=0: such a layer is dropped, as before
        const char* e = std::getenv("MOTHER3_WS_TEXTURE_WRAP");
        return !(e && *e == '0');
    }();
    if (!enabled || !layer.loop_x || !layer.loop_y) return false;
    int cells[kTextureCells];
    int count = 0;
    for (int my = 0; my < layer.h_mt; ++my) for (int mx = 0; mx < layer.w_mt; ++mx) {
        const int v = layer.map_cell(mx, my);
        int k = 0;
        while (k < count && cells[k] != v) ++k;
        if (k < count) continue;
        if (count == kTextureCells) return false;
        cells[count++] = v;
    }
    std::uint16_t tiles[kTextureCells * 4];
    int tile_count = 0;
    for (int k = 0; k < count; ++k) for (unsigned q = 0; q < 4; ++q) tiles[tile_count++] = layer.decode(cells[k], q);
    for (int i = 0; i < 1024; ++i) {
        const unsigned actual = vmap[i * 2] | (vmap[i * 2 + 1] << 8);
        int k = 0;
        while (k < tile_count && tiles[k] != actual) ++k;
        if (k == tile_count) return false;
    }
    return true;
}

// (round 38, user slot 2) A Wrap layer whose ring is the game's streamed
// 32x22-tile window, not the whole map: the clouds of the Nowhere Islands
// picture (room 233, BG1). Horizontally the ring is the map (it loops at 256);
// vertically the game streams only 22 tile rows (ring row k = map tile row
// top/8 + k) and never rewrites ring rows 22..31. Every margin row outside the
// window sampled those stale (blank) rows: cloud A was missing above the
// native picture and popped in a whole metatile row at a time as the camera
// rose (body at f239, dome at f303 of slot 2), and cloud C's body vanished
// below it once the window left map rows 22-23 (f495 on). Those margin rows
// are now drawn from the layer map; the rows inside the window keep the ring.
// A row the pan streams is written at ring col = map col - 2*m (m = the
// layer's mtX the frame before the step, = 14 on every path measured: the
// pan always starts at posX_raw -548), i.e. +4 tiles from its map place, so
// the rows still above the window are drawn with that shift (no jump when the
// game streams them); rows below the window were drawn at room entry (shift
// 0). MOTHER3_WS_CLOUD_ROWS=0: every margin row from the ring, as before.
struct WindowRing { int room, bg, pan_shift_tiles; };
constexpr WindowRing kWindowRings[] = {
    {233, 1, 4},   // Nowhere Islands from the sky, BG1 clouds
};
constexpr int kWindowTileRows = 22;
bool cloud_rows_enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_CLOUD_ROWS"); return !(e && *e == '0'); }();
    return on;
}
// Fills rows[map tile row][ring tile col] for every map row outside the
// window. vofs: the layer's VOFS register; mty/fine: its RAM mtY and fine Y
// (layer state +2 / +0xA; RAM can be one metatile step ahead of VRAM on a
// step frame, so the window origin is taken from the register). Returns the
// window's top map px row, or -1 (with *why) when the ring is not that window.
int window_ring_rows(const Layer& layer, const std::uint8_t* vmap, int vofs, int mty, int fine, int pan_shift,
                     std::array<std::array<std::uint16_t, 32>, 32>* rows, const char** why) {
    if (layer.w_mt != 16 || layer.h_mt != 16 || !layer.loop_x || layer.loop_y) { *why = "layout"; return -1; }
    const int v = vofs & 0x1FF;
    if (v >= 16) { *why = "vofs"; return -1; }
    int d = wrap(v - fine, 16);
    if (d >= 8) d -= 16;
    const int top_px = 16 * mty + fine + d - v;
    if (top_px % 16 || top_px < 0 || top_px >= 256) { *why = "origin"; return -1; }
    const int top = top_px / 8;
    for (int k = 0; k < kWindowTileRows; ++k) {
        const int r = top + k;
        if (r >= 32) break;   // beyond the map: nothing streamed to compare
        int best = 1 << 30;
        for (int s : {0, pan_shift}) {
            int bad = 0;
            for (int c = 0; c < 32; ++c) {
                std::uint16_t e = 0;
                if (!layer.entry(c, r, &e)) e = 0;
                const int at = k * 32 + ((c + s) & 31);
                if ((vmap[at * 2] | (vmap[at * 2 + 1] << 8)) != e) ++bad;
            }
            best = std::min(best, bad);
        }
        if (best > 2) { *why = "row-mismatch"; return -1; }
    }
    for (int r = 0; r < 32; ++r) {
        const int s = r < top ? pan_shift : 0;
        for (int c = 0; c < 32; ++c) {
            std::uint16_t e = 0;
            if (!layer.entry(wrap(c - s, 32), r, &e)) e = 0;
            (*rows)[r][c] = e;
        }
    }
    return top_px;
}
} // namespace

const char* layer_mode_name(LayerMode mode) {
    switch (mode) {
    case LayerMode::Off: return "off";
    case LayerMode::Room: return "room";
    case LayerMode::Wrap: return "wrap";
    case LayerMode::Drop: return "drop";
    }
    return "?";
}

const std::uint8_t* ViewMemory::bytes(std::uint32_t address, std::size_t size) const {
    const std::uint8_t* base = nullptr;
    std::size_t offset = 0, capacity = 0;
    if (address >= 0x02000000 && address < 0x02040000) {
        base = ewram; offset = address - 0x02000000; capacity = 0x40000;
    } else if (address >= 0x03000000 && address < 0x03008000) {
        base = iwram; offset = address - 0x03000000; capacity = 0x8000;
    } else if (address >= 0x08000000 && address < 0x0A000000) {
        base = rom; offset = address - 0x08000000; capacity = rom_size;
    }
    return base && offset <= capacity && size <= capacity - offset ? base + offset : nullptr;
}
std::uint8_t ViewMemory::u8(std::uint32_t address) const {
    const auto* p = bytes(address, 1);
    return p ? *p : 0;
}
std::uint16_t ViewMemory::u16(std::uint32_t address) const {
    const auto* p = bytes(address, 2);
    return p ? static_cast<std::uint16_t>(p[0] | (p[1] << 8)) : 0;
}
std::uint32_t ViewMemory::u32(std::uint32_t address) const {
    const auto* p = bytes(address, 4);
    return p ? (p[0] | (p[1] << 8) | (p[2] << 16) | (std::uint32_t(p[3]) << 24)) : 0;
}

const char* view_status_name(ViewStatus status) {
    switch (status) {
    case ViewStatus::Native: return "native";
    case ViewStatus::Disabled: return "disabled";
    case ViewStatus::NonField: return "non-field";
    case ViewStatus::Unsupported: return "unsupported-field";
    case ViewStatus::Unverified: return "unverified-camera";
    case ViewStatus::Ready: return "verified-field";
    }
    return "unknown";
}

bool select_rom(const char* sha1) {
    static const char* const kSupported[] = {
        "4f0f493e12c2a8c61b2d809af03f7abf87a85776", // MOTHER 3 (JPN)
        "306fb8874533b0fd0796208faa8bed2db4ae77fb", // MOTHER 3 English v1.3 (Tomato and team)
        "330c62deaf9d285ce316e13a65feb784cec9030f", // MOTHER 3 PT-BR (EarthBound Brasil v1.0)
    };
    g_rom_ok = false;
    if (!sha1) return false;
    for (const char* s : kSupported) {
        if (std::strlen(sha1) != std::strlen(s)) continue;
        bool same = true;
        for (std::size_t i = 0; s[i]; ++i)
            if (std::tolower(static_cast<unsigned char>(sha1[i])) != s[i]) { same = false; break; }
        if (same) { g_rom_ok = true; break; }
    }
    return g_rom_ok;
}
bool rom_selected() { return g_rom_ok; }

// A layer whose tilemap the game edited for an event, as last verified by a
// layer with the same camera (lock's resolve). Shared by the field's view and
// the fade probe: the fade goes on from the field's last frame.
struct EditedLayer { bool on = false; unsigned room = 0; std::uint32_t frame = 0; int base_x = 0, base_y = 0, mismatched = 0; };
static std::array<EditedLayer, 4> g_edited{};

ViewStatus FieldView::prepare(const ViewMemory& m, int width, int height, int extra_left, int extra_top) {
    if (lock(m, width, height) != ViewStatus::Ready) return status_;
    // Native rect placement: the engine's own split (ExtendedViewFrameInfo::
    // extra_left/extra_top) when given, so a zoom geometry that splits the
    // extra columns/rows differently still gets every outer column/row.
    return place(extra_left >= 0 ? extra_left : (width_ - 240) / 2,
                 extra_top >= 0 ? extra_top : (height_ - 160) / 2);
}

ViewStatus FieldView::lock(const ViewMemory& m, int width, int height, bool any_mode) {
    for (auto& l : layers_) l = FieldLayerInfo{};
    room_ = RoomExtent{};
    scroll_ = LineScroll{};
    width_ = std::clamp(width, 240, kEngineMaxWidth);
    height_ = std::clamp(height, 160, kEngineMaxHeight);
    left_ = (width_ - 240) / 2;
    top_ = (height_ - 160) / 2;
    reason_ = "";
    status_ = ViewStatus::Native;
    // The layer hold continues only a run of verified frames (lock() calls).
    const bool prev_ready = ready_last_;
    ready_last_ = false;
    if (width_ == 240 && height_ == 160) return status_;
    status_ = ViewStatus::Disabled;
    if (!g_rom_ok) { reason_ = "rom"; return status_; }
    status_ = ViewStatus::NonField;
    if (!m.ewram || !m.io || !m.vram || !m.rom) { reason_ = "memory"; return status_; }
    // Positive gate: only the plain overworld (walking / script / dropdown).
    // main_loop (decomp src/main.cpp:137-188) runs the overworld engine
    // sub_080003D8 for gEngineMode 2..7, and also inside cases 0 (new game,
    // after init_all_data) and 1 (Continue, after loading the save); the byte
    // is only rewritten when the overworld returns. So the field shows with
    // any of 0..7: 2 after a battle-less session start, 6 after the full menu
    // (sub_08000600), 7/0/1 straight from the title screen. 8 is battle,
    // 9..14 are menus/title/etc. Modes 0/1 also cover their pre-field setup,
    // which the gGame.mode / room-load / DISPCNT gates and the VRAM-verified
    // camera lock below reject (fail closed).
    // any_mode (camera-clamp probe only, never for margins): skip the two mode
    // gates and let the VRAM verification alone tell whether the screen still
    // shows the room (e.g. the field fading out under the pause menu).
    // A frame that is not a field frame ends the layer hold's history (a
    // layer switched off across a menu, a room load or a blank is off).
    if (!any_mode && m.u8(kEngineMode) > 7) { reason_ = "engine-mode"; clear_hold(); return status_; }
    const unsigned game_mode = m.u8(kGame);
    if (!any_mode && game_mode != 0 && game_mode != 1 && game_mode != 0xE) {
        reason_ = "game-mode";
        clear_hold();
        return status_;
    }
    // (round 31, slot 6; the user) The room load is flagged ~12 frames before a room fade-out
    // (gGame.mode 7) ends, while the old room still fades on screen (room 67's
    // ropeway: margins black from f237, the native picture until f249). The
    // any-mode probe goes on verifying it against VRAM there; the load itself
    // fails that verification. MOTHER3_WS_FADE_LOAD=0: off.
    static const bool fade_load = [] { const char* e = std::getenv("MOTHER3_WS_FADE_LOAD"); return !(e && *e == '0'); }();
    if ((m.u32(kPendingLoad) & 2) && !(fade_load && any_mode && m.u8(kGame) == 7 && m.u8(kEngineMode) <= 7)) {
        reason_ = "room-load"; clear_hold(); return status_;
    }
    const unsigned dispcnt = m.io16(0);
    if ((dispcnt & 7) != 0 || (dispcnt & 0x80)) { reason_ = "dispcnt"; clear_hold(); return status_; }
    status_ = ViewStatus::Unsupported;
    // Quadrant order is read from this ROM and must be four permutations.
    if (const auto* q = m.bytes(kQuadrantOrder, 16)) {
        for (int mode = 0; mode < 4; ++mode) {
            unsigned seen = 0;
            for (int i = 0; i < 4; ++i) { if (q[mode * 4 + i] > 3) { reason_ = "quad-table"; return status_; } seen |= 1u << q[mode * 4 + i]; }
            if (seen != 15) { reason_ = "quad-table"; return status_; }
            std::memcpy(g_quad[mode], q + mode * 4, 4);
        }
    } else { reason_ = "quad-table"; return status_; }
    main_bg_ = int((m.u8(kGame + 0xE) >> 6) & 3) + 1;
    const bool strict = !animated_cells_active(m);
    // Pass 1: score every origin candidate of every enabled BG against VRAM.
    // A candidate with less than 3/4 of the native screen inside the layer's
    // map is kept but not "covered": it never makes a layer unique on its own
    // and is only taken through a sibling with the identical camera (pass 2).
    struct Candidate { int base_x, base_y, dx, dy, hw, vw, compared, mismatched, unstreamed; bool covered; };
    struct Work {
        bool enabled = false;   // shown (DISPCNT)
        bool mapped = false;    // room-map backed (+0x35 bit 0, map readable) and scored
        bool sized = false;     // 256x256 4bpp, no drawn mosaic (the hardware ring is the layer)
        const char* fail = "";  // why pass 1 could not score it
        const std::uint8_t* vmap = nullptr;
        std::array<Candidate, 36> cands{};
        int count = 0, best = -1, ties = 0, runner_up = 1 << 30, chosen = -1;
        int cam_x = 0, cam_y = 0, hofs = 0, vofs = 0;
        std::array<int, 6> state{};   // mtX, mtY, posX, posY, offX, offY
        bool unique = false;
        int lag_dx = 0, lag_dy = 0;   // metatile step since the previous game frame (own-window lag)
    };
    std::array<Work, 4> work{};
    constexpr int kProbes = 31 * 21;
    status_ = ViewStatus::Unverified;
    // A layer whose lines take their HOFS from a per-line table (a wave) is
    // locked at the HOFS the game writes without the effect (LineScroll::
    // nominal). The frame-start register is the table's last line of the
    // previous frame: up to the wave's amplitude off, so the camera (and the
    // clamp placing the native picture) followed the wave, and beyond one
    // metatile the probes at the screen edge left the streamed window and
    // the lock failed (the margins flickered black). Every native row is
    // then shifted by its own register (row_shift), like a mid-frame write.
    read_line_scroll(m, &scroll_);
    // A room layer the game switches off for a frame or two while it redraws
    // something else (the chapter-1 ending text over room 342: BG1 off for one
    // frame per text page, DISPCNT 1F40 -> 1D40 -> 1F40) changes nothing in
    // the native picture when none of its pixels is there, but its room-map
    // continuation blinked out of the margins (user report round 10). Such a
    // layer stays locked from VRAM (unchanged by the switch) and is drawn in
    // the margins only, for up to kLayerOffHold frames; longer, it is off.
    // Only while another room layer stays on: a frame with every BG1-3 off is
    // the backdrop (the rain's lightning, K7: the white flash fills the output,
    // see the glue's backdrop frames), not a layer switched off for a redraw.
    unsigned held = 0, kept_blank = 0;
    static const bool hold_on = [] { const char* e = std::getenv("MOTHER3_WS_LAYER_HOLD"); return !(e && *e == '0'); }();
    const bool hold_ok = hold_on && prev_ready && (dispcnt & 0x0E00u) != 0;
    for (int bg = 1; bg <= 3; ++bg) {
        auto& info = layers_[bg];
        auto& wk = work[bg];
        info.strict = strict;
        // (round 44, the sunflower sky, room 68) gGame.mode 2: the script leaves
        // the field with its picture on screen and fades it slowly (600 frames
        // there), then switches off the layers that draw nothing in it. Such a
        // layer fits every origin (ambiguous-origin): it is not asked, the
        // layers that do draw lock by themselves. One the field had placed stays
        // there in the margins (the sunflowers, below the native picture) while
        // its camera stands still (take_over). MOTHER3_WS_BLANK_LAYERS=0: off.
        static const bool blank_layers = [] { const char* e = std::getenv("MOTHER3_WS_BLANK_LAYERS"); return !(e && *e == '0'); }();
        if (blank_layers && any_mode && m.u8(kGame) == 2) {
            std::array<int, 6> cam{};
            const bool on = (dispcnt & (0x100u << bg)) != 0;
            const bool kept = left_room_[bg].active && layer_camera(m, bg, &cam) && cam == left_camera_[bg];
            if (kept || !on || native_layer_empty(m, bg)) {
                if (kept) kept_blank |= 1u << bg;
                was_room_[bg] = false;
                mt_ok_[bg] = false;
                continue;
            }
        }
        if (!(dispcnt & (0x100u << bg))) {
            if (!hold_ok || !was_room_[bg] || off_frames_[bg] >= kLayerOffHold) {
                was_room_[bg] = false;
                mt_ok_[bg] = false;
                continue;
            }
            ++off_frames_[bg];
            held |= 1u << bg;
        } else {
            off_frames_[bg] = 0;
        }
        wk.enabled = true;
        const unsigned cnt = m.io16(0x08 + 2 * bg);
        wk.vmap = m.vram + ((cnt >> 8) & 31) * 0x800u;
        if ((cnt & 0xC080) || mosaic_drawn(m, cnt)) { wk.fail = "bgcnt"; mt_ok_[bg] = false; continue; }
        wk.sized = true;
        const int layer_index = bg - 1;
        const std::uint32_t state = kLayerState + 0x38u * layer_index;
        Layer layer{m};
        if (!(m.u8(state + 0x35) & 1) || !layer.load(layer_index)) {
            // An enabled field BG that is not backed by a room map. Only an
            // overlay can be like that (classified in pass 2); the camera
            // layer fails closed.
            wk.fail = "bg-without-map";
            mt_ok_[bg] = false;
            continue;
        }
        layer.clamp_bottom = clamp_bottom_room(m);   // round 38: room 256's pan below the map
        wk.mapped = true;
        const auto* vmap = wk.vmap;
        const int hofs = scroll_.bgs & (1u << bg) ? scroll_.nominal[bg] : int(m.io16(0x10 + 4 * bg) & 0x1FF);
        const int vofs = int(m.io16(0x12 + 4 * bg) & 0x1FF);
        int mtx = m.s16(state), mty = m.s16(state + 2);
        // Own-window lag (round 21): the metatile step of this layer's state
        // since the previous game frame, wrapped at the map size. Only from
        // the frame right before (a gap or a skipped layer has no step).
        {
            const std::uint32_t fc = m.u32(kGame + 0x9D10);
            if (!mt_ok_[bg] || fc != mt_frame_[bg]) {
                auto step = [](int prev, int cur, int period) {
                    int d = prev - cur;
                    if (period > 0) {
                        if (d > period / 2) d -= period;
                        else if (d < -period / 2) d += period;
                    }
                    return d;
                };
                if (mt_ok_[bg] && fc == mt_frame_[bg] + 1u)
                    mt_lag_[bg] = {step(mt_last_[bg][0], mtx, layer.w_mt), step(mt_last_[bg][1], mty, layer.h_mt)};
                else
                    mt_lag_[bg] = {0, 0};
                mt_last_[bg] = {mtx, mty};
                mt_frame_[bg] = fc;
                mt_ok_[bg] = true;
            }
            wk.lag_dx = mt_lag_[bg][0];
            wk.lag_dy = mt_lag_[bg][1];
        }
        wk.hofs = hofs; wk.vofs = vofs;
        wk.state = {mtx, mty, m.s16(state + 4), m.s16(state + 6), m.s16(state + 0xC), m.s16(state + 0xE)};
        wk.cam_x = (m.s16(state + 4) >> 4) + m.s16(state + 0xC);
        wk.cam_y = (m.s16(state + 6) >> 4) + m.s16(state + 0xE);
        // A looping layer keeps its window's first metatile modulo its own
        // map size: with the camera a few px left of the map's start (round
        // 11, room 97: a 512-px looping BG3, camera x -5, mtX 31; room 49: a
        // 768-px one, camera -6, mtX 47) the window reads a whole map away
        // from the camera, every candidate was that far from the EWRAM camera
        // and room 97 failed ambiguous-origin (black margins for the whole
        // visit). Unwrap it next to the camera, by the layer's own period (a
        // first try by 512 px broke room 49). sub_08017F90 wraps mtX/mtY at
        // the map size for every layer (review of round 11), so not only
        // looping ones.
        {
            const int period = layer.w_mt * 16;
            if (mtx * 16 - wk.cam_x > period / 2) mtx -= layer.w_mt;
            else if (wk.cam_x - mtx * 16 > period / 2) mtx += layer.w_mt;
        }
        {
            const int period = layer.h_mt * 16;
            if (mty * 16 - wk.cam_y > period / 2) mty -= layer.h_mt;
            else if (wk.cam_y - mty * 16 > period / 2) mty += layer.h_mt;
        }
        // Candidates are scored nominal-first; one that is already worse than
        // the best so far by more than any uniqueness margin stops early (it
        // can only be a runner-up, and its partial count is a lower bound).
        int best_so_far = 1 << 30;
        // The candidates overlap: they ask for the same few world tiles again
        // and again, so each is decoded once (known: 1 = no entry, 2 = entry).
        constexpr int kSeenW = 80, kSeenH = 72;
        static std::uint16_t seen_e[kSeenH][kSeenW];
        static std::uint8_t seen_k[kSeenH][kSeenW];
        std::memset(seen_k, 0, sizeof seen_k);
        const int seen_x = floor_div((mtx - 1) * 16 - 256, 8), seen_y = floor_div((mty - 1) * 16 - 256, 8);
        auto expected_at = [&](int wtx, int wty, std::uint16_t* out) {
            const int sx = wtx - seen_x, sy = wty - seen_y;
            if (sx < 0 || sy < 0 || sx >= kSeenW || sy >= kSeenH) return layer.entry(wtx, wty, out);
            std::uint8_t& k = seen_k[sy][sx];
            if (!k) k = layer.entry(wtx, wty, &seen_e[sy][sx]) ? 2 : 1;
            *out = seen_e[sy][sx];
            return k == 2;
        };
        static constexpr int kOrder[3] = {0, -1, 1};
        for (int dy : kOrder) for (int dx : kOrder)
        for (int hw = 0; hw < 2; ++hw) for (int vw = 0; vw < 2; ++vw) {
            // The 256px hardware map wraps; read the scroll as 0..255 or as a
            // negative offset (centred/shaken rooms). Both are verified alike.
            if ((hw && (hofs & 255) < 128) || (vw && (vofs & 255) < 128)) continue;
            const int hs = (hofs & 255) - hw * 256, vs = (vofs & 255) - vw * 256;
            Candidate c{(mtx + dx) * 16 + hs, (mty + dy) * 16 + vs, dx, dy, hw, vw, 0, 0, 0, true};
            const int limit = best_so_far == (1 << 30) ? (1 << 30) : best_so_far + 64;
            bool early = false;
            for (int ty = 0; ty <= 20 && !early; ++ty) for (int tx = 0; tx <= 30; ++tx) {
                if (c.mismatched > limit) { early = true; break; }
                const int hx = std::min(tx * 8, 239), sy = std::min(ty * 8, 159);
                // The game streams only its 32x22-tile window (hardware px
                // [0,256) x [0,176) from the window's top-left metatile). A
                // screen shake pushes the fine scroll past it (measured: room
                // 14 cutscene, user_state4 f17708/17712: the camera shakes 1 px
                // left of the window's first metatile, so the probe column at
                // screen x 0 reads hardware x 255, the window's never-streamed
                // wrap-around; natively the leftmost screen column shows that
                // stale VRAM, and BG3 failed 17 of its 21 probes). A probe less than one metatile beyond the
                // window is not part of the room view and is not compared.
                // With the fine scroll inside one metatile (0..15, every
                // non-shake frame) every probe is inside the window.
                const int wx = hx + hs, wy = sy + vs;
                if ((wx >= -16 && wx < 0) || (wx >= 32 * 8 && wx < 33 * 8 + 8) ||
                    (wy >= -16 && wy < 0) || (wy >= 22 * 8 && wy < 23 * 8 + 8)) {
                    ++c.unstreamed;
                    continue;
                }
                std::uint16_t expected;
                if (!expected_at(floor_div(c.base_x + hx, 8), floor_div(c.base_y + sy, 8), &expected))
                    continue;
                const int col = ((hx + hofs) & 255) >> 3, row = ((sy + vofs) & 255) >> 3;
                const unsigned actual = vmap[(row * 32 + col) * 2] | (vmap[(row * 32 + col) * 2 + 1] << 8);
                ++c.compared;
                c.mismatched += actual != expected;
            }
            if (early) { c.compared = kProbes; wk.cands[wk.count++] = c; continue; }
            // Most of the native screen must lie inside the layer's map for the
            // candidate to count on its own. A smaller map (Flint's house at
            // night, room 101: BG1 is 512x256 under a 512x512 room, so near
            // the door 248 of its 651 probes are beyond its map) keeps the
            // candidate for the sibling rule of pass 2.
            c.covered = c.compared >= kProbes * 3 / 4;
            if (c.covered) best_so_far = std::min(best_so_far, c.mismatched);
            wk.cands[wk.count++] = c;
        }
        for (int i = 0; i < wk.count; ++i)
            if (wk.cands[i].covered &&
                (wk.best < 0 || wk.cands[i].mismatched < wk.cands[wk.best].mismatched)) wk.best = i;
        if (wk.best < 0) continue;  // probe-coverage: only a sibling can place it
        for (int i = 0; i < wk.count; ++i) {
            if (!wk.cands[i].covered) continue;
            if (wk.cands[i].mismatched == wk.cands[wk.best].mismatched) ++wk.ties;
            else wk.runner_up = std::min(wk.runner_up, wk.cands[i].mismatched);
        }
        // Unique: a single best origin that also beats every other origin by
        // a clear margin (a wrong origin is off by a whole metatile).
        // An exact best (no mismatch, covering the screen) needs half that
        // margin: room 662's aqueduct BG3 (its own camera, slot 7 of round 20)
        // matched 651/651 probes with the runner-up at 39 mismatched, one short
        // of 651/16, and every frame east of x ~230 fell back to the pillarbox
        // (its EWRAM camera reads 254 px off the window, so the camera
        // tie-break could not take it either). MOTHER3_WS_EXACT_MARGIN=0: old.
        static const bool exact_margin = [] { const char* e = std::getenv("MOTHER3_WS_EXACT_MARGIN"); return !(e && *e == '0'); }();
        const bool exact = exact_margin && wk.cands[wk.best].mismatched == 0 && wk.cands[wk.best].covered;
        const int margin = std::max(4, wk.cands[wk.best].compared / (exact ? 32 : 16));
        wk.unique = wk.ties == 1 &&
            (wk.runner_up == (1 << 30) || wk.runner_up - wk.cands[wk.best].mismatched >= margin);
        if (wk.unique) wk.chosen = wk.best;
    }
    auto same_camera = [&](int a, int b) {
        return work[a].mapped && work[b].mapped && work[a].state == work[b].state &&
               work[a].hofs == work[b].hofs && work[a].vofs == work[b].vofs;
    };
    // The same camera one step behind: identical registers and offsets, the
    // layer state's position at most 16 px (one metatile) away. The game
    // updates a follower layer's state a frame after the camera layer's when
    // the camera crosses a metatile (room 639, Osohe's mirror hall: BG1, the
    // translucent glass, 512x256 under a 512x512 room, mt 13 / pos 3568 while
    // BG3 is at 14 / 3584, the hardware rings already moved together). Its own
    // probes cannot place it (most lie beyond its map: probe-coverage), so it
    // was dropped for that frame and the far mirrors lost their glass, a
    // crimson blink every 16 px of walking (user report round 16b).
    auto near_camera = [&](int a, int b) {
        const auto& sa = work[a].state; const auto& sb = work[b].state;
        return work[a].mapped && work[b].mapped && !same_camera(a, b) && work[a].hofs == work[b].hofs &&
               work[a].vofs == work[b].vofs && sa[4] == sb[4] && sa[5] == sb[5] &&
               std::abs(sa[2] - sb[2]) <= 16 * 16 && std::abs(sa[3] - sb[3]) <= 16 * 16 &&
               std::abs(sa[0] - sb[0]) <= 1 && std::abs(sa[1] - sb[1]) <= 1;
    };
    // Pass 2a: resolve each scored layer's origin. A layer whose native screen
    // fits several origins equally well (e.g. an almost empty roof layer), or
    // too few of whose probes lie inside its map, takes the origin of a
    // uniquely locked sibling that has the identical camera state, provided
    // its own compared probes agree there; otherwise an exact tie is broken by
    // the EWRAM camera (which trails/leads the window by < 16px), and anything
    // else does not resolve. Returns "" or the reason it did not resolve.
    bool anchored = false;   // (pass 2b) the camera layer is shown and has verified
    auto resolve = [&](int bg) -> const char* {
        auto& wk = work[bg];
        if (!wk.mapped) return wk.fail;
        int ambiguous = 0, chosen_distance = 0;
        auto allowed_for = [&](const Candidate& c) { return strict ? 0 : c.compared / 32; };
        // The candidate at the origin of a uniquely locked sibling with the
        // identical camera state: one no worse than this layer's best
        // (exact = false), or one whose own compared probes verify there
        // (exact = true).
        auto sibling_origin = [&](bool exact) -> int {
            for (int sib = 1; sib <= 3; ++sib) {
                const auto& sw = work[sib];
                if (sib == bg || !sw.unique || sw.chosen < 0) continue;
                const auto& sc = sw.cands[sw.chosen];
                if (same_camera(sib, bg)) {
                    for (int i = 0; i < wk.count; ++i) {
                        const auto& c = wk.cands[i];
                        if (c.dx != sc.dx || c.dy != sc.dy || c.hw != sc.hw || c.vw != sc.vw) continue;
                        if (exact ? c.compared > 0 && c.mismatched <= allowed_for(c)
                                  : wk.best < 0 || c.mismatched <= wk.cands[wk.best].mismatched)
                            return i;
                    }
                } else if (bg != main_bg_ && wk.best < 0 && near_camera(sib, bg)) {
                    // The sibling's world origin (not its candidate index:
                    // the states differ by a metatile), and only where this
                    // layer's own compared probes verify it. Only for a layer
                    // that cannot place itself at all (no covered candidate:
                    // probe-coverage) and is not the camera layer: room 429's
                    // sky (uniform, its own lock ambiguous) took a cloud
                    // layer's origin one metatile off for three frames and
                    // every margin actor jumped 16 px (story film s_e5_08).
                    for (int i = 0; i < wk.count; ++i) {
                        const auto& c = wk.cands[i];
                        if (c.base_x != sc.base_x || c.base_y != sc.base_y) continue;
                        if (c.compared > 0 && c.mismatched <= allowed_for(c)) {
                            static const bool neardbg = [] { const char* e = std::getenv("MOTHER3_WS_LOCKDBG"); return e && *e == '1'; }();
                            if (neardbg)
                                std::fprintf(stderr, "[mother3:lockdbg] bg%d near-camera origin of bg%d: base %d,%d (%d/%d probes)\n",
                                             bg, sib, c.base_x, c.base_y, c.mismatched, c.compared);
                            return i;
                        }
                    }
                }
            }
            return -1;
        };
        if (wk.chosen < 0) {
            wk.chosen = sibling_origin(false);
        } else if (wk.cands[wk.chosen].mismatched > allowed_for(wk.cands[wk.chosen])) {
            // A unique origin of this layer that does not verify, while the
            // sibling's origin explains every probe this layer has there:
            // take the sibling's. Measured in Reggie's cabin (slot7, room
            // 119): BG2 (the lamp light, map 512x256 under a 512x512 room)
            // near the bottom of its map compares 465 of 651 probes at the
            // true origin (0 mismatched, under the 3/4 coverage), and the only
            // covered origins are one metatile up (67, 121, 121 mismatched), so
            // that one was "unique" and every frame with the camera below
            // y 136 failed tile-mismatch: black margins (user report round 5).
            const int s = sibling_origin(true);
            if (s >= 0) wk.chosen = s;
        }
        // (round 38, user slot 1) Room 29, the Pigmask ship landing in the
        // desert: BG1 holds only the ship and has its own camera (posY 416 ->
        // 447 -> 288 while it descends), its window partly beyond its 512-px
        // map bottom: only 279..465 of the 651 probes lie inside the map (all
        // empty sky, every candidate exact), so the frame failed
        // probe-coverage (or weak-unique, one metatile off with 8 mismatched)
        // and the scene was pillarboxed to 240x160 for ~250 frames. The
        // candidate at the layer's own window (d0,0) nearest its EWRAM camera
        // that verifies every probe it has (at least a quarter) places it.
        // Only room 29, never the camera layer, only where the frame would
        // otherwise fail. MOTHER3_WS_DESERT_SHIP_LOCK=0: off.
        if (wk.chosen < 0 && bg != main_bg_ && m.u16(0x0200C3AC) == 29 &&
            (wk.best < 0 || wk.cands[wk.best].mismatched != 0)) {
            static const bool ship_lock = [] { const char* e = std::getenv("MOTHER3_WS_DESERT_SHIP_LOCK"); return !(e && *e == '0'); }();
            int pick = -1, pick_distance = 1 << 30;
            for (int i = 0; i < wk.count && ship_lock; ++i) {
                const auto& c = wk.cands[i];
                if (c.dx || c.dy || c.compared < kProbes / 4 || c.mismatched) continue;
                const int distance = std::abs(c.base_x - wk.cam_x) + std::abs(c.base_y - wk.cam_y);
                if (distance < pick_distance) { pick = i; pick_distance = distance; }
            }
            if (pick >= 0 && pick_distance <= 32) {
                wk.chosen = pick;
                static const bool shipdbg = [] { const char* e = std::getenv("MOTHER3_WS_LOCKDBG"); return e && *e == '1'; }();
                if (shipdbg)
                    std::fprintf(stderr, "[mother3:lockdbg] bg%d desert ship own window: base %d,%d cam %d,%d (%d/%d probes)\n",
                                 bg, wk.cands[pick].base_x, wk.cands[pick].base_y, wk.cam_x, wk.cam_y,
                                 wk.cands[pick].mismatched, wk.cands[pick].compared);
            }
        }
        if (wk.chosen < 0 && wk.best < 0) return "probe-coverage";
        // Without a sibling, only an exact (0-mismatch) native match may be
        // tie-broken by the EWRAM camera; an inexact weak match fails closed.
        if (wk.chosen < 0 && wk.cands[wk.best].mismatched != 0) return "weak-unique";
        if (wk.chosen < 0) {
            chosen_distance = 1 << 30;
            for (int i = 0; i < wk.count; ++i) {
                const auto& c = wk.cands[i];
                if (!c.covered || c.mismatched != wk.cands[wk.best].mismatched) continue;
                const int distance = std::abs(c.base_x - wk.cam_x) + std::abs(c.base_y - wk.cam_y);
                if (distance < chosen_distance) { wk.chosen = i; chosen_distance = distance; ambiguous = 0; }
                else if (distance == chosen_distance) ambiguous = 1;
            }
            // A layer with its own camera whose EWRAM position is nowhere near
            // any exact origin (room 662's aqueduct back wall, slot 7 of round
            // 20: a parallax layer whose state +6 reads 239-256 px from the
            // window it streams, a brick pattern that fits up to 9 origins
            // exactly): that camera cannot break the tie, the window's own
            // first metatile (the d0,0 origin, where the game streams the
            // layer) does. Before, every frame east of x ~230 fell back to the
            // pillarbox. Never the camera layer. MOTHER3_WS_OWN_WINDOW=0: old.
            static const bool own_window = [] { const char* e = std::getenv("MOTHER3_WS_OWN_WINDOW"); return !(e && *e == '0'); }();
            if (own_window && bg != main_bg_ && chosen_distance > 64 &&
                !(main_bg_ >= 1 && main_bg_ <= 3 && same_camera(bg, main_bg_))) {
                // The layer's state stepped a metatile since the previous game
                // frame: the hardware ring and HOFS/VOFS still show the
                // previous one for this frame (round 21, slot 7: room 662's
                // waterfall BG3; d-1 walking east, d+1 walking west, dy on its
                // own y autoscroll). Taking d0,0 there drew the waterfall 16 px
                // off for one frame every 16 px (a dark strip, the ripples
                // jumping), and walking west at camera 255 no d0 origin was
                // exact: ambiguous-origin, a 4-frame pillarbox. The exact
                // candidate at the step is the window's own origin.
                // MOTHER3_WS_OWN_LAG=0: old.
                static const bool own_lag = [] { const char* e = std::getenv("MOTHER3_WS_OWN_LAG"); return !(e && *e == '0'); }();
                if (own_lag && (wk.lag_dx || wk.lag_dy) && std::abs(wk.lag_dx) <= 1 && std::abs(wk.lag_dy) <= 1) {
                    for (int i = 0; i < wk.count; ++i) {
                        const auto& c = wk.cands[i];
                        if (c.covered && c.dx == wk.lag_dx && c.dy == wk.lag_dy &&
                            c.mismatched == wk.cands[wk.best].mismatched) {
                            wk.chosen = i; chosen_distance = 0; ambiguous = 0;
                            static const bool lagdbg = [] { const char* e = std::getenv("MOTHER3_WS_LOCKDBG"); return e && *e == '1'; }();
                            if (lagdbg) std::fprintf(stderr, "[mother3:lockdbg] bg%d own-lag d%d,%d\n", bg, c.dx, c.dy);
                            break;
                        }
                    }
                }
                // One exact origin only (the window's metatile lagging the fine
                // scroll by one frame: d-1,0 exact, runner-up 13 of 651): it.
                if (chosen_distance && wk.ties == 1) { chosen_distance = 0; ambiguous = 0; }
                for (int i = 0; i < wk.count && chosen_distance; ++i) {
                    const auto& c = wk.cands[i];
                    if (c.covered && c.dx == 0 && c.dy == 0 && c.mismatched == wk.cands[wk.best].mismatched) {
                        wk.chosen = i; chosen_distance = 0; ambiguous = 0;
                        break;
                    }
                }
            }
        }
        const auto& c = wk.cands[wk.chosen];
        auto& info = layers_[bg];
        info.compared = c.compared;
        info.mismatched = c.mismatched;
        info.unstreamed = c.unstreamed;
        info.runner_up_mismatched = wk.runner_up == (1 << 30) ? -1 : wk.runner_up;
        info.dx = c.dx; info.dy = c.dy;
        info.base_x = c.base_x; info.base_y = c.base_y;
        info.hofs = wk.hofs; info.vofs = wk.vofs;
        info.hs = (wk.hofs & 255) - c.hw * 256;
        info.vs = (wk.vofs & 255) - c.vw * 256;
        int allowed = strict ? 0 : c.compared / 32;
        // The game edits a room's tilemap in VRAM for an event (the burning
        // house, room 340: after the explosion on the stairs 32 of BG2's 630
        // probes show the debris, so the frame failed tile-mismatch and the
        // margins stayed black for the rest of the scene, user report round 10).
        // A sibling layer with the identical camera state that verifies the
        // same origin on its own (covered, unique, within its allowance)
        // proves the camera; this layer's extra mismatches are then local
        // edits (the margins show the room map there), up to a quarter.
        if (c.mismatched > allowed) {
            for (int sib = 1; sib <= 3; ++sib) {
                const auto& sw = work[sib];
                if (sib == bg || !sw.unique || sw.chosen < 0 || !same_camera(sib, bg)) continue;
                const auto& sc = sw.cands[sw.chosen];
                if (sc.dx != c.dx || sc.dy != c.dy || sc.hw != c.hw || sc.vw != c.vw) continue;
                if (!sc.covered || sc.mismatched > (strict ? 0 : sc.compared / 32)) continue;
                allowed = c.compared / 4;
                g_edited[bg] = {true, m.u16(0x0200C3AC), m.u32(kGame + 0x9D10), c.base_x, c.base_y, c.mismatched};
                break;
            }
        }
        // (round 51; the user) The same house, Flint
        // leaving with Fuel: the edited BG2 (the furniture, the debris) then
        // slides down on its own as the house falls, 1/16 px per frame under a
        // shake of 4 px, while BG3 (the floor) stands: no layer shares its
        // camera any more and the margins stayed black for the last 230 frames
        // of the scene and its fade. Edits proven by the rule above stay proven
        // from frame to frame while the layer's own origin is the only good
        // one (the others at least half again as wrong) and moves less than
        // half a metatile per frame (another origin is a whole one away). The
        // camera layer has verified by itself (anchored).
        // MOTHER3_WS_EDITED_DRIFT=0: off.
        if (c.mismatched > allowed && bg != main_bg_ && anchored) {
            static const bool drift_on = [] { const char* e = std::getenv("MOTHER3_WS_EDITED_DRIFT"); return !(e && *e == '0'); }();
            auto& ed = g_edited[bg];
            const std::uint32_t fc = m.u32(kGame + 0x9D10);
            if (drift_on && ed.on && ed.room == m.u16(0x0200C3AC) && fc - ed.frame <= 2u && wk.unique && wk.chosen == wk.best &&
                c.covered && c.mismatched <= c.compared / 4 && c.mismatched <= ed.mismatched + c.compared / 16 &&
                2 * wk.runner_up >= 3 * c.mismatched && std::abs(c.base_x - ed.base_x) < 8 && std::abs(c.base_y - ed.base_y) < 8) {
                static std::uint32_t told = 0;
                if (fc - told > 2u)
                    std::fprintf(stderr, "[mother3:view] edited bg%d drifts on its own: room=%u base=%d,%d %d/%d probes edited\n",
                                 bg, unsigned(ed.room), c.base_x, c.base_y, c.mismatched, c.compared);
                told = fc;
                allowed = c.mismatched;
                ed = {true, ed.room, fc, c.base_x, c.base_y, c.mismatched};
            }
        }
        // (round 26, slot 2; the user) The camera layer's state stepped a
        // metatile while the ring still holds the previous window, its incoming
        // edge row or column not streamed yet at the frame start: the one-
        // metatile lag origin explains every probe but that edge (room 552, the
        // real window's present path: 27-54 of 651 mismatched, the runner-up
        // 92-119; allowed 20), so the frame failed tile-mismatch and the
        // re-open hysteresis pillarboxed 4 frames, every few steps of a walk.
        // A unique lag origin (one metatile, the others at least twice as
        // wrong) with at most 1/8 of its probes on the unstreamed edge locks.
        // MOTHER3_WS_STREAM_LAG=0: off.
        if (c.mismatched > allowed && bg == main_bg_ && !strict) {
            static const bool stream_lag = [] { const char* e = std::getenv("MOTHER3_WS_STREAM_LAG"); return !(e && *e == '0'); }();
            if (stream_lag && wk.chosen == wk.best && (c.dx || c.dy) && std::abs(c.dx) <= 1 && std::abs(c.dy) <= 1 && c.covered &&
                c.mismatched <= c.compared / 8 && wk.runner_up != (1 << 30) && wk.runner_up >= 2 * c.mismatched)
                allowed = c.mismatched;
        }
        // MOTHER3_WS_LOCKDBG=1 (debugging): the failing layer's candidates.
        static const bool lockdbg = [] { const char* e = std::getenv("MOTHER3_WS_LOCKDBG"); return e && *e == '1'; }();
        // (round 44) A camera moving over a flat stretch (every origin fits,
        // exactly) right after a verified frame: the one at the EWRAM camera.
        const bool flat = prev_ready && !strict && c.mismatched == 0 && c.covered && c.dx == 0 && c.dy == 0;
        const char* fail = c.mismatched > allowed ? "tile-mismatch"
                         : (ambiguous && !flat) || chosen_distance > 24 ? "ambiguous-origin" : "";
        if (lockdbg && *fail) {
            std::fprintf(stderr, "[mother3:lockdbg] bg%d %s mt=%d,%d pos=%d,%d off=%d,%d ofs=%d,%d cam=%d,%d chosen=%d dist=%d "
                         "amb=%d unique=%d ties=%d runner=%d\n", bg, fail, wk.state[0], wk.state[1], wk.state[2],
                         wk.state[3], wk.state[4], wk.state[5], wk.hofs, wk.vofs, wk.cam_x, wk.cam_y, wk.chosen,
                         chosen_distance, ambiguous, wk.unique ? 1 : 0, wk.ties, wk.runner_up);
            for (int i = 0; i < wk.count; ++i) {
                const auto& k = wk.cands[i];
                std::fprintf(stderr, "[mother3:lockdbg]   d%d,%d w%d%d base=%d,%d cmp=%d mis=%d cov=%d\n", k.dx, k.dy, k.hw,
                             k.vw, k.base_x, k.base_y, k.compared, k.mismatched, k.covered ? 1 : 0);
            }
        }
        return fail;
    };
    // Pass 2b: classify. The camera layer (gGame+0xE, the true room map) must
    // lock; it alone decides whether the frame is a verified field. Every other
    // enabled BG is:
    //  * Wrap: a layer with its own camera (not the camera layer's state:
    //    autoscrolled weather, screen-fixed effects) whose whole 256x256 map is
    //    resident in its screenblock (ring_resident). The margins sample the
    //    hardware ring itself (kWsTilemapKeepWrapped), the exact periodic
    //    continuation. Before, the rain layer was locked like a room map: its
    //    repetitive pattern verified only by chance (weak-unique /
    //    ambiguous-origin / tile-mismatch on most frames), so the margins were
    //    black, opened for a frame now and then, and the placement alternated
    //    hold/track (8-px easing slides with a still camera);
    //  * Room: it locks (uniquely, or through a sibling with the identical
    //    camera state): margins from its map, as before;
    //  * Drop: it cannot be continued but is a translucent effect layer (an
    //    alpha-blend first target, BLDCNT effect 1): the margins show the world
    //    without it instead of going black;
    //  * otherwise the frame fails closed with that layer's reason.
    // Without an enabled camera layer every enabled BG must lock (as before).
    const unsigned bldcnt = m.io16(0x50);
    auto translucent = [&](int bg) { return ((bldcnt >> 6) & 3) == 1 && (bldcnt & (1u << bg)); };
    anchored = main_bg_ >= 1 && main_bg_ <= 3 && work[main_bg_].enabled;
    if (anchored) {
        const char* why = resolve(main_bg_);
        if (*why && (held & (1u << main_bg_))) {
            // A held (switched-off) camera layer that does not verify is off,
            // as without the hold: the frame locks from the layers still on.
            work[main_bg_] = Work{};
            layers_[main_bg_] = FieldLayerInfo{};
            layers_[main_bg_].strict = strict;
            held &= ~(1u << main_bg_);
            was_room_[main_bg_] = false;
            anchored = false;
        } else if (*why) {
            reason_ = why;
            if (!std::strcmp(why, "bgcnt") || !std::strcmp(why, "bg-without-map")) status_ = ViewStatus::Unsupported;
            return status_;
        }
    }
    int active = 0;
    for (int bg = 1; bg <= 3; ++bg) {
        auto& wk = work[bg];
        auto& info = layers_[bg];
        if (!wk.enabled) continue;
        const char* why = bg == main_bg_ ? "" : resolve(bg);
        if (anchored && bg != main_bg_) {
            // A ring-resident layer with its own camera is wrapped even on the
            // frames where its own lock happens to verify (the rain pattern
            // does now and then), so it never flips between two
            // continuations. (Layer state +0x35 bit 6 is set on the rain
            // layer, 0x41/0x40, and clear on the room layers measured, 0x01;
            // a variant that wrapped only flagged or unresolved layers still
            // turned the rain into a Room layer for one frame, f105275 of the
            // rain test, so the flag is not used.)
            const bool sibling = same_camera(bg, main_bg_);
            if (!sibling && wk.sized) {
                Layer layer{m};
                if (layer.load(bg - 1) && (ring_resident(layer, wk.vmap, strict, wk.state[0], wk.state[1]) ||
                                           (translucent(bg) && texture_ring(layer, wk.vmap)))) {
                    info = FieldLayerInfo{};
                    info.strict = strict;
                    info.mode = LayerMode::Wrap;
                    info.hofs = wk.hofs;
                    info.vofs = wk.vofs;
                    info.spot = spot_ring(wk.vmap, &info.spot_entry, &info.spot_cx, &info.spot_cy) &&
                                solid_tile(m, m.io16(0x08 + 2 * bg), info.spot_entry);
                    // (round 38) the cloud ring of room 233 is the game's
                    // 22-row window: margin rows outside it from the map.
                    if (cloud_rows_enabled() && !info.spot) {
                        const unsigned room = m.u16(0x0200C3AC);
                        for (const auto& w : kWindowRings) {
                            if (unsigned(w.room) != room || w.bg != bg) continue;
                            const std::uint32_t st = kLayerState + 0x38u * unsigned(bg - 1);
                            const char* why = "";
                            const int top = window_ring_rows(layer, wk.vmap, wk.vofs, wk.state[1], m.s16(st + 0xA),
                                                             w.pan_shift_tiles, &window_rows_[bg], &why);
                            if (top >= 0) {
                                info.window_ring = true;
                                info.win_top_px = top;
                            } else {
                                static int logged = 0;
                                if (logged++ < 8)
                                    std::fprintf(stderr, "[mother3:view] window-ring off bg%d room %u reason=%s vofs=%d mty=%d\n",
                                                 bg, room, why, wk.vofs, wk.state[1]);
                            }
                        }
                    }
                    continue;
                }
            }
            // (round 28, user slot 5) room 429: as
            // the camera jumps to its bound at the hand-over, the sky layer
            // (BG3, its own camera) fails its lock for 2 frames (tile-mismatch
            // d1,1, then weak-unique) while the camera layer locks; the whole
            // output was pillarboxed and the re-open hysteresis kept it black
            // 4 frames more. A layer that was a Room layer and fails for at
            // most 3 frames in a row is dropped for those frames (the margins
            // show the world without it, its backdrop the sky colour). Only in
            // room 429 (a shared rule needs a whole-game sweep first).
            // MOTHER3_WS_LAYER_GLITCH=0: off.
            static const bool glitch_on = [] { const char* e = std::getenv("MOTHER3_WS_LAYER_GLITCH"); return !(e && *e == '0'); }();
            // (round 31, slot 6; the user) room 67's ropeway: on the ride's last frames the
            // game streams a tree band (BG1) no origin of the room map explains
            // (weak-unique from f237) while the sky (camera layer) locks and the
            // room fades out (gGame.mode 7, ~12 frames): the trees keep their
            // last verified placement through that fade.
            const unsigned glitch_room = m.u16(0x0200C3AC);
            const bool rope_fade = glitch_room == kRopewayRoom && m.u8(kGame) == 7 && ropeway_ext(m);
            if (*why && glitch_on && was_room_[bg] && glitch_[bg] < (rope_fade ? 40 : 3) &&
                (glitch_room == 429 || rope_fade) && last_room_[bg].active) {
                // (its backdrop is black there: dropped, the sky beside the
                // picture went black for those 2 frames) the layer keeps its
                // last verified placement, at most a pixel or two off
                ++glitch_[bg];
                info = last_room_[bg];
                info.strict = strict;
                // (round 31b) the ropeway's trees go on scrolling while held:
                // the placement follows the hardware scroll (its step this
                // frame, the 16-px map shifts wrapped out), so the margins'
                // trees stay joined to the native ones (held still, they made
                // a step at the native edge on the fade's last frames).
                if (rope_fade) {
                    auto wrap16 = [](int d) { return ((d % 16) + 24) % 16 - 8; };
                    const int dh = wrap16(int(wk.hofs & 511) - int(info.hofs & 511));
                    const int dv = wrap16(int(wk.vofs & 511) - int(info.vofs & 511));
                    info.base_x += dh; info.base_y += dv;
                    info.hs += dh; info.vs += dv;
                    info.hofs = wk.hofs; info.vofs = wk.vofs;
                    last_room_[bg] = info;
                }
                continue;
            }
            if (!*why) glitch_[bg] = 0;
            // (round 38, user slot 8) room 261, the limo's
            // takeoff: the game unloads the limo layer's map (BG2, layer state
            // +0x35 bit 0 cleared) one frame before DISPCNT switches BG2 off.
            // That frame failed bg-without-map, the whole output was
            // pillarboxed and the re-open hysteresis kept it black 3 frames
            // more. A layer that was a Room layer on the frame before and whose
            // native 240x160 picture draws nothing at all (measured at film
            // f6339: 0 of 600 tiles) is dropped for that frame: invisible by
            // construction. Only in room 261. MOTHER3_WS_UNMAP_DROP=0: off.
            static const bool unmap_drop = [] { const char* e = std::getenv("MOTHER3_WS_UNMAP_DROP"); return !(e && *e == '0'); }();
            if (*why && unmap_drop && !std::strcmp(why, "bg-without-map") && was_room_[bg] &&
                glitch_room == kUnmapDropRoom && native_layer_empty(m, bg)) {
                info = FieldLayerInfo{};
                info.strict = strict;
                info.mode = LayerMode::Drop;
                continue;
            }
            if (*why && translucent(bg)) {
                static const bool dropdbg = [] { const char* e = std::getenv("MOTHER3_WS_LOCKDBG"); return e && *e == '1'; }();
                if (dropdbg) {
                    const auto& a = work[bg].state; const auto& b = work[main_bg_].state;
                    std::fprintf(stderr, "[mother3:lockdbg] bg%d drop (%s): state %d,%d,%d,%d,%d,%d ofs %d,%d | main bg%d "
                                 "state %d,%d,%d,%d,%d,%d ofs %d,%d best=%d chosen=%d ties=%d unique=%d\n", bg, why, a[0], a[1],
                                 a[2], a[3], a[4], a[5], work[bg].hofs, work[bg].vofs, main_bg_, b[0], b[1], b[2], b[3], b[4],
                                 b[5], work[main_bg_].hofs, work[main_bg_].vofs, work[bg].best, work[bg].chosen, work[bg].ties,
                                 work[bg].unique ? 1 : 0);
                }
                info = FieldLayerInfo{};
                info.strict = strict;
                info.mode = LayerMode::Drop;
                continue;
            }
        }
        if (*why && (held & (1u << bg))) {
            // A held (switched-off) layer that does not verify is simply off.
            info = FieldLayerInfo{};
            info.strict = strict;
            held &= ~(1u << bg);
            continue;
        }
        if (*why) {
            reason_ = why;
            if (!std::strcmp(why, "bgcnt") || !std::strcmp(why, "bg-without-map")) status_ = ViewStatus::Unsupported;
            return status_;
        }
        info.active = true;
        info.mode = LayerMode::Room;
        ++active;
    }
    for (int bg = 1; bg <= 3; ++bg)
        if (!(held & (1u << bg)))
            was_room_[bg] = layers_[bg].mode == LayerMode::Room;
    for (int bg = 1; bg <= 3; ++bg)
        if (layers_[bg].mode == LayerMode::Room && layers_[bg].active && !glitch_[bg]) last_room_[bg] = layers_[bg];
    margin_only_ = held | kept_blank;
    if (!active) { reason_ = "no-layers"; return status_; }
    for (int bg = 1; bg <= 3; ++bg)
        if (kept_blank & (1u << bg)) { layers_[bg] = left_room_[bg]; layers_[bg].strict = strict; }
    memory_ = m;
    strip_y_ = kNoStripRow;
    strip_rows_ = 0;
    room_ = main_bg_ >= 1 && main_bg_ <= 3 ? measure_room(m, main_bg_, layers_[main_bg_]) : RoomExtent{};
    grave_ = room_.valid && room_.map_w == 512 && grave_ext(m);
    ropeway_ = room_.valid && ropeway_ext(m);
    tower_ = room_.valid && tower_ext(m);
    // (round 28, slot 6) the airship's top (kShipEntry)
    ship_ = room_.valid && ship_enabled() && m.u16(0x0200C3AC) == kShipRoom && layers_[1].active &&
            layers_[1].mode == LayerMode::Room && ship_map(m);
    {
        const unsigned room = m.u16(0x0200C3AC);
        // (gGame.mode 2: the camera layer, the field, is blank; the sky is on)
        const bool sky_alone = any_mode && m.u8(kGame) == 2 && layers_[3].active && layers_[3].mode == LayerMode::Room;
        sky_ = (room_.valid || sky_alone) && sky_enabled() && (room == 68 || room == 69) && (m.u8(kGame + 0x11) & 0x20) &&
               (m.u8(kGame + 0x1C + 4 * 2) >> 6) == 1;
    }
    status_ = ViewStatus::Ready;
    ready_last_ = true;
    return status_;
}

bool FieldView::layer_camera(const ViewMemory& m, int bg, std::array<int, 6>* out) {
    const std::uint32_t state = kLayerState + 0x38u * std::uint32_t(bg - 1);
    Layer layer{m};
    if (!(m.u8(state + 0x35) & 1) || !layer.load(bg - 1)) return false;
    *out = {m.s16(state), m.s16(state + 2), m.s16(state + 4), m.s16(state + 6), m.s16(state + 0xC), m.s16(state + 0xE)};
    return true;
}

void FieldView::take_over(const ViewMemory& m, const FieldView& field) {
    for (int bg = 1; bg <= 3; ++bg) {
        left_room_[bg] = FieldLayerInfo{};
        const auto& l = field.last_room_[bg];
        if (field.was_room_[bg] && l.active && l.mode == LayerMode::Room && native_layer_empty(m, bg) &&
            layer_camera(m, bg, &left_camera_[bg]))
            left_room_[bg] = l;
    }
}

// Room the camera (main) layer can show, in that layer's world px:
//   * the guest's camera bounds, layer state +0x10..+0x16 = {x, y, w, h}:
//     sub_0801A5C0 copies them for the main layer (gGame+0xE bits 6-7) and the
//     follow-camera step sub_0800F99C only scrolls while the camera top-left
//     stays in [x, x+w] x [y, y+h] (room 21: 0,0,528,864 = 768x1024 - 240x160).
//     At 240x160 the guest therefore shows [x, x+w+240) x [y, y+h+160);
//   * intersected with the main layer's map (bg_flags size) on a non-looping
//     axis, because outside the map there is nothing to draw;
//   * an axis that loops (layer flag or room flag gGame+0x11 bit 5/4) is
//     endless: no clamp on that axis.
// Bounds that are inconsistent (negative size, empty range) fall back to the
// map size. The clamp itself (clamp_native_offset) also widens the range to
// whatever the native picture shows, so it can never push the native picture
// off the surface even if the guest shows beyond its declared bounds.
RoomExtent FieldView::measure_room(const ViewMemory& m, int main_bg, const FieldLayerInfo& info) {
    RoomExtent r;
    if (main_bg < 1 || main_bg > 3 || !info.active) return r;
    Layer layer{m};
    if (!layer.load(main_bg - 1)) return r;
    const std::uint32_t state = kLayerState + 0x38u * std::uint32_t(main_bg - 1);
    for (int i = 0; i < 4; ++i) r.bounds[i] = m.s16(state + 0x10 + 2 * i);
    r.map_w = layer.w_mt * 16;
    r.map_h = layer.h_mt * 16;
    r.loop_x = layer.loop_x;
    r.loop_y = layer.loop_y;
    auto axis = [](int b, int size, int native, int map, int* lo, int* hi) {
        int a = b, z = b + size + native;
        bool from_bounds = size >= 0 && z > a;
        if (!from_bounds) { a = 0; z = map; }
        a = std::max(a, 0);
        z = std::min(z, map);
        if (z <= a) { a = 0; z = map; from_bounds = false; }
        *lo = a; *hi = z;
        return from_bounds;
    };
    const bool bx = axis(r.bounds[0], r.bounds[2], 240, r.map_w, &r.x0, &r.x1);
    const bool by = axis(r.bounds[1], r.bounds[3], 160, r.map_h, &r.y0, &r.y1);
    r.from_bounds = bx && by;
    // (round 23) Hinawa's grave: the authored scenery right of the map
    // (build_grave) makes the room 512 px wide; its left edge stays the map's.
    if (r.map_w == 256 && !r.loop_x && grave_ext(m)) {
        r.map_w = 512;
        r.x0 = 0;
        r.x1 = 512;
    }
    r.valid = true;
    return r;
}

// Camera of a loaded field room WITHOUT a verified lock: the main layer's
// EWRAM camera ((pos>>4) + the per-frame +0xC/+0xE offset, i.e. what the
// lock's tie-break uses) and the room extent. Used only to place the native
// picture while a room fades in (gGame.mode 6/7 are not verified field
// frames); the margins stay pillarboxed until a real lock. Fails unless the
// room is fully loaded and its main layer is on and backed by a map.
bool FieldView::predict(const ViewMemory& m, int* cam_x, int* cam_y, RoomExtent* room) {
    // gGame.mode 7 (MODE_LOAD_ROOM): gGame.cur_room can already name the next
    // room while its layer state still holds the previous camera (measured on
    // the stairs 103 -> 141: one such frame before the pending-load bit rose).
    if (!g_rom_ok || !m.ewram || m.u8(kEngineMode) > 7 || (m.u32(kPendingLoad) & 2) ||
        m.u8(kGame) == 7)
        return false;
    const int main_bg = int((m.u8(kGame + 0xE) >> 6) & 3) + 1;
    if (main_bg > 3) return false;
    const std::uint32_t state = kLayerState + 0x38u * std::uint32_t(main_bg - 1);
    if (!(m.u8(state + 0x35) & 1)) return false;
    FieldLayerInfo info;
    info.active = true;
    *room = measure_room(m, main_bg, info);
    if (!room->valid) return false;
    *cam_x = (m.s16(state + 4) >> 4) + m.s16(state + 0xC);
    *cam_y = (m.s16(state + 6) >> 4) + m.s16(state + 0xE);
    return true;
}

// Fills the margin tables for the native rect placed at (extra_left,
// extra_top) of the view. Requires a Ready lock() of this frame.
ViewStatus FieldView::place(int extra_left, int extra_top) {
    mask_active_ = false;
    anim_rect_count_ = 0;
    if (status_ != ViewStatus::Ready) return status_;
    if (grave_) build_grave();
    // (round 28) where the sunflower sky's picture sits in BG3's ring: the
    // row whose column-0 entry is tile 0x240 (picture row 16 px)
    sky_row0_ = -1;
    if (sky_ && memory_.vram && memory_.io) {
        const unsigned sb = (memory_.io16(0x0E) >> 8) & 31u;
        for (int r = 0; r < 32; ++r) {
            const std::uint32_t at = sb * 0x800u + std::uint32_t(r * 32) * 2u;
            if (((memory_.vram[at] | (memory_.vram[at + 1] << 8)) & 0x3FF) == 0x240) { sky_row0_ = (r * 8 - 16) & 255; break; }
        }
    }
    // Live animation slots and the room-map cells they rewrite (tile()):
    // slot +0x14 bit 0 live, +0x0C the first cell in a layer's room map,
    // width - 1 in bits 12-16 and rows - 1 in bits 17-21 of the u32 at +0x14
    // (sub_08012FBC). Room 350's projector: slot 0, layer 1, 3x2 cells at
    // (10, 7).
    {
        static const bool live_anim = [] { const char* e = std::getenv("MOTHER3_WS_LIVE_ANIM"); return !(e && *e == '0'); }();
        constexpr std::uint32_t kSlots = kGame + 0x5D60;
        if (live_anim && memory_.bytes(kSlots, 20 * 0x18)) {
            for (int i = 0; i < 20; ++i) {
                const std::uint32_t slot = kSlots + 0x18u * std::uint32_t(i);
                if (!(memory_.u8(slot + 0x14) & 1)) continue;
                const std::uint32_t first = memory_.u32(slot + 0xC), dims = memory_.u32(slot + 0x14);
                for (int bg = 1; bg <= 3; ++bg) {
                    if (!layers_[bg].active) continue;
                    Layer l{memory_};
                    if (!l.load(bg - 1)) continue;
                    const std::uint32_t end = l.map + 2u * std::uint32_t(l.w_mt * l.h_mt);
                    if (first < l.map || first >= end || ((first - l.map) & 1u)) continue;
                    const std::uint32_t d = (first - l.map) / 2u;
                    AnimRect r;
                    r.bg = bg;
                    r.cx = int(d % std::uint32_t(l.w_mt));
                    r.cy = int(d / std::uint32_t(l.w_mt));
                    r.w = int((dims >> 12) & 0x1F) + 1;
                    r.h = int((dims >> 17) & 0x1F) + 1;
                    r.map = l.map; r.table = l.table; r.map_w = l.w_mt; r.map_h = l.h_mt;
                    r.loop_x = l.loop_x; r.loop_y = l.loop_y;
                    anim_rects_[std::size_t(anim_rect_count_++)] = r;
                    break;
                }
            }
        }
    }
    left_ = std::clamp(extra_left, 0, width_ - 240);
    top_ = std::clamp(extra_top, 0, height_ - 160);
    ship_entry();   // (round 28, slot 6) the airship's entrance lift (needs top_)
    limo_drive();   // (round 38, slot 7) room 228's limousine drives in (needs left_)
    for (auto& s : shift_) s.valid = false;
    for (auto& r : row_cache_) r.y = 1 << 30;
    for (auto& t : tile_memo_) t.y = 1 << 30;
    for (int bg = 1; bg <= 3; ++bg) {
        const auto& info = layers_[bg];
        if (!info.active) continue;
        Layer layer{memory_};
        layer.load(bg - 1);
        void_from_[bg] = 0;
        // (round 44) A room layer's map ends where its padding starts
        // (Layer::used_extent), while the native picture stays inside that
        // part. MOTHER3_WS_USED_MAP=0: the map's full size.
        {
            static const bool used_on = [] { const char* e = std::getenv("MOTHER3_WS_USED_MAP"); return !(e && *e == '0'); }();
            if (used_on && info.mode == LayerMode::Room) {
                int w = 0, h = 0;
                layer.used_extent(&w, &h);
                // Room 418: the camera goes up to 16 px past the void, a black
                // strip at the GBA screen's right edge too; the void goes on
                // over it (native_stale), or the margin would turn from grey
                // to black there.
                const bool whole = memory_.u16(0x0200C3AC) == kPaddedVoidRoom;
                if (!layer.loop_x && w >= 16 && (whole || info.base_x + 240 <= w * 16)) layer.w_use = w;
                if (!layer.loop_y && h >= 16 && info.base_y + 160 <= h * 16) layer.h_use = h;
                if (whole && layer.w_use < layer.w_mt) void_from_[bg] = layer.w_use * 16;
            }
        }
        layer.clamp_bottom = clamp_bottom_room(memory_);   // round 38: below room 256's map
        // (round 40; the user) Room 447, the end of the
        // world: the island in the sea on a 256-px map; beyond it the room's
        // void (black bars). Its sky and sea (BG3) and the wave band (BG2) are
        // seamless across the map's width: they go on around it, as a wider
        // screen would show the map wrapped. BG1, the tornadoes, does not (no
        // invented ones). MOTHER3_WS_WRAP_447=0: the black bars.
        {
            static const bool wrap447 = [] { const char* e = std::getenv("MOTHER3_WS_WRAP_447"); return !(e && *e == '0'); }();
            if (wrap447 && memory_.u16(0x0200C3AC) == 447 && (bg == 2 || bg == 3)) {
                layer.loop_x = true;
                layer.isle447 = bg == 3;   // (no copy of the island at the sides)
                layer.waves447 = bg == 3 && sea_waves(memory_);
            }
        }
        layer.enable_edge_fill();
        // Solid edge cells only for a layer with its own camera (a parallax
        // sky: the snow mountain's BG3 at 519,341 under BG2 at 528,331), never
        // the room's own layers (same origin as the camera layer), per axis.
        {
            const bool own = main_bg_ >= 1 && main_bg_ <= 3 && bg != main_bg_;
            layer.solid_x = own && info.base_x != layers_[main_bg_].base_x;
            layer.solid_y = own && info.base_y != layers_[main_bg_].base_y;
        }
        layer.enable_picture(memory_.u16(0x0200C3AC));   // gGame.cur_room
        // (round 28, user slots 7/9) the sunflower field of chapter 6, rooms
        // 68/69: the room loops (gGame+0x11 bit 5), its maps are 768/2048 px
        // wide. BG3, the sky, is fixed to the screen on x (HOFS -3/-4) and its
        // picture is map columns 0..31 (tiles 0x40.. in order, the ring); the
        // margins showed the empty columns beyond it, black. Its column 31
        // starts with a straight vertical cut (sky, then a cloud's edge at
        // x 249), so a wrap drew a cut cloud: columns 0..30 are mirrored about
        // their edges instead (x 0 cuts the big cloud, x 248 is sky: both
        // continue without a seam; the 4 px of column 31 the native picture
        // shows at its left edge are cloud, as the mirrored column 0). BG2 of room 69
        // left of x 0 showed the map's far end (sunflowers) beside the sea of
        // clouds the field ends in; it is the clouds mirrored about x 0.
        // MOTHER3_WS_SUNFLOWER=0: off.
        {
            static const bool sunflower = [] { const char* e = std::getenv("MOTHER3_WS_SUNFLOWER"); return !(e && *e == '0'); }();
            const unsigned room = memory_.u16(0x0200C3AC);
            if (sunflower && (room == 68 || room == 69) && layer.loop_x) {
                if (bg == 3 && (memory_.u8(kGame + 0x1C + 4 * 2) >> 6) == 1) layer.mirror_cols = 31;
                if (bg == 2 && room == 69) layer.mirror_left = true;
            }
        }
        // A layer fixed to the screen on an axis: its map edge beyond the
        // native picture is mirrored instead of left see-through (the smoke
        // overlay, see enable_screen_continuation). Never the camera layer.
        if (bg != main_bg_) layer.enable_screen_continuation();
        // (round 28, user slot 6; the user) Room 214, the airship's rope ladder: BG1 (the translucent
        // clouds in front) and BG3 (sky and clouds), 512x512 maps looping on x
        // (callback), keep VOFS 8 while the ship (BG2, the camera layer) moves:
        // their map row 0 is always native row -8, although their bg_flags say
        // vertical type 0. When the ship sits at camera y 32 (the rope snake lets
        // go and the ship flies off, film f7680-7860) the native picture is at
        // output row 28 and the margin rows 16..19 lie above map row 0: BG3's
        // solid sky cells continued there, its cloud cells and BG1 did not, so
        // every cloud touching map row 0 ended in a straight cut at output row
        // 20 with black notches above it. Natively those rows are under the
        // letterbox. Both layers' top edge is mirrored as for a screen-fixed
        // axis (row -1 = row 0 flipped, ...). MOTHER3_WS_SHIP_CLOUDS=0: off.
        {
            static const bool ship_clouds = [] { const char* e = std::getenv("MOTHER3_WS_SHIP_CLOUDS"); return !(e && *e == '0'); }();
            if (ship_clouds && memory_.u16(0x0200C3AC) == 214 && (bg == 1 || bg == 3) && bg != main_bg_ && !layer.loop_y)
                layer.mirror_y = true;
        }
        // A per-line scroll table (LineScroll) shifts rows by up to its
        // largest offset: that many more columns, folded at the map edge.
        const bool wave = (scroll_.bgs & (1u << bg)) != 0;
        if (wave) layer.enable_line_scroll_mirror();
        const int wave_cols = wave ? (std::min(scroll_.max_shift[bg], kMaxLineShift) + 7) / 8 : 0;
        // Fill the margin table: world tile = floor8(base + screen px), plus
        // kSlackTiles around the view for a scroll written mid-frame.
        const int first_col = floor_div(info.base_x - left_, 8) - kSlackTiles - wave_cols;
        const int last_col = floor_div(info.base_x + width_ - left_ - 1, 8) + kSlackTiles + wave_cols;
        const int first_row = floor_div(info.base_y - top_, 8) - kSlackTiles;
        const int last_row = floor_div(info.base_y + height_ - top_ - 1, 8) + kSlackTiles;
        if (last_col - first_col >= kColumns || last_row - first_row >= kRows) {
            status_ = ViewStatus::Unverified; reason_ = "table"; return status_;
        }
        first_col_[bg] = first_col; first_row_[bg] = first_row;
        table_cols_[bg] = last_col - first_col + 1; table_rows_[bg] = last_row - first_row + 1;
        // A native pixel (native_stale) never takes an edge filler beyond the
        // map, but an axis continued by mirroring the layer's own tiles is
        // unbounded: the smoke of the burning house (room 340, VOFS -3 while
        // the screen shakes) showed its 3 unstreamed top rows see-through, a
        // straight gap across the clouds between them and the mirrored rows
        // above the native picture (user report round 10).
        const bool mx = layer.mirror_x && layer.fill_x[0] < 0 && layer.fill_x[1] < 0;
        const bool my = layer.mirror_y && layer.fill_y[0] < 0 && layer.fill_y[1] < 0;
        // (round 51; the user, on the lightning over the forest) A picture room's sides go
        // on by its recipe (enable_picture), so its x axis is unbounded as well:
        // each strike shakes the camera 1-2 px left of the map (HOFS -1), and
        // the picture's first column showed the map's other side, a line down
        // the middle of the mirrored forest. MOTHER3_WS_PICTURE_SHAKE=0: old.
        static const bool picture_shake = [] { const char* e = std::getenv("MOTHER3_WS_PICTURE_SHAKE"); return !(e && *e == '0'); }();
        const bool px = picture_shake && layer.picture != nullptr;
        map_tiles_[bg] = {layer.loop_x || mx || px || void_from_[bg] ? 0 : layer.w_use * 2, layer.loop_y || my ? 0 : layer.h_use * 2};
        auto& table = tiles_[bg];
        for (int ty = first_row; ty <= last_row; ++ty) for (int tx = first_col; tx <= last_col; ++tx) {
            std::uint16_t e;
            // Outside a non-looping room there is no map: leave it see-through
            // (lower layers / backdrop), like the game's own empty cells,
            // unless that map edge is a uniform filler (enable_edge_fill).
            table[(ty - first_row) * kColumns + (tx - first_col)] = layer.entry(tx, ty, &e) ? e : kNoEntry;
        }
        // (round 38, slot 7) the parked limousine with its tyres (limo_drive)
        if (bg == 1 && limo_tyres_) {
            static constexpr int kTyre[4][3] = {{10, 18, 0x2E43}, {11, 18, 0x2E44}, {20, 18, 0x2E83}, {21, 18, 0x2E84}};
            for (const auto& t : kTyre)
                for (unsigned q = 0; q < 4; ++q) {
                    const int tx = t[0] * 2 + int(q & 1), ty = t[1] * 2 + int(q >> 1);
                    if (tx < first_col || tx > last_col || ty < first_row || ty > last_row) continue;
                    table[(ty - first_row) * kColumns + (tx - first_col)] = layer.decode(t[2], q);
                }
        }
    }
    if (ropeway_) build_ropeway();
    if (tower_) build_tower();
    build_snout();
    mask_sub_rooms();
    return status_;
}

// Sub-rooms (user request round 11): a map that holds several small rooms
// side by side in the map's void (the toilet stalls of rooms 817-830, 8 to
// 13 void tiles apart: natively only the current one is on screen) showed the
// next stall, its NPC included, in the margins.
//
// When the camera layer's map does not loop and is an interior surrounded by
// a dark void filler (the plain filler of at least three of its sides is the
// tileset's cell 0, one solid colour or empty, and that colour is dark), the
// whole map is analysed once per room (SubRoomMap): its non-void tiles (in
// any layer with the camera's origin) are grouped into clusters, two parts
// joining when fewer than kGap (7) void tiles separate them on either axis
// (Chebyshev distance, so diagonal gaps count like straight ones, and chains
// of nearby fragments join transitively). Each frame the clusters that have
// a tile in the native picture are this room; a margin tile of any other
// cluster is another room: the camera layer draws the void filler there, the
// other layers their own void filler (or nothing), and the object view
// clears its pixels too (sub_room_masked). Connectivity is judged on the
// whole map, not only on what the output shows (review: a U-shaped room whose
// joint is below the output was split).
// MOTHER3_WS_SUBROOMS=0 turns it off, MOTHER3_WS_SUBROOMS_DEBUG=1 logs it.
void FieldView::mask_sub_rooms() {
    mask_active_ = false;
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SUBROOMS"); return !(e && *e == '0'); }();
    static const bool dbg = [] { const char* e = std::getenv("MOTHER3_WS_SUBROOMS_DEBUG"); return e && *e == '1'; }();
    if (!on || status_ != ViewStatus::Ready || main_bg_ < 1 || main_bg_ > 3) return;
    const auto& main = layers_[main_bg_];
    if (!main.active || main.mode != LayerMode::Room) return;
    Layer layer{memory_};
    if (!layer.load(main_bg_ - 1)) return;
    if (layer.loop_x || layer.loop_y) return;
    layer.enable_edge_fill();
    const std::uint16_t room = memory_.u16(0x0200C3AC);
    // (round 40; the user) The toilet stalls
    // 817-829 show their neighbours again; room 830 (the Ultimate Chimera's,
    // sprite 0x109) is always masked: its fade-in (a palette fade: one step
    // has every colour alike) read as a bright room and unmasked it for the
    // rest of the visit on the fade's view, 7 frames of the next stalls.
    // MOTHER3_WS_STALLS_OPEN=0: as before.
    static const bool stalls_open = [] { const char* e = std::getenv("MOTHER3_WS_STALLS_OPEN"); return !(e && *e == '0'); }();
    if (stalls_open && room >= 817 && room <= 829) return;
    const bool always = stalls_open && room == 830;
    if (room != sub_seen_room_) { sub_seen_room_ = room; sub_bright_ = false; }
    if (sub_bright_ && !always) return;
    // A tile that draws nothing (4bpp, all pixels index 0), cached per layer.
    std::array<std::array<std::int8_t, 1024>, 4> empty{};
    for (auto& a : empty) a.fill(-1);
    auto empty_tile = [&](int bg, std::uint16_t e) {
        auto& c = empty[std::size_t(bg)][std::size_t(e & 0x3FF)];
        if (c < 0) {
            const unsigned cnt = memory_.io16(0x08 + 2 * bg);
            const std::uint32_t at = ((cnt >> 2) & 3) * 0x4000u + (e & 0x3FFu) * 32u;
            c = 1;
            if ((cnt & 0x80) || at + 32 > 0x10000 || !memory_.vram) c = 0;
            else for (std::uint32_t k = 0; k < 32 && c; ++k) if (memory_.vram[at + k]) c = 0;
        }
        return c == 1;
    };
    // The void is the tileset's cell 0 (the record the maps fill their
    // outside with: the stalls' dark grey, plain=0 on every side) when it is
    // one solid colour or draws nothing. Any other filler is not a void: on
    // open maps the edge filler is grass.
    auto void_cell0 = [&](const Layer& l, int bg, int cell) {
        if (cell < 0 || !l.same_look(cell, 0)) return false;
        if (l.solid_cell(cell)) return true;
        for (unsigned q = 0; q < 4; ++q) if (!empty_tile(bg, l.decode(cell, q))) return false;
        return true;
    };
    int void_cell = -1, sides = 0;
    const int cands[4] = {layer.plain_x[0], layer.plain_x[1], layer.plain_y[0], layer.plain_y[1]};
    for (int s = 0; s < 4; ++s) {
        if (!void_cell0(layer, main_bg_, cands[s])) continue;
        if (void_cell < 0) void_cell = cands[s];
        ++sides;
    }
    if (dbg)
        std::fprintf(stderr, "[mother3:subrooms] room=%u main=bg%d plain=%d,%d,%d,%d void=%d sides=%d\n", unsigned(room),
                     main_bg_, cands[0], cands[1], cands[2], cands[3], void_cell, sides);
    if (void_cell < 0 || sides < 3) return;
    const std::uint16_t vent = layer.decode(void_cell, 0);
    // The void is dark: its colour (the solid tile's, or the backdrop when it
    // draws nothing) at most a quarter as bright as the brightest BG colour.
    // Relative, so a fade to black keeps the verdict; open maps whose grass
    // is their cell 0 (room 8: the flowers on it were hidden as "rooms") fail
    // it. A fade to white (or the first bright frame of a room that faded in
    // from black) can only fail it, and a room seen bright once stays
    // unmasked until the next room.
    if (memory_.pal && memory_.vram) {
        auto lum = [&](unsigned idx) {
            const unsigned c = memory_.pal[2 * idx] | (unsigned(memory_.pal[2 * idx + 1]) << 8);
            return int(c & 31) + int((c >> 5) & 31) + int((c >> 10) & 31);
        };
        int vl = lum(0);
        if (layer.solid_cell(void_cell)) {
            const unsigned cnt = memory_.io16(0x08 + 2 * main_bg_);
            const std::uint32_t at = ((cnt >> 2) & 3) * 0x4000u + (vent & 0x3FFu) * 32u;
            vl = lum(((vent >> 12) & 15u) * 16u + (memory_.vram[at] & 15u));
        }
        int top = 0;
        for (unsigned k = 0; k < 256; ++k) top = std::max(top, lum(k));
        if (dbg) std::fprintf(stderr, "[mother3:subrooms] void_lum=%d top_lum=%d\n", vl, top);
        if (vl * 4 > top && !always) { sub_bright_ = true; return; }
    }
    // Layers sharing the camera layer's origin (their tables may be offset
    // by a line-scroll wave: indexed by world tile below).
    std::array<int, 3> sib{};
    int ns = 0;
    unsigned sib_mask = 0;
    for (int bg = 1; bg <= 3; ++bg)
        if (layers_[bg].active && layers_[bg].mode == LayerMode::Room && layers_[bg].base_x == main.base_x &&
            layers_[bg].base_y == main.base_y && table_cols_[bg] > 0 && table_rows_[bg] > 0) {
            sib[std::size_t(ns++)] = bg;
            sib_mask |= 1u << bg;
        }
    // Each sibling layer's own filler (its edges' plain cell, when that is
    // cell 0 and solid or empty) counts as void too: the void can be drawn by
    // any layer. Masked cells take it (review: a sibling that draws the void
    // would otherwise leave a hole there).
    std::array<Layer, 4> sl{Layer{memory_}, Layer{memory_}, Layer{memory_}, Layer{memory_}};
    std::array<int, 4> sib_void{-1, -1, -1, -1};
    std::array<std::array<std::uint16_t, 4>, 4> sib_void_e{};
    for (int k = 0; k < ns; ++k) {
        const int bg = sib[std::size_t(k)];
        Layer& l = sl[std::size_t(bg)];
        if (!l.load(bg - 1)) return;
        l.enable_edge_fill();
        for (int c : {l.plain_x[0], l.plain_x[1], l.plain_y[0], l.plain_y[1]}) {
            if (c < 0) continue;
            if (!void_cell0(l, bg, c)) continue;
            sib_void[std::size_t(bg)] = c;
            for (unsigned q = 0; q < 4; ++q) sib_void_e[std::size_t(bg)][q] = l.decode(c, q);
            break;
        }
    }
    auto is_void = [&](std::uint16_t e, int bg) {
        if (e == kNoEntry) return true;
        if (bg == main_bg_ && (e & 0xF3FF) == (vent & 0xF3FF)) return true;
        if (sib_void[std::size_t(bg)] >= 0)
            for (unsigned q = 0; q < 4; ++q)
                if ((e & 0xF3FF) == (sib_void_e[std::size_t(bg)][q] & 0xF3FF)) return true;
        return empty_tile(bg, e);
    };
    // World content of tile (tx, ty) of the camera map in any sibling layer.
    const int W = layer.w_mt * 2, H = layer.h_mt * 2;
    auto world_solid = [&](int tx, int ty) {
        for (int k = 0; k < ns; ++k) {
            const int bg = sib[std::size_t(k)];
            const Layer& l = sl[std::size_t(bg)];
            if (tx < 0 || ty < 0 || tx >= l.w_mt * 2 || ty >= l.h_mt * 2) continue;   // outside its map: void
            const int v = l.map_cell(tx >> 1, ty >> 1);
            if (!is_void(l.decode(v, unsigned((ty & 1) * 2 + (tx & 1))), bg)) return true;
        }
        return false;
    };
    // Live table content of the camera table cell (x, y), any sibling.
    auto table_solid = [&](int x, int y) {
        const int tx = first_col_[main_bg_] + x, ty = first_row_[main_bg_] + y;
        for (int k = 0; k < ns; ++k) {
            const int bg = sib[std::size_t(k)];
            const int sx = tx - first_col_[bg], sy = ty - first_row_[bg];
            if (sx < 0 || sy < 0 || sx >= table_cols_[bg] || sy >= table_rows_[bg]) continue;
            if (!is_void(tiles_[std::size_t(bg)][std::size_t(sy * kColumns + sx)], bg)) return true;
        }
        return false;
    };
    const int cols = table_cols_[main_bg_], rows = table_rows_[main_bg_];
    if (cols <= 0 || rows <= 0 || W <= 0 || H <= 0) return;
    // Per-room analysis (cached on the room, the layers and their maps).
    bool same = sub_.valid && sub_.room == room && sub_.main_bg == main_bg_ && sub_.sib_mask == sib_mask &&
                sub_.w == W && sub_.h == H;
    for (int k = 0; k < ns && same; ++k) {
        const int bg = sib[std::size_t(k)];
        same = sub_.maps[bg] == sl[std::size_t(bg)].map && sub_.sizes[bg] == sl[std::size_t(bg)].w_mt * 256 + sl[std::size_t(bg)].h_mt;
    }
    ++sub_.age;
    // The map can change under the cache (a script edits it): the live
    // tables are compared with it on the map tiles the output shows, and a
    // disagreement rebuilds it (at most every 30 frames).
    if (same) {
        int bad = 0;
        for (int y = 0; y < rows && !bad; ++y)
            for (int x = 0; x < cols; ++x) {
                const int tx = first_col_[main_bg_] + x, ty = first_row_[main_bg_] + y;
                if (tx < 0 || ty < 0 || tx >= W || ty >= H) continue;
                if (table_solid(x, y) != (sub_.label[std::size_t(ty * W + tx)] >= 0)) { ++bad; break; }
            }
        if (bad && sub_.age >= 30) same = false;
        else if (bad) return;   // stale for now: no mask this frame
    }
    if (!same) {
        sub_.valid = true; sub_.room = room; sub_.main_bg = main_bg_; sub_.sib_mask = sib_mask; sub_.w = W; sub_.h = H;
        sub_.age = 0;
        for (int k = 0; k < ns; ++k) {
            const int bg = sib[std::size_t(k)];
            sub_.maps[bg] = sl[std::size_t(bg)].map;
            sub_.sizes[bg] = sl[std::size_t(bg)].w_mt * 256 + sl[std::size_t(bg)].h_mt;
        }
        const std::size_t n = std::size_t(W) * std::size_t(H);
        std::vector<std::uint8_t> solid(n, 0);
        for (int ty = 0; ty < H; ++ty)
            for (int tx = 0; tx < W; ++tx) solid[std::size_t(ty * W + tx)] = world_solid(tx, ty) ? 1 : 0;
        // Dilate by R tiles (Chebyshev, summed-area table): two solid tiles
        // fall in one 4-connected dilated component exactly when at most
        // 2R void tiles separate them on the larger axis (2R + 1 apart).
        constexpr int R = (kGap - 1) / 2;
        std::vector<int> sum(std::size_t(W + 1) * std::size_t(H + 1), 0);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                sum[std::size_t((y + 1) * (W + 1) + x + 1)] = solid[std::size_t(y * W + x)] +
                    sum[std::size_t(y * (W + 1) + x + 1)] + sum[std::size_t((y + 1) * (W + 1) + x)] -
                    sum[std::size_t(y * (W + 1) + x)];
        auto box = [&](int x, int y) {
            const int x0 = std::max(0, x - R), y0 = std::max(0, y - R);
            const int x1 = std::min(W, x + R + 1), y1 = std::min(H, y + R + 1);
            return sum[std::size_t(y1 * (W + 1) + x1)] - sum[std::size_t(y0 * (W + 1) + x1)] -
                   sum[std::size_t(y1 * (W + 1) + x0)] + sum[std::size_t(y0 * (W + 1) + x0)];
        };
        std::vector<std::int32_t> comp(n, -1);
        std::vector<int> queue;
        int labels = 0;
        for (int s = 0; s < int(n); ++s) {
            if (comp[std::size_t(s)] >= 0 || !box(s % W, s / W)) continue;
            comp[std::size_t(s)] = labels;
            queue.assign(1, s);
            for (std::size_t q = 0; q < queue.size(); ++q) {
                const int i = queue[q], x = i % W, y = i / W;
                const int nb[4][2] = {{x - 1, y}, {x + 1, y}, {x, y - 1}, {x, y + 1}};
                for (const auto& p : nb) {
                    if (p[0] < 0 || p[0] >= W || p[1] < 0 || p[1] >= H) continue;
                    const int j = p[1] * W + p[0];
                    if (comp[std::size_t(j)] >= 0 || !box(p[0], p[1])) continue;
                    comp[std::size_t(j)] = labels;
                    queue.push_back(j);
                }
            }
            ++labels;
        }
        sub_.label.assign(n, -1);
        for (std::size_t i = 0; i < n; ++i) if (solid[i]) sub_.label[i] = comp[i];
        sub_.labels = labels;
        if (dbg) {
            std::fprintf(stderr, "[mother3:subrooms] analysed room=%u map=%dx%d clusters=%d\n", unsigned(room), W, H, labels);
            for (int y = 0; y < H; ++y) {
                char line[300];
                int k = 0;
                for (int x = 0; x < W && k < 298; ++x) {
                    const int c = sub_.label[std::size_t(y * W + x)];
                    line[k++] = c < 0 ? '.' : char('A' + c % 26);
                }
                line[k] = 0;
                std::fprintf(stderr, "[mother3:subrooms] |%s|\n", line);
            }
        }
    }
    if (sub_.labels <= 1) return;   // one cluster: nothing to hide
    // Clusters with a tile in the native picture are this room.
    std::vector<std::uint8_t> kept(std::size_t(sub_.labels), 0);
    const int wx0 = floor_div(main.base_x, 8), wx1 = floor_div(main.base_x + 239, 8);
    const int wy0 = floor_div(main.base_y, 8), wy1 = floor_div(main.base_y + 159, 8);
    int nkept = 0;
    for (int ty = std::max(0, wy0); ty <= std::min(H - 1, wy1); ++ty)
        for (int tx = std::max(0, wx0); tx <= std::min(W - 1, wx1); ++tx) {
            const int c = sub_.label[std::size_t(ty * W + tx)];
            if (c >= 0 && !kept[std::size_t(c)]) { kept[std::size_t(c)] = 1; ++nkept; }
        }
    if (!nkept) return;   // nothing of the room in the native picture: no reference
    int masked = 0;
    masked_.fill(0);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const int tx = first_col_[main_bg_] + x, ty = first_row_[main_bg_] + y;
            if (tx < 0 || ty < 0 || tx >= W || ty >= H) continue;
            if (tx >= wx0 && tx <= wx1 && ty >= wy0 && ty <= wy1) continue;   // never inside the native picture
            const int c = sub_.label[std::size_t(ty * W + tx)];
            if (c < 0 || kept[std::size_t(c)]) continue;
            masked_[std::size_t(y * kColumns + x)] = 1;
            ++masked;
            for (int k = 0; k < ns; ++k) {
                const int bg = sib[std::size_t(k)];
                const int sx = tx - first_col_[bg], sy = ty - first_row_[bg];
                if (sx < 0 || sy < 0 || sx >= table_cols_[bg] || sy >= table_rows_[bg]) continue;
                tiles_[std::size_t(bg)][std::size_t(sy * kColumns + sx)] =
                    bg == main_bg_ ? vent
                    : sib_void[std::size_t(bg)] >= 0 ? sib_void_e[std::size_t(bg)][std::size_t((ty & 1) * 2 + (tx & 1))]
                                                     : kNoEntry;
            }
        }
    mask_active_ = masked > 0;
    if (dbg)
        std::fprintf(stderr, "[mother3:subrooms] siblings=%d voids=%d,%d,%d clusters=%d kept=%d masked=%d\n", ns,
                     sib_void[1], sib_void[2], sib_void[3], sub_.labels, nkept, masked);
}

bool FieldView::sub_room_masked(int screen_x, int screen_y) const {
    if (!mask_active_ || status_ != ViewStatus::Ready || main_bg_ < 1 || main_bg_ > 3) return false;
    const auto& main = layers_[main_bg_];
    const int x = floor_div(main.base_x + screen_x, 8) - first_col_[main_bg_];
    const int y = floor_div(main.base_y + screen_y, 8) - first_row_[main_bg_];
    if (x < 0 || y < 0 || x >= table_cols_[main_bg_] || y >= table_rows_[main_bg_]) return false;
    return masked_[std::size_t(y * kColumns + x)] != 0;
}

int clamp_native_offset(int cam, int view, int native, int default_offset, int lo, int hi, bool clamp_axis) {
    const int extra = view - native;
    if (extra <= 0) return 0;
    if (!clamp_axis || hi <= lo) return std::clamp(default_offset, 0, extra);
    // What the native picture shows is part of the room by definition (the
    // guest may show beyond its declared bounds: scripted pans, a shake at an
    // edge). Widening keeps the result inside [0, extra] in every case.
    lo = std::min(lo, cam);
    hi = std::max(hi, cam + native);
    int wide;  // world coordinate presented at view column/row 0
    if (hi - lo >= view) wide = std::clamp(cam - default_offset, lo, hi - view);
    else wide = lo - floor_div(view - (hi - lo), 2);  // smaller than the view: centre it
    return std::clamp(cam - wide, 0, extra);
}

// BG0 (text/UI) is never continued from a map. The one exception is a
// scanline the game covers edge to edge with opaque BG0 pixels: the
// cinematic letterbox bars and subtitle strips of cutscenes (gGame.mode 1)
// are such full-width BG0 strips. Leaving them native-only would show the
// field in the margins next to a black bar, so those scanlines repeat their
// uniform interior tile into both margins. Dialogue boxes, HUDs and anything
// with a transparent pixel on the line are not strips and stay native-only.
// Only native rows (0..159) are considered. This is the fallback for BG0
// layouts the HUD layout (mother3_hud_view.cpp) does not know: a known HUD
// frame marks BG0 as a HUD layer, which the PPU never samples outside the
// native picture, so this provider is not asked then.
//
// Evaluated per scanline at render time from the LIVE registers/VRAM: the
// game moves the bottom bar with a mid-frame BG0 change, so frame-start IO
// would put the margin bar 12 rows off the native one.
bool FieldView::strip_row(int y, std::uint16_t* left, std::uint16_t* right) const {
    const ViewMemory& m = memory_;
    if (!m.io || !m.vram) return false;
    const unsigned dispcnt = m.io16(0);
    // BG0 off, or windows active (they could mask BG0 per pixel): no strips.
    if (!(dispcnt & 0x100) || (dispcnt & 0xE000)) return false;
    const unsigned cnt = m.io16(0x08);
    // 8bpp, a non-32x32 map, or a mosaic the PPU would draw (see
    // mosaic_drawn: it draws none).
    if ((cnt & 0xC080) || mosaic_drawn(m, cnt)) return false;
    // A field layer drawn above BG0 would show through the strip.
    for (int bg = 1; bg <= 3; ++bg)
        if ((dispcnt & (0x100u << bg)) && (m.io16(0x08 + 2 * bg) & 3) < (cnt & 3)) return false;
    const std::uint32_t map = ((cnt >> 8) & 31) * 0x800u, chr = ((cnt >> 2) & 3) * 0x4000u;
    const int hofs = int(m.io16(0x10) & 0x1FF), vofs = int(m.io16(0x12) & 0x1FF);
    const int row = ((y + vofs) & 255) >> 3;
    auto entry_at = [&](int hx) -> std::uint16_t {
        const std::uint32_t at = map + (row * 32 + (((hx + hofs) & 255) >> 3)) * 2u;
        return static_cast<std::uint16_t>(m.vram[at] | (m.vram[at + 1] << 8));
    };
    // All 8 pixels of the entry's tile row on scanline y are opaque (4bpp).
    auto opaque = [&](std::uint16_t e) {
        int line = (y + vofs) & 7;
        if (e & 0x800) line = 7 - line;
        const std::uint32_t at = chr + (e & 0x3FFu) * 32u + std::uint32_t(line) * 4u;
        if (at + 4 > 0x10000) return false;  // BG tiles live in the first 64K
        for (int i = 0; i < 4; ++i)
            if (!(m.vram[at + i] & 0x0F) || !(m.vram[at + i] & 0xF0)) return false;
        return true;
    };
    for (int tx = 0; tx <= 30; ++tx)
        if (!opaque(entry_at(std::min(tx * 8, 239)))) return false;
    // Continue the strip with its INTERIOR entry, never the edge tiles (a box
    // edge tile has a white column, which repeated every 8 px as a dotted
    // line): the interior tile columns 1..28 must be one uniform entry.
    const std::uint16_t interior = entry_at(8);
    for (int tx = 2; tx <= 28; ++tx)
        if (entry_at(tx * 8) != interior) return false;
    *left = interior;
    *right = interior;
    return true;
}
int FieldView::tile_action(int bg, int hardware_x, int screen_y, std::uint16_t* entry, int* run) const {
    if (status_ != ViewStatus::Ready || bg < 1 || bg > 3) return tile(bg, hardware_x, screen_y, entry) ? 1 : 0;
    // An extra row of a per-line scroll layer is sampled up to the wave's
    // amplitude beyond the view (the glue's line-scroll continuation).
    const int pad = scroll_.bgs & (1u << bg) ? kMaxLineShift : 0;
    if (layers_[bg].mode == LayerMode::Wrap) {
        if (!(hardware_x >= -left_ - pad && hardware_x < width_ - left_ + pad && screen_y >= -top_ &&
              screen_y < height_ - top_))
            return 0;
        // the same answer up to the bounds (and, with a spot, the next copy)
        int n = width_ - left_ + pad - hardware_x;
        const auto& L = layers_[bg];
        if (L.window_ring && entry) {
            // (round 38) rows outside the game's 22-row window: from the map
            // (window_ring_rows); the native rows are always inside it.
            const int rp = (L.vofs & 0x1FF) + screen_y;
            if (rp < 0 || rp >= kWindowTileRows * 8) {
                const int my = L.win_top_px + rp;
                const int rx = (L.hofs + hardware_x) & 255;
                if (run) *run = std::max(1, std::min(n, 8 - (rx & 7)));
                if (my < 0 || my >= 256) return 0;
                *entry = window_rows_[bg][my >> 3][rx >> 3];
                return 1;
            }
        }
        if (L.spot && entry) {
            // Which 256-px copy of the patch a screen position belongs to
            // (nearest copy centre); the native picture's centre picks the
            // one copy that is real.
            auto copy = [](int screen, int centre_ring, int ofs) {
                const int rel = screen - (centre_ring - (ofs & 255));
                return rel >= 0 ? (rel + 128) / 256 : -((-rel + 127) / 256);
            };
            // copy() = floor((rel + 128) / 256): it changes where rel + 128
            // reaches the next multiple of 256
            const int rel = hardware_x - (L.spot_cx - (L.hofs & 255));
            n = std::min(n, 256 - (((rel + 128) % 256) + 256) % 256);
            if (copy(hardware_x, L.spot_cx, L.hofs) != copy(120, L.spot_cx, L.hofs) ||
                copy(screen_y, L.spot_cy, L.vofs) != copy(80, L.spot_cy, L.vofs)) {
                *entry = L.spot_entry;
                if (run) *run = std::max(1, n);
                return 1;
            }
        }
        if (run) *run = std::max(1, n);
        return 2;
    }
    if (!tile(bg, hardware_x, screen_y, entry, run)) return 0;
    return host_hit_ ? 3 : 1;
}
bool FieldView::tile(int bg, int hardware_x, int screen_y, std::uint16_t* entry, int* run) const {
    host_hit_ = false;
    if (status_ != ViewStatus::Ready || bg < 0 || bg > 3 || !entry) return false;
    if (bg == 0) {
        // Any column outside the native 240 (not only the placement's margin
        // range; harmless, the PPU only asks for output columns).
        if (screen_y < 0 || screen_y >= 160 || (hardware_x >= 0 && hardware_x < 240) ||
            hardware_x < -width_ || hardware_x >= 2 * width_) return false;
        // Rows render in increasing order within each pass, many margin
        // pixels per row: evaluate once per row (a smaller/equal row starts a
        // new pass, which also restarts the per-pass strip counter).
        if (screen_y != strip_y_) {
            if (screen_y < strip_y_) strip_rows_ = 0;
            strip_y_ = screen_y;
            strip_ok_ = strip_row(screen_y, &strip_left_, &strip_right_);
            strip_rows_ += strip_ok_;
        }
        if (!strip_ok_) return false;
        *entry = hardware_x < 0 ? strip_left_ : strip_right_;
        return true;
    }
    const int pad = scroll_.bgs & (1u << bg) ? kMaxLineShift : 0;
    if (hardware_x < -left_ - pad || hardware_x >= width_ - left_ + pad ||
        screen_y < -top_ || screen_y >= height_ - top_) return false;
    if (!layers_[bg].active) return false;
    const auto& info = layers_[bg];
    // The shift of this scanline, once per row and layer (the PPU asks for
    // every margin pixel of a row in turn; rows of one pass come in
    // increasing order and a new pass starts on a smaller row).
    auto& rc = row_cache_[bg];
    if (rc.y != screen_y) {
        int hs = 0, vs = 0;
        row_shift(bg, screen_y, &rc.dx, &rc.dy, &hs, &vs);
        rc.y = screen_y;
    }
    const int dx = rc.dx, dy = rc.dy;
    // floor division by 8 (an arithmetic shift rounds toward minus infinity)
    const int wtx = (info.base_x + dx + hardware_x) >> 3, wty = (info.base_y + dy + screen_y) >> 3;
    const bool native = hardware_x >= 0 && hardware_x < 240 && screen_y >= 0 && screen_y < 160;
    if (run) {
        // the rest of this world tile, within the bounds, never across the
        // native picture's edge (the answer differs there)
        int n = width_ - left_ + pad - hardware_x;
        n = std::min(n, 8 - ((info.base_x + dx + hardware_x) & 7));
        if (screen_y >= 0 && screen_y < 160) {
            if (hardware_x < 0) n = std::min(n, -hardware_x);
            else if (hardware_x < 240) n = std::min(n, 240 - hardware_x);
        }
        *run = std::max(1, n);
    }
    TileMemo& memo = tile_memo_[std::size_t(bg)];
    if (memo.y == screen_y && memo.hx + 1 == hardware_x && memo.wtx == wtx && memo.native == native) {
        memo.hx = hardware_x;
        host_hit_ = memo.host;
        if (memo.ok) *entry = memo.entry;
        return memo.ok;
    }
    memo.y = 1 << 30;   // filled below once the answer is known
    bool ok = tile_lookup(bg, info, wtx, wty, native, entry);
    // (round 51) the shake written in the middle of the frame (row_shift) took
    // a margin pixel from the map's edge column past the map: one frame with a
    // bit of black at the end of the output (room 7).
    if (!ok && !native && (dx || dy)) {
        const int ox = (info.base_x + hardware_x) >> 3, oy = (info.base_y + screen_y) >> 3;
        const int mw = map_tiles_[bg][0], mh = map_tiles_[bg][1];
        if ((!mw || (ox >= 0 && ox < mw)) && (!mh || (oy >= 0 && oy < mh))) ok = past_edge(bg, wtx, wty, entry);
    }
    memo.y = screen_y; memo.hx = hardware_x; memo.wtx = wtx; memo.native = native;
    memo.ok = ok; memo.host = host_hit_; memo.entry = ok ? *entry : 0;
    return ok;
}
// A tile at most one past the map's edge: what the margin shows there, else the
// map's edge tile reflected. MOTHER3_WS_SHAKE_PAST_MAP=0: none.
bool FieldView::past_edge(int bg, int wtx, int wty, std::uint16_t* entry) const {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SHAKE_PAST_MAP"); return !(e && *e == '0'); }();
    const int mw = map_tiles_[bg][0], mh = map_tiles_[bg][1];
    if (!on || (mw && (wtx < -1 || wtx > mw)) || (mh && (wty < -1 || wty > mh))) return false;
    auto at = [&](int cx, int cy) -> std::uint16_t {
        const int x = cx - first_col_[bg], y = cy - first_row_[bg];
        return x < 0 || y < 0 || x >= kColumns || y >= kRows ? kNoEntry : tiles_[bg][y * kColumns + x];
    };
    if (const std::uint16_t e = at(wtx, wty); e != kNoEntry) { *entry = e; return true; }
    const bool fx = mw && (wtx < 0 || wtx >= mw), fy = mh && (wty < 0 || wty >= mh);
    if (!fx && !fy) return false;
    const std::uint16_t e = at(!fx ? wtx : wtx < 0 ? 0 : mw - 1, !fy ? wty : wty < 0 ? 0 : mh - 1);
    if (e == kNoEntry) return false;
    *entry = std::uint16_t(e ^ (fx ? 0x400u : 0u) ^ (fy ? 0x800u : 0u));
    return true;
}
bool FieldView::tile_lookup(int bg, const FieldLayerInfo& info, int wtx, int wty, bool native,
                            std::uint16_t* entry) const {
    // (round 26) the ropeway's forest and cable (build_ropeway), native rows too
    if (ropeway_ && (bg == 1 || bg == 2)) {
        const int x = wtx - first_col_[bg], y = wty - first_row_[bg];
        if (x < 0 || y < 0 || x >= table_cols_[bg] || y >= table_rows_[bg]) return false;
        const std::size_t i = std::size_t(y * kColumns + x);
        if (tiles_[bg][i] == kNoEntry) return false;
        *entry = tiles_[bg][i];
        host_hit_ = rope_host_[bg][i] != 0;
        return true;
    }
    // (round 27) the Thunder Tower pan's BG2 beyond its picture (build_tower)
    // (round 27b) below the map (world y >= 512) the guest's own picture shows
    // its last 16 rows again (native rows 156-159, the bottom margin over the
    // map's columns): the margins repeat them too, no flat backdrop under the
    // cliffs and the station ("a parte bem de baixo").
    if (tower_ && bg == 2 && !native && wty >= 0 && wty < 68 && ((wtx >= -8 && wtx < 0) || (wtx >= 30 && wtx < 40))) {
        const int ty = wty < 64 ? wty : 62 + ((wty - 64) & 1);
        const std::size_t i = std::size_t(ty * kTowerCols + (wtx < 0 ? wtx + 8 : wtx - 22));
        const unsigned k = tower_kind_[i];
        if (!k) return false;
        *entry = tower_entry_[i];
        host_hit_ = k == 2;
        return true;
    }
    // (round 27b) the user's pixel edit of the native picture (apply_user.py),
    // also in the extra rows above/below it (the map's columns there): with
    // the native rows only, each row changed as the pan scrolled it in (an
    // 8x1 strip flickering at the picture's bottom left).
    if (tower_ && bg == 2 && wty >= 0 && wty < 64 && wtx >= 0 && wtx < 30) {
        const std::uint32_t e = kTowerNatEntry[wty][wtx];
        if (e & 0x20000u) return false;   // made transparent
        if (e) { *entry = static_cast<std::uint16_t>(e & 0xFFFFu); host_hit_ = true; return true; }
    }
    // ... and of the sky in the margins (BG3: the clouds the user drew there)
    if (tower_ && bg == 3 && !native && wty >= 0 && wty < 64 && ((wtx >= -8 && wtx < 0) || (wtx >= 30 && wtx < 40))) {
        const std::uint32_t e = kTowerBg3Entry[wty][wtx < 0 ? wtx + 8 : wtx - 22];
        if (e) { *entry = static_cast<std::uint16_t>(e & 0xFFFFu); host_hit_ = true; return true; }
    }
    // (round 28) the sunflower sky beyond its picture (kSkyEntry)
    // The table is in the picture's own pixels: x = ring column (native column
    // 0 shows ring column HOFS), y = rows from the picture's tile row 0x200
    // (found in the ring each frame, sky_row0_: the game streams the 512-px
    // map, so the picture's ring row differs by room and camera; measured
    // ring row 0 in room 69, 112 in room 68).
    // (round 29) the table is the user's own Paint edit of the whole sky
    // (sky_apply.py); the tiles of the game's picture they changed (0x40000)
    // are drawn in the native picture too (native_stale samples its rows).
    if (sky_ && bg == 3 && (!native || kSkyHasNative) && sky_row0_ >= 0) {
        const int hs = ((info.hofs + 128) & 255) - 128;
        const int ax = wtx * 8 - info.base_x + hs;
        const int ring_y = (wty * 8 - info.base_y + info.vofs) & 255;
        const int ay = ((ring_y - sky_row0_ + 128) & 255) - 128;
        const int x = (ax >> 3) - kSkyX0, y = (ay >> 3) - kSkyY0;
        if (!(ax & 7) && !(ay & 7) && x >= 0 && y >= 0 && x < kSkyCols && y < kSkyRows) {
            const std::uint32_t e = kSkyEntry[y][x];
            if (e && (!native || (e & 0x40000u))) {
                *entry = static_cast<std::uint16_t>(e & 0xFFFFu);
                host_hit_ = true;
                return true;
            }
        }
    }
    // (round 28, slot 6) the airship's top above BG1's map (kShipEntry); every
    // other BG1 cell above its map is sky (no edge fill of row 0's cells)
    if (ship_ && bg == 1 && !native && wty < 0) {
        const int x = wtx - kShipX0, y = wty - kShipY0;
        if (x < 0 || y < 0 || x >= kShipCols || y >= kShipRows) return false;
        const std::uint32_t e = kShipEntry[y][x];
        if (!e) return false;
        *entry = static_cast<std::uint16_t>(e & 0xFFFFu);
        host_hit_ = true;
        return true;
    }
    // (round 51) the ship's open door above its block (build_snout); the right
    // half mirrors the left one
    if (snout_ && bg == 1 && !native && wty < 40 && wty >= 40 - snout_ && wtx >= 12 && wtx < 20) {
        const bool right = wtx >= 16;
        *entry = std::uint16_t(snout_entry_[std::size_t((wty - 40 + snout_) * 4 + (right ? 19 - wtx : wtx - 12))] ^ (right ? 0x400u : 0u));
        host_hit_ = true;
        return true;
    }
    // A native pixel (asked only through native_stale) takes the room map
    // itself, never an edge filler beyond it.
    if (native &&
        ((map_tiles_[bg][0] && (wtx < 0 || wtx >= map_tiles_[bg][0])) ||
         (map_tiles_[bg][1] && (wty < 0 || wty >= map_tiles_[bg][1])))) {
        // (round 51) A shake that carries the picture past the map's own edge
        // (room 7, the mine blows up with the camera at the map's left edge:
        // 1-3 px): the hardware shows the map's other side there, a strip that
        // flickers beside the shaking room. It takes what the margin shows at
        // that spot, else the map's edge tile reflected. At most one tile past
        // the edge, only for the columns and rows of a shake (shaken_).
        // MOTHER3_WS_SHAKE_PAST_MAP=0: the hardware's.
        if (shaken_[std::size_t(bg)] && past_edge(bg, wtx, wty, entry)) return true;
        // Audit: the hardware's far side of the map stays in the picture here.
        static const int level = [] { const char* e = std::getenv("MOTHER3_WS_ACTOR_AUDIT"); return e ? std::atoi(e) : 0; }();
        if (level >= 2 && map_tiles_[bg][0] && (wtx < 0 || wtx >= map_tiles_[bg][0])) {
            static std::uint32_t told = 0;
            const std::uint32_t fc = memory_.u32(kGame + 0x9D10);
            if (fc != told)
                std::fprintf(stderr, "[mother3:audit2] picture column beyond the map: bg%d col %d of %d room=%u base=%d,%d frame=%u\n", bg, wtx,
                             map_tiles_[bg][0], unsigned(memory_.u16(0x0200C3AC)), info.base_x, info.base_y, unsigned(fc));
            told = fc;
        }
        return false;
    }
    // (round 23) Hinawa's grave: right of its map, the authored scenery.
    if (grave_ && wtx >= 32 && wtx < 64 && wty >= 0 && wty < 64) {
        const std::size_t i = std::size_t(wty * 32 + (wtx - 32));
        const unsigned k = grave_kind_[std::size_t(bg)][i];
        if (!k) return false;
        *entry = grave_entry_[std::size_t(bg)][i];
        host_hit_ = k == 2;
        return true;
    }
    const int x = wtx - first_col_[bg];
    const int y = wty - first_row_[bg];
    if (x < 0 || y < 0 || x >= kColumns || y >= kRows) return false;
    std::uint16_t e = tiles_[bg][y * kColumns + x];
    if (e == kNoEntry) return false;
    // Animated map cells (round 12 audit, room 350: the projector beam goes
    // dark for one frame in 5): the game's animation step (sub_08012EA8 ->
    // sub_08012FBC) stores each new cell in the ROOM MAP and, inside the
    // streamed window, in the VRAM ring, during the frame's logic, which can
    // run after the frame-start hook built this table. The native rows drawn
    // after that moment showed the new cells and the margins the old ones
    // until the next frame (the beam split at the native edge twice per
    // cycle). A cell of a live slot is decoded from the live room map when
    // its margin pixel is composed, as the native pixels beside it read the
    // live VRAM. MOTHER3_WS_LIVE_ANIM=0 turns it off.
    for (int k = 0; k < anim_rect_count_; ++k) {
        const AnimRect& r = anim_rects_[std::size_t(k)];
        if (r.bg != bg) continue;
        if (bg == 1 && limo_tyres_) break;   // (round 38) the parked limousine's tyres (limo_drive)
        int cx = floor_div(wtx, 2), cy = floor_div(wty, 2);
        if (r.loop_x) cx = wrap(cx, r.map_w);
        if (r.loop_y) cy = wrap(cy, r.map_h);
        if (cx < r.cx || cy < r.cy || cx >= r.cx + r.w || cy >= r.cy + r.h || cx >= r.map_w || cy >= r.map_h) continue;
        // Never inside a masked sub-room (mask_sub_rooms wrote the void there).
        if (mask_active_ && main_bg_ >= 1 && main_bg_ <= 3 && info.base_x == layers_[main_bg_].base_x &&
            info.base_y == layers_[main_bg_].base_y) {
            const int mx = wtx - first_col_[main_bg_], my = wty - first_row_[main_bg_];
            if (mx >= 0 && my >= 0 && mx < table_cols_[main_bg_] && my < table_rows_[main_bg_] &&
                masked_[std::size_t(my * kColumns + mx)])
                break;
        }
        Layer l{memory_};
        l.table = r.table;
        e = l.decode(memory_.u16(r.map + 2u * std::uint32_t(cy * r.map_w + cx)), unsigned(wrap(wty, 2) * 2 + wrap(wtx, 2)));
        break;
    }
    *entry = e;
    return true;
}

// Mid-frame scroll writes. The lock and the tables belong to the registers at
// the frame-start hook, but the PPU samples each margin pixel with the LIVE
// HOFS/VOFS of its scanline (the pixel inside the tile), and the native rows
// show whatever the registers are when they are drawn. When a frame runs long
// (an explosion's screen shake, slot3 room 207), the game writes the next
// shake step and the palette fade step in the middle of the visible frame
// (measured: native row ~23); every margin row below that line mixed the old
// tile grid with the new fine scroll: torn slivers of trees beside the native
// picture, a different pattern on every shaken frame. Here the world shift
// of the live registers is applied to the lookup. The register delta is the
// world delta unless the game also moved its streamed window by a metatile
// (the scroll then jumps by 16 the other way), so on a native row the delta
// and the delta +-16 on each axis are checked against the row's own VRAM
// entries and the best match is taken (ties: the plain delta). Rows above
// the native picture are composed at scanline 0 (lock registers); rows below
// it after scanline 159 and take the shift found for those registers.
void FieldView::row_shift(int bg, int screen_y, int* dx, int* dy, int* hs, int* vs) const {
    const auto& info = layers_[bg];
    const ViewMemory& m = memory_;
    const unsigned hofs = m.io16(0x10 + 4 * bg) & 0x1FF, vofs = m.io16(0x12 + 4 * bg) & 0x1FF;
    if (hofs == unsigned(info.hofs) && vofs == unsigned(info.vofs)) {
        *dx = 0; *dy = 0; *hs = info.hs; *vs = info.vs;
        return;
    }
    const unsigned cnt = m.io16(0x08 + 2 * bg);
    auto& s = shift_[bg];
    const bool native = screen_y >= 0 && screen_y < 160;
    if (s.valid && s.hofs == hofs && s.vofs == vofs && s.cnt == cnt && (!native || s.y == screen_y)) {
        *dx = s.dx; *dy = s.dy; *hs = s.hs; *vs = s.vs;
        return;
    }
    // The register delta, read the short way round the 256-px ring.
    auto delta = [](int now, int then) { return ((now - then) % 256 + 256 + 128) % 256 - 128; };
    const int dh = delta(int(hofs), info.hofs), dv = delta(int(vofs), info.vofs);
    // Fine scroll relative to the streamed window (the registers are
    // window-relative, so this holds across a window move too).
    const int live_hs = info.hs + dh, live_vs = info.vs + dv;
    // Ties go to the shift an earlier row of the same registers chose, else
    // to the plain delta.
    const bool same_regs = s.valid && s.hofs == hofs && s.vofs == vofs && s.cnt == cnt;
    int best_dx = same_regs ? s.dx : dh, best_dy = same_regs ? s.dy : dv;
    const int wy = screen_y + live_vs;
    if (native && wy >= 0 && wy < 22 * 8 && m.vram) {
        const std::uint8_t* vmap = m.vram + ((cnt >> 8) & 31) * 0x800u;
        const int ring_row = ((screen_y + int(vofs)) & 255) >> 3;
        int best_mis = 1 << 30;
        int cands[10][2];
        int n = 0;
        cands[n][0] = best_dx; cands[n][1] = best_dy; ++n;
        static constexpr int kSteps[3] = {0, -16, 16};
        for (int sy : kSteps) for (int sx : kSteps)
            if (dh + sx != best_dx || dv + sy != best_dy) { cands[n][0] = dh + sx; cands[n][1] = dv + sy; ++n; }
        for (int k = 0; k < n; ++k) {
            const int cx = cands[k][0], cy = cands[k][1];
            const int ty = floor_div(info.base_y + cy + screen_y, 8) - first_row_[bg];
            if (ty < 0 || ty >= kRows) continue;
            int compared = 0, mis = 0;
            for (int t = 0; t <= 30; ++t) {
                const int hx = std::min(t * 8, 239);
                const int wx = hx + live_hs;
                if (wx < 0 || wx >= 256) continue;  // outside the streamed window
                const int tx = floor_div(info.base_x + cx + hx, 8) - first_col_[bg];
                if (tx < 0 || tx >= kColumns) continue;
                const std::uint16_t e = tiles_[bg][ty * kColumns + tx];
                if (e == kNoEntry) continue;
                const int col = ((hx + int(hofs)) & 255) >> 3;
                const unsigned actual = vmap[(ring_row * 32 + col) * 2] | (vmap[(ring_row * 32 + col) * 2 + 1] << 8);
                ++compared;
                mis += actual != e;
            }
            if (!compared) continue;
            // The preferred shift (k == 0) stays unless another one matches
            // the row clearly better (an animated cell, a repetitive row).
            if (k == 0) {
                if (mis == 0) break;
                best_mis = mis - std::max(2, compared / 16) + 1;
            } else if (mis < best_mis) {
                best_mis = mis; best_dx = cx; best_dy = cy;
                if (mis == 0) break;
            }
        }
    }
    s.valid = true;
    s.y = screen_y;
    s.hofs = hofs; s.vofs = vofs; s.cnt = cnt;
    s.dx = best_dx; s.dy = best_dy; s.hs = live_hs; s.vs = live_vs;
    *dx = s.dx; *dy = s.dy; *hs = s.hs; *vs = s.vs;
}

// Screen shake past the streamed window (see lock(): "unstreamed probes").
// The game streams a 32x22-tile window into the ring; a shake that pushes
// the fine scroll before its first column (or past its 256th) shows, in the
// native picture's edge columns, ring columns that hold the far side of the
// window (256 px away), and likewise ring rows outside its 176 px. On the GBA
// that is a line at the very screen edge; in the expanded view it is a seam
// inside the picture that flickers with every shake step (user bug K2, slot3:
// Thomas bumps into Flint's door, room 1: the picture's left column on every
// shake step to the left). These columns/rows take their room-map entries
// like the margins (tile()); everything else of the native picture is
// untouched.
int FieldView::native_stale(int bg, int screen_y, int* left, int* right) const {
    if (!left || !right) return 0;
    *left = *right = 0;
    if (bg >= 0 && bg < 4) shaken_[std::size_t(bg)] = false;
    if (status_ != ViewStatus::Ready || bg < 1 || bg > 3 || !layers_[bg].active ||
        screen_y < 0 || screen_y >= 160)
        return 0;
    // (round 26) the ropeway's BG1 native rows from the forest table (equal to
    // the map where the game shows them; rows 124-159 continue the margins)
    if (ropeway_ && bg == 1) { *left = 240; return 1; }
    int dx = 0, dy = 0, hs = 0, vs = 0;
    row_shift(bg, screen_y, &dx, &dy, &hs, &vs);
    // (round 27b) room 208: a row holding a tile of the user's pixel edit of
    // the native picture (kTowerNatEntry) is sampled whole through tile().
    if (tower_ && bg == 2) {
        const int twy = layers_[2].base_y + dy + screen_y;
        if (twy >= 0 && tower_nat_row(twy >> 3)) { *left = 240; return 1; }
    }
    // (round 29) the sunflower sky: BG3 rows holding a tile of the game's
    // picture the user repainted (kSkyEntry 0x40000) are sampled whole.
    // (round 44) room 447's sea: the native rows below the last wave too (the
    // game hides them under its letterbox bar, moved by the widened layout).
    if (bg == 3 && sea_waves(memory_) && layers_[3].base_y + dy + screen_y >= Layer::kSeaEnd * 16) { *left = 240; return 1; }
    if (kSkyHasNative && sky_ && bg == 3 && sky_row0_ >= 0) {
        const int ring_y = (screen_y + int(memory_.io16(0x1E) & 0x1FF)) & 255;   // BG3VOFS, live
        const int ay = ((ring_y - sky_row0_ + 128) & 255) - 128;
        const int y = (ay >> 3) - kSkyY0;
        if (y >= 0 && y < kSkyRows) {
            for (int x = 0; x < kSkyCols; ++x)
                if (kSkyEntry[y][x] & 0x40000u) { *left = 240; return 1; }
        }
    }
    const int wy = screen_y + vs;
    shaken_[std::size_t(bg)] = true;
    if (wy < 0 || wy >= 22 * 8) { *left = 240; return 1; }
    *left = std::clamp(-hs, 0, 240);
    *right = std::clamp(hs + 240 - 256, 0, 240);
    if (void_from_[bg]) *right = std::max(*right, std::clamp(layers_[bg].base_x + dx + 240 - void_from_[bg], 0, 240));   // (round 44) room 418
    return *left || *right;
}

} // namespace mother3
