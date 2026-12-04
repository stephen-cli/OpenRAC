/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * What the SPU probe's two programs share (README.md): the block the PPU gives the SPU its work
 * in, and the pose arithmetic both run, from one source. */

#ifndef OPENRAC_SPU_PROBE_H
#define OPENRAC_SPU_PROBE_H

#include <stdint.h>

/* The work, in main memory at a 128-byte line; addresses are the process's own (32 bits). */
enum {
    kExit = 0,
    kNothing = 1,   /* the way there and back alone */
    kPoll = 2,      /* from here the SPU reads this block in a loop instead of waiting for a signal */
    kSignal = 3,    /* and from here it waits for the signal again */
    kSmallGets = 4, /* `count` reads of `size` bytes from `in`, spread over `span` bytes */
    kBulkGet = 5,   /* `count` bytes from `in`, 16 KB at a time */
    kInstances = 6, /* `count` instances' constants: models at `in` every kInstanceStride bytes */
    kPoses = 7,       /* `count` mobys' palettes: PoseHeader records at `in` */
    kPosesInFours = 8 /* the same, the SPU working four floats at a time */
};

struct Work {
    uint32_t round; /* a new number: new work */
    uint32_t command;
    uint32_t count;
    uint32_t size;
    uint32_t span;
    uint32_t in;
    uint32_t out;
    uint32_t weights; /* kInstances: five rows of four splatted quadwords (320 bytes) */
    uint32_t done;    /* the address of 16 bytes: the SPU writes the round there when it is through */
    uint32_t padding[23];
};

enum {
    kInstanceStride = 120, /* an instance's record in the renderer's buffer: the model first */
    kInstanceCommands = 176 /* the bytes of commands an instance takes: its constants at +16 */
};

/* A moby to pose: `joints` JointIn records at `in`, as many 64-byte matrices to `out`. */
struct PoseHeader {
    uint32_t joints;
    uint32_t in;
    uint32_t out;
    float t;
};

struct JointIn {
    int16_t key_a[4]; /* quaternions as the game's frames keep them */
    int16_t key_b[4];
    float rest[3];
    int32_t parent; /* an earlier joint, or -1 */
    float bind[4][4];
};

enum { kMostJoints = 0x70 };

/* 1 / sqrt(n): each processor's own. */
#ifdef __SPU__
#include <spu_intrinsics.h>
static inline float probe_rsqrt(float n) {
    const vec_float4 v = spu_promote(n, 0);
    const vec_float4 e = spu_rsqrte(v);
    /* One Newton step: e * (1.5 - 0.5 n e e). */
    const vec_float4 half = spu_mul(spu_splats(0.5f), v);
    const vec_float4 r = spu_madd(spu_nmsub(spu_mul(half, e), e, spu_splats(0.5f)), e, e);
    return spu_extract(r, 0);
}
#else
#include <math.h>
static inline float probe_rsqrt(float n) {
    return 1.0f / sqrtf(n);
}
#endif

/* The palette of one moby, as evaluate_keys_host (assets/geometry/moby_animation_host.cpp) works
 * the common case out: two keys blended the shorter way round, each joint's matrix after its
 * parent's, then the inverse bind matrix. `pose` is room for the joints' own matrices. */
static inline void probe_pose(
    const struct JointIn* in, uint32_t joints, float t, float (*pose)[4][3], float (*out)[4][4]
) {
    const float u = 1.0f - t;
    uint32_t j;
    for (j = 0; j < joints; ++j) {
        const struct JointIn* joint = &in[j];
        float a[4], b[4], q[4];
        float d = 0.0f, n = 0.0f, scale, s;
        float rows[3][3];
        float identity[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
        const float (*p)[3] = joint->parent >= 0 ? pose[joint->parent] : identity;
        int k, i;
        for (k = 0; k < 4; ++k) {
            a[k] = (float)joint->key_a[k] / 32768.0f;
            b[k] = (float)joint->key_b[k] / 32768.0f;
            d += a[k] * b[k];
        }
        s = d < 0.0f ? -t : t;
        for (k = 0; k < 4; ++k) {
            q[k] = a[k] * u + b[k] * s;
            n += q[k] * q[k];
        }
        scale = n > 0.0f ? probe_rsqrt(n) : 0.0f;
        for (k = 0; k < 4; ++k) {
            q[k] *= scale;
        }
        {
            const float x = q[0], y = q[1], z = q[2], w = q[3];
            const float x2 = x + x, y2 = y + y, z2 = z + z;
            const float xw2 = x2 * w, yw2 = y2 * w, zw2 = z2 * w;
            const float xx2 = x2 * x, yx2 = y2 * x, zx2 = z2 * x;
            const float yy2 = y2 * y, zy2 = z2 * y, zz2 = z2 * z;
            rows[0][0] = 1.0f - yy2 - zz2;
            rows[0][1] = yx2 - zw2;
            rows[0][2] = zx2 + yw2;
            rows[1][0] = zw2 + yx2;
            rows[1][1] = 1.0f - xx2 - zz2;
            rows[1][2] = zy2 - xw2;
            rows[2][0] = zx2 - yw2;
            rows[2][1] = xw2 + zy2;
            rows[2][2] = 1.0f - xx2 - yy2;
        }
        for (i = 0; i < 4; ++i) {
            const float* v = i < 3 ? rows[i] : joint->rest;
            for (k = 0; k < 3; ++k) {
                pose[j][i][k] =
                    p[0][k] * v[0] + p[1][k] * v[1] + p[2][k] * v[2] + (i < 3 ? 0.0f : p[3][k]);
            }
        }
        for (i = 0; i < 4; ++i) {
            const float* v = joint->bind[i];
            for (k = 0; k < 3; ++k) {
                out[j][i][k] = pose[j][0][k] * v[0] + pose[j][1][k] * v[1] + pose[j][2][k] * v[2]
                               + (i < 3 ? 0.0f : pose[j][3][k]);
            }
            out[j][i][3] = i < 3 ? 0.0f : 1.0f;
        }
    }
}

#endif
