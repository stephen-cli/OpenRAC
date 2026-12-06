// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/texture_bake.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <system_error>

namespace openrac::scene {

namespace {

constexpr std::uint32_t kMagic = 0x4F525458;  // "ORTX"
constexpr std::uint32_t kDone = 0x444F4E45;   // "DONE"
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kMostColours = 256;
// No texture file's path or identity is longer; a longer one in an index is not an index.
constexpr std::uint32_t kLongestText = 4096;

bool put(std::FILE* file, const void* bytes, std::size_t count) {
    return count == 0 || std::fwrite(bytes, 1, count, file) == count;
}

template <typename T>
bool put(std::FILE* file, const T& value) {
    return put(file, &value, sizeof value);
}

bool put(std::FILE* file, const std::string& text) {
    return put(file, static_cast<std::uint32_t>(text.size())) && put(file, text.data(), text.size());
}

bool get(std::FILE* file, void* bytes, std::size_t count) {
    return count == 0 || std::fread(bytes, 1, count, file) == count;
}

template <typename T>
bool get(std::FILE* file, T& value) {
    return get(file, &value, sizeof value);
}

bool get(std::FILE* file, std::string& text) {
    std::uint32_t size = 0;
    if (!get(file, size) || size > kLongestText) {
        return false;
    }
    text.resize(size);
    return get(file, text.data(), size);
}

// The image as a palette and a byte a texel, when it has 256 colours or fewer: the palette's
// colours in `palette` (four bytes each, as the image's), the texels in `texels`.
bool as_palette(
    const renderer::Rgba8Image& image, std::vector<std::uint8_t>& palette,
    std::vector<std::uint8_t>& texels
) {
    // The colours found, by a hash of the colour: a slot holds a colour's number plus one.
    constexpr std::size_t kSlots = 1024;
    std::array<std::uint16_t, kSlots> slots{};
    std::array<std::uint32_t, kMostColours> colours{};
    std::size_t count = 0;
    const std::size_t texel_count = image.pixels.size() / 4;
    texels.resize(texel_count);
    for (std::size_t i = 0; i < texel_count; ++i) {
        std::uint32_t colour = 0;
        std::memcpy(&colour, &image.pixels[i * 4], 4);
        std::size_t slot = (colour * 0x9E3779B1u) >> 22;
        for (;;) {
            const std::uint16_t held = slots[slot];
            if (held == 0) {
                if (count == kMostColours) {
                    return false;
                }
                colours[count] = colour;
                slots[slot] = static_cast<std::uint16_t>(++count);
                texels[i] = static_cast<std::uint8_t>(count - 1);
                break;
            }
            if (colours[held - 1u] == colour) {
                texels[i] = static_cast<std::uint8_t>(held - 1u);
                break;
            }
            slot = (slot + 1) % kSlots;
        }
    }
    palette.resize(count * 4);
    std::memcpy(palette.data(), colours.data(), count * 4);
    return true;
}

}  // namespace

TextureBake::TextureBake(std::filesystem::path file) : m_file(std::move(file)) {}

TextureBake::~TextureBake() {
    give_up();
    if (m_in != nullptr) {
        std::fclose(m_in);
        m_in = nullptr;
    }
    // A file that lacked one of the level's textures is made again by the next load.
    if (m_missed) {
        remove();
    }
}

bool TextureBake::open() {
    m_entries.clear();
    std::FILE* file = std::fopen(m_file.string().c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    bool whole = false;
    std::uint32_t magic = 0, version = 0, count = 0, done = 0;
    std::uint64_t index_at = 0;
    const long footer = static_cast<long>(sizeof index_at + sizeof count + sizeof done);
    if (get(file, magic) && get(file, version) && magic == kMagic && version == kVersion
        && std::fseek(file, -footer, SEEK_END) == 0) {
        const long end = std::ftell(file);
        if (get(file, index_at) && get(file, count) && get(file, done) && done == kDone
            && end > 0 && index_at <= static_cast<std::uint64_t>(end)
            && std::fseek(file, static_cast<long>(index_at), SEEK_SET) == 0) {
            m_file_bytes = static_cast<std::uint64_t>(end) + static_cast<std::uint64_t>(footer);
            m_entries.resize(count);
            whole = true;
            for (Entry& e : m_entries) {
                std::uint8_t translucent = 0;
                if (!get(file, e.key) || !get(file, e.source_bytes) || !get(file, e.width)
                    || !get(file, e.height) || !get(file, translucent) || !get(file, e.colours)
                    || !get(file, e.identity) || !get(file, e.offset) || !get(file, e.bytes)
                    || e.width <= 0 || e.height <= 0 || e.colours > kMostColours
                    || e.offset + e.bytes > index_at) {
                    whole = false;
                    break;
                }
                e.translucent = translucent != 0;
            }
        }
    }
    std::fclose(file);
    if (!whole) {
        m_entries.clear();
    }
    return whole;
}

int TextureBake::find(const std::string& key, std::uint64_t source_bytes) const {
    for (std::size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].source_bytes == source_bytes && m_entries[i].key == key) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

renderer::Rgba8Image TextureBake::read(int index) const {
    if (index < 0 || static_cast<std::size_t>(index) >= m_entries.size() || making()) {
        return {};
    }
    const Entry& e = m_entries[static_cast<std::size_t>(index)];
    const std::lock_guard<std::mutex> hold(m_read_lock);
    if (m_in == nullptr) {
        m_in = std::fopen(m_file.string().c_str(), "rb");
        if (m_in == nullptr) {
            return {};
        }
    }
    renderer::Rgba8Image image(e.width, e.height);
    const std::size_t texel_count = image.pixels.size() / 4;
    if (std::fseek(m_in, static_cast<long>(e.offset), SEEK_SET) != 0) {
        return {};
    }
    if (e.colours == 0) {
        if (e.bytes != image.pixels.size() || !get(m_in, image.pixels.data(), e.bytes)) {
            return {};
        }
        return image;
    }
    std::array<std::uint32_t, kMostColours> colours{};
    std::vector<std::uint8_t> texels(texel_count);
    if (e.bytes != e.colours * 4u + texel_count || !get(m_in, colours.data(), e.colours * 4u)
        || !get(m_in, texels.data(), texel_count)) {
        return {};
    }
    for (std::size_t i = 0; i < texel_count; ++i) {
        std::memcpy(&image.pixels[i * 4], &colours[texels[i]], 4);
    }
    return image;
}

bool TextureBake::begin() {
    give_up();
    m_entries.clear();
    m_missed = false;
    {
        const std::lock_guard<std::mutex> hold(m_read_lock);
        if (m_in != nullptr) {
            std::fclose(m_in);
            m_in = nullptr;
        }
    }
    m_out = std::fopen(m_file.string().c_str(), "wb");
    if (m_out == nullptr) {
        return false;
    }
    if (!put(m_out, kMagic) || !put(m_out, kVersion)) {
        give_up();
        return false;
    }
    m_out_at = sizeof kMagic + sizeof kVersion;
    return true;
}

int TextureBake::add(
    const std::string& key,
    std::uint64_t source_bytes,
    const renderer::Rgba8Image& image,
    bool translucent,
    const std::string& identity
) {
    if (m_out == nullptr || image.width <= 0 || image.height <= 0) {
        return -1;
    }
    Entry e;
    e.key = key;
    e.source_bytes = source_bytes;
    e.width = image.width;
    e.height = image.height;
    e.translucent = translucent;
    e.identity = identity;
    e.offset = m_out_at;
    std::vector<std::uint8_t> palette, texels;
    bool written = false;
    if (as_palette(image, palette, texels)) {
        e.colours = static_cast<std::uint16_t>(palette.size() / 4);
        e.bytes = static_cast<std::uint32_t>(palette.size() + texels.size());
        written = put(m_out, palette.data(), palette.size())
                  && put(m_out, texels.data(), texels.size());
    } else {
        e.bytes = static_cast<std::uint32_t>(image.pixels.size());
        written = put(m_out, image.pixels.data(), image.pixels.size());
    }
    if (!written) {
        give_up();
        return -1;
    }
    m_out_at += e.bytes;
    m_entries.push_back(std::move(e));
    return static_cast<int>(m_entries.size() - 1);
}

bool TextureBake::finish() {
    if (m_out == nullptr) {
        return false;
    }
    const std::uint64_t index_at = m_out_at;
    bool written = true;
    for (const Entry& e : m_entries) {
        const std::uint8_t translucent = e.translucent ? 1 : 0;
        written = written && put(m_out, e.key) && put(m_out, e.source_bytes) && put(m_out, e.width)
                  && put(m_out, e.height) && put(m_out, translucent) && put(m_out, e.colours)
                  && put(m_out, e.identity) && put(m_out, e.offset) && put(m_out, e.bytes);
    }
    written = written && put(m_out, index_at)
              && put(m_out, static_cast<std::uint32_t>(m_entries.size())) && put(m_out, kDone);
    const long end = written ? std::ftell(m_out) : -1;
    written = std::fclose(m_out) == 0 && written;
    m_out = nullptr;
    if (!written) {
        m_entries.clear();
        return false;
    }
    m_file_bytes = end > 0 ? static_cast<std::uint64_t>(end) : 0;
    return true;
}

void TextureBake::remove() {
    give_up();
    {
        const std::lock_guard<std::mutex> hold(m_read_lock);
        if (m_in != nullptr) {
            std::fclose(m_in);
            m_in = nullptr;
        }
    }
    m_entries.clear();
    std::error_code error;
    std::filesystem::remove(m_file, error);
}

void TextureBake::give_up() {
    // What was written has no footer: open() takes it for no file.
    if (m_out != nullptr) {
        std::fclose(m_out);
        m_out = nullptr;
    }
}

}  // namespace openrac::scene
