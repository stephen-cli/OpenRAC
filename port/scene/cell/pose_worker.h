// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The frame's side of the poses' SPU (pose_job.h, poses.cpp): the mobys' palettes of a tick given
// to one of the Cell's SPUs while the game's thread goes on with the rest of the tick's reading.
// The game's thread shares the PPU's one core with the render thread: a palette the SPU works out
// is time the core no longer spends.
//
// The SPU reads game memory as it is: the game's thread waits for the job before the game runs
// again.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "scene/cell/pose_job.h"

namespace openrac::scene::cell {

// Starts the SPU thread. False, with why, when there is no SPU thread to be had.
bool start_pose_worker(std::string& why);

// Ends the SPU thread.
void stop_pose_worker();

// Whether there is an SPU to give poses to.
bool pose_worker_running();

// The next job's tasks (kPoseTasks of room), to be filled before queue_poses.
PoseTask* pose_tasks();

// Room for `matrices` palette matrices at multiples of 16 bytes, kept until the next call: the
// tasks' rooms.
assets::rac1::pose_core::Matrix* pose_rooms(std::size_t matrices);

// Queues the first `count` of pose_tasks() over game memory `ram`. False when there is no SPU.
bool queue_poses(std::uint32_t count, std::span<const std::uint8_t> ram);

// Waits for the job queued last; its outcomes, one a task (pose_job.h). Null when the SPU did not
// answer: it is given no more, and the job's poses are the PPU's.
const std::uint32_t* wait_poses();

// The time base the SPU has spent on jobs since it started (it goes around).
std::uint32_t pose_time();

}  // namespace openrac::scene::cell
