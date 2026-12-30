// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/moby_pose.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "common/guest_memory.h"

namespace openrac::scene {

namespace rac1 = assets::rac1;

namespace {

// More joints than the scratchpad holds (0x6f) is not a class.
constexpr std::size_t kMaxJoints = 0x70;

// set_extra_joint_modifiers: the moby and its modifiers.
std::mutex g_extra_lock;
std::uint32_t g_extra_moby = 0;
std::vector<rac1::JointModifier> g_extra_mods;

std::uint32_t ram_address(std::uint32_t address, std::size_t size) {
    constexpr std::uint32_t uncached = 0x20000000u;
    constexpr std::uint32_t uncached_accel = 0x30000000u;
    if (address < size) {
        return address;
    }
    if (address >= uncached && address - uncached < size) {
        return address - uncached;
    }
    if (address >= uncached_accel && address - uncached_accel < size) {
        return address - uncached_accel;
    }
    return address & 0x01FFFFFFu;
}

// The game's memory a pose read, as whole 16-byte rows (whatever the memory's layout, a row's bytes
// lie together: common/guest_memory.h), for moby_pose_matrices_kept. Rows past the memory's end
// are left out: nothing was read there.
struct ReadRows {
    std::uint32_t first = 0;
    std::uint32_t end = 0;
};

// The rows the pose being worked out on this thread has read, while one is being kept.
thread_local std::vector<ReadRows>* t_reads = nullptr;

void note_read(std::span<const std::uint8_t> ram, std::uint32_t address, std::size_t bytes) {
    if (t_reads == nullptr) {
        return;
    }
    const std::uint64_t first = ram_address(address, ram.size()) & ~std::uint64_t{15};
    const std::uint64_t last = first + (address & 15u) + bytes;
    const std::uint64_t end = std::min<std::uint64_t>(ram.size(), (last + 15) & ~std::uint64_t{15});
    if (first < end) {
        t_reads->push_back({static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(end)});
    }
}

template <typename T>
T at(std::span<const std::uint8_t> ram, std::uint32_t address) {
    T value{};
    address = ram_address(address, ram.size());
    if (address + sizeof(T) <= ram.size()) {
        value = guest_memory::read<T>(ram, address);
    }
    return value;
}

bool inside(std::span<const std::uint8_t> ram, std::uint32_t address, std::size_t bytes) {
    address = ram_address(address, ram.size());
    return address != 0 && address + bytes <= ram.size();
}

// What a pose is read into, kept from one pose to the next: the keys' frames and the bytes they
// are parsed from keep their memory, so a pose takes none. A hundred mobys a tick at two keys of
// four vectors each were some 800 allocations, a quarter of a pose's time on the PS3.
struct PoseScratch {
    // The moby's two keys, then two for each of its pose layers.
    std::array<rac1::MobyFrame, 14> frames;
    std::size_t used = 0;
    std::vector<std::uint8_t> bytes;
};

std::mutex g_scratch_lock;
std::vector<std::unique_ptr<PoseScratch>> g_scratch;

// A scratch of this call's own, given back at its end.
class ScratchHold {
public:
    ScratchHold() {
        const std::lock_guard<std::mutex> lock(g_scratch_lock);
        if (!g_scratch.empty()) {
            m_scratch = std::move(g_scratch.back());
            g_scratch.pop_back();
        }
        if (!m_scratch) {
            m_scratch = std::make_unique<PoseScratch>();
        }
        m_scratch->used = 0;
    }

    ~ScratchHold() {
        const std::lock_guard<std::mutex> lock(g_scratch_lock);
        g_scratch.push_back(std::move(m_scratch));
    }

    ScratchHold(const ScratchHold&) = delete;
    ScratchHold& operator=(const ScratchHold&) = delete;

    PoseScratch& operator*() { return *m_scratch; }

    PoseScratch* operator->() { return m_scratch.get(); }

private:
    std::unique_ptr<PoseScratch> m_scratch;
};

// A key where the moby points, in one of `scratch`'s frames; null when there is no pointer, what
// is there is not a frame (a blend's snapshot slot the port never filled is all zero: no
// quaternions) or the frames are all taken.
const rac1::MobyFrame* key_at(
    std::span<const std::uint8_t> ram,
    std::uint32_t address,
    std::size_t joints,
    PoseScratch& scratch
) {
    if (!inside(ram, address, 0x10) || scratch.used == scratch.frames.size()) {
        return nullptr;
    }
    // The header's quaternion bytes (+8) tell a frame from what is not one before any of it is
    // copied.
    const std::uint32_t frame = ram_address(address, ram.size());
    note_read(ram, frame, 0x10);
    const auto quat_bytes = guest_memory::read<std::uint16_t>(ram, frame + 8);
    if (quat_bytes == 0 || quat_bytes > 8 * kMaxJoints || joints == 0) {
        return nullptr;
    }
    // The parser reads the console's bytes in a row: the header and the payload its quadword
    // count (+6) gives are copied out for it, some hundreds of bytes for a class's joints; a frame
    // that runs past the memory's end is cut there, which the parser refuses.
    const std::size_t bytes = std::min<std::size_t>(
        0x10 + 16 * std::size_t{guest_memory::read<std::uint16_t>(ram, frame + 6)},
        ram.size() - frame
    );
    note_read(ram, frame, bytes);
    scratch.bytes.resize(bytes);
    guest_memory::read_bytes(scratch.bytes.data(), ram, frame, bytes);
    rac1::MobyFrame& into = scratch.frames[scratch.used];
    try {
        rac1::parse_frame(assets::ByteView(scratch.bytes.data(), bytes), 0, into);
    } catch (const assets::AssetError&) {
        return nullptr;
    }
    ++scratch.used;
    return &into;
}

// A class as a pose reads it, with its inverse bind matrices (`bound`) and without (`plain`,
// for the pose matrices), and the bytes of the game's memory it was read from: its skeleton's,
// then its rest translations'.
struct KeptClass {
    std::uint32_t address = 0;
    std::size_t joints = 0;
    std::uint32_t skeleton = 0;
    std::uint32_t common_trans = 0;
    std::vector<std::uint8_t> bytes;
    rac1::MobyAnimClass bound;
    rac1::MobyAnimClass plain;
};

// The classes read, by address. A class's skeleton and rest translations are nearly always what
// they were at the pose before, and reading their numbers again was 6 of a pose's 33 microseconds
// on the PS3: a kept class is used while the memory's bytes are the ones it was read from (some
// class's do change in play: kept by the level alone, a recorded Kerwan run left its path).
// Only where a pose is worked out in the host's floats, whose poses run one at a time.
std::mutex g_classes_lock;
std::vector<std::unique_ptr<KeptClass>> g_classes;
constexpr std::size_t kClassesKept = 512;

// Whether a pose is evaluated in the host's floats (evaluate_keys_host).
#if defined(__lv2ppu__)
constexpr bool kHostFloats = true;
#else
constexpr bool kHostFloats = false;
#endif

// Where a moby's animation fields start (set_moby_anim_fields).
std::uint32_t g_anim_fields = 0x50;
// Whether the pose layers keep records (set_moby_layer_records).
bool g_layer_records = false;

}  // namespace

namespace {

std::vector<rac1::JointMatrix> evaluate_moby(
    std::span<const std::uint8_t> ram, std::uint32_t moby, bool bind, const AnimKeys* keys
);

}  // namespace

void set_moby_anim_fields(std::uint32_t first) {
    g_anim_fields = first;
}

void set_moby_layer_records(bool records) {
    g_layer_records = records;
}

std::uint32_t moby_anim_fields() {
    return g_anim_fields;
}

bool moby_layer_records() {
    return g_layer_records;
}

std::vector<rac1::JointMatrix> moby_palette(std::span<const std::uint8_t> ram, std::uint32_t moby) {
    return evaluate_moby(ram, moby, true, nullptr);
}

std::vector<rac1::JointMatrix> moby_palette(
    std::span<const std::uint8_t> ram, std::uint32_t moby, const AnimKeys& keys
) {
    return evaluate_moby(ram, moby, true, &keys);
}

std::vector<rac1::JointMatrix> moby_pose_matrices(std::span<const std::uint8_t> ram, std::uint32_t moby) {
    return evaluate_moby(ram, moby, false, nullptr);
}

std::vector<rac1::JointMatrix> moby_pose_matrices(
    std::span<const std::uint8_t> ram, std::uint32_t moby, const AnimKeys& keys
) {
    return evaluate_moby(ram, moby, false, &keys);
}

namespace {

// A pose kept by moby_pose_matrices_kept: the moby, the rows it was worked out from and their
// bytes then, and the matrices.
struct KeptPose {
    std::uint32_t moby = 0;
    std::vector<ReadRows> reads;
    std::vector<std::uint8_t> bytes;
    std::vector<rac1::JointMatrix> pose;
};

std::mutex g_kept_lock;
std::array<KeptPose, 16> g_kept;
std::size_t g_kept_next = 0;

bool rows_as_kept(std::span<const std::uint8_t> ram, const KeptPose& kept) {
    std::size_t at_byte = 0;
    for (const ReadRows& r : kept.reads) {
        const std::size_t size = r.end - r.first;
        if (std::memcmp(ram.data() + r.first, kept.bytes.data() + at_byte, size) != 0) {
            return false;
        }
        at_byte += size;
    }
    return true;
}

}  // namespace

std::vector<rac1::JointMatrix> moby_pose_matrices_kept(
    std::span<const std::uint8_t> ram, std::uint32_t moby
) {
    {
        const std::lock_guard<std::mutex> lock(g_extra_lock);
        if (g_extra_moby != 0 && g_extra_moby == moby) {
            return moby_pose_matrices(ram, moby);
        }
    }
    const std::lock_guard<std::mutex> lock(g_kept_lock);
    KeptPose* slot = nullptr;
    for (KeptPose& k : g_kept) {
        if (k.moby == moby && !k.pose.empty()) {
            if (rows_as_kept(ram, k)) {
                return k.pose;
            }
            slot = &k;
            break;
        }
    }
    if (slot == nullptr) {
        slot = &g_kept[g_kept_next];
        g_kept_next = (g_kept_next + 1) % g_kept.size();
    }
    slot->moby = moby;
    slot->reads.clear();
    t_reads = &slot->reads;
    slot->pose = evaluate_moby(ram, moby, false, nullptr);
    t_reads = nullptr;
    slot->bytes.clear();
    for (const ReadRows& r : slot->reads) {
        slot->bytes.insert(slot->bytes.end(), ram.data() + r.first, ram.data() + r.end);
    }
    return slot->pose;
}

std::optional<KeyGap> key_gap(
    std::span<const std::uint8_t> ram, std::uint32_t cls, std::uint32_t a, std::uint32_t b
) {
    if (!inside(ram, cls, 0x48)) {
        return std::nullopt;
    }
    const std::size_t joints = at<std::uint8_t>(ram, cls + 0x08);
    if (joints == 0 || joints > kMaxJoints) {
        return std::nullopt;
    }
    ScratchHold scratch;
    const rac1::MobyFrame* ka = key_at(ram, a, joints, *scratch);
    const rac1::MobyFrame* kb = key_at(ram, b, joints, *scratch);
    if (!ka || !kb) {
        return std::nullopt;
    }
    KeyGap gap;
    for (std::size_t j = 0; j < joints; ++j) {
        const auto qa = ka->quat_at(j);
        const auto qb = kb->quat_at(j);
        double dot = 0.0, na = 0.0, nb = 0.0;
        for (std::size_t k = 0; k < 4; ++k) {
            dot += double(qa[k]) * qb[k];
            na += double(qa[k]) * qa[k];
            nb += double(qb[k]) * qb[k];
        }
        if (na == 0.0 || nb == 0.0) {
            if (na != nb) {
                gap.turn = std::numeric_limits<float>::infinity();
            }
            continue;
        }
        // q and -q are one turn.
        const double cos_half = std::min(1.0, std::abs(dot) / std::sqrt(na * nb));
        gap.turn = std::max(gap.turn, static_cast<float>(2.0 * std::acos(cos_half)));
    }
    // A joint's translation in a frame: its record's, else its rest translation (common_trans),
    // as the evaluator sets it.
    const auto common_trans = at<std::uint32_t>(ram, cls + 0x18);
    if (!inside(ram, common_trans, 0x10 * joints)) {
        return std::nullopt;
    }
    std::vector<std::array<float, 3>> ta(joints), tb(joints);
    std::vector<bool> moved(joints, false);
    for (std::size_t j = 0; j < joints; ++j) {
        for (std::size_t k = 0; k < 3; ++k) {
            ta[j][k] = tb[j][k] =
                at<float>(ram, common_trans + static_cast<std::uint32_t>(0x10 * j + 4 * k));
        }
    }
    const auto apply = [&](const rac1::MobyFrame& f, std::vector<std::array<float, 3>>& out) {
        for (const rac1::MobyTransRecord& r : f.trans) {
            const auto j = static_cast<std::int8_t>(r.joint);
            if (j >= 0 && static_cast<std::size_t>(j) < joints) {
                for (std::size_t k = 0; k < 3; ++k) {
                    out[j][k] = static_cast<float>(r.trans[k]);
                }
                moved[j] = true;
            }
        }
    };
    apply(*ka, ta);
    apply(*kb, tb);
    for (std::size_t j = 0; j < joints; ++j) {
        for (std::size_t k = 0; moved[j] && k < 3; ++k) {
            gap.move = std::max(gap.move, std::fabs(ta[j][k] - tb[j][k]));
        }
    }
    return gap;
}

namespace {

std::vector<rac1::JointMatrix> evaluate_moby(
    std::span<const std::uint8_t> ram, std::uint32_t moby, bool bind, const AnimKeys* keys
) {
    note_read(ram, moby + 0x24, 4);
    const auto cls = at<std::uint32_t>(ram, moby + 0x24);
    if (!inside(ram, cls, 0x48)) {
        return {};
    }
    note_read(ram, cls, 0x20);
    const std::size_t joints = at<std::uint8_t>(ram, cls + 0x08);
    const auto skeleton = at<std::uint32_t>(ram, cls + 0x14);
    const auto common_trans = at<std::uint32_t>(ram, cls + 0x18);
    if (joints == 0 || joints > kMaxJoints || !inside(ram, skeleton, 0x40 * joints)
        || !inside(ram, common_trans, 0x10 * joints)) {
        return {};
    }

    // The keys and the blend (moby +0x50..+0x6c, as Ratchet & Clank keeps them).
    const std::uint32_t fields = moby + g_anim_fields;
    note_read(ram, fields, 0x20);
    note_read(ram, common_trans, 0x10 * joints);
    if (bind) {
        note_read(ram, skeleton, 0x40 * joints);
    }
    const auto frame_a = at<std::uint8_t>(ram, fields);
    const auto frame_b = at<std::uint8_t>(ram, fields + 1);
    const auto seq_a = at<std::uint8_t>(ram, fields + 2);
    const auto seq_b = at<std::uint8_t>(ram, fields + 3);
    float t = at<float>(ram, fields + 4);
    ScratchHold scratch;
    const rac1::MobyFrame* a =
        key_at(ram, keys ? keys->a : at<std::uint32_t>(ram, fields + 0x18), joints, *scratch);
    const rac1::MobyFrame* b =
        key_at(ram, keys ? keys->b : at<std::uint32_t>(ram, fields + 0x1C), joints, *scratch);
    bool plain = keys ? keys->plain : seq_a == seq_b && frame_b == frame_a + 1;
    if (keys) {
        t = keys->t;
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
        return {};
    }
    if (!(t > 0.0f && t <= 1.0f)) {
        t = 0.0f;
    }

    // The class as MobyAnimEval reads it: the inverse bind matrices, the rest translations and
    // the parent words (0x70000000 + 0x40 * parent, the scratchpad record of the parent).
    const auto read_class = [&](rac1::MobyAnimClass& anim, bool with_bind) {
        anim.joint_count = joints;
        anim.skeleton.resize(joints);
        anim.rest.resize(joints);
        anim.parent_word.resize(joints);
        // Both tables lie whole in memory (checked above): read in runs, not a number at a time.
        const std::uint32_t skeleton_at = ram_address(skeleton, ram.size());
        const std::uint32_t rest_at = ram_address(common_trans, ram.size());
        for (std::size_t j = 0; j < joints; ++j) {
            if (with_bind) {
                for (std::size_t r = 0; r < 4; ++r) {
                    guest_memory::read_numbers(
                        anim.skeleton[j][r].data(), ram, skeleton_at + 0x40 * j + 0x10 * r, 4
                    );
                }
            } else {
                anim.skeleton[j] = rac1::kIdentityJoint;
            }
            const std::size_t rec = rest_at + 0x10 * j;
            guest_memory::read_numbers(anim.rest[j].data(), ram, rec, 3);
            anim.parent_word[j] = guest_memory::read<std::uint32_t>(ram, rec + 0xC);
        }
    };
    rac1::MobyAnimClass read_now;
    const rac1::MobyAnimClass* class_read = nullptr;
    const std::uint32_t skeleton_bytes_at = ram_address(skeleton, ram.size());
    const std::uint32_t rest_bytes_at = ram_address(common_trans, ram.size());
    // Tables at multiples of 16 lie in the memory as runs of whole rows, whatever the memory's
    // layout (common/guest_memory.h): their bytes can be compared as they lie.
    if (kHostFloats && skeleton_bytes_at % 16 == 0 && rest_bytes_at % 16 == 0) {
        const std::lock_guard<std::mutex> lock(g_classes_lock);
        const std::uint8_t* skeleton_bytes = ram.data() + skeleton_bytes_at;
        const std::uint8_t* rest_bytes = ram.data() + rest_bytes_at;
        const std::size_t skeleton_size = 0x40 * joints;
        const std::size_t rest_size = 0x10 * joints;
        const auto kept = std::find_if(g_classes.begin(), g_classes.end(), [&](const auto& k) {
            return k->address == cls;
        });
        KeptClass* found = kept != g_classes.end() ? kept->get() : nullptr;
        if (found == nullptr) {
            if (g_classes.size() == kClassesKept) {
                g_classes.clear();
            }
            found = g_classes.emplace_back(std::make_unique<KeptClass>()).get();
            found->address = cls;
        }
        if (found->joints != joints || found->skeleton != skeleton
            || found->common_trans != common_trans
            || std::memcmp(found->bytes.data(), skeleton_bytes, skeleton_size) != 0
            || std::memcmp(found->bytes.data() + skeleton_size, rest_bytes, rest_size) != 0) {
            found->joints = joints;
            found->skeleton = skeleton;
            found->common_trans = common_trans;
            found->bytes.assign(skeleton_bytes, skeleton_bytes + skeleton_size);
            found->bytes.insert(found->bytes.end(), rest_bytes, rest_bytes + rest_size);
            read_class(found->bound, true);
            found->plain = found->bound;
            std::fill(
                found->plain.skeleton.begin(), found->plain.skeleton.end(), rac1::kIdentityJoint
            );
        }
        class_read = bind ? &found->bound : &found->plain;
    }
    if (class_read == nullptr) {
        read_class(read_now, bind);
        class_read = &read_now;
    }
    const rac1::MobyAnimClass& anim = *class_read;
    // The joint-modifier list (moby +0x64, each node's next at +8): what spins a vendor's
    // hologram and its logo's text, turns an NPC's head. Its order is the game's, head first.
    std::vector<rac1::JointModifier> mods;
    for (std::uint32_t node = at<std::uint32_t>(ram, fields + 0x14);
         inside(ram, node, 0x40) && mods.size() < 32;
         node = at<std::uint32_t>(ram, node + 8)) {
        note_read(ram, node, 0x40);
        const std::uint32_t record = at<std::uint32_t>(ram, node + 4);
        if (record < 0x70000000u || ((record - 0x70000000u) & 0x3F) != 0) {
            continue;
        }
        rac1::JointModifier m;
        m.joint = static_cast<std::uint8_t>((record - 0x70000000u) / 0x40);
        m.mode = at<std::uint8_t>(ram, node + 3);
        m.weight = at<float>(ram, node + 0xC);
        for (std::size_t k = 0; k < 4; ++k) {
            m.quat[k] = at<float>(ram, node + 0x10 + static_cast<std::uint32_t>(4 * k));
        }
        for (std::size_t k = 0; k < 3; ++k) {
            m.scale[k] = at<float>(ram, node + 0x20 + static_cast<std::uint32_t>(4 * k));
            m.trans[k] = at<float>(ram, node + 0x30 + static_cast<std::uint32_t>(4 * k));
        }
        mods.push_back(m);
    }
    // The pose layers (moby +0x60, each node's next at +0x1C, PAL func_L00_00250060 links them in
    // front): Ratchet's weapon arm, its keys at +0x38 / +0x3C ready in his joint layout. Without them
    // his arms kept the unarmed idle and a gun hung from his lowered hand.
    std::vector<rac1::PoseLayer> layers;
    for (std::uint32_t node = at<std::uint32_t>(ram, fields + 0x10);
         inside(ram, node, 0x40) && layers.size() < 6;
         node = at<std::uint32_t>(ram, node + 0x1C)) {
        note_read(ram, node, 0x40);
        const auto count = at<std::uint16_t>(ram, node + 2);
        const auto list = at<std::uint32_t>(ram, node + 0x0C);
        if (count == 0 || count > kMaxJoints || !inside(ram, list, count)) {
            continue;
        }
        note_read(ram, list, count);
        rac1::PoseLayer l;
        l.joints.resize(count);
        guest_memory::read_bytes(l.joints.data(), ram, ram_address(list, ram.size()), count);
        l.weight = at<float>(ram, node + 0x08);
        if (g_layer_records) {
            const auto buffer = at<std::uint32_t>(ram, node + 0x10);
            if (!inside(ram, buffer, 0x30u * count)) {
                continue;
            }
            note_read(ram, buffer, 0x30u * count);
            l.records.resize(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                rac1::PoseRecord& r = l.records[i];
                const std::uint32_t record = buffer + 0x30 * i;
                for (std::uint32_t k = 0; k < 4; ++k) {
                    r.quat[k] = at<std::uint32_t>(ram, record + 4 * k);
                    r.scale[k] = at<std::uint32_t>(ram, record + 0x10 + 4 * k);
                    r.trans[k] = at<std::uint32_t>(ram, record + 0x20 + 4 * k);
                }
                r.joint = l.joints[i];
            }
            layers.push_back(std::move(l));
            continue;
        }
        l.t = at<float>(ram, node + 0x24);
        if (!(l.t > 0.0f && l.t <= 1.0f)) {
            l.t = 0.0f;
        }
        l.plain = at<std::uint8_t>(ram, node + 0x22) == at<std::uint8_t>(ram, node + 0x23)
                  && at<std::uint8_t>(ram, node + 0x21) == at<std::uint8_t>(ram, node + 0x20) + 1;
        // A layer whose keys are not both there gives its frames back.
        const std::size_t frames_before = scratch->used;
        const rac1::MobyFrame* ka =
            key_at(ram, at<std::uint32_t>(ram, node + 0x38), joints, *scratch);
        const rac1::MobyFrame* kb =
            l.t != 0.0f ? key_at(ram, at<std::uint32_t>(ram, node + 0x3C), joints, *scratch)
                        : nullptr;
        if (!ka || (l.t != 0.0f && !kb)) {
            scratch->used = frames_before;
            continue;
        }
        l.a = ka;
        l.b = kb;
        layers.push_back(std::move(l));
    }
    {
        const std::lock_guard<std::mutex> lock(g_extra_lock);
        if (g_extra_moby != 0 && g_extra_moby == moby) {
            mods.insert(mods.end(), g_extra_mods.begin(), g_extra_mods.end());
        }
    }
    // Where the PS2's arithmetic in integers is dear (the PS3), a pose is worked out in the host's
    // floats: the palette that is drawn and the pose matrices the game reads (bind false, some 14
    // a Kerwan update at 0.1 ms each in integers), a last place apart from the console's.
    if (kHostFloats) {
        auto on_host = rac1::evaluate_keys_host(anim, a, b, t, plain, mods, layers);
        if (on_host) {
            return std::move(*on_host);
        }
    }
    return rac1::evaluate_keys(anim, a, b, t, plain, mods, layers);
}

}  // namespace

void set_extra_joint_modifiers(std::uint32_t moby, std::vector<rac1::JointModifier> mods) {
    const std::lock_guard<std::mutex> lock(g_extra_lock);
    g_extra_moby = mods.empty() ? 0 : moby;
    g_extra_mods = std::move(mods);
}

std::vector<rac1::JointModifier> extra_joint_modifiers(std::uint32_t moby) {
    const std::lock_guard<std::mutex> lock(g_extra_lock);
    if (moby == 0 || g_extra_moby != moby) {
        return {};
    }
    return g_extra_mods;
}

std::uint32_t extra_joint_modifier_moby() {
    const std::lock_guard<std::mutex> lock(g_extra_lock);
    return g_extra_moby;
}

}  // namespace openrac::scene
