// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#pragma once

// A level's read baked: what load_level() makes of a level's files (its geometry, models,
// materials, placements, lights and visibility grid), kept whole in one file beside them
// (level.baked) by the first load, for the later ones to read back in place of parsing glTF and
// JSON. On the console Kerwan's files took 10 seconds to read that way.
//
// For a system whose memory is a fixed share (the PS3), with the level's textures baked beside it
// (scene/texture_bake.h): the images here are the sizes and the entries of that file. The file is
// the same bytes from any system that makes it (docs/port/BAKED_LEVELS.md has every field): its
// numbers are big-endian, its texture paths from the level's folder. Its header carries a
// signature of what it was made from (level_bake_signature), and a file of another is made again.
// It is written in place and is whole once its footer is.

#include <filesystem>
#include <string>

#include "scene/level.h"

namespace openrac::scene {

// What a level's bake was made from: the manifest's version and the sizes of the level's files
// whose content it holds, the textures' baked file among them. Empty when one of them is missing.
std::string level_bake_signature(
    const std::filesystem::path& dir,
    const std::string& manifest_version,
    const std::string& placements_file
);

// Whether `level`, as load_level() left it, is one the file can hold: nothing in it that a mod,
// a texture pack or another game's export adds.
bool level_bake_holds(const LevelData& level);

// Reads dir's level.baked into `out` when it is whole and of `signature`. `out` is as
// load_level() has it before the level's files are read, its geometry's room reserved; false
// leaves it so.
bool read_level_bake(const std::filesystem::path& dir, const std::string& signature, LevelData& out);

// Writes `level` to dir's level.baked. False when it could not be written whole.
bool write_level_bake(
    const std::filesystem::path& dir, const std::string& signature, const LevelData& level
);

}  // namespace openrac::scene
