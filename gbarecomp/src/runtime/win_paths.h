// win_paths.h -- file names with any letters in them, on Windows.
//
// The engine keeps paths as narrow strings: std::filesystem (libstdc++) reads
// and writes them as UTF-8, while fopen, std::ofstream(const char*) and the
// ...A functions use the process code page. A game executable with the UTF-8
// code page in its manifest (Windows 10 1903 and later) makes both agree. On
// an older Windows the manifest has no effect; there a name outside ASCII is
// replaced by its short (8.3) name, which is the same in both.
#pragma once

#include <string>

namespace gbarecomp {

// Call first in main(): argv rebuilt from the wide command line, argv[0] from
// the executable's own path. Nothing changes when every argument is ASCII and
// on other systems. The new array lives until the process ends.
void normalize_windows_args(int* argc, char*** argv);

#if defined(_WIN32)
std::string utf8_from_wide(const std::wstring& w);
std::wstring wide_from_utf8(const std::string& s);
// A path as the narrow string the engine can use everywhere (see above).
std::string narrow_path(const std::wstring& path);
// A path read from a text file (rom.cfg, bios.cfg): UTF-8, or the system's own
// code page as builds without the UTF-8 manifest wrote it.
std::string path_from_text(const std::string& s);
#endif

}  // namespace gbarecomp