/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 the OpenRAC contributors */

/*
 * Ratchet & Clank (PAL): six of the game's math routines whose C reads a float's bits.
 *
 * FastArcTan (func_001FA058), its level copy fast_atan2 (func_L00_001FF860) and euler_to_matrix
 * (func_001FA218) take a sign or an exponent from a float's bits through a union, as the console's
 * code did with a register move. Translated, the union lies in game memory, and a float stored and
 * read back as an integer stalls the PS3's processor some fifty cycles each time: 2.4 microseconds
 * an arc tangent, some 570 of the three a Kerwan update.
 *
 * Here the same values come from comparisons: a sign bit is "below zero, or a zero that is
 * negative" (only a zero's bits are read), an exponent of zero is "smaller than the smallest
 * normal number", and the quotient's guard is the divisor's size. Every sum and product is the
 * C's, in its order, and kept scalar: the PS3's vector unit rounds to nearest whatever the mode,
 * and the game's arithmetic there is rounded toward zero (ee.h).
 */
#include <stdint.h>

#include "game_protos.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "openrac/ps2float.h"

#if defined(__lv2ppu__)
#define FAST_SCALAR __attribute__((optimize("no-tree-vectorize")))
#else
#define FAST_SCALAR
#endif

/* The smallest normal float: below it the exponent bits are zero. */
#define SMALLEST_NORMAL 1.17549435e-38f
#define LARGEST 3.40282347e38f

/* A float's sign bit. */
static inline int sign_bit(float f) {
    return f < 0.0f || (f == 0.0f && __builtin_signbit(f) != 0);
}

/* openrac_fdiv(lo - hi, lo + hi) for 0 <= lo <= hi, 0 < hi: the quotient lies in [-1, 0], so only
 * a divisor without an exponent is guarded, the answer the largest number of the quotient's
 * sign (a zero dividend is +0 here: lo - lo). */
static inline float reduced(float lo, float hi) {
    const float above = lo - hi;
    const float below = lo + hi;
    if (below < SMALLEST_NORMAL) {
        return above < 0.0f ? -LARGEST : LARGEST;
    }
    return above / below;
}

/* FastArcTan(a, b) = atan2(b, a) on the VU0 polynomial: coefficients at D_001DE6A0, the octant's
 * factor and term at D_001DE6C0 (a level's copies when one is loaded). */
FAST_SCALAR float func_001FA058(float a, float b) {
    const int sa = sign_bit(a);
    const int sb = sign_bit(b);
    const float fa = __builtin_fabsf(a);
    const float fb = __builtin_fabsf(b);
    /* The sign of fa - fb: equal numbers leave +0. */
    const int s3 = fa < fb;
    const float mn = s3 ? fa : fb;
    const float mx = s3 ? fb : fa;
    if (mx <= 0.0f) {
        return 0.0f;
    }

    const float t = reduced(mn, mx);
    const int k = s3 + 2 * sb + 4 * sa;
    const gaddr coefficients = OPENRAC_DATA(0x001DE6A0u);
    const gaddr octants = OPENRAC_DATA(0x001DE6C0u);

    const float u = t * t;
    const float v = u * u;
    const float w8 = v * v;
    float p1x;
    float p1y = t * u;
    float p1z = t * v;
    float p1w = (t * v) * u;
    float p2x = t * w8;
    float p2y = (t * u) * w8;
    float p2z = (t * v) * w8;
    float p2w = ((t * v) * u) * w8;

    p1x = t * GREF(float, coefficients);
    p1y = p1y * GREF(float, coefficients + 4);
    p1z = p1z * GREF(float, coefficients + 8);
    p1w = p1w * GREF(float, coefficients + 12);
    p2x = p2x * GREF(float, coefficients + 16);
    p2y = p2y * GREF(float, coefficients + 20);
    p2z = p2z * GREF(float, coefficients + 24);
    p2w = p2w * GREF(float, coefficients + 28);

    float acc = p1x + p1y;
    acc = acc + p1z;
    acc = acc + p1w;
    acc = acc + p2x;
    acc = acc + p2y;
    acc = acc + p2z;
    const float s = acc + p2w;

    const float r = (0.78539819f + s) * GREF(float, octants + 8u * (gaddr)k);
    return r + GREF(float, octants + 8u * (gaddr)k + 4);
}

/* fast_atan2, the level programs' copy: its tables at D_L00_001C27A0 and D_L00_001C27C0, the
 * octant's index doubled already. */
FAST_SCALAR float func_L00_001FF860(float a, float b) {
    const float A = __builtin_fabsf(a);
    const float B = __builtin_fabsf(b);
    const unsigned sT = A < B;
    const float lo = sT ? A : B;
    const float hi = sT ? B : A;
    if (hi <= 0.0f) {
        return 0.0f;
    }
    const float t = reduced(lo, hi);
    const gaddr coefficients = OPENRAC_LDATA(0, 0x001C27A0u);
    const gaddr octants = OPENRAC_LDATA(0, 0x001C27C0u);

    float x1 = t;
    float y1 = t;
    float z1 = t;
    float w1 = t;
    const float t2 = t * t;
    const float t4 = t2 * t2;
    const float t8 = t4 * t4;
    y1 = y1 * t2;
    z1 = z1 * t4;
    w1 = w1 * t4;
    w1 = w1 * t2;
    float x2 = x1 * t8;
    float y2 = y1 * t8;
    float z2 = z1 * t8;
    float w2 = w1 * t8;
    x1 = x1 * GREF(float, coefficients);
    y1 = y1 * GREF(float, coefficients + 4);
    z1 = z1 * GREF(float, coefficients + 8);
    w1 = w1 * GREF(float, coefficients + 12);
    x2 = x2 * GREF(float, coefficients + 16);
    y2 = y2 * GREF(float, coefficients + 20);
    z2 = z2 * GREF(float, coefficients + 24);
    w2 = w2 * GREF(float, coefficients + 28);

    float acc = x1 + y1;
    acc = acc + z1;
    acc = acc + w1;
    acc = acc + x2;
    acc = acc + y2;
    acc = acc + z2;
    const float p = acc + w2;

    float pr = 0.78539818525f + p;
    const unsigned k = sT * 2 + (unsigned)sign_bit(b) * 4 + (unsigned)sign_bit(a) * 8;
    pr = pr * GREF(float, octants + 4u * k);
    return pr + GREF(float, octants + 4u * k + 4);
}

/* euler_to_matrix: out's four rows from the angles in[0..2] (x, y, z), R = Rz.Ry.Rx from the
 * identity, a step skipped when its angle has no exponent; sine and cosine by the microprogram's
 * polynomial on the angle folded into [-pi/2, pi/2]. */
FAST_SCALAR void func_001FA218(gaddr out, gaddr in) {
    /* pi/2 (0x3FC90FDA), pi, -pi, then the x^3, x^5, x^7 and x^9 coefficients (0xBE2AAAA4,
     * 0x3C08873E, 0xB94FB21D, 0x362E9C14). */
    static const float k[7] = {
        0x1.921fb4p+0f,  0x1.921fb4p+1f,  -0x1.921fb4p+1f, -0x1.555548p-3f,
        0x1.110e7cp-7f, -0x1.9f643ap-13f, 0x1.5d3828p-19f,
    };
    float r[3][4];
    float m[3][4];
    float nr[4];

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            r[i][j] = (i == j) ? 1.0f : 0.0f;
        }
    }

    for (int step = 0; step < 3; step++) {
        const float a = GREF(float, in + 4u * (gaddr)step);
        float sc[2];

        if (__builtin_fabsf(a) < SMALLEST_NORMAL) {
            continue;
        }
        for (int n = 0; n < 2; n++) {
            float x = (n == 0) ? a : a + k[0];
            float t = k[1] - x;
            if (!(t < x)) {
                t = x;
            }
            x = k[2] - x;
            if (t > x) {
                x = t;
            }
            const float x2 = x * x;
            const float x3 = x * x2;
            const float x5 = x3 * x2;
            const float x7 = x5 * x2;
            const float x9 = x7 * x2;
            float acc = x * 1.0f;
            acc = acc + x3 * k[3];
            acc = acc + x5 * k[4];
            acc = acc + x7 * k[5];
            acc = acc + x9 * k[6];
            sc[n] = acc;
        }
        /* sc[0] the sine, sc[1] the cosine. */
        if (step == 0) {
            r[1][1] = 0.0f + sc[1];
            r[1][2] = 0.0f + sc[0];
            r[2][2] = 0.0f + sc[1];
            r[2][1] = 0.0f - sc[0];
            continue;
        }
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 4; j++) {
                m[i][j] = 0.0f;
            }
        }
        if (step == 1) {
            m[0][0] = 0.0f + sc[1];
            m[0][2] = 0.0f - sc[0];
            m[1][1] = 1.0f;
            m[2][0] = 0.0f + sc[0];
            m[2][2] = 0.0f + sc[1];
        } else {
            m[0][0] = 0.0f + sc[1];
            m[0][1] = 0.0f + sc[0];
            m[1][0] = 0.0f - sc[0];
            m[1][1] = 0.0f + sc[1];
            m[2][2] = 1.0f;
        }
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 4; j++) {
                nr[j] = (m[0][j] * r[i][0] + m[1][j] * r[i][1]) + m[2][j] * r[i][2];
            }
            for (int j = 0; j < 4; j++) {
                r[i][j] = nr[j];
            }
        }
    }

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            GREF(float, out + 4u * (gaddr)(i * 4 + j)) = r[i][j];
        }
    }
    GREF(float, out + 48) = 0.0f;
    GREF(float, out + 52) = 0.0f;
    GREF(float, out + 56) = 0.0f;
    GREF(float, out + 60) = 1.0f;
}

/* FastTweenColor(from, to, t): the game's C computes in the EE's arithmetic (hostgen.json
 * "ps2_float"), each operation a call that moves its floats' bits through memory; the same
 * results in the host's floats for every t from 0 to 1, on integers for any other
 * (openrac_ps2_tween_rgba_in_ee_mode). Rilgar's sea and its lights tween some 400 colours a
 * tick. */
unsigned long long func_001FA8A8(unsigned int from, unsigned int to, float t) {
    return openrac_ps2_tween_rgba_in_ee_mode(from, to, t);
}

/* The hand C's vu_times (hand/game_fastfunc.c): a product with an exponent-0 factor is the zero
 * of the signs' XOR, else the EE's product (that file's static helpers compute as the EE does,
 * hostgen's "ps2_float" for FastTweenColor beside them). Translated, each call stored both floats
 * in game memory and read their bits back; Rilgar makes some 8,000 a tick, nearly all here. */
static inline float vu_times(float a, float b) {
    return openrac_ps2_mul_in_ee_mode(a, b);
}

/* out = m * v for four columns and all of v (func_001F9EE8), or for three columns and the
 * column (0, 0, 0, 1) (func_001F9EC0): the hand C's products and sums in its order. */
static inline void times_columns(gaddr out, gaddr v, gaddr m, int last_column_unit) {
    const float x = GREF(float, v);
    const float y = GREF(float, v + 4);
    const float z = GREF(float, v + 8);
    const float w = GREF(float, v + 12);
    float r[4];
    for (int i = 0; i < 4; i++) {
        const gaddr c = m + 4u * (gaddr)i;
        float sum = vu_times(GREF(float, c), x);
        sum = sum + vu_times(GREF(float, c + 16), y);
        sum = sum + vu_times(GREF(float, c + 32), z);
        const float last = last_column_unit ? (i == 3 ? 1.0f : 0.0f) : GREF(float, c + 48);
        r[i] = sum + vu_times(last, w);
    }
    for (int i = 0; i < 4; i++) {
        GREF(float, out + 4u * (gaddr)i) = r[i];
    }
}

FAST_SCALAR void func_001F9EE8(gaddr out, gaddr v, gaddr m) {
    times_columns(out, v, m, 0);
}

FAST_SCALAR void func_001F9EC0(gaddr out, gaddr v, gaddr m) {
    times_columns(out, v, m, 1);
}
