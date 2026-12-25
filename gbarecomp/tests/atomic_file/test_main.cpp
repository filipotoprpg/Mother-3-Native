// atomic_file_tests: a file is replaced whole or not at all.
//
// With no arguments: the self test. "write DIR" writes one file over and over
// (each version is one repeated byte, sizes differ) until the process is
// killed; "check DIR" tells whether the file is one whole version. The two
// together are the power-cut test (kill the writer at random moments).
#include "atomic_file.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using gbarecomp::write_file_atomic;

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
std::vector<char> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
std::size_t size_of_version(unsigned v) { return 300000u + (v % 7u) * 100001u; }
bool whole(const std::vector<char>& b) {
    if (b.empty()) return false;
    const unsigned v = static_cast<std::uint8_t>(b[0]);
    for (const char c : b)
        if (c != b[0]) return false;
    return b.size() == size_of_version(v);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !std::strcmp(argv[1], "write")) {
        for (unsigned v = 0;; v = (v + 1u) & 0xFFu) {
            const std::vector<char> b(size_of_version(v), static_cast<char>(v));
            std::string err;
            if (!write_file_atomic(fs::path(argv[2]) / "a.bin", b.data(), b.size(), &err)) {
                std::printf("%s\n", err.c_str());
                return 2;
            }
        }
    }
    if (argc == 3 && !std::strcmp(argv[1], "check")) return whole(slurp(fs::path(argv[2]) / "a.bin")) ? 0 : 1;

    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / "gbarecomp_atomic_file_test";
    fs::remove_all(dir, ec);
    const fs::path f = dir / "new folder" / "a.bin";
    std::string err;
    expect(write_file_atomic(f, "one", 3, &err), "a new file in a new folder");
    expect(slurp(f) == std::vector<char>({'o', 'n', 'e'}), "its contents");
    expect(write_file_atomic(f, "seconds", 7, &err), "over an existing file");
    expect(slurp(f).size() == 7, "the new contents");
    expect(write_file_atomic(f, "", 0, &err) && fs::exists(f) && fs::file_size(f) == 0, "an empty file");
    expect(write_file_atomic(f, "old", 3, &err), "write again");
#ifdef _WIN32
    fs::permissions(f, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                    fs::perm_options::remove, ec);
    err.clear();
    expect(!write_file_atomic(f, "never", 5, &err) && !err.empty(), "a read-only file refuses");
    expect(slurp(f) == std::vector<char>({'o', 'l', 'd'}), "and keeps its contents");
    expect(!fs::exists(f.string() + ".tmp"), "with nothing left behind");
    fs::permissions(f, fs::perms::owner_write, fs::perm_options::add, ec);
#endif
    // The target is a folder: refused, the folder stays.
    fs::create_directories(dir / "folder" / "inside", ec);
    expect(!write_file_atomic(dir / "folder", "x", 1, &err), "a folder in the way refuses");
    expect(fs::is_directory(dir / "folder" / "inside"), "and stays");
    fs::remove_all(dir, ec);
    if (!failures) std::printf("atomic_file_tests: ok\n");
    return failures ? 1 : 0;
}
