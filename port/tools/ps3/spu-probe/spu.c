/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The SPU probe's SPU program (README.md): waits for work, does it, says so. */

#include <stdint.h>
#include <string.h>

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>

#include "probe.h"

enum { kTag = 1, kMost = 16384 };

static void wait_dma(void) {
    mfc_write_tag_mask(1u << kTag);
    mfc_read_tag_status_all();
}

static void get(void* local, uint32_t address, uint32_t bytes) {
    mfc_get(local, address, bytes, kTag, 0, 0);
    wait_dma();
}

static void put(void* local, uint32_t address, uint32_t bytes) {
    mfc_put(local, address, bytes, kTag, 0, 0);
    wait_dma();
}

/* Any size, 16 KB at a time; both ends at 16-byte lines. */
static void get_all(void* local, uint32_t address, uint32_t bytes) {
    uint32_t at;
    for (at = 0; at < bytes; at += kMost) {
        mfc_get((char*)local + at, address + at, bytes - at < kMost ? bytes - at : kMost, kTag, 0, 0);
    }
    wait_dma();
}

static void put_all(void* local, uint32_t address, uint32_t bytes) {
    uint32_t at;
    for (at = 0; at < bytes; at += kMost) {
        mfc_put((char*)local + at, address + at, bytes - at < kMost ? bytes - at : kMost, kTag, 0, 0);
    }
    wait_dma();
}

static uint32_t up16(uint32_t bytes) {
    return (bytes + 15) & ~15u;
}

static struct Work work __attribute__((aligned(128)));
static uint32_t done[4] __attribute__((aligned(16)));
static unsigned char in_room[kMost + 16] __attribute__((aligned(128)));
static unsigned char out_room[2 * kMost] __attribute__((aligned(128)));
static struct PoseHeader headers[1024] __attribute__((aligned(128)));
static float pose_room[kMostJoints][4][3];
static vec_float4 weights[5][4];

static uint32_t small_gets(void) {
    uint32_t seed = 12345, sum = 0, i;
    const uint32_t lines = work.span / 16;
    for (i = 0; i < work.count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        get(in_room, work.in + (seed >> 8) % lines * 16, work.size);
        sum += in_room[0];
    }
    return sum;
}

static uint32_t bulk_get(void) {
    uint32_t at, sum = 0;
    for (at = 0; at < work.count; at += kMost) {
        get(in_room, work.in + at, work.count - at < kMost ? work.count - at : kMost);
        sum += in_room[0];
    }
    return sum;
}

/* Four floats from anywhere. */
static inline vec_float4 load(const float* from) {
    const uintptr_t address = (uintptr_t)from;
    const unsigned shift = address & 15;
    const vec_uchar16* line = (const vec_uchar16*)(address & ~(uintptr_t)15);
    return (vec_float4
    )spu_or(spu_slqwbyte(line[0], shift), spu_rlmaskqwbyte(line[1], (int)shift - 16));
}

static void instances(void) {
    const vec_uchar16 high = {0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 20, 21, 22, 23};
    const vec_uchar16 low = {8, 9, 10, 11, 24, 25, 26, 27, 12, 13, 14, 15, 28, 29, 30, 31};
    const uint32_t a_chunk = kMost / kInstanceStride; /* 136 instances: 16,320 bytes */
    const vec_float4 raw = spu_splats(-1024.0f);
    uint32_t first;
    get(weights, work.weights, sizeof weights);
    for (first = 0; first < work.count; first += a_chunk) {
        const uint32_t n = work.count - first < a_chunk ? work.count - first : a_chunk;
        uint32_t i;
        get(in_room, work.in + first * kInstanceStride, up16(n * kInstanceStride));
        for (i = 0; i < n; ++i) {
            const float* model = (const float*)(in_room + i * kInstanceStride);
            vec_float4* out = (vec_float4*)(out_room + i * kInstanceCommands);
            const vec_float4 c0 = load(model), c1 = load(model + 4);
            const vec_float4 c2 = load(model + 8), c3 = load(model + 12);
            const vec_float4 xs02 = spu_shuffle(c0, c2, high), xs13 = spu_shuffle(c1, c3, high);
            const vec_float4 zs02 = spu_shuffle(c0, c2, low), zs13 = spu_shuffle(c1, c3, low);
            const vec_float4 row0 = spu_shuffle(xs02, xs13, high);
            const vec_float4 row1 = spu_shuffle(xs02, xs13, low);
            const vec_float4 row2 = spu_shuffle(zs02, zs13, high);
            const vec_float4 row3 = spu_shuffle(zs02, zs13, low);
            vec_float4 sum[5];
            int r;
            for (r = 0; r < 5; ++r) {
                /* The order of the renderer's sums: each product, then one after the other. */
                sum[r] = spu_add(
                    spu_add(
                        spu_add(spu_mul(weights[r][0], row0), spu_mul(weights[r][1], row1)),
                        spu_mul(weights[r][2], row2)
                    ),
                    spu_mul(weights[r][3], row3)
                );
            }
            out[0] = (vec_float4)(vec_uint4){0, 0, 0x00841efc, first + i};
            out[1] = sum[0];
            out[2] = sum[1];
            out[3] = sum[2];
            out[4] = sum[3];
            out[5] = spu_mul(raw, sum[4]);
            out[6] = load(model + 16);
            out[7] = spu_insert(0.0f, row0, 3);
            out[8] = spu_insert(1.0f, row1, 3);
            out[9] = spu_insert((float)((first + i) & 1), row2, 3);
        }
        put_all(out_room, work.out + first * kInstanceCommands, n * kInstanceCommands);
    }
}

/* probe_pose four floats at a time: a joint's quaternion is one register, a matrix four. */
#define WORDS(a, b, c, d)                                                                          \
    ((vec_uchar16){4 * (a), 4 * (a) + 1, 4 * (a) + 2, 4 * (a) + 3, 4 * (b), 4 * (b) + 1,          \
                   4 * (b) + 2, 4 * (b) + 3, 4 * (c), 4 * (c) + 1, 4 * (c) + 2, 4 * (c) + 3,      \
                   4 * (d), 4 * (d) + 1, 4 * (d) + 2, 4 * (d) + 3})
#define SIGNS(a, b, c) ((vec_float4)(vec_uint4){(a) << 31, (b) << 31, (c) << 31, 0})
#define LANE(v, k) spu_shuffle(v, v, WORDS(k, k, k, k))

static inline vec_float4 sum_of(vec_float4 v) {
    const vec_float4 pairs = spu_add(v, spu_rlqwbyte(v, 8));
    return spu_add(pairs, spu_rlqwbyte(pairs, 4));
}

/* m's three axis registers by v's first three lanes. */
static inline vec_float4 turned(const vec_float4* m, vec_float4 v) {
    return spu_madd(m[2], LANE(v, 2), spu_madd(m[1], LANE(v, 1), spu_mul(m[0], LANE(v, 0))));
}

static vec_float4 pose_fours[kMostJoints][4];

static void pose_in_fours(const struct JointIn* in, uint32_t joints, float t_, vec_float4* out) {
    static const vec_float4 identity[4] = {
        {1.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 0.0f}};
    const vec_uchar16 first_key = {0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7};
    const vec_uchar16 second_key = {8, 9, 8, 9, 10, 11, 10, 11, 12, 13, 12, 13, 14, 15, 14, 15};
    const vec_float4 t = spu_splats(t_);
    const vec_float4 u = spu_splats(1.0f - t_);
    const vec_float4 zero = spu_splats(0.0f);
    const vec_float4 xyz = (vec_float4)(vec_uint4){0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0};
    const vec_float4 last = {0.0f, 0.0f, 0.0f, 1.0f};
    uint32_t j;
    for (j = 0; j < joints; ++j) {
        const vec_short8 keys = *(const vec_short8*)&in[j];
        const vec_float4 rest = *(const vec_float4*)in[j].rest;
        const vec_float4* bind = (const vec_float4*)in[j].bind;
        const vec_float4* p = in[j].parent >= 0 ? pose_fours[in[j].parent] : identity;
        const vec_float4 a =
            spu_convtf(spu_rlmaska((vec_int4)spu_shuffle(keys, keys, first_key), -16), 15);
        const vec_float4 b =
            spu_convtf(spu_rlmaska((vec_int4)spu_shuffle(keys, keys, second_key), -16), 15);
        const vec_float4 d = sum_of(spu_mul(a, b));
        const vec_float4 s = spu_sel(t, spu_sub(zero, t), spu_cmpgt(zero, d));
        vec_float4 q = spu_madd(b, s, spu_mul(a, u));
        const vec_float4 n = sum_of(spu_mul(q, q));
        const vec_float4 e = spu_rsqrte(n);
        const vec_float4 half = spu_mul(spu_splats(0.5f), n);
        const vec_float4 scale = spu_and(
            spu_madd(spu_nmsub(spu_mul(half, e), e, spu_splats(0.5f)), e, e),
            (vec_float4)spu_cmpgt(n, zero)
        );
        vec_float4 q2, A, B, C, W, rows[3];
        vec_float4* mine = pose_fours[j];
        int i;
        q = spu_mul(q, scale);
        q2 = spu_add(q, q);
        A = spu_mul(q2, LANE(q, 0));
        B = spu_mul(q2, LANE(q, 1));
        C = spu_mul(q2, LANE(q, 2));
        W = spu_mul(q2, LANE(q, 3));
        rows[0] = spu_add(
            spu_add(identity[0], spu_xor(spu_shuffle(A, B, WORDS(5, 1, 2, 0)), SIGNS(1u, 0u, 0u))),
            spu_xor(spu_shuffle(C, W, WORDS(2, 6, 5, 0)), SIGNS(1u, 1u, 0u))
        );
        rows[1] = spu_add(
            spu_add(identity[1], spu_xor(spu_shuffle(A, B, WORDS(1, 0, 6, 0)), SIGNS(0u, 1u, 0u))),
            spu_xor(spu_shuffle(C, W, WORDS(6, 2, 4, 0)), SIGNS(0u, 1u, 1u))
        );
        rows[2] = spu_add(
            spu_add(identity[2], spu_xor(spu_shuffle(A, B, WORDS(2, 6, 0, 0)), SIGNS(0u, 0u, 1u))),
            spu_xor(spu_shuffle(W, B, WORDS(1, 0, 5, 0)), SIGNS(1u, 0u, 1u))
        );
        for (i = 0; i < 3; ++i) {
            mine[i] = turned(p, rows[i]);
        }
        mine[3] = spu_add(turned(p, rest), p[3]);
        for (i = 0; i < 3; ++i) {
            out[j * 4 + i] = spu_and(turned(mine, bind[i]), xyz);
        }
        out[j * 4 + 3] = spu_or(spu_and(spu_add(turned(mine, bind[3]), mine[3]), xyz), last);
    }
}

static void poses(int in_fours) {
    uint32_t i;
    get_all(headers, work.in, up16(work.count * sizeof(struct PoseHeader)));
    for (i = 0; i < work.count && i < 1024; ++i) {
        const struct PoseHeader* header = &headers[i];
        if (header->joints == 0 || header->joints > kMostJoints) {
            continue;
        }
        get(in_room, header->in, header->joints * sizeof(struct JointIn));
        if (in_fours) {
            pose_in_fours(
                (const struct JointIn*)in_room, header->joints, header->t, (vec_float4*)out_room
            );
        } else {
            probe_pose(
                (const struct JointIn*)in_room, header->joints, header->t, pose_room,
                (float (*)[4][4])out_room
            );
        }
        put(out_room, header->out, header->joints * 64);
    }
}

int main(uint64_t work_at, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
    uint32_t last = 0;
    int polling = 0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    for (;;) {
        if (!polling) {
            spu_read_signal1();
        }
        get(&work, (uint32_t)work_at, sizeof work);
        if (work.round == last) {
            continue;
        }
        last = work.round;
        done[1] = 0;
        switch (work.command) {
            case kExit:
                spu_thread_exit(0);
                break;
            case kPoll:
                polling = 1;
                break;
            case kSignal:
                polling = 0;
                break;
            case kSmallGets:
                done[1] = small_gets();
                break;
            case kBulkGet:
                done[1] = bulk_get();
                break;
            case kInstances:
                instances();
                break;
            case kPoses:
                poses(0);
                break;
            case kPosesInFours:
                poses(1);
                break;
            default:
                break;
        }
        done[0] = last;
        put(done, work.done, sizeof done);
    }
    return 0;
}
