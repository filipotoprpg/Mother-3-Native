// runtime_arm_ops.h: the shifter, flag and condition helpers of runtime_arm.h
// as inline bodies. runtime_arm.cpp builds its extern "C" functions from them,
// and runtime_arm_fast.h uses them inside generated code, so there is one
// definition of each operation.

#pragma once

#include "runtime_arm.h"

#define GBARECOMP_ARM_OP static inline __attribute__((always_inline))

GBARECOMP_ARM_OP void armop_put_c(uint32_t carry) {
    g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (carry ? CPSR_C_BIT : 0u);
}

GBARECOMP_ARM_OP int armop_cond_passes(unsigned cond) {
    // The condition codes are 4 bits. AL / NV are the unconditional bands.
    const uint32_t f = g_cpu.cpsr;
    const uint32_t n = f & CPSR_N_BIT;
    const uint32_t z = f & CPSR_Z_BIT;
    const uint32_t c = f & CPSR_C_BIT;
    const uint32_t v = f & CPSR_V_BIT;
    switch (cond & 0xFu) {
        case 0x0: return z != 0;                            // EQ
        case 0x1: return z == 0;                            // NE
        case 0x2: return c != 0;                            // CS/HS
        case 0x3: return c == 0;                            // CC/LO
        case 0x4: return n != 0;                            // MI
        case 0x5: return n == 0;                            // PL
        case 0x6: return v != 0;                            // VS
        case 0x7: return v == 0;                            // VC
        case 0x8: return (c != 0) && (z == 0);              // HI
        case 0x9: return (c == 0) || (z != 0);              // LS
        case 0xA: return (n != 0) == (v != 0);              // GE
        case 0xB: return (n != 0) != (v != 0);              // LT
        case 0xC: return (z == 0) && ((n != 0) == (v != 0)); // GT
        case 0xD: return (z != 0) || ((n != 0) != (v != 0)); // LE
        case 0xE: return 1;                                 // AL
        default:  return 0;                                 // NV (ARMv4T: never)
    }
}

GBARECOMP_ARM_OP uint32_t armop_shift_lsl(uint32_t v, uint32_t n, int set_carry) {
    if (n == 0) return v;  // ARM ARM A5.1.5: shift by 0, no carry update
    if (n >= 32) {
        if (set_carry) armop_put_c((n == 32) ? (v & 1u) : 0u);
        return 0;
    }
    if (set_carry) armop_put_c((v >> (32u - n)) & 1u);
    return v << n;
}

GBARECOMP_ARM_OP uint32_t armop_shift_lsr(uint32_t v, uint32_t n, int set_carry) {
    if (n == 0) return v;
    if (n >= 32) {
        if (set_carry) armop_put_c((n == 32) ? ((v >> 31) & 1u) : 0u);
        return 0;
    }
    if (set_carry) armop_put_c((v >> (n - 1u)) & 1u);
    return v >> n;
}

GBARECOMP_ARM_OP uint32_t armop_shift_asr(uint32_t v, uint32_t n, int set_carry) {
    if (n == 0) return v;
    if (n >= 32) {
        const uint32_t carry = (v >> 31) & 1u;
        if (set_carry) armop_put_c(carry);
        return carry ? 0xFFFFFFFFu : 0u;
    }
    if (set_carry) armop_put_c((v >> (n - 1u)) & 1u);
    return (uint32_t)((int32_t)v >> n);
}

GBARECOMP_ARM_OP uint32_t armop_shift_ror(uint32_t v, uint32_t n, int set_carry) {
    if (n == 0) return v;
    n &= 31u;
    if (n == 0) {  // ROR by a multiple of 32: no change, the top bit is the carry
        if (set_carry) armop_put_c(v >> 31);
        return v;
    }
    const uint32_t r = (v >> n) | (v << (32u - n));
    if (set_carry) armop_put_c(r >> 31);
    return r;
}

// CPSR bits 31..28 = N Z C V. `keep` is what the operation leaves alone.
#define GBARECOMP_ARM_NZ(r) (((r) & 0x80000000u) | ((uint32_t)((r) == 0u) << 30))

GBARECOMP_ARM_OP void armop_set_nz(uint32_t r) {
    g_cpu.cpsr = (g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT)) | GBARECOMP_ARM_NZ(r);
}

GBARECOMP_ARM_OP void armop_set_nzc_logic(uint32_t r, uint32_t shifter_carry) {
    // shifter_carry is the carry-out from the operand2 shifter, or the existing
    // CPSR.C if the shift didn't produce one (the codegen passes cpsr_c()).
    g_cpu.cpsr = (g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT | CPSR_C_BIT)) |
                 GBARECOMP_ARM_NZ(r) | ((uint32_t)(shifter_carry != 0u) << 29);
}

GBARECOMP_ARM_OP void armop_put_nzcv(uint32_t r, uint32_t carry, uint32_t overflow_msb) {
    g_cpu.cpsr = (g_cpu.cpsr & 0x0FFFFFFFu) | GBARECOMP_ARM_NZ(r) |
                 (carry << 29) | ((overflow_msb >> 31) << 28);
}

GBARECOMP_ARM_OP void armop_set_nzcv_add(uint32_t a, uint32_t b, uint32_t r) {
    // Carry: unsigned overflow. Overflow: same-sign inputs, different-sign result.
    armop_put_nzcv(r, (uint32_t)(r < a), ~(a ^ b) & (a ^ r));
}

GBARECOMP_ARM_OP void armop_set_nzcv_adc(uint32_t a, uint32_t b, uint32_t c_in, uint32_t r) {
    // Carry from the full 33-bit addition.
    const uint64_t wide = (uint64_t)a + b + c_in;
    armop_put_nzcv(r, (uint32_t)((wide >> 32) != 0u), ~(a ^ b) & (a ^ r));
}

GBARECOMP_ARM_OP void armop_set_nzcv_sub(uint32_t a, uint32_t b, uint32_t r) {
    // Carry: NOT borrow. C=1 if a >= b.
    armop_put_nzcv(r, (uint32_t)(a >= b), (a ^ b) & (a ^ r));
}

GBARECOMP_ARM_OP void armop_set_nzcv_sbc(uint32_t a, uint32_t b, uint32_t c_in, uint32_t r) {
    // r = a - b - (1 - c_in). Carry-out = NOT borrow: the top of a + ~b + c_in.
    const uint64_t wide = (uint64_t)a + (~b & 0xFFFFFFFFu) + c_in;
    armop_put_nzcv(r, (uint32_t)((wide >> 32) != 0u), (a ^ b) & (a ^ r));
}
