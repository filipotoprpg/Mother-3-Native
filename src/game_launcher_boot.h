// game_launcher_boot.h — the saved settings, applied before the game starts.
//
// Implemented in game_launcher_boot.cpp, which is compiled into the isolated
// game_launcher_ui static lib (see CMakeLists) so the recomp-ui sources and
// the RECOMP_LAUNCHER define never touch the generated/*.c compile flags.

#pragma once

#include <string>
#include <vector>

#include "runtime.h"

// main.cpp calls this before gbarecomp::run_game(): `args` leaves extended by
// the settings saved in config.ini [Launcher].
void game_settings_preboot(std::vector<std::string>& args,
                           const gbarecomp::RunOptions& opts);
