#include <array>
#include <cstdint>
#include <cstdio>

#include "gba_audio.h"
#include "gba_io.h"

namespace {

class TestBus final : public armv4t::Bus {
public:
    uint8_t read8(uint32_t addr) override { return byte(addr); }
    uint16_t read16(uint32_t addr) override {
        return static_cast<uint16_t>(read8(addr) | (read8(addr + 1) << 8));
    }
    uint32_t read32(uint32_t addr) override {
        return static_cast<uint32_t>(read8(addr)) |
               (static_cast<uint32_t>(read8(addr + 1)) << 8) |
               (static_cast<uint32_t>(read8(addr + 2)) << 16) |
               (static_cast<uint32_t>(read8(addr + 3)) << 24);
    }
    void write8(uint32_t addr, uint8_t value) override { byte(addr) = value; }
    void write16(uint32_t addr, uint16_t value) override {
        write8(addr, static_cast<uint8_t>(value));
        write8(addr + 1, static_cast<uint8_t>(value >> 8));
    }
    void write32(uint32_t addr, uint32_t value) override {
        write8(addr, static_cast<uint8_t>(value));
        write8(addr + 1, static_cast<uint8_t>(value >> 8));
        write8(addr + 2, static_cast<uint8_t>(value >> 16));
        write8(addr + 3, static_cast<uint8_t>(value >> 24));
    }

private:
    uint8_t& byte(uint32_t addr) {
        if ((addr & 0xFF000000u) == 0x02000000u) {
            return ewram_[addr & (ewram_.size() - 1)];
        }
        return iwram_[addr & (iwram_.size() - 1)];
    }

    std::array<uint8_t, 256 * 1024> ewram_{};
    std::array<uint8_t, 32 * 1024> iwram_{};
};

int failures = 0;

void check_eq(const char* test, uint32_t got, uint32_t expected) {
    if (got != expected) {
        std::printf("FAIL %s: got 0x%08X, expected 0x%08X\n",
                    test, got, expected);
        ++failures;
    }
}

void configure_dma(gba::GbaIo& io, uint32_t source, uint32_t dest,
                   uint16_t count, uint16_t control) {
    io.write32(0xB0, source);
    io.write32(0xB4, dest);
    io.write16(0xB8, count);
    io.write16(0xBA, control);
}

void test_immediate_word_alignment() {
    TestBus bus;
    gba::GbaIo io;
    io.set_bus(&bus);
    bus.write32(0x02000000u, 0x78563412u);
    bus.write32(0x02000004u, 0xAABBCCDDu);

    configure_dma(io, 0x02000001u, 0x03000003u, 1, 0x8400u);

    check_eq("immediate_word_aligned_dest", bus.read32(0x03000000u),
             0x78563412u);
    check_eq("immediate_word_no_unaligned_write", bus.read32(0x03000004u), 0u);
    check_eq("immediate_word_run_count", static_cast<uint32_t>(io.dma_runs(0)), 1u);
    check_eq("immediate_word_unit_count", static_cast<uint32_t>(io.dma_words(0)), 1u);
}

void test_immediate_halfword_alignment() {
    TestBus bus;
    gba::GbaIo io;
    io.set_bus(&bus);
    bus.write16(0x02000010u, 0xBEEFu);
    bus.write16(0x02000012u, 0x1234u);

    configure_dma(io, 0x02000011u, 0x03000021u, 1, 0x8000u);

    check_eq("immediate_halfword_aligned_dest", bus.read16(0x03000020u),
             0xBEEFu);
    check_eq("immediate_halfword_no_unaligned_write", bus.read16(0x03000022u), 0u);
}

void test_timed_word_alignment() {
    TestBus bus;
    gba::GbaIo io;
    io.set_bus(&bus);
    bus.write32(0x02000040u, 0xDEADBEEFu);
    bus.write32(0x02000044u, 0x01020304u);

    configure_dma(io, 0x02000041u, 0x03000043u, 1, 0x9400u);
    check_eq("timed_word_not_immediate", bus.read32(0x03000040u), 0u);
    io.run_timed_dma(1);

    check_eq("timed_word_aligned_dest", bus.read32(0x03000040u), 0xDEADBEEFu);
    check_eq("timed_word_no_unaligned_write", bus.read32(0x03000044u), 0u);
}

void test_sound_fifo_dma_completion_irq() {
    TestBus bus;
    gba::GbaIo io;
    gba::GbaAudio audio;
    io.set_bus(&bus);
    io.set_audio(&audio);

    for (uint32_t i = 0; i < 8; ++i) {
        bus.write32(0x02000100u + i * 4u, 0x11111111u * (i + 1u));
    }

    // DMA2 -> FIFO B: repeat, 32-bit, special/FIFO timing, completion IRQ.
    io.write32(0xC8u, 0x02000100u);
    io.write32(0xCCu, 0x040000A4u);
    io.write16(0xD0u, 4u);
    io.write16(0xD2u, 0xF640u);

    // Timer 0 clocks both direct-sound FIFOs by default. Its first overflow
    // requests an empty FIFO refill, which is one four-word DMA burst.
    io.write16(0x100u, 0xFFFEu);
    io.write16(0x102u, 0x0080u);
    io.tick_timers(2u);

    check_eq("sound_fifo_dma_run_count_1",
             static_cast<uint32_t>(io.dma_runs(2)), 1u);
    check_eq("sound_fifo_dma_word_count_1",
             static_cast<uint32_t>(io.dma_words(2)), 4u);
    check_eq("sound_fifo_dma_irq_1",
             io.if_reg() & gba::GbaIo::IrqDma2, gba::GbaIo::IrqDma2);

    // Completion IRQ is per burst, not just the channel's initial enable.
    io.write16(gba::IoReg::IF, gba::GbaIo::IrqDma2);
    io.tick_timers(2u);
    check_eq("sound_fifo_dma_run_count_2",
             static_cast<uint32_t>(io.dma_runs(2)), 2u);
    check_eq("sound_fifo_dma_irq_2",
             io.if_reg() & gba::GbaIo::IrqDma2, gba::GbaIo::IrqDma2);
}

// preview_hblank_dma_u16 (window continuation look-ahead) predicts exactly
// what run_timed_dma(2) delivers line by line, and changes no state.
void test_hblank_preview() {
    // 16-bit WIN0H table, dest reload (the iris setup: CNT_H 0xA260).
    {
        TestBus bus;
        gba::GbaIo io;
        io.set_bus(&bus);
        for (uint32_t k = 0; k < 160; ++k)
            bus.write16(0x02000200u + k * 2u, static_cast<uint16_t>(k * 3u + 1u));
        io.write16(0x40u, 0x1234u);
        configure_dma(io, 0x02000200u, 0x04000040u, 1, 0xA260u);
        uint16_t rows[160];
        const bool ok = io.preview_hblank_dma_u16(0x40u, rows, 160);
        check_eq("preview16_ok", ok ? 1u : 0u, 1u);
        check_eq("preview16_line0", rows[0], 0x1234u);
        check_eq("preview16_no_state_change", static_cast<uint32_t>(io.dma_runs(0)), 0u);
        uint32_t bad = 0;
        for (uint32_t t = 0; t + 1 < 160; ++t) {
            io.run_timed_dma(2);
            if (bus.read16(0x04000040u) != rows[t + 1]) ++bad;
        }
        check_eq("preview16_matches_dma", bad, 0u);
        uint16_t other[160];
        io.preview_hblank_dma_u16(0x42u, other, 160);  // WIN1H: untouched
        check_eq("preview16_other_register_static", other[100], io.read16(0x42u));
    }
    // 32-bit WIN0H+WIN1H pairs, fixed destination.
    {
        TestBus bus;
        gba::GbaIo io;
        io.set_bus(&bus);
        for (uint32_t k = 0; k < 160; ++k)
            bus.write32(0x03000400u + k * 4u, (k + 0x100u) | ((k + 0x900u) << 16));
        configure_dma(io, 0x03000400u, 0x04000040u, 1, 0xA640u);  // 32-bit, dest fixed
        uint16_t r0[160], r1[160];
        io.preview_hblank_dma_u16(0x40u, r0, 160);
        io.preview_hblank_dma_u16(0x42u, r1, 160);
        uint32_t bad = 0;
        for (uint32_t t = 0; t + 1 < 160; ++t) {
            io.run_timed_dma(2);
            if (bus.read16(0x04000040u) != r0[t + 1] || bus.read16(0x04000042u) != r1[t + 1]) ++bad;
        }
        check_eq("preview32_matches_dma", bad, 0u);
    }
    // A source the preview does not follow (ROM) is reported.
    {
        TestBus bus;
        gba::GbaIo io;
        io.set_bus(&bus);
        configure_dma(io, 0x08000000u, 0x04000040u, 1, 0xA260u);
        uint16_t rows[160];
        check_eq("preview_rom_source_refused", io.preview_hblank_dma_u16(0x40u, rows, 160) ? 1u : 0u, 0u);
    }
}

}  // namespace

int main() {
    test_immediate_word_alignment();
    test_immediate_halfword_alignment();
    test_timed_word_alignment();
    test_sound_fifo_dma_completion_irq();
    test_hblank_preview();
    if (failures) {
        std::printf("dma_tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("dma_tests: OK\n");
    return 0;
}
