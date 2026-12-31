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

// The read of a level's mobys, the same SPU's other kind of job (below).
struct alignas(16) MobysJob {
    std::uint32_t ram = 0;  // game memory: where its first byte is, and its size
    std::uint32_t ram_size = 0;
    std::uint32_t first = 0;  // the table's rows, game addresses at multiples of 16
    std::uint32_t end = 0;
    std::uint32_t mobys = 0;    // room for a MobyRecord a row
    std::uint32_t gates = 0;    // room for a GateRecord a row, up to a whole 16 bytes
    std::uint32_t outcome = 0;  // room for a MobysOutcome, then a MobyLeft a row
    std::uint32_t unused[5] = {};
};

// The list SPU's queue: the job of each kind queued last, whole before the count that names it.
struct alignas(128) ListQueue {
    std::uint32_t queued = 0;  // list jobs ever queued
    std::uint32_t quit = 0;    // not zero: the SPU thread ends
    std::uint32_t done = 0;    // where the done line is (ListDoneWord), written after each job
    std::uint32_t mobys_queued = 0;  // mobys jobs ever queued
    ListJob job;
    MobysJob mobys;
};

enum ListDoneWord : std::uint32_t {
    kListsDone = 0,      // list jobs ever done
    kListsTime = 1,      // the time base spent on them (it goes around)
    kMobysDone = 2,      // mobys jobs ever done, and their time
    kMobysTime = 3,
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
    kRecordImage = 7,        // an image sent whole, with its bytes' hash: ListImage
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

// An image the list sends whole: where its first byte is in the 2D path, its bytes, and their
// hash (renderer/direct/image_hash.h).
struct alignas(16) ListImage {
    std::uint64_t at = 0;
    std::uint32_t bytes = 0;
    std::uint32_t unused = 0;
    std::uint32_t hash[4] = {};
};

// A record's body as the log holds it: its bytes up to a whole number of 16.
inline constexpr std::uint32_t list_body_bytes(std::uint32_t bytes) {
    return (bytes + 15) & ~15u;
}

static_assert(sizeof(ListJob) == 48 && sizeof(MobysJob) == 48 && sizeof(ListQueue) == 128,
              "the queue is the same bytes to the PPU and the SPU");
static_assert(sizeof(ListOutcome) == 64, "an outcome is the same bytes to the PPU and the SPU");
static_assert(sizeof(ListRecord) == 16 && sizeof(ListQuadMark) == 32 && sizeof(ListMobys) == 16
                  && sizeof(ListPiece) == 16 && sizeof(ListImage) == 32,
              "a record is the same bytes to the PPU and the SPU");
static_assert(sizeof(frontend::display_list::Strip) == 104
                  && sizeof(frontend::display_list::Image) == 24
                  && sizeof(frontend::display_list::Vertex) == 24,
              "the walk's records are the same bytes to the PPU and the SPU");

// ---- The read of a level's mobys, a job of the same SPU ----
//
// The frame reads the level's moby table each tick (game/rac1/game_state.cpp, read_game_state): a
// record of each live moby as the renderers place it (host::LiveMoby) and one of what the game's
// moby renderer tests first of it (host::MobyGate). The SPU makes the same records, of R&C1's
// mobys, from the moment the game's moby renderer is called, while the game goes on with the rest
// of its draw.
//
// The records are the PPU's own to the bit: the game's thread, which reads them, rounds toward
// zero as the console does (runtime/ee.cpp), and a product is made here from whole numbers so. A
// moby with a number that is not finite or lies below the normal ones is left for the PPU to read
// (MobyLeft).

inline constexpr std::uint32_t kMobyRowBytes = 0x100;

// What a mobys job came to.
enum MobysResult : std::uint32_t {
    kMobysRead = 0,     // the records are whole in the rooms
    kMobysRefused = 1,  // no table the SPU reads (its bounds)
};

// Written at the start of the job's outcome room.
struct alignas(16) MobysOutcome {
    std::uint32_t result = kMobysRead;
    std::uint32_t count = 0;  // the records written, of each kind
    std::uint32_t left = 0;   // the MobyLeft after this
    std::uint32_t unused[5] = {};
};

// host::LiveMoby's bytes (game/common/profile.h), its floats as their bits.
struct MobyRecord {
    std::uint32_t address = 0;
    std::int32_t class_id = 0;
    std::int32_t model_class = -1;
    std::uint8_t model_only = 0;
    std::uint8_t unused = 0;
    std::uint16_t occlusion = 0;
    std::uint32_t world_sphere[4] = {};
    std::uint32_t matrix[16] = {};
};

// host::MobyGate's bytes.
struct GateRecord {
    std::uint32_t sphere[4] = {};
    std::int16_t draw_distance = 0;
    std::uint8_t mode = 0;
    std::uint8_t unused = 0;
};

// What is left for the PPU of a moby (MobyLeft::what).
enum MobyLeftWhat : std::uint32_t {
    kMobyLeftRead = 1,      // its record, at `index` of the records
    kMobyLeftNanotech = 2,  // a nanotech cluster by its class and state: its centre
};

struct alignas(16) MobyLeft {
    std::uint32_t index = 0;
    std::uint32_t address = 0;  // the moby, a game address
    std::uint32_t what = 0;
    std::uint32_t state = 0;  // its state byte
};

static_assert(sizeof(MobysOutcome) == 32 && sizeof(MobyLeft) == 16 && sizeof(MobyRecord) == 96
                  && sizeof(GateRecord) == 20,
              "a mobys job's records are the same bytes to the PPU and the SPU");

}  // namespace openrac::scene::cell
