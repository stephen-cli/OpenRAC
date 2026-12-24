// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The pose of a moby in the host's own floating point, as one piece of code for a PlayStation 3's
// PPU and its SPUs (scene/cell/program.cpp): evaluate_keys_host (moby_animation.h) is this, given
// the class and keys as moby_animation.h keeps them. The steps and their order are evaluate_keys's
// (moby_animation.cpp), which says why each is as it is; here floats stay floats from the keys to
// the palette, and the words the game keeps in a record's fourth lane (the parent, whether a scale
// is present) are kept beside the floats.
//
// Read by both processors' compilers (the SPU's is C++17): no allocation, no exceptions, every
// table of a fixed size; numbers of one size on both.

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace openrac::assets::rac1::pose_core {

using f32 = float;
using u8 = std::uint8_t;
using s8 = std::int8_t;
using u16 = std::uint16_t;
using s16 = std::int16_t;
using u32 = std::uint32_t;

using F3 = std::array<f32, 3>;
using F4 = std::array<f32, 4>;
// Four rows: the images of the axes, then the translation (moby_animation.h's JointMatrix).
using Matrix = std::array<std::array<f32, 4>, 4>;

// The scratchpad the parent words point into (0x70000000 + 0x40 * parent), and its joint records.
inline constexpr u32 kScratchpad = 0x7000'0000;
inline constexpr std::size_t kRecords = 0x70;
// The most scale or translation records of a key, of post-chain scales of a pose, of a layer's
// joints: a pose with more is left to the PPU's evaluate_keys.
inline constexpr std::size_t kKeyRecords = 256;
inline constexpr std::size_t kPostList = 513;

// A key's scale record: u16 x, y, z in 4.12, the joint, flags. Flag 0x80: the scale enters the
// local matrix (children see it); otherwise it scales only this joint, after the chain.
struct ScaleRecord {
    std::array<u16, 3> scale{};
    u8 joint = 0;
    u8 flags = 0;

    bool inherited() const { return (flags & 0x80) != 0; }

    bool operator==(const ScaleRecord& o) const {
        return scale == o.scale && joint == o.joint && flags == o.flags;
    }
};

static_assert(sizeof(ScaleRecord) == 8);

// A key's translation record: s16 x, y, z in packed model units, the joint, a pad byte.
struct TransRecord {
    std::array<s16, 3> trans{};
    u8 joint = 0;
    u8 pad = 0;

    bool operator==(const TransRecord& o) const {
        return trans == o.trans && joint == o.joint && pad == o.pad;
    }
};

static_assert(sizeof(TransRecord) == 8);

// A key as the pose reads it: its payload in the console's byte order (the quaternions are read
// from it, past the key's own joints as the game does), and its records with numbers in the
// host's order.
struct Key {
    const u8* payload = nullptr;
    std::size_t payload_bytes = 0;
    const ScaleRecord* scales = nullptr;
    std::size_t scale_count = 0;
    const TransRecord* trans = nullptr;
    std::size_t trans_count = 0;
};

// The class: per joint its inverse bind matrix, rest translation and parent word.
struct Class {
    std::size_t joints = 0;
    const Matrix* skeleton = nullptr;
    const F3* rest = nullptr;
    const u32* parent_word = nullptr;
};

// A joint modifier of a moby's +0x64 list (moby_animation.h, JointModifier).
struct Modifier {
    u8 joint = 0;
    u8 mode = 0;
    f32 weight = 0.0f;
    F4 quat{0.0f, 0.0f, 0.0f, 1.0f};
    F3 scale{1.0f, 1.0f, 1.0f};
    F3 trans{0.0f, 0.0f, 0.0f};
};

// A record a pose layer keeps in place of keys (moby_animation.h, PoseLayer): a joint record's
// quaternion, scale and translation as float bits.
struct PoseRecord {
    std::array<u32, 4> quat{};
    std::array<u32, 4> scale{};
    std::array<u32, 4> trans{};
    u8 joint = 0;
};

// moby_animation.h's PoseLayer: its keys, or the records it keeps in their place.
struct Layer {
    const u8* joints = nullptr;
    std::size_t joint_count = 0;
    const Key* a = nullptr;
    const Key* b = nullptr;
    f32 t = 0.0f;
    bool plain = false;
    f32 weight = 0.0f;
    const PoseRecord* records = nullptr;
    std::size_t record_count = 0;
};

// What a pose comes to: the palette written; every joint the identity (a key it needs is
// missing); or left to evaluate_keys (a joint before its parent, more records than the tables
// hold).
enum class Result {
    Posed,
    Identity,
    Elsewhere,
};

// A joint's local values, then (once the chain has reached it) its matrix: three axis rows and
// the translation row.
struct Joint {
    F4 quat;
    F3 scale;
    bool scaled;  // the scale enters the local matrix
    F3 trans;
    F3 trans_b;
    std::array<F3, 4> matrix;
};

// What a pose works in: some 25 KB, kept by the caller from one pose to the next (an SPU's local
// store, a PPU thread's own), not cleared.
struct Workspace {
    std::array<Joint, kRecords> joints;
    std::array<int, kRecords> parent;
    std::array<F3, 256> post_a;
    std::array<F3, 256> post_b;
    std::array<F3, kRecords> scale_a;
    std::array<bool, kRecords> inherited;
    std::array<bool, kRecords> translated;
    std::array<u8, kKeyRecords> post_a_order;
    std::array<u8, kKeyRecords> post_b_order;
    std::array<u8, kPostList> post_list;
};

namespace detail {

inline constexpr F3 kUnit = {1.0f, 1.0f, 1.0f};
inline constexpr std::array<F3, 4> kIdentity = {
    F3{1, 0, 0}, F3{0, 1, 0}, F3{0, 0, 1}, F3{0, 0, 0}
};

// The helpers below return a few floats each. Called, each handed them back through memory, and
// a number stored and read straight back stalls the PS3's processor some fifty cycles: a joint
// made some ten such calls. Inlined, the floats stay in registers.
#if defined(__GNUC__)
#define OPENRAC_POSE_INLINE __attribute__((always_inline)) inline
#else
#define OPENRAC_POSE_INLINE inline
#endif

// A key's halfword as a float: the sum of its high byte's and its low byte's, from tables (both
// whole numbers below 2^16, so the sum is the float the conversion gives). A whole number reaches
// a float register through memory, the same stall, eight times a joint.
struct HalfFloats {
    f32 high[256];
    f32 low[256];
};

inline HalfFloats make_half_floats() {
    HalfFloats tables{};
    for (int i = 0; i < 256; ++i) {
        tables.high[i] = static_cast<f32>(static_cast<s8>(i) * 256);
        tables.low[i] = static_cast<f32>(i);
    }
    return tables;
}

inline const HalfFloats& half_floats() {
    static const HalfFloats made = make_half_floats();
    return made;
}

inline f32 from_bits(u32 bits) {
    f32 x;
    std::memcpy(&x, &bits, 4);
    return x;
}

inline u32 bits_of(f32 x) {
    u32 bits;
    std::memcpy(&bits, &x, 4);
    return bits;
}

inline bool same(const F3& a, const F3& b) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

inline F3 scale_of(const ScaleRecord& r) {
    return {r.scale[0] / 4096.0f, r.scale[1] / 4096.0f, r.scale[2] / 4096.0f};
}

inline F3 trans_of(const TransRecord& r) {
    return {static_cast<f32>(r.trans[0]), static_cast<f32>(r.trans[1]), static_cast<f32>(r.trans[2])};
}

// Joint j's quaternion from the key's payload (zero lanes past its end), as floats: each halfword
// over 32768, a power of two, so the product by its inverse is the same number.
OPENRAC_POSE_INLINE F4 quat_of(const Key& f, std::size_t j, const HalfFloats& halves) {
    F4 q{};
    const std::size_t at = 8 * j;
    std::size_t lanes = 0;
    if (at < f.payload_bytes) {
        lanes = (f.payload_bytes - at) / 2;
        if (lanes > 4) {
            lanes = 4;
        }
    }
    for (std::size_t k = 0; k < lanes; ++k) {
        q[k] = (halves.high[f.payload[at + 2 * k + 1]] + halves.low[f.payload[at + 2 * k]])
               * (1.0f / 32768.0f);
    }
    return q;
}

OPENRAC_POSE_INLINE F3 lerp(const F3& a, const F3& b, f32 u, f32 t) {
    return {a[0] * u + b[0] * t, a[1] * u + b[1] * t, a[2] * u + b[2] * t};
}

OPENRAC_POSE_INLINE F4 lerp(const F4& a, const F4& b, f32 u, f32 t) {
    return {a[0] * u + b[0] * t, a[1] * u + b[1] * t, a[2] * u + b[2] * t, a[3] * u + b[3] * t};
}

// The shorter way round (b flipped when the dot product is negative), then normalised.
OPENRAC_POSE_INLINE F4 nlerp_flip(const F4& a, const F4& b, f32 u, f32 t) {
    const f32 d = a[1] * b[1] + a[0] * b[0] + a[2] * b[2] + a[3] * b[3];
    // The sign bit, read from the bits only for a zero or what is no number.
    const bool negative = d < 0.0f || (!(d > 0.0f) && std::signbit(d));
    const F4 q = lerp(a, b, u, negative ? -t : t);
    const f32 n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    const f32 scale = n > 0.0f ? 1.0f / std::sqrt(n) : 0.0f;
    return {q[0] * scale, q[1] * scale, q[2] * scale, q[3] * scale};
}

OPENRAC_POSE_INLINE std::array<F3, 3> quat_rows(const F4& q) {
    const f32 x = q[0], y = q[1], z = q[2], w = q[3];
    const f32 x2 = x + x, y2 = y + y, z2 = z + z;
    const f32 xw2 = x2 * w, yw2 = y2 * w, zw2 = z2 * w;
    const f32 xx2 = x2 * x, yx2 = y2 * x, zx2 = z2 * x;
    const f32 yy2 = y2 * y, zy2 = z2 * y, zz2 = z2 * z;
    return {
        F3{1.0f - yy2 - zz2, yx2 - zw2, zx2 + yw2},
        F3{zw2 + yx2, 1.0f - xx2 - zz2, zy2 - xw2},
        F3{zx2 - yw2, xw2 + zy2, 1.0f - xx2 - yy2},
    };
}

// m's three axis rows times v.
OPENRAC_POSE_INLINE F3 turn(const std::array<F3, 4>& m, const F3& v) {
    return {
        m[0][0] * v[0] + m[1][0] * v[1] + m[2][0] * v[2],
        m[0][1] * v[0] + m[1][1] * v[1] + m[2][1] * v[2],
        m[0][2] * v[0] + m[1][2] * v[1] + m[2][2] * v[2],
    };
}

OPENRAC_POSE_INLINE F3 place(const std::array<F3, 4>& m, const F3& v) {
    const F3 r = turn(m, v);
    return {r[0] + m[3][0], r[1] + m[3][1], r[2] + m[3][2]};
}

}  // namespace detail

// The order the game applies the post-chain scales in, rebuilt from its linked list of the first
// and the second key's joints (moby_animation.cpp, post_scale_list: a joint of the second list
// the second list named already is not linked again). Its length, at most kPostList.
inline std::size_t post_scale_order(
    const u8* a, std::size_t a_count, const u8* b, std::size_t b_count, u8* out
) {
    // Each node's link: none, the raw record bits (never followed), or a joint.
    enum Kind : u8 {
        kZero,
        kRaw,
        kTo
    };
    struct Link {
        Kind kind;
        u8 joint;
    };
    Link head{kZero, 0};
    Link link[256];
    for (Link& l : link) {
        l = {kZero, 0};
    }
    bool have_last = false;
    u8 last = 0;
    const auto set = [&](Link v) {
        if (have_last) {
            link[last] = v;
        } else {
            head = v;
        }
    };
    for (std::size_t i = 0; i < a_count; ++i) {
        const u8 j = a[i];
        set({kTo, j});
        last = j;
        have_last = true;
        // The record store overwrites the node's own link word with the record's bits.
        link[j] = {kRaw, 0};
    }
    bool b_written[256] = {};
    for (std::size_t i = 0; i < b_count; ++i) {
        const u8 j = b[i];
        const bool was = b_written[j];
        b_written[j] = true;
        if (!was) {
            set({kTo, j});
            last = j;
            have_last = true;
        }
    }
    set({kZero, 0});
    std::size_t count = 0;
    Link cur = head;
    // Follow the links to the end; the bound stops a cycle from running forever.
    while (cur.kind == kTo && count <= 512) {
        out[count++] = cur.joint;
        cur = link[cur.joint];
    }
    return count;
}

// The palette of `cls` posed by keys `fa` and `fb` (fb read only when t is not 0), t, whether they
// are consecutive keys of one sequence (a plain lerp), the pose layers and the joint modifiers:
// min(joints, kRecords) matrices into `out`, as evaluate_keys_host gives them.
inline Result evaluate(
    const Class& cls,
    const Key* fa,
    const Key* fb,
    f32 t,
    bool plain,
    const Modifier* mods,
    std::size_t mod_count,
    const Layer* layers,
    std::size_t layer_count,
    Workspace& ws,
    Matrix* out
) {
    using namespace detail;
    const std::size_t jc = cls.joints;
    if (jc == 0) {
        return Result::Identity;
    }
    const u32 t_bits = bits_of(t);
    if (fa == nullptr || (t_bits != 0 && fb == nullptr)) {
        return Result::Identity;
    }
    if (t_bits == 0) {
        fb = nullptr;
    }
    const f32 u = 1.0f - t;
    const std::size_t n = jc < kRecords ? jc : kRecords;
    const HalfFloats& halves = half_floats();

    // A parent the chain has not reached when its child is built (the game then reads the
    // parent's local values as a matrix): left to evaluate_keys.
    for (std::size_t j = 0; j < n; ++j) {
        const u32 word = cls.parent_word[j];
        ws.parent[j] = -1;
        if (word >= kScratchpad && (word - kScratchpad) % 0x40 == 0
            && (word - kScratchpad) / 0x40 < kRecords) {
            const std::size_t p = (word - kScratchpad) / 0x40;
            if (p >= j) {
                return Result::Elsewhere;
            }
            ws.parent[j] = static_cast<int>(p);
        }
    }
    if (fa->scale_count > kKeyRecords || (fb != nullptr && fb->scale_count > kKeyRecords)) {
        return Result::Elsewhere;
    }

    Joint* const joints = ws.joints.data();
    for (std::size_t j = 0; j < n; ++j) {
        // As a joint starts: no turn read yet, no scale, at its rest translation.
        joints[j].quat = {};
        joints[j].scale = kUnit;
        joints[j].scaled = false;
        joints[j].trans = joints[j].trans_b = cls.rest[j];
    }
    // A joint's scale after the chain, by its number, in each key: 1 for a joint only one key
    // scales so. Only the joints a key names are read, so only those are set.
    for (const Key* key : {fa, fb}) {
        for (std::size_t r = 0; key != nullptr && r < key->scale_count; ++r) {
            if (!key->scales[r].inherited()) {
                ws.post_a[key->scales[r].joint] = ws.post_b[key->scales[r].joint] = kUnit;
            }
        }
    }
    std::size_t post_count = 0;

    if (fb == nullptr) {
        for (std::size_t r = 0; r < fa->scale_count; ++r) {
            const ScaleRecord& sr = fa->scales[r];
            if (sr.inherited()) {
                if (sr.joint < n) {
                    joints[sr.joint].scale = scale_of(sr);
                    joints[sr.joint].scaled = true;
                }
            } else {
                ws.post_a[sr.joint] = scale_of(sr);
                ws.post_list[post_count++] = sr.joint;
            }
        }
        for (std::size_t r = 0; r < fa->trans_count; ++r) {
            const TransRecord& tr = fa->trans[r];
            if (static_cast<s8>(tr.joint) >= 0 && tr.joint < n) {
                joints[tr.joint].trans = trans_of(tr);
            }
        }
        for (std::size_t j = 0; j < n; ++j) {
            joints[j].quat = quat_of(*fa, j, halves);
        }
    } else {
        for (std::size_t j = 0; j < n; ++j) {
            ws.scale_a[j] = kUnit;
            ws.inherited[j] = false;
            ws.translated[j] = false;
        }
        std::size_t a_order = 0;
        std::size_t b_order = 0;
        for (std::size_t r = 0; r < fa->scale_count; ++r) {
            const ScaleRecord& sr = fa->scales[r];
            if (sr.inherited()) {
                if (sr.joint < n) {
                    ws.scale_a[sr.joint] = scale_of(sr);
                    ws.inherited[sr.joint] = true;
                }
            } else {
                ws.post_a[sr.joint] = scale_of(sr);
                ws.post_a_order[a_order++] = sr.joint;
            }
        }
        for (std::size_t r = 0; r < fa->trans_count; ++r) {
            const TransRecord& tr = fa->trans[r];
            if (static_cast<s8>(tr.joint) >= 0 && tr.joint < n) {
                joints[tr.joint].trans = trans_of(tr);
                ws.translated[tr.joint] = true;
            }
        }
        for (std::size_t r = 0; r < fb->scale_count; ++r) {
            const ScaleRecord& sr = fb->scales[r];
            if (sr.inherited()) {
                if (sr.joint < n) {
                    joints[sr.joint].scale = scale_of(sr);
                    ws.inherited[sr.joint] = true;
                }
            } else {
                ws.post_b[sr.joint] = scale_of(sr);
                ws.post_b_order[b_order++] = sr.joint;
            }
        }
        for (std::size_t r = 0; r < fb->trans_count; ++r) {
            const TransRecord& tr = fb->trans[r];
            if (static_cast<s8>(tr.joint) >= 0 && tr.joint < n) {
                joints[tr.joint].trans_b = trans_of(tr);
                ws.translated[tr.joint] = true;
            }
        }
        post_count = post_scale_order(
            ws.post_a_order.data(), a_order, ws.post_b_order.data(), b_order, ws.post_list.data()
        );
        for (std::size_t j = 0; j < n; ++j) {
            Joint& joint = joints[j];
            if (ws.inherited[j]) {
                joint.scale = lerp(ws.scale_a[j], joint.scale, u, t);
                joint.scaled = true;
            }
            if (ws.translated[j]) {
                joint.trans = lerp(joint.trans, joint.trans_b, u, t);
            }
            const F4 qa = quat_of(*fa, j, halves);
            const F4 qb = quat_of(*fb, j, halves);
            joint.quat = plain ? lerp(qa, qb, u, t) : nlerp_flip(qa, qb, u, t);
        }
    }

    // A layer's pose over a joint, by the layer's weight.
    const auto blend = [](Joint& joint, const F4& quat, const F3* scale, const F3& trans, f32 w) {
        const f32 uw = 1.0f - w;
        joint.quat = nlerp_flip(joint.quat, quat, uw, w);
        if (scale != nullptr) {
            joint.scale = lerp(joint.scaled ? joint.scale : kUnit, *scale, uw, w);
            joint.scaled = true;
        }
        joint.trans = lerp(joint.trans, trans, uw, w);
    };
    for (std::size_t li = 0; li < layer_count; ++li) {
        const Layer& l = layers[li];
        if (l.record_count != 0 && l.weight > 0.0f) {
            for (std::size_t ri = 0; ri < l.record_count; ++ri) {
                const PoseRecord& r = l.records[ri];
                if (r.joint >= n) {
                    continue;
                }
                Joint& joint = joints[r.joint];
                const F3 scale = {from_bits(r.scale[0]), from_bits(r.scale[1]), from_bits(r.scale[2])};
                const bool one = same(scale, kUnit);
                blend(
                    joint,
                    {from_bits(r.quat[0]), from_bits(r.quat[1]), from_bits(r.quat[2]),
                     from_bits(r.quat[3])},
                    joint.scaled || !one ? &scale : nullptr,
                    {from_bits(r.trans[0]), from_bits(r.trans[1]), from_bits(r.trans[2])},
                    l.weight
                );
            }
            continue;
        }
        if (l.a == nullptr || !(l.weight > 0.0f)) {
            continue;
        }
        const u32 lt_bits = bits_of(l.t);
        const Key* lb = lt_bits != 0 ? l.b : nullptr;
        if (lt_bits != 0 && lb == nullptr) {
            continue;
        }
        const f32 lt = l.t;
        const f32 lu = 1.0f - lt;
        for (std::size_t ji = 0; ji < l.joint_count; ++ji) {
            const std::size_t j = l.joints[ji];
            if (j >= n) {
                continue;
            }
            const auto find_scale = [&](const Key& f) -> std::optional<F3> {
                for (std::size_t r = 0; r < f.scale_count; ++r) {
                    const ScaleRecord& sr = f.scales[r];
                    if (sr.joint == j && sr.inherited()) {
                        return scale_of(sr);
                    }
                }
                return std::nullopt;
            };
            const auto find_trans = [&](const Key& f) -> F3 {
                for (std::size_t r = 0; r < f.trans_count; ++r) {
                    const TransRecord& tr = f.trans[r];
                    if (static_cast<s8>(tr.joint) >= 0 && tr.joint == j) {
                        return trans_of(tr);
                    }
                }
                return cls.rest[j];
            };
            F4 q = quat_of(*l.a, j, halves);
            std::optional<F3> sc = find_scale(*l.a);
            F3 tr = find_trans(*l.a);
            if (lb != nullptr) {
                const F4 qb = quat_of(*lb, j, halves);
                q = l.plain ? lerp(q, qb, lu, lt) : nlerp_flip(q, qb, lu, lt);
                const std::optional<F3> sb = find_scale(*lb);
                if (sc && sb) {
                    sc = lerp(*sc, *sb, lu, lt);
                } else if (!sc) {
                    sc = sb;
                }
                tr = lerp(tr, find_trans(*lb), lu, lt);
            }
            blend(joints[j], q, sc ? &*sc : nullptr, tr, l.weight);
        }
    }

    for (std::size_t mi = 0; mi < mod_count; ++mi) {
        const Modifier& m = mods[mi];
        if (m.joint >= n) {
            continue;
        }
        Joint& joint = joints[m.joint];
        const F4 q = joint.quat;
        F4 nq{};
        F3 ns{}, nt{};
        if (m.mode == 0) {
            const F4& r = m.quat;
            nq = {q[3] * r[0] + r[3] * q[0] + (q[1] * r[2] - q[2] * r[1]),
                  q[3] * r[1] + r[3] * q[1] + (q[2] * r[0] - q[0] * r[2]),
                  q[3] * r[2] + r[3] * q[2] + (q[0] * r[1] - q[1] * r[0]),
                  q[3] * r[3] - (q[0] * r[0] + q[1] * r[1] + q[2] * r[2])};
            for (std::size_t k = 0; k < 3; ++k) {
                ns[k] = joint.scale[k] * m.scale[k];
                nt[k] = joint.trans[k] + m.trans[k];
            }
        } else {
            const f32 w = m.weight;
            const f32 uw = 1.0f - w;
            F4 va{}, vb{};
            f32 d = 0.0f;
            for (std::size_t k = 0; k < 4; ++k) {
                va[k] = q[k] * uw;
                vb[k] = m.quat[k] * w;
                d += va[k] * vb[k];
            }
            f32 len = 0.0f;
            for (std::size_t k = 0; k < 4; ++k) {
                nq[k] = d < 0.0f ? va[k] - vb[k] : va[k] + vb[k];
                len += nq[k] * nq[k];
            }
            len = std::sqrt(len);
            for (std::size_t k = 0; k < 4 && len > 0.0f; ++k) {
                nq[k] /= len;
            }
            for (std::size_t k = 0; k < 3; ++k) {
                ns[k] = joint.scale[k] * uw + m.scale[k] * w;
                nt[k] = joint.trans[k] * uw + m.trans[k] * w;
            }
        }
        joint.quat = nq;
        joint.scaled = joint.scaled || !same(ns, kUnit);
        joint.scale = ns;
        joint.trans = nt;
    }

    // Each joint's matrix after its parent's.
    for (std::size_t j = 0; j < n; ++j) {
        Joint& joint = joints[j];
        std::array<F3, 3> rows = quat_rows(joint.quat);
        if (joint.scaled) {
            for (std::size_t i = 0; i < 3; ++i) {
                for (std::size_t c = 0; c < 3; ++c) {
                    rows[i][c] *= joint.scale[i];
                }
            }
        }
        const std::array<F3, 4>& pp =
            ws.parent[j] >= 0 ? joints[static_cast<std::size_t>(ws.parent[j])].matrix : kIdentity;
        joint.matrix =
            {turn(pp, rows[0]), turn(pp, rows[1]), turn(pp, rows[2]), place(pp, joint.trans)};
    }

    for (std::size_t i = 0; i < post_count; ++i) {
        const u8 jj = ws.post_list[i];
        if (jj >= n) {
            continue;
        }
        const F3 sv = t_bits == 0 ? ws.post_a[jj] : lerp(ws.post_a[jj], ws.post_b[jj], u, t);
        for (std::size_t r = 0; r < 3; ++r) {
            for (std::size_t c = 0; c < 3; ++c) {
                joints[jj].matrix[r][c] *= sv[r];
            }
        }
    }

    for (std::size_t j = 0; j < n; ++j) {
        const std::array<F3, 4>& p = joints[j].matrix;
        const Matrix& sk = cls.skeleton[j];
        for (std::size_t i = 0; i < 4; ++i) {
            const F3 v = {sk[i][0], sk[i][1], sk[i][2]};
            const F3 row = i < 3 ? turn(p, v) : place(p, v);
            out[j][i] = {row[0], row[1], row[2], i < 3 ? 0.0f : 1.0f};
        }
    }
    return Result::Posed;
}

}  // namespace openrac::assets::rac1::pose_core
