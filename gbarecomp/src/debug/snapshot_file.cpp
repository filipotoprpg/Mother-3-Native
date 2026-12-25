// snapshot_file.cpp — machine images on disk (see snapshot.h). Only the test
// tools use them (GBARECOMP_TEST_TOOLS: --load-state and the TCP server;
// bios_smoke; the unit tests). A game built without those tools references
// nothing here, so the linker leaves this file out of it.

#include "snapshot.h"
#include "atomic_file.h"

#include <fstream>
#include <string>
#include <vector>

namespace gbarecomp::debug {

bool save_state(const char* path, const SnapshotContext& ctx, std::string* err) {
    std::vector<uint8_t> blob;
    if (!capture_machine(&blob, ctx, err)) return false;

    // (round 44) Never over the old file in place: a power cut in the middle
    // lost both images of that name.
    std::string why;
    if (!write_file_atomic(path, blob.data(), blob.size(), &why)) {
        if (err) *err = "snapshot: " + why;
        return false;
    }
    return true;
}

bool load_state(const char* path, const SnapshotContext& ctx, std::string* err) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        if (err) *err = std::string("snapshot: cannot open for read: ") + path;
        return false;
    }
    const std::streamoff file_size = f.tellg();
    if (file_size <= 0) {
        if (err) *err = std::string("snapshot: empty/unreadable: ") + path;
        return false;
    }
    std::vector<uint8_t> blob(static_cast<std::size_t>(file_size));
    f.seekg(0, std::ios::beg);
    f.read(reinterpret_cast<char*>(blob.data()),
           static_cast<std::streamsize>(blob.size()));
    if (!f) {
        if (err) *err = std::string("snapshot: read failed: ") + path;
        return false;
    }
    return restore_machine(blob.data(), blob.size(), ctx, err);
}

}  // namespace gbarecomp::debug
