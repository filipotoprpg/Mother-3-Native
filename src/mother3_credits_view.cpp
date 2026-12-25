// mother3_credits_view.cpp -- see mother3_credits_view.h.
#include "mother3_credits_view.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace mother3 {
namespace {

constexpr std::uint32_t kCurRoom = 0x0200C3AC;
constexpr std::uint32_t kObjects = 0x0200C3C8;      // 25 x 0xD0 (mother3_object_view.cpp)
constexpr std::uint32_t kSpriteCamera = 0x02001004;
// At a frame's start the sprites about to be shown are those of the objects'
// frame records and columns as they are now, with the animation counters and
// the rows (the roll) of the frame before (measured over the whole cast).
constexpr int kLag = 1;
constexpr std::uint32_t kShadows[3] = {0, 0x020281D4, 0x020281D0};   // sub_08032888's templates
constexpr int kW[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
constexpr int kH[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};

bool enabled() {
    static const bool on = [] { const char* e = std::getenv("MOTHER3_WS_CREDITS"); return !(e && *e == '0'); }();
    return on;
}

std::uint16_t fade(std::uint16_t c, int mode, int evy) {
    if (evy <= 0 || (mode != 2 && mode != 3)) return c;
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    if (mode == 2) { r += (31 - r) * evy / 16; g += (31 - g) * evy / 16; b += (31 - b) * evy / 16; }
    else { r -= r * evy / 16; g -= g * evy / 16; b -= b * evy / 16; }
    return std::uint16_t(r | (g << 5) | (b << 10));
}

}  // namespace

void CreditsView::reset() {
    phase_ = Phase::None;
    room_ = 0xFFFF;
    staff_seen_ = false;
    clear_cast();
    layer_.clear();
}

void CreditsView::clear_cast() {
    prev_.clear();
    copies_.clear();
    for (Member& m : members_) m = Member{};
    known_ = 0;
    roll16_ = {};
}

CreditsView::Objects CreditsView::read_objects(const ViewMemory& m) const {
    Objects out;
    const int cx = m.s16(kSpriteCamera), cy = m.s16(kSpriteCamera + 2);
    for (int i = 0; i < 25; ++i) {
        const std::uint32_t o = kObjects + 0xD0u * std::uint32_t(i);
        Object& v = out[std::size_t(i)];
        v.sprite = m.u16(o + 0x88);
        v.record = m.u32(o + 0x1C);
        v.sheet = m.u32(o + 0x20);
        v.ok = (m.u8(o + 0xBC) & 3) == 3 && v.sprite;
        if (!v.ok) continue;
        v.x16 = m.s16(o) + m.s16(o + 4) - cx * 16;
        v.y16 = m.s16(o + 2) + m.s16(o + 6) + m.s16(o + 0xB6) - cy * 16;
        v.tile0 = m.u16(o + 0x94);
        v.tiles = unsigned(m.u16(o + 0x14) / 8) * unsigned(m.u16(o + 0x16) / 8);
        v.pal = m.u8(o + 0x8A) & 15u;
        v.half = m.u16(o + 0x14) / 2;
        v.anim = m.u8(o + 0x8B);
        v.counter = m.u16(o + 0x92);
        v.speed = static_cast<std::int8_t>(m.u8(o + 0x8E));
        v.hold = (m.u8(o + 0xBF) & 0x80) || (m.u8(o + 0xCC) & 8);
        const unsigned mode = (m.u8(o + 0xC9) >> 1) & 3;
        if (!(m.u8(o + 0xC7) & 2) && mode != 3 && !(m.u8(m.u32(o + 0x18)) & 0x80)) v.shadow = mode == 1 ? 2 : 1;
    }
    return out;
}

std::vector<CreditsView::Entry> CreditsView::pose(const ViewMemory& m, const Look& look) const {
    std::vector<Entry> out;
    auto colours = [&](Entry& e) {
        for (int i = 0; i < 16; ++i) e.colours[std::size_t(i)] = m.io ? std::uint16_t(m.pal[0x200 + e.pal * 32 + i * 2] | (m.pal[0x200 + e.pal * 32 + i * 2 + 1] << 8)) : 0;
    };
    const std::uint32_t frame = look.record ? look.record : object_rom_frame(m, look.rom, look.counter);
    const std::uint32_t sheet = look.record ? look.sheet : look.rom.sheet;
    if (!frame) return out;
    const unsigned count = std::min<unsigned>(m.u16(frame), 16);
    for (unsigned n = 0; n < count; ++n) {
        const std::uint32_t q = frame + 2 + 4 * n;
        const unsigned hw = m.u16(q + 2);
        Entry e;
        e.shape = hw >> 14; e.size = (hw >> 12) & 3;
        if (e.shape >= 3) continue;
        e.hf = (hw & 0x400) != 0; e.vf = (hw & 0x800) != 0;
        e.y = static_cast<std::int8_t>(m.u8(q)); e.x = static_cast<std::int8_t>(m.u8(q + 1));
        e.pal = look.pal; e.oam = look.order;
        const std::size_t bytes = std::size_t(kW[e.shape][e.size]) * std::size_t(kH[e.shape][e.size]) / 2;
        const std::uint8_t* t = m.bytes(sheet + (hw & 0x3FF) * 32, bytes);
        if (!t) continue;
        e.tiles.assign(t, t + bytes);
        colours(e);
        out.push_back(std::move(e));
    }
    const std::uint32_t tmpl = look.shadow ? m.u32(kShadows[look.shadow]) : 0;
    if (tmpl && m.bytes(tmpl, 2)) {
        const unsigned parts = std::min<unsigned>(m.u16(tmpl), 4);
        for (unsigned n = 0; n < parts; ++n) {
            const std::uint32_t q = tmpl + 2 + 6 * n;
            if (!m.bytes(q, 6)) break;
            Entry e;
            const unsigned b3 = m.u8(q + 3);
            e.shape = m.u8(q + 1) >> 6; e.size = b3 >> 6;
            if (e.shape >= 3) continue;
            e.hf = (b3 & 0x10) != 0; e.vf = (b3 & 0x20) != 0;
            e.y = static_cast<std::int8_t>(m.u8(q)); e.x = static_cast<std::int8_t>(m.u8(q + 2));
            e.tile = (m.u16(q + 4) & 0x3FF) + 0x3C0;
            e.oam = 127;                                       // under every member
            const std::size_t bytes = std::size_t(kW[e.shape][e.size]) * std::size_t(kH[e.shape][e.size]) / 2;
            if (0x10000 + e.tile * 32 + bytes > 0x18000) continue;
            e.tiles.assign(m.vram + 0x10000 + e.tile * 32, m.vram + 0x10000 + e.tile * 32 + bytes);
            colours(e);
            out.push_back(std::move(e));
        }
    }
    return out;
}

void CreditsView::step(Look& look, int frames) {
    look.record = 0;
    if (!look.rom.total) return;
    const int to = int(look.counter) + std::max(look.speed, 0) * frames, total = int(look.rom.total);
    look.counter = unsigned(look.hold ? std::min(to, total - 1) : to % total);
}

bool CreditsView::placement(int* left, int* top) const {
    if (phase_ == Phase::None) return false;
    *left = left_;
    *top = top_;
    return true;
}

CreditsView::Entry CreditsView::capture(const ViewMemory& m, int k) {
    Entry e;
    const std::uint8_t* p = m.oam + k * 8;
    const unsigned a0 = p[0] | (p[1] << 8), a1 = p[2] | (p[3] << 8), a2 = p[4] | (p[5] << 8);
    e.oam = k;
    e.shape = a0 >> 14; e.size = a1 >> 14;
    e.tile = a2 & 0x3FF; e.pal = a2 >> 12; e.prio = int((a2 >> 10) & 3);
    e.hf = (a1 & 0x1000) != 0; e.vf = (a1 & 0x2000) != 0;
    e.x = int(a1 & 511); if (e.x >= 256) e.x -= 512;
    const int h = kH[e.shape][e.size];
    e.y = int(a0 & 255); if (e.y >= 160) e.y -= 256;   // (fully below: y+h <= 0 after this, see the callers)
    (void)h;
    const int nt = (kW[e.shape][e.size] / 8) * (kH[e.shape][e.size] / 8);
    e.tiles.assign(std::size_t(nt) * 32, 0);
    for (int t = 0; t < nt; ++t) {
        const unsigned off = 0x10000 + ((e.tile + unsigned(t)) & 1023) * 32;
        if (off + 32 <= 0x18000) std::memcpy(e.tiles.data() + std::size_t(t) * 32, m.vram + off, 32);
    }
    for (int i = 0; i < 16; ++i)
        e.colours[std::size_t(i)] = std::uint16_t(m.pal[0x200 + e.pal * 32 + i * 2] | (m.pal[0x200 + e.pal * 32 + i * 2 + 1] << 8));
    return e;
}

void CreditsView::put(int x, int y, std::uint16_t bgr) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    layer_[std::size_t(y) * std::size_t(width_) + std::size_t(x)] = std::uint16_t(0x8000 | (bgr & 0x7FFF));
}
void CreditsView::fill_margins(std::uint16_t bd) {
    fill_ = std::uint16_t(0x8000 | (bd & 0x7FFF));
    for (int y = 0; y < height_; ++y)
        for (int x = 0; x < width_; ++x)
            if (x < left_ || x >= left_ + 240 || y < top_ || y >= top_ + 160)
                layer_[std::size_t(y) * std::size_t(width_) + std::size_t(x)] = fill_;
}

void CreditsView::prepare(const ViewMemory& m, int width, int height, unsigned long long frame) {
    elapsed_ = frame > frame_ && frame - frame_ < 16 ? int(frame - frame_) : 1;
    frame_ = frame;
    const Phase was = phase_;
    phase_ = Phase::None;
    fill_margins_ = false;
    if (!enabled() || !m.io || !m.oam || !m.vram || !m.pal || width < 240 || height < 160) { if (was != Phase::None) reset(); return; }
    const unsigned room = m.u16(kCurRoom);
    if (room != room_) { reset(); room_ = room; }
    const unsigned dispcnt = m.io16(0);
    if (room == 271) {
        const bool staff = (dispcnt & 0x0100) && (m.io16(0x08) >> 14) == 2;
        if (staff) staff_seen_ = true;
        // (after the staff roll the room never goes back to the cast: its end
        // fades to white with BG0 off; it kept the staff roll's placement)
        phase_ = staff || staff_seen_ ? Phase::Staff : Phase::Cast;
        // (a forced-blank or all-off frame keeps the phase it is in)
        if ((dispcnt & 0x80) || !(dispcnt & 0x1F00)) phase_ = was != Phase::None ? was : Phase::Cast;
    } else if (room == 268) {
        phase_ = Phase::Fim;
    }
    if (phase_ == Phase::None) return;
    width_ = width; height_ = height;
    left_ = (width - 240) / 2;
    top_ = phase_ == Phase::Cast ? height - 160 : (height - 160) / 2;
    if (was != phase_)
        std::fprintf(stderr, "[mother3:credits] phase %s room %u native at %d,%d\n",
                     phase_ == Phase::Cast ? "cast" : phase_ == Phase::Staff ? "staff" : "fim", room, left_, top_);
    const unsigned bldcnt = m.io16(0x50);
    fade_mode_ = int((bldcnt >> 6) & 3);
    fade_targets_ = bldcnt & 0x3F;
    fade_evy_ = std::min(16, int(m.io16(0x54) & 31));
    backdrop_ = std::uint16_t(m.pal[0] | (m.pal[1] << 8));
    layer_.assign(std::size_t(width_) * std::size_t(height_), 0);
    if (phase_ == Phase::Cast) {
        if (was != Phase::Cast) clear_cast();
        render_cast(m);
    } else if (phase_ == Phase::Staff) {
        clear_cast();
        render_staff(m);
    }
}

void CreditsView::render_cast(const ViewMemory& m) {
    const unsigned dispcnt = m.io16(0);
    fill_margins_ = true;
    fill_margins((fade_targets_ & 0x20) ? fade(backdrop_, fade_mode_, fade_evy_) : backdrop_);
    const bool obj_on = (dispcnt & 0x1000) && !(dispcnt & 0x80);
    // The objects, and the roll: the step most of them made together.
    objects_[2] = objects_[1]; objects_[1] = objects_[0];
    roll16_[2] = roll16_[1]; roll16_[1] = roll16_[0];
    objects_[0] = read_objects(m);
    if (known_ > 0) {
        std::map<int, int> votes;
        for (std::size_t i = 0; i < 25; ++i) {
            const Object &a = objects_[0][i], &b = objects_[1][i];
            if (a.ok && b.ok && a.sprite == b.sprite && a.y16 != b.y16) ++votes[a.y16 - b.y16];
        }
        // (one pixel up every fourth frame, everyone on the same frame)
        int best = 0, step = 0;
        for (const auto& v : votes)
            if (v.second > best && v.first < 0 && v.first >= -16 * elapsed_ && v.first % 16 == 0) { best = v.second; step = v.first; }
        roll16_[0] = roll16_[1] + step;
    }
    known_ = std::min(known_ + 1, 3);
    if (!obj_on) { clear_cast(); return; }
    const Objects& state = objects_[0];                                             // columns and records
    const Objects& place = objects_[std::size_t(std::min(kLag, known_ - 1))];      // rows and counters
    const long long roll = roll16_[std::size_t(std::min(kLag, known_ - 1))];
    auto feet_x = [&](int i) { return state[std::size_t(i)].x16 >> 4; };
    auto feet_y = [&](int i) { return place[std::size_t(i)].y16 >> 4; };
    auto nearest = [](int raw, int near, int mod) {   // the representative of raw closest to near
        int v = raw - near + mod / 2;
        v %= mod; if (v < 0) v += mod;
        return near + v - mod / 2;
    };

    // Every entry on screen: a member's sprite (its tiles and palette), a
    // shadow (under the nearest member's feet), or a name.
    std::vector<Entry> names, live;
    std::array<std::vector<Entry>, 25> shown;
    for (int k = 0; k < 128; ++k) {
        const std::uint8_t* p = m.oam + k * 8;
        const unsigned a0 = p[0] | (p[1] << 8), a1 = p[2] | (p[3] << 8), a2 = p[4] | (p[5] << 8);
        if ((a0 & 0x300) == 0x200 || (a0 & 0x100) || (a0 & 0x2000) || ((a0 >> 10) & 3) >= 2 || (a0 >> 14) >= 3) continue;
        const unsigned tile = a2 & 0x3FF, pal = a2 >> 12;
        Entry e = capture(m, k);
        const int w = kW[e.shape][e.size], h = kH[e.shape][e.size];
        int owner = -1, best = 1 << 20;
        auto drawn = [&](int i) {          // (its record is cleared when it is not)
            const Object &a = state[std::size_t(i)], &b = place[std::size_t(i)];
            return a.ok && b.ok && a.sprite == b.sprite && (a.record || b.record) && feet_y(i) > -48 && feet_y(i) < 160 + 128;
        };
        // (the tiles move to another slot now and then: the displayed sprites
        // still use the slot of the frame before)
        for (const Objects* t : {&state, &place}) {
            for (int i = 0; i < 25; ++i) {
                const Object& o = (*t)[std::size_t(i)];
                if (!drawn(i) || o.pal != pal || tile < o.tile0 || tile >= o.tile0 + std::max(1u, o.tiles)) continue;
                const int d = std::abs(nearest(int(a1 & 511), feet_x(i), 512) + w / 2 - feet_x(i)) +
                              std::abs(nearest(int(a0 & 255), feet_y(i), 256) + h / 2 - feet_y(i));
                if (d < best) { best = d; owner = i; }
            }
            if (owner >= 0) break;
        }
        if (owner < 0 && tile >= 0x3C0 && pal == 0) {
            for (int i = 0; i < 25; ++i) {
                if (!drawn(i)) continue;
                const int dx = std::abs(nearest(int(a1 & 511), feet_x(i), 512) + w / 2 - feet_x(i));
                const int dy = std::abs(nearest(int(a0 & 255), feet_y(i), 256) + h / 2 - feet_y(i));
                if (dx <= 40 && dy <= 16 && dx + 2 * dy < best) { best = dx + 2 * dy; owner = i; }
            }
        }
        if (owner >= 0) {
            e.x = nearest(int(a1 & 511), feet_x(owner), 512);
            e.y = nearest(int(a0 & 255), feet_y(owner), 256);
            Entry q = e;
            q.x -= feet_x(owner); q.y -= feet_y(owner);
            shown[std::size_t(owner)].push_back(std::move(q));
            live.push_back(std::move(e));
        } else {
            if (e.y + h <= 0 && int(a0 & 255) >= 160 && int(a0 & 255) + h <= 256) continue;   // on no row of the picture
            names.push_back(std::move(e));
        }
    }

    auto draw = [&](const Entry& e, int sx, int sy, bool margin_only) {
        const int w = kW[e.shape][e.size], h = kH[e.shape][e.size];
        const bool obj_fade = (fade_targets_ & 0x10) != 0;
        for (int py = 0; py < h; ++py) {
            const int ny = sy + py;
            const int oy = top_ + ny;
            if (oy < 0 || oy >= height_) continue;
            const int ty = e.vf ? h - 1 - py : py;
            for (int px = 0; px < w; ++px) {
                const int nx = sx + px;
                if (nx < 0 || nx >= 240) continue;             // under the side bars
                if (margin_only && ny >= 0 && ny < 160) continue;
                const int tx = e.hf ? w - 1 - px : px;
                const unsigned t = unsigned((ty / 8) * (w / 8) + tx / 8);
                const std::uint8_t b = e.tiles[t * 32 + unsigned((ty & 7) * 4 + (tx & 7) / 2)];
                const unsigned ci = (tx & 1) ? (b >> 4) : (b & 15);
                if (!ci) continue;
                const std::uint16_t c = e.colours[ci];
                put(left_ + nx, oy, obj_fade ? fade(c, fade_mode_, fade_evy_) : c);
            }
        }
    };
    struct Item { int order; const Entry* e; int x, y; bool margin_only; };
    std::vector<Item> items;
    std::vector<std::vector<Entry>> poses;     // (kept for the items)
    poses.reserve(25);

    // The members.
    static const bool check = std::getenv("MOTHER3_CREDITS_CHECK") != nullptr;
    for (int i = 0; i < 25; ++i) {
        Member& w = members_[std::size_t(i)];
        const Object& at = place[std::size_t(i)];
        const Object& st = state[std::size_t(i)];
        const auto& now = shown[std::size_t(i)];
        if (!at.ok || !st.ok || at.sprite != st.sprite) { w = Member{}; continue; }
        if (w.sprite != at.sprite || std::abs(st.x16 - w.x16) > 128 * elapsed_ || std::abs(at.y16 - w.y16) > 128 * elapsed_)
            w = Member{};                                      // someone else, or put elsewhere
        w.sprite = at.sprite;
        w.x16 = st.x16; w.y16 = at.y16;
        const std::uint32_t object = kObjects + 0xD0u * std::uint32_t(i);
        const bool fresh = w.anim != st.anim;
        if (fresh) {
            w.anim = st.anim;
            if (!object_rom_anim(m, object, st.sprite, st.anim, &w.look.rom)) { w.look.rom = RomAnim{}; }
        }
        w.look.pal = st.pal; w.look.speed = st.speed; w.look.shadow = st.shadow; w.look.hold = st.hold;
        const int fx = feet_x(i), fy = feet_y(i);
        if (!now.empty()) {
            // The game draws it. What it leaves out (off its own screen) is added.
            w.look.counter = at.counter;
            w.look.order = now.front().oam;
            w.look.record = st.record; w.look.sheet = st.sheet;
            poses.push_back(pose(m, w.look));
            auto same = [](const Entry& n, const Entry& q) {
                return std::abs(n.x - q.x) <= 1 && std::abs(n.y - q.y) <= 1 && n.shape == q.shape && n.size == q.size && n.hf == q.hf;
            };
            int dx = 0, dy = 0;            // (exactly where the ones on screen are)
            for (const Entry& q : poses.back())
                for (const Entry& n : now) if (same(n, q) && n.tiles == q.tiles) { dx = n.x - q.x; dy = n.y - q.y; }
            for (const Entry& q : poses.back()) {
                bool there = false;
                for (const Entry& n : now) if (same(n, q)) there = true;
                if (!there) items.push_back({q.oam, &q, fx + q.x + dx, fy + q.y + dy, true});
            }
            if (check) {
                int bad = 0;
                for (const Entry& n : now) {
                    bool found = false;
                    for (const Entry& q : poses.back()) if (same(n, q) && n.x - q.x == dx && n.y - q.y == dy && n.tiles == q.tiles) found = true;
                    if (!found) ++bad;
                }
                std::fprintf(stderr, "[mother3:cast] frame=%llu obj%d sprite=%03X anim=%02X counter=%u sprites=%zu unlike rom=%d off %d,%d\n",
                             frame_, i, st.sprite, st.anim, st.counter, now.size(), bad, dx, dy);
            }
            continue;
        }
        // Not drawn. In sight of the native picture: the game's choice.
        // Above it the game holds the animation, here it goes on. Beside it
        // (where many wait or stop): under the side bars, as natively.
        const bool beside = fx <= -at.half || fx >= 240 + at.half;
        if (fy >= 0 && fy < 160 && !beside) continue;
        if (fresh) { w.look.counter = st.counter; w.look.record = 0; }
        else step(w.look, elapsed_);
        if (beside) continue;
        poses.push_back(pose(m, w.look));
        for (const Entry& q : poses.back()) items.push_back({q.oam, &q, fx + q.x, fy + q.y, false});
    }

    // The names: each follows its entry of the frame before (same tiles' place,
    // at most 3 px away). One the game removed at the top rises on with the
    // roll, on the roll's own steps.
    std::vector<char> matched(prev_.size(), 0);
    for (Entry& e : names) {
        int best = -1, best_d = 1 << 20;
        for (std::size_t i = 0; i < prev_.size(); ++i) {
            const Entry& q = prev_[i];
            if (matched[i] || q.pal != e.pal || q.shape != e.shape || q.size != e.size || std::abs(q.x - e.x) > 3 ||
                std::abs(e.y - q.y) > 3 + elapsed_)
                continue;
            const int d = std::abs(q.x - e.x) + std::abs(q.y - e.y) + (q.tiles == e.tiles ? 0 : 8);
            if (d < best_d) { best_d = d; best = int(i); }
        }
        if (best >= 0) { matched[std::size_t(best)] = 1; e.path = std::move(prev_[std::size_t(best)].path); }
        e.path.emplace_back(roll, e.y);
        if (e.path.size() > 32) e.path.erase(e.path.begin());
    }
    std::size_t gone = 0;
    for (char c : matched) if (!c) ++gone;
    const bool cut = gone > 8 && gone == prev_.size();   // the whole roll went at once
    for (std::size_t i = 0; i < prev_.size() && !cut; ++i) {
        const Entry& q = prev_[i];
        if (matched[i] || q.y >= 8 || q.path.size() < 4) continue;
        // Its row was floor((roll + c) / 16) on all its last frames.
        long long lo = -(1LL << 40), hi = 1LL << 40;
        for (std::size_t k = q.path.size(); k-- > 0;) {
            const long long l = q.path[k].second * 16LL - q.path[k].first, u = l + 15;
            if (std::max(lo, l) > std::min(hi, u)) break;
            lo = std::max(lo, l); hi = std::min(hi, u);
        }
        Copy c;
        c.e = q;
        c.c16 = lo;
        copies_.push_back(std::move(c));
    }
    prev_ = names;
    std::vector<Copy> keep;
    for (Copy& c : copies_) {
        const int y = int((roll + c.c16) >> 4);
        if (y + kH[c.e.shape][c.e.size] > -top_) keep.push_back(std::move(c));
    }
    copies_.swap(keep);
    for (const Copy& c : copies_)
        items.push_back({c.e.oam, &c.e, c.e.x, int((roll + c.c16) >> 4), false});
    for (const Entry& e : live) items.push_back({e.oam, &e, e.x, e.y, true});
    for (const Entry& e : names) items.push_back({e.oam, &e, e.x, e.y, true});
    // Lower entries in front, as the hardware shows them (a pose's own order
    // kept: later sprites behind).
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.order < b.order; });
    for (std::size_t k = items.size(); k-- > 0;) draw(*items[k].e, items[k].x, items[k].y, items[k].margin_only);
}
void CreditsView::render_staff(const ViewMemory& m) {
    fill_margins_ = true;
    const unsigned dispcnt = m.io16(0);
    fill_margins((fade_targets_ & 0x20) ? fade(backdrop_, fade_mode_, fade_evy_) : backdrop_);
    if (!(dispcnt & 0x0100) || (dispcnt & 0x80)) return;
    // BG0 is shown outside the windows too (WINOUT bit 0) for its rows to go on
    if ((dispcnt & 0xE000) && !(m.io16(0x4A) & 1)) return;
    const unsigned cnt = m.io16(0x08);
    if (cnt & 0x80) return;   // 4bpp only
    const unsigned size = cnt >> 14;
    const int mw = (size & 1) ? 512 : 256, mh = (size & 2) ? 512 : 256;
    const std::uint32_t screen = ((cnt >> 8) & 31u) * 0x800u, chars = ((cnt >> 2) & 3u) * 0x4000u;
    const int hofs = int(m.io16(0x10) & 0x1FF), vofs = int(m.io16(0x12) & 0x1FF);
    const bool bg_fade = (fade_targets_ & 0x01) != 0;
    for (int y = 0; y < height_; ++y) {
        if (y >= top_ && y < top_ + 160) continue;
        const int ny = y - top_;
        const int my = ((ny + vofs) % mh + mh) % mh;
        for (int nx = 0; nx < 240; ++nx) {
            const int mx = ((nx + hofs) % mw + mw) % mw;
            const int block = (mx / 256) + (my / 256) * (mw / 256);
            const std::uint32_t at = screen + std::uint32_t(block) * 0x800u + std::uint32_t(((my % 256) / 8) * 32 + (mx % 256) / 8) * 2u;
            if (at + 2 > 0x10000) continue;
            const unsigned ent = m.vram[at] | (m.vram[at + 1] << 8);
            int px = mx & 7, py = my & 7;
            if (ent & 0x400) px = 7 - px;
            if (ent & 0x800) py = 7 - py;
            const std::uint32_t toff = chars + (ent & 0x3FF) * 32u + std::uint32_t(py * 4 + px / 2);
            if (toff >= 0x10000) continue;
            const unsigned b = m.vram[toff];
            const unsigned ci = (px & 1) ? (b >> 4) : (b & 15);
            if (!ci) continue;
            const unsigned pb = ent >> 12;
            const std::uint16_t c = std::uint16_t(m.pal[(pb * 16 + ci) * 2] | (m.pal[(pb * 16 + ci) * 2 + 1] << 8));
            put(left_ + nx, y, bg_fade ? fade(c, fade_mode_, fade_evy_) : c);
        }
    }
}

void CreditsView::paint(std::uint8_t* rgb, std::size_t stride, int width, int height, int left, int top) const {
    if (phase_ == Phase::None || phase_ == Phase::Fim || width != width_ || height != height_ || left != left_ || top != top_ ||
        layer_.size() != std::size_t(width) * std::size_t(height) || left < 0 || top < 0 || left + 240 > width ||
        top + 160 > height)
        return;
    // A native picture of one colour (a fade to or from white or black) gives
    // the margins that colour: what the screen shows all over.
    {
        const std::uint8_t* c0 = rgb + std::size_t(top) * stride + std::size_t(left) * 3;
        bool uniform = true;
        for (int y = 0; y < 160 && uniform; ++y) {
            const std::uint8_t* r = rgb + std::size_t(top + y) * stride + std::size_t(left) * 3;
            for (int x = 0; x < 240; ++x)
                if (r[x * 3] != c0[0] || r[x * 3 + 1] != c0[1] || r[x * 3 + 2] != c0[2]) { uniform = false; break; }
        }
        if (uniform) {
            const std::uint8_t c[3] = {c0[0], c0[1], c0[2]};
            for (int y = 0; y < height; ++y) {
                std::uint8_t* row = rgb + std::size_t(y) * stride;
                const std::uint16_t* src = layer_.data() + std::size_t(y) * std::size_t(width);
                for (int x = 0; x < width; ++x) {
                    if (x >= left && x < left + 240 && y >= top && y < top + 160) continue;
                    const std::uint16_t lc = src[x];
                    if ((lc & 0x8000) && lc != fill_) {
                        // its own content (a rising name, BG0 text): kept
                        const unsigned r = lc & 31, g = (lc >> 5) & 31, b = (lc >> 10) & 31;
                        row[x * 3] = std::uint8_t((r << 3) | (r >> 2));
                        row[x * 3 + 1] = std::uint8_t((g << 3) | (g >> 2));
                        row[x * 3 + 2] = std::uint8_t((b << 3) | (b >> 2));
                        continue;
                    }
                    row[x * 3] = c[0]; row[x * 3 + 1] = c[1]; row[x * 3 + 2] = c[2];
                }
            }
            return;
        }
    }
    for (int y = 0; y < height; ++y) {
        std::uint8_t* row = rgb + std::size_t(y) * stride;
        const std::uint16_t* src = layer_.data() + std::size_t(y) * std::size_t(width);
        for (int x = 0; x < width; ++x) {
            const std::uint16_t c = src[x];
            if (!(c & 0x8000)) continue;
            const unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
            row[x * 3 + 0] = std::uint8_t((r << 3) | (r >> 2));
            row[x * 3 + 1] = std::uint8_t((g << 3) | (g >> 2));
            row[x * 3 + 2] = std::uint8_t((b << 3) | (b >> 2));
        }
    }
}

}  // namespace mother3
