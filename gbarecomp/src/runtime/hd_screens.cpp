// hd_screens.cpp â€” see hd_screens.h.

#include "hd_screens.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <system_error>

// A private, static stb_image (PNG only), the same arrangement recomp-ui uses
// (launcher_gl.c, recomp_emoji_flags.c): never a second public implementation.
#if defined(__has_include)
#if __has_include("third_party/stb_image.h")
#define GBARECOMP_HD_HAVE_STB 1
#endif
#endif
#if defined(GBARECOMP_HD_HAVE_STB)
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_FAILURE_STRINGS
#include "third_party/stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#endif

namespace gbarecomp {
namespace {

// UTF-8 <-> path (std::u8string is char8_t under C++20).
std::filesystem::path upath(const std::string& s) {
#if defined(__cpp_char8_t)
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
#else
    return std::filesystem::u8path(s);
#endif
}

std::string ustr(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string strip_comment(const std::string& s) {
    // ';' or '#' starts a comment anywhere on the line (file names with
    // either character are not supported).
    const auto p = s.find_first_of(";#");
    return p == std::string::npos ? s : s.substr(0, p);
}

using Section = std::map<std::string, std::string>;

std::map<std::string, Section> read_ini(const std::filesystem::path& path, bool* found) {
    std::map<std::string, Section> out;
    std::ifstream f(path, std::ios::binary);
    *found = static_cast<bool>(f);
    std::string line, current;
    bool first = true;
    while (std::getline(f, line)) {
        if (first) {
            first = false;
            if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF)
                line.erase(0, 3);  // UTF-8 BOM (Notepad)
        }
        const std::string t = trim(strip_comment(line));
        if (t.empty()) continue;
        if (t.front() == '[') {
            const auto close = t.find(']');
            current = close == std::string::npos ? std::string() : trim(t.substr(1, close - 1));
            std::transform(current.begin(), current.end(), current.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            out[current];
            continue;
        }
        const auto eq = t.find('=');
        if (eq == std::string::npos || current.empty()) continue;
        std::string key = trim(t.substr(0, eq));
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        out[current][key] = trim(t.substr(eq + 1));
    }
    return out;
}

bool parse_rect(const std::string& s, int* x, int* y, int* w, int* h) {
    std::string t = s;
    std::replace(t.begin(), t.end(), ',', ' ');
    return std::sscanf(t.c_str(), "%d %d %d %d", x, y, w, h) == 4;
}

// PNG IHDR dimensions without decoding (manifest validation at startup).
bool png_size(const std::filesystem::path& path, int* w, int* h) {
    std::ifstream f(path, std::ios::binary);
    unsigned char hdr[24] = {};
    if (!f.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) return false;
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (!std::equal(sig, sig + 8, hdr) || hdr[12] != 'I' || hdr[13] != 'H' ||
        hdr[14] != 'D' || hdr[15] != 'R')
        return false;
    auto be32 = [&](int o) {
        return (int(hdr[o]) << 24) | (int(hdr[o + 1]) << 16) | (int(hdr[o + 2]) << 8) | int(hdr[o + 3]);
    };
    *w = be32(16);
    *h = be32(20);
    return *w > 0 && *h > 0;
}

}  // namespace

HdScreenSet::~HdScreenSet() {
    if (decoder_.joinable()) decoder_.join();
    for (int i = 0; i < count_; ++i) {
#if defined(GBARECOMP_HD_HAVE_STB)
        if (images_[i].rgba) stbi_image_free(images_[i].rgba);
#endif
        images_[i].rgba = nullptr;
    }
    delete[] images_;
}

void HdScreenSet::configure(const HdScreenCatalog& catalog, const std::string& exe_dir) {
    count_ = std::max(0, catalog.count);
    images_ = new HdScreenImage[count_ > 0 ? count_ : 1];
    // exe_dir is the runtime's native narrow path (argv[0]); the catalog
    // and manifest strings are UTF-8.
    std::filesystem::path dir = std::filesystem::path(exe_dir);
    dir /= upath(catalog.dir ? catalog.dir : "assets/hd");
    dir = dir.lexically_normal();
    folder_ = ustr(dir);
    bool have_manifest = false;
    const std::filesystem::path manifest_fs =
        dir / upath(catalog.manifest ? catalog.manifest : "manifest.ini");
    const std::string manifest_path = ustr(manifest_fs);
    const auto ini = read_ini(manifest_fs, &have_manifest);
    int usable = 0;
    for (int i = 0; i < count_; ++i) {
        const HdScreenDesc& d = catalog.screens[i];
        HdScreenImage& im = images_[i];
        im.id = d.id ? d.id : "";
        im.anchored = d.anchored;
        std::string lid = im.id;
        std::transform(lid.begin(), lid.end(), lid.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::string file = d.default_file ? d.default_file : "";
        const auto sec = ini.find(lid);
        if (sec != ini.end()) {
            const auto f = sec->second.find("file");
            if (f != sec->second.end()) file = f->second;
            const auto r = sec->second.find("region");
            if (r != sec->second.end()) {
                im.has_region = parse_rect(r->second, &im.rx, &im.ry, &im.rw, &im.rh);
                if (!im.has_region)
                    std::fprintf(stderr, "[gbarecomp:hd] %s: region '%s' is not x,y,w,h\n",
                                 im.id.c_str(), r->second.c_str());
            }
        }
        if (file.empty()) continue;
        const std::filesystem::path fs_path = dir / upath(file);
        const std::string path = ustr(fs_path);
        int w = 0, h = 0;
        if (!png_size(fs_path, &w, &h)) {
            std::error_code ec;
            if (std::filesystem::exists(fs_path, ec))
                std::fprintf(stderr, "[gbarecomp:hd] %s: '%s' is not a PNG file\n",
                             im.id.c_str(), path.c_str());
            continue;
        }
        im.path = path;
        im.file = fs_path;
        im.width = w;
        im.height = h;
        if (!im.has_region) {
            im.rx = im.ry = 0;
            im.rw = w;
            im.rh = h;
        } else {
            // Clamp the region to the image.
            im.rx = std::clamp(im.rx, 0, w - 1);
            im.ry = std::clamp(im.ry, 0, h - 1);
            im.rw = std::clamp(im.rw, 1, w - im.rx);
            im.rh = std::clamp(im.rh, 1, h - im.ry);
        }
        if (im.anchored && !im.has_region) {
            std::fprintf(stderr, "[gbarecomp:hd] %s: '%s' needs 'region = x, y, w, h' in %s "
                         "(the part of the image that replaces the native one); not shown\n",
                         im.id.c_str(), file.c_str(), manifest_path.c_str());
            continue;
        }
        im.usable = true;
        ++usable;
    }
    std::fprintf(stderr, "[gbarecomp:hd] %d of %d screen image(s) in %s (manifest %s)%s\n",
                 usable, count_, folder_.c_str(), have_manifest ? "found" : "absent: default names",
#if defined(GBARECOMP_HD_HAVE_STB)
                 ""
#else
                 " [no PNG decoder in this build]"
#endif
    );
    for (int i = 0; i < count_; ++i) {
        const HdScreenImage& im = images_[i];
        if (!im.usable) continue;
        std::fprintf(stderr, "[gbarecomp:hd]   %s <- %s (%dx%d, region %d,%d %dx%d)\n",
                     im.id.c_str(), im.path.c_str(), im.width, im.height, im.rx, im.ry, im.rw, im.rh);
    }
}

int HdScreenSet::usable_count() const {
    int n = 0;
    for (int i = 0; i < count_; ++i) n += images_[i].usable ? 1 : 0;
    return n;
}

void HdScreenSet::decode_all() {
    for (int i = 0; i < count_; ++i) {
        HdScreenImage& im = images_[i];
        if (!im.usable) {
            im.decoded.store(true, std::memory_order_release);
            continue;
        }
#if defined(GBARECOMP_HD_HAVE_STB)
        FILE* f = nullptr;
#if defined(_WIN32)
        f = _wfopen(im.file.wstring().c_str(), L"rb");
#else
        f = std::fopen(im.file.c_str(), "rb");
#endif
        int w = 0, h = 0, comp = 0;
        unsigned char* px = f ? stbi_load_from_file(f, &w, &h, &comp, 4) : nullptr;
        if (f) std::fclose(f);
        if (px && (w != im.width || h != im.height)) {
            stbi_image_free(px);
            px = nullptr;
        }
        im.rgba = px;
        if (!px)
            std::fprintf(stderr, "[gbarecomp:hd] %s: could not decode %s\n", im.id.c_str(), im.path.c_str());
#endif
        im.decoded.store(true, std::memory_order_release);
    }
}

void HdScreenSet::start_decoding() {
    if (decoder_.joinable() || usable_count() == 0) {
        for (int i = 0; i < count_; ++i)
            if (!images_[i].usable) images_[i].decoded.store(true, std::memory_order_release);
        return;
    }
    decoder_ = std::thread([this]() { decode_all(); });
}

void HdScreenSet::release_pixels(int index) {
    HdScreenImage* im = image(index);
    if (!im || !im->decoded.load(std::memory_order_acquire) || !im->rgba) return;
#if defined(GBARECOMP_HD_HAVE_STB)
    stbi_image_free(im->rgba);
#endif
    im->rgba = nullptr;
}

}  // namespace gbarecomp
