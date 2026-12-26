// MOTHER 3 boot screens in HD: which native screen is on the picture,
// and how far its native fade has gone. Read-only: guest RAM/VRAM/PAL/IO are
// only read, nothing is written, no input is consumed. Measurements and the
// boot sequence: docs/HD_BOOT_SCREENS.md.
//
// Detection (all boot screens are plain text BGs at scroll 0):
//   gEngineMode (0x02004848)  13: health warning, 14: translation credits and
//   then the GB Player logo (the original check screen, sub_0805ACF4), 10:
//   company logos and the title (sub_08056740).
//   The screen is the hash of the visible map rows (20 rows x 32 entries) of
//   its BG. The maps are the same in the three languages (round 50, measured:
//   only the tiles differ); the two screens with words, the health warning and
//   the translation's credits, have a picture per language, and a missing one
//   leaves that screen native. The Japanese game has no credits screen.
//
// Fade (white or black, reproduced over the HD image frame by frame):
//   * forced blank (DISPCNT bit 7) is a white picture;
//   * BLDCNT brightness up/down on the screen's BG: BLDY/16;
//   * palette fades: the game keeps the screen's target palette in EWRAM and
//     moves PAL RAM between it and white/black. The amount is the
//     least-squares t of PAL = T + (c - T) * t over the BG palette.

#include "mother3_hd_boot.h"

#include "gba_bus.h"
#include "hd_screens.h"
#include "mother3_language.h"
#include "runtime.h"
#include "runtime_bus_bridge.h"
#include "ui_text.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>

namespace mother3 {
namespace {

enum Screen {
    kHealth = 0,
    kCredits,
    kGbPlayer,
    kNintendo,
    kItoi,
    kBrownie,
    kHal,
    kTitle,
    kScreenCount
};

const gbarecomp::HdScreenDesc kScreens[kScreenCount] = {
    {"health_warning", "01_health_warning.png", false},
    {"translation_credits", "02_translation_credits.png", false},
    {"gameboy_player", "03_gameboy_player.png", false},
    {"nintendo", "04_nintendo.png", false},
    {"shigesato_itoi", "05_shigesato_itoi.png", false},
    {"brownie_brown", "06_brownie_brown.png", false},
    {"hal_laboratory", "07_hal_laboratory.png", false},
    {"title_logo", "08_title.png", true},
};
// The words of the first two in the other languages (manifest section, file).
const gbarecomp::HdScreenDesc kWords[2][2] = {
    {{"health_warning_en", "01_health_warning_en.png", false}, {"translation_credits_en", "02_translation_credits_en.png", false}},
    {{"health_warning_ja", "01_health_warning_ja.png", false}, {"translation_credits_ja", "02_translation_credits_ja.png", false}},
};

constexpr std::uint32_t kEngineMode = 0x02004848;
// Target palettes the screens fade PAL RAM toward/away from (measured, PT-BR).
constexpr std::uint32_t kHealthTargetPal = 0x02018CDC;  // mode 13
constexpr std::uint32_t kGbPlayerTargetPal = 0x02018CD8; // gSomeBlend+0x2CB0 (sub_0805AF34)
constexpr std::uint32_t kLogoTargetPal = 0x02018D24;    // mode 10 logos + title

// FNV-1a over the 20 visible map rows (0x500 bytes) of each screen's BG.
constexpr std::uint32_t kMapHealth = 0x7A6DAE21;    // BG0, map 0x06000000
constexpr std::uint32_t kMapCredits = 0xEEB85844;   // BG0, map 0x06000000
constexpr std::uint32_t kMapGbPlayer = 0xD9CB0D8D;  // BG0, map 0x06000000
constexpr std::uint32_t kMapNintendo = 0x4D3451D0;  // BG0, map 0x0600E000
constexpr std::uint32_t kMapItoi = 0x97C04325;
constexpr std::uint32_t kMapBrownie = 0x04A0BDE5;
constexpr std::uint32_t kMapHal = 0x739055B0;
constexpr std::uint32_t kMapTitle = 0x847B422D;     // BG3, map 0x0600F800

// The native title logo (BG3, scroll 0): x 10..226, y 25..76 of the 240x160
// picture, plus a margin. The rows below (menu from y 99, copyright from
// y 128) stay native.
constexpr float kTitleAnchorX = 9.0f, kTitleAnchorY = 23.0f;
constexpr float kTitleAnchorW = 219.0f, kTitleAnchorH = 56.0f;

std::uint32_t fnv1a(const std::uint8_t* p, std::size_t n) {
    std::uint32_t h = 0x811C9DC5u;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x01000193u;
    }
    return h;
}

unsigned io16(const std::uint8_t* io, unsigned off) {
    return io[off] | (unsigned(io[off + 1]) << 8);
}

std::uint32_t map_hash(const std::uint8_t* vram, unsigned bgcnt) {
    const unsigned base = ((bgcnt >> 8) & 31u) * 0x800u;
    return fnv1a(vram + base, 0x500);
}

// Least-squares fade of `pal` from the target palette `target` (BG entries
// 0..255) toward white (c = 31) and toward black (c = 0). Returns false when
// neither model fits (the buffer does not hold this screen's palette).
bool palette_fade(const std::uint8_t* pal, const std::uint8_t* target, float* white, float* black) {
    double nw = 0, dw = 0, nb = 0, db = 0;
    // Entry 0 (the backdrop) is left out: the title intro keeps it black for
    // its letterbox bars while the rest of the palette fades.
    for (int i = 1; i < 256; ++i) {
        const unsigned c = (pal[2 * i] | (unsigned(pal[2 * i + 1]) << 8)) & 0x7FFF;
        const unsigned t = (target[2 * i] | (unsigned(target[2 * i + 1]) << 8)) & 0x7FFF;
        for (int s = 0; s < 15; s += 5) {
            const double x = (c >> s) & 31, y = (t >> s) & 31;
            nw += (x - y) * (31 - y);
            dw += (31 - y) * (31 - y);
            nb += (y - x) * y;
            db += y * y;
        }
    }
    const double tw = dw > 0 ? std::clamp(nw / dw, 0.0, 1.0) : 0.0;
    const double tb = db > 0 ? std::clamp(nb / db, 0.0, 1.0) : 0.0;
    double rw = 0, rb = 0;
    for (int i = 1; i < 256; ++i) {
        const unsigned c = (pal[2 * i] | (unsigned(pal[2 * i + 1]) << 8)) & 0x7FFF;
        const unsigned t = (target[2 * i] | (unsigned(target[2 * i + 1]) << 8)) & 0x7FFF;
        for (int s = 0; s < 15; s += 5) {
            const double x = (c >> s) & 31, y = (t >> s) & 31;
            rw += std::abs(x - (y + (31 - y) * tw));
            rb += std::abs(x - y * (1 - tb));
        }
    }
    rw /= 765.0;
    rb /= 765.0;
    // Measured fits: <= 0.4 (5-bit units) on every fade of the boot sequence;
    // a stale buffer from another screen gives several units.
    constexpr double kMaxResidual = 2.0;
    *white = *black = 0.0f;
    if (std::min(rw, rb) > kMaxResidual) return false;
    // Less than half a 5-bit step from either end is that end.
    auto snap = [](double t) {
        return static_cast<float>(t < 0.012 ? 0.0 : (t > 0.988 ? 1.0 : t));
    };
    if (rw <= rb) *white = snap(tw);
    else *black = snap(tb);
    return true;
}

bool hd_boot_frame(const gbarecomp::ExtendedViewFrameInfo* info, gbarecomp::HdScreenFrame* out) {
    out->screen = -1;
    auto* bus = gbarecomp::active_bus();
    if (!info || !info->io || info->io_size < 0x60 || !bus) return false;
    const std::uint8_t* ew = bus->ewram_ptr();
    const std::uint8_t* vram = bus->vram_ptr();
    const std::uint8_t* pal = bus->pal_ptr();
    const std::uint8_t* io = info->io;
    if (!ew || !vram || !pal) return false;
    const unsigned mode = ew[kEngineMode - 0x02000000];
    if (mode != 13 && mode != 14 && mode != 10) return false;

    const unsigned dispcnt = io16(io, 0x00);
    const unsigned bg0cnt = io16(io, 0x08);
    const unsigned bg3cnt = io16(io, 0x0E);
    int screen = -1;
    unsigned layer_bit = 1;          // BLDCNT first-target bit of the screen's BG
    std::uint32_t target = 0;        // EWRAM target palette (0: none)
    if (mode == 13) {
        if (bg0cnt == 0x0008 && map_hash(vram, bg0cnt) == kMapHealth) {
            screen = kHealth;
            target = kHealthTargetPal;
        }
    } else if (mode == 14) {
        if (bg0cnt == 0x0088) {
            const std::uint32_t h = map_hash(vram, bg0cnt);
            if (h == kMapCredits) screen = kCredits;          // BLDY fades only
            else if (h == kMapGbPlayer) { screen = kGbPlayer; target = kGbPlayerTargetPal; }
        }
    } else {  // 10
        if ((dispcnt & 0x0100) && bg0cnt == 0x1C40) {
            const std::uint32_t h = map_hash(vram, bg0cnt);
            if (h == kMapNintendo) screen = kNintendo;
            else if (h == kMapItoi) screen = kItoi;
            else if (h == kMapBrownie) screen = kBrownie;
            else if (h == kMapHal) screen = kHal;
            target = screen >= 0 ? kLogoTargetPal : 0;
        } else if (bg3cnt == 0x1FCB && map_hash(vram, bg3cnt) == kMapTitle) {
            // The title intro enables BG3 per scanline (DISPCNT reads 0 at the
            // frame start while the letterbox opens), so DISPCNT is not checked.
            screen = kTitle;
            target = kLogoTargetPal;
            layer_bit = 1u << 3;
        }
    }
    if (screen < 0) return false;

    float white = 0.0f, black = 0.0f;
    if (dispcnt & 0x0080) {
        white = 1.0f;  // forced blank: the picture is white
    } else {
        const unsigned bldcnt = io16(io, 0x50);
        const unsigned effect = (bldcnt >> 6) & 3u;
        const float evy = static_cast<float>(std::min(io16(io, 0x54) & 31u, 16u)) / 16.0f;
        if ((bldcnt & layer_bit) && effect == 2) white = evy;
        if ((bldcnt & layer_bit) && effect == 3) black = evy;
        if (target) {
            float pw = 0.0f, pb = 0.0f;
            if (!palette_fade(pal, ew + (target - 0x02000000), &pw, &pb)) return false;
            // (round 40; the user) The game fades PAL RAM in 5-bit steps; the HD picture's
            // black around the logo was faded by the continuous least-squares t,
            // up to 5 levels off the native black beside it every frame. A white
            // palette fade is snapped to the step a black colour of this screen
            // shows now (an entry whose target is black: its level L, shown as
            // (L << 3) | (L >> 2)), so the HD black is the native black exactly.
            // MOTHER3_HD_FADE_STEPS=0: the continuous t.
            static const bool steps = [] { const char* e = std::getenv("MOTHER3_HD_FADE_STEPS"); return !(e && *e == '0'); }();
            if (steps && pw > 0.0f && !(io16(io, 0x50) & 0xC0)) {
                const std::uint8_t* tp = ew + (target - 0x02000000);
                int votes[32] = {};
                for (int i = 1; i < 256; ++i) {
                    const unsigned t = (tp[2 * i] | (unsigned(tp[2 * i + 1]) << 8)) & 0x7FFF;
                    if (t != 0) continue;
                    const unsigned c = (pal[2 * i] | (unsigned(pal[2 * i + 1]) << 8)) & 0x7FFF;
                    const unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
                    if (r == g && g == b) ++votes[r];
                }
                int best = -1;
                for (int l = 0; l < 32; ++l) if (votes[l] && (best < 0 || votes[l] > votes[best])) best = l;
                if (best >= 0) pw = float((best << 3) | (best >> 2)) / 255.0f;
            }
            white = 1.0f - (1.0f - white) * (1.0f - pw);
            black = 1.0f - (1.0f - black) * (1.0f - pb);
        }
    }
    out->screen = screen;
    if (white >= black) {
        out->fade = white;
        out->fade_rgb = 0xFFFFFF;
    } else {
        out->fade = black;
        out->fade_rgb = 0x000000;
    }
    if (screen == kTitle) {
        out->anchor_x = kTitleAnchorX;
        out->anchor_y = kTitleAnchorY;
        out->anchor_w = kTitleAnchorW;
        out->anchor_h = kTitleAnchorH;
        out->backing_rgb = 0x000000;  // the title's backdrop under the logo
        // The intro's white field and letterbox bars (native rows) continue
        // into the side margins, so the opening reads full-width in 16:9.
        out->extend_edges = true;
    }
    return true;
}

gbarecomp::HdScreenCatalog make_catalog() {
    static gbarecomp::HdScreenDesc screens[kScreenCount];
    std::copy(std::begin(kScreens), std::end(kScreens), screens);
    if (const int l = lang::current(); l != lang::kPortuguese)
        std::copy(std::begin(kWords[l - 1]), std::end(kWords[l - 1]), screens);
    gbarecomp::HdScreenCatalog c;
    c.screens = screens;
    c.count = kScreenCount;
    c.dir = "assets/hd/boot";
    c.manifest = "manifest.ini";
    c.setting_key = "hd_boot_screens";
    c.menu_label = gbarecomp::tr("Telas de abertura em HD");
    c.menu_help = gbarecomp::tr("Mostra a abertura do jogo (avisos, logotipos e tela de título) em alta resolução.");
    c.frame = hd_boot_frame;
    return c;
}

}  // namespace

const gbarecomp::HdScreenCatalog* hd_boot_catalog(const char* sha1) {
    if (!lang::game(sha1)) return nullptr;
    static const gbarecomp::HdScreenCatalog catalog = make_catalog();
    return &catalog;
}

}  // namespace mother3
