// save_seams_tests: battery-save seams for games (save_seams.h), GbaSave
// flash ranges, and config.ini persistence (ini_section.h).
#include "gba_save.h"
#include "ini_section.h"
#include "save_seams.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "save_seams_tests: FAIL %s\n", what);
    ++g_failures;
}

std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void spit(const std::filesystem::path& p, const std::string& s) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
}

void test_save_path() {
    using gbarecomp::derive_battery_save_path;
    check(derive_battery_save_path("x/custom.sav", "roms/game.gba") == "x/custom.sav",
          "explicit save path wins");
    check(std::filesystem::path(derive_battery_save_path("", "roms/game.gba")) ==
              std::filesystem::path("roms/game.sav"),
          "derived <rom>.sav");
    check(derive_battery_save_path("", "").empty(), "no rom, no path");
    check(gbarecomp::runtime_save_path().empty(), "save path empty before run_game");
    gbarecomp::runtime_set_save_path("D:/a b/mother3_ptbr.sav");
    check(gbarecomp::runtime_save_path() == "D:/a b/mother3_ptbr.sav", "save path round trip");
}

void test_restore_generation() {
    const auto g0 = gbarecomp::runtime_restore_generation();
    gbarecomp::runtime_note_restore();
    gbarecomp::runtime_note_restore();
    check(gbarecomp::runtime_restore_generation() == g0 + 2, "restore generation bumps");
}

void test_flash_ranges() {
    gba::GbaSave chip;
    std::uint8_t b[4] = {1, 2, 3, 4};
    check(!chip.write_flash_range(0, b, 4), "write refused without flash");
    check(!chip.read_flash_range(0, b, 4), "read refused without flash");
    chip.configure_flash(0x10000);
    std::vector<std::uint8_t> img(0x10000, 0xFF);
    check(chip.load_flash_bytes(img.data(), img.size()), "load image");
    check(!chip.dirty(), "clean after load");
    bool changed = true;
    check(chip.write_flash_range(0x4000, img.data(), 16, &changed), "identical write ok");
    check(!changed && !chip.dirty(), "identical write keeps dirty clear");
    check(chip.write_flash_range(0xFFFC, b, 4, &changed), "write at the end");
    check(changed && chip.dirty(), "changed write sets dirty");
    std::uint8_t r[4] = {};
    check(chip.read_flash_range(0xFFFC, r, 4) && std::memcmp(r, b, 4) == 0, "read back");
    check(chip.flash_bytes()[0xFFFD] == 2, "bytes visible in flash_bytes");
    check(!chip.write_flash_range(0xFFFD, b, 4), "write past the end refused");
    check(!chip.read_flash_range(0x10000, r, 1), "read past the end refused");
    check(chip.write_flash_range(0x10000, nullptr, 0), "empty write at the end ok");
}

void test_keep_live_chip() {
    gba::GbaSave chip;
    chip.configure_flash(0x10000);
    std::vector<std::uint8_t> live(0x10000, 0x11), state(0x10000, 0x22);
    chip.load_flash_bytes(live.data(), live.size());
    std::uint8_t one = 0x33;
    chip.write_flash_range(5, &one, 1);   // live chip dirty (an unflushed save)
    auto load_state = [&] { return chip.load_flash_bytes(state.data(), state.size()); };

    check(gbarecomp::run_restore_keeping_battery(chip, true, load_state), "keep: load ok");
    check(chip.flash_bytes()[0] == 0x11 && chip.flash_bytes()[5] == 0x33, "keep: live bytes back");
    check(chip.dirty(), "keep: live dirty flag back");

    check(gbarecomp::run_restore_keeping_battery(chip, false, load_state), "off: load ok");
    check(chip.flash_bytes()[0] == 0x22 && !chip.dirty(), "off: the state's chip");

    chip.load_flash_bytes(live.data(), live.size());
    check(!gbarecomp::run_restore_keeping_battery(chip, true, [] { return false; }),
          "failed load reported");
    check(chip.flash_bytes()[0] == 0x11, "failed load leaves the chip");
}

int g_value[2] = {1, 0};
int ui_set(const char* key, int v) {
    if (!std::strcmp(key, "game.a")) { g_value[0] = v; return 1; }
    if (!std::strcmp(key, "game.b")) { g_value[1] = v; return 1; }
    return 0;
}
int ui_get(const char* key, int* v) {
    if (!std::strcmp(key, "game.a")) { *v = g_value[0]; return 1; }
    if (!std::strcmp(key, "game.b")) { *v = g_value[1]; return 1; }
    return 0;
}

void test_ini() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "gbarecomp_save_seams_test";
    fs::create_directories(dir);
    const fs::path ini = dir / "config.ini";
    // The user's layout: [Launcher], [Enhancements], then a second [Launcher].
    spit(ini,
         "[Launcher]\nscale = 3\nscreen = unlit\n\n"
         "[Enhancements]\naspect = 16:9\n# comment\nvsync = 1\n\n"
         "[Launcher]\nscreen = raw\n");
    auto l = gbarecomp::ini_read_section(ini.string(), "Launcher");
    check(l["screen"] == "raw" && l["scale"] == "3", "duplicate sections merge, later wins");
    check(gbarecomp::ini_update_section(ini.string(), "Launcher",
                                        {{"screen", "classic"}, {"volume", "50"}}),
          "update Launcher");
    l = gbarecomp::ini_read_section(ini.string(), "Launcher");
    check(l["screen"] == "classic", "update edits the line a reader honours");
    check(l["volume"] == "50" && l["scale"] == "3", "missing key added, others kept");
    const std::string text = slurp(ini);
    check(text.find("screen = unlit") != std::string::npos, "shadowed line untouched");
    check(text.find("# comment") != std::string::npos, "comments kept");
    check(text.rfind("volume = 50") > text.rfind("[Launcher]"), "new key in the last block");

    static const gbarecomp::PersistedBool items[] = {
        {"game.a", "autosave"}, {"game.b", ""}, {"game.c", "missing"}};
    g_value[0] = 1;
    check(gbarecomp::ini_store_persisted_bools(ini.string(), "Enhancements", items, 3, ui_get),
          "store persisted bools");
    auto e = gbarecomp::ini_read_section(ini.string(), "Enhancements");
    check(e["autosave"] == "1" && e["aspect"] == "16:9" && e["vsync"] == "1",
          "persisted key written beside the engine keys");
    check(e.find("game.b") == e.end() && e.find("") == e.end(), "unpersisted item not written");
    check(gbarecomp::ini_update_section(ini.string(), "Enhancements", {{"autosave", "0"}}),
          "flip in file");
    g_value[0] = 1;
    check(gbarecomp::ini_apply_persisted_bools(ini.string(), "Enhancements", items, 3, ui_set) == 1,
          "one persisted value applied");
    check(g_value[0] == 0 && g_value[1] == 0, "applied value read back from config.ini");
    l = gbarecomp::ini_read_section(ini.string(), "Launcher");
    check(l["screen"] == "classic", "Launcher untouched by Enhancements writes");

    // No [Enhancements] yet: the section is appended.
    const fs::path ini2 = dir / "fresh.ini";
    spit(ini2, "[Launcher]\nscale = 2\n");
    check(gbarecomp::ini_store_persisted_bools(ini2.string(), "Enhancements", items, 3, ui_get),
          "store into a file without the section");
    e = gbarecomp::ini_read_section(ini2.string(), "Enhancements");
    check(e["autosave"] == "0", "section appended with the value");
    check(gbarecomp::ini_read_section(ini2.string(), "Launcher")["scale"] == "2", "rest kept");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

const char* g_guard_reason = nullptr;
const char* test_guard() { return g_guard_reason; }

void test_capture_guard() {
    check(gbarecomp::runtime_state_capture_blocked() == nullptr, "no guard: never blocked");
    gbarecomp::runtime_set_state_capture_guard(test_guard);
    check(gbarecomp::runtime_state_capture_blocked() == nullptr, "guard clear");
    g_guard_reason = "chained call in flight";
    const char* why = gbarecomp::runtime_state_capture_blocked();
    check(why && std::strcmp(why, "chained call in flight") == 0, "guard reason passed through");
    gbarecomp::runtime_set_state_capture_guard(nullptr);
    check(gbarecomp::runtime_state_capture_blocked() == nullptr, "guard removed");
    g_guard_reason = nullptr;
}

void test_notices() {
    std::vector<gbarecomp::RuntimeNotice> got;
    check(gbarecomp::runtime_take_notices(&got) == 0 && got.empty(), "no notices at start");
    gbarecomp::runtime_post_notice("");   // ignored
    gbarecomp::runtime_post_notice("Save 07 not written", 5.0f);
    gbarecomp::runtime_post_notice("second", 0.0f);
    check(gbarecomp::runtime_take_notices(&got) == 2, "two notices drained");
    check(got.size() == 2 && got[0].text == "Save 07 not written" && got[0].seconds == 5.0f,
          "notice text and duration kept");
    check(got.size() == 2 && got[1].seconds == 4.0f, "non-positive duration -> default");
    check(gbarecomp::runtime_take_notices(nullptr) == 0, "queue empty after drain");
    for (int i = 0; i < 20; ++i) gbarecomp::runtime_post_notice("n" + std::to_string(i));
    got.clear();
    check(gbarecomp::runtime_take_notices(&got) == 16, "queue bounded at 16");
    check(!got.empty() && got.front().text == "n4" && got.back().text == "n19", "oldest dropped first");
}

int main() {
    test_save_path();
    test_restore_generation();
    test_capture_guard();
    test_notices();
    test_flash_ranges();
    test_keep_live_chip();
    test_ini();
    if (g_failures) {
        std::fprintf(stderr, "save_seams_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("save_seams_tests: ok\n");
    return 0;
}
