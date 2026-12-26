// mother3_save_names.h -- the names inside a save, in the letters of the
// language that runs. The three versions of the game share one set of saves;
// everything in them means the same in the three except the names (each version
// writes them with its own letters). They are changed in memory when a save is
// read; the file on disk only changes when the game saves over it.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mother3::save { struct SlotRecord; }

namespace mother3::savenames {

// The battery save's bytes (RunOptions::save_fixups).
void battery(std::uint8_t* data, std::size_t size);
// A save of the 99-slot store.
void record(save::SlotRecord& r);

}  // namespace mother3::savenames