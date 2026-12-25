// An extra room (ROM data + hooks).
#pragma once

#include <cstddef>
#include <cstdint>

namespace mother3::secretroom {

void enable(const char* rom_sha1);
// Called from rom_fixups with the verified cartridge image.
void apply_rom(std::uint8_t* rom, std::size_t size);
// Start of each emulated frame (guest writes only when needed), with the
// output view (size and the native frame's default place in it): the room's
// camera stands still when the whole room fits (view height >= 200: the
// "Recomendado" and "Distante" zooms) and follows Lucas otherwise.
void frame_tick(int view_w, int view_h, int extra_left, int extra_top);
// The secret room's id (the borrowed room) and whether it is on screen now.
constexpr unsigned kRoom = 61;
bool in_room();

}  // namespace mother3::secretroom
