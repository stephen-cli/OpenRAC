// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// evaluate_keys_host (moby_animation.h): evaluate_keys's pose in the host's own floating point.
// The steps and their order are evaluate_keys's (moby_animation.cpp), which says why each is as
// it is; here they are laid out for a processor that pays dearly for the PS2's arithmetic in
// integers: floats stay floats from the keys to the palette, and the words the game keeps in a
// record's fourth lane (the parent, whether a scale is present) are kept beside the floats.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

#include "assets/geometry/moby_animation.h"

namespace openrac::assets::rac1 {

namespace {

using F3 = std::array<f32, 3>;
using F4 = std::array<f32, 4>;

constexpr u32 kScratchpad = 0x7000'0000;
constexpr std::size_t kRecords = 0x70;
constexpr F3 kUnit = {1.0f, 1.0f, 1.0f};

// A joint's local values, then (once the chain has reached it) its matrix: three axis rows and
// the translation row. Without initial values: a pose sets those of the joints it has (begin), and
// the 112 records a pose has room for were 10 KB cleared for a moby of ten joints.
struct Joint {
    F4 quat;
    F3 scale;
    bool scaled;  // the scale enters the local matrix
    F3 trans;
    F3 trans_b;
    std::array<F3, 4> matrix;

    // As a joint starts: no turn read yet, no scale, at its rest translation.
    void begin(const F3& rest) {
        quat = {};
        scale = kUnit;
        scaled = false;
        trans = trans_b = rest;
    }
};

// The helpers below return a few floats each. Called, each handed them back through memory, and
// a number stored and read straight back stalls the PS3's processor some fifty cycles: a joint
// made some ten such calls. Inlined, the floats stay in registers.
#if defined(__GNUC__)
#define OPENRAC_POSE_INLINE [[gnu::always_inline]] inline
#else
#define OPENRAC_POSE_INLINE inline
#endif

// A key's halfword as a float: the sum of its high byte's and its low byte's, from tables (both
// whole numbers below 2^16, so the sum is the float the conversion gives). A whole number reaches
// a float register through memory, the same stall, eight times a joint.
struct HalfFloats {
    std::array<f32, 256> high, low;
};

const HalfFloats& half_floats() {
    static const HalfFloats made = [] {
        HalfFloats tables{};
        for (std::size_t i = 0; i < 256; ++i) {
            tables.high[i] = static_cast<f32>(static_cast<s8>(i) * 256);
            tables.low[i] = static_cast<f32>(i);
        }
        return tables;
    }();
    return made;
}

f32 from_bits(u32 bits) {
    f32 x;
    std::memcpy(&x, &bits, 4);
    return x;
}

F3 scale_of(const MobyScaleRecord& r) {
    return {r.scale[0] / 4096.0f, r.scale[1] / 4096.0f, r.scale[2] / 4096.0f};
}

F3 trans_of(const MobyTransRecord& r) {
    return {
        static_cast<f32>(r.trans[0]), static_cast<f32>(r.trans[1]), static_cast<f32>(r.trans[2])
    };
}

// Joint j's quaternion from the frame's payload (zero lanes past its end), as floats: each
// halfword over 32768, a power of two, so the product by its inverse is the same number.
OPENRAC_POSE_INLINE F4 quat_of(const MobyFrame& f, std::size_t j, const HalfFloats& halves) {
    F4 q{};
    const std::size_t at = 8 * j;
    const std::size_t lanes = at >= f.payload.size() ? 0 : std::min<std::size_t>(4, (f.payload.size() - at) / 2);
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

constexpr std::array<F3, 4> kIdentity = {F3{1, 0, 0}, F3{0, 1, 0}, F3{0, 0, 1}, F3{0, 0, 0}};

}  // namespace

std::optional<std::vector<JointMatrix>> evaluate_keys_host(
    const MobyAnimClass& anim,
    const MobyFrame* fa,
    const MobyFrame* fb,
    f32 t,
    bool plain,
    std::span<const JointModifier> mods,
    std::span<const PoseLayer> layers
) {
    const std::size_t jc = anim.joint_count;
    if (jc == 0) {
        return std::vector<JointMatrix>{kIdentityJoint};
    }
    u32 t_bits;
    std::memcpy(&t_bits, &t, 4);
    if (fa == nullptr || (t_bits != 0 && fb == nullptr)) {
        return std::vector<JointMatrix>(jc, kIdentityJoint);
    }
    if (t_bits == 0) {
        fb = nullptr;
    }
    const f32 u = 1.0f - t;
    const std::size_t n = std::min(jc, kRecords);
    const HalfFloats& halves = half_floats();

    // A parent the chain has not reached when its child is built (the game then reads the
    // parent's local values as a matrix): left to evaluate_keys.
    std::array<int, kRecords> parent;
    for (std::size_t j = 0; j < n; ++j) {
        const u32 word = anim.parent_word[j];
        parent[j] = -1;
        if (word >= kScratchpad && (word - kScratchpad) % 0x40 == 0
            && (word - kScratchpad) / 0x40 < kRecords) {
            const std::size_t p = (word - kScratchpad) / 0x40;
            if (p >= j) {
                return std::nullopt;
            }
            parent[j] = static_cast<int>(p);
        }
    }

    std::array<Joint, kRecords> joints;
    for (std::size_t j = 0; j < n; ++j) {
        joints[j].begin(anim.rest[j]);
    }
    // A joint's scale after the chain, by its number, in each key: 1 for a joint only one key
    // scales so. Only the joints a key names are read, so only those are set.
    std::array<F3, 256> post_a;
    std::array<F3, 256> post_b;
    for (const MobyFrame* key : {fa, fb}) {
        for (std::size_t r = 0; key != nullptr && r < key->scales.size(); ++r) {
            if (!key->scales[r].inherited()) {
                post_a[key->scales[r].joint] = post_b[key->scales[r].joint] = kUnit;
            }
        }
    }
    std::vector<u8> post_list;

    if (fb == nullptr) {
        for (const MobyScaleRecord& sr : fa->scales) {
            if (sr.inherited()) {
                if (sr.joint < n) {
                    joints[sr.joint].scale = scale_of(sr);
                    joints[sr.joint].scaled = true;
                }
            } else {
                post_a[sr.joint] = scale_of(sr);
                post_list.push_back(sr.joint);
            }
        }
        for (const MobyTransRecord& tr : fa->trans) {
            if (static_cast<s8>(tr.joint) >= 0 && tr.joint < n) {
                joints[tr.joint].trans = trans_of(tr);
            }
        }
        for (std::size_t j = 0; j < n; ++j) {
            joints[j].quat = quat_of(*fa, j, halves);
        }
    } else {
        std::array<F3, kRecords> scale_a;
        scale_a.fill(kUnit);
        std::array<bool, kRecords> inherited{};
        std::array<bool, kRecords> translated{};
        std::vector<u8> post_a_order;
        std::vector<u8> post_b_order;
        for (const MobyScaleRecord& sr : fa->scales) {
            if (sr.inherited()) {
                if (sr.joint < n) {
                    scale_a[sr.joint] = scale_of(sr);
                    inherited[sr.joint] = true;
                }
            } else {
                post_a[sr.joint] = scale_of(sr);
                post_a_order.push_back(sr.joint);
            }
        }
        for (const MobyTransRecord& tr : fa->trans) {
            if (static_cast<s8>(tr.joint) >= 0 && tr.joint < n) {
                joints[tr.joint].trans = trans_of(tr);
                translated[tr.joint] = true;
            }
        }
        for (const MobyScaleRecord& sr : fb->scales) {
            if (sr.inherited()) {
                if (sr.joint < n) {
                    joints[sr.joint].scale = scale_of(sr);
                    inherited[sr.joint] = true;
                }
            } else {
                post_b[sr.joint] = scale_of(sr);
                post_b_order.push_back(sr.joint);
            }
        }
        for (const MobyTransRecord& tr : fb->trans) {
            if (static_cast<s8>(tr.joint) >= 0 && tr.joint < n) {
                joints[tr.joint].trans_b = trans_of(tr);
                translated[tr.joint] = true;
            }
        }
        post_list = post_scale_order(post_a_order, post_b_order);
        for (std::size_t j = 0; j < n; ++j) {
            Joint& joint = joints[j];
            if (inherited[j]) {
                joint.scale = lerp(scale_a[j], joint.scale, u, t);
                joint.scaled = true;
            }
            if (translated[j]) {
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
    for (const PoseLayer& l : layers) {
        if (!l.records.empty() && l.weight > 0.0f) {
            for (const PoseRecord& r : l.records) {
                if (r.joint >= n) {
                    continue;
                }
                Joint& joint = joints[r.joint];
                const F3 scale = {from_bits(r.scale[0]), from_bits(r.scale[1]), from_bits(r.scale[2])};
                const bool one = scale == kUnit;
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
        u32 lt_bits;
        std::memcpy(&lt_bits, &l.t, 4);
        const MobyFrame* lb = lt_bits != 0 ? l.b : nullptr;
        if (lt_bits != 0 && lb == nullptr) {
            continue;
        }
        const f32 lt = l.t;
        const f32 lu = 1.0f - lt;
        for (const u8 jj : l.joints) {
            const std::size_t j = jj;
            if (j >= n) {
                continue;
            }
            const auto find_scale = [&](const MobyFrame& f) -> std::optional<F3> {
                for (const MobyScaleRecord& sr : f.scales) {
                    if (sr.joint == j && sr.inherited()) {
                        return scale_of(sr);
                    }
                }
                return std::nullopt;
            };
            const auto find_trans = [&](const MobyFrame& f) -> F3 {
                for (const MobyTransRecord& tr : f.trans) {
                    if (static_cast<s8>(tr.joint) >= 0 && tr.joint == j) {
                        return trans_of(tr);
                    }
                }
                return anim.rest[j];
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

    for (const JointModifier& m : mods) {
        if (m.joint >= n) {
            continue;
        }
        Joint& joint = joints[m.joint];
        const F4 q = joint.quat;
        F4 nq{};
        F3 ns{}, nt{};
        if (m.mode == 0) {
            const auto& r = m.quat;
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
        joint.scaled = joint.scaled || ns != kUnit;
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
            parent[j] >= 0 ? joints[static_cast<std::size_t>(parent[j])].matrix : kIdentity;
        joint.matrix =
            {turn(pp, rows[0]), turn(pp, rows[1]), turn(pp, rows[2]), place(pp, joint.trans)};
    }

    for (const u8 jj : post_list) {
        if (jj >= n) {
            continue;
        }
        const F3 sv = t_bits == 0 ? post_a[jj] : lerp(post_a[jj], post_b[jj], u, t);
        for (std::size_t i = 0; i < 3; ++i) {
            for (std::size_t c = 0; c < 3; ++c) {
                joints[jj].matrix[i][c] *= sv[i];
            }
        }
    }

    std::vector<JointMatrix> out(n);
    for (std::size_t j = 0; j < n; ++j) {
        const std::array<F3, 4>& p = joints[j].matrix;
        const JointMatrix& sk = anim.skeleton[j];
        for (std::size_t i = 0; i < 4; ++i) {
            const F3 v = {sk[i][0], sk[i][1], sk[i][2]};
            const F3 row = i < 3 ? turn(p, v) : place(p, v);
            out[j][i] = {row[0], row[1], row[2], i < 3 ? 0.0f : 1.0f};
        }
    }
    return out;
}

}  // namespace openrac::assets::rac1
