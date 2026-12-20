// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// MobyProc's distance test and fade, which Ratchet & Clank and Going Commando share: the same
// instructions in both games' moby renderers, fed from each game's own view block, near plane and
// draw-distance cap (GameState::moby_view, which each game's profile reads).

#pragma once

#include <cstdint>
#include <optional>
#include <span>

#include <cmath>

#include "common/guest_memory.h"
#include "game/common/profile.h"

namespace openrac::host {

/**
 * MobyProc's distance test and fade for the moby at `moby` in the game memory `ram` (the sphere at
 * +0x00, the draw distance at +0x32), seen from `state`'s camera: none when it leaves the moby
 * undrawn (past its draw distance or the cap, wholly nearer than the near plane, or, as the port
 * tests it, wholly outside the view's sides by far), else the fade of its vertex alpha in the GS's
 * units, 0x80 nearer than 16 units inside its draw distance, falling to 0 at it. Bit for bit the
 * game's when `state` has the view block MobyProc reads (moby_view); the same tests in the host's
 * floats without one.
 */
std::optional<std::uint8_t> moby_proc_distance_fade(
    std::span<const std::uint8_t> ram, std::uint32_t moby, const GameState& state
);

/**
 * The first answer of moby_proc_distance_fade for a loop over a level's mobys, most of which are
 * far beyond their draw distances: of_view() takes from `state` what the test reads of it, once,
 * and culls() says of the moby at `moby` (its record whole in the memory at `ram`) that the
 * function gives none, by that function's own sums in their order (its test in the host's floats,
 * with its margin). False says nothing, and the function is asked. Not usable() without the view
 * block or with a draw distance other than the game's.
 */
struct MobyProcFar {
    float eye[3]{};       // the camera's position x 1024
    float eye_size[3]{};  // their magnitudes
    float axis[3]{};
    float near_plane = 0.0f;
    float near_size = 0.0f;
    std::int32_t cap = 0;
    bool known = false;

    static MobyProcFar of_view(const GameState& state) {
        MobyProcFar far;
        if (!state.moby_view || state.moby_view->scale != 1.0f) {
            return far;
        }
        for (std::size_t i = 0; i < 3; ++i) {
            far.eye[i] = state.camera_position[i] * 1024.0f;
            far.eye_size[i] = std::fabs(far.eye[i]);
            far.axis[i] = state.moby_view->depth_axis[i];
        }
        far.near_plane = state.moby_view->near_plane;
        far.near_size = std::fabs(far.near_plane);
        far.cap = state.moby_view->draw_cap;
        far.known = true;
        return far;
    }

    bool usable() const { return known; }

    bool culls(const std::uint8_t* ram, std::uint32_t moby) const {
        return culls(
            guest_memory::read_placed<float>(ram, moby),
            guest_memory::read_placed<float>(ram, moby + 4),
            guest_memory::read_placed<float>(ram, moby + 8),
            guest_memory::read_placed<float>(ram, moby + 0xC),
            guest_memory::read_placed<std::int16_t>(ram, moby + 0x32)
        );
    }

    // The same of a moby's sphere and draw distance as its record holds them.
    bool culls(float s0, float s1, float s2, float s3, std::int32_t distance) const {
        return reach_of(s0, s1, s2, s3, distance) == Reach::Culled;
    }

    // What moby_proc_distance's own first tests tell of a moby, by their sums: beyond its draw
    // distance or behind the near plane, within both by more than the fade's 16 units (its fade
    // is then 0x80), or near a limit, which the console's arithmetic settles.
    enum class Reach : std::uint8_t { Culled, Whole, Near };

    Reach reach_of(float s0, float s1, float s2, float s3, std::int32_t distance) const {
        if (!std::isfinite(s0) || !std::isfinite(s1) || !std::isfinite(s2) || !std::isfinite(s3)) {
            return Reach::Near;
        }
        const float reach = static_cast<float>(distance < cap ? distance : cap) * 1024.0f;
        float z = 0.0f;
        float size = std::fabs(s3) + std::fabs(reach) + near_size;
        z += axis[0] * (s0 - eye[0]);
        size += std::fabs(s0) + eye_size[0];
        z += axis[1] * (s1 - eye[1]);
        size += std::fabs(s1) + eye_size[1];
        z += axis[2] * (s2 - eye[2]);
        size += std::fabs(s2) + eye_size[2];
        const float margin = size * 1.0e-4f + 16.0f;
        const float far_side = reach - z;
        const float near_side = near_plane - (s3 + z);
        if (far_side < -margin || near_side > margin) {
            return Reach::Culled;
        }
        return far_side > 16384.0f + margin && near_side < -margin ? Reach::Whole : Reach::Near;
    }
};

/**
 * moby_proc_distance_fade's test of the view's sides, of a moby's sphere (x y z r as its record
 * holds them) that its distance tests pass: whether it leaves the moby out.
 */
bool moby_beyond_the_sides(const float* sphere, const GameState& state);

/**
 * The same test for the freecam, which flies away from the game's camera: whether the moby is
 * within its draw distance (and the cap, scaled as Draw distance scales it) of `state`'s camera
 * in any direction, the near plane and the sides left to the window's own view of the freecam.
 * None, as above, when it is not, or when its draw distance is 0 or its sphere is not a number.
 */
std::optional<std::uint8_t> moby_free_camera_reach(
    std::span<const std::uint8_t> ram, std::uint32_t moby, const GameState& state
);

}  // namespace openrac::host
