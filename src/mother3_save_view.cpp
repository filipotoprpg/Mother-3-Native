// MOTHER 3 PT-BR save / file screen, recomposed on the presented picture.
// See mother3_save_view.h and SAVE_DESIGN.md section 2 (layout 2.1/2.2,
// rows 2.4, capture cache 2.5, prompts 2.6, fades 2.7, frog 2.8, text 2.9).
//
// Measurements (WP0, (dev notes), tools\spike_*.py):
//  * list active: gEngineMode (0x02004848) == 9, gSomeBlend.currentMenu
//    (0x0201A288) == 0x10, list mode (0x02004100) 7 (frog) / 8 (title).
//    currentMenu stays 0x10 after the list closes, the engine mode does not.
//  * native boxes: box k at native (0, 16 + 72k), 240x64; the game redraws
//    both every frame from RAM header entry k (0x020050C8 + 0x64k): LV/TIME
//    on the next frame, the text strings within 2 frames (spike_c: no redraw
//    flag needed).
//  * prompts are on BG0: DISPCNT bit 8 is set exactly while one is open.
//    gSomeBlend+0x41C8 u16 kind (0 file submenu, 1 text speed, 2 window colour,
//    3 overwrite, 4 message, 5 title confirm), +0x41CC u16 action (0x1C erase,
//    0x1E copy, 0x1F copy over), +0x4234 u16 x, y, w, h of the window
//    (measured: submenu 64,32,112,96; overwrite 32,56,176,48; confirm
//    24,48,192,64; speed 94,48,64,64; colour 76,16,88,128).
//  * fades: PAL RAM moves between black and the menu palette kept at
//    gSomeBlend+0xC624 (0x0202264C, BG half); DISPCNT reads 0 for the first
//    frames of the opening. Open ~16 frames, close ~32 frames.
//  * main font: 16x16 1bpp glyphs at ROM 0x08CE39F0 (2 bytes per row, MSB
//    left, 32 bytes per glyph, index = ASCII - 0x20), advances at 0x08D1CE78
//    (same index); the space is not drawn and advances 3. Cap top on row 4,
//    baseline row 11. Verified pixel-exact against "Monte Oriander", "Plat",
//    "Sim" and "Tudo bem salvar por cima?" drawn by the game.
//  * frog: field sprite 0x81 (frame bank 0 entry 0x81, sheet bank 0 entry
//    0x81), field palette ROM 0x09A41BA4. Frames 0-7 stand facing DIR 1-8
//    (down, down-left, left, up-left, up, up-right, right, down-right),
//    16-23 squat, 24-31 stretch, 32-63 the jump (anim 9-16), 8-15 throat
//    (anim 17-24 "ribbit").
//  * list arrows: the battle item / PSI list's orange arrows (measured on
//    battle2 items_dmg_menu.state, (dev notes)): one 8x8 4bpp OBJ
//    each, up = ROM 0x09C97CC8, down = ROM 0x09C97CA8 (its vertical flip),
//    copied 1:1 to OBJ VRAM; OBJ palette 3 = ROM 0x09CF5BAC (1 outline
//    0x14A7, 3 orange 0x021F). Bob: both move outward together by
//    0,1,2,3,4,3,2,1 px, 8 frames per step (64-frame cycle, free running).

#include "mother3_save_view.h"

#include "mother3_rom_sprite.h"

#include "gba_bus.h"
#include "gba_io.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace mother3 {
namespace {

constexpr std::uint32_t kEngineMode = 0x02004848;
constexpr std::uint32_t kListMode = 0x02004100;
constexpr std::uint32_t kSomeBlend = 0x02016028;
constexpr std::uint32_t kCurrentMenu = kSomeBlend + 0x4260;
constexpr std::uint32_t kPromptKind = kSomeBlend + 0x41C8;
constexpr std::uint32_t kPromptAction = kSomeBlend + 0x41CC;
constexpr std::uint32_t kPromptRect = kSomeBlend + 0x4234;
constexpr std::uint32_t kSaveCursor = 0x0201902C;
constexpr std::uint32_t kHeaderEntries = 0x020050C8;
constexpr std::uint32_t kEntrySize = 0x64;
constexpr std::uint32_t kTargetBgPal = kSomeBlend + 0xC624;
constexpr std::uint32_t kFont = 0x08CE39F0;
constexpr std::uint32_t kFontWidths = 0x08D1CE78;
constexpr std::uint32_t kFrogPalette = 0x09A41BA4;
constexpr unsigned kFrogSprite = 0x81;
constexpr std::uint32_t kArrowUpTile = 0x09C97CC8;
constexpr std::uint32_t kArrowDownTile = 0x09C97CA8;
constexpr std::uint32_t kArrowPalette = 0x09CF5BAC;

constexpr int kBoxW = 240, kBoxH = 64, kBoxTop = 16, kBoxPitch = 72;
// Box columns drawn only with OBJ sprites (LV icon and digits at x 28-57,
// portraits at x 28-59: OAM measured on the title and frog lists); the names
// start at x 62.
constexpr int kObjColumn0 = 28, kObjColumn1 = 60;

// ---- guest memory (read-only) ----------------------------------------------
struct Mem {
    const std::uint8_t* ew = nullptr;
    const std::uint8_t* pal = nullptr;
    const std::uint8_t* io = nullptr;
    const std::uint8_t* vram = nullptr;
    const std::uint8_t* oam = nullptr;
    const std::uint8_t* rom = nullptr;
    std::size_t rom_size = 0;
    std::uint8_t u8(std::uint32_t a) const { return ew[a - 0x02000000]; }
    std::uint16_t u16(std::uint32_t a) const { return std::uint16_t(u8(a) | (u8(a + 1) << 8)); }
    std::uint32_t u32(std::uint32_t a) const { return u16(a) | (std::uint32_t(u16(a + 2)) << 16); }
    std::uint16_t io16(std::uint32_t off) const { return std::uint16_t(io[off] | (io[off + 1] << 8)); }
    bool in_rom(std::uint32_t a, std::size_t n) const {
        return a >= 0x08000000 && std::size_t(a - 0x08000000) + n <= rom_size;
    }
    std::uint8_t r8(std::uint32_t a) const { return rom[a - 0x08000000]; }
    std::uint16_t r16(std::uint32_t a) const { return std::uint16_t(r8(a) | (r8(a + 1) << 8)); }
    std::uint32_t r32(std::uint32_t a) const { return r16(a) | (std::uint32_t(r16(a + 2)) << 16); }
    std::uint16_t pal16(unsigned i) const { return std::uint16_t(pal[2 * i] | (pal[2 * i + 1] << 8)); }
};

bool read_mem(Mem* m) {
    auto* bus = gbarecomp::active_bus();
    if (!bus) return false;
    m->ew = bus->ewram_ptr();
    m->pal = bus->pal_ptr();
    m->io = bus->io().raw();
    m->vram = bus->vram_ptr();
    m->oam = bus->oam_ptr();
    m->rom = bus->rom_ptr();
    m->rom_size = bus->rom_size();
    return m->ew && m->pal && m->io && m->vram && m->oam && m->rom;
}

// ---- pixels ------------------------------------------------------------------
using Px = std::uint32_t;   // 0xAARRGGBB, alpha 0 = transparent
constexpr Px rgb(int r, int g, int b) { return 0xFF000000u | (Px(r) << 16) | (Px(g) << 8) | Px(b); }
constexpr Px kBlack = rgb(0, 0, 0);
constexpr Px kBand = rgb(74, 41, 33);            // RGB555 0x10A9
constexpr Px kWhite = rgb(255, 255, 255);
constexpr Px kHeaderLine = rgb(32, 32, 32);
constexpr Px kDefaultWindow = rgb(231, 214, 206);   // "Pura" (BG palette 2)
constexpr Px kText = rgb(0, 0, 0);

Px from555(unsigned c) {
    const unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return rgb(int((r << 3) | (r >> 2)), int((g << 3) | (g >> 2)), int((b << 3) | (b >> 2)));
}

struct Img {
    int w = 0, h = 0;
    std::vector<Px> px;
    void reset(int W, int H) { w = W; h = H; px.assign(std::size_t(W) * H, 0); }
    Px at(int x, int y) const { return px[std::size_t(y) * w + x]; }
    Px& at(int x, int y) { return px[std::size_t(y) * w + x]; }
};

// The output buffer being composed (RGB888).
struct Canvas {
    std::uint8_t* rgb;
    int w, h;
    void put(int x, int y, Px c) {
        if (x < 0 || y < 0 || x >= w || y >= h || !(c >> 24)) return;
        std::uint8_t* p = rgb + (std::size_t(y) * w + x) * 3;
        p[0] = std::uint8_t(c >> 16); p[1] = std::uint8_t(c >> 8); p[2] = std::uint8_t(c);
    }
    void fill(int x0, int y0, int x1, int y1, Px c) {
        x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, w); y1 = std::min(y1, h);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) put(x, y, c);
    }
};

struct Clip { int x0, y0, x1, y1; };

// Blit `img` at (x, y), clipped; `fade_in` > 0 un-fades pixels taken from a
// faded live frame (p / (1 - fade_in)) so the final fade pass applies once.
void blit(Canvas& cv, const Img& img, int x, int y, const Clip& clip, float unfade = 0.0f) {
    const float k = unfade > 0.0f ? (unfade < 0.97f ? 1.0f / (1.0f - unfade) : 0.0f) : 1.0f;
    for (int j = 0; j < img.h; ++j) {
        const int Y = y + j;
        if (Y < clip.y0 || Y >= clip.y1) continue;
        for (int i = 0; i < img.w; ++i) {
            const int X = x + i;
            if (X < clip.x0 || X >= clip.x1) continue;
            Px c = img.at(i, j);
            if (!(c >> 24)) continue;
            if (k != 1.0f) {
                auto ch = [&](int s) { return std::min(255, int(float((c >> s) & 255) * k + 0.5f)); };
                c = rgb(ch(16), ch(8), ch(0));
            }
            cv.put(X, Y, c);
        }
    }
}

// Native picture region -> Img (opaque).
void grab(const std::uint8_t* rgb_buf, int W, int nl, int nt, int x, int y, int w, int h, Img* out) {
    out->reset(w, h);
    for (int j = 0; j < h; ++j) {
        const std::uint8_t* p = rgb_buf + (std::size_t(nt + y + j) * W + nl + x) * 3;
        for (int i = 0; i < w; ++i, p += 3) out->at(i, j) = rgb(p[0], p[1], p[2]);
    }
}

// Pixels connected to the image border through `pred` become transparent.
template <class Pred>
void clear_from_border(Img* img, Pred pred) {
    std::vector<std::uint8_t> seen(img->px.size(), 0);
    std::vector<int> stack;
    auto push = [&](int x, int y) {
        if (x < 0 || y < 0 || x >= img->w || y >= img->h) return;
        const std::size_t i = std::size_t(y) * img->w + x;
        if (seen[i] || !pred(x, y, img->px[i])) return;
        seen[i] = 1;
        stack.push_back(int(i));
    };
    for (int x = 0; x < img->w; ++x) { push(x, 0); push(x, img->h - 1); }
    for (int y = 0; y < img->h; ++y) { push(0, y); push(img->w - 1, y); }
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        img->px[std::size_t(i)] = 0;
        const int x = i % img->w, y = i / img->w;
        push(x + 1, y); push(x - 1, y); push(x, y + 1); push(x, y - 1);
    }
}

// ---- prompt layer (2.6) ----------------------------------------------------------
// The prompt / message windows are BG0 (priority 0, enabled exactly while one
// is open) plus the OBJs of priority 0: their text and the feather cursor
// (measured on the submenu, erase / copy question, text speed and window
// colour states: every box sprite is priority 1-2). They are rendered here
// from VRAM / OAM / PAL RAM alone, as the PPU draws them, so the window is
// never told apart from the boxes under it by comparing pictures (round 7
// did: a white border on the white box border went missing, the feather was
// cut, and the window colour picker pasted strips of the boxes around it).
// All of it is live guest state of one moment, so it never runs ahead of or
// behind itself (the RAM rectangle used to lead the presented pixels).
struct PromptLayer {
    Img img;                         // 240x160, alpha 0 = nothing of the prompt
    int x0 = 0, y0 = 0, x1 = -1, y1 = -1;   // opaque bounding box (inclusive)
    int wx0 = 0, wy0 = 0, wx1 = -1, wy1 = -1;   // BG0 (the window itself) only
    bool empty() const { return x1 < x0; }
};

// The window colour is the game's own (BG palette 2 entry 13, the colour of
// the file under the cursor; the slot store keeps each file's pick, see
// mother3_save_slots.cpp "window colour picks").
void render_prompt_layer(const Mem& m, PromptLayer* L) {
    L->img.reset(240, 160);
    L->x0 = 240; L->y0 = 160; L->x1 = -1; L->y1 = -1;
    const std::uint16_t dispcnt = m.io16(0x00);
    const int mode = dispcnt & 7;
    auto bg_col = [&](unsigned idx) { return from555(m.pal16(idx) & 0x7FFF); };
    auto obj_col = [&](unsigned idx) { return from555(m.pal16(256 + idx) & 0x7FFF); };
    const std::uint16_t mosaic = m.io16(0x4C);

    // BG0, text mode (modes 0 and 1).
    if ((dispcnt & 0x0100) && mode <= 1) {
        const std::uint16_t cnt = m.io16(0x08);
        const std::uint32_t cb = ((cnt >> 2) & 3u) * 0x4000u;
        const std::uint32_t sb = ((cnt >> 8) & 31u) * 0x800u;
        const bool bpp8 = (cnt & 0x80) != 0;
        const int size = cnt >> 14;
        const int mw = (size & 1) ? 512 : 256, mh = (size & 2) ? 512 : 256;
        const int hofs = m.io16(0x10) & 511, vofs = m.io16(0x12) & 511;
        const int msx = (cnt & 0x40) ? (mosaic & 15) + 1 : 1, msy = (cnt & 0x40) ? ((mosaic >> 4) & 15) + 1 : 1;
        for (int y = 0; y < 160; ++y) {
            const int Y = ((y - y % msy) + vofs) % mh;
            for (int x = 0; x < 240; ++x) {
                const int X = ((x - x % msx) + hofs) % mw;
                const int tx = X >> 3, ty = Y >> 3;
                std::uint32_t blk = sb;
                if (tx >= 32) blk += 0x800;
                if (ty >= 32) blk += (mw == 512 ? 0x1000u : 0x800u);
                const std::uint32_t ea = blk + std::uint32_t(((ty & 31) * 32 + (tx & 31)) * 2);
                if (ea + 1 >= 0x10000) continue;
                const unsigned e = unsigned(m.vram[ea] | (m.vram[ea + 1] << 8));
                int px = X & 7, py = Y & 7;
                if (e & 0x400) px = 7 - px;
                if (e & 0x800) py = 7 - py;
                unsigned ci;
                if (bpp8) {
                    const std::uint32_t a = cb + (e & 1023u) * 64u + std::uint32_t(py * 8 + px);
                    if (a >= 0x10000) continue;
                    ci = m.vram[a];
                    if (!ci) continue;
                    L->img.at(x, y) = bg_col(ci);
                } else {
                    const std::uint32_t a = cb + (e & 1023u) * 32u + std::uint32_t(py * 4 + px / 2);
                    if (a >= 0x10000) continue;
                    ci = (px & 1) ? (m.vram[a] >> 4) : (m.vram[a] & 15);
                    if (!ci) continue;
                    L->img.at(x, y) = bg_col((e >> 12) * 16 + ci);
                }
            }
        }
    }
    // The window's own extent: the priority-0 OBJs taken are the ones on or
    // next to it (with no window drawn yet, all of them).
    int wx0 = 240, wy0 = 160, wx1 = -1, wy1 = -1;
    for (int y = 0; y < 160; ++y)
        for (int x = 0; x < 240; ++x)
            if (L->img.at(x, y) >> 24) {
                wx0 = std::min(wx0, x); wy0 = std::min(wy0, y);
                wx1 = std::max(wx1, x); wy1 = std::max(wy1, y);
            }
    const bool have_win = wx1 >= wx0;
    L->wx0 = wx0; L->wy0 = wy0; L->wx1 = wx1; L->wy1 = wy1;

    // OBJs of priority 0, drawn over BG0 (an OBJ wins a priority tie), the
    // lower OAM index on top.
    if (dispcnt & 0x1000) {
        static const int kSz[3][4][2] = {{{8, 8}, {16, 16}, {32, 32}, {64, 64}},
                                         {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
                                         {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};
        const bool map1d = (dispcnt & 0x40) != 0;
        for (int i = 127; i >= 0; --i) {
            const std::uint8_t* o = m.oam + i * 8;
            const unsigned a0 = unsigned(o[0] | (o[1] << 8)), a1 = unsigned(o[2] | (o[3] << 8)),
                           a2 = unsigned(o[4] | (o[5] << 8));
            const bool affine = (a0 & 0x100) != 0;
            if (!affine && (a0 & 0x200)) continue;   // hidden
            if (((a2 >> 10) & 3) != 0) continue;     // priority
            const unsigned omode = (a0 >> 10) & 3;
            if (omode >= 2) continue;                // OBJ window / prohibited
            const unsigned shape = a0 >> 14;
            if (shape == 3) continue;
            const int w = kSz[shape][a1 >> 14][0], h = kSz[shape][a1 >> 14][1];
            const bool dbl = affine && (a0 & 0x200);
            const int bw = dbl ? 2 * w : w, bh = dbl ? 2 * h : h;
            int oy = int(a0 & 255), ox = int(a1 & 511);
            if (oy + bh > 256) oy -= 256;
            if (ox >= 240) ox -= 512;
            if (have_win && (ox + bw <= wx0 - 16 || ox > wx1 + 16 || oy + bh <= wy0 - 16 || oy > wy1 + 16)) continue;
            const bool bpp8 = (a0 & 0x2000) != 0;
            const unsigned tile = a2 & 1023, palb = a2 >> 12;
            int pa = 256, pb = 0, pc = 0, pd = 256;
            if (affine) {
                const unsigned g = (a1 >> 9) & 31;
                auto p16 = [&](int k) { return int(std::int16_t(m.oam[g * 32 + 6 + 8 * k] | (m.oam[g * 32 + 7 + 8 * k] << 8))); };
                pa = p16(0); pb = p16(1); pc = p16(2); pd = p16(3);
            }
            for (int j = 0; j < bh; ++j) {
                // Hardware: the OBJ's line counter wraps at 256.
                const int Y = (int(a0 & 255) + j) & 255;
                if (Y >= 160) continue;
                for (int k = 0; k < bw; ++k) {
                    const int X = ox + k;
                    if (X < 0 || X >= 240) continue;
                    int sx, sy;
                    if (affine) {
                        const int cx = k - bw / 2, cy = j - bh / 2;
                        sx = ((pa * cx + pb * cy) >> 8) + w / 2;
                        sy = ((pc * cx + pd * cy) >> 8) + h / 2;
                        if (sx < 0 || sy < 0 || sx >= w || sy >= h) continue;
                    } else {
                        sx = (a1 & 0x1000) ? w - 1 - k : k;
                        sy = (a1 & 0x2000) ? h - 1 - j : j;
                    }
                    unsigned ci;
                    if (bpp8) {
                        const unsigned t = map1d ? unsigned((sy >> 3) * (w >> 3) + (sx >> 3)) * 2u
                                                 : unsigned((sy >> 3) * 32 + (sx >> 3) * 2);
                        const std::uint32_t a = 0x10000u + (((tile + t) * 32u + unsigned((sy & 7) * 8 + (sx & 7))) & 0x7FFFu);
                        ci = m.vram[a];
                        if (!ci) continue;
                        L->img.at(X, Y) = obj_col(ci);
                    } else {
                        const unsigned t = map1d ? unsigned((sy >> 3) * (w >> 3) + (sx >> 3))
                                                 : unsigned((sy >> 3) * 32 + (sx >> 3));
                        const std::uint32_t a = 0x10000u + (((tile + t) * 32u + unsigned((sy & 7) * 4 + (sx & 7) / 2)) & 0x7FFFu);
                        ci = (sx & 1) ? (m.vram[a] >> 4) : (m.vram[a] & 15);
                        if (!ci) continue;
                        L->img.at(X, Y) = obj_col(palb * 16 + ci);
                    }
                }
            }
        }
    }
    for (int y = 0; y < 160; ++y)
        for (int x = 0; x < 240; ++x)
            if (L->img.at(x, y) >> 24) {
                L->x0 = std::min(L->x0, x); L->y0 = std::min(L->y0, y);
                L->x1 = std::max(L->x1, x); L->y1 = std::max(L->y1, y);
            }
}

// ---- font (ROM) ----------------------------------------------------------------
struct Font {
    bool ok = false;
    std::uint16_t rows[96][16] = {};
    std::uint8_t adv[96] = {};
    void load(const Mem& m) {
        ok = m.in_rom(kFont, 96 * 32) && m.in_rom(kFontWidths, 96);
        if (!ok) return;
        for (int c = 0; c < 96; ++c) {
            for (int r = 0; r < 16; ++r)
                rows[c][r] = std::uint16_t((m.r8(kFont + c * 32 + 2 * r) << 8) | m.r8(kFont + c * 32 + 2 * r + 1));
            adv[c] = m.r8(kFontWidths + c);
        }
        adv[0] = 3;   // the space: not drawn, 3 px (measured)
        // Sanity: 'M' (rows 4-11) as the game draws it in "Monte Oriander".
        static const std::uint16_t kM[8] = {0x8200, 0x8200, 0xC600, 0xC600, 0xAA00, 0xAA00, 0x9200, 0x9200};
        for (int r = 0; r < 8; ++r)
            if (rows['M' - 0x20][4 + r] != kM[r]) ok = false;
        if (adv['M' - 0x20] != 8) ok = false;
        if (!ok) std::fprintf(stderr, "[mother3:saveview] main font not found at %08X: header text off\n", kFont);
    }
    int width(const std::string& s, int tracking = 0) const {
        int w = 0;
        for (unsigned char c : s) w += (c >= 0x20 && c < 0x80 ? adv[c - 0x20] : 3) + tracking;
        return w > 0 ? w - 1 - tracking : 0;
    }
    // Draws with the glyph cell's top-left at (x, y) (cap top = y + 4).
    void draw(Canvas& cv, int x, int y, const std::string& s, Px color, const Clip& clip, int tracking = 0) const {
        if (!ok) return;
        for (unsigned char c : s) {
            if (c < 0x20 || c >= 0x80) { x += 3; continue; }
            if (c != ' ') {
                for (int r = 0; r < 16; ++r) {
                    const int Y = y + r;
                    if (Y < clip.y0 || Y >= clip.y1) continue;
                    const std::uint16_t bits = rows[c - 0x20][r];
                    for (int k = 0; k < 16; ++k)
                        if (bits & (0x8000u >> k)) {
                            const int X = x + k;
                            if (X >= clip.x0 && X < clip.x1) cv.put(X, Y, color);
                        }
                }
            }
            x += adv[c - 0x20] + tracking;
        }
    }
};

// ---- frog (sprite 0x81 from ROM) ------------------------------------------------
struct FrogFrame { Img img; int ox = 0, oy = 0; };   // img top-left = feet + (ox, oy)

struct FrogSprite {
    bool ok = false;
    std::vector<FrogFrame> frames;   // 64
    void load(const Mem& m) {
        // (the shared decoder, mother3_rom_sprite.h; the frog keeps its own
        // fixed palette and needs all 64 frames)
        if (!m.in_rom(kFrogPalette, 32)) return;
        std::vector<romsprite::Frame> decoded;
        if (romsprite::decode_frames(m.rom, m.rom_size, kFrogSprite, 64, &decoded) != 64) return;
        Px pal[16];
        for (int i = 0; i < 16; ++i) pal[i] = from555(m.r16(kFrogPalette + 2 * i));
        frames.clear();
        for (const romsprite::Frame& d : decoded) {
            FrogFrame fr;
            fr.ox = d.ox; fr.oy = d.oy;
            fr.img.reset(d.w, d.h);
            for (int y = 0; y < d.h; ++y)
                for (int x = 0; x < d.w; ++x)
                    if (const unsigned ci = d.at(x, y)) fr.img.at(x, y) = pal[ci];
            frames.push_back(std::move(fr));
        }
        ok = frames.size() == 64;
    }
};

// ---- the cricket (round 31, slot 7) ---------------------------------------------
// (the user) Room 387's save point is a cricket (field sprite 0x93, anim 105): a
// 16x8 OAM piece whose frame never changes, OBJ palette bank 3. Its pixels
// and colours as the field shows them (captured from VRAM/PAL, round31
// cricketcap.py); the frog's walk logic moves it, flipped when it faces right.
constexpr const char* kCricketRows[8] = {
    "0000000000000000", "0000000000000000", "0000110100000000", "0001b11110110100",
    "000115bdd1101000", "0000011bb1b11100", "00001b1111110000", "0000110010010000"};
constexpr std::uint16_t kCricketPal[16] = {0x4675, 0x1084, 0x6F7F, 0x021F, 0x03FF, 0x385F, 0x56BF, 0x7FFF,
                                           0x08A5, 0x0CC8, 0x10EB, 0x1F50, 0x35F9, 0x03CF, 0x53F7, 0x192F};
constexpr unsigned kCricketRoom = 387, kCricketSprite = 0x93;
struct CricketSprite {
    Img left, right;   // as captured, and mirrored
    void load() {
        left.reset(16, 8);
        right.reset(16, 8);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 16; ++x) {
                const char ch = kCricketRows[y][x];
                const unsigned ci = unsigned(ch >= 'a' ? ch - 'a' + 10 : ch - '0');
                if (!ci) continue;
                left.at(x, y) = from555(kCricketPal[ci]);
                right.at(15 - x, y) = from555(kCricketPal[ci]);
            }
    }
};
// The save list was opened at the cricket: room 387 with a sprite 0x93 actor
// within reach of the player (actor 0). MOTHER3_SAVE_CRICKET=0: always the frog.
bool cricket_save(const Mem& m) {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_SAVE_CRICKET"); return !(e && *e == '0'); }();
    if (!on || !m.ew || m.u16(0x0200C3AC) != kCricketRoom) return false;
    constexpr std::uint32_t kObjects = 0x0200C3C8, kStride = 0xD0;
    const int px = std::int16_t(m.u16(kObjects)) >> 4, py = std::int16_t(m.u16(kObjects + 2)) >> 4;
    for (std::uint32_t j = 1; j < 25; ++j) {
        const std::uint32_t o = kObjects + kStride * j;
        if (m.u16(o + 0x88) != kCricketSprite) continue;
        const int x = std::int16_t(m.u16(o)) >> 4, y = std::int16_t(m.u16(o + 2)) >> 4;
        if (std::abs(x - px) <= 32 && std::abs(y - py) <= 24) return true;
    }
    return false;
}

// ---- list arrows (battle item / PSI list OBJ tiles from ROM) ---------------------
struct ListArrows {
    Img up, down;   // 8x8, the tiles 1:1 (row 0 and 7 blank)
    void load(const Mem& m) {
        // The measured tiles, used when the ROM copy does not check out.
        static const char* kDown[8] = {"........", "11111111", "13333331", "13333331",
                                       ".133331.", "..1331..", "...11...", "........"};
        static const std::uint16_t kPal[4] = {0, 0x14A7, 0, 0x021F};
        unsigned idx[8][8];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) idx[y][x] = kDown[y][x] == '.' ? 0u : unsigned(kDown[y][x] - '0');
        Px pal[16] = {};
        for (int i = 0; i < 4; ++i) pal[i] = from555(kPal[i]);
        bool rom_ok = m.in_rom(kArrowUpTile, 32) && m.in_rom(kArrowDownTile, 32) && m.in_rom(kArrowPalette, 32);
        unsigned rup[8][8] = {}, rdn[8][8] = {};
        if (rom_ok) {
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const std::uint8_t bu = m.r8(kArrowUpTile + std::uint32_t(y * 4 + x / 2));
                    const std::uint8_t bd = m.r8(kArrowDownTile + std::uint32_t(y * 4 + x / 2));
                    rup[y][x] = (x & 1) ? (bu >> 4) : (bu & 15);
                    rdn[y][x] = (x & 1) ? (bd >> 4) : (bd & 15);
                }
            // The pair must be each other's vertical flip, drawn with
            // colours 1 and 3 only, the shape measured in battle.
            for (int y = 0; y < 8 && rom_ok; ++y)
                for (int x = 0; x < 8; ++x)
                    if (rup[y][x] != rdn[7 - y][x] || rdn[y][x] != idx[y][x]) { rom_ok = false; break; }
        }
        if (rom_ok) {
            for (int i = 1; i < 16; ++i) pal[i] = from555(m.r16(kArrowPalette + 2 * std::uint32_t(i)) & 0x7FFF);
        } else {
            std::fprintf(stderr, "[mother3:saveview] list arrows not at %08X/%08X: using the measured copy\n",
                         kArrowUpTile, kArrowDownTile);
        }
        up.reset(8, 8);
        down.reset(8, 8);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                const unsigned d = idx[y][x];
                if (d) { down.at(x, y) = pal[d]; up.at(x, 7 - y) = pal[d]; }
            }
    }
    // Outward offset at tick t: 0,1,2,3,4,3,2,1 px, 8 ticks each.
    static int bob(std::uint32_t t) {
        static const int kSeq[8] = {0, 1, 2, 3, 4, 3, 2, 1};
        return kSeq[(t >> 3) & 7];
    }
};

// Deterministic, host-only randomness (never touches the guest RNG).
struct XorShift {
    std::uint32_t s = 0x2545F491u;
    std::uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    int range(int lo, int hi) { return lo + int(next() % std::uint32_t(hi - lo + 1)); }   // inclusive
};

// The frog in the bar (user's rules, round 8): it stays on the right half of
// the screen (the caller's range); it idles, looks around, croaks, and now
// and then goes somewhere: ALWAYS the way it is facing, with at most 3 little
// hops or at most 2 big jumps in a row, then it stops and thinks a while
// (3-6 s) before anything else. Facing straight up or down, or a wall
// ahead, it turns first. One tick per presented guest frame.
struct Frog {
    enum State { Idle, Look, Croak, Walk, Jump };
    static constexpr int kHopPx = 3, kJumpPx = 8;
    static constexpr int kMaxHops = 3, kMaxJumps = 2;
    XorShift rng;
    State st = Idle;
    int x = 0;        // centre (output px)
    int dir = 1;      // frame index 0..7 (0 down, 1 down-left, 2 left, 3 up-left, 4 up, 5 up-right, 6 right, 7 down-right)
    int t = 0;        // ticks in state
    int dur = 60;
    int left = 0;     // moves still to make in this trip (hops or jumps)
    int frame = 1;
    int lift = 0;     // extra px up (walk bob)
    bool placed = false;
    bool compact = false;   // 16 px bar (240x160): little hops only, no bob

    void reset() { *this = Frog(); }
    void start(State s, int d) { st = s; t = 0; dur = d; }
    static int dsign(int d) { return (d >= 1 && d <= 3) ? -1 : (d >= 5 && d <= 7) ? 1 : 0; }
    int sign() const { return dsign(dir); }
    int room(int xmin, int xmax) const { return sign() > 0 ? xmax - x : sign() < 0 ? x - xmin : 0; }
    void think() { start(Idle, rng.range(180, 360)); }   // after a trip: a longer pause
    void rest() { start(Idle, rng.range(60, 140)); }

    // Turns: toward a side with room (a facing it can move along).
    void turn(int xmin, int xmax) {
        const bool can_l = x - xmin >= kHopPx, can_r = xmax - x >= kHopPx;
        int side = can_l && can_r ? (rng.range(0, 1) ? 1 : -1) : can_l ? -1 : can_r ? 1 : 0;
        if (side == 0) { dir = rng.range(0, 1) ? 0 : 4; start(Look, rng.range(30, 70)); return; }
        static const int kL[3] = {1, 2, 3}, kR[3] = {5, 6, 7};
        int d;
        do { d = side < 0 ? kL[rng.range(0, 2)] : kR[rng.range(0, 2)]; } while (d == dir);
        dir = d;
        start(Look, rng.range(30, 70));
    }

    void go(int xmin, int xmax) {
        const int r = room(xmin, xmax);
        if (r < kHopPx) { turn(xmin, xmax); return; }
        // The compact bar (16 px) has no headroom for a jump's arc.
        const bool big = !compact && r >= kJumpPx && rng.range(0, 2) == 0;
        if (big) {
            left = std::min(rng.range(1, kMaxJumps), r / kJumpPx);
            start(Jump, 22);
        } else {
            left = std::min(rng.range(1, kMaxHops), r / kHopPx);
            start(Walk, 12);
        }
    }

    // A move done: the next one of the trip if there is room, else a pause.
    void next(State s, int xmin, int xmax) {
        --left;
        const int need = s == Jump ? kJumpPx : kHopPx;
        if (left > 0 && room(xmin, xmax) >= need) start(s, s == Jump ? 22 : 12);
        else { left = 0; think(); }
    }

    void tick(int xmin, int xmax) {
        if (xmax < xmin) xmax = xmin;
        x = std::clamp(x, xmin, xmax);
        ++t;
        lift = 0;
        switch (st) {
        case Idle:
            frame = dir;
            if (t >= dur) {
                // 4 in 10 look around, 2 croak, 4 go somewhere.
                const int r = rng.range(0, 9);
                if (r <= 3) {
                    static const int kDirs[8] = {0, 1, 7, 2, 6, 3, 5, 4};
                    int d;
                    do { d = kDirs[rng.range(0, 7)]; } while (d == dir);
                    dir = d;
                    start(Look, rng.range(30, 70));
                } else if (r <= 5) {
                    start(Croak, 96);
                } else {
                    go(xmin, xmax);
                }
            }
            break;
        case Look:
            frame = dir;
            if (t >= dur) rest();
            break;
        case Croak:
            // anim 17+: throat frame (8+dir) and rest (dir), 12 ticks each.
            frame = ((t - 1) / 12) % 2 == 0 ? 8 + dir : dir;
            if (t >= dur) rest();
            break;
        case Walk: {
            // One little hop: squat 4, stretch 6 (3 px forward, 1 px up), stand 2.
            const int k = t - 1;
            if (k < 4) frame = 16 + dir;
            else if (k < 10) {
                frame = 24 + dir;
                lift = (!compact && k >= 5 && k <= 8) ? 1 : 0;   // compact: the stretch frame already fills the bar
                if (k == 5 || k == 7 || k == 9) x += sign();
            } else frame = dir;
            if (k >= 11) next(Walk, xmin, xmax);
            break;
        }
        case Jump: {
            // anim 9+: squat 2, stretch 2, rise 4, air 4, leap 4, land 2, squat 4;
            // 8 px forward while off the ground.
            static const int kSeq[7][2] = {{16, 2}, {24, 2}, {32, 4}, {40, 4}, {48, 4}, {56, 2}, {16, 4}};
            int k = t - 1, i = 0;
            while (i < 6 && k >= kSeq[i][1]) { k -= kSeq[i][1]; ++i; }
            frame = kSeq[i][0] + dir;
            const int tt = t - 1;
            if (tt >= 4 && tt < 20 && (tt & 1)) x += sign();
            if (t >= dur) next(Jump, xmin, xmax);
            break;
        }
        }
        x = std::clamp(x, xmin, xmax);
    }
};

// ---- the list model -------------------------------------------------------------
SaveListSource g_source = nullptr;
bool g_fake = false;
bool g_installed = false;   // save_view_filter handed out the filter

// Feedback for the slot store's worker (save_view_has_dimmed /
// save_view_presented_frames): the dimmed pictures cached, as
// (mode << 32) | entry key, mirrored from the cache under a lock (a window
// may present from another thread than the game's), and the list frames
// presented.
std::mutex g_dim_m;
std::set<std::uint64_t> g_dim;
std::atomic<std::uint64_t> g_presented{0};
void dim_note(int mode, std::uint32_t key) {
    std::lock_guard<std::mutex> lk(g_dim_m);
    g_dim.insert((std::uint64_t(mode & 0xFF) << 32) | key);
}
void dim_forget(std::uint32_t key) {
    std::lock_guard<std::mutex> lk(g_dim_m);
    if (!key) {
        g_dim.clear();
        return;
    }
    for (int mode : {7, 8}) g_dim.erase((std::uint64_t(mode) << 32) | key);
}

// The band's vertical layout for a view `H` pixels tall (save_view_band_rows).
struct Band {
    bool full;      // header and footer bars (H >= 200)
    int bar;        // top bar height
    int top, bot;   // band
    int row_y0;     // first full row (the peek row's bottom shows above it)
    int full_rows;  // whole rows under the peek row
    int cut;        // pixels of the cut row below them
};
Band band_of(int H) {
    Band b{};
    b.full = H >= 200;
    b.bar = b.full ? 24 : 16;
    b.top = b.bar;
    b.bot = b.full ? H - 24 : H;
    // First full row 6 px under the top bar: the row above it peeks out there
    // (its bottom 4 px and outline). Compact: the same, the third row shows 10 px.
    b.row_y0 = b.bar + 6;
    b.full_rows = std::max(2, (b.bot - b.row_y0) / 64);
    b.cut = std::clamp(b.bot - (b.row_y0 + 64 * b.full_rows), 0, 63);
    return b;
}

bool native_active(const Mem& m) {
    const unsigned mode = m.u8(kListMode);
    return m.u8(kEngineMode) == 9 && m.u8(kCurrentMenu) == 0x10 && (mode == 7 || mode == 8);
}

// A row's content key. The window colour byte (+0x21) is left out: it changes
// only the selected box's fill (BG palette 2 entry 13), which every picture is
// recoloured to as the palette is now (recolor_to_now); with it in the key a
// colour picked in the title's picker made the file a new, never-captured
// content, so its box went empty behind the submenu (round 9 film).
constexpr std::uint32_t kEntryColourByte = 0x21;
std::uint32_t entry_key_raw(const std::uint8_t* e) {
    std::uint32_t h = 0x811C9DC5u;
    for (std::uint32_t i = 0; i < kEntrySize; ++i) {
        h ^= i == kEntryColourByte ? 0u : e[i];
        h *= 0x01000193u;
    }
    return h ? h : 1u;
}

bool prompt_open(const Mem& m) { return (m.io16(0x00) & 0x0100) != 0; }

bool native_model(const Mem& m, SaveListModel* out) {
    *out = SaveListModel();
    out->active = native_active(m);
    if (!out->active) return false;
    out->mode = m.u8(kListMode);
    out->rows = 2;
    out->native_cursor = int(m.u32(kSaveCursor) & 1);
    out->cursor = out->native_cursor;
    for (int k = 0; k < 2; ++k) {
        const std::uint8_t* e = m.ew + (kHeaderEntries + kEntrySize * std::uint32_t(k) - 0x02000000);
        out->native_key[k] = entry_key_raw(e);
        out->key[k] = out->native_key[k];
        out->empty[k] = !(e[0x60] & 1);
    }
    out->header = out->mode == 8 ? SaveHeader::Load : SaveHeader::Save;
    if (prompt_open(m) && m.u16(kPromptKind) == 5) {
        const unsigned action = m.u16(kPromptAction);
        if (action == 0x1C) out->header = SaveHeader::Erase;
        else if (action == 0x1E || action == 0x1F) {
            out->header = SaveHeader::Copy;
            out->copy_target = 1 - out->cursor;
        }
    }
    return true;
}

// MOTHER3_SAVE_VIEW_FAKE=1: 99 rows over the native 2 for presentation tests.
// The virtual cursor follows the native cursor's moves (direction from the
// held key); 05/12/37 and AUTO repeat the native files, the rest are empty.
struct FakeDir {
    bool was_active = false;
    int last_native = 0;
    int cursor = 0;
} g_fakedir;

bool fake_model(const Mem& m, SaveListModel* out) {
    if (!native_model(m, out)) { g_fakedir.was_active = false; return false; }
    auto& f = g_fakedir;
    if (!f.was_active) { f.cursor = out->native_cursor; f.last_native = out->native_cursor; }
    if (out->native_cursor != f.last_native) {
        const unsigned keys = m.io16(gba::IoReg::KEYINPUT);
        const bool down = !(keys & 0x80);
        f.cursor = (f.cursor + (down ? 1 : 98)) % 99;
        f.last_native = out->native_cursor;
    }
    f.was_active = true;
    const std::uint32_t k0 = out->native_key[0], k1 = out->native_key[1];
    const bool e0 = out->empty[0], e1 = out->empty[1];
    out->rows = 99;
    out->last_is_auto = true;
    out->cursor = f.cursor;
    for (int v = 0; v < 99; ++v) { out->key[v] = 0xE3E3E3E3u; out->empty[v] = true; }
    auto set = [&](int v, int src) { out->key[v] = src ? k1 : k0; out->empty[v] = src ? e1 : e0; };
    set(0, 0); set(1, 1); set(4, 0); set(11, 1); set(36, 1); set(98, 0);
    if (out->header == SaveHeader::Copy) {
        int t = (f.cursor + 1) % 98;
        for (int i = 0; i < 98 && !out->empty[t]; ++i) t = (t + 1) % 98;
        out->copy_target = t;
    }
    return true;
}

// ---- the view ---------------------------------------------------------------------
enum Style { kSel = 0, kDim = 1 };

struct CacheItem {
    Img img;
    bool restyled = false;   // derived from the other style (palette remap)
    bool has_pal = false;    // the box's BG palette (2 selected / 3 dimmed) when captured
    Px pal[16] = {};
};

// One native box as presented. The RAM (entry key, cursor) can be ahead of
// the pixels: the game draws a re-paged entry over the next frames (LV/TIME
// on the next one, the strings within 2, the title's BG1 names 3-4 frames
// after a redraw) and on a lag frame even the palette swap of a cursor move
// shows one frame late (verify round 1). So:
//   key_age: frames since the RAM entry changed (content);
//   style:   the style the PIXELS show: the RAM style once the box fill has
//            changed after the cursor moved (or one frame later at most);
//   usable:  a trustworthy live picture of (key, style);
//   live_ok: settled enough to be cached.
struct BoxTrack {
    Img cur, prev;
    std::uint32_t key = 0;
    int key_age = 0;
    int style = -1;        // pixel style
    int ram_style = -1;
    int pending = 0;       // frames the RAM style has differed from the pixel style
    Px fill = 0;
    int stable = 0;
    bool usable = false;
    bool live_ok = false;
    bool was_usable = false;   // usable on the previous frame
    bool faded_ok = false;     // usable on the previous frame while faded
    bool fade_end = false;     // steady since the frame its list's fade ended, content carried through it
    float last_f = 0.0f;
};

struct Anim {
    // Generic eased value: value = from + (to - from) * table[i].
    float from = 0, to = 0;
    int i = 0;
    const float* table = nullptr;
    int n = 0;
    float value() const { return table && i < n ? from + (to - from) * table[i] : to; }
    void retarget(float target, const float* t, int count) {
        from = value(); to = target; i = 0; table = t; n = count;
    }
    void set(float v) { from = to = v; i = 0; table = nullptr; n = 0; }
    void tick() { if (table && i < n) ++i; }
};
// 2.4: scroll offsets 64, 40, 24, 13, 6, 2, 1, 0 (as fractions of the move).
const float kScrollT[8] = {0.0f, 24.f / 64, 40.f / 64, 51.f / 64, 58.f / 64, 62.f / 64, 63.f / 64, 1.0f};
// 2.4: selection shift 0, 3, 6, 8, 9, 10 (of 10).
const float kShiftT[6] = {0.0f, 0.3f, 0.6f, 0.8f, 0.9f, 1.0f};

struct View {
    bool ready = false;
    bool enabled = true;
    Font font;
    FrogSprite frog_sprite;
    Frog frog;
    CricketSprite cricket_sprite;
    bool cricket = false;   // this list was opened at room 387's cricket
    ListArrows arrows;
    std::uint32_t arrow_t = 0;   // bob ticks (guest frames since the list opened)
    bool active = false;
    std::uint64_t last_frame = ~0ull;
    unsigned long long epoch = 0;
    int last_w = 0, last_h = 0;
    std::map<std::pair<std::uint32_t, int>, CacheItem> cache;
    Img tmpl[2];          // empty box frame per style (placeholder)
    bool tmpl_ok[2] = {false, false};
    Px tmpl_pal[2][16] = {};   // box palette when the frame was taken
    Px window_color = kDefaultWindow;
    BoxTrack box[2];
    int top = 0, cursor = 0, rows = 0;
    int full_rows = 2;   // whole rows the band holds under the peek row
    Anim scroll;
    std::map<int, Anim> shift;   // per entry
    int dx = 10;
    // "Salvando..." hold
    Img held_prompt;
    int held_x = 0, held_y = 0, held_frames = 0;
    float last_fade = 0.0f;
    bool trace = false;

    void init(const Mem& m) {
        if (ready) return;
        ready = true;
        const char* t = std::getenv("MOTHER3_SAVE_VIEW_TRACE");
        trace = t && *t && *t != '0';
        font.load(m);
        frog_sprite.load(m);
        if (!frog_sprite.ok) std::fprintf(stderr, "[mother3:saveview] frog sprite 0x81 not decoded\n");
        cricket_sprite.load();
        arrows.load(m);
    }

    // Colour pairs learned from the same entry captured in both styles
    // (selected <-> dimmed), counted: learned[to_style][from] -> {to: n}.
    std::map<Px, std::map<Px, int>> learned[2];
    Px learned_window = 0;
    // A live picture kept with the box palette it was taken with, so it can be
    // shown recoloured to the palette as it is now (the row keys leave the
    // window colour out: a colour picked for a file keeps its pictures).
    struct Snap {
        Img img;
        Px pal[16] = {};
    };
    static Snap snap_of(const Img& img, int style, const Mem& m) {
        Snap s;
        s.img = img;
        for (int i = 0; i < 16; ++i) s.pal[i] = from555(m.pal16(unsigned((style == kSel ? 2 : 3) * 16 + i)));
        return s;
    }
    const Img* now_coloured(const Snap& sn, int style, const Mem& m, Img* scratch) const {
        if (!scratch || last_fade != 0.0f) return &sn.img;
        *scratch = sn.img;
        return recolor_to_now(scratch, sn.pal, style, m) ? scratch : &sn.img;
    }
    std::map<std::pair<std::uint32_t, int>, Snap> recent;   // usable live pictures
    // Title boxes shown live before their names are trusted (settle 5-6, see
    // picture()'s last resort): the fallback of last resort for a row whose
    // box has moved on before it ever was usable (recheck of 6b3e060: in a
    // held or fast scroll the title redraws every 6 frames, so settle never
    // reached 7, nothing reached `recent`, and the row the cursor left was an
    // empty box until its picture was captured; 2bf5c98, which took boxes live
    // from settle 5, restyled it).
    std::map<std::pair<std::uint32_t, int>, Snap> provisional;
    std::set<std::uint32_t> learned_keys;
    int move_lag = 0;
    // The prompt window on screen (BG0 extent) and where it is placed.
    std::uint64_t prompt_win_sig = ~0ull;
    bool prompt_anchored = false;
    SaveHeader prompt_header = SaveHeader::Save;
    int prompt_copy_target = -1;
    // Per entry: the last picture shown for it (and the entry key it showed),
    // and when its current key was first seen.
    struct RowShown {
        std::uint32_t key = 0;
        int style = -1;
        Img img;
        std::uint32_t seen_key = 0;
        std::uint64_t seen_at = 0;
    };
    std::map<int, RowShown> row_shown;

    // Cache key of an entry in the list on screen: the frog and title lists
    // may draw one entry differently, so their pictures never mix.
    int cur_mode = 7;
    std::uint32_t ck(std::uint32_t key) const { return cur_mode == 8 ? (key * 0x9E3779B1u) ^ 0x5BD1E995u : key; }

    // Pictures (cache, recent, learned colours, empty frames) are pictures of
    // CONTENT (entry key, style, list): they stay valid across list opens,
    // state loads and view-size changes (verify round 2: every open, and every
    // state load with the list open, started from nothing, so rows the game
    // had already drawn showed as empty boxes again). Only the motion and the
    // live box tracking start over. Bounded: past kMaxCache pictures the cache
    // starts over.
    static constexpr std::size_t kMaxCache = 400;
    void clear_session() {
        if (cache.size() > kMaxCache) {
            cache.clear();
            provisional.clear();
            dim_forget(0);
        }
        for (auto& b : box) b = BoxTrack();
        shift.clear();
        scroll.set(0);
        held_frames = 0;
        prompt_win_sig = ~0ull;
        row_shown.clear();
    }

    // Learns colour pairs from two captures of one entry (same content).
    void learn(const Img& sel, const Img& dim) {
        if (sel.w != kBoxW || dim.w != kBoxW || sel.h != kBoxH || dim.h != kBoxH) return;
        for (int y = 7; y < kBoxH - 7; ++y)
            for (int x = 28; x < kBoxW - 7; ++x) {
                const Px a = sel.at(x, y), b = dim.at(x, y);
                if (!(a >> 24) || !(b >> 24)) continue;
                ++learned[kDim][a][b];
                ++learned[kSel][b][a];
            }
    }
    bool learned_colour(int to_style, Px from, Px* to) const {
        const auto it = learned[to_style].find(from);
        if (it == learned[to_style].end()) return false;
        int best = 0;
        for (const auto& e : it->second)
            if (e.second > best) { best = e.second; *to = e.first; }
        return best > 0;
    }

    // A box is a trustworthy live picture of its RAM entry in its pixel style.
    bool usable(int k, const SaveListModel& mdl, bool covered, float f) const {
        const BoxTrack& b = box[k];
        // While the list fades the title names may still be on their way:
        // shown anyway, never kept (nothing faded is cached).
        // Title: the names redraw after a move or a page clears BG1, and the
        // cleared map reaches the screen at settle 4-5, the names at 6
        // (measured on the native picture). Taken live from 5 on, a box
        // showed no name for 1-2 frames (final verify: "Flint" vanished from
        // a row after a move); 7 leaves a frame of margin. Until then the
        // row is drawn from its cached / restyled picture (portraits from
        // the live box, see picture()).
        return !covered && b.cur.w == kBoxW && b.key_age >= 3 && (b.stable >= 1 || f > 0.0f) &&
               (mdl.mode != 8 || mdl.settle >= 7 || f > 0.0f);
    }
    // A box steady enough to be shown live when nothing better exists, even
    // while the title names are not trusted (settle < 7; a name may still be
    // missing there): better than an empty frame.
    static bool live_fallback_ok(const BoxTrack& b, const SaveListModel& mdl, bool covered) {
        return !covered && b.cur.w == kBoxW && b.key_age >= 3 && b.stable >= 1 && mdl.settle >= 5;
    }

    // Least-squares fade of BG PAL RAM toward black against the menu's
    // full-brightness palette (gSomeBlend+0xC624). 1 = black.
    static float fade(const Mem& m) {
        if (m.io16(0x00) == 0) return 1.0f;
        if ((m.io16(0x00) & 0x0080)) return 0.0f;
        double nb = 0, db = 0;
        const std::uint8_t* tp = m.ew + (kTargetBgPal - 0x02000000);
        for (int i = 1; i < 256; ++i) {
            const unsigned c = m.pal16(unsigned(i)) & 0x7FFF;
            const unsigned t = (tp[2 * i] | (unsigned(tp[2 * i + 1]) << 8)) & 0x7FFF;
            for (int s = 0; s < 15; s += 5) {
                const double x = (c >> s) & 31, y = (t >> s) & 31;
                nb += (y - x) * y;
                db += y * y;
            }
        }
        if (db <= 0) return 0.0f;
        const double tb = std::clamp(nb / db, 0.0, 1.0);
        double rb = 0;
        for (int i = 1; i < 256; ++i) {
            const unsigned c = m.pal16(unsigned(i)) & 0x7FFF;
            const unsigned t = (tp[2 * i] | (unsigned(tp[2 * i + 1]) << 8)) & 0x7FFF;
            for (int s = 0; s < 15; s += 5) {
                const double x = (c >> s) & 31, y = (t >> s) & 31;
                rb += std::abs(x - y * (1 - tb));
            }
        }
        rb /= 765.0;
        if (rb > 2.0) return 0.0f;   // not this palette: assume no fade
        return tb < 0.012 ? 0.0f : (tb > 0.988 ? 1.0f : float(tb));
    }

    // Palette remap selected <-> dimmed from live PAL RAM: BG 2<->3, OBJ 11<->4,
    // OBJ 7<->0 (portraits). Used only until a real capture of that style.
    // The content (text, portraits, LV, TIME) of `src` remapped onto the empty
    // frame of the target style; the feather is left out of a dimmed result.
    bool restyle(const Img& src, int to_style, const Mem& m, Img* out) const {
        if (!tmpl_ok[to_style] || src.w != kBoxW || src.h != kBoxH) return false;
        // Portraits (OBJ 7 / 0) and icons (OBJ 11 / 4) first. Inside the box
        // the BG pair only matters toward the selected style: the dimmed
        // text's (33,33,33) is the selected text's black, while the selected
        // box's black text stays black when dimmed (BG 2 index 9 is black,
        // BG 3 index 9 is (33,33,33); measured on the PT-BR list).
        // The second portrait is OBJ 6 selected / 1 dimmed (measured on the
        // native 2-slot list, round 9: a dimmed box with two members).
        static const int kPairs[4][2] = {{16 + 11, 16 + 4}, {16 + 7, 16 + 0}, {16 + 6, 16 + 1}, {2, 3}};
        std::vector<std::pair<Px, Px>> map;
        for (const auto& pr : kPairs) {
            if (pr[0] == 2 && to_style == kDim) continue;
            const int from = to_style == kDim ? pr[0] : pr[1];
            const int to = to_style == kDim ? pr[1] : pr[0];
            for (int i = 1; i < 16; ++i) {
                const Px a = from555(m.pal16(unsigned(from * 16 + i)));
                const Px b = from555(m.pal16(unsigned(to * 16 + i)));
                bool dup = false;
                for (const auto& e : map) dup = dup || e.first == a;
                if (!dup) map.emplace_back(a, b);
            }
        }
        *out = tmpl[to_style];
        recolor_to_now(out, tmpl_pal[to_style], to_style, m);   // the frame in the box palette as it is now
        const Px src_fill = src.at(7, 40);
        for (int y = 7; y < kBoxH - 7; ++y)
            for (int x = to_style == kDim ? 28 : 7; x < kBoxW - 7; ++x) {
                Px p = src.at(x, y);
                if (!(p >> 24) || p == src_fill) continue;
                Px q = 0;
                if (x >= 28 && learned_colour(to_style, p, &q)) {
                    p = q;   // measured on this screen (both styles of one entry)
                } else {
                    for (const auto& e : map)
                        if (e.first == p) { p = e.second; break; }
                }
                out->at(x, y) = p;
            }
        return true;
    }

    void make_template(int style, const Img& src, const Mem& m) {
        Img t = src;
        const Px fill = src.at(7, 40);
        for (int y = 7; y < kBoxH - 7; ++y)
            for (int x = 7; x < kBoxW - 7; ++x)
                if (t.at(x, y) >> 24) t.at(x, y) = fill;
        tmpl[style] = std::move(t);
        tmpl_ok[style] = true;
        for (int i = 0; i < 16; ++i) tmpl_pal[style][i] = from555(m.pal16(unsigned((style == kSel ? 2 : 3) * 16 + i)));
        if (style == kSel) window_color = fill;
    }

    // `img` captured with box palette `pal` (BG 2 selected / 3 dimmed),
    // recoloured to that palette as it is now (the window colour of another
    // file, or one changed since). False: nothing to change.
    static bool recolor_to_now(Img* img, const Px pal[16], int style, const Mem& m) {
        const int bank = style == kSel ? 2 : 3;
        std::vector<std::pair<Px, Px>> map;
        for (int i = 1; i < 16; ++i) {
            const Px now = from555(m.pal16(unsigned(bank * 16 + i)));
            if (now != pal[i]) map.emplace_back(pal[i], now);
        }
        if (map.empty()) return false;
        for (auto& p : img->px)
            for (const auto& e : map)
                if (e.first == p) { p = e.second; break; }
        return true;
    }

    // Capture native box k from the native picture; returns whether it is a
    // stable picture of its current entry and style.
    void capture(const Mem& m, int k, const std::uint8_t* rgb_buf, int W, int nl, int nt, const SaveListModel& mdl,
                 bool covered, float f, Px backdrop) {
        BoxTrack& b = box[k];
        const int ram_style = k == mdl.native_cursor ? kSel : kDim;
        b.prev = std::move(b.cur);
        grab(rgb_buf, W, nl, nt, 0, kBoxTop + kBoxPitch * k, kBoxW, kBoxH, &b.cur);
        clear_from_border(&b.cur, [&](int, int, Px p) { return p == backdrop; });
        if (mdl.native_key[k] != b.key) {
            b.key = mdl.native_key[k];
            b.key_age = 0;
            b.fade_end = false;
        } else {
            ++b.key_age;
        }
        // Pixel style: the box fill changes with the palette swap of a cursor
        // move; until it does (a lag frame, at most 2 frames) the pixels still
        // show the old style.
        // The fill is a BG palette 2 colour in a selected box and a palette 3
        // colour in a dimmed one (both palettes are static; the game swaps
        // the boxes' map palette numbers, which can reach the screen up to 3
        // frames after the cursor moved: measured).
        const Px fill = b.cur.at(7, 40);
        bool in2 = false, in3 = false;
        for (int i = 1; i < 16; ++i) {
            in2 = in2 || from555(m.pal16(unsigned(2 * 16 + i))) == fill;
            in3 = in3 || from555(m.pal16(unsigned(3 * 16 + i))) == fill;
        }
        b.ram_style = ram_style;
        const int old_style = b.style;
        if (in2 != in3) {
            b.style = in2 ? kSel : kDim;
            b.pending = 0;
        } else if (b.style < 0 || ram_style == b.style) {
            b.style = ram_style;
            b.pending = 0;
        } else if (fill != b.fill || ++b.pending > 8) {
            b.style = ram_style;
            b.pending = 0;
        }
        b.fill = fill;
        bool same = b.prev.w == b.cur.w && b.prev.h == b.cur.h;
        if (same) {
            // The feather bobs in the selected box: native x 0..27 is left out.
            const int x0 = b.style == kSel ? 28 : 0;
            for (int y = 0; y < kBoxH && same; ++y)
                for (int x = x0; x < kBoxW; ++x)
                    if (b.prev.at(x, y) != b.cur.at(x, y)) { same = false; break; }
        }
        b.stable = same ? b.stable + 1 : 0;
        // Pixels that changed only because the whole box changed brightness
        // (the last frame of the opening fade) or style (the palette swap of
        // a cursor move, portraits included, on one frame: measured) still
        // show the same, complete content (verify round 2: a 1-frame flash of
        // empty boxes at the end of every fade, and the dimmed portraits of
        // a restyled box on the first frame of a move).
        const bool same_content = !covered && b.key_age >= 3 && b.cur.w == kBoxW &&
                                  ((b.faded_ok && f < b.last_f) ||
                                   (old_style >= 0 && b.style != old_style && b.was_usable && mdl.mode == 7));
        // The first frame after a fade the box was usable through: only its
        // brightness changed, so its content is as steady as before the
        // fade's last step and one more steady frame is enough to cache it
        // (live_ok below; otherwise 2). The opening's first worker page then
        // comes as early as 17f1920's guest-side hold, now confirmed.
        if (b.stable == 0) b.fade_end = false;
        if (!covered && b.key_age >= 3 && b.cur.w == kBoxW && b.faded_ok && f == 0.0f && b.last_f > 0.0f)
            b.fade_end = true;
        const bool strict = usable(k, mdl, covered, f);
        b.usable = strict || same_content;
        b.was_usable = b.usable;
        b.faded_ok = b.usable && f > 0.0f;
        b.last_f = f;
        if (strict && f == 0.0f) {
            // Seen whole and right, if not yet settled enough to cache: the
            // fallback before a blank placeholder.
            if (recent.size() > 64) recent.clear();
            recent[{ck(b.key), b.style}] = snap_of(b.cur, b.style, m);
            // One entry seen in both styles teaches the exact colour pairs
            // (usually 2-3 frames after the first cursor move).
            if (b.stable >= 1 && !learned_keys.count(ck(b.key))) {
                const auto o = recent.find({ck(b.key), 1 - b.style});
                if (o != recent.end()) {
                    if (window_color != learned_window) {
                        learned[0].clear();
                        learned[1].clear();
                        learned_keys.clear();
                        learned_window = window_color;
                    }
                    learn(b.style == kSel ? b.cur : o->second.img, b.style == kSel ? o->second.img : b.cur);
                    learned_keys.insert(ck(b.key));
                }
            }
        }
        if (!strict && f == 0.0f && live_fallback_ok(b, mdl, covered)) {
            if (provisional.size() > 64) provisional.clear();
            provisional[{ck(b.key), b.style}] = snap_of(b.cur, b.style, m);
        }
        b.live_ok = b.usable && f == 0.0f && (b.stable >= 2 || (b.fade_end && b.stable >= 1)) && b.key_age >= 4 &&
                    mdl.capture_ok && b.style == ram_style;
        if (b.live_ok) {
            const int style = b.style;
            if (trace && !cache.count({ck(b.key), style}))
                std::fprintf(stderr, "[mother3:saveview] cached native %d key=%08x style=%d settle=%d\n", k, b.key,
                             style, mdl.settle);
            auto& item = cache[{ck(b.key), style}];
            item.img = b.cur;
            item.restyled = false;
            item.has_pal = true;
            for (int i = 0; i < 16; ++i) item.pal[i] = from555(m.pal16(unsigned((style == kSel ? 2 : 3) * 16 + i)));
            make_template(style, b.cur, m);   // the empty frame of this style
            if (style == kDim) dim_note(mdl.mode, b.key);   // the worker's page is captured
        }
    }

    // The picture for entry e in style s (nullptr: none), and whether it is
    // live (faded with the frame).
    const Img* picture(const SaveListModel& mdl, int e, int s, const Mem& m, bool* live, bool covered[2], Img* scratch) {
        *live = false;
        const std::uint32_t key = mdl.key[e];
        for (int k = 0; k < 2; ++k) {
            const BoxTrack& b = box[k];
            if (b.key == key && b.style == s && b.usable && !covered[k]) { *live = true; return &b.cur; }
        }
        auto it = cache.find({ck(key), s});
        if (it != cache.end() && !it->second.restyled) {
            // The box palette changed since the capture (the window-colour
            // picker previews on the selected box; another file's colour):
            // recolour the cached box.
            const CacheItem& c = it->second;
            if (c.has_pal && last_fade == 0.0f && scratch) {
                *scratch = c.img;
                if (recolor_to_now(scratch, c.pal, s, m)) return scratch;
            }
            return &c.img;
        }
        const auto rc = recent.find({ck(key), s});
        if (rc != recent.end()) return now_coloured(rc->second, s, m, scratch);
        // The other style, cached or live and trustworthy, remapped (colour
        // pairs learned on this screen first, then the palettes). Never a
        // box whose pixels may still show another entry.
        if (scratch && last_fade == 0.0f) {
            bool ok = false;
            auto ot = cache.find({ck(key), 1 - s});
            if (ot != cache.end() && !ot->second.restyled && restyle(ot->second.img, s, m, scratch)) ok = true;
            if (!ok) {
                const auto ro = recent.find({ck(key), 1 - s});
                if (ro != recent.end() && restyle(ro->second.img, s, m, scratch)) ok = true;
            }
            for (int k = 0; k < 2 && !ok; ++k) {
                const BoxTrack& b = box[k];
                if (b.key == key && b.style == 1 - s && b.usable && !covered[k] && restyle(b.cur, s, m, scratch))
                    ok = true;
            }
            if (ok) {
                // A colour remap cannot know the portraits' selected colours
                // (several dimmed colours are the same black; verify round 2:
                // dimmed portraits on a selected box for 1-3 frames), nor
                // every dimmed one (final verify: whitish portraits on the
                // row a title move left, now that a title box is taken live
                // 2 frames later). The box that now shows this entry in this
                // style has them right already (the OBJ palette swap reaches
                // the screen with the BG one), even while the title's BG1
                // names are still being redrawn: its LV and portrait columns
                // are taken from it.
                // Only its non-fill pixels: the start of a name (BG1, x 54+)
                // may still be missing there.
                for (int k = 0; k < 2; ++k) {
                    const BoxTrack& b = box[k];
                    if (b.key != key || b.style != s || covered[k] || b.key_age < 2 || b.cur.w != kBoxW) continue;
                    const Px lf = b.cur.at(7, 40);
                    for (int y = 7; y < kBoxH - 7; ++y)
                        for (int x = kObjColumn0; x < kObjColumn1; ++x) {
                            const Px p = b.cur.at(x, y);
                            if ((p >> 24) && p != lf) scratch->at(x, y) = p;
                        }
                    break;
                }
            }
            if (ok) return scratch;
        }
        // Nothing seen of this entry yet: its live box, if its pixels are
        // steady, even while the title names are not trusted (settle < 7; a
        // name may still be missing there): better than an empty frame.
        for (int k = 0; k < 2; ++k) {
            const BoxTrack& b = box[k];
            if (b.key == key && b.style == s && live_fallback_ok(b, mdl, covered[k])) {
                *live = true;
                return &b.cur;
            }
        }
        // Last: a picture shown that way earlier (`provisional`), in this
        // style, or the other one remapped as above (portrait and LV columns
        // from a live box of this style, when there is one).
        const auto pv = provisional.find({ck(key), s});
        if (pv != provisional.end()) return now_coloured(pv->second, s, m, scratch);
        if (scratch && last_fade == 0.0f) {
            const auto po = provisional.find({ck(key), 1 - s});
            if (po != provisional.end() && restyle(po->second.img, s, m, scratch)) {
                for (int k = 0; k < 2; ++k) {
                    const BoxTrack& b = box[k];
                    if (b.key != key || b.style != s || covered[k] || b.key_age < 2 || b.cur.w != kBoxW) continue;
                    const Px lf = b.cur.at(7, 40);
                    for (int y = 7; y < kBoxH - 7; ++y)
                        for (int x = kObjColumn0; x < kObjColumn1; ++x) {
                            const Px p = b.cur.at(x, y);
                            if ((p >> 24) && p != lf) scratch->at(x, y) = p;
                        }
                    break;
                }
                return scratch;
            }
        }
        return nullptr;
    }

    std::string label(const SaveListModel& mdl, int e) const {
        if (mdl.last_is_auto && e == mdl.rows - 1) return "AUTO";
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%02d", e + 1);
        return buf;
    }

    std::string header_word(const SaveListModel& mdl) const {
        switch (mdl.header) {
        case SaveHeader::Save: return "Salvar";
        case SaveHeader::Load: return "Abrir";
        case SaveHeader::Erase: return "Apagar";
        case SaveHeader::Copy:
            if (mdl.copy_target >= 0 && mdl.copy_target < mdl.rows) return "Copiar para " + label(mdl, mdl.copy_target);
            return "Copiar";
        }
        return "";
    }

    // The window is linear: row r shows entry top + r, nothing before 01 or
    // after the last entry (the user's sketch: the row above the first full
    // one peeks out under the top bar; nothing peeks above 01). The cursor is
    // on the first or second full row; the window never starts past
    // R - full_rows, so at the end of the list the band is filled with rows
    // (a view holding only two full rows: R - 2, AUTO on the second row; a
    // taller one: the cursor then walks down the last rows, final verify:
    // 569x320 left half the band empty under AUTO).
    // A wrap (UP on 01, DOWN on the last) moves the window to the other end
    // with the same slide as a scroll in that direction.
    void on_cursor(const SaveListModel& mdl, bool opening) {
        const int R = mdl.rows;
        const int c = std::clamp(mdl.cursor, 0, R - 1);
        const int max_top = std::max(0, R - std::max(2, full_rows));
        if (opening || R != rows) {
            rows = R;
            cursor = c;
            top = std::min(c, max_top);
            scroll.set(0);
            shift.clear();
            shift[c].set(float(dx));
            return;
        }
        if (c == cursor) return;
        const int old_top = top;
        if (c == cursor + 1) {
            if (c == top + 2 && top < max_top) { top = top + 1; scroll.retarget(0, kScrollT, 8); scroll.from += 64; }
        } else if (c == cursor - 1) {
            if (c == top - 1) { top = c; scroll.retarget(0, kScrollT, 8); scroll.from -= 64; }
        } else {
            const bool wrap_down = cursor == R - 1 && c == 0;
            const bool wrap_up = cursor == 0 && c == R - 1;
            top = std::min(c, max_top);
            if (top != old_top && (wrap_down || wrap_up)) {
                scroll.set(wrap_down ? 64.0f : -64.0f);
                scroll.retarget(0, kScrollT, 8);
            } else {
                scroll.set(0);
            }
        }
        // Rows shown must hold the cursor on the first or second full row
        // (at the end of the list, any row of the last window).
        if (c < top || (c > top + 1 && top != max_top)) { top = std::min(c, max_top); scroll.set(0); }
        shift[cursor].retarget(0, kShiftT, 6);
        shift[c].retarget(float(dx), kShiftT, 6);
        cursor = c;
    }

    void tick_anims() {
        scroll.tick();
        for (auto it = shift.begin(); it != shift.end();) {
            it->second.tick();
            if (it->first != cursor && it->second.value() == 0.0f && !(it->second.table && it->second.i < it->second.n))
                it = shift.erase(it);
            else
                ++it;
        }
    }

    bool present(std::uint8_t* out, std::uint32_t W32, std::uint32_t H32, const gbarecomp::PresentFilterInfo* info);
};

View g_view;

bool View::present(std::uint8_t* out, std::uint32_t W32, std::uint32_t H32, const gbarecomp::PresentFilterInfo* info) {
    Mem m;
    if (!enabled || !info || !read_mem(&m)) return false;
    const int W = int(W32), H = int(H32);
    const int nl = int(info->native_left), nt = int(info->native_top);
    if (W < 240 || H < 160 || nl < 0 || nt < 0 || nl + 240 > W || nt + 160 > H) return false;
    init(m);

    if (epoch != g_runtime_state_epoch || W != last_w || H != last_h) {
        // A restart / state load / view-size change: drop captures and motion.
        epoch = g_runtime_state_epoch;
        last_w = W; last_h = H;
        clear_session();
        g_fakedir.was_active = false;
        active = false;
    }

    SaveListModel mdl;
    const bool on = (g_source ? g_source(&mdl) : native_model(m, &mdl)) && mdl.rows > 0;
    if (!on) {
        if (active) clear_session();
        active = false;
        return false;
    }
    cur_mode = mdl.mode;
    mdl.rows = std::min(mdl.rows, SaveListModel::kMaxRows);
    mdl.cursor = std::clamp(mdl.cursor, 0, mdl.rows - 1);

    const Band lay = band_of(H);
    const bool full = lay.full;
    const int bar = lay.bar;
    const int band_top = lay.top, band_bot = lay.bot;
    const int L = (W - 240) / 2;
    dx = std::clamp((W - 240) / 2 + 2, 2, 10);
    const int row_y0 = lay.row_y0;
    full_rows = lay.full_rows;

    const bool new_frame = info->frame_count != last_frame;
    const bool opening = !active;
    if (opening) {
        frog.reset();
        frog.x = full ? W - 19 : W - 22;
        frog.dir = 1;
        frog.start(Frog::Idle, 90);
        cricket = cricket_save(m);
        if (cricket) std::fprintf(stderr, "[mother3:saveview] the cricket's save point: the cricket in the bar\n");
    }
    active = true;
    if (new_frame) g_presented.fetch_add(1);

    const float f = fade(m);
    last_fade = f;
    const Px backdrop = from555(m.pal16(0));
    const bool prompt = prompt_open(m);
    int px_ = 0, py_ = 0, pw = 0, ph = 0;
    if (prompt) {
        px_ = m.u16(kPromptRect); py_ = m.u16(kPromptRect + 2);
        pw = m.u16(kPromptRect + 4); ph = m.u16(kPromptRect + 6);
        if (pw <= 0 || ph <= 0 || px_ + pw > 240 || py_ + ph > 160) pw = ph = 0;
    }
    bool covered[2] = {false, false};
    for (int k = 0; k < 2; ++k) {
        const int by = kBoxTop + kBoxPitch * k;
        covered[k] = prompt && (pw == 0 || (py_ < by + kBoxH && py_ + ph > by));
    }

    // The prompt on screen (2.6). The prompt kind and action change up to 3
    // frames before the game draws the next window (file submenu -> erase
    // question; verify of round 8: the submenu jumped to the centred place
    // and the header read "Apagar" over the submenu for 3 frames). Where the
    // window goes and the header it goes with are decided when a window
    // appears or changes, and kept while that same window stays.
    PromptLayer pl;
    bool lay_ok = false;
    if (prompt) {
        render_prompt_layer(m, &pl);
        lay_ok = !pl.empty();
    }
    if (lay_ok) {
        const std::uint64_t sig = (std::uint64_t(std::uint16_t(pl.wx0)) << 48) |
                                  (std::uint64_t(std::uint16_t(pl.wy0)) << 32) |
                                  (std::uint64_t(std::uint16_t(pl.wx1)) << 16) | std::uint16_t(pl.wy1);
        if (sig != prompt_win_sig) {
            const int kind = m.u16(kPromptKind);
            prompt_win_sig = sig;
            prompt_anchored = kind == 0 || kind == 1 || kind == 2;
            prompt_header = mdl.header;
            prompt_copy_target = mdl.copy_target;
        }
        mdl.header = prompt_header;
        mdl.copy_target = prompt_copy_target;
    } else if (!prompt) {
        prompt_win_sig = ~0ull;
    }

    if (new_frame) {
        for (int k = 0; k < 2; ++k) capture(m, k, out, W, nl, nt, mdl, covered[k], f, backdrop);
        // A cursor move reaches the native picture up to 3 frames after the
        // RAM (the boxes' palette swap): until it does, the list keeps the
        // previous selection, as the game's own picture does.
        const int k = mdl.native_cursor & 1;
        const bool lagging = !opening && mdl.cursor != cursor && !covered[0] && !covered[1] && f == 0.0f &&
                             box[k].style == kDim && box[1 - k].style == kSel && move_lag < 4;
        if (lagging) {
            ++move_lag;
        } else {
            move_lag = 0;
            on_cursor(mdl, opening);
        }
        if (!opening) tick_anims();
    } else if (opening) {
        on_cursor(mdl, true);
    }

    Canvas cv{out, W, H};
    cv.fill(0, 0, W, H, kBlack);
    cv.fill(0, band_top, W, band_bot, kBand);
    const Clip band{0, band_top, W, band_bot};

    // Rows: entries top-2 .. top+3 (the peek row above the first full one,
    // and one more each side while a scroll slides), clipped to the band.
    // Linear: nothing before entry 0 or after the last.
    const int R = mdl.rows;
    const float soff = scroll.value();
    Px sel_window = window_color;
    int sel_x = L + dx, sel_y = row_y0;
    const int sel_r = cursor - top;
    // As many rows as the band holds, the last one cut off (2.2; a 320-line
    // view holds four whole rows and part of a fifth), plus the peek row
    // above the first full one (and one more while a scroll slides).
    for (int r = -2; r <= 12; ++r) {
        const int e = top + r;
        const int y = row_y0 + 64 * r + int(std::lround(soff));
        if (y >= band_bot) break;
        if (e < 0 || e >= R) continue;
        if (y + kBoxH <= band_top) continue;
        const bool sel = r == sel_r;
        const auto sh = shift.find(e);
        const bool shifted = sel || e != cursor;
        const int x = L + int(std::lround(shifted && sh != shift.end() ? sh->second.value() : 0.0f));
        if (sel) { sel_x = x; sel_y = y; }
        bool live = false;
        Img recolored;
        const Img* pic = picture(mdl, e, sel ? kSel : kDim, m, &live, covered, &recolored);
        if (trace && new_frame)
            std::fprintf(stderr, "[mother3:saveview] f=%llu r=%d e=%d sel=%d y=%d x=%d pic=%s live=%d key=%08x cache=%zu tmpl=%d%d fade=%.2f "
                                 "box0 key=%08x age=%d st=%d/%d stab=%d use=%d box1 key=%08x age=%d st=%d/%d stab=%d use=%d\n",
                         static_cast<unsigned long long>(info->frame_count), r, e, sel ? 1 : 0, y, x,
                         !pic ? "no" : live ? "live" : pic == &recolored ? "derived" : "cache", live ? 1 : 0,
                         mdl.key[e], cache.size(), tmpl_ok[0] ? 1 : 0, tmpl_ok[1] ? 1 : 0, double(f), box[0].key,
                         box[0].key_age, box[0].style, box[0].ram_style, box[0].stable, box[0].usable ? 1 : 0,
                         box[1].key, box[1].key_age, box[1].style, box[1].ram_style, box[1].stable,
                         box[1].usable ? 1 : 0);
        // An entry whose content just changed (saved over, copied onto,
        // erased) has no picture until the game has redrawn its box (key_age
        // 3+): its previous picture stays for up to 20 frames rather than an
        // empty box (verify of round 8: the slot saved over flashed empty for
        // 3 frames after "Salvando...", while the game's box showed it whole).
        const int st = sel ? kSel : kDim;
        RowShown& rs = row_shown[e];
        if (rs.seen_key != mdl.key[e]) { rs.seen_key = mdl.key[e]; rs.seen_at = info->frame_count; }
        bool stale = false;
        if (!pic && rs.img.w == kBoxW && rs.style == st && rs.key != mdl.key[e] &&
            info->frame_count - rs.seen_at <= 20) {
            pic = &rs.img;
            stale = true;
        }
        if (pic && !stale && new_frame && pic->w == kBoxW && f == 0.0f) {
            rs.key = mdl.key[e];
            rs.style = st;
            rs.img = *pic;
        }
        Img placeholder;
        bool is_placeholder = false;
        if (!pic && tmpl_ok[sel ? kSel : kDim]) {
            placeholder = tmpl[sel ? kSel : kDim];
            if (f == 0.0f) recolor_to_now(&placeholder, tmpl_pal[sel ? kSel : kDim], sel ? kSel : kDim, m);
            pic = &placeholder;
            is_placeholder = true;
        } else if (!pic) {
            // No capture yet (the list is still fading in): the empty frame
            // of a live box in this style, faded like it.
            for (int k = 0; k < 2 && !pic; ++k) {
                const BoxTrack& b = box[k];
                if (b.style != (sel ? kSel : kDim) || covered[k] || b.cur.w != kBoxW) continue;
                placeholder = b.cur;
                const Px fill = b.cur.at(7, 40);
                for (int j = 7; j < kBoxH - 7; ++j)
                    for (int i = 7; i < kBoxW - 7; ++i)
                        if (placeholder.at(i, j) >> 24) placeholder.at(i, j) = fill;
                pic = &placeholder;
                is_placeholder = true;
                live = true;   // faded pixels: un-faded by the blit
            }
        }
        Img with_feather;
        if (pic && sel && pic->w == kBoxW) {
            // The selected row's feather is always the game's live, bobbing
            // one: taken from the box whose pixels show it (the selected box;
            // on the first frame of a move the feather sprite may still be
            // drawn in the box that just lost the selection).
            int src = -1;
            for (int pass = 0; pass < 2 && src < 0; ++pass)
                for (int k = 0; k < 2 && src < 0; ++k) {
                    const BoxTrack& b = box[k];
                    if (covered[k] || b.cur.w != kBoxW || (pass == 0 && b.style != kSel)) continue;
                    const Px lf = b.cur.at(7, 40);
                    bool any = false;
                    for (int j = 7; j < 35 && !any; ++j)
                        for (int i = 7; i < 28 && !any; ++i) {
                            const Px p = b.cur.at(i, j);
                            any = (p >> 24) && p != lf;
                        }
                    if (any) src = k;
                }
            if (!(live && src >= 0 && pic == &box[src].cur)) {
                with_feather = *pic;
                const Px fill = with_feather.at(7, 40);
                for (int j = 7; j < 35; ++j)
                    for (int i = 7; i < 28; ++i) with_feather.at(i, j) = fill;
                if (src >= 0) {
                    const BoxTrack& b = box[src];
                    const Px lf = b.cur.at(7, 40);
                    for (int j = 7; j < 35; ++j)
                        for (int i = 7; i < 28; ++i) {
                            const Px p = b.cur.at(i, j);
                            if ((p >> 24) && p != lf) with_feather.at(i, j) = p;
                        }
                }
                pic = &with_feather;
            }
        }
        if (pic) {
            blit(cv, *pic, x, y, band, live ? f : 0.0f);
            if (sel && pic->w) {
                // The window colour at full brightness (a live faded box is
                // un-faded; too dark to tell: keep the last known colour).
                Px c = pic->at(7, 40);
                if (live && f > 0.0f) {
                    if (f < 0.75f) {
                        const float k = 1.0f / (1.0f - f);
                        auto ch = [&](int s) { return std::min(255, int(float((c >> s) & 255) * k + 0.5f)); };
                        c = rgb(ch(16), ch(8), ch(0));
                    } else {
                        c = window_color;
                    }
                }
                sel_window = c;
            }
        }
        if (is_placeholder && mdl.empty[e]) {
            // The game's "Vazio" (measured: cell at box (103, 24)).
            const Clip c{std::max(band.x0, x), std::max(band.y0, y), std::min(band.x1, x + kBoxW), std::min(band.y1, y + kBoxH)};
            font.draw(cv, x + 103, y + 24, mdl.locked[e] ? "Bloqueado" : "Vazio", kText, c);
        } else if (pic && pic->w == kBoxW && mdl.empty[e] && mdl.locked[e] && f == 0.0f) {
            // A slot whose file could not be read: the game draws it as an
            // empty box ("Vazio"); its word is replaced.
            const Clip c{std::max(band.x0, x), std::max(band.y0, y), std::min(band.x1, x + kBoxW), std::min(band.y1, y + kBoxH)};
            const Px fill = pic->at(7, 40);
            cv.fill(std::max(c.x0, x + 100), std::max(c.y0, y + 26), std::min(c.x1, x + 150), std::min(c.y1, y + 38), fill);
            font.draw(cv, x + 103, y + 24, "Bloqueado", kText, c);
        }
        // Slot number, bottom-left (2.1): x +8 selected / +6 dimmed, cap top +49.
        const std::string lab = label(mdl, e);
        const bool is_auto = lab == "AUTO";
        const Clip c{std::max(band.x0, x), std::max(band.y0, y), std::min(band.x1, x + kBoxW), std::min(band.y1, y + kBoxH)};
        // Digit glyphs have one blank column: the cell goes 1 px left so the
        // ink starts at +8/+6; cap top (cell row 4) at +49.
        font.draw(cv, x + (sel ? 7 : 5), y + 45, lab, kText, c, is_auto ? -1 : 0);
    }
    if (sel_window >> 24) window_color = sel_window;

    // Header block.
    {
        const std::string word = header_word(mdl);
        const int tw = font.width(word);
        // Glyph ink: cap top on cell row 4, baseline 11, descenders down to
        // row 14 (the "g" of "Apagar" was cut at 16 px: round 8). Full: fill
        // rows 5-19, caps 8-15, descenders to 18. Compact (16 px bar): a
        // 1 px white edge, fill rows 2-13, caps 3-10, descenders to 13.
        // Always the default window colour: the save screen's colour is the
        // boxes' and the prompts' (the user's request), not the header's.
        int bx, by, bw, bh, inset, ty;
        if (full) { bx = 6; by = 3; bw = std::max(68, tw + 16); bh = 19; inset = 2; ty = by + 1; }
        else { bx = 3; by = 1; bw = std::max(48, tw + 12); bh = 14; inset = 1; ty = by - 2; }
        cv.fill(bx - 1, by - 1, bx + bw + 1, by + bh + 1, kHeaderLine);
        cv.fill(bx, by, bx + bw, by + bh, kWhite);
        cv.fill(bx + inset, by + inset, bx + bw - inset, by + bh - inset, kDefaultWindow);
        const Clip c{bx + inset, by + inset, bx + bw - inset, by + bh - inset};
        font.draw(cv, bx + (bw - tw) / 2, ty, word, kText, c);
    }

    // Frog.
    if (frog_sprite.ok) {
        int xmin, xmax, feet;
        Clip c;
        // The right half only (user, round 8): its body (about 16 px wide
        // around x) never crosses the middle of the screen.
        // Feet: the jump's air frames reach 20 rows above them (review of
        // round 8b: at H - 5 their top row was cut by the band edge).
        if (full) { xmin = std::max(20, W / 2 + 10); xmax = W - 20; feet = H - 4; c = Clip{0, band_bot, W, H}; }
        else { xmin = std::max(150, W / 2 + 10); xmax = W - 14; feet = 15; c = Clip{58, 0, W, bar}; }
        frog.compact = !full;
        if (!frog.placed) { frog.placed = true; frog.x = std::clamp(frog.x, xmin, xmax); }
        if (new_frame && !opening) {
            const std::uint64_t steps = info->frame_count > last_frame && last_frame != ~0ull
                                            ? std::min<std::uint64_t>(info->frame_count - last_frame, 600) : 1;
            for (std::uint64_t i = 0; i < steps; ++i) {
                const int ost = int(frog.st), ot = frog.t;
                frog.tick(xmin, xmax);
                if (trace && (int(frog.st) != ost || frog.t <= ot))
                    std::fprintf(stderr, "[mother3:saveview] frog st=%d x=%d dir=%d left=%d range=%d..%d\n",
                                 int(frog.st), frog.x, frog.dir, frog.left, xmin, xmax);
            }
        }
        if (cricket) {
            // The frog's moves, the cricket's look: facing right (DIR 5-7)
            // mirrored, a hop's bob, a jump's arc (8 px forward, 6 px up).
            int up = frog.lift;
            if (frog.st == Frog::Jump && frog.t >= 5 && frog.t <= 20) {
                const float s = float(frog.t - 5) / 15.0f;
                up += int(std::lround(4.0f * s * (1.0f - s) * (full ? 6.0f : 2.0f)));
            }
            const Img& img = (frog.dir >= 5 && frog.dir <= 7) ? cricket_sprite.right : cricket_sprite.left;
            blit(cv, img, frog.x - 8, feet - 8 - up, c);
        } else {
            const FrogFrame& fr = frog_sprite.frames[std::size_t(std::clamp(frog.frame, 0, 63))];
            blit(cv, fr.img, frog.x + fr.ox, feet + fr.oy - frog.lift, c);
        }
    }

    // List arrows (the battle item list's): centred on the list (dimmed rows'
    // left edge to the shifted selected box's right edge), the up one with its
    // base on the top bar's lower edge, the down one with its base on the
    // bottom bar's upper edge (compact: the bottom of the screen, inside the
    // band), both bobbing outward. Up hidden on the first entry, down on the
    // last. Under the prompts, faded with the rest.
    if (opening) arrow_t = 0;
    else if (new_frame) {
        const std::uint64_t steps = info->frame_count > last_frame && last_frame != ~0ull
                                        ? std::min<std::uint64_t>(info->frame_count - last_frame, 600) : 1;
        arrow_t += std::uint32_t(steps);
    }
    if (arrows.up.w && R > 1) {
        const int ax = L + (dx + 238) / 2 - 4;
        const int bob = ListArrows::bob(arrow_t);
        const Clip all{0, 0, W, H};
        // Tile rows 1..6 are the arrow; the up tile's base is row 6, the down's row 1.
        if (cursor > 0) blit(cv, arrows.up, ax, band_top - 7 - bob, all);
        if (cursor < R - 1) {
            const int base = full ? band_bot : H - 10;
            blit(cv, arrows.down, ax, base - 1 + bob, all);
        }
    }

    // Prompt / message window (2.6): BG0 + priority-0 OBJs rendered alone
    // (render_prompt_layer), moved with the list. Anchored prompts (file
    // submenu, text speed, window colour) keep their place against the
    // selected box; the others are centred in the band (placement decided
    // with the window, above).
    if (lay_ok) {
        const int bw = pl.x1 - pl.x0 + 1, bh = pl.y1 - pl.y0 + 1;
        Img win;
        win.reset(bw, bh);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) win.at(x, y) = pl.img.at(pl.x0 + x, pl.y0 + y);
        // One translation for the whole layer, kept inside the view and the
        // band by the window itself (BG0), never by its sprites: on the first
        // option the feather's tip sticks out above the window, and a window
        // pushed down to the band's top edge bobbed with the feather (user
        // report on 2a1e863: the colour picker / submenu opened for the
        // second native box danced up and down on the first option).
        const bool has_win = pl.wx1 >= pl.wx0;
        const int ax0 = has_win ? pl.wx0 : pl.x0, ax1 = has_win ? pl.wx1 : pl.x1;
        const int ay0 = has_win ? pl.wy0 : pl.y0, ay1 = has_win ? pl.wy1 : pl.y1;
        int tx, ty;
        if (prompt_anchored) {
            const int nb = kBoxTop + kBoxPitch * mdl.native_cursor;
            tx = sel_x;
            ty = sel_y - nb;
        } else {
            tx = L;
            ty = (band_top + band_bot) / 2 - 80;
        }
        tx = std::clamp(tx, -ax0, std::max(-ax0, W - 1 - ax1));
        ty = std::clamp(ty, band_top - ay0, std::max(band_top - ay0, band_bot - 1 - ay1));
        const int ox = pl.x0 + tx, oy = pl.y0 + ty;
        blit(cv, win, ox, oy, Clip{0, 0, W, H}, f);
        // "Salvando..." can use the overwrite question's window extent, so
        // the live kind tells it (it is drawn by the time the prompt closes).
        if (m.u16(kPromptKind) == 4) { held_prompt = win; held_x = ox; held_y = oy; held_frames = 24; }
        else held_frames = 0;
    }
    if (!prompt && held_frames > 0) {
        // "Salvando..." lasts 1-2 frames with instant I/O: keep it readable.
        blit(cv, held_prompt, held_x, held_y, Clip{0, 0, W, H});
        if (new_frame) --held_frames;
    }

    // Fade toward black (2.7): everything above is at full brightness.
    if (f > 0.0f) {
        const float k = 1.0f - f;
        const std::size_t n = std::size_t(W) * H * 3;
        for (std::size_t i = 0; i < n; ++i) out[i] = std::uint8_t(float(out[i]) * k + 0.5f);
    }
    last_frame = info->frame_count;
    return true;
}

bool filter(std::uint8_t* rgb_buf, std::uint32_t w, std::uint32_t h, const gbarecomp::PresentFilterInfo* info) {
    return g_view.present(rgb_buf, w, h, info);
}

bool fake_source(SaveListModel* out) {
    Mem m;
    return read_mem(&m) && fake_model(m, out);
}

}  // namespace

std::uint32_t save_view_entry_key(const std::uint8_t* entry) { return entry ? entry_key_raw(entry) : 0; }

bool save_list_native_model(SaveListModel* model) {
    Mem m;
    if (!model || !read_mem(&m)) return false;
    return native_model(m, model);
}

void set_save_list_source(SaveListSource source) { g_source = source; }

bool save_view_active() {
    // Installed filter only (not "has presented once"): the canonical frame's
    // HUD layout must not depend on whether anyone asked for a presented
    // picture (headless runs present only on request).
    if (!g_view.enabled || !g_installed) return false;
    Mem m;
    return read_mem(&m) && native_active(m);
}

bool save_view_has_dimmed(int mode, std::uint32_t key) {
    std::lock_guard<std::mutex> lk(g_dim_m);
    return g_dim.count((std::uint64_t(mode & 0xFF) << 32) | key) != 0;
}

std::uint64_t save_view_presented_frames() { return g_presented.load(); }

bool save_view_list_faded() {
    Mem m;
    return read_mem(&m) && View::fade(m) > 0.0f;
}

int save_view_band_rows(int height) {
    const Band b = band_of(height);
    return (b.full_rows << 8) | b.cut;
}

void save_view_invalidate(std::uint32_t key) {
    dim_forget(key);
    if (!key) {
        g_view.cache.clear();
        g_view.recent.clear();
        g_view.provisional.clear();
        return;
    }
    const int was = g_view.cur_mode;
    for (int mode : {7, 8}) {
        g_view.cur_mode = mode;
        const std::uint32_t k = g_view.ck(key);
        for (int s : {kSel, kDim}) {
            g_view.cache.erase({k, s});
            g_view.recent.erase({k, s});
            g_view.provisional.erase({k, s});
        }
    }
    g_view.cur_mode = was;
}

gbarecomp::PresentFilterFn save_view_filter(const char* sha1) {
    static const char kPtbr[] = "330c62deaf9d285ce316e13a65feb784cec9030f";
    if (!sha1 || std::strlen(sha1) != sizeof(kPtbr) - 1) return nullptr;
    for (std::size_t i = 0; kPtbr[i]; ++i)
        if (std::tolower(static_cast<unsigned char>(sha1[i])) != kPtbr[i]) return nullptr;
    const char* e = std::getenv("MOTHER3_SAVE_VIEW");
    if (e && *e == '0') {
        std::fprintf(stderr, "[mother3:saveview] disabled (MOTHER3_SAVE_VIEW=0)\n");
        return nullptr;
    }
    const char* fk = std::getenv("MOTHER3_SAVE_VIEW_FAKE");
    if (fk && *fk && *fk != '0') {
        g_fake = true;
        g_source = fake_source;
        std::fprintf(stderr, "[mother3:saveview] test source: 99 rows over the native 2 (MOTHER3_SAVE_VIEW_FAKE)\n");
    }
    g_installed = true;
    return filter;
}

}  // namespace mother3
