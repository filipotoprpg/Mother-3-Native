// MOTHER 3 shop screen widescreen layout. See mother3_shop_view.h.

#include "mother3_shop_view.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mother3 {
namespace {

constexpr std::uint32_t kEngineMode = 0x02004848;    // gEngineMode (pause menus 9)
constexpr std::uint32_t kCurrentMenu = 0x0201A288;   // the pause-menu engine's current menu
constexpr std::uint32_t kCurRoom = 0x0200C3AC;
// Pause-menu engine menus of a shop: 8 Buy/Sell/Leave, 9 the party box, 10 buy
// (the item list), 11 sell; the item guy's ("Guarda-Volumes", the station
// north of Tazmily): 12 Store/Take/Leave, 13 the party box, 14 store, 15 take
// (round 21's menu table; measured with the user's chapter-4 state).
constexpr unsigned kMenuShopFirst = 8, kMenuShop = 15;
constexpr unsigned kMenuItemGuyStore = 14, kMenuItemGuyTake = 15;

// The darkening, percent of each colour kept (MOTHER3_SHOP_DIM, 5..100). The
// chapter ends' crawl keeps about a third of the room's colours (measured on
// the Drago Plateau at night: 198 -> 66, 90 -> 24).
int shop_dim() {
    static const int v = [] {
        const char* e = std::getenv("MOTHER3_SHOP_DIM");
        const int p = e && *e ? std::atoi(e) : 35;
        return std::clamp(p, 5, 100);
    }();
    return v;
}

// The saturation, percent (MOTHER3_SHOP_SAT, 100..300; round 23, the user): each colour moves away
// from its grey (Rec. 601 luma) by this factor before the darkening.
int shop_sat() {
    static const int v = [] {
        const char* e = std::getenv("MOTHER3_SHOP_SAT");
        const int p = e && *e ? std::atoi(e) : 210;
        return std::clamp(p, 100, 300);
    }();
    return v;
}

}  // namespace

ShopLayout shop_layout(int width, int height) {
    ShopLayout l;
    const int W = std::max(width, 240), H = std::max(height, 160);
    const int extra = H - 160;
    // The bar: 25 rows, the strip's parts at its top (the user, round 22: the portraits'
    // "OK" plate (HUD, drawn over the backdrop) ends on native row 25 and
    // overlaps the room picture under the bar by a row).
    l.bar_h = kShopStripRows - 2;
    const int strip_dy = 0;
    // Portraits 3 px further from the left edge than natively, the label box
    // as far from the right edge (native right edge 237 -> W - 6).
    l.party_dx = std::min(3, W - 240);
    l.party_dy = strip_dy;
    l.label_dx = W - 240 - std::min(3, W - 240);
    l.label_dy = strip_dy;
    // The description box 3 px above the output bottom, centred.
    l.desc_dx = (W - 240) / 2;
    l.desc_dy = extra - std::min(3, extra / 2);
    // The left boxes and the list centred between the bar and the
    // description box (native: right under the strip, right above it).
    const int bar_extra = l.bar_h - kShopStripRows;
    const int body_dy = bar_extra + std::max(0, (l.desc_dy - bar_extra) / 2);
    l.left_dx = std::min(2, W - 240);
    l.left_dy = body_dy;
    l.list_dx = W - 240 - std::min(2, W - 240);
    l.list_dy = body_dy;
    return l;
}

bool shop_screen(const ViewMemory& m) {
    if (!m.ewram || !m.io) return false;
    // Menus 8 (Buy / Sell / Leave), 9 (the party box), 10 (buy) and 11 (sell):
    // one screen (measured opening the shop of room 156: 8 -> 9 -> 10, closing
    // 10 -> 9 -> 8 -> field).
    const unsigned menu = m.u8(kCurrentMenu);
    if (m.u8(kEngineMode) != 9 || menu < kMenuShopFirst || menu > kMenuShop) return false;
    const unsigned dc = m.io16(0x00);
    // Mode 0, BG1 + BG2, BG3 off, no windows (measured: DISPCNT 1640); BG0
    // carries the sell confirmation ("Vender este ...? Sim Não", 1740).
    return !(dc & 7) && (dc & 0x0E00) == 0x0600 && !(dc & 0xE000);
}

bool shop_wide_list(const ViewMemory& m) {
    if (!m.ewram) return false;
    const unsigned menu = m.u8(kCurrentMenu);
    return menu == kMenuItemGuyStore || menu == kMenuItemGuyTake;
}

// (round 29) The description box (native rows 130..159) holds no text. Its
// text is OBJ (measured on the item guy's list: 16x16 pieces, palette 14, at
// y 135 and 147, x 38..204; BG2 only draws the box): empty when no shown
// palette-14 OBJ there has a tile with ink (any non-zero pixel).
bool shop_desc_empty(const ViewMemory& m) {
    if (!m.vram || !m.oam) return false;
    static constexpr int kW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static constexpr int kH[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    for (int k = 0; k < 128; ++k) {
        const std::uint8_t* e = m.oam + k * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
        if ((a0 & 0x300) == 0x200 || (a0 >> 14) >= 3 || (a2 >> 12) != 14) continue;
        const int y = int(a0 & 0xFF);
        if (y < 128 || y >= 160) continue;
        const int w = kW[a0 >> 14][a1 >> 14], h = kH[a0 >> 14][a1 >> 14];
        const unsigned tiles = unsigned(w * h / 64), first = a2 & 0x3FF;
        for (unsigned t = 0; t < tiles; ++t) {
            const unsigned off = 0x10000u + ((first + t) & 1023u) * 32u;
            if (off + 32 > 0x18000u) break;
            for (unsigned b = 0; b < 32; ++b)
                if (m.vram[off + b]) return false;
        }
    }
    return true;
}

void ShopView::prepare(const ViewMemory& m, bool field, bool on) {
    room_now_ = m.ewram ? m.u16(kCurRoom) : 0xFFFFu;
    keep_ = field;
    // The menu fades in and out by scaling its palettes: the brightest BG
    // palette channel (the boxes' white outline, 31 when lit) gives the
    // level, which the backdrop follows.
    fade_ = 31;
    if (on && m.pal) {
        int top = 0;
        for (int i = 0; i < 256; ++i) {
            const unsigned c = m.pal[2 * i] | (m.pal[2 * i + 1] << 8);
            top = std::max({top, int(c & 31), int((c >> 5) & 31), int((c >> 10) & 31)});
        }
        fade_ = top;
    }
    pending_room_ = room_now_;
    if (on && !active_)
        std::fprintf(stderr, "[mother3:shop] on room=%u picture=%s (%dx%d, room %u)\n", room_now_,
                     pic_ok_ && pic_room_ == room_now_ ? "kept" : "none", pic_w_, pic_h_, pic_room_);
    active_ = on;
}

void ShopView::latched(const std::uint8_t* rgb, std::size_t stride, int width, int height) {
    if (!keep_ || !rgb || width <= 0 || height <= 0) return;
    pic_.resize(std::size_t(width) * std::size_t(height) * 3u);
    for (int y = 0; y < height; ++y)
        std::memcpy(pic_.data() + std::size_t(y) * std::size_t(width) * 3u, rgb + std::size_t(y) * stride,
                    std::size_t(width) * 3u);
    pic_w_ = width;
    pic_h_ = height;
    pic_room_ = pending_room_;
    pic_ok_ = true;
}

void ShopView::paint(std::uint8_t* rgb, std::size_t stride, int width, int height, int, int) const {
    if (!rgb || width <= 0 || height <= 0) return;
    const bool have = pic_ok_ && pic_room_ == room_now_ && pic_w_ > 0 && pic_h_ > 0;
    const int dim = shop_dim() * std::clamp(fade_, 0, 31) / 31;
    const int sat = shop_sat();
    const int bar_h = shop_layout(width, height).bar_h;
    for (int y = 0; y < height; ++y) {
        std::uint8_t* d = rgb + std::size_t(y) * stride;
        if (!have || y < bar_h) {   // the black bar across the top (or no picture)
            std::memset(d, 0, std::size_t(width) * 3u);
            continue;
        }
        // Nearest sample of the kept picture (the output may have been resized
        // since it was kept).
        const int sy = std::min(pic_h_ - 1, y * pic_h_ / height);
        const std::uint8_t* s = pic_.data() + std::size_t(sy) * std::size_t(pic_w_) * 3u;
        for (int x = 0; x < width; ++x) {
            const int sx = std::min(pic_w_ - 1, x * pic_w_ / width);
            const std::uint8_t* p = s + std::size_t(sx) * 3u;
            const int luma = (299 * p[0] + 587 * p[1] + 114 * p[2]) / 1000;
            for (int c = 0; c < 3; ++c) {
                const int v = std::clamp(luma + (int(p[c]) - luma) * sat / 100, 0, 255);
                d[3 * x + c] = static_cast<std::uint8_t>(v * dim / 100);
            }
        }
    }
}

}  // namespace mother3
