// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/level_bake.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

namespace openrac::scene {

namespace {

constexpr std::uint32_t kMagic = 0x4F524C56;  // "ORLV"
constexpr std::uint32_t kDone = 0x444F4E45;   // "DONE"
constexpr std::uint32_t kVersion = 1;
constexpr std::uint32_t kLongestText = 4096;

// The records written as they lie in memory.
static_assert(std::is_trivially_copyable_v<Vertex>);
static_assert(std::is_trivially_copyable_v<Primitive>);
static_assert(std::is_trivially_copyable_v<Instance>);
static_assert(std::is_trivially_copyable_v<LevelData::ShrubRelight>);

// The sizes of those records: a build that lays one out otherwise does not read the file.
constexpr std::uint32_t kRecordSizes[] = {
    sizeof(Vertex),
    sizeof(Primitive),
    sizeof(Instance),
    sizeof(LevelData::ShrubRelight),
    sizeof(Material),
    sizeof(std::size_t),
};

class Writer {
public:
    explicit Writer(std::FILE* file) : m_file(file) {}

    bool ok() const { return m_ok; }

    void bytes(const void* from, std::size_t count) {
        m_ok = m_ok && (count == 0 || std::fwrite(from, 1, count, m_file) == count);
    }

    template <typename T>
    void value(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&v, sizeof v);
    }

    void text(const std::string& s) {
        value(static_cast<std::uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }

    template <typename T>
    void records(const std::vector<T>& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        value(static_cast<std::uint64_t>(v.size()));
        bytes(v.data(), v.size() * sizeof(T));
    }

    void flags(const std::vector<bool>& v) {
        value(static_cast<std::uint64_t>(v.size()));
        for (const bool flag : v) {
            value(static_cast<std::uint8_t>(flag ? 1 : 0));
        }
    }

    template <typename T>
    void optional(const std::optional<T>& v) {
        value(static_cast<std::uint8_t>(v ? 1 : 0));
        value(v ? *v : T{});
    }

private:
    std::FILE* m_file;
    bool m_ok = true;
};

class Reader {
public:
    Reader(std::FILE* file, std::uint64_t file_bytes) : m_file(file), m_left(file_bytes) {}

    bool ok() const { return m_ok; }

    void bytes(void* to, std::size_t count) {
        if (!m_ok || count > m_left || (count != 0 && std::fread(to, 1, count, m_file) != count)) {
            m_ok = false;
            return;
        }
        m_left -= count;
    }

    template <typename T>
    void value(T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&v, sizeof v);
    }

    void text(std::string& s) {
        std::uint32_t size = 0;
        value(size);
        if (!m_ok || size > kLongestText) {
            m_ok = false;
            return;
        }
        s.resize(size);
        bytes(s.data(), size);
    }

    // How many of a record of `size` bytes follow: no more than the file has left.
    std::size_t count(std::size_t size) {
        std::uint64_t n = 0;
        value(n);
        if (!m_ok || n > m_left / std::max<std::size_t>(size, 1)) {
            m_ok = false;
            return 0;
        }
        return static_cast<std::size_t>(n);
    }

    // Into a vector's own room when it has it (the geometry's, reserved with room to spare).
    template <typename T>
    void records(std::vector<T>& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const std::size_t n = count(sizeof(T));
        if (!m_ok) {
            return;
        }
        v.resize(n);
        bytes(v.data(), n * sizeof(T));
    }

    void flags(std::vector<bool>& v) {
        const std::size_t n = count(1);
        v.assign(n, false);
        for (std::size_t i = 0; m_ok && i < n; ++i) {
            std::uint8_t flag = 0;
            value(flag);
            v[i] = flag != 0;
        }
    }

    template <typename T>
    void optional(std::optional<T>& v) {
        std::uint8_t has = 0;
        T held{};
        value(has);
        value(held);
        v = has != 0 ? std::optional<T>(held) : std::nullopt;
    }

private:
    std::FILE* m_file;
    std::uint64_t m_left;
    bool m_ok = true;
};

void put(Writer& w, const Material& m) {
    w.value(m.image);
    w.value(m.metal);
    w.value(m.cutout);
    w.value(m.blend);
    w.value(m.clamp_s);
    w.value(m.clamp_t);
    w.value(m.colour);
    w.value(m.emission);
    w.value(m.authored_emission);
    w.optional(m.bake_intensity);
    w.optional(m.bake_mesh_rgb);
    w.value(m.bake_use_cutout);
    w.optional(m.source_slot);
    w.value(m.emission_image);
    w.value(m.emission_vertex_colour);
    w.value(m.average_emission_for_bake);
    w.value(m.emission_contrast);
    w.value(m.diffuse_scale);
    w.text(m.name);
}

void get(Reader& r, Material& m) {
    r.value(m.image);
    r.value(m.metal);
    r.value(m.cutout);
    r.value(m.blend);
    r.value(m.clamp_s);
    r.value(m.clamp_t);
    r.value(m.colour);
    r.value(m.emission);
    r.value(m.authored_emission);
    r.optional(m.bake_intensity);
    r.optional(m.bake_mesh_rgb);
    r.value(m.bake_use_cutout);
    r.optional(m.source_slot);
    r.value(m.emission_image);
    r.value(m.emission_vertex_colour);
    r.value(m.average_emission_for_bake);
    r.value(m.emission_contrast);
    r.value(m.diffuse_scale);
    r.text(m.name);
}

void put(Writer& w, const Model& m) {
    w.text(m.name);
    w.records(m.primitives);
    w.value(m.min);
    w.value(m.max);
    w.value(static_cast<std::uint64_t>(m.bones.size()));
    for (const ModelJoint& bone : m.bones) {
        w.text(bone.name);
        w.value(bone.bind);
        w.value(bone.parent);
    }
    w.value(m.joints);
}

void get(Reader& r, Model& m) {
    r.text(m.name);
    r.records(m.primitives);
    r.value(m.min);
    r.value(m.max);
    m.bones.resize(r.count(sizeof(Mat4)));
    for (ModelJoint& bone : m.bones) {
        r.text(bone.name);
        r.value(bone.bind);
        r.value(bone.parent);
    }
    r.value(m.joints);
}

std::filesystem::path bake_file(const std::filesystem::path& dir) {
    return dir / "level.baked";
}

}  // namespace

std::string level_bake_signature(
    const std::filesystem::path& dir,
    const std::string& manifest_version,
    const std::string& placements_file
) {
    std::string signature = std::format("{}|{}", manifest_version, dir.generic_string());
    for (const char* name : {"manifest.json", placements_file.c_str(), "textures.baked"}) {
        std::error_code error;
        const auto bytes = std::filesystem::file_size(dir / name, error);
        if (error) {
            return {};
        }
        signature += std::format("|{}", static_cast<std::uint64_t>(bytes));
    }
    // The visibility grid is an extension a level may lack.
    std::error_code error;
    const auto grid = std::filesystem::file_size(dir / "pvs.bin", error);
    signature += std::format("|{}", error ? 0 : static_cast<std::uint64_t>(grid));
    return signature;
}

bool level_bake_holds(const LevelData& level) {
    const auto none = [](const auto& pointers) {
        return std::ranges::all_of(pointers, [](const auto& p) { return p == nullptr; });
    };
    return level.overrides.empty() && level.mod_roots.empty() && level.overridden_models == 0
           && level.overridden_images == 0 && level.spins.empty()
           && level.tie_relight_classes.empty() && level.tie_relight.empty()
           && level.tie_slots.empty() && none(level.image_animations) && none(level.image_blocks)
           && level.texture_bake != nullptr && !level.texture_bake->making()
           && level.baked_images.size() == level.images.size()
           && std::ranges::all_of(level.images, [](const renderer::Rgba8Image& image) {
                  return image.pixels.empty();
              });
}

bool write_level_bake(
    const std::filesystem::path& dir, const std::string& signature, const LevelData& level
) {
    std::FILE* file = std::fopen(bake_file(dir).string().c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    Writer w(file);
    w.value(kMagic);
    w.value(kVersion);
    w.value(kRecordSizes);
    w.text(signature);

    w.text(level.game);
    w.value(level.level);
    w.records(level.pvs.grid);
    w.records(level.bake_surfaces);
    w.records(level.vertices);
    w.records(level.indices);
    w.value(static_cast<std::uint64_t>(level.models.size()));
    for (const Model& model : level.models) {
        put(w, model);
    }
    w.value(static_cast<std::uint64_t>(level.materials.size()));
    for (const Material& material : level.materials) {
        put(w, material);
    }
    // An image: its size, its file, its identity and its entry in the textures' baked file.
    w.value(static_cast<std::uint64_t>(level.images.size()));
    for (std::size_t i = 0; i < level.images.size(); ++i) {
        w.value(static_cast<std::int32_t>(level.images[i].width));
        w.value(static_cast<std::int32_t>(level.images[i].height));
        w.text(i < level.image_paths.size() ? level.image_paths[i] : std::string());
        w.text(i < level.image_identities.size() ? level.image_identities[i] : std::string());
        w.value(static_cast<std::int32_t>(level.baked_images[i]));
    }
    // Paths of images that could not be read have no image.
    w.value(static_cast<std::uint64_t>(level.image_paths.size()));
    for (std::size_t i = level.images.size(); i < level.image_paths.size(); ++i) {
        w.text(level.image_paths[i]);
    }
    w.flags(level.deferred_images);
    w.flags(level.translucent_images);
    for (const std::vector<Instance>& layer : level.instances) {
        w.records(layer);
    }
    w.value(static_cast<std::uint64_t>(level.moby_classes.size()));
    for (const auto& [cls, model] : level.moby_classes) {
        w.value(static_cast<std::int32_t>(cls));
        w.value(model.first);
        w.value(static_cast<std::uint8_t>(model.second ? 1 : 0));
    }
    for (const std::vector<float>& layer : level.draw_distances) {
        w.records(layer);
    }
    w.records(level.shrub_billboards);
    w.records(level.light_colours);
    w.records(level.shrub_relight_classes);
    w.records(level.shrub_relight);
    w.records(level.light_sets);
    w.value(level.background);
    w.value(static_cast<std::int32_t>(level.sky_panorama.width));
    w.value(static_cast<std::int32_t>(level.sky_panorama.height));
    w.records(level.sky_panorama.pixels);
    w.value(level.bounds_min);
    w.value(level.bounds_max);
    w.value(level.missing_images);
    w.value(level.variant_image);
    w.records(level.variant_images);
    w.value(kDone);

    const bool written = std::fclose(file) == 0 && w.ok();
    return written;
}

bool read_level_bake(
    const std::filesystem::path& dir, const std::string& signature, LevelData& out
) {
    if (signature.empty() || out.texture_bake == nullptr || out.texture_bake->making()) {
        return false;
    }
    std::error_code error;
    const auto file_bytes = std::filesystem::file_size(bake_file(dir), error);
    if (error) {
        return false;
    }
    std::FILE* file = std::fopen(bake_file(dir).string().c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    // The footer first: a file cut short is no file.
    std::uint32_t done = 0;
    bool whole = std::fseek(file, -static_cast<long>(sizeof done), SEEK_END) == 0
                 && std::fread(&done, 1, sizeof done, file) == sizeof done && done == kDone
                 && std::fseek(file, 0, SEEK_SET) == 0;
    LevelData read;
    // The geometry in the room load_level() reserved for it.
    read.vertices = std::move(out.vertices);
    read.indices = std::move(out.indices);
    if (whole) {
        Reader r(file, static_cast<std::uint64_t>(file_bytes));
        std::uint32_t magic = 0, version = 0;
        std::remove_const_t<decltype(kRecordSizes)> sizes{};
        std::string made_from;
        r.value(magic);
        r.value(version);
        r.value(sizes);
        r.text(made_from);
        whole = r.ok() && magic == kMagic && version == kVersion
                && std::equal(std::begin(sizes), std::end(sizes), std::begin(kRecordSizes))
                && made_from == signature;
        if (whole) {
            r.text(read.game);
            r.value(read.level);
            r.records(read.pvs.grid);
            r.records(read.bake_surfaces);
            r.records(read.vertices);
            r.records(read.indices);
            read.models.resize(r.count(1));
            for (Model& model : read.models) {
                get(r, model);
            }
            read.materials.resize(r.count(1));
            for (Material& material : read.materials) {
                get(r, material);
            }
            const std::size_t images = r.count(1);
            read.images.resize(images);
            read.image_paths.resize(images);
            read.image_identities.resize(images);
            read.baked_images.resize(images);
            for (std::size_t i = 0; r.ok() && i < images; ++i) {
                std::int32_t width = 0, height = 0, baked = -1;
                r.value(width);
                r.value(height);
                r.text(read.image_paths[i]);
                r.text(read.image_identities[i]);
                r.value(baked);
                read.images[i].width = width;
                read.images[i].height = height;
                read.baked_images[i] = baked;
                // An entry the textures' file does not have is another file's.
                if (baked >= static_cast<std::int32_t>(out.texture_bake->size())) {
                    whole = false;
                }
            }
            const std::size_t paths = r.count(1);
            if (paths >= images) {
                read.image_paths.resize(paths);
                for (std::size_t i = images; r.ok() && i < paths; ++i) {
                    r.text(read.image_paths[i]);
                }
            } else {
                whole = false;
            }
            read.image_animations.resize(images);
            read.image_blocks.resize(images);
            r.flags(read.deferred_images);
            r.flags(read.translucent_images);
            for (std::vector<Instance>& layer : read.instances) {
                r.records(layer);
            }
            const std::size_t classes = r.count(1);
            for (std::size_t i = 0; r.ok() && i < classes; ++i) {
                std::int32_t cls = 0;
                std::uint32_t model = 0;
                std::uint8_t stand_in = 0;
                r.value(cls);
                r.value(model);
                r.value(stand_in);
                read.moby_classes[cls] = {model, stand_in != 0};
            }
            for (std::vector<float>& layer : read.draw_distances) {
                r.records(layer);
            }
            r.records(read.shrub_billboards);
            r.records(read.light_colours);
            r.records(read.shrub_relight_classes);
            r.records(read.shrub_relight);
            r.records(read.light_sets);
            r.value(read.background);
            std::int32_t width = 0, height = 0;
            r.value(width);
            r.value(height);
            r.records(read.sky_panorama.pixels);
            read.sky_panorama.width = width;
            read.sky_panorama.height = height;
            r.value(read.bounds_min);
            r.value(read.bounds_max);
            r.value(read.missing_images);
            r.value(read.variant_image);
            r.records(read.variant_images);
            done = 0;
            r.value(done);
            whole = whole && r.ok() && done == kDone;
        }
    }
    std::fclose(file);
    if (!whole) {
        // The reserved room back, empty, for the files' own read.
        read.vertices.clear();
        read.indices.clear();
        out.vertices = std::move(read.vertices);
        out.indices = std::move(read.indices);
        return false;
    }
    read.dir = out.dir;
    read.texture_bake = out.texture_bake;
    out = std::move(read);
    return true;
}

}  // namespace openrac::scene
