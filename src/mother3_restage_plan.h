// (round 29, slot 3) Re-staging walk planner.
//
// The game puts a group of actors from wherever they stand to fixed spots in
// one frame (room 429: the party's follow line -> the scene's formation). The
// follow line depends on how the player walked in (from below, from a side,
// running, after turning back...), so the walks are planned at the put from
// the spots the actors really left. Each walker may wait at its spot first,
// then walks at v16/16 px a frame per axis in 8 directions (the field walk's
// clamp step, which the object view replays) and never stops on the way.
//
// Prioritised space-time A*: members are planned one after another (every
// order is tried, the cheapest total wins); each one's way avoids the ways
// already planned. Positions lie on a kCell px grid anchored on the member's
// own spot (a diagonal or straight cell step = kCell*16/v16 frames); the last
// step is the exact move onto the put spot. Cost = frames until it stands on
// its spot (waits included) + kTurnCost per change of direction. Between two
// walkers, for every frame, the overlap beyond the formation's own overlap
// (the formation stands as close as the game puts it) of
//   * their footprints (the body's bottom kFoot rows, kGap px wider on every
//     side), and
//   * their whole bodies (level 0 only)
// may never grow: an overlap already there at the put (the follow line packs
// the party tight) only shrinks, then stays gone. No walker's feet enter the
// obstacle ellipse (the hatch) away from its own spot. Level 1 keeps only the
// feet apart; without a plan at all, every member walks its direct way at once
// (level 2).
//
// Header-only and standalone: (dev notes) builds it alone to
// check plans against the filmed entries.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <queue>
#include <unordered_map>
#include <vector>

namespace m3restage {

constexpr int kMaxMembers = 4;
constexpr int kMaxPoints = 12;     // waypoints after `from`, the last is `to`
constexpr int kHorizon = 480;      // frames simulated after the put
constexpr int kMaxWait = 200;      // frames a walker may wait at its spot
constexpr int kTurnCost = 60;     // (round 29 review: zigzags flipped the walk sprite)
constexpr int kWalkCost = 3;       // a frame walked costs this many frames waited (no detours to save a wait)
constexpr int kFoot = 12;
constexpr int kGap = 2;
constexpr int kCell = 4;           // grid (px)
constexpr int kMargin = 24;        // grid reaches this far outside the from/to box (px)
constexpr int kMaxExpand = 60000;  // A* expansions per member at most
constexpr int kClear = 64;         // frames in which an overlap the follow line had must be gone
constexpr int kBelow = 8;          // the grid reaches only this far below the lower of from/to (px):
                                   // others stand below the group (room 429: Fassad on the ladder)

struct Member {
    int fx16 = 0, fy16 = 0;        // feet before the put (world, 1/16 px)
    int tx = 0, ty = 0;            // feet after it (world px)
    int bx0 = -8, bx1 = 8, by0 = -24, by1 = 0;   // body box around the feet (px)
};

struct Obstacle {                  // ellipse the feet keep out of (world px)
    bool on = false;
    int cx = 0, cy = 0, rx = 1, ry = 1, half = 6;   // `half`: feet half-width tested
};

struct Walk {
    int delay = 0, points = 0;
    int pt[kMaxPoints][2] = {};    // world, 1/16 px
    int arrive = 0;                // frames after the put it stands on its spot
};

struct Result {
    bool ok = false;
    int level = 0;                 // 0 bodies apart, 1 feet apart only, 2 fallback (direct ways)
    int cost = 0;
    long long expanded = 0;        // A* expansions (cost of the search)
    std::array<Walk, kMaxMembers> walk{};
};

namespace detail {

// overlap area of two boxes (1/2 px) around feet a and b
inline int overlap(int ax, int ay, const int* A, int bx, int by, const int* B) {
    const int w = std::min(ax + A[1], bx + B[1]) - std::max(ax + A[0], bx + B[0]);
    const int h = std::min(ay + A[3], by + B[3]) - std::max(ay + A[2], by + B[2]);
    return (w > 0 && h > 0) ? w * h : 0;
}

// boxes in 1/2 px: footprint and body, kGap wider on the sides
inline void boxes(const Member& m, int* foot, int* body, int gap) {
    foot[0] = (m.bx0 - gap) * 2; foot[1] = (m.bx1 + gap) * 2; foot[2] = (m.by1 - kFoot - gap) * 2; foot[3] = (m.by1 + gap) * 2;
    body[0] = (m.bx0 - gap) * 2; body[1] = (m.bx1 + gap) * 2; body[2] = m.by0 * 2; body[3] = m.by1 * 2;
}

// feet per frame (1/16 px), frame t = after t frames of the plan (0 = at the put)
struct Track { std::vector<int> x, y; };

// a walk replayed the way the object view does: wait, then clamp steps through the points
inline Track replay(const Member& m, const Walk& w, int v16) {
    Track tr;
    tr.x.resize(kHorizon + 1); tr.y.resize(kHorizon + 1);
    int x = m.fx16, y = m.fy16, leg = 0;
    for (int t = 0; t <= kHorizon; ++t) {
        if (t > 0 && t > w.delay && leg < w.points) {
            x += std::clamp(w.pt[leg][0] - x, -v16, v16);
            y += std::clamp(w.pt[leg][1] - y, -v16, v16);
            while (leg < w.points && x == w.pt[leg][0] && y == w.pt[leg][1]) ++leg;
        }
        tr.x[std::size_t(t)] = x; tr.y[std::size_t(t)] = y;
    }
    return tr;
}

struct Ctx {
    const Member* mem = nullptr;
    int foot[kMaxMembers][4] = {}, body[kMaxMembers][4] = {};
    int form_foot[kMaxMembers][kMaxMembers] = {}, form_body[kMaxMembers][kMaxMembers] = {};
    const Obstacle* ob = nullptr;
    int v16 = 8;
    int low_ty = 0;                // the formation's lowest spot (px)
    bool bodies = true;
    // planned tracks
    std::array<const Track*, kMaxMembers> planned{};
    // excess of member a at (x16, y16) on frame t against planned b
    int excess(int a, int b, int x16, int y16, int t, bool body_box) const {
        const Track& tb = *planned[std::size_t(b)];
        const int* A = body_box ? body[a] : foot[a];
        const int* B = body_box ? body[b] : foot[b];
        const int form = body_box ? form_body[a][b] : form_foot[a][b];
        return overlap(x16 >> 3, y16 >> 3, A, tb.x[std::size_t(t)] >> 3, tb.y[std::size_t(t)] >> 3, B) - form;
    }
    // the clamp walk from (x0,y0) at frame t0 toward (tgx16,tgy16) for n frames
    // is allowed: no excess grows on any frame, the feet keep out of the obstacle
    bool move_ok(int a, int x0, int y0, int t0, int n, int tgx16, int tgy16) const {
        int x = x0, y = y0;
        for (int k = 1; k <= n; ++k) {
            const int px = x, py = y;
            x += std::clamp(tgx16 - x, -v16, v16);
            y += std::clamp(tgy16 - y, -v16, v16);
            const int t = t0 + k;
            if (t > kHorizon) return false;
            for (int b = 0; b < kMaxMembers; ++b) {
                if (!planned[std::size_t(b)]) continue;
                for (int bb = 0; bb < (bodies ? 2 : 1); ++bb) {
                    const int now = excess(a, b, x, y, t, bb == 1);
                    if (now <= 0) continue;
                    const int before = excess(a, b, px, py, t - 1, bb == 1);
                    if (now > before) return false;
                    // (an overlap of the follow line must also be gone soon:
                    // never above its start value scaled down to 0 over
                    // kClear frames, so two walkers never go along merged)
                    if (t >= kClear) return false;
                    const int start = excess(a, b, mem[a].fx16, mem[a].fy16, 0, bb == 1);
                    if (now * kClear > start * (kClear - t)) return false;
                }
            }
            if (ob && ob->on) {
                const int fx = mem[a].fx16 >> 4, fy = mem[a].fy16 >> 4;
                const int hx = x >> 4, hy = y >> 4;
                if (std::abs(hx - fx) > ob->half || std::abs(hy - fy) > ob->half) {
                    for (int k2 = -1; k2 <= 1; ++k2) {
                        const double ex = (hx + k2 * ob->half - ob->cx) / double(ob->rx), ey = (hy - ob->cy) / double(ob->ry);
                        if (ex * ex + ey * ey < 1.0) return false;
                    }
                }
            }
        }
        return true;
    }
};

constexpr int kDX[9] = {0, 1, 1, 0, -1, -1, -1, 0, 1};
constexpr int kDY[9] = {0, 0, 1, 1, 1, 0, -1, -1, -1};

// A* for member a against the planned tracks; fills w. False without a way.
inline bool astar(const Ctx& c, int a, Walk& w, int& cost, long long& expanded) {
    const Member& m = c.mem[a];
    const int v16 = c.v16, step = kCell * 16 / v16;   // frames per cell step
    const int sx = m.fx16 >> 4, sy = m.fy16 >> 4;
    const int gx0 = std::min(sx, m.tx) - kMargin, gx1 = std::max(sx, m.tx) + kMargin;
    // (never below the formation's lowest spot + kBelow, unless it starts lower)
    const int gy0 = std::min(sy, m.ty) - kMargin, gy1 = std::max(sy, c.low_ty + kBelow);
    // grid: cell (i, j) = from + (i, j) * kCell, i in [i0, i1]
    const int i0 = -((sx - gx0) / kCell), i1 = (gx1 - sx) / kCell;
    const int j0 = -((sy - gy0) / kCell), j1 = (gy1 - sy) / kCell;
    const int W = i1 - i0 + 1, H = j1 - j0 + 1, TS = kHorizon / step + 1;
    const int tgx16 = m.tx * 16, tgy16 = m.ty * 16;
    auto key = [&](int i, int j, int d, int ts) { return ((std::int64_t(ts) * H + (j - j0)) * W + (i - i0)) * 9 + d; };
    struct Node { int f, g, i, j, d, ts; };
    auto cmp = [](const Node& p, const Node& q) { return p.f > q.f || (p.f == q.f && p.g < q.g); };
    std::priority_queue<Node, std::vector<Node>, decltype(cmp)> open(cmp);
    const std::size_t states = std::size_t(TS) * std::size_t(H) * std::size_t(W) * 9u;
    std::vector<std::int32_t> parent(states, -1);   // key -> parent key
    std::vector<std::int32_t> best(states, 1 << 30);
    auto heur = [&](int i, int j) {
        const int x16 = m.fx16 + i * kCell * 16, y16 = m.fy16 + j * kCell * 16;
        return kWalkCost * ((std::max(std::abs(tgx16 - x16), std::abs(tgy16 - y16)) + v16 - 1) / v16);
    };
    open.push({heur(0, 0), 0, 0, 0, 0, 0});
    best[std::size_t(key(0, 0, 0, 0))] = 0;
    std::int64_t goal = -1;
    int goal_cost = 1 << 30, goal_frames = 0, goal_dir = 0;
    int n = 0;
    while (!open.empty() && n < kMaxExpand) {
        const Node nd = open.top();
        open.pop();
        if (nd.f >= goal_cost) break;
        const std::int64_t k = key(nd.i, nd.j, nd.d, nd.ts);
        if (best[std::size_t(k)] < nd.g) continue;
        ++n;
        const int t = nd.ts * step;
        const int x16 = m.fx16 + nd.i * kCell * 16, y16 = m.fy16 + nd.j * kCell * 16;
        // finish: the exact move onto the spot (within one cell), then standing to the horizon
        const int ddx = tgx16 - x16, ddy = tgy16 - y16;
        if (std::abs(ddx) <= kCell * 16 && std::abs(ddy) <= kCell * 16) {
            const int fr = (std::max(std::abs(ddx), std::abs(ddy)) + v16 - 1) / v16;
            const int fdx = (ddx > 0) - (ddx < 0), fdy = (ddy > 0) - (ddy < 0);
            int fdir = 0;
            for (int d = 1; d < 9; ++d) if (kDX[d] == fdx && kDY[d] == fdy) fdir = d;
            const int turn = (fr > 0 && nd.d != 0 && fdir != nd.d) ? kTurnCost : 0;
            const int g = nd.g + kWalkCost * fr + turn;
            if (g < goal_cost && t + fr <= kHorizon &&
                c.move_ok(a, x16, y16, t, fr, tgx16, tgy16) &&
                c.move_ok(a, tgx16, tgy16, t + fr, kHorizon - (t + fr), tgx16, tgy16)) {
                goal = k; goal_cost = g; goal_frames = t + fr; goal_dir = fdir;
            }
        }
        if (nd.ts + 1 >= TS) continue;
        for (int d = 0; d < 9; ++d) {
            if (d == 0 && nd.d != 0) continue;            // waits only before setting off
            if (d == 0 && t + step > kMaxWait) continue;
            const int ni = nd.i + kDX[d], nj = nd.j + kDY[d];
            if (ni < i0 || ni > i1 || nj < j0 || nj > j1) continue;
            const int turn = (nd.d != 0 && d != nd.d) ? kTurnCost : 0;
            const int g = nd.g + (d == 0 ? step : kWalkCost * step) + turn;
            const std::int64_t nk = key(ni, nj, d, nd.ts + 1);
            if (best[std::size_t(nk)] <= g) continue;
            const int nx16 = x16 + kDX[d] * kCell * 16, ny16 = y16 + kDY[d] * kCell * 16;
            if (!c.move_ok(a, x16, y16, t, step, nx16, ny16)) continue;
            best[std::size_t(nk)] = g;
            parent[std::size_t(nk)] = std::int32_t(k);
            open.push({g + heur(ni, nj), g, ni, nj, d, nd.ts + 1});
        }
    }
    expanded += n;
    if (goal < 0) return false;
    // walk back: cells and directions
    std::vector<std::int64_t> path;
    for (std::int64_t k = goal; k >= 0; k = parent[std::size_t(k)]) path.push_back(k);
    std::reverse(path.begin(), path.end());
    auto unkey = [&](std::int64_t k, int& i, int& j, int& d) {
        d = int(k % 9); k /= 9;
        i = int(k % W) + i0; k /= W;
        j = int(k % H) + j0;
    };
    w = Walk{};
    int waits = 0, last_d = -1;
    std::vector<std::array<int, 3>> cells;   // i, j, d of each step
    for (std::size_t s = 1; s < path.size(); ++s) {
        int i, j, d;
        unkey(path[s], i, j, d);
        if (d == 0) { waits += step; continue; }
        cells.push_back({i, j, d});
    }
    w.delay = waits;
    // waypoints: the cell where the direction changes, then the spot
    std::vector<std::array<int, 2>> pts;
    for (std::size_t s = 0; s < cells.size(); ++s) {
        const bool last = s + 1 == cells.size();
        if (last || cells[s + 1][2] != cells[s][2])
            pts.push_back({m.fx16 + cells[s][0] * kCell * 16, m.fy16 + cells[s][1] * kCell * 16});
        last_d = cells[s][2];
    }
    (void)last_d; (void)goal_dir;
    if (pts.empty() || pts.back()[0] != tgx16 || pts.back()[1] != tgy16) pts.push_back({tgx16, tgy16});
    if (int(pts.size()) > kMaxPoints) return false;
    w.points = int(pts.size());
    for (int s = 0; s < w.points; ++s) { w.pt[s][0] = pts[std::size_t(s)][0]; w.pt[s][1] = pts[std::size_t(s)][1]; }
    w.arrive = goal_frames;
    cost = goal_cost;
    return true;
}

}  // namespace detail

inline Result plan(const Member* mem, int n, int v16, const Obstacle& ob) {
    using namespace detail;
    Result res;
    n = std::clamp(n, 0, kMaxMembers);
    if (n == 0) { res.ok = true; return res; }
    Ctx c;
    c.mem = mem; c.ob = &ob; c.v16 = v16;
    for (int a = 0; a < n; ++a) c.low_ty = std::max(c.low_ty, mem[a].ty);
    for (int level = 0; level < 3 && !res.ok; ++level) {
        // level 0: feet kGap px apart and the drawn bodies apart too (a dog
        // passing behind Duster's head reads as a bump); level 1: feet kGap
        // px apart; level 2: feet only not overlapping.
        c.bodies = level == 0;
        for (int a = 0; a < n; ++a) boxes(mem[a], c.foot[a], c.body[a], level < 2 ? kGap : 0);
        // (bodies: the exact boxes, no gap)
        for (int a = 0; a < n; ++a) { c.body[a][0] += kGap * 2; c.body[a][1] -= kGap * 2; }
        for (int a = 0; a < n; ++a)
            for (int b = 0; b < n; ++b)
                if (a != b) {
                    c.form_foot[a][b] = overlap(mem[a].tx * 2, mem[a].ty * 2, c.foot[a], mem[b].tx * 2, mem[b].ty * 2, c.foot[b]);
                    c.form_body[a][b] = overlap(mem[a].tx * 2, mem[a].ty * 2, c.body[a], mem[b].tx * 2, mem[b].ty * 2, c.body[b]);
                }
        std::array<int, kMaxMembers> order{};
        for (int i = 0; i < n; ++i) order[std::size_t(i)] = i;
        int best_cost = 1 << 30;
        std::array<Walk, kMaxMembers> best_walk{};
        do {
            std::array<Track, kMaxMembers> tracks;
            std::array<Walk, kMaxMembers> walks{};
            c.planned.fill(nullptr);
            int total = 0;
            bool ok = true;
            for (int k = 0; k < n && ok; ++k) {
                const int a = order[std::size_t(k)];
                int cst = 0;
                ok = astar(c, a, walks[std::size_t(a)], cst, res.expanded);
                if (!ok) break;
                total += cst;
                if (total >= best_cost) { ok = false; break; }
                tracks[std::size_t(a)] = replay(mem[a], walks[std::size_t(a)], v16);
                c.planned[std::size_t(a)] = &tracks[std::size_t(a)];
            }
            if (ok && total < best_cost) { best_cost = total; best_walk = walks; }
        } while (std::next_permutation(order.begin(), order.begin() + n));
        if (best_cost < (1 << 30)) {
            res.ok = true; res.level = level; res.cost = best_cost; res.walk = best_walk;
        }
    }
    if (!res.ok) {
        res.ok = true; res.level = 3;
        for (int a = 0; a < n; ++a) {
            Walk& w = res.walk[std::size_t(a)];
            w.points = 1; w.pt[0][0] = mem[a].tx * 16; w.pt[0][1] = mem[a].ty * 16;
        }
    }
    return res;
}

}  // namespace m3restage
