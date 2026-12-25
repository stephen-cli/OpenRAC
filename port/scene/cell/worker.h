// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The frame's side of the scene's SPU (queue.h, program.cpp): work of the tick given to one of the
// Cell's SPUs while the game's thread goes on with the rest of it. The game's thread shares the
// PPU's one core with the render thread: what the SPU works out is time the core no longer spends.
// Three kinds of job, one of each at a time:
//   - the mobys' palettes (pose_job.h), queued as the tick's scene is read;
//   - the shrubs' draws (shrub_job.h), queued when the game's world renderers have the camera;
//   - a palette blend (blend_job.h), queued when the game's draw asks for it.
//
// The SPU reads game memory as it is: a job is waited for before the game changes what it reads.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "scene/cell/queue.h"

namespace openrac::scene::cell {

// Starts the SPU thread. False, with why, when there is no SPU thread to be had.
bool start_worker(std::string& why);

// Ends the SPU thread.
void stop_worker();

// Whether there is an SPU to give jobs to.
bool worker_running();

// The next pose job's tasks (kPoseTasks of room), to be filled before queue_poses.
PoseTask* pose_tasks();

// Room for `matrices` palette matrices at multiples of 16 bytes, kept until the next call: the
// tasks' rooms.
assets::rac1::pose_core::Matrix* pose_rooms(std::size_t matrices);

// Queues the first `count` of pose_tasks() over game memory `ram`. False when there is no SPU.
bool queue_poses(std::uint32_t count, std::span<const std::uint8_t> ram);

// Waits for the pose job queued last; its outcomes, one a task (pose_job.h). Null when the SPU did
// not answer: it is given no more, and the job's poses are the PPU's.
const std::uint32_t* wait_poses();

// The time base the SPU has spent on pose jobs since it started (it goes around).
std::uint32_t pose_time();

// Queues the shrubs' walk over game memory `ram`: the shrub globals near `moby_end`, the classes
// of `class_table`, the camera's `view` (kShrubViewWords - 1 words), room for `instances` records.
// False when there is no SPU.
bool queue_shrubs(
    std::span<const std::uint8_t> ram, std::uint32_t moby_end, std::uint32_t class_table,
    const std::uint32_t* view, std::uint32_t instances
);

// Whether a shrub job is queued and not yet waited for.
bool shrubs_pending();

// Waits for the shrub job queued last: its records and their count (shrub_job.h's kShrubsUnusable
// or kShrubsOverflow in place of a count). False when the SPU did not answer: it is given no more.
bool wait_shrubs(const ShrubRecord*& records, std::uint32_t& count);

// Queues the blend of `count` texels (at most kBlendTexels) over game memory `ram`: the indices at
// game addresses `indices_a` and `indices_b`, the colours at `palette`, b's weight `t`. False when
// there is no SPU or the blend is bigger.
bool queue_blend(
    std::span<const std::uint8_t> ram, std::uint32_t indices_a, std::uint32_t palette,
    std::uint32_t indices_b, std::uint32_t count, float t
);

// Whether a blend job is queued and not yet waited for.
bool blend_pending();

// Waits for the blend job queued last: its texels, the console's bytes. Null when a table lay
// outside game memory, or when the SPU did not answer (it is given no more).
const std::uint8_t* wait_blend();

}  // namespace openrac::scene::cell
