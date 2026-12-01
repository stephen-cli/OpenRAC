/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The C library's memory and string functions the game calls whose code is
 * still assembly in the decompilation (libraries.tsv), on game memory a byte
 * at a time (guest.h, GREF). */
#include "openrac/game_host.h"
#include "openrac/game_lib.h"

/* memcmp */
int openrac_lib_memcmp(gaddr a, gaddr b, unsigned int n) {
    for (unsigned int i = 0; i < n; i++) {
        const int d = (int)GREF(unsigned char, a + i) - (int)GREF(unsigned char, b + i);
        if (d != 0) {
            return d;
        }
    }
    return 0;
}

/* memcpy */
gaddr openrac_lib_memcpy(gaddr dst, gaddr src, unsigned int n) {
    openrac_guest_copy(dst, src, n);
    return dst;
}

/* memchr */
gaddr openrac_lib_memchr(gaddr s, int c, unsigned int n) {
    for (unsigned int i = 0; i < n; i++) {
        if (GREF(unsigned char, s + i) == (unsigned char)c) {
            return s + i;
        }
    }
    return 0;
}

/* memset */
gaddr openrac_lib_memset(gaddr dst, int c, unsigned int n) {
    openrac_guest_fill(dst, c, n);
    return dst;
}

/* strchr */
gaddr openrac_lib_strchr(gaddr s, int c) {
    for (;; s++) {
        const char at = GREF(char, s);
        if (at == (char)c) {
            return s;
        }
        if (at == 0) {
            return 0;
        }
    }
}

/* strcmp */
int openrac_lib_strcmp(gaddr a, gaddr b) {
    for (;; a++, b++) {
        const unsigned char ca = GREF(unsigned char, a), cb = GREF(unsigned char, b);
        if (ca != cb || ca == 0) {
            return (int)ca - (int)cb;
        }
    }
}

/* strcpy */
gaddr openrac_lib_strcpy(gaddr dst, gaddr src) {
    openrac_guest_copy(dst, src, openrac_guest_strlen(src) + 1);
    return dst;
}

/* strlen */
int openrac_lib_strlen(gaddr s) {
    return (int)openrac_guest_strlen(s);
}

/* strncmp */
int openrac_lib_strncmp(gaddr a, gaddr b, int n) {
    for (; n > 0; a++, b++, n--) {
        const unsigned char ca = GREF(unsigned char, a), cb = GREF(unsigned char, b);
        if (ca != cb || ca == 0) {
            return (int)ca - (int)cb;
        }
    }
    return 0;
}

/* strncpy */
gaddr openrac_lib_strncpy(gaddr dst, gaddr src, int n) {
    int i = 0;
    for (; i < n; i++) {
        const char c = GREF(char, src + (gaddr)i);
        GREF(char, dst + (gaddr)i) = c;
        if (c == 0) {
            break;
        }
    }
    for (; i < n; i++) {
        GREF(char, dst + (gaddr)i) = 0;
    }
    return dst;
}

/* __extendsfdf2: float to double, which the console did in software. */
double openrac_lib___extendsfdf2(float f) {
    return (double)f;
}

/* __muldi3: the low 64 bits of a 64-bit product, which the console's 32-bit
 * multiplier built from halves (libgcc). Unsigned, so it wraps as there. */
long long openrac_lib___muldi3(long long a, long long b) {
    return (long long)((unsigned long long)a * (unsigned long long)b);
}

/* __udivdi3, __umoddi3: 64-bit unsigned division, which the console's 32-bit
 * divider built from halves (libgcc). A zero divisor, which libgcc divides by
 * on purpose to fault where a CPU does, gives what the EE's divu leaves: all
 * ones for the quotient, the dividend for the remainder. */
unsigned long long openrac_lib___udivdi3(unsigned long long a, unsigned long long b) {
    return b ? a / b : ~0ull;
}

unsigned long long openrac_lib___umoddi3(unsigned long long a, unsigned long long b) {
    return b ? a % b : a;
}

/* __divdi3, __moddi3: 64-bit signed division (libgcc's: the magnitudes divided as
 * __udivdi3 does, the quotient negated when the signs differ, the remainder given
 * the dividend's sign; -2^63 / -1 is -2^63). A zero divisor goes as in __udivdi3. */
long long openrac_lib___divdi3(long long a, long long b) {
    unsigned long long u = a < 0 ? 0ull - (unsigned long long)a : (unsigned long long)a;
    unsigned long long v = b < 0 ? 0ull - (unsigned long long)b : (unsigned long long)b;
    unsigned long long w = openrac_lib___udivdi3(u, v);
    return (long long)((a < 0) != (b < 0) ? 0ull - w : w);
}

long long openrac_lib___moddi3(long long a, long long b) {
    unsigned long long u = a < 0 ? 0ull - (unsigned long long)a : (unsigned long long)a;
    unsigned long long v = b < 0 ? 0ull - (unsigned long long)b : (unsigned long long)b;
    unsigned long long w = openrac_lib___umoddi3(u, v);
    return (long long)(a < 0 ? 0ull - w : w);
}

/* __fixunsdfdi: a double to an unsigned 64-bit integer (libgcc's soft-float
 * one: negative gives 0). Past 2^64 the console's result is not defined; this
 * saturates rather than leaving it to the host's conversion. */
unsigned long long openrac_lib___fixunsdfdi(double d) {
    if (!(d > 0.0)) {
        return 0;
    }
    if (d >= 18446744073709551616.0) {
        return ~0ull;
    }
    return (unsigned long long)d;
}

/* __main: what the console's start-up ran before main (global constructors;
 * the game has none). */
void openrac_lib___main(void) {}
