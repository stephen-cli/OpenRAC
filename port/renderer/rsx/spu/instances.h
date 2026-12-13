/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * What the RSX layer and its SPU program share (rsxgl_spu.h, instances.c): the queue of jobs the
 * layer gives the SPU, in main memory. Addresses are the process's own (32 bits). A job is the
 * instances of one draw of a tie or a shrub: the SPU writes their commands into the command
 * buffer, where the layer left room for them (rsxgl_draw.cpp, instances_in_place has the
 * layout). */

#ifndef OPENRAC_RSX_SPU_INSTANCES_H
#define OPENRAC_RSX_SPU_INSTANCES_H

#include <stdint.h>

enum {
    kSpuJobs = 1024,         /* the queue's jobs, a ring */
    kSpuDrawLinesHeld = 12,  /* lines of four words of a draw's own commands held in its job */
    kSpuMostDrawLines = 256, /* and the most of a draw, held elsewhere */
    kSpuLinesBeforeDraw = 12,
    kSpuStreamBuckets = 2048, /* of four streams each */
    kSpuStreamsABucket = 4
};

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
    uint32_t out;         /* where the commands go: count * (12 + draw_lines) lines */
    uint32_t model;       /* the first instance's matrix, 16 floats */
    uint32_t tint;        /* and its tint, 4 floats */
    uint32_t lights;      /* and its first texel, a float; 0: no instance has colours */
    uint32_t stride;      /* bytes from an instance's values to the next's */
    uint32_t streams;     /* kSpuStreamBuckets buckets of kSpuStreamsABucket SpuStream */
    uint32_t as_of;
    uint32_t range[2];    /* the first and the last vertex the draw names */
    float opaque;         /* c[7].w */
    uint32_t draw_at;     /* the draw's words where they are more than the job holds; else 0 */
    uint32_t padding[2];
    uint32_t missed;      /* the SPU's: not zero when an instance's stream was not in its bucket */
    uint32_t result_padding[3];
};

/* The queue, at a multiple of 128. The SPU reads it in a loop and does the jobs from the count it
 * has done to `queued`; it writes that count, in a line of its own, at `done`. */
struct SpuQueue {
    uint32_t queued; /* jobs ever queued: job n is jobs[n % kSpuJobs] */
    uint32_t quit;   /* not zero: the SPU thread ends */
    uint32_t jobs;   /* kSpuJobs SpuJob */
    uint32_t done;   /* 16 bytes */
    uint32_t padding[28];
};

#endif
