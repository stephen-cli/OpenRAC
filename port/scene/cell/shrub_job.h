// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The shrubs' draws of a tick as a job for the scene's SPU (program.cpp runs it, worker.h is the
// frame's side): ShrubProc in the host's floats (game/rac1/shrub_proc_core.h) over the level's
// shrub classes, from the camera the game's world renderers drew with. The SPU writes a record of
// each instance it draws, in the walk's order, and the count of them.
//
// Read by both processors' compilers: numbers of one size on both, addresses as 32 bits.

#pragma once

#include <cstdint>

namespace openrac::scene::cell {

// The camera's words (shrub_core::kViewWords), and room for a whole number of 16 bytes.
inline constexpr std::uint32_t kShrubViewWords = 24;

struct alignas(16) ShrubJob {
    std::uint32_t ram = 0;  // game memory: where its first byte is, and its size
    std::uint32_t ram_size = 0;
    std::uint32_t moby_end = 0;     // the moby table's end pointer, the shrub globals near it
    std::uint32_t class_table = 0;  // ShrubProc's class pointer table in the program loaded
    std::uint32_t records = 0;      // main-memory room for `room` ShrubRecord
    std::uint32_t room = 0;
    std::uint32_t unused[2] = {};
    std::uint32_t view[kShrubViewWords] = {};
};

// What the walk drew of one instance (shrub_core::walk's put): its index among the level's
// instances, the fields it set (shrub_core::kSetMesh, kSetBillboard) and their values.
struct alignas(16) ShrubRecord {
    std::uint16_t index = 0;
    std::uint8_t flags = 0;
    std::uint8_t mesh = 0;
    std::uint8_t billboard = 0;
    std::uint8_t unused[11] = {};
    float billboard_matrix[16] = {};  // column-major, as renderer::Mat4
};

static_assert(sizeof(ShrubRecord) == 80, "a record is the same bytes to the PPU and the SPU");

// A job's outcome, in the done line: the records written, or one of these.
inline constexpr std::uint32_t kShrubsUnusable = 0xFFFFFFFFu;  // no usable shrub globals
inline constexpr std::uint32_t kShrubsOverflow = 0xFFFFFFFEu;  // more records than the room

}  // namespace openrac::scene::cell
