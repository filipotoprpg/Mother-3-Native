// Fast row composition (round 41), included by gba_ppu.cpp inside its anonymous
// namespace, right after HudLineCtx.
//
// The same row as the per-pixel code of render_scanline_ref (BG mode 0), eight
// pixels at a time with SSE2 (part of every x86-64, no newer instruction set
// needed): the two best candidates of each column are kept as separate key /
// colour / attribute arrays, a tile row or sprite row is inserted with one
// masked compare, and the blends and the RGB888 output are made on whole
// groups. The per-pixel code stays the reference:
//   GBARECOMP_COMPOSE=ref    per-pixel code only
//   GBARECOMP_COMPOSE=check  both, every difference reported
#if defined(__SSE2__)

// Candidate rows: 16 lanes of padding on both sides, so an 8-pixel group may
// start left of column 0 or end right of the last one (masked out there).
struct CandPtrs { uint16_t *k1, *c1, *m1, *k2, *c2, *m2; };
struct CandRows {
    static constexpr int kPad = 16, kLen = static_cast<int>(GbaPpu::kMaxRenderWidth) + 2 * kPad;
    alignas(16) uint16_t a[6][kLen];
    CandPtrs ptrs() { return {a[0] + kPad, a[1] + kPad, a[2] + kPad, a[3] + kPad, a[4] + kPad, a[5] + kPad}; }
};
inline __m128i load8(const uint16_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
inline void store8(uint16_t* p, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v); }
inline __m128i select8(__m128i mask, __m128i a, __m128i b) {   // mask ? a : b
    return _mm_or_si128(_mm_and_si128(mask, a), _mm_andnot_si128(mask, b));
}
// Lanes [a, b).
inline __m128i lane_range(unsigned a, unsigned b) {
    alignas(16) static const uint16_t from[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
    alignas(16) static const uint16_t to[16] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0, 0, 0, 0, 0, 0, 0, 0};
    return _mm_and_si128(load8(from + 8 - a), load8(to + 8 - b));
}
// The per-pixel submit(): a lower key goes to the front, the old front behind it.
inline void insert8(const CandPtrs& p, int x, __m128i mask, __m128i key, __m128i color, __m128i meta) {
    const __m128i k1 = load8(p.k1 + x), k2 = load8(p.k2 + x);
    const __m128i lt1 = _mm_and_si128(mask, _mm_cmplt_epi16(key, k1));
    const __m128i lt2 = _mm_andnot_si128(lt1, _mm_and_si128(mask, _mm_cmplt_epi16(key, k2)));
    const __m128i c1 = load8(p.c1 + x), m1 = load8(p.m1 + x);
    store8(p.k2 + x, select8(lt1, k1, select8(lt2, key, k2)));
    store8(p.c2 + x, select8(lt1, c1, select8(lt2, color, load8(p.c2 + x))));
    store8(p.m2 + x, select8(lt1, m1, select8(lt2, meta, load8(p.m2 + x))));
    store8(p.k1 + x, select8(lt1, key, k1));
    store8(p.c1 + x, select8(lt1, color, c1));
    store8(p.m1 + x, select8(lt1, meta, m1));
}
inline void insert1(const CandPtrs& p, int x, int key, uint16_t color, uint16_t meta) {
    if (key < p.k1[x]) {
        p.k2[x] = p.k1[x]; p.c2[x] = p.c1[x]; p.m2[x] = p.m1[x];
        p.k1[x] = static_cast<uint16_t>(key); p.c1[x] = color; p.m1[x] = meta;
    } else if (key < p.k2[x]) {
        p.k2[x] = static_cast<uint16_t>(key); p.c2[x] = color; p.m2[x] = meta;
    }
}
// The 8 nibbles of a 4bpp tile row as lanes, leftmost pixel in lane 0.
inline __m128i nibbles8(uint32_t w) {
    const __m128i v = _mm_cvtsi32_si128(static_cast<int>(w)), low = _mm_set1_epi8(0x0F);
    const __m128i n = _mm_unpacklo_epi8(_mm_and_si128(v, low), _mm_and_si128(_mm_srli_epi16(v, 4), low));
    return _mm_unpacklo_epi8(n, _mm_setzero_si128());
}
inline uint32_t mirror4(uint32_t w) {
    w = __builtin_bswap32(w);
    return ((w >> 4) & 0x0F0F0F0Fu) | ((w & 0x0F0F0F0Fu) << 4);
}
inline __m128i colors4(const uint8_t* pal, uint32_t w) {
    const auto c = [&](unsigned i) { return static_cast<short>(load_u16_le(pal + ((w >> (4u * i)) & 0x0Fu) * 2u)); };
    return _mm_setr_epi16(c(0), c(1), c(2), c(3), c(4), c(5), c(6), c(7));
}
inline __m128i colors8(const uint8_t* pal, uint64_t w) {
    const auto c = [&](unsigned i) { return static_cast<short>(load_u16_le(pal + ((w >> (8u * i)) & 0xFFu) * 2u)); };
    return _mm_setr_epi16(c(0), c(1), c(2), c(3), c(4), c(5), c(6), c(7));
}
// blend_alpha_gba555 / brighten_gba555 / darken_gba555, eight at a time.
struct Rgb8 { __m128i r, g6, b; };
inline Rgb8 split8(__m128i c) {
    const __m128i m31 = _mm_set1_epi16(31);
    return {_mm_and_si128(c, m31),
            _mm_or_si128(_mm_and_si128(_mm_srli_epi16(c, 4), _mm_set1_epi16(62)), _mm_srli_epi16(c, 15)),
            _mm_and_si128(_mm_srli_epi16(c, 10), m31)};
}
inline __m128i join8(__m128i r, __m128i g6, __m128i b) {
    return _mm_or_si128(_mm_or_si128(_mm_slli_epi16(b, 10), _mm_slli_epi16(_mm_srli_epi16(g6, 1), 5)), r);
}
inline __m128i blend8(__m128i top, __m128i bottom, uint32_t eva, uint32_t evb) {
    const __m128i a = _mm_set1_epi16(static_cast<short>(eva)), b = _mm_set1_epi16(static_cast<short>(evb)), k8 = _mm_set1_epi16(8);
    const Rgb8 t = split8(top), u = split8(bottom);
    const auto mix = [&](__m128i x, __m128i y, int top_value) {
        const __m128i s = _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(x, a), _mm_mullo_epi16(y, b)), k8);
        return _mm_min_epi16(_mm_srli_epi16(s, 4), _mm_set1_epi16(static_cast<short>(top_value)));
    };
    return join8(mix(t.r, u.r, 31), mix(t.g6, u.g6, 63), mix(t.b, u.b, 31));
}
inline __m128i brighten8(__m128i c, uint32_t evy) {
    const __m128i e = _mm_set1_epi16(static_cast<short>(evy)), k8 = _mm_set1_epi16(8);
    const Rgb8 t = split8(c);
    const auto up = [&](__m128i x, int top_value) {
        const __m128i d = _mm_sub_epi16(_mm_set1_epi16(static_cast<short>(top_value)), x);
        return _mm_add_epi16(x, _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(d, e), k8), 4));
    };
    return join8(up(t.r, 31), up(t.g6, 63), up(t.b, 31));
}
inline __m128i darken8(__m128i c, uint32_t evy) {
    const __m128i e = _mm_set1_epi16(static_cast<short>(evy)), k7 = _mm_set1_epi16(7);
    const Rgb8 t = split8(c);
    const auto down = [&](__m128i x) {
        return _mm_sub_epi16(x, _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(x, e), k7), 4));
    };
    return join8(down(t.r), down(t.g6), down(t.b));
}
// to_rgb888 of min(8, n) colours.
inline void write_rgb8(__m128i c, uint8_t* out, int n) {
    const __m128i m31 = _mm_set1_epi16(31);
    const auto widen = [](__m128i v) { return _mm_or_si128(_mm_slli_epi16(v, 3), _mm_srli_epi16(v, 2)); };
    const __m128i r = widen(_mm_and_si128(c, m31)), g = widen(_mm_and_si128(_mm_srli_epi16(c, 5), m31)),
                  b = widen(_mm_and_si128(_mm_srli_epi16(c, 10), m31));
    const __m128i rg = _mm_or_si128(r, _mm_slli_epi16(g, 8));
    // four 0x00BBGGRR pixels -> 12 bytes
    const auto pack = [](__m128i p) {
        const __m128i q = _mm_or_si128(_mm_and_si128(p, _mm_set1_epi64x(0x0000000000FFFFFFll)),
                                       _mm_srli_epi64(_mm_and_si128(p, _mm_set1_epi64x(0x00FFFFFF00000000ll)), 8));
        return _mm_or_si128(_mm_and_si128(q, _mm_set_epi64x(0, -1)), _mm_srli_si128(_mm_and_si128(q, _mm_set_epi64x(-1, 0)), 2));
    };
    const __m128i p0 = pack(_mm_unpacklo_epi16(rg, b)), p1 = pack(_mm_unpackhi_epi16(rg, b));
    const __m128i first = _mm_or_si128(p0, _mm_slli_si128(p1, 12)), last = _mm_srli_si128(p1, 4);
    if (n >= 8) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out), first);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 16), last);
        return;
    }
    uint8_t tmp[32];
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tmp), first);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tmp + 16), last);
    std::memcpy(out, tmp, static_cast<std::size_t>(n) * 3u);
}

// The OAM entries of one picture that can show a pixel, decoded once (entry 127
// first, the per-pixel code's order) instead of 128 per row. Kept only while
// consecutive rows are composed from the same OAM bytes; a row that is not the
// next one (a new picture, a second pass) starts over, so every answer of the
// game's placement hooks is at most one picture old, as with hardware OAM.
struct ObjDecoded {
    uint16_t a0, a1, a2;
    int16_t idx, sy, box_w, box_h, sw, sh, key;
    bool x_done, anchored, affine, color256, hflip, vflip, semi;
    uint16_t tile, bank;
    int sx;
    int32_t pa, pb, pc, pd;
    void resolve_x() {
        x_done = true;
        const int raw_sx = a1 & 0x1FF;
        sx = raw_sx;
        int provided_sx = sx;
        const int placed = g_ws_obj_attr_x_provider ? g_ws_obj_attr_x_provider(idx, a0, a1, a2, &provided_sx) : 0;
        if (placed) {
            sx = provided_sx;
            anchored = placed == kWsObjOutputAnchored;
        } else if (g_ws_obj_x_provider && g_ws_obj_x_provider(raw_sx, &provided_sx)) {
            sx = provided_sx;
        } else if (sx & 0x100) {
            sx -= 0x200;
        }
    }
};
struct ObjDecodeCache {
    int n = 0;
    bool any_semi = false;
    int next_y = -1;
    ObjDecoded e[128];
    alignas(16) uint8_t oam[1024];
};
ObjDecodeCache& obj_decode_cache(const uint8_t* oam, int y) {
    static ObjDecodeCache c;   // (rows are composed on one thread)
    const bool same = y == c.next_y && std::memcmp(c.oam, oam, sizeof c.oam) == 0;
    c.next_y = y + 1;
    if (same) return c;
    std::memcpy(c.oam, oam, sizeof c.oam);
    c.n = 0;
    c.any_semi = false;
    for (int idx = 127; idx >= 0; --idx) {
        const uint8_t* entry = c.oam + idx * 8;
        const uint16_t a0 = load_u16_le(entry), a1 = load_u16_le(entry + 2), a2 = load_u16_le(entry + 4);
        const bool affine = (a0 & 0x0100u) != 0, twice = (a0 & 0x0200u) != 0;
        if (!affine && twice) continue;
        const unsigned mode = (a0 >> 10) & 3u, shape = (a0 >> 14) & 3u;
        if (mode >= 2u || shape >= 3u) continue;
        const unsigned size = (a1 >> 14) & 3u;
        ObjDecoded& o = c.e[c.n++];
        o.a0 = a0; o.a1 = a1; o.a2 = a2;
        o.idx = static_cast<int16_t>(idx);
        o.sw = static_cast<int16_t>(kSpriteWH[shape][size][0]);
        o.sh = static_cast<int16_t>(kSpriteWH[shape][size][1]);
        o.box_w = static_cast<int16_t>(affine && twice ? o.sw * 2 : o.sw);
        o.box_h = static_cast<int16_t>(affine && twice ? o.sh * 2 : o.sh);
        int sy = a0 & 0xFF;
        if (sy >= 160) sy -= 256;
        if (g_ws_obj_attr_y_provider) {
            int placed_y = sy;
            if (g_ws_obj_attr_y_provider(idx, a0, a1, a2, &placed_y)) sy = placed_y;
        }
        o.sy = static_cast<int16_t>(std::clamp(sy, -0x4000, 0x4000));
        o.x_done = o.anchored = false;
        o.sx = 0;
        o.affine = affine;
        o.color256 = (a0 & 0x2000u) != 0;
        o.semi = mode == 1u;
        c.any_semi |= o.semi;
        o.hflip = !affine && (a1 & 0x1000u) != 0;
        o.vflip = !affine && (a1 & 0x2000u) != 0;
        o.tile = a2 & 0x3FFu;
        o.bank = (a2 >> 12) & 0xFu;
        const int priority = (a2 >> 10) & 3;
        int key = priority * 256 + idx;
        if (g_ws_obj_order_provider) {
            const int ord = g_ws_obj_order_provider(idx);
            if (ord >= 0 && ord < 128) key = priority * 256 + ord;
            else if (ord >= 0x100 && ord < 0x500) key = ((ord >> 8) - 1) * 256 + (ord & 127);
        }
        o.key = static_cast<int16_t>(key);
        if (affine) {
            const uint8_t* ag = c.oam + ((a1 >> 9) & 0x1Fu) * 0x20u;
            o.pa = static_cast<int16_t>(load_u16_le(ag + 0x06));
            o.pb = static_cast<int16_t>(load_u16_le(ag + 0x0E));
            o.pc = static_cast<int16_t>(load_u16_le(ag + 0x16));
            o.pd = static_cast<int16_t>(load_u16_le(ag + 0x1E));
        } else {
            o.pa = o.pb = o.pc = o.pd = 0;
        }
    }
    return c;
}

// What render_scanline_ref has worked out for the row before its first pixel.
struct FastRow {
    uint8_t* row;
    int y;
    uint16_t dispcnt;
    const uint8_t *io, *vram, *oam, *pal;
    uint32_t out_w, ox;
    const HudLineCtx* hud;
    bool capture, native_row, any_window;
    bool margins_follow_control, black_margins;
    unsigned hud_bg_mask;
    const uint8_t* hud_obj;
    const uint8_t* window_controls;   // 16 readable bytes on both sides
    int uniform_ctl;                  // the one window control of the whole row, or -1
    const WsLineOverride* line_override;   // null: none
};

// at_xy(hx, y): the window control of a native pixel (render_scanline_ref's
// window_control_at_xy), asked for remapped BG samples.
template <class ControlAtXy>
void compose_row_fast(const FastRow& in, ControlAtXy&& at_xy) {
    constexpr uint32_t kVanW = GbaPpu::kScreenWidth;
    uint8_t* const row = in.row;
    const int y = in.y;
    const uint16_t dispcnt = in.dispcnt;
    const uint8_t *const io = in.io, *const vram = in.vram, *const oam = in.oam, *const pal = in.pal;
    const uint32_t out_w = in.out_w, ox = in.ox;
    const HudLineCtx* const hud = in.hud;
    const bool capture = in.capture, native_row = in.native_row, any_window = in.any_window;
    const bool margins_follow_control = in.margins_follow_control;
    const unsigned hud_bg_mask = in.hud_bg_mask;
    const uint8_t* const hud_obj = in.hud_obj;
    const int uniform_ctl = in.uniform_ctl;
    const bool line_override_on = in.line_override != nullptr;
    static const WsLineOverride kNoOverride{};
    const WsLineOverride& line_override = in.line_override ? *in.line_override : kNoOverride;
    const uint16_t bldcnt = static_cast<uint16_t>(io[0x50] | (io[0x51] << 8));
    const uint16_t bldalpha = static_cast<uint16_t>(io[0x52] | (io[0x53] << 8));
    const uint32_t first_targets = bldcnt & 0x3Fu, second_targets = (bldcnt >> 8) & 0x3Fu, effect = (bldcnt >> 6) & 3u;
    bool hud_line_pixels = false;
    uint8_t hud_line_flags = 0;
    constexpr uint16_t kT1 = 8, kT2 = 16, kValid = 32, kHud = 64;
    constexpr int kEmptyKey = 0x7FFF, kBackKey = 0x7000;
    const int W = static_cast<int>(out_w), OX = static_cast<int>(ox);
    CandRows top_s, world_s, hobj_s, hbg_s;
    const CandPtrs top = top_s.ptrs(), world = world_s.ptrs(), hobj = hobj_s.ptrs(), hbg = hbg_s.ptrs();
    const __m128i zero = _mm_setzero_si128();
    const uint8_t* const wc = in.window_controls;
    const uint16_t backdrop_color = load_u16_le(&pal[0]);
    {
        const uint16_t base = static_cast<uint16_t>(5u | kValid | ((second_targets & 0x20u) ? kT2 : 0u));
        const bool first = (first_targets & 0x20u) != 0;
        const __m128i vk = _mm_set1_epi16(static_cast<short>(kBackKey)), vk2 = _mm_set1_epi16(static_cast<short>(kEmptyKey));
        const __m128i vc = _mm_set1_epi16(static_cast<short>(backdrop_color)), vm2 = _mm_set1_epi16(5);
        const bool t1all = first && uniform_ctl >= 0 && (uniform_ctl & 0x20);
        const __m128i vm = _mm_set1_epi16(static_cast<short>(t1all ? (base | kT1) : base));
        for (int x = 0; x < W; x += 8) {
            __m128i m = vm;
            if (first && uniform_ctl < 0) {
                const __m128i c = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(wc + x)), zero);
                m = _mm_or_si128(m, _mm_srli_epi16(_mm_and_si128(c, _mm_set1_epi16(0x20)), 2));   // 0x20 -> kT1
            }
            store8(top.k1 + x, vk); store8(top.c1 + x, vc); store8(top.m1 + x, m);
            store8(top.k2 + x, vk2); store8(top.c2 + x, zero); store8(top.m2 + x, vm2);
            if (capture) {
                store8(world.k1 + x, vk); store8(world.c1 + x, vc); store8(world.m1 + x, m);
                store8(world.k2 + x, vk2); store8(world.c2 + x, zero); store8(world.m2 + x, vm2);
            }
        }
    }
    const bool track_under = capture && hud->under_flags && hud->under_obj && hud->under_obj_color &&
                             hud->under_bg_color && (hud->uncover_bg & kWsUncoverHudUnderHud);
    if (track_under) {
        std::memset(hud->under_flags, 0, kVanW);
        const __m128i vk2 = _mm_set1_epi16(static_cast<short>(kEmptyKey));
        for (int x = 0; x < W; x += 8)
            for (const CandPtrs* p : {&hobj, &hbg}) {
                store8(p->k1 + x, vk2); store8(p->c1 + x, zero); store8(p->m1 + x, zero);
                store8(p->k2 + x, vk2); store8(p->c2 + x, zero); store8(p->m2 + x, zero);
            }
    }
    ObjDecodeCache* const oc = native_row && (dispcnt & 0x1000u) ? &obj_decode_cache(oam, y) : nullptr;
    // The second candidate only matters under a first blend target (the BLDCNT
    // alpha effect or a semi-transparent OBJ) and for the HUD capture.
    const bool need2 = capture || (effect == 1u && first_targets != 0u) || (oc && oc->any_semi);
    // 8 candidates of one key at output columns x .. x+7 (mask: which).
    auto put8 = [&](int x, __m128i mask, __m128i colors, int key, __m128i meta, bool obj, bool hud_cand) {
        const __m128i vk = _mm_set1_epi16(static_cast<short>(key));
        insert8(top, x, mask, vk, colors, meta);
        if (capture) {
            if (!hud_cand) insert8(world, x, mask, vk, colors, meta);
            else if (track_under) insert8(obj ? hobj : hbg, x, mask, vk, colors, meta);
        }
    };
    auto put1 = [&](int x, uint16_t color, int key, uint16_t meta, bool obj, bool hud_cand) {
        insert1(top, x, key, color, meta);
        if (capture) {
            if (!hud_cand) insert1(world, x, key, color, meta);
            else if (track_under) insert1(obj ? hobj : hbg, x, key, color, meta);
        }
    };
    // A BG tile row (every OBJ and HUD layer is already in): only the lanes it
    // is not hidden in; the world under the HUD only where a HUD pixel is one
    // of the two best (it stays one of them, or no longer matters).
    auto bg8_mask = [&](int x, __m128i mask, int key, bool hud_cand, __m128i* world_mask) {
        const __m128i vk = _mm_set1_epi16(static_cast<short>(key));
        const __m128i seen = _mm_and_si128(mask, _mm_cmplt_epi16(vk, load8((need2 ? top.k2 : top.k1) + x)));
        *world_mask = _mm_setzero_si128();
        if (capture) {
            if (hud_cand) return track_under ? mask : seen;
            const __m128i h = _mm_and_si128(_mm_or_si128(load8(top.m1 + x), load8(top.m2 + x)), _mm_set1_epi16(kHud));
            *world_mask = _mm_andnot_si128(_mm_cmpeq_epi16(h, _mm_setzero_si128()),
                                           _mm_and_si128(mask, _mm_cmplt_epi16(vk, load8(world.k2 + x))));
        }
        return seen;
    };
    auto bg8 = [&](int x, __m128i mask, __m128i world_mask, __m128i colors, int key, __m128i meta, bool hud_cand) {
        const __m128i vk = _mm_set1_epi16(static_cast<short>(key));
        if (need2) {
            insert8(top, x, mask, vk, colors, meta);
        } else {   // (mask: in front of the best one)
            store8(top.k1 + x, select8(mask, vk, load8(top.k1 + x)));
            store8(top.c1 + x, select8(mask, colors, load8(top.c1 + x)));
            store8(top.m1 + x, select8(mask, meta, load8(top.m1 + x)));
        }
        if (!capture) return;
        if (hud_cand) { if (track_under) insert8(hbg, x, mask, vk, colors, meta); }
        else if (_mm_movemask_epi8(world_mask)) insert8(world, x, world_mask, vk, colors, meta);
    };
    // Mask of lanes whose window control has `bit`.
    auto gate8 = [&](const uint8_t* ctl, int x, unsigned bit) {
        const __m128i c = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(ctl + x)), zero);
        const __m128i b = _mm_set1_epi16(static_cast<short>(bit));
        return _mm_cmpeq_epi16(_mm_and_si128(c, b), b);
    };

    auto fast_bg = [&](uint32_t layer, uint32_t cnt_off, uint32_t scroll_off) {
        const bool margin_only = (dispcnt & (0x0100u << layer)) == 0 && ((g_ws_margin_only_layers >> layer) & 1u) != 0;
        if ((dispcnt & (0x0100u << layer)) == 0 && !margin_only) return;
        const uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] | (io[cnt_off + 1] << 8));
        const uint32_t char_base = ((bgcnt >> 2) & 0x3u) * 0x4000u, screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        const bool color256 = (bgcnt & 0x0080u) != 0;
        const uint32_t size_code = (bgcnt >> 14) & 0x3u;
        uint32_t hofs = static_cast<uint16_t>(io[scroll_off] | (io[scroll_off + 1] << 8)) & 0x01FFu;
        uint32_t vofs = static_cast<uint16_t>(io[scroll_off + 2] | (io[scroll_off + 3] << 8)) & 0x01FFu;
        if (line_override_on && ((line_override.scroll_mask >> layer) & 1u)) {
            hofs = line_override.hofs[layer] & 0x01FFu;
            vofs = line_override.vofs[layer] & 0x01FFu;
        }
        const uint32_t width_px = (size_code & 1u) ? 512u : 256u, height_px = (size_code & 2u) ? 512u : 256u;
        const uint32_t block_cols = width_px / 256u;
        auto map_entry = [&](uint32_t tex_x, uint32_t tex_y) {
            const uint32_t tile_x = tex_x >> 3, tile_y = tex_y >> 3;
            const uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
            return load_u16_le(&vram[screen_base + block * 0x800u + ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u]);
        };
        // The 8 pixels of a tile row, leftmost in the lowest lane bits (4 or 8 bits each); 0: all transparent.
        auto tile_row = [&](uint16_t entry, uint32_t tex_y, bool host) -> uint64_t {
            const uint32_t tile_num = entry & 0x03FFu;
            uint32_t py = tex_y & 7u;
            if (entry & 0x0800u) py = 7u - py;
            if (color256) {
                const uint32_t a = char_base + tile_num * 64u + py * 8u;
                if (a >= 96u * 1024u) return 0;
                uint64_t w;
                std::memcpy(&w, vram + a, 8);
                return (entry & 0x0400u) ? __builtin_bswap64(w) : w;
            }
            const uint8_t* src;
            if (host) {
                src = g_ws_host_tiles + tile_num * 32u + py * 4u;
            } else {
                const uint32_t a = char_base + tile_num * 32u + py * 4u;
                if (a >= 96u * 1024u) return 0;
                src = vram + a;
            }
            uint32_t w;
            std::memcpy(&w, src, 4);
            return (entry & 0x0400u) ? mirror4(w) : w;
        };
        // The HUD layout's effect layer: see the per-pixel code.
        if (hud && ((hud->overlay_bg >> layer) & 1u)) {
            if (!native_row || margin_only || !hud->overlay || !hud->overlay_bldcnt || !hud->overlay_bldalpha) return;
            *hud->overlay_bldcnt = bldcnt;
            *hud->overlay_bldalpha = bldalpha;
            std::memset(hud->overlay, 0, kVanW * sizeof(uint32_t));
            const uint32_t tex_y = (static_cast<uint32_t>(y) + vofs) & (height_px - 1u);
            for (uint32_t hx = 0; hx < kVanW;) {
                const uint32_t tex_x = (hx + hofs) & (width_px - 1u), px0 = tex_x & 7u;
                const uint32_t n = std::min<uint32_t>(8u - px0, kVanW - hx);
                const uint16_t entry = map_entry(tex_x, tex_y);
                uint64_t w = tile_row(entry, tex_y, false);
                if (w) {
                    const unsigned bits = color256 ? 8u : 4u;
                    const uint8_t* p = color256 ? pal : pal + ((entry >> 12) & 0x0Fu) * 32u;
                    w >>= px0 * bits;
                    for (uint32_t i = 0; i < n; ++i, w >>= bits) {
                        const uint32_t v = static_cast<uint32_t>(w) & (color256 ? 0xFFu : 0x0Fu);
                        if (v && hx + i + ox < out_w && (wc[hx + i + ox] & (1u << layer)))
                            hud->overlay[hx + i] = 0x10000u | load_u16_le(p + v * 2u);
                    }
                }
                hx += n;
            }
            return;
        }
        const bool hud_layer = ((hud_bg_mask >> layer) & 1u) != 0;
        if (hud_layer && (!native_row || margin_only)) return;
        int stale_left = 0, stale_right = 0;
        if (native_row && !hud_layer && g_ws_native_stale_provider && g_ws_tilemap_provider &&
            g_ws_native_stale_provider(static_cast<int>(layer), y, &stale_left, &stale_right)) {
            stale_left = std::clamp(stale_left, 0, static_cast<int>(kVanW));
            stale_right = std::clamp(stale_right, 0, static_cast<int>(kVanW));
        } else {
            stale_left = stale_right = 0;
        }
        const int key = static_cast<int>((bgcnt & 3u) * 256u + 128u + layer);
        const bool first = (first_targets & (1u << layer)) != 0;
        const unsigned layer_bit = 1u << layer;
        const bool xy = !hud_layer && g_ws_bg_xy_provider && (g_ws_bg_xy_provider_layers & layer_bit);
        // The window control of each column for this layer: the row's, or for
        // a remapped layer the control of the pixel it samples.
        alignas(16) uint8_t own_ctl[static_cast<int>(GbaPpu::kMaxRenderWidth) + 32];
        const bool own = xy && uniform_ctl != 0x3F;
        const uint8_t* const lwc = own ? own_ctl + 16 : wc;
        const int luni = own ? -1 : uniform_ctl;
        const uint16_t meta_base = static_cast<uint16_t>(
            layer | kValid | ((second_targets & layer_bit) ? kT2 : 0u) | (hud_layer ? kHud : 0u) |
            (first && luni >= 0 && (luni & 0x20) ? kT1 : 0u));
        const __m128i vmeta = _mm_set1_epi16(static_cast<short>(meta_base));
        // n pixels of `entry`'s tile row from its pixel px0, at output column x.
        auto draw_tile = [&](int x, uint32_t px0, uint32_t n, uint16_t entry, uint32_t tex_y, bool host, bool gated) {
            const uint64_t w = tile_row(entry, tex_y, host);
            if (!w) return;
            const int xt = x - static_cast<int>(px0);
            __m128i lanes, colors;
            if (color256) {
                lanes = _mm_unpacklo_epi8(_mm_cvtsi64_si128(static_cast<long long>(w)), zero);
            } else {
                lanes = nibbles8(static_cast<uint32_t>(w));
            }
            __m128i mask = _mm_andnot_si128(_mm_cmpeq_epi16(lanes, zero), lane_range(px0, px0 + n));
            __m128i meta = vmeta;
            if (luni < 0) {
                if (gated) mask = _mm_and_si128(mask, gate8(lwc, xt, layer_bit));
                if (first) meta = _mm_or_si128(meta, _mm_and_si128(gate8(lwc, xt, 0x20u), _mm_set1_epi16(kT1)));
            }
            __m128i world_mask;
            mask = bg8_mask(xt, mask, key, hud_layer, &world_mask);
            if (_mm_movemask_epi8(_mm_or_si128(mask, world_mask)) == 0) return;
            colors = color256 ? colors8(pal, w) : colors4(pal + ((entry >> 12) & 0x0Fu) * 32u, static_cast<uint32_t>(w));
            bg8(xt, mask, world_mask, colors, key, meta, hud_layer);
        };
        // g_ws_tilemap_run_provider's last answer: columns [run_lo, run_hi) of row run_y.
        int run_y = std::numeric_limits<int>::min(), run_lo = 0, run_hi = 0, run_action = 0;
        uint16_t run_ext = 0;
        auto ask = [&](int hx, int sy, uint16_t* ext) {   // -> action; run_hi says how far it holds
            if (!(sy == run_y && hx >= run_lo && hx < run_hi)) {
                int run = 1;
                uint16_t e = 0;
                run_action = g_ws_tilemap_run_provider
                    ? g_ws_tilemap_run_provider(static_cast<int>(layer), hx, sy, &e, &run)
                    : g_ws_tilemap_provider(static_cast<int>(layer), hx, sy, &e);
                run_y = sy; run_lo = hx; run_hi = hx + std::max(1, run); run_ext = e;
            }
            *ext = run_ext;
            return run_action;
        };
        // Output columns x .. x+n-1 sampling texture columns shx .. shx+n-1 of row sy.
        enum class Src { Map, Provider, Stale };
        auto span = [&](int x, int n, int shx, int sy, Src src, bool gated) {
            if (n <= 0) return;
            if (gated && luni >= 0 && !(luni & layer_bit)) return;
            const uint32_t tex_y = (static_cast<uint32_t>(sy) + vofs) & (height_px - 1u);
            while (n > 0) {
                const uint32_t tex_x = static_cast<uint32_t>(shx + static_cast<int>(hofs)) & (width_px - 1u);
                const uint32_t px0 = tex_x & 7u;
                int m = std::min<int>(8 - static_cast<int>(px0), n);
                bool host = false;
                uint16_t entry = 0;
                bool have = false;
                if (src != Src::Map) {
                    uint16_t ext = 0;
                    const int action = ask(shx, sy, &ext);
                    const bool host_ok = action == kWsTilemapHostTile && !color256 && g_ws_host_tiles &&
                                         (ext & 0x03FFu) < g_ws_host_tile_count;
                    if (action == kWsTilemapReplace || host_ok) {
                        entry = ext; host = host_ok; have = true;
                        // a source that answers one column at a time: the
                        // tile's other columns with the same answer join in
                        const int want = m, first_action = action;
                        m = std::min(m, run_hi - shx);
                        while (m < want) {
                            uint16_t next = 0;
                            if (ask(shx + m, sy, &next) != first_action || next != entry) break;
                            m = std::min(want, run_hi - shx);
                        }
                    } else if (src == Src::Provider && action != kWsTilemapKeepWrapped) {
                        m = std::min(n, run_hi - shx);   // nothing there: the whole run at once
                        x += m; shx += m; n -= m;
                        continue;
                    } else {
                        m = std::min(m, run_hi - shx);
                    }
                }
                if (!have) entry = map_entry(tex_x, tex_y);
                draw_tile(x, px0, static_cast<uint32_t>(m), entry, tex_y, host, gated);
                x += m; shx += m; n -= m;
            }
        };
        // The source kind of a sampled texture position.
        const Src outside = g_ws_tilemap_provider ? Src::Provider : Src::Map;
        const bool authored = g_ws_authored_margin_layers && !margins_follow_control;
        const int nat0 = std::clamp(OX, 0, W), nat1 = std::clamp(OX + static_cast<int>(kVanW), 0, W);
        if (!xy) {
            if (!native_row) {
                span(0, W, -OX, y, outside, !authored);
                return;
            }
            if (!hud_layer) span(0, nat0, -OX, y, outside, !authored);
            if (!margin_only) {
                if (!stale_left && !stale_right) {
                    span(nat0, nat1 - nat0, nat0 - OX, y, Src::Map, true);
                } else {
                    // [0, stale_left) and [240 - stale_right, 240) through the provider
                    const int a = std::clamp(OX + stale_left, nat0, nat1);
                    const int b = std::clamp(OX + static_cast<int>(kVanW) - stale_right, a, nat1);
                    span(nat0, a - nat0, nat0 - OX, y, Src::Stale, true);
                    span(a, b - a, a - OX, y, Src::Map, true);
                    span(b, nat1 - b, b - OX, y, Src::Stale, true);
                }
            }
            if (!hud_layer) span(nat1, W - nat1, nat1 - OX, y, outside, !authored);
            return;
        }
        // A remapped layer: the provider is asked for every column, and
        // neighbouring columns that sample neighbouring pixels are drawn
        // together.
        struct Piece { int x, shx, sy; Src src; bool gated; } cur{0, 0, 0, Src::Map, false};
        int len = 0;
        auto flush = [&] { if (len) span(cur.x, len, cur.shx, cur.sy, cur.src, cur.gated); len = 0; };
        for (int x = 0; x < W; ++x) {
            const int hx = x - OX;
            const bool nat = native_row && hx >= 0 && hx < static_cast<int>(kVanW);
            if (margin_only && nat) { flush(); continue; }
            int shx = hx, sy = y;
            const int action = g_ws_bg_xy_provider(static_cast<int>(layer), hx, y, &shx, &sy);
            if (action < 0) { flush(); continue; }
            const bool remapped = action > 0;
            if (!remapped) { shx = hx; sy = y; }
            Src src = Src::Map;
            if (shx < 0 || shx >= 240 || sy < 0 || sy >= 160) src = outside;
            else if ((stale_left || stale_right) && !remapped &&
                     (shx < stale_left || shx >= static_cast<int>(kVanW) - stale_right)) src = Src::Stale;
            bool gated = !remapped && !(authored && !nat);
            if (own) {
                unsigned c = wc[x];
                if (remapped) {
                    c = any_window ? at_xy(shx, sy) : 0x3Fu;
                    if (shx < 0 || shx >= static_cast<int>(kVanW)) c |= layer_bit;
                } else if (!gated) {
                    c |= layer_bit;
                }
                own_ctl[16 + x] = static_cast<uint8_t>(c);
                gated = true;
            }
            if (len && shx == cur.shx + len && sy == cur.sy && src == cur.src && gated == cur.gated) { ++len; continue; }
            flush();
            cur = {x, shx, sy, src, gated};
            len = 1;
        }
        flush();
    };
    // OBJ first, then the HUD's BGs, then the others from front to back: a tile
    // row that ends up hidden is dropped before its colours are looked up. The
    // order cannot change the result: keys of different BGs and of BGs and OBJs
    // never tie, and the OBJs keep their own order.
    auto all_bgs = [&] {
        unsigned order[4], n = 0;
        for (unsigned pass = 0; pass < 2; ++pass)
            for (unsigned p = 0; p < 4; ++p)
                for (unsigned layer = 0; layer < 4; ++layer)
                    if ((io[0x08 + 2 * layer] & 3u) == p && (((hud_bg_mask >> layer) & 1u) != 0) == (pass == 0)) order[n++] = layer;
        for (unsigned i = 0; i < n; ++i) fast_bg(order[i], 0x08 + 2 * order[i], 0x10 + 4 * order[i]);
    };

    const unsigned obj_t2 = (second_targets & 0x10u) ? kT2 : 0u;
    if (oc) {
        const bool one_d = (dispcnt & 0x0040u) != 0;
        const uint8_t* const obj_pal = pal + 0x200;
        for (int i = 0; i < oc->n; ++i) {
            ObjDecoded& o = oc->e[i];
            const int line = y - o.sy;
            if (line < 0 || line >= o.box_h) continue;
            if (!o.x_done) o.resolve_x();
            const int sx = o.sx + OX;
            if (sx >= W || sx + o.box_w <= 0) continue;
            int lo = 0, hi = W;
            // hardware placement: native columns only (g_ws_obj_native_clip)
            if (g_ws_obj_native_clip && !o.anchored) { lo = std::max(lo, OX); hi = std::min(hi, OX + static_cast<int>(kVanW)); }
            if (sx >= hi || sx + o.box_w <= lo) continue;
            const bool obj_is_hud = hud_obj && hud_obj[o.idx];
            const uint16_t meta_base = static_cast<uint16_t>(4u | kValid | obj_t2 | (obj_is_hud ? kHud : 0u) |
                (o.semi && uniform_ctl >= 0 && (uniform_ctl & 0x20) ? kT1 : 0u));
            if (uniform_ctl >= 0 && !(uniform_ctl & 0x10)) continue;
            const uint32_t step = o.color256 ? 2u : 1u;
            const uint8_t* const p = o.color256 ? obj_pal : obj_pal + o.bank * 32u;
            if (o.affine) {
                const int half_bw = o.box_w >> 1, half_bh = o.box_h >> 1, half_sw = o.sw >> 1, half_sh = o.sh >> 1;
                const int dy = line - half_bh;
                for (int c = std::max(0, lo - sx); c < o.box_w && sx + c < hi; ++c) {
                    const int dx = c - half_bw;
                    const int tex_x = ((o.pa * dx + o.pb * dy) >> 8) + half_sw;
                    const int tex_y = ((o.pc * dx + o.pd * dy) >> 8) + half_sh;
                    if (tex_x < 0 || tex_x >= o.sw || tex_y < 0 || tex_y >= o.sh) continue;
                    const int x = sx + c;
                    if (!(wc[x] & 0x10)) continue;
                    const uint32_t t = o.tile + (one_d ? static_cast<uint32_t>((tex_y >> 3) * (o.sw >> 3) + (tex_x >> 3)) * step
                                                       : static_cast<uint32_t>(tex_y >> 3) * 32u + static_cast<uint32_t>(tex_x >> 3) * step);
                    const uint32_t base = 0x10000u + t * 32u;
                    uint32_t v;
                    if (o.color256) {
                        const uint32_t off = base + static_cast<uint32_t>(tex_y & 7) * 8u + static_cast<uint32_t>(tex_x & 7);
                        if (off + 1 > 96u * 1024u) continue;
                        v = vram[off];
                    } else {
                        const uint32_t off = base + static_cast<uint32_t>(tex_y & 7) * 4u + static_cast<uint32_t>((tex_x & 7) >> 1);
                        if (off + 1 > 96u * 1024u) continue;
                        v = (tex_x & 1) ? (vram[off] >> 4) : (vram[off] & 0x0F);
                    }
                    if (!v) continue;
                    const uint16_t meta = static_cast<uint16_t>(meta_base | (o.semi && (wc[x] & 0x20) ? kT1 : 0u));
                    put1(x, load_u16_le(p + v * 2u), o.key, meta, true, obj_is_hud);
                }
                continue;
            }
            const int src_y = o.vflip ? o.sh - 1 - line : line;
            const int tiles_w = o.sw >> 3;
            const __m128i vmeta = _mm_set1_epi16(static_cast<short>(meta_base));
            for (int t = 0; t < tiles_w; ++t) {
                const int xt = sx + t * 8;
                if (xt + 8 <= lo) continue;
                if (xt >= hi) break;
                const uint32_t src_tx = static_cast<uint32_t>(o.hflip ? tiles_w - 1 - t : t);
                const uint32_t tile = o.tile + (one_d ? (static_cast<uint32_t>((src_y >> 3) * tiles_w) + src_tx) * step
                                                      : static_cast<uint32_t>(src_y >> 3) * 32u + src_tx * step);
                const uint32_t off = 0x10000u + tile * 32u + static_cast<uint32_t>(src_y & 7) * (o.color256 ? 8u : 4u);
                if (off + 1 > 96u * 1024u) continue;
                __m128i lanes, colors;
                uint64_t w64 = 0;
                uint32_t w32 = 0;
                if (o.color256) {
                    std::memcpy(&w64, vram + off, 8);
                    if (!w64) continue;
                    if (o.hflip) w64 = __builtin_bswap64(w64);
                    lanes = _mm_unpacklo_epi8(_mm_cvtsi64_si128(static_cast<long long>(w64)), zero);
                } else {
                    std::memcpy(&w32, vram + off, 4);
                    if (!w32) continue;
                    if (o.hflip) w32 = mirror4(w32);
                    lanes = nibbles8(w32);
                }
                __m128i mask = _mm_andnot_si128(_mm_cmpeq_epi16(lanes, zero),
                                                lane_range(static_cast<unsigned>(std::max(0, lo - xt)),
                                                           static_cast<unsigned>(std::min(8, hi - xt))));
                __m128i meta = vmeta;
                if (uniform_ctl < 0) {
                    mask = _mm_and_si128(mask, gate8(wc, xt, 0x10u));
                    if (o.semi) meta = _mm_or_si128(meta, _mm_and_si128(gate8(wc, xt, 0x20u), _mm_set1_epi16(kT1)));
                }
                if (_mm_movemask_epi8(mask) == 0) continue;
                colors = o.color256 ? colors8(p, w64) : colors4(p, w32);
                put8(xt, mask, colors, o.key, meta, true, obj_is_hud);
            }
        }
    }

    uint32_t bldy = static_cast<uint32_t>(io[0x54] | (io[0x55] << 8)) & 0x1Fu;
    if (bldy > 16u) bldy = 16u;
    if ((dispcnt & 0x1000u) && g_ws_obj_margin_provider && !g_ws_pillarbox) {
        int left = 0, width = 0;
        const auto* pixels = g_ws_obj_margin_provider(y, &left, &width);
        if (pixels && width > 0 && width <= static_cast<int>(GbaPpu::kMaxRenderWidth) &&
            left >= -static_cast<int>(GbaPpu::kMaxRenderWidth) && left <= static_cast<int>(GbaPpu::kMaxRenderWidth)) {
            static_assert(sizeof(WsMarginObjPixel) == 4);
            const uint16_t meta = static_cast<uint16_t>(4u | kValid | obj_t2);
            for (int i = 0; i < width; ++i) {
                if (i + 4 <= width) {   // four empty pixels at once
                    uint64_t a, b;
                    std::memcpy(&a, pixels + i, 8);
                    std::memcpy(&b, pixels + i + 2, 8);
                    if ((a & b & 0x0000800000008000ull) == 0x0000800000008000ull) { i += 3; continue; }
                }
                const auto& pixel = pixels[i];
                if ((pixel.color & 0x8000) || pixel.priority > 3) continue;
                const int hx = left + i, x = hx + OX;
                const int key = pixel.priority * 256 + (pixel.order & 127);
                if (native_row && hx >= 0 && hx < 240) {
                    // (see the per-pixel code: flagged pixels compose like an
                    // OBJ, the others only under HUD pixels of a capture)
                    if (g_ws_obj_margin_native && (pixel.order & 0x80) && x >= 0 && x < W && (wc[x] & 0x10)) {
                        put1(x, pixel.color, key, meta, true, false);
                        continue;
                    }
                    if (capture && g_ws_obj_margin_under_hud) insert1(world, x, key, pixel.color, meta);
                    continue;
                }
                if (x < 0 || x >= W) continue;
                if (!(wc[x] & 0x10) && (!g_ws_authored_margin_layers || margins_follow_control)) continue;
                put1(x, pixel.color, key, meta, true, false);
            }
        }
    }

    all_bgs();

    // Output: black margins, then every other column blended and converted.
    const bool palette_backdrop_only = (dispcnt & 0x0F00u) == 0u;
    const bool black_l = in.black_margins || (!palette_backdrop_only && (g_ws_pillarbox || g_ws_pillarbox_left));
    const bool black_r = in.black_margins || (!palette_backdrop_only && (g_ws_pillarbox || g_ws_pillarbox_right));
    const int x0 = black_l ? std::min(OX, W) : 0;
    const int x1 = black_r ? std::clamp(OX + static_cast<int>(kVanW), x0, W) : W;
    if (x0 > 0) std::memset(row, 0, static_cast<std::size_t>(x0) * 3u);
    if (x1 < W) std::memset(row + x1 * 3, 0, static_cast<std::size_t>(W - x1) * 3u);
    const uint32_t eva = std::min<uint32_t>(bldalpha & 0x1Fu, 16u), evb = std::min<uint32_t>((bldalpha >> 8) & 0x1Fu, 16u);
    const bool bright = (effect == 2u || effect == 3u) && bldy != 0u;
    const __m128i vT1 = _mm_set1_epi16(kT1), vLayer = _mm_set1_epi16(7), v4 = _mm_set1_epi16(4);
    const __m128i vT2V = _mm_set1_epi16(static_cast<short>(kT2 | kValid));
    const __m128i all1 = _mm_cmpeq_epi16(zero, zero);
    for (int x = x0; x < x1; x += 8) {
        const __m128i m1 = load8(top.m1 + x), c1 = load8(top.c1 + x);
        __m128i out = c1;
        const __m128i t1 = _mm_cmpeq_epi16(_mm_and_si128(m1, vT1), vT1);
        __m128i alpha = zero;
        if (_mm_movemask_epi8(t1)) {
            const __m128i m2 = load8(top.m2 + x);
            const __m128i o1 = _mm_cmpeq_epi16(_mm_and_si128(m1, vLayer), v4), o2 = _mm_cmpeq_epi16(_mm_and_si128(m2, vLayer), v4);
            alpha = _mm_and_si128(t1, _mm_cmpeq_epi16(_mm_and_si128(m2, vT2V), vT2V));
            if (effect != 1) alpha = _mm_and_si128(alpha, o1);
            alpha = _mm_andnot_si128(_mm_and_si128(o1, o2), alpha);
            if (_mm_movemask_epi8(alpha)) out = select8(alpha, blend8(c1, load8(top.c2 + x), eva, evb), out);
            if (bright) {
                const __m128i b = _mm_andnot_si128(alpha, t1);
                if (_mm_movemask_epi8(b)) out = select8(b, effect == 2u ? brighten8(c1, bldy) : darken8(c1, bldy), out);
            }
        }
        write_rgb8(out, row + x * 3, x1 - x);
        if (!capture) continue;
        // HUD capture of the native columns of this group.
        const __m128i anyhud = _mm_and_si128(_mm_or_si128(m1, load8(top.m2 + x)), _mm_set1_epi16(kHud));
        if (_mm_movemask_epi8(_mm_cmpeq_epi16(anyhud, zero)) == 0xFFFF) continue;
        alignas(16) uint16_t al[8];
        _mm_store_si128(reinterpret_cast<__m128i*>(al), _mm_and_si128(alpha, all1));
        for (int i = 0; i < 8 && x + i < x1; ++i) {
            const int cx = x + i;
            const uint32_t hx = static_cast<uint32_t>(cx - OX);
            if (hx >= kVanW) continue;
            const uint8_t* dst = row + cx * 3;
            const uint16_t tm = top.m1[cx], sm = top.m2[cx];
            const int tkey = top.k1[cx], skey = top.k2[cx];
            const unsigned tlayer = tm & 7u, slayer = sm & 7u;
            if (tm & kHud) {
                hud_line_pixels = true;
                hud->is_hud[hx] = 1;
                if (hud->obj) hud->obj[hx] = tlayer == 4 && (tkey & 0xFF) < 128 ? static_cast<uint8_t>((tkey & 0xFF) + 1) : 0;
                std::memcpy(hud->color + hx * 3, dst, 3);
                const uint16_t wm = world.m1[cx], wm2 = world.m2[cx];
                uint16_t wcol = world.c1[cx];
                if ((effect == 1 || (wm & 7u) == 4) && (wm & kT1) && (wm2 & kValid) && (wm2 & kT2) &&
                    !((wm & 7u) == 4 && (wm2 & 7u) == 4))
                    wcol = blend_alpha_gba555(wcol, world.c2[cx], eva, evb);
                else if (bright && (wm & kT1))
                    wcol = effect == 2u ? brighten_gba555(wcol, bldy) : darken_gba555(wcol, bldy);
                to_rgb888(wcol, hud->world + hx * 3);
                if (al[i]) hud_line_flags |= 2u;
                if (track_under) {
                    const bool top_obj = tlayer == 4;
                    int uk = 0;
                    uint16_t uc = 0, um = 0;
                    if ((hobj.m1[cx] & kValid) && !(top_obj && hobj.k1[cx] == tkey)) { uk = hobj.k1[cx]; uc = hobj.c1[cx]; um = hobj.m1[cx]; }
                    else if ((hobj.m2[cx] & kValid) && !(top_obj && hobj.k2[cx] == tkey)) { uk = hobj.k2[cx]; uc = hobj.c2[cx]; um = hobj.m2[cx]; }
                    uint8_t fl = 0;
                    if (um && !(um & kT1)) {
                        fl |= 1u;
                        hud->under_obj[hx] = static_cast<uint8_t>((uk & 0xFF) + 1);
                        to_rgb888(uc, hud->under_obj_color + hx * 3);
                    }
                    const uint16_t bm = hbg.m1[cx];
                    if (top_obj && (bm & kValid) && !(bm & kT1)) {
                        fl |= 2u;
                        to_rgb888(hbg.c1[cx], hud->under_bg_color + hx * 3);
                        if ((fl & 1u) && uk < hbg.k1[cx]) fl |= 4u;
                    }
                    hud->under_flags[hx] = fl;
                }
            } else if (al[i] && (sm & kHud)) {
                hud_line_flags |= 2u;
            } else if (hud->uncover_bg && (sm & kValid) && (sm & kHud) && !(sm & kT1) &&
                       ((slayer == 4 && tlayer < 4 && ((hud->uncover_bg >> tlayer) & 1u)) ||
                        (tlayer == 4 && (hud->uncover_bg & 0x10u) && slayer <= 4))) {
                hud->is_hud[hx] = 2;
                if (hud->obj) hud->obj[hx] = (skey & 0xFF) < 128 ? static_cast<uint8_t>((skey & 0xFF) + 1) : 0;
                to_rgb888(top.c2[cx], hud->color + hx * 3);
                std::memcpy(hud->world + hx * 3, dst, 3);
            }
        }
    }
    if (capture) {
        if (hud_line_pixels && any_window && !hud->window_clip) {
            unsigned hud_layers = hud_bg_mask;
            if (hud_obj)
                for (int i = 0; i < 128; ++i)
                    if (hud_obj[i]) { hud_layers |= 0x10u; break; }
            for (uint32_t hx = 0; hx < kVanW; ++hx) {
                const uint32_t x = hx + ox;
                if (x < out_w && (wc[x] & hud_layers) != hud_layers) { hud_line_flags |= 1u; break; }
            }
        }
        *hud->flags = hud_line_flags;
    }
}
#endif  // __SSE2__
