// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The list SPU's program (list_job.h): it reads its queue until a job is there, walks the job's
// display list (display_list_core.h) and writes the 2D path, the strips' vertices and the log of
// the rest to the job's rooms, then the outcome and the done line.
//
// Game memory is mirrored on the PS3 (common/guest_memory.h): each 16 bytes in reverse. The SPU
// brings memory in at multiples of 16 and turns each 16 bytes round, so the walk reads the
// console's bytes in their order.
//
// Built by the toolchain's SPU compiler (cmake/Window.cmake), not with the port's sources.

// clang-format off
// In this order: the SPU's own headers make a word of `vector`, which the library's headers
// cannot be read after.
#include <cstdint>
#include <cstring>

#include "scene/cell/list_job.h"

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
// clang-format on

using namespace openrac::scene::cell;
namespace dl = openrac::frontend::display_list;

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u32 kTag = 1;

void wait_transfer() {
    mfc_write_tag_mask(1u << kTag);
    mfc_read_tag_status_all();
}

// Main memory from `address` (a multiple of 16), `bytes` (a multiple of 16) of it, to `to`.
void get(void* to, u32 address, u32 bytes) {
    auto* local = static_cast<u8*>(to);
    while (bytes != 0) {
        const u32 part = bytes < 0x4000 ? bytes : 0x4000;
        mfc_get(local, address, part, kTag, 0, 0);
        local += part;
        address += part;
        bytes -= part;
    }
    wait_transfer();
}

void put(const void* from, u32 address, u32 bytes) {
    const auto* local = static_cast<const u8*>(from);
    while (bytes != 0) {
        const u32 part = bytes < 0x4000 ? bytes : 0x4000;
        mfc_put(const_cast<u8*>(local), address, part, kTag, 0, 0);
        local += part;
        address += part;
        bytes -= part;
    }
    wait_transfer();
}

alignas(128) ListQueue queue;
alignas(128) u32 done[kListDoneWords];

// Game memory where the job says it is.
u32 g_ram = 0;
u32 g_ram_size = 0;

// ---- Game memory a number at a time (the chain's tags): lines of 128 bytes, kept for the job ----

constexpr u32 kLines = 64;
alignas(128) u8 line_bytes[kLines][128];
u32 line_of[kLines];

void forget_lines() {
    for (u32& l : line_of) {
        l = ~0u;
    }
}

// The line holding offset `offset` of game memory (which lies in it).
const u8* line(u32 offset) {
    const u32 number = offset >> 7;
    const u32 slot = number % kLines;
    if (line_of[slot] != number) {
        const u32 start = number << 7;
        // The memory's last line may be short of 128 bytes: only what is there is brought in.
        u32 bytes = g_ram_size - start < 128 ? g_ram_size - start : 128;
        bytes = (bytes + 15) & ~15u;
        get(line_bytes[slot], g_ram + start, bytes);
        line_of[slot] = number;
    }
    return line_bytes[slot];
}

// The most runs of VIF data a list may have, images it may send and pieces they may come in.
constexpr u32 kRuns = 8192;
constexpr u32 kImages = 512;
constexpr u32 kPieces = 2048;
constexpr u32 kWriterBytes = 2048;

// Game memory as the walk reads it.
struct Memory {
    u32 size() const { return g_ram_size; }

    // The console's 32-bit number at `offset`, a multiple of four inside the memory.
    u32 word(u32 offset) const {
        u32 value;
        std::memcpy(&value, line(offset) + (((offset & 127) ^ 15) - 3), sizeof value);
        return value;
    }

    void read(u8* to, u32 address, u32 bytes) const {
        // A tag's VIF codes, eight bytes beside the tag just read: from the line it is in.
        if (bytes <= 16 && (address & 127) + bytes <= 128) {
            const u8* in_line = line(address);
            for (u32 i = 0; i < bytes; ++i) {
                to[i] = in_line[((address + i) & 127) ^ 15];
            }
            return;
        }
        alignas(16) static u8 stage[dl::kWindowBytes + 32];
        const u32 first = address & ~15u;
        const u32 end = (address + bytes + 15) & ~15u;
        get(stage, g_ram + first, end - first);
        const vec_uchar16 turn = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
        auto* rows = reinterpret_cast<vec_uchar16*>(stage);
        for (u32 q = 0; q < (end - first) / 16; ++q) {
            rows[q] = spu_shuffle(rows[q], rows[q], turn);
        }
        std::memcpy(to, stage + (address - first), bytes);
    }
};

// Bytes for a main-memory room, sent kWriterBytes at a time; past the room they are counted, not
// sent (`overflow`).
struct Writer {
    alignas(128) u8 held[kWriterBytes];
    u32 to = 0, room = 0;
    u32 count = 0, sent = 0;
    bool overflow = false;

    void begin(u32 address, u32 bytes) {
        to = address;
        room = bytes;
        count = sent = 0;
        overflow = false;
    }

    void write(const void* from, u32 bytes) {
        const auto* in = static_cast<const u8*>(from);
        while (bytes != 0) {
            const u32 at = count - sent;
            const u32 part = kWriterBytes - at < bytes ? kWriterBytes - at : bytes;
            std::memcpy(held + at, in, part);
            in += part;
            bytes -= part;
            count += part;
            if (count - sent == kWriterBytes) {
                send();
            }
        }
    }

    // What is held, out to the room (its last 16 bytes whole).
    void send() {
        const u32 bytes = ((count - sent) + 15) & ~15u;
        if (bytes == 0) {
            return;
        }
        if (sent + bytes > room) {
            overflow = true;
        } else {
            put(held, to + sent, bytes);
        }
        sent = count;
    }
};

Writer gif_writer, vertex_writer, log_writer;

// An image the list sends: its block and shape, its bytes so far (pieces of the 2D path), and
// the upload the log holds for it once a strip took it.
struct Sent {
    dl::Image image;
    u32 bytes = 0;
    u32 first_piece = 0, piece_count = 0;
    u32 upload = ~0u;
};

// The job's tables.
dl::Run runs[kRuns];
alignas(16) u8 window[dl::kWindowBytes];
alignas(16) dl::Vertex vertices[dl::kMostStripVertices];
Sent images[kImages];
ListPiece pieces[kPieces];

// What the walk finds, out to the job's rooms (display_list::parse's Out).
struct Out {
    u32 image_count = 0;
    u32 piece_count = 0;
    u32 upload_count = 0;
    u32 strip_count = 0;
    bool overflow = false;
    dl::Strip pending;
    dl::MarkerScan scan;

    void record(u32 kind, u32 a, u32 b, const void* body, u32 bytes) {
        ListRecord head;
        head.kind = kind;
        head.a = a;
        head.b = b;
        log_writer.write(&head, sizeof head);
        if (bytes != 0) {
            alignas(16) u8 padded[112] = {};
            std::memcpy(padded, body, bytes);
            log_writer.write(padded, list_body_bytes(bytes));
        }
    }

    void gif(const u8* bytes, u32 n) {
        scan.take(bytes, n);
        gif_writer.write(bytes, n);
    }

    u64 gif_size() const { return gif_writer.count; }

    void quad_mark(u32 marker, u64 test, u64 zbuf, bool zbuf_seen) {
        ListQuadMark mark;
        mark.marker = marker;
        mark.test = test;
        mark.zbuf = zbuf;
        mark.zbuf_seen = zbuf_seen ? 1 : 0;
        record(kRecordQuadMark, 0, 0, &mark, sizeof mark);
    }

    void texture_mobys(u32 first, u32 count, bool narrow) {
        ListMobys mobys;
        mobys.first = first;
        mobys.count = count;
        mobys.narrow = narrow ? 1 : 0;
        record(kRecordMobys, 0, 0, &mobys, sizeof mobys);
    }

    u32 start_image(const dl::Image& image) {
        if (image_count == kImages) {
            overflow = true;
            return kImages - 1;
        }
        Sent& sent = images[image_count];
        sent = Sent{};
        sent.image = image;
        sent.first_piece = piece_count;
        return image_count++;
    }

    // The image being filled is the one started last: its pieces are the table's last. Bytes
    // that follow the last piece's in the 2D path are that piece's.
    void fill(u32 image, u64 at, u32 bytes) {
        Sent& sent = images[image];
        sent.bytes += bytes;
        if (sent.piece_count != 0) {
            ListPiece& last = pieces[piece_count - 1];
            if (last.at + last.bytes == at) {
                last.bytes += bytes;
                return;
            }
        }
        if (piece_count == kPieces) {
            overflow = true;
            return;
        }
        pieces[piece_count].at = at;
        pieces[piece_count].bytes = bytes;
        ++piece_count;
        ++sent.piece_count;
    }

    u32 image_bytes(u32 image) const { return images[image].bytes; }

    bool latest_image(u32 dbp, u32& index) const {
        for (u32 i = image_count; i-- > 0;) {
            if (images[i].image.dbp == dbp) {
                index = i;
                return true;
            }
        }
        return false;
    }

    // The image's bytes so far, the first time a strip takes it; the same upload each time after.
    void take_image(u32 index) {
        Sent& sent = images[index];
        if (sent.upload == ~0u) {
            sent.upload = upload_count++;
            record(kRecordUpload, sent.piece_count, 0, &sent.image, sizeof sent.image);
            log_writer.write(pieces + sent.first_piece, sent.piece_count * sizeof(ListPiece));
        }
        record(kRecordTake, sent.upload, 0, nullptr, 0);
    }

    dl::Vertex* strip(const dl::Strip& s, u32) {
        pending = s;
        return vertices;
    }

    void strip_done() {
        record(kRecordStrip, 0, 0, &pending, sizeof pending);
        vertex_writer.write(vertices, pending.count * sizeof(dl::Vertex));
        ++strip_count;
    }

    u32 strips() const { return strip_count; }

    void before_mobys(u32 from, u32 to) { record(kRecordBeforeMobys, from, to, nullptr, 0); }

    bool covering() const { return false; }
    void program(u32, const u8*, u32) {}
    void unpack(u32, u32, u32, u32, u64, const u8*, u32) {}
    void start(u32, u32, bool, u64, u64, u64) {}
};

static_assert(sizeof(dl::Strip) <= 112 && sizeof(dl::Image) <= 112, "a record's body fits");

// The walk of the job's list; its outcome written at the start of the log room.
void walk(const ListJob& job) {
    g_ram = job.ram;
    g_ram_size = job.ram_size;
    forget_lines();
    alignas(16) ListOutcome outcome;
    u32 count = 0;
    bool scratchpad = false;
    const bool whole = dl::follow_chain(Memory{}, job.chain, [&](const dl::Run& run) {
        scratchpad = scratchpad || run.address >= dl::kScratchpad;
        if (count < kRuns) {
            runs[count] = run;
        }
        ++count;
    });
    outcome.whole = whole ? 1 : 0;
    if (scratchpad) {
        outcome.result = kListScratchpad;
    } else if (count > kRuns) {
        outcome.result = kListOverflow;
    } else {
        gif_writer.begin(job.gif, job.gif_room);
        vertex_writer.begin(job.vertices, job.vertex_room * sizeof(dl::Vertex));
        log_writer.begin(job.log + sizeof(ListOutcome), job.log_room);
        Out out;
        const Memory memory{};
        dl::Stream<Memory> stream(memory, runs, count, window, sizeof window);
        outcome.found = dl::parse(stream, out);
        gif_writer.send();
        vertex_writer.send();
        log_writer.send();
        outcome.result = out.overflow || gif_writer.overflow || vertex_writer.overflow
                                 || log_writer.overflow
                             ? kListOverflow
                             : kListWalked;
        outcome.gif_bytes = gif_writer.count;
        outcome.vertex_count = vertex_writer.count / sizeof(dl::Vertex);
        outcome.log_bytes = log_writer.count;
        outcome.generation = out.scan.named() ? out.scan.generation() : kNoGeneration;
    }
    put(&outcome, job.log, sizeof outcome);
}

}  // namespace

int main(std::uint64_t queue_at, std::uint64_t, std::uint64_t, std::uint64_t) {
    u32 lists_done = 0;
    u32 lists_time = 0;
    // The decrementer counts the time base down: the time at work is what it lost over the jobs.
    spu_writech(SPU_WrDec, 0xFFFFFFFFu);
    for (;;) {
        get(&queue, static_cast<u32>(queue_at), sizeof queue);
        if (queue.quit != 0) {
            spu_thread_exit(0);
        }
        if (lists_done == queue.queued) {
            continue;
        }
        const u32 began = spu_readch(SPU_RdDec);
        walk(queue.job);
        lists_time += began - spu_readch(SPU_RdDec);
        lists_done = queue.queued;
        done[kListsDone] = lists_done;
        done[kListsTime] = lists_time;
        put(done, queue.done, sizeof done);
    }
    return 0;
}
