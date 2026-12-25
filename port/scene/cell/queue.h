// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The scene's SPU's queue (worker.h, program.cpp): a job of each kind, the mobys' palettes
// (pose_job.h), the shrubs' draws (shrub_job.h) and a palette blend (blend_job.h), each with the
// count of its kind ever queued.
// The SPU reads the queue until a count is past what it has done, does that job, and writes the
// done line.
//
// Read by both processors' compilers: numbers of one size on both, addresses as 32 bits.

#pragma once

#include <cstdint>

#include "scene/cell/blend_job.h"
#include "scene/cell/pose_job.h"
#include "scene/cell/shrub_job.h"

namespace openrac::scene::cell {

struct alignas(128) Queue {
    std::uint32_t poses_queued = 0;   // pose jobs ever queued; `poses` is the last, whole before it
    std::uint32_t quit = 0;           // not zero: the SPU thread ends
    std::uint32_t done = 0;           // the done line (DoneLine), written by the SPU after each job
    std::uint32_t shrubs_queued = 0;  // shrub jobs ever queued; `shrubs` is the last
    std::uint32_t blends_queued = 0;  // blend jobs ever queued; `blend` is the last
    std::uint32_t unused[3] = {};
    PoseJob poses;
    ShrubJob shrubs;
    BlendJob blend;
};

static_assert(sizeof(Queue) % 128 == 0, "the queue is whole lines");

// The done line's words.
enum DoneWord : std::uint32_t {
    kPosesDone = 0,     // pose jobs ever done
    kPosesTime = 1,     // the time base spent on them (it goes around)
    kShrubsDone = 2,    // shrub jobs ever done
    kShrubsTime = 3,    // the time base spent on them
    kShrubRecords = 4,  // the last shrub job's records, or kShrubsUnusable or kShrubsOverflow
    kBlendsDone = 5,    // blend jobs ever done
    kBlendsTime = 6,    // the time base spent on them
    kBlendWritten = 7,  // 1: the last blend job's texels are written; 0: a table lay outside memory
    kDoneWords = 8,     // a whole number of 16 bytes
};

}  // namespace openrac::scene::cell
