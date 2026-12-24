// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The mobys' palettes of a tick as a job for one of a PlayStation 3's SPUs (poses.cpp is its
// program, pose_worker.h the frame's side): for each moby its game address and the room left for
// its palette, and the keys the port gives it in place of its own (a moby the game leaves asleep,
// game/common/frontend/sleeping_mobys.h). The SPU reads the rest from game memory as
// scene/moby_pose.cpp's evaluate_moby does, poses it with the pose core the PPU's own host floats
// take (assets/geometry/moby_pose_core.h), writes the palette into the room and a word of what
// came of it.
//
// Read by both processors' compilers: numbers of one size on both, addresses as 32 bits.

#pragma once

#include <cstdint>

#include "assets/geometry/moby_pose_core.h"

namespace openrac::scene::cell {

// The most mobys of a job. A moby with modifiers of the port's own (set_extra_joint_modifiers),
// and any moby of a game whose pose layers keep records (set_moby_layer_records), is posed by the
// PPU: never a task.
inline constexpr std::uint32_t kPoseTasks = 1024;

// A task's flags.
inline constexpr std::uint32_t kTaskKeysGiven = 1;  // key_a, key_b, t and plain in place of its own
inline constexpr std::uint32_t kTaskPlain = 2;

struct alignas(16) PoseTask {
    std::uint32_t moby = 0;
    std::uint32_t room = 0;   // main-memory address of `joints` matrices (64 bytes each)
    std::uint32_t joints = 0;
    std::uint32_t flags = 0;
    std::uint32_t key_a = 0;
    std::uint32_t key_b = 0;
    float t = 0.0f;
    std::uint32_t unused = 0;
};

static_assert(sizeof(PoseTask) == 32, "a task is the same bytes to the PPU and the SPU");

// A task's outcome, a word each: its kind in the top byte and the palette's matrices (min(the
// class's joints, 0x70)) below. Written matrices are min(that, the task's joints).
inline constexpr std::uint32_t kPoseEmpty = 0;      // no class, no joints or no readable key
inline constexpr std::uint32_t kPosePosed = 1;      // the palette is in the room
inline constexpr std::uint32_t kPoseIdentity = 2;   // every joint the identity (room not written)
inline constexpr std::uint32_t kPoseElsewhere = 3;  // for the PPU's evaluate_keys (room not written)

constexpr std::uint32_t pose_outcome(std::uint32_t kind, std::uint32_t matrices) {
    return kind << 24 | matrices;
}
constexpr std::uint32_t outcome_kind(std::uint32_t outcome) {
    return outcome >> 24;
}
constexpr std::uint32_t outcome_matrices(std::uint32_t outcome) {
    return outcome & 0xFFFFFF;
}

struct alignas(16) PoseJob {
    std::uint32_t tasks = 0;    // `count` PoseTask
    std::uint32_t count = 0;
    std::uint32_t outcomes = 0;  // `count` words, written (a multiple of 4 of them)
    std::uint32_t ram = 0;       // game memory: where its first byte is, and its size
    std::uint32_t ram_size = 0;
    std::uint32_t anim_fields = 0x50;  // scene::set_moby_anim_fields
    std::uint32_t unused[2] = {};
};

struct alignas(128) PoseQueue {
    std::uint32_t queued = 0;  // jobs ever queued; `job` is the last, and whole before the count
    std::uint32_t quit = 0;    // not zero: the SPU thread ends
    std::uint32_t done = 0;    // 16 bytes: the jobs ever done, the time base spent on them; written
    std::uint32_t padding = 0;
    PoseJob job;
};

static_assert(sizeof(PoseQueue) % 128 == 0, "the queue is whole lines");

}  // namespace openrac::scene::cell
