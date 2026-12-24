// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// ShrubProc's choice of what to draw of each shrub (NTSC-U boot 0x228BE8; each level program has
// the same code at other addresses), replayed from the game's memory: which instances it culls,
// the alpha it draws each mesh at, and the billboards it draws in place of the far ones, with the
// sprites' corners. Nothing here draws.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "game/common/profile.h"
#include "game/rac1/game_state.h"

namespace openrac::game::rac1 {

/**
 * The class pointer table ShrubProc walks (the decomp's shrub_class_table) in the program
 * loaded: `level` 0..18, or the boot program's for any other.
 */
std::uint32_t shrub_class_table(bool ntsc, int level);

/**
 * The arithmetic ShrubProc's tests are worked out in. Console is the PS2's own, bit for bit, in
 * integers. Host is the host's floating point: the same tests and fades, and an instance within a
 * rounding of an edge may be judged a tick apart from the console. The PS3 pays milliseconds a
 * tick for the integers, so it takes Host.
 */
enum class ShrubArithmetic { Console, Host };
#if defined(__lv2ppu__)
inline constexpr ShrubArithmetic kShrubArithmetic = ShrubArithmetic::Host;
#else
inline constexpr ShrubArithmetic kShrubArithmetic = ShrubArithmetic::Console;
#endif

/**
 * ShrubProc for the frame: one entry per shrub instance, in the game's instance order (the
 * loader's, the export's), seen from the camera in `a`'s blocks. Empty when the shrub globals or
 * `class_table` are not usable.
 */
std::vector<host::ShrubDraw> shrub_proc(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table,
    ShrubArithmetic arithmetic = kShrubArithmetic
);

/**
 * What ShrubProc loads of the camera before it walks the classes (the eye, the view matrix's
 * rows, the view context's planes, the draw distance cap), as it is in `a`'s blocks now. The
 * game's world renderers leave it there; a menu drawn later in the tick sets its own.
 */
host::ShrubView shrub_view(std::span<const std::uint8_t> ram, const GameAddresses& a);

/** ShrubProc for the frame seen from `view` (shrub_view), read when the world was drawn. */
std::vector<host::ShrubDraw> shrub_proc(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table,
    const host::ShrubView& view, ShrubArithmetic arithmetic = kShrubArithmetic
);

#if defined(__lv2ppu__)
/**
 * The walk in the host's floats given to the scene's SPU (scene/cell/worker.h) for the frame seen
 * from `view`, while the game's thread goes on with the tick: asked when the game's world renderers
 * have the camera (GameProfile::shrub_view), taken by queued_shrub_proc. Nothing is queued when
 * there is no SPU or no usable shrub globals.
 */
void queue_shrub_proc(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table,
    const host::ShrubView& view
);

/**
 * The walk queue_shrub_proc gave the SPU, when it was asked of this level, program and camera and
 * the SPU answered: what shrub_proc in the host's floats gives. None otherwise (the PPU walks).
 */
std::optional<std::vector<host::ShrubDraw>> queued_shrub_proc(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table,
    const host::ShrubView& view
);
#endif

}  // namespace openrac::game::rac1
