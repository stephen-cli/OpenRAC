/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 the OpenRAC contributors */

/*
 * Ratchet & Clank (PAL): the liquid grid's animated texture (vu0_lerp_vertex_table_pairs,
 * func_L02_00250C78; its caller func_L02_002A52D0 sends the image to the GS every tick).
 *
 * 4,096 texels, each the blend of two frames' texels through one palette:
 * out = trunc(colour[a[k]] * (1 - t) + colour[b[k]] * t) in each of R, G, B and A, the low byte
 * kept. The console stages the palette in the scratchpad and blends in VU0; the decompilation's C
 * (func_L02_00250C78__game) does the same sums a channel at a time, 16,384 conversions of a float
 * to an integer and as many numbers read from game memory, 1.5 ms a tick on the PS3.
 *
 * Here the palette's products with both weights are tabled first (512 colours), the indices and
 * the texels cross game memory a run at a time, and a run's sums are converted into an array that
 * is read only after the run: a conversion read back at once goes through the stack, which stalls
 * the PS3's processor each time. The sums are the C's: two products, then their sum.
 *
 * On the PS3 the blend is the scene's SPU's (openrac_game_palette_blend, game_host.h), with the
 * same sums, while the game's thread goes on with its draw; the texels are in game memory before
 * the tick's display lists are read. The indices and the palette are the level's and the weight is
 * passed: nothing the SPU reads changes in the meantime. The blend below is the PPU's, for other
 * hosts and for a blend the SPU does not give back.
 */
#include <stdint.h>

#include "game_protos.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"

enum { RUN = 64 };

/* The PS3's vector unit rounds to nearest whatever the mode, and the game's arithmetic there is
 * rounded toward zero (ee.h): sums the compiler turned into vector instructions gave one texel
 * byte in ten a step off the C's. */
#if defined(__lv2ppu__)
#define LIQUID_SCALAR __attribute__((optimize("no-tree-vectorize")))
#else
#define LIQUID_SCALAR
#endif

LIQUID_SCALAR static void blend(const openrac_game_blend* job) {
    const gaddr dst = job->dst;
    const gaddr idx_a = job->indices_a;
    const gaddr idx_b = job->indices_b;
    const float t = job->t;
    /* A byte's value as a float, from a table: the conversion of an integer goes through the
     * stack too. */
    static float as_float[256];
    static int as_float_set;
    if (!as_float_set) {
        for (int i = 0; i < 256; ++i) {
            as_float[i] = (float)i;
        }
        as_float_set = 1;
    }

    uint8_t colours[256 * 4];
    openrac_guest_export(colours, job->palette, sizeof colours);
    const float keep = 1.0f - t;
    float kept[256][4];
    float taken[256][4];
    for (int i = 0; i < 256; ++i) {
        for (int lane = 0; lane < 4; ++lane) {
            const float value = as_float[colours[i * 4 + lane]];
            kept[i][lane] = value * keep;
            taken[i][lane] = value * t;
        }
    }

    const int count = job->count;
    for (int k = 0; k < count; k += RUN) {
        const int run = count - k < RUN ? count - k : RUN;
        uint8_t a[RUN];
        uint8_t b[RUN];
        int32_t sums[RUN][4];
        uint8_t texels[RUN * 4];
        openrac_guest_export(a, idx_a + (gaddr)k, (size_t)run);
        openrac_guest_export(b, idx_b + (gaddr)k, (size_t)run);
        for (int i = 0; i < run; ++i) {
            const float* x = kept[a[i]];
            const float* y = taken[b[i]];
            for (int lane = 0; lane < 4; ++lane) {
                sums[i][lane] = (int32_t)(x[lane] + y[lane]);
            }
        }
        for (int i = 0; i < run * 4; ++i) {
            texels[i] = (uint8_t)sums[i / 4][i % 4];
        }
        openrac_guest_import(dst + 4u * (gaddr)k, texels, 4u * (size_t)run);
    }
}

void func_L02_00250C78(
    gaddr dst, gaddr idx_a, gaddr pal, gaddr idx_b, gaddr unused, int size, float t
) {
    (void)unused;
    const openrac_game_blend job = {dst, idx_a, pal, idx_b, (size >> 2) * 4, t};
    if (!openrac_game_palette_blend(&job, blend)) {
        blend(&job);
    }
}
