// mother3_battle_memory_view.cpp -- see mother3_battle_memory_view.h.
#include "mother3_battle_memory_view.h"

#include "gba_ppu.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mother3 {

namespace {

constexpr std::uint32_t kEngineMode = 0x02004848u;
constexpr std::uint32_t kCurrentMenu = 0x0201A288u;   // gSomeBlend.currentMenu
constexpr std::uint32_t kMenu7 = 0x02018F08u;         // gSomeBlend.menus[7] (MenuState: +4 cursorPos)
constexpr std::uint32_t kEntries = 0x02019828u;       // the list's entries, 4 bytes: u16 monster, ...
constexpr unsigned kMenuBattleMemory = 7;

// The pause menus' background brown (#4A2921, the full-menu BG3 tile).
constexpr std::uint8_t kBrown[3] = {0x4A, 0x29, 0x21};

}  // namespace

BattleMemoryLayout battle_memory_layout(int width, int height) {
    BattleMemoryLayout l;
    const int W = std::max(width, 240), H = std::max(height, 160);
    // The bar: the native strip (24 rows) plus up to 5 rows (the sketch: 29 of
    // 216); the strip's parts centred in it.
    l.bar_h = std::min(kBattleMemoryStripRows + 5, kBattleMemoryStripRows + (H - 160) / 2);
    const int strip_dy = (l.bar_h - kBattleMemoryStripRows) / 2;
    // START group 3 px from the left edge (native x 2 -> output 5), the label
    // box as far from the right edge (native right edge 238 -> W - 5).
    l.start_dx = std::min(3, W - 240);
    l.start_dy = strip_dy;
    l.label_dx = W - 240 - std::min(3, W - 240);
    l.label_dy = strip_dy;
    // Boxes (native rows 26..159) centred in the rows below the bar; the list
    // box 2 px further from the left edge than natively (native x 3 -> 5), the
    // enemy box mirrored at the right edge (native right edge 237 -> W - 4).
    const int box_mid = 92;   // native centre of rows 26..158
    const int dy = std::max(0, (l.bar_h + H) / 2 - box_mid);
    l.list_dx = std::min(2, W - 240);
    l.list_dy = dy;
    l.info_dx = W - 240 - std::min(1, W - 240);
    l.info_dy = dy;
    // The brown block ends 8 px inside the list box (native box right edge
    // 109; the sketch: block 102 of the box's 116 at 384 wide).
    l.block_w = std::max(0, std::min(109 + l.list_dx - 8, W / 2));
    return l;
}

bool battle_memory_screen(const ViewMemory& m) {
    if (m.u8(kEngineMode) != 9 || m.u8(kCurrentMenu) != kMenuBattleMemory) return false;
    const unsigned dc = m.io16(0x00);
    // Mode 0, BG1 + BG2 without BG3, no windows. The menu id switches 2 frames
    // before the screen does (opening, measured): those frames still show the
    // key-item list, which has BG3 on (DISPCNT 1E40; the Battle Memory 1640).
    if ((dc & 7) || (dc & 0x0E00) != 0x0600 || (dc & 0xE000)) return false;
    const unsigned bld = m.io16(0x50);
    if (!(bld & 0xC0)) return true;
    // START (LUTAR!): the battle transition draws on BG0 (priority 0) above
    // everything, alpha-blended (BLDCNT 1E41, measured) -- the layout's
    // effect layer (battle_memory_transition). Any other blend: not ours.
    return (dc & 0x0100) && (bld & 0xFF) == 0x41 && (m.io16(0x08) & 3) == 0;
}

bool battle_memory_transition(const ViewMemory& m) {
    return battle_memory_screen(m) && (m.io16(0x00) & 0x0100);
}

std::uint32_t battle_memory_overclock(const ViewMemory& m) {
    static const std::uint32_t factor = [] {
        const char* e = std::getenv("MOTHER3_BM_OVERCLOCK");
        const int v = e && *e ? std::atoi(e) : 16;
        return static_cast<std::uint32_t>(std::max(1, std::min(v, 64)));
    }();
    if (!m.ewram || m.u8(kEngineMode) != 9 || m.u8(kCurrentMenu) != kMenuBattleMemory) return 1;
    return factor;
}

namespace {
std::uint32_t env_factor(const char* name, int def) {
    const char* e = std::getenv(name);
    const int v = e && *e ? std::atoi(e) : def;
    return static_cast<std::uint32_t>(std::max(1, std::min(v, 64)));
}

// The battle's command strip (measured, round 21: five 32x32 OBJ at y 0,
// x 0..64 every 16 px, priority 2) is on screen while a command, item, PSI or
// skill list is open; it is gone once the action runs.
bool battle_command_strip(const ViewMemory& m) {
    if (!m.oam) return false;
    int n = 0;
    for (int k = 0; k < 128; ++k) {
        const std::uint8_t* e = m.oam + k * 8;
        const unsigned a0 = e[0] | (e[1] << 8), a1 = e[2] | (e[3] << 8), a2 = e[4] | (e[5] << 8);
        if ((a0 & 0x300) == 0x200) continue;            // hidden
        if ((a0 & 0xFF) != 0 || (a0 >> 14) != 0 || (a1 >> 14) != 2) continue;   // 32x32 at y 0
        const unsigned x = a1 & 0x1FF;
        if (x % 16 || x > 96 || ((a2 >> 10) & 3) != 2) continue;
        ++n;
    }
    return n >= 3;
}
} // namespace

std::uint32_t menu_overclock(const ViewMemory& m) {
    static const std::uint32_t pause = env_factor("MOTHER3_MENU_OVERCLOCK", 16);
    static const std::uint32_t battle = env_factor("MOTHER3_BATTLE_MENU_OVERCLOCK", 16);
    if (!m.ewram) return 1;
    const unsigned em = m.u8(kEngineMode);
    if (em == 9) {
        const unsigned cm = m.u8(kCurrentMenu);
        if (cm == kMenuBattleMemory) return battle_memory_overclock(m);
        return cm < 0x10 ? pause : 1u;
    }
    if (em == 8 && battle > 1 && battle_command_strip(m)) return battle;
    return 1;
}

void BattleMemoryView::reset() {
    active_ = false;
    monster_ = -1;
    last_ram_monster_ = -1;
    encounter_.reset();
    have_ref_ = false;
    fade_level_ = 31;
    renderer_.clear();
}

void BattleMemoryView::prepare(const ViewMemory& m, bool on) {
    if (!on) {
        if (active_) reset();
        return;
    }
    active_ = true;
    mem_ = m;
    // START (LUTAR!): the transition's lattice beyond the native picture.
    if (battle_memory_transition(m)) {
        const bool was = encounter_.active();
        encounter_.prepare_menu(m);
        if (encounter_.active() != was || (!encounter_.active() && std::strcmp(encounter_.reason(), "not-started")))
            std::fprintf(stderr, "[mother3:battle-memory] transition squares %s (%s) pattern=%d map=%d\n",
                         encounter_.active() ? "continued" : "mirrored", encounter_.reason(), encounter_.pattern(),
                         encounter_.index());
    } else {
        encounter_.reset();
    }
    // The fade level: what the palette made of the channels that were full
    // (31) before the transition (the game writes floor(c * level / 31)).
    fade_level_ = 31;
    if (m.pal) {
        auto pal16 = [&](int i) { return static_cast<std::uint16_t>(m.pal[2 * i] | (m.pal[2 * i + 1] << 8)); };
        if (!battle_memory_transition(m)) {
            for (int i = 0; i < 256; ++i) ref_pal_[i] = pal16(i);
            have_ref_ = true;
        } else if (have_ref_) {
            int level = -1;
            for (int i = 0; i < 256; ++i)
                for (int s = 0; s < 15; s += 5)
                    if (((ref_pal_[i] >> s) & 31) == 31) level = std::max(level, (pal16(i) >> s) & 31);
            if (level >= 0) fade_level_ = level;
        }
    }
    const unsigned cursor = m.u16(kMenu7 + 4);
    const int ram_monster = cursor < 0x200 ? static_cast<int>(m.u16(kEntries + 4 * cursor)) : -1;
    // The cursor's entry changes in RAM a frame before the screen shows it
    // (the feather, the enemy sprite and its description reach OAM/VRAM in the
    // next VBlank): the background follows the screen, not RAM.
    const int monster = monster_ < 0 || last_ram_monster_ < 0 ? ram_monster : last_ram_monster_;
    last_ram_monster_ = ram_monster;
    // Test aid (MOTHER3_BM_BBG_FRAME=n): show generation n of the battle
    // background and stop there, to compare with a battle n frames after its
    // background was created.
    static const int freeze_at = [] {
        const char* e = std::getenv("MOTHER3_BM_BBG_FRAME");
        return e && *e ? std::atoi(e) : 0;
    }();
    if (monster != monster_) {
        monster_ = monster;
        const int b = bbg::monster_bbg(m.rom, m.rom_size, monster);
        if (b < 0 || !renderer_.load(m.rom, m.rom_size, b)) renderer_.clear();
        for (int i = 1; i < freeze_at; ++i) renderer_.step();
        return;   // load() generated the first frame
    }
    if (freeze_at <= 0) renderer_.step();
}

int BattleMemoryView::overlay_pixel(int x, int y, std::uint16_t* color) const {
    if (!active_ || !encounter_.active() || !mem_.vram || !mem_.pal) return -1;
    std::uint16_t e = 0;
    if (encounter_.tile(x, y, &e) != gba::kWsTilemapReplace) return 0;   // not reached yet: transparent
    int px = ((x % 8) + 8) % 8, py = ((y % 8) + 8) % 8;
    if (e & 0x0400) px = 7 - px;
    if (e & 0x0800) py = 7 - py;
    // Char block 0 (prepare_menu's BG0CNT gate).
    const std::uint32_t a = (e & 0x3FFu) * 32u + std::uint32_t(py) * 4u + std::uint32_t(px) / 2u;
    if (a >= 0x10000u) return 0;
    const unsigned idx = (px & 1) ? (mem_.vram[a] >> 4) : (mem_.vram[a] & 15u);
    if (!idx) return 0;
    const unsigned pi = idx | ((e >> 12) & 15u) << 4;
    *color = static_cast<std::uint16_t>(mem_.pal[pi * 2] | (mem_.pal[pi * 2 + 1] << 8));
    return 1;
}

void BattleMemoryView::paint(std::uint8_t* rgb, std::size_t stride, int width, int height, int left,
                             int top) const {
    const BattleMemoryLayout l = battle_memory_layout(width, height);
    auto fill = [&](int x0, int y0, int x1, int y1, const std::uint8_t* c) {
        x0 = std::max(x0, 0); y0 = std::max(y0, 0);
        x1 = std::min(x1, width); y1 = std::min(y1, height);
        for (int y = y0; y < y1; ++y) {
            std::uint8_t* d = rgb + static_cast<std::size_t>(y) * stride + 3u * static_cast<std::size_t>(x0);
            for (int x = x0; x < x1; ++x, d += 3) { d[0] = c[0]; d[1] = c[1]; d[2] = c[2]; }
        }
    };
    static constexpr std::uint8_t kBlack[3] = {0, 0, 0};
    fill(0, 0, width, l.bar_h, kBlack);
    fill(0, l.bar_h, l.block_w, height, kBrown);
    fill(l.block_w, l.bar_h, l.block_w + 1, height, kBlack);
    // The battle background: as its battle shows it, laid out like the battle
    // screen (native picture centred: rows by the output's own default split).
    const int bx = l.block_w + 1;
    if (bx < width && l.bar_h < height)
        renderer_.render(rgb, stride, bx, l.bar_h, width, height, (width - 240) / 2, (height - 160) / 2);
    // The transition's fade to black, like the palette's (5-bit channels).
    if (fade_level_ < 31) {
        const int k = std::max(0, fade_level_);
        for (int y = 0; y < height; ++y) {
            std::uint8_t* d = rgb + static_cast<std::size_t>(y) * stride;
            for (int x = 0; x < width * 3; ++x) {
                const int v = ((d[x] >> 3) * k) / 31;
                d[x] = static_cast<std::uint8_t>((v << 3) | (v >> 2));
            }
        }
    }
    (void)left;
    (void)top;
}

}  // namespace mother3
