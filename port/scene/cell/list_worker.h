// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The frame's side of the list SPU (list_job.h, list_program.cpp): the walk of the display list
// the game sends, on an SPU of its own from the moment the game sends it. The game goes on with
// its next update meanwhile, as it does on the console while the list is drawn; the tick that
// shows the list finds it walked.
//
// A job writes one of two sets of rooms. The set a tick's pictures are drawn from is held
// (hold_list_rooms) until another is held; the next job writes the other.
//
// The SPU reads game memory as it is: the list sent is not the one the game builds next, and what
// the port itself writes of the data a list refers to is written with no job at work (settle_list).

#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "scene/cell/list_job.h"

namespace openrac::scene::cell {

// Starts the SPU thread. False, with why, when there is no SPU thread to be had.
bool start_list_worker(std::string& why);

// Ends the SPU thread.
void stop_list_worker();

// Queues the walk of the display list from game address `chain` over game memory `ram`. False
// when there is no SPU.
bool queue_list(std::span<const std::uint8_t> ram, std::uint32_t chain);

// Waits for a job of either kind still at work: game memory it reads is the caller's to write
// after.
void settle_list();

// What the list job queued last wrote: its outcome, then its rooms (the 2D path, the strips'
// vertices, the log's records).
struct ListRooms {
    const ListOutcome* outcome = nullptr;
    const std::uint8_t* gif = nullptr;
    const frontend::display_list::Vertex* vertices = nullptr;
    const std::uint8_t* log = nullptr;
};

// Waits for the list job queued last, once a job. False when none is queued or the SPU did not
// answer (it is given no more). A list that overflowed its rooms says how much it takes: the next
// jobs' rooms are that and a quarter.
bool wait_list(ListRooms& rooms);

// The rooms of the job waited for last stay as they are until the next call.
void hold_list_rooms();

// ---- The read of a level's mobys (list_job.h), the same SPU's other kind of job ----

// Queues the read of the moby table from game address `first` to `end` of game memory `ram`. False
// when there is no SPU, or it is still walking a list.
bool queue_mobys(std::span<const std::uint8_t> ram, std::uint32_t first, std::uint32_t end);

// What the mobys job queued last wrote: its outcome, `outcome->count` records of each kind and
// `outcome->left` of the mobys left to the caller.
struct MobysRead {
    const MobysOutcome* outcome = nullptr;
    const MobyRecord* mobys = nullptr;
    const GateRecord* gates = nullptr;
    const MobyLeft* left = nullptr;
};

// Waits for the mobys job queued last, once a job. False when none is queued or the SPU did not
// answer (it is given no more). What it wrote stays until the next is queued.
bool wait_mobys(MobysRead& read);

}  // namespace openrac::scene::cell
