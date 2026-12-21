/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * What the RSX layer and its SPU program share (rsxgl_spu.h, instances.c): the queue of jobs the
 * layer gives the SPU, in main memory. Addresses are the process's own (32 bits). A job is the
 * instances of one draw of a tie or a shrub: the SPU writes their commands into the command
 * buffer, where the layer left room for them (rsxgl_draw.cpp, instances_in_place has the
 * layout).
 *
 * A test job (SpuTest) is which instances of a list a view sees, a byte each. A draw's job that
 * names such bytes writes the instances seen alone, one after the other: the layer left room for
 * as many as it counted in the bytes.
 *
 * A pass job (SpuPass) is every draw of a layer's groups in one pass: for each group with an
 * instance seen, the words the layer recorded of its draws and the instances seen, written one
 * after the other into the ring (SpuRing), words outside the command buffer that the buffer
 * calls: the SPU writes the call into the line the layer left for it. The layer counts no bytes
 * and leaves no room. */

#ifndef OPENRAC_RSX_SPU_INSTANCES_H
#define OPENRAC_RSX_SPU_INSTANCES_H

#include <stdint.h>

enum {
    kSpuJobs = 1024,         /* the queue's jobs, a ring */
    kSpuDrawLinesHeld = 11,  /* lines of four words of a draw's own commands held in its job */
    kSpuMostDrawLines = 256, /* and the most of a draw, held elsewhere */
    kSpuLinesBeforeDraw = 12,
    kSpuStreamBuckets = 2048, /* of four streams each */
    kSpuStreamsABucket = 4,
    kSpuPvsBytes = 128,
    kSpuMostSeen = 2048, /* the most instances of a job with a test's bytes */
    /* The first word of an instance a job with `seen` wrote without the colours it could not
     * find: a command of nothing with one word, which is the instance's number in the job. */
    kSpuMissedNote = 0x00040100,
    kSpuMostGroupBytes = 8192, /* of a group's words in a pass (SpuGroup::words) */
    kSpuMostMisses = 4096,     /* SpuMiss a pass job has room for */
    kSpuMostPassSeen = 16384,  /* the most instances of a pass's groups together */
    kSpuJump = 0x20000000,     /* the RSX's jump to an offset, its call (offset | 2), its return */
    kSpuCall = 2,
    kSpuReturn = 0x00020000
};

/* An instance's box in the world, its word of the baked visibility and its flags (the
 * renderer's GpuCullBounds: 1, the box holds; 2, of the 2D layer; 4, hidden from every view). */
struct SpuCullBounds {
    float low[3];
    float high[3];
    uint32_t occlusion;
    uint32_t flags;
};

/* A test, at a multiple of 128: which of `count` instances a view sees (the renderer's
 * GpuCullView: inside its planes, a x + b y + c z + d >= 0, and, where `use_pvs`, in its mask of
 * the baked visibility). */
struct SpuTest {
    float planes[6][4];
    uint8_t pvs[kSpuPvsBytes];
    uint32_t plane_count;
    uint32_t use_pvs;
    uint32_t bypass_ui; /* the 2D layer's instances are never left out */
    uint32_t bounds;    /* `count` SpuCullBounds */
    uint32_t count;
    uint32_t seen;      /* a byte each, 1 for an instance seen: at a multiple of 128, with room
                         * to the next multiple of 16 */
    uint32_t padding[2];
};

/* Whether the view does not see the instance (LevelScene::draw_layer's test of it). */
static inline int spu_left_out(const struct SpuTest* view, const struct SpuCullBounds* bounds) {
    uint32_t i;
    if ((bounds->flags & 4) != 0) {
        return 1;
    }
    if ((bounds->flags & 2) != 0 && view->bypass_ui != 0) {
        return 0;
    }
    if (view->use_pvs != 0) {
        /* A word that is not one bit of a byte of the mask hides nothing (Pvs::visible). */
        const uint32_t byte = bounds->occlusion >> 8, bit = bounds->occlusion & 255;
        if (byte < kSpuPvsBytes && bit != 0 && (bit & (bit - 1)) == 0
            && (view->pvs[byte] & bit) == 0) {
            return 1;
        }
    }
    if ((bounds->flags & 1) == 0) {
        return 0;
    }
    for (i = 0; i < view->plane_count; ++i) {
        /* The corner furthest along the plane's inward direction is outside it. */
        const float* p = view->planes[i];
        const float x = p[0] >= 0.0f ? bounds->high[0] : bounds->low[0];
        const float y = p[1] >= 0.0f ? bounds->high[1] : bounds->low[1];
        const float z = p[2] >= 0.0f ? bounds->high[2] : bounds->low[2];
        if (p[0] * x + p[1] * y + p[2] * z + p[3] < 0.0f) {
            return 1;
        }
    }
    return 0;
}

/* What the layer's light_stream answered for the instance whose first texel of the light texture
 * is `first`: where the RSX reads its colours, for draws of vertices `first_vertex` on. It holds
 * while `as_of` is the job's. */
struct SpuStream {
    uint32_t first;
    uint32_t as_of;
    uint32_t first_vertex;
    uint32_t vertices;
    uint32_t offset;
    uint32_t padding[3];
};

/* The bucket a first texel's stream is in. */
static inline uint32_t spu_stream_bucket(uint32_t first) {
    return (first ^ first >> 11) & (kSpuStreamBuckets - 1);
}

/* A job, at a multiple of 128; its last line is the SPU's to write. */
struct SpuJob {
    float weights[5][4][4];                 /* MeshWeights::of */
    uint32_t draw[kSpuDrawLinesHeld][4];    /* the draw's words, nothing after them */
    uint32_t bind[4];                       /* the words that bind an instance's colours */
    uint32_t first_block[4];                /* two words of nothing, then the first block's two */
    uint32_t second_block[4];
    uint32_t draw_lines;
    uint32_t bind_offset; /* which of `bind` is the colours' offset */
    uint32_t count;       /* instances */
    uint32_t out;         /* where the commands go: (12 + draw_lines) lines an instance */
    uint32_t model;       /* the first instance's matrix, 16 floats */
    uint32_t tint;        /* and its tint, 4 floats */
    uint32_t lights;      /* and its first texel, a float; 0: no instance has colours */
    uint32_t stride;      /* bytes from an instance's values to the next's */
    uint32_t streams;     /* kSpuStreamBuckets buckets of kSpuStreamsABucket SpuStream */
    uint32_t as_of;
    uint32_t range[2];    /* the first and the last vertex the draw names */
    float opaque;         /* c[7].w */
    uint32_t draw_at;     /* the draw's words where they are more than the job holds; else 0 */
    uint32_t seen;        /* the first instance's byte of a test: the ones seen are written,
                           * at most kSpuMostSeen looked at; 0: every instance is */
    uint32_t test;        /* not 0: the job is this SpuTest and nothing else */
    uint32_t pass;        /* not 0: the job is this SpuPass */
    uint32_t pass_padding[3];
    uint32_t missed;      /* the SPU's: not zero when an instance's stream was not in its bucket */
    uint32_t result_padding[3];
};

/* The words a pass job writes into, at a multiple of 16: a ring of IO-mapped memory outside
 * the command buffer. The SPU reads it when a pass job begins and writes it when the job ends;
 * the layer writes it only while the queue is done. */
struct SpuRing {
    uint32_t base;   /* the ring's first byte and one past its last, multiples of 16 */
    uint32_t end;
    uint32_t cursor; /* where the next pass begins */
    uint32_t room;   /* bytes that may be written from the cursor on, around the ring's end */
};

/* A group of a pass, 32 bytes. Its words (none: the group has no draw in the pass) are lines of
 * four: {lines of the vertex array's binds, draws, 0, 0}, the binds, then for each draw
 * {lines of its state, lines of its own words, the first vertex it names, the last}, a line whose
 * first word is not 0 where its instances have colours, the state, its own words. */
struct SpuGroup {
    uint32_t words;
    uint32_t bytes;      /* of them, at most kSpuMostGroupBytes */
    uint32_t model;      /* the first instance's matrix, tint and first texel (SpuJob's) */
    uint32_t tint;
    uint32_t lights;
    uint32_t stride;
    uint32_t count;      /* instances, at most kSpuMostSeen */
    uint32_t first_seen; /* the first instance's byte among the pass's */
};

/* An instance a pass job wrote without the colours it could not find: where its lines are, and
 * which it is. */
struct SpuMiss {
    uint32_t at;
    uint32_t group;
    uint32_t draw;
    uint32_t instance;
};

/* A pass, at a multiple of 128, 64 bytes. Its job's weights, binding, blocks, streams, `as_of`,
 * `opaque` and `seen` (the pass's first byte) are the job's own; the last line is the SPU's. */
struct SpuPass {
    uint32_t groups;
    uint32_t table;     /* `groups` SpuGroup, at a multiple of 16 */
    uint32_t call_line; /* the command buffer's line of four words of nothing for the call */
    uint32_t ring;      /* the SpuRing */
    uint32_t misses;    /* room for most_misses SpuMiss, at a multiple of 16 */
    uint32_t most_misses;
    uint32_t io_base;   /* the address of the RSX's offset 0 */
    uint32_t instances; /* of all its groups: their bytes of the test, kSpuMostPassSeen at most */
    uint32_t padding[4];
    uint32_t drawn;     /* the SPU's: instances written, */
    uint32_t missed;    /* SpuMiss written (more than most_misses: the rest are not there), */
    uint32_t overflow;  /* not 0: the ring had no room for all of the pass, */
    uint32_t began;     /* and where the pass's words begin; 0 when it wrote none */
};

/* The queue, at a multiple of 128. The SPU reads it in a loop and does the jobs from the count it
 * has done to `queued`; it writes that count, in a line of its own, at `done`. */
struct SpuQueue {
    uint32_t queued; /* jobs ever queued: job n is jobs[n % kSpuJobs] */
    uint32_t quit;   /* not zero: the SPU thread ends */
    uint32_t jobs;   /* kSpuJobs SpuJob */
    uint32_t done;   /* 16 bytes: the count, then the time base's units the jobs took */
    uint32_t padding[28];
};

#endif
