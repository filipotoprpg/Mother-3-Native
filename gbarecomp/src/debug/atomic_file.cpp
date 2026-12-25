#include "atomic_file.h"

#include <cstdint>
#include <cstdio>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace gbarecomp {
namespace fs = std::filesystem;

namespace {

bool write_flushed(const fs::path& path, const std::uint8_t* data, std::size_t size, std::string* why) {
#ifdef _WIN32
    HANDLE h = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        *why = "cannot create it (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    bool ok = true;
    for (std::size_t at = 0; ok && at < size;) {
        const DWORD want = static_cast<DWORD>(size - at < (1u << 20) ? size - at : (1u << 20));
        DWORD got = 0;
        ok = WriteFile(h, data + at, want, &got, nullptr) != 0 && got != 0;
        at += got;
    }
    ok = ok && FlushFileBuffers(h) != 0;
    if (!ok) *why = "write failed (error " + std::to_string(GetLastError()) + ")";
    CloseHandle(h);
    return ok;
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        *why = "cannot create it";
        return false;
    }
    bool ok = true;
    for (std::size_t at = 0; ok && at < size;) {
        const ssize_t got = ::write(fd, data + at, size - at);
        ok = got > 0;
        if (ok) at += static_cast<std::size_t>(got);
    }
    ok = ok && ::fsync(fd) == 0;
    if (!ok) *why = "write failed";
    ::close(fd);
    return ok;
#endif
}

bool replace_file(const fs::path& from, const fs::path& to, std::string* why) {
#ifdef _WIN32
    // An antivirus or a sync tool may hold either file open for a moment.
    DWORD e = 0;
    for (int tries = 0; tries < 6; ++tries) {
        if (tries) Sleep(20);
        if (MoveFileExW(from.wstring().c_str(), to.wstring().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
        e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION) break;
        const DWORD attr = GetFileAttributesW(to.wstring().c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) break;   // no use waiting
    }
    *why = "cannot replace it (error " + std::to_string(e) + ")";
    return false;
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    if (ec) *why = "cannot replace it (" + ec.message() + ")";
    return !ec;
#endif
}

}  // namespace

bool write_file_atomic(const fs::path& path, const void* data, std::size_t size, std::string* err) {
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);   // a failure shows below
    fs::path tmp = path;
    tmp += ".tmp";
    std::string why;
    const bool written = write_flushed(tmp, static_cast<const std::uint8_t*>(data), size, &why);
    if (written && replace_file(tmp, path, &why)) return true;
    fs::remove(tmp, ec);
    if (err) *err = (written ? path : tmp).string() + ": " + why;
    return false;
}

}  // namespace gbarecomp