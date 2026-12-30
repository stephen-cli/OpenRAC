/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The EE FPU's single-precision arithmetic in software, for C that has to compute as the console
 * does: functions hostgen translates this way (hostgen.json "ps2_float";
 * port/tools/hostgen/lower.py) and the port's own C (host/, hand/). The model is
 * port/common/ps2_float.h's: no infinities, NaNs or denormals (an exponent of 0 is zero, one of
 * 255 an ordinary number), every result cut toward zero to 24 bits, the adder drops the smaller
 * operand's bits more than one place below the larger one's last bit before it adds, an overflow
 * saturates to +-0x7FFFFFFF and an underflow is zero.
 *
 * The rest of the port computes in the host's floats with the thread rounding toward zero and
 * denormals as zero (openrac_ee_float_mode, ee.h), and openrac_fdiv's saturating divide
 * (guest.h). That is the EE's arithmetic for most of what the game computes, but not all of it:
 * the adder above, and a result past the largest float (+-0x7FFFFFFF here, an infinity or
 * FLT_MAX on the host). A function whose result is cut to an integer, or compared, where one
 * last place decides, computes through these functions instead.
 *
 * The values travel as floats holding the console's bit patterns: a pattern the host reads as a
 * NaN or an infinity (a divide by zero's 0x7FFFFFFF) is an ordinary number here, so code built
 * this way compares and converts floats only through these functions, or
 * openrac_ps2_mul_in_ee_mode's checks. */
#ifndef OPENRAC_PS2FLOAT_H
#define OPENRAC_PS2FLOAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* add.s, sub.s, mul.s, div.s. A divisor with exponent 0 gives +-0x7FFFFFFF, the operands' signs
   XORed; a dividend with exponent 0 gives a zero of that sign. */
float openrac_ps2_add(float a, float b);
float openrac_ps2_sub(float a, float b);
float openrac_ps2_mul(float a, float b);
float openrac_ps2_div(float a, float b);

/* mul.s without moving the floats' bits, for a thread rounding toward zero
   (openrac_ee_float_mode, ee.h): there the host's product of two normal numbers is the EE's
   whenever it is a normal number below the largest float, and an operand that is a true zero
   gives the zero of the signs' XOR on both. Any other case is openrac_ps2_mul's: a denormal
   operand (the EE reads it as zero; the PS3's processor multiplies it, non-IEEE mode or not), an
   operand the host reads as an infinity or a NaN, a product below the smallest normal or at the
   largest float or past it. On the PS3 a float's bits reach an integer register only through
   memory, some fifty cycles a move. */
static inline float openrac_ps2_mul_in_ee_mode(float a, float b) {
    const float smallest_normal = 1.17549435e-38f;
    const float largest = 3.40282347e38f;
    const float fa = __builtin_fabsf(a);
    const float fb = __builtin_fabsf(b);
    if (fa <= largest && fb <= largest) {
        const float p = a * b;
        if (fa == 0.0f || fb == 0.0f) {
            return p;
        }
        const float fp = __builtin_fabsf(p);
        if (fa >= smallest_normal && fb >= smallest_normal && fp >= smallest_normal
            && fp < largest) {
            return p;
        }
    }
    return openrac_ps2_mul(a, b);
}

/* sqrt.s: the root of |x|, cut (a zero for an exponent of 0). rsqrt.s: a over the cut root of
   |b|, cut again; b with exponent 0 gives +-0x7FFFFFFF by a's sign. */
float openrac_ps2_sqrt(float x);
float openrac_ps2_rsqrt(float a, float b);

/* c.lt.s, c.le.s, c.eq.s: sign and magnitude, every zero equal. 1 when true. gt and ge are lt
   and le with the operands swapped, for a > b and a >= b with their operands in source order. */
int openrac_ps2_lt(float a, float b);
int openrac_ps2_le(float a, float b);
int openrac_ps2_gt(float a, float b);
int openrac_ps2_ge(float a, float b);
int openrac_ps2_eq(float a, float b);

/* cvt.s.w: a signed integer as a float, cut to 24 bits. cvt.w.s: a float as a signed integer,
   toward zero, saturating by its sign out of range (an exponent of 255 too, which the host
   reads as a NaN); an exponent of 0 is 0. */
float openrac_ps2_itof(int32_t i);
int32_t openrac_ps2_ftoi(float x);

/* FastTweenColor: each byte of `from` and `to` as a float, from * (1 - t) + to * t, cut back to a
   byte, in the operations above and their order. The values stay integers between them: on the
   PS3 a float's bits reach an integer register only through memory, some fifty cycles a move. */
uint64_t openrac_ps2_tween_rgba(uint32_t from, uint32_t to, float t);

/* openrac_ps2_tween_rgba in the host's floats, for a thread rounding toward zero
   (openrac_ee_float_mode, ee.h) and a build that fuses no multiply and add, when t is 0 or a
   normal number up to 1; any other t is openrac_ps2_tween_rgba's. Then the bytes are the same:
   - 1 - t: the EE's adder drops t's bits below 2^-24 first, which (t + 0.5) - 0.5 does for t
     below 0.5 (above it t has none); 1 less what is left is exact.
   - the products are zeros or normal numbers below 256, where the host's product cut toward zero
     is the EE's (openrac_ps2_mul_in_ee_mode).
   - two sums of the same sign: the larger is a whole number of its last place, so cutting the
     smaller one's bits below half that place first leaves the cut sum the same.
   - the cast cuts toward zero as cvt.w.s does. */
static inline uint64_t openrac_ps2_tween_rgba_in_ee_mode(uint32_t from, uint32_t to, float t) {
    const float smallest_normal = 1.17549435e-38f;
    if (!(t <= 1.0f && (t == 0.0f || t >= smallest_normal))) {
        return openrac_ps2_tween_rgba(from, to, t);
    }
    const float t_kept = t < 0.5f ? (t + 0.5f) - 0.5f : t;
    const float keep = 1.0f - t_kept;
    uint64_t mixed = 0;
    for (int i = 0; i < 4; i++) {
        const float a = (float)(int32_t)((from >> (8 * i)) & 0xFFu);
        const float b = (float)(int32_t)((to >> (8 * i)) & 0xFFu);
        const float sum = a * keep + b * t;
        mixed |= (uint64_t)((uint32_t)(int32_t)sum & 0xFFu) << (8 * i);
    }
    return mixed;
}

#ifdef __cplusplus
}
#endif

#endif /* OPENRAC_PS2FLOAT_H */
