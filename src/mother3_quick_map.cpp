// mother3_quick_map.cpp -- Melhorias > "Mapa rápido" (round 24; the user).
//
// The game opens the area map from its three field input handlers
// (sub_0800B1FC / sub_0800B504 / sub_0800B660): on an R press they call
// sub_08019FE4, which returns 1 when the room has a map and the party holds its
// key item, then sub_08004E64 runs the map screen in gGame.mode 13 (the field
// stops). With the option on, the entry of sub_08019FE4 answers 0 when the map
// would open (the handlers' own no-map path: the field goes on) and arms the
// quick map, which a present filter draws while R stays held.
//
// Availability (sub_08019FE4): room = gGame+0x67AC (< 1000); gTownMapInfoTable
// 0x080C2BE8 [room] (12 bytes) byte 0 = townMapID: 0xF0 -> map 15 / key item
// 0xF2, 0xEF -> map 16 / 0xF1, 0xEE -> map 16 if progression flag 3
// (gSave+0x383) == 0xFF else map 0 / 0xF1, 0 -> none, else map id-0xF1 / item
// id; the item must be held (gSave+0x10+item != 0).
// Picture (sub_08011EC0 / sub_0801B314): blob 0x09B18308, entries 3i (4bpp
// tiles), 3i+1 (64 colours, BG banks 12-15), 3i+2 (u16 tilemap in 32x32
// blocks by the size table's layout type); gTownMapSizeTable 0x080C2AF8 [i]
// (12 bytes): +0 layout, +2/+4 picture w/h, +8/+0xA scroll maxima in tiles.
// Player dot (sub_080392C4): the room's rectangle in the info table (+2..+8:
// tlx, tly, brx, bry, u16 map px) scaled by the player's place in the room
// (obj0 0x0200C3C8, room size from the camera layer's bg_flags); OBJ tile 922.
// Event markers (sub_08039038): gUnknown_080C5AC8, 20 x 12 bytes {event flag,
// townMapID, x, y, sprite}; sprite descriptors 0x080C1E50 (24 bytes, +2 tile);
// OBJ tiles and palette: menu blob 0x09AF3790 entries 10 (tile T at
// (T-896)*32) and 11. Reproduced pixel for pixel against the game's own map
// screen in (dev notes) (render2.py, 12 of 12 frames).
//
// Drawn while: the option is on, the quick map was armed (an R press in the
// field, or R already held when the field comes back) and R has stayed held
// (KEYINPUT bit 8) since, sub_0800B00C ran within the last 4 frames with its
// lock timer at 0 (the player has the field: dashing included; it stops for
// cutscenes and text boxes), gGame.mode is 0, the 'no map' flag 0x2DE is clear
// and the room still has its map. (The first version followed the three field
// handlers, which a dash skips and a late frame misses: the user saw the map
// blink and close on B.) MOTHER3_QUICK_MAP_TRACE=1 logs the signals. The panel is
// the map's own card (the picture minus the void around it, found by a flood
// fill from the scroll area's border over its corner colour), at most 62% of
// the output's width and its height minus 16 px, centred on the screen and
// scrolled to keep the dot centred when the card is larger. The game behind is
// darkened and saturated; the map is drawn slightly see-through (env
// MOTHER3_QUICK_MAP_DIM / _SAT / _ALPHA, percent). The dot blinks (30 frames
// on, 30 off) starting visible. Release R: gone. A restart or state load
// disarms it (a new R press after it arms it again).
#include "mother3_quick_map.h"
#include "mother3_options.h"

#include "mod_function_hooks.h"
#include "runtime_arm.h"
#include "save_seams.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" unsigned long long g_runtime_vblank_starts;   // runtime_bus_bridge.cpp (trace only)

namespace mother3 {
namespace {
constexpr const char* kHookId = "mother3.quick-map";
constexpr std::uint32_t kFnMapAvailable = 0x08019FE4u;   // sub_08019FE4
constexpr std::uint32_t kFnFieldInput = 0x0800B00Cu;     // sub_0800B00C(InputState*): field input flags
constexpr std::uint32_t kFieldHandlers[3] = {0x0800B1FCu, 0x0800B504u, 0x0800B660u};
constexpr std::uint32_t kGame = 0x02005C00u;
constexpr std::uint32_t kSave = 0x02004860u;
constexpr std::uint32_t kObj0 = 0x0200C3C8u;
constexpr std::uint32_t kInfo = 0x080C2BE8u;
constexpr std::uint32_t kSize = 0x080C2AF8u;
constexpr std::uint32_t kMapBlob = 0x09B18308u;
constexpr std::uint32_t kMarkers = 0x080C5AC8u;
constexpr std::uint32_t kSpriteDesc = 0x080C1E50u;
constexpr std::uint32_t kMenuBlob = 0x09AF3790u;
constexpr unsigned kObjFirst = 896, kDotTile = 922;
constexpr std::uint32_t kKeyInput = 0x04000130u;

bool g_enabled = false;                 // PT-BR ROM (quick_map_chain)
gbarecomp::PresentFilterFn g_prev = nullptr;
std::atomic<bool> g_armed{false};
std::atomic<std::uint32_t> g_live{0};   // field handler runs (heartbeat)
std::atomic<std::uint64_t> g_arm_gen{0};
// sub_0800B00C's last run (vblank count) and whether the field allowed the map then
std::atomic<unsigned long long> g_ctl_frame{0};
std::atomic<bool> g_ctl_ok{false};
constexpr unsigned long long kCtlSlack = 4;   // frames without it before the map hides (a late frame never blinks it)

int pct_env(const char* name, int fallback, int lo, int hi) {
    const char* e = std::getenv(name);
    return std::clamp(e && *e ? std::atoi(e) : fallback, lo, hi);
}

std::uint32_t rom32(std::uint32_t a) { return bus_read_u32(a); }
unsigned rom16(std::uint32_t a) { return bus_read_u16(a); }
int roms16(std::uint32_t a) { return int(std::int16_t(bus_read_u16(a))); }
unsigned rom8(std::uint32_t a) { return bus_read_u8(a); }

std::uint32_t blob_entry(std::uint32_t base, int i) { return base + rom32(base + 4u * std::uint32_t(i + 1)); }

// Map index of the current room, or -1 (no map / no key item): sub_08019FE4.
int map_index(unsigned room) {
    if (room >= 1000u) return -1;
    const unsigned mid = rom8(kInfo + room * 12u);
    int idx;
    unsigned item;
    if (mid == 0xF0) { idx = 0xF; item = 0xF2; }
    else if (mid == 0xEF) { idx = 0x10; item = 0xF1; }
    else if (mid == 0xEE) { idx = bus_read_u8(kSave + 0x383u) == 0xFF ? 0x10 : 0; item = 0xF1; }
    else if (mid == 0) return -1;
    else { idx = int(mid) - 0xF1; item = mid; }
    if (idx < 0 || idx > 0x10) return -1;
    if (bus_read_u8(kSave + 0x10u + item) == 0) return -1;
    return idx;
}

unsigned current_room() { return bus_read_u16(kGame + 0x67ACu); }

bool flag(unsigned n);

void arm(const char* how) {
    // the generation first, every time: an R press right after a state load
    // (R still held) re-arms for the restored state
    g_arm_gen.store(gbarecomp::runtime_restore_generation());
    if (!g_armed.exchange(true))
        std::fprintf(stderr, "[mother3:quick-map] armed (room %u, %s)\n", current_room(), how);
}

int hook(std::uint32_t addr, int thumb, ArmCpuState* cpu) {
    if (!thumb || !cpu || !g_enabled) return 0;
    if (addr == kFnFieldInput) {
        // (measured: the no-map path skips that frame's movement, a 2-px stall
        // while dashing) the R press is taken out of the field's input before
        // sub_0800B00C reads it, under the same gates it applies: input+0xE
        // bit 0, gGame+0x848C == 0, event flag 0x2DE clear (no map then).
        if (!options::quick_map()) return 0;
        const std::uint32_t in = cpu->R[0];
        if (in < 0x02000000u || in >= 0x02040000u) return 0;
        {
            static const bool trace = [] { const char* e = std::getenv("MOTHER3_QUICK_MAP_TRACE"); return e && *e == '1'; }();
            if (trace)
                std::fprintf(stderr, "[mother3:quick-map] b00c f=%llu got=%u lock=%u flag2de=%u handler=%u held=%04x\n",
                             static_cast<unsigned long long>(g_runtime_vblank_starts), bus_read_u8(in + 0xE) & 1u,
                             bus_read_u16(kGame + 0x848Cu), flag(0x2DE) ? 1u : 0u, bus_read_u8(kGame + 0x829Bu),
                             bus_read_u16(in + 2));
        }
        // Field control (the user, round 24): this routine
        // runs every frame the player has the field (also while dashing, when
        // the three field handlers do not run) and stops for cutscenes and
        // text boxes (measured: round24\map\q2cut, n1, p5talk). Its lock timer
        // and the 'no map' flag gate the map like the game's own R.
        const bool gates = bus_read_u16(kGame + 0x848Cu) == 0 && !flag(0x2DE) && map_index(current_room()) >= 0;
        g_ctl_frame.store(g_runtime_vblank_starts);
        g_ctl_ok.store(gates);
        const unsigned pressed = bus_read_u16(in);
        if ((pressed & 0x100u) && (bus_read_u8(in + 0xE) & 1u) && gates) {
            bus_write_u16(in, std::uint16_t(pressed & ~0x100u));   // the game's own map never opens
            arm("field input");
        } else if ((bus_read_u16(in + 2) & 0x100u) && gates && !g_armed.load()) {
            arm("held");   // R still held when the field came back (after a text box, a door, a load)
        }
        return 0;   // declines: the original runs on the input without R
    }
    if (addr == kFnMapAvailable) {
        if (!options::quick_map()) return 0;
        if (map_index(current_room()) < 0) return 0;   // the original answers 0 too
        arm("map check");   // a backstop: the field input hook normally took R away first
        const std::uint32_t lr = cpu->R[14];
        cpu->R[0] = 0;
        cpu->R[15] = lr & ~1u;
        if (lr & 1u) cpu->cpsr |= CPSR_T_BIT;
        else cpu->cpsr &= ~CPSR_T_BIT;
        return 1;
    }
    for (std::uint32_t h : kFieldHandlers)
        if (addr == h) {
            g_live.fetch_add(1, std::memory_order_relaxed);
            static const bool trace = [] { const char* e = std::getenv("MOTHER3_QUICK_MAP_TRACE"); return e && *e == '1'; }();
            if (trace)
                std::fprintf(stderr, "[mother3:quick-map] handler %08x f=%llu\n", addr,
                             static_cast<unsigned long long>(g_runtime_vblank_starts));
            break;
        }
    return 0;   // the heartbeat only observes
}

struct Register {
    Register() {
        int ok = gba_mod_register_function_entry_plugin(kHookId, kFnMapAvailable, 1, hook);
        ok &= gba_mod_register_function_entry_plugin(kHookId, kFnFieldInput, 1, hook);
        for (std::uint32_t h : kFieldHandlers) ok &= gba_mod_register_function_entry_plugin(kHookId, h, 1, hook);
        if (!ok) std::fprintf(stderr, "[mother3:quick-map] hook registration failed\n");
        gba_mod_set_function_hook_enabled(kHookId, 1);
    }
} register_hooks;

std::uint32_t bgr(unsigned c) {
    const unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return ((r << 3) | (r >> 2)) << 16 | ((g << 3) | (g >> 2)) << 8 | ((b << 3) | (b >> 2));
}

// The decoded map picture of one index.
struct MapPic {
    int idx = -1;
    int w = 0, h = 0;                         // picture
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;       // the card (non-void) box
    std::vector<std::uint32_t> rgb;
    std::vector<std::uint8_t> solid;          // not void
};
MapPic g_pic;

std::array<std::uint32_t, 16> g_obj_pal{};
bool g_obj_pal_ok = false;

int tilemap_entry(unsigned type, std::uint32_t base, int x, int y) {
    if (type == 0) {
        if (x > 31) { x -= 32; base += 0x800; }
        if (y > 31) { y -= 32; base += 0x1000; }
    } else if (type == 1) {
        if (x > 31) { x -= 32; base += 0x800; }
    } else if (type == 2) {
        if (y > 31) { y -= 32; base += 0x1000; }
    } else {
        return -1;
    }
    return int(rom16(base + std::uint32_t(y * 32 + x) * 2u));
}

void decode(int idx) {
    MapPic p;
    p.idx = idx;
    const std::uint32_t sz = kSize + std::uint32_t(idx) * 12u;
    const unsigned type = rom16(sz);
    p.w = int(rom16(sz + 2)); p.h = int(rom16(sz + 4));
    const int mx = roms16(sz + 8), my = roms16(sz + 10);
    if (p.w <= 0 || p.h <= 0 || p.w > 1024 || p.h > 1024) { g_pic = MapPic{}; g_pic.idx = idx; return; }
    const std::uint32_t tiles = blob_entry(kMapBlob, idx * 3), pal = blob_entry(kMapBlob, idx * 3 + 1),
                        tmap = blob_entry(kMapBlob, idx * 3 + 2);
    std::array<std::uint32_t, 64> cols{};
    for (int i = 0; i < 64; ++i) cols[std::size_t(i)] = bgr(rom16(pal + 2u * std::uint32_t(i)));
    const int tw = (p.w + 7) / 8, th = (p.h + 7) / 8;
    p.w = tw * 8; p.h = th * 8;
    p.rgb.assign(std::size_t(p.w) * std::size_t(p.h), cols[0]);
    for (int ty = 0; ty < th; ++ty) {
        for (int tx = 0; tx < tw; ++tx) {
            const int ent = tilemap_entry(type, tmap, tx, ty);
            if (ent < 0) continue;
            const unsigned tn = unsigned(ent) & 0x3FF, hf = (unsigned(ent) >> 10) & 1, vf = (unsigned(ent) >> 11) & 1,
                           pb = (unsigned(ent) >> 12) & 3;
            const std::uint32_t ta = tiles + tn * 32u;
            for (int py = 0; py < 8; ++py) {
                const int sy = vf ? 7 - py : py;
                for (int px = 0; px < 8; ++px) {
                    const int sx = hf ? 7 - px : px;
                    const unsigned b = rom8(ta + std::uint32_t(sy * 4 + sx / 2));
                    const unsigned ci = (sx & 1) ? (b >> 4) : (b & 15);
                    p.rgb[std::size_t((ty * 8 + py) * p.w + tx * 8 + px)] = cols[ci ? pb * 16 + ci : 0];
                }
            }
        }
    }
    // the void: the scroll area's border flood-filled over its corner colour
    // (never the colour everywhere: map 9 uses it inside the card too)
    const int aw = std::min(p.w, 240 + std::max(0, mx) * 8), ah = std::min(p.h, 160 + std::max(0, my) * 8);
    p.solid.assign(p.rgb.size(), 0);
    for (int y = 0; y < ah; ++y)
        for (int x = 0; x < aw; ++x) p.solid[std::size_t(y * p.w + x)] = 1;
    const std::uint32_t corner = p.rgb[0];
    std::vector<int> st;
    auto seed = [&](int x, int y) {
        const std::size_t i = std::size_t(y * p.w + x);
        if (p.solid[i] && p.rgb[i] == corner) { p.solid[i] = 0; st.push_back(int(i)); }
    };
    for (int x = 0; x < aw; ++x) { seed(x, 0); seed(x, ah - 1); }
    for (int y = 0; y < ah; ++y) { seed(0, y); seed(aw - 1, y); }
    while (!st.empty()) {
        const int i = st.back();
        st.pop_back();
        const int x = i % p.w, y = i / p.w;
        if (x > 0) seed(x - 1, y);
        if (x + 1 < aw) seed(x + 1, y);
        if (y > 0) seed(x, y - 1);
        if (y + 1 < ah) seed(x, y + 1);
    }
    p.x0 = p.w; p.y0 = p.h; p.x1 = 0; p.y1 = 0;
    for (int y = 0; y < ah; ++y)
        for (int x = 0; x < aw; ++x)
            if (p.solid[std::size_t(y * p.w + x)]) {
                p.x0 = std::min(p.x0, x); p.y0 = std::min(p.y0, y);
                p.x1 = std::max(p.x1, x + 1); p.y1 = std::max(p.y1, y + 1);
            }
    if (p.x1 <= p.x0) { p.x0 = 0; p.y0 = 0; p.x1 = aw; p.y1 = ah; }
    std::fprintf(stderr, "[mother3:quick-map] map %d decoded %dx%d card %d,%d-%d,%d\n", idx, p.w, p.h, p.x0, p.y0, p.x1, p.y1);
    g_pic = std::move(p);
}

void obj_palette() {
    if (g_obj_pal_ok) return;
    const std::uint32_t pal = blob_entry(kMenuBlob, 11);
    for (int i = 0; i < 16; ++i) g_obj_pal[std::size_t(i)] = bgr(rom16(pal + 2u * std::uint32_t(i)));
    g_obj_pal_ok = true;
}

// One OBJ (1D 4bpp, w x h px from `tile`) at map px (mx, my) into the panel.
template <class Put>
void draw_obj(unsigned tile, int w, int h, int mx, int my, Put put) {
    const std::uint32_t tiles = blob_entry(kMenuBlob, 10);
    const int tpr = w / 8;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const unsigned t = tile + unsigned((y / 8) * tpr + x / 8);
            if (t < kObjFirst) continue;
            const unsigned b = rom8(tiles + (t - kObjFirst) * 32u + std::uint32_t((y & 7) * 4 + (x & 7) / 2));
            const unsigned ci = (x & 1) ? (b >> 4) : (b & 15);
            if (ci) put(mx + x, my + y, g_obj_pal[ci]);
        }
}

bool flag(unsigned n) { return (bus_read_u8(kSave + 0x240u + n / 8u) >> (n % 8u)) & 1u; }

std::uint32_t grade(std::uint32_t c, int dim, int sat) {
    int r = int(c >> 16) & 255, g = int(c >> 8) & 255, b = int(c) & 255;
    const int l = (299 * r + 587 * g + 114 * b) / 1000;
    r = std::clamp(l + (r - l) * sat / 100, 0, 255) * dim / 100;
    g = std::clamp(l + (g - l) * sat / 100, 0, 255) * dim / 100;
    b = std::clamp(l + (b - l) * sat / 100, 0, 255) * dim / 100;
    return std::uint32_t(r) << 16 | std::uint32_t(g) << 8 | std::uint32_t(b);
}

std::uint32_t mix(std::uint32_t over, std::uint32_t under, int alpha) {
    auto ch = [&](int s) {
        const int o = int(over >> s) & 255, u = int(under >> s) & 255;
        return std::uint32_t((o * alpha + u * (100 - alpha)) / 100) << s;
    };
    return ch(16) | ch(8) | ch(0);
}

// presentation state (the game thread)
std::uint64_t g_last_fc = ~0ull;
bool g_last_visible = false;
std::uint32_t g_last_live = 0;
std::uint64_t g_shown_from = 0;   // frame_count the panel appeared

bool visible_now(const gbarecomp::PresentFilterInfo* info, int* idx_out) {
    if (!options::quick_map() || !g_armed.load()) return false;
    if (gbarecomp::runtime_restore_generation() != g_arm_gen.load()) {   // the machine was replaced
        g_armed.store(false);
        return false;
    }
    if (bus_read_u16(kKeyInput) & 0x100u) {   // R released (KEYINPUT is active low)
        g_armed.store(false);
        std::fprintf(stderr, "[mother3:quick-map] released\n");
        return false;
    }
    // the player has the field: sub_0800B00C ran within the last few frames
    // with the gates open (it stops for cutscenes and text boxes)
    const unsigned long long now = g_runtime_vblank_starts, ctl = g_ctl_frame.load();
    const bool alive = g_ctl_ok.load() && now >= ctl && now - ctl <= kCtlSlack;
    // the game's own 'no map' event flag can be set by a script while R stays held
    if (!alive || bus_read_u8(kGame) != 0 || flag(0x2DE)) return false;
    const int idx = map_index(current_room());
    if (idx < 0) return false;
    *idx_out = idx;
    return true;
}

bool draw(std::uint8_t* rgb, std::uint32_t W, std::uint32_t H, const gbarecomp::PresentFilterInfo* info) {
    int idx = -1;
    const bool vis = visible_now(info, &idx);
    {
        static const bool trace = [] { const char* e = std::getenv("MOTHER3_QUICK_MAP_TRACE"); return e && *e == '1'; }();
        if (trace && g_armed.load())
            std::fprintf(stderr, "[mother3:quick-map] present fc=%llu visible=%d mode=%u\n",
                         static_cast<unsigned long long>(info ? info->frame_count : 0), vis ? 1 : 0, bus_read_u8(kGame));
    }
    const std::uint64_t fc = info ? info->frame_count : 0;
    if (vis && !g_last_visible) g_shown_from = fc;
    g_last_visible = vis;
    g_last_fc = fc;
    if (!vis) return false;
    if (g_pic.idx != idx) decode(idx);
    const MapPic& p = g_pic;
    if (p.rgb.empty()) return false;
    obj_palette();
    static const int kDim = pct_env("MOTHER3_QUICK_MAP_DIM", 55, 0, 100);
    static const int kSat = pct_env("MOTHER3_QUICK_MAP_SAT", 130, 0, 300);
    static const int kAlpha = pct_env("MOTHER3_QUICK_MAP_ALPHA", 90, 0, 100);
    // the game behind: darker, a bit more saturated
    for (std::uint32_t i = 0; i < W * H; ++i) {
        std::uint8_t* q = rgb + 3u * i;
        const std::uint32_t c = grade(std::uint32_t(q[0]) << 16 | std::uint32_t(q[1]) << 8 | q[2], kDim, kSat);
        q[0] = std::uint8_t(c >> 16); q[1] = std::uint8_t(c >> 8); q[2] = std::uint8_t(c);
    }
    // the panel: the card, at most 62% of the width and the height minus 16
    const int cw = p.x1 - p.x0, chh = p.y1 - p.y0;
    const int pw = std::min(cw, std::max(64, int(W) * 62 / 100)), ph = std::min(chh, std::max(64, int(H) - 16));
    // the player's dot in map px (sub_080392C4), or none
    const unsigned room = current_room();
    const std::uint32_t e = kInfo + room * 12u;
    const unsigned tlx = rom16(e + 2), tly = rom16(e + 4), brx = rom16(e + 6), bry = rom16(e + 8);
    bool dot = !(tlx == 0 && rom32(e + 4) == 0 && bry == 0);
    int dx = 0, dy = 0;
    if (dot) {
        const unsigned layer = bus_read_u8(kGame + 0xE) >> 6;
        const unsigned b0 = bus_read_u8(kGame + 0x1C + 4 * layer);
        const int roomW = int(((b0 & 7) + 1) * 256), roomH = int((((b0 >> 3) & 7) + 1) * 256);
        const int px = int(std::int16_t(bus_read_u16(kObj0))) >> 4, py = int(std::int16_t(bus_read_u16(kObj0 + 2))) >> 4;
        const int ox = int(((brx - tlx) & 0xFFFF) * unsigned(std::clamp(px, 0, roomW)) / unsigned(roomW));
        const int oy = int(((bry - tly) & 0xFFFF) * unsigned(std::clamp(py, 0, roomH)) / unsigned(roomH));
        dx = int(std::int16_t((tlx + unsigned(ox)) & 0xFFFF));
        dy = int(std::int16_t((tly + unsigned(oy)) & 0xFFFF));
    }
    // the window into the card: centred on the dot (or the card), clamped
    const int fx = dot ? dx : (p.x0 + p.x1) / 2, fy = dot ? dy : (p.y0 + p.y1) / 2;
    const int wx = std::clamp(fx - pw / 2, p.x0, p.x1 - pw), wy = std::clamp(fy - ph / 2, p.y0, p.y1 - ph);
    const int sx0 = (int(W) - pw) / 2, sy0 = (int(H) - ph) / 2;
    for (int y = 0; y < ph; ++y) {
        const int my = wy + y;
        std::uint8_t* row = rgb + 3u * (std::uint32_t(sy0 + y) * W + std::uint32_t(sx0));
        for (int x = 0; x < pw; ++x) {
            const int mx = wx + x;
            const std::size_t i = std::size_t(my * p.w + mx);
            if (!p.solid[i]) continue;
            std::uint8_t* q = row + 3 * x;
            const std::uint32_t under = std::uint32_t(q[0]) << 16 | std::uint32_t(q[1]) << 8 | q[2];
            const std::uint32_t c = mix(p.rgb[i], under, kAlpha);
            q[0] = std::uint8_t(c >> 16); q[1] = std::uint8_t(c >> 8); q[2] = std::uint8_t(c);
        }
    }
    auto put = [&](int mx, int my, std::uint32_t c) {
        const int x = mx - wx, y = my - wy;
        if (x < 0 || y < 0 || x >= pw || y >= ph) return;
        std::uint8_t* q = rgb + 3u * (std::uint32_t(sy0 + y) * W + std::uint32_t(sx0 + x));
        q[0] = std::uint8_t(c >> 16); q[1] = std::uint8_t(c >> 8); q[2] = std::uint8_t(c);
    };
    // event markers of this map (sub_08039038)
    for (int k = 0; k < 20; ++k) {
        const std::uint32_t a = kMarkers + std::uint32_t(k) * 12u;
        const unsigned fl = rom16(a), mid = rom16(a + 2), x = rom16(a + 4), y = rom16(a + 6), sp = rom8(a + 8);
        int mi;
        unsigned item;
        if (mid == 0xF0) { mi = 0xF; item = 0xF2; }
        else if (mid == 0xEF) { mi = 0x10; item = 0xF1; }
        else { mi = int((mid - 0xF1) & 0xFFFF); item = mid; }
        if (mi != idx || fl == 0x800 || !flag(fl) || item == 0 || bus_read_u8(kSave + 0x10u + item) == 0) continue;
        const unsigned tile = rom16(kSpriteDesc + sp * 24u + 2u) & 0x3FF;
        draw_obj(tile, 32, 32, int(x) - 16, int(y) - 16, put);
    }
    // the dot: 30 frames on, 30 off like the game's map screen (sub_08038F90:
    // Divide(gGame+0x9D10, 30) & 1), starting visible
    if (dot && ((fc - g_shown_from) / 30u) % 2u == 0u) draw_obj(kDotTile, 8, 8, dx - 4, dy - 4, put);
    return true;
}

bool chain(std::uint8_t* rgb, std::uint32_t width, std::uint32_t height, const gbarecomp::PresentFilterInfo* info) {
    bool changed = g_prev ? g_prev(rgb, width, height, info) : false;
    if (g_enabled && draw(rgb, width, height, info)) changed = true;
    return changed;
}
}  // namespace

gbarecomp::PresentFilterFn quick_map_chain(gbarecomp::PresentFilterFn prev, const char* sha1) {
    static const char kPtbr[] = "330c62deaf9d285ce316e13a65feb784cec9030f";
    if (!sha1 || std::strlen(sha1) != sizeof(kPtbr) - 1) return prev;
    for (std::size_t i = 0; kPtbr[i]; ++i)
        if (std::tolower(static_cast<unsigned char>(sha1[i])) != kPtbr[i]) return prev;
    g_enabled = true;
    g_prev = prev;
    return chain;
}

}  // namespace mother3
