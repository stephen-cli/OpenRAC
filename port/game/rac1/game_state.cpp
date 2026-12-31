// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// rac1's game state (game_state.h): the per-disc and per-level address tables, and the reads of
// the camera, the fog and the live mobys from game memory.

#include "game/rac1/game_state.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>
#include <string_view>

#include "common/guest_memory.h"
#include "common/prefetch.h"
#include "common/ps2_float.h"
#include "game/common/moby_proc.h"
#include "openrac/guest.h"

namespace openrac::game::rac1 {

/*
 * PAL addresses (the US ones, documented in docs/engine and in ReRAC's game_camera_fog.md, are
 * 0x100 lower here):
 * - 0x187180: the camera's position (the camera block at 0x187040 + 0x140), game units.
 * - 0x187390: the camera's rotation rows forward, left, up, which the per-frame camera matrices
 *   function (func_001F2608) turns into the view matrix at 0x187040.
 * - 0x18CE00: UpdateViewContext's block: +0xB0 the tangent of half the horizontal field of view,
 *   +0xB4 the vertical one (the horizontal one times the TV correction).
 * - 0x16001C / 0x160020: the first moby and the end of the table, as CreateMoby (func_0020D348)
 *   walks it; a moby is 0x100 bytes and a state of 0xFE or more marks a free slot.
 */
const GameAddresses kRac1Pal{0x00187180, 0x00187390, 0x0018CE00, 0x0016001C, 0x00160020, 0.756f, 0x00160FF8, 0x00161010};

/*
 * The same globals in each level's program, found by comparing the boot program's camera matrices
 * function (func_001F2608) and CreateMoby (func_0020D348) with their copies in the level's code,
 * instruction by instruction: the copies differ only in the addresses.
 */
const GameAddresses kRac1PalLevels[19] = {
    {0x00166EC0, 0x001670D0, 0x0016CB40, 0x0016009C, 0x001600A0, 0.756f, 0x00161278, 0x00161290},  // 0
    {0x001672C0, 0x001674D0, 0x0016CF40, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 1
    {0x00167440, 0x00167650, 0x0016D0C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 2
    {0x00166F40, 0x00167150, 0x0016CBC0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 3
    {0x00166FC0, 0x001671D0, 0x0016CC40, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 4
    {0x001672C0, 0x001674D0, 0x0016CF40, 0x0016009C, 0x001600A0, 0.756f, 0x00161278, 0x00161290},  // 5
    {0x00167640, 0x00167850, 0x0016D2C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 6
    {0x00166EC0, 0x001670D0, 0x0016CB40, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 7
    {0x00167640, 0x00167850, 0x0016D2C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 8
    {0x00166FC0, 0x001671D0, 0x0016CC40, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 9
    {0x001672C0, 0x001674D0, 0x0016CF40, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 10
    {0x00167840, 0x00167A50, 0x0016D4C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 11
    {0x001672C0, 0x001674D0, 0x0016CF40, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 12
    {0x00167140, 0x00167350, 0x0016CDC0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 13
    {0x001675C0, 0x001677D0, 0x0016D240, 0x0016009C, 0x001600A0, 0.756f, 0x00161278, 0x00161290},  // 14
    {0x00167440, 0x00167650, 0x0016D0C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 15
    {0x00167240, 0x00167450, 0x0016CEC0, 0x0016009C, 0x001600A0, 0.756f, 0x00161278, 0x00161290},  // 16
    {0x00167740, 0x00167950, 0x0016D3C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 17
    {0x00167840, 0x00167A50, 0x0016D4C0, 0x0016005C, 0x00160060, 0.756f, 0x00161238, 0x00161250},  // 18
};

namespace {

template <typename T>
T at(std::span<const std::uint8_t> ram, std::uint32_t address) {
    T value{};
    address = openrac_guest_ram_address_for_size(address, static_cast<std::uint32_t>(ram.size()));
    if (address + sizeof(T) <= ram.size()) {
        value = guest_memory::read<T>(ram, address);
    }
    return value;
}

renderer::Vec3 vec3(std::span<const std::uint8_t> ram, std::uint32_t address) {
    return {at<float>(ram, address), at<float>(ram, address + 4), at<float>(ram, address + 8)};
}

// The cluster has zero mesh scale. Its glow callback raises the centre by half a unit
// plus the current bob, stored in the first float of its variables.
std::optional<renderer::Vec3> nanotech_centre(
    std::span<const std::uint8_t> ram, std::uint32_t moby, std::uint8_t state
) {
    if ((state != 1 && state != 2) || at<std::uint16_t>(ram, moby + 0xA6) != 806) {
        return std::nullopt;
    }

    const auto vars = openrac_guest_ram_address_for_size(
        at<std::uint32_t>(ram, moby + 0x78), static_cast<std::uint32_t>(ram.size())
    );
    if (vars == 0 || vars + sizeof(float) > ram.size()) {
        return std::nullopt;
    }

    auto centre = vec3(ram, moby + 0x10);
    centre[2] += 0.5f + at<float>(ram, vars);
    for (const float axis : centre) {
        if (!std::isfinite(axis)) {
            return std::nullopt;
        }
    }
    return centre;
}

// Column-major rotations about X, Y and Z.
renderer::Mat4 rotation_x(float a) {
    const float c = std::cos(a), s = std::sin(a);
    return {1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0, 0, 0, 0, 1};
}

renderer::Mat4 rotation_y(float a) {
    const float c = std::cos(a), s = std::sin(a);
    return {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1};
}

renderer::Mat4 rotation_z(float a) {
    const float c = std::cos(a), s = std::sin(a);
    return {c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

}  // namespace

namespace {

// read_live_moby into `live`, which is as LiveMoby starts: every part of it, a moby without rows
// too (read_live_moby_into reads the others itself).
bool read_live_moby_whole(std::span<const std::uint8_t> ram, std::uint32_t m, host::LiveMoby& live) {
    if (m == 0 || m + 0x100 > ram.size()) {
        return false;
    }
    const renderer::Vec3 pos = vec3(ram, m + 0x10);
    const renderer::Vec3 rot = vec3(ram, m + 0x40);
    const float scale = at<float>(ram, m + 0x2C);
    if (!std::isfinite(pos[0]) || !std::isfinite(scale) || scale <= 0.0f || scale > 1000.0f) {
        return false;
    }
    live.address = m;
    live.class_id = at<std::int16_t>(ram, m + 0xA6);
    live.occlusion = at<std::uint16_t>(ram, m + 0x36);
    // The animation code maintains this world-space sphere in packed units.
    std::array<float, 4> sphere;
    guest_memory::read_numbers(sphere.data(), ram, m, sphere.size());
    if (sphere[3] > 0
        && std::all_of(sphere.begin(), sphere.end(), [](float x) { return std::isfinite(x); })) {
        for (std::size_t i = 0; i < sphere.size(); ++i) {
            live.world_sphere[i] = sphere[i] / 1024.0f;
        }
    }

    // The rotation rows at +0xC0 (each the image of a model axis), as MobyProc draws it:
    // MobyBuildMatrix (func_L00_00251E30) makes them from the Euler angles at +0x40 every
    // update, unless the moby keeps rows of its own (mode 0x100, or an item placed after its
    // update: the wrench in Ratchet's hand), and negates row 1 with mode 0x8000. The class
    // mesh is in unscaled units and the moby's scale already includes the class's.
    const renderer::Vec3 r0 = vec3(ram, m + 0xC0), r1 = vec3(ram, m + 0xD0), r2 = vec3(ram, m + 0xE0);
    const auto usable = [](const renderer::Vec3& r) {
        return std::isfinite(r[0]) && std::isfinite(r[1]) && std::isfinite(r[2])
            && r[0] * r[0] + r[1] * r[1] + r[2] * r[2] > 1.0e-6f;
    };
    if (usable(r0) && usable(r1) && usable(r2)) {
        live.matrix = {r0[0] * scale, r0[1] * scale, r0[2] * scale, 0,
                       r1[0] * scale, r1[1] * scale, r1[2] * scale, 0,
                       r2[0] * scale, r2[1] * scale, r2[2] * scale, 0,
                       pos[0], pos[1], pos[2], 1};
        return true;
    }
    // No rows yet (a moby not built since it was made): X first, then Y, then Z, as the
    // game's Euler matrices.
    live.matrix = renderer::multiply(
        renderer::translation(pos),
        renderer::multiply(
            rotation_z(rot[2]),
            renderer::multiply(
                rotation_y(rot[1]),
                renderer::multiply(rotation_x(rot[0]), renderer::scale(scale))
            )
        )
    );
    return true;
}

// A number of a moby's record, where the record is known to lie in `ram`.
template <typename T>
T field(const std::uint8_t* ram, std::uint32_t address) {
    return guest_memory::read_placed<T>(ram, address);
}

// read_live_moby into `live`, which is as LiveMoby starts. A level's 900 mobys are read each tick,
// and on the PS3 the read was a millisecond and a half of the tick, nearly all of it numbers kept
// in memory between two steps (a position returned as an array, a matrix built apart and copied,
// an address checked for every number): a number stored and read straight back stalls its
// processor some fifty cycles. Here each number is read once, into a register, and each of the
// moby's is written once.
bool read_live_moby_into(std::span<const std::uint8_t> ram, std::uint32_t m, host::LiveMoby& live) {
    if (m == 0 || m + 0x100 > ram.size()) {
        return false;
    }
    const std::uint8_t* const base = ram.data();
    const float px = field<float>(base, m + 0x10);
    const float py = field<float>(base, m + 0x14);
    const float pz = field<float>(base, m + 0x18);
    const float scale = field<float>(base, m + 0x2C);
    if (!std::isfinite(px) || !std::isfinite(scale) || scale <= 0.0f || scale > 1000.0f) {
        return false;
    }
    // The rotation rows (read_live_moby_whole says what they are): a moby without usable ones is
    // read there.
    const float r0x = field<float>(base, m + 0xC0), r0y = field<float>(base, m + 0xC4);
    const float r0z = field<float>(base, m + 0xC8);
    const float r1x = field<float>(base, m + 0xD0), r1y = field<float>(base, m + 0xD4);
    const float r1z = field<float>(base, m + 0xD8);
    const float r2x = field<float>(base, m + 0xE0), r2y = field<float>(base, m + 0xE4);
    const float r2z = field<float>(base, m + 0xE8);
    const auto usable = [](float x, float y, float z) {
        return std::isfinite(x) && std::isfinite(y) && std::isfinite(z)
            && x * x + y * y + z * z > 1.0e-6f;
    };
    if (!usable(r0x, r0y, r0z) || !usable(r1x, r1y, r1z) || !usable(r2x, r2y, r2z)) {
        return read_live_moby_whole(ram, m, live);
    }
    live.address = m;
    live.class_id = field<std::int16_t>(base, m + 0xA6);
    live.occlusion = field<std::uint16_t>(base, m + 0x36);
    const float sx = field<float>(base, m), sy = field<float>(base, m + 4);
    const float sz = field<float>(base, m + 8), sr = field<float>(base, m + 0xC);
    if (sr > 0 && std::isfinite(sx) && std::isfinite(sy) && std::isfinite(sz)
        && std::isfinite(sr)) {
        // A division by 1024, as a product: a power of two, so the same number.
        constexpr float kUnit = 1.0f / 1024.0f;
        live.world_sphere[0] = sx * kUnit;
        live.world_sphere[1] = sy * kUnit;
        live.world_sphere[2] = sz * kUnit;
        live.world_sphere[3] = sr * kUnit;
    }
    float* const out = live.matrix.data();
    out[0] = r0x * scale;
    out[1] = r0y * scale;
    out[2] = r0z * scale;
    out[3] = 0.0f;
    out[4] = r1x * scale;
    out[5] = r1y * scale;
    out[6] = r1z * scale;
    out[7] = 0.0f;
    out[8] = r2x * scale;
    out[9] = r2y * scale;
    out[10] = r2z * scale;
    out[11] = 0.0f;
    out[12] = px;
    out[13] = py;
    out[14] = pz;
    out[15] = 1.0f;
    return true;
}

}  // namespace

std::optional<host::LiveMoby> read_live_moby(std::span<const std::uint8_t> ram, std::uint32_t m) {
    std::optional<host::LiveMoby> live(std::in_place);
    if (!read_live_moby_into(ram, m, *live)) {
        live.reset();
    }
    return live;
}

std::optional<std::uint8_t> moby_distance_fade(
    std::span<const std::uint8_t> ram, std::uint32_t moby, const host::GameState& state
) {
    return host::moby_proc_distance_fade(ram, moby, state);
}

host::GameState read_camera_state(std::span<const std::uint8_t> ram, const GameAddresses& a) {
    host::GameState s;
    s.camera_position = vec3(ram, a.camera_position);
    // Camera block +0x180 is the active UpdateCam pointer; the eye is at +0x140.
    // The default follow record (id +0x86 == 0) owns FollowCamState at +0x70,
    // whose +0x40 focus is eased by follow_cam_focus_velocity/follow_camera_springs.
    // Other camera records have different saved-state layouts: never interpret them as follow data.
    const auto record = at<std::uint32_t>(ram, a.camera_position + 0x40) & 0x1FFFFFFFu;
    if (record != 0 && record + 0xA0 <= ram.size() && at<std::int16_t>(ram, record + 0x86) == 0) {
        const auto saved = at<std::uint32_t>(ram, record + 0x70) & 0x1FFFFFFFu;
        if (saved != 0 && saved + 0x50 <= ram.size()) {
            const auto focus = vec3(ram, saved + 0x40);
            if (std::all_of(focus.begin(), focus.end(), [](float v) {
                    return std::isfinite(v) && std::abs(v) < 1000000.f;
                })) {
                s.camera_target = focus;
                s.camera_target_id = (std::uint64_t(record) << 32) | saved;
            }
        }
    }
    s.forward = vec3(ram, a.camera_rows);
    // What MobyProc loads (game/common/moby_proc.h): the view matrix at the camera block (the eye's
    // +0x140 back), whose third column the depth takes, the near plane at the view context's
    // +0xA0, and the cap on the draw distance 0x10 past the moby table's end pointer (D_0015FF30
    // in the boot program, gp-0x6CD0; each level's copy reads its own as far past its table's).
    host::GameState::MobyView moby_view;
    const std::uint32_t view = a.camera_position - 0x140;
    for (int i = 0; i < 3; ++i) {
        moby_view.depth_axis[static_cast<std::size_t>(i)] = at<float>(ram, view + 0x08 + 0x10 * i);
    }
    moby_view.near_plane = at<float>(ram, a.view_context + 0xA0);
    moby_view.draw_cap = at<std::int32_t>(ram, a.moby_end + 0x10);
    s.moby_view = moby_view;
    s.left = vec3(ram, a.camera_rows + 0x10);
    s.up = vec3(ram, a.camera_rows + 0x20);

    const float tx = at<float>(ram, a.view_context + 0xB0);
    const float ty = at<float>(ram, a.view_context + 0xB4);
    if (tx > 0.05f && tx < 10.0f) {
        s.tan_half_fov_x = tx;
        s.tan_half_fov_y = ty > 0.05f && ty < 10.0f ? ty : tx * a.vertical_factor;
    }
    const float fx = at<float>(ram, a.view_context + 0xC0) * 32.0f;
    const float fy = at<float>(ram, a.view_context + 0xD4) * 32.0f;
    if (fx > 16.0f && fx < 4096.0f && fy > 16.0f && fy < 4096.0f) {
        s.focal_x = fx;
        s.focal_y = fy;
    }

    // UpdateFog (func_001F2930): the colour as three words at +0x230, then near and far depth
    // at +0x218 and +0x21C, near and far F at +0x228 and +0x22C.
    for (int c = 0; c < 3; ++c) {
        s.fog_colour[c] = static_cast<float>(at<std::uint32_t>(ram, a.view_context + 0x230 + 4 * c) & 0xFF) / 255.0f;
    }
    s.fog_near = at<float>(ram, a.view_context + 0x218);
    s.fog_far = at<float>(ram, a.view_context + 0x21C);
    s.fog_near_f = at<float>(ram, a.view_context + 0x228);
    s.fog_far_f = at<float>(ram, a.view_context + 0x22C);

    // The level settings' background colour (the gameplay file's first record), which the gameplay
    // loader puts at +0x23C, +0x240 and +0x244 as three words and hands to SetBackgroundColor:
    // the RGBAQ of the frame's clear packet. The edges of the sky show it.
    std::array<float, 3> background{};
    for (int c = 0; c < 3; ++c) {
        background[c] =
            static_cast<float>(at<std::uint32_t>(ram, a.view_context + 0x23C + 4 * c) & 0xFF)
            / 255.0f;
    }
    s.background_colour = background;
    return s;
}

std::optional<host::MobyTable> moby_table(
    std::span<const std::uint8_t> ram, const GameAddresses& a
) {
    // The table starts at the word before moby_first (the mobys the level places, the hero first);
    // moby_first itself is where the spawned ones begin.
    auto first = openrac_guest_ram_address_for_size(
        at<std::uint32_t>(ram, a.moby_first), static_cast<std::uint32_t>(ram.size())
    );
    const auto end = openrac_guest_ram_address_for_size(
        at<std::uint32_t>(ram, a.moby_end), static_cast<std::uint32_t>(ram.size())
    );
    const auto start = openrac_guest_ram_address_for_size(
        at<std::uint32_t>(ram, a.moby_first - 4), static_cast<std::uint32_t>(ram.size())
    );
    if (start != 0 && start < first && (first - start) % 0x100 == 0) {
        first = start;
    }
    if (first == 0 || end <= first || end > ram.size() || (end - first) % 0x100 != 0) {
        return std::nullopt;
    }
    return host::MobyTable{first, end};
}

host::GameState read_game_state(std::span<const std::uint8_t> ram, const GameAddresses& a) {
    host::GameState s = read_camera_state(ram, a);
    const std::optional<host::MobyTable> table = moby_table(ram, a);
    if (!table) {
        return s;
    }
    const std::uint32_t first = table->first, end = table->end;
    s.mobys.reserve((end - first) / 0x100);
    s.moby_gates.resize((end - first) / 0x100);
    const std::uint8_t* const base = ram.data();
    // The table is some 230 KB and the list it is read into some 90 KB, neither in the cache after
    // the game's update: each moby's two halves and its place in the list are asked for a few
    // mobys ahead (common/prefetch.h).
    constexpr std::uint32_t kAhead = 4 * 0x100;
    constexpr std::size_t kPlacesAhead = 4;
    for (std::uint32_t m = first; m < end; m += 0x100) {
        if (m + kAhead < end) {
            prefetch(ram.data() + m + kAhead);
            prefetch(ram.data() + m + kAhead + 0x80);
        }
        if (s.mobys.size() + kPlacesAhead < s.mobys.capacity()) {
            prefetch_for_write(s.mobys.data() + s.mobys.size() + kPlacesAhead);
        }
        // A state with its sign bit set is no moby any more: 0xFD a deleted moby of the level's own
        // (its slot is never used again, and it keeps its last position: a bolt picked up), 0xFE a
        // deleted spawned one, 0xFF the end of the used part. The game's own loops skip them by the
        // sign (the update's activity gate, MobyBuildMatrix, the groups' counts).
        const auto state = at<std::uint8_t>(ram, m + 0x20);
        if (state >= 0x80) {
            continue;
        }
        if (const auto centre = nanotech_centre(ram, m, state)) {
            s.nanotech_orbs.push_back(*centre);
        }
        if (!read_live_moby_into(ram, m, s.mobys.emplace_back())) {
            s.mobys.pop_back();
            continue;
        }
        host::MobyGate& gate = s.moby_gates[s.mobys.size() - 1];
        gate.sphere[0] = field<float>(base, m);
        gate.sphere[1] = field<float>(base, m + 4);
        gate.sphere[2] = field<float>(base, m + 8);
        gate.sphere[3] = field<float>(base, m + 0xC);
        gate.draw_distance = field<std::int16_t>(base, m + 0x32);
        gate.mode = field<std::uint8_t>(base, m + 0x34);
    }
    s.moby_gates.resize(s.mobys.size());
    return s;
}

namespace {

// `from` to the end of the empty `to`. The records are another processor's, none of them in the
// cache, and the list they go to is new: both are asked for two steps of four lines ahead.
template <typename T>
void append_ahead(std::vector<T>& to, std::span<const T> from) {
    constexpr std::size_t kLine = 128;
    constexpr std::size_t kLines = 4;
    constexpr std::size_t kStep = kLines * kLine / sizeof(T);
    to.reserve(from.size());
    const auto* const in = reinterpret_cast<const std::uint8_t*>(from.data());
    const auto* const out = reinterpret_cast<const std::uint8_t*>(to.data());
    for (std::size_t at = 0; at < from.size(); at += kStep) {
        const std::size_t ahead = (at + 2 * kStep) * sizeof(T);
        if (ahead < from.size_bytes()) {
            for (std::size_t line = 0; line < kLines; ++line) {
                prefetch(in + ahead + line * kLine);
                prefetch_for_write(out + ahead + line * kLine);
            }
        }
        const std::size_t count = std::min(kStep, from.size() - at);
        to.insert(to.end(), from.begin() + at, from.begin() + at + count);
    }
}

}  // namespace

std::optional<host::GameState> read_game_state_ahead(
    std::span<const std::uint8_t> ram, const GameAddresses& a, const host::MobysAhead& ahead
) {
    if (moby_table(ram, a) != ahead.table || ahead.gates.size() != ahead.mobys.size()) {
        return std::nullopt;
    }
    std::optional<host::GameState> read(read_camera_state(ram, a));
    host::GameState& s = *read;
    append_ahead(s.mobys, ahead.mobys);
    append_ahead(s.moby_gates, ahead.gates);
    // In the table's order, as read_game_state comes to them.
    for (const host::MobyLeft& left : ahead.left) {
        if ((left.what & host::kMobyLeftNanotech) != 0) {
            const auto state = static_cast<std::uint8_t>(left.state);
            if (const auto centre = nanotech_centre(ram, left.address, state)) {
                s.nanotech_orbs.push_back(*centre);
            }
        }
        if ((left.what & host::kMobyLeftRead) != 0) {
            host::LiveMoby live;
            if (left.index >= s.mobys.size() || !read_live_moby_into(ram, left.address, live)) {
                return std::nullopt;
            }
            s.mobys[left.index] = live;
        }
    }
    return read;
}

std::uint32_t shown_chain(std::span<const std::uint8_t> ram, const GameAddresses& a) {
    const auto building = at<std::uint32_t>(ram, a.chain_index) & 1;
    return at<std::uint32_t>(ram, a.chain_bases + 4 * (1 - building));
}

/*
 * NTSC-U (SCUS-97199): the same globals, each found from PAL's by the version map
 * (port/tools/versionmap): the address the same instruction of the same function forms in that
 * version's program. The vertical factor is PAL's, not yet measured on NTSC-U.
 */
const GameAddresses kRac1Ntsc{0x00187080, 0x00187290, 0x0018CD00, 0x0015FF1C, 0x0015FF20, 0.756f, 0x00160EF8, 0x00160F10};
const GameAddresses kRac1NtscLevels[19] = {
    {0x00166DC0, 0x00166FD0, 0x0016CA40, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 0
    {0x00167240, 0x00167450, 0x0016CEC0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 1
    {0x001673C0, 0x001675D0, 0x0016D040, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 2
    {0x00166EC0, 0x001670D0, 0x0016CB40, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 3
    {0x00166F40, 0x00167150, 0x0016CBC0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 4
    {0x001671C0, 0x001673D0, 0x0016CE40, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 5
    {0x00167540, 0x00167750, 0x0016D1C0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 6
    {0x00166E40, 0x00167050, 0x0016CAC0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 7
    {0x001675C0, 0x001677D0, 0x0016D240, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 8
    {0x00166F40, 0x00167150, 0x0016CBC0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 9
    {0x00167240, 0x00167450, 0x0016CEC0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 10
    {0x001677C0, 0x001679D0, 0x0016D440, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 11
    {0x00167240, 0x00167450, 0x0016CEC0, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 12
    {0x001670C0, 0x001672D0, 0x0016CD40, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 13
    {0x001674C0, 0x001676D0, 0x0016D140, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 14
    {0x001673C0, 0x001675D0, 0x0016D040, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 15
    {0x001671C0, 0x001673D0, 0x0016CE40, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 16
    {0x001676C0, 0x001678D0, 0x0016D340, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 17
    {0x001677C0, 0x001679D0, 0x0016D440, 0x0015FFDC, 0x0015FFE0, 0.756f, 0x001611B8, 0x001611D0},  // 18
};

}  // namespace openrac::game::rac1

#include "game/rac1/profile_rac1-jp.h"
#include "game/rac1/profile_rac1-pal1.h"

namespace openrac::game::rac1 {

const GameAddresses& rac1_addresses(std::string_view game, int level) {
    // Each disc's tables: PAL v2.00's above, NTSC-U's, and the two releases built from PAL v2.00's C
    // (profile_rac1-pal1.h, profile_rac1-jp.h, written by port/tools/hostgen/release_rac1.py).
    const GameAddresses* boot = &kRac1Pal;
    std::span<const GameAddresses> levels(kRac1PalLevels);
    if (game == "rac1-ntsc") {
        boot = &kRac1Ntsc;
        levels = kRac1NtscLevels;
    } else if (game == "rac1-pal1") {
        boot = &kRac1Pal1;
        levels = kRac1Pal1Levels;
    } else if (game == "rac1-jp") {
        boot = &kRac1Jp;
        levels = kRac1JpLevels;
    }
    if (level >= 0 && static_cast<std::size_t>(level) < levels.size()) {
        return levels[level];
    }
    return *boot;
}

const GameAddresses& rac1_pal_addresses(std::span<const std::uint8_t> ram) {
    const auto level = at<std::int32_t>(ram, 0x0015EE84);
    return level >= 0 && static_cast<std::size_t>(level) < std::size(kRac1PalLevels)
               ? kRac1PalLevels[level]
               : kRac1Pal;
}

bool load_memory(const std::filesystem::path& path, std::vector<std::uint8_t>& out, std::string& error) {
    std::ifstream f(path, std::ios::binary);
    out.assign(std::istreambuf_iterator<char>(f), {});
    if (out.size() != GUEST_RAM_SIZE && out.size() != GUEST_RAM_EXPANDED_SIZE) {
        error = std::format(
            "{}: memory picture is {} bytes; expected a 16 MiB multiple from {} through {}",
            path.string(),
            out.size(),
            GUEST_RAM_SIZE,
            GUEST_RAM_EXPANDED_SIZE
        );
        return false;
    }
    return true;
}

}  // namespace openrac::game::rac1
