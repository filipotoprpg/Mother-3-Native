// runtime_arm_fast.h: inline fast paths for generated guest code (opt-in).
//
// A generated translation unit compiled with -DGBARECOMP_FAST_GENERATED=1 gets
// this header through runtime_arm.h. It redirects the per-instruction calls
// (runtime_tick, runtime_should_yield, bus_*, runtime_mem_cycles, arm_*) to
// inline versions that handle the ordinary case in a few host instructions and
// call the extern function for everything else. The extern functions keep the
// complete behaviour: a fast path is taken only where the extern function would
// do exactly the same, so guest state, cycle counts and event timing are
// identical with and without it.
//
//  * runtime_tick: nothing but the clock moves when the next device event is
//    still ahead. g_runtime_tick_gate is 0 when that is all that can happen and
//    LLONG_MAX when anything else is pending (an IRQ, DMA stolen cycles, the
//    overclock, a shadow run, a probe).
//  * runtime_should_yield: g_runtime_yield_attn is non-zero while any reason to
//    look is present (VBlank to present, HALT, unwind request, breakpoint, ...).
//    A PC inside the BIOS always goes to the extern function (prefetch latch).
//  * bus: g_runtime_rd_page / g_runtime_wr_page map the plain memory pages by
//    address bits 31..24. A page whose accesses have side effects, observers or
//    overrides has span 0.
//
// runtime_bus_bridge.cpp owns these variables (runtime_fast_refresh).

#pragma once

#include "runtime_arm_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GBARECOMP_RARE(x) __builtin_expect(!!(x), 0)
#ifdef __cplusplus
static_assert(sizeof(RuntimeFastPage) == 16, "gbaf_page scales by 16");
#endif

GBARECOMP_ARM_OP void gbaf_tick(uint32_t cycles) {
    const long long left = g_runtime_event_budget - (long long)cycles;
    if (GBARECOMP_RARE(left <= g_runtime_tick_gate)) {
        runtime_tick(cycles);
        return;
    }
    g_runtime_event_budget = left;
    g_runtime_cycles += cycles;
}

GBARECOMP_ARM_OP bool gbaf_should_yield(void) {
    if (GBARECOMP_RARE(g_cpu.R[15] < 0x00004000u || g_runtime_yield_attn != 0u))
        return runtime_should_yield_traced();
    return false;
}

GBARECOMP_ARM_OP const RuntimeFastPage* gbaf_page(const RuntimeFastPage* table, uint32_t addr) {
    return (const RuntimeFastPage*)((const char*)table + ((addr >> 20) & 0xFF0u));
}

GBARECOMP_ARM_OP uint32_t gbaf_mem_cycles(uint32_t addr, uint32_t width, uint32_t sequential) {
    return gbaf_page(g_runtime_rd_page, addr)->cycles[(width == 4u ? 2u : 0u) + (sequential != 0u)];
}

GBARECOMP_ARM_OP uint32_t gbaf_read_u32(uint32_t addr) {
    const RuntimeFastPage* p = gbaf_page(g_runtime_rd_page, addr);
    const uint32_t off = addr & 0x00FFFFFFu;
    uint32_t v;
    if (GBARECOMP_RARE(off >= p->span)) return bus_read_u32(addr);
    __builtin_memcpy(&v, p->base + off, 4);
    return v;
}
GBARECOMP_ARM_OP uint16_t gbaf_read_u16(uint32_t addr) {
    const RuntimeFastPage* p = gbaf_page(g_runtime_rd_page, addr);
    const uint32_t off = addr & 0x00FFFFFFu;
    uint16_t v;
    if (GBARECOMP_RARE(off >= p->span)) return bus_read_u16(addr);
    __builtin_memcpy(&v, p->base + off, 2);
    return v;
}
GBARECOMP_ARM_OP uint8_t gbaf_read_u8(uint32_t addr) {
    const RuntimeFastPage* p = gbaf_page(g_runtime_rd_page, addr);
    const uint32_t off = addr & 0x00FFFFFFu;
    if (GBARECOMP_RARE(off >= p->span)) return bus_read_u8(addr);
    return p->base[off];
}
GBARECOMP_ARM_OP void gbaf_write_u32(uint32_t addr, uint32_t val) {
    const RuntimeFastPage* p = gbaf_page(g_runtime_wr_page, addr);
    const uint32_t off = addr & 0x00FFFFFFu;
    if (GBARECOMP_RARE(off >= p->span)) { bus_write_u32(addr, val); return; }
    __builtin_memcpy(p->base + off, &val, 4);
    ++g_idle_disturb_epoch;
}
GBARECOMP_ARM_OP void gbaf_write_u16(uint32_t addr, uint16_t val) {
    const RuntimeFastPage* p = gbaf_page(g_runtime_wr_page, addr);
    const uint32_t off = addr & 0x00FFFFFFu;
    if (GBARECOMP_RARE(off >= p->span)) { bus_write_u16(addr, val); return; }
    __builtin_memcpy(p->base + off, &val, 2);
    ++g_idle_disturb_epoch;
}
GBARECOMP_ARM_OP void gbaf_write_u8(uint32_t addr, uint8_t val) {
    const RuntimeFastPage* p = gbaf_page(g_runtime_wr_page, addr);
    const uint32_t off = addr & 0x00FFFFFFu;
    if (GBARECOMP_RARE(off >= p->span)) { bus_write_u8(addr, val); return; }
    p->base[off] = val;
    ++g_idle_disturb_epoch;
}

#ifdef __cplusplus
}  // extern "C"
#endif

#define runtime_tick          gbaf_tick
#define runtime_should_yield  gbaf_should_yield
#define runtime_mem_cycles    gbaf_mem_cycles
#define bus_read_u32          gbaf_read_u32
#define bus_read_u16          gbaf_read_u16
#define bus_read_u8           gbaf_read_u8
#define bus_write_u32         gbaf_write_u32
#define bus_write_u16         gbaf_write_u16
#define bus_write_u8          gbaf_write_u8
#define arm_cond_passes       armop_cond_passes
#define arm_shift_lsl         armop_shift_lsl
#define arm_shift_lsr         armop_shift_lsr
#define arm_shift_asr         armop_shift_asr
#define arm_shift_ror         armop_shift_ror
#define arm_set_nz            armop_set_nz
#define arm_set_nzc_logic     armop_set_nzc_logic
#define arm_set_nzcv_add      armop_set_nzcv_add
#define arm_set_nzcv_adc      armop_set_nzcv_adc
#define arm_set_nzcv_sub      armop_set_nzcv_sub
#define arm_set_nzcv_sbc      armop_set_nzcv_sbc
// The per-instruction fingerprint follows the yield check in generated code:
// runtime_should_yield_traced records it (an armed trace keeps the attention
// flag set), so the separate test is not needed.
#define g_runtime_insn_trace  0u
