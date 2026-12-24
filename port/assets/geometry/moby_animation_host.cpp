// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// evaluate_keys_host (moby_animation.h): evaluate_keys's pose in the host's own floating point,
// worked out by the pose core (moby_pose_core.h) that a PS3's SPUs run too.

#include <algorithm>
#include <vector>

#include "assets/geometry/moby_animation.h"

namespace openrac::assets::rac1 {

namespace {

pose_core::Key key_of(const MobyFrame& f) {
    pose_core::Key key;
    key.payload = f.payload.data();
    key.payload_bytes = f.payload.size();
    key.scales = f.scales.data();
    key.scale_count = f.scales.size();
    key.trans = f.trans.data();
    key.trans_count = f.trans.size();
    return key;
}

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
    pose_core::Class cls;
    cls.joints = jc;
    cls.skeleton = anim.skeleton.data();
    cls.rest = anim.rest.data();
    cls.parent_word = anim.parent_word.data();
    const pose_core::Key a = fa != nullptr ? key_of(*fa) : pose_core::Key{};
    const pose_core::Key b = fb != nullptr ? key_of(*fb) : pose_core::Key{};
    // A layer's keys: two a layer, kept where the layers point at them.
    std::vector<pose_core::Key> layer_keys(2 * layers.size());
    std::vector<pose_core::Layer> core_layers(layers.size());
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const PoseLayer& l = layers[i];
        pose_core::Layer& c = core_layers[i];
        c.joints = l.joints.data();
        c.joint_count = l.joints.size();
        if (l.a != nullptr) {
            layer_keys[2 * i] = key_of(*l.a);
            c.a = &layer_keys[2 * i];
        }
        if (l.b != nullptr) {
            layer_keys[2 * i + 1] = key_of(*l.b);
            c.b = &layer_keys[2 * i + 1];
        }
        c.t = l.t;
        c.plain = l.plain;
        c.weight = l.weight;
        c.records = l.records.data();
        c.record_count = l.records.size();
    }
    const std::size_t n = std::min(jc, pose_core::kRecords);
    std::vector<JointMatrix> out(n);
    pose_core::Workspace workspace;
    switch (pose_core::evaluate(
        cls, fa != nullptr ? &a : nullptr, fb != nullptr ? &b : nullptr, t, plain, mods.data(),
        mods.size(), core_layers.data(), core_layers.size(), workspace, out.data()
    )) {
    case pose_core::Result::Posed:
        return out;
    case pose_core::Result::Identity:
        // One identity for a class without joints, as evaluate_keys gives.
        return std::vector<JointMatrix>(jc == 0 ? 1 : jc, kIdentityJoint);
    case pose_core::Result::Elsewhere:
        break;
    }
    return std::nullopt;
}

}  // namespace openrac::assets::rac1
