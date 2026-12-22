/*
 * Portable C99 DSP56300 fixed-point arithmetic primitives.
 *
 * Matches the 24-bit Q1.23 data word, 56-bit Q8.47 accumulator, rounding,
 * scaling/limiting, and circular modulo addressing semantics of the
 * MCPX APU DSP interpreter (dsp/interp/dsp_cpu.c and dsp_emu.c.inc).
 */

#ifndef APU_NATIVE_DSP56K_ARITH_H
#define APU_NATIVE_DSP56K_ARITH_H

#include <stdint.h>
#include <stdbool.h>

#define DSP56_MASK24   0x00FFFFFFu
#define DSP56_SIGN24   0x00800000u
#define DSP56_MAX24    0x007FFFFFu
#define DSP56_MIN24    0x00800000u
#define DSP56_MASK56   0x00FFFFFFFFFFFFFFull

/* Accumulator scaling modes matching SR bits S1:S0. */
#define DSP56_SCALE_NONE 0u
#define DSP56_SCALE_DOWN 1u /* S0=1: >> 1 */
#define DSP56_SCALE_UP   2u /* S1=1: << 1 */

/* 56-bit accumulator stored in bits [55:0] of a uint64_t:
 *   bits [55:48] = A2/B2 (extension)
 *   bits [47:24] = A1/B1 (MSP)
 *   bits [23:0]  = A0/B0 (LSP)
 */
typedef uint64_t dsp56_acc_t;

static inline int32_t dsp56_sext24(uint32_t w)
{
    return (int32_t)((w & DSP56_MASK24) << 8) >> 8;
}

static inline uint32_t dsp56_mask24(int32_t v)
{
    return (uint32_t)v & DSP56_MASK24;
}

static inline dsp56_acc_t dsp56_from_w24(uint32_t w)
{
    uint32_t m = w & DSP56_MASK24;
    uint64_t ext = (m & DSP56_SIGN24) ? 0xFFull : 0x00ull;
    return (ext << 48) | ((uint64_t)m << 24);
}

static inline dsp56_acc_t dsp56_from_parts(uint32_t a2, uint32_t a1, uint32_t a0)
{
    return (((uint64_t)(a2 & 0xFFu)) << 48) |
           (((uint64_t)(a1 & DSP56_MASK24)) << 24) |
           ((uint64_t)(a0 & DSP56_MASK24));
}

static inline uint32_t dsp56_a2(dsp56_acc_t acc)
{
    return (uint32_t)((acc >> 48) & 0xFFu);
}

static inline uint32_t dsp56_a1(dsp56_acc_t acc)
{
    return (uint32_t)((acc >> 24) & DSP56_MASK24);
}

static inline uint32_t dsp56_a0(dsp56_acc_t acc)
{
    return (uint32_t)(acc & DSP56_MASK24);
}

static inline int64_t dsp56_sext56(dsp56_acc_t acc)
{
    return (int64_t)(acc << 8) >> 8;
}

static inline dsp56_acc_t dsp56_add(dsp56_acc_t d, dsp56_acc_t s)
{
    return (d + s) & DSP56_MASK56;
}

static inline dsp56_acc_t dsp56_sub(dsp56_acc_t d, dsp56_acc_t s)
{
    return (d - s) & DSP56_MASK56;
}

static inline dsp56_acc_t dsp56_neg(dsp56_acc_t d)
{
    return (0ull - d) & DSP56_MASK56;
}

static inline dsp56_acc_t dsp56_abs(dsp56_acc_t d)
{
    if (d & (1ull << 55)) {
        return dsp56_neg(d);
    }
    return d & DSP56_MASK56;
}

/* Fractional 24x24 -> 56-bit signed multiply: (s1 * s2) << 1, optionally negated.
 * Matches dsp_mul56() in dsp_cpu.c bit-for-bit. */
static inline dsp56_acc_t dsp56_mul(uint32_t s1, uint32_t s2, bool negate)
{
    int64_t a = (int64_t)dsp56_sext24(s1);
    int64_t b = (int64_t)dsp56_sext24(s2);
    int64_t p = a * b * 2;
    if (negate) {
        p = -p;
    }
    return (uint64_t)p & DSP56_MASK56;
}

static inline dsp56_acc_t dsp56_mac(dsp56_acc_t acc, uint32_t s1, uint32_t s2, bool negate)
{
    return dsp56_add(acc, dsp56_mul(s1, s2, negate));
}

static inline dsp56_acc_t dsp56_asl(dsp56_acc_t acc, int n)
{
    if (n <= 0) {
        return acc & DSP56_MASK56;
    }
    if (n >= 56) {
        return 0ull;
    }
    return (acc << n) & DSP56_MASK56;
}

/* Exact match to dsp_asr56() in dsp_cpu.c (unsigned 56-bit right shift). */
static inline dsp56_acc_t dsp56_asr_emu(dsp56_acc_t acc, int n)
{
    if (n <= 0) {
        return acc & DSP56_MASK56;
    }
    if (n >= 56) {
        return 0ull;
    }
    return (acc & DSP56_MASK56) >> n;
}

/* True signed arithmetic right shift on 56-bit accumulator. */
static inline dsp56_acc_t dsp56_asr_signed(dsp56_acc_t acc, int n)
{
    if (n <= 0) {
        return acc & DSP56_MASK56;
    }
    if (n >= 56) {
        return (acc & (1ull << 55)) ? DSP56_MASK56 : 0ull;
    }
    int64_t s = dsp56_sext56(acc);
    return (uint64_t)(s >> n) & DSP56_MASK56;
}

/* Convergent round-to-nearest-even matching dsp_rnd56() in dsp_cpu.c. */
static inline dsp56_acc_t dsp56_rnd(dsp56_acc_t acc, uint32_t scale_mode)
{
    uint32_t a2, a1, a0;

    if (scale_mode == DSP56_SCALE_DOWN) {
        acc = dsp56_add(acc, 1ull << 24);
        a2 = dsp56_a2(acc);
        a1 = dsp56_a1(acc);
        a0 = dsp56_a0(acc);
        if (a0 == 0 && (a1 & 1u) == 0) {
            a1 &= (DSP56_MASK24 - 0x3u);
        }
        a1 &= 0xFFFFFEu;
        a0 = 0;
        return dsp56_from_parts(a2, a1, a0);
    }
    if (scale_mode == DSP56_SCALE_UP) {
        acc = dsp56_add(acc, 1ull << 22);
        a2 = dsp56_a2(acc);
        a1 = dsp56_a1(acc);
        a0 = dsp56_a0(acc);
        if ((a0 & 0x7FFFFFu) == 0) {
            a0 = 0;
        }
        a0 &= 0x800000u;
        return dsp56_from_parts(a2, a1, a0);
    }

    acc = dsp56_add(acc, 1ull << 23);
    a2 = dsp56_a2(acc);
    a1 = dsp56_a1(acc);
    a0 = dsp56_a0(acc);
    if (a0 == 0) {
        a1 &= 0xFFFFFEu;
    }
    a0 = 0;
    return dsp56_from_parts(a2, a1, a0);
}

/* Read 24-bit limited/scaled value from accumulator.
 * Matches emu_pm_read_accu24() in dsp_emu.c.inc bit-for-bit. */
static inline uint32_t dsp56_read24(dsp56_acc_t acc, uint32_t scale_mode)
{
    uint32_t a2 = dsp56_a2(acc);
    uint32_t a1 = dsp56_a1(acc);
    uint32_t a0 = dsp56_a0(acc);
    uint32_t value = (a2 << 24) + a1;

    switch (scale_mode) {
    case DSP56_SCALE_DOWN:
        value >>= 1;
        break;
    case DSP56_SCALE_UP:
        value = (value << 1) | ((a0 >> 23) & 1u);
        break;
    default:
        break;
    }

    value &= DSP56_MASK24;

    if (a2 == 0u && value <= DSP56_MAX24) {
        return value;
    }
    if (a2 == 0xFFu && value >= DSP56_MIN24) {
        return value;
    }
    return (a2 & 0x80u) ? DSP56_MIN24 : DSP56_MAX24;
}

static inline uint32_t dsp56_sat24_signed(int64_t v)
{
    if (v > (int64_t)0x7FFFFF) {
        return DSP56_MAX24;
    }
    if (v < -(int64_t)0x800000) {
        return DSP56_MIN24;
    }
    return (uint32_t)v & DSP56_MASK24;
}

/* Portable circular modulo pointer update matching emu_update_rn_modulo(). */
static inline uint16_t dsp56_mod_advance(uint16_t r_in, int16_t modifier, uint16_t m_reg)
{
    if (m_reg == 0xFFFFu) {
        return (uint16_t)(r_in + (uint16_t)modifier);
    }
    if (m_reg == 0u || m_reg > 32767u) {
        return r_in;
    }

    uint16_t modulo = (uint16_t)(m_reg + 1u);
    uint16_t bufsize = 1u;
    uint16_t bufmask = 0xFFFFu;
    while (bufsize < modulo) {
        bufsize <<= 1;
        bufmask <<= 1;
    }

    uint16_t lobound = (uint16_t)(r_in & bufmask);
    uint16_t hibound = (uint16_t)(lobound + modulo - 1u);
    int16_t orig_modifier = modifier;
    int16_t r_reg = (int16_t)r_in;

    if (orig_modifier > (int16_t)modulo) {
        while (modifier > (int16_t)bufsize) {
            r_reg = (int16_t)(r_reg + (int16_t)bufsize);
            modifier = (int16_t)(modifier - (int16_t)bufsize);
        }
        while (modifier < -(int16_t)bufsize) {
            r_reg = (int16_t)(r_reg - (int16_t)bufsize);
            modifier = (int16_t)(modifier + (int16_t)bufsize);
        }
    }

    r_reg = (int16_t)(r_reg + modifier);

    if (orig_modifier != (int16_t)modulo) {
        if (r_reg > (int16_t)hibound) {
            r_reg = (int16_t)(r_reg - (int16_t)modulo);
        } else if (r_reg < (int16_t)lobound) {
            r_reg = (int16_t)(r_reg + (int16_t)modulo);
        }
    }

    return (uint16_t)r_reg;
}

/* 64-bit FNV-1a hash of a 24-bit PRAM word array (matches dsp_program_dump). */
static inline uint64_t dsp56_fnv1a_pram(const uint32_t *words, uint32_t count)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w = words[i] & DSP56_MASK24;
        h = (h ^ (uint64_t)w) * 1099511628211ull;
    }
    return h;
}

#endif /* APU_NATIVE_DSP56K_ARITH_H */
