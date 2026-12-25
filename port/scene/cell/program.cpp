// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The scene's SPU program (queue.h): it reads the queue until a job is there and does it.
//   - A pose job (pose_job.h): the mobys' palettes of a tick. It takes the tasks a batch at a time,
//     reads each moby's class, keys, joint modifiers and pose layers from game memory as
//     scene/moby_pose.cpp's evaluate_moby does (the same reads, the same tests, the same answers to
//     what is not there), poses it with the pose core (assets/geometry/moby_pose_core.h), writes
//     the palette to the task's room, then the outcomes.
//   - A shrub job (shrub_job.h): ShrubProc's walk (game/rac1/shrub_proc_core.h) over the level's
//     shrub classes, a record of each instance drawn written to the job's room.
//   - A blend job (blend_job.h): two index images through a palette, the texels written to the
//     job's room.
// Then the done line (queue.h's DoneWord).
//
// Game memory is mirrored on the PS3 (common/guest_memory.h): each 16 bytes in reverse, so a
// number of S bytes at offset A, inside one 16 bytes, is the SPU's own number at (A ^ 15) - (S - 1).
// The SPU brings memory in at multiples of 16 and reads it so.
//
// Built by the toolchain's SPU compiler (cmake/Window.cmake), not with the port's sources.

// clang-format off
// In this order: the SPU's own headers make a word of `vector`, which the library's headers
// cannot be read after.
#include <cstdint>
#include <cstring>

#include "game/rac1/shrub_proc_core.h"
#include "scene/cell/queue.h"

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
// clang-format on

using namespace openrac::scene::cell;
namespace core = openrac::assets::rac1::pose_core;

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;

constexpr u32 kTag = 1;
constexpr u32 kMaxJoints = 0x70;
// The keys of a pose: the moby's two, then two for each of its pose layers (moby_pose.cpp).
constexpr u32 kKeys = 14;
constexpr u32 kLayers = 6;
constexpr u32 kModifiers = 32;
constexpr u32 kBatch = 128;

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

alignas(128) Queue queue;
alignas(128) PoseTask tasks[kBatch];
alignas(128) u32 outcomes[kPoseTasks];
alignas(128) u32 done[kDoneWords];
alignas(128) core::Matrix palette[kMaxJoints];
core::Workspace workspace;

// Game memory where the job says it is.
u32 g_ram = 0;
u32 g_ram_size = 0;

// ---- Game memory a number at a time: lines of 128 bytes, kept for the job ----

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

// The number of type T at offset `offset` of game memory (inside it). One across 16 bytes (a
// pointer the game never set, at an odd place) is put together a byte at a time, the console's
// little-endian order, as common/guest_memory.h reads it.
template <typename T>
T number_at(u32 offset) {
    T value;
    if ((offset & 15) + sizeof(T) <= 16) {
        const u32 in_line = offset & 127;
        std::memcpy(&value, line(offset) + ((in_line ^ 15) - (sizeof(T) - 1)), sizeof value);
        return value;
    }
    u8 big_endian[sizeof(T)];
    for (u32 i = 0; i < sizeof(T); ++i) {
        const u32 at_byte = offset + i;
        big_endian[sizeof(T) - 1 - i] = line(at_byte)[(at_byte & 127) ^ 15];
    }
    std::memcpy(&value, big_endian, sizeof value);
    return value;
}

// moby_pose.cpp's ram_address: a game address as an offset of game memory (its uncached views
// folded on).
u32 ram_address(u32 address) {
    constexpr u32 uncached = 0x20000000u;
    constexpr u32 uncached_accel = 0x30000000u;
    if (address < g_ram_size) {
        return address;
    }
    if (address >= uncached && address - uncached < g_ram_size) {
        return address - uncached;
    }
    if (address >= uncached_accel && address - uncached_accel < g_ram_size) {
        return address - uncached_accel;
    }
    return address & 0x01FFFFFFu;
}

// moby_pose.cpp's at<T>: 0 for a number past the memory's end.
template <typename T>
T at(u32 address) {
    address = ram_address(address);
    if (address + sizeof(T) > g_ram_size) {
        return T{};
    }
    return number_at<T>(address);
}

bool inside(u32 address, u32 bytes) {
    address = ram_address(address);
    return address != 0 && address + bytes <= g_ram_size;
}

// ---- Game memory a stretch at a time, into the pose's own store ----

// What one pose's stretches and keys take, given back for the next.
alignas(128) u8 store[64 * 1024];
u32 store_used = 0;

void* take(u32 bytes) {
    bytes = (bytes + 15) & ~15u;
    if (store_used + bytes > sizeof store) {
        return nullptr;
    }
    void* at = store + store_used;
    store_used += bytes;
    return at;
}

// A stretch of game memory as it lies there (mirrored), brought in whole: `bytes` from offset
// `from`, which lie in the memory. Read with Stretch's functions.
struct Stretch {
    const u8* local = nullptr;
    u32 start = 0;  // the offset of local[0], a multiple of 16

    bool bring(u32 from, u32 bytes) {
        start = from & ~15u;
        const u32 end = (from + bytes + 15) & ~15u;
        auto* to = static_cast<u8*>(take(end - start));
        if (to == nullptr) {
            return false;
        }
        get(to, g_ram + start, end - start);
        local = to;
        return true;
    }

    // A number inside one 16 bytes.
    template <typename T>
    T number(u32 offset) const {
        T value;
        std::memcpy(&value, local + (((offset - start) ^ 15) - (sizeof(T) - 1)), sizeof value);
        return value;
    }

    // Bytes in the console's order.
    void bytes(u8* to, u32 offset, u32 count) const {
        for (u32 i = 0; i < count; ++i) {
            to[i] = local[(offset + i - start) ^ 15];
        }
    }
};

// ---- The keys ----

core::Key keys[kKeys];
u32 keys_used = 0;

u16 le16(const u8* p) {
    return static_cast<u16>(p[0] | p[1] << 8);
}

// moby_pose.cpp's key_at: the key where a moby points, read into the next of the pose's keys;
// null when there is no pointer, what is there is not a key or the keys are all taken. `refused`
// is set when it is a key the store has no room for (the pose is then the PPU's).
const core::Key* key_at(u32 address, u32 joints, bool& refused) {
    if (!inside(address, 0x10) || keys_used == kKeys) {
        return nullptr;
    }
    const u32 frame = ram_address(address);
    const u16 quat_bytes = number_at<u16>(frame + 8);
    if (quat_bytes == 0 || quat_bytes > 8 * kMaxJoints || joints == 0) {
        return nullptr;
    }
    // The header and the payload its quadword count gives, cut at the memory's end.
    u32 bytes = 0x10 + 16 * u32{number_at<u16>(frame + 6)};
    if (bytes > g_ram_size - frame) {
        bytes = g_ram_size - frame;
    }
    Stretch s;
    auto* raw = static_cast<u8*>(take(bytes));
    if (raw == nullptr || !s.bring(frame, bytes)) {
        refused = true;
        return nullptr;
    }
    s.bytes(raw, frame, bytes);
    // assets/geometry/moby_animation.cpp's read_frame: the header's sizes agree with each other
    // and the payload lies in what was read.
    const u32 qwc = le16(raw + 6);
    const u32 qb = le16(raw + 8);
    const u32 scale_count = le16(raw + 0xA);
    const u32 to = le16(raw + 0xC);
    const u32 tc = le16(raw + 0xE);
    if (qb % 8 != 0 || to < qb || (to - qb) % 8 != 0 || (to - qb) / 8 != scale_count
        || qwc != (to + 8 * tc + 15) >> 4 || 0x10 + 16 * qwc > bytes) {
        return nullptr;
    }
    const u8* payload = raw + 0x10;
    auto* scales = static_cast<core::ScaleRecord*>(take(8 * scale_count));
    auto* trans = static_cast<core::TransRecord*>(take(8 * tc));
    if ((scale_count != 0 && scales == nullptr) || (tc != 0 && trans == nullptr)) {
        refused = true;
        return nullptr;
    }
    for (u32 r = 0; r < scale_count; ++r) {
        const u8* p = payload + qb + 8 * r;
        scales[r].scale = {le16(p), le16(p + 2), le16(p + 4)};
        scales[r].joint = p[6];
        scales[r].flags = p[7];
    }
    for (u32 r = 0; r < tc; ++r) {
        const u8* p = payload + to + 8 * r;
        trans[r].trans = {static_cast<std::int16_t>(le16(p)), static_cast<std::int16_t>(le16(p + 2)),
                          static_cast<std::int16_t>(le16(p + 4))};
        trans[r].joint = p[6];
        trans[r].pad = p[7];
    }
    core::Key& key = keys[keys_used++];
    key.payload = payload;
    key.payload_bytes = 16 * qwc;
    key.scales = scales;
    key.scale_count = scale_count;
    key.trans = trans;
    key.trans_count = tc;
    return &key;
}

// ---- A pose ----

core::Matrix* skeleton = nullptr;
core::F3* rest = nullptr;
u32* parent_word = nullptr;
core::Modifier modifiers[kModifiers];
core::Layer layers[kLayers];
u8 layer_joints[kLayers][kMaxJoints];

// moby_pose.cpp's evaluate_moby with its inverse bind matrices, in the host's floats: the outcome
// word, the palette in `palette`.
u32 pose(const PoseTask& task, const PoseJob& job) {
    store_used = 0;
    keys_used = 0;
    const u32 moby = task.moby;
    const u32 cls = at<u32>(moby + 0x24);
    if (!inside(cls, 0x48)) {
        return pose_outcome(kPoseEmpty, 0);
    }
    const u32 joints = at<u8>(cls + 0x08);
    const u32 skeleton_at = at<u32>(cls + 0x14);
    const u32 common_trans = at<u32>(cls + 0x18);
    if (joints == 0 || joints > kMaxJoints || !inside(skeleton_at, 0x40 * joints)
        || !inside(common_trans, 0x10 * joints)) {
        return pose_outcome(kPoseEmpty, 0);
    }

    const u32 fields = moby + job.anim_fields;
    const int frame_a = at<u8>(fields);
    const int frame_b = at<u8>(fields + 1);
    const int seq_a = at<u8>(fields + 2);
    const int seq_b = at<u8>(fields + 3);
    float t = at<float>(fields + 4);
    const bool given = (task.flags & kTaskKeysGiven) != 0;
    bool refused = false;
    const core::Key* a = key_at(given ? task.key_a : at<u32>(fields + 0x18), joints, refused);
    const core::Key* b = key_at(given ? task.key_b : at<u32>(fields + 0x1C), joints, refused);
    if (refused) {
        return pose_outcome(kPoseElsewhere, 0);
    }
    bool plain = given ? (task.flags & kTaskPlain) != 0 : seq_a == seq_b && frame_b == frame_a + 1;
    if (given) {
        t = task.t;
    }
    if (!a && b) {
        // Key A missing (a snapshot the port has not written): the target key alone.
        a = b;
        b = nullptr;
        t = 0.0f;
    } else if (a && !b) {
        t = 0.0f;
    }
    if (!a) {
        return pose_outcome(kPoseEmpty, 0);
    }
    if (!(t > 0.0f && t <= 1.0f)) {
        t = 0.0f;
    }

    // The class: inverse bind matrices, rest translations and parent words.
    skeleton = static_cast<core::Matrix*>(take(sizeof(core::Matrix) * joints));
    rest = static_cast<core::F3*>(take(sizeof(core::F3) * joints));
    parent_word = static_cast<u32*>(take(4 * joints));
    Stretch bind;
    Stretch rests;
    const u32 skeleton_offset = ram_address(skeleton_at);
    const u32 rest_offset = ram_address(common_trans);
    // Tables of numbers at places that are not multiples of 4 (not a class the game made): the
    // PPU's, which reads a number anywhere.
    if (((skeleton_offset | rest_offset) & 3) != 0) {
        return pose_outcome(kPoseElsewhere, 0);
    }
    if (skeleton == nullptr || rest == nullptr || parent_word == nullptr
        || !bind.bring(skeleton_offset, 0x40 * joints) || !rests.bring(rest_offset, 0x10 * joints)) {
        return pose_outcome(kPoseElsewhere, 0);
    }
    for (u32 j = 0; j < joints; ++j) {
        for (u32 r = 0; r < 4; ++r) {
            for (u32 k = 0; k < 4; ++k) {
                skeleton[j][r][k] = bind.number<float>(skeleton_offset + 0x40 * j + 0x10 * r + 4 * k);
            }
        }
        const u32 record = rest_offset + 0x10 * j;
        for (u32 k = 0; k < 3; ++k) {
            rest[j][k] = rests.number<float>(record + 4 * k);
        }
        parent_word[j] = rests.number<u32>(record + 0xC);
    }

    // The joint-modifier list (moby +0x64, each node's next at +8), head first.
    u32 mod_count = 0;
    for (u32 node = at<u32>(fields + 0x14); inside(node, 0x40) && mod_count < kModifiers;
         node = at<u32>(node + 8)) {
        const u32 record = at<u32>(node + 4);
        if (record < 0x70000000u || ((record - 0x70000000u) & 0x3F) != 0) {
            continue;
        }
        core::Modifier& m = modifiers[mod_count++];
        m.joint = static_cast<u8>((record - 0x70000000u) / 0x40);
        m.mode = at<u8>(node + 3);
        m.weight = at<float>(node + 0xC);
        for (u32 k = 0; k < 4; ++k) {
            m.quat[k] = at<float>(node + 0x10 + 4 * k);
        }
        for (u32 k = 0; k < 3; ++k) {
            m.scale[k] = at<float>(node + 0x20 + 4 * k);
            m.trans[k] = at<float>(node + 0x30 + 4 * k);
        }
    }
    // The pose layers (moby +0x60, each node's next at +0x1C).
    u32 layer_count = 0;
    for (u32 node = at<u32>(fields + 0x10); inside(node, 0x40) && layer_count < kLayers;
         node = at<u32>(node + 0x1C)) {
        const u32 count = at<u16>(node + 2);
        const u32 list = at<u32>(node + 0x0C);
        if (count == 0 || count > kMaxJoints || !inside(list, count)) {
            continue;
        }
        core::Layer& l = layers[layer_count];
        l = core::Layer{};
        const u32 list_offset = ram_address(list);
        for (u32 i = 0; i < count; ++i) {
            const u32 at_byte = list_offset + i;
            layer_joints[layer_count][i] = line(at_byte)[(at_byte & 127) ^ 15];
        }
        l.joints = layer_joints[layer_count];
        l.joint_count = count;
        l.weight = at<float>(node + 0x08);
        l.t = at<float>(node + 0x24);
        if (!(l.t > 0.0f && l.t <= 1.0f)) {
            l.t = 0.0f;
        }
        l.plain = at<u8>(node + 0x22) == at<u8>(node + 0x23)
                  && int{at<u8>(node + 0x21)} == int{at<u8>(node + 0x20)} + 1;
        // A layer whose keys are not both there gives its keys back.
        const u32 keys_before = keys_used;
        const core::Key* ka = key_at(at<u32>(node + 0x38), joints, refused);
        const core::Key* kb = l.t != 0.0f ? key_at(at<u32>(node + 0x3C), joints, refused) : nullptr;
        if (refused) {
            return pose_outcome(kPoseElsewhere, 0);
        }
        if (!ka || (l.t != 0.0f && !kb)) {
            keys_used = keys_before;
            continue;
        }
        l.a = ka;
        l.b = kb;
        ++layer_count;
    }

    core::Class c;
    c.joints = joints;
    c.skeleton = skeleton;
    c.rest = rest;
    c.parent_word = parent_word;
    switch (core::evaluate(c, a, b, t, plain, modifiers, mod_count, layers, layer_count, workspace,
                           palette)) {
    case core::Result::Posed:
        return pose_outcome(kPosePosed, joints < kMaxJoints ? joints : kMaxJoints);
    case core::Result::Identity:
        return pose_outcome(kPoseIdentity, joints);
    case core::Result::Elsewhere:
        break;
    }
    return pose_outcome(kPoseElsewhere, 0);
}

// ---- The shrubs' walk ----

namespace shrub_core = openrac::game::rac1::shrub_core;

template <typename T>
T number(u32 address) {
    return at<T>(address);
}

// Game memory as the walk reads it: a number at a time, through the lines.
struct Memory {
    template <typename T>
    T at(u32 address) const {
        return number<T>(address);
    }

    void instance(u32 first, u32 n, shrub_core::Instance& inst) const {
        const u32 address = first + 0x20 * n;
        for (u32 i = 0; i < 4; ++i) {
            inst.sphere[i] = number<float>(address + 4 * i);
        }
        inst.distance_bits = number<u32>(address + 0x10);
        inst.fade_distance = number<u8>(address + 0x17);
        inst.index = number<u16>(address + 0x18);
    }
};

// Out to main memory (Records has a put of its own).
void send(const void* from, u32 address, u32 bytes) {
    put(from, address, bytes);
}

constexpr u32 kRecordBatch = 32;
alignas(128) ShrubRecord record_batch[kRecordBatch];

// The records, a batch at a time, to the job's room.
struct Records {
    u32 to = 0;
    u32 room = 0;
    u32 written = 0;
    u32 batched = 0;
    bool overflow = false;

    void begin(s32) {}

    void put(u32 index, u32 flags, u8 mesh, u8 billboard, const float* matrix) {
        if (written + batched == room) {
            overflow = true;
            return;
        }
        ShrubRecord& r = record_batch[batched++];
        r.index = static_cast<u16>(index);
        r.flags = static_cast<u8>(flags);
        r.mesh = mesh;
        r.billboard = billboard;
        if (matrix) {
            std::memcpy(r.billboard_matrix, matrix, sizeof r.billboard_matrix);
        }
        if (batched == kRecordBatch) {
            flush();
        }
    }

    void flush() {
        if (batched != 0) {
            send(record_batch, to + written * sizeof(ShrubRecord), batched * sizeof(ShrubRecord));
            written += batched;
            batched = 0;
        }
    }
};

// ---- A palette blend ----

// The blend's sums are the game thread's: its floats round toward zero (the EE's way,
// runtime/include/openrac/ee.h; not under OPENRAC_ROUND_NEAREST), as the SPU's single floats
// always do.

alignas(128) u8 blend_a[kBlendTexels + 16];
alignas(128) u8 blend_b[kBlendTexels + 16];
alignas(128) u8 blend_colours[256 * 4 + 16];
alignas(128) u8 blend_texels[kBlendTexels * 4];
vec_float4 blend_kept[256];
vec_float4 blend_taken[256];

// `count` bytes of game memory from game address `from`, in the console's order, to `to` (room
// for them rounded up to 16 bytes). Each of the staging's quadwords holds 16 bytes back to front;
// one shuffle of two neighbours turns them round and lines them up with `to`.
bool bring_bytes(u8* to, u32 from, u32 count, u8* staging) {
    from = ram_address(from);
    if (from + count > g_ram_size) {
        return false;
    }
    const u32 start = from & ~15u;
    const u32 end = (from + count + 15) & ~15u;
    get(staging, g_ram + start, end - start);
    const u32 offset = from - start;
    alignas(16) u8 order[16];
    for (u32 i = 0; i < 16; ++i) {
        const u32 at = offset + i;
        order[i] = static_cast<u8>(at < 16 ? 15 - at : 47 - at);
    }
    const vec_uchar16 pattern = *reinterpret_cast<const vec_uchar16*>(order);
    const vec_uchar16* in = reinterpret_cast<const vec_uchar16*>(staging);
    vec_uchar16* out = reinterpret_cast<vec_uchar16*>(to);
    for (u32 q = 0; q < (count + 15) / 16; ++q) {
        out[q] = spu_shuffle(in[q], in[q + 1], pattern);
    }
    return true;
}

// One texel's four sums, each truncated to an integer whose low byte is the channel.
inline vec_uchar16 blend_texel(u32 a, u32 b) {
    return reinterpret_cast<vec_uchar16>(spu_convts(spu_add(blend_kept[a], blend_taken[b]), 0));
}

// The texels, the console's bytes, to the job's room; false when a table lies outside memory.
bool blend(const BlendJob& job) {
    g_ram = job.ram;
    g_ram_size = job.ram_size;
    const u32 count = job.count <= kBlendTexels ? job.count : kBlendTexels;
    // Each table comes in through the texels' room, before any texel is written there.
    if (!bring_bytes(blend_a, job.indices_a, count, blend_texels)
        || !bring_bytes(blend_b, job.indices_b, count, blend_texels)
        || !bring_bytes(blend_colours, job.palette, 256 * 4, blend_texels)) {
        return false;
    }
    float t;
    std::memcpy(&t, &job.t_bits, sizeof t);
    const vec_float4 taken = spu_splats(t);
    const vec_float4 kept = spu_splats(1.0f - t);
    // A palette entry's four bytes, each to the low byte of a word.
    static const vec_uchar16 entry[4] = {
        {0x80, 0x80, 0x80, 0, 0x80, 0x80, 0x80, 1, 0x80, 0x80, 0x80, 2, 0x80, 0x80, 0x80, 3},
        {0x80, 0x80, 0x80, 4, 0x80, 0x80, 0x80, 5, 0x80, 0x80, 0x80, 6, 0x80, 0x80, 0x80, 7},
        {0x80, 0x80, 0x80, 8, 0x80, 0x80, 0x80, 9, 0x80, 0x80, 0x80, 10, 0x80, 0x80, 0x80, 11},
        {0x80, 0x80, 0x80, 12, 0x80, 0x80, 0x80, 13, 0x80, 0x80, 0x80, 14, 0x80, 0x80, 0x80, 15},
    };
    const vec_uchar16* colours = reinterpret_cast<const vec_uchar16*>(blend_colours);
    for (u32 i = 0; i < 256; ++i) {
        const vec_uint4 bytes = reinterpret_cast<vec_uint4>(spu_shuffle(colours[i / 4], colours[i / 4], entry[i % 4]));
        const vec_float4 value = spu_convtf(bytes, 0);
        blend_kept[i] = spu_mul(value, kept);
        blend_taken[i] = spu_mul(value, taken);
    }
    // Four texels' low bytes into one quadword, two at a time.
    const vec_uchar16 low_half = {3, 7, 11, 15, 19, 23, 27, 31, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    const vec_uchar16 high_half = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 3, 7, 11, 15, 19, 23, 27, 31};
    const vec_uchar16* indices_a = reinterpret_cast<const vec_uchar16*>(blend_a);
    const vec_uchar16* indices_b = reinterpret_cast<const vec_uchar16*>(blend_b);
    vec_uchar16* texels = reinterpret_cast<vec_uchar16*>(blend_texels);
    // Sixteen texels a turn; the tables' rooms are rounded up to 16, so the last turn's extra
    // texels read bytes past the job, and are not sent.
    for (u32 q = 0; q < (count + 15) / 16; ++q) {
        const vec_uchar16 a = indices_a[q];
        const vec_uchar16 b = indices_b[q];
        for (u32 group = 0; group < 4; ++group) {
            const u32 k = group * 4;
            const vec_uchar16 t0 = blend_texel(spu_extract(a, k), spu_extract(b, k));
            const vec_uchar16 t1 = blend_texel(spu_extract(a, k + 1), spu_extract(b, k + 1));
            const vec_uchar16 t2 = blend_texel(spu_extract(a, k + 2), spu_extract(b, k + 2));
            const vec_uchar16 t3 = blend_texel(spu_extract(a, k + 3), spu_extract(b, k + 3));
            texels[q * 4 + group] = spu_or(spu_shuffle(t0, t1, low_half), spu_shuffle(t2, t3, high_half));
        }
    }
    put(blend_texels, job.texels, ((count * 4 + 15) & ~15u));
    return true;
}

u32 walk_shrubs(const ShrubJob& job) {
    g_ram = job.ram;
    g_ram_size = job.ram_size;
    forget_lines();
    const shrub_core::View view = shrub_core::view_of(job.view);
    Records records;
    records.to = job.records;
    records.room = job.room;
    const s32 count = shrub_core::walk(Memory{}, job.moby_end, job.class_table, view, records);
    records.flush();
    if (count < 0) {
        return kShrubsUnusable;
    }
    return records.overflow ? kShrubsOverflow : records.written;
}

}  // namespace

int main(std::uint64_t queue_at, std::uint64_t, std::uint64_t, std::uint64_t) {
    u32 poses_done = 0;
    u32 shrubs_done = 0;
    // The decrementer counts the time base down: the time at work is what it lost over the jobs.
    spu_writech(SPU_WrDec, 0xFFFFFFFFu);
    u32 poses_time = 0;
    u32 shrubs_time = 0;
    u32 shrub_records = 0;
    u32 blends_done = 0;
    u32 blends_time = 0;
    u32 blend_written = 0;
    for (;;) {
        get(&queue, static_cast<u32>(queue_at), sizeof queue);
        if (queue.quit != 0) {
            spu_thread_exit(0);
        }
        const u32 began = spu_readch(SPU_RdDec);
        if (shrubs_done != queue.shrubs_queued) {
            shrub_records = walk_shrubs(queue.shrubs);
            shrubs_time += began - spu_readch(SPU_RdDec);
            shrubs_done = queue.shrubs_queued;
        } else if (blends_done != queue.blends_queued) {
            blend_written = blend(queue.blend) ? 1 : 0;
            blends_time += began - spu_readch(SPU_RdDec);
            blends_done = queue.blends_queued;
        } else if (poses_done != queue.poses_queued) {
            const PoseJob& job = queue.poses;
            g_ram = job.ram;
            g_ram_size = job.ram_size;
            forget_lines();
            const u32 count = job.count <= kPoseTasks ? job.count : 0;
            for (u32 first = 0; first < count; first += kBatch) {
                const u32 batch = count - first < kBatch ? count - first : kBatch;
                get(tasks, job.tasks + first * sizeof(PoseTask), batch * sizeof(PoseTask));
                for (u32 i = 0; i < batch; ++i) {
                    const PoseTask& task = tasks[i];
                    u32 outcome = pose(task, job);
                    if (outcome_kind(outcome) == kPosePosed) {
                        u32 written = outcome_matrices(outcome);
                        if (written > task.joints) {
                            written = task.joints;
                        }
                        if (written != 0) {
                            put(palette, task.room, written * sizeof(core::Matrix));
                        }
                    }
                    outcomes[first + i] = outcome;
                }
            }
            if (count != 0) {
                put(outcomes, job.outcomes, ((count + 3) & ~3u) * 4);
            }
            poses_time += began - spu_readch(SPU_RdDec);
            poses_done = queue.poses_queued;
        } else {
            continue;
        }
        done[kPosesDone] = poses_done;
        done[kPosesTime] = poses_time;
        done[kShrubsDone] = shrubs_done;
        done[kShrubsTime] = shrubs_time;
        done[kShrubRecords] = shrub_records;
        done[kBlendsDone] = blends_done;
        done[kBlendsTime] = blends_time;
        done[kBlendWritten] = blend_written;
        put(done, queue.done, sizeof done);
    }
    return 0;
}
