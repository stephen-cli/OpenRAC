// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The list SPU's program (list_job.h): it reads its queue until a job is there, walks the job's
// display list (display_list_core.h) and writes the 2D path, the strips' vertices and the log of
// the rest to the job's rooms, then the outcome and the done line. An image the list sends is
// hashed as its bytes are copied (renderer/direct/image_hash.h), for the render thread to tell it
// by. A job of its other kind is the read of a level's mobys into the records the frame keeps of
// them.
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

#include "renderer/direct/image_hash.h"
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
// the upload the log holds for it once a strip took it. `hash` is that of its bytes so far
// (renderer/direct/image_hash.h) while `hashed`: they came in whole blocks of 16 but the last.
struct Sent {
    dl::Image image;
    u32 bytes = 0;
    u32 first_piece = 0, piece_count = 0;
    u32 upload = ~0u;
    u32 hash[4] = {};
    bool hashed = false;
};

// One block of an image into its hash, as image_hash_block takes it: the words times their
// numbers from the 16-bit multipliers, the first two words into the last two, the words on by
// one.
inline vec_uint4 hash_block(vec_uint4 h, vec_uint4 block) {
    using namespace openrac::renderer;
    const vec_uint4 by = {kImageHashBy[0], kImageHashBy[1], kImageHashBy[2], kImageHashBy[3]};
    const vec_uint4 last_two = {0u, 0u, ~0u, ~0u};
    const vec_uint4 a = spu_xor(h, block);
    const vec_int4 high = spu_add(
        spu_mulh(reinterpret_cast<vec_short8>(a), reinterpret_cast<vec_short8>(by)),
        spu_mulh(reinterpret_cast<vec_short8>(by), reinterpret_cast<vec_short8>(a))
    );
    const vec_uint4 low =
        spu_mulo(reinterpret_cast<vec_ushort8>(a), reinterpret_cast<vec_ushort8>(by));
    h = spu_add(reinterpret_cast<vec_uint4>(high), low);
    h = spu_xor(h, spu_rl(spu_and(spu_rlqwbyte(h, 8), last_two), 15));
    return spu_rlqwbyte(h, 4);
}

// The 16 bytes at `p`, which need not lie on a multiple of 16: from the two quadwords they are in.
inline vec_uint4 block_at(const u8* p) {
    const u32 shift = static_cast<u32>(reinterpret_cast<std::uintptr_t>(p) & 15);
    const auto* q = reinterpret_cast<const vec_uchar16*>(p - shift);
    if (shift == 0) {
        return reinterpret_cast<vec_uint4>(q[0]);
    }
    return reinterpret_cast<vec_uint4>(
        spu_or(spu_slqwbyte(q[0], shift), spu_rlmaskqwbyte(q[1], static_cast<int>(shift) - 16))
    );
}

// More of an image's bytes into its hash.
void hash_more(Sent& sent, const u8* data, u32 bytes) {
    // Bytes after a part block: not the hash's order of blocks.
    if (!sent.hashed || (sent.bytes & 15) != 0) {
        sent.hashed = false;
        return;
    }
    vec_uint4 h;
    std::memcpy(&h, sent.hash, sizeof h);
    u32 at = 0;
    for (; at + 16 <= bytes; at += 16) {
        h = hash_block(h, block_at(data + at));
    }
    if (at != bytes) {
        alignas(16) u8 block[16] = {};
        std::memcpy(block, data + at, bytes - at);
        h = hash_block(h, *reinterpret_cast<const vec_uint4*>(block));
    }
    std::memcpy(sent.hash, &h, sizeof h);
}

// The hash of an image whose bytes have all come: the count's block and two of zeros after them.
vec_uint4 hash_end(const Sent& sent) {
    vec_uint4 h;
    std::memcpy(&h, sent.hash, sizeof h);
    const vec_uint4 count = {sent.bytes, 0u, 0u, 0u};
    const vec_uint4 zeros = {0u, 0u, 0u, 0u};
    return hash_block(hash_block(hash_block(h, count), zeros), zeros);
}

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
        using namespace openrac::renderer;
        Sent& sent = images[image_count];
        sent = Sent{};
        std::memcpy(sent.hash, kImageHashStart, sizeof sent.hash);
        sent.hashed = true;
        sent.image = image;
        sent.first_piece = piece_count;
        return image_count++;
    }

    // The image being filled is the one started last: its pieces are the table's last. Bytes
    // that follow the last piece's in the 2D path are that piece's.
    void fill(u32 image, u64 at, const u8* data, u32 bytes) {
        Sent& sent = images[image];
        hash_more(sent, data, bytes);
        sent.bytes += bytes;
        piece(sent, at, bytes);
        // The image whole: its hash to the log, for the render thread to tell it by.
        if (sent.hashed && sent.bytes == sent.image.wanted && sent.piece_count != 0) {
            alignas(16) ListImage whole;
            whole.at = pieces[sent.first_piece].at;
            whole.bytes = sent.bytes;
            const vec_uint4 hash = hash_end(sent);
            std::memcpy(whole.hash, &hash, sizeof whole.hash);
            record(kRecordImage, 0, 0, &whole, sizeof whole);
        }
    }

    void piece(Sent& sent, u64 at, u32 bytes) {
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

// ---- The read of a level's mobys (list_job.h) ----

constexpr u32 kRowsAtOnce = 16;
alignas(128) u8 moby_rows[kRowsAtOnce * kMobyRowBytes];

// A row's numbers. Game memory is mirrored in 16s: a number of the console's lies at its offset
// turned round within its 16, its bytes in this processor's order.
u32 row_word(const u8* row, u32 offset) {
    u32 value;
    std::memcpy(&value, row + (offset ^ 12), sizeof value);
    return value;
}

u32 row_half(const u8* row, u32 offset) {
    std::uint16_t value;
    std::memcpy(&value, row + (offset ^ 14), sizeof value);
    return value;
}

u32 row_byte(const u8* row, u32 offset) {
    return row[offset ^ 15];
}

// A float by its bits.
constexpr u32 kExponent = 0x7F800000u;
constexpr u32 kFraction = 0x007FFFFFu;

bool finite(u32 f) {
    return (f & kExponent) != kExponent;
}

bool zero(u32 f) {
    return (f << 1) == 0;
}

vec_uint4 all(u32 number) {
    return spu_splats(static_cast<unsigned int>(number));
}

// Whether any of four is marked.
bool any(vec_uint4 marks) {
    return spu_extract(spu_gather(marks), 0) != 0;
}

// Four numbers of a row from `offset` (a multiple of 16), in the console's order.
vec_uint4 row_four(const u8* row, u32 offset) {
    const vec_uchar16 round = {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3};
    vec_uint4 mirrored;
    std::memcpy(&mirrored, row + offset, sizeof mirrored);
    return spu_shuffle(mirrored, mirrored, round);
}

// A moby's scale (a normal number above nothing) as products() takes it: its bits, the halves of
// its fraction and its exponent less the bias, each four times.
struct Scale {
    vec_uint4 bits, high, low;
    vec_int4 exponent;
};

Scale scale_of(u32 scale) {
    const u32 fraction = (scale & kFraction) | 0x00800000u;
    return {
        all(scale), all(fraction >> 12), all(fraction & 0xFFFu),
        spu_splats(static_cast<int>((scale & kExponent) >> 23) - 127)
    };
}

// Each of `a` times the scale, as the PPU's multiply gives it on the game's thread, which rounds
// toward zero as the console does (runtime/ee.cpp): the product of the two fractions of 24 bits,
// made of their halves in whole numbers, cut to its first 24. Marked in the answer: a number left
// to the PPU, which is one that is not finite or lies below the normal ones, given or come to.
vec_uint4 products(vec_uint4 a, const Scale& by, vec_uint4& out) {
    const vec_uint4 sign = spu_and(spu_xor(a, by.bits), all(0x80000000u));
    const vec_uint4 exponent_a = spu_and(spu_rlmask(a, -23), all(0xFFu));
    const vec_uint4 fraction = spu_or(spu_and(a, all(kFraction)), all(0x00800000u));
    const vec_ushort8 high = (vec_ushort8)spu_rlmask(fraction, -12);
    const vec_ushort8 low = (vec_ushort8)spu_and(fraction, all(0xFFFu));
    const vec_ushort8 by_high = (vec_ushort8)by.high;
    const vec_ushort8 by_low = (vec_ushort8)by.low;
    // The product is first * 2^24 + middle * 2^12 + last: from its bit 23 up, 24 bits or 25.
    const vec_uint4 first = spu_mulo(high, by_high);
    const vec_uint4 middle = spu_add(spu_mulo(high, by_low), spu_mulo(low, by_high));
    const vec_uint4 last = spu_mulo(low, by_low);
    const vec_uint4 from_12 = spu_add(middle, spu_rlmask(last, -12));
    const vec_uint4 from_23 = spu_add(spu_sl(first, 1), spu_rlmask(from_12, -11));
    const vec_uint4 longer = spu_cmpgt(from_23, all(0x00FFFFFFu));
    const vec_uint4 kept =
        spu_and(spu_sel(from_23, spu_rlmask(from_23, -1), longer), all(kFraction));
    // The exponents' sum, one more for the longer product (`longer` is -1 there).
    const vec_int4 exponent =
        spu_sub(spu_add((vec_int4)exponent_a, by.exponent), (vec_int4)longer);
    const vec_uint4 made = spu_or(spu_or(sign, spu_sl((vec_uint4)exponent, 23)), kept);
    const vec_uint4 nothing = spu_cmpeq(spu_sl(a, 1), all(0));
    out = spu_sel(made, sign, nothing);
    const vec_uint4 not_finite = spu_cmpeq(exponent_a, all(0xFFu));
    const vec_uint4 below = spu_cmpeq(exponent_a, all(0));
    const vec_uint4 out_of_reach =
        spu_or(spu_cmpgt(spu_splats(1), exponent), spu_cmpgt(exponent, spu_splats(254)));
    return spu_or(not_finite, spu_andc(spu_or(below, out_of_reach), nothing));
}

// Whether a rotation row (its fourth number nothing) is longer than the PPU's test asks, by a
// margin that this processor's rounding is well inside: a row is of length one, or of none.
bool long_row(vec_uint4 row) {
    const vec_float4 numbers = (vec_float4)row;
    const vec_float4 squares = spu_mul(numbers, numbers);
    return spu_extract(squares, 0) + spu_extract(squares, 1) + spu_extract(squares, 2) > 1.0e-5f;
}

// The moby of `row` at game address `m` as read_live_moby_into makes it, and its gate. `scale`:
// its scale, finite and above nothing. False when the moby is left to the PPU.
bool read_moby(const u8* row, u32 m, u32 scale, MobyRecord& moby, GateRecord& gate) {
    const vec_uint4 three = {~0u, ~0u, ~0u, 0};
    moby.address = m;
    moby.class_id = static_cast<std::int16_t>(row_half(row, 0xA6));
    moby.occlusion = static_cast<std::uint16_t>(row_half(row, 0x36));
    // The rotation rows, each times the scale, with nothing after them.
    const Scale by = scale_of(scale);
    bool made = (scale & kExponent) != 0;
    vec_uint4 left = all(0);
    for (u32 r = 0; r < 3; ++r) {
        const vec_uint4 axis = spu_and(row_four(row, 0xC0 + r * 0x10), three);
        vec_uint4 scaled;
        left = spu_or(left, products(axis, by, scaled));
        made = made && long_row(axis);
        std::memcpy(moby.matrix + r * 4, &scaled, sizeof scaled);
    }
    // The position, with one after it.
    const vec_uint4 place = spu_sel(all(0x3F800000u), row_four(row, 0x10), three);
    std::memcpy(moby.matrix + 12, &place, sizeof place);
    // The sphere the animation code keeps, in 1/1024 units: the gate's as it is, the moby's in
    // game units when it has a radius. A division by 1024 loses nothing of a normal number that
    // stays one.
    const vec_uint4 sphere = row_four(row, 0);
    std::memcpy(gate.sphere, &sphere, sizeof sphere);
    const vec_uint4 exponent = spu_and(spu_rlmask(sphere, -23), all(0xFFu));
    const u32 radius = spu_extract(sphere, 3);
    if ((radius >> 31) == 0 && !zero(radius) && !any(spu_cmpeq(exponent, all(0xFFu)))) {
        const vec_uint4 nothing = spu_cmpeq(spu_sl(sphere, 1), all(0));
        const vec_uint4 units = spu_sel(spu_sub(sphere, all(10u << 23)), sphere, nothing);
        std::memcpy(moby.world_sphere, &units, sizeof units);
        left = spu_or(left, spu_andc(spu_cmpgt(all(11), exponent), nothing));
    }
    gate.draw_distance = static_cast<std::int16_t>(row_half(row, 0x32));
    gate.mode = static_cast<u8>(row_byte(row, 0x34));
    return made && !any(left);
}

// The job's table read; its outcome written at the start of the outcome room. The rooms' writers
// are the list's, which is not walked meanwhile.
void read_mobys(const MobysJob& job) {
    alignas(16) MobysOutcome outcome;
    const u32 bytes = job.end - job.first;
    if (job.end <= job.first || job.end > job.ram_size || (job.first & 15) != 0
        || bytes % kMobyRowBytes != 0) {
        outcome.result = kMobysRefused;
        put(&outcome, job.outcome, sizeof outcome);
        return;
    }
    const u32 rows = bytes / kMobyRowBytes;
    gif_writer.begin(job.mobys, rows * sizeof(MobyRecord));
    vertex_writer.begin(job.gates, (rows * sizeof(GateRecord) + 15) & ~15u);
    log_writer.begin(job.outcome + sizeof(MobysOutcome), rows * sizeof(MobyLeft));
    u32 count = 0;
    u32 left = 0;
    for (u32 at = job.first; at < job.end; at += sizeof moby_rows) {
        const u32 part = job.end - at < sizeof moby_rows ? job.end - at : sizeof moby_rows;
        get(moby_rows, job.ram + at, part);
        for (u32 r = 0; r < part; r += kMobyRowBytes) {
            const u8* const row = moby_rows + r;
            // A state with its sign bit set is no moby any more.
            const u32 state = row_byte(row, 0x20);
            if (state >= 0x80) {
                continue;
            }
            u32 what = 0;
            if ((state == 1 || state == 2) && row_half(row, 0xA6) == 806) {
                what |= kMobyLeftNanotech;
            }
            // A moby is placed by a finite position and a scale above nothing, to a thousand.
            const u32 scale = row_word(row, 0x2C);
            const bool placed = finite(row_word(row, 0x10)) && finite(scale) && (scale >> 31) == 0
                                && !zero(scale) && scale <= 0x447A0000u;
            if (placed) {
                MobyRecord moby;
                GateRecord gate;
                if (!read_moby(row, at + r, scale, moby, gate)) {
                    what |= kMobyLeftRead;
                }
                gif_writer.write(&moby, sizeof moby);
                vertex_writer.write(&gate, sizeof gate);
            }
            if (what != 0) {
                MobyLeft one;
                one.index = count;
                one.address = at + r;
                one.what = what;
                one.state = state;
                log_writer.write(&one, sizeof one);
                ++left;
            }
            count += placed ? 1 : 0;
        }
    }
    gif_writer.send();
    vertex_writer.send();
    log_writer.send();
    outcome.count = count;
    outcome.left = left;
    put(&outcome, job.outcome, sizeof outcome);
}

}  // namespace

int main(std::uint64_t queue_at, std::uint64_t, std::uint64_t, std::uint64_t) {
    u32 lists_done = 0;
    u32 lists_time = 0;
    u32 mobys_done = 0;
    u32 mobys_time = 0;
    // The decrementer counts the time base down: the time at work is what it lost over the jobs.
    spu_writech(SPU_WrDec, 0xFFFFFFFFu);
    for (;;) {
        get(&queue, static_cast<u32>(queue_at), sizeof queue);
        if (queue.quit != 0) {
            spu_thread_exit(0);
        }
        if (lists_done == queue.queued && mobys_done == queue.mobys_queued) {
            continue;
        }
        // Each kind as the queue was read: a job queued since is the next round's.
        const u32 began = spu_readch(SPU_RdDec);
        if (mobys_done != queue.mobys_queued) {
            read_mobys(queue.mobys);
            mobys_time += began - spu_readch(SPU_RdDec);
            mobys_done = queue.mobys_queued;
        } else {
            walk(queue.job);
            lists_time += began - spu_readch(SPU_RdDec);
            lists_done = queue.queued;
        }
        done[kListsDone] = lists_done;
        done[kListsTime] = lists_time;
        done[kMobysDone] = mobys_done;
        done[kMobysTime] = mobys_time;
        put(done, queue.done, sizeof done);
    }
    return 0;
}
