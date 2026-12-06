// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/level_bake.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <format>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "scene/bake_wire.h"

namespace openrac::scene {

namespace {

using bake_wire::In;
using bake_wire::Out;

constexpr std::uint32_t kMagic = 0x4F524C56;  // "ORLV"
constexpr std::uint32_t kDone = 0x444F4E45;   // "DONE"
constexpr std::uint32_t kVersion = 2;

// A vertex in the file: twelve floats (position, normal, uv, colour), four joint bytes, five
// floats (weights, light slot). Where the host's record is those bytes, the vertices are read and
// written in one run.
constexpr std::size_t kVertexBytes = 72;
constexpr bool kVertexWhole = bake_wire::kHostOrder && sizeof(Vertex) == kVertexBytes
                              && offsetof(Vertex, normal) == 12 && offsetof(Vertex, uv) == 24
                              && offsetof(Vertex, colour) == 32 && offsetof(Vertex, joints) == 48
                              && offsetof(Vertex, weights) == 52
                              && offsetof(Vertex, light_slot) == 68;

template <typename Floats>
void put_floats(Out& w, const Floats& v) {
    for (const float f : v) {
        w.f32(f);
    }
}

template <typename Floats>
void get_floats(In& r, Floats& v) {
    for (float& f : v) {
        f = r.f32();
    }
}

void put(Out& w, const std::vector<Vertex>& vertices) {
    w.u32(static_cast<std::uint32_t>(vertices.size()));
    if (kVertexWhole) {
        w.bytes(vertices.data(), vertices.size() * kVertexBytes);
        return;
    }
    for (const Vertex& v : vertices) {
        put_floats(w, v.position);
        put_floats(w, v.normal);
        put_floats(w, v.uv);
        put_floats(w, v.colour);
        w.bytes(v.joints, 4);
        put_floats(w, v.weights);
        w.f32(v.light_slot);
    }
}

void get(In& r, std::vector<Vertex>& vertices) {
    const std::size_t n = r.count(kVertexBytes);
    if (!r.ok()) {
        return;
    }
    // Within the room load_level() reserved, where it did.
    vertices.resize(n);
    if (kVertexWhole) {
        r.bytes(vertices.data(), n * kVertexBytes);
        return;
    }
    for (Vertex& v : vertices) {
        get_floats(r, v.position);
        get_floats(r, v.normal);
        get_floats(r, v.uv);
        get_floats(r, v.colour);
        r.bytes(v.joints, 4);
        get_floats(r, v.weights);
        v.light_slot = r.f32();
    }
}

// A primitive: 40 bytes.
void put(Out& w, const Primitive& p) {
    w.u32(p.first_index);
    w.u32(p.index_count);
    w.i32(p.material);
    w.i32(p.shell);
    w.i32(p.terrain_fragment);
    w.i32(p.terrain_chunk);
    w.u16(p.occlusion);
    w.u8(static_cast<std::uint8_t>((p.glow_vertices ? 1 : 0) | (p.enhanced_only ? 2 : 0)));
    w.u8(0);
    w.u32(p.glow_first);
    w.u32(p.glow_count);
    w.i32(p.appearance_material);
}

void get(In& r, Primitive& p) {
    p.first_index = r.u32();
    p.index_count = r.u32();
    p.material = r.i32();
    p.shell = r.i32();
    p.terrain_fragment = r.i32();
    p.terrain_chunk = r.i32();
    p.occlusion = r.u16();
    const std::uint8_t flags = r.u8();
    p.glow_vertices = (flags & 1) != 0;
    p.enhanced_only = (flags & 2) != 0;
    r.u8();
    p.glow_first = r.u32();
    p.glow_count = r.u32();
    p.appearance_material = r.i32();
}
constexpr std::size_t kPrimitiveBytes = 40;

// An instance: 156 bytes.
void put(Out& w, const Instance& i) {
    w.u32(i.model);
    put_floats(w, i.matrix);
    put_floats(w, i.tint);
    w.i32(i.palette);
    w.i32(i.lights);
    put_floats(w, i.moby_light);
    put_floats(w, i.moby_ambient);
    w.i32(i.blend);
    w.u32(
        (i.hero_shadow_caster ? 1u : 0u) | (i.bake_static ? 2u : 0u) | (i.stand_in ? 4u : 0u)
        | (i.hero_shadow_anchor ? 8u : 0u) | (i.floats_on_water ? 16u : 0u)
        | (i.lighting_only ? 32u : 0u) | (i.gameplay_essential ? 64u : 0u)
    );
    put_floats(w, i.world_sphere);
    w.u16(i.occlusion);
    w.u16(0);
    w.u64(i.temporal_id);
}

void get(In& r, Instance& i) {
    i.model = r.u32();
    get_floats(r, i.matrix);
    get_floats(r, i.tint);
    i.palette = r.i32();
    i.lights = r.i32();
    get_floats(r, i.moby_light);
    get_floats(r, i.moby_ambient);
    i.blend = r.i32();
    const std::uint32_t flags = r.u32();
    i.hero_shadow_caster = (flags & 1) != 0;
    i.bake_static = (flags & 2) != 0;
    i.stand_in = (flags & 4) != 0;
    i.hero_shadow_anchor = (flags & 8) != 0;
    i.floats_on_water = (flags & 16) != 0;
    i.lighting_only = (flags & 32) != 0;
    i.gameplay_essential = (flags & 64) != 0;
    get_floats(r, i.world_sphere);
    i.occlusion = r.u16();
    r.u16();
    i.temporal_id = r.u64();
}
constexpr std::size_t kInstanceBytes = 156;

void put(Out& w, const std::vector<Instance>& instances) {
    w.u32(static_cast<std::uint32_t>(instances.size()));
    for (const Instance& i : instances) {
        put(w, i);
    }
}

void get(In& r, std::vector<Instance>& instances) {
    instances.resize(r.count(kInstanceBytes));
    for (Instance& i : instances) {
        get(r, i);
    }
}

void put_optional(Out& w, const std::optional<float>& v) {
    w.u8(v ? 1 : 0);
    w.f32(v ? *v : 0.0f);
}

std::optional<float> get_optional(In& r) {
    const bool has = r.u8() != 0;
    const float v = r.f32();
    return has ? std::optional<float>(v) : std::nullopt;
}

void put(Out& w, const Material& m) {
    w.i32(m.image);
    w.u8(static_cast<std::uint8_t>(
        (m.metal ? 1 : 0) | (m.cutout ? 2 : 0) | (m.blend ? 4 : 0) | (m.clamp_s ? 8 : 0)
        | (m.clamp_t ? 16 : 0) | (m.authored_emission ? 32 : 0) | (m.bake_use_cutout ? 64 : 0)
        | (m.emission_vertex_colour ? 128 : 0)
    ));
    w.u8(m.average_emission_for_bake ? 1 : 0);
    put_floats(w, m.colour);
    put_floats(w, m.emission);
    put_optional(w, m.bake_intensity);
    w.u8(m.bake_mesh_rgb ? 1 : 0);
    put_floats(w, m.bake_mesh_rgb ? *m.bake_mesh_rgb : Vec3{});
    w.u8(m.source_slot ? 1 : 0);
    w.i32(m.source_slot ? *m.source_slot : 0);
    w.i32(m.emission_image);
    w.f32(m.emission_contrast);
    w.f32(m.diffuse_scale);
    w.text(m.name);
}

void get(In& r, Material& m) {
    m.image = r.i32();
    const std::uint8_t flags = r.u8();
    m.metal = (flags & 1) != 0;
    m.cutout = (flags & 2) != 0;
    m.blend = (flags & 4) != 0;
    m.clamp_s = (flags & 8) != 0;
    m.clamp_t = (flags & 16) != 0;
    m.authored_emission = (flags & 32) != 0;
    m.bake_use_cutout = (flags & 64) != 0;
    m.emission_vertex_colour = (flags & 128) != 0;
    m.average_emission_for_bake = r.u8() != 0;
    get_floats(r, m.colour);
    get_floats(r, m.emission);
    m.bake_intensity = get_optional(r);
    const bool has_rgb = r.u8() != 0;
    Vec3 rgb{};
    get_floats(r, rgb);
    m.bake_mesh_rgb = has_rgb ? std::optional<Vec3>(rgb) : std::nullopt;
    const bool has_slot = r.u8() != 0;
    const std::int32_t slot = r.i32();
    m.source_slot = has_slot ? std::optional<int>(slot) : std::nullopt;
    m.emission_image = r.i32();
    m.emission_contrast = r.f32();
    m.diffuse_scale = r.f32();
    m.name = r.text();
}

void put(Out& w, const Model& m) {
    w.text(m.name);
    w.u32(static_cast<std::uint32_t>(m.primitives.size()));
    for (const Primitive& p : m.primitives) {
        put(w, p);
    }
    put_floats(w, m.min);
    put_floats(w, m.max);
    w.u32(static_cast<std::uint32_t>(m.bones.size()));
    for (const ModelJoint& bone : m.bones) {
        w.text(bone.name);
        put_floats(w, bone.bind);
        w.i32(bone.parent);
    }
    w.i32(m.joints);
}

void get(In& r, Model& m) {
    m.name = r.text();
    m.primitives.resize(r.count(kPrimitiveBytes));
    for (Primitive& p : m.primitives) {
        get(r, p);
    }
    get_floats(r, m.min);
    get_floats(r, m.max);
    m.bones.resize(r.count(sizeof(Mat4)));
    for (ModelJoint& bone : m.bones) {
        bone.name = r.text();
        get_floats(r, bone.bind);
        bone.parent = r.i32();
    }
    m.joints = r.i32();
}

std::filesystem::path bake_file(const std::filesystem::path& dir) {
    return dir / "level.baked";
}

// A texture file's path as the file has it: from the level's folder, with forward slashes. Empty
// for one that is not under the folder.
std::string path_in(const std::filesystem::path& dir, const std::string& path) {
    const std::string in =
        std::filesystem::path(path).lexically_relative(dir).generic_string();
    return in.empty() || in.starts_with("..") ? std::string() : in;
}

// And as load_level() has it (image_index).
std::string path_from(const std::filesystem::path& dir, const std::string& in) {
    return (dir / in).lexically_normal().generic_string();
}

}  // namespace

std::string level_bake_signature(
    const std::filesystem::path& dir,
    const std::string& manifest_version,
    const std::string& placements_file
) {
    std::string signature = manifest_version;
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
           && level.deferred_images.size() == level.images.size()
           && level.translucent_images.size() == level.images.size()
           && level.image_paths.size() >= level.images.size()
           && std::ranges::all_of(
               level.images, [](const renderer::Rgba8Image& image) { return image.pixels.empty(); }
           )
           // Every texture's file under the level's folder, its path the same read back.
           && std::ranges::all_of(level.image_paths, [&level](const std::string& path) {
                  const std::string in = path_in(level.dir, path);
                  return !in.empty() && path_from(level.dir, in) == path;
              });
}

bool write_level_bake(
    const std::filesystem::path& dir, const std::string& signature, const LevelData& level
) {
    std::FILE* file = std::fopen(bake_file(dir).string().c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    bool written = false;
    {
        Out w(file);
        w.u32(kMagic);
        w.u32(kVersion);
        w.text(signature);

        w.text(level.game);
        w.i32(level.level);
        w.u32(static_cast<std::uint32_t>(level.pvs.grid.size()));
        w.bytes(level.pvs.grid.data(), level.pvs.grid.size());
        put(w, level.bake_surfaces);
        put(w, level.vertices);
        w.words(level.indices);
        w.u32(static_cast<std::uint32_t>(level.models.size()));
        for (const Model& model : level.models) {
            put(w, model);
        }
        w.u32(static_cast<std::uint32_t>(level.materials.size()));
        for (const Material& material : level.materials) {
            put(w, material);
        }
        w.u32(static_cast<std::uint32_t>(level.images.size()));
        for (std::size_t i = 0; i < level.images.size(); ++i) {
            w.i32(level.images[i].width);
            w.i32(level.images[i].height);
            w.text(path_in(dir, level.image_paths[i]));
            w.text(i < level.image_identities.size() ? level.image_identities[i] : std::string());
            w.i32(level.baked_images[i]);
            w.u8(static_cast<std::uint8_t>(
                (level.deferred_images[i] ? 1 : 0) | (level.translucent_images[i] ? 2 : 0)
            ));
        }
        // The textures that could not be read have a path and no image.
        w.u32(static_cast<std::uint32_t>(level.image_paths.size() - level.images.size()));
        for (std::size_t i = level.images.size(); i < level.image_paths.size(); ++i) {
            w.text(path_in(dir, level.image_paths[i]));
        }
        w.u32(static_cast<std::uint32_t>(kLayerCount));
        for (const std::vector<Instance>& layer : level.instances) {
            put(w, layer);
        }
        w.u32(static_cast<std::uint32_t>(level.moby_classes.size()));
        for (const auto& [cls, model] : level.moby_classes) {
            w.i32(cls);
            w.u32(model.first);
            w.u8(model.second ? 1 : 0);
        }
        for (const std::vector<float>& layer : level.draw_distances) {
            w.words(layer);
        }
        w.words(level.shrub_billboards);
        w.words(level.light_colours);
        w.u32(static_cast<std::uint32_t>(level.shrub_relight_classes.size()));
        for (const auto& cls : level.shrub_relight_classes) {
            for (const auto& normal : cls) {
                for (const std::int16_t lane : normal) {
                    w.i16(lane);
                }
            }
        }
        w.u32(static_cast<std::uint32_t>(level.shrub_relight.size()));
        for (const LevelData::ShrubRelight& shrub : level.shrub_relight) {
            w.i32(shrub.cls);
            for (const std::int32_t channel : shrub.colour) {
                w.i32(channel);
            }
            w.i32(shrub.select);
        }
        w.words(level.light_sets);
        put_floats(w, level.background);
        w.i32(level.sky_panorama.width);
        w.i32(level.sky_panorama.height);
        w.u32(static_cast<std::uint32_t>(level.sky_panorama.pixels.size()));
        w.bytes(level.sky_panorama.pixels.data(), level.sky_panorama.pixels.size());
        put_floats(w, level.bounds_min);
        put_floats(w, level.bounds_max);
        w.i32(level.missing_images);
        w.i32(level.variant_image);
        w.words(level.variant_images);
        w.u32(kDone);
        written = w.ok();
    }
    return std::fclose(file) == 0 && written;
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
    std::uint8_t done[4] = {};
    bool whole = std::fseek(file, -4, SEEK_END) == 0 && std::fread(done, 1, 4, file) == 4
                 && done[0] == 'D' && done[1] == 'O' && done[2] == 'N' && done[3] == 'E'
                 && std::fseek(file, 0, SEEK_SET) == 0;
    LevelData read;
    // The geometry in the room load_level() reserved for it.
    read.vertices = std::move(out.vertices);
    read.indices = std::move(out.indices);
    if (whole) {
        In r(file, static_cast<std::uint64_t>(file_bytes));
        whole = r.u32() == kMagic && r.u32() == kVersion && r.text() == signature && r.ok();
        if (whole) {
            read.game = r.text();
            read.level = r.i32();
            read.pvs.grid.resize(r.count(1));
            r.bytes(read.pvs.grid.data(), read.pvs.grid.size());
            get(r, read.bake_surfaces);
            get(r, read.vertices);
            r.words(read.indices);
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
            read.deferred_images.assign(images, false);
            read.translucent_images.assign(images, false);
            read.image_animations.resize(images);
            read.image_blocks.resize(images);
            for (std::size_t i = 0; r.ok() && i < images; ++i) {
                read.images[i].width = r.i32();
                read.images[i].height = r.i32();
                read.image_paths[i] = path_from(dir, r.text());
                read.image_identities[i] = r.text();
                read.baked_images[i] = r.i32();
                const std::uint8_t flags = r.u8();
                read.deferred_images[i] = (flags & 1) != 0;
                read.translucent_images[i] = (flags & 2) != 0;
                // An entry the textures' file does not have is another file's.
                if (read.baked_images[i] >= static_cast<int>(out.texture_bake->size())) {
                    r.fail();
                }
            }
            const std::size_t unread = r.count(1);
            for (std::size_t i = 0; r.ok() && i < unread; ++i) {
                read.image_paths.push_back(path_from(dir, r.text()));
            }
            if (r.u32() != kLayerCount) {
                r.fail();
            }
            for (std::vector<Instance>& layer : read.instances) {
                get(r, layer);
            }
            const std::size_t classes = r.count(9);
            for (std::size_t i = 0; r.ok() && i < classes; ++i) {
                const std::int32_t cls = r.i32();
                const std::uint32_t model = r.u32();
                read.moby_classes[cls] = {model, r.u8() != 0};
            }
            for (std::vector<float>& layer : read.draw_distances) {
                r.words(layer);
            }
            r.words(read.shrub_billboards);
            r.words(read.light_colours);
            read.shrub_relight_classes.resize(r.count(24 * 4 * 2));
            for (auto& cls : read.shrub_relight_classes) {
                for (auto& normal : cls) {
                    for (std::int16_t& lane : normal) {
                        lane = r.i16();
                    }
                }
            }
            read.shrub_relight.resize(r.count(20));
            for (LevelData::ShrubRelight& shrub : read.shrub_relight) {
                shrub.cls = r.i32();
                for (std::int32_t& channel : shrub.colour) {
                    channel = r.i32();
                }
                shrub.select = r.i32();
            }
            r.words(read.light_sets);
            get_floats(r, read.background);
            read.sky_panorama.width = r.i32();
            read.sky_panorama.height = r.i32();
            read.sky_panorama.pixels.resize(r.count(1));
            r.bytes(read.sky_panorama.pixels.data(), read.sky_panorama.pixels.size());
            get_floats(r, read.bounds_min);
            get_floats(r, read.bounds_max);
            read.missing_images = r.i32();
            read.variant_image = r.i32();
            r.words(read.variant_images);
            whole = r.u32() == kDone && r.ok();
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
