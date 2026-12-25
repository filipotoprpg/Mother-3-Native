// mother3_overlay_slots.cpp -- the PT-BR variant's byte-selected overlay slots
// (round 24, the user -- the HBlank slot that the power-on
// coverage work found on the interpreter).
//
// sub_08005900 (and sub_08005364) Dma3Copy 0x100 bytes of one of eight ARM
// HBlank handlers (sub_0803D0E4 / 13C / 1B4 / 2A4 / 32C / 374 / 3FC / 474;
// the first three are reached through sub_08005900's own jump table) into
// gUnknown_03004B14 and the IRQ core calls it there,
// about 160 times a frame in the rooms that use one (room 1 line 5 bridged
// it 277987 times in a film). One fixed [[code_copy]] cannot describe a slot
// that holds five different routines, and sub_0803D474 is 0x128 bytes long,
// so its copy reads its last literals from the next slot (0x03004C14): its ROM
// recompilation would read different values than the GBA does. Each handler
// is therefore recompiled AT the slot's addresses from its own source bytes
// (variants/mother3ptbr/slots/hblank_*.toml, build.ps1 -Regen, prefix
// m3hbl_<source>_), and the engine runs a variant only while the slot's 0x100
// bytes equal that handler's ROM bytes (gbarecomp
// runtime_register_overlay_variant). Anything else in the slot takes the
// normal miss path. MOTHER3_OVERLAY_SLOTS=0: not registered.
#include "runtime_arm.h"

#include <cstdint>
#include <cstdlib>

// The generated tables' entry layout (gba_recompile dispatch_table.cpp).
struct M3DispatchEntry { std::uint32_t addr; std::uint8_t thumb; std::uint8_t resume; void (*fn)(void); };

#define M3_SLOT_TABLE(src)                                                   \
    extern "C" const M3DispatchEntry m3hbl_##src##_kDispatchTable[];           \
    extern "C" const unsigned m3hbl_##src##_kDispatchTableLen;

M3_SLOT_TABLE(0803D0E4)
M3_SLOT_TABLE(0803D13C)
M3_SLOT_TABLE(0803D1B4)
M3_SLOT_TABLE(0803D2A4)
M3_SLOT_TABLE(0803D32C)
M3_SLOT_TABLE(0803D374)
M3_SLOT_TABLE(0803D3FC)
M3_SLOT_TABLE(0803D474)

void mother3_register_overlay_slots() {
    const char* e = std::getenv("MOTHER3_OVERLAY_SLOTS");
    if (e && e[0] == '0') return;
    constexpr std::uint32_t kSlot = 0x03004B14u, kSize = 0x100u;
#define M3_SLOT_REGISTER(src)                                                \
    runtime_register_overlay_variant(kSlot, kSize, 0x##src##u,               \
                                     m3hbl_##src##_kDispatchTable,           \
                                     m3hbl_##src##_kDispatchTableLen,        \
                                     "hblank 0x03004B14 <- sub_" #src);
    M3_SLOT_REGISTER(0803D0E4)
    M3_SLOT_REGISTER(0803D13C)
    M3_SLOT_REGISTER(0803D1B4)
    M3_SLOT_REGISTER(0803D2A4)
    M3_SLOT_REGISTER(0803D32C)
    M3_SLOT_REGISTER(0803D374)
    M3_SLOT_REGISTER(0803D3FC)
    M3_SLOT_REGISTER(0803D474)
#undef M3_SLOT_REGISTER
}
