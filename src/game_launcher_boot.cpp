// game_launcher_boot.cpp — the settings saved in config.ini, before the game.
//
// The only TU in this repo compiled with RECOMP_LAUNCHER + the recomp-ui
// include dirs (via the game_launcher_ui static lib recomp_target_launcher_ui
// wires up, which also supplies the menu bar's ImGui core). It uses the
// settings half of gbarecomp's launcher_seam.h; the launcher window itself
// went out in round 45 (it offered rewind and save states).

#include "launcher_seam.h"

#include "game_launcher_boot.h"
#include "test_tools.h"

// Boot straight into the game: the persisted [Launcher] settings in config.ini
// (scale, fullscreen, volume, filters, screen) are loaded and turned into
// run_game arguments, exactly like the seam's own `skip_launcher = 1` path.
// Runs that name their ROM (and the tests' headless ones) pass untouched.
void game_settings_preboot(std::vector<std::string>& args,
                           const gbarecomp::RunOptions& opts) {
    using namespace gbarecomp_seam;

    bool untouched = false;
    {
        std::vector<std::string> filtered;
        filtered.reserve(args.size());
        for (size_t i = 0; i < args.size(); ++i) {
            const std::string& s = args[i];
            // (old shortcuts: there is no launcher window any more)
            if (i > 0 && (s == "--launcher" || s == "--no-launcher")) continue;
            if (i > 0 && (s == "--rom" || s == "--help" || s == "-h")) untouched = true;
#if GBARECOMP_TEST_TOOLS
            if (i > 0 && (s == "--tcp" || s == "--steps" || s == "--frames" ||
                          s == "--no-window" || s == "--dump-bmp" ||
                          s == "--dump-png" || s == "--load-state"))
                untouched = true;
#endif
            filtered.push_back(s);
        }
        args.swap(filtered);
    }
    if (untouched) return;

    const std::string dir = exe_dir(args);
    std::filesystem::path cfg_file(
        (opts.launcher_config_filename && opts.launcher_config_filename[0])
            ? opts.launcher_config_filename : "config.ini");
    if (!cfg_file.is_absolute()) cfg_file = std::filesystem::path(dir) / cfg_file;

    SeamConfig cfg;
    seam_config_load(cfg_file.string(), &cfg);
    if (cfg.sharp_filter < 0)
        cfg.sharp_filter = opts.launcher_default_sharp_filter ? 1 : 0;
    if (cfg.affine_filter < 0)
        cfg.affine_filter = opts.launcher_default_affine_filter ? 1 : 0;
    seam_append_setting_args(args, cfg, opts);
}
