// ini_section.h -- the small config.ini reader/updater the runtime menu bar
// uses, shared so a game can read its own [Enhancements] keys at start (a
// headless run has no menu bar) and so the update rules have a test.
//
// A file may repeat a section header (the user's config.ini has two
// [Launcher] blocks). Reading merges every block of the section, later
// lines winning; updating rewrites each key on the LAST line that defines it
// (the line a reader honours) and adds missing keys to the end of the last
// block, so a value written is always the value read back. Every other line,
// section and comment is preserved.
#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace gbarecomp {

std::map<std::string, std::string> ini_read_section(const std::string& path,
                                                    const char* section);
bool ini_update_section(const std::string& path, const char* section,
                        const std::vector<std::pair<std::string, std::string>>& kv);

// "1"/"true"/"yes"/"on" (or any non-zero number) = true; empty = fallback.
bool ini_parse_bool(const std::string& value, bool fallback);

// Game BOOL settings persisted under [Enhancements] (RunOptions::
// ui_extra_persist_keys). `game_key` is the key the game's ui_get/ui_set
// answer; `persist_key` the config.ini key. Entries with a null or empty
// persist_key are skipped.
struct PersistedBool {
    const char* game_key = nullptr;
    const char* persist_key = nullptr;
};
// Applies every persisted value present in [section] through `set`.
// Returns how many were applied.
int ini_apply_persisted_bools(const std::string& path, const char* section,
                              const PersistedBool* items, std::size_t count,
                              int (*set)(const char* key, int value));
// Writes the current value (from `get`) of every persisted item to [section].
bool ini_store_persisted_bools(const std::string& path, const char* section,
                               const PersistedBool* items, std::size_t count,
                               int (*get)(const char* key, int* value_out));

}  // namespace gbarecomp
