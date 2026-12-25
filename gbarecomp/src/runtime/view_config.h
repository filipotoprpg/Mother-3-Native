#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace gbarecomp {

struct ViewGeometry {
    std::uint32_t width = 240;
    std::uint32_t extra_left = 0;
    std::uint32_t extra_right = 0;
    std::uint32_t height = 160;
    std::uint32_t extra_top = 0;
    std::uint32_t extra_bottom = 0;
};

inline bool legacy_extra_to_view_width(int extra_per_side, int* width) {
    if (!width || extra_per_side < 0 ||
        extra_per_side > (std::numeric_limits<int>::max() - 240) / 2) {
        return false;
    }
    *width = 240 + 2 * extra_per_side;
    return true;
}

// Pure policy resolver kept separate from the renderer so capability and
// faithful-default behavior can be unit-tested without launching a game.
inline ViewGeometry resolve_view_geometry(int requested_width,
                                          std::uint32_t game_max_width,
                                          bool development_override,
                                          std::uint32_t engine_max_width) {
    constexpr std::uint32_t kNativeWidth = 240;
    const std::uint32_t engine_max = std::max(kNativeWidth, engine_max_width);
    const std::uint32_t opted_in_max =
        std::clamp(game_max_width, kNativeWidth, engine_max);
    const std::uint32_t allowed_max =
        development_override ? engine_max : opted_in_max;
    const std::uint32_t requested = requested_width < 240
        ? kNativeWidth
        : static_cast<std::uint32_t>(requested_width);
    const std::uint32_t width = std::min(requested, allowed_max);
    const std::uint32_t extra = width - kNativeWidth;
    return {width, extra / 2u, extra - extra / 2u};
}

// Convert a host drawable aspect ratio into a logical GBA view width while
// keeping the authentic 160-line height. Narrower-than-native windows never
// crop the game; wider windows reveal more horizontal content up to game_max.
inline std::uint32_t resize_driven_view_width(int drawable_width,
                                              int drawable_height,
                                              std::uint32_t game_max_width,
                                              std::uint32_t engine_max_width) {
    constexpr std::uint32_t kNativeWidth = 240;
    constexpr std::uint32_t kNativeHeight = 160;
    const std::uint32_t maximum = std::clamp(
        game_max_width, kNativeWidth,
        std::max(kNativeWidth, engine_max_width));
    if (drawable_width <= 0 || drawable_height <= 0) return kNativeWidth;

    // Round to the nearest logical pixel. Use 64-bit arithmetic so very large
    // desktop dimensions cannot overflow before the clamp.
    const std::uint64_t scaled =
        static_cast<std::uint64_t>(drawable_width) * kNativeHeight;
    const std::uint64_t rounded =
        (scaled + static_cast<std::uint64_t>(drawable_height) / 2u) /
        static_cast<std::uint64_t>(drawable_height);
    return static_cast<std::uint32_t>(
        std::clamp<std::uint64_t>(rounded, kNativeWidth, maximum));
}

inline ViewGeometry resize_driven_view_geometry(int drawable_width, int drawable_height,
                                                std::uint32_t game_max_width,
                                                std::uint32_t game_max_height,
                                                std::uint32_t engine_max_width,
                                                std::uint32_t engine_max_height) {
    const auto width = resize_driven_view_width(drawable_width, drawable_height,
                                                game_max_width, engine_max_width);
    auto result = resolve_view_geometry(width, game_max_width, false, engine_max_width);
    if (drawable_width > 0 && drawable_height > 0 && width == 240) {
        const auto maximum = std::clamp(game_max_height, 160u, std::max(160u, engine_max_height));
        const auto height = (std::uint64_t(drawable_height) * 240 + drawable_width / 2) / drawable_width;
        result.height = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(height, 160, maximum));
        result.extra_top = (result.height - 160) / 2;
        result.extra_bottom = result.height - 160 - result.extra_top;
    }
    return result;
}

// ---- Aspect + zoom ("FOV") view model ---------------------------------------
// A player-facing view request is an aspect mode plus a zoom factor z:
//   * z == 1   native scale: the logical height is 160 (or wider for aspects
//              narrower than 3:2) and the width follows the aspect;
//   * z <  1   zoom OUT: the logical surface grows to round(160/z) rows and the
//              matching width, so more of the world is visible. Every extra
//              row/column still needs game-authored margin content; the result
//              is clamped to the game's opted-in ceilings, so a game that never
//              raised RunOptions::max_view_width / max_view_height stays 240x160;
//   * z >  1   zoom IN: the logical surface stays at its z == 1 size and the
//              host crops the centre (crop_width x crop_height) when presenting.
//              That works for every game because it never changes emulation.
// The aspect always wins over the zoom when a ceiling is reached, so the image
// is never stretched.
enum ViewAspectMode : int {
    kViewAspectNative = 0,   // 3:2, the GBA's own shape
    kViewAspect16x9 = 1,
    kViewAspect21x9 = 2,
    kViewAspect32x9 = 3,
    kViewAspectFitWindow = 4,  // follow the live drawable aspect
    kViewAspectCount = 5,
};

constexpr double kViewZoomMin = 0.5;
constexpr double kViewZoomMax = 2.0;

struct ZoomViewGeometry {
    ViewGeometry geometry;      // logical surface the PPU renders
    std::uint32_t crop_width = 0;   // 0 = present the whole surface
    std::uint32_t crop_height = 0;
    std::uint32_t unzoomed_width = 240;   // z == 1 surface for this aspect
    std::uint32_t unzoomed_height = 160;
    bool clamped = false;       // a ceiling reduced the requested area
};

inline double view_aspect_ratio(int aspect_mode, int drawable_width,
                                int drawable_height) {
    switch (aspect_mode) {
        case kViewAspect16x9: return 16.0 / 9.0;
        case kViewAspect21x9: return 21.0 / 9.0;
        case kViewAspect32x9: return 32.0 / 9.0;
        case kViewAspectFitWindow:
            if (drawable_width > 0 && drawable_height > 0)
                return static_cast<double>(drawable_width) / drawable_height;
            return 1.5;
        default: return 1.5;
    }
}

inline std::uint32_t round_to_u32(double v) {
    return v <= 0.0 ? 0u : static_cast<std::uint32_t>(v + 0.5);
}

// Pure policy: aspect + zoom -> logical geometry (+ host crop for zoom-in).
// game_max_* are the game's opted-in ceilings (RunOptions::max_view_width and
// RunOptions::max_view_height), engine_max_* the PPU framebuffer capacity.
inline ZoomViewGeometry zoom_view_geometry(int aspect_mode, double zoom,
                                           int drawable_width, int drawable_height,
                                           std::uint32_t game_max_width,
                                           std::uint32_t game_max_height,
                                           std::uint32_t engine_max_width,
                                           std::uint32_t engine_max_height) {
    constexpr std::uint32_t kW = 240, kH = 160;
    if (!(zoom >= kViewZoomMin)) zoom = kViewZoomMin;   // also catches NaN
    if (zoom > kViewZoomMax) zoom = kViewZoomMax;
    double aspect = view_aspect_ratio(aspect_mode, drawable_width, drawable_height);
    if (!(aspect > 0.1)) aspect = 1.5;
    if (aspect > 8.0) aspect = 8.0;

    const std::uint32_t max_w = std::clamp(game_max_width, kW, std::max(kW, engine_max_width));
    const std::uint32_t max_h = std::clamp(game_max_height, kH, std::max(kH, engine_max_height));

    // Fit a W x H surface of the requested aspect inside the ceilings while
    // never going below the native 240x160 on either axis.
    auto fit = [&](double want_w, double want_h, bool* clamped) {
        std::uint32_t w = std::max(kW, round_to_u32(want_w));
        std::uint32_t h = std::max(kH, round_to_u32(want_h));
        if (w > max_w) {
            w = max_w;
            h = std::max(kH, round_to_u32(w / aspect));
            if (clamped) *clamped = true;
        }
        if (h > max_h) {
            h = max_h;
            w = std::clamp(round_to_u32(h * aspect), kW, max_w);
            if (clamped) *clamped = true;
        }
        return std::pair<std::uint32_t, std::uint32_t>{w, h};
    };

    // Native-scale surface for this aspect: 160 rows for landscape aspects,
    // 240 columns (and more rows) for aspects narrower than 3:2.
    const double base_w = aspect >= 1.5 ? kH * aspect : static_cast<double>(kW);
    const double base_h = aspect >= 1.5 ? static_cast<double>(kH) : kW / aspect;

    ZoomViewGeometry out;
    bool base_clamped = false;
    const auto base = fit(base_w, base_h, &base_clamped);
    out.unzoomed_width = base.first;
    out.unzoomed_height = base.second;

    std::pair<std::uint32_t, std::uint32_t> size = base;
    out.clamped = base_clamped;
    if (zoom < 1.0) {
        bool zc = false;
        size = fit(base_w / zoom, base_h / zoom, &zc);
        out.clamped = out.clamped || zc;
    } else if (zoom > 1.0) {
        out.crop_width = std::max<std::uint32_t>(1u, round_to_u32(base.first / zoom));
        out.crop_height = std::max<std::uint32_t>(1u, round_to_u32(base.second / zoom));
        // Keep the crop exactly centred on the native picture (even margins).
        if (((base.first - out.crop_width) & 1u) != 0) ++out.crop_width;
        if (((base.second - out.crop_height) & 1u) != 0) ++out.crop_height;
        if (out.crop_width >= base.first && out.crop_height >= base.second) {
            out.crop_width = 0;
            out.crop_height = 0;
        }
    }
    out.geometry.width = size.first;
    out.geometry.height = size.second;
    const std::uint32_t extra_x = size.first - kW;
    const std::uint32_t extra_y = size.second - kH;
    out.geometry.extra_left = extra_x / 2u;
    out.geometry.extra_right = extra_x - extra_x / 2u;
    out.geometry.extra_top = extra_y / 2u;
    out.geometry.extra_bottom = extra_y - extra_y / 2u;
    return out;
}

}  // namespace gbarecomp
