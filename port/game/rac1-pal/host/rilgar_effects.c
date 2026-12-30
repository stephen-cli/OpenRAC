/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 the OpenRAC contributors */

/*
 * Ratchet & Clank (PAL), Rilgar: draw callbacks run as host code.
 *
 * A draw callback's quads go to the window through func_L00_001FD1D8 (effect_quad.c), which reads
 * each record and its matrix back out of game memory. Translated, the callback also keeps its
 * records, matrix and counters in game memory, every float of them stored and read through the
 * byte-swapped path: some 6 microseconds a quad, where handing the quad over takes 2. Here the
 * same values are computed in the host's floats in the game's order, and each quad is handed
 * over as a host record (rac1_effect_quad_give). The helpers the game calls to build the matrix
 * are called as before, on a frame of game memory.
 */
#include <stdint.h>

#include "game_protos.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"

void rac1_effect_quad_give(openrac_game_quad* q, const float* m);

enum {
    MOBY_ROT_Z = 0x48,
    MOBY_PVARS = 0x78,
    WOBBLE_PHASE = 0x48,
    /* The control words of a quad record (+0x70): CLAMP_1, TEX0_1, TEX1_1, ALPHA_1. */
    TEX1_WOBBLE = 0xFF9000000260
};

/*
 * The draw callback of the wobbling effect, class 0x337 (func_L05_0030D678): a basis from the
 * moby (its rotation, a sway from its phase, the direction from the camera), then ten passes of
 * two textured quads, each pass's corners spread wider and further along. The quads' colours
 * tween between two of the level's colours by the pass.
 */
void func_L05_0030D678(gaddr moby) {
    enum { ROTATION = 0, POSITION = 16, MATRIX = 32, FRAME = 96 };
    GFRAME(frame, FRAME);
    const gaddr vars = GREF(gaddr, moby + MOBY_PVARS);
    func_L00_00250800(moby, 0, frame + POSITION);
    func_001F9BC0(frame + ROTATION);
    GREF(float, frame + ROTATION + 8) = GREF(float, moby + MOBY_ROT_Z);
    GREF(float, frame + ROTATION + 4) =
        func_001F9FA8(GREF(float, vars + WOBBLE_PHASE)) * 0.52359879f + 0.52359879f;
    const gaddr side = frame + MATRIX;
    const gaddr direction = frame + MATRIX + 16;
    const gaddr up = frame + MATRIX + 32;
    func_001FA218(side, frame + ROTATION);
    func_001F9BF0(direction, OPENRAC_LDATA(5, 0x001672C0u), frame + POSITION);
    func_L00_001FF4B0(direction, direction, 1.0f);
    func_001F9CA0(side, direction, up);
    func_001F9CA0(direction, up, side);
    openrac_qcopy(frame + MATRIX + 48, frame + POSITION);
    float matrix[16];
    openrac_guest_read_words(matrix, frame + MATRIX, 16);

    const uint64_t texture =
        (uint64_t)(long long)func_001F4868(GREF(int, OPENRAC_LDATA(5, 0x00161DCCu)));
    const uint64_t flags = (uint64_t)(int64_t)GREF(int, OPENRAC_LDATA(5, 0x00161DB4u))
                           | (uint64_t)(int64_t)GREF(int, OPENRAC_LDATA(5, 0x00161DB8u)) << 2
                           | (uint64_t)(int64_t)GREF(int, OPENRAC_LDATA(5, 0x00161DBCu)) << 4
                           | (uint64_t)(int64_t)GREF(int, OPENRAC_LDATA(5, 0x00161DC0u)) << 6
                           | 0x8000000000ull;
    const unsigned int from = (unsigned int)GREF(int, OPENRAC_LDATA(5, 0x00161DC4u));
    const unsigned int to = (unsigned int)GREF(int, OPENRAC_LDATA(5, 0x00161DC8u));
    float st[4][2];
    float base_a[4][4];
    float base_b[4][4];
    openrac_guest_read_words(st, OPENRAC_LDATA(5, 0x001D6B00u), 8);
    openrac_guest_read_words(base_a, OPENRAC_LDATA(5, 0x001D6B20u), 16);
    openrac_guest_read_words(base_b, OPENRAC_LDATA(5, 0x001D6B60u), 16);

    openrac_game_quad a;
    openrac_game_quad b;
    for (int i = 0; i < 10; i++) {
        const float pass = (float)i;
        for (int j = 0; j < 4; j++) {
            const float phase = (float)(i + (j & 1)) * 0.100000001f;
            const float sign = j > 1 ? -1.0f : 1.0f;
            const int color = (int)(long long)func_001FA8A8(from, to, phase);
            a.rgba[j] = (uint32_t)color;
            b.rgba[j] = (uint32_t)color;
            const float offset_a_x = phase * 8.0f * sign;
            const float offset_a_z = pass * 10.0f;
            const float offset_b_x = phase * 6.0f * sign;
            const float offset_b_z = pass * 12.0f;
            a.corner[j][0] = base_a[j][0] + offset_a_x;
            a.corner[j][1] = base_a[j][1];
            a.corner[j][2] = base_a[j][2] + offset_a_z;
            a.corner[j][3] = base_a[j][3];
            b.corner[j][0] = base_b[j][0] + offset_b_x;
            b.corner[j][1] = base_b[j][1];
            b.corner[j][2] = base_b[j][2] + offset_b_z;
            b.corner[j][3] = base_b[j][3];
        }
        /* The record's other words, as the game set them before its passes: CLAMP 0. */
        for (int k = 0; k < 4; k++) {
            a.st[k][0] = st[k][0];
            a.st[k][1] = st[k][1];
            b.st[k][0] = st[k][0];
            b.st[k][1] = st[k][1];
        }
        a.clamp = 0;
        a.tex0 = texture;
        a.tex1 = TEX1_WOBBLE;
        a.alpha = flags;
        b.clamp = 0;
        b.tex0 = texture;
        b.tex1 = TEX1_WOBBLE;
        b.alpha = flags;
        rac1_effect_quad_give(&a, matrix);
        rac1_effect_quad_give(&b, matrix);
    }
}
