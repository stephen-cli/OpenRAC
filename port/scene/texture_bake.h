// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#pragma once

// A level's textures baked: every texture of a level decoded once and kept in one file beside the
// level's own (textures.baked), with what the loader learns from a texture's texels (its size,
// whether it is translucent, its material identity).
//
// For a system whose memory is a fixed share (the PS3), where a level's texels are let go between
// its read and its upload (LevelData::deferred_images): there a PNG was decoded twice a load, 2.2 s
// each for Kerwan's on the console. With the file the read decodes nothing and the upload reads
// each texture's texels from it in turn.
//
// The file is made by the load that finds none, and is the same bytes from any system that makes
// it (docs/port/BAKED_LEVELS.md): a file header, each texture's texels, then the index and a footer
// that says where the index is, their numbers big-endian. A texture of 256 colours or fewer is kept as a palette and a byte a
// texel, as most of a PlayStation 2 game's were made; any other as its RGBA texels. An entry is
// its source file's by the file's path from the level's folder and its size; a load that finds one of its textures missing
// from the file removes the file, and the next load makes it again.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "renderer/textures/texture.h"

namespace openrac::scene {

class TextureBake {
public:
    struct Entry {
        std::string key;  // the texture's file, from the level's folder, with forward slashes
        std::uint64_t source_bytes = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        bool translucent = false;
        std::uint16_t colours = 0;  // of its palette; 0: RGBA texels
        std::string identity;       // materials::texture_identity of its texels
        std::uint64_t offset = 0;
        std::uint32_t bytes = 0;
    };

    explicit TextureBake(std::filesystem::path file);
    ~TextureBake();
    TextureBake(const TextureBake&) = delete;
    TextureBake& operator=(const TextureBake&) = delete;

    // Reads the file's index. False when there is no file or it is not a whole one of this
    // format: begin() then starts a new one.
    bool open();

    // The entry of the texture file `path` (as LevelData::image_paths has it) of `source_bytes`
    // bytes; -1 when the file has none.
    int find(const std::string& path, std::uint64_t source_bytes) const;
    const Entry& entry(int index) const { return m_entries[static_cast<std::size_t>(index)]; }

    // The texels of an entry, read from the file; empty when they cannot be read.
    renderer::Rgba8Image read(int index) const;

    // Starts the file again, in place: until finish() writes its footer it is no file to open().
    bool begin();
    bool making() const { return m_out != nullptr; }
    // Adds a texture to the file being made and returns its entry; -1 when its file is not under
    // the level's folder, or it could not be written (the file is then given up).
    int add(
        const std::string& path,
        std::uint64_t source_bytes,
        const renderer::Rgba8Image& image,
        bool translucent,
        const std::string& identity
    );
    // Writes the index and the footer; false when it failed.
    bool finish();

    // A texture the file should have had was not in it: the file is removed when this goes (the
    // level's other textures are read from it until then), and the next load makes it again.
    void missed() { m_missed = true; }
    void remove();

    std::size_t size() const { return m_entries.size(); }
    std::uint64_t file_bytes() const { return m_file_bytes; }

private:
    void give_up();
    // `path` as the file's keys are: from the level's folder; empty when it is not under it.
    std::string key_in_file(const std::string& path) const;

    std::filesystem::path m_file;
    std::vector<Entry> m_entries;
    std::FILE* m_out = nullptr;
    std::uint64_t m_out_at = 0;
    std::uint64_t m_file_bytes = 0;
    bool m_missed = false;
    // The file open for read(), kept between reads: the upload reads the textures in the file's
    // order.
    mutable std::mutex m_read_lock;
    mutable std::FILE* m_in = nullptr;
};

}  // namespace openrac::scene
