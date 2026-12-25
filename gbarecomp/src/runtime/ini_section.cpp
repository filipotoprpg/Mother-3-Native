#include "ini_section.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace gbarecomp {
namespace {

std::string trim_copy(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> read_lines(const std::string& path) {
    std::vector<std::string> lines;
    std::ifstream f(path, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

bool is_header(const std::string& line, std::string* name) {
    const std::string t = trim_copy(line);
    if (t.size() < 2 || t.front() != '[') return false;
    const auto close = t.find(']');
    if (close == std::string::npos) return false;
    if (name) *name = t.substr(1, close - 1);
    return true;
}

bool write_lines(const std::string& path, const std::vector<std::string>& lines) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        for (const auto& l : lines) f << l << "\n";
        if (!f) return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        // Fall back to an in-place rewrite (e.g. a filesystem without
        // replace-on-rename).
        std::filesystem::remove(tmp, ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        for (const auto& l : lines) f << l << "\n";
        if (!f) return false;
    }
    return true;
}

}  // namespace

std::map<std::string, std::string> ini_read_section(const std::string& path,
                                                    const char* section) {
    std::map<std::string, std::string> out;
    bool in = false;
    for (const auto& line : read_lines(path)) {
        std::string name;
        if (is_header(line, &name)) {
            in = name == section;
            continue;
        }
        if (!in) continue;
        const std::string t = trim_copy(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        out[trim_copy(t.substr(0, eq))] = trim_copy(t.substr(eq + 1));
    }
    return out;
}

bool ini_update_section(const std::string& path, const char* section,
                        const std::vector<std::pair<std::string, std::string>>& kv) {
    std::vector<std::string> lines = read_lines(path);
    // Last line defining each key inside any block of the section, and the
    // last content line of the last block (where missing keys go).
    std::vector<int> key_line(kv.size(), -1);
    int last_block_content = -1;
    bool in = false;
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
        std::string name;
        if (is_header(lines[i], &name)) {
            in = name == section;
            if (in) last_block_content = i;
            continue;
        }
        if (!in) continue;
        const std::string t = trim_copy(lines[i]);
        if (t.empty()) continue;
        last_block_content = i;
        if (t[0] == '#' || t[0] == ';') continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim_copy(t.substr(0, eq));
        for (std::size_t k = 0; k < kv.size(); ++k)
            if (kv[k].first == key) key_line[k] = i;
    }
    std::vector<std::string> extra;
    for (std::size_t k = 0; k < kv.size(); ++k) {
        if (key_line[k] >= 0) lines[key_line[k]] = kv[k].first + " = " + kv[k].second;
        else extra.push_back(kv[k].first + " = " + kv[k].second);
    }
    if (last_block_content >= 0) {
        lines.insert(lines.begin() + last_block_content + 1, extra.begin(), extra.end());
    } else if (!extra.empty()) {
        while (!lines.empty() && trim_copy(lines.back()).empty()) lines.pop_back();
        if (!lines.empty()) lines.emplace_back();
        lines.push_back(std::string("[") + section + "]");
        lines.insert(lines.end(), extra.begin(), extra.end());
    }
    return write_lines(path, lines);
}

bool ini_parse_bool(const std::string& v, bool fallback) {
    if (v.empty()) return fallback;
    return std::atoi(v.c_str()) != 0 || v == "true" || v == "yes" || v == "on";
}

int ini_apply_persisted_bools(const std::string& path, const char* section,
                              const PersistedBool* items, std::size_t count,
                              int (*set)(const char* key, int value)) {
    if (!items || !count || !set) return 0;
    const auto kv = ini_read_section(path, section);
    int applied = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const PersistedBool& it = items[i];
        if (!it.game_key || !it.persist_key || !it.persist_key[0]) continue;
        const auto f = kv.find(it.persist_key);
        if (f == kv.end() || f->second.empty()) continue;
        if (set(it.game_key, ini_parse_bool(f->second, false) ? 1 : 0)) ++applied;
    }
    return applied;
}

bool ini_store_persisted_bools(const std::string& path, const char* section,
                               const PersistedBool* items, std::size_t count,
                               int (*get)(const char* key, int* value_out)) {
    if (!items || !count || !get) return true;
    std::vector<std::pair<std::string, std::string>> kv;
    for (std::size_t i = 0; i < count; ++i) {
        const PersistedBool& it = items[i];
        if (!it.game_key || !it.persist_key || !it.persist_key[0]) continue;
        int v = 0;
        if (!get(it.game_key, &v)) continue;
        kv.emplace_back(it.persist_key, v ? "1" : "0");
    }
    return kv.empty() || ini_update_section(path, section, kv);
}

}  // namespace gbarecomp
