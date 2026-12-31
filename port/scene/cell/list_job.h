// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The walk of a tick's display list as a job for an SPU of its own (list_program.cpp runs it,
// list_worker.h is the frame's side): display_list_core.h's follow_chain and parse over game
// memory, from the moment the game sends the list. The SPU writes what the frame's own walk would
// keep, in the form the frame keeps it: the 2D path and the strips' vertices whole into the job's
// rooms, which the game's thread never reads, and the little the game's thread does read (the
// outcome, then a log of records in the walk's order).
//
// Read by both processors' compilers: numbers of one size on both, addresses as 32 bits.

#pragma once

#include <cstdint>

#include "game/common/frontend/display_list_core.h"

namespace openrac::scene::cell {

struct alignas(16) ListJob {
    std::uint32_t ram = 0;  // game memory: where its first byte is, and its size
    std::uint32_t ram_size = 0;
    std::uint32_t chain = 0;  // the list's first tag, a game address
    std::uint32_t gif = 0;    // main-memory room for `gif_room` bytes of the 2D path
    std::uint32_t gif_room = 0;
    std::uint32_t vertices = 0;  // room for `vertex_room` display_list::Vertex
    std::uint32_t vertex_room = 0;
    std::uint32_t log = 0;  // room for a ListOutcome, then `log_room` bytes of records
    std::uint32_t log_room = 0;
    std::uint32_t unused[3] = {};
};

// The list SPU's queue: the job queued last, whole before the count that names it.
struct alignas(128) ListQueue {
    std::uint32_t queued = 0;  // jobs ever queued
    std::uint32_t quit = 0;    // not zero: the SPU thread ends
    std::uint32_t done = 0;    // where the done line is (ListDoneWord), written after each job
    std::uint32_t unused = 0;
    ListJob job;
};

enum ListDoneWord : std::uint32_t {
    kListsDone = 0,      // jobs ever done
    kListsTime = 1,      // the time base spent on them (it goes around)
    kListDoneWords = 4,  // a whole number of 16 bytes
};

// What a list job came to.
enum ListResult : std::uint32_t {
    kListWalked = 0,      // the walk is whole in the rooms
    kListScratchpad = 1,  // the list sends data from the scratchpad, which the SPU cannot read
    kListOverflow = 2,    // more than a room or the SPU's own tables hold
};

// No native-quad marker in the 2D path (ListOutcome::generation).
inline constexpr std::uint32_t kNoGeneration = ~0u;

// Written at the start of the job's log room.
struct alignas(16) ListOutcome {
    std::uint32_t result = kListWalked;
    std::uint32_t whole = 1;      // 0: the chain was cut (follow_chain)
    std::uint32_t gif_bytes = 0;  // the 2D path's bytes, the vertices and the log's bytes written
    std::uint32_t vertex_count = 0;
    std::uint32_t log_bytes = 0;
    // The generation the 2D path's first native-quad marker names (frame.cpp's marker_generation).
    std::uint32_t generation = kNoGeneration;
    std::uint32_t unused[2] = {};
    frontend::display_list::Found found;
};

// The log's records: each a ListRecord head, then its kind's body, whole multiples of 16 bytes.
enum ListRecordKind : std::uint32_t {
    kRecordQuadMark = 1,     // ListQuadMark
    kRecordMobys = 2,        // ListMobys
    kRecordUpload = 3,       // an image a strip takes: display_list::Image, then `a` ListPiece
    kRecordTake = 4,         // the next strip takes upload `a` (the kRecordUpload records' order)
    kRecordStrip = 5,        // display_list::Strip; its vertices next in the vertex room
    kRecordBeforeMobys = 6,  // strips [a, b) were sent before the world's shrubs or mobys
};

struct alignas(16) ListRecord {
    std::uint32_t kind = 0;
    std::uint32_t a = 0, b = 0;
    std::uint32_t unused = 0;
};

struct alignas(16) ListQuadMark {
    std::uint64_t test = 0, zbuf = 0;
    std::uint32_t marker = 0;
    std::uint32_t zbuf_seen = 0;
    std::uint32_t unused[2] = {};
};

struct alignas(16) ListMobys {
    std::uint32_t first = 0, count = 0;
    std::uint32_t narrow = 0;
    std::uint32_t unused = 0;
};

// Bytes of an image, where they are in the 2D path.
struct alignas(16) ListPiece {
    std::uint64_t at = 0;
    std::uint32_t bytes = 0;
    std::uint32_t unused = 0;
};

// A record's body as the log holds it: its bytes up to a whole number of 16.
inline constexpr std::uint32_t list_body_bytes(std::uint32_t bytes) {
    return (bytes + 15) & ~15u;
}

static_assert(sizeof(ListJob) == 48 && sizeof(ListQueue) == 128,
              "the queue is the same bytes to the PPU and the SPU");
static_assert(sizeof(ListOutcome) == 64, "an outcome is the same bytes to the PPU and the SPU");
static_assert(sizeof(ListRecord) == 16 && sizeof(ListQuadMark) == 32 && sizeof(ListMobys) == 16
                  && sizeof(ListPiece) == 16,
              "a record is the same bytes to the PPU and the SPU");
static_assert(sizeof(frontend::display_list::Strip) == 104
                  && sizeof(frontend::display_list::Image) == 24
                  && sizeof(frontend::display_list::Vertex) == 24,
              "the walk's records are the same bytes to the PPU and the SPU");

}  // namespace openrac::scene::cell
