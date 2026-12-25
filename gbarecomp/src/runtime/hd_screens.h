// hd_screens.h — opt-in host-side "HD screen" overlay.
//
// A game can replace a few full-screen pictures (boot warnings, company logos,
// a title logo) with high-resolution images that the PLAYER supplies at run
// time. The engine never ships, draws or derives any picture: it loads PNG
// files named by a small manifest from a folder next to the executable and
// shows them at window resolution over the game picture (under the menu bar).
//
// It is presentation only. The guest keeps running its own screens with their
// own timing and input; nothing here reads input or writes guest memory, and
// the native 240x160 framebuffer (TCP screenshot, frame hashes) is unchanged.
//
// The game owns the policy: once per emulated frame (frame start, the same
// point as RunOptions::extended_view_frame) its HdScreenCatalog::frame
// callback says which screen (if any) is on the native picture and how far
// the native fade has gone, so the HD image fades in and out with the
// original frame by frame. A screen whose image is missing, or the player's
// "off" setting, leaves the original picture.
//
// Manifest (<exe dir>/<catalog dir>/<catalog manifest>, INI):
//
//   [<screen id>]
//   file = some_image.png      ; relative to the manifest's folder
//   region = x, y, w, h        ; optional: only this rectangle of the image
//                              ; (image pixels). Required by screens the game
//                              ; anchors to a native rectangle (title logo).
//
// A screen without a manifest section uses its catalog default file name.
// Lines starting with ';' or '#' are comments.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

namespace gbarecomp {

struct ExtendedViewFrameInfo;

// One screen the game can recognise.
struct HdScreenDesc {
    const char* id = nullptr;            // manifest section name
    const char* default_file = nullptr;  // used when the manifest has no section
    // true: the game places this screen in a rectangle of the native picture
    // (HdScreenFrame::anchor_*) and a manifest `region` is required.
    bool anchored = false;
};

// The game's answer for one frame.
struct HdScreenFrame {
    int screen = -1;   // catalog index; -1 = no HD screen this frame
    // Native fade over the picture (GBA brightness / palette fades): after the
    // image is drawn, `fade_rgb` is laid over it with alpha `fade` (0 = none,
    // 1 = solid colour). This reproduces BLDY-style and palette fades to a
    // colour exactly (p' = p + (c - p) * fade).
    float fade = 0.0f;
    std::uint32_t fade_rgb = 0xFFFFFF;
    // Anchored screens: the rectangle of the NATIVE 240x160 picture the image
    // (its manifest region) replaces, in native pixels. The region is scaled
    // uniformly to fit inside it, centred, over a fill of `backing_rgb` that
    // covers the whole rectangle (the native pixels under it). Ignored for
    // full screens, which are letterboxed to the whole presented picture.
    float anchor_x = 0.0f, anchor_y = 0.0f, anchor_w = 0.0f, anchor_h = 0.0f;
    std::uint32_t backing_rgb = 0x000000;
    // Anchored screens: continue each native row's edge pixels (columns 0
    // and 239 of the presented native picture) across the side margins, so a
    // native full-width field/band (e.g. a white flash with letterbox bars)
    // spans the wide output. Colours come from the presented frame itself.
    bool extend_edges = false;
};

struct HdScreenCatalog {
    const HdScreenDesc* screens = nullptr;
    int count = 0;
    const char* dir = "assets/hd/boot";      // relative to the executable
    const char* manifest = "manifest.ini";   // inside `dir`
    // [Enhancements] key of the player's on/off setting (default on).
    const char* setting_key = "hd_screens";
    // Vídeo menu label (UTF-8) and tooltip.
    const char* menu_label = "Telas em HD";
    const char* menu_help = nullptr;
    // Frame-start policy. Returns false (or out->screen < 0) for "no HD
    // screen". `info` is the runtime's read-only frame info (IO registers,
    // native placement); guest memory is read through active_bus().
    bool (*frame)(const ExtendedViewFrameInfo* info, HdScreenFrame* out) = nullptr;
};

// ---- runtime-internal ------------------------------------------------------
// One loaded screen image (RGBA8, straight alpha), shared with the window.
struct HdScreenImage {
    std::string id;
    std::string path;       // resolved file path, UTF-8 for logs ("" = none)
    std::filesystem::path file;
    bool anchored = false;
    bool has_region = false;
    int rx = 0, ry = 0, rw = 0, rh = 0;   // source rectangle (whole image if !has_region)
    int width = 0, height = 0;
    unsigned char* rgba = nullptr;        // owned; released once uploaded
    bool usable = false;                  // file present (and region valid when anchored)
    // Set (release) by the decoder once rgba is final (nullptr = decode failed).
    std::atomic<bool> decoded{false};
};

class HdScreenSet {
public:
    HdScreenSet() = default;
    ~HdScreenSet();
    HdScreenSet(const HdScreenSet&) = delete;
    HdScreenSet& operator=(const HdScreenSet&) = delete;

    // Reads the manifest and checks which files exist (no decoding yet).
    void configure(const HdScreenCatalog& catalog, const std::string& exe_dir);
    // Decodes every usable image on a background thread; the window uploads
    // each one when it is first needed and decoded.
    void start_decoding();
    int count() const { return count_; }
    int usable_count() const;
    HdScreenImage* image(int index) { return index >= 0 && index < count_ ? &images_[index] : nullptr; }
    const std::string& folder() const { return folder_; }
    // Frees an image's pixels after the window uploaded them.
    void release_pixels(int index);

private:
    void decode_all();
    HdScreenImage* images_ = nullptr;
    int count_ = 0;
    std::string folder_;
    std::thread decoder_;
};

// Per-frame state handed from the frame-start policy to the window.
struct HdScreenPresent {
    bool active = false;
    HdScreenFrame frame;
    // Native placement in the logical surface this frame (surface pixels).
    int native_left = 0, native_top = 0;
};

}  // namespace gbarecomp
