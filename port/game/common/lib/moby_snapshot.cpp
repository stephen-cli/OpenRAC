// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The blend snapshot of Ratchet & Clank's mobys (openrac_game_moby_snapshot, game_host.h): a
// moby's current pose re-encoded as a keyframe in a blend slot, as the hand-written VU0 routine
// the game calls on a sequence change leaves it (assets/geometry/moby_animation.h,
// encode_snapshot). The moby's key A then points at it while it blends to its next sequence; the
// renderer's pose evaluator, like the game's, reads it there.

#include <cstdint>
#include <optional>
#include <vector>

#include "assets/geometry/moby_animation.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"

namespace rac1 = openrac::assets::rac1;

namespace {

constexpr std::uint32_t kMaxJoints = 0x70;  // the scratchpad's records

template <typename T>
T at(gaddr address) {
    return GREF(T, openrac_guest_ram_address(address));
}

// The keyframe at `address`: its header's 16 bytes and the quadwords it counts (+6), copied out
// in the console's order for the parser, which reads bytes in a row.
std::optional<rac1::MobyFrame> key_at(gaddr address) {
    address = openrac_guest_ram_address(address);
    if (address == 0 || address + 0x10 > openrac_guest_ram_size) {
        return std::nullopt;
    }
    const std::uint16_t quat_bytes = GREF(std::uint16_t, address + 8);
    if (quat_bytes == 0 || quat_bytes > 8 * kMaxJoints) {
        return std::nullopt;
    }
    const std::size_t size = 0x10 + std::size_t{GREF(std::uint16_t, address + 6)} * 0x10;
    if (size > openrac_guest_ram_size - address) {
        return std::nullopt;
    }
    try {
        std::vector<std::uint8_t> bytes(size);
        openrac_guest_export(bytes.data(), address, size);
        rac1::MobyFrame f = rac1::parse_frame(openrac::assets::ByteView(bytes), 0);
        if (f.header.quat_bytes == 0 || f.header.quat_bytes > 8 * kMaxJoints) {
            return std::nullopt;
        }
        return f;
    } catch (const openrac::assets::AssetError&) {
        return std::nullopt;
    }
}

}  // namespace

extern "C" int openrac_game_moby_snapshot(gaddr moby, gaddr dst) {
    const auto cls = at<std::uint32_t>(moby + 0x24);
    if (cls == 0) {
        return 0;
    }
    const std::size_t joints = at<std::uint8_t>(cls + 0x08);
    const auto common_trans = at<std::uint32_t>(cls + 0x18);
    if (joints == 0 || joints > kMaxJoints || common_trans == 0) {
        return 0;
    }
    rac1::MobyAnimClass anim;
    anim.joint_count = joints;
    anim.rest.resize(joints);
    anim.parent_word.resize(joints);
    for (std::size_t j = 0; j < joints; ++j) {
        const gaddr rec = common_trans + static_cast<gaddr>(0x10 * j);
        anim.rest[j] = {at<float>(rec), at<float>(rec + 4), at<float>(rec + 8)};
        anim.parent_word[j] = at<std::uint32_t>(rec + 0xC);
    }
    const auto frame_a = at<std::uint8_t>(moby + 0x50);
    const auto frame_b = at<std::uint8_t>(moby + 0x51);
    const auto seq_a = at<std::uint8_t>(moby + 0x52);
    const auto seq_b = at<std::uint8_t>(moby + 0x53);
    const float t = at<float>(moby + 0x54);
    std::optional<rac1::MobyFrame> a = key_at(at<std::uint32_t>(moby + 0x68));
    std::optional<rac1::MobyFrame> b = key_at(at<std::uint32_t>(moby + 0x6C));
    const bool plain = seq_a == seq_b && frame_b == frame_a + 1;
    const std::vector<std::uint8_t> frame =
        rac1::encode_snapshot(anim, a ? &*a : nullptr, b ? &*b : nullptr, b ? t : 0.0f, plain);
    if (frame.empty() || frame.size() > 0x800) {
        return 0;
    }
    openrac_guest_import(openrac_guest_ram_address(dst), frame.data(), frame.size());
    return 1;
}
