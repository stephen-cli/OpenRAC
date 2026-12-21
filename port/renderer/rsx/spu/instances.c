/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The RSX layer's SPU program (rsxgl_spu.h): the commands of a draw's instances, written into
 * the layer's command buffer. An instance of a tie or a shrub is the binding of its colours,
 * nine vertex constants (the sums of rsxgl_draw.cpp's mesh_instance_constants, in its order) and
 * the draw's own words; the layer's thread on the PPU shares its core and its cache with the
 * game's, and this processor has nothing else to do. It makes the tests of which instances a view
 * sees as well (SpuTest).
 *
 * It cuts a product and a sum short where the PPU's vector unit rounds to the nearest: its
 * constants differ from the PPU's in their last bits. (The same sums in doubles, rounded as the
 * PPU rounds, were the PPU's to the bit on a console and took this processor ten times as long:
 * the layer waited for it.) An instance is drawn with this processor's constants in every pass,
 * or with the PPU's in every pass (rsxgl_draw.cpp, queue_instances). */

#include <stdint.h>

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>

#include "instances.h"

enum { kTag = 1, kRoom = 16384, kMostAPiece = 32, kTestedAPiece = 480 };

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

static struct SpuQueue queue __attribute__((aligned(128)));
static struct SpuJob job __attribute__((aligned(128)));
static uint32_t done[4] __attribute__((aligned(128)));
static unsigned char values_room[kRoom + 256] __attribute__((aligned(128)));
static vec_uint4 out_room[kRoom / 16] __attribute__((aligned(128)));
static struct SpuStream buckets[kMostAPiece][kSpuStreamsABucket] __attribute__((aligned(128)));
static vec_uint4 draw_room[kSpuMostDrawLines] __attribute__((aligned(128)));
static mfc_list_element_t bucket_list[kMostAPiece] __attribute__((aligned(8)));
static struct SpuTest tested __attribute__((aligned(128)));
static unsigned char seen_room[kTestedAPiece] __attribute__((aligned(128)));
static unsigned char seen_bytes[kSpuMostSeen + 32] __attribute__((aligned(16)));

/* Four floats from anywhere. */
static inline vec_float4 load(const unsigned char* from) {
    const uintptr_t address = (uintptr_t)from;
    const unsigned shift = address & 15;
    const vec_uchar16* line = (const vec_uchar16*)(address & ~(uintptr_t)15);
    return (vec_float4
    )spu_or(spu_slqwbyte(line[0], shift), spu_rlmaskqwbyte(line[1], (int)shift - 16));
}

/* The stream of the instance whose first texel is `first`, in its bucket: where the RSX reads
 * its colours, or 0 with `missed` set when the bucket has no stream that holds for the draw. */
static uint32_t colours_at(const struct SpuStream* bucket, uint32_t first, uint32_t* missed) {
    uint32_t i;
    for (i = 0; i < kSpuStreamsABucket; ++i) {
        const struct SpuStream* stream = &bucket[i];
        if (stream->first == first && stream->as_of == job.as_of
            && stream->first_vertex <= job.range[0]
            && job.range[1] < stream->first_vertex + stream->vertices) {
            return stream->offset;
        }
    }
    *missed = 1;
    return 0;
}

static uint32_t instances(void) {
    const vec_uchar16 high = {0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 20, 21, 22, 23};
    const vec_uchar16 low = {8, 9, 10, 11, 24, 25, 26, 27, 12, 13, 14, 15, 28, 29, 30, 31};
    const vec_float4 zero = spu_splats(0.0f);
    const vec_float4 raw = spu_splats(-1024.0f);
    const vec_float4* weights = (const vec_float4*)job.weights;
    const vec_uint4 bind = *(const vec_uint4*)job.bind;
    const vec_uint4 first_block = *(const vec_uint4*)job.first_block;
    const vec_uint4 second_block = *(const vec_uint4*)job.second_block;
    const vec_uint4* draw = job.draw_at != 0 ? draw_room : (const vec_uint4*)job.draw;
    const uint32_t lines = kSpuLinesBeforeDraw + job.draw_lines;
    /* An instance's values lie from the least of their three addresses, within one stride. */
    uint32_t base = job.model < job.tint ? job.model : job.tint;
    uint32_t a_piece = (kRoom / 16) / lines;
    uint32_t missed = 0;
    uint32_t written = 0;
    const unsigned char* seen_from = seen_bytes;
    uint32_t first;
    if (job.lights != 0 && job.lights < base) {
        base = job.lights;
    }
    if (job.stride != 0 && kRoom / job.stride < a_piece) {
        a_piece = kRoom / job.stride;
    }
    if (a_piece > kMostAPiece) {
        a_piece = kMostAPiece;
    }
    if (job.draw_at != 0) {
        get(draw_room, job.draw_at, job.draw_lines * 16);
    }
    if (job.seen != 0) {
        get(seen_bytes, job.seen & ~15u, ((job.seen & 15) + job.count + 15) & ~15u);
        seen_from = seen_bytes + (job.seen & 15);
    }
    for (first = 0; first < job.count; first += a_piece) {
        const uint32_t n = job.count - first < a_piece ? job.count - first : a_piece;
        const uint32_t from = base + first * job.stride;
        const uint32_t lowest = from & ~127u;
        const unsigned char* values = values_room + (from - lowest);
        vec_uint4* out = out_room;
        const unsigned char* seen = seen_from + first;
        uint32_t i;
        if (job.seen != 0) {
            /* A piece with no instance seen reads nothing. */
            uint32_t any = 0;
            for (i = 0; i < n; ++i) {
                any |= seen[i];
            }
            if (any == 0) {
                continue;
            }
        }
        get(values_room, lowest, (from + n * job.stride - lowest + 127) & ~127u);
        if (job.lights != 0) {
            /* The buckets of the piece's instances, read together. */
            for (i = 0; i < n; ++i) {
                const float texel = *(const float*)(values + i * job.stride + (job.lights - base));
                const uint32_t stream = texel >= 0.0f ? (uint32_t)(texel + 0.5f) : 0;
                bucket_list[i].notify = 0;
                bucket_list[i].reserved = 0;
                bucket_list[i].size = sizeof buckets[0];
                bucket_list[i].eal = job.streams + spu_stream_bucket(stream) * sizeof buckets[0];
            }
            mfc_getl(buckets, 0, bucket_list, n * sizeof bucket_list[0], kTag, 0, 0);
            wait_dma();
        }
        for (i = 0; i < n; ++i) {
            const unsigned char* of = values + i * job.stride;
            const unsigned char* model = of + (job.model - base);
            const vec_float4 c0 = load(model), c1 = load(model + 16);
            const vec_float4 c2 = load(model + 32), c3 = load(model + 48);
            const vec_float4 xs02 = spu_shuffle(c0, c2, high), xs13 = spu_shuffle(c1, c3, high);
            const vec_float4 zs02 = spu_shuffle(c0, c2, low), zs13 = spu_shuffle(c1, c3, low);
            const vec_float4 row0 = spu_shuffle(xs02, xs13, high);
            const vec_float4 row1 = spu_shuffle(xs02, xs13, low);
            const vec_float4 row2 = spu_shuffle(zs02, zs13, high);
            const vec_float4 row3 = spu_shuffle(zs02, zs13, low);
            vec_float4 sums[5];
            uint32_t at = 0;
            int lit = 0;
            uint32_t miss = 0;
            uint32_t r, q;
            if (job.seen != 0 && seen[i] == 0) {
                continue;
            }
            for (r = 0; r < 5; ++r) {
                vec_float4 s = spu_add(zero, spu_mul(weights[r * 4], row0));
                s = spu_add(s, spu_mul(weights[r * 4 + 1], row1));
                s = spu_add(s, spu_mul(weights[r * 4 + 2], row2));
                sums[r] = spu_add(s, spu_mul(weights[r * 4 + 3], row3));
            }
            if (job.lights != 0) {
                const float texel = *(const float*)(of + (job.lights - base));
                if (texel >= 0.0f) {
                    at = colours_at(buckets[i], (uint32_t)(texel + 0.5f), &miss);
                    lit = !miss;
                    missed |= miss;
                }
            }
            /* An instance without colours binds nothing: four words of nothing. */
            out[0] = lit ? spu_insert(at, bind, job.bind_offset) : spu_splats(0u);
            if (miss != 0 && job.seen != 0) {
                /* Which instance this is, for the layer to bind its colours. */
                out[0] = spu_insert(first + i, spu_insert((uint32_t)kSpuMissedNote, out[0], 0), 1);
            }
            out[1] = first_block;
            out[2] = (vec_uint4)sums[0];
            out[3] = (vec_uint4)sums[1];
            out[4] = (vec_uint4)sums[2];
            out[5] = (vec_uint4)sums[3];
            out[6] = (vec_uint4)spu_mul(raw, sums[4]);
            out[7] = (vec_uint4)load(of + (job.tint - base));
            out[8] = (vec_uint4)spu_insert(0.0f, row0, 3);
            out[9] = (vec_uint4)spu_insert(job.opaque, row1, 3);
            out[10] = second_block;
            out[11] = (vec_uint4)spu_insert(lit ? 1.0f : 0.0f, row2, 3);
            for (q = 0; q < job.draw_lines; ++q) {
                out[12 + q] = draw[q];
            }
            out += lines;
        }
        put(out_room, job.out + written * lines * 16, (uint32_t)((char*)out - (char*)out_room));
        written += (uint32_t)(out - out_room) / lines;
    }
    return missed;
}

/* The job's test: a byte for each instance, in pieces. */
static void test(void) {
    uint32_t first;
    get(&tested, job.test, sizeof tested);
    for (first = 0; first < tested.count; first += kTestedAPiece) {
        const uint32_t n =
            tested.count - first < kTestedAPiece ? tested.count - first : kTestedAPiece;
        const uint32_t from = tested.bounds + first * sizeof(struct SpuCullBounds);
        const uint32_t lowest = from & ~127u;
        const struct SpuCullBounds* bounds =
            (const struct SpuCullBounds*)(values_room + (from - lowest));
        uint32_t i;
        get(values_room,
            lowest,
            (from + n * sizeof(struct SpuCullBounds) - lowest + 127) & ~127u);
        for (i = 0; i < n; ++i) {
            seen_room[i] = (unsigned char)!spu_left_out(&tested, &bounds[i]);
        }
        put(seen_room, tested.seen + first, (n + 15) & ~15u);
    }
}

int main(uint64_t queue_at, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
    uint32_t finished = 0;
    uint32_t at_work = 0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    /* The decrementer counts the time base down from here: a job's time is what it fell by. */
    spu_writech(SPU_WrDec, 0xFFFFFFFFu);
    for (;;) {
        get(&queue, (uint32_t)queue_at, sizeof queue);
        if (queue.quit != 0) {
            spu_thread_exit(0);
        }
        while (finished != queue.queued) {
            const uint32_t at = queue.jobs + (finished % kSpuJobs) * sizeof job;
            const uint32_t began = spu_readch(SPU_RdDec);
            get(&job, at, sizeof job);
            /* A job with a stream missed says so in its last line, then the count is written:
             * the layer reads a job's line once the count has passed it. */
            if (job.test != 0) {
                test();
            } else if (job.count != 0 && job.draw_lines <= kSpuMostDrawLines
                       && job.bind_offset < 4 && job.stride != 0
                       && (job.seen == 0 || job.count <= kSpuMostSeen) && instances() != 0) {
                job.missed = 1;
                put(&job.missed, at + sizeof job - 16, 16);
            }
            at_work += began - spu_readch(SPU_RdDec);
            done[0] = ++finished;
            done[1] = at_work;
            put(done, queue.done, sizeof done);
        }
    }
    return 0;
}
