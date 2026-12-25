// atomic_file.h -- replace a file in one step, with its bytes on the disk.
//
// A plain overwrite truncates the old file first: a power cut, a full disk or
// a killed process between that and the last write leaves neither the old nor
// the new contents. Everything the player would miss (the battery save, the
// save states) goes through here.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

namespace gbarecomp {

// Writes `size` bytes to "<path>.tmp", forces them to the disk and renames the
// file over `path` (creating the parent directory when missing). On failure
// returns false with a reason in `err`; the previous `path` is then untouched
// and the temporary file is removed.
bool write_file_atomic(const std::filesystem::path& path, const void* data, std::size_t size, std::string* err);

}  // namespace gbarecomp