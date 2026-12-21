// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The RSX layer's SPU: one of the Cell's six, which writes the commands of a draw's instances
// (spu/instances.c) in place of the layer's own thread. That thread shares the PPU's one core
// and its cache with the game's; the SPUs are idle. The layer leaves room for a draw's instances
// in its command buffer, queues the draw as a job and goes on to the next draw; the SPU writes
// into the room.
//
// The RSX is handed no command that is not written yet: along a frame it is handed the commands
// before the first job the SPU has not done (rsxgl_internal.h, hand_over_written), and the layer
// waits for the queue to be done (join_instances) before it hands over the rest, and before it
// changes anything a queued job reads. Without the SPU (it could not be started, or stopped answering)
// the layer writes every instance itself.

#pragma once

#include <string>

#include "renderer/rsx/rsxgl_internal.h"

extern "C" {
#include "renderer/rsx/spu/instances.h"
}

namespace openrac::rsxgl::spu {

// Starts the SPU thread. False, with why, when there is no SPU thread to be had.
bool start(std::string& why);

// Ends the SPU thread.
void stop();

// Whether there is an SPU to give jobs to.
bool running();

// The next job's place in the queue, to be filled and queued; its number is queued().
SpuJob& next();

// How many jobs were ever queued, and the job of a number (of the last kSpuJobs).
u32 queued();
SpuJob& job(u32 number);

// Queues the job filled last.
void queue();

// How many of the jobs ever queued the SPU has done.
u32 done();

// The time the SPU has spent on jobs since it started, in the time base's units (it goes around).
u32 at_work();

// Waits until the SPU has done every job queued. False when it did not: it is given no more.
bool wait();
// The same, until it has done `jobs` of the jobs ever queued.
bool wait_for(u32 jobs);

// The streams' buckets, which the layer fills and the SPU reads (kSpuStreamBuckets of them).
SpuStream (*streams())[kSpuStreamsABucket];

}  // namespace openrac::rsxgl::spu
