// mother3_scroll_view.cpp -- the game's upward-scrolling text screens in the
// widescreen output (round 24; the user).
//
// The scroller (script cmd 0xB6 / 0x80 with argument 0 -> sub_08024B9C,
// sub_0800494C: gGame.mode 3, per frame sub_08024148) prints its text on BG0
// (priority 0, char block 2, screen block 12, a 256x256 ring) over the
// unchanged room, one 16-px line at a time: line i is printed exactly when
// its top reaches native row 160 (BG0VOFS == 16 i) and its printer is freed
// when it has scrolled 176 px; the ring keeps the freed lines' tiles until
// they are reused. So the 64 ring rows above native row 0 hold the lines that
// already scrolled out, intact; the rows below hold old lines (nothing that is
// still to come exists anywhere before it is printed). Measured on the
// chapter-3 crawl (room 88), the letter (rooms 21/1) and the chapter openings
// (rooms 214, 215, 219) in (dev notes)
//
// HudKind::Scroller (mother3_hud_view.cpp) moves the text layer down so its
// native row 159 sits at the inner edge of a bottom cinema bar (scroller_dy:
// 40 at 384x216, bar 16): each line comes out from under the bar on the frame
// it is printed. This present pass then draws, above the moved native rows,
// the ring rows above native row 0 up to the top bar (24 rows at 384x216, at
// most 64) with the live tiles and palette (palette fades apply); the live
// BG0VOFS can be a frame ahead of the picture, so the offset is matched
// against the picture's own top text rows (no seam), and
// black bars across the top and bottom, sliding in and out 2 px a frame like
// the cutscenes' letterbox. When the scroller ends (the game clears BG0 at
// once) a line that only these rows still show keeps scrolling at the
// scroller's pace until it is under the top bar, from a copy of the last
// frame's rows (MOTHER3_WS_SCROLLER_TAIL=0: it disappears with the text).
// The paged texts (gGame.mode 5, sub_08004CB8: the Pigmasks' notebook of room
// 109 - the user's "diario do pigmask" -, the Needle locations, Leder's
// monologue) do not scroll: their pages stay centred and get the bars only.
// MOTHER3_WS_SCROLLER=0: off (the text centred, cut at the native rows, no bars).
#include "mother3_scroll_view.h"
#include "mother3_hud_view.h"

#include "save_seams.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace mother3 {
namespace {
constexpr std::uint32_t kGame = 0x02005C00u;
constexpr std::uint32_t kEngineMode = 0x02004848u;
constexpr std::uint32_t kLines = 0x0201B3C4u;   // gSomeBlend + 0x539C: line count
constexpr std::uint32_t kSpeed = 0x0201B3CAu;   // gSomeBlend + 0x53A2: frames per px (4 or 6)
constexpr int kMaxRows = 64;                    // ring rows above native row 0 that hold scrolled-out lines

bool enabled_env() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_SCROLLER"); return !(e && *e == '0'); }();
    return on;
}

bool g_enabled = false;                 // PT-BR ROM
gbarecomp::PresentFilterFn g_prev = nullptr;
bool g_note = false;                    // HudKind::Scroller this frame (the glue)
bool g_paged = false;                   // the paged text (gGame.mode 5): bars only
ViewMemory g_mem{};                     // live bus pointers of the frame
unsigned g_room = 0xFFFF;

// presentation state (the game thread)
int g_bar = 0;                          // current bar height (output rows)
std::uint64_t g_last_fc = ~0ull;
std::uint64_t g_gen = ~0ull;
// the rows above native row 0 on the last scroller frame (the tail's source)
struct Rows {
    int rows = 0, spd = 6, w = 0;
    unsigned room = 0xFFFF;
    std::vector<std::uint32_t> rgb;     // rows x 240, 0xFF000000 = opaque
} g_last;
bool g_tail = false;
int g_tail_frames = 0;
int g_delta = 0;                        // live BG0VOFS -> the picture's (matched)

std::uint32_t rgb_of(unsigned c) {
    const unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return 0xFF000000u | ((r << 3) | (r >> 2)) << 16 | ((g << 3) | (g >> 2)) << 8 | ((b << 3) | (b >> 2));
}

// BG0's colour at native column x of ring row `ring` (0 = transparent).
std::uint32_t bg0_pixel(const ViewMemory& m, int x, int ring) {
    const unsigned hofs = m.io16(0x10) & 0x1FF;
    const unsigned tx = ((unsigned(x) + hofs) & 255u), ty = unsigned(ring) & 255u;
    const std::uint32_t me = 0x6000u + ((ty >> 3) * 32u + (tx >> 3)) * 2u;
    const unsigned e = m.vram[me] | (m.vram[me + 1] << 8);
    unsigned px = tx & 7, py = ty & 7;
    if (e & 0x400) px = 7 - px;
    if (e & 0x800) py = 7 - py;
    const std::uint32_t ta = 0x8000u + (e & 0x3FFu) * 32u + py * 4u + px / 2u;
    if (ta >= 0x10000u) return 0;
    const unsigned b = m.vram[ta];
    const unsigned ci = (px & 1) ? (b >> 4) : (b & 15);
    if (!ci) return 0;
    const unsigned pi = ((e >> 12) & 15u) * 16u + ci;
    return rgb_of(m.pal[2 * pi] | (m.pal[2 * pi + 1] << 8));
}

void put(std::uint8_t* rgb, std::uint32_t W, std::uint32_t H, int x, int y, std::uint32_t c) {
    if (x < 0 || y < 0 || x >= int(W) || y >= int(H)) return;
    std::uint8_t* q = rgb + 3u * (std::uint32_t(y) * W + std::uint32_t(x));
    q[0] = std::uint8_t(c >> 16); q[1] = std::uint8_t(c >> 8); q[2] = std::uint8_t(c);
}

bool draw(std::uint8_t* rgb, std::uint32_t W, std::uint32_t H, const gbarecomp::PresentFilterInfo* info) {
    // native view: nothing drawn, and no copy kept for a tail later (a switch
    // back to widescreen must not revive rows of a scroller that ended here)
    if (!enabled_env() || H <= 160 || W < 240) { g_bar = 0; g_tail = false; g_last.rows = 0; return false; }
    const std::uint64_t fc = info ? info->frame_count : 0;
    // guest frames since the last present (a slow PC presents every Nth;
    // the tail and the bars keep the game's pace)
    const int step = (g_last_fc != ~0ull && fc > g_last_fc) ? int(std::min<std::uint64_t>(fc - g_last_fc, 10)) : 0;
    g_last_fc = fc;
    const std::uint64_t gen = gbarecomp::runtime_restore_generation();
    const bool loaded = gen != g_gen;
    g_gen = gen;
    const int bar_full = scroller_bar(int(H)), dy = scroller_dy(int(H));
    const int D = (int(W) - 240) / 2;
    const int rows = std::clamp(dy - bar_full, 0, kMaxRows);
    bool changed = false;
    if (loaded) { g_tail = false; g_last.rows = 0; g_delta = 0; }
    if (g_note && g_mem.vram && g_mem.pal && g_mem.io) {
        g_tail = false;
        // the ring rows above native row 0, scrolled exactly like the native
        // rows of this picture: the live BG0VOFS can be a frame ahead of the
        // one the picture was drawn with (the register commit of the next
        // frame; the user saw the seam). The text's first 48 moved rows in
        // the picture are matched against the ring at the live VOFS and its
        // neighbours; the best match wins (kept while those rows hold no text).
        const int live = int(g_mem.io16(0x12) & 0x1FF);
        {
            int best = -1, best_d = g_delta;
            for (int d : {0, -1, 1, -2, 2}) {
                int score = 0, seen = 0;
                for (int y = 0; y < 48 && dy + y < int(H); ++y)
                    for (int x = 0; x < 240; ++x) {
                        const std::uint32_t c = bg0_pixel(g_mem, x, live + d + y);
                        if (!c) continue;
                        ++seen;
                        const std::uint8_t* q = rgb + 3u * (std::uint32_t(dy + y) * W + std::uint32_t(D + x));
                        const std::uint32_t o = 0xFF000000u | std::uint32_t(q[0]) << 16 | std::uint32_t(q[1]) << 8 | q[2];
                        score += o == c ? 1 : -1;
                    }
                if (seen >= 8 && score > best) { best = score; best_d = d; }
            }
            g_delta = best_d;
        }
        const int vofs = live + g_delta;
        g_last.rows = rows;
        g_last.w = 240;
        g_last.room = g_room;
        g_last.spd = std::clamp(int(g_mem.u16(kSpeed)), 1, 8);
        g_last.rgb.assign(std::size_t(rows) * 240u, 0u);
        for (int r = 0; r < rows; ++r) {
            const int y = r - rows;   // native-relative row -rows..-1
            for (int x = 0; x < 240; ++x) {
                const std::uint32_t c = bg0_pixel(g_mem, x, vofs + y);
                g_last.rgb[std::size_t(r) * 240u + std::size_t(x)] = c;
                if (c) { put(rgb, W, H, D + x, dy + y, c); changed = true; }
            }
        }
    } else if (g_last.rows > 0 && !g_tail && !loaded) {
        // the scroller just ended: its last rows keep moving at its pace
        static const bool tail_on = [] { const char* e = std::getenv("MOTHER3_WS_SCROLLER_TAIL"); return !(e && *e == '0'); }();
        bool any = false;
        for (std::uint32_t c : g_last.rgb) any = any || c;
        if (tail_on && any) {
            g_tail = true;
            g_tail_frames = 0;
            std::fprintf(stderr, "[mother3:scroller] tail of %d rows (spd %d)\n", g_last.rows, g_last.spd);
        } else {
            g_last.rows = 0;
        }
    }
    if (g_tail) {
        const unsigned mode = g_mem.ewram ? g_mem.u8(kGame) : 0xFFu;
        const bool fade = g_mem.io && (g_mem.io16(0x50) & 0xC0) >= 0x80 && (g_mem.io16(0x54) & 31) != 0;
        g_tail_frames += step;
        const int off = g_tail_frames / std::max(1, g_last.spd);
        if (off >= g_last.rows || (mode != 0 && mode != 1) || fade || g_room != g_last.room) {
            g_tail = false;
            g_last.rows = 0;
        } else {
            for (int r = 0; r < g_last.rows; ++r) {
                const int y = r - g_last.rows - off;
                if (dy + y < bar_full) continue;
                for (int x = 0; x < 240; ++x) {
                    const std::uint32_t c = g_last.rgb[std::size_t(r) * 240u + std::size_t(x)];
                    if (c) { put(rgb, W, H, D + x, dy + y, c); changed = true; }
                }
            }
        }
    }
    // the cinema bars: in while the scroller (or its tail) is up, 2 px a frame
    const int target = (g_note || g_tail || g_paged) ? bar_full : 0;
    if (loaded) g_bar = target;
    else if (step) g_bar = g_bar < target ? std::min(target, g_bar + 2 * step) : std::max(target, g_bar - 2 * step);
    if (g_bar > 0) {
        for (int y = 0; y < g_bar; ++y) {
            std::memset(rgb + 3u * std::uint32_t(y) * W, 0, 3u * W);
            std::memset(rgb + 3u * std::uint32_t(int(H) - 1 - y) * W, 0, 3u * W);
        }
        changed = true;
    }
    return changed;
}

bool chain(std::uint8_t* rgb, std::uint32_t width, std::uint32_t height, const gbarecomp::PresentFilterInfo* info) {
    bool changed = g_prev ? g_prev(rgb, width, height, info) : false;
    if (g_enabled && draw(rgb, width, height, info)) changed = true;
    return changed;
}
}  // namespace

bool scroll_screen(const ViewMemory& m) {
    if (!enabled_env() || !m.ewram || !m.io) return false;
    if (m.u8(kGame) != 3 || m.u8(kEngineMode) > 7) return false;
    const unsigned n = m.u16(kLines), spd = m.u16(kSpeed);
    if (n < 1 || n > 80 || (spd != 4 && spd != 6)) return false;
    const unsigned dc = m.io16(0x00), cnt = m.io16(0x08);
    if (!(dc & 0x100) || (dc & 0xE000) || (dc & 7)) return false;
    if (((cnt >> 2) & 3) != 2 || ((cnt >> 8) & 31) != 12 || (cnt & 0x80) || (cnt & 0xC000)) return false;
    if (m.io16(0x50) & 0x01) return false;   // BG0 an alpha / brightness first target
    return true;
}

void scroll_view_note(bool scroller, bool paged) {
    g_note = scroller;
    g_paged = paged && enabled_env();
}

void scroll_view_memory(const ViewMemory& m) {
    g_mem = m;
    g_room = m.ewram ? m.u16(0x0200C3AC) : 0xFFFFu;
}

gbarecomp::PresentFilterFn scroll_view_chain(gbarecomp::PresentFilterFn prev, const char* sha1) {
    static const char kPtbr[] = "330c62deaf9d285ce316e13a65feb784cec9030f";
    if (!sha1 || std::strlen(sha1) != sizeof(kPtbr) - 1) return prev;
    for (std::size_t i = 0; kPtbr[i]; ++i)
        if (std::tolower(static_cast<unsigned char>(sha1[i])) != kPtbr[i]) return prev;
    g_enabled = true;
    g_prev = prev;
    return chain;
}

}  // namespace mother3
